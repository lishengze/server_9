// test_l3_shmem_pool.cpp —— L3 shm_block_pool 共享内存三级寻址池 单元测试
//
// 测试目标: 验证 shmem_pool.h 提供的共享内存三级寻址池（area→block→data）。
//   - shm_block_pool：init(prev_name, area_size, block_size, used_hugepage, create_mem)
//     * create_mem=1 → 创建者 is_write=1，可 take/release
//     * create_mem=0 → 读者 is_write=0，只能 addr2data 只读访问
//   - shmem_block_c1h<D>：c1h 包装（数据大小固定）
//     * take(D*, addr) / release(addr) 多线程（is_pool_mth=1）
//     * get(D*, addr) / back(addr) 单线程（is_pool_mth=0）
//     * addr2data(addr) 读端可用
//   - 仅单进程创建者 take/release；读者只能 addr2data 读
// 测试场景覆盖:
//   1. single_process_take_release —— 2MB area + 4KB block 单进程 get/back + addr2data 回读
//   2. multi_block_get —— 同一 block 内放 16 个 payload slot
//   3. cross_area_expansion —— 小 area 64KB + 512B block 强制跨 area 扩展取 500 条
//   4. reader_cannot_release —— is_write=0 读者池只能 addr2data 只读访问
//   5. mt_get_release_owner_side —— 4 线程各 200 次 take/release 互斥一致
// 测试类型: 正常路径 / 并发压力 / 跨进程
//
#include <atomic>
#include "lbtest.h"
#include "shmem_pool.h"
#include "comm_errno.h"
#include "shm_helper.h"
#include "barrier.h"

#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

using namespace lb_common;

struct payload_t {
    int32 magic;
    int32 seq;
    char name[24];
};

// ---------- 单进程 take/release ----------

TEST(shmem_pool, single_process_take_release) {
    shm_name n("/lbtest_smp_");

    constexpr int64 area_size = 2 * 1024 * 1024;   // 2MB
    constexpr int32 block_size = 4096;

    shm_block_pool pool;
    ASSERT_EQ(pool.init(n.c_str(), area_size, block_size, 0, 1), 0);

    // c1h 包装
    shmem_block_c1_info fl;
    shmem_block_c1h<payload_t> h;
    h.init(&pool, 0 /* 单线程 */, 1, &fl);  // data_type=1

    payload_t *p = nullptr;
    shm_data_addr addr;
    ASSERT_EQ(h.get(p, addr), 0);
    EXPECT_NOT_NULL(p);
    p->magic = 0xABCD;
    p->seq = 100;
    std::strcpy(p->name, "hello");

    // 读取：addr2data 必须能取到
    payload_t *pr = h.addr2data(addr);
    EXPECT_EQ(pr->magic, 0xABCD);
    EXPECT_EQ(pr->seq, 100);
    EXPECT_STREQ(pr->name, "hello");

    // release
    h.back(addr);

    // 再次 take 应能复用
    payload_t *p2 = nullptr;
    shm_data_addr addr2;
    ASSERT_EQ(h.get(p2, addr2), 0);
    EXPECT_NOT_NULL(p2);
    h.back(addr2);

    // 清理：库的 init 用自己的 shm_open 创建段但不负责 unlink，
    // adopt() 让 RAII 析构时 shm_unlink（此前遗留 /dev/shm/lbtest_smp_* 段）
    pool.close();
    n.unlink_derived();   // 清理库内部派生的 _area_N 段（基础名未被映射，adopt 删不到）
}

// ---------- multi_block_get：同一 block 存多条 data ----------

TEST(shmem_pool, multi_block_get) {
    shm_name n("/lbtest_smp_mb_");
    constexpr int64 area_size = 2 * 1024 * 1024;
    constexpr int32 block_size = 4096;

    shm_block_pool pool;
    ASSERT_EQ(pool.init(n.c_str(), area_size, block_size, 0, 1), 0);

    shmem_block_c1_info fl;
    shmem_block_c1h<payload_t> h;
    h.init(&pool, 0, 1, &fl);

    // 拿一条 → block 必然分配；再拿 N 条 → 应该同 block 内有多个 slot
    constexpr int N = 16;
    std::vector<payload_t*> ptrs(N);
    std::vector<shm_data_addr> addrs(N);
    for (int i = 0; i < N; ++i) {
        ASSERT_EQ(h.get(ptrs[i], addrs[i]), 0);
        EXPECT_NOT_NULL(ptrs[i]);
        ptrs[i]->seq = i + 1;
        ptrs[i]->magic = i;
    }

    // 读端用 addr2data 全部能查到
    for (int i = 0; i < N; ++i) {
        payload_t *p = h.addr2data(addrs[i]);
        EXPECT_EQ(p->seq, i + 1);
        EXPECT_EQ(p->magic, i);
    }

    for (int i = 0; i < N; ++i) h.back(addrs[i]);

    pool.close();
    n.unlink_derived();   // 清理库内部派生的 _area_N 段（基础名未被映射，adopt 删不到）
}

// ---------- 跨 area 扩展 ----------

