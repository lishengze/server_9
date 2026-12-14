// test_l1_cstr_utils.cpp —— L1 cstr_utils C 字符串工具 单元测试
//
// 测试目标: 验证 cstr_utils.h 的就地字符串切分/去空白/小写转换。
//   - split(splits, buf, c) 用字符 c 切分 buf 为 N 个子串（vector<char*>），
//     并就地修改 buf 把分隔符换为 \0，行尾 \n/\r 自动清除
//   - trim(buf) 去除首尾空白（含 \t \n \r ' '）
//   - lower(buf) 原地大写转小写
// 测试场景覆盖:
//   1. split_basic_three_fields —— "a,b,c" 切成 3 段 ["a","b","c"]
//   2. split_replaces_newline_cr —— 行尾 \n / \r\n 自动转 \0
//   3. trim_basic —— "  hi  " → "hi"
//   4. trim_tabs_and_crlf —— 头尾含 \t\n \r\n 都去掉
//   5. lower_basic —— "ABcDeF" → "abcdef"
//   6. split_empty_returns_zero —— 空串切分返 1（仅 \0），vector 为空
//   7. split_consecutive_delimiters —— "a,,b" 切成 3 段，中间空字段保留
// 测试类型: 正常路径 / 边界条件
//
#include "lbtest.h"
#include "cstr_utils.h"

#include <cstring>
#include <vector>

using namespace lb_common;

TEST(cstr_utils, split_basic_three_fields) {
    char buf[] = "a,b,c";
    std::vector<char*> splits;
    int32 n = cstr_utils::split(splits, buf, ',');
    EXPECT_EQ((int)splits.size(), 3);
    EXPECT_TRUE(n > 0);
    EXPECT_STREQ(splits[0], "a");
    EXPECT_STREQ(splits[1], "b");
    EXPECT_STREQ(splits[2], "c");
}

TEST(cstr_utils, split_replaces_newline_cr) {
    // 行尾的 \n \r 应被替换为 \0
    char buf[] = "abc\n";
    std::vector<char*> splits;
    cstr_utils::split(splits, buf, ',');
    EXPECT_EQ((int)splits.size(), 1);
    EXPECT_STREQ(splits[0], "abc");
    // 原 buf[3] 现在应为 \0 而非 \n
    EXPECT_EQ(buf[3], '\0');

    // \r\n 双行尾
    char buf2[] = "abc\r\n";
    std::vector<char*> splits2;
    cstr_utils::split(splits2, buf2, ',');
    EXPECT_EQ((int)splits2.size(), 1);
    EXPECT_STREQ(splits2[0], "abc");
}

TEST(cstr_utils, trim_basic) {
    char buf[] = "  hi  ";
    char* p = cstr_utils::trim(buf);
    EXPECT_STREQ(p, "hi");
}

TEST(cstr_utils, trim_tabs_and_crlf) {
    char buf[] = "\t\n hello world \r\n";
    char* p = cstr_utils::trim(buf);
    EXPECT_STREQ(p, "hello world");
}

TEST(cstr_utils, lower_basic) {
    char buf[] = "ABcDeF";
    cstr_utils::lower(buf);
    EXPECT_STREQ(buf, "abcdef");
}

TEST(cstr_utils, split_empty_returns_one_no_fields) {
    char buf[] = "";
    std::vector<char*> splits;
    int32 n = cstr_utils::split(splits, buf, ',');
    EXPECT_EQ((int)splits.size(), 0);
    // 空串也返 1：实现行尾遇 '\0' 时计一段（返回值 ≥1 是契约，段数看 splits）
    EXPECT_EQ(n, 1);
}

TEST(cstr_utils, split_consecutive_delimiters) {
    // "a,,b" 用逗号分割: 实现会在开头空格填 \0，
    // 字段以 , 结束，两个连续 , 会得到 3 段
    char buf[] = "a,,b";
    std::vector<char*> splits;
    cstr_utils::split(splits, buf, ',');
    EXPECT_EQ((int)splits.size(), 3);
    EXPECT_STREQ(splits[0], "a");
    EXPECT_STREQ(splits[1], "");
    EXPECT_STREQ(splits[2], "b");
}
