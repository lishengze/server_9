// ring_window / ring_range_buf 验证件
// 覆盖：
//   A ring_window 全接口单窗口功能：空态/升降乱序插入/覆盖/满窗四分支
//     （头前插、中前半移、中后半移、尾后插）×（未满/满驱逐）/环绕跨 0/
//     erase 全分支（头/中前/中后/尾/不存在三种）/pop 到空/push 满拒收/
//     reset 复用/next_i-prev_i 边界/model 随机对照 std::map
//   B ring_range_buf 全接口：空态/首扩路径/单窗口增删/多范围隙间定位/
//     溢出链三种形态（下窗口收/下窗口满新建/无下窗口新建——含 flag==3
//     满窗尾插序校验）/范围 16->32->64 扩容/删空窗口三位置/free 回收
//     复用/覆盖 key v_num 不增/pop 跨窗口/全删再插/close 复用/
//     model 随机对照（全序+范围互斥+num 一致）
//   C 延时：ring_window 各负载 find/insert/erase、ring_range_buf 各规模
//     find/insert/erase、std::map 同规模对照（批量均值+最慢批均值）
// 编译（仓库外干净目录，避免 build 缓存编旧树）：
//   g++ -std=c++17 -O2 -g -Wall -Wextra -Wshadow -I<repo>/include
//       rwin_check.cpp -o rwin_check -pthread
//   消毒剂小规模：g++ -std=c++17 -O1 -g -fsanitize=address,undefined
//       -I<repo>/include rwin_check.cpp -o rwin_check_asan && SCALE=0.05 ./rwin_check_asan
// 环境变量 SCALE（默认 1.0）等比缩放随机操作数与延时批量。
#include "ring_window.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <vector>

using namespace lb_common;

static std::atomic<int32> g_fail{0};
#define CHECK(cond, msg)                                                       \
  do                                                                           \
  {                                                                            \
    if (!(cond))                                                               \
    {                                                                          \
      printf("FAIL %s:%d %s\n", __FILE__, __LINE__, msg);                      \
      g_fail.fetch_add(1, std::memory_order_relaxed);                          \
    }                                                                          \
  } while (0)

static double g_scale = 1.0;
static int32 scaled(int32 n)
{
  int32 r = (int32)(n * g_scale);
  return r < 20 ? 20 : r;
}

/** 从大到小比较器：cmp(a,b)>0 表示 a 更优（更大）排前面 */
struct cmp_desc_i64
{
  int64 operator()(int64 a, int64 b) const { return a > b ? 1 : (a < b ? -1 : 0); }
};

template <int N>
using win_t = ring_window<N, int64, int32, cmp_desc_i64>;
template <int N>
using rng_t = ring_range_buf<N, int64, int32, cmp_desc_i64>;
using model_t = std::map<int64, int32, std::greater<int64>>;

using win_data = ring_window_data<int64, int32>;
using win_addr = ring_window_addr;
using rng_addr = ring_range_addr;

// ---------------------------------------------------------------------------
// ring_window 校验帮手
// ---------------------------------------------------------------------------

/** 正反两向遍历窗口，逐键逐值对照模型（从大到小） */
template <int N>
static void win_check_order(win_t<N> &w, model_t &m, const char *ctx)
{
  CHECK(w.size() == (int32)m.size(), ctx);
  CHECK(w.have_space() == (m.size() < (size_t)N), ctx);
  if (m.empty())
  {
    CHECK(w.first_i() == -1, ctx);
    CHECK(w.last_i() == -1, ctx);
    return;
  }

  int32 cnt = 0;
  auto it = m.begin();
  int32 idx = w.first_i();
  CHECK(idx != -1, ctx);
  while (idx != -1 && it != m.end() && cnt <= N)
  {
    CHECK(w.get(idx).key == it->first, ctx);
    CHECK(w.get_val(idx) == it->second, ctx);
    idx = w.next_i(idx);
    ++it;
    ++cnt;
  }
  CHECK(idx == -1 && it == m.end(), ctx);
  CHECK(cnt == (int32)m.size(), ctx);

  cnt = 0;
  auto rit = m.rbegin();
  idx = w.last_i();
  while (idx != -1 && rit != m.rend() && cnt <= N)
  {
    CHECK(w.get(idx).key == rit->first, ctx);
    idx = w.prev_i(idx);
    ++rit;
    ++cnt;
  }
  CHECK(idx == -1 && rit == m.rend(), ctx);
}

/** find+insert_find 成对插入；返回窗口层返回码，驱逐元素经 o_evict 交回 */
template <int N>
static int32 win_insert(win_t<N> &w, int64 key, int32 val, win_data *o_evict)
{
  win_addr a;
  w.find(a, key);
  win_data mv{};
  int32 ret = w.insert_find(mv, a, val, key);
  if (o_evict)
    *o_evict = mv;
  return ret;
}

// ---------------------------------------------------------------------------
// A ring_window 单窗口功能
// ---------------------------------------------------------------------------

static void a1_empty()
{
  const int N = 8;
  win_t<N> w;
  model_t m;
  CHECK(w.size() == 0, "a1 size");
  CHECK(w.have_space(), "a1 space");
  CHECK(w.first_i() == -1, "a1 first");
  CHECK(w.last_i() == -1, "a1 last");
  CHECK(w.next_i(0) == -1, "a1 next");
  CHECK(w.prev_i(0) == -1, "a1 prev");

  win_addr a;
  CHECK(!w.find(a, 100), "a1 find empty");
  CHECK(a.flag == 0, "a1 find flag");

  win_data d{};
  CHECK(!w.pop(d), "a1 pop empty");
  int32 v = 0;
  CHECK(!w.erase(v, 100), "a1 erase empty");
  win_check_order<N>(w, m, "a1 order");
}

