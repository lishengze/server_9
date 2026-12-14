#pragma once

/**
 * @file rel_util.h
 * @brief 可靠性测试公共件：判定宏、可记账共享内存竞技场、线程/校验辅助
 *
 * 竞技场语义：只增不减的 bump 分配，按"记录"记账（地址/大小/槽位号/在用
 * 标记/类别）。供给器把块交给容器时登记，容器归还时只置"不在用"——内存
 * 不回收，符合共享内存段"块内存由使用方管理"的真实形态。崩溃恢复模拟：
 * 快照记录表与描述头裸字节，正常 close（销毁式）后还原，即"进程未跑 close
 * 就死掉"。
 */

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <functional>
#include <mutex>
#include <pthread.h>
#include <set>
#include <thread>
#include <vector>

#ifdef __linux__
#include <sys/mman.h>
#include <unistd.h>
#endif

static int g_fail = 0;

#define RCHECK(cond, ...)                                                      \
  do                                                                           \
  {                                                                            \
    if (!(cond))                                                               \
    {                                                                          \
      printf("FAIL %s:%d ", __FILE__, __LINE__);                               \
      printf(__VA_ARGS__);                                                     \
      printf("\n");                                                            \
      fflush(stdout);                                                          \
      ++g_fail;                                                                \
    }                                                                          \
  } while (0)

namespace rel
{
typedef int64_t r64;
typedef int32_t r32;

// ---------------------------------------------------------------- 竞技场 ----
struct arena_rec
{
  void *mem;
  r64 bytes;
  r32 pos;     ///< 容器侧槽位号（无此概念者填 -1）
  r32 kind;  ///< 1=数据块/池块 2=哈希目录页 0=其它
  r32 in_use;
};

/**
 * @brief 共享段内的手工供给器：游标分配 + 逐块账本
 *
 * 多线程用例（vec_expand / pool_expand / hashmap_expand 的写线程）会在扩容
 * 时刻并发调用 cut / give_back / live_num，故账本与游标用互斥量串行化：
 * 扩容本身是低频事件，锁开销不影响并发读写的压力密度。
 * 注意 recs 直读（用例在 join 之后做账目核对）不持锁，仅限单线程阶段。
 */
struct arena
{
  char *base;
  r64 cap;
  r64 off;
  std::vector<arena_rec> recs;
  mutable std::mutex mu;

  arena() : base(NULL), cap(0), off(0) {}

  void format(char *mem, r64 bytes)
  {
    std::lock_guard<std::mutex> g(mu);
    base = mem;
    cap = bytes;
    off = 0;
    recs.clear();
  }

  /** 预留固定区域（描述头等）：只推进游标，不记账 */
  void *reserve(r64 bytes, size_t align)
  {
    std::lock_guard<std::mutex> g(mu);
    r64 start = (off + (r64)align - 1) & ~((r64)align - 1);
    if (start + bytes > cap)
      return NULL;
    void *m = base + start;
    off = start + bytes;
    return m;
  }

  /** 按对齐从游标切一块并记账；失败返回 NULL */
  void *cut(r64 bytes, size_t align, r32 pos, r32 kind)
  {
    std::lock_guard<std::mutex> g(mu);
    r64 start = (off + (r64)align - 1) & ~((r64)align - 1);
    if (bytes <= 0 || start + bytes > cap)
      return NULL;
    void *m = base + start;
    off = start + bytes;
    arena_rec r;
    r.mem = m;
    r.bytes = bytes;
    r.pos = pos;
    r.kind = kind;
    r.in_use = 1;
    recs.push_back(r);
    return m;
  }

  /** 归还：只置不在用（内存留在段内） */
  void give_back(void *mem)
  {
    std::lock_guard<std::mutex> g(mu);
    for (size_t i = 0; i < recs.size(); ++i)
      if (recs[i].mem == mem && recs[i].in_use)
      {
        recs[i].in_use = 0;
        return;
      }
  }

  /** 恢复：把一条记录重新置为在用（崩溃恢复模拟时还原供给方账本） */
  void mark_use(void *mem)
  {
    std::lock_guard<std::mutex> g(mu);
    for (size_t i = 0; i < recs.size(); ++i)
      if (recs[i].mem == mem)
      {
        recs[i].in_use = 1;
        return;
      }
  }

  bool inside(const void *p) const
  {
    return (const char *)p >= base && (const char *)p < base + cap;
  }

  r64 live_num(r32 kind) const
  {
    std::lock_guard<std::mutex> g(mu);
    r64 n = 0;
    for (size_t i = 0; i < recs.size(); ++i)
      if (recs[i].in_use && recs[i].kind == kind)
        ++n;
    return n;
  }

