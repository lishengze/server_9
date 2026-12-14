// pool_expand 功能验证件（四场景 + 扩块/归还/槽位复用/重启恢复/账本校验）
// 编译：g++ -std=c++17 -I../include pe_check.cpp -o /tmp/pe_check -pthread -O2 -Wall -Wextra -Wshadow
#include "pool_expand.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

using namespace lb_common;

static int g_fail = 0;
#define CHECK(cond, msg)                                                       \
  do                                                                           \
  {                                                                            \
    if (!(cond))                                                               \
    {                                                                          \
      printf("FAIL %s:%d %s\n", __FILE__, __LINE__, msg);                      \
      g_fail++;                                                                \
    }                                                                          \
  } while (0)

// ---------- 测试数据项：平凡可复制，带模式校验 ----------
struct item_t
{
  int64 mark;
  int32 no;
  char pad[84];
};
static void item_fill(item_t *p, int32 pos) { p->mark = 0x1234567800000000LL + pos; p->no = pos; }
static bool item_ok(const item_t *p, int32 pos) { return p->mark == 0x1234567800000000LL + pos && p->no == pos; }

// 16 字节对齐变体（块对齐口径验证）
struct alignas(16) item16_t
{
  int64 mark;
  int32 no;
  char pad[76];
};

// ---------- 假共享内存管理器：arena 切块 + 账本（pos -> 块） ----------
class fake_shm_mgr
{
public:
  struct rec_t
  {
    void *mem;
    int64 size;
    int32 pos;
    bool in_use;
  };
  std::vector<char> arena;
  std::mutex ledger_lock;
  int64 off = 0;
  std::vector<rec_t> recs; // 账本：含已收回记录（in_use 区分），重启枚举只取在用

  // arena 前 4K 保留给描述头（块从其后切，别压了头）
  explicit fake_shm_mgr(int64 bytes) : arena((size_t)bytes, 0) { off = 4096; }

  int64 alloc(void *&o_buf, int64 bytes, size_t align, int32 block_pos)
  {
    std::lock_guard<std::mutex> guard(ledger_lock);
    int64 start = (off + (int64)align - 1) & ~((int64)align - 1);
    if (start + bytes > (int64)arena.size())
    {
      o_buf = NULL;
      return 0;
    }
    void *mem = arena.data() + start;
    off = start + bytes;
    recs.push_back(rec_t{mem, bytes, block_pos, true});
    o_buf = mem;
    return bytes;
  }

  void release(void *buf)
  {
    std::lock_guard<std::mutex> guard(ledger_lock);
    for (auto &r : recs)
      if (r.mem == buf && r.in_use)
      {
        r.in_use = false;
        return;
      }
  }

  // 在写者停用时保存页和块账，清理本地句柄后恢复崩溃瞬间的内容。
  template <typename Pool>
  void simulate_crash(Pool &pool)
  {
    const auto saved_pages = arena;
    const auto saved_records = recs;
    pool.close();
    std::memcpy(arena.data(), saved_pages.data(), arena.size());
    recs = saved_records;
  }

  // 重启时使用方从账本枚举"本池的块"（带槽位号）
  std::vector<pool_block_inargv> ledger()
  {
    std::vector<pool_block_inargv> v;
    for (auto &r : recs)
      if (r.in_use)
        v.push_back(pool_block_inargv{r.pos, r.size, r.mem});
    return v;
  }

  // 最近的在用记录的槽位号（验证 alloc 第 4 参真的传到了供给方）
  int32 last_pos()
  {
    for (int64 i = (int64)recs.size() - 1; i >= 0; i--)
      if (recs[(size_t)i].in_use)
        return recs[(size_t)i].pos;
    return -1;
  }

  int64 live_num()
  {
    int64 n = 0;
    for (auto &r : recs)
      if (r.in_use)
        n++;
    return n;
  }
};

// 供给器：包装管理器（带状态供给方——按 block_pos 记账）
struct shm_alloc_t
{
  fake_shm_mgr *mgr;
  int64 alloc(void *&o_buf, int64 bytes, size_t align, int32 block_pos) { return mgr->alloc(o_buf, bytes, align, block_pos); }
  void release(void *buf, int64, size_t, int32) { mgr->release(buf); } // 四参契约：末位 block_pos 由池记账，自管供给器不用
};

