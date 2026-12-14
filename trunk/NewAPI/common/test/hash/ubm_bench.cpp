// std::unordered_map 同场景对照基准：与 build/hm_stress.cpp 相同的工作负载
// （每轮 4 线程 × 1000 key = 4000 条，键 k 值 k*7，事后单线程全量 find 核对）。
// 组别：
//   A. 4 线程共表 + std::mutex（unordered_map 并发使用的标准形态）
//   B. 单线程裸插（无争用上限基准）
// 容量镜像 hm 两组：reserve=512（中途 rehash）/ reserve=4000（免 rehash）
#include <cstdlib>
#include <unordered_map>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

using umap = std::unordered_map<unsigned long long, unsigned long long>;

static constexpr int kThreads = 4;
static constexpr int kPerThread = 1000;
static constexpr int kTotal = kThreads * kPerThread;

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 2000;
    int reserve = argc > 2 ? atoi(argv[2]) : 4000;
    bool multi = argc > 3 ? atoi(argv[3]) != 0 : true; // 1=4线程+锁 0=单线程

    double ins_ms = 0.0, ver_ms = 0.0;
    long long bad = 0;
    for (int r = 0; r < rounds; ++r)
    {
        umap m;
        m.reserve((size_t)reserve);
        auto t0 = std::chrono::steady_clock::now();
        if (multi)
        {
            std::mutex mu;
            std::vector<std::thread> ths;
            for (int t = 0; t < kThreads; ++t)
            {
                ths.emplace_back([&, t] {
                    for (int i = 0; i < kPerThread; ++i)
                    {
                        unsigned long long k = (unsigned long long)t * kPerThread + (unsigned long long)i + 1;
                        std::lock_guard<std::mutex> g(mu);
                        m.emplace(k, k * 7);
                    }
                });
            }
            for (auto &th : ths)
                th.join();
        }
        else
        {
            for (int t = 0; t < kThreads; ++t)
                for (int i = 0; i < kPerThread; ++i)
                {
                    unsigned long long k = (unsigned long long)t * kPerThread + (unsigned long long)i + 1;
                    m.emplace(k, k * 7);
                }
        }
        auto t1 = std::chrono::steady_clock::now();
        for (int t = 0; t < kThreads; ++t)
        {
            for (int i = 0; i < kPerThread; ++i)
            {
                unsigned long long k = (unsigned long long)t * kPerThread + (unsigned long long)i + 1;
                auto it = m.find(k);
                if (it == m.end() || it->second != k * 7)
                    ++bad;
            }
        }
        auto t2 = std::chrono::steady_clock::now();
        ins_ms += std::chrono::duration<double, std::milli>(t1 - t0).count();
        ver_ms += std::chrono::duration<double, std::milli>(t2 - t1).count();
    }
    long long total = (long long)rounds * kTotal;
    printf("mode=%s reserve=%d rounds=%d bad=%lld\n",
           multi ? "4threads+mutex" : "single-thread", reserve, rounds, bad);
    printf("insert : %.1f ms total, %.2f M inserts/s, %.0f ns/op\n",
           ins_ms, total / ins_ms / 1000.0, ins_ms * 1e6 / total);
    printf("find   : %.1f ms total, %.2f M finds/s, %.0f ns/op\n",
           ver_ms, total / ver_ms / 1000.0, ver_ms * 1e6 / total);
    return bad == 0 ? 0 : 1;
}
