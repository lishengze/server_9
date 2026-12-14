// que_seq_fixed / que_ccw_fixed 定长队列验证件
// 覆盖：两队列全接口单线程功能（含共享内存版挂接/参数对账负例/精确满判/
//       复位收拾/过对齐类型）、四种读写拓扑 + 广播式多读者的数据完整性、
//       多频率并发写入的推送延时 + 单发单收参考延时；
//       ccw 专项三类并发写核心路径场景（持格慢填/读者后起收敛/挂牌排列
//       穷举——激活"预算用尽离开+后到者扫链收尾"路径并断言其收敛）
// 与 qbuf_check.cpp（变长版）同结构的姊妹件；fixed 无缝、计数器数项索引，
// 容量满判定精确（cap-1 条），断言比变长版更严
// 编译（在仓库外干净目录执行，避免 build 缓存编旧树）：
//   g++ -std=c++17 -O2 -g -Wall -Wextra -Wshadow -I<repo>/include
//       qfix_check.cpp <repo>/src/mutils.cpp <repo>/src/comm_errno.cpp
//       -o qfix_check -pthread
// 环境变量 SCALE（默认 1.0）等比缩放并发/延时场景条数，供消毒剂小规模运行
#include "que_ccw_fixed.h"
#include "que_seq_fixed.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sched.h>
#include <thread>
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

// ---------- 时刻与等待 ----------
static int64 now_ns()
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
static void wait_until_ns(int64 deadline)
{
  for (;;)
  {
    int64 left = deadline - now_ns();
    if (left <= 0)
      return;
    if (left > 300000)
      std::this_thread::sleep_for(std::chrono::nanoseconds(left - 200000));
    else
      CPU_PAUSE();
  }
}
static inline void spin_pause()
{
  CPU_PAUSE();
  std::this_thread::yield();
}

// ---------- 测试项：32 字节定长（两队列共用；过对齐变体前 32 字节同布局）----------
// 头内布局：t_ns@0 wrid@8 seq@12 crc@16 mark@20 no@24
struct msg_t
{
  int64 t_ns;
  int32 wrid;
  int32 seq;
  int32 crc;
  int32 mark;
  int64 no;
};
static_assert(sizeof(msg_t) == 32, "msg_t must be 32 bytes");

// 过对齐变体：堆模式对齐不封顶（alignof=128），共享内存须被拒（>64）
struct alignas(128) msg128_t
{
  msg_t m;
  char pad[96];
};
static_assert(sizeof(msg128_t) == 128, "msg128_t must be 128 bytes");

static uint32_t item_crc(const char *p)
{
  const unsigned char *b = (const unsigned char *)p;
  uint32_t h = 2166136261u;
  for (int32 i = 0; i < 16; ++i)
  {
    h ^= b[i];
    h *= 16777619u;
  }
  for (int32 i = 20; i < 32; ++i)
  {
    h ^= b[i];
    h *= 16777619u;
  }
  return h;
}
template <typename T>
static void tenc(T &item, int32 wrid, int32 seq, int64 t_ns)
{
  char *p = (char *)&item;
  memcpy(p + 0, &t_ns, 8);
  memcpy(p + 8, &wrid, 4);
  memcpy(p + 12, &seq, 4);
  int32 zero = 0;
  memcpy(p + 16, &zero, 4);
  int32 magic = (int32)0x5AA5C33C;
  memcpy(p + 20, &magic, 4);
  int64 no = ((int64)wrid << 32) | (uint32_t)seq;
  memcpy(p + 24, &no, 8);
  uint32_t c = item_crc(p);
  memcpy(p + 16, &c, 4);
}
// 校验：拷贝到局部缓冲，清 crc 字段后对前 32 字节核算（crc 字段按 0 参与）
template <typename T>
static bool tok2(const T &item, int32 &wrid, int32 &seq, int64 &t_ns)
{
  char buf[32];
  memcpy(buf, (const char *)&item, 32);
  memcpy(&t_ns, buf + 0, 8);
  memcpy(&wrid, buf + 8, 4);
  memcpy(&seq, buf + 12, 4);
  int32 magic = 0;
  memcpy(&magic, buf + 20, 4);
  if (magic != (int32)0x5AA5C33C)
    return false;
  int32 keep = 0;
  memcpy(&keep, buf + 16, 4);
  int32 zero = 0;
  memcpy(buf + 16, &zero, 4);
  uint32_t c = item_crc(buf);
  memcpy(buf + 16, &keep, 4);
  return (uint32_t)keep == c; // 按无符号比（有符号比碰上高位置位的校验值会误判）
}

// ---------- 恰好一次核对账本（与 qbuf_check 同型）----------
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
struct reader_stat_t
{
  int64 last_seq[16];
  int64 count = 0;
  reader_stat_t()
  {
    for (int32 i = 0; i < 16; ++i)
      last_seq[i] = -1;
  }
};
template <typename T>
static void note_item(verifier_t &v, reader_stat_t &st, const T &item)
{
  int32 wrid = 0, seq = 0;
  int64 t = 0;
  CHECK(tok2(item, wrid, seq, t), "note: bad item");
  CHECK(wrid >= 0 && wrid < v.nwr && wrid < 16, "note: wrid out of range");
  CHECK(seq >= 0 && seq < v.per, "note: seq out of range");
  CHECK((int64)seq > st.last_seq[wrid], "note: per-writer seq not increasing");
  st.last_seq[wrid] = seq;
  v.hits[(size_t)wrid * (size_t)v.per + (size_t)seq].fetch_add(1, std::memory_order_relaxed);
  ++st.count;
}
// 场景失败诊断：逐写者报缺失/重复分布
static void diag_verifier(const verifier_t &v)
{
  for (int32 w = 0; w < v.nwr; ++w)
  {
    int32 miss = 0, dup = 0;
    std::vector<int32> mseq, dseq;
    for (int32 s = 0; s < v.per; ++s)
    {
      int32 h = v.hits[(size_t)w * (size_t)v.per + (size_t)s].load(std::memory_order_relaxed);
      if (h == 0)
      {
        ++miss;
        if ((int32)mseq.size() < 8)
          mseq.push_back(s);
      }
      else if (h > 1)
      {
        dup += h - 1;
        if ((int32)dseq.size() < 8)
          dseq.push_back(s);
      }
    }
    printf("[diag] wrid=%d miss=%d dup=%d", w, miss, dup);
    if (!mseq.empty())
    {
      printf(" 首批缺失:");
      for (int32 s : mseq)
        printf(" %d", s);
    }
    if (!dseq.empty())
    {
      printf(" 首批重复:");
      for (int32 s : dseq)
        printf(" %d", s);
    }
    printf("\n");
  }
}

