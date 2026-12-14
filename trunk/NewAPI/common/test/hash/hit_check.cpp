// hashmap_fixed / hashmap_expand / hashmap_alloc 只读迭代器验证件
// 覆盖：三表迭代器单线程全量对照（精确集合相等/不重不漏/空表/耗尽幂等/
//       删后迭代）、fixed 并发迭代+增删翻搅（单趟不重、键值对合法）、
//       expand 并发迭代+迭代期扩容排队（预置集不丢、无重复、扩容解堵）、
//       迭代期新键删除翻搅、多迭代器并行、break/reset 提前收工后扩容解堵、
//       让位自旋不卡死（迭代持锁期间写者排队+第二迭代器构造）；
//       alloc 同套（并发迭代+换数组排队+空块整删翻搅/多迭代器/解堵/让位）
// 编译（在仓库外干净目录执行，避免 build 缓存编旧树）：
//   g++ -std=c++17 -O2 -g -Wall -Wextra -Wshadow -I<repo>/include
//       hit_check.cpp <repo>/src/mutils.cpp <repo>/src/comm_errno.cpp
//       -o hit_check -pthread
// 环境变量 SCALE（默认 1.0）等比缩放并发/延时场景规模，供消毒剂小规模运行
#include "hashmap_alloc.h"
#include "hashmap_expand.h"
#include "hashmap_fixed.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <unistd.h>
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
  return r < 10 ? 10 : r;
}

struct h64
{
  uint64 operator()(int32 k) const { return (uint64)(uint32)k * 0x9E3779B97F4A7C15ULL; }
};

static int32 mk_val(int32 k) { return k * 7 + 3; }

// ---------- 单线程：fixed 全量对照 ----------

static void fixed_basic(int32 n)
{
  hashmap_fixed<int32, int32, h64> m;
  CHECK(0 == m.init(n * 2, 3), "fixed init");

  { // 空表迭代：零次
    int32 zero = 0;
    for (auto &kv : m)
      (void)kv, ++zero;
    CHECK(zero == 0, "empty table iterates zero");
  }

  for (int32 i = 0; i < n; ++i)
    CHECK(0 == m.insert(i, mk_val(i)), "fixed insert");

  std::vector<char> seen(n, 0);
  int32 cnt = 0;
  {
    auto it = m.begin(); // 经典 for 形态：直测 ++/!=/-> 与终点幂等
    while (it != m.end())
    {
      const int32 k = it->first;
      const int32 v = it->second;
      ++cnt;
      CHECK(k >= 0 && k < n, "key in universe");
      CHECK(v == mk_val(k), "val matches key");
      CHECK(!seen[k], "no duplicate key");
      seen[k] = 1;
      ++it;
    }
    ++it; // 终点再自增：空操作仍终点
    CHECK(it == m.end(), "end ++ stays end");
  }
  for (auto &[k, v] : m) // 结构化绑定编译面 + 复核
    CHECK(v == mk_val(k), "structured binding pair");
  CHECK(cnt == n, "fixed yields exactly n");
  for (int32 i = 0; i < n; ++i)
    CHECK(seen[i], "no key missed");
}

static void fixed_after_erase(int32 n)
{
  hashmap_fixed<int32, int32, h64> m;
  CHECK(0 == m.init(n * 2, 3), "fixed init");
  for (int32 i = 0; i < n; ++i)
    CHECK(0 == m.insert(i, mk_val(i)), "fixed insert");
  for (int32 i = 0; i < n; i += 2) // 删偶数键
    CHECK(0 == m.erase(i), "fixed erase");

  std::vector<char> seen(n, 0);
  int32 cnt = 0;
  for (auto &kv : m)
  {
    const int32 k = kv.first;
    const int32 v = kv.second;
    ++cnt;
    CHECK(k % 2 == 1, "only odd keys remain");
    CHECK(v == mk_val(k), "val matches key");
    CHECK(!seen[k], "no duplicate key");
    seen[k] = 1;
  }
  CHECK(cnt == n / 2, "yields exactly survivors");
}

