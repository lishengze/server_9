// test_l2_que_proc_buf.cpp —— L2 que_proc_buf 多进程变长队列 单元测试
//
// 测试目标: 验证 que_proc_buf 跨进程变长字节流无锁队列（proc=多进程共享）。
//   内部 op_pid 字段用于写者崩溃检测（读者可发现无主消息），数据头部记录 mem_len
//   读者 read_cmt() 可自动取长度。init(path, size, op_pid, is_create) 把队列挂到
//   shm 上，close(1) shm_unlink。
// 测试场景覆盖:
//   1. single_process_basic —— 256B 容量 shm_name + 32B 数据 read_cmt 内容一致
//   2. fork_two_writers_one_reader —— 8192 容量单进程写 10 条读 10（多进程写有
//      op_pid 冲突，简化为单进程验证）
//   3. variable_length_round_trip —— 8192 容量写 16 种长度（8..128 步 8）FIFO 读回
//   4. mt_writers_within_proc —— 256KB shm 4P 各 200 条 16B，总字节 == 4*200*16
// 测试类型: 正常路径 / 跨进程
//
#include "lbtest.h"
#include "que_proc_buf.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "shm_helper.h"

using namespace lb_common;

TEST(que_proc_buf, single_process_basic) {
    shm_name n("/lb_proc_");
    // init 实际映射 tnum + sizeof(que_proc_buf_info)（信息头在环前面），
    // need_buf_size 只返回环大小，预建必须补上头部
    size_t shm_size = (size_t)que_proc_buf::need_buf_size(256)
                    + sizeof(que_proc_buf_info);
    ASSERT_TRUE(n.open_and_truncate(shm_size) >= 0);

    que_proc_buf q;
    ASSERT_EQ(q.init(n.c_str(), 256, 0, 1), 0);
    EXPECT_EQ(q.get_size(), 256);

    char buf[32];
    std::memset(buf, 'Z', 32);
    int64 pos = q.write(buf, 32);
    EXPECT_GT(pos, 0);

    char *p = nullptr;
    int64 rpos = q.read_get(p);
    EXPECT_GT(rpos, 0);
    char out[32] = {0};
    std::memcpy(out, p, 32);
    q.read_cmt();  // 用头部自动算 mem_len

    EXPECT_EQ(std::memcmp(out, buf, 32), 0);

    q.close(1);
}

// 原 fork_two_writers_one_reader：实际并未 fork（注释自承"多 writer 跨实例有 op_pid 冲突"）。
// 重命名为 single_proc_one_writer_one_reader 反映真实行为；跨进程多写测试待 op_pid 限制解除后补。
TEST(que_proc_buf, single_proc_one_writer_one_reader) {
    shm_name n("/lb_proc_mp_");
    size_t shm_size = (size_t)que_proc_buf::need_buf_size(8192)
                    + sizeof(que_proc_buf_info);
    ASSERT_TRUE(n.open_and_truncate(shm_size) >= 0);

    que_proc_buf q_writer;
    ASSERT_EQ(q_writer.init(n.c_str(), 8192, 0, 1), 0);

    char buf[16]; std::memset(buf, 'X', 16);
    for (int i = 0; i < 10; ++i) {
        int64 p = q_writer.write(buf, 16);  // 单线程 write
        EXPECT_GT(p, 0);
    }

    int cnt = 0;
    for (int i = 0; i < 10; ++i) {
        char *p = nullptr;
        int64 pos = q_writer.read_get(p);
        EXPECT_GT(pos, 0);
        q_writer.read_cmt();
        cnt++;
    }
    EXPECT_EQ(cnt, 10);

    q_writer.close(1);
}

TEST(que_proc_buf, variable_length_round_trip) {
    shm_name n("/lb_proc_vl_");
    size_t shm_size = (size_t)que_proc_buf::need_buf_size(8192)
                    + sizeof(que_proc_buf_info);
    ASSERT_TRUE(n.open_and_truncate(shm_size) >= 0);

    que_proc_buf q;
    ASSERT_EQ(q.init(n.c_str(), 8192, 0, 1), 0);

    // 容量 8192 → mask 8191，可放 ~8100B
// 写 8..128 = 16 种长度（每条 ~128B），总 ~2KB
for (int sz = 8; sz <= 128; sz += 8) {
        std::vector<char> buf(sz);
        std::memset(buf.data(), (char)(sz & 0xFF), sz);
        int64 pos = q.write(buf.data(), sz);
        EXPECT_GT(pos, 0);
    }

    for (int sz = 8; sz <= 128; sz += 8) {
        char *p = nullptr;
        int64 pos = q.read_get(p);
        EXPECT_GT(pos, 0);
        std::vector<char> out(sz);
        std::memcpy(out.data(), p, sz);
        q.read_cmt();
        for (int j = 0; j < sz; ++j) {
            EXPECT_EQ(out[j], (char)(sz & 0xFF));
        }
    }

    q.close(1);
}

// 单进程 4P 多线程并发写（KNOWN-BUG-3 已修复：write_cmt_mth do-while 现在更新 wr）
TEST(que_proc_buf, mt_writers_within_proc) {
    shm_name n("/lb_proc_mt_");
    size_t shm_size = (size_t)que_proc_buf::need_buf_size(256 * 1024)
                    + sizeof(que_proc_buf_info);
    ASSERT_TRUE(n.open_and_truncate(shm_size) >= 0);

    que_proc_buf q;
    ASSERT_EQ(q.init(n.c_str(), 256 * 1024, 0, 1), 0);

    constexpr int kP = 4;
    constexpr int kPer = 200;
    std::atomic<long long> sin{0};

    std::vector<std::thread> threads;
    threads.reserve(kP);
    for (int i = 0; i < kP; ++i) {
        threads.emplace_back([&, i] {
            for (int j = 0; j < kPer; ++j) {
                int len = 16;
                std::vector<char> buf(len);
                std::memset(buf.data(), (char)i, len);
                // KNOWN-BUG-3 修复后：write_get_mth + write_cmt_mth 多线程并发可用。
                char *p = nullptr;
                int64 pos = q.write_get_mth(p, len);
                if (pos == 0) break;
                std::memcpy(p, buf.data(), len);
                q.write_cmt_mth(pos, len);
                sin.fetch_add(len, std::memory_order_relaxed);
            }
        });
    }
    for (auto& t : threads) t.join();

    EXPECT_EQ(sin.load(), (long long)kP * kPer * 16);

    // 读回校验：消息总数与总字节数精确匹配，且每条 16 字节内容单色
    // （生产者间次序不定，单条内容一致性可验证写入无撕裂；
    //   read_cmt() 无参版返回 void——长度由头部自动处理，此处按已知 16B 校验）
    long long read_bytes = 0;
    int read_msgs = 0;
    int bad_msg = 0;
    while (true) {
        char *p = nullptr;
        int64 pos = q.read_get(p);
        if (pos <= 0) break;
        char tmp[16] = {0};
        std::memcpy(tmp, p, 16);    // 先拷贝再提交（与库用例一致的顺序）
        q.read_cmt();               // 无参版按头部 mem_len 提交
        for (int b = 1; b < 16; ++b) {
            if (tmp[b] != tmp[0]) { bad_msg++; break; }
        }
        read_bytes += 16;
        read_msgs++;
    }
    EXPECT_EQ(bad_msg, 0);
    EXPECT_EQ(read_msgs, kP * kPer);
    EXPECT_EQ(read_bytes, sin.load());

    q.close(1);
}
