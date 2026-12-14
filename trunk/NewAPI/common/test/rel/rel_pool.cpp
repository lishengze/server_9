// pool_fixed / pool_expand × 共享内存 × 多线程 × 多次扩块 可靠性验证
//
// 判定主线：
//   1) 并发 take：同一号绝不双发（位图原子抢占），已发号的数据写到读回一致。
//   2) 并发 churn：take/release 来回，终态账目收敛（free_num/used_block_num）。
//   3) 多次扩块：pool_expand 在 shm 上从 1 块长到十几块，供给记录数即证据；
//      全程无双重发放。
//   4) 崩溃恢复：快照描述头与供给方账本，close（销毁式，会归还块并清零池头）
//      后原样还原，重挂后占用账、块地址与内容一致，且可继续发放/归还。
#include "rel_util.h"
#include "pool_expand.h"
#include "pool_fixed.h"

#include <sched.h>

using namespace lb_common;
using namespace rel;

typedef msg_item item_t;

// ------------------------------------------------------------- pool_fixed ----
struct pf_seg
{
  arena a;
  pool_fixed_head *hd;
  void *data;
  int64 bytes;
  int32 cap;
};

static bool make_pf_seg(pf_seg &s, int32 cap)
{
  int64 bytes = pool_fixed<item_t>::need_data_size(cap);
  int64 total = (int64)sizeof(pool_fixed_head) + bytes + 4096;
  char *raw = (char *)::aligned_alloc(64, (size_t)((total + 63) & ~(int64)63));
  if (NULL == raw)
    return false;
  std::memset(raw, 0, (size_t)total);
  s.a.format(raw, total);
  s.hd = (pool_fixed_head *)s.a.reserve(sizeof(pool_fixed_head), 64);
  s.data = s.a.reserve(bytes, 64);
  s.bytes = bytes;
  s.cap = cap;
  return true;
}

