#pragma once

/**
 * @file ring_window.h
 * @brief 环形有序窗口（从大到小）
 *
 * 用于少量（几百个）需排序的对象（如行情价格挡位），替代 map。
 * 两级结构：ring_window 单窗口（固定 N 数组 + 二分 + 搬移保序）；
 * ring_range_buf 二级索引（外层环形数组存 key 范围与窗口指针，窗口满
 * 溢出到下一范围，范围格满翻倍扩容）。
 *
 * @note 模板实现，N 必须是 2 的幂；数据应小（推荐存指针）
 * @note 使用细节见 docs/使用范式/哈希与数据结构.md §7
 */

#include "comm_errno.h"
#include "comm_sys.h"
// #include "mutils.h"

#include <cstring>
#include <new>

namespace lb_common
{

  /** @brief 窗口内单个键值对 */
  template <typename T_K, typename T_V>
  struct ring_window_data
  {
    T_K key; ///< 键
    T_V val; ///< 值

    ring_window_data() = default;
    ring_window_data(const T_K &k, const T_V &v) : key(k), val(v) {}
  };

  /** @brief 窗口内位置与状态：flag 0-空；1-存在；2-下一个；3-末尾 */
  struct ring_window_addr
  {
    int32 index; ///< 索引位置
    int32 flag;  ///< 状态标志

    ring_window_addr() : index(-1), flag(0) {}
    ring_window_addr(int32 idx, int32 f) : index(idx), flag(f) {}
  };

  template <int N, typename K, typename V, class CMP>
  class ring_window
  {
  private:
    /** @brief 键值对类型别名 */
    typedef ring_window_data<K, V> m_it;

    int32 used;      ///< 当前元素数量
    int32 start_idx; ///< 最优元素所在数组下标
    int32 mask;      ///< 环形索引掩码（N-1）
    m_it bufs[N];    ///< 键值对数组（[start_idx, start_idx+used) 为活数据）

    FORCE_INLINE int32 next(int32 idx) const { return ((idx + 1) & mask); }
    FORCE_INLINE int32 prev(int32 idx) const { return ((idx + mask) & mask); }
    /** @brief 位置（相对头）转数组下标 */
    FORCE_INLINE int32 pos_to_idx(int32 pos) const { return ((start_idx + pos) & mask); }
    /** @brief 数组下标转位置（相对头） */
    FORCE_INLINE int32 idx_to_pos(int32 idx) const { return ((idx - start_idx + N) & mask); }

    /**
     * @brief 二分定位键
     * @param[out] o_pos 找到的位置（或插入位置）
     * @param[in] key 要查找的键
     * @return int32 -1 空；0 头相等；1 头为下一个；2 中间相等；
     *         3 中间下一个；4 末尾（比全部小）
     */
    int32 find_pos(int32 &o_pos, K key);

    /** @brief 腾位后移一格：把 (move_end, start_next] 每格取 prev 值 */
    void move_back(int32 move_end, int32 start_next);

    /** @brief 腾位前移一格：把 [move_start, move_end) 每格写向 prev */
    void move_forward(int32 move_end, int32 move_start);

  public:
    /** @brief 取指定下标的键值对（配合 first_i/next_i 遍历） */
    FORCE_INLINE ring_window_data<K, V> &get(int32 idx)
    {
      assert(idx >= 0 && idx < N);
      return bufs[idx];
    }
    /** @brief 取指定下标的值 */
    FORCE_INLINE V &get_val(int32 idx)
    {
      assert(idx >= 0 && idx < N);
      return bufs[idx].val;
    }

    /** @brief 最优元素下标，空返回 -1 */
    FORCE_INLINE int32 first_i() const { return (used > 0 ? start_idx : -1); }
    /** @brief 最差元素下标，空返回 -1 */
    FORCE_INLINE int32 last_i() const { return (used > 0 ? ((start_idx + used - 1) & mask) : -1); }

    /** @brief 下一个元素下标（更差方向），末尾返回 -1 */
    FORCE_INLINE int32 next_i(int32 idx) const
    {
      if (used > 0 && idx != ((start_idx + used - 1) & mask))
        return ((idx + 1) & mask);
      return -1;
    }

    /** @brief 上一个元素下标（更优方向），头部返回 -1 */
    FORCE_INLINE int32 prev_i(int32 idx) const
    {
      if (used > 0 && idx != start_idx)
        return ((idx + mask) & mask);
      return -1;
    }

    /** @brief 当前元素数量 */
    FORCE_INLINE int32 size() const { return used; }
    /** @brief 是否还有空位 */
    FORCE_INLINE bool have_space() const { return used < N; }

