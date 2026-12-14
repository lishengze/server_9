// vec_fixed / vec_expand 定长与动态扩容数组验证件
// 覆盖：两容器全接口单线程功能（含共享内存版挂接/参数负例/版本轮询/空洞
//       复用/顶位回退/迭代器）、多线程并发（多写追加恰一次、写读混压防
//       撕裂、增删翻搅账目对平、单槽四角色锤击、clear 并发）、vec_expand
//       多次内存扩展（计数供给器≥5 次、失败供给器可重试、错位供给器拒收、
//       并发扩展中读者持续读）、单线程与多线程各读写接口的逐接口延时
// 编译（在仓库外干净目录执行，避免 build 缓存编旧树）：
//   g++ -std=c++17 -O2 -g -Wall -Wextra -Wshadow -I<repo>/include
//       vec_check.cpp <repo>/src/mutils.cpp <repo>/src/comm_errno.cpp
//       -o vec_check -pthread
// 环境变量 SCALE（默认 1.0）等比缩放并发/延时场景规模，供消毒剂小规模运行
#include "vec_expand.h"
#include "vec_fixed.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <sched.h>
#include <thread>
#include <type_traits>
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
  return r < 100 ? 100 : r;
}

static int64 now_ns()
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
static inline void spin_pause()
{
  CPU_PAUSE();
  std::this_thread::yield();
}
static void pin(int cpu)
{
  cpu_set_t s;
  CPU_ZERO(&s);
  CPU_SET(cpu, &s);
  (void)sched_setaffinity(0, sizeof(s), &s);
}
static void unpin()
{
  cpu_set_t s;
  CPU_ZERO(&s);
  for (int32 i = 0; i < 64; ++i)
    CPU_SET(i, &s);
  (void)sched_setaffinity(0, sizeof(s), &s);
}

// 两容器 init 形状不同：fixed 一个参（定容），expand 两个参（初始容量+增量
// 封顶）——模板场景统一走本适配（item_t 完整定义在后，此处只需前置声明）
struct item_t;
template <typename V>
static int32 vec_init(V &v, int32 num)
{
  if constexpr (std::is_same<V, vec_fixed<item_t>>::value)
    return v.init(num);
  else
    return v.init(num, num);
}

// ---------- 测试项：32 字节 POD（key=写者号，val=值，slot=槽位自证）----------
// 头内布局：key@0 val@8 slot@12 crc@16 magic@20 pad@24
struct item_t
{
  int64 key;
  int32 val;
  int32 slot;
  uint32_t crc;
  int32 magic;
  int64 pad;
};
static_assert(sizeof(item_t) == 32, "item_t must be 32 bytes");
static const int32 MAGIC = (int32)0x5EC7A11C;

static uint32_t crc_of(int32 val, int32 slot)
{
  uint32_t h = 2166136261u;
  const unsigned char *b;
  b = (const unsigned char *)&val;
  for (int i = 0; i < 4; ++i)
  {
    h ^= b[i];
    h *= 16777619u;
  }
  b = (const unsigned char *)&slot;
  for (int i = 0; i < 4; ++i)
  {
    h ^= b[i];
    h *= 16777619u;
  }
  int32 mg = MAGIC;
  b = (const unsigned char *)&mg;
  for (int i = 0; i < 4; ++i)
  {
    h ^= b[i];
    h *= 16777619u;
  }
  return h;
}
static void enc(item_t &it, int64 key, int32 val, int32 slot)
{
  it.key = key;
  it.val = val;
  it.slot = slot;
  it.crc = 0;
  it.magic = MAGIC;
  it.pad = 0;
  it.crc = crc_of(val, slot);
}
static bool vfy(const item_t &it) // 内在自洽（crc 与 val/slot/魔数对账）
{
  if (it.magic != MAGIC)
    return false;
  return it.crc == crc_of(it.val, it.slot);
}
static bool vfy_full(const item_t &it, int64 key, int32 val, int32 slot)
{
  return vfy(it) && it.key == key && it.val == val && it.slot == slot;
}
// update 场景的就地改：改 val 同步重算 crc（保持内在自洽）
static void set_val(item_t &d, int32 nv)
{
  d.val = nv;
  d.crc = crc_of(nv, d.slot);
}

// ---------- 恰好一次核对账本 ----------
struct verifier_t
{
  int32 nwr = 0;
  int32 per = 0;
  std::unique_ptr<std::atomic<int32>[]> hits;
  verifier_t(int32 w, int32 p) : nwr(w), per(p), hits(new std::atomic<int32>[(size_t)w * (size_t)p])
  {
    for (size_t i = 0; i < (size_t)w * (size_t)p; ++i)
      hits[i].store(0, std::memory_order_relaxed);
  }
  int64 bad() const
  {
    int64 n = 0;
    for (size_t i = 0; i < (size_t)nwr * (size_t)per; ++i)
      if (hits[i].load(std::memory_order_relaxed) != 1)
        ++n;
    return n;
  }
  int64 total() const
  {
    int64 t = 0;
    for (size_t i = 0; i < (size_t)nwr * (size_t)per; ++i)
      t += hits[i].load(std::memory_order_relaxed);
    return t;
  }
};

// ---------- 延时统计 ----------
struct lat_row_t
{
  const char *tag = NULL;
  std::vector<int64> s;
};
static void lat_report(const char *title, std::vector<lat_row_t> &rows)
{
  printf("%s\n", title);
  printf("  %-22s %-8s %-9s %-9s %-9s %-9s\n", "接口", "条数", "avg", "p50", "p99", "max");
  for (auto &r : rows)
  {
    if (r.s.empty())
      continue;
    std::vector<int64> t(r.s);
    std::sort(t.begin(), t.end());
    double sum = 0;
    for (int64 x : r.s)
      sum += (double)x;
    size_t n = t.size();
    printf("  %-22s %-8zu %-9.1f %-9.1f %-9.1f %-9.1f ns\n", r.tag, n, sum / (double)n,
           (double)t[n / 2], (double)t[n * 99 / 100], (double)t[n - 1]);
  }
}
// 逐次计时：准备工作放 prep（计时外），被测调用放 op（计时内）
template <typename P, typename F>
static void bench_run(std::vector<int64> &out, int32 n, P prep, F op)
{
  out.resize((size_t)n);
  for (int32 i = 0; i < n; ++i)
  {
    prep(i);
    int64 t0 = now_ns();
    op(i);
    out[(size_t)i] = now_ns() - t0;
  }
}
// 多线程延时汇总：同名行跨线程合并
static std::mutex g_lat_mtx;
static std::vector<lat_row_t> g_lat_rows;
static void lat_rows_push(const char *tag, std::vector<int64> &s)
{
  std::lock_guard<std::mutex> g(g_lat_mtx);
  for (auto &r : g_lat_rows)
  {
    if (strcmp(r.tag, tag) == 0)
    {
      r.s.insert(r.s.end(), s.begin(), s.end());
      return;
    }
  }
  lat_row_t r;
  r.tag = tag;
  r.s = std::move(s);
  g_lat_rows.push_back(std::move(r));
}

// 简易确定性随机（线程内自用，无锁）
static inline uint32_t rnd_next(uint32_t &s)
{
  s = s * 1664525u + 1013904223u;
  return s >> 8;
}

