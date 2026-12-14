// test_l3_ini_file.cpp —— L3 INI 文件解析 单元测试
//
// 测试目标: 验证 ini_file.h 的 INI 解析器，支持 ; 和 # 注释、[section] 节、
//   key = value 形式、; 后的行内注释截断、空行/注释行忽略。
//   提供 10 种类型读取接口（int32/int64/double/string/vector/list）以及
//   read_section 读取整节键值对。
// 测试场景覆盖:
//   1. read_basic_types —— int32/int64/double/string 从 [server] 节读取
//   2. read_int64_and_inline_comment —— "value;inline" 行内注释只取 "value"
//   3. read_list_int32 —— 逗号分隔 int32 列表
//   4. read_section_all_keys —— 整节读出 vector<ini_key_pair>
//   5. comments_and_blank_lines_ignored —— ; # 空行不计数
//   6. not_exist_returns_error —— 缺 key/节 返 LBERR_OBJ_NOT_HAVE
//   7. num_overflow_returns_limit —— 数值越界或非数字返 LBERR_OBJ_NUM_LIMIT
//   8. duplicate_section_merges_keys —— 重名节跳过节头、键值合并进首节（open 成功）
//   9. no_trailing_newline_ok —— 末行无 \n 仍能解析
// 测试类型: 正常路径 / 边界条件 / 错误码
//
#include "lbtest.h"
#include "ini_file.h"
#include "comm_errno.h"
#include "temp_file.h"

#include <string>
#include <vector>
#include <cstring>

using namespace lb_common;

static const std::string kSampleIni =
    "; this is a semicolon comment\n"
    "# this is a hash comment\n"
    "\n"
    "[server]\n"
    "host = 127.0.0.1\n"
    "port = 8080\n"
    "timeout = 3.5\n"
    "paths = 10, 20, 30\n"
    "longs = 1000000000, 2000000000, -5\n"
    "label = hello world\n"
    "weird = value;inline\n"
    "\n"
    "[db]\n"
    "user = admin\n"
    "level = 2\n"
    "\n";

// 拿单个只读 [server] 节做基本类型读取
TEST(ini_file, read_basic_types) {
    temp_file t("/tmp/lbini_");
    t.write(kSampleIni.data(), kSampleIni.size());
    ini_reader r;
    ASSERT_EQ(r.open(t.path()), 0);

    char host[64] = {0};
    int32 port = 0;
    double timeout = 0.0;
    EXPECT_EQ(r.read("server", "host", host, sizeof(host)), 0);
    EXPECT_STREQ(host, "127.0.0.1");
    EXPECT_EQ(r.read("server", "port", port), 0);
    EXPECT_EQ(port, 8080);
    EXPECT_EQ(r.read("server", "timeout", timeout), 0);
    EXPECT_TRUE(timeout > 3.4 && timeout < 3.6);
    EXPECT_EQ(r.read("db", "level", port), 0);
    EXPECT_EQ(port, 2);
}

// int64 / 字符串带空格 / 行内注释
TEST(ini_file, read_int64_and_inline_comment) {
    temp_file t("/tmp/lbini_");
    t.write(kSampleIni.data(), kSampleIni.size());
    ini_reader r;
    ASSERT_EQ(r.open(t.path()), 0);

    char label[64] = {0};
    EXPECT_EQ(r.read("server", "label", label, sizeof(label)), 0);
    EXPECT_STREQ(label, "hello world");

    // 行内注释截断：weird = "value" + ";" + "inline" → 只取 "value"
    char weird[64] = {0};
    EXPECT_EQ(r.read("server", "weird", weird, sizeof(weird)), 0);
    EXPECT_STREQ(weird, "value");

    std::vector<int64> longs;
    EXPECT_EQ(r.read_list("server", "longs", longs), 0);
    EXPECT_EQ((int)longs.size(), 3);
    EXPECT_EQ(longs[0], (int64)1000000000);
    EXPECT_EQ(longs[1], (int64)2000000000);
    EXPECT_EQ(longs[2], (int64)-5);
}

// 列表读取 int32
TEST(ini_file, read_list_int32) {
    temp_file t("/tmp/lbini_");
    t.write(kSampleIni.data(), kSampleIni.size());
    ini_reader r;
    ASSERT_EQ(r.open(t.path()), 0);

    std::vector<int32> paths;
    EXPECT_EQ(r.read_list("server", "paths", paths), 0);
    EXPECT_EQ((int)paths.size(), 3);
    EXPECT_EQ(paths[0], 10);
    EXPECT_EQ(paths[1], 20);
    EXPECT_EQ(paths[2], 30);
}

