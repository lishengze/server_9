// 七类共享内存容器：按类别的 id、登记数组搬迁、供给器复制、真实进程重启及销毁。
#include "shmem_containers.h"
#include "que_ccw_fixed.h"
#include "hash_comm.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <string>
#include <thread>
#include <vector>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace lb_common;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

/** @brief 测试哈希表使用的整数哈希函数。
 *  现实对象：无
 */
struct hash_u64
{
  uint64 operator()(const uint64 &k) const { return hash_fm8<8>((const char *)&k); }
};
using V = vec_expand<int64, shm_vexp_alloc>;
using P = pool_expand<int64, shm_pexp_alloc>;
using H = hashmap_expand<uint64, uint64, hash_u64, shm_hexp_alloc, shm_hexp_alloc>;
using F = hashmap_fixed<uint64, uint64, hash_u64>;
using Q = que_ccw_fixed<int64>;
static const int32 TYPES[] = {CT_QUE_SEQ_FIXED, CT_VEC_FIXED, CT_VEC_EXPAND, CT_HASH_FIXED,
                              CT_HASH_EXPAND, CT_POOL_FIXED, CT_POOL_EXPAND};

static std::string scene_name(const char *scene)
{
  return "/lb_ct_" + std::to_string((long long)getpid()) + "_" + scene;
}
static void cleanup(const std::string &name)
{
  for (int i = 0; i < 4; ++i)
    shm_unlink((name + "_area_" + std::to_string(i)).c_str());
}
/** @brief 测试用共享内存。先占一页，确保登记账的根页位于其他位置。
 *  现实对象：无
 */
struct test_storage
{
  shm_block_pool pool;
  shm_data_addr guard_addr, root_addr;
  char *guard = nullptr;
  shm_ct_root *root = nullptr;

  void create(const std::string &name, int64 bytes, int8 areas)
  {
    CHECK(pool.init(name.c_str(), bytes, 4096, areas, true) == 0);
    CHECK(pool.take_page(guard, guard_addr) == 0);
    *guard = 73;
    char *page = nullptr;
    CHECK(pool.take_page(page, root_addr) == 0 && root_addr.page_id != 0);
    std::memset(page, 0, pool.get_page_size());
    root = reinterpret_cast<shm_ct_root *>(page);
  }

  void reopen(const std::string &name, int64 bytes, int8 areas)
  {
    CHECK(pool.init(name.c_str(), bytes, 4096, areas, true) == 0);
    guard = pool.addr2page(guard_addr);
    root = reinterpret_cast<shm_ct_root *>(pool.addr2page(root_addr));
    CHECK(guard != nullptr && *guard == 73 && root != nullptr);
  }