// ---------- vec_fixed 单线程功能 ----------
static void vf_basic()
{
  using vf = vec_fixed<item_t>;
  vf v;
  CHECK(!v.is_inited(), "vf fresh not inited");
  CHECK(v.size() == 0 && v.readable_num() == 0 && v.max_index() == -1, "vf fresh queries");
  CHECK(vf::need_data_size(16) == 16 * vf::need_data_size(1), "vf need_data_size");
  CHECK(vf::data_align() >= 8, "vf data_align >= 8");
  CHECK(v.init(0) == LBERR_ARGV_WRONG, "vf init 0");
  CHECK(v.init(-3) == LBERR_ARGV_WRONG, "vf init negative");

  CHECK(v.init(16) == 0, "vf init 16");
  CHECK(v.is_inited() && v.size() == 16 && v.readable_num() == 0 && v.max_index() == -1,
        "vf inited state");
  item_t a{}, b{};
  item_t *p = NULL;
  CHECK(v.read(b, 0) == LBERR_OBJ_NOT_HAVE, "vf read empty slot");
  CHECK(v.read(b, -1) == LBERR_ARGV_WRONG && v.read(b, 16) == LBERR_ARGV_WRONG, "vf read range");
  CHECK(v.write(a, 16) == LBERR_ARGV_WRONG && v.write(a, -1) == LBERR_ARGV_WRONG, "vf write range");
  CHECK(v.remove(0) == false, "vf remove empty");
  CHECK(v.get(p, 0) == LBERR_OBJ_NOT_HAVE, "vf get empty");

  // 首写/读回/覆写/版本轮询
  enc(a, 1, 100, 0);
  CHECK(v.write(a, 0) == 0, "vf write first");
  CHECK(v.readable_num() == 1 && v.max_index() == 0, "vf counts after first write");
  CHECK(v.read(b, 0) == 0 && vfy_full(b, 1, 100, 0), "vf read back");
  int64 ver = 0;
  CHECK(v.read_ver(b, 0, ver) == 1 && ver == 1, "vf read_ver new");
  CHECK(v.read_ver(b, 0, ver) == 0 && ver == 1, "vf read_ver no change");
  enc(a, 1, 101, 0);
  CHECK(v.write(a, 0) == 0, "vf overwrite");
  CHECK(v.read_ver(b, 0, ver) == 1 && ver == 2, "vf version bumped to 2");

  // get/get_ver 零拷贝
  CHECK(v.get(p, 0) == 0 && p != NULL && vfy_full(*p, 1, 101, 0), "vf get");
  CHECK(v.get(p, 5) == LBERR_OBJ_NOT_HAVE, "vf get empty slot");
  int64 gver = 0;
  CHECK(v.get_ver(p, 0, gver) == 1 && gver == 2, "vf get_ver new");
  CHECK(v.get_ver(p, 0, gver) == 0, "vf get_ver no change");

  // update：空槽拒、就地改字段后发版
  CHECK(v.update(3, [](item_t &d) { set_val(d, 7); }) == LBERR_OBJ_NOT_HAVE, "vf update empty");
  CHECK(v.update(0, [](item_t &d) { set_val(d, 205); }) == 0, "vf update ok");
  CHECK(v.read(b, 0) == 0 && vfy_full(b, 1, 205, 0), "vf update published");
  CHECK(v.read_ver(b, 0, ver) == 1 && ver == 3, "vf update bumps version");

  // remove 两种 + 幂等 + 原值拷出
  CHECK(v.remove(0) == true && v.readable_num() == 0, "vf remove ok");
  CHECK(v.read(b, 0) == LBERR_OBJ_NOT_HAVE, "vf removed slot unreadable");
  CHECK(v.remove(0) == false, "vf remove idempotent");
  enc(a, 2, 300, 0);
  CHECK(v.write(a, 0) == 0, "vf rewrite after remove");
  CHECK(v.remove(b, 0) == true && vfy_full(b, 2, 300, 0), "vf remove with value copy");

  // push_back 顺序占位 + 容量报满（fixed 定容语义）
  vf w;
  CHECK(w.init(8) == 0, "vf push init");
  int32 pos = -1;
  for (int32 i = 0; i < 8; ++i)
  {
    enc(a, 3, i, i);
    CHECK(w.push_back(a, pos) == 0 && pos == i, "vf push_back pos");
  }
  CHECK(w.readable_num() == 8 && w.max_index() == 7, "vf push full counts");
  enc(a, 3, 99, 0);
  CHECK(w.push_back(a, pos) == LBERR_OBJ_IS_FULL, "vf push full rejected");

  // 顶位删除回退 + 位号复用
  CHECK(w.remove(7) == true && w.max_index() == 6, "vf top remove retreats");
  CHECK(w.push_back(a, pos) == 0 && pos == 7, "vf push reuses retreated top");

  // 空洞复用：删中间位，insert 复用最低洞；无洞转追加（换大容量场景，
  // 小容量打满后 insert 无处追加会如实报满）
  CHECK(w.remove(2) == true, "vf hole punch");
  CHECK(w.remove(5) == true, "vf hole punch 2");
  enc(a, 4, 50, 2);
  CHECK(w.insert(a, pos) == 0 && pos == 2, "vf insert reuses lowest hole");
  enc(a, 4, 51, 5);
  CHECK(w.insert(a, pos) == 0 && pos == 5, "vf insert reuses second hole");
  enc(a, 3, 99, 0);
  CHECK(w.push_back(a, pos) == LBERR_OBJ_IS_FULL, "vf full after hole refill");
  vf w16;
  CHECK(w16.init(16) == 0, "vf append scene init");
  for (int32 i = 0; i < 8; ++i)
  {
    enc(a, 4, i, i);
    CHECK(w16.push_back(a, pos) == 0, "vf append fill");
  }
  CHECK(w16.remove(2) == true && w16.remove(5) == true, "vf append holes");
  enc(a, 4, 60, 2);
  CHECK(w16.insert(a, pos) == 0 && pos == 2, "vf append reuse hole");
  enc(a, 4, 61, 5);
  CHECK(w16.insert(a, pos) == 0 && pos == 5, "vf append reuse second hole");
  enc(a, 4, 62, 8);
  CHECK(w16.insert(a, pos) == 0 && pos == 8, "vf insert appends when no hole");
  CHECK(w16.readable_num() == 9 && w16.max_index() == 8, "vf append counts");

  // 跳格写留洞：write 高位，缺口由 insert 复用
  vf g;
  CHECK(g.init(16) == 0, "vf gap init");
  enc(a, 5, 1, 6);
  CHECK(g.write(a, 6) == 0 && g.max_index() == 6 && g.readable_num() == 1, "vf skip write");
  CHECK(g.read(b, 3) == LBERR_OBJ_NOT_HAVE, "vf gap slot free");
  enc(a, 5, 2, 3);
  CHECK(g.insert(a, pos) == 0 && pos == 0, "vf insert fills lowest gap");
  enc(a, 5, 3, 3);
  CHECK(g.insert(a, pos) == 0 && pos == 1, "vf insert fills next gap");

  // 迭代器：跳空洞、断点续遍历、边界、后置自增
  vf it;
  CHECK(it.init(16) == 0, "vf iter init");
  for (int32 i = 0; i < 8; ++i)
  {
    if (i == 3)
      continue;
    enc(a, 6, i, i);
    CHECK(it.write(a, i) == 0, "vf iter write");
  }
  {
    int32 cnt = 0;
    int32 expect = 0;
    for (vf::rd_iterator r = it.begin(); r != it.end(); ++r)
    {
      CHECK(r.pos() == expect && vfy_full(*r, 6, expect, expect), "vf iter item");
      ++cnt;
      ++expect;
      if (expect == 3)
        ++expect;
    }
    CHECK(cnt == 7, "vf iter count skips hole");
    vf::rd_iterator r2 = it.begin(5);
    CHECK(r2 != it.end() && r2.pos() == 5, "vf iter begin(from)");
    vf::rd_iterator r3 = it.begin(-1);
    CHECK(r3.pos() == 0, "vf iter begin(-1) clamps");
    CHECK(it.begin(16) == it.end(), "vf iter begin(size)==end");
    vf::rd_iterator def;
    CHECK(def != it.end(), "vf default iter");
  }
  std::vector<int32> dirty;
  CHECK(it.take_dirty(dirty) == 0 && dirty.empty(), "vf take_dirty clean");

  // close 可重入 + 重 init + 析构收摊
  it.close();
  it.close();
  CHECK(!it.is_inited(), "vf closed");
  CHECK(it.init(4) == 0 && it.size() == 4, "vf re-init after close");
  {
    vf dt;
    CHECK(dt.init(4) == 0, "vf dtor scene");
  }
}

