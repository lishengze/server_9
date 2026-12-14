// test_l3_hash_map_mth.cpp —— L3 hash_map_mth 多线程哈希表 单元测试
//
// 测试目标: 验证 hash_map_mth<N, K, V, HASH> 可动态扩展 + 多线程安全的哈希表。
//   - insert(v, k) / find(v_out, k) / erase(k) / size() / basket_size()
//   - 模板参数：N=块大小（4 字节整数索引），K/V=POD，HASH 默认 std::hash<K>
//   - 扩展条件：(num << 1) >= tcur_size（负载 ≥ 50% 时 rehash）
//   - insert 已存在返 LBERR_OBJ_HAVE_EXIST（不更新值）；find 缺 key 返 LBERR_OBJ_NOT_HAVE
// 测试场景覆盖:
//   1. init_then_insert_find —— 64 桶插入 1 个 key 并 find 出
//   2. insert_duplicate_returns_existing_pos —— 重插同 key 返 LBERR_OBJ_HAVE_EXIST
//   3. find_missing_returns_error —— 不存在 key 返 LBERR_OBJ_NOT_HAVE
//   4. delete_existing_returns_zero —— erase 后 size 减 1、find 返 NOT_HAVE
//   5. auto_expand_under_load —— 初始 32 桶插 16 个 key 触发至少 1 次 rehash
//   6. mt_concurrent_insert —— 4 线程各 1000 不重叠 key 并发插入无丢
//   7. mt_concurrent_find —— 预填 4*1000 个 key，4 线程并发读全命中
//   8. mt_mixed_insert_find —— 2 写 + 2 读混合无不一致（bad_reads == 0）
//   9. mt_unlocked_find_during_insert —— 单写者插入 + 4 读者 need_lock=0 无锁读：
//      水位内已发布 key 必命中且值正确（发布配对契约），终态全命中，不触发扩容
// 测试类型: 正常路径 / 并发压力 / 错误码
//
#include "lbtest.h"
#include "barrier.h"
#include "hash_map_mth.h"

#include <atomic>
#include <cstdint>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

using namespace lb_common;

// 默认哈希函数：把 std::hash<uint64> 适配为可调用对象
struct uint64_hash {
    size_t operator()(uint64 k) const noexcept {
        return std::hash<uint64>{}(k);
    }
};

TEST(hash_map_mth, init_then_insert_find) {
    hash_map_mth<64, uint64, uint64, uint64_hash> m;
    ASSERT_EQ(m.init(64), 0);

    uint64 k = 100, v = 200, got = 0;
    EXPECT_EQ(m.insert(v, k), 0);
    EXPECT_EQ(m.find(got, k), 0);
    EXPECT_EQ(got, v);

    EXPECT_EQ((int)m.size(), 1);
    m.clear();
}

TEST(hash_map_mth, insert_duplicate_returns_existing_pos) {
    hash_map_mth<64, uint64, uint64, uint64_hash> m;
    ASSERT_EQ(m.init(64), 0);

    uint64 k = 1, v1 = 100, v2 = 200, got = 0;
    EXPECT_EQ(m.insert(v1, k), 0);
    // insert 检测到存在，返回 LBERR_OBJ_HAVE_EXIST，原值不更新
    EXPECT_EQ(m.insert(v2, k), (int)LBERR_OBJ_HAVE_EXIST);
    EXPECT_EQ(m.find(got, k), 0);
    EXPECT_EQ(got, v1);   // 仍是 v1

    EXPECT_EQ((int)m.size(), 1);
    m.clear();
}

TEST(hash_map_mth, find_missing_returns_error) {
    hash_map_mth<64, uint64, uint64, uint64_hash> m;
    ASSERT_EQ(m.init(64), 0);

    uint64 got = 0;
    EXPECT_EQ(m.find(got, 99999), (int)LBERR_OBJ_NOT_HAVE);

    // 插入一个再查另一个，依然 NOT_HAVE
    uint64 k = 1, v = 100;
    EXPECT_EQ(m.insert(v, k), 0);
    EXPECT_EQ(m.find(got, 2), (int)LBERR_OBJ_NOT_HAVE);

    EXPECT_EQ((int)m.size(), 1);
    m.clear();
}