    /**
     * @brief 查找键的位置和状态
     * @param[out] o_addr 位置与状态（flag==1 表示存在）
     * @param[in] key 要查找的键
     * @return bool 是否找到
     * @note insert_find 的前导；空窗口时会把 start_idx 重置为 N/2
     *       （空表重定心），非空时不改状态
     */
    bool find(ring_window_addr &o_addr, K key);

    /** @brief 覆写指定下标的值 */
    FORCE_INLINE void set_val(const V &val, int32 idx)
    {
      assert(idx >= 0 && idx < N);
      bufs[idx].val = val;
    }

    /**
     * @brief 按前导 find 的结果插入键值对（可能覆盖或搬移现有数据）
     *
     * @param[out] o_move 被驱逐元素（仅返回 1 时有效）
     * @param[in] find_addr 前导 find 的结果
     * @param[in] val 要插入的值
     * @param[in] key 要插入的键
     * @return int32 0=插入成功（含覆盖已有键，仅更新值）；1=窗口满发生
     *         驱逐（被驱逐者恒为窗口最差者），元素经 o_move 返回；<0=预留
     */
    int32 insert_find(ring_window_data<K, V> &o_move, ring_window_addr &find_addr, const V &val, K key);

    /**
     * @brief 头部直接插入（无序原语，要求 key 优于当前头）
     * @return 插入下标，满返回 -1
     * @note val 在前、key 在后
     */
    int32 push_head(const V &val, K key)
    {
      if (used >= N)
        return -1;

      int32 dst_idx = prev(start_idx);
      bufs[dst_idx].key = key;
      bufs[dst_idx].val = val;
      start_idx = dst_idx;
      used++;
      return dst_idx;
    }

    /**
     * @brief 尾部直接插入（无序原语，要求 key 劣于当前尾）
     * @return 插入下标，满返回 -1
     * @note val 在前、key 在后
     */
    int32 push_tail(const V &val, K key)
    {
      if (used >= N)
        return -1;

      int32 dst_idx = ((start_idx + used) & mask);
      bufs[dst_idx].key = key;
      bufs[dst_idx].val = val;
      used++;
      return dst_idx;
    }

    /**
     * @brief 删除最优元素
     * @param[out] o_move 被删除的元素
     * @return bool 成功返回 true，空窗口返回 false
     */
    bool pop(ring_window_data<K, V> &o_move)
    {
      if (used == 0)
      {
        return false;
      }

      o_move = bufs[start_idx];
      start_idx = next(start_idx);
      used--;
      return true;
    }

    /**
     * @brief 删除指定键的元素
     * @param[out] o_move 被删除的值
     * @param[in] key 要删除的键
     * @return bool 成功返回 true，键不存在返回 false
     */
    bool erase(V &o_move, K key);

    /** @brief 清空重置（数据不擦，靠 used 作废） */
    void reset()
    {
      start_idx = (N >> 1);
      used = 0;
      mask = N - 1;
    }

    ring_window() : used(0), start_idx((N >> 1)), mask(N - 1)
    {
      static_assert((N & (N - 1)) == 0, "N must be a power of 2");
    }

    ~ring_window() = default;
  };

  // ---- ring_window 类外定义（复杂实现，头文件内供各翻译单元实例化）----

  template <int N, typename K, typename V, class CMP>
  int32 ring_window<N, K, V, CMP>::find_pos(int32 &o_pos, K key)
  {
    if (used == 0)
    {
      o_pos = 0;
      return -1;
    }

    CMP cmp;
    int64 cmp_res = cmp(bufs[start_idx].key, key);
    if (cmp_res == 0)
    {
      o_pos = 0;
      return 0;
    }
    else if (cmp_res < 0)
    {
      o_pos = 0;
      return 1;
    }
    else if (used == 1)
    {
      o_pos = 1;
      return 4;
    }

    int32 left = 0;
    int32 right = used;
    while (left < right)
    {
      int32 mid = left + ((right - left) >> 1);
      cmp_res = cmp(bufs[pos_to_idx(mid)].key, key);

      if (cmp_res == 0)
      {
        o_pos = mid;
        return 2; // 已存在，返回当前位置
      }
      else if (cmp_res > 0)
      { // 目标key更小，插入右侧
        left = mid + 1;
      }
      else
      {
        right = mid;
      }
    }
    o_pos = left;
    return (left < used ? 3 : 4); // 目标key 的下一key 位置
  }

  template <int N, typename K, typename V, class CMP>
  void ring_window<N, K, V, CMP>::move_back(int32 move_end, int32 start_next)
  {
    int32 dst = start_next;
    while (dst != move_end)
    {
      int32 src = prev(dst);
      bufs[dst] = bufs[src];
      dst = src;
    }
  }

