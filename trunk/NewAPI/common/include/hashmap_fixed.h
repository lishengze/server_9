#pragma once

/**
 * @file hashmap_fixed.h
 * @brief 固定容量键值哈希表模块（值入册）
 *
 * 一本固定页数的"键值登记簿"：按 key 登记，值 val 直接存表内节点里；
 * 节点格子由内嵌固定容量内存池（pool_fixed）发放回收；key 在篮子链上
 * 即已登记。共享内存＝描述头（内嵌池头）、篮子数组块、kv 池数据块三块
 * 独立供给；内部申请＝整块连续 [hash头(含池头)|篮子|垫|kv 池数据块]。
 * 节点原子挂篮才是登记发布点——重启挂接按篮子链对账收拾崩溃残留，链外占用格归还池，
 * 活键不丢。【严重】init 的全部重载严禁并发；close 可重入
 * 可并行。
 * @note 只读弱一致迭代走 hashmap_fixed::rd_iterator（begin() 起、支持
 *       for 循环；每篮一条读锁段，契约与限制见其注释）。
 *
 * @note 使用细节见 docs/使用范式/哈希与数据结构.md
 */

#include "comm_errno.h"
#include "comm_sys.h"
#include "matomic.h"
#include "mlock.h"
#include "mutils.h"
#include "pool_fixed.h"

