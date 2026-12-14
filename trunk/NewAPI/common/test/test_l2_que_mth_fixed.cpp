// test_l2_que_mth_fixed.cpp —— L2 que_mth_fixed 多线程定长无锁队列 单元测试
//
// 测试目标: 验证 que_mth_fixed<T> 多生产者多消费者定长无锁队列。
//   - 内部 mask/cur/wrpos/rdpos 全是 atomic，靠 4 字节对齐头 + cpu_pause 忙等
//   - 普通接口（write_get/read_get）只适用于单写单读；多线程必须用 _mth 接口
//   - write_mth(val) / pop_mth(&out) 单值版本省掉 memcpy
// 测试场景覆盖:
//   1. single_thread_basic —— 单线程下写读一致（普通接口）
//   2. single_thread_mth_api —— 单线程下 _mth 接口可工作
//   3. mt_multi_producer_consumer —— 4P+4C 各 10k 条不丢不重，sum_in==sum_out
//   4. mt_mth_api_under_contention —— 4P+4C 各 5k 条 _mth 接口压力
//   5. mt_no_deadlock —— 限时 500ms 退出，验证不死锁 + 消费数==生产数
//   6. stress_long_run —— 1P+1C 跑 100k 条数据校验 (n(n+1)/2)
// 测试类型: 正常路径 / 并发压力
//
#include "lbtest.h"
#include "que_mth_fixed.h"

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

using namespace lb_common;

TEST(que_mth_fixed, single_thread_basic) {
    que_mth_fixed<int64> q;
    ASSERT_EQ(q.init(64), 0);

    int64 *p = nullptr;
    int64 pos = q.write_get(p);
    EXPECT_GT(pos, 0);
    *p = 12345;
    q.write_cmt(pos);

    int64 *rp = nullptr;
    int64 rpos = q.read_get(rp);
    EXPECT_GT(rpos, 0);
    EXPECT_EQ(*rp, 12345);
    q.read_cmt();
    q.close();
}

TEST(que_mth_fixed, single_thread_mth_api) {
    que_mth_fixed<int> q;
    ASSERT_EQ(q.init(32), 0);

    int64 pos = q.write_mth(99);
    EXPECT_GT(pos, 0);

    int out = 0;
    int64 r2 = q.pop_mth(&out);
    EXPECT_GT(r2, 0);
    EXPECT_EQ(out, 99);
    q.close();
}