// 读取整个节
TEST(ini_file, read_section_all_keys) {
    temp_file t("/tmp/lbini_");
    t.write(kSampleIni.data(), kSampleIni.size());
    ini_reader r;
    ASSERT_EQ(r.open(t.path()), 0);

    std::vector<ini_key_pair> kvs;
    EXPECT_EQ(r.read_section("server", kvs), 0);
    EXPECT_GE((int)kvs.size(), 5);
    int found_host = 0, found_port = 0;
    for (size_t i = 0; i < kvs.size(); ++i) {
        if (std::strcmp(kvs[i].key, "host") == 0) {
            EXPECT_STREQ(kvs[i].value, "127.0.0.1");
            found_host = 1;
        }
        if (std::strcmp(kvs[i].key, "port") == 0) {
            EXPECT_STREQ(kvs[i].value, "8080");
            found_port = 1;
        }
    }
    EXPECT_EQ(found_host, 1);
    EXPECT_EQ(found_port, 1);
}

// 注释和空行不应被当数据
TEST(ini_file, comments_and_blank_lines_ignored) {
    temp_file t("/tmp/lbini_");
    t.write(kSampleIni.data(), kSampleIni.size());
    ini_reader r;
    ASSERT_EQ(r.open(t.path()), 0);
    EXPECT_EQ(r.get_section_num(), 2); // 只 2 个节：server / db
}

// 不存在的 key / 节 → LBERR_OBJ_NOT_HAVE
TEST(ini_file, not_exist_returns_error) {
    temp_file t("/tmp/lbini_");
    t.write(kSampleIni.data(), kSampleIni.size());
    ini_reader r;
    ASSERT_EQ(r.open(t.path()), 0);

    int32 v = 0;
    EXPECT_EQ(r.read("server", "no_such_key", v), LBERR_OBJ_NOT_HAVE);
    EXPECT_EQ(r.read("no_such_section", "k", v), LBERR_OBJ_NOT_HAVE);

    std::vector<ini_key_pair> kvs;
    EXPECT_EQ(r.read_section("no_such_section", kvs), LBERR_OBJ_NOT_HAVE);
}

// 数值转换越界（超过 INT64_MAX）→ LBERR_OBJ_NUM_LIMIT
TEST(ini_file, num_overflow_returns_limit) {
    std::string content =
        "[s]\n"
        "big = 99999999999999999999\n"
        "junk = abc\n"
        "good = 42\n";
    temp_file t("/tmp/lbini_");
    t.write(content.data(), content.size());

    ini_reader r;
    ASSERT_EQ(r.open(t.path()), 0);

    int32 iv = 0;
    int64 lv = 0;
    EXPECT_EQ(r.read("s", "big", iv), LBERR_OBJ_NUM_LIMIT);
    EXPECT_EQ(r.read("s", "big", lv), LBERR_OBJ_NUM_LIMIT);
    EXPECT_EQ(r.read("s", "junk", iv), LBERR_OBJ_NUM_LIMIT);
    EXPECT_EQ(r.read("s", "good", iv), 0);
    EXPECT_EQ(iv, 42);
}

// 重名节 → 跳过节头、后续键值合并进首个同名节（ini_file.cpp 有设计说明）
TEST(ini_file, duplicate_section_merges_keys) {
    std::string content =
        "[dup]\n"
        "k = 1\n"
        "[dup]\n"
        "k2 = 2\n";
    temp_file t("/tmp/lbini_");
    t.write(content.data(), content.size());

    ini_reader r;
    int32 ret = r.open(t.path());
    EXPECT_EQ(ret, 0);
    int32 iv = 0;
    EXPECT_EQ(r.read("dup", "k", iv), 0);   // 首节键保留
    EXPECT_EQ(iv, 1);
    EXPECT_EQ(r.read("dup", "k2", iv), 0);  // 重复节的键合并进首节
    EXPECT_EQ(iv, 2);
}

// 末行无 \n 仍可解析
TEST(ini_file, no_trailing_newline_ok) {
    std::string content = "[s]\nk=v";
    temp_file t("/tmp/lbini_");
    t.write(content.data(), content.size());

    ini_reader r;
    ASSERT_EQ(r.open(t.path()), 0);
    char buf[16] = {0};
    EXPECT_EQ(r.read("s", "k", buf, sizeof(buf)), 0);
    EXPECT_STREQ(buf, "v");
}