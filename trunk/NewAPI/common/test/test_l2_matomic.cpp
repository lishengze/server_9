// test_l2_matomic.cpp —— L2 matomic 原子操作与内存屏障 单元测试
//
// 测试目标: 验证 matomic.h 提供的 __atomic_* GCC 内置函数包装层的正确性。
//   - atomic_load32/64、atomic_cas32/64、atomic_cas64_weak（弱 CAS 必须包 do-while）
//   - atomic_fetch_add32（read-modify-write）
//   - atomic_write_fence / atomic_read_fence（acquire/release 语义）
// 测试场景覆盖:
//   1. load_store_32 —— atomic_store32 + load32 读写一致
//   2. load_store_64 —— 64 位原子读写 0x1234567890ABCDEF
//   3. cas32_success_path —— CAS 成功 io_expect 不变，v 被更新为目标值
//   4. cas32_failure_path —— CAS 失败 io_expect 被更新为当前 v
//   5. cas64_weak_loop —— 弱 CAS 配 do-while 循环能快速成功（spins<1000）
//   6. multi_thread_accumulate —— 4 线程各累加 100k 次 alignas(64) counter
//      验最终值 == 400k（多线程原子性 + 伪共享防护）
//   7. acquire_release_fence_pair —— 经典 publish/subscribe：write_fence + flag=1 →
//      读侧 read_fence + flag==1 后必能看到 data=12345
// 测试类型: 正常路径 / 并发压力
//
#include "lbtest.h"
#include "matomic.h"

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#include "barrier.h"

using namespace lb_common;

TEST(matomic, load_store_32) {
    int32 v = 0;
    atomic_store32(&v, 42);
    int32 got = atomic_load32(&v);
    EXPECT_EQ(got, 42);
    atomic_store32(&v, -1);
    EXPECT_EQ(atomic_load32(&v), -1);
}

TEST(matomic, load_store_64) {
    int64 v = 0;
    atomic_store64(&v, 0x1234567890ABCDEFLL);
    EXPECT_EQ(atomic_load64(&v), 0x1234567890ABCDEFLL);
}

TEST(matomic, cas32_success_path) {
    int32 v = 0;
    int32 expected = 0;
    bool ok = atomic_cas32(&v, &expected, 1);
    EXPECT_TRUE(ok);
    EXPECT_EQ(expected, 0);  // 成功路径：io_expect 不变（仍为匹配值）
    EXPECT_EQ(v, 1);
}

TEST(matomic, cas32_failure_path) {
    int32 v = 5;
    int32 expected = 0;  // 当前 v=5，期望0不匹配
    bool ok = atomic_cas32(&v, &expected, 1);
    EXPECT_FALSE(ok);
    // 失败路径：io_expect 被更新为当前实际值
    EXPECT_EQ(expected, 5);
    EXPECT_EQ(v, 5);
}

TEST(matomic, cas64_weak_loop) {
    // 弱 CAS 必须在 do-while 循环中使用，模拟生产者/消费者场景
    int64 v = 0;
    int64 expected = 0;
    int spins = 0;
    do {
        expected = 0;
        spins++;
        if (atomic_cas64_weak(&v, &expected, 1)) break;
    } while (spins < 1000);
    EXPECT_EQ(v, 1);
    EXPECT_TRUE(spins >= 1);
    EXPECT_TRUE(spins < 1000);  // 应能快速成功
}

TEST(matomic, multi_thread_accumulate) {
    // 4 线程各累加 100k 次，期望最终 = 400k
    alignas(64) int32 counter = 0;
    constexpr int kThreads = 4;
    constexpr int kPerThread = 100000;
    thread_barrier b(kThreads);
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&] {
            b.wait();
            for (int j = 0; j < kPerThread; ++j) atomic_fetch_add32(&counter, 1);
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(counter, kThreads * kPerThread);
}

TEST(matomic, acquire_release_fence_pair) {
    // 经典 publish/subscribe 模式：
    // 线程 A: 写 data，再 release fence 后写 flag
    // 线程 B: acquire 读到 flag==1 后，必能看到 data
    alignas(64) int32 data = 0;
    alignas(64) int32 flag = 0;
    thread_barrier b(2);
    join_thread writer([&] {
        data = 12345;
        b.wait();        // 同步起点，确保 B 不会提前读到 flag
        atomic_write_fence();
        atomic_store32(&flag, 1);
    });
    b.wait();
    int32 seen_flag = 0;
    while (atomic_load32(&flag) == 0) {
        // 等待 A 发布；此处可用 spin
    }
    atomic_read_fence();
    seen_flag = atomic_load32(&flag);
    int32 seen_data = data;
    EXPECT_EQ(seen_flag, 1);
    EXPECT_EQ(seen_data, 12345);
}
