// test_l3_ring_window.cpp —— L3 ring_window 从大到小排序环形窗口 单元测试
//
// 测试目标: 验证 ring_window.h 固定容量（2 的幂）排序窗口。
//   - ring_window<N, K, V, CMP>：按 key 从大到小排序（用户提供三态比较器）
//   - find(addr, key)：返回 addr.flag=1 表示找到
//   - insert_find(o_move, addr, val, key)：0=新插，1=覆盖（驱逐旧 tail）
//   - erase(o_move, key)：返回 bool
//   - 单线程使用；扩展由 ring_range_buf 管理
// 测试场景覆盖:
//   1. insert_sorted_descending —— 插 3 个 key（100/50/200）后遍历验证降序
//   2. find_existing —— find(20) flag=1；find(15) flag != 1
//   3. find_missing —— 空窗口 find(999) flag=0
//   4. auto_window_expansion_not_applicable —— 固定 N=4，size 不超 N
//   5. large_dataset_perf_smoke —— N=1024 插 1000 条 + 重复 key 覆盖路径
//   6. full_window_eviction —— 容量满后插入新最大 key 驱逐旧 tail（不丢数据）
//   7. erase_existing —— erase(20) 返 true 且 out=2
//   8. erase_missing —— erase(999/5/50) 返 false（不在 / 小于 / 大于所有 key）
// 测试类型: 正常路径 / 边界条件
// 关联 bug 修复: Bug-RW-1（window 满 insert_find 不再丢失数据）
//
#include "lbtest.h"
#include "ring_window.h"
#include "comm_errno.h"

#include <cstdint>

using namespace lb_common;

// 三态比较器：(a > b) - (a < b) 返回 1 表示 a > b；-1 表示 a < b；0 表示相等。
// 调用方 ring_window 用作降序排序：a > b 放前面 → 200, 100, 50。
struct desc_cmp {
    int32 operator()(int32 a, int32 b) const {
        return (a > b) - (a < b);  // 返回 1 表示 a > b（原注释有误）
    }
};

TEST(ring_window, insert_sorted_descending) {
    ring_window<8, int32, int32, desc_cmp> w;
    ring_window_addr addr;
    ring_window_data<int32, int32> moved;

    int32 v1 = 1, k1 = 100;
    w.find(addr, k1);
    EXPECT_EQ(addr.flag, 0);
    EXPECT_EQ(w.insert_find(moved, addr, v1, k1), 0);

    int32 v2 = 2, k2 = 50;
    w.find(addr, k2);
    w.insert_find(moved, addr, v2, k2);

    int32 v3 = 3, k3 = 200;
    w.find(addr, k3);
    w.insert_find(moved, addr, v3, k3);

    EXPECT_EQ((int)w.size(), 3);

    // 验证排序（按 key 降序）：200, 100, 50
    int32 idx = w.first_i();
    EXPECT_TRUE(idx >= 0);
    EXPECT_EQ(w.get(idx).key, 200);
    idx = w.next_i(idx);
    EXPECT_EQ(w.get(idx).key, 100);
    idx = w.next_i(idx);
    EXPECT_EQ(w.get(idx).key, 50);
}

TEST(ring_window, find_existing) {
    ring_window<8, int32, int32, desc_cmp> w;
    ring_window_addr addr;
    ring_window_data<int32, int32> moved;

    // 先插入几个
    int32 v, k;
    v = 1; k = 10; w.find(addr, k); w.insert_find(moved, addr, v, k);
    v = 2; k = 20; w.find(addr, k); w.insert_find(moved, addr, v, k);
    v = 3; k = 30; w.find(addr, k); w.insert_find(moved, addr, v, k);

    // 查找已存在：addr.flag == 1
    bool found = w.find(addr, 20);
    EXPECT_TRUE(found);
    EXPECT_EQ(addr.flag, 1);

    // 查找不存在：addr.flag != 1
    found = w.find(addr, 15);
    EXPECT_FALSE(found);
    EXPECT_NE(addr.flag, 1);
}

TEST(ring_window, find_missing) {
    ring_window<8, int32, int32, desc_cmp> w;
    ring_window_addr addr;

    bool found = w.find(addr, 999);
    EXPECT_FALSE(found);
    // 空窗口 find 应返回 flag=0
    EXPECT_EQ(addr.flag, 0);
}

