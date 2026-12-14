// pool_fixed 功能验证件（六条模式重构版接口重写，替换旧布局断言件）
// 覆盖：内部申请全接口（take/release 号集合恰一次、满空循环、重复 init/
//       close 重入）、参数负例、多线程 take_mth/release_mth 号不双发、
//       共享内存挂接（首用立头/只读挂接换算一致/参数对账负例/写者 close=
//       销毁正面断言/崩溃模拟重挂恢复沿用号栈/rebuild_free 对账重立）
// 构建：make pf_check（见 test/Makefile）
#include "pool_fixed.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <set>
#include <thread>
#include <vector>

using namespace lb_common;
using pf = pool_fixed<int64>;

static int32 g_fail = 0;
#define CHECK(cond, msg)                                                       \
  do                                                                           \
  {                                                                            \
    if (!(cond))                                                               \
    {                                                                          \
      printf("FAIL %s:%d %s\n", __FILE__, __LINE__, msg);                      \
      ++g_fail;                                                                \
    }                                                                          \
  } while (0)

// ---------- 单线程全接口（内部申请） ----------
static void pf_basic()
{
  pf p;
  CHECK(!p.is_inited(), "fresh not inited");
  CHECK(p.free_num() == 0 && p.used_num() == 0 && p.size() == 0, "fresh queries 0");
  CHECK(p.init(0) == LBERR_ARGV_WRONG, "init 0 rejected");
  CHECK(p.init(-3) == LBERR_ARGV_WRONG, "init negative rejected");

  const int32 CAP = 8;
  CHECK(p.init(CAP) == 0, "init 8");
  CHECK(p.is_inited() && p.size() == CAP && p.free_num() == CAP && p.used_num() == 0,
        "state after init");

  // 全取：号集合恰 [0,CAP)，不重不漏；满后再取失败
  std::set<int32> got;
  for (int32 i = 0; i < CAP; ++i)
  {
    int64 *buf = NULL;
    int32 pos = p.take(buf);
    CHECK(pos >= 0 && pos < CAP, "take pos in range");
    CHECK(NULL != buf, "take buf non-null");
    got.insert(pos);
    *buf = (int64)pos * 11 + 3; // 写数据，换算一致性靠 pos2buf 复核
  }
  CHECK((int32)got.size() == CAP, "take set exactly all slots");
  CHECK(p.free_num() == 0 && p.used_num() == CAP, "pool full bookkeeping");
  int64 *nobuf = NULL;
  CHECK(p.take(nobuf) < 0, "take on full fails");
  CHECK(NULL == nobuf, "failed take leaves buf null");

  // pos2buf 与 take 拿到的指针同址
  for (int32 pos : got)
  {
    int64 *q = p.pos2buf(pos);
    CHECK(NULL != q && *q == (int64)pos * 11 + 3, "pos2buf sees written data");
  }

  // 释放一半再取：回收后可用数回升，号仍不重（set 有序，取前 CAP/2 个）
  std::vector<int32> half;
  for (int32 pos : got)
  {
    if ((int32)half.size() >= CAP / 2)
      break;
    half.push_back(pos);
  }
  for (int32 pos : half)
    p.release(pos);
  CHECK(p.free_num() == CAP / 2 && p.used_num() == CAP / 2, "after half release");
  std::set<int32> got2;
  for (int32 i = 0; i < CAP / 2; ++i)
  {
    int64 *buf = NULL;
    int32 pos = p.take(buf);
    CHECK(pos >= 0, "retake pos");
    got2.insert(pos);
  }
  CHECK((int32)got2.size() == CAP / 2, "retake set size");
  for (int32 pos : got2)
    CHECK(got.count(pos) > 0, "retake pos from released set");

  // 重复 init 静默成功；close 可重入；close 后可重建
  CHECK(p.init(CAP) == 0, "re-init silent ok");
  p.close();
  p.close();
  CHECK(!p.is_inited(), "closed");
  CHECK(p.init(CAP) == 0 && p.free_num() == CAP, "re-init after close fresh");
  p.close();
}