// 受控失败供给器（堆）：ok_num 用尽后拒绝供给
struct flaky_alloc_t
{
  int32 ok_num = 0;   // 还能成功几次
  int64 real_extra = 0; // 实返附加字节（非同款块测试）
  int64 alloc(void *&o_buf, int64 bytes, size_t align, int32)
  {
    if (ok_num <= 0)
    {
      o_buf = NULL;
      return 0;
    }
    ok_num--;
    void *p = NULL;
    if (0 != ::posix_memalign(&p, align, (size_t)bytes))
    {
      o_buf = NULL;
      return 0;
    }
    o_buf = p;
    return bytes + real_extra;
  }
  void release(void *buf, int64, size_t, int32)
  {
    if (buf)
      ::free(buf);
  }
};

// ==================== T1 堆·单线程：基本收发、容量顶、复用 ====================
static void t1_heap_single()
{
  pool_expand<item_t> p;
  CHECK(p.init(8, 100) == 0, "init");
  CHECK(p.is_inited(), "is_inited");
  CHECK(p.size() == 104, "size=ceil(100/8)*8=104");

  std::vector<int32> pos;
  std::set<int32> uniq;
  for (int32 i = 0; i < 104; i++)
  {
    item_t *b = NULL;
    int32 r = p.take(b);
    CHECK(r >= 0, "take");
    if (r < 0)
      break;
    CHECK((int32)uniq.count(r) == 0, "号不重复");
    uniq.insert(r);
    item_fill(b, r);
    CHECK(p.pos2buf(r) == b, "pos2buf 往返");
    CHECK(item_ok(p.pos2buf(r), r), "数据模式");
    pos.push_back(r);
  }
  item_t *b = NULL;
  CHECK(p.take(b) == LBERR_OBJ_IS_FULL, "容量顶报满");
  CHECK(p.used_block_num() == 13 && p.free_block_num() == 0, "占满块账");

  for (auto v : pos)
    p.release(v);
  CHECK(p.used_block_num() == 0, "全还后活块清零");
  CHECK(p.free_block_num() == 13, "全还后块余量满");

  // 再来一轮：块重新申请，号域复用
  for (int32 i = 0; i < 40; i++)
  {
    item_t *b2 = NULL;
    int32 r = p.take(b2);
    CHECK(r >= 0 && r < 104, "复用后号域仍在容量内");
    if (r >= 0)
      item_fill(b2, r);
  }
  CHECK(p.used_block_num() == 5, "第二轮占用块");
  p.close();
  CHECK(!p.is_inited(), "close 后未初始化");
  p.close(); // 可重入
  printf("T1 heap-single done\n");
}

// ==================== T2 堆·单线程：空块整块归还 + 槽位复用 ====================
static void t2_block_return()
{
  pool_expand<item_t> p;
  CHECK(p.init(4, 12) == 0, "init"); // 块槽数=3
  CHECK(p.size() == 12, "size");
  std::vector<int32> pos;
  for (int32 i = 0; i < 8; i++) // 两块
  {
    item_t *b = NULL;
    int32 r = p.take(b);
    CHECK(r >= 0, "take");
    item_fill(b, r);
    pos.push_back(r);
  }
  CHECK(p.used_block_num() == 2, "两块在用");
  for (int32 i = 0; i < 4; i++) // 还掉块 0 的全部
    p.release(pos[(size_t)i]);
  CHECK(p.used_block_num() == 1, "空块整块归还");
  // 槽位复用：新块住进旧槽位，号域 [0,4) 复现
  for (int32 i = 0; i < 4; i++)
  {
    item_t *b = NULL;
    int32 r = p.take(b);
    CHECK(r >= 0 && r < 4, "槽位复用（新块在旧槽位）");
    if (r >= 0)
      item_fill(b, r);
  }
  CHECK(p.used_block_num() == 2, "复用后两块");
  for (int32 v : pos)
    p.release(v); // 旧号中 4..7 已全还（块 1 全空已归还），释放忽略
  CHECK(p.used_block_num() == 0, "全部还清");
  p.close();
  printf("T2 block-return done\n");
}

