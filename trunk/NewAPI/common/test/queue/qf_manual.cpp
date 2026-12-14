// 针对 2026-11-13 22:18 手工修复版 que_ccw_buf 的疑点复现（只读复现，不改库代码）
// 疑点1: write() 不推进 wrcmt（原版 que_proc_buf.cpp:88 有 atomic_store64(&que->wrcmt, tc+tlen)）
// 疑点2: write_cmt() 的 mem_len 少加 16 字节段头（原版头文件是 ALIGN_UP(len+sizeof(head), align)）
// 疑点3: pop_mth 在回绕缝边 CAS 期望值错位 → 活锁
// 疑点4: read_get(read_pos)+read_cmt(len) 跨缝漏记缝宽 → 写侧逐渐假死
// 疑点5: check_write_cmt 末尾 endpos 不刷新 → 并发写者窄窗口死循环
// 疑点6: check_write_cmt 跳缝后撞"在填"段紧自旋（反转判断须用扫描位置 cmt）
// 疑点7: 单线程 write+pop 多次回绕往返
//
// 编译运行（本目录内直接 g++，绕开 cmake 缓存陷阱）：
//   g++ -std=c++17 -O2 -g -D__linux__ -D_LINUX -DLINUX -I../../include \
//       qf_manual.cpp ../../src/que_ccw_buf.cpp ../../src/que_seq_buf.cpp \
//       ../../src/mutils.cpp -o qf_manual -lpthread && ./qf_manual
#include "que_ccw_buf.h"
#include "que_seq_buf.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <unistd.h>
#include <sys/wait.h>
#include <thread>
#include <atomic>

using namespace lb_common;

static int g_pass = 0, g_fail = 0;
static void report(bool ok, const char *name, const char *note)
{
  printf("[%s] %s%s%s\n", ok ? "PASS" : "FAIL", name, note[0] ? " -- " : "", note);
  ok ? g_pass++ : g_fail++;
}

// 跑在子进程里，防挂死拖垮整个测试；expect_alive=false 表示预期会挂死
static bool run_in_child(void (*fn)(), int timeout_sec)
{
  pid_t pid = fork();
  if (pid == 0)
  {
    alarm(timeout_sec);
    fn();
    _exit(0);
  }
  int st = 0;
  waitpid(pid, &st, 0);
  if (WIFSIGNALED(st))
    return false; // 被闹钟杀掉 = 挂死
  return (WEXITSTATUS(st) == 0);
}

// ---- 疑点1: 单线程 write() 后 wrcmt 是否推进、读者是否可见 ----
static void t1_body()
{
  que_ccw_buf q;
  if (q.init(1024, 8) != 0)
    _exit(2);
  char tmp[64], buf[64];
  memset(tmp, 0x5A, sizeof(tmp));
  int64 p1 = q.write(tmp, 32);
  int64 p2 = q.write(tmp, 32);
  char *d = nullptr;
  int64 r = q.read_get(d);
  if (!(p1 == 64 && p2 == 112 && r == 64 && memcmp(d, tmp, 32) == 0)) // 48=ALIGN_UP(32+16,8)
    _exit(1); // 位置不推进/读者不可见 → 疑点成立
  _exit(0);
}
static void t1()
{
  bool ok = run_in_child(t1_body, 10);
  report(ok, "疑点1否证: write() 连写两条位置递增且读者可见", ok ? "" : "write() 未推进 wrcmt（对照原版 que_proc_buf.cpp:88 缺 atomic_store64(&wrcmt, tc+tlen)）");
}