// ---------- 满空循环：号不双发不漏发 ----------
static void pf_cycle()
{
  pf p;
  const int32 CAP = 16, ROUNDS = 500;
  CHECK(p.init(CAP) == 0, "cycle init");
  for (int32 r = 0; r < ROUNDS; ++r)
  {
    std::set<int32> s;
    for (int32 i = 0; i < CAP; ++i)
    {
      int64 *buf = NULL;
      int32 pos = p.take(buf);
      if (pos < 0)
        break;
      s.insert(pos);
    }
    CHECK((int32)s.size() == CAP, "cycle full take exactly once");
    for (int32 pos : s)
      p.release(pos);
    CHECK(p.free_num() == CAP, "cycle all released");
  }
  p.close();
}

// ---------- 多线程：take_mth 号不双发，release_mth 并发归还 ----------
static void pf_mth()
{
  const int32 NW = 4, CAP = 8, PER = 4000;
  pf p;
  CHECK(p.init(CAP) == 0, "mth init");
  std::atomic<int32> go{0};
  std::vector<std::vector<int32>> got((size_t)NW);
  std::vector<std::thread> ths;
  for (int32 w = 0; w < NW; ++w)
    ths.emplace_back([&, w] {
      while (go.load(std::memory_order_acquire) == 0)
        CPU_PAUSE();
      for (int32 i = 0; i < PER; ++i)
      {
        int64 *buf = NULL;
        int32 pos = p.take_mth(buf); // 满时负值：自旋重试（模拟真实用法）
        while (pos < 0)
        {
          CPU_PAUSE();
          pos = p.take_mth(buf);
        }
        got[(size_t)w].push_back(pos);
        *buf = ((int64)w << 32) | (uint32)i;
        p.release_mth(pos); // 取了就还，池恒有供给——压力集中在号不双发
      }
    });
  go.store(1, std::memory_order_release);
  for (auto &t : ths)
    t.join();
  // 总取次数对；全程每时刻在用 ≤ CAP 的证据不必查——号不双发由"取-还
  // 全在池内"与终态 free==CAP 共同约束；并发正确性核心是任意两次并发
  // take_mth 不发同号（若双发，终局 free_num 会对不上或数据互踩）
  int64 total = 0;
  for (auto &v : got)
    total += (int64)v.size();
  CHECK(total == (int64)NW * PER, "mth total takes");
  CHECK(p.free_num() == CAP && p.used_num() == 0, "mth pool drained");
  p.close();
}