// ---------- 单线程功能（两类队列接口同形，整套模板化）----------
template <typename Q>
static void qfix_basic(const char *name)
{
  (void)name;
  Q q;
  CHECK(!q.is_inited(), "fresh: not inited");
  CHECK(q.get_free() == 0 && q.get_used() == 0 && q.get_size() == 0, "fresh queries 0");
  CHECK(q.get_write_pos() == 0 && q.get_read_pos() == 0 && q.get_user_data() == NULL,
        "fresh pos/userdata 0");
  int64 rp0 = 7;
  q.read_start(rp0, 0);
  CHECK(rp0 == 7, "read_start detached keeps ref");

  // need_buf_size：项数取 2 的幂×每项字节
  CHECK(Q::need_buf_size(1) > 0, "need_buf_size(1) = per-item bytes");
  CHECK(Q::need_buf_size(64) == 64 * Q::need_buf_size(1), "need_buf_size 64");
  CHECK(Q::need_buf_size(65) == 128 * Q::need_buf_size(1), "need_buf_size 65 rounds up");

  CHECK(q.init(0) == LBERR_ARGV_WRONG, "init 0 rejected");
  CHECK(q.init(-8) == LBERR_ARGV_WRONG, "init negative rejected");
  CHECK(q.init(16) == 0, "init 16 ok");
  q.close();
  CHECK(!q.is_inited(), "closed");

  CHECK(q.init(1024) == 0, "init 1024");
  CHECK(q.is_inited(), "inited");
  CHECK(q.get_size() == 1024, "size 1024");
  CHECK(q.get_free() == 1024 && q.get_used() == 0, "empty bookkeeping");
  CHECK(q.get_write_pos() == 1 && q.get_read_pos() == 1, "pos starts at 1");

  msg_t m, r;
  msg_t *d = NULL;
  CHECK(q.read_get(d) == 0 && d == NULL, "empty read_get");
  CHECK(q.pop(r) == 0, "empty pop");
  CHECK(q.pop_mth(&r) == 0, "empty pop_mth");
  int64 tp = 1;
  CHECK(q.read_get(d, tp) == 0, "empty pos read");
  CHECK(q.find_copy(r, 1) == 0, "find_copy on empty");

  // 一步写一条：位置从 1 起步
  tenc(m, 0, 0, 0);
  int64 pos = q.write(m);
  CHECK(pos == 1, "first write pos == 1");
  CHECK(q.get_used() == 1 && q.get_free() == 1023, "used 1 after write");
  CHECK(q.get_write_pos() == 2, "write pos advanced");
  CHECK(q.get_data(pos) != NULL, "get_data");

  int64 rpos = q.read_get(d);
  CHECK(rpos == 1, "read pos == write pos");
  CHECK(d == q.get_data(pos), "read ptr == get_data");
  {
    int32 wrid = 0, seq = 0;
    int64 t = 0;
    CHECK(tok2(*d, wrid, seq, t) && wrid == 0 && seq == 0, "item identity");
  }
  q.read_cmt();
  CHECK(q.get_used() == 0 && q.get_read_pos() == 2, "drained");

  // 两步写：占格直填 + 提交
  pos = q.write_get(d);
  CHECK(pos == 2, "write_get pos");
  CHECK(d != NULL, "write_get ptr");
  tenc(*d, 0, 1, 0);
  q.write_cmt(pos);
  CHECK(q.get_write_pos() == 3, "two-step committed");
  CHECK(q.pop(r) == pos, "pop pos");
  {
    int32 wrid = 0, seq = 0;
    int64 t = 0;
    CHECK(tok2(r, wrid, seq, t) && wrid == 0 && seq == 1, "two-step item");
  }

  // 位置式读 + next_pos 双版本：读者从当前读提交位起步（先定起点再写货，
  // read_start(0) 定到 wrcmt 会越过刚写的货）
  int64 rp = q.get_read_pos(); // = 3（前两件已消费）
  CHECK(rp == 3, "pos-style start at rdcmt");
  tenc(m, 0, 2, 0);
  pos = q.write(m);
  CHECK(pos == 3, "third write pos");
  rpos = q.read_get(d, rp);
  CHECK(rpos == 3, "pos-style read");
  CHECK(q.next_pos(rpos) == 4 && q.next_pos(rpos, 2) == 5, "next_pos variants");
  q.read_cmt(q.next_pos(rpos));
  CHECK(q.get_used() == 0, "pos-style drained");
  int64 rs = 0;
  q.read_start(rs, 0);
  CHECK(rs == q.get_write_pos(), "read_start(0) = wrcmt");

  // 批量读提交：写 4 条，位置式逐格读出（单参 read_get 零提交走不动游标），
  // 最后一次提交 4 格
  for (int32 i = 0; i < 4; ++i)
  {
    tenc(m, 0, 10 + i, 0);
    CHECK(q.write(m) > 0, "batch write");
  }
  int64 bp = q.get_read_pos();
  for (int32 i = 0; i < 4; ++i)
  {
    rpos = q.read_get(d, bp);
    CHECK(rpos == bp, "batch read pos");
    int32 wrid = 0, seq = 0;
    int64 t = 0;
    CHECK(tok2(*d, wrid, seq, t) && wrid == 0 && seq == 10 + i, "batch item");
    bp = q.next_pos(bp);
  }
  q.read_cmt((int32)4);
  CHECK(q.get_used() == 0 && q.read_get(d) == 0, "batch commit drained");

  // find_copy：在窗内成功、过期/越界失败
  for (int32 i = 0; i < 3; ++i)
  {
    tenc(m, 1, i, 0);
    CHECK(q.write(m) > 0, "write for find");
  }
  int64 fpos = q.get_read_pos();
  CHECK(q.find_copy(r, fpos) == 1, "find_copy in window");
  {
    int32 wrid = 0, seq = 0;
    int64 t = 0;
    CHECK(tok2(r, wrid, seq, t) && wrid == 1 && seq == 0, "find_copy content");
  }
  CHECK(q.find_copy(r, q.get_write_pos()) == 0, "find_copy beyond wrcmt");
  CHECK(q.pop(r) > 0, "pop one");
  CHECK(q.find_copy(r, fpos) == 0, "find_copy expired");
  q.pop(r);
  q.pop(r);

  // 重复 init 静默、userdata、close 可重入、重 init
  CHECK(q.init(1024) == 0, "re-init silent");
  char *ud = q.get_user_data();
  CHECK(ud != NULL, "userdata");
  memset(ud, 0x7E, 48);
  q.close();
  q.close();
  CHECK(!q.is_inited(), "closed twice safe");
  CHECK(q.init(1024) == 0, "re-init after close");
  ud = q.get_user_data();
  CHECK(ud != NULL && (unsigned char)ud[0] == 0, "new userdata zeroed");
  q.close();
}