// ==================== T3 堆：供给失败、非同款块 ====================
static void t3_supply_fail()
{
  {
    flaky_alloc_t allocator{1, 0};
    pool_expand<item_t, flaky_alloc_t> p; // 只给 1 块
    CHECK(p.init(4, 100, &allocator) == 0, "init");
    for (int32 i = 0; i < 4; i++)
    {
      item_t *b = NULL;
      CHECK(p.take(b) >= 0, "首块 4 个");
    }
    item_t *b = NULL;
    CHECK(p.take(b) == LBERR_MEM_ALLOC_FAIL, "供给失败如实报");
    CHECK(allocator.ok_num == 0, "池用掉了调用方的块配额");
    CHECK(p.used_block_num() == 1, "失败后块账不乱");
    p.close();
  }
  {
    // 非同款块：第二块实返比首块大 16 → 第二次扩块按供给失败处理
    struct grow_alloc_t
    {
      int32 n = 0;
      int64 alloc(void *&o_buf, int64 bytes, size_t align, int32)
      {
        n++;
        void *q = NULL;
        if (0 != ::posix_memalign(&q, align, (size_t)bytes))
        {
          o_buf = NULL;
          return 0;
        }
        o_buf = q;
        return bytes + (n >= 2 ? 16 : 0); // 第二块起实返变大：非同款
      }
      void release(void *buf, int64, size_t, int32)
      {
        if (buf)
          ::free(buf);
      }
    };
    grow_alloc_t allocator{};
    pool_expand<item_t, grow_alloc_t> p;
    CHECK(p.init(4, 100, &allocator) == 0, "init");
    for (int32 i = 0; i < 4; i++)
    {
      item_t *b = NULL;
      CHECK(p.take(b) >= 0, "首块");
    }
    item_t *b = NULL;
    CHECK(p.take(b) == LBERR_MEM_ALLOC_FAIL, "非同款块按供给失败处理");
    CHECK(allocator.n == 2, "两次申请都经过调用方的供给器");
    CHECK(p.used_block_num() == 1, "失败后块账不乱");
    p.close();
  }
  printf("T3 supply-fail done\n");
}

// ==================== T4 堆·多线程：并发唯一性 + 全还收敛 ====================
static void t4_heap_mth()
{
  pool_expand<item_t> p;
  CHECK(p.init(16, 8192) == 0, "init");
  std::vector<std::thread> ths;
  const int TN = 4;
  std::vector<std::vector<int32>> held((size_t)TN);
  for (int t = 0; t < TN; t++)
  {
    ths.emplace_back([&, t]() {
      std::vector<int32> &mine = held[(size_t)t];
      uint32_t seed = (uint32_t)(t * 7919 + 13);
      for (int i = 0; i < 3000; i++)
      {
        seed = seed * 1103515245 + 12345;
        if ((seed & 0xff) < 140 && (int32)mine.size() < 400)
        {
          item_t *b = NULL;
          int32 r = p.take_mth(b);
          if (r >= 0)
          {
            item_fill(b, r);
            mine.push_back(r);
          }
        }
        else if (!mine.empty())
        {
          seed = seed * 1103515245 + 12345;
          size_t k = (seed >> 8) % mine.size();
          p.release_mth(mine[k]);
          mine[k] = mine.back();
          mine.pop_back();
        }
      }
    });
  }
  for (auto &th : ths)
    th.join();

  // 并发持有的号两两不重（活块内的号栈保证）
  std::set<int32> all;
  for (auto &v : held)
    for (int32 r : v)
    {
      CHECK(all.insert(r).second, "并发持有号不重复");
      CHECK(item_ok(p.pos2buf(r), r), "数据模式未遭破坏");
    }
  for (auto &v : held)
    for (int32 r : v)
      p.release_mth(r);
  CHECK(p.used_block_num() == 0, "全还后收敛");
  p.close();
  printf("T4 heap-mth done\n");
}

