// hashmap_fixed_mp / hashmap_expand / hashmap_alloc 可靠性验证
//
// 判定主线：
//   1) 共享内存 × 多线程：单写者 + 多读者（读者只读已发布键，值自洽）。
//   2) 跨进程：mmap(MAP_SHARED) 段 fork 出子进程做只读挂接，写者并发写入，
//      子进程把"已发布区间"全部校验一遍（真同段，非写时复制）。
//   3) 多次扩展：hashmap_expand 在 shm 上反复换篮子页 + kv 块池扩块，
//      供给记录数即证据。
//   4) 崩溃恢复：家族文档口径——"想跨重启保数据就不调 close，直接让进程
//      退出"。测试按此模拟：实例堆上 new 出来用完不回收（泄漏即崩溃现场），
//      头部与各块内嵌池态原样留在段内，再以写者身份挂回走恢复路径。
#include "rel_util.h"
#include "hashmap_alloc.h"
#include "hashmap_expand.h"
#include "hashmap_fixed.h"

#include <sched.h>
#include <sys/wait.h>

using namespace lb_common;
using namespace rel;

/** 测试用哈希仿函数（HASH()(key) -> uint64） */
struct hsh
{
  uint64_t operator()(r32 k) const
  {
    uint64_t x = (uint64_t)(uint32_t)k;
    x ^= x >> 16;
    x *= 0x7feb352dULL;
    x ^= x >> 15;
    x *= 0x846ca68bULL;
    x ^= x >> 16;
    return x;
  }
};

typedef hashmap_fixed_mp<r32, msg_item, hsh> hf_t;
typedef hashmap_expand<r32, msg_item, hsh, hash_shm_alloc, hash_shm_alloc> he_t;
typedef hashmap_alloc<r32, msg_item, hsh> ha_t;

/** 键派生值：mk_item(v, key, key)，校验 chk_item(v, key, key) */
static void key_val(msg_item &v, r32 key)
{
  mk_item(v, key, key);
}
static bool key_val_ok(const msg_item &v, r32 key)
{
  return chk_item(v, key, key);
}

// ==================================================== hashmap_fixed_mp ======
struct hf_layout
{
  char *base;
  r64 bytes;
  hashmap_fixed_head *hd;
  void *bask;
  r64 bask_sz;
  void *kv;
  r64 kv_sz;
  r32 *ctl; ///< ctl[0]=子进程阶段 ctl[1]=子进程失败数 ctl[2]=已发布键上界
  r32 it_num;
};

static bool hf_make(hf_layout &L, r32 it_num, r32 multi)
{
  L.it_num = it_num;
  L.bask_sz = hashmap_fixed<r32, msg_item, hsh>::need_basket_size(it_num, multi);
  L.kv_sz = hashmap_fixed<r32, msg_item, hsh>::need_kv_size(it_num);
  L.bytes = (r64)8 * 1024 * 1024;
  L.base = map_shared(L.bytes);
  if (NULL == L.base)
    return false;
  arena a;
  a.format(L.base, L.bytes);
  L.hd = (hashmap_fixed_head *)a.reserve(sizeof(hashmap_fixed_head), 64);
  L.ctl = (r32 *)a.reserve(256, 64);
  L.bask = a.reserve(L.bask_sz, 64);
  L.kv = a.reserve(L.kv_sz, 64);
  return (NULL != L.hd && NULL != L.ctl && NULL != L.bask && NULL != L.kv);
}

static r32 hf_put(hf_t &m, r32 key)
{
  msg_item v;
  key_val(v, key);
  return m.insert_mth(key, v);
}

static bool hf_ok(hf_t &m, r32 key)
{
  msg_item v;
  std::memset(&v, 0, sizeof(v));
  if (0 != m.find_mth(v, key))
    return false;
  return key_val_ok(v, key);
}

