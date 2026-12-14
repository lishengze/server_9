// que_seq_fixed / que_ccw_fixed 对齐后冒烟：单线程写读跨多圈 + 多线程 mth 写读
//
// 编译运行（本目录内直接 g++，绕开 cmake 缓存陷阱）：
//   g++ -std=c++17 -O2 -g -D__linux__ -D_LINUX -DLINUX -I../../include \
//       qf_fixed.cpp ../../src/mutils.cpp -o qf_fixed -lpthread && ./qf_fixed
#include "que_seq_fixed.h"
#include "que_ccw_fixed.h"
#include <cstdio>
#include <cstring>
#include <atomic>
#include <thread>
using namespace lb_common;
static int pass = 0, fail = 0;
static void rep(bool ok, const char *n) { printf("[%s] %s\n", ok ? "PASS" : "FAIL", n); ok ? pass++ : fail++; }

struct item { int64 seq; char pad[56]; };

int main() {
  { // seq_fixed: 单线程 write+pop 跨多圈
    que_seq_fixed<item> q; rep(q.init(64) == 0, "seq_fixed init(64)");
    item a{}, b{};
    long prev = 0; bool ok = true;
    for (int i = 0; i < 1000; i++) {
      a.seq = i; long p = q.write(a);
      if (p <= 0 || (i && p <= prev)) { ok = false; break; }
      prev = p;
      if (q.pop(b) <= 0 || b.seq != i) { ok = false; break; }
    }
    rep(ok, "seq_fixed 单线程 1000 条跨圈写读序号全对");
  }
  { // ccw_fixed: 单线程 write_mth+pop 跨多圈
    que_ccw_fixed<item> q; rep(q.init(64) == 0, "ccw_fixed init(64)");
    item a{}, b{}; bool ok = true;
    for (int i = 0; i < 1000; i++) {
      a.seq = i;
      if (q.write_mth(a) <= 0) { ok = false; break; }
      if (q.pop(b) <= 0 || b.seq != i) { ok = false; break; }
    }
    rep(ok, "ccw_fixed 单线程 1000 条跨圈写读序号全对");
  }
  { // 两队列多线程压力：2 写 1 pop_mth
    que_ccw_fixed<item> q; q.init(4096);
    std::atomic<long> total{0};
    auto wr = [&](int base) { item a{}; for (int i = 0; i < 50000; i++) { a.seq = base + i; if (q.write_mth(a) > 0) total++; } };
    std::thread w1(wr, 1000000), w2(wr, 5000000), rd([&] {
      item b{}; long n = 0;
      while (n < 100000) { if (q.pop_mth(&b) > 0) n++; else std::this_thread::yield(); if (total.load() >= 100000 && n >= total.load()) break; }
    });
    w1.join(); w2.join(); rd.join();
    rep(total.load() == 100000, "ccw_fixed 双写者 10 万条全写入");
  }
  printf("==== %d pass, %d fail ====\n", pass, fail);
  return fail ? 1 : 0;
}
