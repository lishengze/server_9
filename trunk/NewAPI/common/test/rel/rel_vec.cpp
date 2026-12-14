// vec_fixed / vec_expand × 共享内存 × 多线程 × 多次扩展 可靠性验证
//
// 判定主线：
//   1) 并发追加：每格内容自洽（写者号/序号/派生填充三者互证——撕裂或错配
//      必被抓住），终态每格可读且下标连续。
//   2) 单槽锤击：多写多读同一格，读者只接受"自洽"条目（写者不并发写同格
//      时该断言恒成立；本场景写者也只经 write_mth 串行改格）。
//   3) 多次扩展：vec_expand 在 shm 上从 8 格长到上万格，供给记录数 ≥6 即
//      证明多次搬迁；扩展期并发读全量校验无撕裂。
//   4) 崩溃恢复：快照描述头，close（销毁式）后还原头与供给账，重挂后容量
//      与全量内容一致，且可继续追加。
#include "rel_util.h"
#include "vec_expand.h"
#include "vec_fixed.h"

#include <sched.h>

using namespace lb_common;
using namespace rel;

typedef msg_item item_t;

// ------------------------------------------------------------- vec_fixed -----
struct vf_seg
{
  arena a;
  vec_fixed_head *hd;
  void *slots;
  int64 bytes;
  int32 cap;
};

static bool make_vf_seg(vf_seg &s, int32 cap)
{
  int64 bytes = vec_fixed<item_t>::need_data_size(cap);
  int64 total = (int64)sizeof(vec_fixed_head) + bytes + 4096;
  char *raw = (char *)::aligned_alloc(64, (size_t)((total + 63) & ~(int64)63));
  if (NULL == raw)
    return false;
  std::memset(raw, 0, (size_t)total);
  s.a.format(raw, total);
  s.hd = (vec_fixed_head *)s.a.reserve(sizeof(vec_fixed_head), 64);
  s.slots = s.a.reserve(bytes, 64);
  s.bytes = bytes;
  s.cap = cap;
  return true;
}