TEST(hash_map_mth, delete_existing_returns_zero) {
    hash_map_mth<64, uint64, uint64, uint64_hash> m;
    ASSERT_EQ(m.init(64), 0);

    uint64 k = 7, v = 70, got = 0;
    EXPECT_EQ(m.insert(v, k), 0);
    EXPECT_EQ((int)m.size(), 1);

    m.erase(k);
    EXPECT_EQ((int)m.size(), 0);
    EXPECT_EQ(m.find(got, k), (int)LBERR_OBJ_NOT_HAVE);
}

TEST(hash_map_mth, auto_expand_under_load) {
    // 扩展阈值：(num << 1) >= 当前篮子数（hash_map_mth.h：num=16、篮子 32 时
    // 32>=32 在插入第 16 个过程中触发）→ 插入 17 个确保至少一次 rehash 完成
    hash_map_mth<32, uint64, uint64, uint64_hash> m;
    // init_num = 32 → calc_power(32) = 5 → ts = 32, mask = 31
    ASSERT_EQ(m.init(32), 0);
    uint64 init_baskets = m.basket_size();
    EXPECT_EQ((int)init_baskets, 32);

    // 插入 17 个不重复 key：第 16/17 次插入时 2*num >= 32 必然触发翻倍
    for (uint64 i = 0; i < 17; ++i) {
        uint64 v = i * 10;
        EXPECT_EQ(m.insert(v, i + 1), 0);
    }
    // 扩展过至少一次：篮子数翻倍到 64
    EXPECT_GE((int)m.basket_size(), 64);
    EXPECT_EQ((int)m.size(), 17);

    // 全部 key 仍能查到（含 rehash 前/后插入的）
    for (uint64 i = 0; i < 17; ++i) {
        uint64 got = 0;
        EXPECT_EQ(m.find(got, i + 1), 0);
        EXPECT_EQ(got, i * 10);
    }

    m.clear();
}