// ---------- 单线程：expand 全量对照（懒申与预立两条路径） ----------

static void expand_basic(int32 n, int32 kv_per_block, int32 init_kv)
{
  hashmap_expand<int32, int32, h64> m;
  CHECK(0 == m.init(kv_per_block, n * 2, init_kv), "expand init");

  { // 空表（含懒申未立页）迭代：零次
    int32 zero = 0;
    for (auto &kv : m)
      (void)kv, ++zero;
    CHECK(zero == 0, "empty table iterates zero");
  }

  for (int32 i = 0; i < n; ++i)
    CHECK(0 == m.insert(i, mk_val(i)), "expand insert");

  std::vector<char> seen(n, 0);
  int32 cnt = 0;
  {
    auto it = m.begin();
    while (it != m.end())
    {
      const int32 k = it->first;
      const int32 v = it->second;
      ++cnt;
      CHECK(k >= 0 && k < n, "key in universe");
      CHECK(v == mk_val(k), "val matches key");
      CHECK(!seen[k], "no duplicate key");
      seen[k] = 1;
      ++it;
    }
    ++it;
    CHECK(it == m.end(), "end ++ stays end");
  }
  CHECK(cnt == n, "expand yields exactly n");
  for (int32 i = 0; i < n; ++i)
    CHECK(seen[i], "no key missed");
  CHECK(m.num() == n, "num matches");
}

static void expand_after_erase(int32 n)
{
  hashmap_expand<int32, int32, h64> m;
  CHECK(0 == m.init(64, n * 2, 0), "expand init");
  for (int32 i = 0; i < n; ++i)
    CHECK(0 == m.insert(i, mk_val(i)), "expand insert");
  for (int32 i = 0; i < n; i += 3) // 删三中之一
    CHECK(0 == m.erase(i), "expand erase");

  std::vector<char> seen(n, 0);
  int32 cnt = 0;
  for (auto &kv : m)
  {
    const int32 k = kv.first;
    const int32 v = kv.second;
    ++cnt;
    CHECK(k % 3 != 0, "only non-erased keys remain");
    CHECK(v == mk_val(k), "val matches key");
    CHECK(!seen[k], "no duplicate key");
    seen[k] = 1;
  }
  CHECK(cnt == n - (n / 3 + (((n % 3) != 0) ? 1 : 0)), "yields exactly survivors");
}

// ---------- 并发：fixed 迭代 + 增删翻搅 ----------

static void fixed_concurrent(int32 n_total, int32 run_ms)
{
  hashmap_fixed<int32, int32, h64> m;
  CHECK(0 == m.init(n_total * 2, 3), "fixed init");
  for (int32 i = 0; i < n_total / 2; ++i) // 预置一半
    CHECK(0 == m.insert_mth(i, mk_val(i)), "fixed preload");

  std::atomic<bool> stop{false};

  auto writer = [&]()
  {
    for (int32 i = n_total / 2; i < n_total; ++i)
      CHECK(0 == m.insert_mth(i, mk_val(i)), "insert during iter");
    // 插完翻搅：删了再插回（键值不变），维持并发压力
    int32 i = 0;
    while (!stop.load(std::memory_order_relaxed))
    {
      int32 k = i % n_total;
      m.erase_mth(k);
      CHECK(0 == m.insert_mth(k, mk_val(k)), "reinsert churn");
      ++i;
    }
  };

  auto reader = [&]()
  {
    while (!stop.load(std::memory_order_relaxed))
    {
      std::vector<char> seen(n_total, 0);
      for (auto &kv : m)
      {
        const int32 k = kv.first;
        const int32 v = kv.second;
        CHECK(k >= 0 && k < n_total, "key in universe");
        CHECK(v == mk_val(k), "val matches key");
        CHECK(!seen[k], "no duplicate within pass");
        seen[k] = 1;
      }
    }
  };

  std::thread w(writer);
  std::thread r1(reader), r2(reader);
  std::this_thread::sleep_for(std::chrono::milliseconds(run_ms));
  stop = true;
  w.join();
  r1.join();
  r2.join();

  CHECK(m.size() == n_total, "final size");
  for (int32 i = 0; i < n_total; ++i)
  {
    int32 v = 0;
    CHECK(0 == m.find_mth(v, i) && v == mk_val(i), "final integrity");
  }
}

