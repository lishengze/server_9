// hashmap_alloc vs hashmap_expand（堆路径）延时对比基准
// 矩阵：{单线程, 4 线程} × {find 命中, find 未命中, insert, erase, update}
// 口径：单线程=循环每操作计时均值（rep 遍取最小）；多线程=墙钟/总操作数；
//       insert/erase 为"每遍先插后删、分段计时"（防后遍撞重复键/未命中的便宜路径污染取最小）
// 编译：g++ -std=c++17 -O3 -I../include ha_bench.cpp ../src/mutils.cpp -o /tmp/ha_bench -pthread
#include "hash_comm.h"
#include "hashmap_alloc.h"
#include "hashmap_expand.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <thread>
#include <vector>

using namespace lb_common;

struct hash_u64
{
  uint64 operator()(const uint64 &k) const { return hash_fm8<8>((const char *)&k); }
};

using alloc_t = hashmap_alloc<uint64, uint64, hash_u64, 64>; // 块大小 64=expand 的 kv_per_block，对齐
using exp_t = hashmap_expand<uint64, uint64, hash_u64>;      // 堆路径（非共享内存）

static const int N_PRE = 200000; // 预填键数
static const int N_MUT = 200000; // insert/erase 各自操作数
static const int N_RO = 1000000; // find/update 各自操作数
static const int N_THR = 4;      // 多线程线程数
static const uint64 KC = 0x9E3779B97F4A7C15ull;

static double now_ns()
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

// ---------------- 计时骨架 ----------------

template <typename F>
static double bench_st(int n, int rep, F fn)
{
  double best = 1e30;
  for (int r = 0; r < rep; r++)
  {
    double t0 = now_ns();
    for (int i = 0; i < n; i++)
      fn(i);
    double dt = now_ns() - t0;
    if (dt < best)
      best = dt;
  }
  return best / n;
}

template <typename F>
static double bench_mt(int n, int rep, F fn)
{
  double best = 1e30;
  int per = n / N_THR;
  for (int r = 0; r < rep; r++)
  {
    std::atomic<int> ready{0}, go{0};
    std::atomic<double> t_end{0};
    std::vector<std::thread> ths;
    for (int t = 0; t < N_THR; t++)
    {
      ths.emplace_back([&, t]() {
        ready.fetch_add(1);
        while (go.load(std::memory_order_acquire) == 0)
          ;
        for (int i = 0; i < per; i++)
          fn(t, i);
        double e = now_ns();
        double prev = t_end.load();
        while (e > prev && !t_end.compare_exchange_weak(prev, e))
          ;
      });
    }
    while (ready.load() < N_THR)
      ;
    double t0 = now_ns();
    go.store(1, std::memory_order_release);
    for (auto &th : ths)
      th.join();
    double dt = t_end.load() - t0;
    if (dt < best)
      best = dt;
  }
  return best / (double)(per * N_THR);
}

// 多线程两段式（段1 后同步、再段2），返回各段 ns/op（insert/erase 防污染用）
template <typename F1, typename F2>
static std::pair<double, double> run_pair_mt(F1 fn1, F2 fn2)
{
  double b1 = 1e30, b2 = 1e30;
  int per = N_MUT / N_THR;
  std::atomic<int> ready{0}, go{0}, ph2{0};
  std::atomic<double> t1e{0}, t2e{0};
  std::vector<std::thread> ths;
  for (int t = 0; t < N_THR; t++)
  {
    ths.emplace_back([&, t]() {
      ready.fetch_add(1);
      while (go.load(std::memory_order_acquire) == 0)
        ;
      for (int i = 0; i < per; i++)
        fn1(t, i);
      double e1 = now_ns();
      double p1 = t1e.load();
      while (e1 > p1 && !t1e.compare_exchange_weak(p1, e1))
        ;
      ph2.fetch_add(1);
      while (ph2.load() < N_THR)
        ;
      for (int i = 0; i < per; i++)
        fn2(t, i);
      double e2 = now_ns();
      double p2 = t2e.load();
      while (e2 > p2 && !t2e.compare_exchange_weak(p2, e2))
        ;
    });
  }
  while (ready.load() < N_THR)
    ;
  double t0 = now_ns();
  go.store(1, std::memory_order_release);
  for (auto &th : ths)
    th.join();
  b1 = (t1e.load() - t0) / (double)(per * N_THR);
  b2 = (t2e.load() - t1e.load()) / (double)(per * N_THR);
  return {b1, b2};
}

