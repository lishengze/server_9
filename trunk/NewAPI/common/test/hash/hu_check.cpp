// 三哈希表 insert_update 验证件（hashmap_fixed / hashmap_expand / hashmap_alloc）
// 覆盖：ST 首插返 1/再调返 0 且值更新/与 insert·erase 交织；MT 同键并发 upsert
// （恰一返 1、终值正确）；不相交并发；容量满（fixed）
// 编译：g++ -std=c++17 -I../include hu_check.cpp ../src/mutils.cpp -o /tmp/hu_check -pthread -O2 -Wall -Wextra -Wshadow
#include "hash_comm.h"
#include "hashmap_fixed.h"
#include "hashmap_expand.h"
#include "hashmap_alloc.h"

#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>

using namespace lb_common;

struct hash_u64
{
  uint64 operator()(const uint64 &k) const { return hash_fm8<8>((const char *)&k); }
};

using fix_t = hashmap_fixed<uint64, uint64, hash_u64>;
using exp_t = hashmap_expand<uint64, uint64, hash_u64>;
using alc_t = hashmap_alloc<uint64, uint64, hash_u64, 64>;

static int g_fail = 0;
#define CHECK(cond, ...)                                            \
  do                                                                \
  {                                                                 \
    if (!(cond))                                                     \
    {                                                               \
      printf("FAIL %s:%d: ", __FILE__, __LINE__);                   \
      printf(__VA_ARGS__);                                          \
      printf("\n");                                                 \
      g_fail++;                                                     \
    }                                                               \
  } while (0)

static const uint64 KC = 0x9E3779B97F4A7C15ull;

// ---------------- 单线程基础（三表同套断言）----------------
template <typename T>
static void st_basic(T &m, const char *nm)
{
  uint64 v = 0;
  CHECK(m.insert_update(1 * KC, 10) == 1, "%s 首次=新插入", nm);
  CHECK(m.find(v, 1 * KC) == 0 && v == 10, "%s 首插后查", nm);
  CHECK(m.insert_update(1 * KC, 11) == 0, "%s 二次=更新", nm);
  CHECK(m.find(v, 1 * KC) == 0 && v == 11, "%s 更新后查", nm);
  // 与 insert 交织：insert 不改值，upsert 覆盖
  CHECK(m.insert(2 * KC, 20) == 0, "%s insert", nm);
  CHECK(m.insert(2 * KC, 99) == LBERR_OBJ_HAVE_EXIST, "%s insert 重键不改值", nm);
  CHECK(m.insert_update(2 * KC, 21) == 0, "%s upsert 覆盖 insert 值", nm);
  CHECK(m.find(v, 2 * KC) == 0 && v == 21, "%s 覆盖后查", nm);
  // 与 erase 交织：删后再 upsert = 新插入
  CHECK(m.erase(1 * KC) == 0, "%s erase", nm);
  CHECK(m.insert_update(1 * KC, 12) == 1, "%s 删后再 upsert=新插入", nm);
  CHECK(m.find(v, 1 * KC) == 0 && v == 12, "%s 重插后查", nm);
  // _mth 版
  CHECK(m.insert_update_mth(3 * KC, 30) == 1, "%s mth 首次=新插入", nm);
  CHECK(m.insert_update_mth(3 * KC, 31) == 0, "%s mth 二次=更新", nm);
  CHECK(m.find_mth(v, 3 * KC) == 0 && v == 31, "%s mth 更新后查", nm);
  // 成批（逼扩容路径下的 upsert 混合）
  for (uint64 i = 10; i < 3000; i++)
    CHECK(m.insert_update(i * KC, i) == 1, "%s 批量首插 %llu", nm, (unsigned long long)i);
  for (uint64 i = 10; i < 3000; i += 2)
    CHECK(m.insert_update(i * KC, i * 10) == 0, "%s 批量更新 %llu", nm, (unsigned long long)i);
  for (uint64 i = 10; i < 3000; i++)
  {
    uint64 expect = (i % 2 == 0) ? i * 10 : i;
    CHECK(m.find(v, i * KC) == 0 && v == expect, "%s 批量终查 %llu", nm, (unsigned long long)i);
  }
}

