#pragma once

/**
 * @file pool_expand.h
 * @brief 可动态扩充的固定大小内存池
 *
 * 一排可增可减的"格子块"：每块内嵌一套 pool_fixed 管块内格子，块层两本
 * 账串起来——槽位账（blocks 数组＋空闲槽位栈＋头内水线）记哪个块槽位住
 * 着哪块内存，空闲块链记哪些块还有空格子。全局位置号 = 块槽位号 × 每块
 * 格子数 + 块内格子号。块内存经 ALLOC 供给器按需一块块来、空块整块归还；
 * 扩块次序"先占位、再申请"（水线先走、只进不退），崩溃后账、槽两清。
 *
 * @note 【严重】init 须单线程调用严禁并发；close 可重入可并行；锁序恒为
 *       expand_lock 外、mlock 内
 * @note T 须平凡可复制；同款块契约（每块实返大小须与首块一致）；归还与
 *       申请须严格配对
 * @note 使用细节见 docs/使用范式/内存池.md
 */

#include "comm_errno.h"
#include "comm_sys.h"
#include "matomic.h"
#include "mlock.h"
#include "pool_fixed.h"
#include "mutils.h"

#include <cassert>
#include <cstddef>
#include <cstring>
#include <new>
#include <type_traits>
#include <vector>

namespace lb_common
{
  /**
   * @brief 默认堆内存供给器（ALLOC 概念参考实现：posix_memalign 给块、
   *        free 归还，不带账本）
   *
   * ALLOC 契约（只管给块不碰旧块，方法可为静态或成员）：
   * - alloc(o_buf, bytes, align, block_pos)：取一块块内存，块首按入参
   *   align 对齐，返回实际供给字节数（>=bytes 为成功，此后每块实返须
   *   一致——同款块契约；失败返 0 且 o_buf 置 NULL）。block_pos 是本池
   *   先占好的块槽位号，共享内存供给方须与块地址一起记账（重启恢复传回
   *   找回块号）；堆供给器忽略
   * - release(buf, bytes, align, block_pos)：归还块并按号销账（block_pos
   *   与 alloc 第 4 参同号；buf 为 NULL 时不动作）
   */
  class pool_expand_alloc
  {
  public:
    /** @brief init 省略供给器时共用此无状态堆分配器 */
    static pool_expand_alloc &instance()
    {
      static pool_expand_alloc allocator;
      return allocator;
    }

    /** @brief 取块：posix_memalign 按对齐给块，实际供给=请求值；block_pos
     *         是概念参数（共享内存供给方记账用），堆供给器忽略 */
    static int64 alloc(void *&o_buf, int64 bytes, size_t align, int32 block_pos)
    {
      (void)block_pos;
      void *p = comm_utils::aligned_malloc(bytes, align);
      if (unlikely(nullptr == p))
      {
        o_buf = NULL;
        return 0;
      }
      o_buf = p;
      return bytes; // posix_memalign 恰好供给请求大小
    }

    /** @brief 归还块：free（bytes/align/block_pos 为概念参数，堆 free 用不上） */
    static void release(void *buf, int64 bytes, size_t align, int32 block_pos)
    {
      (void)bytes;
      (void)align;
      (void)block_pos;
      if (NULL != buf)
        comm_utils::aligned_free(buf);
    }
  };

  /**
   * @brief 可动态扩充内存池描述头（固定大小，blocks 数组与空闲槽位栈是
   *        进程内管理存储，空闲块链结点住在 blocks 数组里）
   * @note 共享内存模式描述头位置固定（头存续=池存续）；内部申请居
   *       [头|blocks 数组|空闲槽位栈] 一体块块首。is_inshm：1=共享内存
   *       供给（close 即销毁：逐块归还并清零池头），0=内部申请（close
   *       归还活块并释放一体块）；state：1=立头完成，init 依它分流
   *       首用立头/重启恢复
   */
  struct pool_expand_head
  {
    atomic_lock mlock;      ///< 自旋锁：_mth 组保护空闲块链、空闲槽位栈与水线推进（块内弹号还号走内嵌池单线程接口）；恢复时复位
    int32 is_inshm;         ///< 内存归属：1=外部共享内存供给（close 即销毁），0=内部申请（close 归还活块并释放一体块）
    int32 it_num_per_block; ///< 每块格子数（init 后不变；全局位置号 = 块槽位号 × 本值 + 块内格子号）
    int32 block_num;        ///< 块槽位总数 = 最大缓存数量向上取整折算（init 后不变，容量硬顶）
    int32 block_max_pos;    ///< 块槽位水线：已占位过的最高槽位号 + 1，只在占新位时前进、从不回退；线内缺口 = 空槽（恢复时作槽位账对账上界）
    int32 state;            ///< 池状态机（原子访问）：0=未立或已销毁；1=在用；2=待删除（close 销毁进行中——先立牌再逐块归还清头，崩则 init 见 2 按账续删后走首用立头）
    int64 block_mem_size;   ///< 同款块标准值：首块按实返供给值定值，此后每块（含恢复传入）须与它精确一致（防两代内存混挂）
  };

  /** @brief 共享内存重启恢复传回的块账目（供给方账本枚举，init 挂接入参） */
  struct pool_block_inargv
  {
    int32 block_pos;      ///< 块槽位号（供给方账本上的记录，恢复时传回；须在 [0, 头部水线) 内且不重复）
    int64 block_mem_size; ///< 块内存实际供给大小（须与头部 block_mem_size 标准值精确一致）
    void *block_mem;      ///< 块内存首址（须按 block_align() 对齐）
  };

