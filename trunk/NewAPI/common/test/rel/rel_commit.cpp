// 提交链闭合回归（ccw 队列 mth 协议专项）
//
// 为什么单独一个目标：rel_queue 的 4W2R 场景能抓到"提交链不闭合"，但它把
// 消息校验、位图账本、多圈、shm 全揉在一起，卡死时只能靠 15s 心跳退出；
// 且 `qf_manual` / `qbuf_check` 里的同类现象被大量场景噪声淹没。本目标只
// 盯一件事：**发布之后由谁推进 wrcmt**。
//
// 协议口径（两个 ccw 队列的头文件自述）：
//   - check_write_cmt 的扫描起点是 **wrcmt 当前值**（que_ccw_fixed.h:575
//     "from_pos 起始扫描边界（wrcmt 当前值）"），即每个写者发布后都要从
//     "全局前沿"补扫，替前任收尾；
//   - 单线程 write_cmt 的"唯一写者自己就是前沿"是另一条路径（不扫链）。
//
// 六个场景都是"发布者必须在预算内让提交链闭合"的最小可判定形态：
//   A ccw_buf  1W1R  ：首圈跨缝（单写者也必须能过缝）
//   B ccw_buf  4W2R  ：小容量多圈多写者（链尾互相收尾）
//   C ccw_fixed 1W1R ：首圈跨缝
//   D ccw_fixed 4W1R ：多写者链尾
//   E seq_buf  1W1R  ：对照组（顺序提交，不扫链）
//   F seq_fixed 4W1R ：对照组
//
// 判定：每条恰出现一次 + 队列排空 + 无卡死（stall_watch 10s 点名退出）。
#include "que_ccw_buf.h"
#include "que_ccw_fixed.h"
#include "que_seq_buf.h"
#include "que_seq_fixed.h"
#include "rel_util.h"

#include <sched.h>
#include <sys/wait.h>
#include <unistd.h>
#include <csignal>
#include <ctime>

using namespace lb_common;
using namespace rel;

// ------------------------------------------------------------- 可变长消息 ----
enum
{
  BMSG_HDR = 12,
  BMSG_MAX = 256
};

static int32 bmsg_len(r32 wrid, r32 seq)
{
  return BMSG_HDR + (r32)(((uint32_t)wrid * 37u + (uint32_t)seq * 53u) % 197u);
}

static void bmsg_mk(char *b, r32 wrid, r32 seq, int32 len)
{
  int32 *h = (int32 *)b;
  h[0] = wrid;
  h[1] = seq;
  h[2] = len;
  for (int32 i = BMSG_HDR; i < len; ++i)
    b[i] = (char)(((uint32_t)wrid * 7u + (uint32_t)seq * 11u + (uint32_t)i) & 0xffu);
}

static bool bmsg_chk(const char *b, r32 &o_wrid, r32 &o_seq)
{
  const int32 *h = (const int32 *)b;
  o_wrid = h[0];
  o_seq = h[1];
  int32 len = h[2];
  if (len < BMSG_HDR || len > BMSG_MAX)
    return false;
  for (int32 i = BMSG_HDR; i < len; ++i)
    if (b[i] != (char)(((uint32_t)h[0] * 7u + (uint32_t)h[1] * 11u + (uint32_t)i) & 0xffu))
      return false;
  return true;
}

// --------------------------------------------------------------- shm 段 ------
struct buf_seg
{
  arena a;
  que_comm_head *hd;
  char *que;
  int64 cap;
  int64 bytes;
};

static bool make_buf_seg(buf_seg &s, int64 cap)
{
  int64 total = (int64)sizeof(que_comm_head) + cap + 4096 + 128;
  char *raw = (char *)::aligned_alloc(64, (size_t)((total + 63) & ~(int64)63));
  if (NULL == raw)
    return false;
  memset(raw, 0, (size_t)total);
  s.a.format(raw, total);
  s.hd = (que_comm_head *)s.a.reserve(sizeof(que_comm_head), 64);
  s.que = (char *)s.a.reserve(cap, 64);
  s.cap = cap;
  s.bytes = cap;
  return true;
}