static void a2_order_insert()
{
  const int N = 16;
  // 升序插入（每个都落尾部）
  {
    win_t<N> w;
    model_t m;
    for (int i = 1; i <= N; i++)
    {
      CHECK(win_insert<N>(w, i * 10, i, nullptr) == 0, "a2 asc ret");
      m[i * 10] = i;
      if (i % 5 == 0)
        win_check_order<N>(w, m, "a2 asc order");
    }
    win_check_order<N>(w, m, "a2 asc final");
    CHECK(!w.have_space(), "a2 asc full");
  }
  // 降序插入（每个都落头前）
  {
    win_t<N> w;
    model_t m;
    for (int i = N; i >= 1; i--)
    {
      CHECK(win_insert<N>(w, i * 10, i, nullptr) == 0, "a2 desc ret");
      m[i * 10] = i;
      if (i % 5 == 0)
        win_check_order<N>(w, m, "a2 desc order");
    }
    win_check_order<N>(w, m, "a2 desc final");
  }
  // 乱序插入（洗牌后逐个）
  {
    win_t<N> w;
    model_t m;
    std::vector<int64> ks;
    for (int i = 1; i <= N; i++)
      ks.push_back(i * 10);
    std::shuffle(ks.begin(), ks.end(), std::mt19937(7));
    for (int64 k : ks)
    {
      win_insert<N>(w, k, (int32)(k / 10), nullptr);
      m[k] = (int32)(k / 10);
    }
    win_check_order<N>(w, m, "a2 shuffle final");
  }
}

static void a3_overwrite()
{
  const int N = 8;
  win_t<N> w;
  model_t m;
  for (int i = 0; i < 5; i++)
    win_insert<N>(w, i * 10 + 100, i, nullptr), m[i * 10 + 100] = i;
  CHECK(w.size() == 5, "a3 pre size");

  // 覆盖头/中/尾已有 key：返回 0、size 不变、值更新
  win_insert<N>(w, 140, 999, nullptr);
  m[140] = 999;
  win_insert<N>(w, 120, 888, nullptr);
  m[120] = 888;
  win_insert<N>(w, 100, 777, nullptr);
  m[100] = 777;
  CHECK(w.size() == 5, "a3 size same");
  win_check_order<N>(w, m, "a3 order");

  // find 命中语义
  win_addr a;
  CHECK(w.find(a, 120), "a3 find hit");
  CHECK(a.flag == 1, "a3 find flag1");
  CHECK(w.get_val(a.index) == 888, "a3 find val");
}

static void a4_full_insert_branches()
{
  const int N = 8;
  // 分支一：满窗头前插（flag==2 且目标位==头）驱逐旧尾
  {
    win_t<N> w;
    model_t m;
    for (int i = 0; i < N; i++)
      win_insert<N>(w, 800 - i * 10, i, nullptr), m[800 - i * 10] = i;
    win_data ev{};
    int32 ret = win_insert<N>(w, 900, 99, &ev);
    CHECK(ret == 1, "a4 head evict ret");
    CHECK(ev.key == 730, "a4 head evict key"); // 最小者 730 被驱逐
    m[900] = 99;
    m.erase(730);
    win_check_order<N>(w, m, "a4 head order");
  }
  // 分支二：满窗中插前半（移动方向 move_forward）
  {
    win_t<N> w;
    model_t m;
    for (int i = 0; i < N; i++)
      win_insert<N>(w, 800 - i * 10, i, nullptr), m[800 - i * 10] = i;
    // 插 755：位于 760 之前，pos=4 < used/2=4? pos 为 4 不小于 4 -> 后半。
    // 改插 785：位于 790 之前 pos=1 < 4 -> 前半
    win_data ev{};
    int32 ret = win_insert<N>(w, 785, 55, &ev);
    CHECK(ret == 1, "a4 midf ret");
    CHECK(ev.key == 730, "a4 midf evict");
    m[785] = 55;
    m.erase(730);
    win_check_order<N>(w, m, "a4 midf order");
  }
  // 分支三：满窗中插后半（move_back，2026-11-10 修复路径）
  {
    win_t<N> w;
    model_t m;
    for (int i = 0; i < N; i++)
      win_insert<N>(w, 800 - i * 10, i, nullptr), m[800 - i * 10] = i;
    win_data ev{};
    int32 ret = win_insert<N>(w, 745, 66, &ev); // pos=6 >= 4 后半
    CHECK(ret == 1, "a4 midb ret");
    CHECK(ev.key == 730, "a4 midb evict");
    m[745] = 66;
    m.erase(730);
    win_check_order<N>(w, m, "a4 midb order");
  }
  // 分支四：满窗尾后插（flag==3，新 key 比全部都小）
  // 语义：保留最优 N 个 = 新 key 自己被驱逐，窗口不变
  {
    win_t<N> w;
    model_t m;
    for (int i = 0; i < N; i++)
      win_insert<N>(w, 800 - i * 10, i, nullptr), m[800 - i * 10] = i;
    win_data ev{};
    int32 ret = win_insert<N>(w, 5, 77, &ev);
    CHECK(ret == 1, "a4 tail ret");
    CHECK(ev.key == 5, "a4 tail evict self"); // 被驱逐的应是新 key 自己
    win_check_order<N>(w, m, "a4 tail order"); // 窗口应保持原样
  }
  // 分支四对照：新 key 介于旧尾与更小值之间同理
  {
    win_t<N> w;
    model_t m;
    for (int i = 0; i < N; i++)
      win_insert<N>(w, 800 - i * 10, i, nullptr), m[800 - i * 10] = i;
    win_data ev{};
    win_insert<N>(w, 725, 88, &ev);
    CHECK(ev.key == 725, "a4 tail2 evict self");
    win_check_order<N>(w, m, "a4 tail2 order");
  }
  // 未满时同四个位置直接插入（预填 4 + 插 4 = N，不触发满窗）
  {
    win_t<N> w;
    model_t m;
    int64 ks[] = {500, 400, 300, 200};
    for (int64 k : ks)
      win_insert<N>(w, k, (int32)k, nullptr), m[k] = (int32)k;
    // 头前/中/隙/尾后
    win_insert<N>(w, 600, 600, nullptr);
    m[600] = 600;
    win_insert<N>(w, 350, 350, nullptr);
    m[350] = 350;
    win_insert<N>(w, 250, 250, nullptr);
    m[250] = 250;
    win_insert<N>(w, 50, 50, nullptr);
    m[50] = 50;
    win_check_order<N>(w, m, "a4 notfull order");
  }
}