// ---------- vec_fixed 共享内存版 ----------
static void vf_shm()
{
  using vf = vec_fixed<item_t>;
  const int32 CAP = 32;
  int64 bytes = vf::need_data_size(CAP);
  size_t total = sizeof(vec_fixed_head) + (size_t)bytes + 64;
  char *raw = (char *)std::aligned_alloc(64, (total + 63) & ~(size_t)63);
  CHECK(raw != NULL, "vf shm raw alloc");
  std::memset(raw, 0, total);
  vec_fixed_head *hd = (vec_fixed_head *)raw;
  char *slots = raw + ((sizeof(vec_fixed_head) + vf::data_align() - 1) / vf::data_align()) *
                          vf::data_align();
  item_t a{}, b{};

  // 读者挂接未立头的内存：报初始化失败
  {
    vf bad_rd;
    CHECK(bad_rd.init(hd, slots, bytes + 64, CAP, 0) == LBERR_OBJ_INIT_FAIL,
          "vf reader attach before head ready");
  }
  // 参数负例（首用前）
  vf bad;
  CHECK(bad.init(NULL, slots, bytes, CAP, 1) == LBERR_ARGV_WRONG, "vf shm null head");
  CHECK(bad.init(hd, NULL, bytes, CAP, 1) == LBERR_ARGV_WRONG, "vf shm null vec");
  CHECK(bad.init(hd, slots + 4, bytes, CAP, 1) == LBERR_ARGV_WRONG, "vf shm misaligned vec");
  CHECK(bad.init((vec_fixed_head *)(raw + 4), slots, bytes, CAP, 1) == LBERR_ARGV_WRONG,
        "vf shm misaligned head");
  CHECK(bad.init(hd, slots, bytes - 8, CAP, 1) == LBERR_ARGV_WRONG, "vf shm small region");
  CHECK(bad.init(hd, slots, bytes, 0, 1) == LBERR_ARGV_WRONG, "vf shm zero design");
  CHECK(bad.init(hd, slots, bytes, CAP, 1) == 0, "vf shm create after negatives");
  bad.close();

  // 写者首用立头
  vf w;
  CHECK(w.init(hd, slots, bytes + 64, CAP, 1) == 0, "vf shm writer first use");
  CHECK(w.is_inited() && w.size() == CAP, "vf shm writer state");
  for (int32 i = 0; i < 5; ++i)
  {
    enc(a, 7, i, i);
    CHECK(w.write(a, i) == 0, "vf shm write");
  }
  CHECK(w.readable_num() == 5, "vf shm readable");
  // 读者挂接（只读实例）：内容可见；负例须用新实例（已挂接实例再 init 静默成功）
  {
    vf r;
    CHECK(r.init(hd, slots, bytes + 64, CAP, 0) == 0, "vf shm reader attach");
    CHECK(r.readable_num() == 5, "vf shm reader sees counts");
    for (int32 i = 0; i < 5; ++i)
    {
      CHECK(r.read_mth(b, i) == 0 && vfy_full(b, 7, i, i), "vf shm reader read");
    }
    r.close();
    vf rbad;
    CHECK(rbad.init(hd, slots, bytes, 16, 0) == LBERR_ARGV_WRONG, "vf shm reader design mismatch");
  }
  // 写者 close＝销毁拆除（用户裁定，与 hashmap_expand 同语义）：立牌
  // state=2 后描述头清零——重挂见 state!=1 走首用重建（内容作废）。
  // 恢复路径的验证用崩溃模拟：close 前备份描述头（close 不动格子区），
  // 销毁后还原备份＝写者崩溃未收尾，重挂即见 state==1 走恢复
  vec_fixed_head hbak;
  memcpy(&hbak, hd, sizeof(vec_fixed_head));
  w.close();
  CHECK(atomic_load32(&hd->state) != 1, "vf shm writer close destroys head");
  memcpy(hd, &hbak, sizeof(vec_fixed_head)); // 模拟写者崩溃（未跑 close）

  // 写者重挂（恢复路径）：内容保留、计数重建
  vf w2;
  CHECK(w2.init(hd, slots, bytes + 64, CAP, 1) == 0, "vf shm writer reattach");
  CHECK(w2.readable_num() == 5 && w2.max_index() == 4, "vf shm recover counts");
  for (int32 i = 0; i < 5; ++i)
  {
    CHECK(w2.read(b, i) == 0 && vfy_full(b, 7, i, i), "vf shm recover content");
  }
  {
    // 重挂对账负例须在头部立起期间测（w2 存活）；已挂接实例再 init 静默
    // 成功——负例换新实例
    vf wbad;
    CHECK(wbad.init(hd, slots, bytes, 16, 1) == LBERR_ARGV_WRONG, "vf shm reattach mismatch");
  }
  w2.close();
  std::free(raw);
}

// ---------- vec_expand 单线程功能（含超容自动扩展/clear/reserve）----------
static void ve_basic()
{
  using ve = vec_expand<item_t>;
  CHECK(ve::need_data_size(8) == 8 * ve::need_data_size(1), "ve need_data_size");
  CHECK(ve::data_align() >= 8, "ve data_align >= 8");
  ve v;
  CHECK(!v.is_inited(), "ve fresh");
  CHECK(v.init(4, 0) == LBERR_ARGV_WRONG, "ve init zero expand");
  CHECK(v.init(4, -1) == LBERR_ARGV_WRONG, "ve init negative expand");
  CHECK(v.init(0, 8) == 0 && v.size() == 4, "ve init_num<=0 taken as 4");
  v.close();

  CHECK(v.init(8, 8) == 0, "ve init 8");
  item_t a{}, b{};
  item_t *p = NULL;
  // 单线程主干语义（与 fixed 同型）
  enc(a, 1, 100, 0);
  CHECK(v.write(a, 0) == 0 && v.readable_num() == 1 && v.max_index() == 0, "ve write first");
  CHECK(v.read(b, 0) == 0 && vfy_full(b, 1, 100, 0), "ve read back");
  int64 ver = 0;
  CHECK(v.read_ver(b, 0, ver) == 1 && ver == 1, "ve read_ver new");
  CHECK(v.read_ver(b, 0, ver) == 0, "ve read_ver no change");
  CHECK(v.get(p, 0) == 0 && p != NULL && vfy_full(*p, 1, 100, 0), "ve get");
  int64 gver = 0;
  CHECK(v.get_ver(p, 0, gver) == 1 && gver == 1, "ve get_ver new");
  CHECK(v.get_ver(p, 0, gver) == 0, "ve get_ver no change");
  CHECK(v.update(0, [](item_t &d) { set_val(d, 205); }) == 0, "ve update");
  CHECK(v.read(b, 0) == 0 && vfy_full(b, 1, 205, 0), "ve update published");
  CHECK(v.read(b, 5) == LBERR_OBJ_NOT_HAVE, "ve read empty");
  CHECK(v.read(b, -1) == LBERR_ARGV_WRONG, "ve read negative");
  CHECK(v.update(5, [](item_t &d) { (void)d; }) == LBERR_OBJ_NOT_HAVE, "ve update empty");
  CHECK(v.remove(b, 0) == true && vfy_full(b, 1, 205, 0), "ve remove with copy");
  CHECK(v.remove(0) == false, "ve remove idempotent");

  // push_back 满则自动扩展（与 fixed 报满不同）
  int32 pos = -1;
  for (int32 i = 0; i < 16; ++i)
  {
    enc(a, 3, i, i);
    CHECK(v.push_back(a, pos) == 0 && pos == i, "ve push pos");
    if (i == 7)
      CHECK(v.size() == 8, "ve capacity before growth");
  }
  CHECK(v.size() >= 16, "ve capacity grew");
  CHECK(v.readable_num() == 16 && v.max_index() == 15, "ve push counts");

  // write 超容扩展：扩到恰好盖住该位+余量，缺口留空闲（最低空格从 0 起）
  ve wg;
  CHECK(wg.init(4, 64) == 0, "ve gap-grow init");
  enc(a, 5, 1, 50);
  CHECK(wg.write(a, 50) == 0, "ve write beyond capacity grows");
  CHECK(wg.size() >= 58, "ve grew to cover pos with margin");
  CHECK(wg.readable_num() == 1 && wg.max_index() == 50, "ve gap-write counts");
  CHECK(wg.read(b, 30) == LBERR_OBJ_NOT_HAVE, "ve gap slot free");
  enc(a, 5, 2, 0);
  CHECK(wg.insert(a, pos) == 0 && pos == 0, "ve insert reuses lowest gap");
  enc(a, 5, 3, 1);
  CHECK(wg.insert(a, pos) == 0 && pos == 1, "ve insert reuses next gap");

  // 空洞复用 + 顶位回退（同 fixed 语义）
  ve h;
  CHECK(h.init(16, 16) == 0, "ve hole init");
  for (int32 i = 0; i < 16; ++i)
  {
    enc(a, 6, i, i);
    CHECK(h.push_back(a, pos) == 0, "ve hole fill");
  }
  CHECK(h.remove(2) == true && h.remove(9) == true, "ve hole punch");
  enc(a, 6, 60, 2);
  CHECK(h.insert(a, pos) == 0 && pos == 2, "ve insert lowest hole");
  enc(a, 6, 61, 9);
  CHECK(h.insert(a, pos) == 0 && pos == 9, "ve insert second hole");
  CHECK(h.remove(15) == true && h.max_index() == 14, "ve top remove retreats");
  enc(a, 6, 62, 15);
  CHECK(h.push_back(a, pos) == 0 && pos == 15, "ve push reuses top");

  // reserve：预扩直达、已够大无动作
  CHECK(h.reserve(100) == 0 && h.size() >= 100, "ve reserve grows");
  int32 sz_before = h.size();
  CHECK(h.reserve(10) == 0 && h.size() == sz_before, "ve reserve no-shrink");

  // clear：清数据保容量、版本归零（旧版本号轮询须重新对账）
  CHECK(h.clear() == 0, "ve clear");
  CHECK(h.readable_num() == 0 && h.max_index() == -1 && h.size() == sz_before, "ve cleared");
  CHECK(h.read(b, 3) == LBERR_OBJ_NOT_HAVE, "ve cleared slot free");
  enc(a, 8, 7, 3);
  CHECK(h.write(a, 3) == 0, "ve write after clear");
  int64 stale = 99;
  CHECK(h.read_ver(b, 3, stale) == 0, "ve stale version after clear returns 0");
  int64 fresh = 0;
  CHECK(h.read_ver(b, 3, fresh) == 1 && fresh == 1, "ve version restarts from 1");

  // 迭代器（含后置自增）
  enc(a, 9, 0, 0);
  CHECK(h.write(a, 0) == 0, "ve iter write");
  {
    int32 cnt = 0;
    for (auto r = h.begin(); r != h.end(); r++)
    {
      CHECK(vfy(*r), "ve iter item");
      ++cnt;
    }
    CHECK(cnt == 2, "ve iter count");
  }
  h.close();
  h.close();
  CHECK(!h.is_inited(), "ve closed");
  CHECK(h.init(4, 4) == 0, "ve re-init after close");
}

