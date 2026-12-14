// test_l2_que_spw_fixed.cpp —— L2 que_spw_fixed 单进程多写 + 多进程只读 单元测试
//
// 测试目标: 验证 que_spw_fixed<T> 基于共享内存的 SPW 队列（单进程 SP=多写 +
//   多进程 W=只读）。init(path, size, op_pid, is_create) 把队列放在 shm 上，
//   单进程内多线程可并发写（_mth 接口），跨进程只能 attach 读。close(0) 仅
//   detach，close(1) 释放 shm；op_pid 用于崩溃检测（写者死亡时读者唤醒）。
// 测试场景覆盖:
//   1. single_process_basic —— shm_name + init is_create=1，单进程读写一致
//   2. mt_writer_in_one_process —— 64KB shm 容量 4P 各 1000 条 int 不丢
//   3. cross_process_basic —— fork 子进程写 5 条 int，父进程 attach 读出全部
// 测试类型: 正常路径 / 跨进程
// 关联 bug 修复: que_spw_fixed::close(1) 路径源码 bug（free_buf 后 reset_pos
//   访问已 NULL 的 info），测试仅验证正常读写路径
//
#include "lbtest.h"
#include "que_spw_fixed.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "shm_helper.h"

using namespace lb_common;

TEST(que_spw_fixed, single_process_basic) {
    shm_name n("/lb_spw_");
    // init 实际映射 tnum*sizeof(mt_it) + sizeof(que_spw_fixed_info)（信息头在前）
    ASSERT_TRUE(n.open_and_truncate(que_spw_fixed<int64>::need_buf_size(64)
                                    + sizeof(que_spw_fixed_info)) >= 0);

    que_spw_fixed<int64> q;
    ASSERT_EQ(q.init(n.c_str(), 64, 0, 1), 0);
    EXPECT_EQ(q.get_size(), 64);

    int64 *p = nullptr;
    int64 pos = q.write_get(p);
    EXPECT_GT(pos, 0);
    *p = 0xABCDEF;
    q.write_cmt(pos);

    int64 *rp = nullptr;
    int64 rpos = q.read_get(rp);
    EXPECT_GT(rpos, 0);
    EXPECT_EQ(*rp, 0xABCDEF);
    q.read_cmt();

    // KNOWN-BUG-1 已修复：close(1) 不再 free_buf 后调 reset_pos(info 已 NULL)。
    // 现在 close(1) 安全 — 不崩、释放资源、shm_helper 析构后 unlink。
    q.close(1);  // 现在应安全返回，不崩
}

TEST(que_spw_fixed, mt_writer_in_one_process) {
    // 容量 64KB shm 远大于 4*1000*4B=16KB 写入
    shm_name n("/lb_spw_mt_");
    ASSERT_TRUE(n.open_and_truncate(que_spw_fixed<int>::need_buf_size(64 * 1024)
                                    + sizeof(que_spw_fixed_info)) >= 0);

    que_spw_fixed<int> q;
    ASSERT_EQ(q.init(n.c_str(), 64 * 1024, 0, 1), 0);

    constexpr int kP = 4;
    constexpr int kPer = 1000;
    std::atomic<long long> sin{0};

    std::vector<std::thread> producers;
    producers.reserve(kP);
    for (int i = 0; i < kP; ++i) {
        producers.emplace_back([&, i] {
            for (int j = 0; j < kPer; ++j) {
                int v = i * kPer + j + 1;
                int *p = nullptr;
                int64 pos = q.write_get_mth(p);
                if (pos == 0) break;
                *p = v;
                q.write_cmt_mth(pos);
                sin.fetch_add(v, std::memory_order_relaxed);
            }
        });
    }
    for (auto& t : producers) t.join();

    long long sum = 0;
    int cnt = 0;
    while (true) {
        int *p = nullptr;
        int64 pos = q.read_get(p);
        if (pos == 0) break;
        sum += *p;
        q.read_cmt();
        cnt++;
    }
    EXPECT_EQ(cnt, kP * kPer);
    EXPECT_EQ(sum, sin.load());

    q.close(1);
}

// 跨进程测试：fork 后父子进程共享同一块 shm（child 是写者，parent 是读者）
TEST(que_spw_fixed, cross_process_basic) {
    shm_name n("/lb_spw_xp_");
    size_t shm_size = que_spw_fixed<int>::need_buf_size(64)
                    + sizeof(que_spw_fixed_info);
    ASSERT_TRUE(n.open_and_truncate(shm_size) >= 0);

    pid_t pid = fork();
    ASSERT_TRUE(pid >= 0);

    if (pid == 0) {
        // 子进程：写者（注意 release() 放弃 shm_name 所有权，避免子进程析构时 unlink）
        n.release();
        que_spw_fixed<int> q;
        int rc = q.init(n.c_str(), 64, 0, 1);
        if (rc != 0) _exit(2);

        int *p = nullptr;
        for (int i = 0; i < 5; ++i) {
            int64 pos = q.write_get(p);
            if (pos <= 0) _exit(3);
            *p = i + 100;
            q.write_cmt(pos);
        }

        // 不关闭 shm，让 parent 能 attach 读；父进程负责清理
        _exit(0);
    }

    // 父进程：等待子进程写完
    // 必须用 ASSERT：子进程失败退出时 info->mask 恒为 0，而库 attach 路径
    // 对 mask==0 是无超时自旋等待——EXPECT 只记录不返回会让整个测试套件挂死
    int status = 0;
    waitpid(pid, &status, 0);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);

    // attach 已存在的 shm（reader）
    que_spw_fixed<int> q;
    int rc = q.init(n.c_str(), 64, 0, 0);  // is_create=0 表示 attach
    ASSERT_EQ(rc, 0);

    int cnt = 0;
    int sum = 0;
    while (true) {
        int *p = nullptr;
        int64 pos = q.read_get(p);
        if (pos == 0) break;
        sum += *p;
        q.read_cmt();
        cnt++;
    }
    EXPECT_EQ(cnt, 5);
    EXPECT_EQ(sum, 100 + 101 + 102 + 103 + 104);

    q.close(0);  // reader 不释放；段由 shm_name RAII 析构 unlink
}