static void a5_wrap_zero()
{
  const int N = 8;
  win_t<N> w;
  model_t m;
  // push_tail 填满（降序 key 合法使用）：槽序 4,5,6,7,0,1,2,3 —— 写入跨 0
  for (int i = 0; i < N; i++)
  {
    int64 k = (N - 1 - i) * 10; // 70,60,...,0 降序
    int32 idx = w.push_tail(i, k); // 注意参数序：val 在前、key 在后
    CHECK(idx >= 0, "a5 push_tail");
    m[k] = i;
  }
  CHECK(!w.have_space(), "a5 full");
  // pop 6 个：start_idx 从 4 走到 2，读路径跨 0
  win_data d{};
  for (int i = 0; i < 6; i++)
  {
    CHECK(w.pop(d), "a5 pop");
    m.erase(d.key);
  }
  win_check_order<N>(w, m, "a5 after pop");
  // 在跨 0 状态下做头/中/尾插入（含满窗驱逐）
  win_insert<N>(w, 1000, -1, nullptr);
  m[1000] = -1;
  win_insert<N>(w, 15, 15, nullptr);
  m[15] = 15;
  win_insert<N>(w, 25, 25, nullptr);
  m[25] = 25;
  win_check_order<N>(w, m, "a5 insert across 0");
  // 再填满并继续 pop 跨 0 多圈
  for (int i = 0; i < 10; i++)
  {
    win_insert<N>(w, 2000 + i * 10, i, nullptr);
    m[2000 + i * 10] = i;
    if (m.size() > (size_t)N)
    {
      // 满窗驱逐最小
      m.erase(std::prev(m.end()));
    }
    CHECK(w.pop(d), "a5 pop loop");
    m.erase(d.key);
  }
  win_check_order<N>(w, m, "a5 final");
}

static void a6_erase_branches()
{
  const int N = 16;
  win_t<N> w;
  model_t m;
  for (int i = 0; i < 10; i++)
    win_insert<N>(w, 1000 - i * 10, i, nullptr), m[1000 - i * 10] = i;

  int32 v = -1;
  // 删头（case0）
  CHECK(w.erase(v, 1000), "a6 head");
  CHECK(v == 0, "a6 head val");
  m.erase(1000);
  win_check_order<N>(w, m, "a6 after head");

  // 删中间前半（fpos < used/2，move_back 路径）
  CHECK(w.erase(v, 920), "a6 midf");
  CHECK(v == 8, "a6 midf val");
  m.erase(920);
  win_check_order<N>(w, m, "a6 after midf");

  // 删中间后半（move_forward 路径）
  CHECK(w.erase(v, 950), "a6 midb");
  CHECK(v == 5, "a6 midb val");
  m.erase(950);
  win_check_order<N>(w, m, "a6 after midb");

  // 删尾（case2 末位，走后半）
  CHECK(w.erase(v, 910), "a6 tail");
  CHECK(v == 9, "a6 tail val");
  m.erase(910);
  win_check_order<N>(w, m, "a6 after tail");

  // 不存在的 key：优于头（case1）/中间隙（case3）/比全部小（case4）
  CHECK(!w.erase(v, 9999), "a6 miss head");
  CHECK(!w.erase(v, 935), "a6 miss mid");
  CHECK(!w.erase(v, 1), "a6 miss below");
  win_check_order<N>(w, m, "a6 after miss");

  // 空后删
  while (!m.empty())
  {
    w.erase(v, m.begin()->first);
    m.erase(m.begin());
  }
  CHECK(!w.erase(v, 940), "a6 erase empty");
  win_check_order<N>(w, m, "a6 empty final");
}

static void a7_pop_to_empty()
{
  const int N = 4;
  win_t<N> w;
  model_t m;
  for (int i = 0; i < N; i++)
    win_insert<N>(w, 100 - i, i, nullptr), m[100 - i] = i;
  win_data d{};
  for (int i = 0; i < N; i++)
  {
    CHECK(w.pop(d), "a7 pop");
    CHECK(d.key == m.begin()->first, "a7 pop best first");
    m.erase(m.begin());
  }
  CHECK(!w.pop(d), "a7 pop empty");
  CHECK(w.size() == 0, "a7 size");
}

static void a8_push_full_reject()
{
  const int N = 4;
  win_t<N> w;
  // push_tail 合法用法：降序 key（注意参数序：val 在前、key 在后）
  for (int i = 0; i < N; i++)
    w.push_tail(i, (N - 1 - i) * 10);
  CHECK(w.push_head(999, 9) == -1, "a8 head full");
  CHECK(w.push_tail(999, 9) == -1, "a8 tail full");
  CHECK(w.size() == N, "a8 size keep");
  model_t m;
  for (int i = 0; i < N; i++)
    m[(N - 1 - i) * 10] = i;
  win_check_order<N>(w, m, "a8 order keep");
}

static void a9_reset_reuse()
{
  const int N = 8;
  win_t<N> w;
  for (int i = 0; i < N; i++)
    win_insert<N>(w, i * 3 + 1, i, nullptr);
  w.reset();
  model_t m;
  win_check_order<N>(w, m, "a9 reset empty");
  // 复用
  for (int i = 0; i < N; i++)
    win_insert<N>(w, 500 - i * 7, i, nullptr), m[500 - i * 7] = i;
  win_check_order<N>(w, m, "a9 reuse order");
}

static void a10_iter_edges()
{
  const int N = 8;
  win_t<N> w;
  model_t m;
  win_insert<N>(w, 42, 1, nullptr);
  m[42] = 1;
  int32 only = w.first_i();
  CHECK(only == w.last_i(), "a10 single same");
  CHECK(w.next_i(only) == -1, "a10 single next");
  CHECK(w.prev_i(only) == -1, "a10 single prev");
  win_insert<N>(w, 43, 2, nullptr);
  m[43] = 2;
  CHECK(w.prev_i(w.first_i()) == -1, "a10 head prev");
  CHECK(w.next_i(w.last_i()) == -1, "a10 tail next");
  CHECK(w.prev_i(w.last_i()) == w.first_i(), "a10 two link");
}

