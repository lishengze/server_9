#pragma once

/**
 * @file vec_fixed.h
 * @brief 定长数组模块
 *
 * 固定长度不可扩展的数组：一块定长内存当一排编号格子，每格一个
 * mem_rw_state<T>（数据＋状态控制字；单格读写删与崩溃恢复协议、状态
 * 字位布局由 mem_rw_state.h 提供）。接口分单线程组与 _mth 多线程组；
 * 共享内存模式＝描述头与格子区两处独立供给（各进程挂接同一份，写/删
 * 仅单进程、读可多进程），内部申请＝整块连续 [头部|对齐垫|格子]。
 * 【严重】init 严禁并发（先 init 成功、后对外可见）；close 可重入可
 * 并行（原子抢占解绑权）。删最高位位号回退给追加复用，删非最高位
 * 留洞由 insert 复用；写进程崩溃由重启挂接恢复在途状态。
 *
 * @note 使用细节见 docs/使用范式/哈希与数据结构.md
 */

#include "comm_errno.h"
#include "comm_sys.h"
#include "matomic.h"
#include "mlock.h"
#include "mem_rw_state.h"
#include "mutils.h"

#include <new>
#include <utility>
#include <vector>

namespace lb_common
{
  /**
   * @brief 定长数组头部结构（固定大小，无变长部分）
   *
   * 共享内存模式下放共享内存里各进程共读；内部申请模式下居整块块首。
   * is_inshm 标内存归属（1=共享内存 close 只解绑；0=内部申请 close 整块
   * 释放）；state 是立头完成标记：!=1 首用立头，==1 重启恢复，读者
   * 挂接只认 ==1。
   */
  struct vec_fixed_head
  {
    atomic_lock mlock; ///< 互斥锁（立头与写者重挂时复位为未锁，无加锁路径）
    int32 is_inshm;    ///< 是否使用共享内存：1=外部挂接（close 只解绑），0=内部申请（close 整块释放）
    int32 n_read;      ///< 当前可读数量（"已初始化"槽数），随写/删增减
    int32 n_all;       ///< 槽位总数（容量），init 后不变
    int32 max_pos;     ///< 已分配的最高槽位
    int32 state;       ///< 数组状态机（原子访问）：0=未立或已销毁；1=在用；2=待删除（close 销毁进行中——先立牌再清头，崩则挂接见 !=1 走首用重建＝续删收尾）
    int64 write_pid;   ///< 写进程 pid，写者挂接时登记
  };

  /**
   * @brief 定长数组类（固定容量，格子级并发控制）
   *
   * 每槽独立状态控制字，多线程数据路径纯原子操作不用互斥锁；只读遍历
   * 迭代器只吐可读项；read_ver_mth 按版本号轮询。声明顺序：单线程读写
   * 接口、_mth 多线程接口、维护查询、控制管理，私有实现殿后。
   *
   * 限制：
   * - 数组项必须为平凡可复制类型（编译期强制）；进共享内存另须对齐
   *   ≤ CACHE_ALIGN_SIZE（init 运行时拒绝）、不含进程私有指针/引用
   * - 未初始化误用由 assert 拦截（可用 is_inited() 判定）；只读挂接
   *   实例不调写/删/追加接口，误用由使用方契约保证
   * - 单线程组并发时必须改用 _mth 组；共享内存模式写/删仅单进程
   *
   * @note 【严重】init 必须单线程调用严禁并发；close 可重入可并行
   *
   * @tparam T 客户数据类型，必须为平凡可复制类型；进共享内存时另须
   *           对齐 ≤ CACHE_ALIGN_SIZE、不含进程私有指针/引用
   */
  template <typename T>
  class vec_fixed
  {
  public:
    /**
     * @brief 只读遍历迭代器（单线程/多线程均兼容）
     *
     * 内部持数据副本与槽位号，按单格读协议（read_mth）逐槽取数，只吐
     * "已初始化"的可读项，不可读槽（空闲/在途删除）跳过。构造时对扫描
     * 上界取快照（头部最大索引 + 1），快照后新写入的槽不在本次遍历内；
     * 写者已死的"在写"槽快速失败跳过。begin() 从 0 起，begin(from) 从
     * 指定槽位起（断点续遍历）。
     *
     * @note 解引用与自增要求迭代器来自某数组的 begin()/end()；默认构造的迭代器不可解引用
     */
    class rd_iterator
    {
    public:
      /** @brief 默认构造，空迭代器（不可解引用） */
      rd_iterator() : host(NULL), scan_bound(0), cur_pos(0) {}

      /** @brief 取当前数据项（内部副本，只读） */
      const T &operator*() const { return item; }

      /** @brief 取当前数据项指针（内部副本，只读） */
      const T *operator->() const { return &item; }

      /** @brief 取当前数据项所在槽位号（0 起） */
      int32 pos() const { return cur_pos; }

      /**
       * @brief 前移到下一个可读项（前置自增）
       * @return 自增后的迭代器自身
       */
      rd_iterator &operator++()
      {
        if (likely(NULL != host))
          scan(cur_pos + 1);
        return *this;
      }

      /** @brief 前移到下一个可读项（后置自增），返回自增前的副本 */
      rd_iterator operator++(int)
      {
        rd_iterator tmp(*this);
        ++(*this);
        return tmp;
      }

      /** @brief 是否指向同一数组同一槽位 */
      bool operator==(const rd_iterator &ti) const { return host == ti.host && cur_pos == ti.cur_pos; }

      /** @brief 是否不同数组或不同槽位 */
      bool operator!=(const rd_iterator &ti) const { return !(*this == ti); }

    private:
      friend class vec_fixed;

      /** @brief 私有构造（起点用）：取宿主扫描上界快照，从 from 起扫描 */
      rd_iterator(vec_fixed *thost, int32 from)
          : host(thost), scan_bound(thost->snapshot_bound())
      {
        scan(from);
      }

      /** @brief 私有构造（终点哨兵用）：槽位直接置容量，不取快照不扫描（end() 反复调用零开销） */
      explicit rd_iterator(vec_fixed *thost) : host(thost), scan_bound(0), cur_pos(thost->size()) {}

      /** @brief 从 from 起扫描首个可读项；扫描尽归位 end（槽位=容量） */
      void scan(int32 from)
      {
        cur_pos = from;
        while (cur_pos < scan_bound)
        {
          if (host->read_mth(item, cur_pos) == 0)
            return;
          cur_pos++; // 读失败（空闲/在途删除/写者已死/复制期间被改）：跳过该槽
        }
        cur_pos = host->size(); // 扫描尽，归位 end
      }