template <typename Q>
static bool make_fix_seg(buf_seg &s, int64 cap)
{
  int64 bytes = Q::need_buf_size(cap);
  int64 total = (int64)sizeof(que_comm_head) + bytes + 128;
  char *raw = (char *)::aligned_alloc(64, (size_t)((total + 63) & ~(int64)63));
  if (NULL == raw)
    return false;
  memset(raw, 0, (size_t)total);
  s.a.format(raw, total);
  s.hd = (que_comm_head *)s.a.reserve(sizeof(que_comm_head), 64);
  s.que = (char *)s.a.reserve(bytes, 64);
  s.cap = cap;
  s.bytes = bytes;
  return true;
}

// --------------------------------------------------- A/B/E：buf 系并发场景 ---
// 写者一律 mth 路径；读者：ace_ccw 走 read_get/read_cmt（单读者），
// 多读者走 pop_mth（队列自带 CAS 分工）。
struct buf_stat
{
  std::atomic<int64> wrote;
  std::atomic<int64> read;
  buf_stat() : wrote(0), read(0) {}
};

// 多读者取件：只有 ccw 有"抢格"pop_mth；seq 是共享游标，不支持多读者抢格。
// 用重载把 seq 的调用点变成明确的"不支持"（场景入口已拦截，运行时不会走到）。
static inline int64 rel_pop(que_ccw_buf &q, char *b, int32 n)
{
  return q.pop_mth(b, n);
}
static inline int64 rel_pop(que_seq_buf &, char *, int32)
{
  return 0;
}

// 读提交：ccw 可用牌子占宽（无参），seq 必须按长度折算
static inline void rel_read_cmt(que_ccw_buf &q, int32)
{
  q.read_cmt();
}
static inline void rel_read_cmt(que_seq_buf &q, int32 len)
{
  q.read_cmt(len);
}

template <typename Q>
static void buf_scene(const char *name, bool is_ccw, r32 nw, r32 nr, r32 per, int64 cap)
{
  buf_seg seg;
  RCHECK(make_buf_seg(seg, cap), "%s arena", name);
  free_guard fg(seg.a.base);
  RCHECK(is_ccw || nr == 1, "%s: seq 队列无 pop_mth，只允许单读者", name);
  Q q;
  RCHECK(q.init(seg.hd, seg.que, seg.bytes, seg.cap, 1, 8, 0) == 0, "%s init", name);

  buf_stat st;
  std::atomic<int32> done(0);
  std::atomic<int64> bytes(0);
  std::vector<seen_bits> seen((size_t)nw, seen_bits(per));
  stall_watch sw;
  sw.dump = [&]() {
    printf("  [dump] wrote=%lld read=%lld used=%lld free=%lld wrpos=%lld rdpos=%lld\n",
           (long long)st.wrote.load(), (long long)st.read.load(), (long long)q.get_used(),
           (long long)q.get_free(), (long long)q.get_write_pos(), (long long)q.get_read_pos());
  };
  sw.start(name, 10);

  std::vector<std::thread> ths;
  for (r32 w = 0; w < nw; ++w)
    ths.emplace_back([&, w]() {
      pin_cpu(w % 4);
      char b[BMSG_MAX];
      for (r32 i = 0; i < per; ++i)
      {
        int32 len = bmsg_len(w, i);
        bmsg_mk(b, w, i, len);
        int64 pos = 0;
        while ((pos = q.write_mth(b, len)) == 0)
          sched_yield();
        RCHECK(pos > 0, "%s w%d write", name, w);
        st.wrote.fetch_add(1, std::memory_order_relaxed);
        bytes.fetch_add(ALIGN_UP((int64)len + (is_ccw ? 16 : 0), 8), std::memory_order_relaxed);
        sw.bump();
        if ((i & 127) == 127)
          sched_yield();
      }
      done.fetch_add(1);
    });

  std::vector<std::thread> rths;
  for (r32 r = 0; r < nr; ++r)
    rths.emplace_back([&, r]() {
      pin_cpu((nw + r) % 4);
      char *d = NULL;
      char tmp[BMSG_MAX];
      int32 idle = 0;
      for (;;)
      {
        bool got = false;
        if (nr == 1)
        {
          int64 p = q.read_get(d);
          if (p > 0)
          {
            r32 w = 0, s = 0;
            RCHECK(bmsg_chk(d, w, s), "%s r%d content", name, r);
            RCHECK(seen[(size_t)w].put(s), "%s r%d dup/lost w=%d s=%d", name, r, w, s);
            rel_read_cmt(q, ((const int32 *)d)[2]);
            got = true;
          }
        }
        else
        {
          // 多读者：ccw 走 pop_mth；seq 无 pop_mth 语义，用共享游标 read_get 亦可
          // （本目标对照组只跑单读者，多读者分支只对 ccw 实例化）
          int64 p = rel_pop(q, tmp, BMSG_MAX);
          if (p > 0)
          {
            r32 w = 0, s = 0;
            RCHECK(bmsg_chk(tmp, w, s), "%s r%d content", name, r);
            RCHECK(seen[(size_t)w].put(s), "%s r%d dup/lost w=%d s=%d", name, r, w, s);
            got = true;
          }
        }
        if (got)
        {
          idle = 0;
          st.read.fetch_add(1, std::memory_order_relaxed);
          sw.bump();
          continue;
        }
        if (done.load(std::memory_order_acquire) == nw && ++idle >= 8)
          break;
        sched_yield();
      }
    });

  for (size_t i = 0; i < ths.size(); ++i)
    ths[i].join();
  for (size_t i = 0; i < rths.size(); ++i)
    rths[i].join();

  for (r32 w = 0; w < nw; ++w)
    RCHECK(seen[(size_t)w].count() == per, "%s w%d exactly-once (%lld/%d)", name, w,
           (long long)seen[(size_t)w].count(), per);
  int64 laps = bytes.load() / cap;
  printf("[%s] ok: %d writers x %d, %d reader(s), cap=%lld, ~%lld laps, wrote=%lld read=%lld\n",
         name, nw, per, nr, (long long)cap, (long long)laps, (long long)st.wrote.load(),
         (long long)st.read.load());
  q.close();
}