  template <int N, typename K, typename V, class CMP>
  void ring_window<N, K, V, CMP>::move_forward(int32 move_end, int32 move_start)
  {
    int32 src = move_start;
    int32 dst = prev(src);
    while (src != move_end)
    {
      bufs[dst] = bufs[src];
      dst = src;
      src = next(src);
    }
  }

  template <int N, typename K, typename V, class CMP>
  bool ring_window<N, K, V, CMP>::find(ring_window_addr &o_addr, K key)
  {
    int32 fpos;
    int32 fret = find_pos(fpos, key);

    switch (fret)
    {
    case 0: // 头相等
      o_addr.index = start_idx;
      o_addr.flag = 1;
      break;
    case 1: // 优于头，头为下一个
      o_addr.index = start_idx;
      o_addr.flag = 2;
      break;
    case 2: // 中间或末尾相等
      o_addr.index = pos_to_idx(fpos);
      o_addr.flag = 1;
      break;
    case 3: // 下一个中间
      o_addr.index = pos_to_idx(fpos);
      o_addr.flag = 2;
      break;
    case 4: // 末尾
      o_addr.index = ((start_idx + used - 1) & mask);
      o_addr.flag = 3;
      break;
    default: // case -1: 空表重定心
      start_idx = (N >> 1);
      o_addr.index = start_idx;
      o_addr.flag = 0;
      break;
    }

    return (o_addr.flag == 1);
  }

  template <int N, typename K, typename V, class CMP>
  int32 ring_window<N, K, V, CMP>::insert_find(ring_window_data<K, V> &o_move,
                                               ring_window_addr &find_addr, const V &val, K key)
  {
    int32 ret = 0;
    int32 dst_idx = find_addr.index;

    if (find_addr.flag < 2)
    {
      bufs[dst_idx].key = key;
      bufs[dst_idx].val = val;
    }
    else if (find_addr.flag == 3)
    {
      if (used < N)
      {
        dst_idx = ((start_idx + used) & mask);
        bufs[dst_idx].key = key;
        bufs[dst_idx].val = val;
      }
      else
      {
        // 被驱逐者必须是窗口最差者：此时（尾后插）为新 key 自己，
        // 窗口数据不动——改驱逐旧尾会留下非最优 N 个且范围序颠倒
        o_move.key = key;
        o_move.val = val;
        ret = 1;
      }
    }
    else if (dst_idx == start_idx)
    {
      dst_idx = prev(find_addr.index);
      start_idx = dst_idx;
      if (used >= N)
      {
        o_move = bufs[dst_idx];
        ret = 1;
      }
      bufs[dst_idx].key = key;
      bufs[dst_idx].val = val;
    }
    else
    {
      if (used >= N)
      {
        o_move = bufs[prev(start_idx)];
        ret = 1;
      }
      if (idx_to_pos(dst_idx) < (used >> 1))
      {
        move_forward(dst_idx, start_idx);
        start_idx = prev(start_idx);
        dst_idx = prev(dst_idx);
      }
      else
      { // 中间（向尾部移位腾位）
        // 终点：非满=首空槽，满=旧尾槽（满时 (start+used)&mask 即头槽，
        // 从头槽发起会把旧尾值灌进活数据头）
        int last_pos = (used >= N) ? ((start_idx + used - 1) & mask)
                                   : ((start_idx + used) & mask);
        move_back(dst_idx, last_pos);
      }
      bufs[dst_idx].key = key;
      bufs[dst_idx].val = val;
    }

    if (find_addr.flag != 1 && used < N)
      used++;

    return ret;
  }

  template <int N, typename K, typename V, class CMP>
  bool ring_window<N, K, V, CMP>::erase(V &o_move, K key)
  {
    int32 fpos;
    int32 fret = find_pos(fpos, key);
    int32 dst_idx;

    switch (fret)
    {
    case 0: // 头相等
      o_move = bufs[start_idx].val;
      start_idx = next(start_idx);
      break;
    case 1: // 优于头，头为下一个
      return false;
    case 2: // 中间相等
      dst_idx = pos_to_idx(fpos);
      o_move = bufs[dst_idx].val;

      if (fpos < (used >> 1))
      {
        move_back(start_idx, dst_idx);
        start_idx = next(start_idx);
      }
      else
      {
        move_forward(((start_idx + used) & mask), next(dst_idx));
      }

      break;
    case 3: // 下一个中间
      return false;
    case 4:
      // case 4 是"比全部小的不存在键"，非尾相等——误删真尾会静默丢数据
      return false;
    default: // case -1://5
      return false;
    }

    used--;
    return true;
  }

