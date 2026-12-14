// 文件：test/lbtest.h
#pragma once
//
// lbtest —— 自写轻量单元测试框架（header-only，零依赖）
//   使用方式：
//     1. TEST(group, name) { ... EXPECT_EQ(a, b); ... }
//     2. main() 中调用 RUN_ALL_TESTS()
//   失败打印：<group>.<name>: 文件:行号 [EXPECT_EQ] expected 10, got 11
//
//   TEST_CASE 通过静态对象在 main 之前自动注册到全局 vector。
//   EXPECT_* 失败仅记录；ASSERT_* 失败立即 return。
//   颜色：stderr 输出 ANSI 颜色（FAIL 红、OK 绿、组名黄）。
//

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cinttypes>
#include <vector>
#include <string>
#include <sstream>
#include <unistd.h>

// ============= ANSI 颜色 =============
#define LBTC_RESET  "\033[0m"
#define LBTC_RED    "\033[31m"
#define LBTC_GREEN  "\033[32m"
#define LBTC_YELLOW "\033[33m"
#define LBTC_CYAN   "\033[36m"

// ============= 内部：字符串转换 =============
namespace lbtest_detail {
template <typename T>
inline std::string to_str(const T& v) {
    std::ostringstream oss; oss << v; return oss.str();
}
inline std::string to_str(const char* v) { return v ? std::string(v) : std::string("(null)"); }
inline std::string to_str(bool v)       { return v ? "true" : "false"; }
}

// ============= 测试用例描述与注册 =============
struct lbtest_case {
    const char* group;
    const char* name;
    void (*func)();
    bool is_assert_failed;
};

class lbtest_registry {
public:
    std::vector<lbtest_case>& cases() {
        static std::vector<lbtest_case> v;
        return v;
    }
    void add(const char* g, const char* n, void (*f)()) {
        cases().push_back({g, n, f, false});
    }
};
inline lbtest_registry& lbtest_reg_instance() {
    static lbtest_registry r; return r;
}

// ============= 测试体包装 =============
struct lbtest_recorder {
    int passed = 0;
    int failed = 0;
    std::string current_group;
    std::string current_name;
    const char* current_file = "";
    int current_line = 0;
    bool assert_aborted = false;

    bool color = isatty(fileno(stderr));
    void vcolor(const char* c) { if (color) fputs(c, stderr); }
};

inline lbtest_recorder& lbtest_rec() {
    static lbtest_recorder r; return r;
}

#define LBTT_REC() \
    do { lbtest_rec().current_file = __FILE__; lbtest_rec().current_line = __LINE__; } while (0)

// ============= TEST 注册结构（自注册） =============
struct lbtest_auto_reg {
    lbtest_auto_reg(const char* g, const char* n, void (*f)()) {
        lbtest_reg_instance().add(g, n, f);
    }
};

#define LBTT_PASTE2(a, b) a##b
#define LBTT_PASTE(a, b) LBTT_PASTE2(a, b)