static void hf_scene()
{
  const r32 N = scaled(1200);
  const r32 IT = N * 2 + 1024;
  const r32 MULTI = 4;
  hf_layout L;
  RCHECK(hf_make(L, IT, MULTI), "hf shm layout");
  unmap_guard ug(L.base, L.bytes);

  // 实例放堆上：本场景末尾要"不 close 直接弃"来模拟崩溃
  hf_t *w = new hf_t();
  RCHECK(w->init(L.hd, L.bask, L.kv, L.bask_sz, L.kv_sz, IT, MULTI, 1) == 0, "hf writer init");
  for (r32 k = 0; k < N; ++k)
    RCHECK(hf_put(*w, k) == 0, "hf insert key=%d", k);
  RCHECK(w->size() == N, "hf size %d/%d", w->size(), N);
  RCHECK(w->free_num() == IT - N, "hf free_num %d/%d", w->free_num(), IT - N);
  __atomic_store_n(&L.ctl[2], N, __ATOMIC_RELEASE);
  __atomic_store_n(&L.ctl[0], 0, __ATOMIC_RELEASE);

  // ---- 跨进程：子进程只读挂接，先验已发布区间，再与写者并发读 ----
  pid_t pid = ::fork();
  RCHECK(pid >= 0, "hf fork");
  if (0 == pid)
  {
    hf_t r;
    if (0 != r.init(L.hd, L.bask, L.kv, L.bask_sz, L.kv_sz, IT, MULTI, 0))
    {
      printf("FAIL child: reader attach\n");
      ::_exit(1);
    }
    for (r32 k = 0; k < N; ++k)
      RCHECK(hf_ok(r, k), "child read published key=%d", k);
    __atomic_store_n(&L.ctl[0], 1, __ATOMIC_RELEASE);
    // 等父进程写完第二批，再全量校验（并发读跨进程同段）
    while (__atomic_load_n(&L.ctl[0], __ATOMIC_ACQUIRE) < 2)
      ::sched_yield();
    for (r32 k = N; k < 2 * N; ++k)
      RCHECK(hf_ok(r, k), "child read second-batch key=%d", k);
    r.close(); // 读者 close 不动共享内存一个字节
    ::_exit((0 == g_fail) ? 0 : 1);
  }

  // 父进程：等子进程就位后并发写入 [N, 2N)，同时开 3 个进程内读者
  while (__atomic_load_n(&L.ctl[0], __ATOMIC_ACQUIRE) < 1)
    ::sched_yield();
  {
    std::atomic<int32> ready(0);
    std::atomic<int32> stop(0);
    std::atomic<int64> reads(0);
    std::vector<std::thread> rd;
    for (r32 t = 0; t < 3; ++t)
      rd.emplace_back([&, t]() {
        pin_cpu((int)t % 4);
        ready.fetch_add(1);
        while (ready.load(std::memory_order_acquire) != 3)
          sched_yield();
        rng_t rng(0x1234u + (uint64_t)t * 7919u);
        while (0 == stop.load(std::memory_order_acquire))
        {
          r32 hi = __atomic_load_n(&L.ctl[2], __ATOMIC_ACQUIRE);
          if (hi <= 0)
            continue;
          r32 k = rng.pick(hi);
          RCHECK(hf_ok(*w, k), "hf concurrent read key=%d (published %d)", k, hi);
          reads.fetch_add(1, std::memory_order_relaxed);
        }
      });
    while (ready.load(std::memory_order_acquire) != 3)
      sched_yield();
    for (r32 k = N; k < 2 * N; ++k)
    {
      RCHECK(hf_put(*w, k) == 0, "hf insert second-batch key=%d", k);
      __atomic_store_n(&L.ctl[2], k + 1, __ATOMIC_RELEASE);
    }
    stop.store(1, std::memory_order_release);
    for (size_t i = 0; i < rd.size(); ++i)
      rd[i].join();
    RCHECK(reads.load() > 0, "hf concurrent readers did no read");
    printf("[hf-shm-mt-xproc] ok: 1 writer + 3 threads + 1 forked reader, %lld reads, size=%d\n",
           (long long)reads.load(), w->size());
  }
  __atomic_store_n(&L.ctl[0], 2, __ATOMIC_RELEASE);
  int st = 0;
  RCHECK(0 < ::waitpid(pid, &st, 0), "hf waitpid");
  RCHECK(WIFEXITED(st) && 0 == WEXITSTATUS(st), "hf child rc=%d", WIFEXITED(st) ? WEXITSTATUS(st) : -1);

  RCHECK(w->size() == 2 * N, "hf size after concurrency %d/%d", w->size(), 2 * N);
  for (r32 k = 0; k < 2 * N; ++k)
    RCHECK(hf_ok(*w, k), "hf verify key=%d", k);

  // ---- 崩溃恢复：丢弃写者实例（不 close，头部与内嵌池态留在段内）----
  {
    r32 before = w->size();
    w = NULL; // 泄漏＝崩溃现场
    hf_t *w2 = new hf_t();
    RCHECK(w2->init(L.hd, L.bask, L.kv, L.bask_sz, L.kv_sz, IT, MULTI, 1) == 0,
           "hf recover writer attach");
    RCHECK(w2->size() == before, "hf recover size %d/%d", w2->size(), before);
    RCHECK(w2->free_num() == IT - before, "hf recover free_num %d", w2->free_num());
    for (r32 k = 0; k < 2 * N; ++k)
      RCHECK(hf_ok(*w2, k), "hf recover content key=%d", k);
    const r32 M = scaled(200);
    for (r32 k = 2 * N; k < 2 * N + M; ++k)
      RCHECK(hf_put(*w2, k) == 0, "hf recover insert key=%d", k);
    RCHECK(w2->size() == before + M, "hf recover grew %d/%d", w2->size(), before + M);
    { // 恢复后读者仍可挂（只读实例）
      hf_t r2;
      RCHECK(r2.init(L.hd, L.bask, L.kv, L.bask_sz, L.kv_sz, IT, MULTI, 0) == 0, "hf recover reader");
      for (r32 k = 0; k < 2 * N + M; ++k)
        RCHECK(hf_ok(r2, k), "hf recover reader key=%d", k);
      r2.close();
    }
    printf("[hf-shm-recover] ok: %d slots survived crash-restart, +%d inserts\n", before, M);
    w2->close();
    delete w2;
  }
}