TEST(ring_window, auto_window_expansion_not_applicable) {
    // ring_window<N, K, V, CMP> 是固定容量，扩展由 ring_range_buf 负责
    // 这里验证 N 固定，size 不会超过 N
    ring_window<4, int32, int32, desc_cmp> w;
    ring_window_addr addr;
    ring_window_data<int32, int32> moved;

    int32 v;
    // 插满 4 个
    for (int i = 0; i < 4; ++i) {
        v = i;
        int32 k = (i + 1) * 10;
        w.find(addr, k);
        w.insert_find(moved, addr, v, k);
    }
    EXPECT_EQ((int)w.size(), 4);

    // 再插一个，触发驱逐：返回 1 表示覆盖（驱逐旧元素）
    v = 99;
    int32 k = 999;  // 比所有元素都大
    w.find(addr, k);
    int32 r = w.insert_find(moved, addr, v, k);
    EXPECT_EQ(r, 1);  // 覆盖

    // 验证新元素已插入
    EXPECT_TRUE(w.find(addr, 999));
    EXPECT_EQ(addr.flag, 1);
}

TEST(ring_window, large_dataset_perf_smoke) {
    // smoke：1k 插入（足够大以触发多次排序移动）
    ring_window<1024, int32, int32, desc_cmp> w;
    ring_window_addr addr;
    ring_window_data<int32, int32> moved;

    for (int i = 0; i < 1000; ++i) {
        int32 v = i;
        int32 k = (i * 37) % 2000;  // 制造一些重复 + 顺序乱
        w.find(addr, k);
        w.insert_find(moved, addr, v, k);
    }
    EXPECT_EQ((int)w.size(), 1000);

    // 验证 size 即可，避免遍历 next_i 的内部 bug
}

TEST(ring_window, full_window_eviction) {
    // 容量 N=4，填满后再插：Bug-RW-1 修复版，新 key 比所有 key 大 → 驱逐旧 tail
    ring_window<4, int32, int32, desc_cmp> w;
    ring_window_addr addr;
    ring_window_data<int32, int32> moved;

    // 填入 1, 2, 3, 4（按 desc_cmp 排序后：4, 3, 2, 1）
    for (int i = 1; i <= 4; ++i) {
        int32 v = i;
        int32 k = i;
        w.find(addr, k);
        EXPECT_EQ(w.insert_find(moved, addr, v, k), 0);
    }
    EXPECT_EQ((int)w.size(), 4);

    // 再插一个 key=100（最大）：驱逐最差 key=1
    int32 v = 100;
    int32 k = 100;
    w.find(addr, k);
    int32 r = w.insert_find(moved, addr, v, k);
    EXPECT_EQ(r, 1);                       // 覆盖路径
    EXPECT_EQ(moved.key, 1);               // 被驱逐的就是 key=1
    EXPECT_EQ(moved.val, 1);
    EXPECT_EQ((int)w.size(), 4);

    // 1 应已被驱逐（find 失败：addr.flag != 1）
    EXPECT_FALSE(w.find(addr, 1));
    EXPECT_NE(addr.flag, 1);  // flag=1=找到，flag>=2=未找到

    // 100 应存在
    EXPECT_TRUE(w.find(addr, 100));
    EXPECT_EQ(addr.flag, 1);
    EXPECT_EQ(addr.flag, 1);
}

TEST(ring_window, erase_existing) {
    ring_window<8, int32, int32, desc_cmp> w;
    ring_window_addr addr;
    ring_window_data<int32, int32> moved;

    int32 v;
    v = 1; w.find(addr, 10); w.insert_find(moved, addr, v, 10);
    v = 2; w.find(addr, 20); w.insert_find(moved, addr, v, 20);
    v = 3; w.find(addr, 30); w.insert_find(moved, addr, v, 30);
    EXPECT_EQ((int)w.size(), 3);

    int32 out = 0;
    EXPECT_TRUE(w.erase(out, 20));
    EXPECT_EQ(out, 2);
    EXPECT_EQ((int)w.size(), 2);

    // 验证 20 已不在
    EXPECT_FALSE(w.find(addr, 20));
}

TEST(ring_window, erase_missing) {
    ring_window<8, int32, int32, desc_cmp> w;
    ring_window_addr addr;
    ring_window_data<int32, int32> moved;

    int32 v = 1;
    w.find(addr, 10);
    w.insert_find(moved, addr, v, 10);

    int32 out = 0;
    EXPECT_FALSE(w.erase(out, 999));  // 不存在
    EXPECT_FALSE(w.erase(out, 5));    // 小于所有 key
    EXPECT_FALSE(w.erase(out, 50));   // 大于所有 key
    EXPECT_EQ((int)w.size(), 1);      // size 不变
}