  void release()
  {
    CHECK(root->magic == 0 && *guard == 73);
    CHECK(pool.release_page(root_addr) == 0);
    CHECK(pool.release_page(guard_addr) == 0);
    pool.close();
  }
};
static void wait_child(pid_t child)
{
  int status = 0;
  CHECK(waitpid(child, &status, 0) == child);
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
static int32 make_vfix(shmem_containers &ct, int32 num = 4)
{
  int32 id = -1;
  vec_fixed_head *head = nullptr;
  void *data = nullptr;
  CHECK(ct.create_vec_fixed(num, vec_fixed<int64>::need_data_size(num),
                             vec_fixed<int64>::data_align(), id, head, data) == 0);
  CHECK(head != nullptr && data != nullptr);
  return id;
}

static void fixed_and_ids()
{
  std::string name = scene_name("fixed");
  cleanup(name);
  test_storage storage;
  storage.create(name, 4 << 20, 2);
  shmem_containers ct;
  CHECK(ct.init(nullptr, *storage.root) == LBERR_ARGV_WRONG);
  storage.root->magic = -1;
  CHECK(ct.init(&storage.pool, *storage.root) == LBERR_ARGV_WRONG && storage.root->magic == -1);
  storage.root->magic = 0;
  CHECK(ct.init(&storage.pool, *storage.root) == 0);
  for (auto &reg : storage.root->type_cons)
    CHECK(!shm_addr_page_valid(reg.cur_addr) && reg.head.state == 0);
  for (int32 type : TYPES)
    CHECK(ct.count(type) == 0);
  CHECK(ct.get_container_id(CT_VEC_FIXED, 0) == -1);
  for (int32 type = CT_QUE_SEQ_FIXED; type <= CT_QUE_CCW_BUF; ++type)
  {
    int32 id = -1;
    que_comm_head *head = nullptr;
    char *data = nullptr;
    CHECK(ct.create_que(type, 4096, 64, 64, id, head, data) == 0 && id == type);
    que_reg reg;
    CHECK(ct.open_que(id, head, data, reg) == 0);
    CHECK(reg.que_type == type && reg.container_id == id);
    CHECK((uintptr_t)data % 64 == 0);
  }
  CHECK(ct.count(CT_QUE_CCW_BUF) == 4);
  int32 id = make_vfix(ct);
  CHECK(id == 0); // 不同类别的 id 独立计数。
  vec_fixed_head *vh = nullptr;
  void *vd = nullptr;
  vfix_reg vr;
  CHECK(ct.open_vec_fixed(id, vh, vd, vr) == 0 && vr.container_id == 0);
  vec_fixed<int64> vf;
  CHECK(vf.init(vh, vd, vec_fixed<int64>::need_data_size(4), 4, 1) == 0);
  CHECK(vf.write(123, 2) == 0);
  vec_fixed<int64> reader;
  CHECK(reader.init(vh, vd, vec_fixed<int64>::need_data_size(4), 4, 0) == 0);
  int64 value = 0;
  CHECK(reader.read(value, 2) == 0 && value == 123);
  reader.close();
  CHECK(vh->state == 1 && vh->n_read == 1);
  vf.close();
  CHECK(vh->state == 0); // 原有 close 销毁语义保持。

  pool_fixed_head *ph = nullptr;
  void *pd = nullptr;
  int32 pid = -1;
  CHECK(ct.create_pool_fixed(8, pool_fixed<int64>::need_data_size(8), pool_fixed<int64>::data_align(), pid, ph, pd) == 0);
  pool_fixed<int64> pf;
  CHECK(pf.init(ph, pd, pool_fixed<int64>::need_data_size(8), 8, 1) == 0);
  int64 *buf = nullptr;
  int32 pos = pf.take(buf);
  CHECK(pos >= 0 && buf != nullptr);
  *buf = 99;
  CHECK(*pf.pos2buf(pos) == 99);
  pf.close();
  CHECK(ct.destroy_pool_fixed(pid) == 0);

  {
    hashmap_fixed_head *hh = nullptr;
    void *basket = nullptr, *kv = nullptr;
    int32 hid = -1;
    CHECK(ct.create_hash_fixed(7, 32, 2, F::need_basket_size(32, 2), F::need_kv_size(32),
                                F::basket_align(), F::data_align(), hid, hh, basket, kv) == LBERR_ARGV_WRONG);
    CHECK(ct.create_hash_fixed(CT_HASH_FIXED, 32, 2, F::need_basket_size(32, 2), F::need_kv_size(32),
                                F::basket_align(), F::data_align(), hid, hh, basket, kv) == 0);
    F map;
    CHECK(map.init(hh, basket, kv, F::need_basket_size(32, 2), F::need_kv_size(32), 32, 2, 1) == 0);
    CHECK(map.insert(7, 19) == 0);
    uint64 out = 0;
    CHECK(map.find(out, 7) == 0 && out == 19);
    map.close();
    CHECK(ct.destroy_hash_fixed(hid) == 0);
  }
  std::vector<int32> ids;
  for (int i = 0; i < 90; ++i)
    ids.push_back(make_vfix(ct));
  CHECK(ct.count(CT_VEC_FIXED) == 91);
  CHECK(ct.destroy_vec_fixed(10) == 0);
  CHECK(ct.get_container_id(CT_VEC_FIXED, 10) == 11);
  CHECK(make_vfix(ct) == 10);
  CHECK(ct.get_container_id(CT_VEC_FIXED, 10) == 10);
  CHECK(ct.get_container_id(CT_VEC_FIXED, 91) == -1);
  CHECK(ct.get_container_id(CT_VEC_FIXED, -1) == -1);
  CHECK(ct.destroy_vec_fixed(-1) == LBERR_OBJ_NOT_HAVE);
  CHECK(ct.count(-1) == LBERR_ARGV_WRONG);
  for (int32 type : {CT_QUE_SEQ_FIXED, CT_QUE_SEQ_BUF, CT_QUE_CCW_FIXED, CT_QUE_CCW_BUF})
    CHECK(ct.destroy_que(type) == 0);
  ct.close();
  CHECK(ct.page_bytes() == 0 && !ct.is_inited());
  CHECK(ct.init(&storage.pool, *storage.root) == 0);
  for (int32 type : TYPES)
    CHECK(ct.count(type) == 0);
  ct.close();
  storage.release();
  cleanup(name);
  std::puts("fixed containers, detach and per-type ids: pass");
}

static void moving_registries()
{
  std::string name = scene_name("moving");
  cleanup(name);
  test_storage storage;
  storage.create(name, 8 << 20, 2);
  shmem_containers ct;
  CHECK(ct.init(&storage.pool, *storage.root) == 0);
  vec_expand_head *vh = nullptr;
  void *vd = nullptr;
  int64 vb = 0;
  int32 vi = -1, pi = -1, hi = -1;
  shm_vexp_alloc va;
  CHECK(ct.create_vec_expand(0, 64, V::need_data_size(4), vi, vh, vd, vb, va) == 0);
  V vec;
  CHECK(vec.init(vh, vd, vb, 0, 64, &va) == 0);
  pool_expand_head *ph = nullptr;
  shm_pexp_alloc pa;
  CHECK(ct.create_pool_expand(8, 128, P::need_block_size(8), pi, ph, pa) == 0);
  P pool;
  std::vector<pool_block_inargv> empty;
  CHECK(pool.init(ph, empty, 8, 128, &pa) == 0);
  hashmap_expand_head *hh = nullptr;
  shm_hexp_alloc ha;
  CHECK(ct.create_hash_expand(8, 1024, 0, H::need_kv_block_size(8), hi, hh, ha) == 0);
  H hash;
  hashmap_block_inargv eb = {};
  CHECK(hash.init(hh, eb, eb, empty, 8, 1024, 0, &ha, &ha) == 0);
  pexp_reg pr;
  hexp_reg hr;
  CHECK(ct.get_item(pi, pr) == 0 && ct.get_item(hi, hr) == 0);
  shm_data_addr pool_records = pr.data_blk_addr, hash_records = hr.kv_blk_addr;
  void *pool_block = nullptr, *hash_block = nullptr;
  int64 pool_bytes = 0, hash_bytes = 0;
  {
    shm_pexp_alloc copy(pa);
    shm_hexp_alloc hcopy(ha);
    pool_bytes = copy.alloc(pool_block, P::need_block_size(8), CACHE_ALIGN_SIZE, 0);
    hash_bytes = hcopy.alloc(hash_block, H::need_kv_block_size(8), CACHE_ALIGN_SIZE, 0);
    CHECK(pool_bytes > 0 && hash_bytes > 0 && pool_block != nullptr && hash_block != nullptr);
  } // 供给器副本销毁不能清记录数组的共享头。

  void *duplicate = nullptr;
  CHECK(pa.alloc(duplicate, P::need_block_size(8), CACHE_ALIGN_SIZE, 0) == 0);
  CHECK(ha.alloc(duplicate, H::need_kv_block_size(8), CACHE_ALIGN_SIZE, 0) == 0);
  pa.release(pool_block, pool_bytes, CACHE_ALIGN_SIZE, 0);
  ha.release(hash_block, hash_bytes, CACHE_ALIGN_SIZE, 0);

  for (int i = 0; i < 85; ++i)
  {
    vec_expand_head *h = nullptr;
    void *d = nullptr;
    int64 b = 0;
    int32 id = -1;
    shm_vexp_alloc a;
    CHECK(ct.create_vec_expand(4, 64, V::need_data_size(4), id, h, d, b, a) == 0);
    pool_expand_head *p = nullptr;
    shm_pexp_alloc palloc;
    CHECK(ct.create_pool_expand(8, 128, P::need_block_size(8), id, p, palloc) == 0);
    hashmap_expand_head *m = nullptr;
    shm_hexp_alloc halloc;
    CHECK(ct.create_hash_expand(8, 1024, 0, H::need_kv_block_size(8), id, m, halloc) == 0);
  }
  CHECK(ct.get_item(pi, pr) == 0 && ct.get_item(hi, hr) == 0);
  CHECK(shm_addr_to_pos(pool_records) == shm_addr_to_pos(pr.data_blk_addr));
  CHECK(shm_addr_to_pos(hash_records) == shm_addr_to_pos(hr.kv_blk_addr));
  for (int i = 0; i < 1400; ++i)
  {
    int32 pos = -1;
    CHECK(vec.push_back(i * 3 + 1, pos) == 0 && pos == i);
  }
  for (int i = 0; i < 80; ++i)
  {
    int64 *out = nullptr;
    CHECK(pool.take(out) >= 0 && out != nullptr);
    *out = i + 17;
  }
  for (uint64 i = 0; i < 600; ++i)
    CHECK(hash.insert(i, i * 7 + 3) == 0);
  for (uint64 i = 0; i < 600; ++i)
  {
    uint64 out = 0;
    CHECK(hash.find(out, i) == 0 && out == i * 7 + 3);
  }
  CHECK(ct.count(CT_VEC_EXPAND) == 86 && ct.count(CT_POOL_EXPAND) == 86 && ct.count(CT_HASH_EXPAND) == 86);
  CHECK(pool.used_block_num() == 10 && hash.used_block_num() == 75);
  CHECK(ct.get_item(hi, hr) == 0 && hr.kv_blk_size >= H::need_kv_block_size(8));
  char *record_mem = ct.addr2page(hr.kv_blk_addr);
  vec_fixed<shm_container_blk_addr> records;
  int64 off = ALIGN_UP(sizeof(vec_fixed_head), records.data_align());
  CHECK(records.init(reinterpret_cast<vec_fixed_head *>(record_mem), record_mem + off,
                       (int64)hr.kv_blk_pages * ct.page_bytes() - off, 128, 0) == 0);
  shm_container_blk_addr record;
  CHECK(records.read(record, 0) == 0 && record.data_num == 8);
  CHECK((int64)record.pages * ct.page_bytes() == hr.kv_blk_size);
  records.close();
  vec.close(); pool.close(); hash.close();
  CHECK(ct.destroy_vec_expand(vi) == 0 && ct.destroy_pool_expand(pi) == 0 && ct.destroy_hash_expand(hi) == 0);
  ct.close();
  storage.release();
  cleanup(name);
  std::puts("moving registries, stable block arrays and copied suppliers: pass");
}

static void restart()
{
  std::string name = scene_name("restart");
  cleanup(name);
  test_storage storage;
  storage.create(name, 8 << 20, 2);
  storage.pool.close();
  pid_t child = fork();
  CHECK(child >= 0);
  if (child == 0)
  {
    storage.reopen(name, 8 << 20, 2);
    shmem_containers ct;
    CHECK(ct.init(&storage.pool, *storage.root) == 0);
    que_comm_head *qh = nullptr;
    char *qd = nullptr;
    int32 id = -1;
    CHECK(ct.create_que(CT_QUE_CCW_FIXED, Q::need_buf_size(64), 64, 8, id, qh, qd) == 0 && id == 0);
    Q q;
    CHECK(q.init(qh, qd, Q::need_buf_size(64), 64, 1, 0) == 0);
    CHECK(q.write(73) >= 0);
    vec_expand_head *vh = nullptr;
    void *vd = nullptr;
    int64 vb = 0;
    shm_vexp_alloc va;
    CHECK(ct.create_vec_expand(4, 64, V::need_data_size(4), id, vh, vd, vb, va) == 0 && id == 0);
    V vec;
    CHECK(vec.init(vh, vd, vb, 4, 64, &va) == 0);
    for (int i = 0; i < 1000; ++i)
      CHECK(vec.push_back(i * 11 + 5, id) == 0);
    pool_expand_head *ph = nullptr;
    shm_pexp_alloc pa;
    CHECK(ct.create_pool_expand(8, 128, P::need_block_size(8), id, ph, pa) == 0 && id == 0);
    P pool;
    std::vector<pool_block_inargv> empty;
    CHECK(pool.init(ph, empty, 8, 128, &pa) == 0);
    for (int i = 0; i < 20; ++i)
    {
      int64 *p = nullptr;
      CHECK(pool.take(p) == i);
      *p = i * 100 + 9;
    }
    hashmap_expand_head *hh = nullptr;
    shm_hexp_alloc ha;
    CHECK(ct.create_hash_expand(8, 1024, 0, H::need_kv_block_size(8), id, hh, ha) == 0 && id == 0);
    H hash;
    hashmap_block_inargv eb = {};
    CHECK(hash.init(hh, eb, eb, empty, 8, 1024, 0, &ha, &ha) == 0);
    for (uint64 i = 0; i < 600; ++i)
      CHECK(hash.insert(i, i * 13 + 1) == 0);
    CHECK(make_vfix(ct) == 0);
    _exit(0); // 真正结束写进程，所有已完成操作保留，不执行任何析构。
  }
  wait_child(child);
  storage.reopen(name, 8 << 20, 2);
  shmem_containers ct;
  CHECK(ct.init(&storage.pool, *storage.root) == 0);
  CHECK(ct.count(CT_QUE_SEQ_FIXED) == 1 && ct.count(CT_VEC_EXPAND) == 1 && ct.count(CT_POOL_EXPAND) == 1);
  que_comm_head *qh = nullptr;
  char *qd = nullptr;
  que_reg qr;
  CHECK(ct.open_que(0, qh, qd, qr) == 0);
  Q q;
  CHECK(q.init(qh, qd, qr.que_size, qr.design, 1, 0) == 0);
  int64 qout = 0;
  CHECK(q.pop(qout) >= 0 && qout == 73);
  q.close();
  vec_expand_head *vh = nullptr;
  void *vd = nullptr;
  int64 vb = 0;
  int32 num = -1, max = -1;
  shm_vexp_alloc va;
  CHECK(ct.open_vec_expand(0, vh, vd, vb, num, max, va) == 0);
  V vec;
  CHECK(vec.init(vh, vd, vb, num, max, &va) == 0 && vec.readable_num() == 1000);
  for (int i = 0; i < 1000; ++i)
  {
    int64 out = 0;
    CHECK(vec.read(out, i) == 0 && out == i * 11 + 5);
  }
  pool_expand_head *ph = nullptr;
  pexp_reg pr;
  shm_pexp_alloc pa;
  std::vector<pool_block_inargv> blocks;
  CHECK(ct.open_pool_expand(0, ph, blocks, pa, pr) == 0 && blocks.size() == 3);
  P pool;
  CHECK(pool.init(ph, blocks, pr.it_num, pr.max_cache_num, &pa) == 0);
  for (int i = 0; i < 20; ++i)
    CHECK(pool.pos2buf(i) != nullptr && *pool.pos2buf(i) == i * 100 + 9);
  hashmap_expand_head *hh = nullptr;
  hashmap_block_inargv old = {}, next = {};
  hexp_reg hr;
  shm_hexp_alloc ha;
  CHECK(ct.open_hash_expand(0, hh, old, next, blocks, ha, hr) == 0 && blocks.size() == 75);
  H hash;
  CHECK(hash.init(hh, old, next, blocks, hr.kv_per_block, hr.max_kv_num, hr.init_kv_num, &ha, &ha) == 0);
  for (uint64 i = 0; i < 600; ++i)
  {
    uint64 out = 0;
    CHECK(hash.find(out, i) == 0 && out == i * 13 + 1);
  }
  vec.close(); pool.close(); hash.close();
  CHECK(ct.destroy_vec_expand(0) == 0 && ct.destroy_pool_expand(0) == 0 && ct.destroy_hash_expand(0) == 0);
  ct.close();
  storage.release();
  cleanup(name);
  std::puts("real writer process exit and completed-operation recovery: pass");
}

static void concurrent_registry_and_pool()
{
  std::string name = scene_name("threads");
  cleanup(name);
  test_storage storage;
  storage.create(name, 8 << 20, 2);
  shmem_containers ct;
  CHECK(ct.init(&storage.pool, *storage.root) == 0);
  int32 id = -1;
  pool_expand_head *head = nullptr;
  shm_pexp_alloc sup;
  CHECK(ct.create_pool_expand(8, 128, P::need_block_size(8), id, head, sup) == 0);
  P pool;
  std::vector<pool_block_inargv> empty;
  CHECK(pool.init(head, empty, 8, 128, &sup) == 0);
  std::thread writer([&] {
    for (int i = 0; i < 1500; ++i)
    {
      int64 *buf = nullptr;
      int32 pos = pool.take_mth(buf);
      CHECK(pos >= 0 && buf != nullptr);
      *buf = i;
      pool.release_mth(pos);
    }
  });
  std::vector<int32> ids;
  for (int i = 0; i < 90; ++i)
  {
    int32 next = -1;
    pool_expand_head *ph = nullptr;
    shm_pexp_alloc pa;
    CHECK(ct.create_pool_expand(8, 128, P::need_block_size(8), next, ph, pa) == 0);
    ids.push_back(next);
  }
  writer.join();
  CHECK(ct.count(CT_POOL_EXPAND) == 91);
  for (int32 next : ids)
    CHECK(ct.destroy_pool_expand(next) == 0);
  pool.close();
  CHECK(ct.destroy_pool_expand(id) == 0);
  ct.close();
  storage.release();
  cleanup(name);
  std::puts("concurrent registry growth and pool allocation: pass");
}

static void invalid_and_exhaustion()
{
  std::string name = scene_name("bounds");
  cleanup(name);
  test_storage storage;
  storage.create(name, 128 << 10, 1);
  shmem_containers ct;
  CHECK(ct.init(&storage.pool, *storage.root) == 0);
  int32 id = 77;
  vec_fixed_head *vh = reinterpret_cast<vec_fixed_head *>(uintptr_t(1));
  void *vd = reinterpret_cast<void *>(uintptr_t(1));
  CHECK(ct.create_vec_fixed(4, 100, 3, id, vh, vd) == LBERR_ARGV_WRONG);
  CHECK(id == 77 && uintptr_t(vh) == 1 && uintptr_t(vd) == 1);
  CHECK(ct.create_vec_fixed(4, std::numeric_limits<int64>::max(), 8, id, vh, vd) == LBERR_ARGV_WRONG);
  std::vector<int32> ids;
  for (;;)
  {
    int32 ret = ct.create_vec_fixed(4, 64, 8, id, vh, vd);
    if (ret != 0)
      break;
    ids.push_back(id);
  }
  CHECK(!ids.empty() && ct.count(CT_VEC_FIXED) == (int32)ids.size());
  CHECK(ct.destroy_vec_fixed(ids[0]) == 0);
  CHECK(ct.create_vec_fixed(4, 64, 8, id, vh, vd) == 0 && id == ids[0]);
  for (int i = 0; i < 20; ++i)
  {
    ct.close();
    CHECK(ct.init(&storage.pool, *storage.root) == 0);
    CHECK(ct.count(CT_VEC_FIXED) == 0);
    CHECK(make_vfix(ct) == 0);
  }
  ct.close();
  storage.release();
  cleanup(name);
  std::puts("invalid sizes, full pool rollback and repeated teardown: pass");
}

int main()
{
  fixed_and_ids();
  moving_registries();
  restart();
  concurrent_registry_and_pool();
  invalid_and_exhaustion();
  std::puts("ct_check all pass");
}
