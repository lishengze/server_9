// test_l4_simple_thread.cpp —— L4 simple_thread 单线程封装 单元测试
//
// 测试目标: 验证 simple_thread.h 的单线程抽象基类，支持两种运行模式。
//   - 忙轮询（busyround=0）：线程循环调 do_work() 直到 to_stop
//   - 等待触发（busyround>0，loopround<10 自动调为 10）：
//     epoll 等待 eventfd → trigger() 唤醒 → do_work() × loopround 轮
//   - 子类必须实现 do_work()；to_stop 设置 state=3；join() 内部 to_stop+pthread_join
//   - 析构不会自动 join，需显式 join 后再析构
// 测试场景覆盖:
//   1. busy_round_mode_runs —— busyround=0 跑 100ms，cnt ≥ 100
//   2. poll_wait_mode_runs_with_trigger —— busyround=20，pollms=1000，trigger 后
//      800ms 内 +200（超时突发不在窗口内，断言对 trigger 失效有鉴别力）
//   3. to_stop_then_join_terminates —— join 后 cnt 不再变化
//   4. multiple_triggers_each_wakes_one_burst —— 逐次稳定后各 trigger 各 +100
//      （trigger 合并语义：连续快速 trigger 不保证逐个突发）
//   5. init_without_run_no_thread_created —— init 后不 run，无 do_work 被调
//   6. destructor_safe_after_to_stop_join —— to_stop+join 后析构不崩
// 测试类型: 正常路径 / 资源清理
//
#include "lbtest.h"
#include "simple_thread.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

using namespace lb_common;

// 计数器 worker：do_work 累加；可选择 trigger 模式
class counter_worker : public simple_thread {
public:
    std::atomic<int> cnt{0};
    int do_cnt = 0;             // 单次 do_work 增加量
    void set_inc(int n) { do_cnt = n; }
    void do_work() override {
        cnt.fetch_add(do_cnt);
    }
};

TEST(simple_thread, busy_round_mode_runs) {
    counter_worker w;
    w.set_inc(1);
    ASSERT_EQ(w.init_th(0, -1, 100), 0);     // busyround=0 → busy_run()
    ASSERT_EQ(w.run(), 0);

    // 等待至少 100 次累加
    for (int i = 0; i < 1000; ++i) {
        if (w.cnt.load() >= 100) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_GE(w.cnt.load(), 100);

    w.to_stop();
    w.join();
}

TEST(simple_thread, poll_wait_mode_runs_with_trigger) {
    counter_worker w;
    w.set_inc(10);
    // pollms=1000：epoll 超时同样会触发 do_work×loopround 突发（实现如此），
    // 拉长超时让"trigger 失效→最早也要 ~1s 后才有超时突发"，
    // 这样 800ms 截止窗口内的增长只能来自 trigger 本身——断言才有鉴别力
    ASSERT_EQ(w.init_th(20, -1, 1000), 0);
    ASSERT_EQ(w.run(), 0);

    // 热身：trigger() 只在线程已进入 epoll_wait（waitflag==1）时才写 eventfd，
    // 刚 run 完就触发会被丢弃——先触发一次等 burst 到来，确认线程就绪
    int warm = w.cnt.load();
    w.trigger();
    int loops = 0;
    while (w.cnt.load() < warm + 200 && loops < 2000) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        loops++;
    }
    ASSERT_TRUE(w.cnt.load() - warm >= 200);   // 线程已就绪且 trigger 链路通

    // 正式测量：单次 trigger = 1 个突发 = do_work × loopround(20) = +200
    int before = w.cnt.load();
    w.trigger();
    loops = 0;
    while (w.cnt.load() < before + 200 && loops < 800) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        loops++;
    }
    EXPECT_GE(w.cnt.load() - before, 200);

    w.to_stop();
    w.join();
}

TEST(simple_thread, to_stop_then_join_terminates) {
    counter_worker w;
    w.set_inc(1);
    ASSERT_EQ(w.init_th(0, -1, 100), 0);
    ASSERT_EQ(w.run(), 0);

    w.to_stop();
    w.join();

    // join 之后线程已退出，cnt 不会再变化
    int snap = w.cnt.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(w.cnt.load(), snap);
}

// 逐次 trigger 逐次唤醒：trigger 是"踢一脚"语义——burst 期间触发会被丢弃、
// eventfd 计数会合并，因此 N 次连续 trigger ≠ N 个突发；逐次等待稳定后再触发，
// 每次应恰好产生 1 个突发（do_work × loopround）
TEST(simple_thread, multiple_triggers_each_wakes_one_burst) {
    counter_worker w;
    w.set_inc(5);
    // pollms=1000 同上：让截止窗口内的增长只能来自 trigger
    ASSERT_EQ(w.init_th(20, -1, 1000), 0);
    ASSERT_EQ(w.run(), 0);

    // 热身：确认线程已进入 epoll_wait（waitflag==1），否则首次 trigger 会被丢弃
    int warm = w.cnt.load();
    w.trigger();
    int loops = 0;
    while (w.cnt.load() < warm + 100 && loops < 2000) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        loops++;
    }
    ASSERT_TRUE(w.cnt.load() - warm >= 100);

    for (int k = 0; k < 5; ++k) {
        int before = w.cnt.load();
        w.trigger();
        // 每次触发 = 1 个突发 = 5 × 20 = +100；截止 800ms << pollms
        loops = 0;
        while (w.cnt.load() < before + 100 && loops < 800) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            loops++;
        }
        EXPECT_GE(w.cnt.load() - before, 100);
        // 等突发结束、线程回到 epoll_wait（waitflag=1），下一次 trigger 才不丢
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    w.to_stop();
    w.join();
}

TEST(simple_thread, init_without_run_no_thread_created) {
    // init 后不 run → 无线程；to_stop 安全；cnt 为 0
    counter_worker w;
    w.set_inc(1);
    ASSERT_EQ(w.init_th(0, -1, 100), 0);

    // 没有 pthread_create，不应该有任何 do_work 被调用
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(w.cnt.load(), 0);

    w.to_stop();   // 没有线程在跑，to_stop 仅设置状态
    w.join();      // join() 内部 to_stop+pthread_join(thid=0，no-op)
}

TEST(simple_thread, destructor_safe_after_to_stop_join) {
    // 文档说明析构会关闭 epollfd/evtfd，但不会自动 join；
    // 标准用法是显式 join 后再让对象析构。这里验证该路径不崩。
    counter_worker w;
    w.set_inc(1);
    ASSERT_EQ(w.init_th(0, -1, 100), 0);
    ASSERT_EQ(w.run(), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_GT(w.cnt.load(), 0);

    w.to_stop();
    w.join();   // 显式 join 让线程退出后再析构——不崩即通过（冒烟）
}