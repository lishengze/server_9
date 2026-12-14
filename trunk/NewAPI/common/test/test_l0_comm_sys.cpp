// test_l0_comm_sys.cpp —— L0 基础类型与 CPU 优化宏 单元测试
//
// 测试目标: 验证 comm_sys.h 提供的定宽整型、对齐宏、缓存/CPU 常量在
//   x86_64 平台上严格满足源码契约（int8/16/32/64、alignas、CACHE_ALIGN_SIZE=64、
//   PAGE_SIZE=4096、HUGE_PAGE_SIZE=2MB）。该模块是 lb_common 最底层的零依赖
//   头文件，被热路径结构体大量依赖（伪共享防护、对齐分配等）。
// 测试场景覆盖:
//   1. int_types_size —— sizeof(int8/16/32/64, uint8/16/32/64) 分别等于 1/2/4/8
//   2. bool_true_false —— TRUE/FALSE 宏展开为 C++ 字面量 true/false
//   3. null_is_nullptr —— NULL 宏展开为 (void*)nullptr
//   4. cache_align_size_is_64 —— CACHE_ALIGN_SIZE=64、PAGE_SIZE=4096、HUGE_PAGE_SIZE=2MB
//   5. align_up_basic —— ALIGN_UP(x, 8) 在 0/1/7/8/9/15/16/17 边界向上对齐到 8 倍数
//   6. align_off_basic —— ALIGN_OFF(x, 8) 等价于 x % 8（取模而非向下对齐）
//   7. is_align_basic —— IS_ALIGN(0/8/16/24, 8) 为 true，IS_ALIGN(15, 8) 为 false
// 测试类型: 正常路径 / 边界条件
//
#include "lbtest.h"
#include "comm_sys.h"

using namespace lb_common;

TEST(comm_sys, int_types_size) {
    EXPECT_EQ((int)sizeof(int8), 1);
    EXPECT_EQ((int)sizeof(int16), 2);
    EXPECT_EQ((int)sizeof(int32), 4);
    EXPECT_EQ((int)sizeof(int64), 8);
    EXPECT_EQ((int)sizeof(uint8), 1);
    EXPECT_EQ((int)sizeof(uint16), 2);
    EXPECT_EQ((int)sizeof(uint32), 4);
    EXPECT_EQ((int)sizeof(uint64), 8);
}

TEST(comm_sys, bool_true_false) {
    EXPECT_TRUE(TRUE == true);
    EXPECT_TRUE(FALSE == false);
}

TEST(comm_sys, null_is_nullptr) {
    void* p = NULL;
    EXPECT_EQ(p, (void*)nullptr);
}

TEST(comm_sys, cache_align_size_is_64) {
    EXPECT_EQ((int)CACHE_ALIGN_SIZE, 64);
    EXPECT_EQ((int)PAGE_SIZE, 4096);
    EXPECT_EQ((int)HUGE_PAGE_SIZE, 2097152);
}

TEST(comm_sys, align_up_basic) {
    // ALIGN_UP(x, align) 向上取 align 的倍数（align 必须为 2 的幂）
    // 注：宏不带命名空间解析，using namespace lb_common 后直接调用
    EXPECT_EQ((int)ALIGN_UP(7, 8), 8);
    EXPECT_EQ((int)ALIGN_UP(8, 8), 8);
    EXPECT_EQ((int)ALIGN_UP(9, 8), 16);
    EXPECT_EQ((int)ALIGN_UP(0, 8), 0);
    EXPECT_EQ((int)ALIGN_UP(1, 8), 8);
    EXPECT_EQ((int)ALIGN_UP(15, 8), 16);
    EXPECT_EQ((int)ALIGN_UP(16, 8), 16);
    EXPECT_EQ((int)ALIGN_UP(17, 8), 24);
}

TEST(comm_sys, align_off_basic) {
    // ALIGN_OFF(size, align) = size % align（取余，不是向下对齐）
    EXPECT_EQ((int)ALIGN_OFF(15, 8), 7);
    EXPECT_EQ((int)ALIGN_OFF(16, 8), 0);
    EXPECT_EQ((int)ALIGN_OFF(17, 8), 1);
    EXPECT_EQ((int)ALIGN_OFF(0, 8), 0);
    EXPECT_EQ((int)ALIGN_OFF(63, 64), 63);
    EXPECT_EQ((int)ALIGN_OFF(64, 64), 0);
}

TEST(comm_sys, is_align_basic) {
    bool a1 = IS_ALIGN(16, 8);
    bool a2 = IS_ALIGN(24, 8);
    bool a3 = IS_ALIGN(15, 8);
    bool a4 = IS_ALIGN(0, 8);
    bool a5 = IS_ALIGN(64, 64);
    EXPECT_TRUE(a1);
    EXPECT_TRUE(a2);
    EXPECT_FALSE(a3);
    EXPECT_TRUE(a4);
    EXPECT_TRUE(a5);
}