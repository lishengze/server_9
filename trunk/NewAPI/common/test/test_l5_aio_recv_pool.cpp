// test_l5_aio_recv_pool.cpp —— L5 aio_recv_pool 共享 fix_pool 接收缓存 单元测试
//
// KB-4 诊断模式：重新启用 build_buf tests，配合 fix_pool::take 内的 fprintf 诊断输出。
// hang 时检查 stderr 输出的 [take#N] 行，找 mlock/pmem/free_first 的真实状态。
//
#include "lbtest.h"
#include "aio_recv_pool.h"

#include <cstdio>

using namespace lb_common;

constexpr int N = AIO_RECV_POOL_DEFAULT_LEN;
using apool = aio_recv_pool<N>;

TEST(aio_recv_pool, default_uninitialized) {
    apool p;
    EXPECT_FALSE(p.is_init());
}

TEST(aio_recv_pool, build_buf_creates_pool) {
    apool p;
    aio_attr attr;
    attr.maxmsglen = 256;
    attr.oncerecvlen = 128;
    attr.buf_size = 64;
    int32 r = p.build_buf(attr);
    EXPECT_EQ(r, 0);
    EXPECT_TRUE(p.is_init());
    EXPECT_GE(attr.buf_size, 128);
    p.close_buf();
    EXPECT_FALSE(p.is_init());
}

TEST(aio_recv_pool, build_buf_clamps_oncerecvlen) {
    apool p;
    aio_attr attr;
    attr.maxmsglen = 1024;
    attr.oncerecvlen = 999999;
    attr.buf_size = 512;
    ASSERT_EQ(p.build_buf(attr), 0);
    EXPECT_LE((int)attr.oncerecvlen, (int)AIO_RECV_ONCE_MAX_LEN);
    EXPECT_GE((int)attr.oncerecvlen, (int)AIO_RECV_ONCE_MIN_LEN);
    p.close_buf();
}

TEST(aio_recv_pool, close_buf_then_rebuild) {
    apool p;
    aio_attr attr;
    attr.maxmsglen = 256;
    attr.oncerecvlen = 128;
    attr.buf_size = 256;
    ASSERT_EQ(p.build_buf(attr), 0);
    p.close_buf();
    ASSERT_EQ(p.build_buf(attr), 0);
    p.close_buf();
}

TEST(aio_recv_pool, two_instances_independent) {
    apool p1, p2;
    aio_attr attr;
    attr.maxmsglen = 256;
    attr.oncerecvlen = 128;
    attr.buf_size = 256;
    ASSERT_EQ(p1.build_buf(attr), 0);
    ASSERT_EQ(p2.build_buf(attr), 0);
    p1.close_buf();
    p2.close_buf();
}

TEST(aio_recv_pool, is_complete_always_true) {
    apool p;
    EXPECT_TRUE(p.is_complete());
    aio_attr attr;
    attr.maxmsglen = 256;
    attr.oncerecvlen = 128;
    attr.buf_size = 256;
    ASSERT_EQ(p.build_buf(attr), 0);
    EXPECT_TRUE(p.is_complete());
    p.close_buf();
}
