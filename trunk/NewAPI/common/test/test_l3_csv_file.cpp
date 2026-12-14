// test_l3_csv_file.cpp —— L3 CSV 文件读写 单元测试
//
// 测试目标: 验证 csv_file.h 的 CSV 解析（reader）与追加写（writer）。
//   - reader：parse_line() 一次解析一行（返 1，EOF 返 0），按列名读 int32/int64/
//     double/string，缺列返 LBERR_OBJ_NOT_HAVE
//   - writer：64KB 行缓冲，写满自动 flush；write_line() 自动追加 \n；EOF 处
//     自动补 \n；多线程并发写（writer 内部有锁）
// 测试场景覆盖:
//   1. reader_parse_one_line —— 解析第一行 Alice/30/5000.5
//   2. reader_parse_until_eof —— 逐行读完三行
//   3. reader_eof_returns_zero —— parse_line 返 0 表示 EOF
//   4. reader_missing_column —— 读 nonexistent 列返 LBERR_OBJ_NOT_HAVE
//   5. reader_no_trailing_newline —— 末行无 \n 仍能解析
//   6. writer_basic_round_trip —— writer 写 3 行，reader 读出（首行作表头）
//   7. writer_adds_newline_when_missing —— 末尾自动追加 \n
//   8. writer_multi_threaded —— 8 线程各 10 行并发写，文件 \n 总数 == 80
// 测试类型: 正常路径 / 边界条件 / 并发压力
//
#include "lbtest.h"
#include "csv_file.h"
#include "comm_errno.h"
#include "temp_file.h"
#include "barrier.h"

#include <cstring>
#include <cstdio>
#include <thread>
#include <vector>

using namespace lb_common;

static const std::string kSampleCsv =
    "name,age,salary\n"
    "Alice,30,5000.5\n"
    "Bob,25,3000.0\n"
    "Carol,40,7500.75\n";

TEST(csv_file, reader_parse_one_line) {
    temp_file t("/tmp/lbcsv_");
    t.write(kSampleCsv.data(), kSampleCsv.size());
    csv_reader r;
    ASSERT_EQ(r.open(t.path()), 0);

    int32 ret = r.parse_line();
    EXPECT_EQ(ret, 1);

    char name[32] = {0};
    int32 age = 0;
    double salary = 0.0;
    EXPECT_EQ(r.read("name", name, sizeof(name)), 0);
    EXPECT_STREQ(name, "Alice");
    EXPECT_EQ(r.read("age", age), 0);
    EXPECT_EQ(age, 30);
    EXPECT_EQ(r.read("salary", salary), 0);
    EXPECT_TRUE(salary > 5000.4 && salary < 5000.6);
}

TEST(csv_file, reader_parse_until_eof) {
    temp_file t("/tmp/lbcsv_");
    t.write(kSampleCsv.data(), kSampleCsv.size());
    csv_reader r;
    ASSERT_EQ(r.open(t.path()), 0);

    int count = 0;
    while (r.parse_line() == 1) {
        char name[32] = {0};
        r.read("name", name, sizeof(name));
        if (count == 0) EXPECT_STREQ(name, "Alice");
        if (count == 1) EXPECT_STREQ(name, "Bob");
        if (count == 2) EXPECT_STREQ(name, "Carol");
        count++;
    }
    EXPECT_EQ(count, 3);
}

TEST(csv_file, reader_eof_returns_zero) {
    temp_file t("/tmp/lbcsv_");
    t.write(kSampleCsv.data(), kSampleCsv.size());
    csv_reader r;
    ASSERT_EQ(r.open(t.path()), 0);
    while (r.parse_line() == 1) { /* drain */ }
    int32 ret = r.parse_line();
    EXPECT_EQ(ret, 0);
}

TEST(csv_file, reader_missing_column) {
    temp_file t("/tmp/lbcsv_");
    t.write(kSampleCsv.data(), kSampleCsv.size());
    csv_reader r;
    ASSERT_EQ(r.open(t.path()), 0);
    ASSERT_EQ(r.parse_line(), 1);

    int32 v = 0;
    EXPECT_EQ(r.read("nonexist", v), LBERR_OBJ_NOT_HAVE);
}