/** 满窗驱逐时窗口应保留最优 N 个：模型侧驱逐最小 */
template <int N>
static void a11_model_random(int32 ops, uint64 seed)
{
  win_t<N> w;
  model_t m;
  std::mt19937_64 rnd(seed);
  std::uniform_int_distribution<int> opd(0, 99);
  std::uniform_int_distribution<int64> kd(0, 4000);
  win_data d{};

  for (int32 i = 0; i < ops; i++)
  {
    int oc = opd(rnd);
    int64 k = kd(rnd) * 10 + (oc % 3 == 0 ? 5 : 0); // 制造碰撞与隙间
    if (oc < 60)
    {
      int32 val = (int32)k;
      win_data ev{};
      int32 ret = win_insert<N>(w, k, val, &ev);
      m[k] = val;
      if (m.size() > (size_t)N)
      {
        // 满窗：被驱逐者必须是模型当前最小
        CHECK(ret == 1, "a11 evict ret");
        int64 evict_model = std::prev(m.end())->first;
        CHECK(ev.key == evict_model, "a11 evict is min");
        m.erase(evict_model);
      }
      else
      {
        CHECK(ret == 0, "a11 insert ret");
      }
    }
    else if (oc < 85)
    {
      int32 v = -1;
      bool hit = w.erase(v, k);
      auto it = m.find(k);
      CHECK(hit == (it != m.end()), "a11 erase hit");
      if (hit)
      {
        CHECK(v == it->second, "a11 erase val");
        m.erase(it);
      }
    }
    else if (oc < 92)
    {
      bool hit = w.pop(d);
      CHECK(hit == !m.empty(), "a11 pop hit");
      if (hit)
      {
        CHECK(d.key == m.begin()->first && d.val == m.begin()->second, "a11 pop best");
        m.erase(m.begin());
      }
    }
    else
    {
      win_addr a;
      bool hit = w.find(a, k);
      auto it = m.find(k);
      CHECK(hit == (it != m.end()), "a11 find hit");
      if (hit)
      {
        CHECK(a.flag == 1, "a11 find flag");
        CHECK(w.get_val(a.index) == it->second, "a11 find val");
      }
    }
    if (i % 4000 == 0)
      win_check_order<N>(w, m, "a11 periodic");
  }
  win_check_order<N>(w, m, "a11 final");
}

// ---------------------------------------------------------------------------
// ring_range_buf 校验帮手
// ---------------------------------------------------------------------------

/** 全序+范围互斥校验：外层 start_i/next_i，内层 first_i/next_i，正反两向 */
template <int N>
static void rng_check_order(rng_t<N> &r, model_t &m, const char *ctx)
{
  CHECK(r.num() == (int32)m.size(), ctx);
  CHECK(r.size() >= 1 || m.empty(), ctx);
  if (m.empty())
  {
    CHECK(r.start_i() == -1, ctx);
    CHECK(r.last_i() == -1, ctx);
    return;
  }

  int32 total = 0;
  auto it = m.begin();
  int32 ridx = r.start_i();
  int64 prev_win_last = 0;
  bool has_prev = false;
  while (ridx != -1 && it != m.end() && total <= (int32)m.size())
  {
    win_t<N> *w = r.get_window(ridx);
    CHECK(w != nullptr, ctx);
    int32 widx = w->first_i();
    int64 win_first = 0, win_last = 0;
    bool first_set = false;
    while (widx != -1 && it != m.end())
    {
      CHECK(w->get(widx).key == it->first, ctx);
      CHECK(w->get_val(widx) == it->second, ctx);
      if (!first_set)
      {
        win_first = w->get(widx).key;
        first_set = true;
      }
      win_last = w->get(widx).key;
      ++it;
      ++total;
      widx = w->next_i(widx);
    }
    CHECK(widx == -1, ctx);
    // 范围互斥：前一窗口最小 > 本窗口最大 >= 本窗口最小
    if (has_prev)
      CHECK(cmp_desc_i64()(prev_win_last, win_first) > 0, ctx);
    prev_win_last = win_last;
    has_prev = true;
    ridx = r.next_i(ridx);
  }
  CHECK(ridx == -1, ctx);
  CHECK(it == m.end(), ctx);
  CHECK(total == (int32)m.size(), ctx);

  // 反向：外层 last_i/prev_i + 内层 last_i/prev_i
  total = 0;
  auto rit = m.rbegin();
  ridx = r.last_i();
  while (ridx != -1 && rit != m.rend() && total <= (int32)m.size())
  {
    win_t<N> *w = r.get_window(ridx);
    int32 widx = w->last_i();
    while (widx != -1 && rit != m.rend())
    {
      CHECK(w->get(widx).key == rit->first, ctx);
      ++rit;
      ++total;
      widx = w->prev_i(widx);
    }
    CHECK(widx == -1, ctx);
    ridx = r.prev_i(ridx);
  }
  CHECK(ridx == -1 && rit == m.rend(), ctx);
}

/** find+insert_find 成对插入 */
template <int N>
static int32 rng_insert(rng_t<N> &r, int64 key, int32 val)
{
  rng_addr a;
  r.find(a, key);
  return r.insert_find(a, val, key);
}

// ---------------------------------------------------------------------------
// B ring_range_buf 功能
// ---------------------------------------------------------------------------

static void b1_empty_and_first()
{
  const int N = 8;
  rng_t<N> r;
  model_t m;
  CHECK(r.num() == 0, "b1 num");
  CHECK(r.size() == 0, "b1 size");
  CHECK(r.start_i() == -1, "b1 start");
  CHECK(r.last_i() == -1, "b1 last");
  int32 v = 0;
  CHECK(!r.first_val(v), "b1 first_val");
  CHECK(!r.pop(v), "b1 pop");
  CHECK(!r.erase(v, 100), "b1 erase");

  rng_addr a;
  CHECK(!r.find(a, 100), "b1 find");
  CHECK(a.flag == 0, "b1 find flag0");

  // 首个插入走首扩路径（mask==0 -> expand -> alloc 窗口）
  CHECK(rng_insert<N>(r, 500, 55) == 0, "b1 first insert");
  m[500] = 55;
  CHECK(r.size() == 1, "b1 size 1");
  CHECK(r.num() == 1, "b1 num 1");
  CHECK(r.first_val(v) && v == 55, "b1 first_val hit");
  rng_check_order<N>(r, m, "b1 order");
}

static void b2_single_window()
{
  const int N = 16;
  rng_t<N> r;
  model_t m;
  for (int i = 0; i < 10; i++)
  {
    CHECK(rng_insert<N>(r, 1000 - i * 10, i) == 0, "b2 ins");
    m[1000 - i * 10] = i;
  }
  CHECK(r.size() == 1, "b2 one window");
  CHECK(r.num() == 10, "b2 num");
  int32 v = -1;
  for (int i = 0; i < 5; i++)
  {
    // 插入关系 key=1000-j*10 -> val=j，删 990-i*10 时 val=(1000-(990-i*10))/10
    CHECK(r.erase(v, 990 - i * 10), "b2 erase");
    CHECK(v == (1000 - (990 - i * 10)) / 10, "b2 erase val");
    m.erase(990 - i * 10);
  }
  CHECK(r.size() == 1, "b2 still one");
  CHECK(r.num() == 5, "b2 num 5");
  rng_check_order<N>(r, m, "b2 order");
}

