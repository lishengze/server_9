/**
 * @file sr_check.cpp
 * @brief send_rel（可靠发送仓，新 API：外部 shm 队列+两队列两线程）场景检查
 *
 * 剧本（每个独立 shm 名与 WAL 目录，互不污染）：
 *  1 basic        基础流：可靠+尽力入队，盖章直发全量按序上线；WAL 尾号收敛
 *  2 disc_replay  断线排空（可靠照盖章落盘/尽力丢弃并通知业务方）→ 重连重放缺失段按序补齐
 *  3 crash        子进程真崩溃（_exit 杀线程）→ 重挂恢复 → 全量重放 1..K 连续
 *                 且 (号→消息) 映射无重无漏——验崩溃窗口（写了文件没提交水位/
 *                 取了号没发布头）不产生重片与幻号
 *  4 slowlink     不可靠消息在链路满时回调，可靠消息在新连接上重传
 *  5 multiprod    多生产线程并发入队（mth 接口）
 *  6 tornfile     末条体撕裂：截去残条，从保留的共享队列补写
 *  7 chase        大流量追逐：重放与盖章/生产赛跑，文件段+队列段全量正确性收口
 *  8 unaligned    非对齐消息尺寸重放（尾垫形态覆盖）
 *  9 indexed_tail 完整末批重开，补写中断的索引，截去未写完整的下一条数据并续写
 * 10 full_batch   127/128 条刷盘边界、跨文件写入、重启后按磁盘索引重传
 * 11 frozen_queue 冻结期间合并重传请求
 * 12 message_limit 消息长度上限
 * 13 replay_failure 仅存文件的消息遇到读错误，恢复文件后再次重传
 * 14 freeze_handoff 解冻后连续冻结，核对实际队首和对端收到的消息
 * 15 control_queue_full 控制队列满时返回错误
 */

#include "send_rel.h"

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace lb_common;

// ---------------- 用户消息头与回调（测试自己的协议） ----------------

constexpr int32 MSG_MAGIC = 0xA1B2C3D4;

struct msg_head
{
  int32 magic;
  int32 body_len;
  int64 seqno; // F_S 盖号处
  int32 kind;  // 1=可靠 2=尽力
  int32 id;    // 消息唯一标识（验映射用）
};

constexpr int32 MSG_HEAD_SIZE = sizeof(msg_head);
constexpr int32 MSG_BODY_LEN = 32;

// 用一对本机 TCP 连接测试 aio_tcp 的真实发送及引用计数路径。
struct test_connection : ch_recv_cb<tcp_buf_ch>, aio_ch_op<tcp_buf_ch>
{
  tcp_buf_ch channel;
  int peer;
  std::string buf;

  explicit test_connection(int send_buffer = 4 << 20)
  {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(addr);
    if (listener < 0 || bind(listener, (sockaddr *)&addr, size) ||
        listen(listener, 1) || getsockname(listener, (sockaddr *)&addr, &size))
      abort();
    peer = socket(AF_INET, SOCK_STREAM, 0);
    if (send_buffer <= 8192 && setsockopt(peer, SOL_SOCKET, SO_RCVBUF, &send_buffer, sizeof(send_buffer)))
      abort();
    if (peer < 0 || connect(peer, (sockaddr *)&addr, size))
      abort();
    int fd = accept(listener, nullptr, nullptr);
    ::close(listener);
    aio_attr buf_attr{};
    buf_attr.maxmsglen = SEND_REL_MAX_MSG_LEN;
    channel_attr attr{};
    attr.family = CHANNEL_FAMILY_IPV4;
    attr.sendsockbuflen = send_buffer;
    attr.recvsockbuflen = 1 << 16;
    attr.tcpdelayack = 1;
    if (fd < 0 || channel.accept_ch(buf_attr, attr, this, this, fd) != 0)
      abort();
  }
  int32 deal_msg(tcp_buf_ch *, aio_msg &) override { return 0; }
  void receive()
  {
    char bytes[16384];
    ssize_t n;
    while ((n = recv(peer, bytes, sizeof(bytes), MSG_DONTWAIT)) > 0)
      buf.append(bytes, n);
  }
  ~test_connection()
  {
    channel.close_ch();
    ::close(peer);
  }
};

struct rx_model
{
  std::vector<int64_t> rel_seq;  ///< 收到的可靠号流（原始顺序，允许跨连接重复）
  std::vector<int32> rel_id;     ///< 对应消息 id
  int64_t unrel_cnt = 0;
  int64_t unrel_bytes = 0;
  size_t parsed = 0;             ///< buf 内已解析位置

  /** 消费通道缓冲：解析尽可能多的完整消息（残尾留着下次续） */
  void consume(test_connection &ch)
  {
    ch.receive();
    const std::string &b = ch.buf;
    while (parsed + MSG_HEAD_SIZE <= b.size())
    {
      msg_head h;
      memcpy(&h, b.data() + parsed, MSG_HEAD_SIZE);
      if (h.magic != MSG_MAGIC || h.body_len <= 0 || h.body_len > (1 << 20) ||
          parsed + MSG_HEAD_SIZE + h.body_len > b.size())
        break;
      if (h.kind == 1)
      {
        if (h.seqno > 1000000)
        {
          printf("DBG garbage parse at parsed=%zu head=", parsed);
          for (int bi = 0; bi < (int)MSG_HEAD_SIZE; bi++)
            printf("%02x", (unsigned char)b.data()[parsed + bi]);
          printf("\nDBG ctx-64:");
          size_t cb = (parsed >= 64) ? (parsed - 64) : 0;
          for (size_t b3 = cb; b3 < parsed + 48 && b3 < b.size(); b3++)
            printf("%02x", (unsigned char)b.data()[b3]);
          printf("\n");
        }
        rel_seq.push_back(h.seqno);
        rel_id.push_back(h.id);
      }
      else
      {
        unrel_cnt++;
        unrel_bytes += h.body_len;
      }
      parsed += MSG_HEAD_SIZE + h.body_len;
    }
    if (parsed > 0) // 立即腾出已解析前缀（模拟收端持续腾空内核缓冲）
    {
      ch.buf.erase(0, parsed);
      parsed = 0;
    }
  }
  int64_t rel_max() const { return rel_seq.empty() ? 0 : rel_seq.back(); }
  /** 重连重同步：真弃当前流残余（部分写撕裂的旧连接字节），从新流起解析 */
  void resync(test_connection &ch)
  {
    ch.receive();
    ch.buf.clear();
    parsed = 0;
  }
};

// ---------------- 基础设施 ----------------

static int g_fail = 0;
#define CHECK(cond, msg)                                                                            \
  do                                                                                                \
  {                                                                                                 \
    if (!(cond))                                                                                    \
    {                                                                                               \
      printf("FAIL %s:%d %s\n", __func__, __LINE__, msg);                                           \
      g_fail = 1;                                                                                   \
      return;                                                                                       \
    }                                                                                               \
  } while (0)

