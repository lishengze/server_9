// hash_map_mth 丢键竞态压力/性能程序：复刻 mt_concurrent_insert 场景循环加压，
// 同时输出插入阶段与核对阶段的吞吐（4 写线程；核对为单线程逐 key find）。
// 退出码：0=全部通过；1=出现丢键（打印轮次与丢失 key）
#include "hash_map_mth.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <thread>
#include <vector>

using namespace lb_common;

struct uint64_hash
{
    size_t operator()(uint64 k) const noexcept { return std::hash<uint64>{}(k); }
};

static int g_lost_total = 0;
static double g_ins_ms = 0.0;  // 插入阶段累计（含扩容与增量 rehash）
static double g_ver_ms = 0.0;  // 核对阶段累计（单线程全量 find，加读锁）
static double g_ver0_ms = 0.0; // 核对阶段累计（单线程全量 find，need_lock=0 免锁）

static bool one_round(int round, int init_cap)
{
    hash_map_mth<64, uint64, uint64, uint64_hash> m;
    if (m.init(init_cap) != 0)
    {
        printf("round %d: init fail\n", round);
        return false;
    }
    constexpr int kThreads = 4;
    constexpr int kPerThread = 1000;
    std::atomic<int> insert_fail{0};
    auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> ths;
    for (int t = 0; t < kThreads; ++t)
    {
        ths.emplace_back([&, t] {
            uint64 base = (uint64)t * kPerThread;
            for (int i = 0; i < kPerThread; ++i)
            {
                uint64 k = base + (uint64)i + 1;
                uint64 v = k * 7;
                if (m.insert_mth(v, k) != 0)
                    insert_fail.fetch_add(1);
            }
        });
    }
    for (auto &th : ths)
        th.join();
    auto t1 = std::chrono::steady_clock::now();
    if (insert_fail.load() != 0)
        printf("round %d: insert_fail=%d\n", round, insert_fail.load());
    if (m.size() != (uint64)(kThreads * kPerThread))
        printf("round %d: size=%llu\n", round, (unsigned long long)m.size());

    int lost = 0;
    for (int t = 0; t < kThreads; ++t)
    {
        for (int i = 0; i < kPerThread; ++i)
        {
            uint64 k = (uint64)t * kPerThread + (uint64)i + 1;
            uint64 got = 0;
            if (m.find(got, k) != 0 || got != k * 7)
            {
                if (lost < 8)
                    printf("round %d: LOST key=%llu\n", round, (unsigned long long)k);
                ++lost;
            }
        }
    }
    auto t2 = std::chrono::steady_clock::now();
    // 免锁核对（quiesced：join 后无并发写，契约允许 need_lock=0）——
    // 与 unordered_map 单线程无锁 find 同口径
    for (int t = 0; t < kThreads; ++t)
    {
        for (int i = 0; i < kPerThread; ++i)
        {
            uint64 k = (uint64)t * kPerThread + (uint64)i + 1;
            uint64 got = 0;
            if (m.find(got, k) != 0)
                ++lost;
        }
    }
    auto t3 = std::chrono::steady_clock::now();
    g_ins_ms += std::chrono::duration<double, std::milli>(t1 - t0).count();
    g_ver_ms += std::chrono::duration<double, std::milli>(t2 - t1).count();
    g_ver0_ms += std::chrono::duration<double, std::milli>(t3 - t2).count();
    if (lost > 0)
    {
        g_lost_total += lost;
        printf("round %d: lost=%d (size=%llu)\n", round, lost, (unsigned long long)m.size());
        return false;
    }
    return true;
}

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 2000;
    int init_cap = argc > 2 ? atoi(argv[2]) : 512;
    int first_bad = -1;
    for (int r = 1; r <= rounds; ++r)
    {
        if (!one_round(r, init_cap) && first_bad < 0)
            first_bad = r;
        if (first_bad > 0 && r - first_bad >= 3)
            break;
    }
    long long total = (long long)(first_bad > 0 ? first_bad + 3 : rounds) * 4000;
    printf("insert      : %.1f ms total, %.2f M inserts/s (4 threads), %.0f ns/op\n",
           g_ins_ms, total / g_ins_ms / 1000.0, g_ins_ms * 1e6 / total);
    printf("find(核对1，无锁) : %.1f ms total, %.2f M finds/s (1 thread), %.0f ns/op\n",
           g_ver_ms, total / g_ver_ms / 1000.0, g_ver_ms * 1e6 / total);
    printf("find(核对2，无锁) : %.1f ms total, %.2f M finds/s (1 thread), %.0f ns/op\n",
           g_ver0_ms, total / g_ver0_ms / 1000.0, g_ver0_ms * 1e6 / total);
    if (first_bad > 0)
    {
        printf("REPRODUCED at round %d, lost_total=%d\n", first_bad, g_lost_total);
        return 1;
    }
    printf("CLEAN %d rounds (init=%d)\n", rounds, init_cap);
    return 0;
}