// 4 生产者 + 4 消费者各 10k 条不丢
TEST(que_mth_fixed, mt_multi_producer_consumer) {
    que_mth_fixed<int> q;
    ASSERT_EQ(q.init(1024), 0);

    constexpr int kP = 4;
    constexpr int kC = 4;
    constexpr int kPer = 10000;

    std::atomic<int> sum_in{0};
    std::atomic<int> sum_out{0};
    std::atomic<int> produced{0};
    std::atomic<int> consumed{0};

    std::vector<std::thread> producers;
    std::vector<std::thread> consumers;
    producers.reserve(kP);
    consumers.reserve(kC);

    for (int i = 0; i < kP; ++i) {
        producers.emplace_back([&, i] {
            for (int j = 0; j < kPer; ++j) {
                int v = i * kPer + j + 1;
                int *p = nullptr;
                int64 pos = 0;
                while ((pos = q.write_get_mth(p)) == 0) {
                    std::this_thread::yield();
                }
                ASSERT_NOT_NULL(p);
                *p = v;
                q.write_cmt_mth(pos);
                sum_in.fetch_add(v, std::memory_order_relaxed);
                produced.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    for (int i = 0; i < kC; ++i) {
        consumers.emplace_back([&] {
            int cnt = 0;
            while (consumed.load(std::memory_order_relaxed) < kP * kPer) {
                int out = 0;
                int64 pos = q.pop_mth(&out);
                if (pos > 0) {
                    sum_out.fetch_add(out, std::memory_order_relaxed);
                    consumed.fetch_add(1, std::memory_order_relaxed);
                    cnt++;
                } else {
                    std::this_thread::yield();
                }
            }
        });
    }

    for (auto& t : producers) t.join();
    for (auto& t : consumers) t.join();

    EXPECT_EQ(produced.load(), kP * kPer);
    EXPECT_EQ(consumed.load(), kP * kPer);
    EXPECT_EQ(sum_in.load(), sum_out.load());
    q.close();
}

// mth 接口在多线程下读写一致性
TEST(que_mth_fixed, mt_mth_api_under_contention) {
    que_mth_fixed<int64> q;
    ASSERT_EQ(q.init(512), 0);

    constexpr int kP = 4;
    constexpr int kC = 4;
    constexpr int kPer = 5000;

    std::atomic<long long> sin{0};
    std::atomic<long long> sout{0};
    std::atomic<int> consumed{0};

    std::vector<std::thread> producers;
    std::vector<std::thread> consumers;
    producers.reserve(kP);
    consumers.reserve(kC);

    for (int i = 0; i < kP; ++i) {
        producers.emplace_back([&, i] {
            for (int j = 0; j < kPer; ++j) {
                int64 v = (int64)(i * kPer + j + 1);
                int64 *p = nullptr;
                int64 pos = 0;
                while ((pos = q.write_get_mth(p)) == 0) std::this_thread::yield();
                *p = v;
                q.write_cmt_mth(pos);
                sin.fetch_add(v, std::memory_order_relaxed);
            }
        });
    }

    for (int i = 0; i < kC; ++i) {
        consumers.emplace_back([&] {
            while (consumed.load(std::memory_order_relaxed) < (long long)kP * kPer) {
                int64 out = 0;
                int64 pos = q.pop_mth(&out);
                if (pos > 0) {
                    sout.fetch_add(out, std::memory_order_relaxed);
                    consumed.fetch_add(1, std::memory_order_relaxed);
                } else {
                    std::this_thread::yield();
                }
            }
        });
    }

    for (auto& t : producers) t.join();
    for (auto& t : consumers) t.join();

    EXPECT_EQ(sin.load(), sout.load());
    EXPECT_EQ(consumed.load(), kP * kPer);
    q.close();
}

// 限时退出：避免死锁挂死测试
TEST(que_mth_fixed, mt_no_deadlock) {
    que_mth_fixed<int> q;
    ASSERT_EQ(q.init(64), 0);

    std::atomic<bool> stop{false};
    std::atomic<int> produced{0};
    std::atomic<int> consumed{0};

    std::thread p([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            int *p = nullptr;
            int64 pos = q.write_get_mth(p);
            if (pos > 0) {
                *p = 1;
                q.write_cmt_mth(pos);
                produced.fetch_add(1, std::memory_order_relaxed);
            } else {
                std::this_thread::yield();
            }
        }
    });

    // 退出条件竞态（曾致偶发假失败）：write_cmt_mth 与 produced.fetch_add 之间存在
    // 窗口——消费者看到 produced==consumed 且 stop=true 即退出，恰好漏掉已提交
    // 但计数未加的最后一条。改为"生产者 join 后主线程排空"：队列空(read 返回 0)
    // 才是可靠的完成信号。
    std::thread c([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            int out = 0;
            int64 pos = q.pop_mth(&out);
            if (pos > 0) {
                consumed.fetch_add(1, std::memory_order_relaxed);
            } else {
                std::this_thread::yield();
            }
        }
    });

    // 限时 500ms
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    stop.store(true, std::memory_order_relaxed);

    p.join();
    c.join();

    // 生产者停止后队列中可能还有残留：排空（容量 64，上限明确）
    while (true) {
        int out = 0;
        int64 pos = q.pop_mth(&out);
        if (pos <= 0) break;
        consumed.fetch_add(1, std::memory_order_relaxed);
    }

    // 消费数与生产数相等
    EXPECT_EQ(produced.load(), consumed.load());
    q.close();
}

// 1P + 1C 跑 100k 条 stress 测试
TEST(que_mth_fixed, stress_long_run) {
    que_mth_fixed<int> q;
    ASSERT_EQ(q.init(256), 0);

    constexpr int kPer = 100000;
    std::atomic<long long> sin{0};
    std::atomic<long long> sout{0};

    std::thread p([&] {
        for (int i = 0; i < kPer; ++i) {
            int *pp = nullptr;
            int64 pos = 0;
            while ((pos = q.write_get_mth(pp)) == 0) std::this_thread::yield();
            *pp = i + 1;
            q.write_cmt_mth(pos);
            sin.fetch_add(i + 1, std::memory_order_relaxed);
        }
    });

    std::thread c([&] {
        int cnt = 0;
        while (cnt < kPer) {
            int out = 0;
            int64 pos = q.pop_mth(&out);
            if (pos > 0) {
                sout.fetch_add(out, std::memory_order_relaxed);
                cnt++;
            } else {
                std::this_thread::yield();
            }
        }
    });

    p.join();
    c.join();

    EXPECT_EQ(sin.load(), sout.load());
    EXPECT_EQ(sin.load(), (long long)kPer * (kPer + 1) / 2);
    q.close();
}