static void pf_scene()
{
  const int32 CAP = scaled(96);
  const int32 NT = 4;
  pf_seg seg;
  RCHECK(make_pf_seg(seg, CAP), "pf arena");
  free_guard fg(seg.a.base);
  pool_fixed<item_t> p;
  RCHECK(p.init(seg.hd, seg.data, seg.bytes, CAP, 1) == 0, "pf shm init");
  RCHECK(seg.a.inside(seg.hd) && seg.a.inside(seg.data), "pf shm pointers inside arena");
  RCHECK(p.free_num() == CAP, "pf free_num %d", p.free_num());

  // ---- A. 并发抢占全量：4 线程同时取，直到池空；同号绝不双发 ----
  const int32 ROUNDS = scaled(40);
  std::vector<std::atomic<int> > bmp((size_t)CAP);
  std::atomic<int64> issued(0);
  for (int32 r = 0; r < ROUNDS; ++r)
  {
    for (int32 i = 0; i < CAP; ++i)
      bmp[(size_t)i].store(0, std::memory_order_relaxed);
    issued.store(0, std::memory_order_relaxed);
    std::atomic<int32> ready(0);
    std::vector<std::thread> ths;
    std::vector<std::vector<int32> > held((size_t)NT);
    for (int32 t = 0; t < NT; ++t)
      ths.emplace_back([&, t]() {
        pin_cpu(t % 4);
        ready.fetch_add(1);
        while (ready.load(std::memory_order_acquire) != NT)
          sched_yield();
        int32 seq = 0;
        for (;;)
        {
          item_t *b = NULL;
          int32 pos = p.take_mth(b);
          if (pos < 0)
            break;
          RCHECK(pos >= 0 && pos < CAP, "pf take pos %d out of range", pos);
          RCHECK(b == p.pos2buf(pos), "pf take ptr != pos2buf(%d)", pos);
          RCHECK(bmp[(size_t)pos].exchange(1, std::memory_order_acq_rel) == 0,
                 "pf double-issue pos=%d round=%d", pos, r);
          mk_item(*b, t, seq++);
          held[(size_t)t].push_back(pos);
          issued.fetch_add(1, std::memory_order_relaxed);
        }
      });
    for (size_t i = 0; i < ths.size(); ++i)
      ths[i].join();
    RCHECK(issued.load() == CAP, "pf round %d issued %lld/%d", r, (long long)issued.load(), CAP);
    RCHECK(p.free_num() == 0, "pf round %d free_num %d", r, p.free_num());
    RCHECK(p.used_num() == CAP, "pf round %d used_num %d", r, p.used_num());
    // 并发持有号两两不重 + 数据自洽
    seen_bits bits(CAP);
    for (int32 t = 0; t < NT; ++t)
      for (size_t k = 0; k < held[(size_t)t].size(); ++k)
      {
        int32 pos = held[(size_t)t][k];
        RCHECK(bits.put(pos), "pf dup pos=%d", pos);
        RCHECK(chk_item_self(*p.pos2buf(pos)), "pf corrupt pos=%d", pos);
      }
    RCHECK(bits.count() == CAP, "pf round %d distinct %lld", r, (long long)bits.count());
    for (int32 t = 0; t < NT; ++t)
      for (size_t k = 0; k < held[(size_t)t].size(); ++k)
        p.release_mth(held[(size_t)t][k]);
    RCHECK(p.free_num() == CAP, "pf round %d converged free_num %d", r, p.free_num());
  }
  printf("[pf-shm-%dT-fulltake] ok: %d rounds x %d slots, no double-issue\n", NT, ROUNDS, CAP);

  // ---- B. 并发 churn：随机取还，号不重发、内容不串 ----
  {
    const int32 PER = scaled(4000);
    std::atomic<int32> ready(0);
    std::atomic<int64> takes(0);
    std::vector<std::thread> ths;
    for (int32 t = 0; t < NT; ++t)
      ths.emplace_back([&, t]() {
        pin_cpu(t % 4);
        ready.fetch_add(1);
        while (ready.load(std::memory_order_acquire) != NT)
          sched_yield();
        rng_t rng(0x9E37u + (uint64_t)t * 7919u);
        std::vector<int32> mine;
        for (int32 i = 0; i < PER; ++i)
        {
          if (mine.size() < (size_t)(CAP / (2 * NT) + 1) || rng.pick(3) == 0)
          {
            item_t *b = NULL;
            int32 pos = p.take_mth(b);
            if (pos < 0)
            {
              // 池被同伴占满属正常：先还一个再继续（不对"取不到"判错）
              if (!mine.empty())
              {
                p.release_mth(mine.back());
                mine.pop_back();
              }
              continue;
            }
            mk_item(*b, t, i);
            RCHECK(chk_item_self(*b), "pf churn write/read");
            mine.push_back(pos);
            takes.fetch_add(1, std::memory_order_relaxed);
          }
          else
          {
            size_t k = (size_t)rng.pick((r32)mine.size());
            int32 pos = mine[k];
            RCHECK(chk_item_self(*p.pos2buf(pos)), "pf churn held corrupt pos=%d", pos);
            p.release_mth(pos);
            mine[k] = mine.back();
            mine.pop_back();
          }
        }
        for (size_t k = 0; k < mine.size(); ++k)
          p.release_mth(mine[k]);
      });
    for (size_t i = 0; i < ths.size(); ++i)
      ths[i].join();
    RCHECK(p.free_num() == CAP, "pf churn converged free_num %d", p.free_num());
    RCHECK(takes.load() > 0, "pf churn no successful take");
    printf("[pf-shm-%dT-churn] ok: %d ops/thread, converged free_num=%d\n", NT, PER, p.free_num());
  }

  // ---- C. 崩溃恢复：快照头（写者 close＝销毁并清零），还原后重挂 ----
  {
    const int32 HOLD = CAP / 4;
    std::vector<int32> held;
    std::vector<item_t *> addrs;
    for (int32 i = 0; i < HOLD; ++i)
    {
      item_t *b = NULL;
      int32 pos = p.take_mth(b);
      RCHECK(pos >= 0, "pf recover take %d", i);
      mk_item(*b, 77, i);
      held.push_back(pos);
      addrs.push_back(b);
    }
    pool_fixed_head bak;
    std::memcpy(&bak, seg.hd, sizeof(bak));
    int32 free_before = p.free_num();
    p.close();
    std::memcpy(seg.hd, &bak, sizeof(bak)); // 模拟崩溃：池头原样（不含 close 的清零）

    pool_fixed<item_t> p2;
    RCHECK(p2.init(seg.hd, seg.data, seg.bytes, CAP, 1) == 0, "pf recover reattach");
    RCHECK(p2.used_num() == HOLD, "pf recover used_num %d/%d", p2.used_num(), HOLD);
    RCHECK(p2.free_num() == free_before, "pf recover free_num %d/%d", p2.free_num(), free_before);
    for (int32 i = 0; i < HOLD; ++i)
    {
      RCHECK(p2.pos2buf(held[(size_t)i]) == addrs[(size_t)i], "pf recover addr changed pos=%d",
             held[(size_t)i]);
      RCHECK(chk_item(*p2.pos2buf(held[(size_t)i]), 77, i), "pf recover content pos=%d",
             held[(size_t)i]);
    }
    // 恢复后新发的号不得是崩溃前占用的号
    seen_bits occupied(CAP);
    for (int32 i = 0; i < HOLD; ++i)
      occupied.put(held[(size_t)i]);
    item_t *b = NULL;
    int32 pos = p2.take_mth(b);
    RCHECK(pos >= 0, "pf recover take");
    RCHECK(!occupied.b[(size_t)pos], "pf recover reissued held pos=%d", pos);
    p2.release_mth(pos);
    for (int32 i = 0; i < HOLD; ++i)
      p2.release_mth(held[(size_t)i]);
    RCHECK(p2.free_num() == CAP, "pf recover converged free_num %d", p2.free_num());
    printf("[pf-shm-recover] ok: %d held slots survived crash-restart\n", HOLD);
    p2.close();
  }
}