// ===================================================== hashmap_expand =======
/** 竞技场里某类记录的"累计申请次数"（含已归还，扩展次数即由此计数） */
static r64 alloc_count(const arena &a, r32 kind)
{
  r64 n = 0;
  for (size_t i = 0; i < a.recs.size(); ++i)
    if (a.recs[i].kind == kind)
      ++n;
  return n;
}

/** 当前在用的 kv 块账目，按槽位号升序（恢复入参要求） */
static std::vector<pool_block_inargv> he_kv_ledger(const arena &a)
{
  std::vector<const arena_rec *> v;
  for (size_t i = 0; i < a.recs.size(); ++i)
    if (a.recs[i].in_use && 1 == a.recs[i].kind)
      v.push_back(&a.recs[i]);
  std::sort(v.begin(), v.end(), [](const arena_rec *x, const arena_rec *y) { return x->pos < y->pos; });
  std::vector<pool_block_inargv> out;
  for (size_t i = 0; i < v.size(); ++i)
  {
    pool_block_inargv e;
    e.block_pos = v[i]->pos;
    e.block_mem_size = v[i]->bytes;
    e.block_mem = v[i]->mem;
    out.push_back(e);
  }
  return out;
}

static bool he_chk(he_t &m, r32 key)
{
  msg_item v;
  std::memset(&v, 0, sizeof(v));
  if (0 != m.find_mth(v, key))
    return false;
  return key_val_ok(v, key);
}

