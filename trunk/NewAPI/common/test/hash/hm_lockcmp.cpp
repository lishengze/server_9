// hash_map_mth 数据锁对比：atomic_rwlock（原版） vs atomic_lock（互斥变体）
// 三相：4 线程插入吞吐（含扩容与正确性核对）、4 线程并发加锁查找、单线程加锁查找。
// 互斥变体来自 build/hash_map_mth_mutex.h（sed 换锁，逻辑零改动）。
#include "hash_map_mth.h"
#include "hash_map_mth_mutex.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <thread>
#include <vector>

struct u64h
{
    size_t operator()(unsigned long long k) const noexcept { return std::hash<unsigned long long>{}(k); }
};

static constexpr int kThreads = 4;
static constexpr int kPerThread = 1000;
static constexpr int kTotal = kThreads * kPerThread;

template <template <int, typename, typename, typename> class MAPT>
void bench(const char *name, int rounds, int find_ms)
{
    using map_t = MAPT<64, unsigned long long, unsigned long long, u64h>;

    // ---- 相 1：4 线程插入（每轮新表 4000 键），含正确性核对 ----
    double ins_ms = 0;
    long long lost = 0;
    for (int r = 0; r < rounds; ++r)
    {
        map_t m;
        m.init(4000);
        std::atomic<int> ifail{0};
        auto t0 = std::chrono::steady_clock::now();
        std::vector<std::thread> ths;
        for (int t = 0; t < kThreads; ++t)
        {
            ths.emplace_back([&, t] {
                for (int i = 0; i < kPerThread; ++i)
                {
                    unsigned long long k = (unsigned long long)t * kPerThread + (unsigned long long)i + 1;
                    if (m.insert_mth(k * 7, k) != 0)
                        ifail.fetch_add(1);
                }
            });
        }
        for (auto &th : ths)
            th.join();
        auto t1 = std::chrono::steady_clock::now();
        ins_ms += std::chrono::duration<double, std::milli>(t1 - t0).count();
        for (int t = 0; t < kThreads; ++t)
            for (int i = 0; i < kPerThread; ++i)
            {
                unsigned long long k = (unsigned long long)t * kPerThread + (unsigned long long)i + 1;
                unsigned long long got = 0;
                if (m.find(got, k) != 0 || got != k * 7)
                    ++lost;
            }
    }
    printf("[%s] insert 4thr : %8.2f M/s  (%.0f ns/op)%s\n", name,
           (double)rounds * kTotal / ins_ms / 1000.0, ins_ms * 1e6 / ((long long)rounds * kTotal),
           lost == 0 ? "" : "  **LOST KEYS**");

    // ---- 相 2：4 线程并发加锁 find（表固定，无写者） ----
    {
        map_t m;
        m.init(kTotal);
        for (int t = 0; t < kThreads; ++t)
            for (int i = 0; i < kPerThread; ++i)
            {
                unsigned long long k = (unsigned long long)t * kPerThread + (unsigned long long)i + 1;
                m.insert(k * 7, k);
            }
        std::atomic<bool> stop{false};
        std::atomic<long long> ops{0};
        std::vector<std::thread> ths;
        for (int t = 0; t < kThreads; ++t)
        {
            ths.emplace_back([&, t] {
                long long n = 0;
                unsigned long long k = (unsigned long long)t + 1;
                while (!stop.load(std::memory_order_relaxed))
                {
                    for (int i = 0; i < 256; ++i)
                    {
                        unsigned long long got;
                        m.find_mth(got, k);
                        k = k >= (unsigned long long)kTotal ? 1 : k + kThreads;
                        ++n;
                    }
                }
                ops.fetch_add(n);
            });
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(find_ms));
        stop.store(true, std::memory_order_relaxed);
        for (auto &th : ths)
            th.join();
        double sec = find_ms / 1000.0;
        printf("[%s] find   4thr : %8.2f M/s  (%.0f ns/op)\n", name,
               ops.load() / sec / 1e6, sec * 1e9 / ops.load());
    }

    // ---- 相 3：单线程加锁 find（无争用锁成本） ----
    {
        map_t m;
        m.init(kTotal);
        for (int t = 0; t < kThreads; ++t)
            for (int i = 0; i < kPerThread; ++i)
            {
                unsigned long long k = (unsigned long long)t * kPerThread + (unsigned long long)i + 1;
                m.insert(k * 7, k);
            }
        auto t0 = std::chrono::steady_clock::now();
        long long n = 0;
        for (int r = 0; r < 500; ++r)
            for (int t = 0; t < kThreads; ++t)
                for (int i = 0; i < kPerThread; ++i)
                {
                    unsigned long long k = (unsigned long long)t * kPerThread + (unsigned long long)i + 1;
                    unsigned long long got;
                    m.find_mth(got, k);
                    ++n;
                }
        double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        printf("[%s] find   1thr : %8.2f M/s  (%.0f ns/op)\n", name, n / sec / 1e6, sec * 1e9 / n);
    }
}

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 2000;
    int find_ms = argc > 2 ? atoi(argv[2]) : 500;
    bench<lb_common::hash_map_mth>("rwlock", rounds, find_ms);
    bench<lb_common_mu::hash_map_mth>("mutex ", rounds, find_ms);
    return 0;
}
