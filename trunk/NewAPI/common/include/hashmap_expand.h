#pragma once

/**
 * @file hashmap_expand.h
 * @brief 可动态扩充的键值哈希表（容量受最大 kv 数约束，支持删除）
 *
 * 一本可增容的键值登记簿：目录页（篮子数组）装载过半翻倍扩容、按步长
 * 增量分拣（挂链＋奇偶链机制）；登记行（kv 节点）按块
 * 经内嵌 pool_expand 供给（发号回收、空块整块归还、位置号终身不变）；
 * 目录页与 kv 块各走一套供给器——篮子 BALLOC（bask_alloc/bask_release）
 * 与池 ALLOC，函数名分开，同一分配器类可实现两套、一份实例两用。
 *
 * 四种场景：单线程组（find/get/insert/update/erase）与 _mth 组（数据
 * 读写锁）各配 new/malloc 或共享内存两条 init；共享内存只用于单进程
 * 崩溃重启恢复（不支持多进程并发读写）。
 *
 * @note 【严重】init 须单线程调用严禁并发，先 init 成功再交其他线程；
 *       close 是销毁式（清数据还页还块、头清零——要跨重启保数据就不调
 *       close 直接退出，由恢复路径接手）；clear 清空但留表可继续用
 * @note 只读弱一致迭代走 rd_iterator（begin() 持扩容读锁、析构放；支持
 *       for 循环，表无序只从头遍历）：迭代期换页与 clear 被挡、不重不
 *       漏；契约与限制见 rd_iterator 注释
 * @note 无锁版 find/get 只许与并发 insert_mth 且扩容永不触发共用，有
 *       erase/update 流量一律 find_mth/get_mth；get 返回的是节点内值
 *       地址，该键被 erase/clear 或所在块被归还后失效
 * @note K/V 必须平凡可复制（进共享内存另不得含进程私有指针/引用）；
 *       最大 kv 数折算 kv 块槽数硬顶 0x7ffffff0，篮子数范围 [2^10,
 *       2^30]；描述头按 head_align()、目录页首按 bask_align() 对齐
 *       （init 校验），kv 块对齐转调池 block_align()
 * @note 使用细节见 docs/使用范式/哈希与数据结构.md（接口分组/供给与恢复/避坑各节）
 */

#include "comm_errno.h"
#include "comm_sys.h"
#include "matomic.h"
#include "mlock.h"
#include "mutils.h"
#include "pool_expand.h"

#include <cassert>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

#include <sched.h>

namespace lb_common
{
  /**
   * @brief 目录页上的一行索引：偶/奇两条冲突链头与待分拣标记
   *
   * 奇偶链机制（族内通行）：扩容抄页后行置待分拣、行全在偶数
   * 链，分拣按当前最高位拆到偶/奇两条链。全 int32 位置号、无指针，
   * 可整体放共享内存。
   */
  struct hash_basket
  {
    int32 need_rehash; ///< 待分拣标记：1=扩容抄页后未分拣（该行全部键在偶数链）
    int32 list_even;   ///< 偶数链头（全局 kv 位置号，-1=空）；挂链头经原子 release 发布
    int32 list_odd;    ///< 奇数链头（全局 kv 位置号，-1=空）
  };

  /**
   * @brief 整表的账本封面（固定大小，内嵌 kv 池描述头，不含变长部分）
   * @note 共享内存模式描述头放共享内存、位置固定（头存续=表存续），同
   *       类型描述头可排数组/登记表集中管理（家族口径）；内部申请模式
   *       描述头单独一块申请（init 定死不搬迁，close 释放）。is_inshm
   *       标内存归属；state 是表状态机（原子访问）：0=未立或已销毁（须
   *       为干净清零态）、1=在用、2=待删除（close 销毁进行中）——init
   *       依它分流续删/首用立头/重启恢复。目录运行态居头持久，读写热
   *       路径走操作类成员镜像（唯 rehash_pos 直读写头字段——分拣幂等
   *       撕了无害）
   */
  struct hashmap_expand_head
  {
    atomic_rwlock data_lock;       ///< 数据读写锁（_mth 组）：读者并行、链手术写者互斥；纯原子可居共享内存，恢复 init 复位
    int32 is_inshm;                ///< 内存归属：1=外部共享内存供给（close 销毁式收尾），0=内部申请（close 归还页块并释放描述头）
    int32 hash_bit;                ///< 篮子位位数（篮子数=2^本值）；恢复按页大小域 [need_bask_size(2^本值), 下层需值) 认当前目录页
    int32 kv_per_block;            ///< 每块 kv 项数（使用方参数决定，不限 2 的幂；init 后不变）
    uint64 hash_mask;              ///< 篮子掩码=2^hash_bit-1（恢复互核判撕裂：与位数不符即补齐）
    uint64 rehash_pos;             ///< 增量分拣推进位置 [0, 篮子数]（读写直走本字段——分拣幂等，撕成旧值重扫无害）
    pool_expand_head kv_pool_head; ///< 内嵌 kv 池描述头（共享内存路径用；堆路径用池自带一体块头）
    int64 rehash_intent;           ///< 分拣写前意图：0=无；非 0=正在搬移的行位置号+1——摘链前写、挂链后清零，恢复据此补挂摘挂间隙的行
    int32 kv_num;                  ///< 在链键值对数量（原子访问；崩溃后可能偏差少许，只影响扩容迟早不影响正确性）
    int32 state;                   ///< 表状态机（原子访问）：0=未立或已销毁（干净清零态）；1=在用；2=待删除（close 销毁进行中，中途崩由恢复续删）
    int64 basket_mem_size;         ///< 当前目录页实供大小（归还尺寸记录：实供只有供给方知道，恢复认页后按账目重写）
  };

  /** @brief 共享内存重启恢复传回的篮子页账目（init 挂接入参；kv 块账目
   *        另走 pool_block_inargv 数组转交内嵌池，两套账目互不混装） */
  struct hashmap_block_inargv
  {
    int64 block_mem_size; ///< 页内存实际供给大小（须落在 [need_bask_size 需值, 下层需值) 域内——可给大）
    void *block_mem;      ///< 页内存首址（须按 bask_align() 对齐）
  };

  /**
   * @brief 默认篮子内存供给器（BALLOC 概念参考实现：posix_memalign 给
   *        页、free 归还，无记账号——恢复认页凭页大小域）
   *
   * BALLOC 契约（共享内存使用方写自己的供给器类，可与池的 ALLOC 方法
   * 实现在同一个类里，一份实例两用，方法名自证调用方）：
   * - bask_alloc(o_buf, bytes, align)：取一页目录内存，页首按 align 对
   *   齐、经 o_buf 带回；返回实供字节数（>=bytes 为成功且须小于下层需
   *   值——篮子页契约，越域页会与换页残件混淆，供给处即拒；失败返 0
   *   且 o_buf 置 NULL）
   * - bask_release(buf, bytes, align)：归还页（buf 为 NULL 时不动作）
   */
  class hashmap_bask_alloc
  {
  public:
    /** @brief init 省略供给器时共用此无状态堆分配器 */
    static hashmap_bask_alloc &instance()
    {
      static hashmap_bask_alloc allocator;
      return allocator;
    }

    /** @brief 取页：posix_memalign 按对齐给页（对齐须 2 的幂且
     *         >=sizeof(void*)，bask_align 恒满足），实际供给=请求值 */
    static int64 bask_alloc(void *&o_buf, int64 bytes, size_t align)
    {
      void *p = comm_utils::aligned_malloc(bytes, align);
      if (unlikely(nullptr == p))
      {
        o_buf = NULL;
        return 0;
      }
      o_buf = p;
      return bytes;
    }

    /** @brief 归还页：free（bytes/align 是概念参数，堆 free 用不上） */
    static void bask_release(void *buf, int64 bytes, size_t align)
    {
      (void)bytes;
      (void)align;
      if (NULL != buf)
        comm_utils::aligned_free(buf);
    }
  };

  /**
   * @brief 可动态扩充的键值哈希表操作类（进程本地句柄）
   *
   * 登记簿管理员：手上目录页管键到行的索引，手下内嵌 pool_expand 管行
   * 的进销存；头部管内存归属、立头标记、在链数与目录运行态，本类记描
   * 述头地址与位数/掩码镜像（热路径不碰共享头），经内嵌池驱动 kv 库存。
   *
   * @note 【严重】init 须单线程调用严禁并发；close 可重入可并行（原子
   *       抢占解绑权，唯一抢到者收尾）
   * @note 单线程组有并发须改 _mth 组；无锁版 find/get 的并发前提与
   *       get 返回值地址的时效见文件头
   * @tparam K 键类型，必须平凡可复制
   * @tparam V 值类型，必须平凡可复制
   * @tparam HASH 哈希函数类型（仿函数：HASH()(key) 返回 uint64）
   * @tparam BALLOC 篮子内存供给器（bask_alloc/bask_release 管目录页
   *           领还，见 hashmap_bask_alloc 契约；默认堆供给器）
   * @tparam ALLOC kv 块供给器（内嵌 pool_expand 的模板参数，kv 块领还
   *           全归池管；默认堆供给器）
   */
  template <typename K, typename V, typename HASH,
            typename BALLOC = hashmap_bask_alloc, typename ALLOC = pool_expand_alloc>
  class hashmap_expand
  {
  public:
    // ==================== 单线程读写接口（读写在同一线程）====================

    /**
     * @brief 按键查找并拷贝取出值（无锁）
     * @param[out] o_val 返回找到的值（未找到时不改动）
     * @param[in] key 要查找的键
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在
     * @note 无锁读：链头原子 acquire 读与插入侧 release 发布配对；并发
     *       前提见文件头（有 erase/update 流量改用 find_mth）
     */
    FORCE_INLINE int32 find(V &o_val, const K &key) const
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      uint64 tmask = __atomic_load_n(&hash_mask, __ATOMIC_ACQUIRE);
      if (unlikely(tmask == 0))
        return LBERR_OBJ_NOT_HAVE;
      hash_basket *tb = atomic_load_ptr(&basks);
      hash_kv *pkv = find_node(key, tb[(uint64)HASH()(key) & tmask]);
      if (likely(pkv != nullptr))
      {
        o_val = pkv->val;
        return 0;
      }
      return LBERR_OBJ_NOT_HAVE;
    }