static void he_scene()
{
  const r32 NT = 4;
  const r32 R = scaled(1500);          // 每线程独占键段长度
  const r32 TOTAL = NT * R;            // 唯一键总数
  const r32 KPB = scaled(64);          // 每块 kv 数
  const r32 MAXKV = TOTAL * 2 + scaled(4096);
  const r32 INITKV = scaled(256);
  const r64 MAPSZ = (r64)64 * 1024 * 1024;

  char *base = map_shared(MAPSZ);
  RCHECK(NULL != base, "he map_shared");
  unmap_guard ug(base, MAPSZ);
  arena a;
  a.format(base, MAPSZ);
  hashmap_expand_head *hd = (hashmap_expand_head *)a.reserve(sizeof(hashmap_expand_head), 64);
  RCHECK(NULL != hd, "he head reserve");

  hash_shm_alloc al(&a);
  he_t *p = new he_t(al, al);
  hashmap_block_inargv zero;
  zero.block_mem = NULL;
  zero.block_mem_size = 0;
  std::vector<pool_block_inargv> no_kv;
  RCHECK(p->init(hd, zero, zero, no_kv, KPB, MAXKV, INITKV) == 0, "he shm init");
  RCHECK(p->num() == 0, "he num after init %d", p->num());
  RCHECK(a.live_num(2) == 1, "he first basket page allocated");

  // ---- A. 并发 upsert/erase：逼出多次换页 + kv 池多次扩块 ----
  std::atomic<int32> stop(0);
  std::atomic<int64> reads(0);
  std::atomic<int32> ready(0);
  const int32 NTH = NT + 3; // 4 写者 + 3 校验读者，全部到齐再开跑
  std::vector<std::thread> ths;
  {
    for (r32 t = 0; t < NT; ++t)
      ths.emplace_back([&, t]() {
        pin_cpu((int)t % 4);
        ready.fetch_add(1);
        while (ready.load(std::memory_order_acquire) != NTH)
          sched_yield();
        const r32 b = t * R;
        msg_item v;
        for (r32 i = 0; i < R; ++i)
        {
          r32 key = b + i;
          key_val(v, key);
          int32 rc = p->insert_update_mth(key, v);
          RCHECK(rc == 1 || rc == 0, "he upsert key=%d rc=%d", key, rc);
          RCHECK(he_chk(*p, key), "he read-after-write key=%d", key);
          if (0 == (key % 3))
            RCHECK(p->erase_mth(key) == 0, "he erase key=%d", key);
        }
      });
    for (r32 t = 0; t < 3; ++t)
      ths.emplace_back([&, t]() {
        pin_cpu((int)(NT + t) % 4);
        ready.fetch_add(1);
        while (ready.load(std::memory_order_acquire) != NTH)
          sched_yield();
        rng_t rng(0x5AFEu + (uint64_t)t * 104729u);
        while (0 == stop.load(std::memory_order_acquire))
        {
          r32 key = rng.pick(TOTAL);
          msg_item v;
          std::memset(&v, 0, sizeof(v));
          if (0 == p->find_mth(v, key))
          {
            RCHECK(key_val_ok(v, key), "he concurrent read torn key=%d", key);
            reads.fetch_add(1, std::memory_order_relaxed);
          }
        }
      });
    for (size_t i = 0; i < (size_t)NT; ++i)
      ths[i].join();
    stop.store(1, std::memory_order_release);
    for (size_t i = (size_t)NT; i < ths.size(); ++i)
      ths[i].join();
    RCHECK(reads.load() > 0, "he concurrent readers did no read");
  }

  r32 expect = 0;
  for (r32 key = 0; key < TOTAL; ++key)
    if (0 != (key % 3))
      ++expect;
  RCHECK(p->num() == expect, "he num %d/%d", p->num(), expect);
  for (r32 key = 0; key < TOTAL; ++key)
  {
    bool got = he_chk(*p, key);
    RCHECK(got == (0 != (key % 3)), "he final membership key=%d got=%d", key, (int)got);
  }
  r64 pages = alloc_count(a, 2);
  r64 kvblocks = alloc_count(a, 1);
  // 篮子页每次只涨 1 位（2^10 起），本段在链数大多停在首个阈值内，故这里
  // 只要求"多页已发生"；真正的"多次扩展"主证据是 kv 池块反复扩块（下面
  // 打印实计数），恢复段再补一次确定性的换页断言。
  RCHECK(pages >= 2, "he basket page allocations %lld (<2)", (long long)pages);
  RCHECK(kvblocks >= 8, "he kv block allocations %lld (<8)", (long long)kvblocks);
  RCHECK(a.live_num(2) == 1, "he exactly one live basket page (%lld)", (long long)a.live_num(2));
  printf("[he-shm-%dT-grow] ok: %d keys, num=%d, basket pages alloc=%lld, kv blocks alloc=%lld, "
         "live kv blocks=%lld, %lld concurrent reads\n",
         NT, TOTAL, p->num(), (long long)pages, (long long)kvblocks, (long long)a.live_num(1),
         (long long)reads.load());

  // ---- B. 崩溃恢复：篮子页 + kv 块账目原样交回，续写继续扩展 ----
  {
    const arena_rec *page = a.last_live(2);
    RCHECK(NULL != page, "he live page for recovery");
    hashmap_block_inargv bk;
    bk.block_mem = page->mem;
    bk.block_mem_size = page->bytes;
    std::vector<pool_block_inargv> kv = he_kv_ledger(a);
    r32 num_before = p->num();
    r64 blocks_before = (r64)kv.size();
    p = NULL; // 泄漏＝崩溃现场（不 close，段内状态原样）

    he_t p2(al, al);
    RCHECK(p2.init(hd, bk, bk, kv, KPB, MAXKV, 0) == 0, "he recover attach");
    RCHECK(p2.num() == num_before, "he recover num %d/%d", p2.num(), num_before);
    for (r32 key = 0; key < TOTAL; ++key)
      RCHECK(he_chk(p2, key) == (0 != (key % 3)), "he recover membership key=%d", key);

    // 续写：一直插到目录页再换一次（换页阈值是"在链数×2 ≥ 掩码"，而掩码
    // 只随位数翻倍而不随 SCALE 缩放，故这里不预设条数，改为按需插到换页
    // 发生为止——上界取 2×当前在链数，必能越过下一个 2 的幂阈值）
    const r32 EXTRA_MAX = num_before * 2 + 8;
    r64 pages_before = alloc_count(a, 2);
    r32 inserted = 0;
    msg_item v;
    while (inserted < EXTRA_MAX && alloc_count(a, 2) == pages_before)
    {
      r32 key = TOTAL + inserted;
      key_val(v, key);
      RCHECK(p2.insert_update_mth(key, v) == 1, "he recover insert key=%d", key);
      ++inserted;
    }
    RCHECK(p2.num() == num_before + inserted, "he recover insert num %d/%d", p2.num(),
           num_before + inserted);
    r64 pages_after = alloc_count(a, 2);
    RCHECK(pages_after > pages_before,
           "he recover forced another basket page swap within %d inserts (%lld -> %lld)", EXTRA_MAX,
           (long long)pages_before, (long long)pages_after);
    for (r32 i = 0; i < inserted; i += 2)
      RCHECK(p2.erase_mth(TOTAL + i) == 0, "he recover erase key=%d", TOTAL + i);
    for (r32 key = 0; key < TOTAL + inserted; ++key)
    {
      bool want = (key < TOTAL) ? (0 != (key % 3)) : (0 != ((key - TOTAL) % 2));
      RCHECK(he_chk(p2, key) == want, "he recover after-churn key=%d", key);
    }
    printf("[he-shm-recover] ok: %d keys / %lld kv blocks survived, +%d inserts (pages %lld -> %lld), "
           "-%d erases\n",
           num_before, (long long)blocks_before, inserted, (long long)pages_before,
           (long long)pages_after, inserted / 2);
    p2.close();
  }
}

