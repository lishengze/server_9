// hashmap_alloc 综合验证件（单线程全接口/扩容/块回收/清空 + 多线程竞争/原子性/扩容与删除并发）
// 编译：g++ -std=c++17 -I../include ha_check.cpp ../src/mutils.cpp -o /tmp/ha_check -pthread -O2 -Wall -Wextra -Wshadow
#include "hash_comm.h"
#include "hashmap_alloc.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <random>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace lb_common;

struct hash_u64
{
  uint64 operator()(const uint64 &k) const { return hash_fm8<8>((const char *)&k); }
};

using ha_t = hashmap_alloc<uint64, uint64, hash_u64, 64>;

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

// ---------------- 1. 单线程全接口与错误码 ----------------
static void test_single()
{
  ha_t m;
  uint64 v = 0;
  uint64 *pv = NULL;

  CHECK(m.find(v, 1) == LBERR_OBJ_STATE_LIMIT, "未初始化 find");
  CHECK(m.insert(1, 1) == LBERR_OBJ_STATE_LIMIT, "未初始化 insert");
  CHECK(m.erase(1) == LBERR_OBJ_STATE_LIMIT, "未初始化 erase");
  CHECK(!m.is_inited(), "未初始化 is_inited");

  CHECK(m.init(64) == 0, "init");
  CHECK(m.init(64) == 0, "重复 init 静默成功");
  CHECK(m.is_inited(), "is_inited");
  CHECK(m.basket_size() >= 64, "basket_size=%llu", (unsigned long long)m.basket_size());

  CHECK(m.insert(77 * KC, 770) == 0, "insert");
  CHECK(m.insert(77 * KC, 999) == LBERR_OBJ_HAVE_EXIST, "重复 insert 不改值");
  CHECK(m.find(v, 77 * KC) == 0 && v == 770, "find 命中");
  CHECK(m.find(v, 88 * KC) == LBERR_OBJ_NOT_HAVE, "find 未命中");
  CHECK(m.get(pv, 77 * KC) == 0 && *pv == 770, "get 零拷贝");
  CHECK(m.get(pv, 88 * KC) == LBERR_OBJ_NOT_HAVE, "get 未命中");
  CHECK(m.update(77 * KC, [](uint64 &x) { x += 1; }) == 0, "update 回调");
  CHECK(m.find(v, 77 * KC) == 0 && v == 771, "update 后 find");
  CHECK(m.update(88 * KC, [](uint64 &) {}) == LBERR_OBJ_NOT_HAVE, "update 未命中");
  CHECK(m.size() == 1, "size");

  CHECK(m.erase(88 * KC) == LBERR_OBJ_NOT_HAVE, "erase 未命中");
  CHECK(m.erase(v, 77 * KC) == 0 && v == 771, "erase 带回旧值");
  CHECK(m.find(v, 77 * KC) == LBERR_OBJ_NOT_HAVE, "erase 后 find");
  CHECK(m.size() == 0, "erase 后 size");
  CHECK(m.erase(77 * KC) == LBERR_OBJ_NOT_HAVE, "已删再 erase");

  // 块回收往返：插满多块再全部删光（整块还空即 delete），再插回
  const int CYC = 3000;
  for (int round = 0; round < 3; round++)
  {
    for (uint64 i = 0; i < CYC; i++)
      CHECK(m.insert(i * KC + round, i) == 0, "cycle insert r=%d i=%llu", round, (unsigned long long)i);
    CHECK(m.size() == CYC, "cycle size r=%d=%llu", round, (unsigned long long)m.size());
    for (uint64 i = 0; i < CYC; i++)
      CHECK(m.erase(i * KC + round) == 0, "cycle erase r=%d i=%llu", round, (unsigned long long)i);
    CHECK(m.size() == 0, "cycle 清空 r=%d", round);
  }
  printf("test_single done\n");
}