static bool wait_for(const char *tag, int timeout_ms, const std::function<bool()> &pred)
{
  for (int t = 0; t < timeout_ms; t += 2)
  {
    if (pred())
      return true;
    usleep(2000);
  }
  printf("TIMEOUT %s\n", tag);
  g_fail = 1;
  return false;
}

struct case_env : send_rel_op
{
  const char *name;
  const char *shm_name;
  const char *wal_dir;
  std::atomic<int64_t> drops{0};

  case_env(const char *n, const char *shm, const char *dir)
    : name(n), shm_name(shm), wal_dir(dir) {}
  void set_seqno(char *msg, int32 len, int64 seqno) override
  {
    if (len < MSG_HEAD_SIZE) abort();
    memcpy(msg + offsetof(msg_head, seqno), &seqno, sizeof(seqno));
  }
  void on_msg_failed(const char *, int32, int32) override { ++drops; }
  void on_resend_failed(int64 seqno, int32 err) override
  {
    fprintf(stderr, "replay stopped at %lld (%d)\n", (long long)seqno, err);
  }
  void clean() const
  {
    shm_unlink(shm_name);
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", wal_dir);
    if (system(cmd) != 0)
      printf("warn: clean %s failed\n", wal_dir);
  }
};

/** 可靠队列的外部共享内存供给（[que_comm_head | 环形缓冲] 一段） */
struct rel_shm
{
  int fd = -1;
  void *map = nullptr;
  int64_t map_len = 0;
  que_comm_head *qhead = nullptr;
  char *qdata = nullptr;
  int64_t qdata_len = 0;