TEST(csv_file, reader_no_trailing_newline) {
    std::string content = "a,b\n1,2\n3,4";
    temp_file t("/tmp/lbcsv_");
    t.write(content.data(), content.size());

    csv_reader r;
    ASSERT_EQ(r.open(t.path()), 0);
    ASSERT_EQ(r.parse_line(), 1);
    int32 a = 0, b = 0;
    EXPECT_EQ(r.read("a", a), 0);
    EXPECT_EQ(r.read("b", b), 0);
    EXPECT_EQ(a, 1);
    EXPECT_EQ(b, 2);

    ASSERT_EQ(r.parse_line(), 1);
    EXPECT_EQ(r.read("a", a), 0);
    EXPECT_EQ(r.read("b", b), 0);
    EXPECT_EQ(a, 3);
    EXPECT_EQ(b, 4);
}

TEST(csv_file, writer_basic_round_trip) {
    temp_file t("/tmp/lbcsv_");

    {
        csv_writer w;
        ASSERT_EQ(w.open(t.path(), 0), 0);
        char line1[64];
        int32 n1 = std::snprintf(line1, sizeof(line1), "a,b,c");
        EXPECT_EQ(w.write_line(line1, n1), 0);
        char line2[64];
        int32 n2 = std::snprintf(line2, sizeof(line2), "1,2,3");
        EXPECT_EQ(w.write_line(line2, n2), 0);
        char line3[64];
        int32 n3 = std::snprintf(line3, sizeof(line3), "x,y,z");
        EXPECT_EQ(w.write_line(line3, n3), 0);
    }

    csv_reader r;
    ASSERT_EQ(r.open(t.path()), 0);
    int row = 0;
    while (r.parse_line() == 1) {
        char a[16] = {0}, b[16] = {0}, c[16] = {0};
        r.read("a", a, sizeof(a));
        r.read("b", b, sizeof(b));
        r.read("c", c, sizeof(c));
        if (row == 0) { EXPECT_STREQ(a, "1"); EXPECT_STREQ(b, "2"); EXPECT_STREQ(c, "3"); }
        if (row == 1) { EXPECT_STREQ(a, "x"); EXPECT_STREQ(b, "y"); EXPECT_STREQ(c, "z"); }
        row++;
    }
    EXPECT_EQ(row, 2);
}

TEST(csv_file, writer_adds_newline_when_missing) {
    temp_file t("/tmp/lbcsv_");
    csv_writer w;
    ASSERT_EQ(w.open(t.path(), 0), 0);
    char line[16];
    int32 n = std::snprintf(line, sizeof(line), "no_newline");
    EXPECT_EQ(w.write_line(line, n), 0);
    w.close();

    FILE* fp = std::fopen(t.path(), "rb");
    ASSERT_NOT_NULL(fp);
    char buf[64] = {0};
    size_t got = std::fread(buf, 1, sizeof(buf) - 1, fp);
    std::fclose(fp);
    EXPECT_GT((int)got, 10);
    EXPECT_EQ(buf[got - 1], '\n');
}

TEST(csv_file, writer_multi_threaded) {
    temp_file t("/tmp/lbcsv_");
    csv_writer w;
    ASSERT_EQ(w.open(t.path(), 0), 0);

    constexpr int NTHR = 8;
    constexpr int NPER = 10;
    thread_barrier bar(NTHR);
    // 用 std::thread + 手动 join，避免 join_thread 析构顺序与 barrier 时序冲突
    std::vector<std::thread> threads;
    threads.reserve(NTHR);
    for (int i = 0; i < NTHR; ++i) {
        // i 按值捕获：引用捕获会在主线程循环结束后（i==NTHR）才被线程读取，
        // 所有线程标签都变成 thr=8，且形式上是数据竞争
        threads.emplace_back([&, i] {
            bar.wait();
            for (int j = 0; j < NPER; ++j) {
                char buf[64];
                int n = std::snprintf(buf, sizeof(buf), "thr=%d,row=%d", i, j);
                w.write_line(buf, n);
            }
        });
    }
    for (auto& th : threads) th.join();
    w.close();

    FILE* fp = std::fopen(t.path(), "rb");
    ASSERT_NOT_NULL(fp);
    int lines = 0;
    int ch;
    while ((ch = std::fgetc(fp)) != EOF) {
        if (ch == '\n') lines++;
    }
    std::fclose(fp);
    EXPECT_EQ(lines, NTHR * NPER);
}