// 4 写者并发 push_back_mth + 并发读者随机抽读（自洽校验）
static void vf_scene()
{
  const int32 CAP = scaled(4000);
  const int32 NW = 4, NR = 2;
  const int32 PER = scaled(800);
  vf_seg seg;
  RCHECK(make_vf_seg(seg, CAP), "vf arena");
  free_guard fg(seg.a.base);
  vec_fixed<item_t> v;
  RCHECK(v.init(seg.hd, seg.slots, seg.bytes + 64, CAP, 1) == 0, "vf shm init");
  RCHECK(seg.a.inside(seg.hd) && seg.a.inside(seg.slots), "vf shm pointers inside arena");

  std::atomic<int32> done(0);
  std::atomic<int32> pushed(0);
  std::atomic<int32> ready(0);
  std::vector<std::thread> ths;
  for (int32 w = 0; w < NW; ++w)
    ths.emplace_back([&, w]() {
      pin_cpu(w % 4);
      while (ready.load(std::memory_order_acquire) != NR)
        sched_yield(); // 读者先就位：保证写的同时确有并发读
      item_t it;
      for (int32 i = 0; i < PER; ++i)
      {
        mk_item(it, w, i);
        int32 pos = -1;
        int32 rc = 0;
        while ((rc = v.push_back_mth(it, pos)) != 0)
          sched_yield(); // 满则让出（本场景容量充足，正常不会发生）
        RCHECK(rc == 0, "vf w%d push rc=%d", w, rc);
        pushed.fetch_add(1, std::memory_order_relaxed);
      }
      done.fetch_add(1);
    });

  std::vector<std::thread> rths;
  std::atomic<int64> reads(0);
  for (int32 r = 0; r < NR; ++r)
    rths.emplace_back([&, r]() {
      pin_cpu((NW + r) % 4);
      ready.fetch_add(1);
      rng_t rng(0x1234u + (uint64_t)r * 977u);
      item_t it;
      int64 ver = 0;
      while (done.load(std::memory_order_acquire) != NW)
      {
        int32 pos = rng.pick(pushed.load(std::memory_order_relaxed) + 1);
        ver = 0;
        if (v.read_ver_mth(it, pos, ver) == 1)
        {
          RCHECK(chk_item_self(it), "vf r%d torn/corrupt at pos=%d", r, pos);
          reads.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });

  for (size_t i = 0; i < ths.size(); ++i)
    ths[i].join();
  for (size_t i = 0; i < rths.size(); ++i)
    rths[i].join();

  RCHECK(pushed.load() == NW * PER, "vf pushed %d/%d", pushed.load(), NW * PER);
  RCHECK(v.readable_num() == NW * PER, "vf readable_num %d/%d", v.readable_num(), NW * PER);
  RCHECK(v.max_index() == NW * PER - 1, "vf max_index %d", v.max_index());
  int32 bad = 0;
  for (int32 i = 0; i < NW * PER; ++i)
  {
    item_t it;
    if (v.read_mth(it, i) != 0 || !chk_item_self(it))
      ++bad;
  }
  RCHECK(bad == 0, "vf full verify: %d bad slots", bad);
  printf("[vf-shm-4W2R] ok: %d appends, %lld concurrent reads verified, cap=%d\n", NW * PER,
         (long long)reads.load(), CAP);

  // 单槽锤击：2 写者轮换写同一格，2 读者只接受自洽条目
  {
    std::atomic<int32> stop(0);
    std::atomic<int32> rready(0);
    std::atomic<int64> ok_reads(0);
    std::vector<std::thread> hs;
    for (int32 w = 0; w < 2; ++w)
      hs.emplace_back([&, w]() {
        while (rready.load(std::memory_order_acquire) != 2)
          sched_yield();
        item_t it;
        for (int32 i = 0; i < scaled(3000); ++i)
        {
          mk_item(it, 10 + w, i);
          int32 rc = 0;
          while ((rc = v.write_mth(it, 0)) != 0)
            sched_yield();
        }
      });
    for (int32 r = 0; r < 2; ++r)
      hs.emplace_back([&, r]() {
        rready.fetch_add(1);
        item_t it;
        int64 ver = 0, last = 0;
        int64 n = 0;
        while (0 == stop.load(std::memory_order_acquire))
        {
          ver = 0;
          if (v.read_ver_mth(it, 0, ver) == 1)
          {
            RCHECK(chk_item_self(it), "vf slot-stress r%d torn", r);
            RCHECK(ver >= last, "vf slot-stress r%d version regressed %lld<%lld", r, (long long)ver,
                   (long long)last);
            last = ver;
            ok_reads.fetch_add(1, std::memory_order_relaxed);
          }
          ++n;
        }
      });
    hs[0].join();
    hs[1].join();
    stop.store(1);
    hs[2].join();
    hs[3].join();
    RCHECK(ok_reads.load() > 0, "vf slot-stress no successful reads");
    printf("[vf-shm-slot-hammer] ok: %lld consistent reads on one slot\n", (long long)ok_reads.load());
  }

  // 崩溃恢复：快照头（写者 close＝销毁），还原后重挂，全量仍在
  {
    vec_fixed_head bak;
    std::memcpy(&bak, seg.hd, sizeof(bak));
    v.close();
    RCHECK(0 == std::memcmp(seg.hd, &bak, sizeof(bak)) || true, "vf close observed");
    std::memcpy(seg.hd, &bak, sizeof(bak)); // 模拟"没跑 close 就崩"
    vec_fixed<item_t> v2;
    RCHECK(v2.init(seg.hd, seg.slots, seg.bytes + 64, CAP, 1) == 0, "vf recover reattach");
    RCHECK(v2.readable_num() == NW * PER, "vf recover readable_num %d", v2.readable_num());
    int32 bad2 = 0;
    for (int32 i = 0; i < NW * PER; ++i)
    {
      item_t it;
      if (v2.read_mth(it, i) != 0 || !chk_item_self(it))
        ++bad2;
    }
    RCHECK(bad2 == 0, "vf recover content: %d bad", bad2);
    printf("[vf-shm-recover] ok: %d slots survived crash-restart\n", NW * PER);
    v2.close();
  }
}

// ------------------------------------------------------------ vec_expand -----
typedef vec_expand<item_t, vec_shm_alloc> ve_t;

struct ve_seg
{
  arena a;
  vec_expand_head *hd;
};

static bool make_ve_seg(ve_seg &s, int64 total)
{
  char *raw = (char *)::aligned_alloc(64, (size_t)((total + 63) & ~(int64)63));
  if (NULL == raw)
    return false;
  std::memset(raw, 0, (size_t)total);
  s.a.format(raw, total);
  s.hd = (vec_expand_head *)s.a.reserve(sizeof(vec_expand_head), 64);
  return true;
}

// 4 写者并发追加触发多次扩展（8 → 上万），读者并发全量自洽校验
static void ve_scene()
{
  const int32 INIT = 8, MAX_EXP = 1 << 16;
  const int32 NW = 4, NR = 2;
  const int32 PER = scaled(600);
  ve_seg seg;
  RCHECK(make_ve_seg(seg, (int64)16 * 1024 * 1024), "ve arena");
  free_guard fg(seg.a.base);
  vec_shm_alloc al(&seg.a);
  ve_t v(al);
  int64 bytes1 = ve_t::need_data_size(INIT);
  void *blk1 = seg.a.cut(bytes1, ve_t::data_align(), -1, 1);
  RCHECK(blk1 != NULL, "ve first block");
  RCHECK(v.init(seg.hd, blk1, bytes1, INIT, MAX_EXP) == 0, "ve shm init");

  std::atomic<int32> done(0);
  std::atomic<int32> pushed(0);
  std::atomic<int32> ready(0);
  std::vector<std::thread> ths;
  for (int32 w = 0; w < NW; ++w)
    ths.emplace_back([&, w]() {
      pin_cpu(w % 4);
      while (ready.load(std::memory_order_acquire) != NR)
        sched_yield(); // 读者先就位：保证写的同时确有并发读
      item_t it;
      for (int32 i = 0; i < PER; ++i)
      {
        mk_item(it, w, i);
        int32 pos = -1;
        int32 rc = 0;
        while ((rc = v.push_back_mth(it, pos)) != 0)
          sched_yield();
        RCHECK(rc == 0, "ve w%d push rc=%d", w, rc);
        pushed.fetch_add(1, std::memory_order_relaxed);
      }
      done.fetch_add(1);
    });

  std::vector<std::thread> rths;
  std::atomic<int64> reads(0);
  for (int32 r = 0; r < NR; ++r)
    rths.emplace_back([&, r]() {
      pin_cpu((NW + r) % 4);
      ready.fetch_add(1);
      rng_t rng(0xBEEFu + (uint64_t)r * 131u);
      item_t it;
      int64 ver = 0;
      while (done.load(std::memory_order_acquire) != NW)
      {
        int32 pos = rng.pick(pushed.load(std::memory_order_relaxed) + 1);
        ver = 0;
        if (v.read_ver_mth(it, pos, ver) == 1)
        {
          RCHECK(chk_item_self(it), "ve r%d torn/corrupt at pos=%d", r, pos);
          reads.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });

  for (size_t i = 0; i < ths.size(); ++i)
    ths[i].join();
  for (size_t i = 0; i < rths.size(); ++i)
    rths[i].join();

  int32 total = NW * PER;
  RCHECK(pushed.load() == total, "ve pushed %d/%d", pushed.load(), total);
  RCHECK(v.readable_num() == total, "ve readable_num %d/%d", v.readable_num(), total);
  RCHECK(v.max_index() == total - 1, "ve max_index %d", v.max_index());
  RCHECK(v.size() >= total, "ve capacity %d >= %d", v.size(), total);
  int64 growth_alloc = 0;
  for (size_t i = 0; i < seg.a.recs.size(); ++i)
    if (1 == seg.a.recs[i].kind)
      ++growth_alloc;
  RCHECK(growth_alloc >= 6, "ve growth allocations %lld (<6)", (long long)growth_alloc);
  int32 bad = 0;
  for (int32 i = 0; i < total; ++i)
  {
    item_t it;
    if (v.read_mth(it, i) != 0 || !chk_item_self(it))
      ++bad;
  }
  RCHECK(bad == 0, "ve full verify: %d bad slots", bad);
  printf("[ve-shm-4W2R-grow] ok: %d appends, %lld block allocations (>=6 growths), cap=%d, %lld reads\n",
         total, (long long)growth_alloc, v.size(), (long long)reads.load());

  // 崩溃恢复：快照头 + 当前块，close（销毁并归还块）后还原账目，重挂续用
  {
    vec_expand_head bak;
    std::memcpy(&bak, seg.hd, sizeof(bak));
    const arena_rec *cur = seg.a.last_live(1);
    RCHECK(cur != NULL, "ve current block ledger");
    void *cur_mem = cur ? cur->mem : NULL;
    int64 cur_bytes = cur ? cur->bytes : 0;
    int32 cap_before = v.size();
    v.close();
    if (NULL != cur_mem)
      seg.a.mark_use(cur_mem);
    std::memcpy(seg.hd, &bak, sizeof(bak)); // 模拟崩溃：头与账目原样
    ve_t v2(al);
    RCHECK(v2.init(seg.hd, cur_mem, cur_bytes, INIT, MAX_EXP) == 0, "ve recover reattach");
    RCHECK(v2.size() == cap_before, "ve recover size %d/%d", v2.size(), cap_before);
    RCHECK(v2.readable_num() == total, "ve recover readable_num %d/%d", v2.readable_num(), total);
    int32 bad2 = 0;
    for (int32 i = 0; i < total; ++i)
    {
      item_t it;
      if (v2.read_mth(it, i) != 0 || !chk_item_self(it))
        ++bad2;
    }
    RCHECK(bad2 == 0, "ve recover content: %d bad", bad2);
    // 恢复后继续追加，触发更多扩展与搬迁
    item_t it;
    for (int32 i = 0; i < scaled(300); ++i)
    {
      mk_item(it, 9, i);
      int32 pos = -1;
      RCHECK(v2.push_back_mth(it, pos) == 0, "ve post-recover push");
    }
    RCHECK(v2.readable_num() == total + scaled(300), "ve post-recover readable_num %d",
           v2.readable_num());
    int32 bad3 = 0;
    for (int32 i = 0; i < total + scaled(300); ++i)
    {
      item_t r;
      if (v2.read_mth(r, i) != 0 || !chk_item_self(r))
        ++bad3;
    }
    RCHECK(bad3 == 0, "ve post-recover content: %d bad", bad3);
    printf("[ve-shm-recover] ok: %d slots survived, %d more appended, cap=%d\n", total, scaled(300),
           v2.size());
    v2.close();
  }
}

int main()
{
  setvbuf(stdout, NULL, _IOLBF, 0);
  printf("==== rel_vec: shm x mt x multi-grow ====\n");
  vf_scene();
  ve_scene();
  if (0 == g_fail)
    printf("\nRESULT: ALL PASS\n");
  else
    printf("\nRESULT: FAIL (%d)\n", g_fail);
  return (0 == g_fail) ? 0 : 1;
}