// ---------- vec_expand 计数/失败/错位供给器 ----------
static std::atomic<int32> g_nalloc{0}; // 计数供给器：累计给块次数
struct count_alloc
{
  static int64 alloc(void *&o_buf, int64 bytes, size_t align)
  {
    void *q = NULL;
    if (0 != ::posix_memalign(&q, align, (size_t)bytes))
    {
      o_buf = NULL;
      return 0;
    }
    o_buf = q;
    g_nalloc.fetch_add(1, std::memory_order_relaxed);
    return bytes;
  }
  static void release(void *buf, int64, size_t) { ::free(buf); }
};
// 失败供给器：fail_left>0 期间给不出块（结构与旧数据须完好、可重试）
static std::atomic<int32> g_fail_left{0};
struct fail_alloc
{
  static int64 alloc(void *&o_buf, int64 bytes, size_t align)
  {
    int32 left = g_fail_left.load(std::memory_order_acquire);
    while (left > 0)
    {
      if (g_fail_left.compare_exchange_weak(left, left - 1, std::memory_order_acq_rel))
      {
        o_buf = NULL;
        return 0;
      }
    }
    return count_alloc::alloc(o_buf, bytes, align);
  }
  static void release(void *buf, int64 b, size_t a) { count_alloc::release(buf, b, a); }
};
// 错位供给器：块首址偏 4 字节（对齐违约须按供给失败处理）
struct skew_alloc
{
  static int64 alloc(void *&o_buf, int64 bytes, size_t align)
  {
    void *q = NULL;
    if (0 != ::posix_memalign(&q, align, (size_t)bytes + align))
    {
      o_buf = NULL;
      return 0;
    }
    o_buf = (char *)q + 4;
    return bytes;
  }
  static void release(void *buf, int64, size_t) { ::free((char *)buf - 4); }
};

// 多次扩展：计数 ≥5、数据无损、失败可重试、错位拒收
static void ve_grow_multi()
{
  using vec_t = vec_expand<item_t, count_alloc>;
  item_t a{}, b{};

  // 多次扩展主干：小容量起步连推 1500 条
  {
    count_alloc allocator;
    vec_t v;
    g_nalloc.store(0);
    CHECK(v.init(4, 64, &allocator) == 0, "grow init");
    int32 pos = -1;
    const int32 N = 1500;
    for (int32 i = 0; i < N; ++i)
    {
      enc(a, 1, i, i);
      CHECK(v.push_back(a, pos) == 0 && pos == i, "grow push");
    }
    int32 expands = g_nalloc.load() - 1; // 首块不计
    CHECK(expands >= 5, "grow: at least 5 expansions");
    CHECK(v.size() >= N && v.readable_num() == N && v.max_index() == N - 1, "grow final counts");
    for (int32 i = 0; i < N; ++i)
    {
      CHECK(v.read(b, i) == 0 && vfy_full(b, 1, i, i), "grow content intact");
    }
    // 扩展后版本仍单调：覆写尾槽，版本只增
    int64 ver = 0;
    CHECK(v.read_ver(b, N - 1, ver) == 1, "grow ver poll");
    for (int32 k = 0; k < 5; ++k)
    {
      enc(a, 1, 5000 + k, N - 1);
      CHECK(v.write(a, N - 1) == 0, "grow rewrite");
    }
    int64 v2 = 0;
    CHECK(v.read_ver(b, N - 1, v2) == 1 && v2 > ver, "grow version monotonic");
    printf("[ve-多次扩展] 扩容 %d 次（4→%d 格），1500 条全数无损\n", expands, v.size());
    v.close();
  }

  // 失败供给器：扩展失败报供给错误、结构与旧数据完好、可重试
  {
    fail_alloc allocator;
    vec_expand<item_t, fail_alloc> v;
    g_fail_left.store(1);
    CHECK(v.init(4, 4, &allocator) == LBERR_MEM_ALLOC_FAIL, "fail alloc at init");
    g_fail_left.store(0);
    CHECK(v.init(4, 4, &allocator) == 0, "init retry ok");
    int32 pos = -1;
    for (int32 i = 0; i < 4; ++i)
    {
      enc(a, 2, i, i);
      CHECK(v.push_back(a, pos) == 0, "fail-scene fill");
    }
    g_fail_left.store(1); // 首次扩展给不出块
    enc(a, 2, 99, 4);
    CHECK(v.push_back(a, pos) == LBERR_MEM_ALLOC_FAIL, "grow failure reported");
    CHECK(v.size() == 4, "capacity unchanged after failed growth");
    for (int32 i = 0; i < 4; ++i)
    {
      CHECK(v.read(b, i) == 0 && vfy_full(b, 2, i, i), "old data intact after failure");
    }
    g_fail_left.store(0);
    CHECK(v.push_back(a, pos) == 0 && pos == 4, "retry succeeds");
    v.close();
  }

  // 错位供给器：块首址未按格子对齐 → 按供给失败处理
  {
    skew_alloc allocator;
    vec_expand<item_t, skew_alloc> v;
    CHECK(v.init(4, 4, &allocator) == LBERR_MEM_ALLOC_FAIL, "skewed block rejected");
    CHECK(!v.is_inited(), "skew leaves unbound");
  }
}