  /** @brief 范围项：一段 key 域 [last_key, first_key]（降序）与窗口指针 */
  template <class K, class V, class CMP>
  struct ring_range_data
  {
    K first_key; ///< 本范围最优键（最大）
    K last_key;  ///< 本范围最差键（最小）
    V *val;      ///< 指向窗口的指针

    ring_range_data() : first_key(), last_key(), val(nullptr) {}

    /** @brief 以单键立范围 */
    void init(V *pv, K key)
    {
      first_key = key;
      last_key = key;
      val = pv;
    }

    /** @brief 按新键扩张范围 */
    void update(K new_key)
    {
      CMP cmp;
      if (cmp(first_key, new_key) < 0)
      {
        first_key = new_key;
      }
      if (cmp(last_key, new_key) > 0)
      {
        last_key = new_key;
      }
    }
  };

  /** @brief 范围位置与状态：flag 0-空；1-存在；2-当前；3-末尾（win_addr 为窗口内定位） */
  struct ring_range_addr
  {
    int32 index;               ///< 范围索引
    int32 flag;                ///< 状态标志：0-空；1-存在；2-当前；3-末尾
    ring_window_addr win_addr; ///< 窗口地址信息

    /**
     * @brief 默认构造函数
     */
    ring_range_addr() : index(-1), flag(0) {}

    /**
     * @brief 构造函数
     *
     * @param[in] idx 范围索引
     * @param[in] f 状态标志
     * @param[in] addr 窗口地址信息
     */
    ring_range_addr(int32 idx, int32 f, const ring_window_addr &addr) : index(idx), flag(f), win_addr(addr) {}
  };

  template <int N, class K, class V, class CMP>
  class ring_range_buf
  {
  private:
    using m_val = ring_window<N, K, V, CMP>;
    using m_it = ring_range_data<K, m_val, CMP>;

    /** @brief 空闲窗口缓存池容量 */
    static constexpr int32 RING_RANGE_VAL_BUFNUM = 8;

    int32 used;       ///< 范围数量（活范围占 bufs[start_idx, start_idx+used)）
    int32 start_idx;  ///< 最优范围所在下标
    int32 mask;       ///< 范围数组容量掩码（容量-1）
    int32 v_num;      ///< 全部窗口内元素总数
    m_it *bufs;       ///< 范围数组（堆分配，满翻倍）
    int32 free_num;   ///< 空闲窗口池现存数量
    int32 free_first; ///< 空闲窗口池首个下标
    m_val *free_vals[RING_RANGE_VAL_BUFNUM]; ///< 空闲窗口缓存池

    FORCE_INLINE int32 next(int32 idx) const { return ((idx + 1) & mask); }
    FORCE_INLINE int32 prev(int32 idx) const { return ((idx + mask) & mask); }
    /** @brief 位置（相对头）转数组下标 */
    FORCE_INLINE int32 pos_to_idx(int32 pos) const { return (start_idx + pos) & mask; }
    /** @brief 数组下标转位置（相对头） */
    FORCE_INLINE int32 idx_to_pos(int32 idx) const { return (idx - start_idx + mask + 1) & mask; }

    /** @brief 按窗口实际首尾键刷新范围域 */
    static void update_it(m_it &pi);

    /**
     * @brief 范围数组二分定位
     * @param[out] o_pos 找到的位置（或插入位置）
     * @param[in] key 要查找的键
     * @return int32 -1 空；0 头域内；1 优于头域；2 中间域内；
     *         3 中间下一个；4 末尾（比全部小）
     */
    int32 find_pos(int32 &o_pos, K key);

    /** @brief 腾位后移一格：把 (move_end, start_next] 每格取 prev 值 */
    void move_back(int32 move_end, int32 start_next);

    /** @brief 腾位前移一格：把 [move_start, move_end) 每格写向 prev */
    void move_forward(int32 move_end, int32 move_start);

    /**
     * @brief 范围数组翻倍扩容
     * @param[in] prev_idx 溢出源范围下标（空洞落其之后）
     * @return int32 供新范围落位的空洞下标，失败返回错误码
     */
    int32 expand(int32 prev_idx);

    /**
     * @brief 从空闲池发放一个窗口（池空则补货）
     * @return int32 0 成功，负数错误码
     */
    int32 alloc_val(m_val *&o_val);

    /** @brief 窗口回收进空闲池（池满 delete） */
    void free_val(m_val *pval);