// ====================================================== hashmap_alloc =======
static void ha_scene()
{
  const r32 NT = 4;
  const r32 ROUNDS = 3;
  const r32 R = scaled(800);
  ha_t m;
  RCHECK(m.init(0) == 0, "ha lazy init"); // 懒申开张：首插建目录

  for (r32 r = 0; r < ROUNDS; ++r)
  {
    const r32 base = r * NT * R;
    std::atomic<int32> ready(0);
    const int32 NTH = NT + 2; // 4 写者 + 2 校验读者一起起跑
    std::atomic<int32> stop(0);
    std::atomic<int64> reads(0);
    std::vector<std::thread> ths;
    for (r32 t = 0; t < NT; ++t)
      ths.emplace_back([&, t]() {
        pin_cpu((int)t % 4);
        ready.fetch_add(1);
        while (ready.load(std::memory_order_acquire) != NTH)
          sched_yield();
        const r32 b = base + t * R;
        msg_item v;
        for (r32 i = 0; i < R; ++i)
        {
          r32 key = b + i;
          key_val(v, key);
          int32 rc = m.insert_update_mth(key, v);
          RCHECK(rc == 1 || rc == 0, "ha upsert key=%d rc=%d", key, rc);
          if (0 == (key & 1)) // 偶键反复删插，制造链手术
          {
            RCHECK(m.erase_mth(key) == 0, "ha erase key=%d", key);
            RCHECK(m.insert_update_mth(key, v) == 1, "ha reinsert key=%d", key);
          }
        }
      });
    for (r32 t = 0; t < 2; ++t)
      ths.emplace_back([&, t]() {
        pin_cpu((int)(NT + t) % 4);
        ready.fetch_add(1);
        while (ready.load(std::memory_order_acquire) != NTH)
          sched_yield();
        rng_t rng(0xBEEFu + (uint64_t)(t + r * 7) * 7919u);
        while (0 == stop.load(std::memory_order_acquire))
        {
          r32 key = rng.pick(base + NT * R);
          msg_item v;
          std::memset(&v, 0, sizeof(v));
          if (0 == m.find_mth(v, key))
          {
            RCHECK(key_val_ok(v, key), "ha concurrent read torn key=%d", key);
            reads.fetch_add(1, std::memory_order_relaxed);
          }
        }
      });
    for (size_t i = 0; i < (size_t)NT; ++i)
      ths[i].join();
    stop.store(1, std::memory_order_release);
    for (size_t i = (size_t)NT; i < ths.size(); ++i)
      ths[i].join();
    RCHECK(reads.load() > 0, "ha round %d no concurrent read", r);
    printf("[ha-heap-%dT] round %d ok: keys [%d,%d), %lld concurrent reads\n", NT, r, base,
           base + NT * R, (long long)reads.load());
  }

  // 终态全量核对（单线程读）
  r32 total = NT * R * ROUNDS;
  for (r32 key = 0; key < total; ++key)
  {
    msg_item v;
    std::memset(&v, 0, sizeof(v));
    RCHECK(m.find_mth(v, key) == 0, "ha final missing key=%d", key);
    RCHECK(key_val_ok(v, key), "ha final content key=%d", key);
  }
  // 删除全部后必须全部查不到（链拆干净、格子归还）
  for (r32 key = 0; key < total; ++key)
    RCHECK(m.erase_mth(key) == 0, "ha final erase key=%d", key);
  for (r32 key = 0; key < total; ++key)
  {
    msg_item v;
    RCHECK(m.find_mth(v, key) == LBERR_OBJ_NOT_HAVE, "ha drained but found key=%d", key);
  }
  printf("[ha-heap-drain] ok: %d keys inserted/verified then drained\n", total);
}

int main()
{
  setvbuf(stdout, NULL, _IOLBF, 0);
  printf("==== rel_hash: shm x mt x xproc x multi-grow ====\n");
  hf_scene();
  he_scene();
  ha_scene();
  if (0 == g_fail)
    printf("\nRESULT: ALL PASS\n");
  else
    printf("\nRESULT: FAIL (%d)\n", g_fail);
  return (0 == g_fail) ? 0 : 1;
}
