#pragma once

/**
 * @file vec_expand.h
 * @brief 动态扩容数组模块
 *
 * 可动态扩充容量的连续数组，只扩不缩（clear 清数据保容量）；扩展靠
 * 搬迁：向内存供给器（ALLOC 模板参数）要更大的新块，类在操作锁内按
 * 配方复制旧账、提交换块，旧块归还。增量 = min(当前容量,
 * max_expand_num)，摊销 O(1)；无容量上限，扩到供给器给不出内存为止。
 * _mth 组读写走头部自旋读写锁（读共享/写独占——块会搬迁故不能无锁），
 * 扩展临界区 expand_lock 串行化（锁序：expand_lock 外、m_lock 内）。
 * 【严重】init/clear/reserve（单线程版）严禁并发；close 可重入可并行。
 * 零拷贝指针在扩展后失效；不支持多进程共享内存读写（无读者挂接身份）。
 *
 * @note 使用细节见 docs/使用范式/哈希与数据结构.md
 */

#include "comm_errno.h"
#include "comm_sys.h"
#include "matomic.h"
#include "mlock.h"
#include "mem_rw_state.h"
#include "mutils.h"

#include <cstring>
#include <cstddef>
#include <cstdlib>
#include <new>
#include <utility>
#include <vector>

namespace lb_common
{
  /**
   * @brief 默认堆内存供给器（ALLOC 概念的参考实现）
   *
   * ALLOC 概念契约（供给器只管给块不碰旧块；复制与归还是类的事）：
   * - alloc(o_buf, bytes, align)：取块，块首址按 align 对齐经 o_buf 带回；
   *   返回实际供给字节数（≥bytes 为成功，供给方可给大，实际值由类记入
   *   头部 mem_size 作重挂互核），失败返 0 且 o_buf 置 NULL；绝不触碰/
   *   复制/释放任何既有块
   * - release(buf, bytes, align)：归还块（buf 为 NULL 时不动作）
   * - 对齐：返回块首址须按入参 align 对齐（类校验，错位视为供给失败）
   * - 不走 realloc：它搬迁时自作主张复制并释放旧块，与"类在操作锁内
   *   配方复制"互斥
   * 方法可为静态（无状态）或成员（带状态，如共享内存供给方自持池句柄）。
   * 堆实现是 malloc 单族：posix_memalign 给块、free 归还。
   */
  class vec_expand_alloc
  {
  public:
    /** @brief init 省略供给器时共用此无状态堆分配器 */
    static vec_expand_alloc &instance()
    {
      static vec_expand_alloc allocator;
      return allocator;
    }

    /** @brief 取块：posix_memalign 按对齐给块（对齐须 2 的幂且 ≥sizeof(void*)），实际供给=请求值，同族 free 归还 */
    static int64 alloc(void *&o_buf, int64 bytes, size_t align)
    {
      void *p = comm_utils::aligned_malloc(bytes, align);
      if (unlikely(nullptr == p))
      {
        o_buf = NULL;
        return 0;
      }
      o_buf = p;
      return bytes; // posix_memalign 恰好供给请求大小
    }

    /** @brief 归还块：free（与 posix_memalign 同族；bytes/align 是概念参数，堆 free 用不上） */
    static void release(void *buf, int64 bytes, size_t align)
    {
      (void)bytes;
      (void)align;
      if (NULL != buf)
        comm_utils::aligned_free(buf);
    }
  };

  /**
   * @brief 动态扩容数组头部结构（固定大小）
   *
   * 共享内存模式下由外部供给、位置固定不搬迁（close 销毁式收尾时清零）；内部申请
   * 模式下是本类单独申请的一小块、销毁才释放——两种模式下头内操作锁
   * 地址恒稳，扩展搬迁只换数据块。state 立头完成标记：!=1 首用立头
   * （头区域须为清零的新页），==1 重启恢复（mem_size 与传入块大小精确
   * 互核后收拾在途残留）。
   */
  struct vec_expand_head
  {
    atomic_rwlock m_lock; ///< 操作锁（自旋读写锁，写优先）：读接口持读端共享（读读并行），写接口与扩展提交段持写端独占；扩展时新读者挡在门外，读者流饿不死扩展
    int16 is_inshm;       ///< 是否使用共享内存：1=外部供给（close 只解绑），0=内部申请（close 释放数据块与头部小块）
    int16 state;          ///< 数组状态机（原子访问）：0=未立或已销毁；1=在用；2=待删除（close 销毁进行中——先立牌再还数据块清头，崩则挂接见 !=1 走首用重建＝续删收尾）
    int32 n_read;         ///< 当前可读数量（"已初始化"槽数）；_mth 组在操作锁内维护
    int32 max_pos;        ///< 已分配的最高槽位（追加位来源，删顶回退）；_mth 组在操作锁内维护
    int32 n_all;          ///< 当前容量：只在扩展提交段更新；重启恢复互核 fold(块大小) ≥ n_all
    int32 expand_max;     ///< 扩展增量封顶（增量 = min(当前容量, 本值)）；init 登记入头，重挂互核
    int64 mem_size;       ///< 当前数据块实际供给字节数（alloc 实返值/挂接传入值口径）：挂接双方精确互核，防两代内存混挂
  };

  /**
   * @brief 动态扩容数组类（连续、只扩不缩）
   *
   * 数据内存一整条连续不分段，扩展靠搬迁换块；格子协议（版本/删洞/脏
   * 恢复）由 mem_rw_state 状态字承载，多线程互斥由头部一把操作锁承担
   * （块会搬迁，无锁格子协议不可用）。声明顺序：单线程接口、_mth 接口、
   * 维护查询、控制管理，私有实现殿后。
   *
   * 限制：
   * - 数组项必须为平凡可复制类型；进共享内存另须对齐 ≤ CACHE_ALIGN_SIZE、
   *   不含进程私有指针/引用
   * - 零拷贝指针（get/get_ver）在下一次扩展后失效（同 std::vector 规则）；
   *   rd_iterator 持数据副本，扩展搬迁不使迭代器悬空
   * - 单线程组并发时必须改用 _mth 组（多线程下无锁路径是数据竞争）；
   *   位号复用同 vec_fixed（删顶回退给追加，删非顶留洞给 insert 复用）
   * - 共享内存重挂参数须与立头时一致（头部互核 mem_size、n_all 与
   *   增量封顶 expand_max）
   *
   * @note 【严重】init/clear/reserve（单线程版）必须单线程调用严禁并发
   *       （先 init 成功、后对外可见）；close 可重入可并行
   *
   * @tparam T 客户数据类型，必须为平凡可复制类型；进共享内存时另须对齐
   *           ≤ CACHE_ALIGN_SIZE、不含进程私有指针/引用
   * @tparam ALLOC 内存供给器（两方法 alloc/release，见 vec_expand_alloc
   *           的概念契约）；无状态供给器零开销，带状态供给器自持地址
   *           管理，本类不存任何共享内存地址
   */
  template <typename T, typename ALLOC = vec_expand_alloc>
  class vec_expand
  {
  public:
    /**
     * @brief 只读遍历迭代器（单线程/多线程均兼容）
     *
     * 内部持数据副本与槽位号，逐槽向宿主取数（read_mth 每次持操作锁，
     * 遍历期间并发扩展安全），只吐"已初始化"的可读项，不可读槽跳过。
     * 构造时对扫描上界取快照（头部最大索引 + 1），快照后新写入的槽与
     * 快照后扩展的区间不在本次遍历内。迭代器不持块地址（数据是副本），
     * 扩展搬迁不使迭代器悬空。begin() 从 0 起，begin(from) 从指定槽位
     * 起（断点续遍历）。
     *
     * @note 解引用与自增要求迭代器来自某数组的 begin()/end()；默认构造的迭代器不可解引用
     * @note 扫描尽与 end() 哨兵同为固定终点记号 END_MARK（与容量脱钩）：
     *       end() 缓存到循环外的惯用写法在并发扩容下亦能正常收尾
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

      /** @brief 取当前数据项所在槽位号（0 起）；扫描尽后为终点记号 END_MARK（非容量） */
      int32 pos() const { return cur_pos; }