  /** 最近一块在某类中的在用记录（哈希目录页/向量当前块定位用）。
   *  返回指向账本内部的指针，须在无并发扩容的阶段（join 之后）使用。 */
  const arena_rec *last_live(r32 kind) const
  {
    std::lock_guard<std::mutex> g(mu);
    for (size_t i = recs.size(); i > 0; --i)
      if (recs[i - 1].in_use && recs[i - 1].kind == kind)
        return &recs[i - 1];
    return NULL;
  }
};

// ------------------------------------------------------- 跨进程共享映射 ----
/**
 * @brief 建一段真正跨进程共享的匿名映射（fork 后父子同物理页）
 *
 * 堆内存 fork 后是写时复制，父子各改各的，测不出"多进程共享段"。凡要
 * 验证跨进程读写/重启恢复的用例，共享段一律走本函数建立。
 */
inline char *map_shared(r64 bytes)
{
#ifdef __linux__
  void *m = ::mmap(NULL, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (MAP_FAILED == m)
    return NULL;
  std::memset(m, 0, (size_t)bytes);
  return (char *)m;
#else
  (void)bytes;
  return NULL;
#endif
}

inline void unmap_shared(char *p, r64 bytes)
{
#ifdef __linux__
  if (NULL != p)
    ::munmap((void *)p, (size_t)bytes);
#else
  (void)p;
  (void)bytes;
#endif
}

// -------------------------------------------------------- 段内存托管 ----//
// 段内存一律由 guard 托管：声明位置必须早于所有挂在段上的容器实例，这样
// 容器先析构（各自的 close 还能合法读描述头），段内存最后释放。手工在函数
// 末尾 free/munmap 会让容器析构读到已释放内存（ASan 报 heap-use-after-free，
// 或 munmap 后静默踩空）。
struct free_guard
{
  void *p;
  explicit free_guard(void *q) : p(q) {}
  ~free_guard() { std::free(p); }
  free_guard(const free_guard &) = delete;
  free_guard &operator=(const free_guard &) = delete;
};

struct unmap_guard
{
  char *p;
  r64 n;
  unmap_guard(char *q, r64 b) : p(q), n(b) {}
  ~unmap_guard() { unmap_shared(p, n); }
  unmap_guard(const unmap_guard &) = delete;
  unmap_guard &operator=(const unmap_guard &) = delete;
};

// ------------------------------------------------------------ 供给器适配 ----

/** vec_expand 供给契约：alloc(3 参)/release(3 参) */
struct vec_shm_alloc
{
  arena *a;
  explicit vec_shm_alloc(arena *p = NULL) : a(p) {}
  r64 alloc(void *&o_buf, r64 bytes, size_t align)
  {
    void *m = a->cut(bytes, align, -1, 1);
    o_buf = m;
    return (NULL == m) ? 0 : bytes;
  }
  void release(void *buf, r64, size_t)
  {
    if (NULL != buf)
      a->give_back(buf);
  }
};

/** pool_expand 供给契约：alloc/release 均带 block_pos（4 参） */
struct pool_shm_alloc
{
  arena *a;
  explicit pool_shm_alloc(arena *p = NULL) : a(p) {}
  r64 alloc(void *&o_buf, r64 bytes, size_t align, r32 block_pos)
  {
    void *m = a->cut(bytes, align, block_pos, 1);
    o_buf = m;
    return (NULL == m) ? 0 : bytes;
  }
  void release(void *buf, r64, size_t, r32)
  {
    if (NULL != buf)
      a->give_back(buf);
  }
};

/**
 * hashmap_expand 双契约：篮子页 bask_alloc/bask_release（3 参）+ 池块
 * alloc/release（4 参），一份实例两用（文档允许并推荐）。
 */
struct hash_shm_alloc
{
  arena *a;
  explicit hash_shm_alloc(arena *p = NULL) : a(p) {}

  r64 bask_alloc(void *&o_buf, r64 bytes, size_t align)
  {
    void *m = a->cut(bytes, align, -1, 2);
    o_buf = m;
    return (NULL == m) ? 0 : bytes;
  }
  void bask_release(void *buf, r64, size_t)
  {
    if (NULL != buf)
      a->give_back(buf);
  }
  r64 alloc(void *&o_buf, r64 bytes, size_t align, r32 block_pos)
  {
    void *m = a->cut(bytes, align, block_pos, 1);
    o_buf = m;
    return (NULL == m) ? 0 : bytes;
  }
  void release(void *buf, r64, size_t, r32)
  {
    if (NULL != buf)
      a->give_back(buf);
  }
};

// ------------------------------------------------------------ 校验辅助 ------

/** 通用校验条目：自描述（写者号+序号+派生填充），单条即可验"无撕裂/无错配" */
struct msg_item
{
  r64 t;
  r32 wrid;
  r32 seq;
  char pad[48];
};

inline void mk_item(msg_item &m, r32 wrid, r32 seq)
{
  m.t = (r64)0x5A5A000000000000LL + ((r64)wrid << 32) + seq;
  m.wrid = wrid;
  m.seq = seq;
  for (r32 i = 0; i < 48; ++i)
    m.pad[i] = (char)(((uint32_t)wrid * 7u + (uint32_t)seq * 11u + (uint32_t)i) & 0xffu);
}

inline bool chk_item(const msg_item &m, r32 wrid, r32 seq)
{
  if (m.t != (r64)0x5A5A000000000000LL + ((r64)wrid << 32) + seq || m.wrid != wrid || m.seq != seq)
    return false;
  for (r32 i = 0; i < 48; ++i)
    if (m.pad[i] != (char)(((uint32_t)wrid * 7u + (uint32_t)seq * 11u + (uint32_t)i) & 0xffu))
      return false;
  return true;
}

/** 自校验：条目内部字段须自洽（无需外部期望表，适合并发读校验） */
inline bool chk_item_self(const msg_item &m)
{
  return chk_item(m, m.wrid, m.seq);
}

/** 每写者一个"已见"位图：断言序号恰一次（丢/重都落空） */
struct seen_bits
{
  std::vector<unsigned char> b;
  r32 n;
  explicit seen_bits(r32 cap = 0) : b((size_t)cap, 0), n(0) {}
  void reset(r32 cap)
  {
    b.assign((size_t)cap, 0);
    n = 0;
  }
  bool put(r64 seq)
  {
    if (seq < 0 || seq >= (r64)b.size())
      return false;
    // 多读者共用同一写者的位图（ccw 多读者各抢各的格，可能记录同一写者的
    // 不同序号），故按原子交换判重、原子计数：测试账本自身不得有数据竞争
    if (__atomic_exchange_n(&b[(size_t)seq], (unsigned char)1, __ATOMIC_RELAXED))
      return false;
    __atomic_fetch_add(&n, 1, __ATOMIC_RELAXED);
    return true;
  }
  r64 count() const
  {
    r64 c = 0;
    for (size_t i = 0; i < b.size(); ++i)
      c += __atomic_load_n(&b[i], __ATOMIC_RELAXED) ? 1 : 0;
    return c;
  }
};

/** 确定性 PRNG（xorshift）：各线程独立种子，复现友好 */
struct rng_t
{
  uint64_t s;
  explicit rng_t(uint64_t seed = 88172645463325252ULL) : s(seed ? seed : 1) {}
  uint64_t next()
  {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
  }
  r32 pick(r32 n)
  {
    return (n <= 0) ? 0 : (r32)(next() % (uint64_t)n);
  }
};

inline r32 scaled(r32 n)
{
  const char *s = std::getenv("SCALE");
  double k = (NULL == s) ? 1.0 : std::atof(s);
  if (k <= 0)
    k = 1.0;
  r32 v = (r32)((double)n * k);
  return v < 1 ? 1 : v;
}

inline void pin_cpu(int cpu)
{
#ifdef __linux__
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
#else
  (void)cpu;
#endif
}

/**
 * @brief 卡死探测：progress 超过 secs 秒不动就打印现场并 _Exit(4)
 *
 * 并发用例宁可"快速失败并带现场"也不要静默挂死：挂死只能靠外层 timeout
 * 杀，日志全被缓冲吞掉，看不出卡在哪一环。用例在每条被处理条目上
 * prog.fetch_add(1)，探测线程只做只读观察，无锁无竞争放大。
 */
struct stall_watch
{
  std::atomic<int64_t> prog;
  std::atomic<int32_t> stopf;
  std::thread th;
  std::function<void()> dump;

  stall_watch() : prog(0), stopf(0) {}

  void start(const char *tag, int secs)
  {
    th = std::thread([this, tag, secs]() {
      int64_t last = -1;
      int idle = 0;
      while (0 == stopf.load(std::memory_order_acquire))
      {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        int64_t cur = prog.load(std::memory_order_relaxed);
        if (cur != last)
        {
          last = cur;
          idle = 0;
          continue;
        }
        if (++idle >= secs * 10)
        {
          printf("[STALL] %s: %d 秒无进展 (progress=%lld)\n", tag, secs, (long long)cur);
          if (dump)
            dump();
          fflush(stdout);
          std::_Exit(4);
        }
      }
    });
  }

  void bump() { prog.fetch_add(1, std::memory_order_relaxed); }

  ~stall_watch()
  {
    stopf.store(1, std::memory_order_release);
    if (th.joinable())
      th.join();
  }
};

} // namespace rel