// 变长回环（ping-pong 多圈）：style 0=单步写+单参读 1=两步写+位置式读 2=单步写+pop
// 3=批量写+批量读提交
template <typename Q>
static void qfix_wrap(const char *name, int32 style)
{
  (void)name;
  Q q;
  const int64 CAP = 1024;
  CHECK(q.init(CAP) == 0, "wrap init");
  msg_t m;
  msg_t *d = NULL;
  int64 prev = 0;
  int32 batches = (style == 3) ? 3000 : 9000;
  const int32 BATCH = 4;
  int32 idx = 0;
  int64 rp = 0;
  q.read_start(rp, 0);
  CHECK(rp == 1, "fresh start pos 1");
  int32 done = 0;
  while (done < batches)
  {
    if (style == 3)
    {
      for (int32 j = 0; j < BATCH; ++j)
      {
        tenc(m, 2, idx++, 0);
        CHECK(q.write(m) > prev, "batch write monotonic");
        prev = q.get_write_pos() - 1;
      }
      int64 bp = q.get_read_pos();
      for (int32 j = 0; j < BATCH; ++j)
      {
        CHECK(q.read_get(d, bp) == bp, "batch read pos");
        int32 wrid = 0, seq = 0;
        int64 t = 0;
        CHECK(tok2(*d, wrid, seq, t) && wrid == 2 && seq == idx - BATCH + j, "batch item");
        bp = q.next_pos(bp);
      }
      q.read_cmt((int32)BATCH);
      ++done;
      continue;
    }
    tenc(m, 2, idx, 0);
    ++idx;
    int64 pos = 0;
    if (style == 1)
    {
      pos = q.write_get(d);
      CHECK(pos > prev, "two-step monotonic");
      tenc(*d, 2, idx - 1, 0);
      q.write_cmt(pos);
    }
    else
    {
      pos = q.write(m);
      CHECK(pos > prev, "write monotonic");
    }
    prev = pos;
    int32 wrid = 0, seq = 0;
    int64 t = 0;
    if (style == 0)
    {
      CHECK(q.read_get(d) == pos, "style0 read pos");
      CHECK(tok2(*d, wrid, seq, t) && wrid == 2 && seq == idx - 1, "style0 item");
      q.read_cmt();
    }
    else if (style == 1)
    {
      CHECK(q.read_get(d, rp) == pos, "style1 read pos");
      CHECK(tok2(*d, wrid, seq, t) && wrid == 2 && seq == idx - 1, "style1 item");
      rp = q.next_pos(pos);
      q.read_cmt(rp);
    }
    else
    {
      msg_t out;
      CHECK(q.pop(out) == pos, "style2 pop pos");
      CHECK(tok2(out, wrid, seq, t) && wrid == 2 && seq == idx - 1, "style2 item");
    }
    ++done;
  }
  CHECK((int64)idx > CAP * 4, "wrapped many laps");
  CHECK(q.get_used() == 0 && q.get_free() == CAP, "wrap drained");
  q.close();
}

// 精确满判 + 半腾空复用：定长无缝、位置从 1 起步，恰好用满全部 cap 格
// （写第 cap+1 条才拒；旧使用范式文档"定长保留 1 槽可用 tnum-1"是老家族
// 说法，与现行代码不符——按实际行为断言）
template <typename Q>
static void qfix_full(const char *name)
{
  (void)name;
  Q q;
  const int64 CAP = 64;
  CHECK(q.init(CAP) == 0, "full init");
  msg_t m, r;
  tenc(m, 3, 0, 0);
  for (int32 round = 0; round < 2; ++round)
  {
    int64 cnt = 0;
    for (;;)
    {
      int64 pos = q.write(m);
      if (pos == 0)
        break;
      CHECK(pos == q.get_write_pos() - 1, "write pos chain");
      ++cnt;
    }
    CHECK(cnt == CAP, "exact capacity: all cap slots usable");
    CHECK(q.get_used() == CAP && q.get_free() == 0, "full bookkeeping");
    CHECK(q.get_used() + q.get_free() == CAP, "used+free == cap");
    // 全部弹出核对（内容同一写者同一序号——直填同件）
    int64 popped = 0;
    for (;;)
    {
      int64 pos = q.pop(r);
      if (pos == 0)
        break;
      ++popped;
      int32 wrid = 0, seq = 0;
      int64 t = 0;
      CHECK(tok2(r, wrid, seq, t) && wrid == 3, "pop content");
    }
    CHECK(popped == CAP, "drain count");
    CHECK(q.get_used() == 0, "drained");
  }

  // 半腾空再灌：读 k 条后恰好再收 k 条（定长确定性）
  int64 c1 = 0;
  for (;;)
  {
    if (q.write(m) == 0)
      break;
    ++c1;
  }
  CHECK(c1 == CAP, "refill to full");
  const int64 K = 17;
  for (int64 i = 0; i < K; ++i)
    CHECK(q.pop(r) > 0, "half drain pop");
  int64 c2 = 0;
  for (;;)
  {
    if (q.write(m) == 0)
      break;
    ++c2;
  }
  CHECK(c2 == K, "refill exactly freed count");
  for (;;)
  {
    if (q.pop(r) == 0)
      break;
  }
  CHECK(q.get_used() == 0, "final empty");
  q.close();
}

// 复位收拾：死占位清理、继续/完全重置、读侧钳位、read_start 两模式
template <typename Q>
static void qfix_reset(const char *name)
{
  (void)name;
  Q q;
  CHECK(q.init(1024) == 0, "reset init");
  msg_t m, r;
  msg_t *d = NULL;

  // 死占位：占位不提交 → 继续模式拉回 wrpos
  int64 p1 = q.write_get_mth(d);
  CHECK(p1 > 0, "reserve");
  CHECK(q.get_used() == 1, "used counts reservation");
  q.reset_wrpos(1, 0);
  CHECK(q.get_used() == 0, "continue reset clears dead slot");
  int64 p2 = q.write_get_mth(d);
  CHECK(p2 == p1, "same slot re-reserved");
  tenc(*d, 0, 5, 0);
  q.write_cmt_mth(p2);
  CHECK(q.pop(r) > 0, "post-reset item readable");
  {
    int32 wrid = 0, seq = 0;
    int64 t = 0;
    CHECK(tok2(r, wrid, seq, t) && wrid == 0 && seq == 5, "post-reset item identity");
  }
  CHECK(q.pop(r) == 0, "nothing else leaked");

  // 写几条读一条：读侧继续钳位不动、完全重置对齐写提交
  for (int32 i = 0; i < 3; ++i)
  {
    tenc(m, 1, i, 0);
    CHECK(q.write(m) > 0, "reset-scene write");
  }
  CHECK(q.read_get(d) > 0, "read one");
  q.read_cmt();
  int64 r0 = q.get_read_pos();
  q.reset_rdpos(1);
  CHECK(q.get_read_pos() == r0, "rd continue keeps pos");
  q.reset_rdpos(0);
  CHECK(q.get_read_pos() == q.get_write_pos(), "rd full reset aligns to wrcmt");
  CHECK(q.get_used() == 0, "rd full reset empties");

  // 写侧完全重置 + 读侧一起收拾（两侧同步复位约定）
  tenc(m, 2, 0, 0);
  CHECK(q.write(m) > 0, "write before wr reset");
  q.reset_wrpos(0, 0);
  q.reset_rdpos(0);
  CHECK(q.get_write_pos() == 1, "wr full reset back to 1");
  CHECK(q.get_used() == 0, "empty after wr full reset");
  CHECK(q.write(m) > 0, "usable after wr full reset");
  CHECK(q.pop(r) > 0, "readable after wr full reset");

  // read_start 两模式
  tenc(m, 3, 0, 0);
  CHECK(q.write(m) > 0, "write for read_start");
  CHECK(q.read_get(d) > 0, "read for read_start");
  q.read_cmt();
  int64 rp = 0;
  q.read_start(rp, 0);
  CHECK(rp == q.get_write_pos(), "read_start(0)");
  rp = 1;
  q.read_start(rp, 1);
  CHECK(rp == q.get_read_pos(), "read_start(1) clamps");
  rp = q.get_write_pos() + 100;
  int64 rp_in = rp;
  q.read_start(rp, 1);
  CHECK(rp == rp_in, "read_start(1) keeps ahead pos");
  q.close();
}

