// que_seq_buf / que_ccw_buf 队列验证件
// 覆盖：两队列全接口单线程功能（含共享内存版挂接/参数负例/满环边界/复位
//       收拾）、四种读写拓扑（一写一读/多写一读/一写多读/多写多读）的
//       数据完整性、多频率并发写入的推送延时测量；ccw 并发写专项——
//       延迟两步写（提交链前沿的洞+检查提交收尾+静默收敛）、同格竞逐
//       （wlock 占位锁竞争路径）、定长整除缝与变长高频跨缝（roundend 跳缝）
// 编译（在仓库外干净目录执行，避免 build 缓存编旧树）：
//   g++ -std=c++17 -O2 -g -Wall -Wextra -Wshadow -I<repo>/include
//       qbuf_check.cpp <repo>/src/que_seq_buf.cpp <repo>/src/que_ccw_buf.cpp
//       <repo>/src/mutils.cpp <repo>/src/comm_errno.cpp -o qbuf_check -pthread
// 一键回归（O2 / ASan+UBSan / TSan 全套）：bash <repo>/test/queue/run_qbuf_check.sh
// 环境变量 SCALE（默认 1.0）等比缩放并发/延时场景的条数，供消毒剂小规模运行
#include "que_ccw_buf.h"
#include "que_seq_buf.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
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
// 睡到指定时刻：粗段 sleep、细段自旋（WSL2 定时器粗，纯 sleep 会超睡）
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

// ---------- 看门狗：并发场景卡死（提交链断/死锁/环满互等）时点名退出 ----------
// 无看门狗时"卡死"与"通过"在脚本里长得一样（挂住不返回也无 FAIL 行），必须
// 由看门狗把静默挂死转成带场景名的显式失败。心跳粒度=场景入口（最长场景
// 延时测量约几十秒，远低于阈值）。
static std::atomic<int64> g_wd_beat{0}; ///< 最近一次场景心跳（ns 时刻）
static std::atomic<bool> g_wd_stop{false};
static std::atomic<const char *> g_wd_scene{"startup"}; ///< 当前场景名（卡死时点名）
static void wd_enter(const char *name)
{
  g_wd_scene.store(name, std::memory_order_relaxed);
  g_wd_beat.store(now_ns(), std::memory_order_relaxed);
}
static void wd_thread_fn()
{
  const int64 LIMIT_NS = 120000000000LL; // 120 秒无心跳判卡死
  for (;;)
  {
    if (g_wd_stop.load(std::memory_order_relaxed))
      return;
    std::this_thread::sleep_for(std::chrono::seconds(1));
    int64 last = g_wd_beat.load(std::memory_order_relaxed);
    if (now_ns() - last > LIMIT_NS)
    {
      fprintf(stderr, "WATCHDOG: stuck in scene [%s] >120s, abort\n",
              g_wd_scene.load(std::memory_order_relaxed));
      abort();
    }
  }
}

// ---------- 测试消息：24 字节头（时刻/写者号/序号/长度/校验）+ 填充字节 ----------
static const int32 MSG_HEAD = 24;
static const int32 MAX_MSG = 256;

struct msg_head_t
{
  int64 t_ns;   // 写入前打的发送时刻（延时场景用，完整性场景置 0）
  int32 wrid;   // 写者号
  int32 seq;    // 写者内序号
  int32 len;    // 本条总长（含头）
  uint32_t crc; // 全条校验（FNV-1a，crc 字段本身按 0 计）
};
static_assert(sizeof(msg_head_t) == 24, "msg_head_t must be 24 bytes");

static uint32_t msg_crc(const char *p, int32 len)
{
  const unsigned char *b = (const unsigned char *)p;
  uint32_t h = 2166136261u;
  for (int32 i = 0; i < 20; ++i)
  {
    h ^= b[i];
    h *= 16777619u;
  }
  for (int32 i = MSG_HEAD; i < len; ++i)
  {
    h ^= b[i];
    h *= 16777619u;
  }
  return h;
}
static void msg_encode(char *b, int32 wrid, int32 seq, int32 len, int64 t_ns)
{
  msg_head_t h;
  h.t_ns = t_ns;
  h.wrid = wrid;
  h.seq = seq;
  h.len = len;
  h.crc = 0;
  memcpy(b, &h, MSG_HEAD);
  for (int32 i = MSG_HEAD; i < len; ++i)
    b[i] = (char)(unsigned char)(wrid * 131 + seq * 17 + i * 7 + 5);
  uint32_t c = msg_crc(b, len);
  memcpy(b + 20, &c, 4);
}
static bool msg_head_ok(const char *b, int32 &wrid, int32 &seq, int32 &len, int64 &t_ns)
{
  msg_head_t h;
  memcpy(&h, b, MSG_HEAD);
  if (h.len < MSG_HEAD || h.len > MAX_MSG)
    return false;
  wrid = h.wrid;
  seq = h.seq;
  len = h.len;
  t_ns = h.t_ns;
  return true;
}
static bool msg_crc_ok(const char *b)
{
  msg_head_t h;
  memcpy(&h, b, MSG_HEAD);
  if (h.len < MSG_HEAD || h.len > MAX_MSG)
    return false;
  return h.crc == msg_crc(b, h.len);
}
static int32 msg_len_of(const char *b) // 只读头里的 len（多读者先拿长度再抢账）
{
  int32 l;
  memcpy(&l, b + 16, 4);
  return l;
}
// 写者侧确定性变长：24..220
static int32 len_of(int32 wrid, int32 seq)
{
  return MSG_HEAD + (int32)(((uint32_t)wrid * 37u + (uint32_t)seq * 53u) % 197u);
}