  void open_shm(const char *name, int64 design_cap)
  {
    qdata_len = que_ccw_buf::need_buf_size(design_cap);
    map_len = (int64_t)sizeof(que_comm_head) + qdata_len;
    fd = shm_open(name, O_CREAT | O_RDWR, 0644);
    if (fd < 0)
    {
      perror("shm_open");
      exit(1);
    }
    if (ftruncate(fd, (off_t)map_len) != 0)
    {
      perror("ftruncate");
      exit(1);
    }
    map = mmap(NULL, (size_t)map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (MAP_FAILED == map)
    {
      perror("mmap");
      exit(1);
    }
    qhead = (que_comm_head *)map;
    qdata = (char *)map + sizeof(que_comm_head);
  }
  void shut(const char *name = nullptr)
  {
    if (map)
      munmap(map, (size_t)map_len);
    if (fd >= 0)
      close(fd);
    if (name)
      shm_unlink(name);
    map = nullptr;
    fd = -1;
    qhead = nullptr;
    qdata = nullptr;
  }
};

using t_rel = send_rel;

static constexpr int64 REL_CAP = 1 << 20;     // 1MB
static constexpr int64 UNREL_CAP = 256 << 10; // 256KB

static int rs_init(t_rel &rs, rel_shm &sh, case_env &e, int64 rel_cap = REL_CAP)
{
  sh.open_shm(e.shm_name, rel_cap);

  int32 r = rs.init(e.wal_dir, "sr", sh.qhead, sh.qdata, sh.qdata_len, rel_cap, e,
                    UNREL_CAP, -1, -1, 2, SEND_REL_MAX_MSG_LEN, 1);
  if (r != 0)
    printf("init ret %d\n", r);
  return r;
}

// 用同一线程逐轮调度两个工人，能确定覆盖“已写文件但槽还被冻结”的窗口。
class stepped_store : public send_rel
{
public:
  void send_round() { sender.do_work(); }
  void write_round() { writer.do_work(); }
  void freeze() { writer.stop_cmt(); }
  void thaw() { writer.re_cmt(); }
  int64 frozen_from() { return writer.get_stop_seqno(); }
  int64 first_readable() { return writer.get_cmt_seqno(); }
};

static void make_msg(char *buf, int32 id, int32 kind)
{
  msg_head *h = (msg_head *)buf;
  h->magic = MSG_MAGIC;
  h->body_len = MSG_BODY_LEN;
  h->seqno = 0;
  h->kind = kind;
  h->id = id;
  memset(buf + MSG_HEAD_SIZE, (char)(id & 0xFF), MSG_BODY_LEN);
}

// 大消息会使写线程刷出前面的尾批，再把本条直接写入文件。
static bool wait_for_file_tail(send_rel &rs, int64 last)
{
  char msg[SEND_REL_FILE_WRITE_BAT + 1] = {};
  make_msg(msg, 0, 1);
  reinterpret_cast<msg_head *>(msg)->body_len = sizeof(msg) - MSG_HEAD_SIZE;
  if (rs.enqueue_rel_mth(msg, sizeof(msg)) != 0)
    return false;
  return wait_for("writer persisted final record", 5000, [&] { return rs.max_write_seqno() == last + 1; });
}

static void dbg_dump_seq(const char *tag, const std::vector<int64_t> &raw)
{
  std::vector<int64_t> seqs(raw);
  std::sort(seqs.begin(), seqs.end());
  printf("DBG %s: raw=%zu", tag, raw.size());
  if (!seqs.empty())
    printf(" min=%lld max=%lld", (long long)seqs.front(), (long long)seqs.back());
  // 缺号
  int64_t miss = 0;
  std::vector<int64_t> miss_list;
  if (seqs.empty()) return;
  for (int64_t s = seqs.front(); s <= seqs.back() && miss_list.size() < 8; s++)
    if (!std::binary_search(seqs.begin(), seqs.end(), s))
      miss_list.push_back(s);
  printf(" missing:");
  for (auto v : miss_list)
    printf(" %lld", (long long)v);
  // 重号
  std::vector<int64_t> dup_list;
  for (size_t i = 1; i < seqs.size() && dup_list.size() < 8; i++)
    if (seqs[i] == seqs[i - 1])
      dup_list.push_back(seqs[i]);
  printf(" dup:");
  for (auto v : dup_list)
    printf(" %lld", (long long)v);
  printf("\n");
}

// ---------------- 剧本 1：基础流（盖章直发路径） ----------------

static void case_basic()
{
  case_env e{"basic", "/sr_chk_basic", "/tmp/sr_chk_basic_wal"};
  e.clean();
  {
    rel_shm sh;
    t_rel rs;
    CHECK(rs_init(rs, sh, e) == 0, "init");
    CHECK(rs.start() == 0, "start");
    test_connection ch;
    rx_model rx;
    rs.attach_ch(&ch.channel);

    // 每波先确认已编号，收发校验后统一刷出文件末批。
    char msg[MSG_HEAD_SIZE + MSG_BODY_LEN];
    for (int wave = 0; wave < 2; wave++)
    {
      for (int i = 1; i <= 60; i++)
      {
        int no = wave * 60 + i;
        make_msg(msg, 1000 + no, 1);
        CHECK(rs.enqueue_rel_mth(msg, (int32)(MSG_HEAD_SIZE + MSG_BODY_LEN)) == 0, "enq rel");
        if (no % 3 == 0)
        {
          make_msg(msg, 2000 + no, 2);
          CHECK(rs.enqueue_unrel_mth(msg, (int32)(MSG_HEAD_SIZE + MSG_BODY_LEN)) == 0, "enq unrel");
        }
      }
      int64_t upto = (wave + 1) * 60;
      CHECK(wait_for("basic wave stamped", 5000, [&] { return rs.max_send_seqno() == upto; }), "wave stamped");
    }
    wait_for("basic all sent", 5000, [&]
             {
    rx.consume(ch);
    return rx.rel_seq.size() >= 120 && rx.unrel_cnt >= 40; });
    CHECK(rx.rel_seq.size() == 120, "rel count");
    CHECK(rx.unrel_cnt == 40, "unrel count");
    for (size_t i = 0; i < rx.rel_seq.size(); i++)
      CHECK(rx.rel_seq[i] == (int64_t)(i + 1), "rel seq order");
    CHECK(e.drops.load() == 0, "no drops");
    CHECK(wait_for_file_tail(rs, 120), "flush all 120 reliable records");
    rs.close();
    sh.shut(e.shm_name);
  }
  e.clean();
  printf("PASS basic\n");
}

// ---------------- 剧本 2：断线排空 + 重连重放 ----------------

static void case_disc_replay()
{
  case_env e{"disc", "/sr_chk_disc", "/tmp/sr_chk_disc_wal"};
  e.clean();
  {
    rel_shm sh;
    t_rel rs;
    CHECK(rs_init(rs, sh, e) == 0, "init");
    CHECK(rs.start() == 0, "start");

    char msg[MSG_HEAD_SIZE + MSG_BODY_LEN];
    test_connection ch;
    rx_model rx1;
    rs.attach_ch(&ch.channel);
    for (int i = 1; i <= 130; i++)
    {
      make_msg(msg, 3000 + i, 1);
      CHECK(rs.enqueue_rel_mth(msg, (int32)(MSG_HEAD_SIZE + MSG_BODY_LEN)) == 0, "enq");
    }
    wait_for("conn1 all", 5000, [&]
             {
    rx1.consume(ch);
    return rx1.rel_max() == 130; });
    CHECK(rx1.rel_seq.size() == 130, "conn1 rel count");

    // 断线：摘通道；继续生产 30 可靠 + 20 尽力（排空：可靠照盖章落盘、尽力丢并通知业务方）
    rs.detach_ch();
    for (int i = 131; i <= 160; i++)
    {
      make_msg(msg, 3000 + i, 1);
      CHECK(rs.enqueue_rel_mth(msg, (int32)(MSG_HEAD_SIZE + MSG_BODY_LEN)) == 0, "enq offline");
    }
    for (int i = 0; i < 20; i++)
    {
      make_msg(msg, 4000 + i, 2);
      CHECK(rs.enqueue_unrel_mth(msg, (int32)(MSG_HEAD_SIZE + MSG_BODY_LEN)) == 0, "enq unrel");
    }
    wait_for("offline drained", 5000, [&] { return rs.max_send_seqno() == 160 && e.drops.load() == 20; });
    CHECK(e.drops.load() == 20, "offline unrel drops");
    CHECK(rs.max_send_seqno() == 160, "offline stamped");

    // 重连：新通道新收端；收方已收最大号=130 → 从 131 重放
    test_connection ch2;
    rx_model rx2;
    rs.attach_ch(&ch2.channel);
    CHECK(rs.req_resend(131) == 0, "replay req");
    wait_for("replay done", 5000, [&]
             {
    rx2.consume(ch2);
    return rx2.rel_max() == 160; });
    CHECK(rx2.rel_seq.size() == 30, "replay count");
    for (size_t i = 0; i < rx2.rel_seq.size(); i++)
      CHECK(rx2.rel_seq[i] == (int64_t)(131 + i), "replay order");
    CHECK(rx2.unrel_cnt == 0, "no unrel on conn2");

    // 重连后新流量继续按序（重放已收口，恢复直发）
    usleep(50 * 1000); // 等重放收口转直发
    for (int i = 161; i <= 170; i++)
    {
      make_msg(msg, 3000 + i, 1);
      CHECK(rs.enqueue_rel_mth(msg, (int32)(MSG_HEAD_SIZE + MSG_BODY_LEN)) == 0, "enq new");
    }
    wait_for("post replay flow", 5000, [&]
             {
    rx2.consume(ch2);
    return rx2.rel_max() == 170; });
    CHECK(rx2.rel_seq.back() == 170, "post flow tail");
    rs.stop();
    rs.close();
    sh.shut(e.shm_name);
  }
  e.clean();
  printf("PASS disc_replay\n");
}

// ---------------- 剧本 3：子进程真崩溃 → 恢复 → 全量重放 ----------------

static void case_crash()
{
  case_env e{"crash", "/sr_chk_crash", "/tmp/sr_chk_crash_wal"};
  e.clean();

  pid_t pid = fork();
  CHECK(pid >= 0, "fork");
  if (pid == 0)
  {
    // 子进程：生产 200 条可靠并让一部分上线，随即真崩（线程连止损都没有）
    rel_shm sh;
    t_rel rs;

    sh.open_shm(e.shm_name, REL_CAP);
    if (rs.init(e.wal_dir, "sr", sh.qhead, sh.qdata, sh.qdata_len, REL_CAP, e,
                UNREL_CAP, -1, -1, 2, SEND_REL_MAX_MSG_LEN, 1) != 0)
      _exit(2);
    rs.start();
    test_connection ch(8192);
    rs.attach_ch(&ch.channel);
    rs.req_resend(1); // 上线即重放模式：与断线重连常态一致
    char msg[MSG_HEAD_SIZE + MSG_BODY_LEN];
    for (int i = 1; i <= 200; i++)
    {
      make_msg(msg, 1000 + i, 1);
      if (rs.enqueue_rel_mth(msg, (int32)(MSG_HEAD_SIZE + MSG_BODY_LEN)) != 0)
        _exit(3);
    }
    usleep(150 * 1000); // 任其流动：进度随机
    _exit(1);           // 崩（不停线程不冲刷）
  }
  int wst = 0;
  waitpid(pid, &wst, 0);
  CHECK(WIFEXITED(wst) && WEXITSTATUS(wst) == 1, "child crashed as planned");

  // 父进程：重挂恢复（同一 shm 同一 WAL 目录）
  {
    rel_shm sh;
    t_rel rs;
    CHECK(rs_init(rs, sh, e) == 0, "reinit");
    CHECK(rs.start() == 0, "restart");
    int64_t pre_max = rs.max_send_seqno();
    CHECK(pre_max >= 1, "seqno derived");

    // 继续生产：父进程的 100 条排在子进程残账之后盖号（槽位序）
    char msg[MSG_HEAD_SIZE + MSG_BODY_LEN];
    for (int i = 1; i <= 100; i++)
    {
      make_msg(msg, 5000 + i, 1);
      CHECK(rs.enqueue_rel_mth(msg, (int32)(MSG_HEAD_SIZE + MSG_BODY_LEN)) == 0, "enq post");
    }
    // 全部落定：子进程残账补盖完 + 父进程 100 条 = 300
    wait_for("all stamped", 8000, [&] { return rs.max_send_seqno() == 300; });
    CHECK(rs.max_send_seqno() == 300, "post stamp total");

    // 全量重放：全新收端从 1 号收
    test_connection ch;
    rx_model rx;
    rs.attach_ch(&ch.channel);
    CHECK(rs.req_resend(1) == 0, "full replay");
    wait_for("full replay", 10000, [&]
             {
    rx.consume(ch);
    return rx.rel_max() == 300; });

    // 核验：号 1..K 连续无洞；子进程 200 条 id 与父进程 100 条 id 全部到齐
    int64_t k = (int64_t)rx.rel_seq.size();
    CHECK(k == 300, "replay total");
    for (int64_t i = 0; i < k; i++)
      CHECK(rx.rel_seq[i] == i + 1, "replay seq continuous");
    for (int64_t i = 0; i < k; i++)
    {
      int32_t id = rx.rel_id[i];
      if (i < 200)
        CHECK(id == 1000 + (int32_t)(i + 1), "child id map");
      else
        CHECK(id == 5000 + (int32_t)(i - 200 + 1), "parent id map");
    }
    CHECK(wait_for_file_tail(rs, 300), "recovered and new messages all persisted");
    rs.close();
    sh.shut(e.shm_name);
  }
  e.clean();
  puts("PASS crash");
}

// ---------------- 剧本 4：慢链半包 ----------------

static void case_slowlink()
{
  struct slow_callbacks : case_env
  {
    using case_env::case_env;
    int last_error = 0;
    void on_msg_failed(const char *, int32, int32 error) override { ++drops; last_error = error; }
  } e{"slow", "/sr_chk_slow", "/tmp/sr_chk_slow_wal"};
  e.clean();
  rel_shm sh;
  test_connection slow(4096);
  test_connection replacement;
  stepped_store rs;
  CHECK(rs_init(rs, sh, e) == 0, "init");
  CHECK(rs.attach_ch(&slow.channel) == 0, "attach slow connection");
  // 一字节消息可测到链路满时的回调，且不会产生 TCP 半包。
  char byte = 'x';
  for (int i = 0; i < 2000000 && e.drops == 0; ++i)
  {
    CHECK(rs.enqueue_unrel_mth(&byte, 1) == 0, "enqueue best effort");
    rs.send_round();
  }
  CHECK(e.drops == 1 && e.last_error == LBERR_OBJ_IS_FULL, "one queue-full callback");
  char msg[MSG_HEAD_SIZE + MSG_BODY_LEN];
  for (int i = 1; i <= 40; ++i)
  {
    make_msg(msg, 6000 + i, 1);
    CHECK(rs.enqueue_rel(msg, sizeof(msg)) == 0, "enqueue reliable on blocked link");
  }
  CHECK(rs.detach_ch() == 0, "detach blocked link");
  for (int i = 0; i < 40; ++i)
    rs.send_round();
  rs.write_round();
  CHECK(rs.max_send_seqno() == 40 && e.drops == 1, "all reliable messages retained");
  CHECK(rs.attach_ch(&replacement.channel) == 0 && rs.req_resend(1) == 0, "replay on new connection");
  rs.send_round();
  rx_model rx;
  CHECK(wait_for("slow link replay", 2000, [&]{rs.write_round(); rs.send_round(); rx.consume(replacement); return rx.rel_max() == 40;}),
        "receive all reliable messages on replacement");
  CHECK(rx.rel_seq.size() == 40, "complete replay");
  for (int i = 0; i < 40; ++i)
    CHECK(rx.rel_seq[i] == i+1 && rx.rel_id[i] == 6001+i, "replay order and contents");
  rs.close();
  sh.shut(e.shm_name);
  e.clean();
  puts("PASS slowlink");
}

// ---------------- 剧本 5：多生产线程并发 ----------------

static void case_multiprod()
{
  case_env e{"multi", "/sr_chk_multi", "/tmp/sr_chk_multi_wal"};
  e.clean();
  {
    rel_shm sh;
    t_rel rs;
    CHECK(rs_init(rs, sh, e) == 0, "init");
    CHECK(rs.start() == 0, "start");
    test_connection ch;
    rx_model rx;
    rs.attach_ch(&ch.channel);

    std::vector<std::thread> ths;
    for (int t = 0; t < 4; t++)
    {
      ths.emplace_back([&rs, t]()
                       {
      char msg[MSG_HEAD_SIZE + MSG_BODY_LEN];
      for (int i = 1; i <= 250; i++)
      {
        make_msg(msg, 10000 + t * 1000 + i, 1);
        while (rs.enqueue_rel_mth(msg, (int32)(MSG_HEAD_SIZE + MSG_BODY_LEN)) == LBERR_OBJ_IS_FULL)
          usleep(1000);
      } });
    }
    for (int t = 0; t < 2; t++)
    {
      ths.emplace_back([&rs]()
                       {
      char msg[MSG_HEAD_SIZE + MSG_BODY_LEN];
      for (int i = 1; i <= 250; i++)
      {
        make_msg(msg, 20000 + i, 2);
        // 满则重试（不得静默弃：未入队的消息不进任何账，账目会永不平）
        while (rs.enqueue_unrel_mth(msg, (int32)(MSG_HEAD_SIZE + MSG_BODY_LEN)) ==
               LBERR_OBJ_IS_FULL)
          usleep(1000);
      } });
    }
    for (auto &th : ths)
      th.join();
    wait_for("multiprod all rel", 10000, [&]
             {
    rx.consume(ch);
    return rx.rel_seq.size() == 1000; });
    // 尽力账目平：已收 + 已丢弃 == 500（尽力队列可能晚于可靠排空；谓词须
    // 持续消费通道，否则收端计数停在 rel 收满那一刻）
    wait_for("multi unrel account", 15000, [&]
             {
    rx.consume(ch);
    return rx.unrel_cnt + e.drops.load() == 500; });
    CHECK(rx.rel_seq.size() == 1000, "multi rel count");
    for (size_t i = 0; i < rx.rel_seq.size(); i++)
      CHECK(rx.rel_seq[i] == (int64_t)(i + 1), "multi seq order");
    CHECK(rx.unrel_cnt + e.drops.load() == 500, "unrel account");
    CHECK(wait_for_file_tail(rs, 1000), "flush all 1000 reliable records");
    rs.close();
    sh.shut(e.shm_name);
  }
  e.clean();
  printf("PASS multiprod\n");
}

// ---------------- 剧本 6：末条体撕裂（物理长度核对） ----------------

static void case_tornfile()
{
  // 写完 32 条并保留原队列。
  case_env e{"torn", "/sr_chk_torn", "/tmp/sr_chk_torn_wal"};
  e.clean();
  {
    rel_shm sh;
    stepped_store rs;
    CHECK(rs_init(rs, sh, e) == 0, "init");
    char msg[MSG_HEAD_SIZE + MSG_BODY_LEN];
    for (int i = 1; i <= 32; i++)
    {
      make_msg(msg, 7000 + i, 1);
      CHECK(rs.enqueue_rel_mth(msg, (int32)(MSG_HEAD_SIZE + MSG_BODY_LEN)) == 0, "enq");
      rs.send_round();
      rs.write_round();
    }
    CHECK(rs.max_send_seqno() == 32, "initial stream stamped");
    rs.close();
    sh.shut(); // 解除映射，保留原共享队列供重新挂接。
  }
  // 人为把末条消息体裁掉 4 字节（模拟崩溃撕裂点落在末条体上：账面三判据
  // 全过、唯物理长度不足——正是物理长度补位的形态）
  {
    char fname[192];
    snprintf(fname, sizeof(fname), "%s/sr_1.dat", e.wal_dir);
    int fd = open(fname, O_RDWR);
    CHECK(fd >= 0, "open wal");
    int64_t rec_off = 0;
    for (;;)
    {
      lb_common::send_rel_file_head h;
      if (pread(fd, &h, sizeof(h), rec_off) != (ssize_t)sizeof(h))
        break;
      rec_off += (int64_t)sizeof(h) + h.mem_len;
    }
    CHECK(rec_off > 16, "walked at least one record");
    CHECK(ftruncate(fd, rec_off - 4) == 0, "tear tail");
    close(fd);
  }
  // 原队列保留 32 号，修复后的文件先截到 31 号，再从队列补写。
  {
    rel_shm sh2;
    stepped_store rs;
    CHECK(rs_init(rs, sh2, e) == 0, "reopen original queue and WAL");
    CHECK(rs.max_write_seqno() == 31, "discard truncated file record");
    CHECK(rs.max_send_seqno() == 32, "original queue retains stamped record 32");
    CHECK(rs.start() == 0, "start recovered workers");
    CHECK(wait_for_file_tail(rs, 32), "worker repairs record 32 and persists new record 33");
    test_connection ch;
    rx_model rx;
    rs.attach_ch(&ch.channel);
    CHECK(rs.req_resend(1) == 0, "replay");
    wait_for("torn replay", 8000, [&]
             {
    rx.consume(ch);
    return rx.rel_max() == 33; });
    CHECK((int64_t)rx.rel_seq.size() == 33, "replay count");
    for (int64_t i = 0; i < 33; i++)
      CHECK(rx.rel_seq[i] == i + 1 && rx.rel_id[i] == (i == 32 ? 0 : 7001 + i), "replay order and recovered payload");
    rs.stop();
    rs.close();
    sh2.shut(e.shm_name);
  }
  e.clean();
  printf("PASS tornfile\n");
}

// ---------------- 剧本 7：大流量追逐（重放 vs 盖章/生产赛跑） ----------------

static void case_chase()
{
  // 大流量：2KB×600≈1.2MB；先落 300 条，重放启动后边发边生产后 300 条
  // ——文件段+队列段交错服务，以全量正确性收口
  case_env e{"chase", "/sr_chk_chase", "/tmp/sr_chk_chase_wal"};
  e.clean();
  {
    rel_shm sh;
    t_rel rs;
    CHECK(rs_init(rs, sh, e, 16 << 20) == 0, "init");
    CHECK(rs.start() == 0, "start");
    const int32 mlen = 2000;
    std::vector<char> big((size_t)MSG_HEAD_SIZE + mlen);
    make_msg(big.data(), 9000, 1);
    ((msg_head *)big.data())->body_len = mlen; // 大消息：头里写真长
    memset(big.data() + MSG_HEAD_SIZE, 0x5A, mlen);
    for (int i = 1; i <= 300; i++)
    {
      ((msg_head *)big.data())->id = 9000 + i;
      CHECK(rs.enqueue_rel_mth(big.data(), (int32)big.size()) == 0, "enq pre");
    }
    CHECK(wait_for("chase pre stamped", 10000, [&] { return rs.max_send_seqno() == 300 && rs.max_write_seqno() > 0; }), "file prefix ready for replay");

    test_connection ch;
    rx_model rx;
    rs.attach_ch(&ch.channel);
    CHECK(rs.req_resend(1) == 0, "chase replay");
    // 重放期间持续生产后 300 条（盖章照常，重放流追逐）
    std::thread prod([&rs, &big]()
                     {
    for (int i = 301; i <= 600; i++)
    {
      ((msg_head *)big.data())->id = 9000 + i;
      while (rs.enqueue_rel_mth(big.data(), (int32)big.size()) == LBERR_OBJ_IS_FULL)
        usleep(2000);
    } });
    wait_for("chase all", 15000, [&]
             {
    rx.consume(ch);
    return rx.rel_max() == 600; });
    prod.join();
    // attach→冻结握手窗口内已盖章消息照直发（req_resend 先于流量归外部
    // 契约；重放随后整段补发）——收端按号去重收口：1..600 全到
    {
      std::vector<int64_t> seqs(rx.rel_seq);
      std::sort(seqs.begin(), seqs.end());
      seqs.erase(std::unique(seqs.begin(), seqs.end()), seqs.end());
      if (seqs.size() != 600)
        dbg_dump_seq("chase", rx.rel_seq);
      CHECK(seqs.size() == 600, "chase dedup total");
      for (int64_t i = 0; i < 600; i++)
        CHECK(seqs[i] == i + 1, "chase order");
      // (号→消息) 映射：首见者记账，无重无漏
      std::map<int64_t, int32> idmap;
      for (size_t i = 0; i < rx.rel_seq.size(); i++)
        if (!idmap.count(rx.rel_seq[i]))
          idmap[rx.rel_seq[i]] = rx.rel_id[i];
      CHECK(idmap.size() == 600, "chase id map size");
      for (int64_t s = 1; s <= 600; s++)
        CHECK(idmap.count(s) && idmap[s] == 9000 + (int32_t)s, "chase id map");
    }
    CHECK(wait_for_file_tail(rs, 600), "flush complete chase stream");
    rs.close();
    sh.shut(e.shm_name);
  }
  e.clean();
  printf("PASS chase\n");
}

// ---------------- 剧本 8：非对齐消息尺寸重放（尾垫形态覆盖） ----------------

static void case_unaligned()
{
  // 消息长度 24+1..24+7（步进含 1..7 字节尾垫）：读侧交付判据必须按步进口径
  // （含垫），否则块尾落在垫区时越界——此剧本专打该形态
  case_env e{"unalign", "/sr_chk_unalign", "/tmp/sr_chk_unalign_wal"};
  e.clean();
  {
    rel_shm sh;
    stepped_store rs;
    CHECK(rs_init(rs, sh, e) == 0, "init");
    for (int i = 1; i <= 300; i++)
    {
      int32 body = 1 + (i % 7); // 1..7 字节体：垫宽随 i 变化
      char msg[MSG_HEAD_SIZE + 8];
      msg_head *h = (msg_head *)msg;
      h->magic = MSG_MAGIC;
      h->body_len = body;
      h->seqno = 0;
      h->kind = 1;
      h->id = 9500 + i;
      memset(msg + MSG_HEAD_SIZE, 0x3C, body);
      CHECK(rs.enqueue_rel_mth(msg, MSG_HEAD_SIZE + body) == 0, "enq");
      rs.send_round();
      rs.write_round();
    }
    CHECK(rs.max_send_seqno() == 300, "initial stream stamped");
    rs.close();
    sh.shut(); // 解除映射，保留原共享队列供重新挂接。
  }
  // 重新挂接原共享队列和原 WAL：全量重放走块读（非对齐步进全在文件里）
  {
    rel_shm sh2;
    stepped_store rs;
    CHECK(rs_init(rs, sh2, e) == 0, "reopen original queue and WAL");
    CHECK(rs.start() == 0, "restart");
    CHECK(rs.max_write_seqno() == 300, "recovered tail");
    test_connection ch;
    rx_model rx;
    rs.attach_ch(&ch.channel);
    CHECK(rs.req_resend(1) == 0, "replay");
    wait_for("unalign replay", 10000, [&]
             {
    rx.consume(ch);
    return rx.rel_max() == 300; });
    CHECK(rx.rel_seq.size() == 300, "replay count");
    for (int64_t i = 0; i < 300; i++)
      CHECK(rx.rel_seq[i] == i + 1, "replay order");
    for (int64_t i = 0; i < 300; i++)
      CHECK(rx.rel_id[i] == 9500 + (int32_t)(i + 1), "replay id map");
    rs.stop();
    rs.close();
    sh2.shut(e.shm_name);
  }
  e.clean();
  printf("PASS unaligned\n");
}

static void case_indexed_tail()
{
  char dir[] = "/tmp/sr_chk_indexed_XXXXXX";
  if (!mkdtemp(dir))
  {
    CHECK(false, "create indexed tail directory");
    return;
  }
  const std::string index = std::string(dir) + "/sr.idx";
  const std::string data = std::string(dir) + "/sr_1.dat";
  send_rel_file wal;
  CHECK(wal.init_file(dir, "sr", 1) == 0, "init indexed tail");
  char msg[] = "first";
  for (int seq = 1; seq <= 256; ++seq)
    CHECK(wal.write_data(msg, sizeof(msg), seq) >= 0, "write two full batches");
  wal.close();
  CHECK(wal.init_file(dir, "sr", 1) == 0 && wal.max_write_seqno() == 256, "recover indexed end");
  wal.close();

  struct stat st;
  CHECK(truncate(index.c_str(), sizeof(send_rel_anchor) + 5) == 0, "interrupt second index write");
  CHECK(wal.init_file(dir, "sr", 1) == 0 && wal.max_write_seqno() == 256, "recover data ahead of index");
  CHECK(stat(index.c_str(), &st) == 0 && st.st_size == 2 * sizeof(send_rel_anchor), "restore missing full batch");
  wal.close();
  CHECK(wal.init_file(dir, "sr", 1) == 0 && wal.max_write_seqno() == 256, "reopen rebuilt index");
  send_rel_file_reader reader{};
  CHECK(wal.read_data(reader, 256) == sizeof(msg) &&
        memcmp(reader.buf, msg, sizeof(msg)) == 0, "replay original record through rebuilt index");
  reader.close();
  // 4095 字节正文走直写。尾部只有一个填充字节，缺它也要丢弃整条。
  char direct[4095] = {};
  const auto full_batch_size = 256 * (sizeof(send_rel_file_head) + 8);
  const auto complete_end = full_batch_size + sizeof(send_rel_file_head) + 4096;
  CHECK(wal.write_data(direct, sizeof(direct), 257) == 1, "direct write with one padding byte");
  CHECK(stat(data.c_str(), &st) == 0 && st.st_size == (off_t)complete_end, "direct padding on disk");
  wal.close();
  CHECK(wal.init_file(dir, "sr", 1) == 0 && wal.max_write_seqno() == 257, "recover padded direct record");
  wal.close();
  CHECK(truncate(data.c_str(), complete_end - 1) == 0, "remove only the padding byte");
  CHECK(wal.init_file(dir, "sr", 1) == 0 && wal.max_write_seqno() == 256, "discard direct record missing padding");
  CHECK(stat(data.c_str(), &st) == 0 && st.st_size == (off_t)full_batch_size, "truncate at direct record header");
  char replacement[] = "again";
  CHECK(wal.write_data(replacement, sizeof(replacement), 257) >= 0, "replace direct record");
  wal.close();
  CHECK(wal.init_file(dir, "sr", 1) == 0 && wal.max_write_seqno() == 257, "recover rewritten tail");
  wal.close();
  unlink(data.c_str());
  unlink(index.c_str());
  rmdir(dir);
  printf("PASS indexed_tail\n");
}

static void case_full_batch()
{
  char dir[] = "/tmp/sr_chk_batches_XXXXXX";
  CHECK(mkdtemp(dir), "make batch directory");
  const std::string idx = std::string(dir) + "/sr.idx";
  const std::string first = std::string(dir) + "/sr_1.dat";
  const std::string second = std::string(dir) + "/sr_2.dat";
  send_rel_file wal;
  CHECK(wal.init_file(dir, "sr", 1) == 0, "open empty store");
  const int64_t base = 0;
  struct stat st;
  for (int n = 1; n <= SEND_REL_FILE_MAX_LINE + 128; ++n)
  {
    int64_t payload = base + n;
    if (n == 3 || n == 128 || n == 129 || n == SEND_REL_FILE_MAX_LINE + 1)
    {
      CHECK(wal.write_data(reinterpret_cast<char *>(&payload), sizeof(payload), payload - 1) == 0,
            "ignore already accepted sequence");
      CHECK(wal.write_data(reinterpret_cast<char *>(&payload), sizeof(payload), payload + 1) == LBERR_OBJ_STATE_LIMIT,
            "reject sequence gap before accepting next record");
    }
    int rc = wal.write_data(reinterpret_cast<char *>(&payload), sizeof(payload), payload);
    CHECK(rc >= 0, "append one record");
    if (n == 127)
    {
      CHECK(wal.flush_all() == 0, "flush partial data batch");
      CHECK(stat(idx.c_str(), &st) == 0 && st.st_size == 0, "127 records have no index");
      wal.close();
      CHECK(wal.init_file(dir, "sr", 1) == 0 && wal.max_write_seqno() == payload, "reopen partial batch");
    }
    if (n == 128 || n == SEND_REL_FILE_MAX_LINE)
    {
      CHECK(rc == 1 && wal.max_write_seqno() == payload, "publish full batch immediately");
      CHECK(stat(first.c_str(), &st) == 0 && st.st_size == n * 24, "complete data on disk");
      CHECK(stat(idx.c_str(), &st) == 0 && st.st_size == n / 128 * 24, "one index per 128");
      CHECK(access(second.c_str(), F_OK) < 0 && errno == ENOENT, "no next file yet");
      wal.close();
      CHECK(wal.init_file(dir, "sr", 1) == 0 && wal.max_write_seqno() == payload, "reopen indexed end");
    }
  }
  wal.close();
  CHECK(wal.init_file(dir, "sr", 1) == 0, "reopen second file");
  send_rel_anchor an;
  int fd = open(idx.c_str(), O_RDONLY);
  CHECK(fd >= 0 && pread(fd, &an, sizeof(an), 2048 * sizeof(an)) == sizeof(an), "read second file index");
  close(fd);
  CHECK(an.file_no == 2 && an.file_off == 0 && an.mem_size == 3072 &&
        an.seqno == base + SEND_REL_FILE_MAX_LINE + 1, "index includes all 128 headers and bodies");
  send_rel_file_reader r{};
  r.read_fd = -1;
  for (int n : {1, 127, 129, SEND_REL_FILE_MAX_LINE, SEND_REL_FILE_MAX_LINE + 1})
  {
    int64_t target = base + n, payload = 0;
    CHECK(wal.read_data(r, target, sizeof(payload)) == sizeof(payload), "replay old, cached, or next file record");
    memcpy(&payload, r.buf, sizeof(payload));
    CHECK(payload == target, "correct payload at each position");
  }
  close(r.read_fd);
  wal.close();
  unlink(first.c_str());
  unlink(second.c_str());
  unlink(idx.c_str());
  rmdir(dir);
  printf("PASS full_batch\n");
}

static void case_frozen_queue()
{
  case_env e{"freeze", "/sr_chk_freeze", "/tmp/sr_chk_freeze_wal"};
  e.clean();
  rel_shm sh;
  test_connection connection;
  stepped_store rs;
  CHECK(rs_init(rs, sh, e) == 0, "init frozen queue");
  char msg[MSG_HEAD_SIZE + MSG_BODY_LEN];
  for (int i = 1; i <= 3; ++i)
  {
    make_msg(msg, i, 1);
    CHECK(rs.enqueue_rel(msg, sizeof(msg)) == 0, "enqueue before freeze");
  }
  rs.send_round();
  CHECK(rs.attach_ch(&connection.channel) == 0, "attach for queue replay");
  CHECK(rs.req_resend(3) == 0 && rs.req_resend(2) == 0, "overlapping replay requests");
  rs.send_round();
  rs.write_round();
  CHECK(rs.max_write_seqno() == 0 && rs.frozen_from() == 1 && rs.first_readable() == 1,
        "three buffered records, frozen at first readable sequence");
  rs.send_round();
  rs.write_round();
  rx_model rx;
  CHECK(wait_for("overlapping replay", 1000, [&]{ rx.consume(connection); return rx.rel_seq.size() == 2; }),
        "receive two messages");
  CHECK(rx.rel_seq[0] == 2 && rx.rel_seq[1] == 3 && rs.frozen_from() == 0 && rs.first_readable() == 1,
        "earliest requested sequence through inclusive tail, then release");
  rs.close();
  sh.shut(e.shm_name);
  e.clean();
  puts("PASS frozen_queue");
}

static void case_message_limit()
{
  case_env e{"limits", "/sr_chk_limits", "/tmp/sr_chk_limits_wal"};
  e.clean();
  rel_shm sh;
  sh.open_shm(e.shm_name, REL_CAP);
  test_connection connection;
  stepped_store rs;
  auto init = [&](int limit) {
    return rs.init(e.wal_dir, "sr", sh.qhead, sh.qdata, sh.qdata_len, REL_CAP, e,
                   UNREL_CAP, -1, -1, 2, limit, 1);
  };
  CHECK(init(0) == LBERR_ARGV_WRONG && init(65537) == LBERR_ARGV_WRONG, "reject invalid maximum");
  CHECK(init(65536) == 0, "accept largest supported message");
  std::vector<char> msg(65536, 'L');
  make_msg(msg.data(), 8001, 1);
  reinterpret_cast<msg_head *>(msg.data())->body_len = msg.size() - MSG_HEAD_SIZE;
  CHECK(rs.enqueue_rel_mth(msg.data(), 65537) == LBERR_OBJ_NUM_LIMIT &&
        rs.enqueue_rel(msg.data(), 65537) == LBERR_OBJ_NUM_LIMIT &&
        rs.enqueue_unrel_mth(msg.data(), 65537) == LBERR_OBJ_NUM_LIMIT, "all producers enforce msg limit");
  CHECK(rs.enqueue_rel_mth(msg.data(), 65536) == 0, "max size concurrent enqueue");
  rs.send_round();
  rs.write_round();
  CHECK(rs.max_write_seqno() == 1, "max size direct WAL write");
  CHECK(rs.attach_ch(&connection.channel) == 0 && rs.req_resend(1) == 0, "replay max size");
  rs.send_round();
  rx_model rx;
  CHECK(wait_for("max size socket", 1000, [&]{rx.consume(connection); return rx.rel_max() == 1;}),
        "max size complete on real connection");
  CHECK(rx.rel_id[0] == 8001, "max size message header preserved");
  rs.close();
  sh.shut(e.shm_name);
  e.clean();
  puts("PASS message_limit");
}

static void case_replay_failure()
{
  struct checked_op : case_env
  {
    checked_op() : case_env("read_error", "/sr_chk_read_error", "/tmp/sr_chk_read_error_wal") {}
    void on_resend_failed(int64 seq, int32 error) override
    {
      if (seq != 1 || error != LBERR_OBJ_OPEN_FAIL) abort();
      ++drops;
    }
  } e;
  e.clean();
  rel_shm sh;
  constexpr int capacity = 32 << 10;
  sh.open_shm(e.shm_name, capacity);
  test_connection connection;
  stepped_store rs;
  CHECK(rs.init(e.wal_dir, "sr", sh.qhead, sh.qdata, sh.qdata_len, capacity, e, UNREL_CAP,
                -1, -1, 2, 8192, 1) == 0, "init file replay");
  std::vector<char> oversized(8193);
  CHECK(rs.enqueue_rel(oversized.data(), oversized.size()) == LBERR_OBJ_NUM_LIMIT, "enforce per-store maximum");
  std::vector<char> msg(5000);
  for (int i = 1; i <= 6; ++i)
  {
    make_msg(msg.data(), 7000 + i, 1);
    reinterpret_cast<msg_head *>(msg.data())->body_len = msg.size() - MSG_HEAD_SIZE;
    CHECK(rs.enqueue_rel(msg.data(), msg.size()) == 0, "enqueue direct WAL record");
    rs.send_round();
    rs.write_round();
  }
  CHECK(rs.max_write_seqno() == 6 && rs.first_readable() > 1, "record 1 is available only in the file");
  CHECK(rs.attach_ch(&connection.channel) == 0, "attach before read failure");
  std::string file = std::string(e.wal_dir) + "/sr_1.dat";
  std::string moved = file + ".test";
  CHECK(rename(file.c_str(), moved.c_str()) == 0, "simulate unavailable replay file");
  CHECK(rs.req_resend(1) == 0, "request unavailable file");
  rs.send_round();
  rs.send_round();
  CHECK(e.drops == 1 && rs.frozen_from() == 0, "one error callback with first unsent sequence");
  CHECK(rename(moved.c_str(), file.c_str()) == 0, "restore test file");
  CHECK(rs.req_resend(1) == 0, "retry after file restored");
  rs.send_round();
  rx_model rx;
  CHECK(wait_for("retry socket", 1000, [&]{
    rs.write_round();
    rs.send_round();
    rx.consume(connection);
    return rx.rel_max() == 6;
  }), "retry after restoring file");
  CHECK(rx.rel_seq.size() == 6 && e.drops == 1, "all six records, one failure callback");
  for (int i = 0; i < 6; ++i)
    CHECK(rx.rel_seq[i] == i + 1 && rx.rel_id[i] == 7001 + i, "restored file replay content");
  rs.close();
  sh.shut(e.shm_name);
  e.clean();
  puts("PASS replay_failure");
}

static void case_freeze_handoff()
{
  case_env e{"handoff", "/sr_chk_handoff", "/tmp/sr_chk_handoff_wal"};
  e.clean();
  rel_shm sh;
  test_connection connection;
  stepped_store rs;
  CHECK(rs_init(rs, sh, e, 16 << 10) == 0, "init freeze handoff");
  char msg[MSG_HEAD_SIZE + MSG_BODY_LEN];
  make_msg(msg, 1, 1);
  CHECK(rs.enqueue_rel(msg, sizeof(msg)) == 0, "enqueue before first freeze");
  rs.send_round();
  rs.freeze();
  CHECK(rs.frozen_from() == 0, "request alone does not confirm a freeze");
  rs.write_round();
  CHECK(rs.frozen_from() == 1 && rs.first_readable() == 1, "first slot retained");
  for (int i = 2; i <= 129; ++i)
  {
    make_msg(msg, i, 1);
    CHECK(rs.enqueue_rel(msg, sizeof(msg)) == 0, "enqueue while frozen");
    rs.send_round();
    rs.write_round();
  }
  CHECK(rs.first_readable() == 1, "original head retained while frozen");
  rs.thaw();
  rs.freeze(); // 两次请求之间不调度写线程。
  CHECK(rs.frozen_from() == 0, "second freeze must wait for its own confirmation");
  rs.write_round();
  CHECK(rs.frozen_from() == 1 && rs.first_readable() == 1, "back-to-back freeze retains first slot");
  rs.thaw();
  rs.write_round();
  const int64 first = rs.first_readable();
  CHECK(first > 1 && first < 129, "writer reclaimed a prefix and kept a readable suffix");
  rs.freeze();
  rs.thaw(); // 撤回尚未确认的请求。
  rs.write_round();
  rs.freeze();
  CHECK(rs.frozen_from() == 0, "cancelled request left no acknowledgement");
  rs.write_round();
  CHECK(rs.frozen_from() == first, "new freeze acknowledges the advanced queue head");

  CHECK(rs.attach_ch(&connection.channel) == 0 && rs.req_resend(first) == 0, "request retained suffix");
  rx_model rx;
  CHECK(wait_for("replay frozen suffix", 2000, [&]{
    rs.send_round();
    rs.write_round();
    rx.consume(connection);
    return rx.rel_max() == 129;
  }), "receive suffix from the confirmed head");
  CHECK(rx.rel_seq.size() == size_t(130 - first) && rs.frozen_from() == 0, "complete suffix and thaw");
  for (size_t i = 0; i < rx.rel_seq.size(); ++i)
    CHECK(rx.rel_seq[i] == first + int64(i) && rx.rel_id[i] == rx.rel_seq[i], "retained sequence and ID");
  rs.close();
  sh.shut(e.shm_name);
  e.clean();
  puts("PASS freeze_handoff");
}

static void case_control_queue_full()
{
  struct paused_callback : case_env
  {
    using case_env::case_env;
    void on_msg_failed(const char *, int32, int32) override
    {
      int64_t idle = 0;
      if (drops.compare_exchange_strong(idle, 1))
      {
        // 暂停消费；即使被测投递错误地等待，也会超时退出。
        for (int i = 0; i < 1500 && drops == 1; ++i)
          usleep(1000);
      }
    }
  } e("control_full", "/sr_chk_control_full", "/tmp/sr_chk_control_full_wal");
  e.clean();
  rel_shm sh;
  sh.open_shm(e.shm_name, REL_CAP);
  send_rel rs;
  CHECK(rs.init(e.wal_dir, "sr", sh.qhead, sh.qdata, sh.qdata_len, REL_CAP, e,
                1024, -1, -1, 2, SEND_REL_MAX_MSG_LEN, 1) == 0 && rs.start() == 0, "init tiny control queue");
  char msg[8] = {};
  CHECK(rs.enqueue_unrel_mth(msg, sizeof(msg)) == 0, "enter callback");
  CHECK(wait_for("callback entered", 1000, [&]{ return e.drops == 1; }), "hold sender");
  int rc = 0;
  for (int i = 0; i < 100 && rc == 0; ++i)
    rc = rs.detach_ch();
  const int resend_rc = rs.req_resend(1);
  const int msg_rc = rs.enqueue_unrel_mth(msg, sizeof(msg));
  e.drops = 2;
  CHECK(rc == LBERR_OBJ_IS_FULL && resend_rc == rc && msg_rc == rc, "full queue rejects each entry point");
  CHECK(wait_for("space for retry", 2000, [&]{ return rs.req_resend(1) == 0; }), "caller can retry");
  rs.close();
  sh.shut(e.shm_name);
  e.clean();
  puts("PASS control_queue_full");
}

int main(int argc, char *argv[])
{
  int only = (argc > 1) ? atoi(argv[1]) : 0;
  if (only == 0 || only == 1)
    case_basic();
  if (only == 0 || only == 2)
    case_disc_replay();
  if (only == 0 || only == 3)
    case_crash();
  if (only == 0 || only == 4)
    case_slowlink();
  if (only == 0 || only == 5)
    case_multiprod();
  if (only == 0 || only == 6)
    case_tornfile();
  if (only == 0 || only == 7)
    case_chase();
  if (only == 0 || only == 8)
    case_unaligned();
  if (only == 0 || only == 9)
    case_indexed_tail();
  if (only == 0 || only == 10)
    case_full_batch();
  if (only == 0 || only == 11)
    case_frozen_queue();
  if (only == 0 || only == 12)
    case_message_limit();
  if (only == 0 || only == 13)
    case_replay_failure();
  if (only == 0 || only == 14)
    case_freeze_handoff();
  if (only == 0 || only == 15)
    case_control_queue_full();
  printf(g_fail ? "RESULT: FAIL\n" : "RESULT: PASS\n");
  return g_fail;
}