// 共享内存版：外部内存立队/重挂/参数对账负例/proc_flag 分身份/错挂异类型
template <typename Q>
static void qfix_shm(const char *name)
{
  (void)name;
  const int32 CAP = 64;
  int64 bytes = Q::need_buf_size(CAP);
  size_t total = sizeof(que_comm_head) + (size_t)bytes + 64;
  char *raw = (char *)std::aligned_alloc(64, (total + 63) & ~(size_t)63);
  CHECK(raw != NULL, "shm raw alloc");
  std::memset(raw, 0, total);
  que_comm_head *hd = (que_comm_head *)raw;
  char *que = raw + sizeof(que_comm_head); // 64 对齐 ≥ 项对齐要求
  msg_t m, r;

  Q w;
  CHECK(w.init(hd, que, bytes, CAP, 0, 0) == 0, "shm create");
  CHECK(w.is_inited(), "shm inited");
  CHECK(w.get_size() == CAP, "shm size");
  for (int32 i = 0; i < 5; ++i)
  {
    tenc(m, 0, i, 0);
    CHECK(w.write(m) > 0, "shm write");
  }
  int64 wpos0 = w.get_write_pos();
  char *ud = w.get_user_data();
  CHECK(ud != NULL, "shm userdata");
  memset(ud, 0x69, 48);
  w.close(); // 只解绑
  CHECK(!w.is_inited(), "shm writer detached");

  Q r1;
  CHECK(r1.init(hd, que, bytes, CAP, 1, 0) == 0, "shm reattach continue");
  CHECK(r1.get_used() == 5, "shm content preserved");
  CHECK(r1.get_read_pos() == 1, "shm rdcmt untouched");
  for (int32 i = 0; i < 5; ++i)
  {
    CHECK(r1.pop(r) > 0, "shm reattach pop");
    int32 wrid = 0, seq = 0;
    int64 t = 0;
    CHECK(tok2(r, wrid, seq, t) && wrid == 0 && seq == i, "shm item identity");
  }
  CHECK(r1.get_user_data() == ud && (unsigned char)ud[0] == 0x69, "userdata shared");
  r1.close();

  // 挂接对账负例
  Q bad;
  CHECK(bad.init(hd, que, bytes + 512, CAP, 1, 0) == LBERR_ARGV_WRONG, "mismatch que_size");
  CHECK(bad.init(hd, que, bytes, CAP * 2, 1, 0) == LBERR_ARGV_WRONG, "mismatch design_num");
  CHECK(bad.init(hd, que + 4, bytes, CAP, 1, 0) == LBERR_ARGV_WRONG, "misaligned mem_que");
  CHECK(bad.init((que_comm_head *)(raw + 8), que, bytes, CAP, 1, 0) == LBERR_ARGV_WRONG,
        "misaligned mem_head");
  CHECK(bad.init(hd, que, bytes, CAP, 1, 3) == LBERR_ARGV_WRONG, "bad proc_flag");
  CHECK(bad.init(NULL, que, bytes, CAP, 1, 0) == LBERR_ARGV_WRONG, "null head");
  CHECK(bad.init(hd, que, bytes, 0, 1, 0) == LBERR_ARGV_WRONG, "zero design_num");
  CHECK(bad.init(hd, que, bytes, CAP, 1, 0) == 0, "retry after failures ok");
  bad.close();

  // 错挂异类型：项大小不同的队列挂同一头必须拒（静默错位读写防护）
  que_seq_fixed<int64_t> wrong_type;
  CHECK(wrong_type.init(hd, que, bytes, CAP, 1, 0) == LBERR_ARGV_WRONG,
        "wrong item type attach rejected");

  // proc_flag=1（单写进程）/2（读进程，头部已立起即刻成功）
  Q pw;
  CHECK(pw.init(hd, que, bytes, CAP, 1, 1) == 0, "attach proc_flag=1");
  tenc(m, 9, 0, 0);
  CHECK(pw.write(m) > 0, "proc1 write");
  pw.close();
  Q pr;
  CHECK(pr.init(hd, que, bytes, CAP, 1, 2) == 0, "attach reader proc");
  CHECK(pr.pop(r) > 0, "reader proc pops");
  CHECK(pr.init(hd, que, bytes, CAP, 1, 2) == 0, "already-inited silent ok");
  pr.close();
  Q pr2;
  CHECK(pr2.init(hd, que, bytes + 512, CAP, 1, 2) == LBERR_NOT_SUPPORT,
        "reader proc mismatch rejected");
  CHECK(pr2.init(hd, que, bytes, CAP, 1, 2) == 0, "reader retry ok");
  pr2.close();

  // 完全重置重挂：内容作废、可复用
  Q w2;
  CHECK(w2.init(hd, que, bytes, CAP, 1, 0) == 0, "attach before hard reset");
  tenc(m, 0, 99, 0);
  CHECK(w2.write(m) > 0, "write before hard reset");
  w2.close();
  Q w3;
  CHECK(w3.init(hd, que, bytes, CAP, 0, 0) == 0, "reattach is_continue=0");
  CHECK(w3.get_used() == 0, "hard reset discards");
  CHECK(w3.get_write_pos() == 1, "hard reset counters back to 1");
  tenc(m, 7, 0, 0);
  CHECK(w3.write(m) > 0 && w3.pop(r) > 0, "usable after hard reset");
  w3.close();
  CHECK(wpos0 == 6, "write pos bookkeeping sanity");
  std::free(raw);
}