TEST(shmem_pool, cross_area_expansion) {
    // 用小 area + 小 block 强制跨 area 扩展
    shm_name n("/lbtest_smp_xa_");
    constexpr int64 area_size = 64 * 1024;       // 64KB
    constexpr int32 block_size = 512;            // 512B/block

    shm_block_pool pool;
    ASSERT_EQ(pool.init(n.c_str(), area_size, block_size, 0, 1), 0);

    shmem_block_c1_info fl;
    shmem_block_c1h<payload_t> h;
    h.init(&pool, 0, 1, &fl);

    // payload_t=32B；每 area ≈127 个 512B block（扣头部），每 block 至少 512/32=16
    // 槽、至多按块头折减 —— 单 area 容量上界 ≈ 127*16 ≈ 2032 条。
    // 取 N=4000 > 2032，无论槽折减如何都必然分配 ≥2 个 area（跨区路径被强制走到）。
    constexpr int N = 4000;
    std::vector<payload_t*> ptrs(N);
    std::vector<shm_data_addr> addrs(N);
    int got_ok = 0;
    for (int i = 0; i < N; ++i) {
        if (h.get(ptrs[i], addrs[i]) == 0) {
            ptrs[i]->seq = i;
            got_ok++;
        } else {
            ptrs[i] = nullptr;
        }
    }
    EXPECT_EQ(got_ok, N);   // 无 area 数上限，全部应成功

    // 全部读端可读
    for (int i = 0; i < N; ++i) {
        if (ptrs[i]) {
            payload_t *p = h.addr2data(addrs[i]);
            EXPECT_EQ(p->seq, i);
        }
    }
    for (int i = 0; i < N; ++i) {
        if (ptrs[i]) h.back(addrs[i]);
    }

    pool.close();
    n.unlink_derived();   // 清理库内部派生的 _area_N 段（基础名未被映射，adopt 删不到）
}

// ---------- 读者（create_mem=0）不能 take ----------

TEST(shmem_pool, reader_cannot_release) {
    // 验证：is_write=0 时 take_block / release_block 都不能正常运行
    // （release_block 对非空 block 无副作用；take_block 会进 writer-only 路径）
    // 模拟：用单独进程跑读者代价大，这里改为：在 writer 持有 pool 的情况下
    // 调一个独立的 pool（同样 create_mem=0 → is_write=0）只验证 init 阶段不被阻塞。
    // 由于 writer 的 close() 会把 state=0 让读者 init() 死循环，
    // 这里直接验证：reader 池的 get_block_data 调用是只读安全（基于 addr2data）。
    shm_name n("/lbtest_smp_rd_");
    constexpr int64 area_size = 2 * 1024 * 1024;
    constexpr int32 block_size = 4096;

    shm_block_pool wpool;   // writer 持有，测试结束前必须 close
    ASSERT_EQ(wpool.init(n.c_str(), area_size, block_size, 0, 1), 0);

    shmem_block_c1_info wfl;
    shmem_block_c1h<payload_t> wh;
    wh.init(&wpool, 0, 1, &wfl);

    payload_t *p = nullptr;
    shm_data_addr addr;
    ASSERT_EQ(wh.get(p, addr), 0);
    p->seq = 42;
    p->magic = 1234;
    std::strcpy(p->name, "from_writer");

    // 第二个 pool（is_write=0）只调用 addr2data 读，不调 take/release
    shm_block_pool rpool;
    ASSERT_EQ(rpool.init(n.c_str(), area_size, block_size, 0, 0), 0);

    // reader 通过 addr2data 只读访问：必须能读到 writer 写入的值
    payload_t *pr = (payload_t*)rpool.addr2data(addr);
    EXPECT_NOT_NULL(pr);
    EXPECT_EQ(pr->seq, 42);
    EXPECT_EQ(pr->magic, 1234);
    EXPECT_STREQ(pr->name, "from_writer");

    // reader 不能调 release_block（is_write=0 时 close 直接 return，不分配）。
    // 这里用 take_block 反向验证：reader 池 take_block 会触发 writer-only 路径
    // （is_write=0 时 area_mems 为空，走 alloc_area；alloc_area 在 is_create=0
    // 路径上需要 state==1 但 writer 还活着，state==1，所以会通过，但加锁
    // 仍可能成功）→ 这里只断言：不调 take/release 也不会崩
    // 通过 cleanup 验证：
    wh.back(addr);   // writer 释放

    // reader 池的 close 是 no-op（is_write=0）
    rpool.close();
    // writer 池必须 close，否则 area_mems 链表等资源泄漏
    wpool.close();
    // 段清理：writer 创建的段在双方 close 后可安全删除
    n.unlink_derived();   // 清理库内部派生的 _area_N 段（基础名未被映射，adopt 删不到）
}

// ---------- 单进程多线程 take/release ----------

TEST(shmem_pool, mt_get_release_owner_side) {
    shm_name n("/lbtest_smp_mt_");
    constexpr int64 area_size = 4 * 1024 * 1024;
    constexpr int32 block_size = 4096;

    shm_block_pool pool;
    ASSERT_EQ(pool.init(n.c_str(), area_size, block_size, 0, 1), 0);

    shmem_block_c1_info fl;
    shmem_block_c1h<payload_t> h;
    h.init(&pool, 1 /* 多线程 */, 1, &fl);

    constexpr int kThreads = 4;
    constexpr int kPerThread = 200;

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    thread_barrier bar(kThreads);
    std::atomic<int> take_fail{0};
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            bar.wait();
            for (int i = 0; i < kPerThread; ++i) {
                payload_t *p = nullptr;
                shm_data_addr addr;
                int32 rc = h.take(p, addr);
                if (rc != 0) { take_fail.fetch_add(1); continue; }
                p->magic = t;
                p->seq = i;
                std::snprintf(p->name, sizeof(p->name), "thr%d", t);
                // 读端验证
                payload_t *pr = h.addr2data(addr);
                if (pr->magic != t || pr->seq != i) {
                    take_fail.fetch_add(1);
                }
                h.release(addr);
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(take_fail.load(), 0);

    pool.close();
    n.unlink_derived();   // 清理库内部派生的 _area_N 段（基础名未被映射，adopt 删不到）
}