// ---------- vec_expand 共享内存版（竞技场供给器 + 重挂恢复）----------
// 状态放静态成员：vec_expand 按值拷贝供给器，成员状态会分叉导致两代块
// 重叠，静态共享账本保证所有拷贝发块同源
struct arena_alloc
{
  static char *base;
  static int64 off;
  static int64 cap;
  static int64 alloc(void *&o_buf, int64 bytes, size_t align)
  {
    int64 start = (off + (int64)align - 1) & ~((int64)align - 1);
    if (start + bytes > cap)
    {
      o_buf = NULL;
      return 0;
    }
    o_buf = base + start;
    off = start + bytes;
    return bytes;
  }
  static void release(void *, int64, size_t) {} // 共享内存语义：块归供给方，不释放
};
char *arena_alloc::base = NULL;
int64 arena_alloc::off = 0;
int64 arena_alloc::cap = 0;

static void ve_shm()
{
  using vec_t = vec_expand<item_t, arena_alloc>;
  const int32 INIT_NUM = 8;
  const int32 MAX_EXP = 32;
  size_t total = 4 << 20;
  char *raw = (char *)std::aligned_alloc(64, total);
  CHECK(raw != NULL, "ve shm arena");
  std::memset(raw, 0, total);
  arena_alloc::base = raw;
  arena_alloc::off = 0;
  arena_alloc::cap = (int64)total;
  // 描述头占竞技场开头（位置固定不搬迁）
  vec_expand_head *hd = (vec_expand_head *)(raw + arena_alloc::off);
  arena_alloc::off += sizeof(vec_expand_head);

  arena_alloc allocator;
  vec_t v;
  // 首用：块1 只装初始容量
  int64 bytes1 = vec_t::need_data_size(INIT_NUM);
  void *blk1 = NULL;
  CHECK(arena_alloc::alloc(blk1, bytes1, vec_t::data_align()) == bytes1, "ve shm blk1");
  CHECK(v.init(hd, blk1, bytes1, INIT_NUM, MAX_EXP, &allocator) == 0, "ve shm create");
  item_t a{}, b{};
  int32 pos = -1;
  for (int32 i = 0; i < 20; ++i) // 推过两次扩展（8→16→32）
  {
    enc(a, 3, i, i);
    CHECK(v.push_back(a, pos) == 0, "ve shm push");
  }
  CHECK(v.size() == 32, "ve shm grew in arena");
  // 当前块 = 竞技场最后发出的块（供给方账本：末段 [off-cur_bytes, off)）
  int64 cur_bytes = vec_t::need_data_size(32);
  char *cur_blk = arena_alloc::base + (arena_alloc::off - cur_bytes);
  // 写者 close＝销毁（与 vec_fixed 同语义：清零描述头，数据块归供给方不
  // 代还）。恢复路径用崩溃模拟：备份整个竞技场（头+两块），销毁后还原
  vec_expand_head ehbak;
  memcpy(&ehbak, hd, sizeof(vec_expand_head));
  v.close();
  CHECK(atomic_load16(&hd->state) != 1, "ve shm writer close destroys head");
  memcpy(hd, &ehbak, sizeof(vec_expand_head)); // 模拟写者崩溃（未跑 close）

  // 重挂（恢复路径）：须传供给方账上的当前块
  vec_t v2;
  CHECK(v2.init(hd, cur_blk, cur_bytes, INIT_NUM, MAX_EXP, &allocator) == 0, "ve shm reattach");
  CHECK(v2.readable_num() == 20 && v2.max_index() == 19 && v2.size() == 32, "ve shm recover");
  for (int32 i = 0; i < 20; ++i)
  {
    CHECK(v2.read(b, i) == 0 && vfy_full(b, 3, i, i), "ve shm recover content");
  }

  // 重挂负例：块大小不符（传旧块尺寸）、增量封顶不符——须在头部立起
  // 期间测（v2 存活；头被销毁后 init 走首用路径对账口径不同）；各用新
  // 实例（已挂接实例再 init 静默成功；init_num<=0 按文档折 4，不作负例）
  {
    vec_t vb;
    CHECK(vb.init(hd, cur_blk, bytes1, INIT_NUM, MAX_EXP, &allocator) == LBERR_ARGV_WRONG,
          "ve shm reattach size mismatch");
  }
  {
    vec_t vb;
    CHECK(vb.init(hd, cur_blk, cur_bytes, INIT_NUM, 16, &allocator) == LBERR_ARGV_WRONG,
          "ve shm reattach expand mismatch");
  }
  {
    vec_t vb;
    CHECK(vb.init(hd, cur_blk, cur_bytes, INIT_NUM, 0, &allocator) == LBERR_ARGV_WRONG, "ve shm zero expand");
  }
  v2.close(); // 负例测毕收尾（销毁头部，与首用对称）
  std::free(raw);
}

// ---------- 并发：多写者追加恰一次（两容器同场景）----------
template <typename V>
static void push_scene(const char *name, int32 nw, int32 per, int32 cap)
{
  printf("[%s] nw=%d per=%d cap=%d\n", name, nw, per, cap);
  V v;
  CHECK(vec_init(v, cap) == 0, "push init");
  verifier_t ver(nw, per);
  auto wr = [&](int32 wrid)
  {
    item_t a;
    int32 pos = -1;
    for (int32 s = 0; s < per; ++s)
    {
      enc(a, wrid, s, -1);
      int32 rc;
      do
      {
        rc = v.push_back_mth(a, pos);
        if (rc == LBERR_OBJ_IS_FULL)
          spin_pause();
      } while (rc == LBERR_OBJ_IS_FULL);
      CHECK(rc == 0 && pos >= 0, "push ok");
    }
  };
  std::vector<std::thread> ths;
  for (int32 i = 0; i < nw; ++i)
    ths.emplace_back(wr, i);
  for (auto &t : ths)
    t.join();
  // 收队核对：位置连续、每 (写者,序号) 恰一次（slot 戳 -1：追加时位号未知，
  // 完整性靠 crc 自洽 + key/val 恰一次核对）
  int64 total = (int64)nw * per;
  CHECK(v.readable_num() == total, "push readable exact");
  CHECK(v.max_index() == total - 1, "push max index");
  item_t b{};
  for (int64 i = 0; i < total; ++i)
  {
    CHECK(v.read(b, (int32)i) == 0 && vfy(b), "push item intact");
    ver.hits[(size_t)(uint32_t)b.key * (size_t)per + (size_t)(uint32_t)b.val].fetch_add(
        1, std::memory_order_relaxed);
  }
  CHECK(ver.bad() == 0 && ver.total() == total, "push every item exactly once");
  printf("[%s] ok，%lld 条恰一次\n", name, (long long)total);
  v.close();
}

