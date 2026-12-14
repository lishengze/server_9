// test_l3_hash_vec.cpp —— L3 hash_vec_pos + vec_fix_mem 单元测试
//
// 测试目标: 验证 hash_vec.h 提供的两个固定大小数据结构。
//   - hash_vec_pos<K, V, HASH>：固定大小哈希映射，size 不可变，只添加不删除
//     * init(shm_name=NULL, it_num, is_create=1) 用进程内存；可挂 shm 跨进程
//     * insert(val, key) 单线程；insert_mth 多线程（自动去重返原 pos）
//     * find(key) / find(V*&, key) / get(pos) / pos2val(pos) / size()
//     * basket_size() 篮子数（≥ it_num * 2）
//   - vec_fix_mem<T>：固定内存数组
//     * init(NULL, it_num, is_create=1, mem_size=0) 固定大小模式（每项 sizeof(T)）
//     * mem_size > 0 → 变长模式（变长数据 + 偏移表）
//     * set 单线程；take 多线程；get 越界返 LBERR_OBJ_IS_EMPTY
// 测试场景覆盖:
//   1. hash_vec_pos_insert_find —— insert/find/find(pd, k)/pos2val/get/size
//   2. hash_vec_pos_insert_no_delete_duplicate —— insert_mth 重 key 返原 pos
//   3. hash_vec_pos_get_oob_returns_null —— get(0/-1/99999) 返 NULL
//   4. vec_fix_mem_set_get —— set/take/get 读回；越界 get 返 LBERR_OBJ_IS_EMPTY
//   5. vec_fix_mem_get_oob —— pos=0/-1/9/100 都返 LBERR_OBJ_IS_EMPTY
//   6. mt_hash_vec_pos_concurrent_insert —— 4 线程各 200 不重叠 key 无丢无重
//   7. hash_vec_pos_with_shm —— shm_name + init 跨进程持久化路径
// 测试类型: 正常路径 / 边界条件 / 并发压力 / 跨进程
//
#include "lbtest.h"
#include "barrier.h"
#include "hash_vec.h"
#include "comm_errno.h"
#include "shm_helper.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

using namespace lb_common;

struct k_hash {
    size_t operator()(uint64 k) const noexcept {
        return std::hash<uint64>{}(k);
    }
};

struct kv_t {
    uint64 k;
    uint64 v;
};

// ---------- hash_vec_pos ----------

TEST(hash_vec, hash_vec_pos_insert_find) {
    hash_vec_pos<uint64, kv_t, k_hash> m;
    ASSERT_EQ(m.init(NULL, 64, 1), 0);

    kv_t v1{10, 100};
    kv_t v2{20, 200};
    int32 p1 = m.insert(v1, v1.k);
    int32 p2 = m.insert(v2, v2.k);
    EXPECT_GT(p1, 0);
    EXPECT_GT(p2, 0);

    // find(pos)
    EXPECT_EQ(m.find(10), p1);
    EXPECT_EQ(m.find(20), p2);

    // find(data ptr)
    kv_t *pd = nullptr;
    EXPECT_EQ(m.find(pd, 10), p1);
    EXPECT_NOT_NULL(pd);
    EXPECT_EQ(pd->v, (uint64)100);

    // pos2val / get
    kv_t *pd2 = m.pos2val(p1);
    EXPECT_NOT_NULL(pd2);
    EXPECT_EQ(pd2->k, (uint64)10);

    EXPECT_EQ((int)m.size(), 2);
    EXPECT_GT((int)m.basket_size(), 64);

    m.close(1);
}

TEST(hash_vec, hash_vec_pos_insert_no_delete_duplicate) {
    // insert_mth 重复 key 返回原 pos
    hash_vec_pos<uint64, kv_t, k_hash> m;
    ASSERT_EQ(m.init(NULL, 32, 1), 0);

    kv_t v1{1, 100};
    int32 p1 = m.insert_mth(v1, 1);
    EXPECT_GT(p1, 0);

    kv_t v_dup{1, 999};
    int32 p_dup = m.insert_mth(v_dup, 1);
    EXPECT_EQ(p_dup, p1);   // 已存在，返回原 pos

    EXPECT_EQ((int)m.size(), 1);

    // 原值仍是 v1
    kv_t *pd = m.pos2val(p1);
    EXPECT_EQ(pd->v, (uint64)100);

    m.close(1);
}

