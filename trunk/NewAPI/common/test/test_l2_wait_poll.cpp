// test_l2_wait_poll.cpp —— L2 wait_poll_multi epoll 多事件轮询器 单元测试
//
// 测试目标: 验证 wait_poll.h 提供的 epoll 事件循环基类。
//   - init(wakenum) 建 epoll fd + change_event；add_wake/mode_wake/remove_wake/
//     delete_wake/info 注册或注销 epoll_event_op 子类对象
//   - wait(waitms) 阻塞等待，事件触发子类的 deal_event()/deal_error()/deal_close()
//   - EPOLLERR 与 EPOLLHUP 都触发 deal_error（管道写端关闭的典型场景）
// 测试场景覆盖:
//   1. one_poll_add_del_eventfd —— 单 eventfd add→write→wait→deal_event=1
//   2. multi_poll_two_fds —— 2 个 eventfd 同时注册，独立触发 deal_event
//   3. level_trigger_signals_each_time —— LT 模式不消费数据连续 3 次 wait 都触发
//   4. deal_event_called_once_per_poll —— 单次触发单次 wait deal_cnt=1
//   5. remove_unregistered_fd_returns_error —— 未 add 直接 remove 返错或 0 不崩
//   6. close_pipe_triggers_error —— pipe 写端关闭 → 读端 EPOLLHUP → deal_error
// 测试类型: 正常路径 / 边界条件 / 资源清理
// 关联 bug 修复: Bug-WP-5（HUP 也算 error）
//
#include "lbtest.h"
#include "wait_poll.h"
#include "comm_errno.h"

#include <fcntl.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <cstring>
#include <chrono>
#include <thread>

using namespace lb_common;

// 计数器
class fd_event : public epoll_event_op {
public:
    int fd = -1;
    int evt_cnt = 0;
    int err_cnt = 0;
    fd_event() { set_event(0, 0, 1); }
    int32 get_fd() override { return fd; }
    void deal_event() override { evt_cnt++; }
    void deal_error() override { err_cnt++; }
    void set_fd(int f) { fd = f; }
};

// 简易 eventfd 工具：创建+nonblock
static int make_eventfd() {
    int fd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    return fd;
}

// 把 eventfd 写成 1，触发水平触发
static void fire_eventfd(int fd) {
    uint64 v = 1;
    ::write(fd, &v, sizeof(v));
}

TEST(wait_poll, one_poll_add_del_eventfd) {
    wait_poll_multi wpm;
    ASSERT_EQ(wpm.init(4), 0);

    int fd = make_eventfd();
    ASSERT_TRUE(fd > 0);

    fd_event ev;
    ev.set_fd(fd);
    ASSERT_EQ(wpm.add_wake(ev), 0);

    // 写一次 eventfd
    fire_eventfd(fd);

    // wait 100ms 必能收到
    int32 ret = wpm.wait(100);
    EXPECT_GT(ret, 0);
    EXPECT_EQ(ev.evt_cnt, 1);

    // remove + delete（确保不残留）
    wpm.remove_wake(ev);
    wpm.wait(50);   // 处理 del

    ::close(fd);
    wpm.destroy();
}

TEST(wait_poll, multi_poll_two_fds) {
    wait_poll_multi wpm;
    ASSERT_EQ(wpm.init(4), 0);

    int fd1 = make_eventfd();
    int fd2 = make_eventfd();
    ASSERT_TRUE(fd1 > 0);
    ASSERT_TRUE(fd2 > 0);

    fd_event ev1, ev2;
    ev1.set_fd(fd1);
    ev2.set_fd(fd2);
    ASSERT_EQ(wpm.add_wake(ev1), 0);
    ASSERT_EQ(wpm.add_wake(ev2), 0);

    // 只触发 fd1
    fire_eventfd(fd1);
    int32 ret = wpm.wait(100);
    EXPECT_GT(ret, 0);
    EXPECT_GE(ev1.evt_cnt, 1);  // LT 模式下可能多次触发
    EXPECT_EQ(ev2.evt_cnt, 0);

    // 再触发 fd2
    fire_eventfd(fd2);
    ret = wpm.wait(100);
    EXPECT_GT(ret, 0);
    EXPECT_GE(ev1.evt_cnt, 1);  // fd1 仍可能触发
    EXPECT_GE(ev2.evt_cnt, 1);

    wpm.remove_wake(ev1);
    wpm.remove_wake(ev2);
    wpm.wait(50);

    ::close(fd1);
    ::close(fd2);
    wpm.destroy();
}

