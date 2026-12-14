// test_l1_mutils.cpp —— L1 comm_utils 通用工具 单元测试
//
// 测试目标: 验证 mutils.h 的通用工具函数集，包括十六进制/十进制转换、
//   安全字符串拷贝/格式化、SIMD 内存搬运/比较、calc_power/is_power_2、
//   aligned_malloc 对齐分配、共享内存映射/释放、文件/路径/PID 系统工具。
//   这些是业务代码最常用的 L1 工具，被 hash、日志、网络等模块间接依赖。
// 测试场景覆盖:
//   1. uint64_to_hex_basic —— 0xDEADBEEFCAFE 转 12 字符 hex "deadbeefcafe"
//   2. uint64_to_dec_basic —— 1234567890123 转 13 字符 "1234567890123"
//   3. str_copy_safe_basic_and_truncate —— 限界复制(显式 src_size) + 截断保证 NUL 终止
//   4. str_format_truncates_after_nul —— 首个 \0 之后清零 dst_size 区域
//   5. str_format_safe_guarantees_nul —— 无 NUL 缓冲强制截断出 \0(保证终止)
//   6. str_copy_format_basic_and_truncate —— 复制(新语义: 截断不保证 NUL 终止)
//   7. simd_copy_and_equal —— SIMD 拷贝 64 字节块 + simd_equal 比对 + 不等检测
//   8. sleep_ms_actually_sleeps —— sleep_ms(20) 实测休眠 15ms~500ms 之间
//   9. calc_power_rounds_up —— calc_power(64→6, 65→7, 100→7, 1→0) 向上取 2^k
//   10. is_power_2 —— 1/2/64 为 true，0/3/100 为 false
//   11. aligned_malloc_alignment —— 32 字节对齐分配 + aligned_free 释放
//   12. map_unmap_shm_roundtrip —— shm_name 占位 + map_shm 写 + unmap/free_shm
//   13. exist_file_and_make_path —— exist_file / make_path / exist_path 集成
//   14. exist_pid_and_get_pid —— get_pid() > 0，exist_pid(本进程)=1、不存在 PID=0
// 测试类型: 正常路径 / 边界条件 / 资源清理
//
#include "lbtest.h"
#include "mutils.h"
#include "comm_sys.h"

#include <chrono>
#include <cstring>
#include <cstdlib>

#include "temp_file.h"
#include "shm_helper.h"

using namespace lb_common;

TEST(mutils, uint64_to_hex_basic) {
    char buf[32];
    std::memset(buf, 0xAA, sizeof(buf));
    int32 n = comm_utils::uint64_to_hex(0xDEADBEEFCAFEULL, buf, sizeof(buf));
    EXPECT_EQ(n, 12);
    EXPECT_STREQ(buf, "deadbeefcafe");
}

TEST(mutils, uint64_to_dec_basic) {
    char buf[32];
    std::memset(buf, 0xAA, sizeof(buf));
    int32 n = comm_utils::uint64_to_dec(1234567890123ULL, buf, sizeof(buf));
    EXPECT_EQ(n, 13);
    EXPECT_STREQ(buf, "1234567890123");
}

TEST(mutils, str_copy_safe_basic_and_truncate) {
    char buf[8];
    // 正常复制（显式 src_size）
    int32 n = comm_utils::str_copy_safe(buf, (int32)sizeof(buf), "hello", 5);
    EXPECT_EQ(n, 5);
    EXPECT_STREQ(buf, "hello");
    // src_size 早于 NUL 截断：只复制前 3 字节，返回 3
    std::memset(buf, 0xAA, sizeof(buf));
    n = comm_utils::str_copy_safe(buf, (int32)sizeof(buf), "hello", 3);
    EXPECT_EQ(n, 3);
    EXPECT_EQ(buf[0], 'h');
    EXPECT_EQ(buf[2], 'l');
    EXPECT_EQ(buf[3], '\0');
    // src 比 dst 长：复制 dst_size-1 字节，保证末位 NUL 终止
    std::memset(buf, 0xAA, sizeof(buf));
    n = comm_utils::str_copy_safe(buf, (int32)sizeof(buf), "ABCDEFGHIJK", 11);
    EXPECT_EQ(n, 7);
    EXPECT_EQ(std::memcmp(buf, "ABCDEFG", 7), 0);
    EXPECT_EQ(buf[7], '\0');
}

TEST(mutils, str_format_truncates_after_nul) {
    // str_format：扫描到第一个 NUL 位置 i，然后清零 [i, dst_size)
    char buf[16];
    std::strcpy(buf, "hello");            // buf[0..5]="hello\0"
    buf[6] = 'X'; buf[7] = 'Y'; buf[8] = 'Z';
    int32 n = comm_utils::str_format(buf, (int32)sizeof(buf));
    EXPECT_EQ(n, 5);                      // 返回 NUL 位置
    EXPECT_STREQ(buf, "hello");
    EXPECT_EQ(buf[5], '\0');
    // 尾部已被清零
    EXPECT_EQ(buf[6], '\0');
    EXPECT_EQ(buf[15], '\0');
}