// ---------------- 两表各自的基准 ----------------

struct Result
{
  double st_find_hit, st_find_miss, st_insert, st_erase, st_update;
  double mt_find_hit, mt_find_miss, mt_insert, mt_erase, mt_update;
};

static Result bench_alloc()
{
  Result r;
  memset(&r, 0, sizeof(r));
  alloc_t t;
  if (t.init((int32)(N_PRE * 2)) != 0) // 与 expand 备页同口径：2×预填数折篮（2^19 篮）
  {
    printf("alloc init FAIL\n");
    return r;
  }
  for (int i = 0; i < N_PRE; i++)
    t.insert((uint64)i * KC, (uint64)i);
  uint64 v = 0;
  const int REP = 3;

  r.st_find_hit = bench_st(N_RO, REP, [&](int i) { t.find(v, (uint64)(i % N_PRE) * KC); });
  r.st_find_miss = bench_st(N_RO, REP, [&](int i) { t.find(v, (uint64)(i % N_PRE) * KC + 1); });
  r.st_update = bench_st(N_RO, REP, [&](int i) { t.update((uint64)(i % N_PRE) * KC, [](uint64 &x) { x += 1; }); });
  {
    double bi = 1e30, be = 1e30;
    for (int rr = 0; rr < REP; rr++)
    {
      double t0 = now_ns();
      for (int i = 0; i < N_MUT; i++)
        t.insert((uint64)(N_PRE + i) * KC, (uint64)i);
      double t1 = now_ns();
      for (int i = 0; i < N_MUT; i++)
        t.erase((uint64)(N_PRE + i) * KC);
      double t2 = now_ns();
      if (t1 - t0 < bi)
        bi = t1 - t0;
      if (t2 - t1 < be)
        be = t2 - t1;
    }
    r.st_insert = bi / N_MUT;
    r.st_erase = be / N_MUT;
  }

  r.mt_find_hit = bench_mt(N_RO, REP, [&](int th, int i) { t.find_mth(v, (uint64)((i * N_THR + th) % N_PRE) * KC); });
  r.mt_find_miss = bench_mt(N_RO, REP, [&](int th, int i) { t.find_mth(v, (uint64)((i * N_THR + th) % N_PRE) * KC + 1); });
  r.mt_update = bench_mt(N_RO, REP, [&](int th, int i) { t.update_mth((uint64)((i * N_THR + th) % N_PRE) * KC, [](uint64 &x) { x += 1; }); });
  {
    auto w = run_pair_mt(
        [&](int th, int i) { t.insert_mth((uint64)(N_PRE + th * (N_MUT / N_THR) + i) * KC, (uint64)i); },
        [&](int th, int i) { t.erase_mth((uint64)(N_PRE + th * (N_MUT / N_THR) + i) * KC); });
    r.mt_insert = w.first;
    r.mt_erase = w.second;
  }

  t.clear();
  return r;
}