// ------------------------------------------------------------ pool_expand ----
typedef pool_expand<item_t, pool_shm_alloc> pe_t;

struct pe_seg
{
  arena a;
  pool_expand_head *hd;
};

static bool make_pe_seg(pe_seg &s, int64 total)
{
  char *raw = (char *)::aligned_alloc(64, (size_t)((total + 63) & ~(int64)63));
  if (NULL == raw)
    return false;
  std::memset(raw, 0, (size_t)total);
  s.a.format(raw, total);
  s.hd = (pool_expand_head *)s.a.reserve(sizeof(pool_expand_head), 64);
  return true;
}

static std::vector<pool_block_inargv> pe_ledger(const arena &a)
{
  std::vector<pool_block_inargv> v;
  for (size_t i = 0; i < a.recs.size(); ++i)
    if (a.recs[i].in_use && 1 == a.recs[i].kind)
    {
      pool_block_inargv e;
      e.block_pos = a.recs[i].pos;
      e.block_mem_size = a.recs[i].bytes;
      e.block_mem = a.recs[i].mem;
      v.push_back(e);
    }
  return v;
}

static void pe_scene()
{
  const int32 IT = 8;
  const int32 MAXC = scaled(2048);
  const int32 NT = 4;
  pe_seg seg;
  RCHECK(make_pe_seg(seg, (int64)32 * 1024 * 1024), "pe arena");
  free_guard fg(seg.a.base);
  pool_shm_alloc al(&seg.a);
  // 崩溃模拟口径：pool_expand 的 close 会把活块整体归还并销毁（含每块内嵌
  // 池头），因此"进程没跑 close 就死"只能靠不调 close 来模拟——把实例放堆上
  // 用完不回收（泄漏即崩溃现场），头部与各块内嵌池态原样保留。
  pe_t *p = new pe_t(al);
  std::vector<pool_block_inargv> empty;
  RCHECK(p->init(seg.hd, empty, IT, MAXC) == 0, "pe shm init");
  RCHECK(p->size() >= MAXC && p->size() % IT == 0, "pe size %d (>=%d, %%it)", p->size(), MAXC);
  RCHECK(seg.a.live_num(1) == 0, "pe no block before first take");

  // ---- A. 并发 churn 逼出多次扩块：每线程留 ~HOLD 个在手 ----
  const int32 PER = scaled(2000);
  const int32 HOLD = 24;
  std::vector<std::vector<int32> > held((size_t)NT);
  {
    std::atomic<int32> ready(0);
    std::vector<std::thread> ths;
    for (int32 t = 0; t < NT; ++t)
      ths.emplace_back([&, t]() {
        pin_cpu(t % 4);
        ready.fetch_add(1);
        while (ready.load(std::memory_order_acquire) != NT)
          sched_yield();
        rng_t rng(0x51EDu + (uint64_t)t * 104729u);
        for (int32 i = 0; i < PER; ++i)
        {
          item_t *b = NULL;
          int32 pos = p->take_mth(b);
          RCHECK(pos >= 0, "pe churn take");
          if (pos < 0)
            break;
          RCHECK(b == p->pos2buf(pos), "pe take ptr != pos2buf(%d)", pos);
          mk_item(*b, t, i);
          held[(size_t)t].push_back(pos);
          if (held[(size_t)t].size() > (size_t)HOLD)
          {
            size_t k = (size_t)rng.pick((r32)held[(size_t)t].size());
            int32 rp = held[(size_t)t][k];
            RCHECK(chk_item_self(*p->pos2buf(rp)), "pe held corrupt pos=%d", rp);
            p->release_mth(rp);
            held[(size_t)t][k] = held[(size_t)t].back();
            held[(size_t)t].pop_back();
          }
        }
      });
    for (size_t i = 0; i < ths.size(); ++i)
      ths[i].join();
  }
  int64 total_held = 0;
  std::set<int32> posset;
  for (int32 t = 0; t < NT; ++t)
    for (size_t k = 0; k < held[(size_t)t].size(); ++k)
    {
      int32 pos = held[(size_t)t][k];
      RCHECK(posset.insert(pos).second, "pe held dup pos=%d", pos);
      RCHECK(chk_item_self(*p->pos2buf(pos)), "pe held content pos=%d", pos);
      ++total_held;
    }
  int64 blocks = seg.a.live_num(1);
  RCHECK(total_held >= (int64)HOLD * NT / 2, "pe held %lld too few", (long long)total_held);
  RCHECK(blocks >= 8, "pe block expansions %lld (<8)", (long long)blocks);
  RCHECK(p->used_block_num() == (int32)blocks, "pe used_block_num %d/%lld", p->used_block_num(),
         (long long)blocks);
  printf("[pe-shm-%dT-grow] ok: %lld held slots, %lld blocks allocated (>=8), used_block_num=%d\n",
         NT, (long long)total_held, (long long)blocks, p->used_block_num());

  // ---- B. 崩溃恢复：不 close 直接弃实例（泄漏＝崩溃现场），再按供给方账本挂回 ----
  {
    std::vector<pool_block_inargv> led = pe_ledger(seg.a);
    std::vector<item_t *> addrs;
    for (size_t k = 0; k < held[0].size() && addrs.size() < 32; ++k)
      addrs.push_back(p->pos2buf(held[0][k]));
    int32 used_before = p->used_block_num();
    int32 free_before = p->free_block_num();
    p = NULL; // 崩溃：进程没了，池头与各块内嵌池态原样留在段内

    pe_t p2(al);
    RCHECK(p2.init(seg.hd, led, IT, MAXC) == 0, "pe recover reattach");
    RCHECK(p2.used_block_num() == used_before, "pe recover used_block_num %d/%d", p2.used_block_num(),
           used_before);
    RCHECK(p2.free_block_num() == free_before, "pe recover free_block_num %d/%d", p2.free_block_num(),
           free_before);
    for (size_t k = 0; k < addrs.size(); ++k)
      RCHECK(p2.pos2buf(held[0][k]) == addrs[k], "pe recover addr changed pos=%d", held[0][k]);
    for (int32 t = 0; t < NT; ++t)
      for (size_t k = 0; k < held[(size_t)t].size(); ++k)
        RCHECK(chk_item_self(*p2.pos2buf(held[(size_t)t][k])), "pe recover content pos=%d",
               held[(size_t)t][k]);
    // 恢复后继续发放：新号不得落在崩溃前占用的号上
    item_t *b = NULL;
    int32 pos = p2.take_mth(b);
    RCHECK(pos >= 0, "pe recover take");
    RCHECK(posset.find(pos) == posset.end(), "pe recover reissued held pos=%d", pos);
    p2.release_mth(pos);
    // 全还：占用块归还，账目清空
    for (int32 t = 0; t < NT; ++t)
      for (size_t k = 0; k < held[(size_t)t].size(); ++k)
        p2.release_mth(held[(size_t)t][k]);
    RCHECK(p2.used_block_num() == 0, "pe recover converged used_block_num %d", p2.used_block_num());
    RCHECK(seg.a.live_num(1) == 0, "pe recover converged ledger %lld", (long long)seg.a.live_num(1));
    RCHECK(p2.free_block_num() >= 0, "pe recover free_block_num %d", p2.free_block_num());
    printf("[pe-shm-recover] ok: %d blocks / %lld held slots survived crash-restart\n",
           used_before, (long long)total_held);
    p2.close();
  }
}

int main()
{
  setvbuf(stdout, NULL, _IOLBF, 0);
  printf("==== rel_pool: shm x mt x multi-grow ====\n");
  pf_scene();
  pe_scene();
  if (0 == g_fail)
    printf("\nRESULT: ALL PASS\n");
  else
    printf("\nRESULT: FAIL (%d)\n", g_fail);
  return (0 == g_fail) ? 0 : 1;
}