TEST(hash_vec, hash_vec_pos_get_oob_returns_null) {
    hash_vec_pos<uint64, kv_t, k_hash> m;
    ASSERT_EQ(m.init(NULL, 32, 1), 0);

    kv_t v{1, 100};
    int32 p = m.insert(v, 1);
    EXPECT_GT(p, 0);

    // pos >= 1 合法
    EXPECT_NOT_NULL(m.get(p));
    // pos = 0 / 负数 / 越界 都返回 NULL
    EXPECT_NULL(m.get(0));
    EXPECT_NULL(m.get(-1));
    EXPECT_NULL(m.get(99999));

    m.close(1);
}

// ---------- vec_fix_mem ----------

TEST(hash_vec, vec_fix_mem_set_get) {
    vec_fix_mem<kv_t> v;
    ASSERT_EQ(v.init(NULL, 16, 1, 0), 0);  // 固定大小模式

    kv_t *p1 = nullptr;
    EXPECT_EQ(v.set(p1, 1), 0);
    EXPECT_NOT_NULL(p1);
    p1->k = 10; p1->v = 100;

    kv_t *p2 = nullptr;
    EXPECT_EQ(v.take(p2, 2), 0);   // 多线程 take 也能用
    EXPECT_NOT_NULL(p2);
    p2->k = 20; p2->v = 200;

    // get 读回
    kv_t *pd = nullptr;
    EXPECT_EQ(v.get(pd, 1), 0);
    EXPECT_NOT_NULL(pd);
    EXPECT_EQ(pd->k, (uint64)10);
    EXPECT_EQ(pd->v, (uint64)100);

    EXPECT_EQ(v.get(pd, 2), 0);
    EXPECT_EQ(pd->v, (uint64)200);

    // pos=0 / 越界
    EXPECT_EQ(v.get(pd, 0), (int)LBERR_OBJ_IS_EMPTY);
    EXPECT_EQ(v.get(pd, 99), (int)LBERR_OBJ_IS_EMPTY);

    EXPECT_EQ((int)v.size(), 2);
    EXPECT_EQ((int)v.total_num(), 16);

    v.close(1);
}

TEST(hash_vec, vec_fix_mem_get_oob) {
    vec_fix_mem<kv_t> v;
    ASSERT_EQ(v.init(NULL, 8, 1, 0), 0);

    kv_t *pd = nullptr;
    // pos < 1 或 > i_num 都返回 LBERR_OBJ_IS_EMPTY
    EXPECT_EQ(v.get(pd, 0),  (int)LBERR_OBJ_IS_EMPTY);
    EXPECT_EQ(v.get(pd, -1), (int)LBERR_OBJ_IS_EMPTY);
    EXPECT_EQ(v.get(pd, 9),  (int)LBERR_OBJ_IS_EMPTY);
    EXPECT_EQ(v.get(pd, 100),(int)LBERR_OBJ_IS_EMPTY);

    v.close(1);
}

TEST(hash_vec, mt_hash_vec_pos_concurrent_insert) {
    // 4 线程并发 insert_mth 不重叠 key，无重无丢
    constexpr int kThreads = 4;
    constexpr int kPerThread = 200;
    constexpr int kTotal = kThreads * kPerThread;

    hash_vec_pos<uint64, kv_t, k_hash> m;
    ASSERT_EQ(m.init(NULL, kTotal + 16, 1), 0);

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
                kv_t v{k, k * 3};
                int32 p = m.insert_mth(v, k);
                if (p <= 0) insert_fail.fetch_add(1);
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(insert_fail.load(), 0);

    EXPECT_EQ((int)m.size(), kTotal);
    // 全部可查到
    for (uint64 k = 1; k <= (uint64)kTotal; ++k) {
        kv_t *pd = nullptr;
        int32 rc = m.find(pd, k);
        EXPECT_GT(rc, 0);  // find 返回 kv_pos > 0 表示成功
        EXPECT_NOT_NULL(pd);
        EXPECT_EQ(pd->v, k * 3);
    }

    m.close(1);
}

TEST(hash_vec, hash_vec_pos_with_shm) {
    // 用共享内存初始化 hash_vec_pos
    shm_name n("/lbtest_hvp_");
    int32 total = 64;

    {
        hash_vec_pos<uint64, kv_t, k_hash> w;
        ASSERT_EQ(w.init(n.c_str(), total, 1), 0);
        kv_t v{42, 420};
        int32 p = w.insert(v, 42);
        EXPECT_GT(p, 0);
        kv_t *pd = nullptr;
        EXPECT_EQ(w.find(pd, 42), p);
        EXPECT_EQ(pd->v, (uint64)420);
        w.close(1);
    }
    // 段由 hash_vec_pos::init 内部 shm_open 创建，库不负责 unlink；
    // adopt() 让 RAII 析构时删除（此前 /dev/shm 残留 lbtest_hvp_* 段）
    n.adopt();
}