      vec_fixed *host;  ///< 宿主数组指针
      int32 scan_bound; ///< 扫描上界（构造时快照，不含）
      int32 cur_pos;    ///< 当前可读项槽位；扫描尽时为宿主容量
      T item;           ///< 当前可读项数据副本
    };

  public:
    // ==================== 单线程读写接口（读写在同一线程）====================

    /**
     * @brief 单线程：按位置复制一份数据项
     *
     * 槽位须"已初始化"；契约内无并发写者，不自旋不复检。并发或只读挂接
     * 场景改用 read_mth（写进程可能并发写）。
     * @param[out] o_val 复制出的数据项
     * @param[in] pos 槽位号 [0, size())
     * @return 0=成功；LBERR_ARGV_WRONG=越界；LBERR_OBJ_NOT_HAVE=槽空闲
     */
    FORCE_INLINE int32 read(T &o_val, int32 pos)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return LBERR_ARGV_WRONG;

      return pmem[pos].read(o_val);
    }

    /**
     * @brief 单线程：按版本复制读（换了新版本才复制）
     *
     * 同 read 的契约；传入上次见到的版本号，当前可读版本更大时复制数据、
     * 更新版本引用并返回 1，否则不复制返回 0（轮询语义同 read_ver_mth）。
     * 并发场景改用 read_ver_mth。
     * @param[out] o_val 复制出的数据项（返回 1 时有效）
     * @param[in] pos 槽位号 [0, size())
     * @param[in,out] io_ver 版本引用：传入上次版本，返回 1 时更新
     * @return 1=有新版本，已复制并更新 io_ver；0=无新版本，未复制；
     *         越界/槽空闲同 read
     */
    FORCE_INLINE int32 read_ver(T &o_val, int32 pos, int64 &io_ver)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return LBERR_ARGV_WRONG;

