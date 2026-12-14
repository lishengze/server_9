#pragma once

/**
 * @file pool_fixed.h
 * @brief 固定容量内存池（原 fix_pool）
 *
 * 固定数量不可扩展的对象内存池：一排编号格子放用户数据 T，空闲格子不挂
 * 链，收成一摞号码牌（空闲号栈 free_arr[free_pos..n_all)，界标值即已用
 * 格数），格子本身不带管理信息；申请从界标弹一个号发出，释放把号压回
 * 界标下方。内存两种口径：共享内存＝固定大小描述头＋独立数据块 [空闲
 * 号栈 | 对齐垫 | T 数组] 分两处供给；内部申请＝[头 | 号栈 | 垫 | T 数组]
 * 整块连续。
 *
 * @note 取号/还号先动值后动界标：临界区内崩溃只泄漏不双发；恢复挂接不
 *       复账，沿用共享内存里的号栈原样
 * @note 【严重】init 须单线程调用严禁并发；close 可重入可并行
 * @note T 须平凡可复制；无使用标志数组，归还与申请须严格配对
 * @note 使用细节见 docs/使用范式/内存池.md
 */

#include "comm_errno.h"
#include "comm_sys.h"
#include "matomic.h"
#include "mlock.h"
#include "mutils.h"

#include <cassert>
#include <cstddef>
#include <new>
#include <type_traits>
#include <vector>

namespace lb_common
{
  /**
   * @brief 固定容量内存池描述头（固定大小，空闲号栈与数据数组都在数据块）
   * @note 共享内存模式放共享内存里（可嵌宿主头结构或排数组集中管理），
   *       内部申请居整块块首。is_inshm：1=共享内存挂接（close 只解绑），
   *       0=内部申请（close 整块释放）；state：1=立头完成，init 依它
   *       分流首用立头/恢复挂接
   */
  struct pool_fixed_head
  {
    atomic_lock mlock;   ///< 自旋锁：保护占有进程内多线程申请释放（take_mth/release_mth 临界区），重挂时复位
    int32 is_inshm;      ///< 内存归属：1=共享内存挂接（close 只解绑），0=内部申请（close 整块释放）
    int32 free_pos;      ///< 空闲号栈界标：free_arr[free_pos..n_all) 为空闲号集合（与 shmem_pool free_pages 同构），界标值即已用格数
    int32 n_all;         ///< 内存池总容量（槽位总数），init 后不变
    int32 state;         ///< 池状态机（原子访问）：0=未立或已销毁；1=在用；2=待删除（close 销毁进行中——先立牌再清头，崩则挂接见 !=1 走首用重建＝续删收尾）
    int64 data_mem_size; ///< 数据块实际供给大小（可大于需值），挂接时精确互核防两代内存混挂
  };

  /**
   * @brief 固定容量内存池操作类（进程本地句柄）
   *
   * 头部管容量、内存归属、立头标记与空闲界标；本类只记三个地址（描述
   * 头、空闲号栈、数据数组）、写者身份与容量记录，管位置号与数据指针的
   * 换算。位置号（pos）是槽位的跨进程句柄：占有进程申请得到位置号与数
   * 据指针，其他进程凭位置号 pos2buf 取同一格的数据。
   *
   * @note 【严重】init 须单线程调用严禁并发；close 可重入可并行
   * @note 单线程组（take/release）有并发须改 _mth 组；申请释放仅占有进程
   *       可用，只读挂接（is_wr=0）误用由 assert 拦截（release 构建须由
   *       使用方契约保证）
   * @tparam T 数据项类型，必须为平凡可复制类型
   */
  template <typename T>
  class pool_fixed
  {
  public:
    /**
     * @brief 按位置号取槽位数据指针（只做换算，槽位是否在用、数据有效期
     *        由使用方协议保证——位置号释放后会被复用）
     * @param[in] pos 槽位位置号，取值范围 [0, size())
     * @return T* 槽位数据指针；pos 越界返回 NULL（未初始化由 assert 拦截）
     */
    FORCE_INLINE T *pos2buf(int32 pos) const
    {
      assert(NULL != head && atomic_load32(&head->state) == 1); // 未初始化属流程性错误，见 is_inited
      // 越界判界走本地容量记录 all_num（与头部 n_all 恒等，见 take）：
      // 只读挂接进程的判界不碰共享头（免碰 free_pos 所在的热点缓存行）
      if (unlikely(pos < 0 || pos >= all_num))
        return NULL;
      return pbuf + pos;
    }

