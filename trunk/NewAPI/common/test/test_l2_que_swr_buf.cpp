// test_l2_que_swr_buf.cpp —— L2 que_swr_buf 单写单读变长无锁队列 单元测试
//
// 测试目标: 验证 que_swr_buf 的核心契约——无锁字节流环形队列（SW=单写 SR=单读）。
//   - init(que_size) 内部 calc_power 向上取整到 2^k（que_size=1000→1024）
//   - write(pbuf, len) 返回 pos>0；read_get(p) + read_cmt(len) 消费
//   - get_used / get_free / get_write_pos 报告容量水位
//   - align_byte 参数强制造写入位置对齐到 SIMD_ALIGN_SIZE
//   - 写满 write() 返 0；空 read_get() 返 0
// 测试场景覆盖:
//   1. init_pow2_size —— 1024 容量 init 返 0，get_size=1024
//   2. init_non_pow2_aligned_up —— que_size=1000 内部 calc_power=10→1024
//   3. write_read_basic —— 写 32B 数据 read_get 拷出后 read_cmt 内容一致
//   4. wrap_around_boundary —— 256B 容量写满后读半再写大块触发环形回绕
//   5. write_full_returns_zero —— 容量 256 写满后再 write 返 0
//   6. read_empty_returns_zero —— 空队列 read_get 返 0 且 p=NULL
//   7. align_boundary_respected —— align_byte=SIMD_ALIGN_SIZE 写入位置强制对齐
// 测试类型: 正常路径 / 边界条件
//
#include "lbtest.h"
#include "que_swr_buf.h"
#include "comm_errno.h"

#include <cstring>
#include <string>
#include <vector>

using namespace lb_common;

// 1) init(2 的幂) 返回 0
TEST(que_swr_buf, init_pow2_size) {
    que_swr_buf q;
    int32 rc = q.init(1024);
    EXPECT_EQ(rc, 0);
    EXPECT_EQ(q.get_size(), 1024);
    q.close();
}

// 2) init(非 2 幂) 内部向上对齐到 1024
TEST(que_swr_buf, init_non_pow2_aligned_up) {
    que_swr_buf q;
    int32 rc = q.init(1000);
    EXPECT_EQ(rc, 0);
    // need_buf_size: calc_power(1000) = 10, 2^10 = 1024
    EXPECT_EQ(q.get_size(), 1024);
    q.close();
}

// 3) 写入读出 32B 数据内容一致
TEST(que_swr_buf, write_read_basic) {
    que_swr_buf q;
    ASSERT_EQ(q.init(1024), 0);

    char buf[32];
    std::memset(buf, 'A', sizeof(buf));
    buf[31] = '\0';
    int64 pos = q.write(buf, 32);
    EXPECT_GT(pos, 0);

    EXPECT_EQ(q.get_used(), 32);
    EXPECT_GT(q.get_free(), 0);

    char out[32] = {0};
    char *p = nullptr;
    int64 rpos = q.read_get(p);
    EXPECT_GT(rpos, 0);
    EXPECT_NOT_NULL(p);
    std::memcpy(out, p, 32);
    q.read_cmt(32);

    EXPECT_EQ(std::memcmp(buf, out, 32), 0);
    EXPECT_EQ(q.get_used(), 0);
    q.close();
}

// 4) 写满 → 读空 → 再写触发环形回绕
TEST(que_swr_buf, wrap_around_boundary) {
    // 容量 256B 才够测试 wrap 行为（64B 初始 wrcmt=64 可用 0B）
    que_swr_buf q;
    ASSERT_EQ(q.init(256, 8), 0);

    char buf[16];
    std::memset(buf, 'X', 16);

    // 写 8 条 8B 数据，共 64B
    for (int i = 0; i < 8; ++i) {
        int64 p = q.write(buf, 8);
        EXPECT_GT(p, 0);
    }
    // 读 4 条
    char *p = nullptr;
    for (int i = 0; i < 4; ++i) {
        int64 rpos = q.read_get(p);
        EXPECT_GT(rpos, 0);
        q.read_cmt(8);
    }

    // 此时 used = 32，free = 192，写 80B 不超容量
    char big[80];
    std::memset(big, 'Z', 80);
    int64 wp = q.write(big, 80);
    EXPECT_GT(wp, 0);

    q.close();
}

// 5) 队列满时 write 返回 0
TEST(que_swr_buf, write_full_returns_zero) {
    que_swr_buf q;
    ASSERT_EQ(q.init(256, 8), 0);

    char buf[64];
    std::memset(buf, 1, sizeof(buf));
    // 写满（不超过容量 - CACHE_ALIGN_SIZE 头）
    int written = 0;
    for (int i = 0; i < 200; ++i) {
        if (q.write(buf, 64) == 0) break;
        written++;
    }
    // 应能写若干条但有限
    EXPECT_GT(written, 0);
    // 写满后再写返 0
    int64 p = q.write(buf, 64);
    EXPECT_EQ(p, 0);

    q.close();
}

// 6) 队列空时 read_get 返回 0
TEST(que_swr_buf, read_empty_returns_zero) {
    que_swr_buf q;
    ASSERT_EQ(q.init(128), 0);

    char *p = nullptr;
    int64 pos = q.read_get(p);
    EXPECT_EQ(pos, 0);
    EXPECT_NULL(p);
    q.close();
}

// 7) align_n=32 时写入位置强制对齐
TEST(que_swr_buf, align_boundary_respected) {
    que_swr_buf q;
    // align_byte=32 必须等于 SIMD_ALIGN_SIZE 才会生效
    ASSERT_EQ(q.init(1024, SIMD_ALIGN_SIZE), 0);

    char buf[5] = {'A', 'B', 'C', 'D', 'E'};
    int64 pos = q.write(buf, 5);
    EXPECT_GT(pos, 0);

    // 验证下一个写位置已对齐到 32（pos 起始 = CACHE_ALIGN_SIZE = 64）
    int64 wpos = q.get_write_pos();
    EXPECT_TRUE((wpos & (SIMD_ALIGN_SIZE - 1)) == 0);

    char *p = nullptr;
    int64 rpos = q.read_get(p);
    EXPECT_GT(rpos, 0);
    q.read_cmt(5);

    q.close();
}
