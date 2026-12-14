// test_l1_lib_loader.cpp —— L1 lib_loader dlopen/dlsym 封装 单元测试
//
// 测试目标: 验证 lib_loader 对 Linux 动态库 API（dlopen/dlsym/dlclose）的
//   错误码封装。lib_loader::open(o_err, path) / get_func(o_err, fn, name) 都
//   返回统一的 LBERR_* 负值错误码，成功时返 0。测试用 build/ 下预先构建的
//   libtest_plugin.so（含 plugin_get_version / plugin_increment 两个符号）。
// 测试场景覆盖:
//   1. open_real_plugin_succeeds —— open 真实 plugin 返 0，err_code=0
//   2. get_version_symbol —— dlsym 取 plugin_get_version 调出 0x010203
//   3. get_increment_symbol —— dlsym 取 plugin_increment(41)=42、(−1)=0
//   4. open_nonexistent_returns_open_fail —— 不存在路径返 LBERR_OBJ_OPEN_FAIL
//   5. get_func_unknown_symbol —— 未知符号返 LBERR_OBJ_NOT_HAVE
//   6. get_func_without_open —— 未 open 就 dlsym 返 LBERR_OBJ_INIT_FAIL
// 测试类型: 正常路径 / 错误码
//
#include "lbtest.h"
#include "lib_loader.h"
#include "comm_errno.h"

#include <cstdio>
#include <cstring>

using namespace lb_common;

#ifndef TEST_PLUGIN_PATH
// 默认从构建子目录 build/ 找（CMake 产出 libtest_plugin.so）
#define TEST_PLUGIN_PATH "../build/libtest_plugin.so"
#endif

TEST(lib_loader, open_real_plugin_succeeds) {
    lib_loader loader;
    lb_comm_err err;
    int32 rc = loader.open(err, TEST_PLUGIN_PATH);
    EXPECT_EQ(rc, 0);
    EXPECT_EQ(err.err_code, 0);
    EXPECT_EQ(err.err_msg_len, 0);
}

TEST(lib_loader, get_version_symbol) {
    lib_loader loader;
    lb_comm_err err;
    int32 rc = loader.open(err, TEST_PLUGIN_PATH);
    ASSERT_EQ(rc, 0);

    int (*get_version)() = NULL;
    rc = loader.get_func(err, get_version, "plugin_get_version");
    ASSERT_EQ(rc, 0);
    ASSERT_NOT_NULL(get_version);
    int v = get_version();
    EXPECT_EQ(v, 0x010203);
}

TEST(lib_loader, get_increment_symbol) {
    lib_loader loader;
    lb_comm_err err;
    int32 rc = loader.open(err, TEST_PLUGIN_PATH);
    ASSERT_EQ(rc, 0);

    int (*inc)(int) = NULL;
    rc = loader.get_func(err, inc, "plugin_increment");
    ASSERT_EQ(rc, 0);
    ASSERT_NOT_NULL(inc);
    EXPECT_EQ(inc(41), 42);
    EXPECT_EQ(inc(-1), 0);
}

TEST(lib_loader, open_nonexistent_returns_open_fail) {
    lib_loader loader;
    lb_comm_err err;
    int32 rc = loader.open(err, "/tmp/libtest_definitely_not_exists_xyz_99999.so");
    EXPECT_EQ(rc, LBERR_OBJ_OPEN_FAIL);
    EXPECT_EQ(err.err_code, LBERR_OBJ_OPEN_FAIL);
    EXPECT_TRUE(err.err_msg_len > 0);
}

TEST(lib_loader, get_func_unknown_symbol) {
    lib_loader loader;
    lb_comm_err err;
    int32 rc = loader.open(err, TEST_PLUGIN_PATH);
    ASSERT_EQ(rc, 0);

    int (*sym)() = NULL;
    rc = loader.get_func(err, sym, "no_such_symbol_xyz");
    EXPECT_EQ(rc, LBERR_OBJ_NOT_HAVE);
    EXPECT_EQ(err.err_code, LBERR_OBJ_NOT_HAVE);
    EXPECT_TRUE(err.err_msg_len > 0);
}

TEST(lib_loader, get_func_without_open) {
    lib_loader loader;
    lb_comm_err err;
    int (*sym)() = NULL;
    int32 rc = loader.get_func(err, sym, "plugin_get_version");
    EXPECT_EQ(rc, LBERR_OBJ_INIT_FAIL);
    EXPECT_EQ(err.err_code, LBERR_OBJ_INIT_FAIL);
    EXPECT_TRUE(err.err_msg_len > 0);
}