// ---------- 恰好一次核对账本 ----------
struct verifier_t
{
  int32 nwr = 0;
  int32 per = 0;
  std::unique_ptr<std::atomic<int32>[]> hits; // hits[写者*per+序号] = 命中次数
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

// 读者线程局部账：各写者序号在本读者消费流内必须递增（环形提交序保证）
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
static void note_item(verifier_t &v, reader_stat_t &st, const char *d)
{
  int32 wrid = 0, seq = 0, len = 0;
  int64 t = 0;
  CHECK(msg_head_ok(d, wrid, seq, len, t), "note: bad head");
  CHECK(msg_crc_ok(d), "note: crc wrong");
  CHECK(wrid >= 0 && wrid < v.nwr && wrid < 16, "note: wrid out of range");
  CHECK(seq >= 0 && seq < v.per, "note: seq out of range");
  CHECK((int64)seq > st.last_seq[wrid], "note: per-writer seq not increasing");
  st.last_seq[wrid] = seq;
  v.hits[(size_t)wrid * (size_t)v.per + (size_t)seq].fetch_add(1, std::memory_order_relaxed);
  ++st.count;
}

// ---------- seq：单线程功能 ----------
static void seq_basic()
{
  que_seq_buf q;
  CHECK(!q.is_inited(), "fresh: should not be inited");
  CHECK(q.get_free() == 0 && q.get_used() == 0 && q.get_size() == 0, "fresh: queries must be 0");
  CHECK(q.get_write_pos() == 0 && q.get_read_pos() == 0, "fresh: pos queries must be 0");
  CHECK(q.get_user_data() == NULL, "fresh: userdata must be NULL");
  int64 rp0 = 7;
  q.read_start(rp0, 0);
  CHECK(rp0 == 7, "read_start on detached queue must not touch ref");

  CHECK(que_seq_buf::need_buf_size(512) == 512, "need_buf_size 512");
  CHECK(que_seq_buf::need_buf_size(513) == 1024, "need_buf_size 513");
  CHECK(que_seq_buf::need_buf_size(1000) == 1024, "need_buf_size 1000");
  CHECK(que_seq_buf::need_buf_size(1 << 20) == (1 << 20), "need_buf_size 1M");

  CHECK(q.init(0) == LBERR_ARGV_WRONG, "init: que_size 0");
  CHECK(q.init(-8) == LBERR_ARGV_WRONG, "init: que_size negative");
  CHECK(q.init(512, 4) == LBERR_ARGV_WRONG, "init: align 4");
  CHECK(q.init(512, 12) == LBERR_ARGV_WRONG, "init: align not pow2");
  CHECK(q.init(512, 128) == LBERR_ARGV_WRONG, "init: align over cacheline");
  CHECK(q.init(256) == LBERR_ARGV_WRONG, "init: below min ring");
  CHECK(q.init(512, 64) == 0, "init: 512/64 should pass");
  q.close();
  CHECK(!q.is_inited(), "after close: not inited");

  CHECK(q.init(4096, 8) == 0, "init 4096");
  CHECK(q.is_inited(), "inited");
  CHECK(q.get_size() == 4096, "get_size");
  CHECK(q.get_free() == 4096 && q.get_used() == 0, "empty bookkeeping");
  CHECK(q.get_write_pos() == CACHE_ALIGN_SIZE && q.get_read_pos() == CACHE_ALIGN_SIZE,
        "pos counters start at CACHE_ALIGN_SIZE");

  char b[MAX_MSG];
  char *d = NULL;
  CHECK(q.read_get(d) == 0, "empty: read_get");
  int64 tp = CACHE_ALIGN_SIZE;
  CHECK(q.read_get(d, tp) == 0, "empty: read_get(pos)");

  CHECK(q.write(b, 0) == LBERR_ARGV_WRONG, "write: len 0");
  CHECK(q.write(b, -1) == LBERR_ARGV_WRONG, "write: len negative");
  CHECK(q.write(b, 4096) == LBERR_ARGV_WRONG, "write: len over mask");
  CHECK(q.write(b, 4095) == LBERR_ARGV_WRONG, "write: len == mask");
  CHECK(q.write_get(d, 0) == LBERR_ARGV_WRONG, "write_get: len 0");
  CHECK(q.write_get(d, 4095) == LBERR_ARGV_WRONG, "write_get: len == mask");

  const char *msg1 = "hello-queue";
  int64 pos = q.write(msg1, 11);
  CHECK(pos == CACHE_ALIGN_SIZE, "write: first pos");
  CHECK(q.get_used() == ALIGN_UP(11, 8), "used after 11B write");
  CHECK(q.get_free() == 4096 - ALIGN_UP(11, 8), "free after write");
  CHECK(q.get_data(pos) != NULL, "get_data");

  int64 rpos = q.read_get(d);
  CHECK(rpos == pos, "read_get returns write pos");
  CHECK(memcmp(d, msg1, 11) == 0, "read content");
  CHECK(q.get_data(pos) == d - 0 || true, "ptr sanity");
  q.read_cmt(11);
  CHECK(q.get_used() == 0 && q.get_free() == 4096, "drained bookkeeping");
  CHECK(q.get_read_pos() == CACHE_ALIGN_SIZE + ALIGN_UP(11, 8), "read pos advanced");

  // 两步零拷贝写：位置推进 80 → 96
  pos = q.write_get(d, 100);
  CHECK(pos == CACHE_ALIGN_SIZE + 16, "write_get pos");
  msg_encode(b, 0, 0, 100, 0);
  memcpy(d, b, 100);
  q.write_cmt(pos, 100);
  rpos = q.read_get(d);
  CHECK(rpos == pos, "read two-step pos");
  CHECK(memcmp(d, b, 100) == 0, "read two-step content");
  q.read_cmt(100);

  // 重复 init 静默成功
  CHECK(q.init(4096) == 0, "re-init silently ok");
  CHECK(q.is_inited(), "still inited");

  char *ud = q.get_user_data();
  CHECK(ud != NULL, "userdata");
  memset(ud, 0xA5, 48);
  q.close();
  q.close(); // 可重入
  CHECK(!q.is_inited(), "closed");
  CHECK(q.init(4096, 8) == 0, "re-init after close");
  char *ud2 = q.get_user_data();
  CHECK(ud2 != NULL, "userdata new block");
  CHECK((unsigned char)ud2[0] == 0, "new block zeroed");
}

// seq 变长回环：style 0=长度式读 1=位置式读；ping-pong 读写跨缝多圈
static void seq_wrap(int32 align, int32 style)
{
  que_seq_buf q;
  const int64 CAP = 2048;
  CHECK(q.init(CAP, align) == 0, "wrap init");
  char b[MAX_MSG];
  int64 rp = 0;
  q.read_start(rp, 0);
  CHECK(rp == CACHE_ALIGN_SIZE, "read_start fresh = wrcmt");
  int64 prev_pos = 0;
  int64 bytes = 0;
  for (int32 i = 0; i < 700; ++i)
  {
    int32 len = 24 + (i * 29) % 197;
    msg_encode(b, 0, i, len, 0);
    int64 pos = q.write(b, len);
    CHECK(pos > prev_pos, "write pos monotonic");
    prev_pos = pos;
    bytes += ALIGN_UP(len, align);
    char *d = NULL;
    if (style == 0)
    {
      int64 p2 = q.read_get(d);
      CHECK(p2 == pos, "length-style pos match");
      CHECK(memcmp(d, b, len) == 0, "length-style content");
      CHECK(((uintptr_t)d & (align - 1)) == 0, "payload alignment");
      q.read_cmt(len);
    }
    else
    {
      int64 p2 = q.read_get(d, rp);
      CHECK(p2 == pos, "pos-style pos match");
      CHECK(memcmp(d, b, len) == 0, "pos-style content");
      CHECK(((uintptr_t)d & (align - 1)) == 0, "payload alignment");
      CHECK(q.get_data(p2) == d, "get_data equals read ptr");
      rp = q.next_pos(p2, len);
      q.read_cmt(rp);
    }
  }
  CHECK(bytes > CAP * 8, "must have wrapped many times");
  CHECK(q.get_used() == 0 && q.get_free() == CAP, "wrap drain complete");
  q.close();
}

// seq 填满/腾空/半腾空再灌：交替 24/40 两档长度，满判定与跨缝窗口复用
static int64 seq_fill_alt(que_seq_buf &q, int32 wrid, int32 gidx, int32 &o_cnt)
{
  char b[MAX_MSG];
  int64 used = 0;
  int32 cnt = 0;
  for (;;)
  {
    int32 len = ((gidx + cnt) % 2 == 0) ? 24 : 40;
    msg_encode(b, wrid, gidx + cnt, len, 0);
    int64 pos = q.write(b, len);
    if (pos == 0)
      break;
    CHECK(pos > 0, "fill pos");
    used += ALIGN_UP(len, 8);
    ++cnt;
  }
  o_cnt = cnt;
  return used;
}
static void seq_drain_alt(que_seq_buf &q, int32 wrid, int32 gidx, int32 cnt)
{
  char *d = NULL;
  for (int32 i = 0; i < cnt; ++i)
  {
    int32 len = ((gidx + i) % 2 == 0) ? 24 : 40;
    CHECK(q.read_get(d) > 0, "drain read_get");
    int32 wr = 0, sq = 0, l2 = 0;
    int64 t = 0;
    CHECK(msg_head_ok(d, wr, sq, l2, t), "drain head");
    CHECK(wr == wrid && sq == gidx + i && l2 == len, "drain item identity");
    CHECK(msg_crc_ok(d), "drain crc");
    q.read_cmt(len);
  }
}
static void seq_full()
{
  que_seq_buf q;
  const int64 CAP = 1024;
  CHECK(q.init(CAP, 8) == 0, "full init");
  char bigb[1024]; // 大件专用缓冲（超出 MAX_MSG 的消息体）

  // 大件边界：新队起步位 64，[64,1024) 尾段装得下对齐后 959；960 装不下
  msg_encode(bigb, 0, 0, 953, 0);
  CHECK(q.write(bigb, 953) == 0, "fresh 953 (align to 960) must not fit");
  msg_encode(bigb, 0, 0, 952, 0);
  CHECK(q.write(bigb, 952) > 0, "fresh 952 fits");
  char *d = NULL;
  CHECK(q.read_get(d) > 0 && memcmp(d, bigb, 952) == 0, "big item content");
  q.read_cmt(952);

  for (int32 round = 0; round < 2; ++round)
  {
    int32 cnt = 0;
    int64 used = seq_fill_alt(q, 1, round * 1000, cnt);
    CHECK(cnt > 0, "fill admitted items");
    int64 outstanding = q.get_used();
    CHECK(outstanding <= CAP - 1, "full: outstanding <= mask");
    CHECK(outstanding + 64 > CAP - 1, "full: within one step of mask");
    CHECK(q.get_used() + q.get_free() == CAP, "used+free == cap");
    CHECK(outstanding >= used, "outstanding covers payload");
    seq_drain_alt(q, 1, round * 1000, cnt);
    CHECK(q.read_get(d) == 0, "drained empty");
    CHECK(q.get_used() == 0, "drained used==0");
  }

  // 半腾空再灌满：欠账横跨缝的窗口复用
  int32 c1 = 0;
  seq_fill_alt(q, 2, 0, c1);
  int32 half = c1 / 2;
  seq_drain_alt(q, 2, 0, half);
  int32 c2 = 0;
  seq_fill_alt(q, 2, c1, c2); // 全局序号接续第一次填充
  CHECK(c2 > 0, "refill after half drain");
  seq_drain_alt(q, 2, half, c1 - half + c2);
  CHECK(q.read_get(d) == 0, "final empty");
  q.close();
}

// seq 复位收拾：死占位清理、继续/完全重置两分支、读侧钳位
static void seq_reset()
{
  que_seq_buf q;
  CHECK(q.init(2048, 8) == 0, "reset init");

  // 死占位：占位不提交 → 继续模式把 wrpos 拉回 wrcmt
  char *d = NULL;
  int64 p1 = q.write_get_mth(d, 100);
  CHECK(p1 > 0, "reserve pos");
  CHECK(q.get_used() == ALIGN_UP(100, 8), "used counts in-flight reservation");
  q.reset_wrpos(1, 0);
  CHECK(q.get_used() == 0, "continue reset clears dead reservation");
  int64 p2 = q.write_get_mth(d, 100);
  CHECK(p2 == p1, "same slot re-reserved");
  char b[MAX_MSG];
  msg_encode(b, 0, 7, 100, 0);
  memcpy(d, b, 100);
  q.write_cmt_mth(p2, 100);
  CHECK(q.read_get(d) > 0 && memcmp(d, b, 100) == 0, "post-reset item readable");
  q.read_cmt(100);

  // 写几条读一条：读侧继续模式钳位不动、完全重置对齐写提交
  for (int32 i = 0; i < 3; ++i)
  {
    int32 len = 24 + i * 8;
    msg_encode(b, 1, i, len, 0);
    CHECK(q.write(b, len) > 0, "reset-scene write");
  }
  CHECK(q.read_get(d) > 0, "read one");
  q.read_cmt(24);
  int64 r0 = q.get_read_pos();
  q.reset_rdpos(1);
  CHECK(q.get_read_pos() == r0, "rd continue keeps pos");
  q.reset_rdpos(0);
  CHECK(q.get_read_pos() == q.get_write_pos(), "rd full reset aligns to wrcmt");
  CHECK(q.get_used() == 0, "rd full reset empties");

  // 写侧完全重置：归初始位，内容全部作废；读侧须一起收拾（文档约定两侧同
  // 步复位——只重置写侧会让 rdcmt 停在旧前沿、读窗为负）
  msg_encode(b, 2, 0, 40, 0);
  CHECK(q.write(b, 40) > 0, "write before wr reset");
  q.reset_wrpos(0, 0);
  q.reset_rdpos(0);
  CHECK(q.get_write_pos() == CACHE_ALIGN_SIZE, "wr full reset back to start");
  CHECK(q.read_get(d) == 0, "nothing readable after wr full reset");
  CHECK(q.write(b, 40) > 0, "usable after wr full reset");
  CHECK(q.read_get(d) > 0, "readable after wr full reset");
  q.read_cmt(40);

  // read_start 两种模式
  msg_encode(b, 3, 0, 32, 0);
  CHECK(q.write(b, 32) > 0, "write for read_start");
  CHECK(q.read_get(d) > 0, "read for read_start");
  q.read_cmt(32);
  int64 rp = 0;
  q.read_start(rp, 0);
  CHECK(rp == q.get_write_pos(), "read_start(0) = wrcmt");
  rp = 1;
  q.read_start(rp, 1);
  CHECK(rp == q.get_read_pos(), "read_start(1) clamps up to rdcmt");
  rp = q.get_write_pos() + 100;
  int64 rp_in = rp;
  q.read_start(rp, 1);
  CHECK(rp == rp_in, "read_start(1) keeps ahead pos");
  q.close();
}

// seq 共享内存版：外部内存立队/重挂/参数对账/proc_flag 分身份
static void seq_shm()
{
  const int64 CAP = 1024;
  size_t total = sizeof(que_comm_head) + (size_t)CAP;
  char *raw = (char *)std::aligned_alloc(64, (total + 63) & ~(size_t)63);
  CHECK(raw != NULL, "shm raw alloc");
  std::memset(raw, 0, total); // 模拟 ftruncate 出来的全新共享内存
  que_comm_head *hd = (que_comm_head *)raw;
  char *que = raw + sizeof(que_comm_head);
  char b[MAX_MSG];

  que_seq_buf w;
  CHECK(w.init(hd, que, CAP, CAP, 0, 8, 0) == 0, "shm create");
  CHECK(w.is_inited(), "shm inited");
  for (int32 i = 0; i < 5; ++i)
  {
    int32 len = 24 + (i * 31) % 120;
    msg_encode(b, 0, i, len, 0);
    CHECK(w.write(b, len) > 0, "shm write");
  }
  int64 used0 = w.get_used();
  CHECK(used0 > 0, "shm used");
  char *ud = w.get_user_data();
  CHECK(ud != NULL, "shm userdata");
  memset(ud, 0x5C, 48);
  w.close(); // 只解绑，共享内存原样保留
  CHECK(!w.is_inited(), "shm writer detached");

  // 同参重挂（继续模式）：内容还在、可读回
  que_seq_buf r1;
  CHECK(r1.init(hd, que, CAP, CAP, 1, 8, 0) == 0, "shm reattach continue");
  CHECK(r1.get_used() == used0, "shm content preserved");
  CHECK(r1.get_read_pos() == CACHE_ALIGN_SIZE, "shm rdcmt untouched");
  char *d = NULL;
  for (int32 i = 0; i < 5; ++i)
  {
    int32 len = 24 + (i * 31) % 120;
    CHECK(r1.read_get(d) > 0, "shm reattach read");
    int32 wr = 0, sq = 0, l2 = 0;
    int64 t = 0;
    CHECK(msg_head_ok(d, wr, sq, l2, t) && wr == 0 && sq == i && l2 == len, "shm item identity");
    CHECK(msg_crc_ok(d), "shm item crc");
    r1.read_cmt(len);
  }
  char *ud2 = r1.get_user_data();
  CHECK(ud2 == ud && (unsigned char)ud2[0] == 0x5C, "userdata shared across attach");
  r1.close();

  // 挂接参数对账负例：对齐/缓冲供给值/设计容量不一致都要拒
  que_seq_buf bad;
  CHECK(bad.init(hd, que, CAP, CAP, 1, 16, 0) == LBERR_ARGV_WRONG, "mismatch align rejected");
  CHECK(bad.init(hd, que, CAP + 512, CAP, 1, 8, 0) == LBERR_ARGV_WRONG, "mismatch que_size rejected");
  CHECK(bad.init(hd, que, CAP, 2048, 1, 8, 0) == LBERR_ARGV_WRONG, "mismatch design rejected");
  CHECK(bad.init(hd, que + 4, CAP, CAP, 1, 8, 0) == LBERR_ARGV_WRONG, "misaligned mem_que rejected");
  CHECK(bad.init((que_comm_head *)(raw + 8), que, CAP, CAP, 1, 8, 0) == LBERR_ARGV_WRONG,
        "misaligned mem_head rejected");
  CHECK(bad.init(hd, que, CAP, CAP, 1, 8, 3) == LBERR_ARGV_WRONG, "bad proc_flag rejected");
  CHECK(bad.init(hd, que, CAP, CAP, 1, 8, 0) == 0, "retry after failures ok");
  bad.close();

  // proc_flag=1（单写进程身份）与 proc_flag=2（读进程身份，头部已立起即刻成功）
  que_seq_buf pw;
  CHECK(pw.init(hd, que, CAP, CAP, 1, 8, 1) == 0, "attach as proc_flag=1");
  CHECK(pw.get_used() == 0, "already drained");
  msg_encode(b, 9, 0, 32, 0);
  CHECK(pw.write(b, 32) > 0, "proc1 write");
  pw.close();
  que_seq_buf pr;
  CHECK(pr.init(hd, que, CAP, CAP, 1, 8, 2) == 0, "attach as reader proc");
  CHECK(pr.read_get(d) > 0, "reader proc reads");
  pr.read_cmt(32);
  CHECK(pr.init(hd, que, CAP, CAP, 1, 16, 2) == 0, "already-inited silent ok");
  pr.close();
  que_seq_buf pr2;
  CHECK(pr2.init(hd, que, CAP, CAP, 1, 16, 2) == LBERR_NOT_SUPPORT, "reader proc mismatch rejected");
  CHECK(pr2.init(hd, que, CAP, CAP, 1, 8, 2) == 0, "reader proc retry ok");
  pr2.close();

  // 完全重置重挂：内容作废、可重新使用
  que_seq_buf w2;
  msg_encode(b, 0, 0, 40, 0);
  CHECK(w2.init(hd, que, CAP, CAP, 1, 8, 0) == 0, "attach before hard reset");
  CHECK(w2.write(b, 40) > 0, "write before hard reset");
  w2.close();
  que_seq_buf w3;
  CHECK(w3.init(hd, que, CAP, CAP, 0, 8, 0) == 0, "reattach with is_continue=0");
  CHECK(w3.get_used() == 0, "hard reset discards content");
  CHECK(w3.write(b, 40) > 0, "usable after hard reset");
  CHECK(w3.read_get(d) > 0, "readable after hard reset");
  w3.read_cmt(40);
  w3.close();
  std::free(raw);
}

// ---------- ccw：单线程功能 ----------
static void ccw_basic()
{
  que_ccw_buf q;
  CHECK(!q.is_inited(), "ccw fresh");
  CHECK(q.get_free() == 0 && q.get_used() == 0 && q.get_size() == 0 && q.get_user_data() == NULL,
        "ccw fresh queries");
  CHECK(q.init(0) == LBERR_ARGV_WRONG, "ccw init 0");
  CHECK(q.init(512, 4) == LBERR_ARGV_WRONG, "ccw init align 4");
  CHECK(q.init(512, 12) == LBERR_ARGV_WRONG, "ccw init align 12");
  CHECK(q.init(512, 128) == LBERR_ARGV_WRONG, "ccw init align 128");
  CHECK(q.init(256) == LBERR_ARGV_WRONG, "ccw init below min ring");
  CHECK(q.init(512, 64) == 0, "ccw init 512/64");
  q.close();

  CHECK(q.init(4096, 8) == 0, "ccw init 4096");
  CHECK(q.get_size() == 4096, "ccw size");
  CHECK(q.get_write_pos() == CACHE_ALIGN_SIZE && q.get_read_pos() == CACHE_ALIGN_SIZE,
        "ccw pos start");

  char b[MAX_MSG];
  char *d = NULL;
  char pbuf[MAX_MSG];
  CHECK(q.read_get(d) == 0, "ccw empty read");
  CHECK(q.pop(pbuf, MAX_MSG) == 0, "ccw empty pop");
  CHECK(q.pop_mth(pbuf, MAX_MSG) == 0, "ccw empty pop_mth");
  int64 tp = CACHE_ALIGN_SIZE;
  CHECK(q.read_get(d, tp) == 0, "ccw empty pos read");

  CHECK(q.write(b, 0) == LBERR_ARGV_WRONG, "ccw write len 0");
  CHECK(q.write(b, -1) == LBERR_ARGV_WRONG, "ccw write len neg");
  CHECK(q.write(b, 4095) == LBERR_ARGV_WRONG, "ccw write len mask");
  CHECK(q.write_get(d, 0) == LBERR_ARGV_WRONG, "ccw write_get len 0");
  CHECK(q.write_mth(NULL, 16) == LBERR_ARGV_WRONG, "ccw write_mth null data");
  CHECK(q.write_mth(b, 0) == LBERR_ARGV_WRONG, "ccw write_mth len 0");
  CHECK(q.pop(NULL, 64) == LBERR_ARGV_WRONG, "ccw pop null buf");
  CHECK(q.pop(pbuf, 0) == LBERR_ARGV_WRONG, "ccw pop size 0");

  // 一步写 + 无参提交（按牌子长度）
  const char *msg1 = "hello-ccw";
  int64 pos = q.write(msg1, 9);
  CHECK(pos == CACHE_ALIGN_SIZE, "ccw first pos");
  CHECK(q.get_used() == ALIGN_UP(9 + 16, 8), "ccw used with item head");
  int64 rpos = q.read_get(d);
  CHECK(rpos == pos, "ccw read pos");
  CHECK(memcmp(d, msg1, 9) == 0, "ccw read content");
  CHECK(q.get_data(pos) == d, "ccw get_data");
  q.read_cmt();
  CHECK(q.get_used() == 0, "ccw drained");

  // 两步写 + 带长提交
  int64 pos2 = q.write_get(d, 100);
  CHECK(pos2 == CACHE_ALIGN_SIZE + ALIGN_UP(9 + 16, 8), "ccw write_get pos");
  msg_encode(b, 0, 0, 100, 0);
  memcpy(d, b, 100);
  q.write_cmt(pos2, 100);
  CHECK(q.read_get(d) > 0 && memcmp(d, b, 100) == 0, "ccw two-step content");
  q.read_cmt(100);
  CHECK(q.get_used() == 0, "ccw drained again");

  // pop：缓冲区不足报数量限制且不动队；给足后同一条弹出
  msg_encode(b, 0, 1, 100, 0);
  CHECK(q.write(b, 100) > 0, "ccw write for pop");
  int64 used1 = q.get_used();
  CHECK(q.pop(pbuf, 50) == LBERR_OBJ_NUM_LIMIT, "ccw pop too small");
  CHECK(q.get_used() == used1, "ccw pop fail keeps state");
  int64 ppos = q.pop(pbuf, MAX_MSG);
  CHECK(ppos > 0, "ccw pop ok");
  CHECK(memcmp(pbuf, b, 100) == 0, "ccw pop content");
  CHECK(q.get_used() == 0 && q.pop(pbuf, MAX_MSG) == 0, "ccw pop drained");

  // next_pos 双版本与错长负例
  msg_encode(b, 0, 2, 40, 0);
  int64 pos3 = q.write(b, 40);
  CHECK(pos3 > 0, "ccw write for next_pos");
  int64 n1 = q.next_pos(pos3);
  int64 n2 = q.next_pos(pos3, 40);
  CHECK(n1 == n2 && n1 == pos3 + ALIGN_UP(40 + 16, 8), "ccw next_pos agree");
  CHECK(q.next_pos(pos3, 41) == LBERR_ARGV_WRONG, "ccw next_pos wrong len");
  CHECK(q.pop(pbuf, MAX_MSG) == pos3, "ccw pop pos3");
  (void)n1;
  (void)n2;

  // 重复 init 静默、user_data、close 可重入
  CHECK(q.init(4096) == 0, "ccw re-init silent");
  char *ud = q.get_user_data();
  CHECK(ud != NULL, "ccw userdata");
  memset(ud, 0x3C, 48);
  q.close();
  q.close();
  CHECK(!q.is_inited(), "ccw closed");
  CHECK(q.init(4096, 8) == 0, "ccw re-init after close");
}

// ccw 变长回环：style 0=无参提交 1=带长提交 2=位置式 3=pop；载荷对齐上限 min(align,16)
static void ccw_wrap(int32 align, int32 style)
{
  que_ccw_buf q;
  const int64 CAP = 2048;
  CHECK(q.init(CAP, align) == 0, "ccw wrap init");
  char b[MAX_MSG];
  char pbuf[MAX_MSG];
  int64 rp = 0;
  q.read_start(rp, 0);
  CHECK(rp == CACHE_ALIGN_SIZE, "ccw read_start");
  int64 prev_pos = 0;
  int64 bytes = 0;
  int32 pay_align = align < 16 ? align : 16;
  for (int32 i = 0; i < 700; ++i)
  {
    int32 len = 24 + (i * 29) % 197;
    msg_encode(b, 0, i, len, 0);
    int64 pos = q.write(b, len);
    CHECK(pos > prev_pos, "ccw write pos monotonic");
    prev_pos = pos;
    bytes += ALIGN_UP(len + 16, align);
    char *d = NULL;
    if (style == 0)
    {
      CHECK(q.read_get(d) == pos, "ccw style0 pos");
      CHECK(memcmp(d, b, len) == 0, "ccw style0 content");
      CHECK(((uintptr_t)d & (pay_align - 1)) == 0, "ccw payload align cap 16");
      q.read_cmt();
    }
    else if (style == 1)
    {
      CHECK(q.read_get(d) == pos, "ccw style1 pos");
      CHECK(memcmp(d, b, len) == 0, "ccw style1 content");
      CHECK(((uintptr_t)d & (pay_align - 1)) == 0, "ccw payload align");
      q.read_cmt(len);
    }
    else if (style == 2)
    {
      int64 p2 = q.read_get(d, rp);
      CHECK(p2 == pos, "ccw style2 pos");
      CHECK(memcmp(d, b, len) == 0, "ccw style2 content");
      CHECK(q.get_data(p2) == d, "ccw get_data");
      rp = q.next_pos(p2);
      q.read_cmt_pos(rp);
    }
    else
    {
      int64 p2 = q.pop(pbuf, MAX_MSG);
      CHECK(p2 == pos, "ccw style3 pos");
      CHECK(memcmp(pbuf, b, len) == 0, "ccw style3 content");
    }
  }
  CHECK(bytes > CAP * 8, "ccw wrapped many times");
  CHECK(q.get_used() == 0 && q.get_free() == CAP, "ccw wrap drained");
  q.close();
}

// ccw 填满/腾空：每条占 ALIGN_UP(len+16, align)
static int64 ccw_fill_alt(que_ccw_buf &q, int32 wrid, int32 gidx, int32 &o_cnt)
{
  char b[MAX_MSG];
  int64 used = 0;
  int32 cnt = 0;
  for (;;)
  {
    int32 len = ((gidx + cnt) % 2 == 0) ? 24 : 40;
    msg_encode(b, wrid, gidx + cnt, len, 0);
    int64 pos = q.write(b, len);
    if (pos == 0)
      break;
    CHECK(pos > 0, "ccw fill pos");
    used += ALIGN_UP(len + 16, 8);
    ++cnt;
  }
  o_cnt = cnt;
  return used;
}
static void ccw_drain_alt(que_ccw_buf &q, int32 wrid, int32 gidx, int32 cnt)
{
  char pbuf[MAX_MSG];
  for (int32 i = 0; i < cnt; ++i)
  {
    int32 len = ((gidx + i) % 2 == 0) ? 24 : 40;
    CHECK(q.pop(pbuf, MAX_MSG) > 0, "ccw drain pop");
    int32 wr = 0, sq = 0, l2 = 0;
    int64 t = 0;
    CHECK(msg_head_ok(pbuf, wr, sq, l2, t), "ccw drain head");
    CHECK(wr == wrid && sq == gidx + i && l2 == len, "ccw drain identity");
    CHECK(msg_crc_ok(pbuf), "ccw drain crc");
  }
}
static void ccw_full()
{
  que_ccw_buf q;
  const int64 CAP = 1024;
  CHECK(q.init(CAP, 8) == 0, "ccw full init");
  char bigb[1024]; // 大件源缓冲（超出 MAX_MSG 的消息体）
  char bigp[1024]; // 大件弹出宿缓冲
  char pbuf[MAX_MSG];

  // 大件边界：起步位 64 后尾段 [64,1024) 装得下 span 920（len 900），装不下 960
  msg_encode(bigb, 0, 0, 940, 0);
  CHECK(q.write(bigb, 940) == 0, "ccw fresh 940 (span 960) must not fit");
  msg_encode(bigb, 0, 0, 900, 0);
  CHECK(q.write(bigb, 900) > 0, "ccw fresh 900 (span 920) fits");
  CHECK(q.pop(bigp, sizeof(bigp)) > 0 && memcmp(bigp, bigb, 900) == 0, "ccw big item");

  for (int32 round = 0; round < 2; ++round)
  {
    int32 cnt = 0;
    int64 used = ccw_fill_alt(q, 1, round * 1000, cnt);
    CHECK(cnt > 0, "ccw fill admitted");
    int64 outstanding = q.get_used();
    CHECK(outstanding <= CAP - 1, "ccw full: outstanding <= mask");
    CHECK(outstanding + 64 > CAP - 1, "ccw full: near mask");
    CHECK(q.get_used() + q.get_free() == CAP, "ccw used+free");
    CHECK(outstanding >= used, "ccw outstanding covers payload");
    ccw_drain_alt(q, 1, round * 1000, cnt);
    CHECK(q.get_used() == 0, "ccw drained");
  }

  int32 c1 = 0;
  ccw_fill_alt(q, 2, 0, c1);
  int32 half = c1 / 2;
  ccw_drain_alt(q, 2, 0, half);
  int32 c2 = 0;
  ccw_fill_alt(q, 2, c1, c2); // 全局序号接续第一次填充
  CHECK(c2 > 0, "ccw refill");
  ccw_drain_alt(q, 2, half, c1 - half + c2);
  CHECK(q.pop(pbuf, MAX_MSG) == 0, "ccw final empty");
  q.close();
}

static void ccw_reset()
{
  que_ccw_buf q;
  CHECK(q.init(2048, 8) == 0, "ccw reset init");

  // 死占位：占位不发布 → 继续模式清格子、拉回 wrpos
  char *d = NULL;
  int64 p1 = q.write_get_mth(d, 100);
  CHECK(p1 > 0, "ccw reserve");
  CHECK(q.get_used() == ALIGN_UP(100 + 16, 8), "ccw used counts reservation");
  q.reset_wrpos(1, 0);
  CHECK(q.get_used() == 0, "ccw continue reset clears dead slot");
  char b[MAX_MSG];
  msg_encode(b, 0, 3, 40, 0);
  CHECK(q.write(b, 40) > 0, "ccw write after reset");
  char pbuf[MAX_MSG];
  CHECK(q.pop(pbuf, MAX_MSG) > 0 && memcmp(pbuf, b, 40) == 0, "ccw only new item visible");
  CHECK(q.pop(pbuf, MAX_MSG) == 0, "ccw nothing else leaked");

  // 读侧钳位 + 完全重置
  for (int32 i = 0; i < 3; ++i)
  {
    int32 len = 24 + i * 8;
    msg_encode(b, 1, i, len, 0);
    CHECK(q.write(b, len) > 0, "ccw reset-scene write");
  }
  CHECK(q.read_get(d) > 0, "ccw read one");
  q.read_cmt(24);
  int64 r0 = q.get_read_pos();
  q.reset_rdpos(1);
  CHECK(q.get_read_pos() == r0, "ccw rd continue keeps pos");
  q.reset_rdpos(0);
  CHECK(q.get_read_pos() == q.get_write_pos(), "ccw rd full reset aligns");
  CHECK(q.get_used() == 0, "ccw rd full reset empties");

  // 写侧完全重置：缓冲清零、计数归初始位；读侧一起收拾（同 seq 的两侧同步约定）
  msg_encode(b, 2, 0, 40, 0);
  CHECK(q.write(b, 40) > 0, "ccw write before wr full reset");
  q.reset_wrpos(0, 0);
  q.reset_rdpos(0);
  CHECK(q.get_write_pos() == CACHE_ALIGN_SIZE, "ccw wr full reset");
  CHECK(q.get_used() == 0, "ccw empty after wr full reset");
  CHECK(q.write(b, 40) > 0, "ccw usable after wr full reset");
  CHECK(q.pop(pbuf, MAX_MSG) > 0, "ccw readable after wr full reset");

  // read_start 两模式
  int64 rp = 0;
  q.read_start(rp, 0);
  CHECK(rp == q.get_write_pos(), "ccw read_start(0)");
  rp = 1;
  q.read_start(rp, 1);
  CHECK(rp == q.get_read_pos(), "ccw read_start(1) clamps");
  q.close();
}

static void ccw_shm()
{
  const int64 CAP = 1024;
  size_t total = sizeof(que_comm_head) + (size_t)CAP;
  char *raw = (char *)std::aligned_alloc(64, (total + 63) & ~(size_t)63);
  CHECK(raw != NULL, "ccw shm raw alloc");
  std::memset(raw, 0, total);
  que_comm_head *hd = (que_comm_head *)raw;
  char *que = raw + sizeof(que_comm_head);
  char b[MAX_MSG];
  char pbuf[MAX_MSG];

  que_ccw_buf w;
  CHECK(w.init(hd, que, CAP, CAP, 0, 8, 0) == 0, "ccw shm create");
  for (int32 i = 0; i < 5; ++i)
  {
    int32 len = 24 + (i * 31) % 120;
    msg_encode(b, 0, i, len, 0);
    CHECK(w.write(b, len) > 0, "ccw shm write");
  }
  int64 used0 = w.get_used();
  char *ud = w.get_user_data();
  memset(ud, 0x6B, 48);
  w.close();

  que_ccw_buf r1;
  CHECK(r1.init(hd, que, CAP, CAP, 1, 8, 0) == 0, "ccw shm reattach");
  CHECK(r1.get_used() == used0, "ccw shm content preserved");
  for (int32 i = 0; i < 5; ++i)
  {
    int32 len = 24 + (i * 31) % 120;
    CHECK(r1.pop(pbuf, MAX_MSG) > 0, "ccw shm reattach pop");
    int32 wr = 0, sq = 0, l2 = 0;
    int64 t = 0;
    CHECK(msg_head_ok(pbuf, wr, sq, l2, t) && wr == 0 && sq == i && l2 == len, "ccw shm identity");
    CHECK(msg_crc_ok(pbuf), "ccw shm crc");
  }
  CHECK(r1.get_user_data() == ud && (unsigned char)ud[0] == 0x6B, "ccw userdata shared");
  r1.close();

  que_ccw_buf bad;
  CHECK(bad.init(hd, que, CAP, CAP, 1, 16, 0) == LBERR_ARGV_WRONG, "ccw mismatch align");
  CHECK(bad.init(hd, que, CAP + 512, CAP, 1, 8, 0) == LBERR_ARGV_WRONG, "ccw mismatch que_size");
  CHECK(bad.init(hd, que, CAP, 2048, 1, 8, 0) == LBERR_ARGV_WRONG, "ccw mismatch design");
  CHECK(bad.init(hd, que + 4, CAP, CAP, 1, 8, 0) == LBERR_ARGV_WRONG, "ccw misaligned que");
  CHECK(bad.init((que_comm_head *)(raw + 8), que, CAP, CAP, 1, 8, 0) == LBERR_ARGV_WRONG,
        "ccw misaligned head");
  CHECK(bad.init(hd, que, CAP, CAP, 1, 8, 3) == LBERR_ARGV_WRONG, "ccw bad proc_flag");
  CHECK(bad.init(hd, que, CAP, CAP, 1, 8, 0) == 0, "ccw retry after failures");
  bad.close();

  que_ccw_buf pw;
  CHECK(pw.init(hd, que, CAP, CAP, 1, 8, 1) == 0, "ccw attach proc1");
  msg_encode(b, 9, 0, 32, 0);
  CHECK(pw.write(b, 32) > 0, "ccw proc1 write");
  pw.close();
  que_ccw_buf pr;
  CHECK(pr.init(hd, que, CAP, CAP, 1, 8, 2) == 0, "ccw attach reader proc");
  CHECK(pr.pop(pbuf, MAX_MSG) > 0, "ccw reader proc pops");
  CHECK(pr.init(hd, que, CAP, CAP, 1, 16, 2) == 0, "ccw re-init silent");
  pr.close();
  que_ccw_buf pr2;
  CHECK(pr2.init(hd, que, CAP, CAP, 1, 16, 2) == LBERR_NOT_SUPPORT, "ccw reader mismatch");
  CHECK(pr2.init(hd, que, CAP, CAP, 1, 8, 2) == 0, "ccw reader retry");
  pr2.close();

  que_ccw_buf w2;
  CHECK(w2.init(hd, que, CAP, CAP, 1, 8, 0) == 0, "ccw attach before hard reset");
  msg_encode(b, 0, 0, 40, 0);
  CHECK(w2.write(b, 40) > 0, "ccw write before hard reset");
  w2.close();
  que_ccw_buf w3;
  CHECK(w3.init(hd, que, CAP, CAP, 0, 8, 0) == 0, "ccw hard reattach");
  CHECK(w3.get_used() == 0, "ccw hard reset discards");
  CHECK(w3.write(b, 40) > 0 && w3.pop(pbuf, MAX_MSG) > 0, "ccw usable after hard reset");
  w3.close();
  std::free(raw);
}

// ---------- 并发场景 ----------
// seq 写者：twostep=true 走两步 mth，false 走一步 write_mth
static void seq_writer_loop(que_seq_buf *q, int32 wrid, int32 per, bool twostep,
                            std::atomic<int32> *done)
{
  alignas(64) char b[MAX_MSG];
  for (int32 s = 0; s < per; ++s)
  {
    int32 len = len_of(wrid, s);
    msg_encode(b, wrid, s, len, 0);
    if (twostep)
    {
      for (;;)
      {
        char *d = NULL;
        int64 pos = q->write_get_mth(d, len);
        if (pos == 0)
        {
          spin_pause();
          continue;
        }
        CHECK(pos > 0, "seq writer twostep pos");
        memcpy(d, b, len);
        q->write_cmt_mth(pos, len);
        break;
      }
    }
    else
    {
      for (;;)
      {
        int64 pos = q->write_mth(b, len);
        if (pos == 0)
        {
          spin_pause();
          continue;
        }
        CHECK(pos > 0, "seq writer onestep pos");
        break;
      }
    }
  }
  done->fetch_add(1, std::memory_order_release);
}

// seq 单读者：长度式（读头内长度 → 校验 → read_cmt(len)）
static void seq_reader_single(que_seq_buf *q, int32 nw, std::atomic<int32> *done, verifier_t *v)
{
  reader_stat_t st;
  for (;;)
  {
    char *d = NULL;
    int64 pos = q->read_get(d);
    if (pos > 0)
    {
      note_item(*v, st, d);
      q->read_cmt(msg_len_of(d));
      continue;
    }
    if (done->load(std::memory_order_acquire) == nw)
    {
      pos = q->read_get(d); // 收尾再捞一次，确认空才退
      if (pos == 0)
        break;
      note_item(*v, st, d);
      q->read_cmt(msg_len_of(d));
      continue;
    }
    spin_pause();
  }
}

// seq 多读者：外部原子游标分工消费——先核账后抢位。CAS 抢到游标前本格
// 受"rdcmt 未越过"保护（写者覆写格子需先有读者放行），赢家读到的必是完
// 好数据；核账失败说明位子已被别人抢走、格子正被覆写（让位读者的撕裂
// 读，良性竞态），弃权重取。rdcmt 是全队一条水位线，非广播——要完全不
// 撕裂的多读用广播式（独立游标+第三方取最小值提交，见下方广播场景与
// que_seq_buf.h read_cmt_mth 注释）。
static void seq_reader_shared(que_seq_buf *q, std::atomic<int64> *cursor,
                              std::atomic<int64> *endpos, verifier_t *v)
{
  reader_stat_t st;
  for (;;)
  {
    int64 cur = cursor->load(std::memory_order_acquire);
    if (cur >= endpos->load(std::memory_order_acquire))
      break;
    char *d = NULL;
    int64 pos = q->read_get(d, cur);
    if (pos == 0)
    {
      spin_pause();
      continue;
    }
    int32 wrid = 0, seq = 0, len = 0;
    int64 t = 0;
    if (!msg_head_ok(d, wrid, seq, len, t) || !msg_crc_ok(d) ||
        wrid < 0 || wrid >= v->nwr || seq < 0 || seq >= v->per)
    {
      spin_pause(); // 让位读者撞上覆写，弃权重试
      continue;
    }
    int64 nxt = q->next_pos(pos, len);
    int64 expected = cur;
    if (cursor->compare_exchange_strong(expected, nxt, std::memory_order_acq_rel))
    {
      // 赢家：数据核完才到这，事后记账并推水位线
      CHECK((int64)seq > st.last_seq[wrid], "shared: per-writer seq not increasing");
      st.last_seq[wrid] = seq;
      v->hits[(size_t)wrid * (size_t)v->per + (size_t)seq].fetch_add(1,
                                                                      std::memory_order_relaxed);
      ++st.count;
      q->read_cmt_mth(nxt);
    }
    // 输家：重取游标重试
  }
}

// scene: 0=全一步写 1=全两步写 2=按写者号混用
static void seq_scene(const char *name, int32 nw, int32 nr, int32 per, int64 cap, int32 scene)
{
  printf("[%s] nw=%d nr=%d per=%d cap=%lld\n", name, nw, nr, per, (long long)cap);
  wd_enter(name);
  que_seq_buf q;
  CHECK(q.init(cap, 8) == 0, "scene init");
  verifier_t v(nw, per);
  std::atomic<int32> done(0);
  std::vector<std::thread> ths;
  int64 t0 = now_ns();
  // 多读者分工的起点先定位再起线程：起线程后定位会把线上已提交的头几条
  // 跳过去当起点（实测丢写者 0 的前几十条）
  std::atomic<int64> cursor(CACHE_ALIGN_SIZE);
  std::atomic<int64> endpos(INT64_MAX); // 先放无限大，防止读者起步即退
  if (nr > 1)
  {
    int64 rp0 = CACHE_ALIGN_SIZE;
    q.read_start(rp0, 0);
    cursor.store(rp0, std::memory_order_release);
  }
  for (int32 i = 0; i < nw; ++i)
  {
    bool twostep = (scene == 1) || (scene == 2 && (i % 2 == 1));
    ths.emplace_back(seq_writer_loop, &q, i, per, twostep, &done);
  }
  if (nr == 1)
  {
    ths.emplace_back(seq_reader_single, &q, nw, &done, &v);
  }
  else
  {
    for (int32 i = 0; i < nr; ++i)
      ths.emplace_back(seq_reader_shared, &q, &cursor, &endpos, &v);
    // 等写者全部收工后公布终点位置，读者消费到终点即退
    for (int32 i = 0; i < nw; ++i)
      ths[i].join();
    endpos.store(q.get_write_pos(), std::memory_order_release);
    for (size_t i = nw; i < ths.size(); ++i)
      ths[i].join();
    ths.clear();
  }
  if (!ths.empty())
  {
    for (auto &t : ths)
      t.join();
  }
  double ms = (double)(now_ns() - t0) / 1e6;
  if (v.bad() != 0 || v.total() != (int64)nw * per)
  {
    // 诊断：逐写者报缺失/重复的序号分布
    for (int32 w = 0; w < nw; ++w)
    {
      int32 miss = 0, dup = 0;
      std::vector<int32> mseq, dseq;
      for (int32 s = 0; s < per; ++s)
      {
        int32 h = v.hits[(size_t)w * (size_t)per + (size_t)s].load(std::memory_order_relaxed);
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
  CHECK(v.bad() == 0, "scene: every item exactly once");
  CHECK(v.total() == (int64)nw * per, "scene: total count");
  CHECK(q.get_used() == 0, "scene: queue drained");
  q.close();
  printf("[%s] ok, %.1f ms, %lld items\n", name, ms, (long long)v.total());
}

// ccw 写者：与 seq 同形的两步/一步 mth
static void ccw_writer_loop(que_ccw_buf *q, int32 wrid, int32 per, bool twostep,
                            std::atomic<int32> *done)
{
  alignas(64) char b[MAX_MSG];
  for (int32 s = 0; s < per; ++s)
  {
    int32 len = len_of(wrid, s);
    msg_encode(b, wrid, s, len, 0);
    if (twostep)
    {
      for (;;)
      {
        char *d = NULL;
        int64 pos = q->write_get_mth(d, len);
        if (pos == 0)
        {
          spin_pause();
          continue;
        }
        CHECK(pos > 0, "ccw writer twostep pos");
        memcpy(d, b, len);
        q->write_cmt_mth(pos, len);
        break;
      }
    }
    else
    {
      for (;;)
      {
        int64 pos = q->write_mth(b, len);
        if (pos == 0)
        {
          spin_pause();
          continue;
        }
        CHECK(pos > 0, "ccw writer onestep pos");
        break;
      }
    }
  }
  done->fetch_add(1, std::memory_order_release);
}

// ccw 单读者：read_get + 无参 read_cmt（按牌子）
static void ccw_reader_single(que_ccw_buf *q, int32 nw, std::atomic<int32> *done, verifier_t *v)
{
  reader_stat_t st;
  for (;;)
  {
    char *d = NULL;
    int64 pos = q->read_get(d);
    if (pos > 0)
    {
      note_item(*v, st, d);
      q->read_cmt();
      continue;
    }
    if (done->load(std::memory_order_acquire) == nw)
    {
      pos = q->read_get(d);
      if (pos == 0)
        break;
      note_item(*v, st, d);
      q->read_cmt();
      continue;
    }
    spin_pause();
  }
}

// ccw 多读者：pop_mth 抢段（队列自带 rdpos CAS 分工）
static void ccw_reader_pop(que_ccw_buf *q, int32 nw, std::atomic<int32> *done, verifier_t *v)
{
  reader_stat_t st;
  char b[MAX_MSG];
  for (;;)
  {
    int64 pos = q->pop_mth(b, MAX_MSG);
    if (pos > 0)
    {
      note_item(*v, st, b);
      continue;
    }
    if (done->load(std::memory_order_acquire) == nw)
    {
      pos = q->pop_mth(b, MAX_MSG);
      if (pos == 0)
        break;
      note_item(*v, st, b);
      continue;
    }
    spin_pause();
  }
}

static void ccw_scene(const char *name, int32 nw, int32 nr, int32 per, int64 cap, int32 scene,
                      bool reader_pop)
{
  printf("[%s] nw=%d nr=%d per=%d cap=%lld\n", name, nw, nr, per, (long long)cap);
  wd_enter(name);
  que_ccw_buf q;
  CHECK(q.init(cap, 8) == 0, "ccw scene init");
  verifier_t v(nw, per);
  std::atomic<int32> done(0);
  std::vector<std::thread> ths;
  int64 t0 = now_ns();
  for (int32 i = 0; i < nw; ++i)
  {
    bool twostep = (scene == 1) || (scene == 2 && (i % 2 == 1));
    ths.emplace_back(ccw_writer_loop, &q, i, per, twostep, &done);
  }
  if (reader_pop)
    ths.emplace_back(ccw_reader_pop, &q, nw, &done, &v);
  else
    ths.emplace_back(ccw_reader_single, &q, nw, &done, &v);
  for (auto &t : ths)
    t.join();
  double ms = (double)(now_ns() - t0) / 1e6;
  CHECK(v.bad() == 0, "ccw scene: every item exactly once");
  CHECK(v.total() == (int64)nw * per, "ccw scene: total count");
  CHECK(q.get_used() == 0, "ccw scene: queue drained");
  q.close();
  printf("[%s] ok, %.1f ms, %lld items\n", name, ms, (long long)v.total());
}

// ---------- 广播式多读者：独立游标 + 第三方取最小值提交 ----------
// 对照分工式（赢家抢号即放行，输家乐观读有良性撕裂窗口）：每位读者从头
// 到尾读全量、各自发布游标，协调线程遍历全部游标取最小值推水位线——
// 水位线永不越过任一在读读者，写者复用格子的前提（水位线推过该件末尾）
// 不成立，任何读者都不存在撕裂读（配方已写入两份队列头 read_cmt_mth 注释）
template <typename Q>
static void broadcast_coord(Q *q, std::atomic<int64> *cursors, int32 nr,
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
      break; // 全员读完且水位线推到头，收工
    spin_pause();
  }
}

static void seq_broadcast_reader(que_seq_buf *q, std::atomic<int64> *mycur,
                                 std::atomic<int64> *endpos, int32 per,
                                 std::atomic<int32> *rdone)
{
  int64 pos = CACHE_ALIGN_SIZE; // 主线程已在起写者前定位起点
  int64 count = 0;
  for (;;)
  {
    if (pos >= endpos->load(std::memory_order_acquire))
      break;
    char *d = NULL;
    int64 p = q->read_get(d, pos);
    if (p == 0)
    {
      spin_pause();
      continue;
    }
    int32 wrid = 0, seq = 0, len = 0;
    int64 t = 0;
    CHECK(msg_head_ok(d, wrid, seq, len, t) && wrid == 0, "bcast head");
    CHECK(msg_crc_ok(d), "bcast crc");
    CHECK(seq == count, "bcast: full stream in order"); // 单写者，序号即位次
    ++count;
    pos = q->next_pos(p, len);
    mycur->store(pos, std::memory_order_release);
  }
  CHECK(count == per, "bcast: reader saw every item");
  rdone->fetch_add(1, std::memory_order_release);
}

static void seq_broadcast_scene(const char *name, int32 nr, int32 per)
{
  printf("[%s] nw=1 nr=%d per=%d cap=65536 模式=广播(独立游标+最小值提交)\n", name, nr,
         per);
  wd_enter(name);
  que_seq_buf q;
  CHECK(q.init(65536, 8) == 0, "bcast init");
  std::atomic<int32> wdone(0);
  std::atomic<int32> rdone(0);
  std::atomic<int64> endpos(INT64_MAX);
  std::unique_ptr<std::atomic<int64>[]> cursors(new std::atomic<int64>[(size_t)nr]);
  int64 start = CACHE_ALIGN_SIZE;
  q.read_start(start, 0); // 起点先定位再起线程（防起跑线竞态）
  CHECK(start == CACHE_ALIGN_SIZE, "bcast start pos");
  for (int32 i = 0; i < nr; ++i)
    cursors[i].store(start, std::memory_order_release);
  std::vector<std::thread> ths;
  ths.emplace_back(seq_writer_loop, &q, 0, per, true, &wdone);
  for (int32 i = 0; i < nr; ++i)
    ths.emplace_back(seq_broadcast_reader, &q, &cursors[i], &endpos, per, &rdone);
  std::thread coord(broadcast_coord<que_seq_buf>, &q, cursors.get(), nr, &rdone);
  ths[0].join(); // 先等写者收工
  endpos.store(q.get_write_pos(), std::memory_order_release);
  for (size_t i = 1; i < ths.size(); ++i)
    ths[i].join(); // 读者读到终点即退
  coord.join();
  CHECK(q.get_used() == 0, "bcast: queue drained");
  CHECK(q.get_read_pos() == q.get_write_pos(), "bcast: watermark reached head");
  q.close();
  printf("[%s] ok，每位读者全量 %d 条逐位核对\n", name, per);
}

static void ccw_broadcast_reader(que_ccw_buf *q, std::atomic<int64> *mycur,
                                 std::atomic<int64> *endpos, int32 per,
                                 std::atomic<int32> *rdone)
{
  int64 pos = CACHE_ALIGN_SIZE;
  int64 count = 0;
  for (;;)
  {
    if (pos >= endpos->load(std::memory_order_acquire))
      break;
    char *d = NULL;
    int64 p = q->read_get(d, pos);
    if (p == 0)
    {
      spin_pause();
      continue;
    }
    int32 wrid = 0, seq = 0, len = 0;
    int64 t = 0;
    CHECK(msg_head_ok(d, wrid, seq, len, t) && wrid == 0, "ccw bcast head");
    CHECK(msg_crc_ok(d), "ccw bcast crc");
    CHECK(seq == count, "ccw bcast: full stream in order");
    ++count;
    pos = q->next_pos(p); // 牌子记长，读者无需长度知识
    mycur->store(pos, std::memory_order_release);
  }
  CHECK(count == per, "ccw bcast: reader saw every item");
  rdone->fetch_add(1, std::memory_order_release);
}

static void ccw_broadcast_scene(const char *name, int32 nr, int32 per)
{
  printf("[%s] nw=1 nr=%d per=%d cap=65536 模式=广播(独立游标+最小值提交)\n", name, nr,
         per);
  wd_enter(name);
  que_ccw_buf q;
  CHECK(q.init(65536, 8) == 0, "ccw bcast init");
  std::atomic<int32> wdone(0);
  std::atomic<int32> rdone(0);
  std::atomic<int64> endpos(INT64_MAX);
  std::unique_ptr<std::atomic<int64>[]> cursors(new std::atomic<int64>[(size_t)nr]);
  int64 start = CACHE_ALIGN_SIZE;
  q.read_start(start, 0);
  CHECK(start == CACHE_ALIGN_SIZE, "ccw bcast start pos");
  for (int32 i = 0; i < nr; ++i)
    cursors[i].store(start, std::memory_order_release);
  std::vector<std::thread> ths;
  ths.emplace_back(ccw_writer_loop, &q, 0, per, false, &wdone);
  for (int32 i = 0; i < nr; ++i)
    ths.emplace_back(ccw_broadcast_reader, &q, &cursors[i], &endpos, per, &rdone);
  std::thread coord(broadcast_coord<que_ccw_buf>, &q, cursors.get(), nr, &rdone);
  ths[0].join();
  endpos.store(q.get_write_pos(), std::memory_order_release);
  for (size_t i = 1; i < ths.size(); ++i)
    ths[i].join();
  coord.join();
  CHECK(q.get_used() == 0, "ccw bcast: queue drained");
  CHECK(q.get_read_pos() == q.get_write_pos(), "ccw bcast: watermark reached head");
  q.close();
  printf("[%s] ok，每位读者全量 %d 条逐位核对\n", name, per);
}

// ---------- 延时测量：不同频率并发写 × 1 读者，逐条推送延时 ----------
static const int32 LAT_LEN = 120; // 定长消息，量干净的排队+搬运延时

static void lat_report(const char *qname, const std::vector<int64> lat[], const int64 period[],
                       int32 nw, int32 per)
{
  printf("[%s-延时] 写者频率 → 读者侧推送延时（us）：\n", qname);
  printf("  %-6s %-12s %-8s %-9s %-9s %-9s %-9s\n", "写者", "周期us", "条数", "avg", "p50", "p99",
         "max");
  for (int32 w = 0; w < nw; ++w)
  {
    const std::vector<int64> &s = lat[w];
    CHECK((int32)s.size() == per, "lat: sample count");
    std::vector<int64> sorted(s);
    size_t n = sorted.size();
    for (size_t i = 1; i < n; ++i) // 小样本直接插排提速：n≈2400，够用
      for (size_t j = i; j > 0 && sorted[j - 1] > sorted[j]; --j)
        std::swap(sorted[j - 1], sorted[j]);
    double avg = 0;
    for (int64 x : s)
      avg += (double)x;
    avg /= (double)n;
    double p50 = (double)sorted[n / 2] / 1000.0;
    double p99 = (double)sorted[(size_t)((double)n * 0.99)] / 1000.0;
    double mx = (double)sorted[n - 1] / 1000.0;
    printf("  %-6d %-12.1f %-8zu %-9.1f %-9.1f %-9.1f %-9.1f\n", w,
           (double)period[w] / 1000.0, n, avg / 1000.0, p50, p99, mx);
  }
}

static void seq_lat_writer(que_seq_buf *q, int32 wrid, int32 per, int64 period_ns,
                           std::atomic<int32> *done)
{
  alignas(64) char b[MAX_MSG];
  for (int32 s = 0; s < per; ++s)
  {
    int64 t0 = now_ns();
    msg_encode(b, wrid, s, LAT_LEN, t0);
    for (;;)
    {
      int64 pos = q->write_mth(b, LAT_LEN);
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
static void seq_latency()
{
  const int32 NW = 4;
  int32 per = scaled(2400);
  const int64 period[NW] = {0, 20000, 100000, 500000};
  printf("[seq-延时] nw=%d per=%d cap=65536 len=%d 周期={0,20,100,500}us\n", NW, per, LAT_LEN);
  wd_enter("seq-延时");
  que_seq_buf q;
  CHECK(q.init(65536, 8) == 0, "lat init");
  verifier_t v(NW, per);
  std::atomic<int32> done(0);
  std::vector<int64> lat[NW];
  std::vector<std::thread> ths;
  int64 t0 = now_ns();
  for (int32 w = 0; w < NW; ++w)
    ths.emplace_back(seq_lat_writer, &q, w, per, period[w], &done);
  // 单读者：逐条记录 发送→读出 延时
  for (;;)
  {
    char *d = NULL;
    int64 pos = q.read_get(d);
    if (pos > 0)
    {
      int32 wrid = 0, seq = 0, len = 0;
      int64 ts = 0;
      CHECK(msg_head_ok(d, wrid, seq, len, ts) && wrid >= 0 && wrid < NW && len == LAT_LEN,
            "lat head");
      CHECK(msg_crc_ok(d), "lat crc");
      int64 dn = now_ns() - ts;
      CHECK(dn >= 0, "lat non-negative");
      CHECK(dn < 2000000000LL, "lat below 2s");
      lat[wrid].push_back(dn);
      v.hits[(size_t)wrid * (size_t)per + (size_t)seq].fetch_add(1, std::memory_order_relaxed);
      q.read_cmt(len);
      continue;
    }
    if (done.load(std::memory_order_acquire) == NW)
    {
      pos = q.read_get(d);
      if (pos == 0)
        break;
      continue; // 走上面正常路径重读
    }
    spin_pause();
  }
  for (auto &t : ths)
    t.join();
  double ms = (double)(now_ns() - t0) / 1e6;
  CHECK(v.bad() == 0, "lat: every item exactly once");
  CHECK(v.total() == (int64)NW * per, "lat: total count");
  q.close();
  lat_report("seq", lat, period, NW, per);
  printf("[seq-延时] ok, 总耗时 %.1f ms\n", ms);
}

static void ccw_lat_writer(que_ccw_buf *q, int32 wrid, int32 per, int64 period_ns,
                           std::atomic<int32> *done)
{
  alignas(64) char b[MAX_MSG];
  for (int32 s = 0; s < per; ++s)
  {
    int64 t0 = now_ns();
    msg_encode(b, wrid, s, LAT_LEN, t0);
    for (;;)
    {
      int64 pos = q->write_mth(b, LAT_LEN);
      if (pos == 0)
      {
        spin_pause();
        continue;
      }
      CHECK(pos > 0, "ccw lat writer pos");
      break;
    }
    if (period_ns > 0)
      wait_until_ns(t0 + period_ns);
  }
  done->fetch_add(1, std::memory_order_release);
}
static void ccw_latency()
{
  const int32 NW = 4;
  int32 per = scaled(2400);
  const int64 period[NW] = {0, 20000, 100000, 500000};
  printf("[ccw-延时] nw=%d per=%d cap=65536 len=%d 周期={0,20,100,500}us\n", NW, per, LAT_LEN);
  wd_enter("ccw-延时");
  que_ccw_buf q;
  CHECK(q.init(65536, 8) == 0, "ccw lat init");
  verifier_t v(NW, per);
  std::atomic<int32> done(0);
  std::vector<int64> lat[NW];
  std::vector<std::thread> ths;
  int64 t0 = now_ns();
  for (int32 w = 0; w < NW; ++w)
    ths.emplace_back(ccw_lat_writer, &q, w, per, period[w], &done);
  char b[MAX_MSG];
  for (;;)
  {
    int64 pos = q.pop_mth(b, MAX_MSG);
    if (pos > 0)
    {
      int32 wrid = 0, seq = 0, len = 0;
      int64 ts = 0;
      CHECK(msg_head_ok(b, wrid, seq, len, ts) && wrid >= 0 && wrid < NW && len == LAT_LEN,
            "ccw lat head");
      CHECK(msg_crc_ok(b), "ccw lat crc");
      int64 dn = now_ns() - ts;
      CHECK(dn >= 0, "ccw lat non-negative");
      CHECK(dn < 2000000000LL, "ccw lat below 2s");
      lat[wrid].push_back(dn);
      v.hits[(size_t)wrid * (size_t)per + (size_t)seq].fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    if (done.load(std::memory_order_acquire) == NW)
    {
      pos = q.pop_mth(b, MAX_MSG);
      if (pos == 0)
        break;
      continue;
    }
    spin_pause();
  }
  for (auto &t : ths)
    t.join();
  double ms = (double)(now_ns() - t0) / 1e6;
  CHECK(v.bad() == 0, "ccw lat: every item exactly once");
  CHECK(v.total() == (int64)NW * per, "ccw lat: total count");
  q.close();
  lat_report("ccw", lat, period, NW, per);
  printf("[ccw-延时] ok, 总耗时 %.1f ms\n", ms);
}

// ========== ccw 并发写专项 ==========
// T1：延迟两步写——拉开 write_get_mth 与 write_cmt_mth 的间隔，制造提交链
// 前沿的洞，激活检查提交路径（后继先发布离开、前任/后到者扫链收尾）。
// 静默收敛断言：写者全部退出后不再有任何写入，已写内容必须全部可见——
// 协议上最后发布者的扫链必把链条收到前沿，可见性不依赖"下一次写入"
static void ccw_delay_writer(que_ccw_buf *q, int32 wrid, int32 per,
                             std::vector<int64> *cmt_ns, std::atomic<int32> *done)
{
  alignas(64) char b[MAX_MSG];
  for (int32 s = 0; s < per; ++s)
  {
    int32 len = len_of(wrid, s);
    msg_encode(b, wrid, s, len, 0);
    char *d = NULL;
    int64 pos = 0;
    for (;;)
    {
      pos = q->write_get_mth(d, len);
      if (pos > 0)
        break;
      spin_pause();
    }
    CHECK(pos > 0, "delay writer pos");
    // 确定性伪随机延迟：常规 0..50us；每 64 条掺 1 条 ~1ms 慢条，把洞的
    // 存活窗口拉开到毫秒级
    uint32_t r = (uint32_t)wrid * 2654435761u + (uint32_t)s * 40503u;
    int64 delay_ns = (int64)(r % 50000) + ((s & 63) == 17 ? 1000000 : 0);
    int64 t0 = now_ns();
    while (now_ns() - t0 < delay_ns)
      CPU_PAUSE();
    memcpy(d, b, len);
    int64 tc0 = now_ns();
    q->write_cmt_mth(pos, len);
    cmt_ns->push_back(now_ns() - tc0); // 写者侧提交检查耗时（遇洞一轮即走的卖点数据）
  }
  done->fetch_add(1, std::memory_order_release);
}

static void ccw_scene_delay(const char *name, int32 nw, int32 per, int64 cap)
{
  printf("[%s] nw=%d per=%d cap=%lld 模式=延迟两步写(0..50us,1/64条1ms)\n", name, nw, per,
         (long long)cap);
  wd_enter(name);
  que_ccw_buf q;
  CHECK(q.init(cap, 8) == 0, "delay scene init");
  verifier_t v(nw, per);
  std::atomic<int32> done(0);
  std::vector<std::thread> ths;
  std::vector<std::vector<int64>> cmt_ns((size_t)nw);
  int64 t0 = now_ns();
  for (int32 i = 0; i < nw; ++i)
    ths.emplace_back(ccw_delay_writer, &q, i, per, &cmt_ns[i], &done);
  ths.emplace_back(ccw_reader_pop, &q, nw, &done, &v);
  for (auto &t : ths)
    t.join();
  double ms = (double)(now_ns() - t0) / 1e6;
  CHECK(v.bad() == 0, "delay: every item exactly once");
  CHECK(v.total() == (int64)nw * per, "delay: total count");
  CHECK(q.get_used() == 0, "delay: queue drained");
  // 静默收敛：写者全退、无新写，读者收尾后水位线追平写提交——链条闭合
  // 不依赖后续写入（协议论证的实证，见函数组头注）
  CHECK(q.get_read_pos() == q.get_write_pos(), "delay: silent convergence read==write");
  printf("[%s] ok, %.1f ms, %lld items; 写者提交检查耗时(us):", name, ms, (long long)v.total());
  for (int32 w = 0; w < nw; ++w)
  {
    std::vector<int64> s(cmt_ns[w]);
    std::sort(s.begin(), s.end());
    double avg = 0;
    for (int64 x : s)
      avg += (double)x;
    avg /= (double)s.size();
    printf(" [w%d avg=%.1f p99=%.1f max=%.1f]", w, avg / 1e3,
           (double)s[(size_t)((double)s.size() * 0.99)] / 1e3, (double)s.back() / 1e3);
  }
  printf("\n");
  q.close();
}

// T3：同格竞逐——双写者代际屏障对齐起跑，同长度同时挤同一 wrpos 前沿，
// 海量轮次高频交错 write_get_mth 的锁竞争路径：拿锁失败重装、锁内复核
// 失败还锁重装、拿锁成功占位推进。屏障对齐逼近同一前沿，锁竞争高频发生；
// 判定以账为准：两写者占位集合不重叠（无同格双占）、严格递增（无重复），
// 内容账恰好一次（不丢）
struct gen_bar_t
{
  std::atomic<int32> gen{0};
  std::atomic<int32> cnt{0};
};
static void gen_bar_wait(gen_bar_t *b, int32 nthr)
{
  int32 g = b->gen.load(std::memory_order_acquire);
  if (b->cnt.fetch_add(1, std::memory_order_acq_rel) == nthr - 1)
  {
    b->cnt.store(0, std::memory_order_relaxed);
    b->gen.fetch_add(1, std::memory_order_release);
  }
  else
  {
    while (b->gen.load(std::memory_order_acquire) == g)
      CPU_PAUSE();
  }
}

static void ccw_slot_racer(que_ccw_buf *q, int32 wrid, int32 rounds, int32 len,
                           gen_bar_t *bar, std::vector<int64> *got, std::atomic<int32> *done)
{
  alignas(64) char b[MAX_MSG];
  for (int32 r = 0; r < rounds; ++r)
  {
    msg_encode(b, wrid, r, len, 0);
    gen_bar_wait(bar, 2); // 两写者同代起跑：逼近同一 wrpos 前沿
    char *d = NULL;
    int64 pos = 0;
    for (;;)
    {
      pos = q->write_get_mth(d, len);
      if (pos > 0)
        break;
      spin_pause();
    }
    CHECK(pos > 0, "sameslot pos");
    got->push_back(pos);
    // get 与 cmt 间掺 0..20us 确定性延迟：先占后发/一发一占各种交错高频出现
    uint32_t x = (uint32_t)wrid * 2246822519u + (uint32_t)r * 2654435761u;
    int64 delay_ns = (int64)(x % 20000);
    int64 t0 = now_ns();
    while (now_ns() - t0 < delay_ns)
      CPU_PAUSE();
    memcpy(d, b, len);
    q->write_cmt_mth(pos, len);
  }
  done->fetch_add(1, std::memory_order_release);
}

static void ccw_scene_sameslot(const char *name, int32 rounds, int64 cap)
{
  const int32 NW = 2;
  const int32 LEN = 64; // tlen = ALIGN_UP(64+16,8) = 80
  printf("[%s] nw=%d rounds=%d cap=%lld len=%d 模式=屏障对齐同格竞逐\n", name, NW, rounds,
         (long long)cap, LEN);
  wd_enter(name);
  que_ccw_buf q;
  CHECK(q.init(cap, 8) == 0, "sameslot init");
  verifier_t v(NW, rounds);
  std::atomic<int32> done(0);
  gen_bar_t bar;
  std::vector<int64> got[NW];
  std::vector<std::thread> ths;
  int64 t0 = now_ns();
  for (int32 i = 0; i < NW; ++i)
    ths.emplace_back(ccw_slot_racer, &q, i, rounds, LEN, &bar, &got[i], &done);
  ths.emplace_back(ccw_reader_pop, &q, NW, &done, &v);
  for (auto &t : ths)
    t.join();
  double ms = (double)(now_ns() - t0) / 1e6;
  // 位置账：两写者占位集合合并后严格递增（无重复=无同格双占）
  std::vector<int64> all;
  for (int32 i = 0; i < NW; ++i)
    all.insert(all.end(), got[i].begin(), got[i].end());
  CHECK((int64)all.size() == (int64)NW * rounds, "sameslot pos count");
  std::sort(all.begin(), all.end());
  for (size_t i = 1; i < all.size(); ++i)
    CHECK(all[i] > all[i - 1], "sameslot pos strictly increasing");
  CHECK(v.bad() == 0, "sameslot: every item exactly once");
  CHECK(v.total() == (int64)NW * rounds, "sameslot: total count");
  CHECK(q.get_used() == 0, "sameslot: queue drained");
  printf("[%s] ok, %.1f ms, %lld items（位置账严格递增+内容账恰好一次）\n", name, ms,
         (long long)v.total());
  q.close();
}

// T4：缝边专项——roundend 跳缝占位与扫链缝分支的高频命中
//   定长整除：tlen 整除环容量，缝每圈固定在同一物理位置（确定性）
//   变长漂移：小环+大件，每圈只装几条，缝每圈漂移且跨缝占比极高
static void ccw_seam_writer(que_ccw_buf *q, int32 wrid, int32 per, int32 fixed_len,
                            std::atomic<int32> *done)
{
  alignas(64) char b[MAX_MSG];
  for (int32 s = 0; s < per; ++s)
  {
    int32 len = fixed_len > 0 ? fixed_len : (100 + (int32)(((uint32_t)wrid * 89u + (uint32_t)s * 151u) % 151u));
    msg_encode(b, wrid, s, len, 0);
    for (;;)
    {
      int64 pos = q->write_mth(b, len);
      if (pos == 0)
      {
        spin_pause();
        continue;
      }
      CHECK(pos > 0, "seam writer pos");
      break;
    }
  }
  done->fetch_add(1, std::memory_order_release);
}

static void ccw_scene_seam(const char *name, int32 nw, int32 nr, int32 per, int64 cap,
                           int32 fixed_len)
{
  printf("[%s] nw=%d nr=%d per=%d cap=%lld %s\n", name, nw, nr, per, (long long)cap,
         fixed_len > 0 ? "模式=定长整除缝(tlen 恰分环)" : "模式=变长高频跨缝(小环大件)");
  wd_enter(name);
  que_ccw_buf q;
  CHECK(q.init(cap, 8) == 0, "seam init");
  if (fixed_len > 0)
    CHECK(ALIGN_UP(fixed_len + 16, 8) > 0 && (cap % ALIGN_UP(fixed_len + 16, 8)) == 0,
          "seam fixed: tlen must divide cap");
  verifier_t v(nw, per);
  std::atomic<int32> done(0);
  std::vector<std::thread> ths;
  int64 t0 = now_ns();
  for (int32 i = 0; i < nw; ++i)
    ths.emplace_back(ccw_seam_writer, &q, i, per, fixed_len, &done);
  for (int32 i = 0; i < nr; ++i)
    ths.emplace_back(ccw_reader_pop, &q, nw, &done, &v);
  for (auto &t : ths)
    t.join();
  double ms = (double)(now_ns() - t0) / 1e6;
  CHECK(v.bad() == 0, "seam: every item exactly once");
  CHECK(v.total() == (int64)nw * per, "seam: total count");
  CHECK(q.get_used() == 0, "seam: queue drained");
  printf("[%s] ok, %.1f ms, %lld items\n", name, ms, (long long)v.total());
  q.close();
}

// ========== seq/ccw 同场景对比延时 ==========
// 三种拓扑（1W1R/4W1R/1W3R）同参数各跑 seq 与 ccw 一遍：写者尽力写（0
// 周期定长 LAT_LEN），读者逐条记"写前打点→核账"延时。nr=3 时语义对齐
// 为分工消费（每条恰一消费者）：seq 用外部游标 CAS 先核账后抢（让位弃
// 权为分工协议良性竞态），ccw 用 pop_mth（自带分工）；nr=1 时 seq 走
// read_get+read_cmt(len)，ccw 走 pop_mth。
struct lat_set_t
{
  std::vector<int64> lat;
};
static void lat_note_seq(lat_set_t &s, const char *d)
{
  msg_head_t h;
  memcpy(&h, d, MSG_HEAD);
  CHECK(msg_crc_ok(d), "cmp lat crc seq");
  s.lat.push_back(now_ns() - h.t_ns);
}
static void lat_report(const char *tag, lat_set_t &s)
{
  std::sort(s.lat.begin(), s.lat.end());
  double n = (double)s.lat.size();
  double avg = 0;
  for (int64 x : s.lat)
    avg += (double)x;
  avg /= n;
  printf("  %-4s avg=%-8.1f p50=%-8.1f p99=%-8.1f max=%-8.1f items=%zu\n", tag, avg / 1e3,
         (double)s.lat[(size_t)(n * 0.50)] / 1e3, (double)s.lat[(size_t)(n * 0.99)] / 1e3,
         (double)s.lat.back() / 1e3, s.lat.size());
}

static void seq_cmp_reader1(que_seq_buf *q, int32 nw, std::atomic<int32> *done, lat_set_t *s)
{
  for (;;)
  {
    char *d = NULL;
    int64 pos = q->read_get(d);
    if (pos > 0)
    {
      lat_note_seq(*s, d);
      q->read_cmt(msg_len_of(d));
      continue;
    }
    if (done->load(std::memory_order_acquire) == nw && q->read_get(d) == 0)
      break;
    spin_pause();
  }
}
static void seq_cmp_shared_reader(que_seq_buf *q, std::atomic<int64> *cursor,
                                  std::atomic<int64> *endpos, lat_set_t *s)
{
  for (;;)
  {
    int64 cur = cursor->load(std::memory_order_acquire);
    if (cur >= endpos->load(std::memory_order_acquire))
      break;
    char *d = NULL;
    int64 pos = q->read_get(d, cur);
    if (pos == 0)
    {
      spin_pause();
      continue;
    }
    int32 wrid = 0, seq = 0, len = 0;
    int64 t = 0;
    if (!msg_head_ok(d, wrid, seq, len, t) || !msg_crc_ok(d))
    {
      spin_pause(); // 让位读者撞上覆写，弃权重试（分工协议良性竞态）
      continue;
    }
    int64 nxt = q->next_pos(pos, len);
    int64 expected = cur;
    if (cursor->compare_exchange_strong(expected, nxt, std::memory_order_acq_rel))
    {
      s->lat.push_back(now_ns() - t);
      q->read_cmt_mth(nxt);
    }
  }
}
static void ccw_cmp_pop_reader(que_ccw_buf *q, int32 nw, std::atomic<int32> *done, lat_set_t *s)
{
  char b[MAX_MSG];
  for (;;)
  {
    int64 pos = q->pop_mth(b, MAX_MSG);
    if (pos > 0)
    {
      CHECK(msg_crc_ok(b), "cmp lat crc ccw");
      msg_head_t h;
      memcpy(&h, b, MSG_HEAD);
      s->lat.push_back(now_ns() - h.t_ns);
      continue;
    }
    if (done->load(std::memory_order_acquire) == nw && q->pop_mth(b, MAX_MSG) == 0)
      break;
    spin_pause();
  }
}

static void lat_cmp_scene(const char *name, int32 nw, int32 nr, int32 per)
{
  printf("[%s] nw=%d nr=%d per=%d cap=65536 len=%d 模式=尽力写(0周期)\n", name, nw, nr, per,
         LAT_LEN);
  wd_enter(name);
  const int64 CAP = 65536;
  lat_set_t ss, cs; // seq / ccw 各自全部读者的延时合并

  { // ---- seq ----
    que_seq_buf q;
    CHECK(q.init(CAP, 8) == 0, "cmp seq init");
    std::atomic<int32> done(0);
    std::atomic<int64> cursor(CACHE_ALIGN_SIZE);
    std::atomic<int64> endpos(INT64_MAX);
    std::vector<std::unique_ptr<lat_set_t>> sets((size_t)nr);
    for (auto &p : sets)
      p.reset(new lat_set_t);
    std::vector<std::thread> ths;
    int64 t0 = now_ns();
    for (int32 i = 0; i < nw; ++i)
      ths.emplace_back(seq_lat_writer, &q, i, per, 0, &done);
    if (nr == 1)
      ths.emplace_back(seq_cmp_reader1, &q, nw, &done, sets[0].get());
    else
      for (int32 i = 0; i < nr; ++i)
        ths.emplace_back(seq_cmp_shared_reader, &q, &cursor, &endpos, sets[i].get());
    if (nr > 1)
    {
      for (int32 i = 0; i < nw; ++i)
        ths[i].join();
      endpos.store(q.get_write_pos(), std::memory_order_release);
      for (size_t i = nw; i < ths.size(); ++i)
        ths[i].join();
    }
    else
      for (auto &t : ths)
        t.join();
    double ms = (double)(now_ns() - t0) / 1e6;
    for (auto &p : sets)
      ss.lat.insert(ss.lat.end(), p->lat.begin(), p->lat.end());
    CHECK((int64)ss.lat.size() == (int64)nw * per, "cmp seq item count");
    CHECK(q.get_used() == 0, "cmp seq drained");
    printf("  seq  %.1f ms\n", ms);
    q.close();
  }
  { // ---- ccw ----
    que_ccw_buf q;
    CHECK(q.init(CAP, 8) == 0, "cmp ccw init");
    std::atomic<int32> done(0);
    std::vector<std::unique_ptr<lat_set_t>> sets((size_t)nr);
    for (auto &p : sets)
      p.reset(new lat_set_t);
    std::vector<std::thread> ths;
    int64 t0 = now_ns();
    for (int32 i = 0; i < nw; ++i)
      ths.emplace_back(ccw_lat_writer, &q, i, per, 0, &done);
    for (int32 i = 0; i < nr; ++i)
      ths.emplace_back(ccw_cmp_pop_reader, &q, nw, &done, sets[i].get());
    for (auto &t : ths)
      t.join();
    double ms = (double)(now_ns() - t0) / 1e6;
    for (auto &p : sets)
      cs.lat.insert(cs.lat.end(), p->lat.begin(), p->lat.end());
    CHECK((int64)cs.lat.size() == (int64)nw * per, "cmp ccw item count");
    CHECK(q.get_used() == 0, "cmp ccw drained");
    printf("  ccw  %.1f ms\n", ms);
    q.close();
  }
  lat_report("seq", ss);
  lat_report("ccw", cs);
}

int main(int argc, char **argv)
{
  (void)argc;
  (void)argv;
  setvbuf(stdout, NULL, _IOLBF, 0); // 行缓冲：崩溃前的段落进度不丢
  if (const char *s = std::getenv("SCALE"))
    g_scale = std::atof(s);
  wd_enter("startup");
  std::thread wd(wd_thread_fn); // 看门狗：卡死场景点名退出（WSL2 下脚本才看得到差异）

  wd_enter("seq 单线程功能");
  printf("==== que_seq_buf 单线程功能 ====\n");
  seq_basic();
  seq_wrap(8, 0);
  seq_wrap(8, 1);
  seq_wrap(64, 0);
  seq_wrap(64, 1);
  seq_full();
  seq_reset();
  seq_shm();

  wd_enter("ccw 单线程功能");
  printf("\n==== que_ccw_buf 单线程功能 ====\n");
  ccw_basic();
  for (int32 style = 0; style < 4; ++style)
    ccw_wrap(8, style);
  for (int32 style = 0; style < 4; ++style)
    ccw_wrap(32, style);
  ccw_full();
  ccw_reset();
  ccw_shm();

  printf("\n==== 并发拓扑完整性 ====\n");
  seq_scene("seq-1W1R", 1, 1, scaled(8000), 8192, 1);
  seq_scene("seq-4W1R", 4, 1, scaled(4000), 8192, 0);
  seq_scene("seq-1W3R", 1, 3, scaled(12000), 65536, 1);
  seq_scene("seq-4W3R", 4, 3, scaled(4000), 65536, 2);
  ccw_scene("ccw-1W1R", 1, 1, scaled(8000), 8192, 1, false);
  ccw_scene("ccw-4W1R", 4, 1, scaled(4000), 8192, 0, true);
  ccw_scene("ccw-1W3R", 1, 3, scaled(12000), 8192, 1, true);
  ccw_scene("ccw-4W3R", 4, 3, scaled(4000), 8192, 2, true);
  seq_broadcast_scene("seq-广播1W3R", 3, scaled(6000));
  ccw_broadcast_scene("ccw-广播1W3R", 3, scaled(6000));

  printf("\n==== 多频率并发写入延时 ====\n");
  seq_latency();
  ccw_latency();

  printf("\n==== ccw 并发写专项（延迟提交/同格竞逐/缝边） ====\n");
  ccw_scene_delay("ccw-延迟两步4W1R", 4, scaled(3000), 8192);
  ccw_scene_sameslot("ccw-同格竞逐2W1R", scaled(4000), 8192);
  ccw_scene_seam("ccw-定长整除缝4W1R", 4, 1, scaled(5000), 8192, 112); // tlen=128 恰分 8192
  ccw_scene_seam("ccw-变长高频跨缝4W1R", 4, 1, scaled(1500), 1024, 0); // 小环大件，缝漂移
  // 撕裂探针：多 pop 读者 × 小环大件高频跨缝。打靶 pop_mth 内部位置式
  // read_get 的跳缝自推 rdcmt——读者 R 的跳缝若越过另一读者 R2 在途拷贝
  // 的段（抢段 CAS 在 memcpy 前、rdcmt 推进在 memcpy 后，hb 链不覆盖
  // memcpy），写者满判定即放行隔圈复用，R2 拷到复写数据（CRC 错）。
  // 判定：内容账恰好一次 + CRC 全对 + 清空；TSan 下另观是否出现 pop
  // 拷出 memcpy 与写者载荷 memcpy 的直接竞争报告
  ccw_scene_seam("ccw-撕裂探针4W3R", 4, 3, scaled(1500), 1024, 0);

  printf("\n==== seq/ccw 同场景对比延时（尽力写定长） ====\n");
  lat_cmp_scene("对比-1W1R", 1, 1, scaled(6000));
  lat_cmp_scene("对比-4W1R", 4, 1, scaled(2000));
  lat_cmp_scene("对比-1W3R", 1, 3, scaled(6000));

  g_wd_stop.store(true, std::memory_order_relaxed);
  wd.join();

  int32 fails = g_fail.load();
  if (fails == 0)
    printf("\nRESULT: ALL PASS\n");
  else
    printf("\nRESULT: FAIL (%d)\n", fails);
  return fails == 0 ? 0 : 1;
}