static void b3_multi_range_find()
{
  const int N = 4;
  rng_t<N> r;
  model_t m;
  // 步长 100 的 32 个 key -> 若干范围
  for (int i = 31; i >= 0; i--)
  {
    rng_insert<N>(r, i * 100, i);
    m[i * 100] = i;
  }
  CHECK(r.size() >= 2, "b3 multi");
  CHECK(r.num() == 32, "b3 num");
  rng_check_order<N>(r, m, "b3 order");
  // find 命中每个 key
  for (int i = 0; i < 32; i += 3)
  {
    rng_addr a;
    CHECK(r.find(a, i * 100), "b3 find hit");
    CHECK(a.flag == 1, "b3 find flag");
    CHECK(r.get_val(a) == i, "b3 find val");
  }
  // find 隙间 key：未命中，可插入
  for (int i = 0; i < 10; i++)
  {
    rng_addr a;
    int64 k = i * 100 + 50;
    CHECK(!r.find(a, k), "b3 find gap");
    CHECK(rng_insert<N>(r, k, -1) == 0, "b3 gap ins");
    m[k] = -1;
  }
  rng_check_order<N>(r, m, "b3 order after gap");
}

// b4 用的临时 addr 帮手（避免在 CHECK 里声明）
static rng_addr &a_dummy_ref()
{
  static rng_addr a;
  return a;
}

static void b4_overflow_chain()
{
  // 场景 1：满窗尾后插（flag==3）且下一窗口未满 —— 新 key 自己应溢出到
  // 下一窗口头部，序保持（旧实现驱逐旧尾留新 key 导致序颠倒）
  {
    const int N = 4;
    rng_t<N> r;
    model_t m;
    // A 窗口填满 {1000,900,800,700}
    for (int i = 0; i < 4; i++)
      rng_insert<N>(r, 1000 - i * 100, i), m[1000 - i * 100] = i;
    CHECK(r.size() == 1, "b4s1 one win");
    // 触发开新窗口：600,500 落在 A 尾之后
    rng_insert<N>(r, 600, 10);
    m[600] = 10;
    rng_insert<N>(r, 500, 11);
    m[500] = 11;
    CHECK(r.size() == 2, "b4s1 two win");
    rng_check_order<N>(r, m, "b4s1 setup");
    // 插 650：落在 A(700) 与 B(600) 之间，A 满窗尾后插
    CHECK(rng_insert<N>(r, 650, 20) == 0, "b4s1 ins 650");
    m[650] = 20;
    rng_check_order<N>(r, m, "b4s1 order"); // 关键校验：序不颠倒
    rng_addr a;
    CHECK(r.find(a, 700) && a.flag == 1, "b4s1 find 700");
    CHECK(r.find(a, 650) && a.flag == 1, "b4s1 find 650");
    CHECK(r.find(a, 600) && a.flag == 1, "b4s1 find 600");
  }
  // 场景 2：A、B 都满，中插隙间 key —— 驱逐 A 旧尾 -> B 满 -> 新建中间窗口
  {
    const int N = 4;
    rng_t<N> r;
    model_t m;
    for (int i = 0; i < 4; i++)
      rng_insert<N>(r, 1000 - i * 100, i), m[1000 - i * 100] = i;
    for (int i = 4; i < 8; i++)
      rng_insert<N>(r, 1000 - i * 100, i), m[1000 - i * 100] = i;
    CHECK(r.size() == 2, "b4s2 two win");
    CHECK(r.num() == 8, "b4s2 num");
    // 插 750：A 域内中插（1000..700 满窗），驱逐 A 旧尾 700，
    // B={600,500,400,300} 满 push_head 失败 -> 新建 {700} 于 A、B 之间
    CHECK(rng_insert<N>(r, 750, 21) == 0, "b4s2 ins 750");
    m[750] = 21;
    rng_check_order<N>(r, m, "b4s2 order");
    CHECK(r.find(a_dummy_ref(), 700), "b4s2 find evicted");
  }
  // 场景 3：唯一满窗口，尾后插更小 key —— 新 key 进新窗口
  {
    const int N = 4;
    rng_t<N> r;
    model_t m;
    for (int i = 0; i < 4; i++)
      rng_insert<N>(r, 400 - i * 100, i), m[400 - i * 100] = i;
    CHECK(rng_insert<N>(r, 50, 9) == 0, "b4s3 ins");
    m[50] = 9;
    CHECK(r.size() == 2, "b4s3 two win");
    rng_check_order<N>(r, m, "b4s3 order");
  }
  // 场景 4：头范围满，优于头的前插驱逐 -> 溢出链
  {
    const int N = 4;
    rng_t<N> r;
    model_t m;
    for (int i = 0; i < 8; i++)
      rng_insert<N>(r, 800 - i * 100, i), m[800 - i * 100] = i;
    CHECK(rng_insert<N>(r, 1000, 30) == 0, "b4s4 ins head");
    m[1000] = 30;
    rng_check_order<N>(r, m, "b4s4 order");
  }
}

static void b5_expand_ranges()
{
  // N=2 每窗 2 个，70 个 key -> 范围数 16 -> 32 -> 64 两级扩容
  const int N = 2;
  rng_t<N> r;
  model_t m;
  int32 crossed16 = 0, crossed32 = 0;
  for (int i = 69; i >= 0; i--)
  {
    int64 k = i * 10 + 5;
    CHECK(rng_insert<N>(r, k, i) == 0, "b5 ins");
    m[k] = i;
    if (r.size() >= 16 && crossed16 == 0)
      crossed16 = r.size();
    if (r.size() >= 32 && crossed32 == 0)
      crossed32 = r.size();
    if (i % 7 == 0)
      rng_check_order<N>(r, m, "b5 periodic");
  }
  CHECK(crossed16 >= 16, "b5 cross16");
  CHECK(crossed32 >= 32, "b5 cross32");
  CHECK(r.num() == 70, "b5 num");
  rng_check_order<N>(r, m, "b5 final");
  // 扩容后 find 仍全命中
  for (int i = 0; i < 70; i += 5)
  {
    rng_addr a;
    CHECK(r.find(a, i * 10 + 5), "b5 find");
  }
}