static Result bench_exp()
{
  Result r;
  memset(&r, 0, sizeof(r));
  exp_t t;
  if (t.init(64, N_PRE * 2, N_PRE) != 0) // 堆路径：kv_per_block=64，容量 2×，备页 2^19 篮
  {
    printf("exp init FAIL\n");
    return r;
  }
  for (int i = 0; i < N_PRE; i++)
    t.insert((uint64)i * KC, (uint64)i);
  uint64 v = 0;
  const int REP = 3;

  r.st_find_hit = bench_st(N_RO, REP, [&](int i) { t.find(v, (uint64)(i % N_PRE) * KC); });
  r.st_find_miss = bench_st(N_RO, REP, [&](int i) { t.find(v, (uint64)(i % N_PRE) * KC + 1); });
  r.st_update = bench_st(N_RO, REP, [&](int i) { t.update((uint64)(i % N_PRE) * KC, [](uint64 &x) { x += 1; }); });
  {
    double bi = 1e30, be = 1e30;
    for (int rr = 0; rr < REP; rr++)
    {
      double t0 = now_ns();
      for (int i = 0; i < N_MUT; i++)
        t.insert((uint64)(N_PRE + i) * KC, (uint64)i);
      double t1 = now_ns();
      for (int i = 0; i < N_MUT; i++)
        t.erase((uint64)(N_PRE + i) * KC);
      double t2 = now_ns();
      if (t1 - t0 < bi)
        bi = t1 - t0;
      if (t2 - t1 < be)
        be = t2 - t1;
    }
    r.st_insert = bi / N_MUT;
    r.st_erase = be / N_MUT;
  }

  r.mt_find_hit = bench_mt(N_RO, REP, [&](int th, int i) { t.find_mth(v, (uint64)((i * N_THR + th) % N_PRE) * KC); });
  r.mt_find_miss = bench_mt(N_RO, REP, [&](int th, int i) { t.find_mth(v, (uint64)((i * N_THR + th) % N_PRE) * KC + 1); });
  r.mt_update = bench_mt(N_RO, REP, [&](int th, int i) { t.update_mth((uint64)((i * N_THR + th) % N_PRE) * KC, [](uint64 &x) { x += 1; }); });
  {
    auto w = run_pair_mt(
        [&](int th, int i) { t.insert_mth((uint64)(N_PRE + th * (N_MUT / N_THR) + i) * KC, (uint64)i); },
        [&](int th, int i) { t.erase_mth((uint64)(N_PRE + th * (N_MUT / N_THR) + i) * KC); });
    r.mt_insert = w.first;
    r.mt_erase = w.second;
  }

  t.close();
  return r;
}

int main()
{
  printf("键空间：预填 %d 键（负载约 %.0f%%），find/update 各 %d 次，insert/erase 各 %d 次，多线程 %d 线程；3 遍取最小\n\n",
         N_PRE, 100.0 * N_PRE / (N_PRE * 2), N_RO, N_MUT, N_THR);

  // 预热一遍（页落定/分支预热）
  { alloc_t w; w.init(1024); for (int i = 0; i < 1024; i++) w.insert(i * KC, i); w.clear(); }
  { exp_t w; w.init(64, 1024, 512); for (int i = 0; i < 512; i++) w.insert(i * KC, i); w.close(); }

  Result ra = bench_alloc();
  Result re = bench_exp();

  printf("%-22s %16s %16s %13s\n", "操作", "hashmap_alloc", "expand(堆)", "expand/alloc");
  struct Row
  {
    const char *name;
    double a, e;
  };
  Row rows[] = {
      {"单线程 find 命中", ra.st_find_hit, re.st_find_hit},
      {"单线程 find 未命中", ra.st_find_miss, re.st_find_miss},
      {"单线程 insert", ra.st_insert, re.st_insert},
      {"单线程 erase", ra.st_erase, re.st_erase},
      {"单线程 update", ra.st_update, re.st_update},
      {"4线程 find 命中", ra.mt_find_hit, re.mt_find_hit},
      {"4线程 find 未命中", ra.mt_find_miss, re.mt_find_miss},
      {"4线程 insert", ra.mt_insert, re.mt_insert},
      {"4线程 erase", ra.mt_erase, re.mt_erase},
      {"4线程 update", ra.mt_update, re.mt_update},
  };
  for (auto &row : rows)
    printf("%-22s %12.1fns %12.1fns %11.2fx\n", row.name, row.a, row.e,
           row.a > 0 ? row.e / row.a : 0.0);
  return 0;
}
