// 临时诊断装置：que_ccw_fixed 多写者 mth 卡死/丢数据的现场取证
//
// 目的：判断 wrcmt 冻结时，冻结位置上的完成牌到底是不是已发布。
//   - seq == 期望位置  → 条目已发布却没人再推进 wrcmt（提交链无人收尾）
//   - seq == 0/旧一圈  → 该位置的写者没能发布（写者侧/占位侧问题）
// 用手工 shm 段布局（自己持有 pbuf）以便直接读牌，不依赖类内私有成员。
#include "que_ccw_fixed.h"
#include "que_comm.h"

#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <thread>
#include <cstdlib>
#include <vector>
#include <chrono>

using namespace lb_common;

struct item
{
  int64_t seq;
  char pad[56];
};

static item *g_pbuf = NULL;
static int64_t g_mask = 0;
static int64_t g_stride = 0; // 每项步长 = sizeof(m_iterm) = 8 + sizeof(item)

static int64_t seq_at(int64_t pos) { return *(int64_t *)((char *)g_pbuf + (pos & g_mask) * g_stride); }

int main(int argc, char **argv)
{
  int32_t nw = (argc > 1) ? atoi(argv[1]) : 4;
  int32_t per = (argc > 2) ? atoi(argv[2]) : 1200;
  int64_t cap = (argc > 3) ? atoll(argv[3]) : 8192;
  int32_t limit_s = (argc > 4) ? atoi(argv[4]) : 3;

  int64_t bytes = que_ccw_fixed<item>::need_buf_size(cap);
  void *hdm = aligned_alloc(64, (sizeof(que_comm_head) + 63) & ~(size_t)63);
  void *qum = aligned_alloc(64, (size_t)((bytes + 63) & ~(int64_t)63));
  if (NULL == hdm || NULL == qum)
    return 2;
  memset(hdm, 0, sizeof(que_comm_head));
  memset(qum, 0, (size_t)bytes);
  g_pbuf = (item *)qum;
  g_stride = bytes / (int64_t)(1L << comm_utils::calc_power(cap));

  que_ccw_fixed<item> q;
  if (q.init((que_comm_head *)hdm, qum, bytes, cap, 1, 0) != 0)
  {
    printf("init fail\n");
    return 2;
  }
  que_comm_head *h = (que_comm_head *)hdm;
  g_mask = h->mask;

  std::atomic<int32_t> done(0);
  std::vector<std::atomic<int32_t> *> prog((size_t)nw);
  std::vector<std::thread> ths;
  for (int32_t w = 0; w < nw; ++w)
  {
    prog[(size_t)w] = new std::atomic<int32_t>(0);
    ths.emplace_back([&, w]() {
      item m;
      for (int32_t s = 0; s < per; ++s)
      {
        memset(&m, 0, sizeof(m));
        m.seq = ((int64_t)w << 32) | s;
        for (;;)
        {
          int64_t pos = q.write_mth(m);
          if (pos > 0)
            break;
          std::this_thread::yield();
        }
        prog[(size_t)w]->store(s + 1, std::memory_order_relaxed);
      }
      done.fetch_add(1);
    });
  }
  std::atomic<int64_t> rd(0);
  std::thread tr([&]() {
    item m;
    for (;;)
    {
      if (q.pop_mth(&m) > 0)
      {
        rd.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      if (done.load(std::memory_order_acquire) == nw)
      {
        if (q.pop_mth(&m) == 0)
          break;
        rd.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      std::this_thread::yield();
    }
  });

  bool stuck = true;
  for (int32_t i = 0; i < limit_s; ++i)
  {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    int64_t a = atomic_load64(&h->wrpos), b = atomic_load64(&h->wrcmt);
    int64_t c = atomic_load64(&h->rdpos), d = atomic_load64(&h->rdcmt);
    printf("t=%ds wrpos=%lld wrcmt=%lld rdpos=%lld rdcmt=%lld read=%lld wrote=[",
           i + 1, (long long)a, (long long)b, (long long)c, (long long)d,
           (long long)rd.load());
    for (int32_t w = 0; w < nw; ++w)
      printf("%d ", prog[(size_t)w]->load());
    printf("]\n");
    fflush(stdout);
    if (done.load() == nw && rd.load() == (int64_t)nw * per)
    {
      stuck = false;
      break;
    }
  }

  int64_t wcmt = atomic_load64(&h->wrcmt);
  int64_t wpos = atomic_load64(&h->wrpos);
  printf("FINAL wrpos=%lld wrcmt=%lld gap=%lld published=%lld read=%lld\n", (long long)wpos,
         (long long)wcmt, (long long)(wpos - wcmt), (long long)wcmt, (long long)rd.load());
  printf("wrcmt 起的连续 8 格完成牌（期望值=位置号）:\n");
  for (int32_t k = 0; k < 8; ++k)
  {
    int64_t pos = wcmt + k;
    printf("  pos=%lld slot=%lld seq=%lld %s\n", (long long)pos, (long long)(pos & g_mask),
           (long long)seq_at(pos), (seq_at(pos) == pos) ? "(已发布)" : "(未发布/旧牌)");
  }
  {
    int64_t lo = wcmt, hi = wpos;
    int64_t pub = 0, unpub = 0, stale = 0;
    int64_t first_gap = -1;
    for (int64_t p = lo; p < hi; ++p)
    {
      int64_t s = seq_at(p);
      if (s == p)
      {
        ++pub;
        if (first_gap >= 0)
          continue;
      }
      else
      {
        ++unpub;
        if (s != 0)
          ++stale;
        if (first_gap < 0)
          first_gap = p;
      }
    }
    printf("未提交区间 [%lld, %lld): 已发布=%lld 未发布=%lld(其中旧牌=%lld) 首个未发布=%lld\n",
           (long long)lo, (long long)hi, (long long)pub, (long long)unpub, (long long)stale,
           (long long)first_gap);
  }
  printf("最后一格已占位槽的牌: pos=%lld seq=%lld\n", (long long)(wpos - 1),
         (long long)seq_at(wpos - 1));

  if (stuck)
  {
#ifdef QUE_DBG_TRACE
    // 插桩版才有事件环：合并各线程流水，按 rdtsc 排序后打印冻结前最后一段
    std::vector<que_dbg_ev> all;
    int32_t nth = __atomic_load_n(que_dbg_nth(), __ATOMIC_RELAXED);
    for (int32_t t = 0; t < nth; ++t)
    {
      que_dbg_tl *b = que_dbg_all[t];
      if (NULL == b)
        continue;
      int32_t n = b->n;
      int32_t cnt = (n < (1 << 14)) ? n : (1 << 14);
      for (int32_t i = n - cnt; i < n; ++i)
        all.push_back(b->ev[i & ((1 << 14) - 1)]);
    }
    std::sort(all.begin(), all.end(),
              [](const que_dbg_ev &x, const que_dbg_ev &y) { return x.tsc < y.tsc; });
    size_t total = all.size(), show = (total < 300) ? total : 300;
    printf("=== 决策流水最后 %zu 条（合并后共 %zu）===\n", show, total);
    printf("tsc_delta   tid act        a        b        c\n");
    printf("  1=发布 2=进入 3=扫链 4=CAS成功 5=CAS失败 6=放弃(p<cmt) 7=扫不动 8=tctl-break\n");
    unsigned long long base = all[total - show].tsc;
    for (size_t i = total - show; i < total; ++i)
    {
      const que_dbg_ev &e = all[i];
      printf("%10llu %3d %3d %8lld %8lld %8lld\n", e.tsc - base, e.tid, e.act, (long long)e.a,
             (long long)e.b, (long long)e.c);
    }
    fflush(stdout);
#endif
    printf("STUCK\n");
    exit(3); // 不 join，直接退出（工作线程仍在自旋）
  }
  tr.join();
  for (size_t i = 0; i < ths.size(); ++i)
    ths[i].join();
  printf("OK read=%lld\n", (long long)rd.load());
  return 0;
}
