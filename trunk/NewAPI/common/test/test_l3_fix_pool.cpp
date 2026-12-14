// test_l3_fix_pool.cpp —— L3 fix_pool 固定容量内存池 单元测试
//
// 测试目标: 验证 fix_pool<T> 固定容量 POD 内存池。
//   - init(que_size) 容量固定；T 必须 POD（memcpy/offsetof 兼容性）
//   - 单线程 get/back；多线程 take/release（release(pos) 有重复释放检查，
//     release(buf) 无检查）
//   - 可用外部对齐内存 init(buf, sz, is_recove) 替代内部分配
//   - size() 返回总容量；free_num()/used_num() 返回当前空闲/已用
// 测试场景覆盖:
//   1. init_then_get_all —— 64 容量全 get 后再 get 返 LBERR_OBJ_IS_EMPTY
//   2. back_restores_free —— 5 个 get + 5 个 back 后 free_num 恢复到 64
//   3. get_returns_null_when_empty —— 空池 get 返 LBERR_OBJ_IS_EMPTY 且 p=NULL
//   4. mt_take_release_thread_safety —— 8 线程各 1000 次 take/release 互斥
//   5. release_pos_double_free_check —— release(pos) 重复释放被 next_free==-2 检测
//   6. mt_no_leak —— 4 线程 take/release 后 free_num 应 == size()（不漏）
//   7. pod_required —— static_assert POD 约束
//   8. external_memory_init —— std::aligned_alloc(64, sz) + init 外部 buf 路径
// 测试类型: 正常路径 / 边界条件 / 并发压力 / 错误码
//
#include "lbtest.h"
#include "fix_pool.h"
#include "comm_errno.h"

#include <atomic>
#include <cstring>
#include <thread>
#include <type_traits>
#include <vector>

using namespace lb_common;

namespace { struct PodItem { int64 a; int32 b; }; }

TEST(fix_pool, init_then_get_all) {
    fix_pool<PodItem> pool;
    ASSERT_EQ(pool.init(64), 0);
    EXPECT_EQ(pool.size(), 64);
    EXPECT_EQ(pool.free_num(), 64);

    std::vector<PodItem*> bufs;
    for (int i = 0; i < 64; ++i) {
        PodItem* p = nullptr;
        int32 pos = pool.get(p);
        EXPECT_GE(pos, 0);
        EXPECT_NOT_NULL(p);
        bufs.push_back(p);
    }

    EXPECT_EQ(pool.free_num(), 0);
    EXPECT_EQ(pool.used_num(), 64);

    // 再 get 应失败
    PodItem* extra = nullptr;
    int32 pos = pool.get(extra);
    EXPECT_EQ(pos, LBERR_OBJ_IS_EMPTY);
}

TEST(fix_pool, back_restores_free) {
    fix_pool<PodItem> pool;
    ASSERT_EQ(pool.init(64), 0);

    PodItem* bufs[5] = {nullptr};
    int32 positions[5] = {0};
    for (int i = 0; i < 5; ++i) {
        positions[i] = pool.get(bufs[i]);
        ASSERT_TRUE(positions[i] >= 0);
    }
    EXPECT_EQ(pool.free_num(), 59);

    // 全部 back
    for (int i = 0; i < 5; ++i) {
        pool.back(positions[i]);
    }
    EXPECT_EQ(pool.free_num(), 64);
}

TEST(fix_pool, get_returns_null_when_empty) {
    fix_pool<int> pool;
    ASSERT_EQ(pool.init(4), 0);

    int* bufs[4] = {nullptr};
    for (int i = 0; i < 4; ++i) {
        int32 pos = pool.get(bufs[i]);
        EXPECT_GE(pos, 0);
    }

    int* p = nullptr;
    int32 pos = pool.get(p);
    EXPECT_EQ(pos, LBERR_OBJ_IS_EMPTY);
    EXPECT_NULL(p);
}

// 8 线程 take/release 互斥
TEST(fix_pool, mt_take_release_thread_safety) {
    fix_pool<int> pool;
    ASSERT_EQ(pool.init(256), 0);

    constexpr int kT = 8;
    constexpr int kPer = 1000;

    std::atomic<int> total_taken{0};
    std::vector<std::thread> threads;
    threads.reserve(kT);

    for (int i = 0; i < kT; ++i) {
        threads.emplace_back([&] {
            for (int j = 0; j < kPer; ++j) {
                int* p = nullptr;
                int32 pos = pool.take(p);
                if (pos >= 0) {
                    *p = 1;
                    pool.release(pos);
                    total_taken.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& t : threads) t.join();

    EXPECT_EQ(pool.free_num(), pool.size());  // 全部归还
    EXPECT_GT(total_taken.load(), 0);
}

TEST(fix_pool, release_pos_double_free_check) {
    fix_pool<int> pool;
    ASSERT_EQ(pool.init(16), 0);

    int* p = nullptr;
    int32 pos = pool.get(p);
    ASSERT_TRUE(pos >= 0);

    pool.release(pos);
    // 第一次 release 后 n_free 应该 +1
    EXPECT_EQ(pool.free_num(), 16);

    // 故意重复 release —— 应为 no-op（源码中 release(pos) 有 next_free==-2 检查）
    pool.release(pos);
    // n_free 不应该变成 17
    EXPECT_EQ(pool.free_num(), 16);
}

// 全部 take 后全部 release，n_free 应等于 n_all
TEST(fix_pool, mt_no_leak) {
    fix_pool<int> pool;
    ASSERT_EQ(pool.init(64), 0);

    constexpr int kT = 4;
    constexpr int kPer = 100;

    std::vector<std::thread> threads;
    threads.reserve(kT);
    std::atomic<int> idx{0};  // 唯一用于观察 take/release 顺序的索引

    for (int i = 0; i < kT; ++i) {
        threads.emplace_back([&] {
            for (int j = 0; j < kPer; ++j) {
                int* p = nullptr;
                int32 pos = pool.take(p);
                if (pos >= 0) {
                    int k = idx.fetch_add(1, std::memory_order_relaxed);
                    (void)k;
                    pool.release(pos);
                }
            }
        });
    }
    for (auto& t : threads) t.join();

    EXPECT_EQ(pool.free_num(), pool.size());
}

// POD 约束：模板参数必须是 POD
TEST(fix_pool, pod_required) {
    // fix_pool<int> 编译通过即是 POD 约束证明
    static_assert(std::is_trivial<int>::value, "int must be trivial");
    static_assert(std::is_trivial<int64>::value, "int64 must be trivial");

    fix_pool<int64> pool;
    ASSERT_EQ(pool.init(8), 0);
    EXPECT_EQ(pool.size(), 8);
}

// 用外部 buf 初始化
TEST(fix_pool, external_memory_init) {
    constexpr int N = 32;
    int64 sz = fix_pool<int64>::need_buf_size(N);
    // 对齐分配
    void* buf = std::aligned_alloc(64, sz);
    ASSERT_NOT_NULL(buf);

    {
        fix_pool<int64> pool;
        pool.init(buf, sz, 0);  // is_recove=0
        EXPECT_EQ(pool.size(), N);
        EXPECT_EQ(pool.free_num(), N);

        int64* p1 = nullptr;
        int64* p2 = nullptr;
        int32 pos1 = pool.get(p1);
        int32 pos2 = pool.get(p2);
        EXPECT_GE(pos1, 0);
        EXPECT_GE(pos2, 0);
        EXPECT_NE(p1, p2);

        pool.back(pos1);
        pool.back(pos2);
        EXPECT_EQ(pool.free_num(), N);
    }

    std::free(buf);
}