  public:
    /** @brief 取全局最优值 */
    FORCE_INLINE bool first_val(V &o_val)
    {
      if (unlikely(used <= 0))
        return false;
      m_val *tf_win = bufs[start_idx].val;
      int32 tfi_win = tf_win->first_i();
      if (unlikely(tfi_win == -1))
        return false;
      o_val = tf_win->get_val(tfi_win);
      return true;
    }

    /** @brief 取范围下标对应的窗口（配合 start_i/next_i 跨窗口遍历） */
    FORCE_INLINE ring_window<N, K, V, CMP> *get_window(int32 idx) { return bufs[idx].val; }

    /** @brief 最优范围下标，空返回 -1 */
    FORCE_INLINE int32 start_i() const { return used > 0 ? start_idx : -1; }

    /** @brief 最差范围下标，空返回 -1 */
    FORCE_INLINE int32 last_i() const { return used > 0 ? ((start_idx + used - 1) & mask) : -1; }

    /**
     * @brief 下一个范围下标（更差方向），末尾返回 -1
     */
    FORCE_INLINE int32 next_i(int32 idx) const
    {
      if (used > 0 && idx != ((start_idx + used - 1) & mask))
        return ((idx + 1) & mask);
      return -1;
    }

    /** @brief 上一个范围下标（更优方向），头部返回 -1 */
    FORCE_INLINE int32 prev_i(int32 idx) const
    {
      if (used > 0 && idx != start_idx)
        return ((idx + mask) & mask);
      return -1;
    }

    /** @brief 全部窗口内元素总数 */
    FORCE_INLINE int32 num() const { return v_num; }

    /** @brief 范围数量 */
    FORCE_INLINE int size() const { return used; }

    /**
     * @brief 查找键的位置和状态（含窗口内定位）
     * @param[out] o_addr 位置与状态（flag==1 表示存在）
     * @param[in] key 要查找的键
     * @return bool 是否找到
     * @note insert_find 的前导；空表时会把 start_idx 重置为 4，
     *       非空时不改状态
     */
    bool find(ring_range_addr &o_addr, K key);

    /** @brief 取 find 结果地址处的值 */
    FORCE_INLINE V &get_val(ring_range_addr &addr)
    {
      m_val *pval = bufs[addr.index].val;
      return pval->get_val(addr.win_addr.index);
    }

    /**
     * @brief 按前导 find 的结果插入键值对（可能触发溢出链/新建窗口/扩容）
     *
     * @param[in] find_addr 前导 find 的结果
     * @param[in] val 要插入的值
     * @param[in] key 要插入的键
     * @return int32 0=新插入；1=已存在（仅覆盖值）；<0=内存申请失败
     * @note OOM 语义：窗口层已腾位驱逐后若 alloc/expand 失败，返回负码、
     *       插入未完成、被驱逐元素已丢失（无出参交还），结构处于数据
     *       不完整中间态，不应继续使用该实例
     */
    int32 insert_find(ring_range_addr &find_addr, const V &val, K key);

    /**
     * @brief 删除指定键的元素（窗口删空则收范围格）
     * @param[out] o_move 被删除的值
     * @param[in] key 要删除的键
     * @return bool 成功返回 true，键不存在返回 false
     */
    bool erase(V &o_move, K key);

    /**
     * @brief 删除全局最优元素（跨窗口，窗口删空则收范围格）
     * @param[out] o_move 被删除的值
     * @return bool 成功返回 true，空返回 false
     */
    bool pop(V &o_move);

    /** @brief 清空重置（不释放 bufs，复用前须 close） */
    void init();

    /** @brief 释放全部资源（窗口、空闲池、范围数组），可重入 */
    void close();

    // 构造即初始化空闲池指针：防遗忘 init() 直接用读到垃圾指针
    ring_range_buf()
        : used(0),
          start_idx(0),
          mask(0),
          v_num(0),
          bufs(NULL),
          free_num(0),
          free_first(0)
    {
      for (int32 i = 0; i < RING_RANGE_VAL_BUFNUM; i++)
      {
        free_vals[i] = NULL;
      }
    }

    ~ring_range_buf() { close(); }

    // 持有裸资源（bufs、free_vals[]），禁拷贝/移动避免双重释放
    ring_range_buf(const ring_range_buf &) = delete;
    ring_range_buf &operator=(const ring_range_buf &) = delete;
    ring_range_buf(ring_range_buf &&) = delete;
    ring_range_buf &operator=(ring_range_buf &&) = delete;
  };

  // ---- ring_range_buf 类外定义（复杂实现，头文件内供各翻译单元实例化）----

  template <int N, class K, class V, class CMP>
  void ring_range_buf<N, K, V, CMP>::update_it(m_it &pi)
  {
    m_val *pw = pi.val;
    int tf = pw->first_i();
    int tl = pw->last_i();
    pi.first_key = pw->get(tf).key;
    pi.last_key = pw->get(tl).key;
  }