// ---------- 并发拓扑 ----------
template <typename Q>
static void qfix_writer(Q *q, int32 wrid, int32 per, bool twostep, std::atomic<int32> *done)
{
  msg_t m;
  for (int32 s = 0; s < per; ++s)
  {
    tenc(m, wrid, s, 0);
    if (twostep)
    {
      for (;;)
      {
        msg_t *d = NULL;
        int64 pos = q->write_get_mth(d);
        if (pos == 0)
        {
          spin_pause();
          continue;
        }
        CHECK(pos > 0, "writer two-step pos");
        memcpy(d, &m, sizeof(msg_t));
        q->write_cmt_mth(pos);
        break;
      }
    }
    else
    {
      for (;;)
      {
        int64 pos = q->write_mth(m);
        if (pos == 0)
        {
          spin_pause();
          continue;
        }
        CHECK(pos > 0, "writer one-step pos");
        break;
      }
    }
  }
  done->fetch_add(1, std::memory_order_release);
}

// 单读者：read_get + 单参 read_cmt
template <typename Q>
static void qfix_reader_single(Q *q, int32 nw, std::atomic<int32> *done, verifier_t *v)
{
  reader_stat_t st;
  for (;;)
  {
    msg_t *d = NULL;
    int64 pos = q->read_get(d);
    if (pos > 0)
    {
      note_item(*v, st, *d);
      q->read_cmt();
      continue;
    }
    if (done->load(std::memory_order_acquire) == nw)
    {
      pos = q->read_get(d);
      if (pos == 0)
        break;
      note_item(*v, st, *d);
      q->read_cmt();
      continue;
    }
    spin_pause();
  }
}

// 多读者：pop_mth 抢格（两 fixed 队列都自带，rdpos CAS 分工 + 按序推 rdcmt）
template <typename Q>
static void qfix_reader_pop(Q *q, int32 nw, std::atomic<int32> *done, verifier_t *v)
{
  reader_stat_t st;
  msg_t m;
  for (;;)
  {
    int64 pos = q->pop_mth(&m);
    if (pos > 0)
    {
      note_item(*v, st, m);
      continue;
    }
    if (done->load(std::memory_order_acquire) == nw)
    {
      pos = q->pop_mth(&m);
      if (pos == 0)
        break;
      note_item(*v, st, m);
      continue;
    }
    spin_pause();
  }
}

// 广播式多读者：独立游标 + 第三方取最小值提交（与 qbuf_check 同配方）
template <typename Q>
static void qfix_broadcast_reader(Q *q, std::atomic<int64> *mycur, std::atomic<int64> *endpos,
                                  int32 per, std::atomic<int32> *rdone)
{
  int64 pos = 1; // 主线程已在起写者前定位起点
  int64 count = 0;
  for (;;)
  {
    if (pos >= endpos->load(std::memory_order_acquire))
      break;
    msg_t *d = NULL;
    int64 p = q->read_get(d, pos);
    if (p == 0)
    {
      spin_pause();
      continue;
    }
    int32 wrid = 0, seq = 0;
    int64 t = 0;
    CHECK(tok2(*d, wrid, seq, t) && wrid == 0, "bcast head");
    CHECK(seq == count, "bcast: full stream in order");
    ++count;
    pos = q->next_pos(p);
    mycur->store(pos, std::memory_order_release);
  }
  CHECK(count == per, "bcast: reader saw every item");
  rdone->fetch_add(1, std::memory_order_release);
}
template <typename Q>
static void qfix_broadcast_coord(Q *q, std::atomic<int64> *cursors, int32 nr,
                                 std::atomic<int32> *rdone)
{
  for (;;)
  {
    int64 m = cursors[0].load(std::memory_order_acquire);
    for (int32 i = 1; i < nr; ++i)
    {
      int64 c = cursors[i].load(std::memory_order_acquire);
      if (c < m)
        m = c;
    }
    if (m > q->get_read_pos())
      q->read_cmt_mth(m);
    if (rdone->load(std::memory_order_acquire) == nr &&
        q->get_read_pos() == q->get_write_pos())
      break;
    spin_pause();
  }
}

template <typename Q>
static void qfix_scene(const char *name, int32 nw, int32 nr, int32 per, int64 cap, int32 scene,
                       bool reader_pop)
{
  printf("[%s] nw=%d nr=%d per=%d cap=%lld\n", name, nw, nr, per, (long long)cap);
  Q q;
  CHECK(q.init(cap) == 0, "scene init");
  verifier_t v(nw, per);
  std::atomic<int32> done(0);
  std::vector<std::thread> ths;
  int64 t0 = now_ns();
  for (int32 i = 0; i < nw; ++i)
  {
    bool twostep = (scene == 1) || (scene == 2 && (i % 2 == 1));
    ths.emplace_back(qfix_writer<Q>, &q, i, per, twostep, &done);
  }
  // 单读者默认 read_get+read_cmt，标 pop 或多读者走 pop_mth 抢格
  if (nr == 1 && !reader_pop)
  {
    ths.emplace_back(qfix_reader_single<Q>, &q, nw, &done, &v);
  }
  else
  {
    for (int32 i = 0; i < nr; ++i)
      ths.emplace_back(qfix_reader_pop<Q>, &q, nw, &done, &v);
  }
  for (auto &t : ths)
    t.join();
  double ms = (double)(now_ns() - t0) / 1e6;
  if (v.bad() != 0 || v.total() != (int64)nw * per)
    diag_verifier(v);
  CHECK(v.bad() == 0, "scene: every item exactly once");
  CHECK(v.total() == (int64)nw * per, "scene: total count");
  CHECK(q.get_used() == 0, "scene: queue drained");
  q.close();
  printf("[%s] ok, %.1f ms, %lld items\n", name, ms, (long long)v.total());
}

template <typename Q>
static void qfix_broadcast_scene(const char *name, int32 nr, int32 per)
{
  printf("[%s] nw=1 nr=%d per=%d 模式=广播(独立游标+最小值提交)\n", name, nr, per);
  Q q;
  CHECK(q.init(65536) == 0, "bcast init");
  std::atomic<int32> wdone(0);
  std::atomic<int32> rdone(0);
  std::atomic<int64> endpos(INT64_MAX);
  std::unique_ptr<std::atomic<int64>[]> cursors(new std::atomic<int64>[(size_t)nr]);
  int64 start = 1;
  q.read_start(start, 0);
  CHECK(start == 1, "bcast start pos 1");
  for (int32 i = 0; i < nr; ++i)
    cursors[i].store(start, std::memory_order_release);
  std::vector<std::thread> ths;
  ths.emplace_back(qfix_writer<Q>, &q, 0, per, true, &wdone);
  for (int32 i = 0; i < nr; ++i)
    ths.emplace_back(qfix_broadcast_reader<Q>, &q, &cursors[i], &endpos, per, &rdone);
  std::thread coord(qfix_broadcast_coord<Q>, &q, cursors.get(), nr, &rdone);
  ths[0].join();
  endpos.store(q.get_write_pos(), std::memory_order_release);
  for (size_t i = 1; i < ths.size(); ++i)
    ths[i].join();
  coord.join();
  CHECK(q.get_used() == 0, "bcast: queue drained");
  CHECK(q.get_read_pos() == q.get_write_pos(), "bcast: watermark reached head");
  q.close();
  printf("[%s] ok，每位读者全量 %d 条逐位核对\n", name, per);
}