// ==================== T5/T6 shm·单线程：首用、重启恢复、账本校验 ====================
static void t5_shm_single_restart()
{
  fake_shm_mgr mgr(1 << 20);
  // 描述头放 arena 开头（对齐 8 满足，前 4K 保留）
  pool_expand_head *hd = reinterpret_cast<pool_expand_head *>(mgr.arena.data());

  std::vector<void *> addr20;
  {
    shm_alloc_t allocator{&mgr};
    pool_expand<item_t, shm_alloc_t> p1;
    std::vector<pool_block_inargv> empty;
    CHECK(p1.init(hd, empty, 8, 64, &allocator) == 0, "shm 首用 init");
    CHECK(p1.is_inited(), "inited");
    CHECK(p1.size() == 64, "size");
    std::vector<int32> pos;
    for (int32 i = 0; i < 20; i++)
    {
      item_t *b = NULL;
      int32 r = p1.take(b);
      CHECK(r >= 0, "take");
      item_fill(b, r);
      pos.push_back(r);
      addr20.push_back(b);
    }
    CHECK(p1.used_block_num() == 3, "三块在用");
    CHECK(mgr.last_pos() == 2, "alloc 第 4 参把槽位号报给管理器");
    // 还掉块 2（号 16..19）：整块归还管理器
    for (int32 i = 16; i < 20; i++)
      p1.release(pos[(size_t)i]);
    CHECK(p1.used_block_num() == 2, "空块归还");
    CHECK(mgr.live_num() == 2, "管理器账上两块");
    mgr.simulate_crash(p1);
  }

  {
    // 重启恢复：新实例按管理器账本挂回
    shm_alloc_t allocator{&mgr};
    pool_expand<item_t, shm_alloc_t> p2;
    std::vector<pool_block_inargv> arr = mgr.ledger();
    CHECK(arr.size() == 2, "账本两块");
    CHECK(p2.init(hd, arr, 8, 64, &allocator) == 0, "重启恢复 init");
    // 存量号地址与数据原样
    for (int32 i = 0; i < 16; i++)
    {
      item_t *b = p2.pos2buf(i);
      CHECK(b == addr20[(size_t)i], "重启后地址不变");
      CHECK(item_ok(b, i), "重启后数据原样");
    }
    CHECK(p2.used_block_num() == 2, "重启后占用块账");
    // 块 2 槽位已回收：新块住进槽位 2
    item_t *b = NULL;
    int32 r = p2.take(b);
    CHECK(r >= 16 && r < 24, "恢复后继续发放（复用槽位 2 的块）");
    CHECK(mgr.last_pos() == 2, "新块在回收槽位 2");
    item_fill(b, r);
    // 全还：三块整块归还，账本清空
    for (int32 i = 0; i < 16; i++)
      p2.release(i);
    p2.release(r);
    CHECK(p2.used_block_num() == 0 && mgr.live_num() == 0, "全还后账本清空");
    mgr.simulate_crash(p2);
  }

  {
    // 空账本恢复：块全无、水线在——槽位账按水线重建，照常发放
    shm_alloc_t allocator{&mgr};
    pool_expand<item_t, shm_alloc_t> p3;
    std::vector<pool_block_inargv> arr = mgr.ledger();
    CHECK(arr.empty(), "空账本");
    CHECK(p3.init(hd, arr, 8, 64, &allocator) == 0, "空账本恢复");
    item_t *b = NULL;
    CHECK(p3.take(b) >= 0, "恢复后发放");
    mgr.simulate_crash(p3);
  }

  // 账本非法输入：槽位号越水线 / 重复 / 大小不符 / 块首错位 / 参数不符
  {
    shm_alloc_t allocator{&mgr};
    pool_expand<item_t, shm_alloc_t> p;
    std::vector<pool_block_inargv> arr = mgr.ledger();
    CHECK(arr.size() == 1, "一块在账");
    std::vector<pool_block_inargv> bad;
    bad.push_back(pool_block_inargv{3, arr[0].block_mem_size, arr[0].block_mem}); // pos 越水线
    CHECK(p.init(hd, bad, 8, 64, &allocator) == LBERR_ARGV_WRONG, "槽位号越水线拒");
    bad.clear();
    bad.push_back(arr[0]);
    bad.push_back(arr[0]);
    CHECK(p.init(hd, bad, 8, 64, &allocator) == LBERR_ARGV_WRONG, "槽位号重复拒");
    bad.clear();
    bad.push_back(pool_block_inargv{arr[0].block_pos, arr[0].block_mem_size + 8, arr[0].block_mem});
    CHECK(p.init(hd, bad, 8, 64, &allocator) == LBERR_ARGV_WRONG, "块大小不符拒");
    bad.clear();
    bad.push_back(pool_block_inargv{arr[0].block_pos, arr[0].block_mem_size, (char *)arr[0].block_mem + 1});
    CHECK(p.init(hd, bad, 8, 64, &allocator) == LBERR_ARGV_WRONG, "块首错位拒");
    CHECK(p.init(hd, arr, 8, 32, &allocator) == LBERR_ARGV_WRONG, "参数与立头不符拒");
    CHECK(p.init(hd, arr, 8, 64, &allocator) == 0, "合法恢复");
    p.close();
  }

  // 首用带块拒收
  {
    fake_shm_mgr mgr2(1 << 16);
    pool_expand_head *hd2 = reinterpret_cast<pool_expand_head *>(mgr2.arena.data());
    shm_alloc_t allocator{&mgr2};
    pool_expand<item_t, shm_alloc_t> p;
    std::vector<pool_block_inargv> arr;
    arr.push_back(pool_block_inargv{0, 128, mgr2.arena.data() + 4096});
    CHECK(p.init(hd2, arr, 8, 64, &allocator) == LBERR_ARGV_WRONG, "首用带块拒");
  }
  printf("T5 shm-single-restart done\n");
}