// ---- 疑点2: 两步写 write_get+write_cmt 的推进步长是否含 16 字节段头 ----
static void t2_body()
{
  que_ccw_buf q;
  if (q.init(1024, 8) != 0)
    _exit(2);
  char *d = nullptr;
  char a[100], b[100];
  memset(a, 0xAA, sizeof(a));
  memset(b, 0xBB, sizeof(b));
  int64 p1 = q.write_get(d, 100);
  memcpy(d, a, 100);
  q.write_cmt(p1, 100);
  int64 p2 = q.write_get(d, 100);
  // 正确步长 = ALIGN_UP(100+16, 8) = 120；缺段头则 = 104
  if (p2 - p1 != 120)
    _exit(1);
  memcpy(d, b, 100);
  q.write_cmt(p2, 100);
  // 读回第一条，验证未被第二条段头覆盖
  char *r = nullptr;
  int64 rp = q.read_get(r);
  if (!(rp == p1 && memcmp(r, a, 100) == 0))
    _exit(1);
  _exit(0);
}
static void t2()
{
  bool ok = run_in_child(t2_body, 10);
  report(ok, "疑点2否证: write_cmt 步长含 16 字节段头且旧数据不被覆盖", ok ? "" : "write_cmt 的 mem_len=ALIGN_UP(len,align) 少加 sizeof(ccw_qit_head)，条目互相重叠");
}

// ---- 疑点3: mth 写 + pop_mth 读，读位置走到缝边（roundend）是否活锁 ----
static void t3_body()
{
  que_ccw_buf q;
  if (q.init(512, 8) != 0) // 最小环
    _exit(2);
  // 184 字节正文加 16 字节段头：前两段都能入队，第三段必须绕回环首。
  char first[184] = {1}, second[184] = {2}, third[184] = {3}, buf[184];
  int64 p1 = q.write_mth(first, sizeof(first));
  int64 p2 = q.write_mth(second, sizeof(second));
  if (p1 <= 0 || p2 <= p1)
    _exit(2);
  int64 seam = q.next_pos(p2);
  if (q.pop_mth(buf, sizeof(buf)) != p1 || memcmp(buf, first, sizeof(buf)) != 0)
    _exit(1);
  int64 p3 = q.write_mth(third, sizeof(third));
  if (p3 != q.get_size() || p3 <= seam)
    _exit(2);
  if (q.pop_mth(buf, sizeof(buf)) != p2 || memcmp(buf, second, sizeof(buf)) != 0 ||
      q.get_read_pos() != seam)
    _exit(1);
  if (q.pop_mth(buf, sizeof(buf)) != p3 || memcmp(buf, third, sizeof(buf)) != 0 ||
      q.get_read_pos() != q.get_write_pos())
    _exit(1);
  _exit(0);
}
static void t3()
{
  bool ok = run_in_child(t3_body, 8);
  report(ok, "疑点3否证: pop_mth 能弹回绕缝后的条目", ok ? "" : "跨缝读取的位置或内容校验失败，或子进程未正常完成");
}

// ---- 疑点4: 合法配对 read_get(单参)+read_cmt(len) 跨缝多圈不漏账 ----
static void t4_body()
{
  que_ccw_buf q;
  if (q.init(512, 8) != 0)
    _exit(2);
  char tmp[200], out[200];
  memset(tmp, 0x44, sizeof(tmp));
  int starve_at = -1;
  for (int i = 0; i < 300; i++)
  {
    if (q.write_mth(tmp, 200) <= 0)
    {
      starve_at = i;
      break;
    }
    char *d = nullptr;
    int64 r = q.read_get(d); // 单参版：跨缝时自己把 rdcmt 推过缝
    if (r <= 0 || memcmp(d, tmp, 200) != 0)
      _exit(3); // 数据错
    q.read_cmt(200); // 长度式提交，长度=写入 user_len
  }
  if (starve_at >= 0 || q.get_used() != 0)
    _exit(1); // 假死或账没对上
  _exit(0);
}
static void t4()
{
  bool ok = run_in_child(t4_body, 15);
  report(ok, "疑点4否证: 合法配对 read_get(单参)+read_cmt(len) 跨缝多圈账目归零", ok ? "" : "合法配对仍漏账/假死");
}