      return pmem[pos].read_ver(o_val, io_ver);
    }

    /**
     * @brief 单线程：按位置取数据项指针（零拷贝）
     *
     * 槽位须"已初始化"；指针直指槽内数据，调用方可直接读写。并发场景
     * 改用 read_mth/read_ver_mth。
     * @param[out] o_buf 返回的数据项指针
     * @param[in] pos 槽位号 [0, size())
     * @return 0=成功；LBERR_ARGV_WRONG=越界；LBERR_OBJ_NOT_HAVE=槽空闲
     */
    FORCE_INLINE int32 get(T *&o_buf, int32 pos)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return LBERR_ARGV_WRONG;

      m_slot *ti = pmem + pos;
      return ti->get(o_buf);
    }

    /**
     * @brief 单线程：零拷贝按版本读（换了新版本才给指针）
     *
     * 同 get 的契约；当前可读版本更大时更新版本引用、给出数据指针并
     * 返回 1，否则两者都不动返回 0。并发场景改用 read_ver_mth。
     * @param[out] o_buf 返回的数据项指针（返回 1 时有效）
     * @param[in] pos 槽位号 [0, size())
     * @param[in,out] io_ver 版本引用：传入上次版本，返回 1 时更新
     * @return 1=有新版本，o_buf 与 io_ver 已更新；0=无新版本，两者都不动；
     *         越界/槽空闲同 get
     */
    FORCE_INLINE int32 get_ver(T *&o_buf, int32 pos, int64 &io_ver)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return LBERR_ARGV_WRONG;

      m_slot *ti = pmem + pos;
      return ti->get_ver(o_buf, io_ver);
    }

    /**
     * @brief 单线程：按位置写完整数据项（首写与覆盖同路）
     *
     * 槽位"空闲"或"已初始化"均可写：版本递增、写完置"已初始化"，成功
     * 同时清脏标记；跳格写在缺口留洞（insert 复用）。并发场景改用
     * write_mth。
     * @param[in] val 完整数据项
     * @param[in] pos 槽位号 [0, size())
     * @return 0=成功；LBERR_ARGV_WRONG=越界
     */
    FORCE_INLINE int32 write(const T &val, int32 pos)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return LBERR_ARGV_WRONG;

      m_slot *ti = pmem + pos;
      int32 rc = ti->write(val);
      if (rc == 1)
        head->n_read++; // 单线程契约：无并发者，计数走普通访问
      int32 omp = head->max_pos;
      if (omp < pos)
      {
        // 跳格缺口 (omp, pos) 的空闲格成洞须降界；连续追加同降偏保守无害（提示值）
        if (min_hole_pos > omp + 1)
          min_hole_pos = omp + 1;
        head->max_pos = pos;
      }
      return 0;
    }

    /**
     * @brief 单线程：按位置就地更新部分字段
     *
     * 槽位须已初始化（空闲返回 LBERR_OBJ_NOT_HAVE，首写走 write），槽内
     * 数据以引用交给 modify 就地改，改完发布（版本+1、清脏）。并发场景
     * 改用 update_mth。
     * @param[in] pos 槽位号 [0, size())
     * @tparam F 形如 [](T &d){ d.field = v; }（值经捕获列表带入）
     * @param[in] modify 就地修改的 lambda
     * @return 0=成功（已发布，版本+1）；LBERR_ARGV_WRONG=越界；
     *         LBERR_OBJ_NOT_HAVE=槽空闲
     */
    template <typename F>
    FORCE_INLINE int32 update(int32 pos, F &&modify)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return LBERR_ARGV_WRONG;

      m_slot *ti = pmem + pos;
      return ti->update(std::forward<F>(modify));
    }

    /**
     * @brief 单线程：删除一个数据项
     *
     * 已初始化则收成空闲（版本+1，脏标记随整字清除），未初始化不动
     * （幂等）；删最高位槽时最大索引回退一位（位号复用）。并发场景改用
     * remove_mth。
     * @param[in] pos 槽位号 [0, size())
     * @return true=本调用者成功删除（计数与最大索引回退随之落账）；
     *         false=槽空闲或越界
     */
    FORCE_INLINE bool remove(int32 pos)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return false;

      m_slot *ti = pmem + pos;
      if (ti->remove())
      {
        head->n_read--; // 单线程契约：无并发者，计数走普通访问
        if (min_hole_pos > pos)
          min_hole_pos = pos; // 删除腾出的洞记入下界（偏保守无害）
        if (head->max_pos == pos)
          head->max_pos--;
        return true;
      }
      return false;
    }

    /**
     * @brief 单线程：删除一个数据项并复制原值
     *
     * 同 remove 的契约；成功删除者删除前把槽内原值复制到 o_val。返回
     * false 时不删除，o_val 不动。并发场景改用 remove_mth。
     * @param[out] o_val 删除前的原值（仅返回 true 时有效）
     * @param[in] pos 槽位号 [0, size())
     * @return true=本调用者成功删除，o_val 已复制原值；false=槽空闲或
     *         越界，o_val 不动
     */
    FORCE_INLINE bool remove(T &o_val, int32 pos)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return false;

      m_slot *ti = pmem + pos;
      if (ti->remove(o_val))
      {
        head->n_read--; // 单线程契约：无并发者，计数走普通访问
        if (min_hole_pos > pos)
          min_hole_pos = pos; // 删除腾出的洞记入下界（同 remove）
        if (head->max_pos == pos)
          head->max_pos--;
        return true;
      }
      return false;
    }

    /**
     * @brief 单线程：追加写（无 CAS 抢位开销）
     *
     * 追加位 = 最大索引 + 1（无并发者，普通访问），该位必为空闲（唯一
     * 回落点"删最高位回退"刚腾出该位），直接走 write 协议；容量用尽
     * 报满。多线程改用 push_back_mth。
     * @param[in] val 完整数据项
     * @param[out] o_pos 成功时返回写入的槽位号（失败不改动）
     * @return 0=成功；LBERR_OBJ_IS_FULL=容量用尽；其余同 write
     */
    FORCE_INLINE int32 push_back(const T &val, int32 &o_pos)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);

      int32 pos = head->max_pos + 1; // 单线程契约：普通访问，无并发推进者
      if (unlikely(pos >= all_num))
        return LBERR_OBJ_IS_FULL; // 容量用尽：不推进，直接报满

      m_slot *ti = pmem + pos;
      int32 rc = ti->write(val);
      if (rc == 1)
        head->n_read++; // 单线程契约：无并发者，计数走普通访问
      if (head->max_pos < pos)
        head->max_pos = pos;
      o_pos = pos;
      return 0;
    }

    /**
     * @brief 单线程：找空闲位插入（复用 remove 删出的空洞）
     *
     * 从空洞下界起在已分配范围内由低到高找空闲槽，只认空闲格、绝不覆盖
     * 已有数据；无洞转 push_back 追加；追加位用尽时对已分配范围终审全扫
     * 一遍再定（"若有空洞必须能发现"由终审段保证，下界只管快慢）。
     * 多线程改用 insert_mth。
     * @param[in] val 完整数据项
     * @param[out] o_pos 成功时返回写入的槽位号（失败不改动）
     * @return 0=成功；LBERR_OBJ_IS_FULL=终审全扫无洞且追加位用尽；
     *         其余同 write
     */
    FORCE_INLINE int32 insert(const T &val, int32 &o_pos)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);

      // 空洞只存在于已分配范围内；快路径扫描起点 = 空洞下界（提示值）
      int32 mp = head->max_pos;
      int32 mh = min_hole_pos;
      for (int32 i = mh; i <= mp; i++)
      {
        m_slot *ti = pmem + i;
        if (unlikely(!ti->is_free()))
          continue;
        int32 rc = ti->init(val); // 只对空闲格初始化（单线程契约内必成功）
        if (rc == 1)
          head->n_read++; // 单线程契约：无并发者，计数走普通访问
        // [mh, i) 已扫描核实非空闲：下界抬到 i+1，紧跟最低洞
        min_hole_pos = i + 1;
        o_pos = i;
        return 0;
      }
      // [mh, mp] 已核实全非空闲：下界抬到 mp+1，防停在旧洞位反复空扫
      min_hole_pos = mp + 1;
      int32 rc = push_back(val, o_pos); // 快路径无洞：转追加
      if (likely(rc != LBERR_OBJ_IS_FULL))
        return rc;
      // 追加位用尽：终审兜底——下界可能漏记低位洞，报满前对已分配范围全扫
      for (int32 i = 0; i <= mp; i++)
      {
        m_slot *ti = pmem + i;
        if (unlikely(!ti->is_free()))
          continue;
        if (ti->init(val) == 1) // 单线程契约内必成功
          head->n_read++;
        min_hole_pos = i + 1;
        o_pos = i;
        return 0;
      }
      return LBERR_OBJ_IS_FULL; // 终审也无洞：真满
    }

    // ==================== 多线程读写接口（_mth 后缀）====================

    /**
     * @brief 多线程：按位置复制一份数据项
     *
     * 读协议：入口只认"已初始化"；碰"正在写"自旋等写完；复制后复检状态
     * 字，复制期间动过（新写/删除/换代任一）就整读重来，不会拿到混合
     * 数据。写者死等熔断统一传头部登记的写者 pid（写者已死快速失败；
     * 写者自读恒活；内部申请恒 0 不启用）。
     * @param[out] o_val 复制出的数据项
     * @param[in] pos 槽位号 [0, size())
     * @return 0=成功；LBERR_ARGV_WRONG=越界；LBERR_OBJ_NOT_HAVE=槽空闲；
     *         LBERR_OBJ_STATE_LIMIT=在写且待删除在途；LBERR_OBJ_WAIT_FAIL=写进程已死
     */
    FORCE_INLINE int32 read_mth(T &o_val, int32 pos)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1); // 读者挂接实例本组可用
      if (unlikely(pos < 0 || pos >= all_num))
        return LBERR_ARGV_WRONG;

      m_slot *ti = pmem + pos;
      // 写者死等熔断传头部登记的写者 pid（写者自读恒活、内部申请恒 0）
      return ti->read_mth(o_val, atomic_load64(&head->write_pid));
    }

    /**
     * @brief 多线程：按版本复制读（换了新版本才复制）
     *
     * 轮询语义同 read_ver；读协议与熔断口径同 read_mth。版本随每次写入
     * 递增、删除不换代；崩溃恢复把在途写槽发布成新版本（带脏标记），
     * 轮询方会察觉换代，写者重写后再次递增。
     * @param[out] o_val 复制出的数据项（返回 1 时有效）
     * @param[in] pos 槽位号 [0, size())
     * @param[in,out] io_ver 版本引用：传入上次版本，返回 1 时更新
     * @return 1=有新版本，已复制并更新 io_ver；0=无新版本，未复制；
     *         越界/槽空闲/在写且待删除/写者已死同 read_mth
     */
    FORCE_INLINE int32 read_ver_mth(T &o_val, int32 pos, int64 &io_ver)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return LBERR_ARGV_WRONG;

      m_slot *ti = pmem + pos;
      return ti->read_ver_mth(o_val, io_ver, atomic_load64(&head->write_pid));
    }

    /**
     * @brief 多线程：按位置写完整数据项（首写与覆盖同路）
     *
     * 写协议：CAS 附设"在写"位抢写权（多写互斥点，抢不到自旋重抢）；
     * 抢权时发现待删除在途则写失败；抢到后写数据、发布回"已初始化"
     * （版本+1、清脏）。发布时才被贴"待删除"不算失败，照常发布由删除者
     * 收走。跳格写缺口成洞，CAS 推进后尽力降空洞下界（提示值）。
     * @param[in] val 完整数据项
     * @param[in] pos 槽位号 [0, size())
     * @return 0=成功（写后槽"已初始化"、版本已递增）；LBERR_ARGV_WRONG=越界；
     *         LBERR_OBJ_STATE_LIMIT=抢权时待删除在途（写失败）
     */
    FORCE_INLINE int32 write_mth(const T &val, int32 pos)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return LBERR_ARGV_WRONG;

      m_slot *ti = pmem + pos;
      int32 rc = ti->write_mth(val); // 多写自旋互斥；抢权前删除已在途则写失败
      if (unlikely(rc < 0))
        return rc;
      if (rc == 1)
        atomic_fetch_add32(&head->n_read, 1);
      rc = atomic_load32(&head->max_pos);
      while (pos > rc)
      {
        if (atomic_cas32(&head->max_pos, &rc, pos))
        {
          // 跳格推进（rc+1 < pos）：缺口 (rc, pos) 空闲格成洞，尽力降界
          // （提示值——漏记只影响 insert 快路径，终审兜底保正确性）
          if (pos > rc + 1)
            shrink_hole_bound(rc + 1);
          break;
        }
      }
      return 0;
    }

    /**
     * @brief 多线程：按位置就地更新部分字段
     *
     * 槽位须已初始化（单格层单个 CAS 原子完成存量校验与置在写位，空闲
     * 不复活残值，首写走 write_mth）；持权后交给 modify 就地改，改完
     * 发布（版本+1、清脏）。多写者各改各的字段不丢更新。
     * @param[in] pos 槽位号 [0, size())
     * @tparam F 形如 [](T &d){ d.field = v; }
     * @param[in] modify 就地修改的 lambda
     * @return 0=成功（已发布，版本+1）；LBERR_ARGV_WRONG=越界；
     *         LBERR_OBJ_NOT_HAVE=槽空闲；LBERR_OBJ_STATE_LIMIT=抢权时待删除在途
     */
    template <typename F>
    FORCE_INLINE int32 update_mth(int32 pos, F &&modify)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return LBERR_ARGV_WRONG;

      m_slot *ti = pmem + pos;
      return ti->update_mth(std::forward<F>(modify));
    }

    /**
     * @brief 多线程：删除指定槽位
     *
     * 删除协议（删除者自完全部状态转换，不依赖写者代劳）：无写且空闲
     * 幂等返回 false；无写且已初始化 CAS 转空闲；有写则贴"待删除"标记
     * 自旋等写者发布后收走（持续被改写的热点槽可能要多轮）。删除版本+1，
     * 此后重写的新数据版本必大于旧版本。
     * 位号复用：删最高位槽后最大索引 CAS 回退一位供追加复用（回退与
     * 复用间的竞态由追加抢位后核验槽位空闲兜底，不覆盖活数据）；删非
     * 最高位留洞给 insert/insert_mth 复用。
     * @param[in] pos 槽位号 [0, size())
     * @return true=本调用者是唯一成功删除者（可读数量与最大索引回退随
     *         true 落账）；false=槽空闲或越界
     */
    FORCE_INLINE bool remove_mth(int32 pos)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return false;

      m_slot *ti = pmem + pos;
      if (ti->remove_mth())
      {
        atomic_fetch_sub32(&head->n_read, 1);
        shrink_hole_bound(pos); // 删成功腾出的洞尽力降界（多降偏保守无害）
        // 删最高位：最大索引回退一位（CAS 仅在仍指向本位时成立）
        int32 rc = atomic_load32(&head->max_pos);
        while (pos == rc)
        {
          if (atomic_cas32(&head->max_pos, &rc, pos - 1))
            break;
        }
        return true;
      }
      return false;
    }

    /**
     * @brief 多线程：删除指定槽位并复制原值
     *
     * 同 remove_mth 的删除协议；本调用者是唯一成功删除者时（返回 true），
     * 删除前的原值已复制到 o_val（复制点落在"无写在途"状态上，原值稳定）。
     * @param[out] o_val 删除前的原值（仅返回 true 时有效）
     * @param[in] pos 槽位号 [0, size())
     * @return true=本调用者是唯一成功删除者，o_val 已复制原值；
     *         false=槽空闲或越界，o_val 不作数
     */
    FORCE_INLINE bool remove_mth(T &o_val, int32 pos)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return false;

      m_slot *ti = pmem + pos;
      if (ti->remove_mth(o_val))
      {
        atomic_fetch_sub32(&head->n_read, 1);
        shrink_hole_bound(pos); // 删成功腾出的洞尽力降界（同 remove_mth）
        // 删最高位：最大索引回退一位（CAS 仅在仍指向本位时成立）
        int32 rc = atomic_load32(&head->max_pos);
        while (pos == rc)
        {
          if (atomic_cas32(&head->max_pos, &rc, pos - 1))
            break;
        }
        return true;
      }
      return false;
    }

    /**
     * @brief 多线程：追加写（CAS 抢位）
     *
     * 以 CAS 推进最大索引抢新槽位（抢位即计入最大索引），抢到后核验该位
     * 仍空闲，不空闲（删顶回退与并发按位写的竞态残留、写者在途残留）
     * 则计入最大索引后跳过重抢——追加不覆盖任何活数据。追加位 = 当前
     * 最大索引 + 1（最大索引写路径只升不降，唯一回落点是删顶回退，该位
     * 刚被删空复用不踩活数据）。容量用尽不推进直接报满。
     * @param[in] val 完整数据项
     * @param[out] o_pos 成功时返回写入的槽位号（失败不改动）
     * @return 0=成功；LBERR_OBJ_IS_FULL=容量用尽；
     *         LBERR_OBJ_STATE_LIMIT=该槽有在途删除（极罕见）
     */
    FORCE_INLINE int32 push_back_mth(const T &val, int32 &o_pos)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);

      // 抢位：CAS 推进最大索引；抢到后核验仍空闲，不空闲不覆盖、计入后跳过重抢
      int32 cur = atomic_load32(&head->max_pos);
      int32 pos;
      while (true)
      {
        pos = cur + 1;
        if (unlikely(pos >= all_num))
          return LBERR_OBJ_IS_FULL; // 容量用尽：不推进，直接报满
        if (!atomic_cas32(&head->max_pos, &cur, pos))
          continue; // CAS 失败：cur 已被写回最新值（他线程抢位或高位写发布），重抢
        if (likely(pmem[pos].is_free()))
          break;   // 抢到空闲位：全新位或删顶回退位（常态）
        cur = pos; // 该位有残留数据/在写：让位重抢（成洞，由 insert_mth 复用）
      }

      m_slot *ti = pmem + pos;
      int32 rc = ti->write_mth(val);
      if (unlikely(rc < 0))
        return rc;
      if (rc == 1)
        atomic_fetch_add32(&head->n_read, 1);
      o_pos = pos;
      return 0;
    }

    /**
     * @brief 多线程：找空闲位插入（复用 remove_mth 留下的空洞）
     *
     * 上界取调用时刻最大索引快照，从空洞下界起逐槽走单格 init_mth 抢格
     * 初始化（"是否空闲"判定与占入同一原子步，只认空闲格，绝不覆盖已有
     * 数据）：多写者同时看中同一洞只有一个能抢到，互不覆盖无数据丢失。
     * 下界是尽力维护的提示值，并发下可能暂时偏高藏洞——不影响正确性：
     * 追加位用尽时对全数组终审逐格扫一遍，终审也无洞才报满（"若有空洞
     * 必须能发现"由终审段保证，下界只管快路径扫多远）。
     * @param[in] val 完整数据项
     * @param[out] o_pos 成功时返回写入的槽位号（失败不改动）
     * @return 0=成功；LBERR_OBJ_IS_FULL=容量用尽（并发下为报满时刻的
     *         近似快照）；LBERR_OBJ_STATE_LIMIT=追加位有在途删除（罕见）
     */
    FORCE_INLINE int32 insert_mth(const T &val, int32 &o_pos)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);

      // 空洞只存在于已分配范围内；上界取快照。快路径起点 = 空洞下界快照
      // （尽力提示值，可落后于实情）；逐洞 init_mth 抢格，非空闲立即换下一个
      int32 mp = atomic_load32(&head->max_pos);
      int32 mh = atomic_load32(&min_hole_pos);
      for (int32 i = mh; i <= mp; i++)
      {
        int32 rc = pmem[i].init_mth(val);
        if (likely(rc > 0))
        {
          atomic_fetch_add32(&head->n_read, 1);
          // 尽力抬界到 i+1：CAS 自 mh 起抬，他人动过界就落空不抬
          atomic_cas32(&min_hole_pos, &mh, i + 1);
          // 罕见竞态：并发删顶回退可使占位高于当前最大索引（数据暂不可见），补推进保可见
          int32 tmx = atomic_load32(&head->max_pos);
          while (i > tmx)
          {
            if (atomic_cas32(&head->max_pos, &tmx, i))
              break;
          }
          o_pos = i;
          return 0;
        }
        // 该洞非空闲（已占/在写/在途删除）：换下一个洞
      }
      // 快路径扫尽无洞：尽力抬界到 mp+1
      atomic_cas32(&min_hole_pos, &mh, mp + 1);
      int32 rc = push_back_mth(val, o_pos); // 快路径无洞：转追加
      if (likely(rc != LBERR_OBJ_IS_FULL))
        return rc;
      // 追加位用尽：终审兜底——下界可能偏高藏洞，报满前对全数组逐格扫
      // （只认空闲格，多写者各占各位）
      for (int32 i = 0; i < all_num; i++)
      {
        if (likely(pmem[i].init_mth(val) > 0))
        {
          atomic_fetch_add32(&head->n_read, 1);
          // 罕见竞态：并发删顶回退可使该位高于当前最大索引，补推进保持可见
          int32 tmx = atomic_load32(&head->max_pos);
          while (i > tmx)
          {
            if (atomic_cas32(&head->max_pos, &tmx, i))
              break;
          }
          o_pos = i;
          return 0;
        }
      }
      return LBERR_OBJ_IS_FULL; // 终审也无洞：真满
    }

    // ==================== 维护与查询接口 ====================

    /** @brief 是否已成功 init 且未 close */
    FORCE_INLINE bool is_inited() const
    {
      return (NULL != head) && (atomic_load32(&head->state) == 1);
    }

    /**
     * @brief 取所有带脏标记的槽位位置（单线程维护接口）
     *
     * 崩溃恢复后调用：恢复时在途写槽被置"已初始化+脏标记"（数据已发布
     * 但不可信），本接口返回这些槽位供写者逐槽重写（write/write_mth
     * 重写成功自动清脏）。
     * @param[out] o_dirty_pos 脏槽位号（按升序）
     * @return >=0 脏槽位数量（0=无）
     * @note 快照语义：返回扫描时刻的清单；常规用法是初始化后、开工作
     *       线程前调用，无并发
     */
    int32 take_dirty(std::vector<int32> &o_dirty_pos);

    /**
     * @brief 取数组容量（槽位总数，读进程本地镜像），未初始化为 0
     */
    FORCE_INLINE int32 size() const { return all_num; }

    /**
     * @brief 取当前可读数量（"已初始化"槽数）
     * @return 快照；并发下为近似值（首写/删除按写前/删前计数可能漂移，
     *         恢复时逐槽重建精确值）。头部在共享内存里，读进程取到同一份
     */
    FORCE_INLINE int32 readable_num() const
    {
      return (NULL == head) ? 0 : atomic_load32(&head->n_read);
    }

    /**
     * @brief 取已分配的最大索引位置
     * @return 最大索引，未写入过为 -1；只升不降，删最高位回退一位；
     *         push_back_mth 抢位即计入（可含在途未发布槽位）
     */
    FORCE_INLINE int32 max_index() const
    {
      return (NULL == head) ? -1 : atomic_load32(&head->max_pos);
    }

    /**
     * @brief 取只读遍历迭代器起点（首个可读项）
     * @return 指向首个可读项的迭代器；无可读项时与 end() 相等
     */
    rd_iterator begin() { return rd_iterator(this, 0); }

    /**
     * @brief 取从指定槽位起的只读遍历迭代器（断点续遍历用）
     * @param[in] from 起始槽位（<0 按 0；>=容量直接得 end，不再取快照）
     * @return 指向 from 起首个可读项的迭代器；无可读项时与 end() 相等
     */
    rd_iterator begin(int32 from);

    /** @brief 取只读遍历迭代器终点（哨兵，槽位号 = 容量） */
    rd_iterator end() { return rd_iterator(this); }

    // ==================== 控制管理接口（生命周期）====================

    /**
     * @brief 取格子数组的对齐要求：alignof(格子) = max(8, alignof(T))
     *        （控制字 64 位原子访问的前提），与 pool_fixed::data_align 同口径
     * @return 对齐字节数（2 的幂）
     */
    static constexpr size_t data_align()
    {
      return alignof(m_slot);
    }

    /**
     * @brief 计算指定槽数所需的格子区大小（纯格子数组，可给大）
     * @param[in] tnum 槽位数量
     * @return 格子区所需内存字节数
     */
    static constexpr int64 need_data_size(int32 tnum)
    {
      return (int64)sizeof(m_slot) * (int64)tnum;
    }

    /**
     * @brief 初始化：指定槽数，内部整块申请（new 路径，完全连续）
     *
     * [头部 | 对齐垫 | 格子数组] 一次 operator new 整块申请：头部居块首
     * （close 整块释放就认块首），格子数组垫齐随尾。头部备好、逐格复位
     * 完成后才置 state 放行。已初始化时静默返回 0，重复 init 须先
     * close()。
     *
     * @note 【严重】必须单线程调用，严禁并发：申请与立头期间无任何并发
     *       保护，并发 init 同一实例/同一目标内存会损坏结构且无法恢复
     *
     * @param[in] tnum 槽位数量
     * @return 0=成功（含重复调用静默成功）；LBERR_ARGV_WRONG=数量非法；
     *         LBERR_MEM_ALLOC_FAIL=内存申请失败
     */
    int32 init(int32 tnum);

    /**
     * @brief 初始化：挂接外部共享内存，描述头与格子区分两处传入
     *
     * mem_head 指向描述头（固定大小），mem_vec 指向格子区起点（纯格子
     * 数组，可给大）——两处互不要求连续。容量即 design_num，init 只校验
     * 格子区装得下设计容量。对齐：描述头按 alignof(vec_fixed_head)、
     * 格子区按 data_align() 校验。
     *
     * 写者挂接（is_wr=1，仅单进程，进程内可多线程写/删）依头部 state
     * 分流：
     * - 未初始化（首用，描述头区域须为清零的新页）：立头（登记容量、
     *   write_pid=本进程 pid——读者从放行第一刻起即可查写者存活）、逐格
     *   复位、最后置 state 放行
     * - 已初始化（写进程重启再挂）：design_num 须与头部记录一致，逐槽
     *   收拾在途残留并按终态重建可读数量/最大索引，恢复完成后 write_pid
     *   换成本进程 pid
     *
     * 读者挂接（is_wr=0，可多进程同时读）：须头部已立起（state=1）且
     * 容量一致；本实例不向共享内存写一个字节，写/删/追加接口仅写进程
     * 实例调用（不做运行时身份拦截，误用由使用方契约保证）。
     * 崩溃恢复语义：在途"待删除"回收为空闲；覆写在途置"已初始化+脏
     * 标记"且版本加 1（take_dirty 取清单供重写）；首写在途收成空闲
     * （版本保留），不进脏清单。
     *
     * @note 【严重】必须单线程调用，严禁并发：立头、逐格复位与崩溃恢复
     *       期间无任何并发保护；写者挂接与读者挂接也不可并发
     *
     * @param[in] mem_head 描述头指针（按 alignof(vec_fixed_head)=8 对齐校验）
     * @param[in] mem_vec 格子区首址（按 data_align() 对齐校验，错位返
     *            LBERR_ARGV_WRONG——控制字 64 位原子访问的前提）
     * @param[in] vec_mem_size 格子区字节数（只校验装得下设计容量，可给大）
     * @param[in] design_num 设计容量（即本数组槽数，挂接双方须一致）
     * @param[in] is_wr 1=写者挂接（首用立头或重启恢复）；0=读者只读挂接
     * @return 0=成功（含重复调用静默成功）；LBERR_ARGV_WRONG=指针为空/
     *         容量非法/未对齐/装不下/与头部记录不符/T 对齐超限（共享
     *         内存供给方只保证 64 对齐）；LBERR_OBJ_INIT_FAIL=读者挂接
     *         时头部尚未初始化
     */
    int32 init(vec_fixed_head *mem_head, void *mem_vec, int64 vec_mem_size,
               int32 design_num, int32 is_wr = 1);

    /**
     * @brief 关闭数组，释放资源（可重入可并行）
     *
     * 内部申请的整块内存释放；外部挂接：写者关闭＝销毁拆除（与
     * hashmap_expand close 同语义，用户裁定）——清零描述头（下次挂接
     * 即首用立头，格子区归供给方不代还）；读者关闭只解绑。销毁中途崩
     * 无待删除续删保证（无状态机）。并行收口：入口原子抢占解绑权（头部指针原子换出），
     * 唯一抢到者收尾释放，其余并发/重入调用者直接返回，不会二次释放。
     * @note 须保证关闭时无其他线程/进程在读/写/遍历（容器通用契约）；
     *       可并行仅指多个 close 调用之间
     */
    void close();

    vec_fixed() : head(NULL), all_num(0), min_hole_pos(0), pmem(NULL), is_writer(0) {}
    ~vec_fixed() { close(); }

    // 持有内存资源（整块申请或共享内存挂接），禁拷贝避免二次释放
    vec_fixed(const vec_fixed &) = delete;
    vec_fixed &operator=(const vec_fixed &) = delete;

  private:
    // ==================== 内部实现（私有成员与辅助函数）====================
    /** @brief 槽位类型别名：一格 = mem_rw_state（数据＋状态控制字） */
    using m_slot = mem_rw_state<T>;

    vec_fixed_head *head; ///< 描述头指针：内部申请=自申请整块块首；共享内存=外部供给的固定大小描述头
    int32 is_writer;      ///< 写者身份：1=写者挂接/内部申请（close 销毁拆除——清零描述头），0=只读挂接（close 只解绑）；沿 pool_fixed 先例
    int32 all_num;        ///< 容量镜像（进程本地）：热路径越界判断
    int32 min_hole_pos;   ///< 空洞下界（提示值）：尽力紧跟最低洞，不保证其下无洞（insert 报满有终审兜底）
    m_slot *pmem;         ///< 格子数组首地址：内部申请=整块内垫齐后格子段；共享内存=外部供给格子区

    /** @brief 内部申请整块的块首对齐要求：max(alignof(头部), alignof(格子))，块首达标则两段同时达标 */
    static constexpr size_t block_align()
    {
      return (alignof(vec_fixed_head) > data_align()) ? (size_t)alignof(vec_fixed_head)
                                                      : data_align();
    }

    /** @brief 内部申请整块内格子数组的偏移：头部之后按格子对齐垫齐 */
    static constexpr int64 buf_data_off()
    {
      return (int64)ALIGN_UP((int64)sizeof(vec_fixed_head), (int64)data_align());
    }

    /** @brief 计算内部申请整块所需字节数（头部+对齐垫+格子数组） */
    static constexpr int64 need_buf_size(int32 tnum)
    {
      return buf_data_off() + (int64)sizeof(m_slot) * (int64)tnum;
    }

    /**
     * @brief 挂接参数校验（共享内存 init 入口共用）：指针非空、容量合法、
     *        首址对齐、T 对齐不超限、格子区装得下
     * @param[in] pshm_head 描述头起点
     * @param[in] pshm_vec 格子区起点
     * @param[in] vec_mem_size 格子区内存大小
     * @param[in] design_num 设计容量
     * @param[out] o_tnum 容量（通过时 = design_num）
     * @return 0=通过；LBERR_ARGV_WRONG=指针空/容量非法/未对齐/T 对齐超限/装不下
     */
    static int32 check_shm_args(vec_fixed_head *pshm_head, void *pshm_vec,
                                int64 vec_mem_size, int32 design_num, int32 &o_tnum);

    /**
     * @brief 绑定本实例到描述头与格子区（init 各分支共用）
     * @param[in] h 描述头指针
     * @param[in] pm 格子数组首地址（对齐已由各路径保证）
     * @param[in] tnum 槽位数量（进程本地容量镜像）
     */
    void bind_vec(vec_fixed_head *h, m_slot *pm, int32 tnum);

    /**
     * @brief 原子下调空洞下界（_mth 组共用）
     *
     * 只降不升的 CAS 尽力维护：并发降界各记各的洞，最终留在最低者；
     * cand 不低于现界时不动作。下界是提示值，降漏/降晚只影响 insert
     * 快路径扫多远（终审兜底保正确性），故调用时序无要求。单线程组无
     * 并发者不走本函数。
     * @param[in] cand 空洞位
     */
    void shrink_hole_bound(int32 cand);

    /**
     * @brief 立起头部并逐格复位（内部申请与共享内存首用立头共用）
     *
     * 先清 state（立头中途崩溃，下次仍走立头重建，不会挂上半本残账）、
     * 复位锁、登记容量/归属/计数/写者 pid、逐格复位成空闲，最后置
     * state 放行（先备好格子再放行）。写者重启再挂不走本函数（改走
     * recover_mem 重建计数）。前提：bind_vec 已绑定。
     * @param[in] tnum 槽位数量
     * @param[in] is_inshm 1=共享内存挂接（close 只解绑），0=内部申请
     * @param[in] wr_pid 写者 pid：共享内存首用传本进程 pid；内部申请传 0
     */
    void format_new_vec(int32 tnum, int32 is_inshm, int64 wr_pid);

    /**
     * @brief 写者挂接共享内存时的内存恢复
     *
     * 逐槽收拾在途残留（单格 recover 场景）后按终态重建三个控制量：
     * - 可读数量 = "已初始化"槽数（含带脏标记的槽，它们可读）
     * - 最大索引 = 最高"已初始化"槽位：其上的槽收拾后必为空闲，追加位
     *   从最大索引+1 重发不踩活数据；重发位上旧版本不回退，新写版本
     *   必大于旧版本，轮询方版本单调
     * - 空洞下界 = 首个空闲槽（其下全是已初始化槽=无洞）——崩溃前的旧
     *   提示值不可信，按终态重立
     * 在途收拾：覆写在途（在写且已初始化）置"已初始化+脏标记"版本加 1
     * （take_dirty 取清单供重写去脏）；待删除在途回收为空闲（版本+1）；
     * 首写在途（在写未初始化）收成空闲（版本保留），不进脏清单——该次
     * 写从未发布过数据。
     * @param[in] pm 槽位数组首地址
     * @param[in] tnum 槽位总数
     */
    void recover_mem(m_slot *pm, int32 tnum);

    /** @brief 取迭代器扫描上界快照：头部最大索引 + 1（不含），O(1) */
    int32 snapshot_bound();
  };

  // ---- vec_fixed 类外定义（复杂实现，头文件内供各翻译单元实例化）----

  template <typename T>
  int32 vec_fixed<T>::take_dirty(std::vector<int32> &o_dirty_pos)
  {
    assert(NULL != head && atomic_load32(&head->state) == 1);

    o_dirty_pos.clear();
    for (int32 i = 0; i < all_num; i++)
    {
      if (pmem[i].is_dirty())
        o_dirty_pos.push_back(i);
    }
    return (int32)o_dirty_pos.size();
  }

  template <typename T>
  typename vec_fixed<T>::rd_iterator vec_fixed<T>::begin(int32 from)
  {
    if (unlikely(from < 0))
      from = 0;
    if (unlikely(from >= size()))
      return end();
    return rd_iterator(this, from);
  }

  template <typename T>
  int32 vec_fixed<T>::init(int32 tnum)
  {
    if (unlikely(tnum <= 0))
      return LBERR_ARGV_WRONG;
    if (unlikely(NULL != head))
      return 0;

    // 整块一次申请：[头部 | 对齐垫 | 格子数组]，块首按 block_align() 过对齐
    int64 bsize = need_buf_size(tnum);
    if (unlikely(bsize <= 0))
      return LBERR_ARGV_WRONG; // 数量与格子尺寸乘积溢出，按参数错误处理
    char *buf = static_cast<char *>(comm_utils::aligned_malloc((size_t)bsize, block_align()));
    if (unlikely(NULL == buf))
      return LBERR_MEM_ALLOC_FAIL;

    vec_fixed_head *h = new (buf) vec_fixed_head();
    bind_vec(h, reinterpret_cast<m_slot *>(buf + buf_data_off()), tnum);
    is_writer = 1;              // 内部申请即写者（close 整块释放）
    format_new_vec(tnum, 0, 0); // 内部申请无跨进程读者，写者 pid 记 0
    return 0;
  }

  template <typename T>
  int32 vec_fixed<T>::init(vec_fixed_head *mem_head, void *mem_vec, int64 vec_mem_size,
                           int32 design_num, int32 is_wr)
  {
    if (unlikely(NULL != head))
      return 0;
    int32 tnum = 0;
    int32 ret = check_shm_args(mem_head, mem_vec, vec_mem_size, design_num, tnum);
    if (unlikely(0 != ret))
      return ret;

    m_slot *pm = reinterpret_cast<m_slot *>(mem_vec);
    if (is_wr != 0)
    {
      if (atomic_load32(&mem_head->state) != 1)
      {
        // 首次使用：立头部 + 逐格复位（防御共享内存复用残留旧账）；
        // write_pid 在置 state 放行之前登记——读者从第一刻起即可查写者存活
        bind_vec(mem_head, pm, tnum);
        is_writer = 1;
        format_new_vec(tnum, 1, comm_utils::get_pid());
      }
      else
      {
        // 写进程重启再挂：容量须与头部记录一致；恢复完成后才换写者 pid
        // （恢复期间读者熔断死等用的还是已死的旧写者 pid）
        if (unlikely(mem_head->is_inshm != 1 || mem_head->n_all != tnum))
          return LBERR_ARGV_WRONG;
        bind_vec(mem_head, pm, tnum);
        is_writer = 1;
        mem_head->mlock.init();
        recover_mem(pm, mem_head->n_all);
        atomic_store64(&mem_head->write_pid, comm_utils::get_pid());
      }
    }
    else
    {
      // 只读挂接：不写共享内存一个字节，须头部已立起且容量与设计一致
      if (unlikely(atomic_load32(&mem_head->state) != 1))
        return LBERR_OBJ_INIT_FAIL;
      if (unlikely(mem_head->is_inshm != 1 || mem_head->n_all != tnum))
        return LBERR_ARGV_WRONG;
      bind_vec(mem_head, pm, tnum);
      is_writer = 0; // 只读挂接：close 只解绑不拆除
    }
    return 0;
  }

  template <typename T>
  void vec_fixed<T>::close()
  {
    // 原子抢占解绑权：并发 close 唯一者拿到旧头部，其余直接返回
    vec_fixed_head *th = atomic_exchange_ptr(&head, (vec_fixed_head *)NULL);
    if (unlikely(NULL == th))
      return;

    int32 t_new = (th->is_inshm == 0 ? 1 : 0); // 归属判别在头部 is_inshm（仅剩唯一收尾者在读，安全）
    int32 t_wr = is_writer;                    // 复位前留写者身份
    pmem = NULL;
    all_num = 0;
    min_hole_pos = 0;
    is_writer = 0;
    if (t_new == 1)
    {
      // 内部申请：整块连续头部居块首——按块对齐一次性释放
      comm_utils::aligned_free((void *)th);
      return;
    }
    if (likely(0 != t_wr))
    {
      // 写者关闭＝销毁拆除（与 hashmap_expand close 同语义，用户裁定）：
      // 先立牌 state=2（崩在 memset 前后任何点，下次挂接见 state!=1 即走
      // 首用立头防御性重建＝续删收尾），随后描述头整体清零（下次挂接即
      // 首用立头）；格子区归供给方不代还。读者关闭只解绑
      atomic_store32(&th->state, 2);
      std::memset((void *)th, 0, sizeof(vec_fixed_head));
    }
  }

  template <typename T>
  int32 vec_fixed<T>::check_shm_args(vec_fixed_head *pshm_head, void *pshm_vec,
                                     int64 vec_mem_size, int32 design_num, int32 &o_tnum)
  {
    if (unlikely(NULL == pshm_head || NULL == pshm_vec))
      return LBERR_ARGV_WRONG;
    if (unlikely(design_num <= 0))
      return LBERR_ARGV_WRONG; // 容量即 design_num，防零/负容量立头
    // 共享内存对齐契约：供给方只保证 64 对齐，超限拒绝
    if (unlikely((int64)alignof(T) > (int64)CACHE_ALIGN_SIZE))
      return LBERR_ARGV_WRONG;
    // 头内 int64/整址做原子访问，描述头错位不可挂
    if (unlikely(((uint64)(intptr_t)pshm_head & ((uint64)alignof(vec_fixed_head) - 1)) != 0))
      return LBERR_ARGV_WRONG;
    // 控制字做 64 位原子访问，格子错位会踩坏原子操作
    if (unlikely(((uint64)(intptr_t)pshm_vec & ((uint64)data_align() - 1)) != 0))
      return LBERR_ARGV_WRONG;
    if (unlikely(vec_mem_size < need_data_size(design_num)))
      return LBERR_ARGV_WRONG; // 格子区装不下设计容量（区可以给大）
    o_tnum = design_num;
    return 0;
  }

  template <typename T>
  void vec_fixed<T>::bind_vec(vec_fixed_head *h, m_slot *pm, int32 tnum)
  {
    head = h;
    pmem = pm;
    all_num = tnum;
    min_hole_pos = tnum; // 空洞下界初值=容量：全新账无洞（重挂分支由 recover_mem 重立）
  }

  template <typename T>
  void vec_fixed<T>::shrink_hole_bound(int32 cand)
  {
    int32 mh = atomic_load32(&min_hole_pos);
    while (mh > cand)
    {
      if (atomic_cas32(&min_hole_pos, &mh, cand))
        break;
    }
  }

  template <typename T>
  void vec_fixed<T>::format_new_vec(int32 tnum, int32 is_inshm, int64 wr_pid)
  {
    vec_fixed_head *h = head;
    atomic_store32(&h->state, 0); // 立头期间必为 0，格子备好后放行
    h->mlock.init();
    h->n_all = tnum;
    h->is_inshm = is_inshm;
    atomic_store32(&h->n_read, 0);
    atomic_store32(&h->max_pos, -1);
    atomic_store64(&h->write_pid, wr_pid);
    for (int32 i = 0; i < tnum; i++)
    {
      // reset 置 (版本 0, 空闲)；数据不初始化：读只认"已初始化"，首写前无人读它
      pmem[i].reset();
    }
    atomic_store32(&h->state, 1); // 格子备好后放行
  }

  template <typename T>
  void vec_fixed<T>::recover_mem(m_slot *pm, int32 tnum)
  {
    int32 tn = 0;
    int32 tmx = -1;
    int32 tfree = -1; // 首个空闲槽：其下全是已初始化槽=无洞，空洞下界重立依据
    for (int32 i = 0; i < tnum; i++)
    {
      pm[i].recover(); // 收拾该格在途残留，再按收拾后的终态统计
      if (pm[i].is_inited())
      {
        tn++;
        tmx = i;
      }
      else if (tfree < 0)
      {
        tfree = i;
      }
    }
    atomic_store32(&head->n_read, tn);
    atomic_store32(&head->max_pos, tmx);
    min_hole_pos = (tfree >= 0) ? tfree : tnum; // 空洞下界按终态重立（init 单线程契约，普通访问）
  }

  template <typename T>
  int32 vec_fixed<T>::snapshot_bound()
  {
    if (unlikely(NULL == head))
      return 0;
    int32 mp = atomic_load32(&head->max_pos);
    return (mp >= 0) ? mp + 1 : 0;
  }

} // namespace lb_common
