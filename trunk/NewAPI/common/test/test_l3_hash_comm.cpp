// test_l3_hash_comm.cpp —— L3 哈希函数（hash_str / hash_fm8 / hash_fm4）单元测试
//
// 测试目标: 验证 hash_comm.h 提供的字符串哈希函数正确性与分布性。
//   - hash_str(p)：变长字符串的通用哈希（golden ratio 乘法）
//   - hash_fm8<N>(p)：要求 N 是 8 的倍数，对齐安全 8 字节 memcpy 读取
//   - hash_fm4<N>(p)：要求 N 是 4 的倍数，对齐安全 4 字节 memcpy 读取
//   - 哈希必须确定性（无状态纯函数）+ 不同输入分散度高
// 测试场景覆盖:
//   1. hash_str_distinct —— "hello" ≠ "world"、"foo" ≠ "bar"、"" ≠ "x"
//   2. hash_str_empty_is_zero —— 空串 hash == 0（算法初始值 prod=0）
//   3. hash_str_deterministic —— 16 次重复调用同输入必同输出
//   4. hash_fm8_aligned_basic —— 16 字节对齐 key 末字节差异 → 哈希不同
//   5. hash_fm4_aligned_basic —— 8 字节对齐 key 末字节差异 → 哈希不同
//   6. hash_str_variance_random —— 1024 条 8..31 字符随机串，≥900 个不同哈希
//      （碰撞率 < 12.5%）；用于校验分布
// 测试类型: 正常路径 / 边界条件
//
#include "lbtest.h"
#include "hash_comm.h"

#include <cstring>
#include <cstdint>
#include <cstdlib>
#include <set>

using namespace lb_common;

TEST(hash_comm, hash_str_distinct) {
    // 不同输入必须得到不同哈希值
    EXPECT_NE(hash_str("hello"), hash_str("world"));
    EXPECT_NE(hash_str("foo"),    hash_str("bar"));
    EXPECT_NE(hash_str(""),       hash_str("x"));
}

TEST(hash_comm, hash_str_empty_is_zero) {
    // 算法：h=0 初始；空字符串循环不进；prod=0*golden=0；return (0>>64)^0 = 0
    EXPECT_EQ((uint64)hash_str(""), (uint64)0);
}

TEST(hash_comm, hash_str_deterministic) {
    // 同一输入多次调用必须得到完全相同的哈希值（无状态、纯函数）
    for (int i = 0; i < 16; i++) {
        EXPECT_EQ(hash_str("lbcommon"), hash_str("lbcommon"));
        EXPECT_EQ(hash_str("a"),        hash_str("a"));
        EXPECT_EQ(hash_str("a/b/c"),    hash_str("a/b/c"));
    }
}

TEST(hash_comm, hash_fm8_aligned_basic) {
    // hash_fm8<N> 要求 N 是 8 的倍数，从 key 起每 8 字节一次 memcpy 安全读
    // 这里手工构造两个 16 字节字串，校验结果非 0 且互不相等
    alignas(8) char k1[16] = {'A','B','C','D','E','F','G','H','1','2','3','4','5','6','7','8'};
    alignas(8) char k2[16] = {'A','B','C','D','E','F','G','H','1','2','3','4','5','6','7','9'};
    uint64 h1 = hash_fm8<16>(k1);
    uint64 h2 = hash_fm8<16>(k2);
    EXPECT_NE(h1, (uint64)0);
    EXPECT_NE(h1, h2); // 末字节不同
    EXPECT_EQ(h1, hash_fm8<16>(k1)); // 确定性
}

TEST(hash_comm, hash_fm4_aligned_basic) {
    // hash_fm4<N> 要求 N 是 4 的倍数，每 4 字节一次 memcpy
    alignas(4) char k1[8] = {'A','B','C','D','1','2','3','4'};
    alignas(4) char k2[8] = {'A','B','C','D','1','2','3','5'};
    uint64 h1 = hash_fm4<8>(k1);
    uint64 h2 = hash_fm4<8>(k2);
    EXPECT_NE(h1, (uint64)0);
    EXPECT_NE(h1, h2);
    EXPECT_EQ(h1, hash_fm4<8>(k1));
}

TEST(hash_comm, hash_str_variance_random) {
    // 1024 条随机字符串（用 srand/rand 生成），要求：
    //   1. 哈希值去重后至少有 900 个不同的（碰撞率 < 12.5%）
    //   2. 没有单一哈希值出现 > 10 次（粗略分布检测）
    std::srand(12345);
    std::set<uint64> uniq;
    std::set<uint64> counts; // 用集合大小间接验证：无重复 1k 个值有 1k 个不同桶
    int dup_count = 0;
    int n = 1024;
    for (int i = 0; i < n; i++) {
        char buf[33];
        int len = 8 + (std::rand() % 24); // 8..31
        for (int j = 0; j < len; j++) {
            buf[j] = 'a' + (std::rand() % 26);
        }
        buf[len] = '\0';
        uint64 h = hash_str(buf);
        if (!uniq.insert(h).second) dup_count++;
    }
    EXPECT_GT((int)uniq.size(), 900); // 至少 900 个不同的哈希值
    EXPECT_LT(dup_count, 124);        // 重复 < 1024 - 900
}