// ---------- ccw 专项：并发写核心路径（2026-11-16 补，三类场景） ----------

// 持格慢填写者：wrid==0 且 twostep 时在占格与挂牌之间持格 hold_us 微秒
// （模拟拿格后填大事件/被调度出去的真实形态——mthread 事件队列正是此形态），
// 拖住提交链制造深洞，逼快写者走"预算用尽离开"；其余写者按 twostep 常规写
template <typename Q>
static void qfix_writer_hold(Q *q, int32 wrid, int32 per, bool twostep, int32 hold_us,
                             std::atomic<int32> *done)
{
  msg_t m;
  for (int32 s = 0; s < per; ++s)
  {
    tenc(m, wrid, s, 0);
    for (;;)
    {
      if (twostep)
      {
        msg_t *d = NULL;
        int64 pos = q->write_get_mth(d);
        if (pos == 0)
        {
          spin_pause();
          continue;
        }
        memcpy(d, &m, sizeof(msg_t));
        if (wrid == 0 && hold_us > 0 && (s % 10) == 5)
          std::this_thread::sleep_for(std::chrono::microseconds(hold_us));
        q->write_cmt_mth(pos);
        break;
      }
      else
      {
        int64 pos = q->write_mth(m);
        if (pos != 0)
          break;
        spin_pause();
      }
    }
  }
  done->fetch_add(1, std::memory_order_release);
}

// 持格慢填场景：写者 0 两步持格 200us（每 10 条一次），写者 1..3 一步快写，
// 1 个 pop 读者。确定性激活 check_write_cmt 的"预算用尽离开 + 后到者扫链
// 收尾"路径——2026-11-16 插桩实测：同规模紧密循环仅触发离开 15~68 次
// （概率性、随机器波动），本配方 8000 条触发 5000+ 次、单次扫链收 300+
// 格，密度高两个数量级且每次必触发
template <typename Q>
static void qfix_holdwrite(const char *name)
{
  const int32 NW = 4, PER = 1000; // 慢写者 100 次持格 x 200us = 20ms
  const int64 CAP = 8192;         // 总条数 4000 < 容量（读者在场，防满队干扰主路径）
  printf("[%s] 慢填写者持格200us + 3快写者 + 1 pop读者\n", name);
  Q q;
  CHECK(q.init(CAP) == 0, "holdwrite init");
  verifier_t v(NW, PER);
  std::atomic<int32> done(0);
  std::vector<std::thread> ths;
  for (int32 i = 0; i < NW; ++i)
    ths.emplace_back(qfix_writer_hold<Q>, &q, i, PER, i == 0, 200, &done);
  ths.emplace_back(qfix_reader_pop<Q>, &q, NW, &done, &v);
  for (auto &t : ths)
    t.join();
  if (v.bad() != 0 || v.total() != (int64)NW * PER)
    diag_verifier(v);
  CHECK(v.bad() == 0, "holdwrite: every item exactly once");
  CHECK(v.total() == (int64)NW * PER, "holdwrite: total count");
  CHECK(q.get_used() == 0, "holdwrite: queue drained");
  q.close();
  printf("[%s] ok, %lld items\n", name, (long long)v.total());
}

// 读者后起收敛：全部写者结束后才起读者，直接断言"滞留项不依赖读者推动也
// 收敛"——写者全 join 后 wrcmt 必已追平 wrpos（get_used()==总条数），即
// 离开的项已由最后的挂牌者扫链收尾。之后读者排空核对恰好一次。
// 【坑】容量必须大于总条数：读者不在场时写满即写者死等（2026-11-16 实测
// 踩过——不是库 bug，是场景设计约束）
template <typename Q>
static void qfix_late_reader(const char *name)
{
  const int32 NW = 4, PER = 500;
  const int64 CAP = 65536; // > 总条数 2000（读者后起防满队）
  printf("[%s] 慢填+混合两步写者写完后才起读者，断言收敛\n", name);
  Q q;
  CHECK(q.init(CAP) == 0, "late_reader init");
  verifier_t v(NW, PER);
  std::atomic<int32> done(0);
  std::vector<std::thread> ths;
  for (int32 i = 0; i < NW; ++i)
    ths.emplace_back(qfix_writer_hold<Q>, &q, i, PER, true, i == 0 ? 500 : 0, &done);
  for (auto &t : ths)
    t.join();
  CHECK(q.get_used() == (int64)NW * PER, "late: writers done => wrcmt caught up (no reader needed)");
  CHECK(q.get_write_pos() == (int64)NW * PER + 1, "late: write pos == total+1");
  ths.clear();
  ths.emplace_back(qfix_reader_pop<Q>, &q, NW, &done, &v);
  ths[0].join();
  if (v.bad() != 0 || v.total() != (int64)NW * PER)
    diag_verifier(v);
  CHECK(v.bad() == 0, "late: every item exactly once");
  CHECK(v.total() == (int64)NW * PER, "late: total count");
  CHECK(q.get_used() == 0, "late: queue drained");
  q.close();
  printf("[%s] ok, %lld items\n", name, (long long)v.total());
}