static void b6_erase_empty_window()
{
  const int N = 2;
  rng_t<N> r;
  model_t m;
  // 构造 3+ 个窗口
  for (int i = 9; i >= 0; i--)
  {
    rng_insert<N>(r, i * 10, i);
    m[i * 10] = i;
  }
  int32 nwin = r.size();
  CHECK(nwin >= 3, "b6 multi win");
  int32 v = -1;

  // 删空头窗口（前半移位分支）：删掉最优窗口的全部元素
  int64 head_keys[4];
  int32 head_n = 0;
  {
    int32 idx = r.start_i();
    win_t<N> *w = r.get_window(idx);
    int32 wi = w->first_i();
    while (wi != -1 && head_n < 4)
    {
      head_keys[head_n++] = w->get(wi).key;
      wi = w->next_i(wi);
    }
  }
  for (int32 i = 0; i < head_n; i++)
  {
    CHECK(r.erase(v, head_keys[i]), "b6 erase head win");
    m.erase(head_keys[i]);
  }
  CHECK(r.size() == nwin - 1, "b6 head win gone");
  rng_check_order<N>(r, m, "b6 after head");

  // 删尾窗口全部元素（后半移位分支）
  nwin = r.size();
  {
    int32 idx = r.last_i();
    win_t<N> *w = r.get_window(idx);
    std::vector<int64> ks;
    int32 wi = w->first_i();
    while (wi != -1)
    {
      ks.push_back(w->get(wi).key);
      wi = w->next_i(wi);
    }
    for (int64 k : ks)
    {
      CHECK(r.erase(v, k), "b6 erase tail win");
      m.erase(k);
    }
  }
  CHECK(r.size() == nwin - 1, "b6 tail win gone");
  rng_check_order<N>(r, m, "b6 after tail");

  // 删中间某窗口全部元素
  if (r.size() >= 3)
  {
    nwin = r.size();
    int32 pos = nwin / 2;
    int32 idx = r.start_i();
    for (int32 i = 0; i < pos; i++)
      idx = r.next_i(idx);
    win_t<N> *w = r.get_window(idx);
    std::vector<int64> ks;
    int32 wi = w->first_i();
    while (wi != -1)
    {
      ks.push_back(w->get(wi).key);
      wi = w->next_i(wi);
    }
    for (int64 k : ks)
    {
      CHECK(r.erase(v, k), "b6 erase mid win");
      m.erase(k);
    }
    CHECK(r.size() == nwin - 1, "b6 mid win gone");
    rng_check_order<N>(r, m, "b6 after mid");
  }

  // 删空释放的窗口进入 free 池：继续插入触发复用，正确性靠全序
  for (int i = 100; i < 112; i++)
  {
    rng_insert<N>(r, i * 7 + 3, i);
    m[i * 7 + 3] = i;
  }
  rng_check_order<N>(r, m, "b6 after reuse");
}

static void b7_pop_across_windows()
{
  const int N = 2;
  rng_t<N> r;
  model_t m;
  for (int i = 19; i >= 0; i--)
  {
    rng_insert<N>(r, i * 10, i);
    m[i * 10] = i;
  }
  CHECK(r.size() >= 5, "b7 multi");
  // 连续 pop：跨窗口，含窗口删空的接续（P0-16 回归）
  int32 v;
  while (!m.empty())
  {
    CHECK(r.pop(v), "b7 pop");
    CHECK(v == m.begin()->second, "b7 pop best");
    m.erase(m.begin());
    if (m.size() % 7 == 0)
      rng_check_order<N>(r, m, "b7 periodic");
  }
  CHECK(!r.pop(v), "b7 pop empty");
  CHECK(r.size() == 0, "b7 empty");
}

static void b8_overwrite_vnum()
{
  const int N = 8;
  rng_t<N> r;
  model_t m;
  for (int i = 0; i < 6; i++)
  {
    rng_insert<N>(r, 300 - i * 10, i);
    m[300 - i * 10] = i;
  }
  CHECK(r.num() == 6, "b8 num 6");
  // 覆盖已存在 key：返回 1、num 不变、值更新
  CHECK(rng_insert<N>(r, 280, 999) == 1, "b8 overwrite ret");
  m[280] = 999;
  CHECK(r.num() == 6, "b8 num keep");
  rng_check_order<N>(r, m, "b8 order");
}

static void b9_erase_all_then_insert()
{
  const int N = 4;
  rng_t<N> r;
  model_t m;
  for (int i = 29; i >= 0; i--)
  {
    rng_insert<N>(r, i * 10, i);
    m[i * 10] = i;
  }
  int32 v;
  while (!m.empty())
  {
    CHECK(r.erase(v, m.begin()->first), "b9 erase");
    m.erase(m.begin());
  }
  CHECK(r.num() == 0 && r.size() == 0, "b9 empty");
  rng_check_order<N>(r, m, "b9 empty order");
  // 全删后再插入（mask>0 的复用路径）
  for (int i = 0; i < 26; i++)
  {
    rng_insert<N>(r, 5000 - i * 13, i);
    m[5000 - i * 13] = i;
  }
  rng_check_order<N>(r, m, "b9 reuse order");
}

template <int N>
static void b10_body(rng_t<N> &r, model_t &m, int32 ops, uint64 seed, const char *ctx)
{
  std::mt19937_64 rnd(seed);
  std::uniform_int_distribution<int> opd(0, 99);
  std::uniform_int_distribution<int64> kd(0, 3000);
  int32 v = 0;

  for (int32 i = 0; i < ops; i++)
  {
    int oc = opd(rnd);
    int64 k = kd(rnd) * 10 + (oc % 4 == 0 ? 5 : 0);
    if (oc < 55)
    {
      int32 ret = rng_insert<N>(r, k, (int32)k);
      auto it = m.find(k);
      CHECK(ret == (it != m.end() ? 1 : 0), ctx);
      m[k] = (int32)k;
    }
    else if (oc < 80)
    {
      bool hit = r.erase(v, k);
      auto it = m.find(k);
      CHECK(hit == (it != m.end()), ctx);
      if (hit)
      {
        CHECK(v == it->second, ctx);
        m.erase(it);
      }
    }
    else if (oc < 88)
    {
      bool hit = r.pop(v);
      CHECK(hit == !m.empty(), ctx);
      if (hit)
      {
        CHECK(v == m.begin()->second, ctx);
        m.erase(m.begin());
      }
    }
    else
    {
      rng_addr a;
      bool hit = r.find(a, k);
      auto it = m.find(k);
      CHECK(hit == (it != m.end()), ctx);
      if (hit)
      {
        CHECK(a.flag == 1, ctx);
        CHECK(r.get_val(a) == it->second, ctx);
      }
    }
    if (i % 500 == 0)
      rng_check_order<N>(r, m, ctx);
  }
  rng_check_order<N>(r, m, ctx);
  // 峰值规模与 num 一致
  CHECK(r.num() == (int32)m.size(), ctx);
}