// ---------- 并发：expand 迭代 + 迭代期扩容排队 ----------

static void expand_iter_vs_expand(int32 n_pre, int32 n_new)
{
  hashmap_expand<int32, int32, h64> m;
  CHECK(0 == m.init(128, n_pre + n_new + 4096, 0), "expand init");
  for (int32 i = 0; i < n_pre; ++i) // 预置集（迭代期不删不动）
    CHECK(0 == m.insert_mth(i, mk_val(i)), "expand preload");
  const int32 total = n_pre + n_new;

  std::atomic<bool> done{false};

  auto writer = [&]()
  {
    usleep(3000); // 让读者先起跑，保证迭代与扩容时间窗重叠
    for (int32 i = n_pre; i < total; ++i)
      CHECK(0 == m.insert_mth(i, mk_val(i)), "insert during iter");
    done = true;
  };

  auto reader = [&]()
  {
    while (!done.load(std::memory_order_relaxed))
    {
      std::vector<char> seen(total, 0);
      for (auto &kv : m)
      {
        const int32 k = kv.first;
        const int32 v = kv.second;
        CHECK(k >= 0 && k < total, "key in universe");
        CHECK(v == mk_val(k), "val matches key");
        CHECK(!seen[k], "no duplicate within pass"); // 页冻结的核心断言
        seen[k] = 1;
        if ((k & 63) == 0)
          usleep(50); // 拉长单趟，逼扩容在迭代中途排队
      }
      for (int32 i = 0; i < n_pre; ++i)
        CHECK(seen[i], "preload key always yielded"); // 不重不漏的"不漏"侧
    }
  };

  std::thread w(writer);
  std::thread r(reader);
  w.join();
  r.join();

  CHECK(m.num() == total, "final num");
  int64 b_final = m.basket_num();
  CHECK(b_final > 1024, "expansion happened during/after iteration");
}

// ---------- 并发：expand 迭代 + 新键删除翻搅（预置集不动） ----------

static void expand_iter_vs_erase_churn(int32 n_pre, int32 n_new, int32 run_ms)
{
  hashmap_expand<int32, int32, h64> m;
  CHECK(0 == m.init(128, n_pre + n_new + 4096, 0), "expand init");
  for (int32 i = 0; i < n_pre; ++i)
    CHECK(0 == m.insert_mth(i, mk_val(i)), "expand preload");
  const int32 total = n_pre + n_new;

  std::atomic<bool> stop{false};

  auto writer = [&]()
  {
    for (int32 i = n_pre; i < total; ++i)
      CHECK(0 == m.insert_mth(i, mk_val(i)), "insert during iter");
    int32 round = 0;
    while (!stop.load(std::memory_order_relaxed))
    { // 只翻搅新键：预置集保持完整
      for (int32 i = n_pre; i < total; i += 7)
      {
        m.erase_mth(i);
        CHECK(0 == m.insert_mth(i, mk_val(i)), "reinsert churn");
      }
      ++round;
    }
  };

  auto reader = [&]()
  {
    while (!stop.load(std::memory_order_relaxed))
    {
      std::vector<char> seen(total, 0);
      for (auto &kv : m)
      {
        const int32 k = kv.first;
        const int32 v = kv.second;
        CHECK(k >= 0 && k < total, "key in universe");
        CHECK(v == mk_val(k), "val matches key");
        CHECK(!seen[k], "no duplicate within pass");
        seen[k] = 1;
      }
      for (int32 i = 0; i < n_pre; ++i)
        CHECK(seen[i], "preload key always yielded");
    }
  };

  std::thread w(writer);
  std::thread r(reader);
  std::this_thread::sleep_for(std::chrono::milliseconds(run_ms));
  stop = true;
  w.join();
  r.join();
}