// ---------- 并发：写读混压（防撕裂）+ 增删翻搅（账目对平）----------
template <typename V>
static void mix_scene(const char *name, int32 cap)
{
  printf("[%s] cap=%d\n", name, cap);
  V v;
  CHECK(vec_init(v, cap) == 0, "mix init");
  item_t a{}, b{};
  for (int32 i = 0; i < cap; ++i)
  {
    enc(a, 0, i, i);
    int32 pos = -1;
    CHECK(v.push_back(a, pos) == 0, "mix prefill");
  }
  CHECK(v.readable_num() == cap, "mix prefill count");

  const int32 OPS = scaled(60000);
  constexpr bool exact = std::is_same<V, vec_expand<item_t>>::value; // ve 写锁内账目精确
  std::atomic<int64> reads_ok(0), inserts(0), removes_ok(0), updates_ok(0), writes_ok(0);
  auto wthread = [&](int32 id)
  {
    uint32_t seed = (uint32_t)(id * 7919 + 13);
    item_t x;
    for (int32 k = 0; k < OPS; ++k)
    {
      int32 pos = (int32)(rnd_next(seed) % (uint32_t)cap);
      enc(x, 100 + id, k, pos);
      if (v.write_mth(x, pos) == 0)
        writes_ok.fetch_add(1, std::memory_order_relaxed);
      if (v.update_mth(pos, [k](item_t &d) { set_val(d, 900000 + k); }) == 0)
        updates_ok.fetch_add(1, std::memory_order_relaxed);
    }
  };
  auto rthread = [&](int32 id)
  {
    uint32_t seed = (uint32_t)(id * 104729 + 7);
    item_t x;
    for (int32 k = 0; k < OPS; ++k)
    {
      int32 pos = (int32)(rnd_next(seed) % (uint32_t)cap);
      if (v.read_mth(x, pos) == 0)
      {
        CHECK(vfy(x), "mix read intact"); // 撕裂读在此现形（slot 戳含 -1，只核自洽）
        reads_ok.fetch_add(1, std::memory_order_relaxed);
      }
    }
  };
  auto churn = [&](int32 id)
  {
    uint32_t seed = (uint32_t)(id * 15485863 + 3);
    item_t x;
    for (int32 k = 0; k < OPS / 4; ++k)
    {
      int32 pos = (int32)(rnd_next(seed) % (uint32_t)cap);
      if (v.remove_mth(pos))
        removes_ok.fetch_add(1, std::memory_order_relaxed);
      enc(x, 200 + id, k, -1);
      int32 ip = -1;
      if (v.insert_mth(x, ip) == 0)
        inserts.fetch_add(1, std::memory_order_relaxed);
    }
  };
  std::vector<std::thread> ths;
  for (int32 i = 0; i < 2; ++i)
    ths.emplace_back(wthread, i);
  for (int32 i = 0; i < 3; ++i)
    ths.emplace_back(rthread, i);
  ths.emplace_back(churn, 0);
  ths.emplace_back(churn, 1);
  for (auto &t : ths)
    t.join();

  // 收队静止后核对：ve 写锁内账目精确（可读数==扫描数；扫描界用实时容量
  // ——insert 无洞走 push_back 可把条目放到 cap 之外并触发扩容）；vf 的
  // n_read 文档口径即"并发近似、同槽竞争可能漂移"，漂移值只报不判，判据
  // 是每个可读项自洽（撕裂读会在 crc 上现形）
  int64 rscan = 0;
  for (int32 i = 0, scap = v.size(); i < scap; ++i)
  {
    if (v.read(b, i) == 0)
    {
      CHECK(vfy(b), "mix scan item");
      ++rscan;
    }
  }
  int64 drift = v.readable_num() - rscan;
  if constexpr (exact)
    CHECK(drift == 0, "mix counter vs scan (exact)");
  printf("[%s] ok，读 %lld、写 %lld、更新 %lld、插 %lld、删 %lld，扫描 %lld 格可读（计数漂移 %lld）\n",
         name, (long long)reads_ok.load(), (long long)writes_ok.load(),
         (long long)updates_ok.load(), (long long)inserts.load(), (long long)removes_ok.load(),
         (long long)rscan, (long long)drift);
  v.close();
}

// ---------- 并发：vec_expand 扩展中读者持续读 ----------
static void ve_grow_concurrent()
{
  using vec_t = vec_expand<item_t, count_alloc>;
  const int32 NW = 4;
  int32 per = scaled(3000);
  printf("[ve-并发扩展] nw=%d per=%d 起始容量 16\n", NW, per);
  count_alloc allocator;
  vec_t v;
  g_nalloc.store(0);
  CHECK(v.init(16, 256, &allocator) == 0, "grow-concurrent init");
  verifier_t ver(NW, per);
  std::atomic<int32> done(0);
  std::atomic<int64> reads_ok(0);
  auto wr = [&](int32 wrid)
  {
    item_t a;
    int32 pos = -1;
    for (int32 s = 0; s < per; ++s)
    {
      enc(a, wrid, s, -1);
      CHECK(v.push_back_mth(a, pos) == 0, "grow-concurrent push");
    }
    done.fetch_add(1, std::memory_order_release);
  };
  auto rd = [&]()
  {
    uint32_t seed = 991;
    item_t x;
    while (done.load(std::memory_order_acquire) < NW)
    {
      int32 bound = v.size(); // 读界走 size()：修复后原子读对原子写，消毒剂实咬这对路径
      if (bound <= 0)
      {
        spin_pause();
        continue;
      }
      int32 pos = (int32)(rnd_next(seed) % (uint32_t)bound);
      if (v.read_mth(x, pos) == 0)
      {
        CHECK(vfy(x), "grow-concurrent read intact");
        reads_ok.fetch_add(1, std::memory_order_relaxed);
      }
    }
  };
  std::vector<std::thread> ths;
  for (int32 i = 0; i < NW; ++i)
    ths.emplace_back(wr, i);
  ths.emplace_back(rd);
  ths.emplace_back(rd);
  for (auto &t : ths)
    t.join();
  int32 expands = g_nalloc.load() - 1;
  CHECK(expands >= 3, "grow-concurrent: expansions happened");
  int64 total = (int64)NW * per;
  CHECK(v.readable_num() == total && v.max_index() == total - 1, "grow-concurrent counts");
  item_t b{};
  for (int64 i = 0; i < total; ++i)
  {
    CHECK(v.read(b, (int32)i) == 0 && vfy(b), "grow-concurrent final item");
    ver.hits[(size_t)(uint32_t)b.key * (size_t)per + (size_t)(uint32_t)b.val].fetch_add(
        1, std::memory_order_relaxed);
  }
  CHECK(ver.bad() == 0, "grow-concurrent exactly once");
  printf("[ve-并发扩展] ok，扩容 %d 次（16→%d 格），并发读 %lld 次零撕裂\n", expands, v.size(),
         (long long)reads_ok.load());
  v.close();
}

static void ve_clear_concurrent()
{
  using vec_t = vec_expand<item_t>;
  printf("[ve-clear并发]\n");
  vec_t v;
  CHECK(v.init(64, 64) == 0, "clear-concurrent init");
  item_t a;
  for (int32 i = 0; i < 64; ++i)
  {
    enc(a, 1, i, i);
    int32 pos = -1;
    CHECK(v.push_back(a, pos) == 0, "clear prefill");
  }
  const int32 EXTRA = scaled(2000);
  std::atomic<int64> reads_ok(0);
  auto pusher = [&]()
  {
    item_t x;
    for (int32 k = 0; k < EXTRA; ++k)
    {
      // 推到中程由本线程清一次（与两读者并发——写端锁挡住在途读写；
      // 固定在中程保证 clear 后必有重填，不靠睡眠碰运气）
      if (k == EXTRA / 2)
        CHECK(v.clear() == 0, "clear concurrent with readers");
      enc(x, 2, k, -1);
      int32 pos = -1;
      CHECK(v.push_back_mth(x, pos) == 0, "clear-concurrent push");
    }
  };
  auto reader = [&]()
  {
    uint32_t seed = 4242;
    item_t x;
    for (int32 k = 0; k < EXTRA; ++k)
    {
      int32 bound = v.size(); // 读界走 size()：修复后原子读对原子写，消毒剂实咬这对路径
      int32 pos = (int32)(rnd_next(seed) % (uint32_t)(bound > 0 ? bound : 1));
      if (v.read_mth(x, pos) == 0)
      {
        CHECK(vfy(x), "clear-concurrent read intact");
        reads_ok.fetch_add(1, std::memory_order_relaxed);
      }
    }
  };
  std::vector<std::thread> ths;
  ths.emplace_back(pusher);
  ths.emplace_back(reader);
  ths.emplace_back(reader);
  for (auto &t : ths)
    t.join();
  // 收尾：可读数与扫描一致（锁内精确）、clear 后有重填
  item_t b{};
  int64 rscan = 0;
  for (int32 i = 0; i < v.size(); ++i)
  {
    if (v.read(b, i) == 0)
    {
      CHECK(vfy(b), "clear-concurrent scan");
      ++rscan;
    }
  }
  CHECK(v.readable_num() == rscan, "clear-concurrent accounting");
  CHECK(rscan == EXTRA - EXTRA / 2, "clear-concurrent repopulated exact half after clear");
  printf("[ve-clear并发] ok，clear 后重填 %lld 条，账目平\n", (long long)rscan);
  v.close();
}