TEST(wait_poll, level_trigger_signals_each_time) {
    // LT（水平触发）：不消费 eventfd 数据 → 每次 wait 都会触发
    wait_poll_multi wpm;
    ASSERT_EQ(wpm.init(2), 0);

    int fd = make_eventfd();
    fd_event ev;
    ev.set_fd(fd);
    ASSERT_EQ(wpm.add_wake(ev), 0);

    fire_eventfd(fd);   // 写一次（不读）

    // wait 3 次，每次都应触发 deal_event（LT 模式）
    int32 r1 = wpm.wait(50);
    int32 r2 = wpm.wait(50);
    int32 r3 = wpm.wait(50);
    EXPECT_GT(r1, 0);
    EXPECT_GT(r2, 0);
    EXPECT_GT(r3, 0);
    EXPECT_EQ(ev.evt_cnt, 3);

    // 消费掉 eventfd
    uint64 v;
    ::read(fd, &v, sizeof(v));

    wpm.remove_wake(ev);
    wpm.wait(50);
    ::close(fd);
    wpm.destroy();
}

class counting_event_op : public epoll_event_op {
public:
    int fd = -1;
    int deal_cnt = 0;
    int err_cnt = 0;
    int close_cnt = 0;
    counting_event_op() { set_event(0, 0, 1); }
    int32 get_fd() override { return fd; }
    void deal_event() override { deal_cnt++; }
    void deal_error() override { err_cnt++; }
    void deal_close() override { close_cnt++; }
    void set_fd(int f) { fd = f; }
};

TEST(wait_poll, deal_event_called_once_per_poll) {
    // 单次触发，单次 wait：deal_cnt = 1
    wait_poll_multi wpm;
    ASSERT_EQ(wpm.init(2), 0);

    int fd = make_eventfd();
    counting_event_op ev;
    ev.set_fd(fd);
    ASSERT_EQ(wpm.add_wake(ev), 0);

    fire_eventfd(fd);
    int32 ret = wpm.wait(100);
    EXPECT_GT(ret, 0);
    EXPECT_EQ(ev.deal_cnt, 1);
    EXPECT_EQ(ev.err_cnt, 0);

    // 消费
    uint64 v;
    ::read(fd, &v, sizeof(v));

    wpm.remove_wake(ev);
    wpm.wait(50);
    ::close(fd);
    wpm.destroy();
}

TEST(wait_poll, remove_unregistered_fd_is_tolerated) {
    wait_poll_multi wpm;
    ASSERT_EQ(wpm.init(2), 0);

    int fd = make_eventfd();
    counting_event_op ev;
    ev.set_fd(fd);
    // 没有 add_wake，直接 remove_wake。
    // 实现对未注册 fd 的 DEL 宽容处理、返回 0（epoll_ctl DEL 对未注册 fd 本就
    // 返回 ENOENT，实现选择吞掉；删除延迟队列也不会有条目）——按现行为钉住。
    int32 rc = wpm.remove_wake(ev);
    EXPECT_EQ(rc, 0);

    ::close(fd);
    wpm.destroy();
}

TEST(wait_poll, close_pipe_triggers_error) {
    // pipe 写端关闭 → 读端收到 EPOLLHUP/EPOLLERR → 触发 deal_error
    // 用 eventfd 不行（无对端关闭语义），改用 pipe
    int pipefd[2];
    ASSERT_EQ(::pipe(pipefd), 0);

    // 设读端为 nonblock + cloexec（避免泄漏）
    int fl = ::fcntl(pipefd[0], F_GETFL, 0);
    ::fcntl(pipefd[0], F_SETFL, fl | O_NONBLOCK);
    ::fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);

    wait_poll_multi wpm;
    ASSERT_EQ(wpm.init(2), 0);

    counting_event_op ev;
    ev.set_fd(pipefd[0]);
    ASSERT_EQ(wpm.add_wake(ev), 0);

    // 关闭写端 → 读端触发 EPOLLHUP
    ::close(pipefd[1]);

    int32 ret = wpm.wait(100);
    EXPECT_GT(ret, 0);
    EXPECT_GE(ev.err_cnt, 1);  // Bug-WP-5 修复：HUP 也算 error

    wpm.remove_wake(ev);
    wpm.wait(50);
    ::close(pipefd[0]);
    wpm.destroy();
}