// ---------- 并发：多迭代器并行 + 扩容 ----------

static void expand_multi_iterators(int32 n_readers, int32 n_new)
{
  hashmap_expand<int32, int32, h64> m;
  const int32 n_pre = 500;
  CHECK(0 == m.init(128, n_pre + n_new + 4096, 0), "expand init");
  for (int32 i = 0; i < n_pre; ++i)
    CHECK(0 == m.insert_mth(i, mk_val(i)), "expand preload");
  const int32 total = n_pre + n_new;

  std::atomic<bool> done{false};
  auto writer = [&]()
  {
    usleep(3000);
    for (int32 i = n_pre; i < total; ++i)
      CHECK(0 == m.insert_mth(i, mk_val(i)), "insert during iters");
    done = true;
  };

  auto reader = [&](int)
  {
    while (!done.load(std::memory_order_relaxed))
    {
      std::vector<char> seen(total, 0);
      for (auto &kv : m)
      {
        const int32 k = kv.first;
        const int32 v = kv.second;
        CHECK(k >= 0 && k < total, "key in universe");
        CHECK(v == mk_val(k), "val matches key");
        CHECK(!seen[k], "no duplicate within pass");
        seen[k] = 1;
      }
      for (int32 i = 0; i < n_pre; ++i)
        CHECK(seen[i], "preload key always yielded");
    }
  };

  std::thread w(writer);
  std::vector<std::thread> rs;
  for (int32 i = 0; i < n_readers; ++i)
    rs.emplace_back(reader, 0);
  w.join();
  for (auto &t : rs)
    t.join();
}

// ---------- break/reset 提前收工后扩容解堵 ----------

static void expand_break_reset_unblock(int32 n_new)
{
  hashmap_expand<int32, int32, h64> m;
  const int32 n_pre = 300;
  CHECK(0 == m.init(128, n_pre + 2 * n_new + 4096, 0), "expand init");
  for (int32 i = 0; i < n_pre; ++i)
    CHECK(0 == m.insert_mth(i, mk_val(i)), "expand preload");

  { // 中途 break：作用域结束析构放锁（range-for 形态）
    int32 n = 0;
    for (auto &kv : m)
    {
      CHECK(kv.second == mk_val(kv.first), "pair during break pass");
      ++n;
      if (n >= 10)
        break;
    }
    CHECK(n == 10, "break after 10");
  }
  for (int32 i = n_pre; i < n_pre + n_new; ++i) // 迭代器已收工：扩容须畅通
    CHECK(0 == m.insert_mth(i, mk_val(i)), "insert after break-iter");
  CHECK(m.basket_num() > 1024, "expansion unblocked after break");

  { // reset 提前收工：同一作用域内放锁
    auto it = m.begin();
    CHECK(it != m.end(), "begin not end");
    CHECK(it->first >= 0 && it->second == mk_val(it->first), "deref before reset");
    it.reset();
    CHECK(it == m.end(), "after reset equals end");
    ++it; // 终点态自增空操作
    CHECK(it == m.end(), "reset ++ stays end");
    it.reset(); // 幂等
  }
  // reset 后再顶过多次阈值
  for (int32 i = n_pre + n_new; i < n_pre + 2 * n_new; ++i)
    CHECK(0 == m.insert_mth(i, mk_val(i)), "insert after reset-iter");
  CHECK(m.num() == n_pre + 2 * n_new, "final num after reset path");
}

// ---------- 让位自旋不卡死：持锁迭代 + 写者排队 + 第二迭代器构造 ----------