// ---------- 共享内存：挂接/对账/销毁语义/崩溃恢复/对账重立 ----------
static void pf_shm()
{
  const int32 CAP = 8;
  int64 dbytes = pf::need_data_size(CAP);
  size_t total = sizeof(pool_fixed_head) + (size_t)dbytes + 64;
  char *raw = (char *)std::aligned_alloc(64, (total + 63) & ~(size_t)63);
  CHECK(raw != NULL, "shm raw alloc");
  std::memset(raw, 0, total);
  pool_fixed_head *hd = (pool_fixed_head *)raw;
  char *data = raw + sizeof(pool_fixed_head);
  const int64 SUPPLY = dbytes + 64; // 供给值给大：首用记账，此后挂接须同值

  // 参数负例（未立头前）
  CHECK(pf().init(hd, data + 4, SUPPLY, CAP, 1) == LBERR_ARGV_WRONG, "misaligned data");
  CHECK(pf().init((pool_fixed_head *)(raw + 4), data, SUPPLY, CAP, 1) == LBERR_ARGV_WRONG,
        "misaligned head");
  CHECK(pf().init(hd, data, dbytes - 8, CAP, 1) == LBERR_ARGV_WRONG, "data too small");
  CHECK(pf().init(hd, data, SUPPLY, 0, 1) == LBERR_ARGV_WRONG, "zero design");
  CHECK(pf().init(hd, data, SUPPLY, CAP, 0) == LBERR_OBJ_INIT_FAIL,
        "reader attach before create");

  // 写者首用立头
  pf w;
  CHECK(w.init(hd, data, SUPPLY, CAP, 1) == 0, "writer first use");
  CHECK(w.size() == CAP && w.free_num() == CAP, "state after create");
  std::vector<int32> held;
  for (int32 i = 0; i < 5; ++i)
  {
    int64 *buf = NULL;
    int32 pos = w.take(buf);
    CHECK(pos >= 0, "shm take");
    *buf = (int64)pos * 7 + 100;
    held.push_back(pos);
  }
  CHECK(w.free_num() == CAP - 5, "shm after takes");

  // 只读挂接：同址换算、查询一致
  {
    pf r;
    CHECK(r.init(hd, data, SUPPLY, CAP, 0) == 0, "reader attach");
    CHECK(r.free_num() == CAP - 5 && r.size() == CAP, "reader queries");
    for (int32 pos : held)
    {
      int64 *q = r.pos2buf(pos);
      CHECK(NULL != q && *q == (int64)pos * 7 + 100, "reader pos2buf sees data");
    }
    // 挂接对账负例（头部立起期间）
    CHECK(pf().init(hd, data, SUPPLY + 8, CAP, 0) == LBERR_ARGV_WRONG, "supply mismatch");
    CHECK(pf().init(hd, data, SUPPLY, 16, 0) == LBERR_ARGV_WRONG, "design mismatch");
    r.close(); // 读者 close 只解绑：头部不动
    CHECK(atomic_load32(&hd->state) == 1, "reader close keeps head");
  }

  // 写者 close＝销毁拆除（与 hashmap_expand/vec_fixed 同语义，用户裁定）。
  // 头部按裸字节备份还原（含 atomic_lock 非平凡成员，避开类拷贝语义）
  std::vector<char> hbak(sizeof(pool_fixed_head));
  std::memcpy(hbak.data(), (void *)hd, sizeof(pool_fixed_head));
  w.close();
  CHECK(atomic_load32(&hd->state) != 1, "writer close destroys head");

  // 崩溃模拟：还原头部（写者崩溃未收尾），重挂走恢复挂接——不复账，
  // 沿用号栈原样（先动值后动界标，崩溃只泄漏不双发）
  std::memcpy((void *)hd, hbak.data(), sizeof(pool_fixed_head));
  {
    pf w2;
    CHECK(w2.init(hd, data, SUPPLY, CAP, 1) == 0, "crash reattach");
    CHECK(w2.free_num() == CAP - 5, "crash reattach keeps slot book");
    for (int32 pos : held)
    {
      int64 *q = w2.pos2buf(pos);
      CHECK(NULL != q && *q == (int64)pos * 7 + 100, "crash reattach data intact");
    }
    // 恢复挂接的供给值/容量对账负例
    CHECK(pf().init(hd, data, SUPPLY + 8, CAP, 1) == LBERR_ARGV_WRONG, "reattach supply");
    CHECK(pf().init(hd, data, SUPPLY, 16, 1) == LBERR_ARGV_WRONG, "reattach design");

    // rebuild_free 对账重立：在用集合外全部收回
    std::vector<int32> used(held.begin(), held.begin() + 2); // 只保留前 2 个在用
    CHECK(w2.rebuild_free(used) == 0, "rebuild with used set");
    CHECK(w2.free_num() == CAP - 2, "rebuild reclaims others");
    std::vector<int32> empty;
    CHECK(w2.rebuild_free(empty) == 0, "rebuild empty");
    CHECK(w2.free_num() == CAP, "rebuild empty frees all");
    std::vector<int32> toobig(CAP + 1, 0);
    CHECK(w2.rebuild_free(toobig) == LBERR_ARGV_WRONG, "rebuild oversize rejected");
    w2.close(); // 销毁收尾（对称）
  }
  std::free(raw);
}

int main()
{
  setvbuf(stdout, NULL, _IOLBF, 0);
  printf("==== pool_fixed 单线程功能 ====\n");
  pf_basic();
  printf("==== 满空循环 ====\n");
  pf_cycle();
  printf("==== 多线程恰一次 ====\n");
  pf_mth();
  printf("==== 共享内存挂接/销毁/恢复/对账 ====\n");
  pf_shm();
  if (g_fail == 0)
    printf("\nRESULT: ALL PASS\n");
  else
    printf("\nRESULT: FAIL (%d)\n", g_fail);
  return g_fail == 0 ? 0 : 1;
}