    /**
     * @brief 按键查找并零拷贝取值地址（无锁）
     * @param[out] o_val 返回值地址（未找到时不改动）
     * @param[in] key 要查找的键
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在
     * @note 同 find 的无锁读路径与并发前提；地址时效见文件头
     */
    FORCE_INLINE int32 get(V *&o_val, const K &key) const
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      uint64 tmask = __atomic_load_n(&hash_mask, __ATOMIC_ACQUIRE);
      if (unlikely(tmask == 0))
        return LBERR_OBJ_NOT_HAVE;
      hash_basket *tb = atomic_load_ptr(&basks);
      hash_kv *pkv = find_node(key, tb[(uint64)HASH()(key) & tmask]);
      if (likely(pkv != nullptr))
      {
        o_val = &(pkv->val);
        return 0;
      }
      return LBERR_OBJ_NOT_HAVE;
    }

    /**
     * @brief 登记键值对（键已存在返回 HAVE_EXIST 不改值，无锁）
     * @param[in] key 要登记的键
     * @param[in] val 要登记的值
     * @return int32 0 成功；LBERR_OBJ_HAVE_EXIST 键已存在；
     *         LBERR_OBJ_IS_FULL 容量已达上限；LBERR_MEM_ALLOC_FAIL
     *         供给器给不出内存/供给块错位（结构与存量数据完好，可重
     *         试）；LBERR_ARGV_WRONG 新目录页位数越顶
     */
    int32 insert(const K &key, const V &val);

    /**
     * @brief 读写在同一线程：不存在则插入、存在则整值更新（无锁）
     *
     * 现实操作：查重命中就地把该行值改成新值（免"先 insert 撞
     * HAVE_EXIST 再 update"两趟）；未命中落一行新登记（同 insert 全流程
     * 含扩容）。查重与改值/落行一步完成（单线程无并发者）。
     * @param[in] key 要登记/改值的键
     * @param[in] val 新值（插入与更新同值语义）
     * @return int32 1=新插入，0=更新了已存在的键，
     * LBERR_OBJ_IS_FULL 表示容量已达上限（kv 块槽数用尽），
     * LBERR_MEM_ALLOC_FAIL 表示供给器给不出内存/供给块错位（结构与存量
     * 数据完好，可重试），LBERR_ARGV_WRONG 表示新目录页位数越顶
     */
    int32 insert_update(const K &key, const V &val);

    /**
     * @brief 按键就地改值（回调式，无锁）——唯一的 update
     * @param[in] key 要改值的键
     * @param[in] func 值更新回调（形如 void(V &val)，就地改 val 的部分
     *            字段；整值替换写 v = newval）
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在
     * @note 与无锁读并存在数据竞争，无锁读契约场景下禁止调用；lambda
     *       不得抛异常、不得再调本表接口
     */
    template <typename F>
    FORCE_INLINE int32 update(const K &key, F func)
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      if (unlikely(hash_mask == 0))
        return LBERR_OBJ_NOT_HAVE;
      hash_kv *pkv = find_node(key, basks[(uint64)HASH()(key) & hash_mask]);
      if (likely(pkv != nullptr))
      {
        func(pkv->val);
        return 0;
      }
      return LBERR_OBJ_NOT_HAVE;
    }

    /**
     * @brief 按键注销登记（无锁）
     * @param[in] key 要注销的键
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在
     * @note 先摘链后还号（旧位置号可复用）；有并发须改用 erase_mth
     */
    int32 erase(const K &key);

    /**
     * @brief 按键注销登记并带回旧值（无锁）
     * @param[out] o_val 返回被注销的旧值（键不存在时不改动）
     * @param[in] key 要注销的键
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在
     */
    int32 erase(V &o_val, const K &key);

    // ==================== 多线程读写接口（_mth 后缀）====================

    /**
     * @brief 按键查找并拷贝取出值（数据读锁，读者并行）
     * @param[out] o_val 返回找到的值（未找到时不改动）
     * @param[in] key 要查找的键
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在
     * @note 持读锁与链手术写者互斥，任意并发安全；满足无锁读契约时用
     *       find() 更快
     */
    FORCE_INLINE int32 find_mth(V &o_val, const K &key) const
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      head->data_lock.read_lock();
      if (unlikely(hash_mask == 0))
      {
        head->data_lock.read_unlock();
        return LBERR_OBJ_NOT_HAVE;
      }
      hash_kv *pkv = find_node(key, basks[(uint64)HASH()(key) & hash_mask]);
      if (likely(pkv != nullptr))
      {
        o_val = pkv->val;
        head->data_lock.read_unlock();
        return 0;
      }
      head->data_lock.read_unlock();
      return LBERR_OBJ_NOT_HAVE;
    }

    /**
     * @brief 按键查找并零拷贝取值地址（数据读锁）
     * @param[out] o_val 返回值地址（未找到时不改动）
     * @param[in] key 要查找的键
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在
     * @note 地址时效见文件头（读锁不保护离开临界区后的地址存续）
     */
    FORCE_INLINE int32 get_mth(V *&o_val, const K &key) const
    {
      assert(NULL != head && atomic_load32(&head->state) == 1);
      head->data_lock.read_lock();
      if (unlikely(hash_mask == 0))
      {
        head->data_lock.read_unlock();
        return LBERR_OBJ_NOT_HAVE;
      }
      hash_kv *pkv = find_node(key, basks[(uint64)HASH()(key) & hash_mask]);
      if (likely(pkv != nullptr))
      {
        o_val = &(pkv->val);
        head->data_lock.read_unlock();
        return 0;
      }
      head->data_lock.read_unlock();
      return LBERR_OBJ_NOT_HAVE;
    }

    /**
     * @brief 登记键值对（数据写锁串行写者；领号在锁外经池自锁）
     * @param[in] key 要登记的键
     * @param[in] val 要登记的值
     * @return int32 同 insert（0 成功/HAVE_EXIST/IS_FULL/
     *         MEM_ALLOC_FAIL 可重试/ARGV_WRONG 位数越顶）
     * @note 换页抄头期间见 expanding 标记放锁让路重试（领到的号留手）；
     *       与无锁版 find/get 并发时受无锁读契约约束
     */
    int32 insert_mth(const K &key, const V &val);

    /**
     * @brief 多线程读写：不存在则插入、存在则整值更新（数据写锁，读-判-改/落原子）
     *
     * 现实操作：同 insert_update 语义，多线程场景使用——查重与改值/落行
     * 在同一数据写锁临界区，并发对同键的 upsert 串行化不丢更新；领格在
     * 数据锁外经池的 take_mth；换页抄头期间让路重试（同 insert_mth）。
     * @param[in] key 要登记/改值的键
     * @param[in] val 新值（插入与更新同值语义）
     * @return int32 1=新插入，0=更新了已存在的键；错误码同 insert_mth
     */
    int32 insert_update_mth(const K &key, const V &val);

    /**
     * @brief 按键就地改值（回调式，数据写锁）——唯一的 update
     * @param[in] key 要改值的键
     * @param[in] func 值更新回调（形如 void(V &val)，就地改部分字段）
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在
     * @note 查行与改值在同一临界区，读-改-写原子（并发同键部分更新不互
     *       相覆盖）；lambda 不得抛异常（跳过解锁表被卡死）、不得再调
     *       本表接口（写锁不可重入，自死锁）
     */
    template <typename F>
    int32 update_mth(const K &key, F func);

    /**
     * @brief 按键注销登记（数据写锁；还号在锁外经池自锁）
     * @param[in] key 要注销的键
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在
     */
    int32 erase_mth(const K &key);

    /**
     * @brief 按键注销登记并带回旧值（数据写锁）
     * @param[out] o_val 返回被注销的旧值（键不存在时不改动）
     * @param[in] key 要注销的键
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在
     */
    int32 erase_mth(V &o_val, const K &key);

    /**
     * @brief 只读弱一致迭代器（多线程协议；begin() 持扩容读锁、析构放）
     *
     * 一名抄账员：构造（只在 begin() 里，私有）时让位自旋（expand_waiters
     * ≠0=换页/clear 写者在途，sched_yield 等它清场——防读者优先下写者
     * 饿死）后拿扩容读锁，缓存目录页与掩码快照并扫到首条；持锁期间换页
     * 不可能发生（提交与旧页归还都在扩容写锁内），缓存终身有效。++ 前移
     * 一条，必要时逐行拿数据读锁把整行偶+奇两条链的键值对抄进自带缓冲
     * （一行一条锁段，锁内链结构一致），解引用给的是缓冲内副本的引用
     * （活到下一次 ++/reset）。多迭代器并行（扩容读锁多读者）。表无序，
     * 只支持从头遍历（无按 key 续遍——从任意键起遍历对无序表无意义）。
     *
     * 弱一致口径：begin 时在链的键与游标推进行到各篮时在链的键各恰好吐
     * 一次（迭代期换页被挡、行号不动——不重不漏）；已过游标的行新插的
     * 键忽略（豁免），未到的行到达时在链即吐；并发 erase 的键吐到与否
     * 随该行快照时点。
     *
     * 与 vec rd_iterator 同面（begin/end、operator++、operator*、比较 !=、支持 for 循环）但非拷
     * 贝、无 begin(from) 断点续遍的根由：本表换页释放旧目录页且行号跨
     * 扩容重排（旧奇链搬 行+旧篮子数），vec 槽位号跨搬迁稳定——保不重
     * 不漏必须整个迭代期冻结目录页，扩容读锁终身持有使拷贝/赋值不可行
     * （两份析构各放一次锁=无主放锁）。C++17 保证省略使 begin() 按值返
     * 回不发生拷贝移动，拷贝移动全删仍可 for 循环。
     *
     * 契约：
     * - 循环体内不得调本表 insert（到阈值触发换页=写锁睡等自己手里的
     *   读锁，自死锁）；erase/update 不碰扩容锁，无碍
     * - 迭代器不得做长寿对象（类成员/全局/容器囤放=长期占读锁，换页与
     *   clear 被挡、阈值插入睡死）；只在使用的那个作用域里 begin
     * - 重开一轮不支持 `it = m.begin()` 赋值（禁移动）——换作用域重新
     *   begin
     * - close 前迭代器必须已析构（容器通用契约：close 不拿扩容锁）
     * - 存在迭代器期间写操作必须走 _mth 接口（单线程组与本迭代器混用
     *   是数据竞争）
     *
     * @note 表未初始化：断言拦截；release 防御落终点态（不拿锁，解引用
     *       断言拦、与 end() 相等——构造函数报不了错码的兜底）；懒申
     *       空表（目录页未立）同为立即终点，不算错误
     */
    class rd_iterator
    {
    public:
      /** @brief 析构：持锁则放扩容读锁（循环 break/return 同样走到这里） */
      ~rd_iterator();

      /**
       * @brief 前移到下一条（缓冲推进；缓冲尽则推进行：数据读锁内整行
       *        偶+奇链抄进缓冲）
       * @return 自增后的迭代器自身；已在终点再自增是空操作
       */
      rd_iterator &operator++();

      /** @brief 当前条目（缓冲内副本的引用；活到下一次 ++/reset，支持 auto &[k, v]） */
      const std::pair<K, V> &operator*() const;

      /** @brief 当前条目指针（缓冲内副本；时效同 operator*） */
      const std::pair<K, V> *operator->() const;

      /** @brief 初始构造，权限转移，并清除 a */
      rd_iterator(rd_iterator &&a) noexcept;

      /** @brief 提前收工：放读锁落空态（幂等；析构同径） */
      void reset();

      /** @brief 禁拷贝：扩容读锁持有权独占（两份析构各放一次=无主放锁） */
      rd_iterator(const rd_iterator &) = delete;
      /** @brief 禁拷贝赋值（含 it = m.begin() 重开一轮——换作用域重新 begin） */
      rd_iterator &operator=(const rd_iterator &) = delete;
      /** @brief 禁移动赋值 */
      rd_iterator &operator=(rd_iterator &&) = delete;

      friend inline bool operator==(const rd_iterator &a, const rd_iterator &b)
      {
        if (b.is_end())
          return a.is_end();
        if (!a.is_end())
        {
          if (a.host != b.host || a.cursor != b.cursor)
            return false;
          if (a.bpos < a.buf.size() && b.bpos < b.buf.size())
          {
            return a.buf[a.bpos].first == b.buf[b.bpos].first;
          }
        }
        return false;
      }

      friend inline bool operator!=(const rd_iterator &a, const rd_iterator &b)
      {
        return !(a == b);
      }

    private:
      friend class hashmap_expand;

      /** @brief 私有构造（begin() 唯一入口）：让位自旋→拿扩容读锁→缓存目录页/掩码→扫到首条 */
      explicit rd_iterator(hashmap_expand &t);
      /** 私有默认构造，end() 使用 */
      rd_iterator() : host(NULL), holding(false), finished(true), page(NULL),
                      mask(0), cursor(0), buf(), bpos(0) {}

      /** @brief 是否空态或已走完（终点哨兵比较口径） */
      inline bool is_end() const
      {
        return (finished || nullptr == host);
      }

      /** @brief 从游标起扫下一个非空行抄齐（当前条目=该行首条）；行走尽落终点态 */
      void scan();

      hashmap_expand *host;             ///< 宿主表指针（NULL=空态：未初始化兜底或已收工）
      bool holding;                     ///< 扩容读锁持有标记（空态恒 false；终点态仍持锁到析构）
      bool finished;                    ///< 行走完标记（true=与 end() 相等；锁仍持有到析构/reset）
      hash_basket *page;                ///< 构造时缓存的目录页（持读锁期间不换）
      uint64 mask;                      ///< 缓存掩码（篮子数-1；0=懒申空表无页）
      uint64 cursor;                    ///< 下一个待抄行号
      std::vector<std::pair<K, V>> buf; ///< 当前非空行键值抄本（一行一条锁段抄齐，跨行复用）
      size_t bpos;                      ///< 已吐条数（含当前条目）：operator* 取 buf[bpos-1]
    };

    /**
     * @brief 取只读迭代器（从头遍历的唯一入口）：让位自旋→持扩容读锁→
     *        缓存页/掩码→扫到首条
     * @return 从头起的迭代器（表未初始化时断言拦截，release 落终点态）
     * @note C++17 保证省略：auto it = m.begin() 与 for (auto &kv : m)
     *       都原地构造不发生拷贝移动——拷贝移动全删仍可用 for 循环
     */
    rd_iterator begin();

    /** @brief 取终点哨兵（不拿锁，反复调用零开销） */
    rd_iterator end() const { return rd_iterator(); }

    // ==================== 维护接口 ====================

    /**
     * @brief 清空但留表（数据与 kv 块全还；目录页与初始化状态保留）
     * @note 慢速维护操作 O(在链数+篮子数)：持扩容互斥与数据写锁逐篮先
     *       摘后还（中途崩无悬空引用，泄漏格与 erase 同口径收敛）
     */
    void clear();

    // ==================== 查询接口 ====================

    /**
     * @brief 判断是否已完成初始化
     * @return true=已初始化可用；false=未初始化或已关闭
     */
    FORCE_INLINE bool is_inited() const
    {
      return (NULL != head) && (atomic_load32(&head->state) == 1) && kv_pool.is_inited();
    }

    /**
     * @brief 取当前在链键值对数量
     * @return 在链数量；未初始化为 0（_mth 并发下为近似快照）
     */
    FORCE_INLINE int32 num() const { return (NULL != head) ? (atomic_load32(&head->kv_num)) : 0; }

    /**
     * @brief 取当前篮子数量（2^篮子位数）
     * @return 篮子数；未初始化或目录页未立为 0
     */
    FORCE_INLINE int64 basket_num() const
    {
      return (NULL != head && NULL != basks) ? (int64)((uint64)1 << hash_bit) : 0; // 页未立报 0
    }

    /** @brief 取总容量（kv 块槽数 × 每块 kv 数，转调池） */
    FORCE_INLINE int64 capacity() const { return kv_pool.size(); }

    /**
     * @brief 估算占用中的 kv 块数（无锁块级估算快照，转调池）
     * @return 估算块数（钳 [0, 块槽数]）；并发下有在途块数级偏差——作
     *         kv 内存占用的趋势观察，不作精确对账
     */
    FORCE_INLINE int32 used_block_num() const { return kv_pool.used_block_num(); }

    // ==================== 控制管理接口（生命周期）====================

    /** @brief 目录页（页首）对齐要求：字长 8（页无页眉，全 int32 布局） */
    static constexpr size_t bask_align() { return (size_t)8; }

    /**
     * @brief 计算指定篮子数所需目录页大小（篮子 × 12 字节，无页眉；
     *        实返可给大不越下层需值——大小域即身份，恢复按它认页）
     * @param[in] basket_count 篮子数（2 的幂）
     * @return 目录页所需字节数
     */
    static constexpr int64 need_bask_size(int64 basket_count)
    {
      return basket_count * (int64)sizeof(hash_basket);
    }

    /** @brief 共享内存描述头对齐要求（init 校验头指针对齐） */
    static constexpr size_t head_align() { return alignof(hashmap_expand_head); }

    /** @brief kv 块（块首）对齐要求（转调池，含 K/V 的对齐限制） */
    static constexpr size_t block_align() { return pool_expand<hash_kv>::block_align(); }

    /**
     * @brief 计算指定每块 kv 数所需 kv 块大小（转调池；kv 块可给大，
     *        须每块一致，同款块契约由池校验）
     * @param[in] it_num 每块 kv 项数
     * @return kv 块所需字节数（最小需值）
     */
    static constexpr int64 need_kv_block_size(int32 it_num)
    {
      return pool_expand<hash_kv>::need_block_size(it_num);
    }

    /**
     * @brief 初始化（new 路径）：描述头单独申请，kv 块与目录页按需经
     *        供给器领
     * @note 【严重】本接口必须单线程调用，严禁并发
     * @param[in] kv_per_block 每块 kv 项数（不限 2 的幂；init 后不变）
     * @param[in] max_kv_num 最大 kv 数（控制总体内存占用，折算 kv 块槽数）
     * @param[in] init_kv_num 初始预留 kv 数（0=懒申零篮子开张、首插按
     *            下限立目录；>0 init 即按 2×本值反推篮子数立目录页）
     * @param[in] ba 篮子页供给器，须非空且有效至 close 完成
     * @param[in] ia 数据块供给器，须非空且有效至 close 完成
     * @return 0=成功（已初始化时静默返回 0，重复 init 须先 close()）；
     *         LBERR_ARGV_WRONG=数量非法/容量越顶；LBERR_MEM_ALLOC_FAIL=
     *         内存申请失败
     */
    int32 init(int32 kv_per_block, int32 max_kv_num, int32 init_kv_num = 0,
               BALLOC *ba = &hashmap_bask_alloc::instance(), ALLOC *ia = &pool_expand_alloc::instance());

    /**
     * @brief 初始化（共享内存路径）：挂接描述头与双槽篮子页及 kv 块账
     *        目，按头部状态机分流——待删除（state==2）续删收尾、首用
     *        （state!=1 或头掩码==0）立新头、重启恢复（state==1 且掩码
     *        ≠0）认页修复
     * @note 【严重】本接口必须单线程调用，严禁并发
     * @param[in] pshm_head 描述头起点（按 head_align() 对齐）
     * @param[in,out] old_bask 篮子供给方账本"旧"槽（无换页时与新槽同
     *            址；续删路径会置空）
     * @param[in,out] new_bask 篮子供给方账本"新"槽（续删路径会置空）
     * @param[in,out] kv_arr kv 块账目数组（池供给方账本枚举；续删路径
     *            会清空）
     * @param[in] kv_per_block 每块 kv 项数（须与立头时一致）
     * @param[in] max_kv_num 最大 kv 数（须与立头时一致）
     * @param[in] init_kv_num 初始预留 kv 数（仅首用生效，含义同 new 路径）
     * @param[in] ba 篮子页供给器，须非空且有效至 close 完成
     * @param[in] ia 数据块供给器，须非空且有效至 close 完成
     * @return 0=成功（已初始化时静默返回 0）；LBERR_ARGV_WRONG=指针为空/
     *         未对齐/数量非法/参数与头部记录不符/认页失败（双槽两页同
     *         在认页域、掩码≠0 而无域内页、块错位/大小不符）；
     *         LBERR_MEM_ALLOC_FAIL=进程内申请失败或池挂接失败（分拣意
     *         图脏值按无意图清零处理，不拒）
     */
    int32 init(hashmap_expand_head *pshm_head, hashmap_block_inargv &old_bask,
               hashmap_block_inargv &new_bask, std::vector<pool_block_inargv> &kv_arr,
               int32 kv_per_block, int32 max_kv_num, int32 init_kv_num = 0,
               BALLOC *ba = &hashmap_bask_alloc::instance(), ALLOC *ia = &pool_expand_alloc::instance());

    /**
     * @brief 销毁表：清数据清缓存还内存，头清零（可重入可并行）
     * @note 共享内存路径先置 state=2 再动手——销毁中途崩由恢复按两套
     *       账本续删收尾；要让表跨进程存续就不要调 close（直接退出即
     *       等价崩溃，由恢复路径接手）
     * @note 并行收口：入口原子抢占解绑权，唯一抢到者收尾，其余并发/重
     *       入调用直接返回，不会二次释放；须保证调用前所有读写线程已
     *       退出
     */
    void close();

    hashmap_expand()
        : basket_allocator(nullptr), head(NULL), hash_bit(0), hash_mask(0), basks(NULL), kv_pool(),
          expanding(0), expand_waiters(0), expand_lock() {}

    /** @brief 析构：自动调 close() 释放资源（共享内存销毁式，见 close） */
    ~hashmap_expand() { close(); }

    /** @brief 禁用拷贝构造函数（描述头与池内资源为实例私有绑定） */
    hashmap_expand(const hashmap_expand &) = delete;
    /** @brief 禁用拷贝赋值操作符 */
    hashmap_expand &operator=(const hashmap_expand &) = delete;

  private:
    // ==================== 内部实现（私有类型、常量、成员与辅助函数）====================

    /** @brief 键类型必须为平凡可复制类型（进共享内存另不得含进程私有指针/引用） */
    static_assert(std::is_trivially_copyable<K>::value,
                  "hashmap_expand requires K to be a trivially copyable type");
    /** @brief 值类型必须为平凡可复制类型 */
    static_assert(std::is_trivially_copyable<V>::value,
                  "hashmap_expand requires V to be a trivially copyable type");

    /** @brief 编译期互核：描述头对齐到自身 alignof 后，内嵌池头随成员
     *         自然对齐，池 init 的头指针对齐校验必过 */
    static_assert(alignof(hashmap_expand_head) >= alignof(pool_expand_head),
                  "hashmap_expand_head must align its embedded pool head");

    static constexpr int32 KV_POS_END = -1;   ///< 链尾/无节点标记（全局 kv 位置号域）
    static constexpr int32 MIN_BASK_BIT = 10; ///< 篮子位数下限（2^10=1024 篮起，目录页下限 12KB；init 折算钳位与懒申首插建页同源）
    static constexpr int32 MAX_BASK_BIT = 30; ///< 篮子位数上限（2^30 篮已 12GB 级目录页，防无谓巨页）
    static constexpr int32 REHASH_STEP = 5;   ///< 每次插入最多分拣的篮子数。硬约束下限 4：翻倍后装载率 1/4、下次翻页前只有 新篮数/4 次插入，每次推进 STEP 位置须覆盖全部新篮——STEP<4 时分拣未完即翻页，未分拣篮的混合偶链被新位分拣会把键错放进本篮奇链，find 按 hash 找篮漏键（曾试 3，实测丢键，已回退）

    /** @brief 键值对节点（池数据项：一格=一行登记——键、冲突链 next、值；
     *         无状态字节，链上 next 恒为合法位置号） */
    struct hash_kv
    {
      K key;      ///< 键
      int32 next; ///< 同篮冲突链下一个节点的全局 kv 位置号，-1=链尾
      V val;      ///< 值
    };

    BALLOC *basket_allocator;            ///< 当前表借还篮子页使用的供给器
    hashmap_expand_head *head;           ///< 描述头指针：shm=外部供给固定位置；堆=单独一块申请（close 释放）
    int32 hash_bit;                      ///< 篮子位数镜像（读写热路径用，init/换页更新，不碰共享头）
    uint64 hash_mask;                    ///< 篮子掩码镜像（同上；无锁读经原子 acquire 读它）
    hash_basket *basks;                  ///< 当前篮子数组地址（进程本地镜像；无锁读经 atomic_load_ptr 配对）
    pool_expand<hash_kv, ALLOC> kv_pool; ///< kv 库存池（块生命周期/槽位/恢复整层复用）
    int32 expanding;                     ///< 换页抄头进行中标记（原子，进程本地不进头）：置起期间直插/注销让路、旧页链头冻结供锁外抄页；提交与失败都在数据写锁内清回
    int32 expand_waiters;                ///< 换页/clear 写者在途计数（原子，进程本地不进头）：>0=有写者已排队或执行——rd_iterator 构造见它让位自旋（glibc rwlock 读者优先，不让位则新迭代者源源插队、写者饿死）；进扩容/clear 临界区前 +1、全部退出路径 -1
    rwlock expand_lock;                  ///< 扩容读写锁（进程本地）：写者=换页与 clear（串行化翻倍，翻倍只发生在占有进程；clock_guard 经 lock() 别名持写锁）；读者=rd_iterator 终身持有（迭代期挡换页——提交与旧页归还都在写锁内，持读锁时缓存页必不过期）

    // ---------- 位置号与块地址换算 ----------

    /** @brief 全局 kv 位置号 → 节点地址（链跳转热点，转调池 pos2buf 除法解码） */
    FORCE_INLINE hash_kv *kv_at(int32 pos) const
    {
      return kv_pool.pos2buf(pos);
    }

    // ---------- 链操作（调用方持数据写锁或单线程契约）----------

    /**
     * @brief 在篮子的偶/奇两条链上定位键所在节点（单份实现防链扫描分叉）
     * @param[in] key 要查找的键
     * @param[in] tb 篮子引用
     * @return 命中节点地址；nullptr=键不在本篮子
     * @note 链头原子 acquire 读与插入侧 release 发布配对（无锁读可见
     *       性；持锁路径同样安全）
     */
    FORCE_INLINE hash_kv *find_node(const K &key, const hash_basket &tb) const
    {
      int32 pos = atomic_load32(&tb.list_even);
      while (likely(pos != KV_POS_END))
      {
        hash_kv *p = kv_at(pos);
        if (likely(p->key == key))
          return p;
        pos = p->next;
      }
      pos = atomic_load32(&tb.list_odd);
      while (likely(pos != KV_POS_END))
      {
        hash_kv *p = kv_at(pos);
        if (likely(p->key == key))
          return p;
        pos = p->next;
      }
      return nullptr;
    }

    /**
     * @brief 插入时查重并顺带分拣待分拣篮子（奇偶链增量分拣机制：
     *        待分拣篮子的行全在偶数链，查重同时按当前最高位归位）
     * @param[in] key 要查重的键
     * @param[in,out] tb 篮子引用（待分拣时被分拣）
     * @return 0=键已存在，LBERR_OBJ_NOT_HAVE=键不存在
     */
    int32 insert_find_basket(const K &key, hash_basket &tb, hash_kv *&o_node);

    /**
     * @brief 分拣一个待分拣篮子（偶数链按当前最高位拆到偶/奇两条链）
     * @param[in,out] tb 篮子引用
     * @note 幂等：重分拣已分拣的篮子一个不搬
     */
    void rehash_basket(hash_basket &tb);

    /** @brief 每次插入顺带推进增量分拣（最多 REHASH_STEP 个篮子；推进位
     *         置直用头部字段——分拣幂等撕了无害） */
    void advance_rehash();

    /**
     * @brief 落一行登记：查重（带分拣）、写节点、挂链头、推进分拣
     * @param[in] tk 键哈希值
     * @param[in] key 键
     * @param[in] val 值
     * @param[in] node 已领到的节点（本调用方独占）
     * @param[in] pos 节点全局位置号
     * @return 0=已登记；LBERR_OBJ_HAVE_EXIST=键已在（节点未动，调用方
     *         还号）
     */
    int32 insert_at(uint64 tk, const K &key, const V &val, hash_kv *node, int32 pos);

    /**
     * @brief 落一行新登记的发布段（查重已过；调用方持数据写锁或单线程）
     *
     * 现实操作：写 key/val 后按当前最高位挂到偶/奇链头（原子发布）、在链
     * 数加一、推进分拣——insert_at 与先查重后领格的插入系共用尾段。
     * @param[in,out] tb 篮子引用
     * @param[in] tk 键哈希值
     * @param[in] key 键
     * @param[in] val 值
     * @param[in] node 已领到的节点（本调用方独占）
     * @param[in] pos 节点全局位置号
     */
    void publish_kv(hash_basket &tb, uint64 tk, const K &key, const V &val, hash_kv *node, int32 pos);

    /**
     * @brief 在一条冲突链上定位键并摘链（erase 系入口的单链分件）
     * @param[in,out] list_head 链头（摘头时经引用改写）
     * @param[in] key 要注销的键
     * @param[out] o_val 旧值带回（NULL 表示不带回）
     * @return 被摘节点的全局位置号；-1=本链无此键
     */
    FORCE_INLINE int32 erase_unlink_list(int32 &list_head, const K &key, V *o_val)
    {
      hash_kv *prev = NULL;
      int32 pos = list_head;
      while (likely(pos != KV_POS_END))
      {
        hash_kv *p = kv_at(pos);
        if (unlikely(p->key == key))
        {
          if (NULL != o_val)
            *o_val = p->val;
          if (prev == NULL)
            list_head = p->next; // 摘的是链头
          else
            prev->next = p->next; // 中间行：前驱接管后继
          atomic_fetch_sub32(&head->kv_num, 1);
          return pos;
        }
        prev = p;
        pos = p->next;
      }
      return KV_POS_END;
    }

    // ---------- 换目录页（两阶段提交）----------

    /** @brief 装载阈值判定：kv 数×2 >= 篮子数（掩码）则翻倍；掩码 0（目
     *         录页未立）恒真，首插建页由此触发 */
    FORCE_INLINE bool need_expand() const
    {
      return ((uint64)atomic_load32(&head->kv_num) * 2) >= hash_mask;
    }

    /**
     * @brief 申请新目录页（两阶段提交的第一阶段）
     * @param[in] nbit 新篮子位数
     * @param[out] o_page 新目录页页首
     * @param[out] o_bytes 实供字节数
     * @return 0=成功；LBERR_ARGV_WRONG=位数越界；LBERR_MEM_ALLOC_FAIL=
     *         供给失败/页错位/实返越契约域（越域页会与换页残件混淆，
     *         供给处即拒）
     */
    int32 alloc_new_baskets(int32 nbit, void *&o_page, int64 &o_bytes);

    /**
     * @brief 抄写新目录页（两阶段提交的第一阶段）：旧偶数链抄到新页
     *        同行、旧奇数链抄到新页 +旧篮子数 行，全部置待分拣
     * @param[in] nbit 新篮子位数
     * @param[in] page 新目录页页首
     * @note 调用方保证抄写期间旧页链头已冻结（_mth 走 expanding 让路
     *       冻结；单线程天然冻结）
     */
    void build_new_basket_hash(int32 nbit, void *page);

    /**
     * @brief 提交换页（两阶段提交的第二阶段；调用方持数据写锁或单线程）
     * @param[in] npage 新目录页页首（已抄写/格式化完成）
     * @param[in] nbit 新篮子位数
     * @param[in] mem_size 新页实供大小（记入头部供归还用）
     * @note 提交发布次序见函数体内注释（数组先于掩码发布——无锁读不
     *       越界的次序依据）；崩溃撕口由恢复 init 按认页规则修复
     */
    void commit_baskets(void *npage, int32 nbit, int64 mem_size);

    /**
     * @brief 换页临界区（_mth 组）：扩容互斥内权威复查、冻结、锁外建
     *        页、提交、解冻
     * @return 0=已换页（含他人已换/无须换）；负数为供给失败类错误码
     * @note 篮子页的申请与释放统一收在 expand_lock 串行；失败路径结构
     *       与存量数据完好可重试
     */
    int32 expand_once_mth();

    // ---------- 立头辅助 ----------

    /** @brief 写一块全新目录页（全空篮子；init 首用/立页路径专用） */
    static void format_basket_page(void *page, int64 basket_count);

    /**
     * @brief 校验一条篮子账目属当前目录页（恢复认页用）
     * @param[in] e 页账目
     * @param[in] basket_count 当前头位数折算的篮子数
     * @return true=属当前页；false=不属（空/错位/大小出域）
     * @note 页无页眉，大小域即身份——认页就凭这条
     */
    static bool check_bask_entry(const hashmap_block_inargv &e, int64 basket_count);

    /**
     * @brief init 入参校验（两条 init 路径共用）
     * @param[in] it_num 每块 kv 项数
     * @param[in] max_num 最大 kv 数
     * @param[out] o_bnum 折算 kv 块槽数（向上取整）
     * @return 0=通过；LBERR_ARGV_WRONG=数量非法/容量越顶
     */
    static int32 check_args(int32 it_num, int32 max_num, int32 &o_bnum);

    /**
     * @brief init 立目录页（init_kv_num>0 备页分支）：领一页全空篮子
     *        并发布；kv 块不预热（池按需一块一块来）
     * @param[in] bit 初始篮子位数
     * @return 0=成功；LBERR_MEM_ALLOC_FAIL=供给失败类（已自还页，实例
     *         整体解绑，可重试 init）
     */
    int32 init_build_baskets(int32 bit);

    /** @brief 把描述头立成全新空表（init 首用路径，全字段清零起步） */
    void init_head(int32 kv_per_block, int32 is_inshm);

    // ---------- 分拣写前意图（摘挂间隙零丢失的机关）----------

    /** @brief 分拣意图写点：摘链前记账（意图=行位置号+1，崩在摘挂间隙
     *         由恢复补挂） */
    FORCE_INLINE void ri_prepare(int32 pos)
    {
      atomic_store64(&head->rehash_intent, (int64)pos + 1);
    }

    /** @brief 分拣意图写点：挂链后清账 */
    FORCE_INLINE void ri_done()
    {
      atomic_store64(&head->rehash_intent, 0);
    }

    /**
     * @brief 走一条冲突链查位置号是否可达（意图收尾用）
     * @param[in] list_head 链头
     * @param[in] pos 要查的位置号
     * @return true=在链上可达
     */
    bool chain_reachable(int32 list_head, int32 pos) const;

    /**
     * @brief 分拣写前意图收尾（恢复路径专用，池挂接与镜像绑定之后调用）
     * @return 0=收尾完成
     * @note 意图非 0 即搬移中断：不可达＝崩在摘挂间隙，按当前位推导目
     *       标链补挂；补挂在前清账在后，重入幂等；脏意图清零不拒
     */
    int32 recover_rehash_intent();

    /**
     * @brief 归还篮子双槽残页（同址去重：两槽各还各的，同址只还一次）
     * @param[in,out] old_bask 旧槽（非空则还）
     * @param[in,out] new_bask 新槽（非空且与旧槽异址才还）
     */
    static void release_bask_pair(hashmap_block_inargv &old_bask, hashmap_block_inargv &new_bask, BALLOC *ba);

    /**
     * @brief 折算初始篮子位数（按 2×预留 kv 数折 2 的幂，钳
     *        [MIN_BASK_BIT, MAX_BASK_BIT]；懒申返 0=目录页未立空表）
     * @param[in] init_kv_num 初始预留 kv 数（<=0 懒申返 0）
     * @return 篮子位数（懒申为 0）
     */
    static int32 calc_init_bit(int32 init_kv_num);
  };

  // ---- hashmap_expand 类外定义（复杂实现，头文件内供各翻译单元实例化）----

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::insert(const K &key, const V &val)
  {
    assert(NULL != head && atomic_load32(&head->state) == 1);
    uint64 tk = (uint64)HASH()(key);
    while (true)
    {
      // 查重最先（用户裁定）：命中只付一趟链走查——到阈值后命中重键不再
      // 白翻页。懒申空表（掩码 0、目录未立）跳过查重直接走建目录
      if (likely(0 != hash_mask))
      {
        hash_basket &tb = basks[tk & hash_mask];
        hash_kv *tdummy = nullptr; // 仅判存在（insert 语义不改正值）
        if (unlikely(0 == insert_find_basket(key, tb, tdummy)))
          return LBERR_OBJ_HAVE_EXIST;
      }

      if (unlikely(need_expand()))
      {
        // 未命中且到阈值：换大目录页（单线程直建直提交；目录页未立则首插
        // 按 MIN_BASK_BIT 立起）。翻页后直落发布段（不再重查——单线程键
        // 集不变、装载率翻倍后减半必不连翻；发布段按新掩码重取篮子）
        void *npage = NULL;
        int64 nbytes = 0;
        int32 nbit = (0 == hash_bit) ? MIN_BASK_BIT : hash_bit + 1;
        int32 rc = alloc_new_baskets(nbit, npage, nbytes);
        if (unlikely(rc != 0))
          return rc;

        int64 obytes = head->basket_mem_size;
        void *opage = (void *)basks;
        if (likely(0 != hash_mask))
        {
          build_new_basket_hash(nbit, npage); // 旧页抄头（单线程天然冻结）
          commit_baskets(npage, nbit, nbytes);
          basket_allocator->bask_release(opage, obytes, bask_align());
        }
        else
        {
          format_basket_page(npage, (int64)((uint64)1 << nbit)); // 首立：全新空页
          commit_baskets(npage, nbit, nbytes);
        }
        // 翻页后直落发布段（发布段重取 tb 按新掩码新页挂链）
      }

      hash_kv *node = NULL;
      int32 pos = kv_pool.take(node); // 领格（链空则库自扩一块）
      if (unlikely(pos < 0))
        return pos; // 容量顶/供给失败（错误码由池给出）

      // 到达此处=查重未命中且无需翻页，篮子稳定；重取引用防 continue 重走后篮子已变
      hash_basket &tb = basks[tk & hash_mask];
      publish_kv(tb, tk, key, val, node, pos);
      return 0;
    }
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::insert_update(const K &key, const V &val)
  {
    assert(NULL != head && atomic_load32(&head->state) == 1);
    uint64 tk = (uint64)HASH()(key);
    while (true)
    {
      // 查重最先（用户裁定）：命中（=更新）只付一趟链走查——到阈值后命中
      // 不再白翻页（更新不增行）。懒申空表跳过查重直接走建目录
      if (likely(0 != hash_mask))
      {
        hash_basket &tb = basks[tk & hash_mask];
        hash_kv *thit = nullptr;
        if (unlikely(0 == insert_find_basket(key, tb, thit)))
        {
          thit->val = val; // 命中：就地整值更新（在链行，块必在用，无还块面）
          return 0;
        }
      }

      if (unlikely(need_expand()))
      {
        // 未命中且到阈值：翻页后直落发布段（键集不变、装载率翻倍后减半
        // 必不连翻；发布段按新掩码重取篮子）
        void *npage = NULL;
        int64 nbytes = 0;
        int32 nbit = (0 == hash_bit) ? MIN_BASK_BIT : hash_bit + 1;
        int32 rc = alloc_new_baskets(nbit, npage, nbytes);
        if (unlikely(rc != 0))
          return rc;

        int64 obytes = head->basket_mem_size;
        void *opage = (void *)basks;
        if (likely(0 != hash_mask))
        {
          build_new_basket_hash(nbit, npage); // 旧页抄头（单线程天然冻结）
          commit_baskets(npage, nbit, nbytes);
          basket_allocator->bask_release(opage, obytes, bask_align());
        }
        else
        {
          format_basket_page(npage, (int64)((uint64)1 << nbit)); // 首立：全新空页
          commit_baskets(npage, nbit, nbytes);
        }
      }

      hash_kv *node = NULL;
      int32 pos = kv_pool.take(node); // 领格（链空则库自扩一块）
      if (unlikely(pos < 0))
        return pos; // 容量顶/供给失败（错误码由池给出）

      // 到达此处=查重未命中且无需翻页，篮子稳定；重取引用防 continue 重走后篮子已变
      hash_basket &tb = basks[tk & hash_mask];
      publish_kv(tb, tk, key, val, node, pos);
      return 1;
    }
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::erase(const K &key)
  {
    assert(NULL != head && atomic_load32(&head->state) == 1);
    if (unlikely(hash_mask == 0))
      return LBERR_OBJ_NOT_HAVE;
    hash_basket &tb = basks[(uint64)HASH()(key) & hash_mask];
    int32 pos = erase_unlink_list(tb.list_even, key, NULL); // 先偶数链
    if (likely(pos == KV_POS_END))
      pos = erase_unlink_list(tb.list_odd, key, NULL); // 再奇数链
    if (unlikely(pos == KV_POS_END))
      return LBERR_OBJ_NOT_HAVE;
    kv_pool.release(pos); // 摘链后还号（无并发者；块还空由库整块归还）
    return 0;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::erase(V &o_val, const K &key)
  {
    assert(NULL != head && atomic_load32(&head->state) == 1);
    if (unlikely(hash_mask == 0))
      return LBERR_OBJ_NOT_HAVE;
    hash_basket &tb = basks[(uint64)HASH()(key) & hash_mask];
    int32 pos = erase_unlink_list(tb.list_even, key, &o_val); // 先偶数链
    if (likely(pos == KV_POS_END))
      pos = erase_unlink_list(tb.list_odd, key, &o_val); // 再奇数链
    if (unlikely(pos == KV_POS_END))
      return LBERR_OBJ_NOT_HAVE;
    kv_pool.release(pos); // 摘链后还号（无并发者；块还空由库整块归还）
    return 0;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::insert_mth(const K &key, const V &val)
  {
    assert(NULL != head && atomic_load32(&head->state) == 1);

    // take 在数据锁外（两锁不嵌套裁定），故 _mth 版查重维持"锁外领格→锁内
    // insert_find_basket（写锁+边查边分拣本篮子，用户裁定）"原序——先查重
    // 的收益由 ST 版承接（ST 无锁约束，查重已前移到领格前）
    hash_kv *node = NULL;
    int32 pos = kv_pool.take_mth(node); // 数据锁外领格（池自锁；链空则库自扩一块）
    if (unlikely(pos < 0))
      return pos;
    uint64 tk = (uint64)HASH()(key);
    while (true)
    {
      head->data_lock.write_lock();
      if (unlikely(atomic_load32(&expanding) != 0))
      {
        // 换页抄头中：旧页链头冻结，直插让路（领到的号留手重试）
        head->data_lock.write_unlock();
        sched_yield();
        continue;
      }
      if (unlikely(need_expand()))
      {
        head->data_lock.write_unlock(); // 换页临界区（扩容互斥内建内提交）
        int32 rc = expand_once_mth();
        if (unlikely(rc != 0))
        {
          kv_pool.release_mth(pos); // 供给失败类：留手的号还掉
          return rc;
        }
        continue; // 重查阈值与 expanding（号留手）
      }

      int32 rc = insert_at(tk, key, val, node, pos);
      head->data_lock.write_unlock();
      if (unlikely(rc != 0))
      {
        kv_pool.release_mth(pos); // 查重命中：锁外还号
        return rc;
      }
      return 0;
    }
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::insert_update_mth(const K &key, const V &val)
  {
    assert(NULL != head && atomic_load32(&head->state) == 1);

    hash_kv *node = NULL;
    int32 pos = kv_pool.take_mth(node); // 数据锁外领格（池自锁）
    if (unlikely(pos < 0))
      return pos;
    uint64 tk = (uint64)HASH()(key);
    while (true)
    {
      head->data_lock.write_lock();
      if (unlikely(atomic_load32(&expanding) != 0))
      {
        head->data_lock.write_unlock(); // 换页抄头中：让路（号留手）
        sched_yield();
        continue;
      }
      if (unlikely(need_expand()))
      {
        head->data_lock.write_unlock();
        int32 rc = expand_once_mth();
        if (unlikely(rc != 0))
        {
          kv_pool.release_mth(pos);
          return rc;
        }
        continue;
      }

      hash_basket &tb = basks[tk & hash_mask];
      hash_kv *thit = nullptr;
      if (unlikely(0 == insert_find_basket(key, tb, thit)))
      {
        thit->val = val; // 命中：就地整值更新（同临界区，不丢更新）
        head->data_lock.write_unlock();
        kv_pool.release_mth(pos); // 锁外还号
        return 0;
      }

      // 未命中：落新行（同 insert_at 尾段——查重已做，直接发布）
      node->key = key;
      node->val = val;
      if (((tk >> hash_bit) & 1) == 0)
      {
        node->next = tb.list_even;
        atomic_store32(&tb.list_even, pos);
      }
      else
      {
        node->next = tb.list_odd;
        atomic_store32(&tb.list_odd, pos);
      }
      atomic_fetch_add32(&head->kv_num, 1);
      advance_rehash();
      head->data_lock.write_unlock();
      return 1;
    }
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  template <typename F>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::update_mth(const K &key, F func)
  {
    assert(NULL != head && atomic_load32(&head->state) == 1);
    head->data_lock.write_lock();
    if (unlikely(0 == hash_mask))
    {
      head->data_lock.write_unlock();
      return LBERR_OBJ_NOT_HAVE;
    }
    hash_kv *pkv = find_node(key, basks[(uint64)HASH()(key) & hash_mask]);
    if (likely(pkv != nullptr))
    {
      func(pkv->val);
      head->data_lock.write_unlock();
      return 0;
    }
    head->data_lock.write_unlock();
    return LBERR_OBJ_NOT_HAVE;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::erase_mth(const K &key)
  {
    assert(NULL != head && atomic_load32(&head->state) == 1);
    while (true)
    {
      head->data_lock.write_lock();
      if (unlikely(hash_mask == 0))
      {
        head->data_lock.write_unlock();
        return LBERR_OBJ_NOT_HAVE;
      }
      if (unlikely(atomic_load32(&expanding) != 0))
      {
        head->data_lock.write_unlock(); // 换页抄头中：让路重试
        sched_yield();
        continue;
      }

      hash_basket &tb = basks[(uint64)HASH()(key) & hash_mask];
      int32 pos = erase_unlink_list(tb.list_even, key, NULL); // 先偶数链
      if (likely(pos == KV_POS_END))
        pos = erase_unlink_list(tb.list_odd, key, NULL); // 再奇数链
      head->data_lock.write_unlock();
      if (unlikely(pos == KV_POS_END))
        return LBERR_OBJ_NOT_HAVE;
      kv_pool.release_mth(pos); // 摘链后锁外还号（池自锁；块还空由库整块归还）
      return 0;
    }
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::erase_mth(V &o_val, const K &key)
  {
    assert(NULL != head && atomic_load32(&head->state) == 1);
    while (true)
    {
      head->data_lock.write_lock();
      if (unlikely(hash_mask == 0))
      {
        head->data_lock.write_unlock();
        return LBERR_OBJ_NOT_HAVE;
      }
      if (unlikely(atomic_load32(&expanding) != 0))
      {
        head->data_lock.write_unlock(); // 换页抄头中：让路重试
        sched_yield();
        continue;
      }

      hash_basket &tb = basks[(uint64)HASH()(key) & hash_mask];
      int32 pos = erase_unlink_list(tb.list_even, key, &o_val); // 先偶数链
      if (likely(pos == KV_POS_END))
        pos = erase_unlink_list(tb.list_odd, key, &o_val); // 再奇数链
      head->data_lock.write_unlock();
      if (unlikely(pos == KV_POS_END))
        return LBERR_OBJ_NOT_HAVE;
      kv_pool.release_mth(pos); // 摘链后锁外还号（池自锁；块还空由库整块归还）
      return 0;
    }
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  void hashmap_expand<K, V, HASH, BALLOC, ALLOC>::clear()
  {
    // 记写者在途（含排队睡等 rd_iterator 排空的时间窗）：新迭代器构造见
    // 计数让位，防读者优先下 clear 与换页同样被插队饿死
    atomic_fetch_add32(&expand_waiters, 1);
    expand_lock.write_lock();
    if (NULL == head || atomic_load32(&head->state) != 1)
    {
      expand_lock.write_unlock();
      atomic_fetch_sub32(&expand_waiters, 1);
      return;
    }

    head->data_lock.write_lock();
    uint64 bcount = (0 == hash_bit) ? 0 : (uint64)((uint64)1 << hash_bit);
    for (uint64 i = 0; i < bcount; i++)
    {
      hash_basket &tb = basks[i];
      // 先摘（篮级）：链头存局部、篮头立即置空——中途崩时已还格子不
      // 再被篮头引用（未还的行成泄漏格，与 erase 同口径收敛，无悬空
      // 引用、无一格两主）
      int32 te = tb.list_even;
      int32 to = tb.list_odd;
      tb.need_rehash = 0;
      tb.list_even = KV_POS_END;
      tb.list_odd = KV_POS_END;
      int32 pos = te;
      while (pos != KV_POS_END)
      {
        hash_kv *p = kv_at(pos);
        int32 tnext = p->next; // 先存后还：还号可能整块归还，节点内存随之失效
        kv_pool.release_mth(pos);
        pos = tnext;
      }
      pos = to;
      while (pos != KV_POS_END)
      {
        hash_kv *p = kv_at(pos);
        int32 tnext = p->next;
        kv_pool.release_mth(pos);
        pos = tnext;
      }
    }
    atomic_store32(&head->kv_num, 0);
    head->rehash_pos = bcount; // 分拣推进置末（无待分拣）
    head->data_lock.write_unlock();
    expand_lock.write_unlock();
    atomic_fetch_sub32(&expand_waiters, 1);
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::init(int32 kv_per_block, int32 max_kv_num, int32 init_kv_num, BALLOC *ba, ALLOC *ia)
  {
    clock_guard<rwlock> glk(expand_lock); // 写锁（lock() 别名）：串行化并发 init，兼挡迭代期重挂

    if (unlikely(NULL != head))
      return 0; // 已绑定静默返回（家族口径：入口第一步）
    if (unlikely(ba == nullptr || ia == nullptr))
      return LBERR_ARGV_WRONG;
    int32 bnum = 0;
    int32 ret = check_args(kv_per_block, max_kv_num, bnum);
    if (unlikely(ret != 0))
      return ret;
    int32 bit = calc_init_bit(init_kv_num);

    // 池立头（堆路径：池自配 [池头|blocks|槽位栈] 一体块）
    ret = kv_pool.init(kv_per_block, max_kv_num, ia);
    if (unlikely(ret != 0))
      return ret;

    // 描述头单独申请（init 定死不搬迁，close 释放）——state 最后放行
    head = static_cast<hashmap_expand_head *>(
        comm_utils::aligned_malloc(sizeof(hashmap_expand_head), head_align()));
    if (unlikely(NULL == head))
    {
      kv_pool.close();
      return LBERR_MEM_ALLOC_FAIL;
    }
    new (head) hashmap_expand_head();
    basket_allocator = ba;
    init_head(kv_per_block, 0);

    if (init_kv_num > 0)
    {
      // 备页：init 即立目录页（失败整体解绑回未初始化——与描述头申请
      // 失败的回滚同口径；判空不变式"掩码≠0 必有页"不在失败路径欠账）
      ret = init_build_baskets(bit);
      if (unlikely(ret != 0))
      {
        kv_pool.close();
        comm_utils::aligned_free((void *)head);
        head = NULL;
        basket_allocator = nullptr;
        return ret;
      }
    }

    atomic_store32(&head->state, 1);
    return 0;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::init(hashmap_expand_head *pshm_head, hashmap_block_inargv &old_bask,
                                                        hashmap_block_inargv &new_bask, std::vector<pool_block_inargv> &kv_arr,
                                                        int32 kv_per_block, int32 max_kv_num, int32 init_kv_num, BALLOC *ba, ALLOC *ia)
  {
    clock_guard<rwlock> glk(expand_lock); // 写锁（lock() 别名）：串行化并发 init，兼挡迭代期重挂

    if (unlikely(NULL != head))
      return 0; // 已绑定静默返回（家族口径：入口第一步）
    if (unlikely(ba == nullptr || ia == nullptr))
      return LBERR_ARGV_WRONG;
    int32 bnum = 0;
    int32 ret = check_args(kv_per_block, max_kv_num, bnum);
    if (unlikely(ret != 0))
      return ret;
    if (unlikely(NULL == pshm_head))
      return LBERR_ARGV_WRONG;
    if (unlikely(((int64)(intptr_t)pshm_head & ((int64)head_align() - 1)) != 0))
      return LBERR_ARGV_WRONG; // 头内整址/原子访问，描述头错位不可挂

    if (unlikely(atomic_load32(&pshm_head->state) == 2))
    {
      // ---- 待删除续删：上次 close 销毁中途崩——两套账本就是进度真
      // 相（已还的不在账上，重放幂等），收尾后落入首用立头 ----
      release_bask_pair(old_bask, new_bask, ba);
      for (size_t k = 0; k < kv_arr.size(); k++)
      {
        if (unlikely(NULL != kv_arr[k].block_mem))
          ia->release(kv_arr[k].block_mem, kv_arr[k].block_mem_size,
                           block_align(), kv_arr[k].block_pos);
      }
      kv_arr.clear(); // 条目已还，防落入首用重复挂接
      old_bask.block_mem = NULL;
      new_bask.block_mem = NULL;
      std::memset((void *)pshm_head, 0, sizeof(hashmap_expand_head)); // 头清零（state 随之归 0）
    }

    if (atomic_load32(&pshm_head->state) != 1 ||
        __atomic_load_n(&pshm_head->hash_mask, __ATOMIC_ACQUIRE) == 0)
    {
      // ---- 首用立头（init_kv_num=0 零篮子开张；>0 即时立页）----
      // 双槽非空即上次立页中途崩溃的残件：归还后重建
      release_bask_pair(old_bask, new_bask, ba);
      ret = kv_pool.init(&pshm_head->kv_pool_head, kv_arr, kv_per_block, max_kv_num, ia);
      if (unlikely(ret != 0))
        return ret;

      int32 tbit = calc_init_bit(init_kv_num);
      head = pshm_head;
      basket_allocator = ba;
      init_head(kv_per_block, 1);

      if (init_kv_num > 0)
      {
        ret = init_build_baskets(tbit);
        if (unlikely(ret != 0))
        {
          kv_pool.close(); // shm 池销毁式收口（新表无块可还；池头清零利重试）
          head = nullptr;
          basket_allocator = nullptr;
          return ret;
        }
      }
      atomic_store32(&head->state, 1); // 放行（最后一步）
      return 0;
    }

    // ---- 重启恢复 ----
    hashmap_expand_head *h = pshm_head;
    if (unlikely(h->is_inshm != 1 || h->kv_per_block != kv_per_block))
      return LBERR_ARGV_WRONG; // 参数与头部记录不符
    int32 bit = h->hash_bit;
    if (unlikely(bit < MIN_BASK_BIT || bit > MAX_BASK_BIT))
      return LBERR_ARGV_WRONG; // 位数越界：头账损坏拒绝
    uint64 ecount = (uint64)((uint64)1 << bit);
    uint64 emask = ecount - 1;

    // 认当前目录页：双槽中页大小落在 [need_bask_size(2^bit), 下层需
    // 值) 域内者即当前页（hash_bit 在新页抄完后才动，头指的位数永远
    // 有已抄好的页在账上；实供可给大——上一代页实供恒小于本层需值，
    // 域内至多一页，两页同在域即账本损坏拒绝；同址双槽=单页）
    hashmap_block_inargv cand[2] = {old_bask, new_bask};
    int cn = (old_bask.block_mem == new_bask.block_mem) ? 1 : 2;
    int adopt_i = -1;
    for (int k = 0; k < cn; k++)
    {
      if (unlikely(check_bask_entry(cand[k], (int64)ecount)))
      {
        if (unlikely(adopt_i >= 0))
          return LBERR_ARGV_WRONG; // 域内两块：账本损坏拒绝
        adopt_i = k;
      }
    }
    if (unlikely(adopt_i < 0))
    {
      // 恢复分支以头掩码≠0 为前提（掩码==0 的懒申空表/首插建页中途崩
      // 溃都走首用立头），掩码≠0 必有页（判空不变式）——双槽无域内页
      // 即账本/头账损坏，与"域内两块"同口径拒绝
      return LBERR_ARGV_WRONG;
    }
    if (likely(2 == cn))
    {
      // 未被认下的另一槽＝换页残件（换了一半的旧/新页；含提交撕裂时
      // 被换下的页）——归还按账目自带大小
      int resid_i = (0 == adopt_i) ? 1 : 0;
      ba->bask_release(cand[resid_i].block_mem, cand[resid_i].block_mem_size, bask_align());
    }
    void *adopt_page = cand[adopt_i].block_mem; // adopt_i 必 ≥0（上方已拒无页）

    // 认页补记归还尺寸（撕口随认页修复——账目大小是真值，实供只有
    // 供给方知道）；提交撕裂修复（有页时）：掩码与位数不符（提交序撕
    // 在掩码落账前）→ 补齐掩码、分拣推进清零（新页全部待分拣）；
    // 推进越界 → 钳回
    if (likely(NULL != adopt_page))
      h->basket_mem_size = cand[adopt_i].block_mem_size;
    if (unlikely(NULL != adopt_page && h->hash_mask != emask))
    {
      h->hash_mask = emask; // init 单线程，直写
      h->rehash_pos = 0;
    }
    else if (unlikely(h->rehash_pos > ecount))
    {
      h->rehash_pos = ecount; // 重扫幂等无害（无页空表钳回一致值）
    }

    // 池按账挂接 kv 块（互核块槽数/水线/同款块标准值，重建池内链账）
    ret = kv_pool.init(&h->kv_pool_head, kv_arr, kv_per_block, max_kv_num, ia);
    if (unlikely(ret != 0))
      return ret; // 池失败自解绑；撕裂修复已写头部属向前收敛，无须回退

    head = pshm_head;
    basket_allocator = ba;
    basks = reinterpret_cast<hash_basket *>(adopt_page);
    hash_bit = bit;
    hash_mask = emask;
    recover_rehash_intent(); // 分拣意图收尾（补挂后清——重入幂等；脏意图清零不拒）
    h->data_lock.init();     // 复位崩溃可能残留持锁的自旋状态（adopt_page
                             // 可为 NULL——懒申空表，首插再立页）
    return 0;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  void hashmap_expand<K, V, HASH, BALLOC, ALLOC>::close()
  {
    // 原子抢占解绑权：并发 close 唯一者拿到旧头部，其余直接返回
    hashmap_expand_head *th = atomic_exchange_ptr(&head, (hashmap_expand_head *)NULL);
    if (unlikely(NULL == th))
      return;

    // 唯一收尾者独取快照（head 已换出，无并发收尾者）
    BALLOC *ba = basket_allocator;
    basket_allocator = nullptr;
    hash_basket *tb = basks;
    bool t_shm = (th->is_inshm == 1);
    int64 tbytes = th->basket_mem_size; // 归还尺寸用头部记录的实供值（可大于需值；懒申空表为 0，tb==NULL 不归还）
    basks = NULL;
    hash_bit = 0;
    hash_mask = 0;

    if (unlikely(t_shm))
    {
      // 销毁式收尾——先立牌再动手（state=2 后任何崩溃由恢复按两套账
      // 本续删）：还全部 kv 块并清零池头（池 close 销毁式），还目录页
      // （管理器旧槽顶新槽），头整体清零（state 随之归 0，最后一步）
      atomic_store32(&th->state, 2);
      kv_pool.close();
      if (likely(NULL != tb))
        ba->bask_release((void *)tb, tbytes, bask_align());
      std::memset((void *)th, 0, sizeof(hashmap_expand_head));
      return;
    }
    // 内部申请：池归还全部 kv 块并释放一体块；目录页按记录实供归还；
    // 描述头单独申请单独释放
    kv_pool.close();
    if (likely(NULL != tb))
      ba->bask_release((void *)tb, tbytes, bask_align());
    comm_utils::aligned_free((void *)th);
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::insert_find_basket(const K &key, hash_basket &tb, hash_kv *&o_node)
  {
    o_node = nullptr;
    if (likely(tb.need_rehash == 0))
    {
      hash_kv *tp = find_node(key, tb);
      if (likely(nullptr != tp))
      {
        o_node = tp;
        return 0;
      }
      return LBERR_OBJ_NOT_HAVE;
    }

    hash_kv *prev = nullptr;
    int32 ret = LBERR_OBJ_NOT_HAVE;
    int32 pos = tb.list_even;
    while (likely(pos != KV_POS_END))
    {
      hash_kv *p = kv_at(pos);
      if (unlikely(p->key == key))
      {
        ret = 0;    // 查重命中也继续走完：篮子照常分拣归位
        o_node = p; // 命中节点带出（insert_update 就地改值用）
      }
      uint64 tk = (uint64)HASH()(p->key); // 无符号：有符号右移位提取是实现定义行为
      if (((tk >> hash_bit) & 1) == 0)
      {
        prev = p; // 偶数位行留在偶数链
        pos = p->next;
      }
      else
      {
        int32 tnext = p->next; // 先摘（偶数链）后挂（奇数链头）
        ri_prepare(pos);       // 写前意图：摘链前记账（崩在摘挂间隙由恢复补挂）
        if (prev == nullptr)
          tb.list_even = tnext;
        else
          prev->next = tnext;
        p->next = tb.list_odd;
        tb.list_odd = pos;
        ri_done(); // 挂链完成，清意图
        pos = tnext;
      }
    }
    tb.need_rehash = 0;
    return ret;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  void hashmap_expand<K, V, HASH, BALLOC, ALLOC>::rehash_basket(hash_basket &tb)
  {
    hash_kv *prev = nullptr;
    int32 pos = tb.list_even;
    while (likely(pos != KV_POS_END))
    {
      hash_kv *p = kv_at(pos);
      uint64 tk = (uint64)HASH()(p->key);
      if (((tk >> hash_bit) & 1) == 0)
      {
        prev = p;
        pos = p->next;
        continue;
      }
      int32 tnext = p->next;
      ri_prepare(pos); // 写前意图：摘链前记账（崩在摘挂间隙由恢复补挂）
      if (prev == nullptr)
        tb.list_even = tnext;
      else
        prev->next = tnext;
      p->next = tb.list_odd;
      tb.list_odd = pos;
      ri_done(); // 挂链完成，清意图
      pos = tnext;
    }
    tb.need_rehash = 0;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  void hashmap_expand<K, V, HASH, BALLOC, ALLOC>::advance_rehash()
  {
    uint64 rp = head->rehash_pos;
    int32 times = REHASH_STEP;
    while (times > 0 && rp <= hash_mask)
    {
      if (unlikely(basks[rp].need_rehash == 1))
        rehash_basket(basks[rp]);
      ++rp;
      --times;
    }
    head->rehash_pos = rp;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::insert_at(uint64 tk, const K &key, const V &val, hash_kv *node, int32 pos)
  {
    hash_basket &tb = basks[tk & hash_mask];
    hash_kv *tdummy = nullptr; // 仅判存在（insert 语义不改正值）
    int32 ret = insert_find_basket(key, tb, tdummy);
    if (unlikely(ret == 0))
      return LBERR_OBJ_HAVE_EXIST;

    publish_kv(tb, tk, key, val, node, pos);
    return 0;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  void hashmap_expand<K, V, HASH, BALLOC, ALLOC>::publish_kv(hash_basket &tb, uint64 tk, const K &key, const V &val, hash_kv *node, int32 pos)
  {
    // 无锁读发布契约：key/val/next 先写完，链头经原子 release 发布
    node->key = key;
    node->val = val;
    if (((tk >> hash_bit) & 1) == 0)
    {
      node->next = tb.list_even;
      atomic_store32(&tb.list_even, pos);
    }
    else
    {
      node->next = tb.list_odd;
      atomic_store32(&tb.list_odd, pos);
    }
    atomic_fetch_add32(&head->kv_num, 1);
    advance_rehash();
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::alloc_new_baskets(int32 nbit, void *&o_page, int64 &o_bytes)
  {
    if (unlikely(nbit < 1 || nbit > MAX_BASK_BIT))
      return LBERR_ARGV_WRONG;
    uint64 ncount = (uint64)((uint64)1 << nbit);
    int64 bbytes = need_bask_size((int64)(ncount));
    void *page = NULL;
    int64 real = basket_allocator->bask_alloc(page, bbytes, bask_align());
    if (unlikely(real < bbytes || NULL == page))
    {
      if (NULL != page)
        basket_allocator->bask_release(page, real, bask_align());
      return LBERR_MEM_ALLOC_FAIL;
    }
    if (unlikely(real >= need_bask_size((int64)(ncount * 2))))
    {
      basket_allocator->bask_release(page, real, bask_align());
      return LBERR_MEM_ALLOC_FAIL; // 实供越下层需值：会与换页残件混淆，契约拒
    }
    if (unlikely(((uint64)(intptr_t)page & ((uint64)bask_align() - 1)) != 0))
    {
      basket_allocator->bask_release(page, real, bask_align());
      return LBERR_MEM_ALLOC_FAIL;
    }
    o_page = page;
    o_bytes = real;
    return 0;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  void hashmap_expand<K, V, HASH, BALLOC, ALLOC>::build_new_basket_hash(int32 nbit, void *page)
  {
    uint64 ncount = (uint64)((uint64)1 << nbit);

    // 抄旧链头（旧页冻结中，普通读）：旧偶 → 新 i 偶；旧奇 → 新 i+旧数 偶
    // （页无页眉：页首即篮子数组，页身份即大小——账上按大小认页）
    hash_basket *nb = reinterpret_cast<hash_basket *>(page);
    uint64 ocount = hash_mask + 1;
    for (uint64 i = 0; i < ocount; i++)
    {
      nb[i].need_rehash = 1;
      nb[i].list_even = basks[i].list_even;
      nb[i].list_odd = KV_POS_END;
    }

    for (uint64 i = ocount; i < ncount; i++)
    {
      nb[i].need_rehash = 1;
      nb[i].list_even = basks[i - ocount].list_odd;
      nb[i].list_odd = KV_POS_END;
    }
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  void hashmap_expand<K, V, HASH, BALLOC, ALLOC>::commit_baskets(void *npage, int32 nbit, int64 mem_size)
  {
    uint64 ncount = (uint64)((uint64)1 << nbit);
    bool fresh = (0 == hash_mask); // 首立目录：全新空页无可分拣（判定在掩码更新前）
    head->hash_bit = nbit;
    __atomic_store_n(&head->hash_mask, ncount - 1, __ATOMIC_RELEASE);
    head->rehash_pos = fresh ? ncount : 0;
    head->basket_mem_size = mem_size;
    atomic_store_ptr(&basks, reinterpret_cast<hash_basket *>(npage)); // 先发布数组（release）
    atomic_store32(&hash_bit, nbit);
    atomic_memory_fence(); // 数组先于掩码全局可见（无锁读不越界的次序依据）
    __atomic_store_n(&hash_mask, ncount - 1, __ATOMIC_RELEASE);
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::expand_once_mth()
  {
    // 记写者在途（含排队睡等 rd_iterator 排空的时间窗）：新迭代器构造见
    // 计数让位自旋，防读者优先下写者被源源新起的迭代插队饿死
    atomic_fetch_add32(&expand_waiters, 1);
    expand_lock.write_lock(); // 活跃迭代器持读锁期间在此睡等其排空
    head->data_lock.write_lock();
    if (unlikely(!need_expand()))
    {
      // 权威复查：阈值不再成立——他人已扩完或并发注销降载，直接返回
      head->data_lock.write_unlock();
      expand_lock.write_unlock();
      atomic_fetch_sub32(&expand_waiters, 1);
      return 0;
    }
    atomic_store32(&expanding, 1); // 冻结旧页链头（抄页期间直插/注销让路）
    int32 nbit = (0 == hash_bit) ? MIN_BASK_BIT : hash_bit + 1;
    head->data_lock.write_unlock();

    // 位数/掩码镜像在 exp_lock 内无人可改（改它们的 commit 只发生在
    // exp_lock 内或单线程），锁外读安全
    void *npage = NULL;
    int64 nbytes = 0;
    int32 rc = alloc_new_baskets(nbit, npage, nbytes);
    if (unlikely(rc != 0))
    {
      head->data_lock.write_lock();
      atomic_store32(&expanding, 0);
      head->data_lock.write_unlock();
      expand_lock.write_unlock();
      atomic_fetch_sub32(&expand_waiters, 1);
      return rc;
    }

    if (likely(MIN_BASK_BIT != nbit))
      build_new_basket_hash(nbit, npage); // 数据锁外抄页（旧页链头冻结中，读者照常读旧页）
    else
      format_basket_page(npage, (int64)((uint64)1 << nbit)); // 首立目录：全新空页

    head->data_lock.write_lock();
    // 旧页快照：归还尺寸取头部记录的实供值（实供可大于需值，只有
    // 供给方知道；commit 会把记录改写成新页实供，故先取）
    int64 obytes = head->basket_mem_size;
    void *opage = (void *)basks;
    commit_baskets(npage, nbit, nbytes);
    atomic_store32(&expanding, 0); // 解冻：提交完成新页已生效（数据写锁内，与置起对称）
    head->data_lock.write_unlock();

    if (likely(NULL != opage))
      basket_allocator->bask_release(opage, obytes, bask_align()); // 旧页归还（数据锁外、expand_lock 内）
    expand_lock.write_unlock();
    atomic_fetch_sub32(&expand_waiters, 1);
    return rc;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  void hashmap_expand<K, V, HASH, BALLOC, ALLOC>::format_basket_page(void *page, int64 basket_count)
  {
    hash_basket *nb = reinterpret_cast<hash_basket *>(page);
    for (int64 i = 0; i < basket_count; i++)
    {
      nb[i].need_rehash = 0;
      nb[i].list_even = KV_POS_END;
      nb[i].list_odd = KV_POS_END;
    }
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  bool hashmap_expand<K, V, HASH, BALLOC, ALLOC>::check_bask_entry(const hashmap_block_inargv &e, int64 basket_count)
  {
    if (unlikely(NULL == e.block_mem))
      return false;
    if (unlikely(((uint64)(intptr_t)e.block_mem & ((uint64)bask_align() - 1)) != 0))
      return false;
    return (e.block_mem_size >= need_bask_size(basket_count) &&
            e.block_mem_size < need_bask_size(basket_count * 2));
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::check_args(int32 it_num, int32 max_num, int32 &o_bnum)
  {
    if (unlikely(it_num <= 0 || max_num <= 0))
      return LBERR_ARGV_WRONG;
    int64 bnum = ((int64)max_num + it_num - 1) / it_num; // 向上取整折算
    if (unlikely(bnum > (int64)0x7ffffff0 || bnum * (int64)it_num > (int64)0x7ffffff0))
      return LBERR_ARGV_WRONG;
    o_bnum = (int32)bnum;
    return 0;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::init_build_baskets(int32 bit)
  {
    void *npage = NULL;
    int64 nbytes = 0;
    int32 rc = alloc_new_baskets(bit, npage, nbytes);
    if (unlikely(rc != 0))
    {
      return rc;
    }

    format_basket_page(npage, (int64)((uint64)1 << bit)); // 首立目录：全新空页
    commit_baskets(npage, bit, nbytes);
    return 0;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  void hashmap_expand<K, V, HASH, BALLOC, ALLOC>::init_head(int32 kv_per_block, int32 is_inshm)
  {
    head->data_lock.init();
    head->is_inshm = is_inshm;
    atomic_store32(&head->kv_num, 0);
    head->kv_per_block = kv_per_block;
    head->hash_bit = 0;
    head->hash_mask = 0;
    head->rehash_pos = 0;
    head->basket_mem_size = 0;
    head->rehash_intent = 0;
    basks = nullptr;
    hash_bit = 0;
    hash_mask = 0;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  bool hashmap_expand<K, V, HASH, BALLOC, ALLOC>::chain_reachable(int32 list_head, int32 pos) const
  {
    while (likely(list_head != KV_POS_END))
    {
      if (likely(list_head == pos))
        return true;
      hash_kv *p = kv_at(list_head);
      if (unlikely(NULL == p))
        return false; // 链上号恒合法（结构纪律），防御性兜底
      list_head = p->next;
    }
    return false;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::recover_rehash_intent()
  {
    int64 it = atomic_load64(&head->rehash_intent);
    if (likely(0 == it))
      return 0; // 静止态：上次搬移已清账（意图非零即搬移中断）
    int32 pos = (int32)(it - 1);
    hash_kv *p = kv_at(pos);
    if (unlikely(NULL == p))
    {
      atomic_store64(&head->rehash_intent, 0); // 位置号越界：脏意图按无意图处理
      return 0;
    }
    uint64 tk = (uint64)HASH()(p->key);
    hash_basket &tb = basks[tk & hash_mask];
    if (unlikely(!chain_reachable(tb.list_even, pos) && !chain_reachable(tb.list_odd, pos)))
    {
      if (((tk >> hash_bit) & 1) == 0)
      {
        p->next = tb.list_even; // 摘挂间隙：按当前位推导目标链补挂
        atomic_store32(&tb.list_even, pos);
      }
      else
      {
        p->next = tb.list_odd;
        atomic_store32(&tb.list_odd, pos);
      }
    }
    atomic_store64(&head->rehash_intent, 0); // 后清（先补挂后清账：重入幂等）
    return 0;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  void hashmap_expand<K, V, HASH, BALLOC, ALLOC>::release_bask_pair(hashmap_block_inargv &old_bask, hashmap_block_inargv &new_bask, BALLOC *ba)
  {
    if (likely(NULL != old_bask.block_mem))
      ba->bask_release(old_bask.block_mem, old_bask.block_mem_size, bask_align());
    if (likely(NULL != new_bask.block_mem && new_bask.block_mem != old_bask.block_mem))
      ba->bask_release(new_bask.block_mem, new_bask.block_mem_size, bask_align());
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  int32 hashmap_expand<K, V, HASH, BALLOC, ALLOC>::calc_init_bit(int32 init_kv_num)
  {
    if (unlikely(init_kv_num <= 0))
      return 0;
    int64 n = (int64)init_kv_num;
    int32 bit = comm_utils::calc_power(n * 2);
    if (unlikely(bit < MIN_BASK_BIT))
      bit = MIN_BASK_BIT;
    if (unlikely(bit > MAX_BASK_BIT))
      bit = MAX_BASK_BIT;
    return bit;
  }

  // ---- hashmap_expand::rd_iterator 类外定义（头文件内供各翻译单元实例化）----

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  hashmap_expand<K, V, HASH, BALLOC, ALLOC>::rd_iterator::rd_iterator(hashmap_expand &t)
      : host(NULL), holding(false), finished(true), page(NULL), mask(0), cursor(0), buf(), bpos(0)
  {
    assert(t.is_inited());
    if (unlikely(!t.is_inited()))
      return; // 空态兜底：构造报不了错码（断言拦截开发期，release 契约归调用方）
    // 让位自旋：换页/clear 写者已排队或执行中（expand_waiters>0）先不插队
    // ——glibc rwlock 读者优先，此刻硬上读锁会排到睡等的写者前面
    while (unlikely(atomic_load32(&t.expand_waiters) != 0))
      sched_yield();
    t.expand_lock.read_lock(); // 写者持写锁（抄页窗口）时在此睡等，醒来页已换新
    host = &t;
    holding = true;
    page = t.basks; // 读锁内缓存：换页提交在扩容写锁内，持读锁期间不可能发生
    mask = t.hash_mask;
    cursor = 0;
    finished = false;
    scan(); // 扫到首条或落终点态（空表/懒申未立页=立即终点）
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  hashmap_expand<K, V, HASH, BALLOC, ALLOC>::rd_iterator::rd_iterator(rd_iterator &&a) noexcept
      : host(a.host), holding(a.holding), finished(a.finished), page(a.page), mask(a.mask),
        cursor(a.cursor), buf(std::move(a.buf)), bpos(a.bpos)
  {
    a.host = NULL;
    a.holding = false;
    a.finished = true;
    a.page = NULL;
    a.mask = 0;
    a.cursor = 0;
    a.bpos = 0;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  hashmap_expand<K, V, HASH, BALLOC, ALLOC>::rd_iterator::~rd_iterator()
  {
    reset();
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  void hashmap_expand<K, V, HASH, BALLOC, ALLOC>::rd_iterator::reset()
  {
    if (likely(NULL != host && holding))
      host->expand_lock.read_unlock();
    host = NULL;
    holding = false;
    finished = true;
    page = NULL;
    mask = 0;
    cursor = 0;
    bpos = 0; // buf 不清：跨迭代复用，空态下解引用由断言拦
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  typename hashmap_expand<K, V, HASH, BALLOC, ALLOC>::rd_iterator &
  hashmap_expand<K, V, HASH, BALLOC, ALLOC>::rd_iterator::operator++()
  {
    if (unlikely(is_end()))
      return *this; // 终点再自增：空操作（防越界续扫）
    ++bpos;
    // bpos==buf.size() 时当前条目恰是缓冲最后一条仍须吐出；越过 size（已吐尽）才推进到下一行
    if (unlikely(bpos > buf.size()))
      scan(); // 缓冲尽：推进到下一个非空行（行走尽落终点态）
    return *this;
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  const std::pair<K, V> &hashmap_expand<K, V, HASH, BALLOC, ALLOC>::rd_iterator::operator*() const
  {
    assert(NULL != host && !finished && bpos > 0 && bpos <= buf.size());
    return buf[bpos - 1];
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  const std::pair<K, V> *hashmap_expand<K, V, HASH, BALLOC, ALLOC>::rd_iterator::operator->() const
  {
    return &(operator*());
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  void hashmap_expand<K, V, HASH, BALLOC, ALLOC>::rd_iterator::scan()
  {
    const uint64 rows = (0 == mask) ? 0 : (mask + 1);
    while (true)
    {
      if (unlikely(cursor >= rows))
      {
        buf.clear(); // 缓冲清空：当前条目作废（解引用断言拦），++/比较幂等
        bpos = 0;
        finished = true; // 终点态：读锁仍持有到析构/reset（与 end() 相等）
        return;
      }
      const uint64 i = cursor++;
      hash_basket &tb = page[i];

      // 一行一条锁段：数据读锁内走完偶+奇两条链抄齐——锁内无写者手术，
      // 链结构与节点内容完整一致（不会抄到半改键值，也不会踩已还块）；
      // 行内条目可能被并发分拣在偶/奇间搬动，两条链都走即覆盖
      buf.clear();
      bpos = 0;
      host->head->data_lock.read_lock();
      int32 pos = atomic_load32(&tb.list_even);
      while (likely(pos != KV_POS_END))
      {
        hash_kv *p = host->kv_at(pos);
        buf.emplace_back(p->key, p->val);
        pos = p->next;
      }
      pos = atomic_load32(&tb.list_odd);
      while (likely(pos != KV_POS_END))
      {
        hash_kv *p = host->kv_at(pos);
        buf.emplace_back(p->key, p->val);
        pos = p->next;
      }
      host->head->data_lock.read_unlock();
      if (likely(!buf.empty()))
      {
        bpos = 1; // 当前条目=本行首条
        return;
      }
      // 空行：续推下一行
    }
  }

  template <typename K, typename V, typename HASH, typename BALLOC, typename ALLOC>
  typename hashmap_expand<K, V, HASH, BALLOC, ALLOC>::rd_iterator
  hashmap_expand<K, V, HASH, BALLOC, ALLOC>::begin()
  {
    return rd_iterator(*this); // C++17 保证省略：原地构造进调用方变量，无拷贝移动
  }

} // namespace lb_common