// ==================== T7 shm：扩块半途"崩溃"（先占位未登记）恢复 ====================
static void t7_shm_crash_gap()
{
  fake_shm_mgr mgr(1 << 18);
  pool_expand_head *hd = reinterpret_cast<pool_expand_head *>(mgr.arena.data());
  {
    // 首块成功；第二块供给失败：水线已推进（占位先行）、账上无此块——崩溃模拟
    struct one_alloc_t
    {
      fake_shm_mgr *mgr;
      int32 ok_num = 1;
      int64 alloc(void *&o_buf, int64 bytes, size_t align, int32 block_pos)
      {
        if (ok_num <= 0)
        {
          o_buf = NULL;
          return 0;
        }
        ok_num--;
        return mgr->alloc(o_buf, bytes, align, block_pos);
      }
      void release(void *buf, int64, size_t, int32) { mgr->release(buf); } // 四参契约：末位 block_pos 由池记账，自管供给器不用
    };
    one_alloc_t allocator{&mgr, 1};
    pool_expand<item_t, one_alloc_t> p;
    std::vector<pool_block_inargv> empty;
    CHECK(p.init(hd, empty, 8, 64, &allocator) == 0, "init");
    for (int32 i = 0; i < 8; i++)
    {
      item_t *b = NULL;
      CHECK(p.take(b) >= 0, "首块 8 个");
      item_fill(b, i);
    }
    item_t *b = NULL;
    CHECK(p.take(b) == LBERR_MEM_ALLOC_FAIL, "第二块供给失败（水线已走到 2）");
    mgr.simulate_crash(p);
  }
  {
    // 恢复：账本只有块 0；水线 2 内缺口槽位 1 重建为空槽，照常复用
    shm_alloc_t allocator{&mgr};
    pool_expand<item_t, shm_alloc_t> p;
    std::vector<pool_block_inargv> arr = mgr.ledger();
    CHECK(arr.size() == 1 && arr[0].block_pos == 0, "账上仅块 0");
    CHECK(p.init(hd, arr, 8, 64, &allocator) == 0, "缺口恢复");
    CHECK(p.used_block_num() == 1, "存量块账完好");
    item_t *b = NULL;
    int32 r = p.take(b);
    CHECK(r >= 8, "缺口槽位照常扩块发放");
    CHECK(mgr.last_pos() == 1, "新块住进缺口槽位 1");
    item_fill(b, r);
    CHECK(item_ok(p.pos2buf(3), 3), "存量数据原样");
    p.release(3);
    p.close();
  }
  printf("T7 shm-crash-gap done\n");
}