static void expand_waiters_backoff()
{
  hashmap_expand<int32, int32, h64> m;
  CHECK(0 == m.init(128, 1 << 21, 0), "expand init");
  // 首插立页（懒申空表 basket_num()==0 会让阈值判定恒真——先立页再填），
  // 再填到阈值下方一格：再插一键即触发换页
  int32 i = 0;
  CHECK(0 == m.insert_mth(i, mk_val(i)), "prime first entry (builds page)");
  for (;;)
  {
    ++i;
    int64 baskets = m.basket_num(); // 已立页恒 >0
    if ((int64)(m.num() + 1) * 2 >= baskets - 1)
      break; // 再插一个就到阈值
    CHECK(0 == m.insert_mth(i, mk_val(i)), "fill to threshold");
  }
  std::atomic<bool> holding_on{false};

  auto holder = [&]()
  {
    auto it = m.begin(); // 拿读锁并扫到首条
    CHECK(it != m.end(), "holder primes first entry");
    holding_on = true;
    usleep(120 * 1000); // 持读锁 120ms：写者排队、后来者让位
    holding_on = false;
  };

  auto writer = [&]()
  {
    while (!holding_on.load(std::memory_order_relaxed))
      usleep(200);
    usleep(2000);
    CHECK(0 == m.insert_mth(i, mk_val(i)), "threshold insert queued then done");
  };

  auto latecomer = [&]()
  {
    while (!holding_on.load(std::memory_order_relaxed))
      usleep(200);
    usleep(30 * 1000); // 写者已在途（expand_waiters>0）：构造应让位自旋
    auto it = m.begin(); // 构造应已让位自旋过写者排队窗口
    CHECK(it != m.end() && it->second == mk_val(it->first), "latecomer iterates after expansion drain");
  };

  std::thread h(holder), w(writer), c(latecomer);
  h.join();
  w.join();
  c.join();
  CHECK(m.num() == i + 1, "num after backoff scenario");
}

// ---------- hashmap_alloc：单线程全量对照（懒申与预立两条路径） ----------

static void alloc_basic(int32 n, int32 init_num)
{
  hashmap_alloc<int32, int32, h64> m;
  CHECK(0 == m.init(init_num), "alloc init");

  { // 空表（含懒申未立目录）迭代：零次
    int32 zero = 0;
    for (auto &kv : m)
      (void)kv, ++zero;
    CHECK(zero == 0, "alloc empty table iterates zero");
  }

  for (int32 i = 0; i < n; ++i)
    CHECK(0 == m.insert(i, mk_val(i)), "alloc insert");

  std::vector<char> seen(n, 0);
  int32 cnt = 0;
  {
    auto it = m.begin();
    while (it != m.end())
    {
      const int32 k = it->first;
      const int32 v = it->second;
      ++cnt;
      CHECK(k >= 0 && k < n, "alloc key in universe");
      CHECK(v == mk_val(k), "alloc val matches key");
      CHECK(!seen[k], "alloc no duplicate key");
      seen[k] = 1;
      ++it;
    }
    ++it;
    CHECK(it == m.end(), "alloc end ++ stays end");
  }
  for (auto &[k, v] : m)
    CHECK(v == mk_val(k), "alloc structured binding pair");
  CHECK(cnt == n, "alloc yields exactly n");
  CHECK(m.size() == (uint64)n, "alloc size matches");
}

// ---------- hashmap_alloc：并发迭代 + 换数组排队 + 空块整删翻搅 ----------

