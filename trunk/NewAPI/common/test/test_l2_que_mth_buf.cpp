// test_l2_que_mth_buf.cpp —— L2 que_mth_buf 多线程变长无锁队列 单元测试
//
// 测试目标: 验证 que_mth_buf 多生产者/单消费者变长字节流无锁队列。
//   - init(que_size, align_byte=0) 容量向上对齐 2^k；**不存储数据长度**，
//     读者必须自备长度知识（协议编解码），read_cmt(len) 由读者传回
//   - write_mth(buf, len) / write(buf, len) / read_get(p) / read_cmt(len)
//   - 契约：pop 式 read_get(p)+read_cmt(len) 读侧仅单线程安全，
//     多线程并发读会重复消费/跳条（多读者需改用 read_get(p,pos)+read_cmt_mth
//     的各自游标模式，语义为广播而非竞争消费——不在本文件覆盖）
// 测试场景覆盖:
//   1. single_thread_basic —— 单线程写读 16B 内容一致
//   2. variable_length —— 长度 1..64 步长 8 共 8 种长度，FIFO 顺序读取正确
//   3. wrap_around_with_variable_len —— 256 容量写 20 条 8B，读 12 后写 64B 触发回绕
//   4. mt_multi_writer —— 4P 各 500 条 32B，总字节数 == 4*500*32
//   5. mt_single_reader_drains_all —— 写 1000 条带序号 8B，单读线程精确 1000 条 FIFO
//   6. mt_mixed —— 4P + 1C 各 2000 条 16B，sin == sout 精确无丢无重
//   7. mt_no_deadlock —— 限时 300ms 退出验证不死锁
// 测试类型: 正常路径 / 并发压力
//
#include "lbtest.h"
#include "que_mth_buf.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

using namespace lb_common;

TEST(que_mth_buf, single_thread_basic) {
    que_mth_buf q;
    ASSERT_EQ(q.init(256), 0);

    char buf[16];
    std::memset(buf, 'A', 16);
    int64 pos = q.write(buf, 16);
    EXPECT_GT(pos, 0);

    char *p = nullptr;
    int64 rpos = q.read_get(p);
    EXPECT_GT(rpos, 0);
    char out[16] = {0};
    std::memcpy(out, p, 16);
    q.read_cmt(16);

    EXPECT_EQ(std::memcmp(out, buf, 16), 0);
    q.close();
}

TEST(que_mth_buf, variable_length) {
    que_mth_buf q;
    ASSERT_EQ(q.init(1024), 0);

    for (int sz = 1; sz <= 64; sz += 8) {
        std::vector<char> buf(sz);
        std::memset(buf.data(), 'X', sz);
        int64 pos = q.write(buf.data(), sz);
        EXPECT_GT(pos, 0);
    }

    for (int sz = 1; sz <= 64; sz += 8) {
        char *p = nullptr;
        int64 rpos = q.read_get(p);
        EXPECT_GT(rpos, 0);
        std::vector<char> out(sz);
        std::memcpy(out.data(), p, sz);
        q.read_cmt(sz);
        for (int j = 0; j < sz; ++j) {
            EXPECT_EQ(out[j], 'X');
        }
    }
    q.close();
}

TEST(que_mth_buf, wrap_around_with_variable_len) {
    // 容量 256 → mask=255，可用 191B（去掉 CACHE_ALIGN_SIZE 头部 64）
    que_mth_buf q;
    ASSERT_EQ(q.init(256, 8), 0);

    // 写多条小数据填满大部分
    char data[8];
    std::memset(data, 1, 8);
    for (int i = 0; i < 20; ++i) {  // 20 * 8 = 160B
        int64 p = q.write(data, 8);
        EXPECT_GT(p, 0);
    }

    // 读完 12 条释放 96B
    char *p = nullptr;
    for (int i = 0; i < 12; ++i) {
        int64 rpos = q.read_get(p);
        EXPECT_GT(rpos, 0);
        q.read_cmt(8);
    }

    // 此时 wrpos 接近 mask，写一条大块触发环形回绕
    char big[64];
    std::memset(big, 2, 64);
    int64 wp = q.write(big, 64);
    EXPECT_GT(wp, 0);

    // 读完剩余 8 条 8B（已读 12 条，剩 8 条 = 20-12）
    int cnt = 0;
    for (int i = 0; i < 8; ++i) {
        char *rp = nullptr;
        int64 rpos = q.read_get(rp);
        EXPECT_GT(rpos, 0);
        q.read_cmt(8);
        cnt++;
    }
    EXPECT_EQ(cnt, 8);

    // 读大块
    int64 rpos = q.read_get(p);
    EXPECT_GT(rpos, 0);
    char out[64] = {0};
    std::memcpy(out, p, 64);
    q.read_cmt(64);
    EXPECT_EQ(std::memcmp(out, big, 64), 0);

    q.close();
}