// ---------------- 2. 扩容与随机模型对账（单线程）----------------
static void test_model()
{
  ha_t m;
  CHECK(m.init(8) == 0, "model init"); // 小初值逼多轮翻倍
  std::unordered_map<uint64, uint64> model;
  std::mt19937_64 rng(12345);
  const int OPS = 200000;
  for (int i = 0; i < OPS; i++)
  {
    uint64 k = (rng() % 20000) * KC;
    int op = (int)(rng() % 3);
    if (op == 0)
    {
      uint64 val = rng();
      int rc = m.insert(k, val);
      auto it = model.find(k);
      if (it == model.end())
      {
        CHECK(rc == 0, "model insert 新键 rc=%d", rc);
        model[k] = val;
      }
      else
      {
        CHECK(rc == LBERR_OBJ_HAVE_EXIST, "model insert 旧键 rc=%d", rc);
      }
    }
    else if (op == 1)
    {
      uint64 val = rng();
      auto it = model.find(k); // operator[] 会创建缺失键——先查再分支
      if (it != model.end())
      {
        it->second = val;
        CHECK(m.update(k, [&](uint64 &x) { x = val; }) == 0, "model update 有键");
      }
      else
      {
        CHECK(m.update(k, [&](uint64 &) {}) == LBERR_OBJ_NOT_HAVE, "model update 无键");
      }
    }
    else
    {
      int rc = m.erase(k);
      auto it = model.find(k);
      if (it == model.end())
        CHECK(rc == LBERR_OBJ_NOT_HAVE, "model erase 无键 rc=%d", rc);
      else
      {
        CHECK(rc == 0, "model erase 有键 rc=%d", rc);
        model.erase(it);
      }
    }
    if (unlikely(i % 50000 == 49999))
      CHECK(m.size() == model.size(), "model size 对账 i=%d %llu vs %zu", i,
            (unsigned long long)m.size(), model.size());
  }
  CHECK(m.size() == model.size(), "model 终态 size");
  uint64 vv = 0;
  for (auto &e : model)
    CHECK(m.find(vv, e.first) == 0 && vv == e.second, "model 终态逐键");
  for (int i = 0; i < 500; i++)
  {
    uint64 k = (rng() % 20000) * KC;
    if (model.count(k) == 0)
    {
      uint64 v2 = 0;
      CHECK(m.find(v2, k) == LBERR_OBJ_NOT_HAVE, "model 终态无键查找");
    }
  }
  m.clear();
  CHECK(m.size() == 0, "clear 后 size");
  CHECK(m.find(vv, model.begin()->first) == LBERR_OBJ_NOT_HAVE, "clear 后旧键");
  CHECK(m.insert(7 * KC, 7) == 0, "clear 后再插");
  printf("test_model done: 终态 %zu 键 篮子 %llu\n", model.size(),
         (unsigned long long)m.basket_size());
}

// ---------------- 3. 多线程：不相交插入/并发查/删一半 + 全量对账 ----------------
static void test_mt()
{
  ha_t m;
  CHECK(m.init(1024) == 0, "mt init");
  const int TN = 8, PER = 20000;
  std::atomic<int> bad{0};
  std::vector<std::thread> ths;
  for (int t = 0; t < TN; t++)
    ths.emplace_back([&, t]() {
      for (int i = 0; i < PER; i++)
      {
        uint64 k = (uint64)(t * PER + i) * KC + 7;
        if (m.insert_mth(k, (uint64)(t * PER + i)) != 0)
          bad.fetch_add(1);
        uint64 vv = 0;
        if (m.find_mth(vv, k) != 0 || vv != (uint64)(t * PER + i))
          bad.fetch_add(1);
      }
    });
  for (auto &th : ths)
    th.join();
  CHECK(bad.load() == 0, "mt 插入并发查 bad=%d", bad.load());
  CHECK(m.size() == (uint64)TN * PER, "mt size=%llu", (unsigned long long)m.size());

  ths.clear();
  for (int t = 0; t < TN; t++)
    ths.emplace_back([&, t]() {
      for (int i = 0; i < PER / 2; i++)
      {
        uint64 k = (uint64)(t * PER + i) * KC + 7;
        uint64 vv = 0;
        if (m.erase_mth(vv, k) != 0 || vv != (uint64)(t * PER + i))
          bad.fetch_add(1);
      }
    });
  for (auto &th : ths)
    th.join();
  CHECK(bad.load() == 0, "mt 并发删 bad=%d", bad.load());
  CHECK(m.size() == (uint64)TN * PER / 2, "mt 半数 size=%llu", (unsigned long long)m.size());
  for (int t = 0; t < TN; t++)
    for (int i = 0; i < PER; i++)
    {
      uint64 k = (uint64)(t * PER + i) * KC + 7;
      uint64 vv = 0;
      int rc = m.find(vv, k);
      if (i < PER / 2)
        CHECK(rc == LBERR_OBJ_NOT_HAVE, "mt 已删 t=%d i=%d", t, i);
      else
        CHECK(rc == 0 && vv == (uint64)(t * PER + i), "mt 保留 t=%d i=%d", t, i);
    }
  printf("test_mt done\n");
}