TEST(hash_map_mth, mt_concurrent_insert) {
    // 4 线程各插 1k 不重叠 key，无重无丢
    constexpr int kThreads = 4;
    constexpr int kPerThread = 1000;

    hash_map_mth<64, uint64, uint64, uint64_hash> m;
    ASSERT_EQ(m.init(kThreads * kPerThread), 0);

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    thread_barrier bar(kThreads);
    std::atomic<int> insert_fail{0};   // lbtest 记录器非线程安全，线程内只聚合、join 后断言
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            bar.wait();
            uint64 base = (uint64)t * kPerThread;
            for (int i = 0; i < kPerThread; ++i) {
                uint64 k = base + (uint64)i + 1;
                uint64 v = k * 7;
                int32 r = m.insert(v, k);
                if (r != 0) insert_fail.fetch_add(1);
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(insert_fail.load(), 0);

    EXPECT_EQ((int)m.size(), kThreads * kPerThread);

    // 再串行验证每个 key 都能查到正确值
    for (int t = 0; t < kThreads; ++t) {
        uint64 base = (uint64)t * kPerThread;
        for (int i = 0; i < kPerThread; ++i) {
            uint64 k = base + (uint64)i + 1;
            uint64 got = 0;
            EXPECT_EQ(m.find(got, k), 0);
            EXPECT_EQ(got, k * 7);
        }
    }

    m.clear();
}

TEST(hash_map_mth, mt_concurrent_find) {
    // 先单线程插满，4 线程并发读
    constexpr int kThreads = 4;
    constexpr int kPerThread = 1000;

    hash_map_mth<64, uint64, uint64, uint64_hash> m;
    ASSERT_EQ(m.init(kThreads * kPerThread), 0);
    for (int i = 0; i < kThreads * kPerThread; ++i) {
        uint64 k = (uint64)i + 1;
        uint64 v = k + 1000;
        EXPECT_EQ(m.insert(v, k), 0);
    }

    std::atomic<int> not_found{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    thread_barrier bar(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            bar.wait();
            for (int i = 0; i < kPerThread; ++i) {
                uint64 k = (uint64)t * kPerThread + (uint64)i + 1;
                uint64 got = 0;
                if (m.find(got, k) != 0) {
                    not_found.fetch_add(1);
                } else if (got != k + 1000) {
                    not_found.fetch_add(1);
                }
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(not_found.load(), 0);
    EXPECT_EQ((int)m.size(), kThreads * kPerThread);

    m.clear();
}

TEST(hash_map_mth, mt_mixed_insert_find) {
    // 混合：2 线程写，2 线程读，验证无丢、无不一致
    constexpr int kWriters = 2;
    constexpr int kReaders = 2;
    constexpr int kPerWriter = 500;

    hash_map_mth<64, uint64, uint64, uint64_hash> m;
    ASSERT_EQ(m.init(kWriters * kPerWriter), 0);

    std::atomic<int> bad_reads{0};
    std::vector<std::thread> threads;
    threads.reserve(kWriters + kReaders);
    thread_barrier bar(kWriters + kReaders);

    for (int t = 0; t < kWriters; ++t) {
        threads.emplace_back([&, t] {
            bar.wait();
            uint64 base = (uint64)t * kPerWriter;
            for (int i = 0; i < kPerWriter; ++i) {
                uint64 k = base + (uint64)i + 1;
                uint64 v = k + 5000;
                m.insert(v, k);
            }
        });
    }
    for (int t = 0; t < kReaders; ++t) {
        threads.emplace_back([&, t] {
            bar.wait();
            // 读线程读全量：可能读到不存在或读到的是写入者已完成/未完成的值
            for (int i = 0; i < kWriters * kPerWriter; ++i) {
                uint64 k = (uint64)i + 1;
                uint64 got = 0;
                int32 r = m.find(got, k);
                if (r == 0 && got != k + 5000) {
                    bad_reads.fetch_add(1);
                }
            }
        });
    }
    for (auto& th : threads) th.join();

    EXPECT_EQ(bad_reads.load(), 0);
    EXPECT_EQ((int)m.size(), kWriters * kPerWriter);

    m.clear();
}

TEST(hash_map_mth, mt_unlocked_find_during_insert) {
    // 契约场景（哈希与数据结构.md §4.2 场景2）：单写者插入 + 多读者 need_lock=0 无锁 find。
    // 前提：init 先于线程启动；容量预留使插入总数 < 篮子数/2（扩容永不触发）；只插不删。
    // 断言：
    //   1) 水位 progress（写者 insert 成功后 release 发布）以内的 key
    //      必须无锁命中且值正确 —— 假阴性/撕裂读都会在这里暴露
    //   2) 全部插入完成后无锁读全命中（最终一致）
    //   3) 篮子数不变（契约前提"不扩容"保持）
    constexpr int kReaders = 4;
    constexpr int kKeys = 4000;

    hash_map_mth<64, uint64, uint64, uint64_hash> m;
    // 2.5 倍容量预留：init(10000) → calc_power 上取整 → 16384 篮子，2*4000 < 16384
    ASSERT_EQ(m.init(kKeys * 5 / 2), 0);
    EXPECT_GT((int64)m.basket_size(), (int64)(2 * kKeys));

    std::atomic<int> progress{0};       // 写者水位：已成功发布的 key 数
    std::atomic<int> done{0};
    std::atomic<int> lost_published{0}; // 水位内 key 无锁查不到（假阴性）
    std::atomic<int> bad_reads{0};      // 命中但值错误（撕裂读）

    std::vector<std::thread> threads;
    threads.reserve(kReaders);
    thread_barrier bar(kReaders + 1);
    for (int t = 0; t < kReaders; ++t) {
        threads.emplace_back([&] {
            bar.wait();
            while (done.load(std::memory_order_acquire) == 0) {
                int wm = progress.load(std::memory_order_acquire);
                for (int i = 0; i < wm; ++i) {
                    uint64 k = (uint64)i + 1;
                    uint64 got = 0;
                    int32 r = m.find(got, k, 0);
                    if (r != 0)
                        lost_published.fetch_add(1);
                    else if (got != k * 7)
                        bad_reads.fetch_add(1);
                }
            }
        });
    }

    bar.wait(); // 写者（本线程）与读者同时开跑
    for (int i = 0; i < kKeys; ++i) {
        uint64 k = (uint64)i + 1;
        uint64 v = k * 7;
        if (m.insert(v, k) != 0)
            bad_reads.fetch_add(1);
        progress.store(i + 1, std::memory_order_release);
    }
    done.store(1, std::memory_order_release);
    for (auto& th : threads) th.join();

    EXPECT_EQ(lost_published.load(), 0);
    EXPECT_EQ(bad_reads.load(), 0);

    // 最终一致：全部发布完成后无锁读必须全命中
    for (int i = 0; i < kKeys; ++i) {
        uint64 k = (uint64)i + 1;
        uint64 got = 0;
        EXPECT_EQ(m.find(got, k, 0), 0);
        EXPECT_EQ(got, k * 7);
    }
    EXPECT_EQ((int)m.size(), kKeys);
    EXPECT_GT((int64)m.basket_size(), (int64)(2 * kKeys)); // 未触发扩容

    m.clear();
}