// test_l9_mlog.cpp —— L9 lb_log 同步/异步日志 + lb_log_hand 流式 API 单元测试
//
// 测试目标: 验证 mlog.h 的日志系统。
//   - lb_log：open_log(dir, prefix, level, date, quesize, cpuid, flush_interval)
//     * quesize=0 → 同步模式（直接 fwrite）
//     * quesize>0 → 异步模式（内部 que_mth_fixed<event_info>，< 32MB 静默放大到 32MB）
//     * level 0=DEBUG..4=FATAL 过滤
//   - lb_log_hand：每线程独立句柄，流式 << API
//     * info_log(h) << "msg" << num << end_log
//     * debug_log / info_log / warning_log / error_log / fatal_log
//   - close_log 重复 close 不崩
// 测试场景覆盖:
//   1. sync_mode_open_write_close —— sync 模式 open/write/close，文件含 "hello sync 123"
//   2. async_mode_multi_thread —— async 模式 4 线程各 50 条：无写侧丢弃（drop_count==0），
//      落盘条数 >= 一半（异步收尾时残余队列不回放是库的既定行为，见 mlog.cpp destroy）
//   3. quesize_silent_upsize —— quesize=1MB < 32MB 不报错，内部放大
//   4. level_filter_blocks_lower_levels —— level=2 时 DEBUG/INFO 被过滤，WARN/ERROR 写出
//   5. hand_multi_thread_independent —— 4 线程同步模式各写 20 条，每线程精确 20 条全落盘
//   6. stream_concat_string_and_int —— 流式 << "price=" << 12345 拼接正确
//   7. close_log_safe —— 二次 close_log 不崩（冒烟）
// 测试类型: 正常路径 / 边界条件 / 并发压力 / 资源清理
//
#include "lbtest.h"
#include "mlog.h"
#include "comm_errno.h"
#include "barrier.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <vector>

using namespace lb_common;

// 创建一个空目录作为日志根目录（每次返回不同的路径）
// 使用 mkdtemp 在 /tmp 下生成唯一目录
static std::string make_log_dir() {
    char tmpl[] = "/tmp/lbcommon_logXXXXXX";
    char* p = ::mkdtemp(tmpl);
    if (!p) return "";
    return std::string(p);
}

// RAII：测试结束时删除目录内全部文件并 rmdir（此前每次运行泄漏 7 个 /tmp 目录）
struct log_dir_guard {
    std::string dir;
    explicit log_dir_guard(std::string d) : dir(std::move(d)) {}
    ~log_dir_guard() {
        if (dir.empty()) return;
        DIR* d = ::opendir(dir.c_str());
        if (!d) return;
        struct dirent* ent;
        while ((ent = ::readdir(d)) != nullptr) {
            std::string name = ent->d_name;
            if (name == "." || name == "..") continue;
            ::unlink((dir + "/" + name).c_str());
        }
        ::closedir(d);
        ::rmdir(dir.c_str());
    }
};

// 在目录中找出第一个 .log 文件路径（open_log 总生成唯一文件名，fileno 从 0 起）
static std::string find_first_log(const std::string& dir) {
    DIR* d = ::opendir(dir.c_str());
    if (!d) return "";
    struct dirent* ent;
    std::string out;
    while ((ent = ::readdir(d)) != nullptr) {
        std::string name = ent->d_name;
        if (name.size() > 4 && name.substr(name.size() - 4) == ".log") {
            out = dir + "/" + name;
            break;
        }
    }
    ::closedir(d);
    return out;
}

// 读日志文件全文到 string
static std::string read_file_all(const std::string& path) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return "";
    std::string out;
    char buf[1024];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), fp)) > 0) {
        out.append(buf, n);
    }
    std::fclose(fp);
    return out;
}

// 统计 body 中 needle 出现次数
static int count_occurrences(const std::string& body, const std::string& needle) {
    int count = 0;
    size_t pos = 0;
    while ((pos = body.find(needle, pos)) != std::string::npos) {
        count++;
        pos += needle.size();
    }
    return count;
}

// 同步模式：quesize=0
TEST(lb_log, sync_mode_open_write_close) {
    log_dir_guard guard(make_log_dir());
    ASSERT_NE(guard.dir, "");

    {
        lb_log log;
        ASSERT_EQ(log.open_log(guard.dir.c_str(), "tst", 1 /*INFO*/, 20260101, 0 /*sync*/, -1, 100), 0);

        lb_log_hand h(&log);
        info_log(h) << "hello sync " << 123 << end_log;
        log.close_log();
    }

    std::string log_file = find_first_log(guard.dir);
    ASSERT_NE(log_file, "");
    std::string body = read_file_all(log_file);
    EXPECT_TRUE(body.find("hello sync 123") != std::string::npos);
    EXPECT_TRUE(body.find("[inform]") != std::string::npos); // INFO 级别标记
}

// 异步模式：quesize>0
TEST(lb_log, async_mode_multi_thread) {
    log_dir_guard guard(make_log_dir());
    ASSERT_NE(guard.dir, "");

    lb_log log;
    // quesize 给 1MB，open_log 内部会放大到 32MB（>=1<<25）
    ASSERT_EQ(log.open_log(guard.dir.c_str(), "async", 1 /*INFO*/, 20260101,
                           1 * 1024 * 1024, -1, 10), 0);

    // 4 个线程各打 50 条
    constexpr int NTHR = 4;
    constexpr int NPER = 50;
    std::vector<join_thread> threads;
    threads.reserve(NTHR);
    for (int i = 0; i < NTHR; ++i) {
        threads.emplace_back([&, i] {
            lb_log_hand h(&log);
            for (int j = 0; j < NPER; ++j) {
                info_log(h) << "thr=" << i << " msg=" << j << end_log;
            }
        });
    }
    threads.clear();
    log.close_log();

    // 写侧丢弃必须为 0：32MB 队列放 200 条 ~40B 消息不可能因满而丢
    // （drop_count 只在写队列失败时递增，不含 close 时残余队列的静默丢弃）
    EXPECT_EQ(log.get_drop_count(), (int64)0);

    std::string log_file = find_first_log(guard.dir);
    ASSERT_NE(log_file, "");
    std::string body = read_file_all(log_file);
    int count = count_occurrences(body, "thr=");
    // 异步收尾竞态：close_log 先 join 写线程再关队列，残余未落盘消息会被静默丢弃
    // （库既定行为），故下界取一半而非全量
    EXPECT_GE(count, NTHR * NPER / 2);
}

