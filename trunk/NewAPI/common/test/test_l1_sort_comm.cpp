// test_l1_sort_comm.cpp —— L1 sort_comm 排序算法封装 单元测试
//
// 测试目标: 验证 sort_comm.h 提供的模板希尔排序 lb_sort_func<T, CMP> 与
//   内置三态比较器 sort_cmp_int32 / sort_cmp_int64。CMP 必须三态（>0 / =0 / <0），
//   实现用减法的比较器对 INT_MIN/INT_MAX 减法会溢出，所以专用比较器用三态返回。
// 测试场景覆盖:
//   1. sort_int32_random —— 12 个含负数的随机 int32 排序后 is_sorted
//   2. sort_int32_with_extremes —— 边界值 INT_MIN/INT_MAX 不溢出
//   3. cmp_int32_overflow_safety —— INT_MIN/MAX 互比较的三态正确性（防止溢出）
//   4. cmp_int64_extremes —— INT64_MIN/MAX 互比较三态正确
//   5. sort_int64_random —— mt19937_64 生成 200 个 int64 排序后 is_sorted
//   6. sort_strings_with_less —— std::vector<std::string> 用 str_cmp3 排序
//   7. sort_empty_and_singleton —— 空 vector 和单元素 vector 不崩
// 测试类型: 正常路径 / 边界条件
//
#include "lbtest.h"
#include "sort_comm.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <functional>
#include <random>
#include <string>
#include <vector>

using namespace lb_common;

TEST(sort_comm, sort_int32_random) {
    std::vector<int32> a = {5, 2, 8, 1, 9, 3, 7, 4, 6, 0, -5, -1};
    lb_sort_func<int32, sort_cmp_int32>(a);
    EXPECT_TRUE(std::is_sorted(a.begin(), a.end()));
    EXPECT_EQ((int)a.size(), 12);
    EXPECT_EQ(a.front(), -5);
    EXPECT_EQ(a.back(), 9);
}

TEST(sort_comm, sort_int32_with_extremes) {
    std::vector<int32> a = {INT_MAX, INT_MIN, 0, -1, 1, INT_MAX - 1, INT_MIN + 1};
    lb_sort_func<int32, sort_cmp_int32>(a);
    EXPECT_TRUE(std::is_sorted(a.begin(), a.end()));
    EXPECT_EQ(a.front(), INT_MIN);
    EXPECT_EQ(a.back(), INT_MAX);
}

TEST(sort_comm, cmp_int32_overflow_safety) {
    // INT_MIN - INT_MIN 在减法实现下会溢出；
    // sort_cmp_int32 用三态比较应正确处理极值
    sort_cmp_int32 cmp;
    EXPECT_EQ(cmp(INT_MIN, INT_MIN), 0);
    EXPECT_EQ(cmp(INT_MAX, INT_MAX), 0);
    EXPECT_EQ(cmp(INT_MIN, INT_MAX), -1);
    EXPECT_EQ(cmp(INT_MAX, INT_MIN), 1);
}

TEST(sort_comm, cmp_int64_extremes) {
    sort_cmp_int64 cmp;
    EXPECT_EQ(cmp(INT64_MIN, INT64_MAX), -1);
    EXPECT_EQ(cmp(INT64_MAX, INT64_MIN), 1);
    EXPECT_EQ(cmp(INT64_MIN, INT64_MIN), 0);
    EXPECT_EQ(cmp(INT64_MAX, INT64_MAX), 0);
}

TEST(sort_comm, sort_int64_random) {
    std::mt19937_64 rng(42);
    std::vector<int64> a;
    for (int i = 0; i < 200; ++i) a.push_back((int64)rng());
    lb_sort_func<int64, sort_cmp_int64>(a);
    EXPECT_TRUE(std::is_sorted(a.begin(), a.end()));
}

// 字符串三态比较器（lb_sort_func 期望三态：>0 表示 a > b）
struct str_cmp3 {
    int32 operator()(const std::string& a, const std::string& b) const {
        return (a > b) - (a < b);
    }
};

TEST(sort_comm, sort_strings_with_less) {
    std::vector<std::string> a = {"banana", "apple", "cherry", "date", "fig"};
    lb_sort_func<std::string, str_cmp3>(a);
    EXPECT_TRUE(std::is_sorted(a.begin(), a.end()));
    EXPECT_STREQ(a[0].c_str(), "apple");
    EXPECT_STREQ(a.back().c_str(), "fig");
}

TEST(sort_comm, sort_empty_and_singleton) {
    std::vector<int32> empty;
    lb_sort_func<int32, sort_cmp_int32>(empty);
    EXPECT_TRUE(empty.empty());

    std::vector<int32> single = {42};
    lb_sort_func<int32, sort_cmp_int32>(single);
    EXPECT_EQ((int)single.size(), 1);
    EXPECT_EQ(single[0], 42);
}