  template <int N, class K, class V, class CMP>
  int32 ring_range_buf<N, K, V, CMP>::find_pos(int32 &o_pos, K key)
  {
    if (used == 0)
    {
      o_pos = 0;
      return -1;
    }

    CMP cmp;
    m_it *pi = bufs + start_idx;
    int64 first_res = cmp(pi->first_key, key);
    int64 last_res = cmp(pi->last_key, key);
    if (first_res >= 0 && last_res <= 0)
    {
      o_pos = 0;
      return 0;
    }
    else if (first_res < 0)
    {
      o_pos = 0;
      return 1;
    }
    else if (used == 1)
    {
      o_pos = 1;
      return 4;
    }

    int32 left = 0;
    int32 right = used;
    while (left < right)
    {
      int mid = left + ((right - left) >> 1);
      pi = bufs + pos_to_idx(mid);
      first_res = cmp(pi->first_key, key);
      last_res = cmp(pi->last_key, key);

      if (first_res >= 0 && last_res <= 0)
      {
        o_pos = mid;
        return 2; // 已存在，返回当前位置
      }
      else if (last_res > 0)
      { // 目标key更小，插在右侧
        left = mid + 1;
      }
      else
      {
        right = mid;
      }
    }
    o_pos = left;
    return (left < used ? 3 : 4); // 目标key 的下一key 位置
  }

  template <int N, class K, class V, class CMP>
  void ring_range_buf<N, K, V, CMP>::move_back(int32 move_end, int32 start_next)
  {
    int dst = start_next;
    while (dst != move_end)
    {
      int src = prev(dst);
      bufs[dst] = bufs[src];
      dst = src;
    }
  }

  template <int N, class K, class V, class CMP>
  void ring_range_buf<N, K, V, CMP>::move_forward(int32 move_end, int32 move_start)
  {
    int32 src = move_start;
    int32 dst = prev(src);
    while (src != move_end)
    {
      bufs[dst] = bufs[src];
      dst = src;
      src = next(src);
    }
  }

  template <int N, class K, class V, class CMP>
  int32 ring_range_buf<N, K, V, CMP>::expand(int32 prev_idx)
  {
    int32 tn;
    // int32 tadd;
    if (mask > 0)
    {
      assert(used == mask + 1);
      tn = (mask + 1) * 2;
      // tadd = mask+1;
    }
    else
    {
      tn = RING_RANGE_VAL_BUFNUM * 2;
      // tadd = RING_RANGE_VAL_BUFNUM*2;
    }

    m_it *pn = new (std::nothrow) m_it[tn];
    if (NULL == pn)
    {
      return LBERR_MEM_ALLOC_FAIL;
    }

    if (mask == 0)
    {
      used = 0;
      start_idx = 4;
      mask = tn - 1;
      v_num = 0;
      bufs = pn;
      free_first = 0;
      free_num = 0;
      return start_idx;
    }

    int32 i = 0;
    int32 td = 4;
    int32 ts = start_idx;
    // td 必须用新数组掩码 tmask 推进（成员 mask 仍旧值，回卷会写坏新
    // 数组头部安全边界）；ts 用旧掩码走旧数组
    int32 tmask = tn - 1;
    // 第一段按计数搬 [start..prev_idx]（共 pos(prev_idx)+1 个）：环回
    // 终点判断在整环边界（源为最后范围）会漏搬 0 个、空洞错落头部
    int32 move1 = idx_to_pos(prev_idx) + 1;
    while (i < move1)
    {
      pn[td] = bufs[ts];
      td = (td + 1) & tmask;
      ts = (ts + 1) & mask;
      i++;
    }
    int32 ret = td;
    td = (td + 1) & tmask;

    while (i < (mask + 1))
    {
      pn[td] = bufs[ts];
      td = (td + 1) & tmask;
      ts = (ts + 1) & mask;
      i++;
    }
    delete[] bufs;

    bufs = pn;
    start_idx = 4;
    mask = tn - 1;
    return ret;
  }

  template <int N, class K, class V, class CMP>
  int32 ring_range_buf<N, K, V, CMP>::alloc_val(m_val *&o_val)
  {
    if (free_num <= 0)
    {
      // 补货须整池补齐（只补 NULL 槽位）——槽位不清零会导致重复发放
      free_first = 0;
      for (int i = 0; i < RING_RANGE_VAL_BUFNUM; i++)
      {
        if (free_vals[i] == NULL)
        {
          m_val *tp = new (std::nothrow) m_val;
          if (NULL == tp)
            return LBERR_MEM_ALLOC_FAIL;
          free_vals[i] = tp;
        }
      }
      free_num = RING_RANGE_VAL_BUFNUM;
    }
    o_val = free_vals[free_first];
    // 取走槽位立即置 NULL：不清零时池空补货循环不识别已发槽位，会重复发放
    free_vals[free_first] = NULL;
    free_first++;
    free_num--;
    return 0;
  }