  /**
   * @brief 可动态扩充的固定大小内存池操作类（进程本地句柄）
   *
   * 头部管内存归属、立头标记、每块格子数、块槽数上限、槽位水线与同款块
   * 标准值；本类记描述头地址、blocks 槽位数组、空闲槽位栈、链头与配置
   * 镜像（热路径判界用），管全局位置号与块槽位号/块内格子号的换算。每块
   * 块内存内嵌一套 pool_fixed（块内格子账），经 blocks[slot].op 驱动。
   *
   * @note 【严重】init 须单线程调用严禁并发；close 可重入可并行
   * @note 单线程组（take/release）有并发须改 _mth 组；全局位置号释放后
   *       不得再用（槽位复用，旧号会指到新块的格子上）
   * @tparam T 数据项类型，必须为平凡可复制类型
   * @tparam ALLOC 内存供给器（alloc/release 两方法策略类，见 pool_expand_alloc 契约）
   */
  template <typename T, typename ALLOC = pool_expand_alloc>
  class pool_expand
  {
  public:
    /**
     * @brief 按全局位置号取槽位数据指针（块槽位号=pos/每块格子数、块内号
     *        =pos%每块格子数，经该块内嵌池换算；只做换算，在用与否由
     *        使用方协议保证）
     * @param[in] pos 全局位置号，取值范围 [0, size())
     * @return T* 槽位数据指针；pos 越界或槽位无块返回 NULL（未初始化由
     *         assert 拦截）
     * @note 持有效未释放位置号的 pos2buf 在 _mth 并发下安全（其所属块
     *       必有未还格子、不会被归还，块地址不变）
     */
    FORCE_INLINE T *pos2buf(int32 pos) const
    {
      assert(NULL != head && atomic_load32(&head->state) == 1); // 未初始化属流程性错误，见 is_inited
      int32 slot = 0;
      int32 in_pos = 0;
      if (unlikely(!decode_pos(pos, slot, in_pos)))
        return NULL; // 越界/负号保护返 NULL（拆解单点：decode_pos）
      if (unlikely(NULL == blocks[slot].block_mem))
        return NULL;
      return blocks[slot].op.pos2buf(in_pos);
    }

    // ==================== 单线程申请释放接口（申请释放发生在同一线程）====================

