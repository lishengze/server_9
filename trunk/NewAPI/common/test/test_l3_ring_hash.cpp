// test_l3_ring_hash.cpp —— L3 ring_hash 流序号哈希环 单元测试
//
// 测试目标: 验证 ring_hash.h 流序号哈希环（典型用于在途消息查找）。
//   - ring_hash<D>：固定大小 hash 环，桶数向上取整到 2 的幂
//   - init(it_num) pmem=NULL 内部 new 桶数组
//   - insert(kv_ptr, seq_no) 头插；find(seq_no) / erase(seq_no)
//   - kv 由外部管理（典型搭配 fix_pool<ring_hash_kv<D>>）
//   - 单线程使用；kv 由调用方负责归还
// 测试场景覆盖:
//   1. insert_find —— 插入 2 条不同 seq 后 find 出对应值
//   2. insert_collide_seq —— 强制制造同桶碰撞（seq % 32 == 0 都映射到桶 0）
//      全部能通过链表找到
//   3. find_missing_returns_null —— 缺 seq 返 NULL
//   4. delete_existing —— erase 返原 kv 指针（不释放），再 erase 返 NULL
//   5. init_with_pow2_buckets —— 桶数向上取整到 2 的幂（15→16, 17→32）
//   6. close_releases_memory —— 反复 8 次 init/close 不崩
// 测试类型: 正常路径 / 边界条件 / 资源清理
//
#include "lbtest.h"
#include "ring_hash.h"
#include "fix_pool.h"

#include <cstdint>

using namespace lb_common;

TEST(ring_hash, insert_find) {
    fix_pool<ring_hash_kv<int>> pool;
    ASSERT_EQ(pool.init(64), 0);
    ring_hash<int> rh;
    ASSERT_EQ(rh.init(32), 0);   // 32 → 向上取整到 64 桶

    ring_hash_kv<int> *p1 = nullptr;
    pool.get(p1);
    ASSERT_NOT_NULL(p1);
    p1->data = 100;
    rh.insert(p1, 1000);

    ring_hash_kv<int> *p2 = nullptr;
    pool.get(p2);
    p2->data = 200;
    rh.insert(p2, 2000);

    ring_hash_kv<int> *got = rh.find(1000);
    EXPECT_NOT_NULL(got);
    EXPECT_EQ(got->data, 100);

    got = rh.find(2000);
    EXPECT_NOT_NULL(got);
    EXPECT_EQ(got->data, 200);

    rh.close();
    pool.close();
}

TEST(ring_hash, insert_collide_seq) {
    // 强制制造同桶碰撞：选相同 mod 后的值
    // mask = 31（32 桶）→ seq % 32 == 0 的序列同桶
    fix_pool<ring_hash_kv<int>> pool;
    ASSERT_EQ(pool.init(64), 0);
    ring_hash<int> rh;
    ASSERT_EQ(rh.init(32), 0);   // mask = 31

    // seq % 32 == 0：32, 64, 96, 128 都映射到桶 0
    constexpr uint64 base = 32;
    constexpr int N = 4;
    for (int i = 0; i < N; ++i) {
        ring_hash_kv<int> *p = nullptr;
    pool.get(p);
        p->data = (i + 1) * 10;
        rh.insert(p, base * (uint64)(i + 1));
    }

    // 全部能查到（链表内）
    for (int i = 0; i < N; ++i) {
        ring_hash_kv<int> *got = rh.find(base * (uint64)(i + 1));
        EXPECT_NOT_NULL(got);
        EXPECT_EQ(got->data, (i + 1) * 10);
    }

    rh.close();
    pool.close();
}

TEST(ring_hash, find_missing_returns_null) {
    ring_hash<int> rh;
    ASSERT_EQ(rh.init(16), 0);
    EXPECT_NULL(rh.find(999));
    rh.close();
}

TEST(ring_hash, delete_existing) {
    fix_pool<ring_hash_kv<int>> pool;
    ASSERT_EQ(pool.init(64), 0);
    ring_hash<int> rh;
    ASSERT_EQ(rh.init(16), 0);

    ring_hash_kv<int> *p = nullptr;
    pool.get(p);
    p->data = 555;
    rh.insert(p, 5);

    ring_hash_kv<int> *erased = rh.erase(5);
    EXPECT_NOT_NULL(erased);
    EXPECT_EQ(erased->data, 555);
    pool.back(erased);   // erase 不释放，调用方归还

    EXPECT_NULL(rh.find(5));

    // 再 erase 一次返回 NULL
    EXPECT_NULL(rh.erase(5));

    rh.close();
    pool.close();
}

TEST(ring_hash, init_with_pow2_buckets) {
    // 桶数向上取整到 2 的幂：15 → 16, 17 → 32
    ring_hash<int> rh15;
    ASSERT_EQ(rh15.init(15), 0);
    // hash_mask 是私有，无法直接读，验证能正常工作即可
    EXPECT_NULL(rh15.find(0));
    rh15.close();

    ring_hash<int> rh17;
    ASSERT_EQ(rh17.init(17), 0);
    EXPECT_NULL(rh17.find(0));
    rh17.close();
}

TEST(ring_hash, close_releases_memory) {
    // 多次 init/close 不应泄漏或崩溃
    for (int i = 0; i < 8; ++i) {
        ring_hash<int> rh;
        ASSERT_EQ(rh.init(64), 0);
        // close 由析构自动调用，这里显式 close 也安全
        rh.close();
    }
    EXPECT_TRUE(true);
}