  template <int N, class K, class V, class CMP>
  void ring_range_buf<N, K, V, CMP>::free_val(m_val *pval)
  {
    pval->reset();
    if (free_first + free_num < RING_RANGE_VAL_BUFNUM)
    {
      // 归位到池尾空槽（[free_first, free_first+free_num) 为占用区），
      // 写头部空槽会覆盖先前回收的指针造成泄漏
      free_vals[free_first + free_num] = pval;
      free_num++;
    }
    else if (free_num < RING_RANGE_VAL_BUFNUM)
    {
      free_first--;
      free_vals[free_first] = pval;
      free_num++;
    }
    else
    {
      delete pval;
    }
  }

  template <int N, class K, class V, class CMP>
  bool ring_range_buf<N, K, V, CMP>::find(ring_range_addr &o_addr, K key)
  {
    int32 fpos = 0;
    int32 fret = find_pos(fpos, key);
    int32 dst_win;
    m_val *pval;

    switch (fret)
    {
    case 0: // 头相等
      pval = bufs[start_idx].val;
      o_addr.index = start_idx;
      o_addr.flag = pval->find(o_addr.win_addr, key);
      if (o_addr.flag == 0)
      {
        o_addr.flag = 2;
      }
      break;
    case 1: // 优于头，头为下一个
      pval = bufs[start_idx].val;
      o_addr.index = start_idx;
      o_addr.flag = 2;
      o_addr.win_addr.index = pval->first_i();
      o_addr.win_addr.flag = 2;
      break;
    case 2: // 中间或末尾相等
      dst_win = pos_to_idx(fpos);
      pval = bufs[dst_win].val;
      o_addr.index = dst_win;
      o_addr.flag = pval->find(o_addr.win_addr, key);
      if (o_addr.flag == 0)
      {
        o_addr.flag = 2;
      }
      break;
    case 3: // 下一个中间
      fpos--;
      dst_win = pos_to_idx(fpos);
      pval = bufs[dst_win].val;
      o_addr.index = dst_win;
      o_addr.flag = 2;
      o_addr.win_addr.index = pval->last_i();
      o_addr.win_addr.flag = 3;
      break;
    case 4: // 末尾
      dst_win = ((start_idx + used - 1) & mask);
      pval = bufs[dst_win].val;
      o_addr.index = dst_win;
      o_addr.flag = 3;
      o_addr.win_addr.index = pval->last_i();
      o_addr.win_addr.flag = 3;
      break;
    default: // case -1: 空表重定心（与首扩/空表插入路径的 start_idx=4 对齐）
      start_idx = 4;
      o_addr.index = start_idx;
      o_addr.flag = 0;
      o_addr.win_addr.index = (N >> 1);
      o_addr.win_addr.flag = 0;
      break;
    }

    return (o_addr.flag == 1);
  }

