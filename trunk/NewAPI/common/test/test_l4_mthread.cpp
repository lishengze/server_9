// test_l4_mthread.cpp —— L4 mthread + mthread_pool 多线程事件队列 单元测试
//
// 测试目标: 验证 mthread.h 提供的事件线程池。
//   - mthread：单线程（含事件队列 + epoll 等待）
//     * init_th(id, max_poll_num, eventq_size, eventq_loop_num, waitms=100)
//     * run() 启动；to_stop()+join()
//     * 业务通常从 eventq 拿 event 派发
//   - mthread_pool：多 mthread 管理 + 事件分发
//     * init(max_thread_num, max_poll_num, eventq_size, eventq_busy_num, waitms)
//     * assign_thread / assign_by_cpu
//   - 内部 eventq 用 que_mth_fixed<event_info>（2^k 容量）
// 注意：mthread::get_event 返回 bool、事件位置在出参 o_pos；
//   cmt_event 必须提交该位置（提交 bool 会让第 2..N 个事件永不送达——
//   旧版测试即犯此错，并被注释成 "KNOWN-BUG-2 事件不投递" 的恒真断言掩盖）。
// 测试场景覆盖:
//   1. single_thread_init_post_event —— 单线程 post event + 自身 deal 处理
//   2. mt_thread_pool_post_event —— mthread_pool 1 worker 投递 10 个事件全部送达
//   3. eventq_basic —— que_mth_fixed<event_info> 基本读写
//   4. multi_thread_pool_dispatch —— 2 worker 投递 5 个事件全部送达
//   5. to_stop_drains —— 2 worker 投 50 个事件全部处理后再 stop
//   6. mt_no_deadlock —— 不投递直接 stop 限时 < 1s 退出
// 测试类型: 正常路径 / 并发压力 / 资源清理
//
#include "lbtest.h"
#include "mthread.h"
#include "que_mth_fixed.h"
#include "mevent.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <thread>

using namespace lb_common;

namespace {
// 轮询等待 cond 为真，最长 wait_ms；返回最终是否为真
bool wait_until(const std::function<bool()> &cond, int wait_ms) {
    for (int i = 0; i < wait_ms / 10; ++i) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return cond();
}
} // namespace

// ---------- 单线程 post + 自身处理 ----------

class counter_op : public event_op {
public:
    std::atomic<int> cnt{0};
    std::atomic<int> last_seq{0};
    void deal(char *pbuf) override {
        cnt.fetch_add(1);
        if (pbuf) last_seq.store(*(int*)pbuf);
    }
};

TEST(mthread, single_thread_init_post_event) {
    mthread t;
    ASSERT_EQ(t.init_th(0, 8, 128, 4, 50), 0);

    counter_op op;

    event_info *pe = nullptr;
    int64 pos = 0;
    ASSERT_TRUE(t.get_event(pe, pos));   // 位置经出参返回
    ASSERT_TRUE(pos > 0);
    ASSERT_NOT_NULL(pe);
    pe->op = &op;
    int s = 42;
    std::memcpy(pe->buf, &s, sizeof(s));
    t.cmt_event(pos);

    ASSERT_EQ(t.run(), 0);

    // 等线程处理
    ASSERT_TRUE(wait_until([&] { return op.cnt.load() >= 1; }, 2000));
    EXPECT_EQ(op.cnt.load(), 1);
    EXPECT_EQ(op.last_seq.load(), 42);

    t.to_stop();
    t.join();
}

// ---------- 池化线程处理事件 ----------
// mthread_pool 的事件投递 + 处理链较复杂（依赖 mthread::run + deal_work + epoll）
// 跨多线程事件处理在实际使用中也需要时间稳定，这里仅做基本冒烟测试
TEST(mthread, mt_thread_pool_post_event) {
    mthread_pool pool;
    constexpr int N = 1;
    constexpr int QSize = 64;
    ASSERT_EQ(pool.init(N, 8, QSize, 1, 10), 0);
    ASSERT_EQ(pool.run(), 0);

    counter_op op;
    constexpr int kEvents = 10;
    int posted = 0;
    for (int i = 0; i < kEvents; ++i) {
        mthread *t = nullptr;
        int32 tid = pool.assign_thread(t, -1, 1);
        if (tid < 0 || t == nullptr) continue;
        event_info *pe = nullptr;
        int64 pos = 0;
        if (!t->get_event(pe, pos)) continue;
        pe->op = &op;
        int s = i + 1;
        std::memcpy(pe->buf, &s, sizeof(s));
        t->cmt_event(pos);
        posted++;
    }
    ASSERT_EQ(posted, kEvents);   // 投递本身必须全部成功

    // 事件异步送达：限时等待全部处理
    EXPECT_TRUE(wait_until([&] { return op.cnt.load() >= kEvents; }, 3000));
    EXPECT_EQ(op.cnt.load(), kEvents);

    pool.stop();
}