    // ==================== 单线程申请释放接口（申请释放发生在同一线程）====================

    /**
     * @brief 单线程申请一个槽位（无锁）：从空闲号栈弹一个号发出
     * @param[out] o_buf 返回槽位数据指针（失败时不改动）
     * @return >=0 槽位位置号（跨进程句柄，释放与 pos2buf 用）；
     *         LBERR_OBJ_IS_EMPTY=空闲槽位已尽
     * @note 取号先读值后推界标：临界区内崩溃只泄漏不双发；有并发改用 take_mth
     */
    FORCE_INLINE int32 take(T *&o_buf)
    {
      assert(NULL != head && is_writer == 1 && atomic_load32(&head->state) == 1);

      // 弹栈取号：次序保证崩溃语义（见上），绝不双重发放；空尽判界走本地
      // 容量记录 all_num（绑定互核后与头部 n_all 恒等且不再变），活账走头部
      int32 pos = head->free_pos;
      if (unlikely(pos >= all_num))
        return LBERR_OBJ_IS_EMPTY;

      int32 id = free_arr[pos];
      head->free_pos = pos + 1;
      o_buf = pbuf + id;
      return id;
    }

    /**
     * @brief 单线程释放一个槽位（无锁）：位置号压回空闲号栈
     * @param[in] i_pos 要释放的槽位位置号（须是本池 take/take_mth 的返回值）
     * @note 还号先写值后收界标（崩溃只泄漏不双发）；无使用标志数组，重复
     *       归还会打乱空闲账——归还与申请须严格配对；越界与全空闲时的
     *       归还按保护忽略
     */
    FORCE_INLINE void release(int32 i_pos)
    {
      assert(NULL != head && is_writer == 1 && atomic_load32(&head->state) == 1);
      // 越界判界走本地容量记录 all_num（与头部 n_all 恒等，见 take）
      if (unlikely(i_pos < 0 || i_pos >= all_num))
        return;

      // 压栈还号：先写值后收界标（崩溃语义见上）；p<=0 为栈下界保护
      // （全空闲时再归还必是违约调用，忽略防越界写）
      int32 p = head->free_pos;
      if (unlikely(p <= 0))
        return;
      free_arr[p - 1] = i_pos;
      head->free_pos = p - 1;
    }

    // ==================== 多线程申请释放接口（_mth 后缀）====================

    /**
     * @brief 多线程申请一个槽位（头部自旋锁保护）
     * @param[out] o_buf 返回槽位数据指针（失败时不改动）
     * @return >=0 申请到的槽位位置号；LBERR_OBJ_IS_EMPTY=空闲槽位已尽
     * @note 空尽判定与弹号都在锁内（锁外快照可能已被并发 take 用尽，锁外
     *       不判定会越界读号栈）
     */
    FORCE_INLINE int32 take_mth(T *&o_buf)
    {
      assert(NULL != head && is_writer == 1 && atomic_load32(&head->state) == 1);

      head->mlock.lock();
      int32 pos = head->free_pos; // 空尽判界走 all_num（与 take 同口径）
      if (unlikely(pos >= all_num))
      {
        head->mlock.unlock();
        return LBERR_OBJ_IS_EMPTY;
      }
      int32 id = free_arr[pos];
      head->free_pos = pos + 1;
      head->mlock.unlock();

      o_buf = pbuf + id;
      return id;
    }