#include <cassert>
#include <cstring>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace lb_common
{
  /**
   * @brief 哈希表头部结构（固定大小）
   *
   * 存表账面（登记数/容量/篮子数/kv 池块大小）与写锁，并内嵌 kv 池的
   * 描述头（pool_fixed_head）——kv 池数据块另放，不随描述头。共享内存
   * 模式下描述头放共享内存里各进程挂接同一份；内部申请模式下居整块
   * 块首。state 立头完成标记：!=1 首用立头，==1 重启恢复，读者挂接
   * 只认 ==1。
   */
  struct hashmap_fixed_head
  {
    atomic_rwlock m_lock;      ///< 数据读写自旋锁（沿 hashmap_expand data_lock 口径，用户裁定）：find_mth/get_mth 持读锁读者并行，insert/erase/update_mth 持写者互斥；纯原子单字可居共享内存，恢复挂接时 init() 复位
    int16 state;               ///< 表状态机（原子访问）：0=未立或已销毁；1=在用；2=待删除（close 销毁进行中——先立牌再清头，崩则挂接见 !=1 走首用重建＝续删收尾）
    int16 is_inshm;            ///< 内存归属：0=内部申请（close 整块释放），1=外部挂接（close 只解绑）
    int32 i_num;               ///< 已登记元素数量（在链键值对个数）；原子访问
    int32 kv_num;              ///< 键值对总容量（池槽位总数），立头后不变
    pool_fixed_head pool_head; ///< kv 池描述头（内嵌）：池的容量、归属、空闲界标——kv 池数据块另放
    int64 basket_size;         ///< 篮子数量（2 的幂），立头后不变
    int64 kv_mem_size;         ///< kv 池数据块大小：挂接时与供给值精确互核（防两代布局混挂）
  };

  /**
   * @brief 固定容量键值哈希表类（场景 1~4）
   *
   * 按 key 登记/查找/注销键值对，值直接存表内节点里，节点格子由内嵌
   * pool_fixed 池发放回收。声明顺序：单线程接口、_mth 接口、维护查询、
   * 控制管理。
   *
   * 限制：
   * - 大小固定，初始时定容不可扩充；键与值都必须为平凡可复制类型
   *   （static_assert 编译期强制），进共享内存另不得含进程私有指针/
   *   引用，各挂接进程须用同一结构定义与同一编译布局
   * - 未初始化/只读挂接误用写接口由 assert 拦截（可用 is_inited() 判定）
   * - 写走互斥自旋锁（*_mth）保证单一写入，读可不加锁；不带锁接口
   *   要求读写在同一线程
   *
   * @note 【严重】init 必须单线程调用严禁并发；close 可重入可并行
   *
   * @tparam K 键类型：必须平凡可复制；进共享内存另不得含进程私有指针/引用
   * @tparam V 值类型：必须平凡可复制；进共享内存另不得含进程私有指针/引用
   * @tparam HASH 哈希函数类型（仿函数：HASH()(key) 返回 uint64）
   */
  template <typename K, typename V, typename HASH>
  class hashmap_fixed
  {
    /** @brief 键值对节点（池数据项：一行登记 = 键 + 冲突链指针 + 值） */
    template <typename T_K, typename T_V>
    struct hashmap_fixed_kv
    {
      T_K key;        ///< 键
      int32 next_pos; ///< 同篮冲突链下一节点的池槽位号，-1=链尾
      T_V val;        ///< 值
    };

  public:
    // ==================== 单线程读写接口（读写在同一线程）====================

    /**
     * @brief 单线程：按键查找并拷贝取出值
     * @param[out] o_val 找到的值（未找到时不改动）
     * @param[in] key 要查找的键
     * @return 0=成功；LBERR_OBJ_NOT_HAVE=键不存在
     */
    int32 find(V &o_val, const K &key);

    /**
     * @brief 单线程：按键取值的存储地址（零拷贝）
     *
     * 返回节点内 val 的地址，调用方可直接读写该值。地址在本次 erase/
     * close 之前有效：erase 后格子还池被复用即悬空——使用期限由调用方
     * 保证（多线程下改用 get_mth，同样受地址时效约束）。
     * @param[in] key 要查找的键
     * @param[out] o_val 值指针
     * @return 0=成功；LBERR_OBJ_NOT_HAVE=键不存在
     */
    int32 get(V *&o_val, const K &key);

    /**
     * @brief 单线程：插入键值对（键重复则报错不覆盖）
     *
     * 从池领一格空白格子写上 key 与 val，先查重，后原子挂进篮子链。
     * @note 写序即崩溃恢复依据：内容先落定、后原子挂篮（挂篮是登记的
     *       发布点，无锁读者此刻起可见完整节点）；挂篮前任何时刻崩溃
     *       ＝格子未发布不可达，重启对账按链外占用格归还池＝本次插入
     *       作废
     * @param[in] key 要插入的键
     * @param[in] val 要插入的值
     * @return 0=成功；LBERR_OBJ_HAVE_EXIST=键已登记；LBERR_OBJ_IS_FULL=容量已满
     */
    int32 insert(const K &key, const V &val);

    /**
     * @brief 不存在则插入、存在则整值更新（返回 1=新插入 0=更新）
     *
     * 现实操作：查重命中就地把该行值改成新值；未命中落一行新登记（同
     * insert 全流程）。查重与改值/落行一步完成。
     * @param[in] key 要登记/改值的键
     * @param[in] val 新值（插入与更新同值语义）
     * @return int32 1=新插入，0=更新了已存在的键，LBERR_OBJ_IS_FULL
     * 表示容量已满（未命中且领不出格子）
     */
    int32 insert_update(const K &key, const V &val);

    /**
     * @brief 单线程：按键注销登记（从链上摘下节点，格子还回池）
     * @param[in] key 要注销的键
     * @return 0=成功；LBERR_OBJ_NOT_HAVE=键不存在
     */
    int32 erase(const K &key);

    /**
     * @brief 单线程：按键注销登记并拷贝带出被删的值
     * @param[out] o_val 被注销的值（键不存在时不改动）
     * @param[in] key 要注销的键
     * @return 0=成功；LBERR_OBJ_NOT_HAVE=键不存在
     */
    int32 erase(V &o_val, const K &key);

    /**
     * @brief 单线程：按键就地改值（回调式，无锁）——唯一的 update
     *
     * 查到登记行后把行内值的引用交给回调就地改（免"find 拷出→改→整值
     * 写回"的两次整值拷贝）。
     * @note 就地改写已发布节点的 val 与无锁读（find/get）并存在数据
     *       竞争；lambda 不得抛异常（会留下半改的值）、不得再调本表
     *       接口（自嵌调用破坏现场）
     * @param[in] key 要改值的键
     * @param[in] func 值更新回调（形如 void(V &val)，就地改 val 的部分字段）
     * @return 0=成功；LBERR_OBJ_NOT_HAVE=键不存在
     */
    template <typename F>
    int32 update(const K &key, F func);

    // ==================== 多线程读写接口（_mth 后缀）====================

    /**
     * @brief 多线程：按键查找并拷贝取出值（持写锁串行）
     * @param[out] o_val 找到的值（未找到时不改动）
     * @param[in] key 要查找的键
     * @return 0=成功；LBERR_OBJ_NOT_HAVE=键不存在
     */
    int32 find_mth(V &o_val, const K &key);

    /**
     * @brief 多线程：按键取值的存储地址（零拷贝，持写锁）
     *
     * 地址时效同单线程 get：其他线程的 erase 随时可作废该地址，使用
     * 期限由使用方协议保证。
     * @param[in] key 要查找的键
     * @param[out] o_val 值指针
     * @return 0=成功；LBERR_OBJ_NOT_HAVE=键不存在
     */
    int32 get_mth(V *&o_val, const K &key);

    /**
     * @brief 多线程：插入键值对（持写锁串行；键重复则报错不覆盖）
     *
     * 只读挂接（is_wr=0）实例不可写，误用由 assert 拦截（release 构建
     * 须由使用方契约保证）。
     * @param[in] key 要插入的键
     * @param[in] val 要插入的值
     * @return 0=成功；LBERR_OBJ_HAVE_EXIST=键已登记；LBERR_OBJ_IS_FULL=容量已满
     */
    int32 insert_mth(const K &key, const V &val);

    /**
     * @brief 多线程版 insert_update：不存在则插入、存在则整值更新（持写互斥锁）
     *
     * 现实操作：同 insert_update 语义，查改/落行在同一写锁临界区，并发对
     * 同键的 upsert 串行化不丢更新。
     * @return int32 1=新插入，0=更新了已存在的键，LBERR_OBJ_IS_FULL
     * 表示容量已满
     */
    int32 insert_update_mth(const K &key, const V &val);

    /**
     * @brief 多线程：按键注销登记（持写锁串行）
     *
     * 只读挂接实例不可写，误用由 assert 拦截（release 构建须由使用方
     * 契约保证）。
     * @param[in] key 要注销的键
     * @return 0=成功；LBERR_OBJ_NOT_HAVE=键不存在
     */
    int32 erase_mth(const K &key);

    /**
     * @brief 多线程：按键注销登记并拷贝带出被删的值（持写锁串行）
     * @param[out] o_val 被注销的值（键不存在时不改动）
     * @param[in] key 要注销的键
     * @return 0=成功；LBERR_OBJ_NOT_HAVE=键不存在
     */
    int32 erase_mth(V &o_val, const K &key);

    /**
     * @brief 多线程：按键就地改值（回调式，持写互斥锁）——唯一的 update
     *
     * 查行与改值在同一临界区，读-改-写原子：并发对同键的多次部分更新
     * 不互相覆盖（对比"find_mth 拷出→改→写回"两步间的丢更新）。
     * @note lambda 不得抛异常（抛出跳过解锁，表被卡死）、不得再调本表
     *       接口（自死锁/破坏现场）
     * @param[in] key 要改值的键
     * @param[in] func 值更新回调（形如 void(V &val)，就地改 val 的部分字段）
     * @return 0=成功；LBERR_OBJ_NOT_HAVE=键不存在
     */
    template <typename F>
    int32 update_mth(const K &key, F func);

    /**
     * @brief 只读弱一致迭代器（多线程协议；无终身锁，begin() 起遍历）
     *
     * 一名抄账员：构造（只在 begin() 里，私有）时缓存篮子数组与掩码
     * （立表后终身不动，无须持锁保护）并扫到首条；++ 前移一条，必要时
     * 逐篮拿数据读锁（m_lock）把整条冲突链的键值对抄进自带缓冲（一篮
     * 一条锁段，锁内链结构与节点内容完整一致），解引用给的是缓冲内副
     * 本的引用（活到下一次 ++/reset）。多迭代器并行（读锁多读者）。
     * 表无序，只支持从头遍历（无按 key 续遍——从任意键起遍历对无序表
     * 无意义）。
     *
     * 弱一致口径：已过游标的篮子新插的键忽略（豁免），未到的篮子到达时
     * 在链即吐；并发 erase/update 的键吐到与否、吐的是哪个时刻的值随该
     * 篮快照时点。篮子数组不换不释放、每篮恰走一次——单次迭代不重。
     * 与 hashmap_expand 版同形（begin/end、operator++、operator*、比较 !=）；拷贝/移动仍全删
     * （纪律与 expand 版统一——它因终身扩容读锁不可拷贝，本表虽无锁可
     * 双放，但家族内两表迭代器一个纪律，且 C++17 保证省略下 for 循环
     * 不需要拷贝移动）。
     *
     * 契约：
     * - 存在迭代器期间写操作必须走 _mth 接口（单线程组与本迭代器混用
     *   是数据竞争）；循环体内 insert/erase/update 均无死锁（本类不持
     *   终身锁），只受弱一致口径约束
     * - close 前迭代器必须已析构（容器通用契约）
     *
     * @note 表未初始化：断言拦截；release 防御落终点态（解引用断言拦、
     *       与 end() 相等——构造函数报不了错码的兜底）
     */
    class rd_iterator
    {
    public:
      /** @brief 析构：落空态（无终身锁，无锁可放） */
      ~rd_iterator();

      /**
       * @brief 前移到下一条（缓冲推进；缓冲尽则推进篮子：数据读锁内整
       *        链抄进缓冲）
       * @return 自增后的迭代器自身；已在终点再自增是空操作
       */
      rd_iterator &operator++();

      /** @brief 当前条目（缓冲内副本的引用；活到下一次 ++/reset，支持 auto &[k, v]） */
      const std::pair<K, V> &operator*() const;

      /** @brief 当前条目指针（缓冲内副本；时效同 operator*） */
      const std::pair<K, V> *operator->() const;

      /** @brief 初始构造，权限转移，并清除 a */
      rd_iterator(rd_iterator &&a) noexcept;

      /** @brief 提前收工：落空态（幂等；析构同径） */
      void reset();

      /** @brief 禁拷贝（纪律与 hashmap_expand 版统一） */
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
      friend class hashmap_fixed;

      /** @brief 私有构造（begin() 唯一入口）：缓存篮子数组/掩码→扫到首条（不拿锁） */
      explicit rd_iterator(hashmap_fixed &t);
      /** 私有默认构造，end() 使用 */
      rd_iterator() : host(NULL), finished(true), bsk(NULL), mask(0), cursor(0),
                      buf(), bpos(0) {}

      /** @brief 是否空态或已走完（终点哨兵比较口径） */
      inline bool is_end() const
      {
        return (finished || nullptr == host);
      }

      /** @brief 从游标起扫下一个非空篮抄齐（当前条目=该篮首条）；篮走尽落终点态 */
      void scan();

      hashmap_fixed *host;              ///< 宿主表指针（NULL=空态：未初始化兜底或已收工）
      bool finished;                    ///< 篮走完标记（true=与 end() 相等）
      int32 *bsk;                       ///< 篮子数组首址缓存（立表后不动）
      uint64 mask;                      ///< 掩码缓存（篮子数-1；0=未初始化）
      uint64 cursor;                    ///< 下一个待抄篮子下标
      std::vector<std::pair<K, V>> buf; ///< 当前非空篮键值抄本（一篮一条锁段抄齐，跨篮复用）
      size_t bpos;                      ///< 已吐条数（含当前条目）：operator* 取 buf[bpos-1]
    };

    /**
     * @brief 取只读迭代器（从头遍历的唯一入口）：缓存篮子数组/掩码→扫
     *        到首条（不拿锁）
     * @return 从头起的迭代器（表未初始化时断言拦截，release 落终点态）
     * @note C++17 保证省略：auto it = m.begin() 与 for (auto &kv : m)
     *       都原地构造不发生拷贝移动——拷贝移动全删仍可用 for 循环
     */
    rd_iterator begin();

    /** @brief 取终点哨兵（不拿锁，反复调用零开销） */
    rd_iterator end() const { return rd_iterator(); }

    // ==================== 维护与查询接口 ====================

    /** @brief 是否已成功 init 且未 close */
    FORCE_INLINE bool is_inited() const
    {
      return (NULL != head) && (atomic_load16(&head->state) == 1);
    }

    /** @brief 获取当前登记的元素数量（并发下为原子读近似快照） */
    FORCE_INLINE int32 size() const
    {
      return (hash_mask > 0 ? atomic_load32(&head->i_num) : 0);
    }
    /** @brief 获取空闲可登记数量（容量减在册数；并发下近似） */
    FORCE_INLINE int32 free_num() const
    {
      return (hash_mask > 0 ? (head->kv_num - atomic_load32(&head->i_num)) : 0);
    }
    /** @brief 获取总容量 */
    FORCE_INLINE int32 total_num() const { return (hash_mask > 0 ? head->kv_num : 0); }
    /** @brief 获取篮子数组大小 */
    FORCE_INLINE int64 basket_size() const { return (hash_mask > 0 ? (int64)(hash_mask + 1) : 0); }

    // ==================== 控制管理接口（生命周期）====================

    /**
     * @brief 取篮子数组块的对齐要求：字长 8（篮子项做 32 位原子访问 4
     *        即可，取 8 与家族口径一致且免分配器对齐下限冲突——用户裁定）
     * @return 对齐字节数（2 的幂）
     */
    static constexpr size_t basket_align() { return (size_t)8; }

    /**
     * @brief 取 kv 池数据块（与节点数组）的对齐要求
     *
     * 转调内嵌池的 pool_fixed::data_align（对齐口径归池管，单一来源，
     * 池侧改值自动传导）。
     * @return 对齐字节数（2 的幂）
     */
    static constexpr size_t data_align() { return pool_fixed<m_kv>::data_align(); }

    /**
     * @brief 计算篮子数组块所需字节数（int32 × 篮子数，可给大）
     *
     * 篮子数 = 不小于 容量×篮子倍数 的最小 2 的幂（至少 2、至多 2^30）；
     * 挂接双方须用相同的 (it_num, basket_multi) 折出同一篮子数。
     * @param[in] it_num 键值对容量
     * @param[in] basket_multi 篮子倍数（限幅 [2,4]：出界就近收进范围）
     * @return 篮子数组块字节数
     */
    static int64 need_basket_size(int32 it_num, int32 basket_multi)
    {
      return (calc_basket_num(it_num, basket_multi) * (int64)sizeof(int32));
    }

    /**
     * @brief 计算 kv 池数据块所需字节数（空闲号栈+对齐垫+节点数组，与
     *        pool_fixed::need_data_size 同口径，可给大；首址按
     *        data_align() 对齐供给，头部按供给值登记互核）
     * @param[in] it_num 键值对容量
     * @return kv 池数据块字节数
     */
    static constexpr int64 need_kv_size(int32 it_num)
    {
      return pool_fixed<m_kv>::need_data_size(it_num);
    }

    /**
     * @brief 初始化：指定容量与篮子倍数，内部整块申请（new 路径，完全连续）
     *
     * [hash 头（含池头）| 篮子数组 | 对齐垫 | kv 池数据块] 一次申请：
     * 头部居块首，篮子紧随头部，kv 池数据块垫齐随尾；篮子置 -1 链尾
     * 哨兵，池码成全空闲，就绪后置 state。池挂接在内嵌池头上（内存
     * 不归池管，close 只解绑，整块由本类释放）。已初始化时静默返回 0，
     * 重复 init 须先 close()。
     *
     * @note 【严重】必须单线程调用，严禁并发：申请与立头期间无任何并发
     *       保护；须先 init 完成、再把实例交对外使用
     *
     * @param[in] it_num 键值对容量
     * @param[in] basket_multi 篮子倍数（限幅 [2,4]：出界就近收进范围；
     *            篮子数约为容量的几倍）
     * @return 0=成功（含重复调用静默成功）；LBERR_ARGV_WRONG=容量非法；
     *         LBERR_MEM_ALLOC_FAIL=内存申请失败
     */
    int32 init(int32 it_num, int32 basket_multi);

    /**
     * @brief 初始化：挂接外部内存（共享内存或调用方自管内存，三块分开供给）
     *
     * 三块内存由调用方分配，互不要求连续（也可放同一段内存的不同区域）：
     * 描述头（固定大小，可排进描述头数组/登记表集中管理，按
     * alignof(hashmap_fixed_head) 对齐校验）、篮子数组块（按 basket_align()
     * 校验，可给大）、kv 池数据块（按 data_align() 校验，可给大）。
     *
     * 写者挂接（is_wr=1，仅一个进程，进程内可多线程写）依头部 state
     * 分两条路径：
     * - 未立头（state!=1，首用）：立头（先把 state 清 0——建册中途
     *   core，下次仍走立头路径重建；kv_mem_size 记入本次供给值）、篮子
     *   置 -1；内嵌池头先清零再以写者身份常规挂接（复用脏页上池头可能
     *   残留上代旧账——残留 state=1 会让池挂接走恢复路径沿用脏账，
     *   与全新建册矛盾），池首用立头自然码成全空闲
     * - 已立头（state==1，重启再挂）：校验容量、篮子数与 kv_mem_size
     *   和立头时精确一致（防两代参数/布局混挂）后绑定，先复位旧写者
     *   崩溃可能持锁而死的锁（本表锁与池锁各一把，池锁由池挂接复位），
     *   再收拾崩溃残留（recover：按篮子链对账，链外占用格归还池）。
     *   此路径写共享内存，多进程只读挂接不走此路径
     *
     * 只读挂接（is_wr=0，可多进程同时挂）：须占有进程已把头部立起
     * （state=1）且容量、篮子数、kv_mem_size 与立头一致；本实例不向
     * 共享内存写一个字节，仅 find/get 与查询；写接口误用由 assert 拦截
     * （release 构建须由使用方契约保证）。
     * 已初始化时静默返回 0，重复 init 须先 close()。
     *
     * @note 【严重】必须单线程调用，严禁并发：立头与崩溃恢复期间无任何
     *       并发保护，两个线程同时对同一目标内存 init 会写出混合损坏
     *       的结构且无法恢复；写者挂接与读者挂接也不可并发；须先
     *       init 完成、再把实例交对外使用
     *
     * @param[in] mem_head 描述头首址（固定大小，独立于另两块）
     * @param[in] mem_basket 篮子数组块首址
     * @param[in] mem_kv kv 池数据块首址（空闲号栈居块首，节点数组垫齐随尾）
     * @param[in] basket_mem_size 篮子数组块内存大小（按 need_basket_size
     *            申请，可给大）
     * @param[in] kv_mem_size kv 池数据块内存大小（按 need_kv_size 申请，
     *            可给大；立头时记入头部，挂接双方精确互核）
     * @param[in] it_num 键值对容量（须与立头时一致），需要稍大于实际所需容量
     * @param[in] basket_multi 篮子倍数（限幅 [2,4]：限幅后须与立头时折出
     *            的篮子数一致）
     * @param[in] is_wr 1=写者挂接（首用立头或重启恢复），0=只读挂接
     * @return 0=成功（含重复调用静默成功）；LBERR_ARGV_WRONG=指针为空/
     *         未对齐/大小不足/参数非法/容量、篮子数或 kv_mem_size 与
     *         头部记录不符/节点对齐超出共享内存上限；
     *         LBERR_OBJ_INIT_FAIL=只读挂接时头部尚未立头；
     *         LBERR_MEM_ALLOC_FAIL=不会出现（本路径不申请）
     */
    int32 init(hashmap_fixed_head *mem_head, void *mem_basket, void *mem_kv,
               int64 basket_mem_size, int64 kv_mem_size,
               int32 it_num, int32 basket_multi, int32 is_wr = 1);

    /**
     * @brief 关闭哈希表，释放资源（可重入可并行）
     *
     * 内部申请的整块收回（头部+篮子+池数据块一体，池随整块走）；外部
     * 挂接：写者关闭＝销毁拆除（与 hashmap_expand close 同语义，用户
     * 裁定）——复位头部立头标记，同一共享段可重新立头（三块内存归供
     * 给方不代还）；读者关闭只解绑不动共享内存一个字节。并行收口：入口原子抢占解绑权，唯一抢到者收尾释放，其余
     * 并发/重入调用者直接返回，不会二次释放。
     * @note 须保证关闭时无其他线程在读/写（容器通用契约）；可并行仅指
     *       多个 close 调用之间
     */
    void close();

    hashmap_fixed() : head(NULL), hash_mask(0), basket(NULL), is_writer(0), kv_pool() {}
    ~hashmap_fixed() { close(); }

    // 持有内存资源，禁拷贝避免二次释放
    hashmap_fixed(const hashmap_fixed &) = delete;
    hashmap_fixed &operator=(const hashmap_fixed &) = delete;

  protected:
    // ==================== 内部实现（保护成员与辅助函数）====================

    using m_kv = hashmap_fixed_kv<K, V>; ///< 键值对节点类型（池数据项）

    /** @brief 键类型必须平凡可复制：节点进共享内存按裸内存搬运、参与
     *         无锁读发布协议；共享内存下另须不含进程私有指针/引用
     *         （使用约束，编译期查不出） */
    static_assert(std::is_trivially_copyable<K>::value,
                  "hashmap_fixed requires trivially copyable K");

    /** @brief 值类型必须平凡可复制：节点格子由内嵌 pool_fixed 发放回收，
     *         池只按位置发原始内存不调构造/析构，无锁读发布协议也按
     *         裸内存搬运节点；非平凡类型存值须先用平凡载体（如定长
     *         字节区）承载 */
    static_assert(std::is_trivially_copyable<V>::value,
                  "hashmap_fixed requires trivially copyable V (pool_fixed slot item)");

    /** @brief 布局不变式：内嵌池头在描述头内的偏移满足池头自身的对齐
     *         要求——描述头按 alignof(hashmap_fixed_head) 对齐供给/块首
     *         对齐申请后，内嵌池头的原子访问不错位 */
    static_assert(offsetof(hashmap_fixed_head, pool_head) % alignof(pool_fixed_head) == 0,
                  "embedded pool_fixed_head must stay aligned inside hashmap_fixed_head");

    hashmap_fixed_head *head; ///< 描述头指针：内部申请=自申请整块块首；共享内存=外部供给的描述头
    uint64 hash_mask;         ///< 哈希掩码（篮子数量-1）；0=未初始化哨兵
    int32 *basket;            ///< 篮子数组：篮子项存冲突链首节点的池槽位号
    int32 is_writer;          ///< 写者身份：1=可写（内部申请恒 1），0=只读挂接（写接口误用由 assert 拦截）
    pool_fixed<m_kv> kv_pool; ///< 键值对节点池：描述头内嵌于 hashmap_fixed_head（pool_head），数据块另置

    /**
     * @brief 在篮子冲突链上按 key 找节点
     * @param[out] o_prev 找到时返回前一节点（链首命中为 nullptr）
     * @param[in] basket_pos 篮子下标
     * @param[in] key 要找的键
     * @return 找到的池槽位号（>=0）；LBERR_OBJ_NOT_HAVE=键不存在
     */
    FORCE_INLINE int32 find_basket_key(m_kv *&o_prev, uint64 basket_pos, const K &key)
    {
      m_kv *prev = nullptr;
      int32 tpos = atomic_load32(basket + basket_pos);
      while (tpos >= 0)
      {
        m_kv *pkv = kv_pool.pos2buf(tpos);
        if (pkv->key == key)
        {
          o_prev = prev;
          return tpos;
        }
        prev = pkv;
        tpos = pkv->next_pos;
      }
      return LBERR_OBJ_NOT_HAVE;
    }

    /**
     * @brief 把槽位从篮子冲突链上摘下，节点还回池
     * @param[in] basket_pos 篮子下标
     * @param[in] tprev 前一节点（nullptr=链首命中）
     * @param[in] tpos 要摘下的池槽位号
     */
    FORCE_INLINE void del_basket_pos(uint64 basket_pos, m_kv *tprev, int32 tpos)
    {
      m_kv *pkv = kv_pool.pos2buf(tpos);
      // 先取后继、先改链后还格：摘链（原子写篮子或前驱链指针）即注销
      // 生效，新读者不再走到本节点，已走进旧链的读者经 next 正常走完
      int32 tnext = pkv->next_pos;
      if (nullptr == tprev)
      {
        atomic_store32(basket + basket_pos, tnext);
      }
      else
      {
        atomic_store32(&tprev->next_pos, tnext);
      }
      // 已摘链。此后任何 core，节点不可达——恢复对账按链外占用格归还
      // 池＝补完本次删除（活键不丢、格子不丢）
      atomic_fetch_sub32(&head->i_num, 1);
      // 此处 core：仅 i_num 多减 1——恢复重数修正；还格未做——恢复对账补还
      kv_pool.release(tpos);
    }

    /**
     * @brief 原子抢占解绑权并复位本实例成员（close 族收口共用）
     *
     * 头部指针原子换出，唯一抢到者拿到旧头并收尾，其余并发/重入调用者
     * 拿到 NULL 直接返回；抢到后本实例其余成员一并复位（含写者身份），
     * 内嵌池一并 close（内存不归池管时只解绑）。
     * @return 抢到的头部指针；NULL=未初始化或已被并发 close 抢先
     */
    hashmap_fixed_head *unbind();

    /**
     * @brief 计算篮子数量：不小于 容量×篮子倍数 的最小 2 的幂
     *
     * 倍数入参限幅到 [2,4]（出界含 0/负数一律就近收进范围）——限幅
     * 收口在本函数，init 与 need_basket_size 全走这里，挂接双方即使
     * 传了不同的越界值也折出同一篮子数，互核不受影响。
     * @param[in] it_num 键值对容量
     * @param[in] basket_multi 篮子倍数（限幅 [2,4]）
     * @return 篮子数量
     */
    static int64 calc_basket_num(int32 it_num, int32 basket_multi);

    /** @brief 描述头的对齐要求（= alignof(hashmap_fixed_head)：头内 int64、自旋锁与内嵌池头做原子访问） */
    static constexpr size_t head_align()
    {
      return alignof(hashmap_fixed_head);
    }

    /** @brief 内部申请整块内篮子数组的偏移：头部之后按 basket_align() 取整 */
    static constexpr int64 basket_off()
    {
      return (int64)ALIGN_UP((int64)sizeof(hashmap_fixed_head), (int64)basket_align());
    }

    /** @brief 内部申请整块内 kv 池数据块的偏移：篮子数组之后按 data_align() 垫齐 */
    static constexpr int64 pool_data_off(int64 bnum)
    {
      return (int64)ALIGN_UP(basket_off() + bnum * (int64)sizeof(int32), (int64)data_align());
    }

    /** @brief 内部申请整块的块首对齐要求：max(alignof(头部), data_align())——块首达标各段同时达标 */
    static constexpr size_t block_align()
    {
      return (head_align() > data_align()) ? head_align() : data_align();
    }

    /** @brief 计算内部申请整块所需字节数（头部+篮子+对齐垫+kv 池数据块） */
    static constexpr int64 need_buf_size(int32 it_num, int64 bnum)
    {
      return pool_data_off(bnum) + need_kv_size(it_num);
    }

    /** @brief 共享内存挂接的对齐上限判定：节点对齐超过 CACHE_ALIGN_SIZE
     *         时拒绝（共享内存分配常规只保证页内缓存行级对齐，超限首址
     *         无法保证；new 路径不受此限） */
    static bool shm_align_limit()
    {
      return ((int64)data_align() > (int64)CACHE_ALIGN_SIZE);
    }

    /**
     * @brief 挂接参数校验（三块内存的指针、对齐与大小）
     * @param[in] mem_head 描述头首址
     * @param[in] mem_basket 篮子数组块首址
     * @param[in] mem_kv kv 池数据块首址
     * @param[in] basket_mem_size 篮子数组块内存大小
     * @param[in] kv_mem_size kv 池数据块内存大小
     * @param[in] bnum 篮子数量（calc_basket_num 已算）
     * @param[in] it_num 键值对容量
     * @return 0=通过；LBERR_ARGV_WRONG=指针为空/未对齐/大小不足/节点对齐超限
     */
    static int32 check_attach(hashmap_fixed_head *mem_head, void *mem_basket, void *mem_kv,
                              int64 basket_mem_size, int64 kv_mem_size,
                              int64 bnum, int32 it_num);

    /**
     * @brief 校验并绑定已立头的表，内嵌池按身份挂接
     *
     * 写者重启再挂（绑定后接锁复位与 recover，见 init）与只读挂接
     * （is_wr=0）共用：校验头部已立头（state=1，只读挂接遇未立头返
     * 回 LBERR_OBJ_INIT_FAIL 由调用方重试）、归属为外部挂接、容量、
     * 篮子数与 kv_mem_size 与立头时精确一致（防两代参数/布局混挂）；
     * 通过后绑定本实例指针与写者身份，内嵌池按 i_pool_wr 身份挂接同一
     * kv 池数据块（1=写者：池自身复位池锁沿用号栈；0=读者：不写池块
     * 一个字节）。池挂接失败时回滚本实例绑定。前提：check_attach 已
     * 通过（由 init 入口统一校验）。
     * @param[in] mem_head 描述头首址
     * @param[in] mem_basket 篮子数组块首址
     * @param[in] mem_kv kv 池数据块首址
     * @param[in] kv_mem_size kv 池数据块内存大小
     * @param[in] bnum 篮子数量（calc_basket_num 已算）
     * @param[in] it_num 键值对容量
     * @param[in] i_pool_wr 挂接身份：1=写者，0=读者
     * @return 0=成功；LBERR_ARGV_WRONG=容量、篮子数或 kv_mem_size 与头部
     *         记录不符/归属不符；LBERR_OBJ_INIT_FAIL=头部尚未立头（只读
     *         挂接）；池挂接的错误码原样透传
     */
    int32 bind_attach(hashmap_fixed_head *mem_head, void *mem_basket, void *mem_kv,
                      int64 kv_mem_size, int64 bnum, int32 it_num, int32 i_pool_wr);

    /**
     * @brief 收拾写者崩溃残留在表里的中间状态（重启再挂路径专用）
     *
     * 前提：旧写者已死、无并发写者；读者无锁只读，期间读到的是收拾过程
     * 中的某个完整链表快照，收拾完成后最终一致。节点在链即已登记、
     * 链外即未发布或已注销（无占用标记可查），对账以链为准：逐篮走链
     * 数出在链键数重记 i_num（插/删任一步 core 造成的计数漂移归零）；
     * 按在链集合重写内嵌池的空闲账（pool_fixed::rebuild_free）——链外
     * 的占用格子一律归还，半途插入作废（未发布）、半途删除补完（还格），
     * 活键不丢、格子不丢。收拾过程自身再 core，下次重挂按同一规则收敛
     * （重写空闲账是整体重记不依赖旧账内容，单调推进不回退）。
     */
    void recover();
  };

  // ---- hashmap_fixed 类外定义（复杂实现，头文件内供各翻译单元实例化）----

  template <typename K, typename V, typename HASH>
  int32 hashmap_fixed<K, V, HASH>::find(V &o_val, const K &key)
  {
    assert(NULL != head && atomic_load16(&head->state) == 1);

    m_kv *tprev = nullptr;
    uint64 tk = (HASH()(key) & hash_mask);
    int32 tpos = find_basket_key(tprev, tk, key);
    if (likely(tpos >= 0))
    {
      o_val = kv_pool.pos2buf(tpos)->val;
      return 0;
    }
    return LBERR_OBJ_NOT_HAVE;
  }

  template <typename K, typename V, typename HASH>
  int32 hashmap_fixed<K, V, HASH>::get(V *&o_val, const K &key)
  {
    assert(NULL != head && atomic_load16(&head->state) == 1);

    m_kv *tprev = nullptr;
    uint64 tk = (HASH()(key) & hash_mask);
    int32 tpos = find_basket_key(tprev, tk, key);
    if (likely(tpos >= 0))
    {
      o_val = &(kv_pool.pos2buf(tpos)->val);
      return 0;
    }
    return LBERR_OBJ_NOT_HAVE;
  }

  template <typename K, typename V, typename HASH>
  int32 hashmap_fixed<K, V, HASH>::insert(const K &key, const V &val)
  {
    assert(NULL != head && is_writer == 1 && atomic_load16(&head->state) == 1);

    uint64 tk = (HASH()(key) & hash_mask);
    int32 thead = atomic_load32(basket + tk);
    int32 tpos = thead;
    while (tpos >= 0)
    {
      const m_kv *pkv = kv_pool.pos2buf(tpos); // 查重只读：键与链指针
      if (unlikely(pkv->key == key))
        return LBERR_OBJ_HAVE_EXIST;
      tpos = pkv->next_pos;
    }

    m_kv *pkv = NULL;
    int32 pos = kv_pool.take(pkv); // 领空白格子（失败=池尽=容量满）
    if (unlikely(pos < 0))
      return LBERR_OBJ_IS_FULL;

    pkv->key = key;
    pkv->val = val;
    pkv->next_pos = thead;
    // 内容先落定、后原子挂篮发布（无锁读者此刻起可见完整节点）；挂篮
    // 前崩溃＝格子未发布不可达，恢复对账归还池＝插入作废（见 recover）
    atomic_write_fence();
    atomic_store32(basket + tk, pos);
    // 此处 core：已入链，仅 i_num 少加 1——恢复重数在链键数修正
    atomic_fetch_add32(&head->i_num, 1);
    return 0;
  }

  template <typename K, typename V, typename HASH>
  int32 hashmap_fixed<K, V, HASH>::insert_update(const K &key, const V &val)
  {
    assert(NULL != head && is_writer == 1 && atomic_load16(&head->state) == 1);

    uint64 tk = (HASH()(key) & hash_mask);
    int32 thead = atomic_load32(basket + tk);
    int32 tpos = thead;
    while (tpos >= 0)
    {
      m_kv *pkv = kv_pool.pos2buf(tpos);
      if (unlikely(pkv->key == key))
      {
        pkv->val = val; // 命中：就地整值更新（在链行，块必在用，无还块面）
        return 0;
      }
      tpos = pkv->next_pos;
    }

    // 未命中：落新行（同 insert 尾段）
    m_kv *pkv = NULL;
    int32 pos = kv_pool.take(pkv); // 领空白格子（失败=池尽=容量满）
    if (unlikely(pos < 0))
      return LBERR_OBJ_IS_FULL;

    pkv->key = key;
    pkv->val = val;
    pkv->next_pos = thead;
    atomic_write_fence();
    atomic_store32(basket + tk, pos);
    atomic_fetch_add32(&head->i_num, 1);
    return 1;
  }

  template <typename K, typename V, typename HASH>
  int32 hashmap_fixed<K, V, HASH>::insert_update_mth(const K &key, const V &val)
  {
    assert(NULL != head && is_writer == 1 && atomic_load16(&head->state) == 1);
    head->m_lock.write_lock();
    int32 ret = insert_update(key, val); // 锁内转调单线程版（同 insert_mth 形制）
    head->m_lock.write_unlock();
    return ret;
  }

  template <typename K, typename V, typename HASH>
  int32 hashmap_fixed<K, V, HASH>::erase(const K &key)
  {
    assert(NULL != head && is_writer == 1 && atomic_load16(&head->state) == 1);

    m_kv *tprev = nullptr;
    uint64 tk = (HASH()(key) & hash_mask);
    int32 tpos = find_basket_key(tprev, tk, key);
    if (unlikely(tpos < 0))
      return LBERR_OBJ_NOT_HAVE;
    del_basket_pos(tk, tprev, tpos);
    return 0;
  }

  template <typename K, typename V, typename HASH>
  int32 hashmap_fixed<K, V, HASH>::erase(V &o_val, const K &key)
  {
    assert(NULL != head && is_writer == 1 && atomic_load16(&head->state) == 1);

    m_kv *tprev = nullptr;
    uint64 tk = (HASH()(key) & hash_mask);
    int32 tpos = find_basket_key(tprev, tk, key);
    if (unlikely(tpos < 0))
      return LBERR_OBJ_NOT_HAVE;
    o_val = kv_pool.pos2buf(tpos)->val;
    del_basket_pos(tk, tprev, tpos);
    return 0;
  }

  template <typename K, typename V, typename HASH>
  template <typename F>
  int32 hashmap_fixed<K, V, HASH>::update(const K &key, F func)
  {
    assert(NULL != head && is_writer == 1 && atomic_load16(&head->state) == 1);

    uint64 tk = (HASH()(key) & hash_mask);
    int32 tpos = atomic_load32(basket + tk);
    while (tpos >= 0)
    {
      m_kv *pkv = kv_pool.pos2buf(tpos);
      if (unlikely(pkv->key == key))
      {
        func(pkv->val); // 就地部分字段更新
        return 0;
      }
      tpos = pkv->next_pos;
    }
    return LBERR_OBJ_NOT_HAVE;
  }

  template <typename K, typename V, typename HASH>
  int32 hashmap_fixed<K, V, HASH>::find_mth(V &o_val, const K &key)
  {
    assert(NULL != head && atomic_load16(&head->state) == 1);

    m_kv *tprev = nullptr;
    uint64 tk = (HASH()(key) & hash_mask);
    head->m_lock.read_lock();
    int32 tpos = find_basket_key(tprev, tk, key);
    if (likely(tpos >= 0))
    {
      o_val = kv_pool.pos2buf(tpos)->val;
      head->m_lock.read_unlock();
      return 0;
    }
    head->m_lock.read_unlock();
    return LBERR_OBJ_NOT_HAVE;
  }

  template <typename K, typename V, typename HASH>
  int32 hashmap_fixed<K, V, HASH>::get_mth(V *&o_val, const K &key)
  {
    assert(NULL != head && atomic_load16(&head->state) == 1);

    m_kv *tprev = nullptr;
    uint64 tk = (HASH()(key) & hash_mask);
    head->m_lock.read_lock();
    int32 tpos = find_basket_key(tprev, tk, key);
    if (likely(tpos >= 0))
    {
      o_val = &(kv_pool.pos2buf(tpos)->val);
      head->m_lock.read_unlock();
      return 0;
    }
    head->m_lock.read_unlock();
    return LBERR_OBJ_NOT_HAVE;
  }

  template <typename K, typename V, typename HASH>
  int32 hashmap_fixed<K, V, HASH>::insert_mth(const K &key, const V &val)
  {
    assert(NULL != head && is_writer == 1 && atomic_load16(&head->state) == 1);
    head->m_lock.write_lock();
    int32 ret = insert(key, val);
    head->m_lock.write_unlock();
    return ret;
  }

  template <typename K, typename V, typename HASH>
  int32 hashmap_fixed<K, V, HASH>::erase_mth(const K &key)
  {
    assert(NULL != head && is_writer == 1 && atomic_load16(&head->state) == 1);

    m_kv *tprev = nullptr;
    uint64 tk = (HASH()(key) & hash_mask);
    head->m_lock.write_lock();
    int32 tpos = find_basket_key(tprev, tk, key);
    if (unlikely(tpos < 0))
    {
      head->m_lock.write_unlock();
      return LBERR_OBJ_NOT_HAVE;
    }
    del_basket_pos(tk, tprev, tpos);
    head->m_lock.write_unlock();
    return 0;
  }

  template <typename K, typename V, typename HASH>
  int32 hashmap_fixed<K, V, HASH>::erase_mth(V &o_val, const K &key)
  {
    assert(NULL != head && is_writer == 1 && atomic_load16(&head->state) == 1);

    m_kv *tprev = nullptr;
    uint64 tk = (HASH()(key) & hash_mask);
    head->m_lock.write_lock();
    int32 tpos = find_basket_key(tprev, tk, key);
    if (unlikely(tpos < 0))
    {
      head->m_lock.write_unlock();
      return LBERR_OBJ_NOT_HAVE;
    }
    o_val = kv_pool.pos2buf(tpos)->val;
    del_basket_pos(tk, tprev, tpos);
    head->m_lock.write_unlock();
    return 0;
  }

  template <typename K, typename V, typename HASH>
  template <typename F>
  int32 hashmap_fixed<K, V, HASH>::update_mth(const K &key, F func)
  {
    assert(NULL != head && is_writer == 1 && atomic_load16(&head->state) == 1);
    head->m_lock.write_lock();
    int32 ret = update(key, func);
    head->m_lock.write_unlock();
    return ret;
  }

  template <typename K, typename V, typename HASH>
  int32 hashmap_fixed<K, V, HASH>::init(int32 it_num, int32 basket_multi)
  {
    if (unlikely(it_num <= 0))
      return LBERR_ARGV_WRONG;
    if (unlikely(NULL != head))
      return 0;

    // 整块一次申请：[hash头(含池头) | 篮子数组 | 对齐垫 | kv 池数据块]，
    // 块首按 block_align() 过对齐（头部、篮子与池数据块都就位）
    int64 bnum = calc_basket_num(it_num, basket_multi);
    int64 bsize = need_buf_size(it_num, bnum);
    if (unlikely(bsize <= 0))
      return LBERR_ARGV_WRONG; // 数量与节点尺寸乘积溢出，按参数错误处理

    char *buf = static_cast<char *>(comm_utils::aligned_malloc((size_t)bsize, block_align()));
    if (unlikely(NULL == buf))
      return LBERR_MEM_ALLOC_FAIL;

    // 头部居块首（值初始化清零全部字段——含池头 state=0，池挂接走
    // 首用立头）；篮子与池数据块按各自偏移切在块内
    hashmap_fixed_head *h = new (buf) hashmap_fixed_head();
    head = h;
    basket = reinterpret_cast<int32 *>(buf + basket_off());
    hash_mask = (uint64)(bnum - 1);
    is_writer = 1;
    atomic_store16(&h->state, 0);
    h->m_lock.init();
    h->i_num = 0;
    h->kv_num = it_num;
    h->is_inshm = 0; // 内部申请：close 时整块释放
    h->basket_size = bnum;
    h->kv_mem_size = need_kv_size(it_num); // 需值口径（本路径无挂接互核，仅供查询）
    for (int64 i = 0; i < bnum; ++i)
      basket[i] = -1; // 链尾哨兵

    // 池挂接在内嵌池头上，数据块用整块内垫齐后的尾段；池记 is_inshm=1
    // （内存不归池管，close 只解绑）——整块由本类申请、由本类整块释放
    int32 ret = kv_pool.init(&h->pool_head, buf + pool_data_off(bnum),
                             need_kv_size(it_num), it_num, 1);
    if (unlikely(0 != ret))
    {
      // 池立起失败：回滚本实例绑定并整块释放
      head = NULL;
      basket = NULL;
      hash_mask = 0;
      is_writer = 0;
      comm_utils::aligned_free((void *)buf);
      return ret;
    }
    atomic_store16(&h->state, 1); // 头、篮子与池备好后放行
    return 0;
  }

  template <typename K, typename V, typename HASH>
  int32 hashmap_fixed<K, V, HASH>::init(hashmap_fixed_head *mem_head, void *mem_basket, void *mem_kv,
                                        int64 basket_mem_size, int64 kv_mem_size,
                                        int32 it_num, int32 basket_multi, int32 is_wr)
  {
    if (unlikely(NULL != head))
      return 0;
    if (unlikely(it_num <= 0))
      return LBERR_ARGV_WRONG;

    int64 bnum = calc_basket_num(it_num, basket_multi); // 倍数限幅 [2,4]
    int32 ret = check_attach(mem_head, mem_basket, mem_kv,
                             basket_mem_size, kv_mem_size, bnum, it_num);
    if (unlikely(0 != ret))
      return ret;

    if (likely(0 != is_wr))
    {
      if (atomic_load16(&mem_head->state) != 1)
      {
        // 首次立头：三块内存可为含残留旧值的复用页，这里全部重写
        atomic_store16(&mem_head->state, 0); // 先清立头标记：建册中途 core，下次仍走立头重建
        head = mem_head;
        basket = static_cast<int32 *>(mem_basket);
        hash_mask = (uint64)(bnum - 1);
        is_writer = 1;
        mem_head->m_lock.init();
        mem_head->i_num = 0;
        mem_head->kv_num = it_num;
        mem_head->is_inshm = 1; // 外部挂接：close 只解绑不释放
        mem_head->basket_size = bnum;
        mem_head->kv_mem_size = kv_mem_size; // 记供给值：挂接双方精确互核（防两代布局混挂）
        for (int64 i = 0; i < bnum; ++i)
          basket[i] = -1; // 链尾哨兵

        // 池强制重立成全空闲新池：内嵌池头先清零（复用脏页上池头可能
        // 残留上代账面——残留 state=1 会让常规挂接走恢复路径沿用脏账，
        // 与全新建册矛盾），再以写者身份常规挂接——state=0 自然走首用
        // 立头，码全空闲号栈放行
        new (&mem_head->pool_head) pool_fixed_head();
        ret = kv_pool.init(&mem_head->pool_head, mem_kv, kv_mem_size, it_num, 1);
        if (unlikely(0 != ret))
        {
          // 池立起失败：回滚本实例绑定
          head = NULL;
          basket = NULL;
          hash_mask = 0;
          is_writer = 0;
          return ret;
        }
        atomic_store16(&mem_head->state, 1); // 头、篮子与池备好后放行挂接方
      }
      else
      {
        // 重启再挂已立头的表：校验一致后绑定，复位残留锁并收拾崩溃残留
        ret = bind_attach(mem_head, mem_basket, mem_kv, kv_mem_size,
                          bnum, it_num, 1);
        if (unlikely(0 != ret))
          return ret;
        mem_head->m_lock.init(); // 旧写者崩溃可能持锁而死：先复位再开门（池锁由池挂接复位）
        recover();
      }
    }
    else
    {
      // 只读挂接：不写共享内存一个字节，须头部已立起且参数与立头一致
      ret = bind_attach(mem_head, mem_basket, mem_kv, kv_mem_size,
                        bnum, it_num, 0);
      if (unlikely(0 != ret))
        return ret;
    }
    return 0;
  }

  template <typename K, typename V, typename HASH>
  void hashmap_fixed<K, V, HASH>::close()
  {
    int32 t_wr = is_writer;            // 解绑前留写者身份（unbind 复位成员）
    hashmap_fixed_head *th = unbind(); // 原子抢占解绑权（内嵌池一并收口）
    if (unlikely(NULL == th))
      return;
    if (th->is_inshm == 0)
    {
      // 内部申请：整块连续头部居块首——按块对齐一次性释放
      comm_utils::aligned_free((void *)th);
      return;
    }
    if (likely(0 != t_wr))
    {
      // 写者关闭＝销毁拆除（与 hashmap_expand close 同语义，用户裁定）：
      // 先立牌 state=2（销毁进行中——崩在 memset 前后任何点，下次挂接见
      // state!=1 即走首用立头防御性重建＝续删收尾），随后头整体清零（归
      // 0，共享段可重新立头，旧数据作废）；三块内存归供给方本类不代还。
      // 读者关闭只解绑不动共享内存一个字节
      atomic_store16(&th->state, 2);
      std::memset((void *)th, 0, sizeof(hashmap_fixed_head));
    }
  }

  template <typename K, typename V, typename HASH>
  hashmap_fixed_head *hashmap_fixed<K, V, HASH>::unbind()
  {
    hashmap_fixed_head *th = atomic_exchange_ptr(&head, (hashmap_fixed_head *)NULL);
    if (likely(NULL != th))
    {
      hash_mask = 0;
      basket = NULL;
      is_writer = 0;
      kv_pool.close();
    }
    return th;
  }

  template <typename K, typename V, typename HASH>
  int64 hashmap_fixed<K, V, HASH>::calc_basket_num(int32 it_num, int32 basket_multi)
  {
    // 倍数限幅 [2,4]：越界入参折回边界值，不做参数错误
    if (unlikely(basket_multi < 2))
      basket_multi = 2;
    else if (unlikely(basket_multi > 4))
      basket_multi = 4;
    int32 tn = comm_utils::calc_power((int64)it_num * (int64)basket_multi);
    if (unlikely(tn < 1))
      tn = 1; // 至少 2 个篮子：掩码 0 是未初始化哨兵，不能当合法掩码
    if (unlikely(tn > 30))
      tn = 30; // 上限 2^30 个篮子（约 4GB），防指数饱和溢出
    return ((int64)1 << tn);
  }

  template <typename K, typename V, typename HASH>
  int32 hashmap_fixed<K, V, HASH>::check_attach(hashmap_fixed_head *mem_head, void *mem_basket, void *mem_kv,
                                                int64 basket_mem_size, int64 kv_mem_size,
                                                int64 bnum, int32 it_num)
  {
    if (unlikely(NULL == mem_head || NULL == mem_basket || NULL == mem_kv))
      return LBERR_ARGV_WRONG;
    if (unlikely(shm_align_limit()))
      return LBERR_ARGV_WRONG; // 节点对齐要求超出共享内存挂接上限
    if (unlikely(((uint64)mem_head & (uint64)(head_align() - 1)) != 0))
      return LBERR_ARGV_WRONG; // 头内 int64/自旋锁/内嵌池头做原子访问，描述头错位不可挂
    if (unlikely(((uint64)mem_basket & (uint64)(basket_align() - 1)) != 0))
      return LBERR_ARGV_WRONG; // 篮子项做 32 位原子访问，篮子块错位不可挂
    if (unlikely(((uint64)mem_kv & (uint64)(data_align() - 1)) != 0))
      return LBERR_ARGV_WRONG; // 池数据块错位：号栈与节点对齐的语义前提
    if (unlikely(basket_mem_size < bnum * (int64)sizeof(int32)))
      return LBERR_ARGV_WRONG; // 篮子块装不下篮子数组（块可以给大）
    if (unlikely(kv_mem_size < need_kv_size(it_num)))
      return LBERR_ARGV_WRONG; // 池数据块装不下号栈+节点数组（块可以给大）
    return 0;
  }

  template <typename K, typename V, typename HASH>
  int32 hashmap_fixed<K, V, HASH>::bind_attach(hashmap_fixed_head *mem_head, void *mem_basket, void *mem_kv,
                                               int64 kv_mem_size, int64 bnum, int32 it_num, int32 i_pool_wr)
  {
    if (unlikely(atomic_load16(&mem_head->state) != 1))
      return LBERR_OBJ_INIT_FAIL; // 只读挂接须头部已立头；写者重启再挂必经外层 state==1 判定，此行为防御
    if (unlikely(mem_head->is_inshm != 1))
      return LBERR_ARGV_WRONG; // 已立头的表应登记为外部挂接（内部申请的头不对外挂接）
    if (unlikely(mem_head->kv_num != it_num || mem_head->basket_size != bnum))
      return LBERR_ARGV_WRONG; // 容量或篮子数与立头记录不符（防两代参数混挂）
    if (unlikely(mem_head->kv_mem_size != kv_mem_size))
      return LBERR_ARGV_WRONG; // kv 池数据块供给值与立头记录不符（防两代布局混挂）

    head = mem_head;
    basket = static_cast<int32 *>(mem_basket);
    hash_mask = (uint64)(mem_head->basket_size - 1);
    is_writer = i_pool_wr;
    int32 ret = kv_pool.init(&mem_head->pool_head, mem_kv, kv_mem_size, it_num, i_pool_wr);
    if (unlikely(0 != ret))
    {
      // 池挂接失败：回滚本实例绑定
      head = NULL;
      basket = NULL;
      hash_mask = 0;
      is_writer = 0;
      return ret;
    }
    return 0;
  }

  template <typename K, typename V, typename HASH>
  void hashmap_fixed<K, V, HASH>::recover()
  {
    // 逐篮走链收集在链槽位号（链由写协议保证无环：挂篮是原子换头、
    // 摘链先接后继，崩溃不会成环）
    std::vector<int32> used_pos;
    for (uint64 b = 0; b <= hash_mask; ++b)
    {
      int32 tpos = atomic_load32(basket + b);
      while (tpos >= 0)
      {
        used_pos.push_back(tpos);
        tpos = kv_pool.pos2buf(tpos)->next_pos;
      }
    }
    atomic_store32(&head->i_num, (int32)used_pos.size());
    // 按在链集合对账池的空闲账——链外占用格归还（半途插入作废、
    // 半途删除补完）
    kv_pool.rebuild_free(used_pos);
  }

  // ---- hashmap_fixed::rd_iterator 类外定义（头文件内供各翻译单元实例化）----

  template <typename K, typename V, typename HASH>
  hashmap_fixed<K, V, HASH>::rd_iterator::rd_iterator(hashmap_fixed &t)
      : host(NULL), finished(true), bsk(NULL), mask(0), cursor(0), buf(), bpos(0)
  {
    assert(t.is_inited());
    if (unlikely(!t.is_inited()))
      return; // 空态兜底：构造报不了错码（断言拦截开发期，release 契约归调用方）
    host = &t;
    bsk = t.basket; // 篮子数组与掩码立表后终身不动（close 前），无须持锁缓存
    mask = t.hash_mask;
    cursor = 0;
    finished = false;
    scan(); // 扫到首条或落终点态（空表=立即终点）
  }

  template <typename K, typename V, typename HASH>
  hashmap_fixed<K, V, HASH>::rd_iterator::rd_iterator(rd_iterator &&a) noexcept
      : host(a.host), finished(a.finished), bsk(a.bsk), mask(a.mask),
        cursor(a.cursor), buf(std::move(a.buf)), bpos(a.bpos)
  {
    a.host = NULL;
    a.finished = true;
    a.bsk = NULL;
    a.mask = 0;
    a.cursor = 0;
    a.bpos = 0;
  }

  template <typename K, typename V, typename HASH>
  hashmap_fixed<K, V, HASH>::rd_iterator::~rd_iterator()
  {
    reset();
  }

  template <typename K, typename V, typename HASH>
  void hashmap_fixed<K, V, HASH>::rd_iterator::reset()
  {
    host = NULL;
    finished = true;
    bsk = NULL;
    mask = 0;
    cursor = 0;
    bpos = 0; // buf 不清：跨迭代复用，空态下解引用由断言拦
  }

  template <typename K, typename V, typename HASH>
  typename hashmap_fixed<K, V, HASH>::rd_iterator &
  hashmap_fixed<K, V, HASH>::rd_iterator::operator++()
  {
    if (unlikely(is_end()))
      return *this; // 终点再自增：空操作（防越界续扫）
    ++bpos;
    // bpos==buf.size() 时当前条目恰是缓冲最后一条仍须吐出；越过 size（已吐尽）才推进到下一篮
    if (unlikely(bpos > buf.size()))
      scan(); // 缓冲尽：推进到下一个非空篮（篮走尽落终点态）
    return *this;
  }

  template <typename K, typename V, typename HASH>
  const std::pair<K, V> &hashmap_fixed<K, V, HASH>::rd_iterator::operator*() const
  {
    assert(NULL != host && !finished && bpos > 0 && bpos <= buf.size());
    return buf[bpos - 1];
  }

  template <typename K, typename V, typename HASH>
  const std::pair<K, V> *hashmap_fixed<K, V, HASH>::rd_iterator::operator->() const
  {
    return &(operator*());
  }

  template <typename K, typename V, typename HASH>
  void hashmap_fixed<K, V, HASH>::rd_iterator::scan()
  {
    const uint64 rows = (0 == mask) ? 0 : (mask + 1); // mask=0 未初始化哨兵即零篮（与 expand 版同构）
    while (true)
    {
      if (unlikely(cursor >= rows))
      {
        buf.clear(); // 缓冲清空：当前条目作废（解引用断言拦），++/比较幂等
        bpos = 0;
        finished = true; // 终点态（与 end() 相等）
        return;
      }
      const uint64 i = cursor++;

      // 一篮一条锁段：数据读锁内走完整条冲突链抄齐——锁内无写者手术，
      // 链结构与节点内容完整一致（不会抄到半改键值，也不会踩已还格）
      buf.clear();
      bpos = 0;
      host->head->m_lock.read_lock();
      int32 tpos = atomic_load32(bsk + i);
      while (likely(tpos >= 0))
      {
        m_kv *pkv = host->kv_pool.pos2buf(tpos);
        buf.emplace_back(pkv->key, pkv->val);
        tpos = pkv->next_pos;
      }
      host->head->m_lock.read_unlock();
      if (likely(!buf.empty()))
      {
        bpos = 1; // 当前条目=本篮首条
        return;
      }
      // 空篮：续推下一篮
    }
  }

  template <typename K, typename V, typename HASH>
  typename hashmap_fixed<K, V, HASH>::rd_iterator
  hashmap_fixed<K, V, HASH>::begin()
  {
    return rd_iterator(*this); // C++17 保证省略：原地构造进调用方变量，无拷贝移动
  }

} // namespace lb_common