static void b10_model_random(int32 ops, uint64 seed, int small_n)
{
  if (small_n == 4)
  {
    const int N = 4;
    rng_t<N> r;
    model_t m;
    b10_body<N>(r, m, ops, seed, "b10 N4");
  }
  else
  {
    const int N = 32;
    rng_t<N> r;
    model_t m;
    b10_body<N>(r, m, ops, seed, "b10 N32");
  }
}

static void b11_close_reuse()
{
  const int N = 4;
  rng_t<N> r;
  model_t m;
  for (int i = 19; i >= 0; i--)
    rng_insert<N>(r, i * 10, i);
  r.close();
  m.clear();
  CHECK(r.num() == 0 && r.size() == 0, "b11 closed");
  // close 后再插（mask==0 首扩路径）
  for (int i = 0; i < 15; i++)
  {
    rng_insert<N>(r, 700 - i * 11, i);
    m[700 - i * 11] = i;
  }
  rng_check_order<N>(r, m, "b11 reuse");
  r.close(); // 析构前显式关一次
}

// ---------------------------------------------------------------------------
// C 延时测量
// ---------------------------------------------------------------------------

using Clock = std::chrono::steady_clock;

static int64 g_sink64 = 0;
static int32 g_sink32 = 0;

/** 分批计时：返回 [均值 ns, 最慢批均值 ns] */
template <class F>
static void bench_ns(const char *name, int32 total, int32 batches, F &&f)
{
  if (total < batches)
    batches = total < 1 ? 1 : total;
  int32 per = total / batches;
  // 预热
  for (int32 i = 0; i < per; i++)
    f(i);
  double best_avg = 1e18, worst_avg = 0.0, sum = 0.0;
  int32 nb = 0;
  for (int32 b = 0; b < batches; b++)
  {
    auto t0 = Clock::now();
    for (int32 i = 0; i < per; i++)
      f(b * per + i);
    auto t1 = Clock::now();
    double ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / per;
    sum += ns;
    nb++;
    if (ns < best_avg)
      best_avg = ns;
    if (ns > worst_avg)
      worst_avg = ns;
  }
  printf("[LAT] %-58s avg=%8.1f ns  best_batch=%8.1f  worst_batch=%8.1f  (%d ops)\n",
         name, sum / nb, best_avg, worst_avg, total);
}

static void c1_ring_window_latency()
{
  const int N = 256;
  std::mt19937_64 rnd(42);

  for (int32 load : {16, 64, 255, 256})
  {
    win_t<N> w;
    model_t m;
    std::uniform_int_distribution<int64> kd(0, load * 10);
    while ((int32)m.size() < load)
    {
      int64 k = kd(rnd);
      win_insert<N>(w, k, (int32)k, nullptr);
      m[k] = (int32)k;
      if (m.size() > (size_t)N)
        m.erase(std::prev(m.end()));
    }

    std::vector<int64> hit_keys;
      hit_keys.reserve(m.size());
      for (auto &kv : m)
        hit_keys.push_back(kv.first);
    std::uniform_int_distribution<size_t> pick(0, hit_keys.size() - 1);
    std::uniform_int_distribution<int64> miss_kd(load * 10 + 50, load * 10 + 100000);

    // find 命中
    bench_ns("ring_window N=256 find_hit", scaled(200000), 100, [&](int32) {
      win_addr a;
      bool hit = w.find(a, hit_keys[pick(rnd)]);
      g_sink32 += hit ? 1 : 0;
    });
    // find 未命中
    bench_ns("ring_window N=256 find_miss", scaled(200000), 100, [&](int32) {
      win_addr a;
      bool hit = w.find(a, miss_kd(rnd));
      g_sink32 += hit ? 1 : 0;
    });
  }

  // 满窗稳态 insert+erase 对（随机 key，负载恒定，覆盖驱逐路径）
  {
    win_t<N> w;
    model_t m;
    std::uniform_int_distribution<int64> kd(0, 1000000);
    for (int i = 0; i < N; i++)
    {
      int64 k = kd(rnd);
      win_insert<N>(w, k, (int32)k, nullptr);
      m[k] = (int32)k;
      if (m.size() > (size_t)N)
        m.erase(std::prev(m.end()));
    }
    bench_ns("ring_window N=256 full insert+erase pair", scaled(100000), 100, [&](int32) {
      int64 k = kd(rnd);
      win_addr a;
      w.find(a, k);
      win_data mv{};
      w.insert_find(mv, a, (int32)k, k);
      int32 v;
      w.erase(v, k);
    });
    // 稳态后的正确性抽查：循环内满窗驱逐频繁、模型不逐次跟踪，
    // 以窗口实际内容重建模型后再按最优逐个弹出校验
    m.clear();
    {
      int32 idx = w.first_i();
      while (idx != -1)
      {
        m[w.get(idx).key] = w.get_val(idx);
        idx = w.next_i(idx);
      }
    }
    while (!m.empty())
    {
      win_data d{};
      if (!w.pop(d))
        break;
      CHECK(d.key == m.begin()->first, "c1 pop best");
      m.erase(m.begin());
    }
    CHECK(m.empty(), "c1 drain");
  }
}