    /**
     * @brief 多线程释放一个槽位（头部自旋锁保护）
     * @param[in] i_pos 要释放的槽位位置号（须是本池 take/take_mth 的返回值）
     * @note 语义同 release（崩溃语义、配对契约、栈下界保护），压栈段在锁内
     */
    FORCE_INLINE void release_mth(int32 i_pos)
    {
      assert(NULL != head && is_writer == 1 && atomic_load32(&head->state) == 1);
      // 越界判界走本地容量记录 all_num（与头部 n_all 恒等，见 take）
      if (unlikely(i_pos < 0 || i_pos >= all_num))
        return;

      head->mlock.lock();
      int32 p = head->free_pos;
      if (likely(p > 0))
      {
        free_arr[p - 1] = i_pos;
        head->free_pos = p - 1;
      }
      head->mlock.unlock();
    }

    // ==================== 按位置取数据与查询接口 ====================

    /** @brief 是否已完成初始化（成功 init 且未 close） */
    FORCE_INLINE bool is_inited() const
    {
      return (NULL != head) && (atomic_load32(&head->state) == 1);
    }

    /** @brief 当前空闲槽位数量（容量-界标；无锁原子读近似快照，头部共享各进程同一份） */
    FORCE_INLINE int32 free_num() const
    {
      return (NULL == head) ? 0 : head->n_all - atomic_load32(&head->free_pos);
    }

    /** @brief 当前已占用槽位数量（即界标值，并发场景下为近似快照） */
    FORCE_INLINE int32 used_num() const
    {
      return (NULL == head) ? 0 : atomic_load32(&head->free_pos);
    }

    /** @brief 内存池总容量（槽位总数），未初始化为 0 */
    FORCE_INLINE int32 size() const { return (NULL == head) ? 0 : head->n_all; }

    // ==================== 控制管理接口（生命周期）====================

    /**
     * @brief 数据块（与数据数组）的对齐要求：max(8, alignof(T))，与
     *        vec_fixed 格子区同口径——块首按此对齐后号栈与数据项天然达标
     * @note 宿主容器（如 hash_fixed）的池数据块对齐口径须转调本函数，勿另写同式公式
     * @return 对齐字节数（2 的幂）
     */
    static constexpr size_t data_align()
    {
      return (alignof(T) > 8) ? alignof(T) : 8;
    }

    /**
     * @brief 内部申请整块布局的块首对齐：max(alignof(头部), data_align())
     *        ——块首达标后头部与 T 数组两段同时达标
     * @note 宿主容器（如 pool_expand）把本池整块当数据供给时须转调本函数
     * @return 对齐字节数（2 的幂）
     */
    static constexpr size_t block_align()
    {
      return (alignof(pool_fixed_head) > data_align()) ? (size_t)alignof(pool_fixed_head)
                                                       : data_align();
    }

    /**
     * @brief 指定槽数所需的数据块大小（[空闲号栈 | 对齐垫 | T 数组] 最小需值）
     * @note 块可给大（init 只校验装得下）；实际供给值由 init 记入头部
     *       data_mem_size，挂接时按供给值精确互核
     * @param[in] tnum 槽位数量
     * @return 数据块所需内存字节数
     */
    static constexpr int64 need_data_size(int32 tnum)
    {
      return data_off(tnum) + (int64)sizeof(T) * (int64)tnum;
    }

    /**
     * @brief 初始化：指定槽数，内部整块申请（[头|号栈|垫|T 数组] 一次
     *        new 完全连续，码好号栈置界标 0 后放行）
     * @param[in] tnum 槽位数量
     * @return 0=成功（已初始化时静默返回 0，重复 init 须先 close()）；
     *         LBERR_ARGV_WRONG=数量非法/乘积溢出；LBERR_MEM_ALLOC_FAIL=申请失败
     * @note 【严重】须单线程调用，严禁并发：立头期间无并发保护，并发 init
     *       会损坏结构且无法恢复
     */
    int32 init(int32 tnum);