  template <int N, class K, class V, class CMP>
  int32 ring_range_buf<N, K, V, CMP>::insert_find(ring_range_addr &find_addr, const V &val, K key)
  {
    int32 dst_win;
    int32 ret;
    m_val *pval;

    if (find_addr.flag >= 2)
    {
      ring_window_data<K, V> td;

      dst_win = find_addr.index;
      pval = bufs[dst_win].val;
      ret = pval->insert_find(td, find_addr.win_addr, val, key);

      if (ret == 0)
      {
        bufs[dst_win].update(key);
        v_num++;
        return 0;
      }
      else if (ret == 1)
      {
        update_it(bufs[dst_win]);
      }
      else
      {
        td.key = key;
        td.val = val;
      }

      m_val *pw_new = NULL;
      dst_win = next_i(dst_win);
      if (dst_win != -1)
      {
        pw_new = bufs[dst_win].val;
        int32 dst_idx = pw_new->push_head(td.val, td.key);
        if (dst_idx >= 0)
        {
          bufs[dst_win].first_key = td.key;
          v_num++;
          return 0;
        }
        dst_win = prev(dst_win);
      }
      // 末尾窗口无下一窗口可溢出：回退到自身（否则 idx_to_pos(-1) 为 UB）
      if (dst_win == -1)
      {
        dst_win = find_addr.index;
      }

      if (used < mask + 1)
      {
        int32 trc = alloc_val(pw_new);
        if (trc < 0)
          return trc;
        pw_new->push_tail(td.val, td.key);

        if (idx_to_pos(dst_win) < (used >> 1))
        {
          move_forward(next(dst_win), start_idx);
          start_idx = prev(start_idx);
        }
        else
        {
          dst_win = next(dst_win);
          move_back(dst_win, ((start_idx + used) & mask));
        }

        bufs[dst_win].init(pw_new, td.key);
        v_num++;
        used++;
      }
      else
      {
        // 新范围落位 expand 返回的空洞（不可用 alloc 的返回值）
        int32 hole = expand(dst_win);
        if (hole < 0)
          return hole;
        int32 trc = alloc_val(pw_new);
        if (trc < 0)
          return trc;

        pw_new->push_tail(td.val, td.key);
        bufs[hole].init(pw_new, td.key);
        v_num++;
        used++;
      }
    }
    else if (find_addr.flag == 1)
    {
      // 已存在：仅覆写值（注意 set_val 要的是窗口内位置 win_addr.index）
      dst_win = find_addr.index;
      pval = bufs[dst_win].val;
      pval->set_val(val, find_addr.win_addr.index);
      return 1;
    }
    else
    {
      int32 trc;
      if (unlikely(mask == 0))
      {
        trc = expand(find_addr.index);
        if (trc < 0)
          return trc;
      }
      trc = alloc_val(pval);
      if (trc < 0)
        return trc;

      pval->push_tail(val, key);
      start_idx = 4;
      bufs[start_idx].init(pval, key);
      used = 1;
      v_num = 1;
    }
    return 0;
  }

  template <int N, class K, class V, class CMP>
  bool ring_range_buf<N, K, V, CMP>::erase(V &o_move, K key)
  {
    int32 fpos = 0;
    int32 fret = find_pos(fpos, key);
    if (fret != 0 && fret != 2)
    {
      return false;
    }

    int32 dst_idx = pos_to_idx(fpos);
    m_val *pw = bufs[dst_idx].val;
    if (!pw->erase(o_move, key))
    {
      return false;
    }

    if (pw->size() > 0)
    {
      update_it(bufs[dst_idx]);
      v_num--;
      return true;
    }
    bufs[dst_idx].val = NULL;
    free_val(pw);

    if (fpos < (used >> 1))
    {
      move_back(start_idx, dst_idx);
      start_idx = next(start_idx);
    }
    else if (fpos < used)
    {
      move_forward(((start_idx + used) & mask), next(dst_idx));
    }
    used--;
    v_num--;
    return true;
  }

  template <int N, class K, class V, class CMP>
  bool ring_range_buf<N, K, V, CMP>::pop(V &o_move)
  {
    int32 tfi_lv = start_i();
    if (unlikely(tfi_lv == -1))
    {
      return false;
    }
    ring_window<N, K, V, CMP> *tf_win = get_window(tfi_lv);
    ring_window_data<K, V> td;
    if (unlikely(!tf_win->pop(td)))
    {
      return false;
    }

    o_move = td.val;
    if (tf_win->size() > 0)
    {
      update_it(bufs[tfi_lv]);
      v_num--;
      return true;
    }

    bufs[tfi_lv].val = NULL;
    free_val(tf_win);
    // 收范围格后必须推进 start_idx：不推进则下次 start_i() 指向 val=NULL 的格子
    start_idx = next(start_idx);
    used--;
    v_num--;
    return true;
  }

  template <int N, class K, class V, class CMP>
  void ring_range_buf<N, K, V, CMP>::init()
  {
    used = 0;
    start_idx = 0;
    mask = 0;
    v_num = 0;
    bufs = NULL;
    free_num = 0;
    for (int32 i = 0; i < RING_RANGE_VAL_BUFNUM; i++)
    {
      free_vals[i] = NULL;
    }
  }

  template <int N, class K, class V, class CMP>
  void ring_range_buf<N, K, V, CMP>::close()
  {
    if (mask > 0 && NULL != bufs)
    {
      int32 tidx = start_idx;
      for (int32 i = 0; i < used; i++)
      {
        m_val *pw = bufs[tidx].val;
        if (NULL != pw)
        {
          delete pw;
          bufs[tidx].val = NULL;
        }
        tidx = next(tidx);
      }

      delete[] bufs;
    }

    if (free_num > 0)
    {
      int32 tpos = free_first;
      for (int32 i = 0; i < free_num; i++)
      {
        m_val *pw = free_vals[tpos];
        if (NULL != pw)
        {
          delete pw;
          free_vals[tpos] = NULL;
        }
        tpos++;
      }
    }

    init();
  }

} // namespace lb_common