TEST(mutils, str_format_safe_guarantees_nul) {
    // 无 NUL 的脏缓冲：强制在 dst_size-1 处截断出 \0
    char buf[8];
    std::memset(buf, 'X', sizeof(buf));
    int32 n = comm_utils::str_format_safe(buf, (int32)sizeof(buf));
    EXPECT_EQ(n, 7);                 // 返回保留终止符前的有效长度
    EXPECT_EQ(buf[7], '\0');         // 保证 NUL 终止
    EXPECT_EQ(buf[0], 'X');
}

TEST(mutils, str_copy_format_basic_and_truncate) {
    char buf[8];
    std::memset(buf, 0xAA, sizeof(buf));
    int32 n = comm_utils::str_copy_format(buf, "world", (int32)sizeof(buf));
    EXPECT_EQ(n, 5);
    EXPECT_STREQ(buf, "world");
    EXPECT_EQ(buf[5], '\0');

    // 截断（新语义）：复制 dst_size 字节，不保证 NUL 终止
    std::memset(buf, 0xAA, sizeof(buf));
    n = comm_utils::str_copy_format(buf, "ABCDEFGHIJK", (int32)sizeof(buf));
    EXPECT_EQ(n, 8);
    EXPECT_EQ(std::memcmp(buf, "ABCDEFGH", 8), 0);
}

TEST(mutils, simd_copy_and_equal) {
    // SIMD_ALIGN_SIZE: x86_64=32, ARM=16
    alignas(SIMD_ALIGN_SIZE) uint8 src[64];
    alignas(SIMD_ALIGN_SIZE) uint8 dst[64];
    for (int i = 0; i < 64; ++i) src[i] = (uint8)(i * 3 + 7);
    std::memset(dst, 0, sizeof(dst));
    comm_utils::simd_copy(dst, src, 64);
    EXPECT_TRUE(comm_utils::simd_equal(dst, src, 64));
    EXPECT_EQ((int)std::memcmp(dst, src, 64), 0);
    // 不同
    dst[10] ^= 0xFF;
    EXPECT_FALSE(comm_utils::simd_equal(dst, src, 64));
}

TEST(mutils, sleep_ms_actually_sleeps) {
    auto t0 = std::chrono::steady_clock::now();
    comm_utils::sleep_ms(20);
    auto t1 = std::chrono::steady_clock::now();
    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    EXPECT_TRUE(elapsed_ms >= 15);  // 容忍调度抖动
    EXPECT_TRUE(elapsed_ms < 500);  // 但也不该太离谱
}

TEST(mutils, calc_power_rounds_up) {
    EXPECT_EQ(comm_utils::calc_power(64), 6);   // 64 = 2^6, 但 >= 64 应返 7（向上）
    EXPECT_EQ(comm_utils::calc_power(65), 7);
    EXPECT_EQ(comm_utils::calc_power(100), 7); // 100 -> 128
    EXPECT_EQ(comm_utils::calc_power(1), 0);
}

TEST(mutils, is_power_2) {
    EXPECT_TRUE(comm_utils::is_power_2(1));
    EXPECT_TRUE(comm_utils::is_power_2(2));
    EXPECT_TRUE(comm_utils::is_power_2(64));
    EXPECT_FALSE(comm_utils::is_power_2(0));
    EXPECT_FALSE(comm_utils::is_power_2(3));
    EXPECT_FALSE(comm_utils::is_power_2(100));
}

TEST(mutils, aligned_malloc_alignment) {
    void* p = comm_utils::aligned_malloc(1024, 32);
    ASSERT_NOT_NULL(p);
    EXPECT_EQ((int)(((uintptr_t)p) % 32), 0);
    comm_utils::aligned_free(p);
}

TEST(mutils, map_unmap_shm_roundtrip) {
    shm_name n("/lb_test_mutils_");
    void* addr = NULL;
    int32 rc = comm_utils::map_shm(addr, n.c_str(), 4096, 0, 1);
    // 0=新建打开，1=已存在；这里应该是新建
    EXPECT_EQ(rc, 0);
    ASSERT_NOT_NULL(addr);
    // 写入数据
    std::memset(addr, 0xAB, 4096);
    comm_utils::unmap_shm(addr, 4096);
    comm_utils::free_shm(n.c_str());
}

TEST(mutils, exist_file_and_make_path) {
    // 不存在的文件
    EXPECT_EQ(comm_utils::exist_file("/tmp/lbcommon_should_not_exist_xyz_99999"), 0);
    // 用 temp_file 创建一个
    temp_file t("/tmp/lbcommon_test_mutils_");
    ASSERT_TRUE(t.fd() >= 0);
    EXPECT_EQ(comm_utils::exist_file(t.path()), 1);
    t.close_fd();

    // make_path 创建目录
    const char* dir = "/tmp/lbcommon_test_mkdir_xyz";
    int32 rc = comm_utils::make_path(dir);
    EXPECT_EQ(rc, 0);
    EXPECT_EQ(comm_utils::exist_path(dir), 1);
    // 再次创建应返回 0（忽略 EEXIST）
    rc = comm_utils::make_path(dir);
    EXPECT_EQ(rc, 0);
    ::rmdir(dir);
}

TEST(mutils, exist_pid_and_get_pid) {
    int64 my_pid = comm_utils::get_pid();
    EXPECT_TRUE(my_pid > 0);
    EXPECT_EQ(comm_utils::exist_pid(my_pid), 1);
    // 不存在的 PID
    EXPECT_EQ(comm_utils::exist_pid(999999999LL), 0);
}