    /**
     * @brief 初始化：挂接外部共享内存（描述头与数据块分两处传入，可放
     *        同段不同区域也可分属两段）
     * @param[in] pshm_head 描述头起点（固定大小，按 sizeof(pool_fixed_head) 供给）
     * @param[in] pshm_data 数据块起点（空闲号栈居块首，T 数组垫齐随尾）
     * @param[in] data_size 数据块内存大小（可给大；首用记入头部，此后各
     *                      次挂接须传同一供给值）
     * @param[in] design_num 设计容量（即本池槽数，挂接双方须一致）
     * @param[in] is_wr 1=占有进程（可申请释放，仅一个），0=只读挂接（仅
     *                  pos2buf/查询，不写共享内存一个字节）
     * @return 0=成功（含重复调用静默成功）；LBERR_ARGV_WRONG=指针为空/未
     *         对齐/容量非法/数据块装不下/容量或供给值与头部记录不符；
     *         LBERR_OBJ_INIT_FAIL=只读挂接时头部尚未初始化
     * @note 【严重】须单线程调用，严禁并发（占有挂接与只读挂接也不可并发）
     * @note 占有进程依头部 state 分流：首用立头（头区域须为清零的新页，
     *       脏页残留 state=1 会误走恢复挂接）；恢复挂接不复账——复位
     *       锁后沿用号栈原样（先动值后动界标，崩溃只泄漏不双发）
     */
    int32 init(pool_fixed_head *pshm_head, void *pshm_data, int64 data_size,
               int32 design_num, int32 is_wr = 1);

    /**
     * @brief 对账重写空闲号栈：在用集合之外的占用格视为崩溃残留全部收回
     *        （供宿主容器崩溃恢复对账，写者专用）
     * @param[in] used_pos 在用数组（大小 0=整池重立成全空闲新池）
     * @return 0=成功；LBERR_ARGV_WRONG=在用数量超过池容量
     * @note 整体重记不依赖旧栈内容：先推界标到全占用，再从栈顶往下码空闲
     *       号——中途崩溃界标居高位（算泄漏，可再次对账收敛），绝不双重
     *       发放。须单线程调用（与 init 同级严重契约），调用前应已无其他
     *       线程在申请/释放
     */
    int32 rebuild_free(std::vector<int32> &used_pos);

    /**
     * @brief 关闭内存池（可重入可并行）：内部申请整块释放；共享内存写者
     *        关闭＝销毁拆除（与 hashmap_expand close 同语义，用户裁定）——
     *        清零池头（池账作废、下次挂接即首用立头，数据区归宿主不代
     *        还）；读者关闭只解绑。销毁中途崩无待删除续删保证（无状态机）
     * @note 多线程同时 close 安全：入口原子抢占解绑权，唯一抢到者收尾，
     *       不会二次释放；须保证关闭时无其他线程/进程在申请/释放/按位取数
     */
    void close();

    pool_fixed() : head(NULL), is_writer(0), all_num(0), free_arr(NULL), pbuf(NULL) {}

    ~pool_fixed() { close(); }

    /** @brief 禁用拷贝构造函数（描述头与数据区地址为实例私有绑定） */
    pool_fixed(const pool_fixed &) = delete;
    /** @brief 禁用拷贝赋值操作符 */
    pool_fixed &operator=(const pool_fixed &) = delete;

  private:
    // ==================== 内部实现（私有成员与辅助函数）====================

    /** @brief T 须平凡可复制：池对 T 不调构造/析构，只按位置发原始内存；进
     *         共享内存时须各进程同布局自足可解释 */
    static_assert(std::is_trivially_copyable<T>::value,
                  "pool_fixed requires T to be a trivially copyable type");

    pool_fixed_head *head; ///< 描述头指针：内部申请=自申请整块块首；共享内存=外部供给的固定大小描述头
    int32 is_writer;       ///< 写者身份：1=可申请释放，0=只读挂接（仅 pos2buf/查询）
    int32 all_num;         ///< 容量记录（绑定互核后与头部 n_all 恒等且不变）：四接口的越界/空尽判界走它，不依赖共享头
    int32 *free_arr;       ///< 空闲号栈数组：内部申请=整块内头部之后；共享内存=数据块块首
    T *pbuf;               ///< 数据数组首址（按 data_align() 对齐校验）