// ---- 疑点6: check_write_cmt 跳缝后遇"在填"段是否紧自旋 ----
// 场景：W2 在环首占位未发布（write_get_mth 后暂停），W1 发布缝前段并
// 调 write_cmt_mth → 扫链跳缝后撞上 W2 的在填段 → 若用 wr 判反转会永转
static void t6_body()
{
  que_ccw_buf q;
  if (q.init(512, 8) != 0)
    _exit(2);
  char first[184] = {1}, second[184] = {2}, third[184] = {3}, buf[184];
  char *slot = nullptr;
  int64 p1 = q.write_mth(first, sizeof(first));
  if (p1 <= 0)
    _exit(2);
  int64 p2 = q.write_get_mth(slot, sizeof(second));
  if (p2 <= p1)
    _exit(2);
  memcpy(slot, second, sizeof(second));
  int64 seam = q.next_pos(p2);
  if (q.pop_mth(buf, sizeof(buf)) != p1 || memcmp(buf, first, sizeof(buf)) != 0)
    _exit(1);
  int64 p3 = q.write_get_mth(slot, sizeof(third));
  if (p3 != q.get_size() || p3 <= seam)
    _exit(2);

  // 第三段已占位但尚未发布；提交第二段时必须返回，读者此时只能读到第二段。
  q.write_cmt_mth(p2, sizeof(second));
  if (q.pop_mth(buf, sizeof(buf)) != p2 || memcmp(buf, second, sizeof(buf)) != 0 ||
      q.pop_mth(buf, sizeof(buf)) != 0)
    _exit(1);
  memcpy(slot, third, sizeof(third));
  q.write_cmt_mth(p3, sizeof(third));
  if (q.pop_mth(buf, sizeof(buf)) != p3 || memcmp(buf, third, sizeof(buf)) != 0 ||
      q.get_used() != 0)
    _exit(1);
  _exit(0);
}
static void t6()
{
  bool ok = run_in_child(t6_body, 8);
  report(ok, "疑点6否证: 提交检查撞缝后在填段一轮离开不空转", ok ? "" : "跨缝发布顺序或内容校验失败，或子进程未正常完成");
}

// ---- 疑点7: 单线程 write+pop 多次回绕往返 ----
static void t7_body()
{
  que_ccw_buf q;
  if (q.init(1024, 8) != 0)
    _exit(2);
  char t[200], b[256];
  memset(t, 0x5A, sizeof(t));
  int64 prev = 0;
  for (int i = 0; i < 60; i++)
  {
    int64 p = q.write(t, 200);
    if (p <= 0 || p <= prev)
      _exit(1);
    prev = p;
    if (q.pop(b, sizeof(b)) <= 0 || memcmp(b, t, 200) != 0)
      _exit(1);
  }
  _exit(0);
}
static void t7()
{
  bool ok = run_in_child(t7_body, 10);
  report(ok, "疑点7否证: 单线程 write+pop 跨多圈位置递增数据全对", ok ? "" : "write/pop 多圈回绕后位置回退或数据错");
}

// ---- 疑点5: 并发 write_mth，check_write_cmt 末尾 endpos 过期死循环 ----
static std::atomic<long> g_wcnt{0};
static void t5_writer(que_ccw_buf *q, int n)
{
  char tmp[100];
  for (int i = 0; i < n; i++)
  {
    memset(tmp, i & 0x7f, sizeof(tmp));
    if (q->write_mth(tmp, 100) > 0)
      g_wcnt++;
  }
}
static void t5_reader(que_ccw_buf *q, std::atomic<bool> *stop)
{
  char *d = nullptr;
  while (!stop->load(std::memory_order_relaxed))
  {
    int64 r = q->read_get(d);
    if (r > 0)
      q->read_cmt();
  }
}
static void t5_body()
{
  que_ccw_buf q;
  if (q.init(1 << 16, 8) != 0)
    _exit(2);
  std::atomic<bool> stop{false};
  std::thread rd(t5_reader, &q, &stop);
  std::thread w1(t5_writer, &q, 200000);
  std::thread w2(t5_writer, &q, 200000);
  w1.join();
  w2.join();
  stop.store(true);
  rd.join();
  _exit(0); // 全部 join 成功 → 疑点未触发
}
static void t5()
{
  bool ok = run_in_child(t5_body, 40);
  report(ok, "疑点5否证: 双写者+读者压力不挂死", ok ? "" : "压力中挂死（check_write_cmt 的 endpos 在循环内不刷新，wrpos 一变即死循环）");
}

int main()
{
  t1();
  t2();
  t3();
  t4();
  t5();
  t6();
  t7();
  printf("==== %d pass, %d fail ====\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
