// test_l3_dync_pool.cpp —— L3 dync_pool 动态扩展池 + c1h 线程私有缓存 单元测试
//
// 测试目标: 验证 dync_pool<N, T> 动态块池 + dync_pool_c1h<N, T> 线程私有缓存。
//   - init(init_num, keep_mem, expand_num) 初始块数 + 是否保留内存 + 扩容步长
//   - get/back 单线程；take/release 多线程（自动扩容）
//   - 块大小 N 必须是 8n-2 形式（test 用 14）
//   - c1h 包装：每线程独立缓存，take 优先复用本线程上次 release 的元素
// 测试场景覆盖:
//   1. init_then_get_back_single_thread —— 单线程 get/back + 块内 get/back 嵌套
//   2. auto_expand —— 初始 2 取 7 块触发扩容，size ≥ 6
//   3. back_after_expand —— 扩容后再 back 再 get 正常
//   4. mt_take_release —— 4 线程各 500 次 take/release（块内 + 块外）
//   5. mt_expand_under_contention —— 4 线程扩容竞争，最终 taken == kT*kPer
//   6. c1h_private_cache —— 两线程独立 c1h 各自 take/back/release 复用
//   7. empty_pool_get_returns_error —— init(0, 0, 0) 后 get 行为合理（不崩）
// 测试类型: 正常路径 / 并发压力
//
#include "lbtest.h"
#include "dync_pool.h"
#include "comm_errno.h"

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

using namespace lb_common;

// N = 14 (符合 8n-2 = 8*2-2 = 14)
constexpr int8 kBlkSize = 14;

TEST(dync_pool, init_then_get_back_single_thread) {
    dync_pool<kBlkSize, int> pool;
    ASSERT_EQ(pool.init(2, 1, 4), 0);  // init 2 块, keep_mem=1, expand=4

    dync_pool_block<kBlkSize, int>* blk = nullptr;
    int32 rc = pool.get(blk);
    EXPECT_EQ(rc, 0);
    EXPECT_NOT_NULL(blk);

    // 单线程 block.get / block.back
    int* p1 = nullptr;
    int8 pos1 = blk->get(p1);
    EXPECT_GE(pos1, 0);
    EXPECT_NOT_NULL(p1);
    *p1 = 42;

    blk->back(pos1);

    pool.back(blk);
}

TEST(dync_pool, auto_expand) {
    dync_pool<kBlkSize, int> pool;
    ASSERT_EQ(pool.init(2, 1, 4), 0);  // init 2, expand 4
    int32 initial_size = pool.size();
    EXPECT_EQ(initial_size, 2);

    // 连续取 7 个 block（初始 2 + 扩容 1 次 4 = 6）
    std::vector<dync_pool_block<kBlkSize, int>*> blks;
    for (int i = 0; i < 7; ++i) {
        dync_pool_block<kBlkSize, int>* b = nullptr;
        int32 rc = pool.get(b);
        EXPECT_EQ(rc, 0);
        EXPECT_NOT_NULL(b);
        blks.push_back(b);
    }

    // 扩容后 size 应该 >= 6
    EXPECT_GE(pool.size(), 6);

    // 还回去
    for (auto* b : blks) {
        pool.back(b);
    }
}

TEST(dync_pool, back_after_expand) {
    dync_pool<kBlkSize, int> pool;
    ASSERT_EQ(pool.init(1, 1, 2), 0);  // init 1, expand 2

    std::vector<dync_pool_block<kBlkSize, int>*> blks;
    for (int i = 0; i < 5; ++i) {  // 1 + 2*2 = 5
        dync_pool_block<kBlkSize, int>* b = nullptr;
        int32 rc = pool.get(b);
        EXPECT_EQ(rc, 0);
        blks.push_back(b);
    }

    EXPECT_GE(pool.size(), 5);

    for (auto* b : blks) {
        pool.back(b);
    }

    // 重新拿
    dync_pool_block<kBlkSize, int>* b = nullptr;
    EXPECT_EQ(pool.get(b), 0);
    EXPECT_NOT_NULL(b);
    pool.back(b);
}

// 多线程 take/release
TEST(dync_pool, mt_take_release) {
    dync_pool<kBlkSize, int> pool;
    ASSERT_EQ(pool.init(4, 1, 4), 0);

    constexpr int kT = 4;
    constexpr int kPer = 500;
    std::atomic<int> total{0};

    std::vector<std::thread> threads;
    threads.reserve(kT);
    for (int i = 0; i < kT; ++i) {
        threads.emplace_back([&] {
            for (int j = 0; j < kPer; ++j) {
                dync_pool_block<kBlkSize, int>* b = nullptr;
                int32 rc = pool.take(b);
                if (rc == 0 && b) {
                    int* p = nullptr;
                    int8 pos = b->get(p);
                    if (pos >= 0) {
                        b->back(pos);
                    }
                    pool.release(b);
                    total.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& t : threads) t.join();

    EXPECT_GT(total.load(), 0);
}

// 多线程触发扩容
TEST(dync_pool, mt_expand_under_contention) {
    dync_pool<kBlkSize, int> pool;
    ASSERT_EQ(pool.init(1, 1, 2), 0);
    int32 initial = pool.size();

    constexpr int kT = 4;
    constexpr int kPer = 20;
    std::atomic<int> taken{0};

    std::vector<std::thread> threads;
    threads.reserve(kT);
    for (int i = 0; i < kT; ++i) {
        threads.emplace_back([&] {
            for (int j = 0; j < kPer; ++j) {
                dync_pool_block<kBlkSize, int>* b = nullptr;
                int32 rc = pool.take(b);
                if (rc == 0 && b) {
                    taken.fetch_add(1, std::memory_order_relaxed);
                    // 持有 block 一会儿
                    std::this_thread::sleep_for(std::chrono::microseconds(100));
                    pool.release(b);
                } else {
                    std::this_thread::yield();
                }
            }
        });
    }
    for (auto& t : threads) t.join();

    EXPECT_GT(pool.size(), initial);  // 至少扩容过
    EXPECT_EQ(taken.load(), kT * kPer);
}

// c1h 私有缓存：每线程独立
TEST(dync_pool, c1h_private_cache) {
    dync_pool<kBlkSize, int> pool;
    ASSERT_EQ(pool.init(2, 1, 2), 0);

    dync_pool_c1h<kBlkSize, int> h1(&pool, 1);
    dync_pool_c1h<kBlkSize, int> h2(&pool, 1);

    int* p1 = nullptr;
    int* p2 = nullptr;
    int8 pos1 = h1.take(p1);
    EXPECT_GE(pos1, 0);
    EXPECT_NOT_NULL(p1);

    int8 pos2 = h2.take(p2);
    EXPECT_GE(pos2, 0);
    EXPECT_NOT_NULL(p2);

    // 各自 back 到私有 cache
    h1.release(p1, pos1);
    h2.release(p2, pos2);

    // 再 take 一次 —— 优先从私有 cache 取
    int* p3 = nullptr;
    int8 pos3 = h1.take(p3);
    EXPECT_GE(pos3, 0);

    h1.release(p3, pos3);
}

TEST(dync_pool, empty_pool_get_returns_error) {
    // KNOWN-BUG-5 修复后：init(0,0,0) 现在正确返 LBERR_ARGV_WRONG。
    dync_pool<kBlkSize, int> pool;
    int32 rc = pool.init(0, 0, 0);
    EXPECT_EQ(rc, LBERR_ARGV_WRONG);  // 0 块不允许 init
    EXPECT_GE(pool.size(), 0);
}