    /** @brief 数据块内 T 数组偏移：号栈后按 data_align() 垫齐起 */
    static constexpr int64 data_off(int32 tnum)
    {
      return (int64)ALIGN_UP((int64)sizeof(int32) * (int64)tnum, (int64)data_align());
    }

    /** @brief 内部申请整块内 T 数组偏移（[头|号栈] 后按 data_align() 垫齐起） */
    static constexpr int64 buf_data_off(int32 tnum)
    {
      return (int64)ALIGN_UP((int64)sizeof(pool_fixed_head) + (int64)sizeof(int32) * (int64)tnum,
                             (int64)data_align());
    }

    /** @brief 内部申请整块所需字节数（头部+号栈+垫+数据数组） */
    static constexpr int64 need_buf_size(int32 tnum)
    {
      return buf_data_off(tnum) + (int64)sizeof(T) * (int64)tnum;
    }

    /**
     * @brief init 挂接参数校验：指针非空、描述头按 alignof(pool_fixed_head)、
     *        数据块按 data_align() 各自对齐、容量非 0、数据块装得下设计容量
     * @param[out] o_tnum 容量（校验通过时 = design_num）
     * @return 0=通过；LBERR_ARGV_WRONG=上述任一项不满足
     */
    static int32 check_shm_args(pool_fixed_head *pshm_head, void *pshm_data,
                                int64 data_size, int32 design_num, int32 &o_tnum);

    /** @brief 绑定实例到描述头、空闲号栈与数据数组（init 各分支与内部申请路径共用） */
    void bind_pool(pool_fixed_head *h, int32 *fa, T *pd, int32 i_writer, int32 tnum);

    /**
     * @brief 把头部立成全空闲新池（init 首用与内部申请共用，rebuild_free
     *        空表重立复用）：先清 state（中途崩溃下次重立）、复位锁、
     *        登记容量与供给值、码号栈，最后置 state 放行
     * @param[in] mem_size 数据块实际供给大小（记实际不记需值，挂接互核用）
     */
    void format_new_pool(int32 tnum, int32 is_inshm, int64 mem_size);

    /** @brief 码空闲号栈：free_arr[i]=i（存格子自己的号），界标归 0 全空闲 */
    void build_free_stack(int32 tnum);
  };

  // ---- pool_fixed 类外定义（复杂实现，头文件内供各翻译单元实例化）----

  template <typename T>
  int32 pool_fixed<T>::init(int32 tnum)
  {
    if (unlikely(tnum <= 0))
      return LBERR_ARGV_WRONG;
    if (unlikely(NULL != head))
      return 0;

    int64 bsize = need_buf_size(tnum);
    if (unlikely(bsize <= 0))
      return LBERR_ARGV_WRONG; // 数量与数据项尺寸乘积溢出，按参数错误处理

    // 整块一次申请：[头部 | 空闲号栈 | 对齐垫 | T 数组]，块首按
    // max(alignof(头部), max(8, alignof(T))) 过对齐（头部与数据都就位）
    char *buf = static_cast<char *>(comm_utils::aligned_malloc((size_t)bsize, block_align()));
    if (unlikely(NULL == buf))
      return LBERR_MEM_ALLOC_FAIL;

    pool_fixed_head *h = new (buf) pool_fixed_head();
    bind_pool(h,
              reinterpret_cast<int32 *>(buf + sizeof(pool_fixed_head)),
              reinterpret_cast<T *>(buf + buf_data_off(tnum)),
              1, tnum);
    // 数据段实际大小 = 整块扣除头部（供给值口径：记实际，不记需值）
    format_new_pool(tnum, 0, bsize - (int64)sizeof(pool_fixed_head));
    return 0;
  }