// 4 个生产者写不同长度
TEST(que_mth_buf, mt_multi_writer) {
    // 容量 4MB 远大于总写入，避免 retry spin
    que_mth_buf q;
    ASSERT_EQ(q.init(4 * 1024 * 1024, 8), 0);

    constexpr int kP = 4;
    constexpr int kPer = 500;
    std::atomic<long long> total_bytes{0};

    std::vector<std::thread> threads;
    threads.reserve(kP);
    for (int i = 0; i < kP; ++i) {
        threads.emplace_back([&, i] {
            for (int j = 0; j < kPer; ++j) {
                int len = 32;
                std::vector<char> buf(len);
                std::memset(buf.data(), (char)('A' + i), len);
                int64 pos = q.write_mth(buf.data(), len);
                if (pos == 0) break;  // 容量足够不应满
                total_bytes.fetch_add(len, std::memory_order_relaxed);
            }
        });
    }
    for (auto& t : threads) t.join();

    EXPECT_EQ(total_bytes.load(), (long long)kP * kPer * 32);
    q.close();
}

// 单读线程排空：带序号数据验证精确 FIFO（原 mt_multi_reader 用 4 线程并发调
// pop 式 read_get——读侧非线程安全，重复消费/跳条被同质数据 'R' 掩盖）
TEST(que_mth_buf, mt_single_reader_drains_all) {
    que_mth_buf q;
    ASSERT_EQ(q.init(16 * 1024, 8), 0);

    // 主线程写 1000 条 8B：内容 = 递增序号
    for (int i = 0; i < 1000; ++i) {
        int64 v = i;
        int64 pos = q.write((const char *)&v, 8);
        EXPECT_GT(pos, 0);
    }

    std::atomic<int> consumed{0};
    std::atomic<int> order_err{0};

    std::thread reader([&] {
        for (int expect = 0; expect < 1000; ++expect) {
            char *p = nullptr;
            int64 pos = 0;
            // 有限自旋：5s 上限防回归时挂死整套测试
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while ((pos = q.read_get(p)) == 0) {
                if (std::chrono::steady_clock::now() > deadline) return;
                std::this_thread::yield();
            }
            int64 v = 0;
            std::memcpy(&v, p, 8);
            if (v != expect) order_err.fetch_add(1);
            q.read_cmt(8);
            consumed.fetch_add(1, std::memory_order_relaxed);
        }
    });
    reader.join();

    EXPECT_EQ(consumed.load(), 1000);
    EXPECT_EQ(order_err.load(), 0);
    q.close();
}

// 4P + 1C 混合：多写 + 单读是该类支持的并发形态，字节数必须精确相等
TEST(que_mth_buf, mt_mixed) {
    que_mth_buf q;
    ASSERT_EQ(q.init(64 * 1024, 8), 0);

    constexpr int kP = 4;
    constexpr int kPer = 2000;
    std::atomic<long long> sin{0};
    std::atomic<long long> sout{0};

    std::vector<std::thread> producers;
    producers.reserve(kP);
    for (int i = 0; i < kP; ++i) {
        producers.emplace_back([&, i] {
            for (int j = 0; j < kPer; ++j) {
                int len = 16;
                std::vector<char> buf(len);
                std::memset(buf.data(), (char)i, len);
                int64 pos = q.write_mth(buf.data(), len);
                // 队列满时返回 0 — 用循环重试而不是断言失败（5s 上限防挂死）
                auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                while (pos == 0) {
                    if (std::chrono::steady_clock::now() > deadline) return;
                    std::this_thread::yield();
                    pos = q.write_mth(buf.data(), len);
                }
                sin.fetch_add(len, std::memory_order_relaxed);
            }
        });
    }

    // 单消费者：读满 kP*kPer 条后退出（5s 上限防挂死）
    std::thread consumer([&] {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (sout.load(std::memory_order_relaxed) < (long long)kP * kPer * 16) {
            char *p = nullptr;
            int64 pos = q.read_get(p);
            if (pos > 0) {
                sout.fetch_add(16, std::memory_order_relaxed);
                q.read_cmt(16);
            } else {
                if (std::chrono::steady_clock::now() > deadline) return;
                std::this_thread::yield();
            }
        }
    });
    consumer.join();
    for (auto& t : producers) t.join();

    // 消费者读满或超时退出、生产者全部 join 后：字节数必须精确相等
    EXPECT_EQ(sin.load(), (long long)kP * kPer * 16);
    EXPECT_EQ(sout.load(), sin.load());
    q.close();
}

// 限时退出
TEST(que_mth_buf, mt_no_deadlock) {
    que_mth_buf q;
    ASSERT_EQ(q.init(256, 8), 0);

    std::atomic<bool> stop{false};

    std::thread p([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            char buf[8];
            std::memset(buf, 1, 8);
            int64 pos = q.write_mth(buf, 8);
            if (pos == 0) std::this_thread::yield();
        }
    });

    std::thread c([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            char *pp = nullptr;
            int64 pos = q.read_get(pp);
            if (pos > 0) q.read_cmt(8);
            else std::this_thread::yield();
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    stop.store(true, std::memory_order_relaxed);

    p.join();
    c.join();

    EXPECT_TRUE(true);  // 没死锁就算通过
    q.close();
}
