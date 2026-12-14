// test_l4_thread_comm.cpp —— L4 线程通信（线程创建/信号屏蔽）单元测试
//
// 测试目标: 验证 thread_comm.h 的 pthread 封装。
//   - run_thread(o_tid, fn, arg) 启动 pthread，传入 f_thread_comfunc (= void*(*)(void*))
//   - wait_thread(tid) pthread_join
//   - mask_thread_signal() 屏蔽**调用线程**的信号（典型用法：业务工作线程自屏，
//     留给专用信号线程）——必须在 spawned 线程内调用，主线程调用会污染整个
//     测试进程（主线程及后续所有新建线程都继承屏蔽）
//   - install_signal_hand() 安装 SIGPIPE=IGN/SIGTERM 等处理器——全局生效，
//     测试后必须恢复，否则后续用例的 abort 不再终止进程、而是置
//     g_signal_stopctl 让所有库线程提前退出（连环假失败）
// 测试场景覆盖:
//   1. run_and_wait_simple —— run_thread + wait_thread 改外部变量为 42
//   2. mask_thread_signal_in_worker_thread —— 工作线程内 mask 生效且不污染主线程
//   3. install_signal_hand_and_restore —— handler 装上、g_signal_stopctl 未变、恢复
//   4. concurrent_32_threads_join —— 32 路 pthread 并发 wait_thread 全部 join 成功，
//      最终累加 == 32
// 测试类型: 正常路径 / 并发压力
//
#include "lbtest.h"
#include "thread_comm.h"
#include "barrier.h"

#include <cstring>
#include <csignal>
#include <atomic>
#include <vector>

using namespace lb_common;

// 简单的线程入口：设置 arg 指向的 int 为 42，返回 NULL
static void* simple_thread_func(void* arg) {
    int* p = static_cast<int*>(arg);
    *p = 42;
    return NULL;
}

// 计数 trampoline
static void* incr_trampoline(void* arg) {
    static_cast<std::atomic<int>*>(arg)->fetch_add(1, std::memory_order_acq_rel);
    return NULL;
}

TEST(thread_comm, run_and_wait_simple) {
    int x = 0;
    pthread_t tid = 0;
    int32 ret = run_thread(tid, simple_thread_func, &x);
    EXPECT_EQ(ret, 0);
    EXPECT_NE((unsigned long)tid, (unsigned long)0);
    wait_thread(tid);
    EXPECT_EQ(x, 42); // 线程确实把 x 改了
}

// mask_thread_signal 屏蔽的是调用线程自身的掩码。按真实用法放工作线程里调：
// 在主（测试）线程调会永久屏蔽主线程，且后续 pthread_create 的线程全部继承。
struct mask_arg {
    std::atomic<bool>* ok;
};
static void* mask_thread_fn(void* p) {
    mask_thread_signal();
    mask_thread_signal();   // 幂等
    sigset_t cur;
    pthread_sigmask(SIG_BLOCK, NULL, &cur);   // NULL set = 只读当前掩码
    bool blocked = sigismember(&cur, SIGPIPE) && sigismember(&cur, SIGINT)
                && sigismember(&cur, SIGQUIT);
    static_cast<mask_arg*>(p)->ok->store(blocked);
    return NULL;
}

TEST(thread_comm, mask_thread_signal_in_worker_thread) {
    std::atomic<bool> ok{false};
    mask_arg a{&ok};
    pthread_t tid = 0;
    ASSERT_EQ(run_thread(tid, mask_thread_fn, &a), 0);
    wait_thread(tid);
    EXPECT_TRUE(ok.load());   // 工作线程内 SIGPIPE/SIGINT/SIGQUIT 确已屏蔽

    // 主线程掩码未被污染
    sigset_t mainmask;
    pthread_sigmask(SIG_BLOCK, NULL, &mainmask);
    EXPECT_FALSE(sigismember(&mainmask, SIGINT));
}

TEST(thread_comm, install_signal_hand_and_restore) {
    // 保存旧 disposition 与全局停止标志，测试后恢复——所有测试组共享同一进程，
    // SIGABRT/SIGTERM 被接管后任何后续 abort 都不再终止进程，而是置
    // g_signal_stopctl != -1 让 mthread/simple_thread 等全部提前退出
    struct sigaction old_abrt, old_bus, old_quit, old_term;
    std::memset(&old_abrt, 0, sizeof(old_abrt));
    std::memset(&old_bus, 0, sizeof(old_bus));
    std::memset(&old_quit, 0, sizeof(old_quit));
    std::memset(&old_term, 0, sizeof(old_term));
    ::sigaction(SIGABRT, NULL, &old_abrt);
    ::sigaction(SIGBUS, NULL, &old_bus);
    ::sigaction(SIGQUIT, NULL, &old_quit);
    ::sigaction(SIGTERM, NULL, &old_term);
    sig_atomic_t saved_ctl = g_signal_stopctl;

    install_signal_hand();
    install_signal_hand();   // 幂等

    struct sigaction cur;
    std::memset(&cur, 0, sizeof(cur));
    ::sigaction(SIGTERM, NULL, &cur);
    EXPECT_NE(cur.sa_handler, SIG_DFL);   // 自定义 handler 已装上
    EXPECT_NE(cur.sa_handler, SIG_IGN);
    EXPECT_EQ((int)g_signal_stopctl, -1); // 未收到信号时停止标志保持 -1

    // 恢复全局状态
    g_signal_stopctl = saved_ctl;
    ::sigaction(SIGABRT, &old_abrt, NULL);
    ::sigaction(SIGBUS, &old_bus, NULL);
    ::sigaction(SIGQUIT, &old_quit, NULL);
    ::sigaction(SIGTERM, &old_term, NULL);
}

TEST(thread_comm, concurrent_32_threads_join) {
    // 32 个线程并发累加，验证 run_thread + wait_thread 大量并发下无泄漏/竞争。
    // 不用 barrier 同步起跑：任一 run_thread 失败时固定计数 barrier 会让已启动
    // 线程永久阻塞在屏障上，wait_thread 挂死整个测试进程（失败应转 FAIL 而非挂死）
    constexpr int N = 32;
    std::atomic<int> counter{0};
    std::vector<pthread_t> tids;
    tids.reserve(N);
    for (int i = 0; i < N; ++i) {
        pthread_t tid = 0;
        int32 ret = run_thread(tid, incr_trampoline, &counter);
        ASSERT_EQ(ret, 0);
        tids.push_back(tid);
    }
    for (pthread_t tid : tids) {
        wait_thread(tid);
    }
    EXPECT_EQ(counter.load(), (int)tids.size());
}