  template <typename T>
  int32 pool_fixed<T>::init(pool_fixed_head *pshm_head, void *pshm_data, int64 data_size,
                            int32 design_num, int32 is_wr)
  {
    if (unlikely(NULL != head))
      return 0;
    int32 tnum = 0;
    int32 ret = check_shm_args(pshm_head, pshm_data, data_size, design_num, tnum);
    if (unlikely(0 != ret))
      return ret;

    pool_fixed_head *h = pshm_head;
    if (is_wr != 0)
    {
      if (atomic_load32(&h->state) != 1)
      {
        // 首用立头：登记容量与数据块供给值、码好号栈后放行；首用要求
        // 清零新页，复用脏页由使用方先清零描述头
        bind_pool(h, static_cast<int32 *>(pshm_data),
                  reinterpret_cast<T *>(static_cast<char *>(pshm_data) + data_off(tnum)),
                  1, tnum);
        format_new_pool(tnum, 1, data_size); // 记本次数据块供给值（可大于需值）
      }
      else
      {
        // 恢复挂接：design_num 与头部容量、data_mem_size 与本次供给值须
        // 精确一致；复位可能残留持锁的自旋锁。不复账——号栈原样沿用
        // （先动值后动界标，崩溃只泄漏不双发），数据块一字节不动
        if (unlikely(h->is_inshm != 1 || h->n_all != tnum))
          return LBERR_ARGV_WRONG;
        if (unlikely(h->data_mem_size != data_size))
          return LBERR_ARGV_WRONG; // 供给值精确互核：须与首用记入的实际大小一致（防两代内存混挂）
        bind_pool(h, static_cast<int32 *>(pshm_data),
                  reinterpret_cast<T *>(static_cast<char *>(pshm_data) + data_off(tnum)),
                  1, tnum);
        h->mlock.init(); // 只复位锁，号栈沿用共享内存原样
      }
    }
    else
    {
      // 只读挂接：不写共享内存一个字节，须头部已立起、挂接参数与
      // 初建一致（容量、数据块供给值精确一致）
      if (unlikely(atomic_load32(&h->state) != 1))
        return LBERR_OBJ_INIT_FAIL;
      if (unlikely(h->is_inshm != 1 || h->n_all != tnum))
        return LBERR_ARGV_WRONG;
      if (unlikely(h->data_mem_size != data_size))
        return LBERR_ARGV_WRONG; // 供给值精确互核（防两代内存混挂）
      bind_pool(h, static_cast<int32 *>(pshm_data),
                reinterpret_cast<T *>(static_cast<char *>(pshm_data) + data_off(tnum)),
                0, tnum);
    }
    return 0;
  }

  template <typename T>
  int32 pool_fixed<T>::rebuild_free(std::vector<int32> &used_pos)
  {
    assert(NULL != head && is_writer == 1 && atomic_load32(&head->state) == 1);
    if (unlikely((int32)(used_pos.size()) > head->n_all))
      return LBERR_ARGV_WRONG;

    if (used_pos.size() == 0)
    {
      // 没有在用格：整池重立成全空闲新池（归属与数据块供给值沿用头部现值）
      format_new_pool(head->n_all, head->is_inshm, head->data_mem_size);
      return 0;
    }

    // 在用位图：按在用槽位号标记；越界号按违约调用忽略（不写图，
    // 对应格子按空闲收回）
    std::vector<int8> used_bytes;
    used_bytes.resize(head->n_all);
    for (int32 i = 0; i < head->n_all; i++)
    {
      used_bytes[i] = 0;
    }
    for (size_t i = 0; i < used_pos.size(); i++)
    {
      int32 p = used_pos[i];
      if (likely(p >= 0 && p < head->n_all))
        used_bytes[p] = 1;
    }

    // 整体重记：先推界标到全占用，再从栈顶往下码空闲号——中途崩溃界标
    // 居高位（空闲格算泄漏，可再次对账收敛），绝不双重发放
    head->free_pos = head->n_all;
    int32 n = head->n_all - 1;
    for (int32 i = head->n_all - 1; i >= 0; i--)
    {
      if (used_bytes[i] == 0)
      {
        free_arr[n] = i;
        head->free_pos = n;
        n--;
      }
    }

    return 0;
  }