// -------------------------------------------------- C/D/F：fixed 系并发场景 ---
template <typename Q>
static void fix_scene2(const char *name, r32 nw, r32 nr, r32 per, int64 cap)
{
  buf_seg seg;
  RCHECK(make_fix_seg<Q>(seg, cap), "%s arena", name);
  free_guard fg(seg.a.base);
  Q q;
  RCHECK(q.init(seg.hd, seg.que, seg.bytes, seg.cap, 1, 0) == 0, "%s init", name);

  std::atomic<int32> done(0);
  std::atomic<int64> wrote(0), rd(0);
  std::vector<seen_bits> seen((size_t)nw, seen_bits(per));
  stall_watch sw;
  sw.dump = [&]() {
    printf("  [dump] wrote=%lld read=%lld used=%lld free=%lld wrpos=%lld rdpos=%lld\n",
           (long long)wrote.load(), (long long)rd.load(), (long long)q.get_used(),
           (long long)q.get_free(), (long long)q.get_write_pos(), (long long)q.get_read_pos());
  };
  sw.start(name, 10);

  std::vector<std::thread> ths;
  for (r32 w = 0; w < nw; ++w)
    ths.emplace_back([&, w]() {
      pin_cpu(w % 4);
      msg_item m;
      for (r32 i = 0; i < per; ++i)
      {
        mk_item(m, w, i);
        int64 pos = 0;
        while ((pos = q.write_mth(m)) == 0)
          sched_yield();
        RCHECK(pos > 0, "%s w%d write", name, w);
        wrote.fetch_add(1, std::memory_order_relaxed);
        sw.bump();
        if ((i & 127) == 127)
          sched_yield();
      }
      done.fetch_add(1);
    });

  std::vector<std::thread> rths;
  for (r32 r = 0; r < nr; ++r)
    rths.emplace_back([&, r]() {
      pin_cpu((nw + r) % 4);
      msg_item m;
      int32 idle = 0;
      for (;;)
      {
        if (q.pop_mth(&m) > 0)
        {
          RCHECK(chk_item_self(m), "%s r%d content", name, r);
          RCHECK(seen[(size_t)m.wrid].put(m.seq), "%s r%d dup/lost w=%d s=%d", name, r, m.wrid,
                 m.seq);
          rd.fetch_add(1, std::memory_order_relaxed);
          sw.bump();
          idle = 0;
          continue;
        }
        if (done.load(std::memory_order_acquire) == nw && ++idle >= 8)
          break;
        sched_yield();
      }
    });

  for (size_t i = 0; i < ths.size(); ++i)
    ths[i].join();
  for (size_t i = 0; i < rths.size(); ++i)
    rths[i].join();

  for (r32 w = 0; w < nw; ++w)
    RCHECK(seen[(size_t)w].count() == per, "%s w%d exactly-once (%lld/%d)", name, w,
           (long long)seen[(size_t)w].count(), per);
  RCHECK(q.get_used() == 0, "%s drained", name);
  printf("[%s] ok: %d writers x %d, %d reader(s), cap=%lld items, ~%lld laps, read=%lld\n", name,
         nw, per, nr, (long long)cap, (long long)((int64)nw * per / cap), (long long)rd.load());
  q.close();
}