static void alloc_iter_vs_expand(int32 n_pre, int32 n_new, int32 churn_ms)
{
  hashmap_alloc<int32, int32, h64> m;
  CHECK(0 == m.init(0), "alloc init lazy");
  for (int32 i = 0; i < n_pre; ++i)
    CHECK(0 == m.insert_mth(i, mk_val(i)), "alloc preload");
  const int32 total = n_pre + n_new;

  std::atomic<bool> done{false};
  std::atomic<bool> churn_on{false};

  auto writer = [&]()
  {
    usleep(3000); // 让读者先起跑
    for (int32 i = n_pre; i < total; ++i)
    {
      // 与 churner 键域重叠（步 3 子集）：churner 先插则本线程拿 HAVE_EXIST
      // 属合法竞态（键已在表且值一致），扩容驱动仍由其余键承担
      int32 rc = m.insert_mth(i, mk_val(i));
      if (unlikely(0 != rc))
        CHECK(LBERR_OBJ_HAVE_EXIST == rc, "alloc insert during iter unexpected rc");
    }
    done = true;
  };

  auto churner = [&]()
  { // 只翻搅新键：预置集不动；erase 到空块触发整块 delete（迭代者不得踩已还块）
    int32 round = 0;
    while (!done.load(std::memory_order_relaxed))
    {
      for (int32 i = n_pre; i < total; i += 3)
      {
        m.erase_mth(i);
        int32 rc = m.insert_mth(i, mk_val(i));
        if (unlikely(0 != rc))
          CHECK(LBERR_OBJ_HAVE_EXIST == rc, "alloc reinsert churn unexpected rc"); // 写者恰先插同键=合法
      }
      ++round;
      (void)round;
    }
  };

  auto reader = [&]()
  {
    while (!done.load(std::memory_order_relaxed))
    {
      std::vector<char> seen(total, 0);
      for (auto &kv : m)
      {
        const int32 k = kv.first;
        const int32 v = kv.second;
        CHECK(k >= 0 && k < total, "alloc key in universe");
        CHECK(v == mk_val(k), "alloc val matches key");
        CHECK(!seen[k], "alloc no duplicate within pass"); // 页冻结的核心断言
        seen[k] = 1;
        if ((k & 63) == 0)
          usleep(50); // 拉长单趟，逼换数组在迭代中途排队
      }
      for (int32 i = 0; i < n_pre; ++i)
        CHECK(seen[i], "alloc preload key always yielded");
    }
  };

  std::thread w(writer), c(churner), r(reader);
  std::this_thread::sleep_for(std::chrono::milliseconds(churn_ms));
  w.join();
  r.join();
  c.join();
  CHECK(m.size() == (uint64)total, "alloc final size");
  CHECK(m.basket_size() > 256, "alloc expansion happened during/after iteration");
}

// ---------- hashmap_alloc：多迭代器并行 + 换数组 ----------

static void alloc_multi_iterators(int32 n_readers, int32 n_new)
{
  hashmap_alloc<int32, int32, h64> m;
  const int32 n_pre = 500;
  CHECK(0 == m.init(n_pre * 2), "alloc init");
  for (int32 i = 0; i < n_pre; ++i)
    CHECK(0 == m.insert_mth(i, mk_val(i)), "alloc preload");
  const int32 total = n_pre + n_new;

  std::atomic<bool> done{false};
  auto writer = [&]()
  {
    usleep(3000);
    for (int32 i = n_pre; i < total; ++i)
      CHECK(0 == m.insert_mth(i, mk_val(i)), "alloc insert during iters");
    done = true;
  };

  auto reader = [&]()
  {
    while (!done.load(std::memory_order_relaxed))
    {
      std::vector<char> seen(total, 0);
      for (auto &kv : m)
      {
        const int32 k = kv.first;
        CHECK(k >= 0 && k < total, "alloc key in universe");
        CHECK(kv.second == mk_val(k), "alloc val matches key");
        CHECK(!seen[k], "alloc no duplicate within pass");
        seen[k] = 1;
      }
      for (int32 i = 0; i < n_pre; ++i)
        CHECK(seen[i], "alloc preload key always yielded");
    }
  };

  std::thread w(writer);
  std::vector<std::thread> rs;
  for (int32 i = 0; i < n_readers; ++i)
    rs.emplace_back(reader);
  w.join();
  for (auto &t : rs)
    t.join();
}

// ---------- hashmap_alloc：break/reset 解堵 + 让位自旋 ----------

