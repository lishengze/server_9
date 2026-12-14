// test_l5_reconnect_ctl.cpp —— L5 reconnect_ctl 断线重连控制 单元测试
//
// 测试目标: 验证 reconnect_ctl.h 的断线重连控制（无独立连接状态机——
//   "当前是否连接"由业务侧维护，本类只管曾经连过标志 + 断线时间 + 重连计数）。
//   - init(max_reconnect)：0=无限重连，>0=达到上限后停止
//   - set_connected()：置 have_connected 标志并清零重连计数（无条件）
//   - set_disconnected()：记录断线时间（无条件）
//   - check_reconnect(interval)：先过 max 上限门（从未连上也受限）；从未连接过
//     → true 并计数+1（驱动首连，不记断线时间）；曾连接过后按"距断线 ≥ interval"
//     节流（tdisc==0 立即触发），返回 true 时计数+1 并重置断线时间（作下次间隔起点）
//   - reset_reconnect_count() 手动清零
// 测试场景覆盖:
//   1. ctor_initial_state —— 构造/init 后 count==0、max 归位、have_connected==false、无断线时间
//   2. first_connect_drive —— 从未 set_connected 过：true 且计数纳入 max 上限门（首连驱动）
//   3. set_connected_semantics —— set_connected 置标志并清零计数；tdisc==0 时 check 立即触发
//   4. reconnect_in_interval —— 紧接断线 check_reconnect(2)=false（间隔未到）
//   5. reconnect_after_interval —— 断线 2s 后 check_reconnect(1)=true，count++；set_connected 清零
//   6. max_reconnect_limit —— max=2 时第 3 次 check_reconnect 返 false
//   7. reset_reconnect_count —— reset_reconnect_count 把 count 清零
//   8. multi_thread_set_state —— 32 线程并发 set_connected/set_disconnected，
//      无崩溃、count 不被状态切换路径污染
// 测试类型: 正常路径 / 边界条件 / 并发压力
//
#include "lbtest.h"
#include "reconnect_ctl.h"
#include "barrier.h"

#include <thread>
#include <vector>
#include <chrono>
#include <ctime>

using namespace lb_common;

TEST(reconnect_ctl, ctor_initial_state) {
    reconnect_ctl rc;
    rc.init(0);                       // 0=无限重连
    EXPECT_FALSE(rc.have_connected());  // 构造后从未连接过
    EXPECT_EQ((int)rc.get_reconnect_count(), 0);
    EXPECT_EQ((int)rc.get_max_reconnect(), 0);
    EXPECT_EQ((long)rc.get_disconnect_time(), 0);  // 未断线过
}

TEST(reconnect_ctl, first_connect_drive) {
    // 首连驱动（f748427 语义）：从未成功连接过（set_connected 未调过）时
    // check_reconnect 返回 true 并递增重连计数——从未连上的链接同样纳入
    // 重连计数与 max_reconnect 上限门；首连路径不触碰断线时间。
    reconnect_ctl rc;
    rc.init(2);
    EXPECT_TRUE(rc.check_reconnect(60));
    EXPECT_EQ((int)rc.get_reconnect_count(), 1);
    EXPECT_TRUE(rc.check_reconnect(60));
    EXPECT_EQ((int)rc.get_reconnect_count(), 2);
    // 第三次：count(2) >= max(2)，上限门拦截（首连也受限）
    EXPECT_FALSE(rc.check_reconnect(60));
    EXPECT_EQ((int)rc.get_reconnect_count(), 2);       // 拦截不增计数
    EXPECT_EQ((long)rc.get_disconnect_time(), 0);      // 首连路径不记断线时间
    EXPECT_FALSE(rc.have_connected());
}

TEST(reconnect_ctl, set_connected_semantics) {
    // set_connected：置 have_connected 标志 + 无条件清零重连计数
    reconnect_ctl rc;
    rc.init(5);
    rc.set_connected();
    EXPECT_TRUE(rc.have_connected());
    EXPECT_EQ((int)rc.get_reconnect_count(), 0);
    // tdisc==0（从未断线）时 check_reconnect 立即触发并计数
    EXPECT_TRUE(rc.check_reconnect(60));
    EXPECT_EQ((int)rc.get_reconnect_count(), 1);
    // 再次 set_connected 清零计数
    rc.set_connected();
    EXPECT_EQ((int)rc.get_reconnect_count(), 0);
}

TEST(reconnect_ctl, reconnect_in_interval) {
    // 重连间隔 2 秒，刚断线立即 check_reconnect(2) → false（间隔未到）
    reconnect_ctl rc;
    rc.init(0);
    rc.set_connected();
    rc.set_disconnected();
    // 紧接断线，不应需要立即重连
    bool r1 = rc.check_reconnect(2);
    EXPECT_FALSE(r1);
    EXPECT_EQ((int)rc.get_reconnect_count(), 0);
}

TEST(reconnect_ctl, reconnect_after_interval) {
    // 重连间隔 1 秒，断线后 sleep 2s，再 check_reconnect(1) → true
    reconnect_ctl rc;
    rc.init(0);
    rc.set_connected();
    rc.set_disconnected();
    std::this_thread::sleep_for(std::chrono::seconds(2));
    bool r = rc.check_reconnect(1);
    EXPECT_TRUE(r);
    EXPECT_EQ((int)rc.get_reconnect_count(), 1);
    // set_connected() 后会重置计数
    rc.set_connected();
    EXPECT_EQ((int)rc.get_reconnect_count(), 0);
}

TEST(reconnect_ctl, max_reconnect_limit) {
    // 最大 2 次，第 3 次返回 false
    reconnect_ctl rc;
    rc.init(2);
    rc.set_connected();
    rc.set_disconnected();
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    EXPECT_TRUE(rc.check_reconnect(1));
    EXPECT_EQ((int)rc.get_reconnect_count(), 1);

    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    EXPECT_TRUE(rc.check_reconnect(1));
    EXPECT_EQ((int)rc.get_reconnect_count(), 2);

    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    // 第三次已经超过 max_reconnect(2)
    bool r3 = rc.check_reconnect(1);
    EXPECT_FALSE(r3);
    EXPECT_EQ((int)rc.get_reconnect_count(), 2);
}

TEST(reconnect_ctl, reset_reconnect_count) {
    reconnect_ctl rc;
    rc.init(3);
    rc.set_connected();
    rc.set_disconnected();
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    EXPECT_TRUE(rc.check_reconnect(1));
    EXPECT_EQ((int)rc.get_reconnect_count(), 1);
    rc.reset_reconnect_count();
    EXPECT_EQ((int)rc.get_reconnect_count(), 0);
}

TEST(reconnect_ctl, multi_thread_set_state) {
    // 32 线程并发 set_connected/set_disconnected，验证无崩溃、最终状态合法
    reconnect_ctl rc;
    rc.init(0);
    constexpr int N = 32;
    constexpr int ITERS = 100;
    thread_barrier bar(N);
    std::vector<join_thread> threads;
    threads.reserve(N);
    for (int i = 0; i < N; ++i) {
        threads.emplace_back([&, i] {
            bar.wait();
            for (int j = 0; j < ITERS; ++j) {
                if ((i + j) % 2 == 0) {
                    rc.set_connected();
                } else {
                    rc.set_disconnected();
                }
            }
        });
    }
    threads.clear(); // join

    // check_reconnect 是"单线程检查"契约，本用例不调它，只有状态切换线程：
    // 状态切换路径（set_connected/set_disconnected）不得触碰重连计数。
    EXPECT_EQ((int)rc.get_reconnect_count(), 0);
    EXPECT_TRUE(rc.have_connected());
}
