// test_l2_wait_wake.cpp —— L2 event_wake 事件唤醒（eventfd 封装）单元测试
//
// 测试目标: 验证 wait_wake.h 基于 eventfd 的事件唤醒机制。
//   - init(need_multicast=0) 建 eventfd；need_multicast=1 时带 EFD_SEMAPHORE
//     标志（每 wake 一次可独立 read 一次，wake 多次 read 多次）
//   - wake(arg) 写 arg 到 eventfd（累加或覆盖取决于是否 EFD_SEMAPHORE）
//   - reset() 非阻塞 read 消耗一次唤醒
//   - destroy() close eventfd；可反复 init/destroy 复用对象
// 测试场景覆盖:
//   1. init_creates_eventfd —— init() 建 fd>0，destroy() 后 fd==-1
//   2. multicast_mode_accumulates —— semaphore 模式 wake 3 次 read 3 次每次返 1
//   3. semaphore_mode_single_read —— 非 semaphore wake 3 次单 read 返累计 3
//   4. wake_with_ctl_arg —— wake(5) 单 read 返 5
//   5. wake_without_init_returns_error —— 未 init 调 wake 返 LBERR_OBJ_WRITE_FAIL
//   6. reset_consumes_event —— reset() 后再 read 返 EAGAIN(-1)
//   7. reinit_after_destroy —— destroy 后再 init 可复用（fd 可能复用）
// 测试类型: 正常路径 / 错误码 / 资源清理
//
#include "lbtest.h"
#include "wait_wake.h"
#include "comm_errno.h"

#include <sys/eventfd.h>
#include <unistd.h>

using namespace lb_common;

TEST(wait_wake, init_creates_eventfd) {
    event_wake ew;
    EXPECT_EQ(ew.get_fd(), -1);  // 初始未初始化
    int32 rc = ew.init();
    EXPECT_EQ(rc, 0);
    int32 fd = ew.get_fd();
    EXPECT_TRUE(fd > 0);
    ew.destroy();
    EXPECT_EQ(ew.get_fd(), -1);
}

TEST(wait_wake, semaphore_mode_reads_one_each_time) {
    // need_multicast=1 (EFD_SEMAPHORE)：wake 多少次 read 就能 read 多少次（每次 read 减 1）
    event_wake ew;
    int32 rc = ew.init(1);
    ASSERT_EQ(rc, 0);
    int32 fd = ew.get_fd();

    // wake 3 次
    EXPECT_EQ(ew.wake(1), 0);
    EXPECT_EQ(ew.wake(1), 0);
    EXPECT_EQ(ew.wake(1), 0);

    // 读取 3 次：每次返回 1（EFD_SEMAPHORE）
    for (int i = 0; i < 3; ++i) {
        uint64 v = 0;
        ssize_t n = ::read(fd, &v, sizeof(v));
        EXPECT_EQ((int)n, (int)sizeof(v));
        EXPECT_EQ(v, 1ULL);
    }
    ew.destroy();
}

TEST(wait_wake, counter_mode_single_read_returns_total) {
    // need_multicast=0 (无 EFD_SEMAPHORE)：wake 多次累加，但单次 read 拿全部
    event_wake ew;
    int32 rc = ew.init(0);
    ASSERT_EQ(rc, 0);
    int32 fd = ew.get_fd();

    EXPECT_EQ(ew.wake(1), 0);
    EXPECT_EQ(ew.wake(1), 0);
    EXPECT_EQ(ew.wake(1), 0);

    // 单次 read 应返回累计 3
    uint64 v = 0;
    ssize_t n = ::read(fd, &v, sizeof(v));
    EXPECT_EQ((int)n, (int)sizeof(v));
    EXPECT_EQ(v, 3ULL);
    ew.destroy();
}

TEST(wait_wake, wake_with_ctl_arg) {
    // 非信号量模式：wake(5) 单次 read 返回 5
    event_wake ew;
    int32 rc = ew.init(0);
    ASSERT_EQ(rc, 0);
    EXPECT_EQ(ew.wake(5), 0);
    uint64 v = 0;
    ssize_t n = ::read(ew.get_fd(), &v, sizeof(v));
    EXPECT_EQ((int)n, (int)sizeof(v));
    EXPECT_EQ(v, 5ULL);
    ew.destroy();
}

TEST(wait_wake, wake_without_init_returns_error) {
    event_wake ew;
    // 未 init，wake 应返回错误
    int32 rc = ew.wake(1);
    EXPECT_EQ(rc, LBERR_OBJ_WRITE_FAIL);
}

TEST(wait_wake, reset_consumes_event) {
    // reset() 会做 read(非阻塞)，消耗一次唤醒
    event_wake ew;
    int32 rc = ew.init(0);  // 非 semaphore：wake 一次累加 1
    ASSERT_EQ(rc, 0);
    EXPECT_EQ(ew.wake(1), 0);
    ew.reset();
    // 再读应该是 0（非阻塞）
    uint64 v = 99;
    ssize_t n = ::read(ew.get_fd(), &v, sizeof(v));
    EXPECT_EQ((int)n, -1);  // EAGAIN
    ew.destroy();
}

TEST(wait_wake, reinit_after_destroy) {
    // init 后 destroy 再 init，应能复用对象
    // 注意：Linux 分配最低可用 fd，fd 复用规则使 fd2 可能 == fd1
    event_wake ew;
    EXPECT_EQ(ew.init(), 0);
    int32 fd1 = ew.get_fd();
    EXPECT_TRUE(fd1 > 0);
    ew.destroy();
    EXPECT_EQ(ew.init(), 0);
    int32 fd2 = ew.get_fd();
    EXPECT_TRUE(fd2 > 0);
    // fd 复用：close 后新建可能得到同一数字（这是合法行为）
    ew.destroy();
}