static void alloc_break_reset_backoff(int32 n_new)
{
  hashmap_alloc<int32, int32, h64> m;
  const int32 n_pre = 300;
  CHECK(0 == m.init(0), "alloc init lazy");
  for (int32 i = 0; i < n_pre; ++i)
    CHECK(0 == m.insert_mth(i, mk_val(i)), "alloc preload");

  { // 中途 break：作用域结束析构放锁
    int32 n = 0;
    for (auto &kv : m)
    {
      CHECK(kv.second == mk_val(kv.first), "alloc pair during break pass");
      ++n;
      if (n >= 10)
        break;
    }
    CHECK(n == 10, "alloc break after 10");
  }
  for (int32 i = n_pre; i < n_pre + n_new; ++i) // 迭代器已收工：换数组须畅通
    CHECK(0 == m.insert_mth(i, mk_val(i)), "alloc insert after break-iter");
  CHECK(m.basket_size() > 256, "alloc expansion unblocked after break");

  { // reset 提前收工：同一作用域内放锁
    auto it = m.begin();
    CHECK(it != m.end(), "alloc begin not end");
    CHECK(it->first >= 0 && it->second == mk_val(it->first), "alloc deref before reset");
    it.reset();
    CHECK(it == m.end(), "alloc after reset equals end");
    ++it;
    CHECK(it == m.end(), "alloc reset ++ stays end");
    it.reset();
  }
  for (int32 i = n_pre + n_new; i < n_pre + 2 * n_new; ++i)
    CHECK(0 == m.insert_mth(i, mk_val(i)), "alloc insert after reset-iter");
  CHECK(m.size() == (uint64)(n_pre + 2 * n_new), "alloc final num after reset path");

  // 让位自旋：填到阈值下方一格（先首插立目录——懒申空表阈值判定恒真），
  // 持读锁 120ms：写者排队、后来迭代器构造让位
  hashmap_alloc<int32, int32, h64> m2;
  CHECK(0 == m2.init(0), "alloc2 init lazy");
  int32 i = 0;
  CHECK(0 == m2.insert_mth(i, mk_val(i)), "alloc2 prime first entry (builds page)");
  for (;;)
  {
    ++i;
    uint64 baskets = m2.basket_size(); // 已立页恒 >0
    if ((uint64)(m2.size() + 1) * 2 >= baskets - 1)
      break; // 再插一个就到阈值
    CHECK(0 == m2.insert_mth(i, mk_val(i)), "alloc2 fill to threshold");
  }
  std::atomic<bool> holding_on{false};

  auto holder = [&]()
  {
    auto it = m2.begin(); // 拿读锁并扫到首条
    CHECK(it != m2.end(), "alloc2 holder primes first entry");
    holding_on = true;
    usleep(120 * 1000); // 持读锁 120ms：写者排队、后来者让位
    holding_on = false;
  };
  auto writer = [&]()
  {
    while (!holding_on.load(std::memory_order_relaxed))
      usleep(200);
    usleep(2000);
    CHECK(0 == m2.insert_mth(i, mk_val(i)), "alloc2 threshold insert queued then done");
  };
  auto latecomer = [&]()
  {
    while (!holding_on.load(std::memory_order_relaxed))
      usleep(200);
    usleep(30 * 1000); // 写者已在途（expand_waiters>0）：构造应让位自旋
    auto it = m2.begin();
    CHECK(it != m2.end() && it->second == mk_val(it->first),
          "alloc2 latecomer iterates after expansion drain");
  };

  std::thread h(holder), w(writer), c(latecomer);
  h.join();
  w.join();
  c.join();
  CHECK(m2.size() == (uint64)(i + 1), "alloc2 num after backoff scenario");
}

// ---------- 确定性碰撞：坏散列令所有键同篮——静止状态下多条目缓冲必现 ----------
// 边界回归：operator++ 曾以 bpos>=buf.size() 提前推进，每行最后一条被吞
// （并发场景靠中间掩码碰撞偶发，时序靠运气；本场景静止必现）

struct h_collide
{
  uint64 operator()(int32 k) const { return ((uint64)(uint32)k & ~(uint64)0xFFFF); } // 低 16 位清零：掩码 ≤2^16 时全键同篮
};