  template <typename T>
  void pool_fixed<T>::close()
  {
    // 原子抢占解绑权：并发 close 唯一者拿到旧头部，其余直接返回
    pool_fixed_head *th = atomic_exchange_ptr(&head, (pool_fixed_head *)NULL);
    if (unlikely(NULL == th))
      return;

    // 内存归属判别在头部 is_inshm（close 只剩唯一收尾者在读，安全）
    int32 t_new = (th->is_inshm == 0 ? 1 : 0);
    int32 t_wr = is_writer; // 复位前留写者身份
    free_arr = NULL;
    pbuf = NULL;
    is_writer = 0;
    all_num = 0;
    if (t_new == 1)
    {
      comm_utils::aligned_free((void *)th);
      return;
    }
    if (likely(0 != t_wr))
    {
      // 写者关闭＝销毁拆除（与 hashmap_expand close 同语义，用户裁定）：
      // 先立牌 state=2（崩在 memset 前后任何点，下次挂接见 state!=1 即走
      // 首用立头防御性重建＝续删收尾），随后池头整体清零（池账作废、下
      // 次挂接即首用立头）；数据区归宿主不代还。读者关闭只解绑
      atomic_store32(&th->state, 2);
      std::memset((void *)th, 0, sizeof(pool_fixed_head));
    }
  }

  template <typename T>
  int32 pool_fixed<T>::check_shm_args(pool_fixed_head *pshm_head, void *pshm_data,
                                      int64 data_size, int32 design_num, int32 &o_tnum)
  {
    if (unlikely(NULL == pshm_head || NULL == pshm_data))
      return LBERR_ARGV_WRONG;
    if (unlikely(design_num <= 0))
      return LBERR_ARGV_WRONG; // 容量即 design_num，防零容量/负容量立头
    // 头内 int64/整址做原子访问，描述头错位不可挂
    if (unlikely(((int64)(intptr_t)pshm_head & ((int64)alignof(pool_fixed_head) - 1)) != 0))
      return LBERR_ARGV_WRONG;
    // 数据块错位：号栈与数据项对齐的语义前提（与 vec_fixed 格子区同口径）
    if (unlikely(((int64)(intptr_t)pshm_data & ((int64)data_align() - 1)) != 0))
      return LBERR_ARGV_WRONG;
    if (unlikely(data_size < need_data_size(design_num)))
      return LBERR_ARGV_WRONG; // 数据块装不下设计容量（块可以给大）
    o_tnum = design_num;
    return 0;
  }

  template <typename T>
  void pool_fixed<T>::bind_pool(pool_fixed_head *h, int32 *fa, T *pd, int32 i_writer, int32 tnum)
  {
    head = h;
    free_arr = fa;
    pbuf = pd;
    is_writer = i_writer;
    all_num = tnum;
  }

  template <typename T>
  void pool_fixed<T>::format_new_pool(int32 tnum, int32 is_inshm, int64 mem_size)
  {
    pool_fixed_head *h = head;
    atomic_store32(&h->state, 0); // 立头期间必为 0，栈码好后放行（防御式）
    h->mlock.init();
    h->n_all = tnum;
    h->is_inshm = is_inshm;
    h->data_mem_size = mem_size;  // 记实际供给值（可大于需值），挂接按供给值精确互核
    build_free_stack(tnum);       // 码号栈：free_arr[i]=i、界标归 0（全空闲）
    atomic_store32(&h->state, 1); // 栈码好后放行
  }

  template <typename T>
  void pool_fixed<T>::build_free_stack(int32 tnum)
  {
    for (int32 i = 0; i < tnum; i++)
      free_arr[i] = i;
    head->free_pos = 0;
  }

} // namespace lb_common