// 挂牌排列穷举（ccw 专属；seq 顺序提交要求按序挂牌，乱序会死等卡死——
// 正是两队列的语义差异点，故只对 ccwf 跑）：同一写线程占三格后按 6 种
// 排列挂牌。write_cmt_mth = 挂牌+检查一体：挂牌时若前面有洞（更靠前的格
// 未挂牌），检查自旋耗尽离开，由排列中更靠前的挂牌者收尾扫链一次收齐。
// 断言无论挂牌顺序，最终 wrcmt 全收、数据按位置序恰好一次——这是并发下
// "扫链快照过期由二次检查兜底"的状态机基底（精确并发交错重演需库内插桩，
// 2026-11-16 已在实验件验证 13 项断言全过，不入正式测试）
static void qfix_perm_ccw(const char *name)
{
  printf("[%s] 三格挂牌顺序 6 种排列穷举\n", name);
  const int32 perms[6][3] = {{1, 2, 3}, {1, 3, 2}, {2, 1, 3}, {2, 3, 1}, {3, 1, 2}, {3, 2, 1}};
  for (int32 pi = 0; pi < 6; ++pi)
  {
    que_ccw_fixed<msg_t> q;
    CHECK(q.init(16) == 0, "perm init");
    msg_t *d[3] = {NULL, NULL, NULL};
    int64 pos[3] = {0, 0, 0};
    for (int32 j = 0; j < 3; ++j)
    {
      pos[j] = q.write_get_mth(d[j]);
      CHECK(pos[j] == j + 1, "perm reserve order");
      tenc(*d[j], j, 0, 0); // 格 j+1 的数据 wrid=j：位置序可核对
    }
    CHECK(q.get_used() == 3, "perm: 3 in flight");
    for (int32 i = 0; i < 3; ++i)
      q.write_cmt_mth(pos[perms[pi][i] - 1]); // 按排列挂牌（含检查）
    CHECK(q.get_write_pos() == 4, "perm: all committed regardless of publish order");
    CHECK(q.get_used() == 3, "perm: used == 3");
    msg_t r;
    for (int32 j = 0; j < 3; ++j)
    {
      int64 p = q.pop(r);
      int32 wrid = -1, seq = 0;
      int64 t = 0;
      CHECK(p == j + 1 && tok2(r, wrid, seq, t) && wrid == j, "perm: item order/content");
    }
    CHECK(q.pop(r) == 0, "perm: drained");
    q.close();
  }
  printf("[%s] ok\n", name);
}

// ---------- 单发单收参考延时（ping-pong 热自旋，写读各绑一核）----------
static void pin(int cpu)
{
  cpu_set_t s;
  CPU_ZERO(&s);
  CPU_SET(cpu, &s);
  (void)sched_setaffinity(0, sizeof(s), &s);
}
static void unpin() // 恢复全核亲和性：新线程继承创建者掩码，不恢复会把
{                   // 后续场景的写者全挤到 ping-pong 用过的核上（实测延时虚高 4 个量级）
  cpu_set_t s;
  CPU_ZERO(&s);
  for (int32 i = 0; i < 64; ++i)
    CPU_SET(i, &s);
  (void)sched_setaffinity(0, sizeof(s), &s);
}
template <typename Q>
static void qfix_pingpong(const char *name, int32 per)
{
  Q q;
  CHECK(q.init(4096) == 0, "pingpong init");
  std::atomic<int32> ack{-200};
  std::vector<int64> lat((size_t)per);
  std::thread rd([&]()
                 {
                   pin(3);
                   int32 expect = -200;
                   while (expect < per)
                   {
                     msg_t *d = NULL;
                     int64 pos = q.read_get(d);
                     if (pos > 0)
                     {
                       int32 wrid = 0, seq = 0;
                       int64 t = 0;
                       CHECK(tok2(*d, wrid, seq, t), "pingpong item");
                       if (seq == expect && seq >= 0 && seq < per)
                       {
                         int64 dn = now_ns() - t;
                         CHECK(dn >= 0, "pingpong non-negative");
                         lat[(size_t)seq] = dn;
                       }
                       expect = seq + 1;
                       q.read_cmt();
                       ack.store(expect, std::memory_order_release);
                     }
                     else
                       CPU_PAUSE();
                   } });
  pin(2);
  msg_t m;
  for (int32 r = 0; r < 200; ++r) // 预热
  {
    tenc(m, 0, r - 200, now_ns());
    while (q.write_mth(m) == 0)
      CPU_PAUSE();
    while (ack.load(std::memory_order_acquire) < r - 200 + 1)
      CPU_PAUSE();
  }
  for (int32 i = 0; i < per; ++i)
  {
    tenc(m, 0, i, now_ns());
    while (q.write_mth(m) == 0)
      CPU_PAUSE();
    while (ack.load(std::memory_order_acquire) < i + 1)
      CPU_PAUSE();
  }
  rd.join();
  unpin(); // 恢复全核，别让绑核残留污染后续场景
  std::vector<int64> s(lat);
  std::sort(s.begin(), s.end());
  double sum = 0;
  for (int64 x : lat)
    sum += (double)x;
  printf("  [%s] 单发单收 n=%d avg=%.3f p50=%.3f p99=%.3f max=%.3f us\n", name, per, sum / per / 1000.0,
         (double)s[(size_t)(per / 2)] / 1000.0, (double)s[(size_t)(per * 99 / 100)] / 1000.0,
         (double)s[(size_t)(per - 1)] / 1000.0);
  q.close();
}