// ---------- 并发：缓存 end() 的惯用写法 × 并发扩容（死转回归）----------
// 曾按"当时容量"对齐哨兵：end() 缓存出循环外后并发扩容，扫描尽归位读新
// 容量、哨兵持旧容量，永不相等→死转。终点改固定记号后必须正常收尾；
// 守卫计数把"若回归则挂死"转成可判定的 FAIL（合法遍历步数远低于守卫值）
static void ve_iter_cached_end()
{
  using vec_t = vec_expand<item_t>;
  printf("[ve-缓存end遍历] 并发扩容中把 end() 缓存出循环外，必须正常收尾\n");
  vec_t v;
  CHECK(v.init(16, 64) == 0, "cached-end init");
  item_t a{};
  int32 pos = -1;
  for (int32 i = 0; i < 16; ++i)
  {
    enc(a, 1, i, i);
    CHECK(v.push_back(a, pos) == 0, "cached-end prefill");
  }
  std::atomic<bool> push_done(false);
  auto pusher = [&]()
  {
    item_t x{};
    for (int32 k = 0; k < scaled(2000); ++k)
    {
      enc(x, 2, k, -1);
      int32 p = -1;
      CHECK(v.push_back_mth(x, p) == 0, "cached-end push"); // 并发扩容在此发生
    }
    push_done.store(true, std::memory_order_release);
  };
  std::thread pt(pusher);
  int32 rounds = 0;
  int64 seen = 0;
  while (!push_done.load(std::memory_order_acquire) && rounds < 2000)
  {
    auto e = v.end(); // 缓存出循环外——曾经的死转写法
    int64 guard = 0;
    for (auto it = v.begin(); it != e; ++it)
    {
      CHECK(vfy(*it), "cached-end item");
      ++seen;
      if (++guard > 10000000) // 合法遍历步数远低于此；超出即哨兵失配回归
      {
        CHECK(false, "cached-end loop runaway (sentinel mismatch regression)");
        break;
      }
    }
    ++rounds;
  }
  pt.join();
  auto e2 = v.end(); // 推送收工后再来一轮，此刻必须能收尾且哨兵恒等
  for (auto it = v.begin(); it != e2; ++it)
  {
    CHECK(vfy(*it), "cached-end final sweep");
    ++seen;
  }
  CHECK(e2 == v.end(), "cached end equal after growth");
  printf("[ve-缓存end遍历] ok，%d 轮遍历 %lld 项零死转\n", rounds, (long long)seen);
  v.close();
}

// ---------- 并发：单槽四角色锤击（vf 无锁格子协议极限）----------
static void vf_slot_stress()
{
  using vf = vec_fixed<item_t>;
  printf("[vf-单槽锤击] 写/删/插/读四角色 × %d 轮\n", scaled(40000));
  vf v;
  CHECK(v.init(4) == 0, "stress init");
  item_t a;
  enc(a, 9, 1, 0);
  CHECK(v.write(a, 0) == 0, "stress seed");
  const int32 OPS = scaled(40000);
  std::atomic<int64> ok_read(0), ok_write(0), ok_rm(0), ok_ins(0);
  auto wt = [&]()
  {
    item_t x;
    for (int32 k = 0; k < OPS; ++k)
    {
      enc(x, 9, 1000 + (k & 0xffff), 0);
      if (v.write_mth(x, 0) == 0)
        ok_write.fetch_add(1, std::memory_order_relaxed);
    }
  };
  auto rt = [&]()
  {
    item_t x;
    for (int32 k = 0; k < OPS; ++k)
    {
      if (v.read_mth(x, 0) == 0)
      {
        CHECK(vfy(x) && x.slot == 0, "stress read intact"); // 撕裂在此现形
        ok_read.fetch_add(1, std::memory_order_relaxed);
      }
    }
  };
  auto rmt = [&]()
  {
    for (int32 k = 0; k < OPS; ++k)
    {
      if (v.remove_mth(0))
        ok_rm.fetch_add(1, std::memory_order_relaxed);
    }
  };
  auto it = [&]()
  {
    item_t x;
    int32 pos = -1;
    for (int32 k = 0; k < OPS; ++k)
    {
      enc(x, 8, k, 0); // 戳 0：insert 可能落到 0..3，读侧只读 0 号格
      if (v.insert_mth(x, pos) == 0)
        ok_ins.fetch_add(1, std::memory_order_relaxed);
    }
  };
  std::vector<std::thread> ths;
  ths.emplace_back(wt);
  ths.emplace_back(rt);
  ths.emplace_back(rmt);
  ths.emplace_back(it);
  for (auto &t : ths)
    t.join();
  item_t b{};
  if (v.read(b, 0) == 0)
    CHECK(vfy(b) && b.slot == 0, "stress final slot");
  printf("[vf-单槽锤击] ok，写 %lld 读 %lld 删 %lld 插 %lld，零撕裂零错账\n",
         (long long)ok_write.load(), (long long)ok_read.load(), (long long)ok_rm.load(),
         (long long)ok_ins.load());
  v.close();
}

// ---------- 单线程逐接口延时 ----------
template <typename V>
static void lat_single(const char *name)
{
  const int32 N = 4096;
  const int32 ROUNDS = scaled(100000);
  printf("[%s-单线程延时] 预填 %d 格，逐接口 %d 次\n", name, N, ROUNDS);
  V v;
  CHECK(vec_init(v, N * 2) == 0, "lat init");
  item_t a{}, b{};
  for (int32 i = 0; i < N; ++i)
  {
    enc(a, 1, i, i);
    int32 pos = -1;
    CHECK(v.push_back(a, pos) == 0, "lat prefill");
  }
  CHECK(v.readable_num() == N, "lat prefill count");
  std::vector<int64> vers((size_t)N, 0);
  for (int32 i = 0; i < N; ++i)
  {
    int64 vv = 0;
    (void)v.read_ver(b, i, vv);
    vers[(size_t)i] = vv;
  }
  item_t *p = NULL;
  pin(2);
  std::vector<lat_row_t> rows;
  {
    lat_row_t r{"read", {}};
    bench_run(r.s, ROUNDS, [](int32) {}, [&](int32 i)
              { (void)v.read(b, i & (N - 1)); });
    rows.push_back(std::move(r));
  }
  {
    lat_row_t r{"read_ver(无换代)", {}};
    bench_run(r.s, ROUNDS, [](int32) {}, [&](int32 i)
              {
      int32 s = i & (N - 1);
      (void)v.read_ver(b, s, vers[(size_t)s]); });
    rows.push_back(std::move(r));
  }
  {
    lat_row_t r{"read_ver(换代)", {}};
    bench_run(r.s, ROUNDS,
              [&](int32 i)
              {
        int32 s = i & (N - 1);
        enc(a, 1, 900000 + i, s);
        (void)v.write(a, s); // 准备：换版本（计时外）
      },
              [&](int32 i)
              {
        int32 s = i & (N - 1);
        (void)v.read_ver(b, s, vers[(size_t)s]); });
    rows.push_back(std::move(r));
  }
  {
    lat_row_t r{"get", {}};
    bench_run(r.s, ROUNDS, [](int32) {}, [&](int32 i)
              { (void)v.get(p, i & (N - 1)); });
    rows.push_back(std::move(r));
  }
  {
    lat_row_t r{"get_ver(无换代)", {}};
    bench_run(r.s, ROUNDS, [](int32) {}, [&](int32 i)
              {
      int32 s = i & (N - 1);
      (void)v.get_ver(p, s, vers[(size_t)s]); });
    rows.push_back(std::move(r));
  }
  {
    lat_row_t r{"write(覆写)", {}};
    bench_run(r.s, ROUNDS,
              [&](int32 i)
              {
        int32 s = i & (N - 1);
        enc(a, 1, i, s);
      },
              [&](int32 i)
              { (void)v.write(a, i & (N - 1)); });
    rows.push_back(std::move(r));
  }
  {
    lat_row_t r{"update", {}};
    bench_run(r.s, ROUNDS, [](int32) {}, [&](int32 i)
              {
      int32 s = i & (N - 1);
      (void)v.update(s, [s](item_t &d) { set_val(d, 700000 + s); }); });
    rows.push_back(std::move(r));
  }
  {
    lat_row_t r{"push_back(顶位环)", {}};
    bench_run(r.s, ROUNDS,
              [&](int32)
              {
        (void)v.remove(N - 1); // 准备：删顶位让 max 回退（计时外）
        enc(a, 1, 2, N - 1);
      },
              [&](int32)
              {
        int32 pos = -1;
        (void)v.push_back(a, pos); });
    rows.push_back(std::move(r));
  }
  {
    lat_row_t r{"insert(洞复用)", {}};
    bench_run(r.s, ROUNDS,
              [&](int32 i)
              {
        int32 s = (i * 17) & (N - 2);
        (void)v.remove(s); // 准备：内部格打洞（计时外）
        enc(a, 1, 3, s);
      },
              [&](int32)
              {
        int32 pos = -1;
        (void)v.insert(a, pos); });
    rows.push_back(std::move(r));
  }
  unpin();
  lat_report("==== 单线程逐接口延时 ====", rows);
  v.close();
}