#define TEST(group, name)                                                    \
    static void LBTT_PASTE(_lbtt_fn_, __LINE__)(void);                        \
    static lbtest_auto_reg                                                   \
        LBTT_PASTE(_lbtt_reg_, __LINE__)(                                    \
            #group, #name, &LBTT_PASTE(_lbtt_fn_, __LINE__));                 \
    static void LBTT_PASTE(_lbtt_fn_, __LINE__)(void)

// ============= 报告 =============
inline void lbtest_report_fail(const char* expr, const std::string& exp,
                               const std::string& got) {
    auto& r = lbtest_rec();
    r.vcolor(LBTC_RED); fprintf(stderr, "\n  [FAIL] ");
    r.vcolor(LBTC_RESET);
    fprintf(stderr, "%s:%d [%s] expected=%s got=%s",
            r.current_file, r.current_line, expr, exp.c_str(), got.c_str());
}

inline void lbtest_report_fail_streq(const char* a, const char* b) {
    auto& r = lbtest_rec();
    r.vcolor(LBTC_RED); fprintf(stderr, "\n  [FAIL] ");
    r.vcolor(LBTC_RESET);
    fprintf(stderr, "%s:%d [EXPECT_STREQ] \"%s\" != \"%s\"",
            r.current_file, r.current_line,
            a ? a : "(null)", b ? b : "(null)");
}

// ============= EXPECT 宏族 =============
#define EXPECT_TRUE(x)                                                        \
    do {                                                                      \
        LBTT_REC();                                                           \
        if (!(x)) {                                                           \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail(#x,                                            \
                lbtest_detail::to_str(true),                                  \
                lbtest_detail::to_str((x)));                                  \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

#define EXPECT_FALSE(x)                                                       \
    do {                                                                      \
        LBTT_REC();                                                           \
        if ((x)) {                                                            \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail("!(" #x ")",                                   \
                lbtest_detail::to_str(false),                                 \
                lbtest_detail::to_str((x)));                                  \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

#define EXPECT_EQ(a, b)                                                       \
    do {                                                                      \
        LBTT_REC();                                                           \
        auto _a = (a); auto _b = (b);                                         \
        if (!(_a == _b)) {                                                    \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail(#a " == " #b,                                  \
                lbtest_detail::to_str(_b),                                    \
                lbtest_detail::to_str(_a));                                   \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

#define EXPECT_NE(a, b)                                                       \
    do {                                                                      \
        LBTT_REC();                                                           \
        auto _a = (a); auto _b = (b);                                         \
        if (!(_a != _b)) {                                                    \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail(#a " != " #b,                                  \
                lbtest_detail::to_str(_b),                                    \
                lbtest_detail::to_str(_a));                                   \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

#define EXPECT_LT(a, b)                                                       \
    do {                                                                      \
        LBTT_REC();                                                           \
        auto _a = (a); auto _b = (b);                                         \
        if (!(_a < _b)) {                                                     \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail(#a " < " #b,                                   \
                lbtest_detail::to_str(_b),                                    \
                lbtest_detail::to_str(_a));                                   \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

#define EXPECT_LE(a, b)                                                       \
    do {                                                                      \
        LBTT_REC();                                                           \
        auto _a = (a); auto _b = (b);                                         \
        if (!(_a <= _b)) {                                                    \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail(#a " <= " #b,                                  \
                lbtest_detail::to_str(_b),                                    \
                lbtest_detail::to_str(_a));                                   \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

#define EXPECT_GT(a, b)                                                       \
    do {                                                                      \
        LBTT_REC();                                                           \
        auto _a = (a); auto _b = (b);                                         \
        if (!(_a > _b)) {                                                     \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail(#a " > " #b,                                   \
                lbtest_detail::to_str(_b),                                    \
                lbtest_detail::to_str(_a));                                   \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

#define EXPECT_GE(a, b)                                                       \
    do {                                                                      \
        LBTT_REC();                                                           \
        auto _a = (a); auto _b = (b);                                         \
        if (!(_a >= _b)) {                                                    \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail(#a " >= " #b,                                  \
                lbtest_detail::to_str(_b),                                    \
                lbtest_detail::to_str(_a));                                   \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

#define EXPECT_STREQ(a, b)                                                    \
    do {                                                                      \
        LBTT_REC();                                                           \
        const char* _a = (a); const char* _b = (b);                           \
        if (std::strcmp(_a, _b) != 0) {                                       \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail_streq(_a, _b);                                 \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

#define EXPECT_NULL(x)                                                        \
    do {                                                                      \
        LBTT_REC();                                                           \
        auto _p = (x);                                                        \
        if (_p != nullptr) {                                                  \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail(#x " == NULL",                                 \
                std::string("(null)"),                                        \
                lbtest_detail::to_str(_p));                                   \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

#define EXPECT_NOT_NULL(x)                                                    \
    do {                                                                      \
        LBTT_REC();                                                           \
        auto _p = (x);                                                        \
        if (_p == nullptr) {                                                  \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail(#x " != NULL",                                 \
                std::string("not-null"),                                      \
                std::string("(null)"));                                       \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

// ============= ASSERT 宏族（失败立即 return） =============
#define LBTT_RETURN_ do { lbtest_rec().assert_aborted = true; return; } while (0)

#define ASSERT_TRUE(x)                                                        \
    do {                                                                      \
        LBTT_REC();                                                           \
        if (!(x)) {                                                           \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail(#x,                                            \
                lbtest_detail::to_str(true),                                  \
                lbtest_detail::to_str((x)));                                  \
            LBTT_RETURN_;                                                     \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

#define ASSERT_FALSE(x)                                                       \
    do {                                                                      \
        LBTT_REC();                                                           \
        if ((x)) {                                                            \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail("!(" #x ")",                                   \
                lbtest_detail::to_str(false),                                 \
                lbtest_detail::to_str((x)));                                  \
            LBTT_RETURN_;                                                     \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

#define ASSERT_EQ(a, b)                                                       \
    do {                                                                      \
        LBTT_REC();                                                           \
        auto _a = (a); auto _b = (b);                                         \
        if (!(_a == _b)) {                                                    \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail(#a " == " #b,                                  \
                lbtest_detail::to_str(_b),                                    \
                lbtest_detail::to_str(_a));                                   \
            LBTT_RETURN_;                                                     \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

#define ASSERT_NE(a, b)                                                       \
    do {                                                                      \
        LBTT_REC();                                                           \
        auto _a = (a); auto _b = (b);                                         \
        if (!(_a != _b)) {                                                    \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail(#a " != " #b,                                  \
                lbtest_detail::to_str(_b),                                    \
                lbtest_detail::to_str(_a));                                   \
            LBTT_RETURN_;                                                     \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

#define ASSERT_NULL(x)                                                        \
    do {                                                                      \
        LBTT_REC();                                                           \
        auto _p = (x);                                                        \
        if (_p != nullptr) {                                                  \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail(#x " == NULL",                                 \
                std::string("(null)"),                                        \
                lbtest_detail::to_str(_p));                                   \
            LBTT_RETURN_;                                                     \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

#define ASSERT_NOT_NULL(x)                                                    \
    do {                                                                      \
        LBTT_REC();                                                           \
        auto _p = (x);                                                        \
        if (_p == nullptr) {                                                  \
            lbtest_rec().failed++;                                            \
            lbtest_report_fail(#x " != NULL",                                 \
                std::string("not-null"),                                      \
                std::string("(null)"));                                       \
            LBTT_RETURN_;                                                     \
        } else { lbtest_rec().passed++; }                                     \
    } while (0)

// ============= RUN_ALL_TESTS 主入口 =============
inline int RUN_ALL_TESTS() {
    auto& reg = lbtest_reg_instance();
    auto& rec = lbtest_rec();
    int total_groups  = 0;
    std::string cur_group;

    for (auto& tc : reg.cases()) {
        if (tc.group != cur_group) {
            if (!cur_group.empty()) {
                fprintf(stderr, "\n");
            }
            cur_group = tc.group;
            rec.vcolor(LBTC_YELLOW); fprintf(stderr, "[GROUP] %s\n", tc.group);
            rec.vcolor(LBTC_RESET);
            total_groups++;
        }
        rec.current_group = tc.group;
        rec.current_name   = tc.name;
        rec.assert_aborted = false;
        int before_failed = rec.failed;
        fprintf(stderr, "  -> %s ... ", tc.name);
        fflush(stderr);
        tc.func();
        int delta = rec.failed - before_failed;
        if (delta == 0 && !rec.assert_aborted) {
            rec.vcolor(LBTC_GREEN); fprintf(stderr, "OK\n"); rec.vcolor(LBTC_RESET);
        } else {
            rec.vcolor(LBTC_RED); fprintf(stderr, "FAIL\n"); rec.vcolor(LBTC_RESET);
        }
    }

    fprintf(stderr, "\n");
    rec.vcolor(LBTC_CYAN);
    fprintf(stderr, "================ SUMMARY ================\n");
    fprintf(stderr, "Groups:    %d\n", total_groups);
    fprintf(stderr, "Cases:     %d\n", (int)reg.cases().size());
    fprintf(stderr, "Assertions passed: %d\n", rec.passed);
    fprintf(stderr, "Assertions failed: %d\n", rec.failed);
    rec.vcolor(LBTC_RESET);

    if (rec.failed > 0) {
        rec.vcolor(LBTC_RED);
        fprintf(stderr, "RESULT: FAIL\n");
        rec.vcolor(LBTC_RESET);
        return 1;
    }
    rec.vcolor(LBTC_GREEN);
    fprintf(stderr, "RESULT: PASS\n");
    rec.vcolor(LBTC_RESET);
    return 0;
}