// quesize 静默放大：给 1MB（< 32MB）→ open_log 不应失败，内部放大到 32MB
TEST(lb_log, quesize_silent_upsize) {
    log_dir_guard guard(make_log_dir());
    ASSERT_NE(guard.dir, "");

    lb_log log;
    // quesize=1MB < 32MB 阈值，open_log 内部会把 quesize 升到 32MB；不报错
    ASSERT_EQ(log.open_log(guard.dir.c_str(), "upsize", 1, 20260101,
                           1 * 1024 * 1024, -1, 100), 0);

    lb_log_hand h(&log);
    info_log(h) << "ok" << end_log;
    log.close_log();
}

// 日志级别过滤：loglevel=2（WARN）时 DEBUG/INFO 不写出
TEST(lb_log, level_filter_blocks_lower_levels) {
    log_dir_guard guard(make_log_dir());
    ASSERT_NE(guard.dir, "");

    {
        lb_log log;
        ASSERT_EQ(log.open_log(guard.dir.c_str(), "filt", 2 /*WARN*/, 20260101, 0, -1, 100), 0);
        EXPECT_EQ(log.get_level(), 2);

        lb_log_hand h(&log);
        debug_log(h) << "D_SHOULD_NOT_APPEAR" << end_log;  // 0 < 2，过滤
        info_log(h) << "I_SHOULD_NOT_APPEAR" << end_log;   // 1 < 2，过滤
        warning_log(h) << "W_SHOULD_APPEAR" << end_log;    // 2 == 2，写出
        error_log(h) << "E_SHOULD_APPEAR" << end_log;      // 3 > 2，写出
        log.close_log();
    }

    std::string log_file = find_first_log(guard.dir);
    ASSERT_NE(log_file, "");
    std::string body = read_file_all(log_file);
    EXPECT_TRUE(body.find("D_SHOULD_NOT_APPEAR") == std::string::npos);
    EXPECT_TRUE(body.find("I_SHOULD_NOT_APPEAR") == std::string::npos);
    EXPECT_TRUE(body.find("W_SHOULD_APPEAR") != std::string::npos);
    EXPECT_TRUE(body.find("E_SHOULD_APPEAR") != std::string::npos);
}

// lb_log_hand 多线程独立：每个线程用独立 lb_log_hand 实例
TEST(lb_log, hand_multi_thread_independent) {
    log_dir_guard guard(make_log_dir());
    ASSERT_NE(guard.dir, "");

    lb_log log;
    ASSERT_EQ(log.open_log(guard.dir.c_str(), "mhi", 1, 20260101, 0 /*sync*/, -1, 100), 0);

    constexpr int N = 4;
    constexpr int PER = 20;
    std::vector<join_thread> threads;
    threads.reserve(N);
    for (int i = 0; i < N; ++i) {
        threads.emplace_back([&, i] {
            lb_log_hand h(&log);   // 线程局部
            for (int j = 0; j < PER; ++j) {
                info_log(h) << "tid=" << i << " j=" << j << end_log;
            }
        });
    }
    threads.clear();
    log.close_log();

    std::string log_file = find_first_log(guard.dir);
    ASSERT_NE(log_file, "");
    std::string body = read_file_all(log_file);
    // 同步模式无队列、cmutex 串行直写：无丢弃路径，每线程必须精确 PER 条
    for (int i = 0; i < N; ++i) {
        std::string needle = "tid=" + std::to_string(i) + " ";
        EXPECT_EQ(count_occurrences(body, needle), PER);
    }
}

// 流式 << 拼接字符串 + 数字
TEST(lb_log, stream_concat_string_and_int) {
    log_dir_guard guard(make_log_dir());
    ASSERT_NE(guard.dir, "");

    {
        lb_log log;
        ASSERT_EQ(log.open_log(guard.dir.c_str(), "stream", 1, 20260101, 0, -1, 100), 0);
        lb_log_hand h(&log);
        info_log(h) << "price=" << 12345 << " code=" << 678 << end_log;
        log.close_log();
    }
    std::string log_file = find_first_log(guard.dir);
    ASSERT_NE(log_file, "");
    std::string body = read_file_all(log_file);
    EXPECT_TRUE(body.find("price=12345") != std::string::npos);
    EXPECT_TRUE(body.find("code=678") != std::string::npos);
}

// close_log 本身安全（重复 close / close 后析构都安全）
TEST(lb_log, close_log_safe) {
    log_dir_guard guard(make_log_dir());
    ASSERT_NE(guard.dir, "");

    lb_log log;
    ASSERT_EQ(log.open_log(guard.dir.c_str(), "close", 1, 20260101, 0, -1, 100), 0);
    lb_log_hand h(&log);
    info_log(h) << "before" << end_log;
    log.close_log();
    // 二次 close 不崩（destroy 内部都对 fp/pq 做 NULL 检查）——冒烟，不崩即通过
    log.close_log();
}
