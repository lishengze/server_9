// test_l4_time_thread.cpp —— L4 timer_thread timerfd 驱动定时器线程 单元测试
//
// 测试目标: 验证 time_thread.h 的定时器线程（epoll + timerfd 驱动）。
//   - init() 创建 timerfd + epoll；run() 启动；to_stop() + join()
//   - add_timer(event_info) 添加定时器，最小单位 TIMER_MIN_UNIT_US=10us
//     （仅 <10us 的值被放大，≥10us 原样传入回调）
//   - 单次/周期性都通过 isperiod 字段区分
// 注意：add_timer 一律在 run() 之前调用——ASSERT 失败立即 return 时线程未启动，
//   不存在"运行中的线程引用已析构栈对象"的 UAF 路径（timer_thread 析构不 join）。
// 测试场景覆盖:
//   1. init_thread_creates_timefd —— init+run 不崩
//   2. add_one_shot_timer_fires —— 50ms 单次 timer 触发回调 cnt ≥ 1，参数精确
//   3. add_periodic_timer_fires_twice —— 50ms 周期 150ms 内触发 ≥ 2 次
//   4. stop_with_pending_timer_no_crash —— 带 500ms 未触发 timer 直接 stop 不崩
//   5. to_stop_terminates —— to_stop 限时 < 2s 退出
// 测试类型: 正常路径 / 边界条件 / 资源清理
//
#include "lbtest.h"
#include "time_thread.h"
#include "time_event.h"
#include "mevent.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>

using namespace lb_common;

class timer_counter : public time_event_op {
public:
    std::atomic<int> cnt{0};
    std::atomic<int32> last_isperiod{-1};   // 定时器线程写、主线程读：必须原子
    std::atomic<int32> last_timer{-1};
    void deal_timer(int32 is_period, int32 timer, char *pbuf) override {
        cnt.fetch_add(1);
        last_isperiod.store(is_period);
        last_timer.store(timer);
    }
};

TEST(time_thread, init_thread_creates_timefd) {
    timer_thread tt;
    ASSERT_EQ(tt.init(), 0);
    ASSERT_EQ(tt.run(), 0);

    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    tt.to_stop();
    tt.join();
}

TEST(time_thread, add_one_shot_timer_fires) {
    timer_thread tt;
    ASSERT_EQ(tt.init(), 0);

    timer_counter tc;
    time_event_info ev;
    ev.op = &tc;
    ev.isperiod = 0;
    ev.timer = 50000;   // 50ms（≥10us 不被放大，回调应原样收到 50000）
    std::memset(ev.buf, 0, sizeof(ev.buf));

    ASSERT_EQ(tt.add_timer(ev), 0);
    ASSERT_EQ(tt.run(), 0);

    // 等到回调被调用
    for (int i = 0; i < 200; ++i) {
        if (tc.cnt.load() >= 1) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_GE(tc.cnt.load(), 1);
    EXPECT_EQ(tc.last_isperiod.load(), 0);
    EXPECT_EQ(tc.last_timer.load(), 50000);

    tt.to_stop();
    tt.join();
}

TEST(time_thread, add_periodic_timer_fires_twice) {
    timer_thread tt;
    ASSERT_EQ(tt.init(), 0);

    timer_counter tc;
    time_event_info ev;
    ev.op = &tc;
    ev.isperiod = 1;          // 周期性
    ev.timer = 50000;         // 50ms
    std::memset(ev.buf, 0, sizeof(ev.buf));

    ASSERT_EQ(tt.add_timer(ev), 0);
    ASSERT_EQ(tt.run(), 0);

    // 150ms 内应至少 2 次
    for (int i = 0; i < 100; ++i) {
        if (tc.cnt.load() >= 2) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_GE(tc.cnt.load(), 2);
    EXPECT_EQ(tc.last_isperiod.load(), 1);

    tt.to_stop();
    tt.join();
}

TEST(time_thread, stop_with_pending_timer_no_crash) {
    // timer_thread 没暴露 delete_timer 接口（list 私有）。
    // 验证：add 成功后立刻 stop，list 中残留未触发 timer 不崩溃、也不触发回调
    timer_thread tt;
    ASSERT_EQ(tt.init(), 0);

    timer_counter tc;
    time_event_info ev;
    ev.op = &tc;
    ev.isperiod = 0;
    ev.timer = 500000;   // 500ms
    std::memset(ev.buf, 0, sizeof(ev.buf));

    ASSERT_EQ(tt.add_timer(ev), 0);
    ASSERT_EQ(tt.run(), 0);
    tt.to_stop();        // 立即停止，timer 从未到点
    tt.join();
    EXPECT_EQ(tc.cnt.load(), 0);
}

TEST(time_thread, to_stop_terminates) {
    timer_thread tt;
    ASSERT_EQ(tt.init(), 0);
    ASSERT_EQ(tt.run(), 0);

    auto start = std::chrono::steady_clock::now();
    tt.to_stop();
    tt.join();
    auto end = std::chrono::steady_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
    EXPECT_LT((int)ms, 2000);
}