      /**
       * @brief 前移到下一个可读项（前置自增）
       * @return 自增后的迭代器自身
       */
      rd_iterator &operator++()
      {
        if (unlikely(NULL == host || cur_pos == END_MARK))
          return *this; // 终点再自增是空操作：END_MARK+1 溢出成 int32 负值会把
                        // scan 拖进 2^31 次试读的安静近挂死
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
      friend class vec_expand;

      /** @brief 私有构造（起点用）：取宿主扫描上界快照，从 from 起扫描 */
      rd_iterator(vec_expand *thost, int32 from)
          : host(thost), scan_bound(thost->snapshot_bound())
      {
        scan(from);
      }

      /** @brief 私有构造（终点哨兵用）：格号置固定终点记号，不取快照不扫描（end() 反复调用零开销） */
      explicit rd_iterator(vec_expand *thost) : host(thost), scan_bound(0), cur_pos(END_MARK) {}

      /** @brief 从 from 起扫描首个可读项；扫描尽归位 END_MARK（与容量脱钩，对齐 end 哨兵） */
      void scan(int32 from)
      {
        cur_pos = from;
        while (cur_pos < scan_bound)
        {
          if (host->read_mth(item, cur_pos) == 0)
            return;
          cur_pos++; // 读失败（空闲/在途删除）：跳过该槽
        }
        cur_pos = END_MARK; // 扫描尽，归位 end（固定终点记号）
      }

      static constexpr int32 END_MARK = 0x7fffffff; ///< 终点记号：在容量硬顶 0x7ffffff0 与一切真实槽位之上，永不撞号；与容量脱钩，扩容不漂移

      vec_expand *host; ///< 宿主数组指针
      int32 scan_bound; ///< 扫描上界（构造时快照，不含）
      int32 cur_pos;    ///< 当前可读项槽位；扫描尽时为终点记号 END_MARK
      T item;           ///< 当前可读项数据副本
    };

  public:
    // ==================== 单线程读写接口（读写在同一线程）====================