    /**
     * @brief 单线程申请一个缓存项（无锁）：链头块内弹一个号发出，块满摘
     *        链；链空先扩一块（先占位再向供给器要块）再发
     * @param[out] o_buf 返回缓存项数据指针（失败时不改动）
     * @return >=0 全局位置号（释放与 pos2buf 用）；LBERR_OBJ_IS_FULL=
     *         容量已达上限（块槽数用尽）；LBERR_MEM_ALLOC_FAIL=供给器
     *         给不出内存/块错位/实返与标准值不一致（槽位已还栈、结构与
     *         存量数据完好，可重试）
     */
    FORCE_INLINE int32 take(T *&o_buf)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1); // 未初始化属流程性错误，见 is_inited
      while (true)
      {
        int32 g = take_chain(o_buf); // 链头块内弹号（单线程契约：无锁直行）
        if (likely(g >= 0))
          return g;
        int32 rc = expand_block(); // 链空：扩一块（先占位再申请）
        if (unlikely(rc != 0))
          return rc;
      }
    }

    /**
     * @brief 单线程释放一个缓存项（无锁）：全局号拆开找到所属块还号；块
     *        被还成全空时摘链、槽位入栈、整块归还供给器；满→非满挂回链头
     * @param[in] pos 要释放的全局位置号（须是本池 take/take_mth 的返回值）
     * @note 越界号、槽位无块（未占位/已归还）按保护忽略；重复归还会打乱
     *       块内号栈——归还与申请须严格配对
     */
    FORCE_INLINE void release(int32 pos)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1); // 未初始化属流程性错误，见 is_inited
      int32 slot = 0;
      int32 in_pos = 0;
      if (unlikely(!decode_pos(pos, slot, in_pos)))
        return; // 越界保护忽略（同 pool_fixed release）

      pool_block_info &bi = blocks[slot];
      if (unlikely(NULL == bi.block_mem))
        return; // 槽位无块（未占位/已归还）：按配对契约违约忽略

      int32 was_free = bi.op.free_num();
      bi.op.release(in_pos);
      int32 now_free = bi.op.free_num();
      if (unlikely(now_free == it_num_per_block))
      {
        // 块全空：摘链（在链上时）→ 解绑内嵌池 → 槽位入栈 → 整块归还供给器
        if (was_free > 0)
          unlink_block(slot);
        void *mem = bi.block_mem;
        bi.block_mem = NULL;
        bi.op.close(); // 内嵌池 is_inshm=1：只解绑不动块内存
        push_slot(slot);
        allocator->release(mem, head->block_mem_size, block_align(), slot);
      }
      else if (unlikely(was_free == 0))
      {
        link_block_head(slot); // 满→非满：挂链头
      }
    }

    // ==================== 多线程申请释放接口（_mth 后缀）====================

    /**
     * @brief 多线程申请一个缓存项：链头弹号（含链操作与块内弹号）在头部
     *        自旋锁内；链空放锁走扩块临界区，扩完循环重试
     * @param[out] o_buf 返回缓存项数据指针（失败时不改动）
     * @return >=0 全局位置号；LBERR_OBJ_IS_FULL=容量已达上限；
     *         LBERR_MEM_ALLOC_FAIL=供给失败类（同 take，可重试）
     */
    FORCE_INLINE int32 take_mth(T *&o_buf)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1); // 未初始化属流程性错误，见 is_inited
      while (true)
      {
        head->mlock.lock();
        int32 g = take_chain(o_buf); // 锁内：链头块内弹号、块满摘链
        head->mlock.unlock();
        if (likely(g >= 0))
          return g;
        int32 rc = expand_block_mth(); // 链空：扩块临界区（申请在 mlock 外）
        if (unlikely(rc != 0))
          return rc;
      }
    }

    /**
     * @brief 多线程释放一个缓存项：号账与链账在头部自旋锁内结算；块全空
     *        的整块归还在锁外做（慢路径不挡链上操作，槽位已入栈、块已
     *        摘链解绑，锁外归还无竞争）
     * @param[in] pos 要释放的全局位置号（须是本池 take/take_mth 的返回值）
     */
    FORCE_INLINE void release_mth(int32 pos)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1); // 未初始化属流程性错误，见 is_inited
      int32 slot = 0;
      int32 in_pos = 0;
      if (unlikely(!decode_pos(pos, slot, in_pos)))
        return; // 越界保护忽略（判界走本地配置记录，不碰共享头）

      pool_block_info &bi = blocks[slot];
      head->mlock.lock();
      if (unlikely(NULL == bi.block_mem))
      {
        // 槽位无块（未占位/已归还）：按配对契约违约忽略
        head->mlock.unlock();
        return;
      }

      int32 was_free = bi.op.free_num();
      bi.op.release(in_pos);
      int32 now_free = bi.op.free_num();
      if (unlikely(now_free == it_num_per_block))
      {
        // 块全空：锁内摘链、解绑内嵌池、槽位入栈；锁外整块归还供给器
        if (was_free > 0)
          unlink_block(slot);
        void *mem = bi.block_mem;
        bi.block_mem = NULL;
        bi.op.close(); // 内嵌池 is_inshm=1：只解绑不动块内存
        push_slot(slot);
        head->mlock.unlock();
        allocator->release(mem, head->block_mem_size, block_align(), slot);
        return;
      }
      if (unlikely(was_free == 0))
        link_block_head(slot); // 满→非满：挂链头
      head->mlock.unlock();
    }

    // ==================== 查询接口 ====================

    /** @brief 是否已完成初始化（成功 init 且未 close） */
    FORCE_INLINE bool is_inited() const
    {
      return (NULL != head) && (atomic_load32(&head->state) == 1);
    }

    /**
     * @brief 估算当前占用中的块数（头内水线减回收栈空槽数，无锁只读两个
     *        标量、不碰块内存、不加锁）
     * @return 估算的占用块数（钳在 [0, 块槽数]）；未初始化为 0
     * @note 并发扩块/归还的瞬间两数非同刻读，结果可有在途块数级的偏差——
     *       作内存占用的趋势观察用，不作精确对账依据
     */
    int32 used_block_num() const;

    /** @brief 估算还能扩出的块数（块槽数减 used_block_num，同源同刻近似） */
    int32 free_block_num() const;

    /** @brief 内存池总容量（块槽数 × 每块格子数），未初始化为 0 */
    FORCE_INLINE int32 size() const { return block_num * it_num_per_block; }

    // ==================== 控制管理接口（生命周期）====================

    /**
     * @brief 块内存（块首）的对齐要求：转调内嵌池 block_align（同式公式
     *        不双写）；供给方按本对齐给块，错位视为供给失败
     * @return 对齐字节数（2 的幂）
     */
    static constexpr size_t block_align() { return pool_fixed<T>::block_align(); }

    /**
     * @brief 指定每块格子数所需的块内存大小（内嵌池头垫齐＋内嵌池数据块，
     *        最小需值）
     * @note 块可给大但须每块一致（同款块契约）；实际供给大小由首块登记
     *       入头部 block_mem_size 作标准值
     * @param[in] it_num 每块格子数
     * @return 块内存所需字节数（最小需值）
     */
    static constexpr int64 need_block_size(int32 it_num)
    {
      return head_pad() + pool_fixed<T>::need_data_size(it_num);
    }

    /**
     * @brief 初始化：指定每块格子数与最大缓存数量（[头|blocks 数组|空闲
     *        槽位栈] 一体块申请完全连续、init 定死不搬迁；块内存此后经
     *        ALLOC 按需供给）
     * @param[in] it_num 每块格子数（块等宽，init 后不变）
     * @param[in] max_cache_num 最大缓存数量（控制总体内存占用，折算块槽数，
     *                          实际容量=块槽数×每块格子数）
     * @param[in] ia 数据块供给器，须非空且有效至 close 完成
     * @return 0=成功（已初始化时静默返回 0，重复 init 须先 close()）；
     *         LBERR_ARGV_WRONG=数量非法/容量越 int32 硬顶；
     *         LBERR_MEM_ALLOC_FAIL=内存申请失败
     * @note 【严重】须单线程调用，严禁并发：申请与立头期间无并发保护
     */
    int32 init(int32 it_num, int32 max_cache_num, ALLOC *ia = &pool_expand_alloc::instance());

    /**
     * @brief 初始化：挂接外部共享内存（描述头与块账目数组传入）
     * @param[in] pshm_head 描述头起点（固定大小，按 sizeof(pool_expand_head)
     *                      供给，须按 alignof(pool_expand_head) 对齐）
     * @param[in] block_arr 块账目数组（供给方账本枚举，每项带槽位号、块地址
     *                      与大小；首用须为空——无头之块拒收）
     * @param[in] it_num 每块格子数（须与立头时一致）
     * @param[in] max_cache_num 最大缓存数量（须与立头时一致）
     * @param[in] ia 数据块供给器，须非空且有效至 close 完成
     * @return 0=成功（含重复调用静默成功）；LBERR_ARGV_WRONG=指针为空/未
     *         对齐/数量非法/容量越顶/首用带块/参数与头部记录不符/水线越
     *         界/有块无标准值/槽位号越水线或重复/块首错位/块大小与标准
     *         值不符/内嵌池挂接不符；LBERR_MEM_ALLOC_FAIL=进程内数组申请失败
     * @note 【严重】须单线程调用，严禁并发：立头、恢复挂接与重建链期间
     *       无并发保护
     * @note 首用立头：头区域须为清零的新页（脏页残留 state=1 会误走恢复
     *       挂接）。重启恢复：逐项校验块账目（槽位号在水线内、不重复、
     *       对齐、大小与标准值一致）后逐块挂接内嵌池——已立头的走恢复
     *       挂接（沿用块内号栈原样），未立头的半成品块清零内嵌头区重立
     *       成全空新块；再重建空闲槽位栈（水线内不在账上的槽位都是空槽）
     *       与空闲块链、复位头部自旋锁
     */
    int32 init(pool_expand_head *pshm_head, std::vector<pool_block_inargv> &block_arr,
               int32 it_num, int32 max_cache_num, ALLOC *ia = &pool_expand_alloc::instance());

    /**
     * @brief 关闭内存池（可重入可并行）：内部申请=活块全部经供给器归还、
     *        [头|数组|栈] 一体块释放；共享内存=close 即销毁——活块逐块经
     *        供给器归还（按号销账）、池头清零
     * @note 宿主 hashmap_expand 销毁表时依此收口；想让池存续就不要调
     *       close，直接退出由恢复路径接手。多线程同时 close 安全（入口
     *       原子抢占解绑权，唯一抢到者收尾）；须保证关闭时无人再申请
     *       释放/按号取数
     */
    void close();

    pool_expand()
        : allocator(nullptr), head(NULL), blocks(NULL), free_slot_arr(NULL), free_slot_pos(0),
          free_block_head(BLOCK_CHAIN_END), it_num_per_block(0), block_num(0) {}

    ~pool_expand() { close(); }

    /** @brief 禁用拷贝构造函数（描述头与各数组地址为实例私有绑定） */
    pool_expand(const pool_expand &) = delete;
    /** @brief 禁用拷贝赋值操作符 */
    pool_expand &operator=(const pool_expand &) = delete;

  private:
    // ==================== 内部实现（私有类型、常量、成员与辅助函数）====================

    /** @brief T 须平凡可复制（内嵌 pool_fixed 同款拦截，此处再拦给出本类报错） */
    static_assert(std::is_trivially_copyable<T>::value,
                  "pool_expand requires T to be a trivially copyable type");

    static constexpr int32 BLOCK_CHAIN_END = -1; ///< 空闲块链链尾/链头空标记
    static constexpr int32 BLOCK_NOT_CHAIN = -2; ///< 不在空闲块链上（块满/槽位无块）

    /** @brief 块槽位描述（blocks 数组元素）：链指针＋块内存首址＋内嵌池
     *         操作句柄，数组下标即块槽位号 */
    struct pool_block_info
    {
      int32 next_free;  ///< 空闲块链下一槽位号：BLOCK_CHAIN_END=链尾，BLOCK_NOT_CHAIN=不在链上
      int32 prev_free;  ///< 空闲块链前一槽位号：BLOCK_CHAIN_END=链头，BLOCK_NOT_CHAIN=不在链上
      void *block_mem;  ///< 块内存首址（ALLOC 供给；整块归还与内嵌池挂接用），槽位无块为 NULL
      pool_fixed<T> op; ///< 块内池操作句柄（绑定块首的内嵌 pool_fixed 头）

      pool_block_info() : next_free(BLOCK_NOT_CHAIN), prev_free(BLOCK_NOT_CHAIN),
                          block_mem(NULL), op() {}
    };

    ALLOC *allocator;        ///< 当前池借还数据块使用的供给器
    pool_expand_head *head;  ///< 描述头指针：堆=[头部|blocks数组|空闲槽位栈] 一体块块首；共享内存=外部供给的固定位置描述头
    pool_block_info *blocks; ///< blocks 槽位数组（进程内管理存储）：堆=一体块内头部之后；shm=独立申请，恢复时按供给方账本重建。下标即块槽位号
    int32 *free_slot_arr;    ///< 空闲槽位栈数组（进程内）：[free_slot_pos, block_num) 段存回收待复用的槽位号（空块归还的槽位入栈；全新槽位不走栈、走头内水线取新）
    int32 free_slot_pos;     ///< 空闲槽位栈界标：=block_num 栈空，入栈减、出栈加（无锁查询原子读）
    int32 free_block_head;   ///< 空闲块链头槽位号（BLOCK_CHAIN_END=链空）：有空位的块都在链上，申请从链头块取
    int32 it_num_per_block;  ///< 每块格子数（进程本地配置记录，init 定死不变）：全局号拆解与全空判定用，判界不碰共享头
    int32 block_num;         ///< 块槽位总数（进程本地配置记录，init 定死不变）：全局号判界与栈界用
    cmutex expand_lock;      ///< 扩块锁（进程本地）：串行化多线程扩展者；锁序恒为 expand_lock 外、mlock 内；扩块申请在 mlock 外不挡链上操作

    /** @brief 内嵌池头垫齐：内嵌池数据块在块内存内的偏移（块首按
     *         block_align() 对齐供给后，内嵌头与数据块首址天然同时达标） */
    static constexpr int64 head_pad()
    {
      return (int64)ALIGN_UP((int64)sizeof(pool_fixed_head), (int64)pool_fixed<T>::data_align());
    }

    /** @brief 堆路径一体块 [头部|blocks数组|空闲槽位栈] 的块首对齐：max(alignof(头部), alignof(槽位描述)) */
    static constexpr size_t ctl_align()
    {
      return (alignof(pool_expand_head) > alignof(pool_block_info))
                 ? (size_t)alignof(pool_expand_head)
                 : (size_t)alignof(pool_block_info);
    }

    /** @brief shm 路径进程内数组 [blocks数组|空闲槽位栈] 的块首对齐 */
    static constexpr size_t arr_align() { return alignof(pool_block_info); }

    /**
     * @brief init 入参校验（两条 init 路径共用）：数量非零、折算块槽数后
     *        容量不越 int32 硬顶（全局位置号是 int32，沿 vec_expand 口径）
     * @param[out] o_bnum 折算块槽数（向上取整）
     * @return 0=通过；LBERR_ARGV_WRONG=数量非法/容量越顶
     */
    static int32 check_args(int32 it_num, int32 max_num, int32 &o_bnum);

    /**
     * @brief 申请进程内 [blocks 数组 | 空闲槽位栈] 并逐元素构造（shm init 共用）
     * @return 0=成功；LBERR_MEM_ALLOC_FAIL=申请失败
     */
    int32 alloc_arrays(int32 bnum, pool_block_info *&o_bi, int32 *&o_sarr);

    /**
     * @brief 共享内存 init 失败回滚：解绑已挂接的内嵌池、销毁并释放进程
     *        内数组、全部复位到未绑定
     * @note 不动块内存与描述头一个字节（都归供给方，账本对错由调用方排查）
     */
    void unbind_shm_attach();

    /** @brief 绑定实例到描述头与进程内数组（链头置空、槽位栈置空；全新槽位走头内水线取新） */
    void bind_ctl(pool_expand_head *h, pool_block_info *bi, int32 *sarr, int32 itnum, int32 bnum);

    /**
     * @brief 把头部立成全新空池（init 首用分支共用）：先清 state（中途
     *        崩溃下次重立）、复位锁、登记配置、水线归 0、同款块标准值置 0
     *        （首块登记时定值），最后置 state 放行
     */
    void format_new_head(int32 it_num, int32 bnum, int32 is_inshm);

    /**
     * @brief 逐块挂接内嵌池（init 恢复路径专用）：已立头的走恢复挂接
     *        （沿用块内号栈原样），未立头的半成品块清零内嵌头区重立成
     *        全空新块
     * @return 0=成功；内嵌池 init 的错误码（容量/供给值不符等）
     */
    int32 attach_block(int32 slot, void *mem, int64 mem_size);

    /**
     * @brief 全局位置号拆解成块槽位号与块内格子号（除法/取模，全类唯一
     *        出处），按本地配置记录判界
     * @return true=在界内；false=负号或越容量（保护忽略/返 NULL 用）
     */
    FORCE_INLINE bool decode_pos(int32 pos, int32 &o_slot, int32 &o_in) const
    {
      if (unlikely(pos < 0))
        return false;
      o_slot = pos / it_num_per_block;
      o_in = pos % it_num_per_block;
      return (o_slot < block_num);
    }

    /**
     * @brief 从空闲块链链头块发放一个缓存项（take/take_mth 锁内共用；
     *        全局号=槽位号×每块格子数+块内号）
     * @return >=0 全局位置号；-1=链空（走扩块）
     * @note 块取尽（满）摘链头；防御：链头块弹不出号（不变式被破坏）摘链收敛
     */
    int32 take_chain(T *&o_buf);

    /**
     * @brief 扩一块：单线程路径（先占位再申请再登记挂链，无锁直行）
     * @return 0=成功（新块已挂链）；LBERR_OBJ_IS_FULL=块槽数用尽；
     *         LBERR_MEM_ALLOC_FAIL=供给失败类（槽位已还栈，可重试）
     */
    int32 expand_block();

    /**
     * @brief 扩一块：多线程路径（扩块临界区）
     * @return 0=成功（含链上已有空位块）；LBERR_OBJ_IS_FULL=块槽数用尽；
     *         LBERR_MEM_ALLOC_FAIL=供给失败类
     * @note 锁序恒为 expand_lock 外、mlock 内。流程：expand_lock 内持
     *       mlock 复查链仍空（已有空位块就不扩）→锁内占位（水线在锁内
     *       推进）→mlock 外申请块立内嵌池（慢路径不挡链上操作）→mlock
     *       内登记挂链（块未可见无竞争）；失败槽位还栈（水线不回退）
     */
    int32 expand_block_mth();

    /**
     * @brief 向供给器要一块并块内立内嵌池（扩块路径共用）
     * @param[in] slot 块槽位号（传给供给器记账）
     * @return 0=成功；LBERR_MEM_ALLOC_FAIL=供给失败/块首错位/实返与标准
     *         值不一致（同款块契约）；其余为内嵌池 init 错误码（防御路径）
     * @note 清零内嵌头区（供给方可能给脏内存）后首用挂接；失败时块已归还
     *       供给器、槽位由调用方还栈
     */
    int32 supply_block(int32 slot, void *&o_buf, int64 &o_real);

    /** @brief 登记新块并挂链头；首块把实返供给值定成同款块标准值记入头部
     *         （此后每块互核，防两代内存混挂） */
    void register_block(int32 slot, void *buf, int64 real);

    /**
     * @brief 占一个块槽位：先弹回收栈（空块归还的槽位复用），栈空从头内
     *        水线取新并推进水线
     * @return >=0 块槽位号；-1=块槽数用尽（容量顶）
     * @note 水线只进不退：供给方账上的槽位号恒落水线内，崩溃后线内缺口
     *       就是空槽
     */
    int32 pop_slot();

    /** @brief 还一个块槽位入回收栈（压栈先写后露、弹栈只读压过的位置；水线不回退） */
    void push_slot(int32 slot);

    /** @brief 挂块到空闲块链头（申请总从链头块取，刚腾出空位的块最先被用上） */
    void link_block_head(int32 slot);

    /** @brief 摘链头块：链头推进到下一块、新链头补挂 prev，被摘块复位不在链上 */
    void unlink_block_head();

    /** @brief 摘除链上任意位置的块（双向链前驱后继互相搭接；空块归还时该块可能在链中间） */
    void unlink_block(int32 slot);
  };

  // ---- pool_expand 类外定义（复杂实现，头文件内供各翻译单元实例化）----

  template <typename T, typename ALLOC>
  int32 pool_expand<T, ALLOC>::used_block_num() const
  {
    if (unlikely(NULL == head))
      return 0;
    int32 wm = atomic_load32(&head->block_max_pos);               // 占位过的槽位数
    int32 stack_free = block_num - atomic_load32(&free_slot_pos); // 回收栈内空槽数
    int32 tn = wm - stack_free;
    if (unlikely(tn < 0))
      tn = 0; // 并发在途的瞬时负偏差，钳 0（估算口径）
    return (likely(tn < block_num)) ? tn : block_num;
  }

  template <typename T, typename ALLOC>
  int32 pool_expand<T, ALLOC>::free_block_num() const
  {
    if (unlikely(NULL == head))
      return 0;
    return block_num - used_block_num();
  }

  template <typename T, typename ALLOC>
  int32 pool_expand<T, ALLOC>::init(int32 it_num, int32 max_cache_num, ALLOC *ia)
  {
    if (unlikely(NULL != head))
      return 0; // 已绑定静默返回（家族口径：入口第一步）
    if (unlikely(ia == nullptr))
      return LBERR_ARGV_WRONG;
    int32 bnum = 0;
    int32 ret = check_args(it_num, max_cache_num, bnum);
    if (unlikely(ret != 0))
      return ret;

    // [头部 | blocks 数组 | 空闲槽位栈] 一体块：块首按 ctl_align 过对齐
    // 申请（头部与数组元素同时达标），close 整块对称释放
    int64 ctl_size = (int64)sizeof(pool_expand_head) + (int64)bnum * ((int64)sizeof(pool_block_info) + (int64)sizeof(int32));
    char *buf = static_cast<char *>(comm_utils::aligned_malloc((size_t)ctl_size, ctl_align()));
    if (unlikely(NULL == buf))
      return LBERR_MEM_ALLOC_FAIL;

    pool_expand_head *h = new (buf) pool_expand_head();
    bind_ctl(h,
             reinterpret_cast<pool_block_info *>(buf + sizeof(pool_expand_head)),
             reinterpret_cast<int32 *>(buf + sizeof(pool_expand_head) + (int64)bnum * (int64)sizeof(pool_block_info)),
             it_num, bnum);
    for (int32 i = 0; i < bnum; i++)
      new (&blocks[i]) pool_block_info(); // 槽位数组逐个构造（含内嵌池句柄复位）
    format_new_head(it_num, bnum, 0);     // 归属内部申请（立头放行）
    allocator = ia;
    return 0;
  }

  template <typename T, typename ALLOC>
  int32 pool_expand<T, ALLOC>::init(pool_expand_head *pshm_head, std::vector<pool_block_inargv> &block_arr,
                                    int32 it_num, int32 max_cache_num, ALLOC *ia)
  {
    if (unlikely(NULL != head))
      return 0; // 已绑定静默返回（家族口径：入口第一步）
    if (unlikely(ia == nullptr))
      return LBERR_ARGV_WRONG;
    int32 bnum = 0;
    int32 ret = check_args(it_num, max_cache_num, bnum);
    if (unlikely(ret != 0))
      return ret;
    if (unlikely(NULL == pshm_head))
      return LBERR_ARGV_WRONG;
    // 头内整址/原子访问，描述头错位不可挂
    if (unlikely(((int64)(intptr_t)pshm_head & ((int64)alignof(pool_expand_head) - 1)) != 0))
      return LBERR_ARGV_WRONG;

    if (unlikely(atomic_load32(&pshm_head->state) == 2))
    {
      // ---- 待删除续删：上次 close 销毁中途崩——账本即进度真相（已还的
      // 不在账上），余块逐块按号归还（重放幂等），头清零后走首用立头 ----
      for (size_t k = 0; k < block_arr.size(); k++)
      {
        if (likely(NULL != block_arr[k].block_mem))
          ia->release(block_arr[k].block_mem, block_arr[k].block_mem_size,
                         block_align(), block_arr[k].block_pos);
      }
      block_arr.clear(); // 条目已还，防首用重复挂接
      std::memset((void *)pshm_head, 0, sizeof(pool_expand_head));
    }

    if (atomic_load32(&pshm_head->state) != 1)
    {
      // 首用立头：无头之块拒收（管理器账上不该有本池的块——有则账本或
      // 传参有错），头区域须为清零的新页
      if (unlikely(!block_arr.empty()))
        return LBERR_ARGV_WRONG;

      pool_block_info *bi = NULL;
      int32 *sarr = NULL;
      ret = alloc_arrays(bnum, bi, sarr);
      if (unlikely(ret != 0))
        return ret;
      bind_ctl(pshm_head, bi, sarr, it_num, bnum);
      format_new_head(it_num, bnum, 1); // 归属共享内存（块与头都归供给方）
      allocator = ia;
      return 0;
    }

    // 重启恢复：参数互核（供给方账本与头部两本账对上才可挂）
    pool_expand_head *h = pshm_head;
    if (unlikely(h->is_inshm != 1 || h->it_num_per_block != it_num || h->block_num != bnum))
      return LBERR_ARGV_WRONG;
    if (unlikely(h->block_max_pos < 0 || h->block_max_pos > bnum))
      return LBERR_ARGV_WRONG; // 水线越界：头账损坏拒绝
    if (unlikely(!block_arr.empty() && h->block_mem_size == 0))
      return LBERR_ARGV_WRONG; // 账上有块却没有同款块标准值：头账损坏拒绝
    for (size_t k = 0; k < block_arr.size(); k++)
    {
      const pool_block_inargv &e = block_arr[k];
      if (unlikely(e.block_pos < 0 || e.block_pos >= h->block_max_pos))
        return LBERR_ARGV_WRONG; // 供给方账上的槽位号必须落水线内（先占位后申请的不变式）
      if (unlikely(NULL == e.block_mem))
        return LBERR_ARGV_WRONG;
      if (unlikely(((uint64)(intptr_t)e.block_mem & ((uint64)block_align() - 1)) != 0))
        return LBERR_ARGV_WRONG; // 块首错位：内嵌池头/号栈/数据对齐的语义前提
      if (unlikely(e.block_mem_size != h->block_mem_size))
        return LBERR_ARGV_WRONG; // 同款块：每块大小与标准值精确一致（防两代内存混挂）
    }

    {
      pool_block_info *bi = NULL;
      int32 *sarr = NULL;
      ret = alloc_arrays(bnum, bi, sarr);
      if (unlikely(ret != 0))
        return ret;
      bind_ctl(h, bi, sarr, it_num, bnum);
    }

    // 逐块挂接内嵌池（失败回滚：解绑已挂接的、销毁进程内数组、复位绑定）
    for (size_t k = 0; k < block_arr.size(); k++)
    {
      const pool_block_inargv &e = block_arr[k];
      if (unlikely(NULL != blocks[e.block_pos].block_mem))
      {
        unbind_shm_attach(); // 槽位号重复（账本损坏）
        return LBERR_ARGV_WRONG;
      }
      ret = attach_block(e.block_pos, e.block_mem, e.block_mem_size);
      if (unlikely(ret != 0))
      {
        unbind_shm_attach();
        return ret;
      }
    }

    // 重建空闲槽位栈：[0, 水线) 内不在供给方账上的槽位都是空槽（含扩展
    // 中途崩溃的占位缺口），[水线, 块槽数) 走水线取新
    for (int32 i = 0; i < h->block_max_pos; i++)
      if (unlikely(NULL == blocks[i].block_mem))
        push_slot(i);

    // 重建空闲块链：有空位（含全空——刚重立的半成品块）的活块挂链
    for (int32 i = 0; i < bnum; i++)
      if (likely(NULL != blocks[i].block_mem) && blocks[i].op.free_num() > 0)
        link_block_head(i);

    h->mlock.init(); // 复位崩溃可能残留持锁的自旋锁（init 单线程，复位安全）
    allocator = ia;
    return 0;
  }

  template <typename T, typename ALLOC>
  void pool_expand<T, ALLOC>::close()
  {
    // 原子抢占解绑权：并发 close 唯一者拿到旧头部，其余直接返回
    pool_expand_head *th = atomic_exchange_ptr(&head, (pool_expand_head *)NULL);
    if (unlikely(NULL == th))
      return;

    // 唯一收尾者独取快照（head 已换出，无并发收尾者）
    pool_block_info *tb = blocks;
    int32 tbn = block_num;
    bool t_shm = (th->is_inshm == 1);
    int64 tsize = th->block_mem_size;
    blocks = NULL;
    free_slot_arr = NULL;
    free_slot_pos = 0;
    free_block_head = BLOCK_CHAIN_END;
    it_num_per_block = 0;
    block_num = 0;

    if (likely(NULL != tb))
    {
      // 先解绑后归还（同槽位内）：内嵌池 close 判别 is_inshm 要读块首内
      // 嵌头（头住在块内存里），须在块内存归还前完成，否则读已释放内存
      for (int32 i = 0; i < tbn; i++)
      {
        void *mem = tb[i].block_mem;
        tb[i].~pool_block_info();
        if (unlikely(NULL != mem))
          allocator->release(mem, tsize, block_align(), i); // 活块经供给器归还（按号销账；堆与 shm 同款——close 即销毁）
      }
      if (t_shm)
      {
        // 先立牌 state=2（销毁进行中——崩在归还/清零任何点，下次 init 见
        // 2 按账续删：账上余块逐块归还后走首用立头，见 init 待删除分支）
        atomic_store32(&th->state, 2);
        if (likely(NULL != tb))
          comm_utils::aligned_free((void *)tb);
        std::memset((void *)th, 0, sizeof(pool_expand_head)); // shm：池头清零（归 0，留给下次首用立头）
      }
      else if (likely(NULL != tb))
        comm_utils::aligned_free((void *)th);
    }
    allocator = nullptr;
  }

  template <typename T, typename ALLOC>
  int32 pool_expand<T, ALLOC>::check_args(int32 it_num, int32 max_num, int32 &o_bnum)
  {
    if (unlikely(it_num <= 0 || max_num <= 0))
      return LBERR_ARGV_WRONG;
    int64 bnum = ((int64)max_num + it_num - 1) / it_num; // 向上取整折算
    if (unlikely(bnum > (int64)0x7ffffff0 || bnum * (int64)it_num > (int64)0x7ffffff0))
      return LBERR_ARGV_WRONG; // 容量越 int32 硬顶：全局位置号发不出去
    o_bnum = (int32)bnum;
    return 0;
  }

  template <typename T, typename ALLOC>
  int32 pool_expand<T, ALLOC>::alloc_arrays(int32 bnum, pool_block_info *&o_bi, int32 *&o_sarr)
  {
    int64 asize = (int64)bnum * ((int64)sizeof(pool_block_info) + (int64)sizeof(int32));
    char *buf = static_cast<char *>(comm_utils::aligned_malloc((size_t)asize, arr_align()));
    if (unlikely(NULL == buf))
      return LBERR_MEM_ALLOC_FAIL;
    pool_block_info *bi = reinterpret_cast<pool_block_info *>(buf);
    int32 *sarr = reinterpret_cast<int32 *>(buf + (int64)bnum * (int64)sizeof(pool_block_info));
    for (int32 i = 0; i < bnum; i++)
      new (&bi[i]) pool_block_info();
    o_bi = bi;
    o_sarr = sarr;
    return 0;
  }

  template <typename T, typename ALLOC>
  void pool_expand<T, ALLOC>::unbind_shm_attach()
  {
    if (NULL != blocks)
    {
      for (int32 i = 0; i < block_num; i++)
      {
        if (NULL != blocks[i].block_mem)
        {
          blocks[i].op.close(); // 内嵌池 is_inshm=1：只解绑不动块内存
          blocks[i].block_mem = NULL;
        }
        blocks[i].~pool_block_info();
      }
      comm_utils::aligned_free((void *)blocks);
    }
    head = NULL;
    blocks = NULL;
    free_slot_arr = NULL;
    free_slot_pos = 0;
    free_block_head = BLOCK_CHAIN_END;
    it_num_per_block = 0;
    block_num = 0;
  }

  template <typename T, typename ALLOC>
  void pool_expand<T, ALLOC>::bind_ctl(pool_expand_head *h, pool_block_info *bi,
                                       int32 *sarr, int32 itnum, int32 bnum)
  {
    head = h;
    blocks = bi;
    free_slot_arr = sarr;
    atomic_store32(&free_slot_pos, bnum); // 槽位栈空（界标=栈顶上界；init 单线程无并发）
    free_block_head = BLOCK_CHAIN_END;
    it_num_per_block = itnum;
    block_num = bnum;
  }

  template <typename T, typename ALLOC>
  void pool_expand<T, ALLOC>::format_new_head(int32 it_num, int32 bnum, int32 is_inshm)
  {
    pool_expand_head *h = head;
    atomic_store32(&h->state, 0); // 立头期间必为 0（防御式）
    h->mlock.init();
    h->is_inshm = is_inshm;
    h->it_num_per_block = it_num;
    h->block_num = bnum;
    h->block_max_pos = 0;         // 水线归 0：还没占过位
    h->block_mem_size = 0;        // 同款块标准值：首块登记时定值
    atomic_store32(&h->state, 1); // 放行
  }

  template <typename T, typename ALLOC>
  int32 pool_expand<T, ALLOC>::attach_block(int32 slot, void *mem, int64 mem_size)
  {
    pool_fixed_head *ih = reinterpret_cast<pool_fixed_head *>(mem);
    if (atomic_load32(&ih->state) != 1)
      std::memset((void *)ih, 0, sizeof(pool_fixed_head)); // 半成品块：清零内嵌头区重立
    int32 ret = blocks[slot].op.init(ih, (char *)mem + head_pad(),
                                     mem_size - head_pad(), it_num_per_block, 1);
    if (unlikely(ret != 0))
      return ret;
    blocks[slot].block_mem = mem;
    return 0;
  }

  template <typename T, typename ALLOC>
  int32 pool_expand<T, ALLOC>::take_chain(T *&o_buf)
  {
    while (free_block_head != BLOCK_CHAIN_END)
    {
      int32 slot = free_block_head;
      pool_block_info &bi = blocks[slot];
      T *p = NULL;
      int32 in_pos = bi.op.take(p);
      if (likely(in_pos >= 0))
      {
        if (bi.op.free_num() == 0)
          unlink_block_head(); // 块满：摘链头（新链头补挂 prev）
        o_buf = p;
        return slot * it_num_per_block + in_pos;
      }
      unlink_block_head(); // 防御：链头块空即摘，链上不留取不出的块
    }
    return -1;
  }

  template <typename T, typename ALLOC>
  int32 pool_expand<T, ALLOC>::expand_block()
  {
    int32 slot = pop_slot(); // 先占位（水线在占位时前进）
    if (unlikely(slot < 0))
      return LBERR_OBJ_IS_FULL;
    void *buf = NULL;
    int64 real = 0;
    int32 rc = supply_block(slot, buf, real);
    if (unlikely(rc != 0))
    {
      push_slot(slot); // 槽位还栈（水线不回退）
      return rc;
    }
    register_block(slot, buf, real);
    return 0;
  }

  template <typename T, typename ALLOC>
  int32 pool_expand<T, ALLOC>::expand_block_mth()
  {
    expand_lock.lock();
    head->mlock.lock();
    if (unlikely(free_block_head != BLOCK_CHAIN_END))
    {
      // 权威复查：链上已有空位块，不必扩（容量与链只在 init/本临界区/锁内变化）
      head->mlock.unlock();
      expand_lock.unlock();
      return 0;
    }
    int32 slot = pop_slot(); // 先占位（水线在锁内推进：供给方账上号恒<水线）
    head->mlock.unlock();
    if (unlikely(slot < 0))
    {
      expand_lock.unlock();
      return LBERR_OBJ_IS_FULL;
    }

    void *buf = NULL;
    int64 real = 0;
    int32 rc = supply_block(slot, buf, real); // 申请与立头在 mlock 外
    if (unlikely(rc != 0))
    {
      head->mlock.lock();
      push_slot(slot); // 槽位还栈（水线不回退）
      head->mlock.unlock();
      expand_lock.unlock();
      return rc;
    }

    head->mlock.lock();
    register_block(slot, buf, real); // 登记挂链（块未可见无竞争）
    head->mlock.unlock();
    expand_lock.unlock();
    return 0;
  }

  template <typename T, typename ALLOC>
  int32 pool_expand<T, ALLOC>::supply_block(int32 slot, void *&o_buf, int64 &o_real)
  {
    int64 need = need_block_size(it_num_per_block);
    void *buf = NULL;
    int64 real = allocator->alloc(buf, need, block_align(), slot);
    if (unlikely(real < need || NULL == buf))
    {
      if (NULL != buf)
        allocator->release(buf, real, block_align(), slot); // 实返不足：块归还按供给失败处理
      return LBERR_MEM_ALLOC_FAIL;
    }
    if (unlikely(((uint64)(intptr_t)buf & ((uint64)block_align() - 1)) != 0))
    {
      allocator->release(buf, real, block_align(), slot); // 块首错位：内嵌池头/号栈/数据对齐的语义前提
      return LBERR_MEM_ALLOC_FAIL;
    }
    if (unlikely(head->block_mem_size != 0 && real != head->block_mem_size))
    {
      allocator->release(buf, real, block_align(), slot); // 同款块契约：此后每块实返须与标准值一致
      return LBERR_MEM_ALLOC_FAIL;
    }

    // 块内立内嵌池：内嵌头区清零后首用挂接（is_inshm=1：块内存归供给器，
    // 内嵌池 close 只解绑）
    pool_fixed_head *ih = reinterpret_cast<pool_fixed_head *>(buf);
    std::memset((void *)ih, 0, sizeof(pool_fixed_head));
    int32 ret = blocks[slot].op.init(ih, (char *)buf + head_pad(),
                                     real - head_pad(), it_num_per_block, 1);
    if (unlikely(ret != 0))
    {
      allocator->release(buf, real, block_align(), slot); // 防御（参数已校验，不会走到）
      return ret;
    }
    o_buf = buf;
    o_real = real;
    return 0;
  }

  template <typename T, typename ALLOC>
  void pool_expand<T, ALLOC>::register_block(int32 slot, void *buf, int64 real)
  {
    if (head->block_mem_size == 0)
      head->block_mem_size = real; // 首块定标准值（同款块口径）
    blocks[slot].block_mem = buf;
    link_block_head(slot);
  }

  template <typename T, typename ALLOC>
  int32 pool_expand<T, ALLOC>::pop_slot()
  {
    int32 sp = atomic_load32(&free_slot_pos);
    if (likely(sp < block_num))
    {
      int32 slot = free_slot_arr[sp]; // 回收槽位复用（弹栈只读压栈写过的位置）
      atomic_store32(&free_slot_pos, sp + 1);
      return slot;
    }
    int32 w = atomic_load32(&head->block_max_pos);
    if (unlikely(w >= block_num))
      return -1;                                 // 容量顶：块槽数（=最大缓存数量折算）用尽
    atomic_store32(&head->block_max_pos, w + 1); // 水线先走（先占位、再申请）
    return w;
  }

  template <typename T, typename ALLOC>
  void pool_expand<T, ALLOC>::push_slot(int32 slot)
  {
    int32 sp = atomic_load32(&free_slot_pos) - 1;
    free_slot_arr[sp] = slot;
    atomic_store32(&free_slot_pos, sp);
  }

  template <typename T, typename ALLOC>
  void pool_expand<T, ALLOC>::link_block_head(int32 slot)
  {
    pool_block_info &bi = blocks[slot];
    bi.prev_free = BLOCK_CHAIN_END;
    bi.next_free = free_block_head;
    if (free_block_head != BLOCK_CHAIN_END)
      blocks[free_block_head].prev_free = slot;
    free_block_head = slot;
  }

  template <typename T, typename ALLOC>
  void pool_expand<T, ALLOC>::unlink_block_head()
  {
    pool_block_info &bi = blocks[free_block_head];
    int32 tn = bi.next_free;
    free_block_head = tn;
    if (tn != BLOCK_CHAIN_END)
      blocks[tn].prev_free = BLOCK_CHAIN_END;
    bi.next_free = BLOCK_NOT_CHAIN;
    bi.prev_free = BLOCK_NOT_CHAIN;
  }

  template <typename T, typename ALLOC>
  void pool_expand<T, ALLOC>::unlink_block(int32 slot)
  {
    pool_block_info &bi = blocks[slot];
    int32 tp = bi.prev_free;
    int32 tn = bi.next_free;
    if (tp != BLOCK_CHAIN_END)
      blocks[tp].next_free = tn;
    else
      free_block_head = tn; // 摘的是链头
    if (tn != BLOCK_CHAIN_END)
      blocks[tn].prev_free = tp;
    bi.next_free = BLOCK_NOT_CHAIN;
    bi.prev_free = BLOCK_NOT_CHAIN;
  }

} // namespace lb_common