// ---------- 多频率并发写入延时 ----------
template <typename Q>
static void qfix_lat_writer(Q *q, int32 wrid, int32 per, int64 period_ns,
                            std::atomic<int32> *done)
{
  msg_t m;
  for (int32 s = 0; s < per; ++s)
  {
    int64 t0 = now_ns();
    tenc(m, wrid, s, t0);
    for (;;)
    {
      int64 pos = q->write_mth(m);
      if (pos == 0)
      {
        spin_pause();
        continue;
      }
      CHECK(pos > 0, "lat writer pos");
      break;
    }
    if (period_ns > 0)
      wait_until_ns(t0 + period_ns);
  }
  done->fetch_add(1, std::memory_order_release);
}
static void lat_report(const char *qname, const std::vector<int64> lat[], const int64 period[],
                       int32 nw, int32 per)
{
  printf("[%s-延时] 写者频率 → 读者侧推送延时（us）：\n", qname);
  printf("  %-6s %-12s %-8s %-9s %-9s %-9s %-9s\n", "写者", "周期us", "条数", "avg", "p50", "p99",
         "max");
  for (int32 w = 0; w < nw; ++w)
  {
    const std::vector<int64> &x = lat[w];
    CHECK((int32)x.size() == per, "lat: sample count");
    std::vector<int64> sorted(x);
    std::sort(sorted.begin(), sorted.end());
    double avg = 0;
    for (int64 v : x)
      avg += (double)v;
    avg /= (double)x.size();
    size_t n = sorted.size();
    printf("  %-6d %-12.1f %-8zu %-9.2f %-9.2f %-9.2f %-9.2f\n", w, (double)period[w] / 1000.0, n,
           avg / 1000.0, (double)sorted[n / 2] / 1000.0,
           (double)sorted[(size_t)((double)n * 0.99)] / 1000.0, (double)sorted[n - 1] / 1000.0);
  }
}
template <typename Q>
static void qfix_latency(const char *name, int32 item_cap)
{
  const int32 NW = 4;
  int32 per = scaled(2400);
  const int64 period[NW] = {0, 20000, 100000, 500000};
  printf("[%s-延时] nw=%d per=%d cap=%d项 周期={0,20,100,500}us\n", name, NW, per, item_cap);
  Q q;
  CHECK(q.init(item_cap) == 0, "lat init");
  verifier_t v(NW, per);
  std::atomic<int32> done(0);
  std::vector<int64> lat[NW];
  std::vector<std::thread> ths;
  int64 t0 = now_ns();
  for (int32 w = 0; w < NW; ++w)
    ths.emplace_back(qfix_lat_writer<Q>, &q, w, per, period[w], &done);
  msg_t m;
  for (;;)
  {
    int64 pos = q.pop_mth(&m);
    if (pos > 0)
    {
      int32 wrid = 0, seq = 0;
      int64 ts = 0;
      CHECK(tok2(m, wrid, seq, ts) && wrid >= 0 && wrid < NW, "lat head");
      int64 dn = now_ns() - ts;
      CHECK(dn >= 0, "lat non-negative");
      CHECK(dn < 2000000000LL, "lat below 2s");
      lat[wrid].push_back(dn);
      v.hits[(size_t)wrid * (size_t)per + (size_t)seq].fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    if (done.load(std::memory_order_acquire) == NW)
    {
      pos = q.pop_mth(&m);
      if (pos == 0)
        break;
      continue;
    }
    spin_pause();
  }
  for (auto &t : ths)
    t.join();
  double ms = (double)(now_ns() - t0) / 1e6;
  if (v.bad() != 0 || v.total() != (int64)NW * per)
    diag_verifier(v);
  CHECK(v.bad() == 0, "lat: every item exactly once");
  CHECK(v.total() == (int64)NW * per, "lat: total count");
  q.close();
  lat_report(name, lat, period, NW, per);
  printf("[%s-延时] ok, 总耗时 %.1f ms\n", name, ms);
}

// ---------- 过对齐类型：堆模式可用且指针达标；共享内存拒收 ----------
template <typename Q, typename T>
static void qfix_align_case(const char *name)
{
  (void)name;
  Q q;
  CHECK(q.init(64) == 0, "overalign heap init");
  CHECK(q.get_size() == 64, "overalign size");
  T a, b;
  tenc(a, 0, 0, 0);
  T *d = NULL;
  int64 pos = q.write_get(d);
  CHECK(pos > 0 && d != NULL, "overalign write_get");
  CHECK(((uintptr_t)d % 128) == 0, "overalign data pointer 128-aligned");
  memcpy(d, &a, sizeof(T));
  q.write_cmt(pos);
  CHECK(q.read_get(d) == pos, "overalign read");
  CHECK(((uintptr_t)d % 128) == 0, "overalign read pointer 128-aligned");
  memcpy(&b, d, sizeof(T));
  int32 wrid = 0, seq = 0;
  int64 t = 0;
  CHECK(tok2(b, wrid, seq, t) && wrid == 0 && seq == 0, "overalign item");
  q.read_cmt();

  // 共享内存：alignof(T) > 64 必须被拒
  int64 bytes = Q::need_buf_size(64);
  size_t total = sizeof(que_comm_head) + (size_t)bytes + 128;
  char *raw = (char *)std::aligned_alloc(128, (total + 127) & ~(size_t)127);
  CHECK(raw != NULL, "overalign raw alloc");
  std::memset(raw, 0, total);
  Q s;
  CHECK(s.init((que_comm_head *)raw, raw + sizeof(que_comm_head), bytes, 64, 0, 0) ==
            LBERR_ARGV_WRONG,
        "shm must reject alignof(T) > 64");
  CHECK(!s.is_inited(), "rejected leaves unbound");
  q.close();
  std::free(raw);
}

int main(int argc, char **argv)
{
  (void)argc;
  (void)argv;
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (const char *s = std::getenv("SCALE"))
    g_scale = std::atof(s);

  using seqf = que_seq_fixed<msg_t>;
  using ccwf = que_ccw_fixed<msg_t>;

  printf("==== que_seq_fixed 单线程功能 ====\n");
  qfix_basic<seqf>("seqf");
  for (int32 st = 0; st < 4; ++st)
    qfix_wrap<seqf>("seqf", st);
  qfix_full<seqf>("seqf");
  qfix_reset<seqf>("seqf");
  qfix_shm<seqf>("seqf");

  printf("\n==== que_ccw_fixed 单线程功能 ====\n");
  qfix_basic<ccwf>("ccwf");
  for (int32 st = 0; st < 4; ++st)
    qfix_wrap<ccwf>("ccwf", st);
  qfix_full<ccwf>("ccwf");
  qfix_reset<ccwf>("ccwf");
  qfix_shm<ccwf>("ccwf");

  printf("\n==== 过对齐类型（alignof=128）====\n");
  qfix_align_case<que_seq_fixed<msg128_t>, msg128_t>("seqf128");
  qfix_align_case<que_ccw_fixed<msg128_t>, msg128_t>("ccwf128");

  printf("\n==== 并发拓扑完整性 ====\n");
  qfix_scene<seqf>("seqf-1W1R", 1, 1, scaled(8000), 8192, 1, false);
  qfix_scene<seqf>("seqf-4W1R", 4, 1, scaled(4000), 8192, 0, true);
  qfix_scene<seqf>("seqf-1W3R", 1, 3, scaled(12000), 8192, 1, true);
  qfix_scene<seqf>("seqf-4W3R", 4, 3, scaled(4000), 8192, 2, true);
  qfix_scene<ccwf>("ccwf-1W1R", 1, 1, scaled(8000), 8192, 1, false);
  qfix_scene<ccwf>("ccwf-4W1R", 4, 1, scaled(4000), 8192, 0, true);
  qfix_scene<ccwf>("ccwf-1W3R", 1, 3, scaled(12000), 8192, 1, true);
  qfix_scene<ccwf>("ccwf-4W3R", 4, 3, scaled(4000), 8192, 2, true);
  qfix_broadcast_scene<seqf>("seqf-广播1W3R", 3, scaled(6000));
  qfix_broadcast_scene<ccwf>("ccwf-广播1W3R", 3, scaled(6000));

  printf("\n==== ccw 专项：并发写核心路径 ====\n");
  qfix_holdwrite<ccwf>("ccwf-持格慢填4W1R");
  qfix_late_reader<ccwf>("ccwf-读者后起收敛");
  qfix_perm_ccw("ccwf-挂牌排列穷举");

  printf("\n==== 延时 ====\n");
  qfix_pingpong<seqf>("seqf", 20000);
  qfix_pingpong<ccwf>("ccwf", 20000);
  qfix_latency<seqf>("seqf", 65536);
  qfix_latency<ccwf>("ccwf", 65536);

  int32 fails = g_fail.load();
  if (fails == 0)
    printf("\nRESULT: ALL PASS\n");
  else
    printf("\nRESULT: FAIL (%d)\n", fails);
  return fails == 0 ? 0 : 1;
}