    /**
     * @brief 单线程：按位置复制一份数据项
     *
     * 槽位须"已初始化"，契约内无并发者。并发场景改用 read_mth。
     * @param[out] o_val 复制出的数据项
     * @param[in] pos 槽位号 [0, size())
     * @return 0=成功；LBERR_ARGV_WRONG=越界；LBERR_OBJ_NOT_HAVE=槽空闲
     */
    FORCE_INLINE int32 read(T &o_val, int32 pos)
    {
      assert(NULL != head && atomic_load16(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return LBERR_ARGV_WRONG;

      return pmem[pos].read(o_val);
    }

    /**
     * @brief 单线程：按版本复制读（换了新版本才复制）
     *
     * 同 read 的契约；轮询语义：当前可读版本更大时复制数据、更新版本
     * 引用并返回 1，否则不复制返回 0。clear 清空后版本归零重新起步，
     * 跨 clear 的轮询须重新对账版本。并发场景改用 read_ver_mth。
     * @param[out] o_val 复制出的数据项（返回 1 时有效）
     * @param[in] pos 槽位号 [0, size())
     * @param[in,out] io_ver 版本引用：传入上次版本，返回 1 时更新
     * @return 1=有新版本，已复制并更新 io_ver；0=无新版本，未复制；
     *         越界/槽空闲同 read
     */
    FORCE_INLINE int32 read_ver(T &o_val, int32 pos, int64 &io_ver)
    {
      assert(NULL != head && atomic_load16(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return LBERR_ARGV_WRONG;

      return pmem[pos].read_ver(o_val, io_ver);
    }

    /**
     * @brief 单线程：按位置取数据项指针（零拷贝）
     *
     * 【失效契约】指针在下一次扩展（push_back/insert/reserve 触发搬迁）
     * 后失效——块搬家了，用前须确认没发生过扩展。并发场景不可用。
     * @param[out] o_buf 返回的数据项指针
     * @param[in] pos 槽位号 [0, size())
     * @return 0=成功；LBERR_ARGV_WRONG=越界；LBERR_OBJ_NOT_HAVE=槽空闲
     */
    FORCE_INLINE int32 get(T *&o_buf, int32 pos)
    {
      assert(NULL != head && atomic_load16(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return LBERR_ARGV_WRONG;

      return pmem[pos].get(o_buf);
    }

    /**
     * @brief 单线程：零拷贝按版本读（换了新版本才给指针）
     *
     * 同 get 的契约与失效规则；当前可读版本更大时更新版本引用、给出
     * 数据指针并返回 1，否则两者都不动返回 0。并发场景不可用。
     * @param[out] o_buf 返回的数据项指针（返回 1 时有效）
     * @param[in] pos 槽位号 [0, size())
     * @param[in,out] io_ver 版本引用：传入上次版本，返回 1 时更新
     * @return 1=有新版本，o_buf 与 io_ver 已更新；0=无新版本，两者都不动；
     *         越界/槽空闲同 get
     */
    FORCE_INLINE int32 get_ver(T *&o_buf, int32 pos, int64 &io_ver)
    {
      assert(NULL != head && atomic_load16(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return LBERR_ARGV_WRONG;

      return pmem[pos].get_ver(o_buf, io_ver);
    }

    /**
     * @brief 单线程：按位置写完整数据项（存在则覆盖，没有则插入）
     *
     * 槽位"空闲"或"已初始化"均可写（首次与覆盖同路），写完置"已初始
     * 化"（版本+1、清脏）。位号超出当前容量触发扩展：扩到恰好盖住该位
     * （中间区段留空闲格，insert 可复用）；扩不动（int32 顶）报满、供给
     * 器给不出内存报供给失败，结构与旧数据完好。负位号仍为参数错。
     * 并发场景改用 write_mth。
     * @param[in] val 完整数据项
     * @param[in] pos 槽位号，>=0（超出当前容量即触发扩展）
     * @return 0=成功；LBERR_ARGV_WRONG=负位号；LBERR_OBJ_IS_FULL=容量达
     *         int32 上限；LBERR_MEM_ALLOC_FAIL=扩展时供给器给不出内存
     */
    FORCE_INLINE int32 write(const T &val, int32 pos)
    {
      assert(NULL != head && atomic_load16(&head->state) == 1);
      if (unlikely(pos < 0))
        return LBERR_ARGV_WRONG;
      if (unlikely(pos >= 0x7ffffff0))
        return LBERR_OBJ_IS_FULL;

      if (unlikely(pos >= all_num))
      {
        int32 exp_num = next_cap(pos);
        if (exp_num < 0)
          return exp_num;
        int32 rc = grow_to(exp_num); // 超容量：扩到恰好盖住该位（单线程无锁直行）
        if (unlikely(rc != 0))
          return rc;
      }

      int32 rc = pmem[pos].write(val);
      if (rc == 1)
        head->n_read++; // 单线程契约：无并发者，计数走普通访问
      int32 omp = head->max_pos;
      if (omp < pos)
      {
        if (min_hole_pos > omp + 1)
          min_hole_pos = omp + 1; // 跳格缺口空闲格成洞须降界；连续追加同降偏保守无害（提示值）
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
      assert(NULL != head && atomic_load16(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return LBERR_ARGV_WRONG;

      return pmem[pos].update(std::forward<F>(modify));
    }

    /**
     * @brief 单线程：删除一个数据项
     *
     * 已初始化则收成空闲（版本+1，幂等）；删最高位槽时最大索引回退一位
     * （位号复用）。并发场景改用 remove_mth。
     * @param[in] pos 槽位号 [0, size())
     * @return true=本调用者成功删除；false=槽空闲或越界
     */
    FORCE_INLINE bool remove(int32 pos)
    {
      assert(NULL != head && atomic_load16(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return false;

      if (pmem[pos].remove())
      {
        head->n_read--; // 单线程契约：无并发者，计数走普通访问
        if (min_hole_pos > pos)
          min_hole_pos = pos; // 删除腾出的洞尽力降界（偏保守无害）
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
      assert(NULL != head && atomic_load16(&head->state) == 1);
      if (unlikely(pos < 0 || pos >= all_num))
        return false;

      if (pmem[pos].remove(o_val))
      {
        head->n_read--; // 单线程契约：无并发者，计数走普通访问
        if (min_hole_pos > pos)
          min_hole_pos = pos; // 删除腾出的洞尽力降界（同 remove）
        if (head->max_pos == pos)
          head->max_pos--;
        return true;
      }
      return false;
    }

    /**
     * @brief 单线程：追加写（满则无锁搬迁扩展）
     *
     * 追加位 = 最大索引 + 1：容量内直接写；容量满则触发扩展（增量 =
     * min(当前容量, max_expand_num)），搬迁在新块就位后进行。供给器给
     * 不出内存返回 LBERR_MEM_ALLOC_FAIL（结构与旧数据完好，可重试）。
     * 多线程改用 push_back_mth。
     * @param[in] val 完整数据项
     * @param[out] o_pos 成功时返回写入的槽位号（失败不改动）
     * @return 0=成功；LBERR_OBJ_IS_FULL=容量达 int32 上限；
     *         LBERR_MEM_ALLOC_FAIL=扩展时供给器给不出内存；其余同 write
     */
    FORCE_INLINE int32 push_back(const T &val, int32 &o_pos)
    {
      assert(NULL != head && atomic_load16(&head->state) == 1);

      int32 pos = head->max_pos + 1; // 单线程契约：普通访问，无并发推进者
      if (unlikely(pos >= all_num))
      {
        if (unlikely(all_num >= 0x7ffffff0))
          return LBERR_OBJ_IS_FULL; // 容量顶：扩不动（next_cap 饱和==当前容量），如实报满
        int32 exp_num = next_cap(0);
        if (exp_num < 0)
          return exp_num;
        int32 rc = grow_to(exp_num); // 满则扩展：搬迁复制后容量就位
        if (unlikely(rc != 0))
          return rc;
      }

      int32 rc = pmem[pos].write(val);
      if (rc == 1)
        head->n_read++; // 单线程契约：无并发者，计数走普通访问
      head->max_pos = pos;
      o_pos = pos;
      return 0;
    }

    /**
     * @brief 单线程：找空闲位插入（复用 remove 删出的空洞）
     *
     * 从空洞下界起在已分配范围内由低到高找空闲槽（下界为提示值，单线程
     * 契约下无并发者），只认空闲格、绝不覆盖已有数据；无洞转 push_back
     * 追加（含扩展）；追加位用尽（即将扩容）时先兜底扫快路径跳过的
     * [0, 下界)——有洞复用不白扩（"若有空洞必须能发现"由兜底段保证，
     * 下界只管快慢）。多线程改用 insert_mth。
     * @param[in] val 完整数据项
     * @param[out] o_pos 成功时返回写入的槽位号（失败不改动）
     * @return 0=成功；LBERR_OBJ_IS_FULL=容量达 int32 上限；
     *         LBERR_MEM_ALLOC_FAIL=追加扩展时供给器给不出内存；其余同 write
     */
    FORCE_INLINE int32 insert(const T &val, int32 &o_pos)
    {
      assert(NULL != head && atomic_load16(&head->state) == 1);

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
          head->n_read++;     // 单线程契约：无并发者，计数走普通访问
        min_hole_pos = i + 1; // [mh, i) 已核实非空闲：下界抬到 i+1
        o_pos = i;
        return 0;
      }
      min_hole_pos = mp + 1; // 快路径扫尽无洞：下界抬到 mp+1
      if (mp + 1 >= all_num)
      {
        // 追加位尽、即将扩容：兜底扫快路径跳过的 [0, mh)，有洞复用不白扩
        for (int32 i = 0; i < mh; i++)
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
      }
      return push_back(val, o_pos); // 无洞可复用：转追加（含扩展）
    }

    // ==================== 多线程读写接口（_mth 后缀，持头部读写锁：读共享/写独占）====================

    /**
     * @brief 多线程：按位置复制一份数据项
     *
     * 持头部读写锁读端（共享：多读者并行，扩展换块不可能插进在途读
     * 中间），锁内走单线程格接口。与 vec_fixed 的无锁读不同：本类数据
     * 块会搬迁，读必须持锁钉块。
     * @param[out] o_val 复制出的数据项
     * @param[in] pos 槽位号 [0, size())
     * @return 0=成功；LBERR_ARGV_WRONG=越界；LBERR_OBJ_NOT_HAVE=槽空闲
     */
    FORCE_INLINE int32 read_mth(T &o_val, int32 pos)
    {
      assert(NULL != head && atomic_load16(&head->state) == 1);
      head->m_lock.read_lock();
      if (unlikely(pos < 0 || pos >= all_num))
      {
        head->m_lock.read_unlock();
        return LBERR_ARGV_WRONG;
      }

      int32 rc = pmem[pos].read(o_val);
      head->m_lock.read_unlock();
      return rc;
    }

    /**
     * @brief 多线程：按版本复制读（换了新版本才复制）
     *
     * 同 read_mth 的持锁契约；轮询语义同单线程 read_ver。扩展搬迁保住
     * 每格版本号，跨扩展轮询单调；clear 清空后版本归零重新起步，跨
     * clear 的轮询须重新对账版本。
     * @param[out] o_val 复制出的数据项（返回 1 时有效）
     * @param[in] pos 槽位号 [0, size())
     * @param[in,out] io_ver 版本引用：传入上次版本，返回 1 时更新
     * @return 1=有新版本，已复制并更新 io_ver；0=无新版本，未复制；
     *         越界/槽空闲同 read_mth
     */
    FORCE_INLINE int32 read_ver_mth(T &o_val, int32 pos, int64 &io_ver)
    {
      assert(NULL != head && atomic_load16(&head->state) == 1);
      head->m_lock.read_lock();
      if (unlikely(pos < 0 || pos >= all_num))
      {
        head->m_lock.read_unlock();
        return LBERR_ARGV_WRONG;
      }

      int32 rc = pmem[pos].read_ver(o_val, io_ver);
      head->m_lock.read_unlock();
      return rc;
    }

    /**
     * @brief 多线程：按位置写完整数据项（存在则覆盖，没有则插入）
     *
     * 容量内整段持头部 m_lock 写端，锁内走单线程格写与原子字段访问。
     * 位号超出当前容量触发扩展：放锁走扩展临界区（grow_to_mth 锁内权威
     * 复查，他线程已扩够就直接用），扩完循环重试写入。失败口径同单线程
     * write：扩不动报满、供给器给不出内存报供给失败（结构与旧数据完
     * 好）；负位号为参数错。
     * @param[in] val 完整数据项
     * @param[in] pos 槽位号，>=0（超出当前容量即触发扩展）
     * @return 0=成功（首次与覆盖同路，版本已递增）；LBERR_ARGV_WRONG=
     *         负位号；LBERR_OBJ_IS_FULL=容量达 int32 上限；
     *         LBERR_MEM_ALLOC_FAIL=扩展时供给器给不出内存
     */
    FORCE_INLINE int32 write_mth(const T &val, int32 pos)
    {
      assert(NULL != head && atomic_load16(&head->state) == 1);
      if (unlikely(pos >= 0x7ffffff0))
        return LBERR_OBJ_IS_FULL; // 扩到盖住该位会越过 int32 容量顶
      if (unlikely(pos < 0))
        return LBERR_ARGV_WRONG;

      while (true)
      {
        head->m_lock.write_lock();
        if (likely(pos < all_num))
        {
          m_slot *ti = pmem + pos;
          int32 rc = ti->write(val); // 锁内单线程格写
          if (rc == 1)
            atomic_fetch_add32(&head->n_read, 1); // 写侧统一原子访问（查询接口无锁原子读）
          int32 omp = atomic_load32(&head->max_pos);
          if (omp < pos)
          {
            if (min_hole_pos > omp + 1)
              min_hole_pos = omp + 1; // 跳格成洞须降界（写锁内串行）
            atomic_store32(&head->max_pos, pos);
          }
          head->m_lock.write_unlock();
          return 0;
        }
        int32 exp_num = next_cap(pos);
        if (exp_num < 0)
        {
          head->m_lock.write_unlock();
          return exp_num;
        }
        head->m_lock.write_unlock();

        // 容量不足：扩到恰好盖住该位（扩成功或他人已扩都返回 0，循环重写）
        int32 rc = grow_to_mth(exp_num);
        if (unlikely(rc != 0))
          return rc;
      }
    }

    /**
     * @brief 多线程：按位置就地更新部分字段
     *
     * 整段持头部 m_lock 写端，锁内走单线程格更新（槽位须已初始化，空闲
     * 返回 LBERR_OBJ_NOT_HAVE）。
     * @param[in] pos 槽位号 [0, size())
     * @tparam F 形如 [](T &d){ d.field = v; }
     * @param[in] modify 就地修改的 lambda
     * @return 0=成功（已发布，版本+1）；LBERR_ARGV_WRONG=越界；
     *         LBERR_OBJ_NOT_HAVE=槽空闲
     */
    template <typename F>
    FORCE_INLINE int32 update_mth(int32 pos, F &&modify)
    {
      assert(NULL != head && atomic_load16(&head->state) == 1);
      head->m_lock.write_lock();
      if (unlikely(pos < 0 || pos >= all_num))
      {
        head->m_lock.write_unlock();
        return LBERR_ARGV_WRONG;
      }

      int32 rc = pmem[pos].update(std::forward<F>(modify));
      head->m_lock.write_unlock();
      return rc;
    }

    /**
     * @brief 多线程：删除指定槽位
     *
     * 整段持头部 m_lock 写端，锁内走单线程格删除。位号复用同单线程版
     * （删顶回退给追加）。
     * @param[in] pos 槽位号 [0, size())
     * @return true=本调用者成功删除（计数与最大索引回退随之落账）；
     *         false=槽空闲或越界
     */
    FORCE_INLINE bool remove_mth(int32 pos)
    {
      assert(NULL != head && atomic_load16(&head->state) == 1);
      head->m_lock.write_lock();
      if (unlikely(pos < 0 || pos >= all_num))
      {
        head->m_lock.write_unlock();
        return false;
      }

      bool ret = pmem[pos].remove(); // 锁内单线程格删除
      if (ret)
      {
        atomic_fetch_sub32(&head->n_read, 1); // 写侧统一原子访问（查询接口无锁原子读）
        if (min_hole_pos > pos)
          min_hole_pos = pos; // 删除腾出的洞尽力降界（写锁内串行）
        if (atomic_load32(&head->max_pos) == pos)
          atomic_store32(&head->max_pos, pos - 1);
      }
      head->m_lock.write_unlock();
      return ret;
    }

    /**
     * @brief 多线程：删除指定槽位并复制原值
     *
     * 同 remove_mth 的持锁契约；成功删除者删除前把槽内原值复制到 o_val
     * （锁内无并发者，原值即槽内现值）。
     * @param[out] o_val 删除前的原值（仅返回 true 时有效）
     * @param[in] pos 槽位号 [0, size())
     * @return true=本调用者成功删除，o_val 已复制原值；false=槽空闲或
     *         越界，o_val 不动
     */
    FORCE_INLINE bool remove_mth(T &o_val, int32 pos)
    {
      assert(NULL != head && atomic_load16(&head->state) == 1);
      head->m_lock.write_lock();
      if (unlikely(pos < 0 || pos >= all_num))
      {
        head->m_lock.write_unlock();
        return false;
      }

      bool ret = pmem[pos].remove(o_val); // 锁内单线程格删除并复制原值
      if (ret)
      {
        atomic_fetch_sub32(&head->n_read, 1); // 写侧统一原子访问（查询接口无锁原子读）
        if (min_hole_pos > pos)
          min_hole_pos = pos; // 删除腾出的洞尽力降界（同 remove_mth）
        if (atomic_load32(&head->max_pos) == pos)
          atomic_store32(&head->max_pos, pos - 1);
      }
      head->m_lock.write_unlock();
      return ret;
    }

    /**
     * @brief 多线程：追加写（满则走扩展临界区，扩完重试）
     *
     * 追加位 = 最大索引 + 1：容量内持锁直写；容量满则放锁走扩展临界区
     * （expand_lock 串行化扩展者，锁内权威复查容量，他线程已扩够就直接
     * 返回重试），扩展成功后循环重抢追加位。供给器给不出内存返回
     * LBERR_MEM_ALLOC_FAIL（结构与旧数据完好，可重试）。
     * @param[in] val 完整数据项
     * @param[out] o_pos 成功时返回写入的槽位号（失败不改动）
     * @return 0=成功；LBERR_OBJ_IS_FULL=容量达 int32 上限；
     *         LBERR_MEM_ALLOC_FAIL=扩展时供给器给不出内存
     */
    FORCE_INLINE int32 push_back_mth(const T &val, int32 &o_pos)
    {
      assert(NULL != head && atomic_load16(&head->state) == 1);
      while (true)
      {
        head->m_lock.write_lock();
        int32 pos = head->max_pos + 1;
        if (likely(pos < all_num))
        {
          m_slot *ti = pmem + pos;
          int32 rc = ti->write(val); // 锁内单线程格写
          if (rc == 1)
            atomic_fetch_add32(&head->n_read, 1); // 写侧统一原子访问（查询接口无锁原子读）
          atomic_store32(&head->max_pos, pos);
          o_pos = pos;
          head->m_lock.write_unlock();
          return 0;
        }
        if (unlikely(all_num >= 0x7ffffff0))
        {
          head->m_lock.write_unlock();
          return LBERR_OBJ_IS_FULL; // 容量顶：扩不动（next_cap 饱和==当前容量），如实报满防循环空转
        }
        int32 exp_num = next_cap(0);
        if (exp_num < 0)
        {
          head->m_lock.write_unlock();
          return exp_num;
        }
        head->m_lock.write_unlock();
        int32 rc = grow_to_mth(exp_num); // 想要的容量由锁内权威复查
        if (unlikely(rc != 0))
          return rc;
      }
    }

    /**
     * @brief 多线程：找空闲位插入（复用 remove_mth 删出的空洞）
     *
     * 持写端锁在已分配范围内从空洞下界起找空闲槽（下界为提示值，写端
     * 锁串行化全部维护点，锁内恒准），只认空闲格、绝不覆盖（锁内无并发
     * 必成功）；无洞放锁转 push_back_mth 追加（含扩展重试）；追加位用
     * 尽（即将扩容）时先兜底扫快路径跳过的 [0, 下界)——有洞复用不白扩。
     * 放锁后他线程新腾的洞本次扩容不复用（兜底是持锁时刻的快照）。
     * @param[in] val 完整数据项
     * @param[out] o_pos 成功时返回写入的槽位号（失败不改动）
     * @return 0=成功；LBERR_OBJ_IS_FULL=容量达 int32 上限；
     *         LBERR_MEM_ALLOC_FAIL=追加扩展时供给器给不出内存
     */
    FORCE_INLINE int32 insert_mth(const T &val, int32 &o_pos)
    {
      assert(NULL != head && atomic_load16(&head->state) == 1);
      head->m_lock.write_lock();
      // 快路径扫描起点 = 空洞下界（提示值；写锁内串行维护，恒准）
      int32 mp = head->max_pos;
      int32 mh = min_hole_pos;
      for (int32 i = mh; i <= mp; i++)
      {
        m_slot *ti = pmem + i;
        if (unlikely(!ti->is_free()))
          continue;
        int32 rc = ti->init(val); // 锁内无并发，只认空闲格必成功
        if (rc == 1)
          atomic_fetch_add32(&head->n_read, 1); // 写侧统一原子访问（查询接口无锁原子读）
        min_hole_pos = i + 1;                   // [mh, i) 已核实非空闲：下界抬到 i+1
        o_pos = i;
        head->m_lock.write_unlock();
        return 0;
      }
      min_hole_pos = mp + 1; // 快路径扫尽无洞：下界抬到 mp+1
      if (mp + 1 >= all_num)
      {
        // 追加位尽、即将扩容：兜底扫快路径跳过的 [0, mh)，有洞复用不白扩
        for (int32 i = 0; i < mh; i++)
        {
          m_slot *ti = pmem + i;
          if (unlikely(!ti->is_free()))
            continue;
          int32 rc = ti->init(val); // 锁内无并发，只认空闲格必成功
          if (rc == 1)
            atomic_fetch_add32(&head->n_read, 1); // 写侧统一原子访问（查询接口无锁原子读）
          min_hole_pos = i + 1;
          o_pos = i;
          head->m_lock.write_unlock();
          return 0;
        }
      }
      head->m_lock.write_unlock();
      return push_back_mth(val, o_pos); // 无洞可复用：转追加（含扩展重试）
    }

    // ==================== 维护与查询接口 ====================

    /** @brief 是否已成功 init 且未 close */
    FORCE_INLINE bool is_inited() const
    {
      return (NULL != head) && (atomic_load16(&head->state) == 1);
    }

    /**
     * @brief 取所有带脏标记的槽位位置（单线程维护接口）
     *
     * 崩溃恢复后调用：恢复时在途写槽被置"已初始化+脏标记"（数据已发布
     * 但不可信），本接口返回这些槽位供写者逐槽重写（重写成功自动清脏）。
     * @param[out] o_dirty_pos 脏槽位号（按升序）
     * @return >=0 脏槽位数量（0=无）
     * @note 快照语义：常规用法是初始化后、开工作线程前调用，无并发
     */
    int32 take_dirty(std::vector<int32> &o_dirty_pos);

    /**
     * @brief 取数组当前容量（已启用格子数，随扩展增长）
     * @return 槽位总数（头部 n_all 原子快照），未初始化为 0
     * @note 无锁走原子读，与扩展提交段的原子写两侧对齐（家族"无锁查询"
     *       口径）；热路径越界判界仍在锁内读本地 all_num
     */
    FORCE_INLINE int32 size() const
    {
      return (NULL == head) ? 0 : atomic_load32(&head->n_all);
    }

    /**
     * @brief 取当前可读数量（"已初始化"槽数）
     * @return 快照；无锁走原子读（查询接口不持锁，_mth 组在操作锁内
     *         原子维护）
     */
    FORCE_INLINE int32 readable_num() const
    {
      return (NULL == head) ? 0 : atomic_load32(&head->n_read);
    }

    /**
     * @brief 取已分配的最大索引位置
     * @return 最大索引，未写入过为 -1；删最高位回退一位（位号复用）；
     *         无锁走原子读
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

    /** @brief 取只读遍历迭代器终点（哨兵，格号 = 终点记号 END_MARK，与容量脱钩） */
    rd_iterator end() { return rd_iterator(this); }

    // ==================== 控制管理接口（生命周期）====================

    /**
     * @brief 取格子数组的对齐要求：max(8, alignof(T))（控制字 64 位原子
     *        访问的前提）
     * @return 对齐字节数（2 的幂）
     */
    static constexpr size_t data_align() { return alignof(m_slot); }

    /**
     * @brief 计算指定格子数所需的数据块大小（纯格子数组，可给大）
     * @param[in] num 格子数量
     * @return 数据块所需内存字节数
     */
    static constexpr int64 need_data_size(int32 num)
    {
      return (int64)sizeof(m_slot) * (int64)num;
    }

    /**
     * @brief 显式预扩：把容量扩到至少 num 格（单线程版，无锁直行）
     *
     * 把扩展停顿挪到空闲时刻，高峰路径只管写；num 不大于当前容量时无事
     * 发生返回 0；搬迁失败返回 LBERR_MEM_ALLOC_FAIL（结构与旧数据完好，
     * 可重试）。
     *
     * @note 【严重】单线程调用（无锁路径），多线程下用 reserve_mth
     *
     * @param[in] num 期望容量（格数）
     * @return 0=成功（含已够大）；LBERR_MEM_ALLOC_FAIL=供给器给不出内存
     */
    int32 reserve(int32 num);

    /**
     * @brief 显式预扩：把容量扩到至少 num 格（多线程版，走扩展临界区）
     *
     * 同 reserve 的语义，经扩展临界区（expand_lock 串行化扩展者、锁内
     * 权威复查容量），与并发读写线程安全共用。
     * @param[in] num 期望容量（格数）
     * @return 0=成功（含已够大）；LBERR_MEM_ALLOC_FAIL=供给器给不出内存
     */
    int32 reserve_mth(int32 num);

    /**
     * @brief 清空全部数据（容量不变）
     *
     * 持操作锁写端把 [0, 容量) 的格子全部复位成空闲，可读数量与最大索
     * 引原子归零——数据没了，容量保留（只扩不缩）。版本号随之归零：
     * clear 后新写从版本 1 重新起步，跨 clear 持旧版本号的 read_ver
     * 轮询方须重新对账版本（clear 属重建级操作）。与 _mth 组并发安全
     * （写端锁挡住在途读写）；单线程组接口不可与 clear 并发。
     * @return 0=成功
     */
    int32 clear();

    /**
     * @brief 初始化：指定初始容量，数据块经 ALLOC 供给（new 路径）
     *
     * 头部单独一小块一次申请（销毁才释放，头内操作锁地址恒稳）；数据块
     * （纯格子数组 init_num 格）经 ALLOC.alloc 取得。任一申请失败回滚
     * 已到手的部分。已初始化时静默返回 0，重复 init 须先 close()。
     *
     * @note 【严重】必须单线程调用，严禁并发：申请与立头期间无任何并发
     *       保护，并发 init 同一实例会损坏结构且无法恢复
     *
     * @param[in] init_num 初始容量（首笔扩展增量也从它起步；<=0 按 4 取）
     * @param[in] max_expand_num 单次扩展增量封顶（增量 = min(当前容量,
     *            本值)；容量翻倍增长、单次封顶）
     * @param[in] ia 数据块供给器，须非空且有效至 close 完成
     * @return 0=成功（含重复调用静默成功）；LBERR_ARGV_WRONG=封顶值非法；
     *         LBERR_MEM_ALLOC_FAIL=内存申请失败
     */
    int32 init(int32 init_num, int32 max_expand_num, ALLOC *ia = &vec_expand_alloc::instance());

    /**
     * @brief 初始化：挂接外部共享内存，描述头与数据块分两处传入
     *
     * mem_head 指向描述头（固定大小，位置固定不搬迁），mem_vec 指向
     * 数据块（纯格子数组，可给大）——两处互不要求连续。初始容量即
     * init_num。对齐契约：描述头按 alignof(vec_expand_head)、数据块按
     * data_align() 校验；对齐不得超过 CACHE_ALIGN_SIZE（共享内存供给方
     * 只保证 64 对齐）。
     *
     * 首次使用（state!=1，头区域须为清零的新页）：立起头部（容量、
     * 供给块大小、计数清零、归属）、逐格复位 [0, init_num)、最后置
     * state 放行。
     * 重启恢复（state==1）：mem_vec 须传供给方账上的当前块（扩展搬过
     * 家，当前块地址只有供给方知道）；mem_size 与本次传入块大小精确互
     * 核、增量封顶与头部记录一致、容量与块大小自洽后绑定，复位操作锁、
     * 逐格收拾在途残留并按终态重建可读数量/最大索引/空洞下界。参数
     * （init_num/max_expand_num）须与立头时一致（增量封顶已记入头部
     * expand_max，重挂互核）。
     *
     * @note 【严重】必须单线程调用，严禁并发：立头、逐格复位与崩溃恢复
     *       期间无任何并发保护
     *
     * @param[in] mem_head 描述头指针（按 alignof(vec_expand_head) 对齐校验）
     * @param[in] mem_vec 数据块首址：供给方账上的当前数据块（按
     *            max(8, alignof(T)) 对齐校验）
     * @param[in] vec_mem_size 数据块字节数：恢复挂接时与头部 mem_size
     *            精确互核；首用只校验装得下 init_num（可给大）
     * @param[in] init_num 初始容量（首用立头用，<=0 按 4 取；恢复挂接仅
     *            作参数合法性检查）
     * @param[in] max_expand_num 单次扩展增量封顶（须与立头时一致）
     * @param[in] ia 数据块供给器，须非空且有效至 close 完成
     * @return 0=成功（含重复调用静默成功）；LBERR_ARGV_WRONG=指针为空/
     *         数量非法/未对齐/块装不下初始容量/供给块大小或增量封顶与
     *         头部记录不符/T 对齐超限；LBERR_OBJ_INIT_FAIL=不会出现
     *         （无读者挂接身份）
     */
    int32 init(vec_expand_head *mem_head, void *mem_vec, int64 vec_mem_size,
               int32 init_num, int32 max_expand_num, ALLOC *ia = &vec_expand_alloc::instance());

    /**
     * @brief 关闭数组，释放资源（可重入可并行）
     *
     * 内部申请：数据块经 ALLOC 归还、头部小块销毁；外部共享内存：描述
     * 头与数据块都归供给方；共享内存关闭＝销毁式收尾（与 hashmap_expand
     * close 同语义，用户裁定）：数据块经供给器归还、描述头清零（下次挂
     * 接即首用立头）。销毁中途崩无待删除续删保证（无状态机）。并行收口：入口原子抢占解绑权，唯一抢到者收尾释放，其余并发/
     * 重入调用者直接返回。
     * @note 须保证关闭时无其他线程在读/写/遍历（容器通用契约）；
     *       可并行仅指多个 close 调用之间
     */
    void close();

    vec_expand()
        : allocator(nullptr), head(NULL), all_num(0), min_hole_pos(0), pmem(NULL) {}
    ~vec_expand() { close(); }

    // 描述头与数据块地址为实例私有绑定，禁拷贝
    vec_expand(const vec_expand &) = delete;
    vec_expand &operator=(const vec_expand &) = delete;

  private:
    // ==================== 内部实现（私有成员与辅助函数）====================
    /** @brief 槽位类型别名：一格 = mem_rw_state（数据＋状态控制字） */
    using m_slot = mem_rw_state<T>;

    ALLOC *allocator;      ///< 当前数组借还数据块使用的供给器
    vec_expand_head *head; ///< 描述头指针：堆=本类申请的永久小块（销毁才释放）；共享内存=外部供给的固定位置描述头
    int32 all_num;         ///< 容量记录（进程本地）：热路径越界判界读它（不碰共享头缓存行）；只在 init 与扩展临界区变化
    int32 min_hole_pos;    ///< 空洞下界（提示值）：尽力紧跟最低洞；写端锁/单线程契约下串行维护恒准，扩容边界先兜底扫跳过段
    m_slot *pmem;          ///< 当前格子区基址：ALLOC 供给的当前数据块（共享内存=供给方账上的当前块）；扩展提交段在操作锁内更换
    cmutex expand_lock;    ///< 扩展锁（进程本地）：串行化扩展者；锁序恒为 expand_lock 外、m_lock 内；扩展中申请内存不挡读写

    /** @brief 取本次扩展增量：min(当前容量, 封顶值)——容量翻倍增长、单次增量封顶 */
    FORCE_INLINE int32 grow_inc() const
    {
      return (all_num < head->expand_max) ? all_num : head->expand_max;
    }

    /**
     * @brief 取自动扩展的目标容量（带需求与余量，饱和防溢出）
     *
     * 翻倍目标（当前容量+增量，饱和到容量硬顶 0x7ffffff0）与需求目标
     * （need_pos+8 格余量）取大——write(pos) 扩一次即盖住该位还留追加
     * 余量，push 系传 0 走纯翻倍。容量是 int32，饱和截断防溢出加法。
     * @param[in] need_pos 需求位号
     * @return 目标容量（饱和到硬顶时 == 当前容量，调用方须判容量顶自行
     *         报满）；LBERR_OBJ_IS_FULL=need_pos 越过硬顶余量
     */
    int32 next_cap(int32 need_pos = 0) const;

    /**
     * @brief 挂接参数校验（共享内存 init 入口）：指针非空、数量合法、
     *        首址对齐、T 对齐不超限、块装得下初始容量
     * @param[in] pshm_head 描述头起点
     * @param[in] pshm_vec 数据块起点
     * @param[in] vec_mem_size 数据块内存大小
     * @param[in] init_num 初始容量
     * @param[in] max_expand_num 扩展增量封顶
     * @return 0=通过；LBERR_ARGV_WRONG=指针空/数量非法/未对齐/T 对齐超限/装不下
     */
    static int32 check_shm_args(vec_expand_head *pshm_head, void *pshm_vec,
                                int64 vec_mem_size, int32 init_num, int32 max_expand_num);

    /**
     * @brief 绑定本实例到描述头与数据块（init 各分支共用）
     * @param[in] h 描述头指针
     * @param[in] pm 格子数组首地址（对齐已由各路径校验）
     * @param[in] tnum 格子数量（进程本地容量记录）
     */
    void bind_vec(vec_expand_head *h, m_slot *pm, int32 tnum);

    /**
     * @brief 立起头部并逐格复位（内部申请与共享内存首用立头共用）
     *
     * 先清 state（立头中途崩溃，下次仍走立头重建，不会挂上半本残账）、
     * 复位操作锁、登记归属/容量/供给块大小/增量封顶、计数清零，逐格复位
     * [0, tnum)，最后置 state 放行。前提：bind_vec 已绑定。
     * @param[in] tnum 初始容量
     * @param[in] is_inshm 1=共享内存供给（close 只解绑），0=内部申请
     * @param[in] mem_bytes 数据块供给字节数（记入头部 mem_size 供互核）
     * @param[in] exp_max 扩展增量封顶（记入头部 expand_max，重挂互核）
     */
    void format_new_vec(int32 tnum, int32 is_inshm, int64 mem_bytes, int32 exp_max);

    /**
     * @brief 写者挂接共享内存时的内存恢复（同 vec_fixed）
     *
     * 逐槽收拾在途残留后按终态重建可读数量/最大索引/空洞下界（空洞下界
     * = 首个空闲槽，崩溃前的旧提示值不可信按终态重立）。容量不动——
     * 扩展半途崩溃时未发布的新增区间算未启用（n_all 未推进），下次扩展
     * 重新备格。
     */
    void recover_mem();

    /** @brief 供给块首址对齐校验：控制字 64 位原子访问的前提，错位视同供给失败 */
    static bool buf_aligned(const void *buf)
    {
      return (((uint64)(intptr_t)buf & ((uint64)data_align() - 1)) == 0);
    }

    /**
     * @brief 搬迁复制（扩展提交段专用）：数据前缀 [0, max_pos+1) 整格
     *        memcpy（SIMD 全速）；空闲尾部只搬每格控制字（版本号单调
     *        不破，数据不搬）
     * @param[in] dst 新块格子区首址
     * @param[in] src 旧块格子区首址（搬迁后将归还，搬完不再碰）
     */
    void copy_expand(m_slot *dst, const m_slot *src);

    /**
     * @brief 扩容到 new_cap（单线程路径，无锁直行）：供给器给新块（旧块
     *        原封未动）、配方复制旧账、复位新增区间、换基址记容量、
     *        归还旧块
     * @param[in] new_cap 新容量（须大于当前容量）
     * @return 0=成功；LBERR_OBJ_IS_FULL=容量已达 int32 上限（next_cap
     *         饱和后==当前容量）；LBERR_MEM_ALLOC_FAIL=供给器给不出
     *         内存或供给块错位（失败一切未动，结构完好可重试）
     */
    int32 grow_to(int32 new_cap);

    /**
     * @brief 扩容到至少 want（多线程路径，扩展临界区；锁序恒为
     *        expand_lock 外、m_lock 内）
     *
     * expand_lock 内权威复查容量（容量只在 init 与本临界区变化，他线程
     * 已扩够就返回，调用方重试）；供给器给块在 m_lock 外（申请慢与失败
     * 都不挡读写，新段复位也在锁外——发布前水位之外无人可及）；m_lock
     * 内按配方复制旧账（防在途写撕裂拷贝）、换基址记容量（唯一发布点）、
     * 解锁后归还旧块（无锁无等待者，安全）。
     * @param[in] want 期望容量（锁内权威复查，已够则直接成功）
     * @return 0=成功（含已够大）；LBERR_MEM_ALLOC_FAIL=供给器给不出内存
     *         或供给块错位（旧块原封未动，结构完好可重试）
     */
    int32 grow_to_mth(int32 want);

    /** @brief 取迭代器扫描上界快照：头部最大索引 + 1（不含，无锁原子读） */
    int32 snapshot_bound();
  };

  // ---- vec_expand 类外定义（复杂实现，头文件内供各翻译单元实例化）----

  template <typename T, typename ALLOC>
  int32 vec_expand<T, ALLOC>::take_dirty(std::vector<int32> &o_dirty_pos)
  {
    assert(NULL != head && atomic_load16(&head->state) == 1);

    o_dirty_pos.clear();
    for (int32 i = 0; i < all_num; i++)
    {
      if (pmem[i].is_dirty())
        o_dirty_pos.push_back(i);
    }
    return (int32)o_dirty_pos.size();
  }

  template <typename T, typename ALLOC>
  typename vec_expand<T, ALLOC>::rd_iterator vec_expand<T, ALLOC>::begin(int32 from)
  {
    if (unlikely(from < 0))
      from = 0;
    if (unlikely(from >= size()))
      return end();
    return rd_iterator(this, from);
  }

  template <typename T, typename ALLOC>
  int32 vec_expand<T, ALLOC>::reserve(int32 num)
  {
    assert(NULL != head && atomic_load16(&head->state) == 1);
    if (unlikely(num <= all_num))
      return 0;
    return grow_to(num);
  }

  template <typename T, typename ALLOC>
  int32 vec_expand<T, ALLOC>::reserve_mth(int32 num)
  {
    assert(NULL != head && atomic_load16(&head->state) == 1);
    if (unlikely(num <= all_num))
      return 0;
    return grow_to_mth(num);
  }

  template <typename T, typename ALLOC>
  int32 vec_expand<T, ALLOC>::clear()
  {
    assert(NULL != head && atomic_load16(&head->state) == 1);

    head->m_lock.write_lock();
    for (int32 i = 0; i < all_num; i++)
      pmem[i].reset(); // 复位控制字 (版本 0, 空闲)
    atomic_store32(&head->n_read, 0);
    atomic_store32(&head->max_pos, -1);
    min_hole_pos = all_num; // 全格复位成空闲且最大索引归 -1：无空洞
    head->m_lock.write_unlock();
    return 0;
  }

  template <typename T, typename ALLOC>
  int32 vec_expand<T, ALLOC>::init(int32 init_num, int32 max_expand_num, ALLOC *ia)
  {
    if (unlikely(NULL != head))
      return 0; // 已绑定静默返回（家族口径：入口第一步）
    if (unlikely(ia == nullptr))
      return LBERR_ARGV_WRONG;
    if (unlikely(max_expand_num <= 0))
      return LBERR_ARGV_WRONG;
    if (init_num <= 0)
      init_num = 4;

    // 头部永久小块：一次申请、销毁（close）才释放，地址恒稳
    vec_expand_head *h = static_cast<vec_expand_head *>(
        comm_utils::aligned_malloc(sizeof(vec_expand_head), alignof(vec_expand_head)));
    if (unlikely(NULL == h))
      return LBERR_MEM_ALLOC_FAIL;

    // 初始数据块经供给器（实返实际供给值，≥请求为成功）
    int64 bytes = need_data_size(init_num);
    void *buf = NULL;
    int64 real = ia->alloc(buf, bytes, data_align());
    if (unlikely(real < bytes))
    {
      comm_utils::aligned_free((void *)h);
      return LBERR_MEM_ALLOC_FAIL;
    }
    if (unlikely(!buf_aligned(buf)))
    {
      // 供给块错位：按供给失败处理
      ia->release(buf, real, data_align());
      comm_utils::aligned_free((void *)h);
      return LBERR_MEM_ALLOC_FAIL;
    }

    bind_vec(h, static_cast<m_slot *>(buf), init_num);
    format_new_vec(init_num, 0, real, max_expand_num); // 归属内部申请，供给值=实返字节
    allocator = ia;
    return 0;
  }

  template <typename T, typename ALLOC>
  int32 vec_expand<T, ALLOC>::init(vec_expand_head *mem_head, void *mem_vec, int64 vec_mem_size,
                                   int32 init_num, int32 max_expand_num, ALLOC *ia)
  {
    if (unlikely(NULL != head))
      return 0;
    if (unlikely(ia == nullptr))
      return LBERR_ARGV_WRONG;
    if (init_num <= 0)
      init_num = 4;
    int32 ret = check_shm_args(mem_head, mem_vec, vec_mem_size, init_num, max_expand_num);
    if (unlikely(0 != ret))
      return ret;

    if (atomic_load16(&mem_head->state) == 1)
    {
      // 重启恢复：供给块大小精确互核（防两代内存混挂）＋容量与块自洽
      if (unlikely(mem_head->is_inshm != 1))
        return LBERR_ARGV_WRONG;
      if (unlikely(mem_head->mem_size != vec_mem_size))
        return LBERR_ARGV_WRONG;
      if (unlikely(mem_head->expand_max != max_expand_num))
        return LBERR_ARGV_WRONG; // 增量封顶已记头部，重挂须与立头一致
      if (unlikely((int64)mem_head->n_all > vec_mem_size / (int64)sizeof(m_slot)))
        return LBERR_ARGV_WRONG;
      mem_head->m_lock.init(); // 复位崩溃可能残留持锁的操作锁（init 单线程，复位安全）
      bind_vec(mem_head, static_cast<m_slot *>(mem_vec), mem_head->n_all);
      recover_mem(); // 逐格收拾在途残留，按终态重建计数
    }
    else
    {
      // 首次使用：立头部 + 逐格复位（防御共享内存复用残留旧账，首用要求头区域为清零的新页）
      bind_vec(mem_head, static_cast<m_slot *>(mem_vec), init_num);
      format_new_vec(init_num, 1, vec_mem_size, max_expand_num); // 供给值=传入块大小
    }
    allocator = ia;
    return 0;
  }

  template <typename T, typename ALLOC>
  void vec_expand<T, ALLOC>::close()
  {
    // 原子抢占解绑权：并发 close 唯一者拿到旧头部，其余直接返回
    vec_expand_head *th = atomic_exchange_ptr(&head, (vec_expand_head *)NULL);
    if (unlikely(NULL == th))
      return;

    ALLOC *ia = allocator;
    allocator = nullptr;
    m_slot *tdat = pmem; // 唯一收尾者独取数据块指针（head 已换出，无并发收尾者）
    pmem = NULL;
    all_num = 0;
    min_hole_pos = 0;
    if (th->is_inshm == 0)
    {
      // 内部申请：数据块经供给器归还（大小=头部记的实际供给值）；头部小块销毁
      if (NULL != tdat)
        ia->release((void *)tdat, th->mem_size, data_align());
      comm_utils::aligned_free((void *)th);
      return;
    }
    // 共享内存：销毁式收尾（与 hashmap_expand close 同语义，用户裁定）——
    // 先立牌 state=2，再还数据块（按头部记的实际供给值）、描述头清零。
    // 崩在立牌后任何点：下次挂接见 state!=1 走首用立头＝续删收尾（账上
    // 还有旧块则随新表重建复用——供给方记账不丢块；已还则挂新块）
    atomic_store16(&th->state, 2);
    if (NULL != tdat)
      ia->release((void *)tdat, th->mem_size, data_align());
    std::memset((void *)th, 0, sizeof(vec_expand_head));
  }

  template <typename T, typename ALLOC>
  int32 vec_expand<T, ALLOC>::next_cap(int32 need_pos) const
  {
    if (need_pos > 0x7ffffff0 - 8)
      return LBERR_OBJ_IS_FULL;
    int32 inc = grow_inc();
    int32 next = (all_num < 0x7ffffff0 - inc) ? all_num + inc : 0x7ffffff0;
    int32 needed = need_pos + 8;
    return next > needed ? next : needed;
  }

  template <typename T, typename ALLOC>
  int32 vec_expand<T, ALLOC>::check_shm_args(vec_expand_head *pshm_head, void *pshm_vec,
                                             int64 vec_mem_size, int32 init_num, int32 max_expand_num)
  {
    if (unlikely(NULL == pshm_head || NULL == pshm_vec))
      return LBERR_ARGV_WRONG;
    if (unlikely(init_num <= 0 || max_expand_num <= 0))
      return LBERR_ARGV_WRONG; // 防零容量/零增量立头
    // 共享内存对齐契约：对齐超限拒绝
    if (unlikely((int64)alignof(T) > (int64)CACHE_ALIGN_SIZE))
      return LBERR_ARGV_WRONG;
    // 头内 int64/整址做原子访问，描述头错位不可挂
    if (unlikely(((uint64)(intptr_t)pshm_head & ((uint64)alignof(vec_expand_head) - 1)) != 0))
      return LBERR_ARGV_WRONG;
    // 控制字做 64 位原子访问，格子错位会踩坏原子操作
    if (unlikely(!buf_aligned(pshm_vec)))
      return LBERR_ARGV_WRONG;
    if (unlikely(vec_mem_size < need_data_size(init_num)))
      return LBERR_ARGV_WRONG; // 块装不下初始容量（可以给大）
    return 0;
  }

  template <typename T, typename ALLOC>
  void vec_expand<T, ALLOC>::bind_vec(vec_expand_head *h, m_slot *pm, int32 tnum)
  {
    head = h;
    pmem = pm;
    all_num = tnum;
    min_hole_pos = tnum; // 空洞下界初值=容量：全新账无洞（重挂分支由 recover_mem 重立）
  }

  template <typename T, typename ALLOC>
  void vec_expand<T, ALLOC>::format_new_vec(int32 tnum, int32 is_inshm, int64 mem_bytes, int32 exp_max)
  {
    vec_expand_head *h = head;
    atomic_store16(&h->state, 0); // 立头期间必为 0，格子备好后放行
    h->m_lock.init();
    h->is_inshm = is_inshm;
    h->n_all = tnum;
    h->expand_max = exp_max;
    h->mem_size = mem_bytes;
    atomic_store32(&h->n_read, 0);
    atomic_store32(&h->max_pos, -1);
    for (int32 i = 0; i < tnum; i++)
    {
      pmem[i].reset();
    }
    atomic_store16(&h->state, 1); // 格子备好后放行
  }

  template <typename T, typename ALLOC>
  void vec_expand<T, ALLOC>::recover_mem()
  {
    int32 tn = 0;
    int32 tmx = -1;
    int32 tfree = -1; // 首个空闲槽：其下全是已初始化槽=无洞，空洞下界重立依据
    for (int32 i = 0; i < all_num; i++)
    {
      pmem[i].recover(); // 收拾该格在途残留，再按收拾后的终态统计
      if (pmem[i].is_inited())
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
    min_hole_pos = (tfree >= 0) ? tfree : all_num; // 空洞下界按终态重立（init 单线程契约，普通访问）
  }

  template <typename T, typename ALLOC>
  void vec_expand<T, ALLOC>::copy_expand(m_slot *dst, const m_slot *src)
  {
    int32 used = head->max_pos + 1; // 数据前缀（最高已分配位在内）
    if (likely(used > 0))
      memcpy((void *)dst, (const void *)src, (size_t)used * sizeof(m_slot));
    for (int32 i = used; i < all_num; i++)
      dst[i].copy_ver(src[i]); // 空闲尾部只搬控制字（版本号）
  }

  template <typename T, typename ALLOC>
  int32 vec_expand<T, ALLOC>::grow_to(int32 new_cap)
  {
    if (unlikely(new_cap <= all_num))
      return 0; // 扩不动：int32 顶饱和时 next_cap()==当前容量
    int64 new_bytes = need_data_size(new_cap);

    // 供给器给新块（契约：不碰旧块；实返实际供给值，失败一切未动可重试）
    void *nbuf = NULL;
    int64 real = allocator->alloc(nbuf, new_bytes, data_align());
    if (unlikely(real < new_bytes))
      return LBERR_MEM_ALLOC_FAIL;
    if (unlikely(!buf_aligned(nbuf)))
    {
      allocator->release(nbuf, real, data_align()); // 新块错位：归还新块，按供给失败处理（旧块未动）
      return LBERR_MEM_ALLOC_FAIL;
    }

    m_slot *ob = pmem; // 旧块
    m_slot *nb = static_cast<m_slot *>(nbuf);
    copy_expand(nb, ob); // 搬迁配方：旧账搬到新块
    for (int32 i = all_num; i < new_cap; i++)
      nb[i].reset();                                         // 新增区间逐格复位（原水位之外，无人碰过）
    allocator->release((void *)ob, head->mem_size, data_align()); // 旧块归还（此刻 mem_size 仍旧值）

    pmem = nb;
    all_num = new_cap;
    atomic_store32(&head->n_all, new_cap); // 写侧原子访问（与 size() 查询口径对齐）
    head->mem_size = real;                 // 供给值口径：实返字节（可大于请求）
    return 0;
  }

  template <typename T, typename ALLOC>
  int32 vec_expand<T, ALLOC>::grow_to_mth(int32 want)
  {
    expand_lock.lock();
    if (unlikely(all_num >= want)) // 权威复查：容量只在 init 与 expand_lock 内变化
    {
      expand_lock.unlock();
      return 0;
    }
    int64 new_bytes = need_data_size(want);

    // 供给器给新块（m_lock 外，慢与失败不挡读写；契约：不碰旧块）
    void *nbuf = NULL;
    int64 real = allocator->alloc(nbuf, new_bytes, data_align());
    if (unlikely(real < new_bytes))
    {
      expand_lock.unlock();
      return LBERR_MEM_ALLOC_FAIL;
    }
    if (unlikely(!buf_aligned(nbuf)))
    {
      allocator->release(nbuf, real, data_align()); // 新块错位：归还新块，按供给失败处理（旧块未动）
      expand_lock.unlock();
      return LBERR_MEM_ALLOC_FAIL;
    }

    m_slot *ob = pmem;                // 旧块
    int64 old_bytes = head->mem_size; // 旧块实际供给值（提交后 mem_size 换新值，先留存）
    m_slot *nb = static_cast<m_slot *>(nbuf);
    for (int32 i = all_num; i < want; i++)
      nb[i].reset();           // 新增区间逐格复位（原水位之外无人可及：读者判界用旧容量，他扩展者被 expand_lock 挡）
    head->m_lock.write_lock(); // 锁内复制+提交：挡住在途读写（防撕裂拷贝）
    copy_expand(nb, ob);       // 搬迁配方：旧账搬到新块
    pmem = nb;
    all_num = want;
    atomic_store32(&head->n_all, want); // 写侧统一原子访问（size() 无锁原子读）
    head->mem_size = real;              // 供给值口径：实返字节（可大于请求）
    head->m_lock.write_unlock();

    allocator->release((void *)ob, old_bytes, data_align()); // 旧块无锁无等待者，安全归还
    expand_lock.unlock();
    return 0;
  }

  template <typename T, typename ALLOC>
  int32 vec_expand<T, ALLOC>::snapshot_bound()
  {
    if (unlikely(NULL == head))
      return 0;
    int32 mp = atomic_load32(&head->max_pos);
    return (mp >= 0) ? mp + 1 : 0;
  }

} // namespace lb_common
