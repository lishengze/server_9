// 临时诊断装置：que_ccw_buf 1 写 1 读（write_mth + read_get/read_cmt）
// 目的：卡死时把 head 内 wrpos/wrcmt/rdcmt/roundend 与两侧进度打出来。
// 说明：仅复用 que_comm_head 的公开结构（que_comm.h），head 是
//       que_ccw_buf 的首个成员，故按首指针取回。
#include "que_ccw_buf.h"
#include "que_comm.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

using namespace lb_common;

static int32 g_scale_pct = 100;

static int32 len_of(int32 wrid, int32 seq)
{
  return 24 + (int32)(((uint32_t)wrid * 37u + (uint32_t)seq * 53u) % 197u);
}

int main(int argc, char **argv)
{
  int32 per = (argc > 1) ? atoi(argv[1]) : 8000;
  int64 cap = (argc > 2) ? atoll(argv[2]) : 8192;
  int32 limit_s = (argc > 3) ? atoi(argv[3]) : 10;

  que_ccw_buf q;
  if (q.init(cap, 8) != 0)
  {
    printf("init fail\n");
    return 2;
  }
  que_comm_head *h = *(que_comm_head **)(void *)&q;

  std::atomic<int32> wdone(0), rdone(0);
  std::atomic<int64> wpos{0}, nget{0}, nrd{0};

  std::thread tw([&]() {
    char b[256];
    for (int32 s = 0; s < per; ++s)
    {
      int32 len = len_of(0, s);
      memset(b, (int)(s & 0xff), (size_t)len);
      for (;;)
      {
        int64 pos = q.write_mth(b, len);
        if (pos > 0)
        {
          wpos.store(pos, std::memory_order_relaxed);
          break;
        }
        CPU_PAUSE();
      }
    }
    wdone.store(1, std::memory_order_release);
  });

  std::thread tr([&]() {
    char *d = NULL;
    for (;;)
    {
      int64 pos = q.read_get(d);
      if (pos > 0)
      {
        nrd.fetch_add(1, std::memory_order_relaxed);
        q.read_cmt();
        continue;
      }
      if (wdone.load(std::memory_order_acquire))
      {
        pos = q.read_get(d);
        if (pos == 0)
          break;
        nrd.fetch_add(1, std::memory_order_relaxed);
        q.read_cmt();
        continue;
      }
      CPU_PAUSE();
    }
    rdone.store(1, std::memory_order_release);
  });

  for (int32 i = 0; i < limit_s; ++i)
  {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    if (wdone.load() && rdone.load())
      break;
    printf("t=%ds wrpos=%lld wrcmt=%lld rdcmt=%lld roundend=%lld "
           "used=%lld free=%lld wpos=%lld got=%lld read=%lld\n",
           i + 1, (long long)atomic_load64(&h->wrpos), (long long)atomic_load64(&h->wrcmt),
           (long long)atomic_load64(&h->rdcmt), (long long)atomic_load64(&h->roundend),
           (long long)q.get_used(), (long long)q.get_free(), (long long)wpos.load(),
           (long long)nget.load(), (long long)nrd.load());
    fflush(stdout);
  }
  bool stuck = !(wdone.load() && rdone.load());
  if (stuck)
  {
    printf("STUCK wrpos=%lld wrcmt=%lld rdcmt=%lld roundend=%lld wpos=%lld read=%lld\n",
           (long long)atomic_load64(&h->wrpos), (long long)atomic_load64(&h->wrcmt),
           (long long)atomic_load64(&h->rdcmt), (long long)atomic_load64(&h->roundend),
           (long long)wpos.load(), (long long)nrd.load());
    return 3;
  }
  printf("OK per=%d cap=%lld read=%lld\n", per, (long long)cap, (long long)nrd.load());
  q.close();
  return 0;
}