// ---------------- MT：同键并发 upsert（恰一返 1、终值正确）----------------
template <typename T>
static void mt_same_key(T &m, const char *nm)
{
  const int TN = 8, PER = 5000;
  std::atomic<int> inserted{0}, updated{0};
  std::vector<std::thread> ths;
  for (int t = 0; t < TN; t++)
    ths.emplace_back([&, t]() {
      for (int i = 0; i < PER; i++)
      {
        int32 rc = m.insert_update_mth(7 * KC, (uint64)(t * PER + i));
        if (rc == 1)
          inserted.fetch_add(1);
        else if (rc == 0)
          updated.fetch_add(1);
        else
          g_fail++;
      }
    });
  for (auto &th : ths)
    th.join();
  CHECK(inserted.load() == 1, "%s 同键恰一插入=%d", nm, inserted.load());
  CHECK(updated.load() == TN * PER - 1, "%s 其余全更新=%d", nm, updated.load());
  uint64 v = 0;
  CHECK(m.find(v, 7 * KC) == 0, "%s 同键终值在册", nm);
}

// ---------------- MT：不相交并发 upsert + 复扫 ----------------
template <typename T>
static void mt_disjoint(T &m, const char *nm)
{
  const int TN = 8, PER = 5000;
  std::atomic<int> inserted{0};
  std::vector<std::thread> ths;
  for (int t = 0; t < TN; t++)
    ths.emplace_back([&, t]() {
      for (int i = 0; i < PER; i++)
      {
        uint64 k = (uint64)(t * PER + i) * KC + 7;
        int32 rc = m.insert_update_mth(k, (uint64)(t * PER + i));
        if (rc == 1)
          inserted.fetch_add(1);
        else
          g_fail++;
      }
    });
  for (auto &th : ths)
    th.join();
  CHECK(inserted.load() == TN * PER, "%s 不相交全新插=%d", nm, inserted.load());
  for (int t = 0; t < TN; t++)
    for (int i = 0; i < PER; i++)
    {
      uint64 k = (uint64)(t * PER + i) * KC + 7;
      uint64 v = 0;
      CHECK(m.find_mth(v, k) == 0 && v == (uint64)(t * PER + i), "%s 终查 t=%d i=%d", nm, t, i);
    }
}

int main()
{
  {
    fix_t m;
    CHECK(m.init(65536, 2) == 0, "fix init（容量须盖住 st 3 千+并发 4 万）");
    st_basic(m, "fix");
    mt_same_key(m, "fix");
    mt_disjoint(m, "fix");
    // 容量满
    fix_t mf;
    CHECK(mf.init(64, 2) == 0, "fix full init");
    for (uint64 i = 0; i < 64; i++)
      CHECK(mf.insert_update(i * KC, i) == 1, "fix full 首插 %llu", (unsigned long long)i);
    CHECK(mf.insert_update(64 * KC, 64) == LBERR_OBJ_IS_FULL, "fix full 新键满");
    CHECK(mf.insert_update(0, 100) == 0, "fix full 旧键仍可更新");
  }
  {
    exp_t m;
    CHECK(m.init(64, 65536, 0) == 0, "exp init（懒申；容量盖住 3 千+4 万）");
    st_basic(m, "exp");
    mt_same_key(m, "exp");
    mt_disjoint(m, "exp");
  }
  {
    alc_t m;
    CHECK(m.init(0) == 0, "alc init（懒申）");
    st_basic(m, "alc");
    mt_same_key(m, "alc");
    mt_disjoint(m, "alc");
  }
  if (g_fail == 0)
    printf("ALL PASS\n");
  else
    printf("FAILED: %d checks\n", g_fail);
  return g_fail == 0 ? 0 : 1;
}