static void c2_ring_range_latency()
{
  const int N = 64;
  std::mt19937_64 rnd(4242);

  for (int32 target : {1000, 10000})
  {
    rng_t<N> r;
    model_t m;
    std::uniform_int_distribution<int64> kd(0, target * 4);
    while ((int32)m.size() < target)
    {
      int64 k = kd(rnd);
      rng_addr a;
      r.find(a, k);
      r.insert_find(a, (int32)k, k);
      m[k] = (int32)k;
    }
    rng_check_order<N>(r, m, "c2 after fill"); // 填充正确性

    std::vector<int64> hit_keys;
      hit_keys.reserve(m.size());
      for (auto &kv : m)
        hit_keys.push_back(kv.first);
    std::uniform_int_distribution<size_t> pick(0, hit_keys.size() - 1);
    std::uniform_int_distribution<int64> miss_kd(target * 4 + 100, target * 4 + 1000000);

    char nm[128];
    snprintf(nm, sizeof(nm), "ring_range_buf N=64 elems=%d find_hit", target);
    bench_ns(nm, scaled(200000), 100, [&](int32) {
      rng_addr a;
      g_sink32 += r.find(a, hit_keys[pick(rnd)]) ? 1 : 0;
    });
    rng_check_order<N>(r, m, "c2 after find_hit bench");
    snprintf(nm, sizeof(nm), "ring_range_buf N=64 elems=%d find_miss", target);
    bench_ns(nm, scaled(200000), 100, [&](int32) {
      rng_addr a;
      g_sink32 += r.find(a, miss_kd(rnd)) ? 1 : 0;
    });
    rng_check_order<N>(r, m, "c2 after find_miss bench");
    snprintf(nm, sizeof(nm), "ring_range_buf N=64 elems=%d insert+erase pair", target);
    // 大 key 空间保证每次都是新插+删除（净零）：
    // kd(0, target*4) 对已存在 key 的 insert 是覆盖、erase 随即删掉原有
    // 元素，净删除会把结构逐渐删空（首次版本实测 5 万对删空 1000 元素）
    std::uniform_int_distribution<int64> pair_kd(0, (int64)target * 40000 + 7);
    bench_ns(nm, scaled(50000), 100, [&](int32) {
      int64 k = pair_kd(rnd);
      rng_addr a;
      r.find(a, k);
      r.insert_find(a, (int32)k, k);
      m[k] = (int32)k; // 大空间下仍偶发碰撞覆盖，模型须同步
      int32 v;
      CHECK(r.erase(v, k), "c2 pair erase");
      m.erase(k);
    });

    // 抽查正确性（正向遍历+互斥+反向遍历）
    snprintf(nm, sizeof(nm), "c2 order target=%d", target);
    rng_check_order<N>(r, m, nm);
  }
}

static void c3_map_reference()
{
  std::mt19937_64 rnd(99);
  for (int32 target : {256, 10000})
  {
    model_t m;
    std::uniform_int_distribution<int64> kd(0, target * 4);
    while ((int32)m.size() < target)
      m[kd(rnd)] = 1;
    std::vector<int64> hit_keys;
      hit_keys.reserve(m.size());
      for (auto &kv : m)
        hit_keys.push_back(kv.first);
    std::uniform_int_distribution<size_t> pick(0, hit_keys.size() - 1);
    std::uniform_int_distribution<int64> miss_kd(target * 4 + 100, target * 4 + 1000000);

    char nm[128];
    snprintf(nm, sizeof(nm), "std::map elems=%d find_hit", target);
    bench_ns(nm, scaled(200000), 100, [&](int32) {
      auto it = m.find(hit_keys[pick(rnd)]);
      g_sink32 += it != m.end() ? 1 : 0;
    });
    snprintf(nm, sizeof(nm), "std::map elems=%d insert+erase pair", target);
    bench_ns(nm, scaled(50000), 100, [&](int32) {
      int64 k = kd(rnd);
      m[k] = 1;
      m.erase(k);
    });
  }
}

// ---------------------------------------------------------------------------
int main(int argc, char **argv)
{
  if (argc > 1)
    g_scale = atof(argv[1]);
  const char *s = getenv("SCALE");
  if (s)
    g_scale = atof(s);
  printf("ring_window/ring_range_buf check, scale=%.2f\n", g_scale);

  auto t_all = Clock::now();

  a1_empty();
  printf("[OK] A1 empty window\n");
  a2_order_insert();
  printf("[OK] A2 ordered insert (asc/desc/shuffle)\n");
  a3_overwrite();
  printf("[OK] A3 overwrite\n");
  a4_full_insert_branches();
  printf("[OK] A4 full-window insert branches\n");
  a5_wrap_zero();
  printf("[OK] A5 wrap around index 0\n");
  a6_erase_branches();
  printf("[OK] A6 erase branches\n");
  a7_pop_to_empty();
  printf("[OK] A7 pop to empty\n");
  a8_push_full_reject();
  printf("[OK] A8 push full reject\n");
  a9_reset_reuse();
  printf("[OK] A9 reset reuse\n");
  a10_iter_edges();
  printf("[OK] A10 iterator edges\n");
  a11_model_random<8>(scaled(50000), 1001);
  printf("[OK] A11 model random N=8\n");
  a11_model_random<32>(scaled(50000), 1002);
  printf("[OK] A11 model random N=32\n");
  a11_model_random<256>(scaled(30000), 1003);
  printf("[OK] A11 model random N=256\n");

  b1_empty_and_first();
  printf("[OK] B1 empty + first insert\n");
  b2_single_window();
  printf("[OK] B2 single window\n");
  b3_multi_range_find();
  printf("[OK] B3 multi range find\n");
  b4_overflow_chain();
  printf("[OK] B4 overflow chain\n");
  b5_expand_ranges();
  printf("[OK] B5 range expand 16->32->64\n");
  b6_erase_empty_window();
  printf("[OK] B6 erase empty window + reuse\n");
  b7_pop_across_windows();
  printf("[OK] B7 pop across windows\n");
  b8_overwrite_vnum();
  printf("[OK] B8 overwrite v_num\n");
  b9_erase_all_then_insert();
  printf("[OK] B9 erase all then insert\n");
  b10_model_random(scaled(50000), 2001, 4);
  printf("[OK] B10 model random N=4\n");
  b10_model_random(scaled(50000), 2002, 32);
  printf("[OK] B10 model random N=32\n");
  b11_close_reuse();
  printf("[OK] B11 close reuse\n");

  printf("---- latency ----\n");
  c1_ring_window_latency();
  c2_ring_range_latency();
  c3_map_reference();

  double sec = std::chrono::duration<double>(Clock::now() - t_all).count();
  printf("---- done in %.1fs, failures=%d, sink=%ld/%d ----\n",
         sec, g_fail.load(), (long)g_sink64, (int)g_sink32);
  return g_fail.load() == 0 ? 0 : 1;
}