// ---------------- 4. update_mth 原子性：8 线程同键自增 ----------------
static void test_update_atomic()
{
  ha_t m;
  CHECK(m.init(64) == 0, "upd init");
  CHECK(m.insert_mth(5 * KC, 0) == 0, "upd 插入");
  std::vector<std::thread> ths;
  for (int t = 0; t < 8; t++)
    ths.emplace_back([&]() {
      for (int i = 0; i < 20000; i++)
        if (m.update_mth(5 * KC, [](uint64 &x) { x += 1; }) != 0)
          break;
    });
  for (auto &th : ths)
    th.join();
  uint64 vv = 0;
  CHECK(m.find(vv, 5 * KC) == 0 && vv == 160000, "upd 原子性=%llu", (unsigned long long)vv);
  printf("test_update_atomic done\n");
}

// ---------------- 5. 扩容与删除并发竞争（插入线程逼扩容，删除线程同时删）----------------
static void test_expand_erase_race()
{
  for (int round = 0; round < 4; round++)
  {
    ha_t m;
    CHECK(m.init((2 == round) ? 0 : 16) == 0, "race init r=%d", round); // r2=懒申开局（多线程首建竞争）；其余极小初值密集扩容
    const int TN = 4, PER = 30000;
    std::atomic<int> bad{0};
    std::vector<std::thread> ths;
    for (int t = 0; t < TN; t++)
      ths.emplace_back([&, t]() {
        std::mt19937_64 rng(1000 + t);
        for (int i = 0; i < PER; i++)
        {
          uint64 k = (uint64)(t * PER + (rng() % PER)) * KC + 3; // 本线程键域内随机（含重复插/删）
          if (rng() % 4 != 0)
          {
            int rc = m.insert_mth(k, (uint64)t);
            if (rc != 0 && rc != LBERR_OBJ_HAVE_EXIST)
              bad.fetch_add(1);
          }
          else if (m.erase_mth(k) != 0 && true)
          {
            // 删不到没关系（可能没插过）；仅统计硬错误（无）
          }
          uint64 vv = 0;
          int rc = m.find_mth(vv, k);
          if (rc == 0 && vv != (uint64)t)
            bad.fetch_add(1); // 值必须归属本线程键域
        }
      });
    for (auto &th : ths)
      th.join();
    CHECK(bad.load() == 0, "race bad=%d r=%d", bad.load(), round);
    // 终态对账：值域归属
    std::vector<uint64> keys;
    for (int t = 0; t < TN; t++)
      for (int i = 0; i < PER; i += 97)
        keys.push_back((uint64)(t * PER + i) * KC + 3);
    uint64 vv = 0;
    for (uint64 k : keys)
    {
      int rc = m.find(vv, k);
      CHECK(rc == 0 || rc == LBERR_OBJ_NOT_HAVE, "race 终态 rc=%d", rc);
      if (rc == 0)
        CHECK(vv < (uint64)TN, "race 终态值归属 %llu", (unsigned long long)vv);
    }
    printf("test_expand_erase_race r=%d done（篮子 %llu）\n", round,
           (unsigned long long)m.basket_size());
  }
}


// ---------------- 6. 懒申开张（init(0)：零资源立头，首插建目录）----------------
static void test_lazy()
{
  ha_t m;
  uint64 v = 0;
  CHECK(m.init(0) == 0, "lazy init");
  CHECK(m.is_inited(), "lazy is_inited");
  CHECK(m.basket_size() == 0, "lazy basket_size=0");
  CHECK(m.size() == 0, "lazy size=0");
  CHECK(m.find(v, 1 * KC) == LBERR_OBJ_NOT_HAVE, "lazy find 空表");
  uint64 *pv = NULL;
  CHECK(m.get(pv, 1 * KC) == LBERR_OBJ_NOT_HAVE, "lazy get 空表");
  CHECK(m.update(1 * KC, [](uint64 &) {}) == LBERR_OBJ_NOT_HAVE, "lazy update 空表");
  CHECK(m.erase(1 * KC) == LBERR_OBJ_NOT_HAVE, "lazy erase 空表");
  CHECK(m.find_mth(v, 1 * KC) == LBERR_OBJ_NOT_HAVE, "lazy find_mth 空表");
  CHECK(m.erase_mth(1 * KC) == LBERR_OBJ_NOT_HAVE, "lazy erase_mth 空表");
  CHECK(m.update_mth(1 * KC, [](uint64 &) {}) == LBERR_OBJ_NOT_HAVE, "lazy update_mth 空表");

  CHECK(m.insert_mth(9 * KC, 90) == 0, "lazy 首插（_mth 建目录）");
  CHECK(m.basket_size() == 128, "lazy 首建篮数=%llu（N*2=128）", (unsigned long long)m.basket_size());
  CHECK(m.find(v, 9 * KC) == 0 && v == 90, "lazy 首插后 find");
  m.clear();
  CHECK(m.size() == 0 && m.find(v, 9 * KC) == LBERR_OBJ_NOT_HAVE, "lazy clear 后空");

  ha_t m2;
  CHECK(m2.init(0) == 0, "lazy2 init");
  for (uint64 i = 0; i < 5000; i++)
    CHECK(m2.insert(i * KC, i) == 0, "lazy2 插 %llu", (unsigned long long)i);
  CHECK(m2.size() == 5000, "lazy2 size");
  for (uint64 i = 0; i < 5000; i++)
  {
    CHECK(m2.find_mth(v, i * KC) == 0 && v == i, "lazy2 查 %llu", (unsigned long long)i);
  }
  CHECK(m2.basket_size() >= 8192, "lazy2 多轮翻倍篮数=%llu", (unsigned long long)m2.basket_size());
  for (uint64 i = 0; i < 5000; i++)
    CHECK(m2.erase_mth(i * KC) == 0, "lazy2 删 %llu", (unsigned long long)i);
  CHECK(m2.size() == 0, "lazy2 删光");
  CHECK(m2.insert(3 * KC, 33) == 0, "lazy2 删光再插（空块链重建）");
  printf("test_lazy done\n");
}