// ==================== T8 shm·多线程 + 持号跨重启 ====================
static void t8_shm_mth_restart()
{
  fake_shm_mgr mgr(1 << 20);
  pool_expand_head *hd = reinterpret_cast<pool_expand_head *>(mgr.arena.data());
  std::vector<int32> keep_pos;
  std::vector<item_t *> keep_addr;
  {
    shm_alloc_t allocator{&mgr};
    pool_expand<item_t, shm_alloc_t> p;
    std::vector<pool_block_inargv> empty;
    CHECK(p.init(hd, empty, 16, 4096, &allocator) == 0, "init");
    std::vector<std::thread> ths;
    std::vector<std::vector<int32>> held(4);
    for (int t = 0; t < 4; t++)
    {
      ths.emplace_back([&, t]() {
        std::vector<int32> &mine = held[(size_t)t];
        uint32_t seed = (uint32_t)(t * 104729 + 7);
        for (int i = 0; i < 2000; i++)
        {
          seed = seed * 1103515245 + 12345;
          if ((seed & 0xff) < 150 && (int32)mine.size() < 300)
          {
            item_t *b = NULL;
            int32 r = p.take_mth(b);
            if (r >= 0)
            {
              item_fill(b, r);
              mine.push_back(r);
            }
          }
          else if (!mine.empty())
          {
            seed = seed * 1103515245 + 12345;
            size_t k = (seed >> 8) % mine.size();
            p.release_mth(mine[k]);
            mine[k] = mine.back();
            mine.pop_back();
          }
        }
      });
    }
    for (auto &th : ths)
      th.join();
    // 各线程留最后 8 个号跨重启验证
    for (auto &v : held)
      for (size_t k = v.size() > 8 ? v.size() - 8 : 0; k < v.size(); k++)
      {
        keep_pos.push_back(v[k]);
        keep_addr.push_back(p.pos2buf(v[k]));
      }
    // 其余全还
    std::set<int32> keep(keep_pos.begin(), keep_pos.end());
    for (auto &v : held)
      for (int32 r : v)
        if (!keep.count(r))
          p.release_mth(r);
    CHECK(p.used_block_num() >= 1 && p.used_block_num() <= 32, "多线程收尾块账");
    mgr.simulate_crash(p);
  }
  {
    shm_alloc_t allocator{&mgr};
    pool_expand<item_t, shm_alloc_t> p;
    std::vector<pool_block_inargv> arr = mgr.ledger();
    CHECK(p.init(hd, arr, 16, 4096, &allocator) == 0, "多线程后重启恢复");
    for (size_t i = 0; i < keep_pos.size(); i++)
    {
      CHECK(p.pos2buf(keep_pos[i]) == keep_addr[i], "跨重启地址稳定");
      CHECK(item_ok(p.pos2buf(keep_pos[i]), keep_pos[i]), "跨重启数据原样");
    }
    item_t *b = NULL;
    CHECK(p.take(b) >= 0, "恢复后发放");
    p.close();
  }
  printf("T8 shm-mth-restart done\n");
}

// ==================== T9 对齐变体 + 算账口径 ====================
static void t9_align()
{
  static_assert(pool_expand<item16_t>::block_align() == pool_fixed<item16_t>::block_align(),
                "block_align 转调内嵌池");
  static_assert(pool_expand<item_t>::block_align() == 8, "item_t 块对齐 8");
  static_assert(pool_expand<item16_t>::block_align() == 16, "item16_t 块对齐 16");
  static_assert(pool_expand<item_t>::need_block_size(8) >=
                    pool_fixed<item_t>::need_data_size(8) + (int64)sizeof(pool_fixed_head),
                "need_block_size 含内嵌头");

  pool_expand<item16_t> p;
  CHECK(p.init(8, 32) == 0, "init");
  for (int32 i = 0; i < 32; i++)
  {
    item16_t *b = NULL;
    int32 r = p.take(b);
    CHECK(r >= 0, "take");
    CHECK(((uint64)(intptr_t)b & 15) == 0, "16 对齐达标");
  }
  p.close();

  // 参数校验
  pool_expand<item_t> q;
  CHECK(q.init(0, 10) == LBERR_ARGV_WRONG, "每块格数非法拒");
  CHECK(q.init(8, 0) == LBERR_ARGV_WRONG, "最大缓存数非法拒");
  CHECK(q.init(3, 0x7ffffff0) == LBERR_ARGV_WRONG, "容量越 int32 顶拒");
  CHECK(q.init(8, -5) == LBERR_ARGV_WRONG, "负数拒");
  printf("T9 align done\n");
}

int main()
{
  t1_heap_single();
  t2_block_return();
  t3_supply_fail();
  t4_heap_mth();
  t5_shm_single_restart();
  t7_shm_crash_gap();
  t8_shm_mth_restart();
  t9_align();
  if (g_fail == 0)
    printf("ALL PASS\n");
  else
    printf("FAILED: %d\n", g_fail);
  return g_fail == 0 ? 0 : 1;
}