// seq_buf 只是对照组：单读者场景（多读者无 pop_mth 语义）
static void seq_buf_scene(const char *name, r32 per, int64 cap)
{
  buf_scene<que_seq_buf>(name, false, 1, 1, per, cap);
}

// ---------------------------------------------------------- 场景进程隔离 ----
// ccw 的缺陷形态是"卡死"：stall_watch 会 _Exit(4) 掐掉整个进程，后续场景就
// 再也跑不到。故每个场景 fork 到子进程里跑，由父进程按 30s 期限收割——
// 卡死只影响本场景，报告仍能给出全量红绿。
static void sA()
{
  buf_scene<que_ccw_buf>("A ccw_buf-1W1R-seam", true, 1, 1, scaled(800), 4096);
}
static void sE()
{
  seq_buf_scene("E seq_buf-1W1R-seam", scaled(800), 4096);
}
static void sB()
{
  buf_scene<que_ccw_buf>("B ccw_buf-4W2R-laps", true, 4, 2, scaled(600), 1024);
}
static void sC()
{
  fix_scene2<que_ccw_fixed<msg_item> >("C ccw_fixed-1W1R-seam", 1, 1, 64 * 20, 64);
}
static void sD()
{
  fix_scene2<que_ccw_fixed<msg_item> >("D ccw_fixed-4W1R-laps", 4, 1, (64 * 20) / 4, 64);
}
static void sF()
{
  fix_scene2<que_seq_fixed<msg_item> >("F seq_fixed-4W1R-laps", 4, 1, (64 * 20) / 4, 64);
}

struct scene_ent
{
  const char *name;
  void (*fn)();
};

int main()
{
  printf("==== 提交链闭合回归（ccw mth 协议 / seq 对照）====\n");
  fflush(stdout);

  static const scene_ent SCENES[] = {
      {"A ccw_buf-1W1R-seam", sA},   {"E seq_buf-1W1R-seam", sE},
      {"B ccw_buf-4W2R-laps", sB},   {"C ccw_fixed-1W1R-seam", sC},
      {"D ccw_fixed-4W1R-laps", sD}, {"F seq_fixed-4W1R-laps", sF},
  };
  const int NS = (int)(sizeof(SCENES) / sizeof(SCENES[0]));

  for (int i = 0; i < NS; ++i)
  {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0)
    {
      g_fail = 0; // 父进程已累计的失败数不能算进本场景
      SCENES[i].fn();
      fflush(stdout);
      _exit(g_fail ? 1 : 0);
    }
    if (pid < 0)
    {
      printf("FAIL %s: fork\n", SCENES[i].name);
      ++g_fail;
      continue;
    }
    // 30 秒期限收割（正常场景毫秒级；卡死场景由 stall_watch 先 _Exit(4)）
    int stt = 0;
    bool killed = false;
    for (int t = 0; t < 300; ++t)
    {
      pid_t r = waitpid(pid, &stt, WNOHANG);
      if (r == pid)
        break;
      if (t == 299)
      {
        kill(pid, SIGKILL);
        waitpid(pid, &stt, 0);
        killed = true;
        break;
      }
      struct timespec ts = {0, 100 * 1000 * 1000};
      nanosleep(&ts, NULL);
    }
    if (killed)
    {
      printf("FAIL %s: 30s 未结束（卡死）\n", SCENES[i].name);
      ++g_fail;
    }
    else if (!WIFEXITED(stt) || WEXITSTATUS(stt) != 0)
    {
      printf("FAIL %s: 子进程退出码=%d%s%d\n", SCENES[i].name,
             WIFEXITED(stt) ? WEXITSTATUS(stt) : -1, WIFSIGNALED(stt) ? " signal=" : " ",
             WIFSIGNALED(stt) ? WTERMSIG(stt) : 0);
      ++g_fail;
    }
    else
    {
      printf("  -> %s PASS\n", SCENES[i].name);
    }
  }

  if (g_fail)
  {
    printf("RESULT: FAIL (%d)\n", g_fail);
    return 1;
  }
  printf("RESULT: ALL PASS\n");
  return 0;
}