static void collide_fixed(int32 n)
{
  hashmap_fixed<int32, int32, h_collide> m;
  CHECK(0 == m.init(n * 2, 2), "collide fixed init"); // 篮子数 2^ceil(log2(4n))：n 键全同篮
  for (int32 i = 0; i < n; ++i)
    CHECK(0 == m.insert(i, mk_val(i)), "collide fixed insert");
  std::vector<char> seen(n, 0);
  int32 cnt = 0;
  for (auto &kv : m)
  {
    CHECK(kv.second == mk_val(kv.first), "collide fixed pair");
    CHECK(!seen[kv.first], "collide fixed no dup");
    seen[kv.first] = 1;
    ++cnt;
  }
  CHECK(cnt == n, "collide fixed yields exactly n (all in one basket)");
}

static void collide_expand(int32 n)
{
  hashmap_expand<int32, int32, h_collide> m;
  CHECK(0 == m.init(64, n * 2, 0), "collide expand init");
  for (int32 i = 0; i < n; ++i)
    CHECK(0 == m.insert(i, mk_val(i)), "collide expand insert");
  std::vector<char> seen(n, 0);
  int32 cnt = 0;
  for (auto &kv : m)
  {
    CHECK(kv.second == mk_val(kv.first), "collide expand pair");
    CHECK(!seen[kv.first], "collide expand no dup");
    seen[kv.first] = 1;
    ++cnt;
  }
  CHECK(cnt == n, "collide expand yields exactly n (all in one basket)");
}

static void collide_alloc(int32 n)
{
  hashmap_alloc<int32, int32, h_collide> m;
  CHECK(0 == m.init(0), "collide alloc init");
  for (int32 i = 0; i < n; ++i)
    CHECK(0 == m.insert(i, mk_val(i)), "collide alloc insert");
  std::vector<char> seen(n, 0);
  int32 cnt = 0;
  for (auto &kv : m)
  {
    CHECK(kv.second == mk_val(kv.first), "collide alloc pair");
    CHECK(!seen[kv.first], "collide alloc no dup");
    seen[kv.first] = 1;
    ++cnt;
  }
  CHECK(cnt == n, "collide alloc yields exactly n (all in one basket)");
}

int main(int argc, char **argv)
{
  if (argc > 1)
    g_scale = atof(argv[1]);
  else if (const char *s = getenv("SCALE"))
    g_scale = atof(s);
  printf("hit_check start (scale=%.2f)\n", g_scale);
  alarm(180); // 看门狗：任何死锁/挂死路径直接终止而非僵住

  fixed_basic(scaled(20000));
  fixed_after_erase(scaled(10000));
  expand_basic(scaled(50000), 64, 0);    // 懒申零篮子开张
  expand_basic(scaled(50000), 100, 4096); // 预立目录页路径
  expand_after_erase(scaled(20000));
  fixed_concurrent(scaled(40000), (int32)(300 * (g_scale < 1 ? g_scale : 1)));
  expand_iter_vs_expand(scaled(800), scaled(60000));
  expand_iter_vs_erase_churn(scaled(800), scaled(20000), (int32)(300 * (g_scale < 1 ? g_scale : 1)));
  expand_multi_iterators(4, scaled(30000));
  expand_break_reset_unblock(scaled(30000));
  expand_waiters_backoff();
  collide_fixed(scaled(2000));
  collide_expand(scaled(2000));
  collide_alloc(scaled(2000));
  alloc_basic(scaled(50000), 0);      // 懒申开张
  alloc_basic(scaled(50000), 4096);   // 预立目录路径
  alloc_iter_vs_expand(scaled(800), scaled(20000), (int32)(300 * (g_scale < 1 ? g_scale : 1)));
  alloc_multi_iterators(4, scaled(30000));
  alloc_break_reset_backoff(scaled(30000));

  int32 fails = g_fail.load();
  printf(fails == 0 ? "hit_check ALL PASS\n" : "hit_check FAILS=%d\n", fails);
  return fails == 0 ? 0 : 1;
}
