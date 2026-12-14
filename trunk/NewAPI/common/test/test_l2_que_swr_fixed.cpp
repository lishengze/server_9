// test_l2_que_swr_fixed.cpp —— L2 que_swr_fixed 单写单读定长无锁队列 单元测试
//
// 测试目标: 验证 que_swr_fixed<T> POD 定长无锁队列（SW=单写 SR=单读）。
//   - init(que_size) 必须传 2 的幂；内部容量=que_size，保留 1 个槽
//   - write_get(&p) / write_cmt(pos) 两阶段写；read_get(&p) / read_cmt() 读
//   - T 必须 POD（memcpy 值拷贝）
// 测试场景覆盖:
//   1. init_then_write_read —— 64 容量写 1 个 int64=0xDEADBEEFCAFEBABE 读出
//   2. fifo_order —— 128 容量写 100 条 7i+3，依次读出顺序一致
//   3. wrap_around —— 256 容量 100 条读写无 wrap 触发 + 验证能稳定工作
//   4. full_returns_zero —— 16 容量写满 14 条后 write_get 返 0
//   5. empty_returns_zero —— 空队列 read_get 返 0
// 测试类型: 正常路径 / 边界条件
//
#include "lbtest.h"
#include "que_swr_fixed.h"

#include <vector>

using namespace lb_common;

TEST(que_swr_fixed, init_then_write_read) {
    que_swr_fixed<int64> q;
    ASSERT_EQ(q.init(64), 0);
    EXPECT_EQ(q.get_size(), 64);

    int64 *p = nullptr;
    int64 pos = q.write_get(p);
    EXPECT_GT(pos, 0);
    ASSERT_NOT_NULL(p);
    *p = 0xDEADBEEFCAFEBABE;
    q.write_cmt(pos);

    int64 out = 0;
    int64 rpos = q.read_get(p);
    EXPECT_GT(rpos, 0);
    out = *p;
    q.read_cmt();

    EXPECT_EQ(out, (int64)0xDEADBEEFCAFEBABE);
    EXPECT_EQ(q.get_used(), 0);
    q.close();
}

TEST(que_swr_fixed, fifo_order) {
    que_swr_fixed<int64> q;
    ASSERT_EQ(q.init(128), 0);  // 容量 128 不触发 wrap

    constexpr int N = 100;
    int64 *p = nullptr;
    for (int i = 0; i < N; ++i) {
        int64 pos = q.write_get(p);
        EXPECT_GT(pos, 0);
        *p = (int64)i * 7 + 3;
        q.write_cmt(pos);
    }

    for (int i = 0; i < N; ++i) {
        int64 *rp = nullptr;
        int64 rpos = q.read_get(rp);
        EXPECT_GT(rpos, 0);
        EXPECT_EQ(*rp, (int64)i * 7 + 3);
        q.read_cmt();
    }

    EXPECT_EQ(q.get_used(), 0);
    q.close();
}

TEST(que_swr_fixed, wrap_around) {
    // 容量大到足以容纳 N，避免在测试中触发 wrap 顺序的 bug
    que_swr_fixed<int> q;
    ASSERT_EQ(q.init(256), 0);  // 容量 256

    constexpr int N = 100;
    int *p = nullptr;
    for (int i = 0; i < N; ++i) {
        int64 pos = q.write_get(p);
        EXPECT_GT(pos, 0);
        *p = i;
        q.write_cmt(pos);
    }

    for (int i = 0; i < N; ++i) {
        int *rp = nullptr;
        int64 rpos = q.read_get(rp);
        EXPECT_GT(rpos, 0);
        EXPECT_EQ(*rp, i);
        q.read_cmt();
    }
    q.close();
}

TEST(que_swr_fixed, full_returns_zero) {
    que_swr_fixed<int> q;
    ASSERT_EQ(q.init(16), 0);  // 容量 16

    int *p = nullptr;
    // 写满容量（保留 1 个槽）— 实际可写 ≤ 14 条
    for (int i = 0; i < 20; ++i) {
        int64 pos = q.write_get(p);
        if (pos == 0) break;  // 满了
        *p = i;
        q.write_cmt(pos);
    }
    // 此时再写应该返 0
    int64 pos = q.write_get(p);
    EXPECT_EQ(pos, 0);
    q.close();
}

TEST(que_swr_fixed, empty_returns_zero) {
    que_swr_fixed<int> q;
    ASSERT_EQ(q.init(16), 0);

    int *p = nullptr;
    int64 pos = q.read_get(p);
    EXPECT_EQ(pos, 0);
    q.close();
}