// ---------------- 7. 接口矩阵：全部公共接口逐个过（正/负路径）----------------
static void test_matrix()
{
  // init(-1)：负值同 0 懒申（终裁）
  {
    ha_t m;
    CHECK(m.init(-1) == 0, "matrix init(-1) 懒申");
    CHECK(m.is_inited() && m.basket_size() == 0, "matrix init(-1) 空表态");
    uint64 v = 0;
    CHECK(m.insert(1 * KC, 11) == 0 && m.find(v, 1 * KC) == 0 && v == 11, "matrix init(-1) 首插");
    CHECK(m.basket_size() == 128, "matrix init(-1) 首建 128 篮");
  }
  ha_t m;
  CHECK(m.init(256) == 0, "matrix init");
  uint64 v = 0;
  uint64 *pv = NULL;

  // 单线程组
  CHECK(m.insert(1 * KC, 10) == 0, "matrix st insert");
  CHECK(m.find(v, 1 * KC) == 0 && v == 10, "matrix st find");
  CHECK(m.get(pv, 1 * KC) == 0 && *pv == 10, "matrix st get");
  CHECK(m.update(1 * KC, [](uint64 &x) { x = 11; }) == 0, "matrix st update");
  CHECK(m.erase(v, 1 * KC) == 0 && v == 11, "matrix st erase(val)");
  CHECK(m.insert(1 * KC, 10) == 0, "matrix st 回插");

  // _mth 组（含此前未覆盖的 get_mth）
  CHECK(m.insert_mth(2 * KC, 20) == 0, "matrix mt insert");
  CHECK(m.find_mth(v, 2 * KC) == 0 && v == 20, "matrix mt find");
  CHECK(m.get_mth(pv, 2 * KC) == 0 && *pv == 20, "matrix mt get");
  CHECK(m.get_mth(pv, 9 * KC) == LBERR_OBJ_NOT_HAVE, "matrix mt get miss");
  CHECK(m.update_mth(2 * KC, [](uint64 &x) { x = 21; }) == 0, "matrix mt update");
  CHECK(m.erase_mth(v, 2 * KC) == 0 && v == 21, "matrix mt erase(val)");
  CHECK(m.erase_mth(2 * KC) == LBERR_OBJ_NOT_HAVE, "matrix mt erase miss");
  CHECK(m.erase_mth(1 * KC) == 0, "matrix mt erase");

  // 查询组
  CHECK(m.size() == 0, "matrix size 归零");
  CHECK(m.basket_size() == 256, "matrix basket_size 保留");
  m.clear();
  CHECK(m.is_inited() && m.size() == 0, "matrix clear 后仍可用");
  CHECK(m.find_mth(v, 1 * KC) == LBERR_OBJ_NOT_HAVE, "matrix clear 后查");
  CHECK(m.insert_mth(3 * KC, 30) == 0 && m.find(v, 3 * KC) == 0 && v == 30, "matrix clear 后再用");
  printf("test_matrix done\n");
}

int main()
{
  test_single();
  test_model();
  test_mt();
  test_update_atomic();
  test_expand_erase_race();
  test_lazy();
  test_matrix();
  if (g_fail == 0)
    printf("ALL PASS\n");
  else
    printf("FAILED: %d checks\n", g_fail);
  return g_fail == 0 ? 0 : 1;
}