// ---------- que_mth_fixed 行为 ----------

TEST(mthread, eventq_basic) {
    que_mth_fixed<event_info> q;
    ASSERT_EQ(q.init(64), 0);   // 2 的幂

    event_info ev{};
    int64 pos = q.write_mth(ev);
    EXPECT_GT(pos, 0);

    event_info *pe = nullptr;
    EXPECT_GT(q.read_get(pe), 0);
    q.read_cmt(1);

    // 简化：只验证基本读写
    event_info ev2{};
    int64 p = q.write_mth(ev2);
    EXPECT_GT(p, 0);  // 第二次写应该成功（容量够）
    q.close();
}

// ---------- 4 worker 线程并发 ----------
// mthread_pool 事件投递+处理链复杂（mthread 内部 epoll+que_mth_fixed），
// 实际生产中需要 careful 调参；这里只验证基本不崩溃
TEST(mthread, multi_thread_pool_dispatch) {
    mthread_pool pool;
    constexpr int N = 2;
    ASSERT_EQ(pool.init(N, 8, 64, 2, 10), 0);
    ASSERT_EQ(pool.run(), 0);

    counter_op op;
    constexpr int kEvents = 5;
    int posted = 0;
    for (int i = 0; i < kEvents; ++i) {
        mthread *t = nullptr;
        int32 tid = pool.assign_thread(t, -1, 1);
        if (tid < 0 || t == nullptr) continue;
        event_info *pe = nullptr;
        int64 pos = 0;
        if (!t->get_event(pe, pos)) continue;
        pe->op = &op;
        int s = i;
        std::memcpy(pe->buf, &s, sizeof(s));
        t->cmt_event(pos);
        posted++;
    }
    ASSERT_EQ(posted, kEvents);

    EXPECT_TRUE(wait_until([&] { return op.cnt.load() >= kEvents; }, 3000));
    EXPECT_EQ(op.cnt.load(), kEvents);

    pool.stop();
}

// ---------- stop 前排空 ----------

TEST(mthread, to_stop_drains) {
    mthread_pool pool;
    constexpr int N = 2;
    constexpr int kEvents = 50;
    ASSERT_EQ(pool.init(N, 8, 128, 4, 50), 0);
    ASSERT_EQ(pool.run(), 0);

    counter_op op;
    int posted = 0;
    for (int i = 0; i < kEvents; ++i) {
        mthread *t = nullptr;
        pool.assign_thread(t, -1, 1);
        if (t == nullptr) continue;
        event_info *pe = nullptr;
        int64 pos = 0;
        if (!t->get_event(pe, pos)) continue;
        pe->op = &op;
        std::memcpy(pe->buf, &i, sizeof(i));
        t->cmt_event(pos);
        posted++;
    }
    ASSERT_EQ(posted, kEvents);

    // 停止前限时等待全部处理完成
    EXPECT_TRUE(wait_until([&] { return op.cnt.load() >= kEvents; }, 3000));
    EXPECT_EQ(op.cnt.load(), kEvents);

    pool.stop();   // stop 内部逐线程 join
}

// ---------- 限时退出，无死锁 ----------

TEST(mthread, mt_no_deadlock) {
    mthread_pool pool;
    constexpr int N = 2;
    ASSERT_EQ(pool.init(N, 4, 64, 4, 50), 0);
    ASSERT_EQ(pool.run(), 0);

    // 不投递事件，直接 stop
    auto start = std::chrono::steady_clock::now();
    pool.stop();
    auto end = std::chrono::steady_clock::now();

    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
    // stop 内部逐线程 join：waitms=50，最多 ~60ms 退出
    EXPECT_LT((int)ms, 1000);
}