// vec_expand 专属：含扩展的 push_back 延时（摊销尖刺可见）
static void ve_lat_grow()
{
  using vec_t = vec_expand<item_t, count_alloc>;
  const int32 N = scaled(30000);
  printf("[ve-push含扩展延时] 起始 4 格连推 %d 条\n", N);
  count_alloc allocator;
  vec_t v;
  g_nalloc.store(0);
  CHECK(v.init(4, 64, &allocator) == 0, "lat-grow init");
  item_t a;
  std::vector<int64> s;
  int32 pos = -1;
  pin(2);
  bench_run(s, N, [&](int32 i)
            { enc(a, 1, i, i); },
            [&](int32)
            { (void)v.push_back(a, pos); });
  unpin();
  int32 expands = g_nalloc.load() - 1;
  std::vector<lat_row_t> rows;
  lat_row_t r{"push_back(含扩展)", {}};
  r.s = std::move(s);
  rows.push_back(std::move(r));
  lat_report("==== push_back 含扩展延时（扩展尖刺在 p99/max）====", rows);
  printf("  扩容 %d 次（4→%d 格）\n", expands, v.size());
  v.close();
}

// ---------- 多线程逐接口延时（竞争在位）----------
template <typename V>
static void lat_multi(const char *name, int32 cap)
{
  printf("[%s-多线程延时] cap=%d，2读+2写线程混压中逐接口计时\n", name, cap);
  V v;
  CHECK(vec_init(v, cap) == 0, "lat-multi init");
  item_t a;
  for (int32 i = 0; i < cap; ++i)
  {
    enc(a, 1, i, i);
    int32 pos = -1;
    CHECK(v.push_back(a, pos) == 0, "lat-multi prefill");
  }
  const int32 OPS = scaled(150000);
  g_lat_rows.clear();
  auto mk_reader = [&](int32 cpu, int32 id)
  {
    return std::thread([&, cpu, id]()
                       {
      pin(cpu);
      uint32_t seed = (uint32_t)(id * 2654435761u + 11);
      item_t x;
      std::vector<int64> s1, s2;
      s1.reserve((size_t)OPS);
      s2.reserve((size_t)OPS);
      for (int32 k = 0; k < OPS; ++k)
      {
        int32 pos = (int32)(rnd_next(seed) % (uint32_t)cap);
        int64 t0 = now_ns();
        (void)v.read_mth(x, pos);
        s1.push_back(now_ns() - t0);
        int64 vv = 0;
        t0 = now_ns();
        (void)v.read_ver_mth(x, pos, vv);
        s2.push_back(now_ns() - t0);
      }
      unpin();
      lat_rows_push("read_mth", s1);
      lat_rows_push("read_ver_mth", s2); });
  };
  auto mk_writer = [&](int32 cpu, int32 id)
  {
    return std::thread([&, cpu, id]()
                       {
      pin(cpu);
      uint32_t seed = (uint32_t)(id * 40503u + 7);
      item_t x;
      std::vector<int64> s1, s2;
      s1.reserve((size_t)OPS);
      s2.reserve((size_t)OPS);
      for (int32 k = 0; k < OPS; ++k)
      {
        int32 pos = (int32)(rnd_next(seed) % (uint32_t)cap);
        enc(x, 50 + id, k, pos);
        int64 t0 = now_ns();
        (void)v.write_mth(x, pos);
        s1.push_back(now_ns() - t0);
        t0 = now_ns();
        (void)v.update_mth(pos, [k](item_t &d) { set_val(d, 800000 + k); });
        s2.push_back(now_ns() - t0);
      }
      unpin();
      lat_rows_push("write_mth", s1);
      lat_rows_push("update_mth", s2); });
  };
  std::vector<std::thread> ths;
  ths.push_back(mk_reader(2, 1));
  ths.push_back(mk_reader(3, 2));
  ths.push_back(mk_writer(4, 1));
  ths.push_back(mk_writer(5, 2));
  for (auto &t : ths)
    t.join();
  lat_report("==== 多线程逐接口延时（4 线程混压）====", g_lat_rows);
  v.close();
}

// 多线程 push_back_mth 延时（后台读写混压在位；容量预留足免计时混入扩展）
template <typename V>
static void lat_push_multi(const char *name, int32 cap)
{
  printf("[%s-多线程push延时] 预留 %d 格 + 2 后台读写线程在位\n", name, cap);
  V v;
  CHECK(vec_init(v, cap) == 0, "lat-push init");
  item_t a;
  for (int32 i = 0; i < 1024; ++i)
  {
    enc(a, 1, i, i);
    int32 pos = -1;
    CHECK(v.push_back(a, pos) == 0, "lat-push prefill");
  }
  const int32 NPUSH = scaled(100000);
  std::atomic<bool> bg_stop(false);
  auto bg = [&]()
  {
    uint32_t seed = 777;
    item_t x;
    while (!bg_stop.load(std::memory_order_acquire))
    {
      int32 bound = v.size(); // 读界走 size()：修复后原子读对原子写，消毒剂实咬这对路径
      if (bound > 0)
      {
        int32 pos = (int32)(rnd_next(seed) % (uint32_t)bound);
        (void)v.read_mth(x, pos);
      }
      int32 pos = (int32)(rnd_next(seed) % 1024);
      enc(x, 60, 1, pos);
      (void)v.write_mth(x, pos);
    }
  };
  std::vector<std::thread> ths;
  ths.emplace_back(bg);
  ths.emplace_back(bg);
  std::vector<int64> s;
  pin(2);
  bench_run(s, NPUSH, [&](int32 i)
            { enc(a, 2, i, -1); },
            [&](int32)
            {
      int32 pos = -1;
      (void)v.push_back_mth(a, pos); });
  unpin();
  bg_stop.store(true, std::memory_order_release);
  for (auto &t : ths)
    t.join();
  std::vector<lat_row_t> rows;
  lat_row_t r{"push_back_mth", {}};
  r.s = std::move(s);
  rows.push_back(std::move(r));
  lat_report("==== 多线程 push_back_mth 延时 ====", rows);
  v.close();
}

int main(int argc, char **argv)
{
  (void)argc;
  (void)argv;
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (const char *s = std::getenv("SCALE"))
    g_scale = std::atof(s);

  printf("==== vec_fixed 单线程功能 ====\n");
  vf_basic();
  vf_shm();

  printf("\n==== vec_expand 单线程功能 ====\n");
  ve_basic();

  printf("\n==== vec_expand 多次扩展 ====\n");
  ve_grow_multi();
  ve_shm();

  printf("\n==== 并发完整性 ====\n");
  push_scene<vec_fixed<item_t>>("vf-多写追加", 4, scaled(4000), 200000);
  push_scene<vec_expand<item_t>>("ve-多写追加", 4, scaled(4000), 200000);
  mix_scene<vec_fixed<item_t>>("vf-写读翻搅", 1024);
  mix_scene<vec_expand<item_t>>("ve-写读翻搅", 1024);
  ve_grow_concurrent();
  ve_clear_concurrent();
  ve_iter_cached_end();
  vf_slot_stress();

  printf("\n==== 延时 ====\n");
  lat_single<vec_fixed<item_t>>("vf");
  lat_single<vec_expand<item_t>>("ve");
  ve_lat_grow();
  lat_multi<vec_fixed<item_t>>("vf", 8192);
  lat_multi<vec_expand<item_t>>("ve", 8192);
  lat_push_multi<vec_fixed<item_t>>("vf", 200000);
  lat_push_multi<vec_expand<item_t>>("ve", 200000);

  int32 fails = g_fail.load();
  if (fails == 0)
    printf("\nRESULT: ALL PASS\n");
  else
    printf("\nRESULT: FAIL (%d)\n", fails);
  return fails == 0 ? 0 : 1;
}
