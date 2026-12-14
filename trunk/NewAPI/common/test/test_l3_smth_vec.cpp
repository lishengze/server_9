// test_l3_smth_vec.cpp —— L3 smth_vec 平滑扩展数组（读写锁 + SIMD 扩容）单元测试
//
// 测试目标: 验证 smth_vec.h 多线程可扩展数组。
//   - T 必须 POD 并提供 save_no(int32) 方法（write 时把分配到的 idx 写入 val）
//   - init(max_size, init_num, pre_no) 初始容量 + 前缀偏移
//   - write(val) → 返回 idx = pre_no + 内部 pos；满时 2 倍扩展
//   - read(o_val, idx) → 越界返 LBERR_OBJ_NOT_HAVE
//   - recover_reserve(tno, val) → 不调 save_no（用于 SHM 崩溃恢复路径）
// 测试场景覆盖:
//   1. init_then_save_get —— write 5 个 + read 回，save_no 写入 idx 字段
//   2. auto_expand_2x —— 初始 4 容量写 20 个触发 2 倍多次扩展
//   3. mt_concurrent_read —— 1 写预填 500 个，4 读并发读全一致
//   4. mt_concurrent_write —— 4 写各 200 个，总 size==800；返回 idx 在范围内
//   5. mt_mixed_rw —— 2 写 + 2 读混合不崩
//   6. recover_reserve_does_not_call_save_no —— recover_reserve 不调 save_no，
//      val.no 保持调用方原值
// 测试类型: 正常路径 / 边界条件 / 并发压力
//
#include "lbtest.h"
#include <atomic>
#include "smth_vec.h"
#include "comm_errno.h"
#include "barrier.h"

#include <cstdint>
#include <thread>
#include <vector>

using namespace lb_common;

struct item_t {
    int32 no;       // save_no 写入
    int32 payload;
    void save_no(int32 tno) { no = tno; }
};

TEST(smth_vec, init_then_save_get) {
    smth_vec<item_t> v;
    ASSERT_EQ(v.init(0, 16, 0), 0);

    for (int i = 0; i < 5; ++i) {
        item_t x; x.payload = (i + 1) * 10;
        int32 idx = v.write(x);
        EXPECT_EQ(idx, i);          // 0-based
    }

    // read 回
    for (int i = 0; i < 5; ++i) {
        item_t out;
        EXPECT_EQ(v.read(out, i), 0);
        EXPECT_EQ(out.no, i);
        EXPECT_EQ(out.payload, (i + 1) * 10);
    }

    // 越界读
    item_t out;
    EXPECT_EQ(v.read(out, 99), (int)LBERR_OBJ_NOT_HAVE);
    EXPECT_EQ(v.read(out, -1), (int)LBERR_OBJ_NOT_HAVE);

    EXPECT_EQ((int)v.size(), 5);
}

TEST(smth_vec, auto_expand_2x) {
    // 初始容量 4，插入 > 4 个触发 2 倍扩展
    smth_vec<item_t> v;
    ASSERT_EQ(v.init(0, 4, 0), 0);

    for (int i = 0; i < 20; ++i) {
        item_t x; x.payload = i;
        int32 idx = v.write(x);
        EXPECT_EQ(idx, i);
    }

    // 全部能读回
    for (int i = 0; i < 20; ++i) {
        item_t out;
        EXPECT_EQ(v.read(out, i), 0);
        EXPECT_EQ(out.payload, i);
    }
    EXPECT_EQ((int)v.size(), 20);
}

TEST(smth_vec, mt_concurrent_read) {
    // 1 写线程预填，4 读线程并发读
    constexpr int kItems = 500;
    smth_vec<item_t> v;
    ASSERT_EQ(v.init(0, kItems, 0), 0);

    for (int i = 0; i < kItems; ++i) {
        item_t x; x.payload = i;
        v.write(x);
    }

    std::atomic<int> bad{0};
    std::vector<std::thread> threads;
    threads.reserve(4);
    thread_barrier bar(4);
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            bar.wait();
            for (int i = 0; i < kItems; ++i) {
                item_t out;
                if (v.read(out, i) != 0 || out.payload != i) {
                    bad.fetch_add(1);
                }
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(bad.load(), 0);
}

TEST(smth_vec, mt_concurrent_write) {
    // 4 线程并发 write，验证内部锁不冲突；返回的 idx 范围 [0, total)
    constexpr int kThreads = 4;
    constexpr int kPerThread = 200;

    smth_vec<item_t> v;
    ASSERT_EQ(v.init(0, 0, 0), 0);  // 初始 0，强制从最小 8 起步并多次扩展

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    thread_barrier bar(kThreads);
    std::atomic<int> bad_idx{0};   // lbtest 记录器非线程安全，线程内只聚合、join 后断言
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            bar.wait();
            for (int i = 0; i < kPerThread; ++i) {
                item_t x; x.payload = (t * kPerThread) + i;
                int32 idx = v.write(x);
                if (idx < 0 || idx >= kThreads * kPerThread) bad_idx.fetch_add(1);
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(bad_idx.load(), 0);
    EXPECT_EQ((int)v.size(), kThreads * kPerThread);
}

TEST(smth_vec, mt_mixed_rw) {
    // 2 写 + 2 读混合
    constexpr int kWriters = 2;
    constexpr int kReaders = 2;
    constexpr int kPerWriter = 200;

    smth_vec<item_t> v;
    ASSERT_EQ(v.init(0, 0, 0), 0);

    std::vector<std::thread> threads;
    threads.reserve(kWriters + kReaders);
    thread_barrier bar(kWriters + kReaders);

    for (int t = 0; t < kWriters; ++t) {
        threads.emplace_back([&, t] {
            bar.wait();
            for (int i = 0; i < kPerWriter; ++i) {
                item_t x; x.payload = (t * kPerWriter) + i;
                v.write(x);
            }
        });
    }
    for (int t = 0; t < kReaders; ++t) {
        threads.emplace_back([&] {
            bar.wait();
            // 读线程读已存在的下标；不存在的会得到 NOT_HAVE（不视为错误）
            for (int i = 0; i < kWriters * kPerWriter; ++i) {
                item_t out;
                v.read(out, i);  // 忽略返回值，仅验证不崩
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ((int)v.size(), kWriters * kPerWriter);
}

TEST(smth_vec, recover_reserve_does_not_call_save_no) {
    // recover_reserve 用于 SHM 崩溃恢复：不调 save_no
    // 验证：先 write 几个，再 recover_reserve 写入中间位置，no 字段是 val 中已存在的值
    smth_vec<item_t> v;
    ASSERT_EQ(v.init(0, 16, 0), 0);

    item_t a; a.payload = 100; a.no = -1;     // 故意让 no == -1
    v.write(a);
    EXPECT_EQ(a.no, 0);   // write 调 save_no，把 no 改成 0

    // recover_reserve：写入 idx=2 的位置，不调 save_no
    item_t r; r.payload = 999; r.no = -1;
    int32 rc = v.recover_reserve(2, r);
    EXPECT_EQ(rc, 2);

    // r.no 应仍是 -1（没被改）
    EXPECT_EQ(r.no, -1);

    // 读取 idx=2：写入的是 r
    item_t out;
    EXPECT_EQ(v.read(out, 2), 0);
    EXPECT_EQ(out.payload, 999);
    EXPECT_EQ(out.no, -1);   // 不被 save_no 覆盖
}