/**
 * @file shmem_containers.cpp
 * @brief 七类共享内存容器的位置登记、内存借还与挂接。
 */
#include "shmem_containers.h"

#include <cstring>
#include <limits>
#include <new>

namespace lb_common
{
  // v4：七个分类登记数组；块记录数组头与格子区同块。拒绝旧段链布局。
  static const int64 SHM_CT_MAGIC = 0x0054434853LL | (4LL << 32);
  static const int32 CT_TYPES[7] = {CT_QUE_SEQ_FIXED, CT_VEC_FIXED, CT_VEC_EXPAND,
                                  CT_HASH_FIXED, CT_HASH_EXPAND, CT_POOL_FIXED, CT_POOL_EXPAND};

  static bool ct_align_ok(size_t align)
  {
    return align != 0 && align <= CACHE_ALIGN_SIZE && (align & (align - 1)) == 0;
  }

  static int32 ct_pages(shm_block_pool &pool, int64 bytes, size_t align)
  {
    if (bytes <= 0 || !ct_align_ok(align))
      return 0;
    int64 pages = (bytes - 1) / pool.get_page_size() + 1;
    return pages <= pool.get_area_page_num() ? (int32)pages : 0;
  }

  static bool ct_range_ok(shm_block_pool &pool, shm_data_addr addr, int32 pages)
  {
    return shm_addr_page_valid(addr) && addr.area_id < pool.get_cur_area_num() &&
           pages > 0 && pages <= pool.get_area_page_num() &&
           addr.page_id <= pool.get_area_page_num() - pages;
  }

  static bool ct_same(shm_data_addr a, shm_data_addr b)
  {
    return shm_addr_to_pos(a) == shm_addr_to_pos(b);
  }

  static int32 ct_take(shm_block_pool &pool, int64 bytes, size_t align,
                       shm_data_addr &addr, int32 &pages, char *&mem)
  {
    int32 n = ct_pages(pool, bytes, align);
    if (n == 0)
      return LBERR_ARGV_WRONG;
    int32 ret = pool.take_pages(mem, addr, n);
    if (ret != 0)
      return ret;
    pages = n;
    std::memset(mem, 0, (size_t)n * pool.get_page_size());
    return 0;
  }

  static void ct_return(shm_block_pool &pool, shm_data_addr addr, int32 pages)
  {
    if (ct_range_ok(pool, addr, pages))
      pool.release_pages(addr, pages);
  }

  // 分类登记数组与业务动态数组共用同一借还顺序。搬迁崩溃协议仍为头文件 TODO。
  template <typename R>
  static int64 ct_vec_alloc(shm_block_pool &pool, R &reg, void *&out, int64 bytes, size_t align)
  {
    out = nullptr;
    if (shm_addr_page_valid(reg.pend_addr))
      return 0;
    char *mem = nullptr;
    shm_data_addr addr;
    int32 pages = 0;
    if (ct_take(pool, bytes, align, addr, pages, mem) != 0)
      return 0;
    reg.pend_pages = pages;
    shm_addr_set(reg.pend_addr, addr);
    out = mem;
    return (int64)pages * pool.get_page_size();
  }

  template <typename R>
  static void ct_vec_release(shm_block_pool &pool, R &reg, void *buf)
  {
    if (buf == nullptr)
      return;
    shm_data_addr cur = reg.cur_addr, pend = reg.pend_addr;
    if (shm_addr_page_valid(pend) && buf == pool.addr2page(pend))
    {
      int32 pages = reg.pend_pages;
      shm_addr_init(reg.pend_addr);
      reg.pend_pages = 0;
      ct_return(pool, pend, pages);
    }
    else if (shm_addr_page_valid(cur) && buf == pool.addr2page(cur))
    {
      int32 pages = reg.cur_pages;
      reg.cur_pages = shm_addr_page_valid(pend) ? reg.pend_pages : 0;
      shm_addr_set(reg.cur_addr, pend);
      shm_addr_init(reg.pend_addr);
      reg.pend_pages = 0;
      ct_return(pool, cur, pages);
    }
  }

  static int32 ct_vec_check(shm_block_pool &pool, vec_expand_head &head,
                            shm_data_addr addr, int32 pages, shm_data_addr pending)
  {
    // 不猜测未完成的搬迁；保留账目，等待另行确定崩溃恢复协议。
    if (shm_addr_page_valid(pending))
      return LBERR_OBJ_STATE_LIMIT;
    if (!ct_range_ok(pool, addr, pages))
      return LBERR_OBJ_INIT_FAIL;
    if (head.state == 1 && head.mem_size != (int64)pages * pool.get_page_size())
      return LBERR_ARGV_WRONG;
    return 0;
  }

  template <typename R>
  static int32 ct_bind_registry(shm_block_pool &pool, shm_type_container_head &reg,
                                shm_type_container_alloc &alloc,
                                vec_expand<R, shm_type_container_alloc> &array)
  {
    if (array.is_inited())
      return 0;
    if (!shm_addr_page_valid(reg.cur_addr) && reg.head.state != 1)
    {
      void *data = nullptr;
      if (alloc.alloc(data, array.need_data_size(4), array.data_align()) == 0)
        return LBERR_MEM_ALLOC_FAIL;
      reg.cur_pages = reg.pend_pages;
      shm_addr_set(reg.cur_addr, reg.pend_addr);
      shm_addr_init(reg.pend_addr);
      reg.pend_pages = 0;
    }
    int32 ret = ct_vec_check(pool, reg.head, reg.cur_addr, reg.cur_pages, reg.pend_addr);
    if (ret != 0)
      return ret;
    return array.init(&reg.head, pool.addr2page(reg.cur_addr),
                       (int64)reg.cur_pages * pool.get_page_size(), 0, reg.expand_max, &alloc);
  }

  template <typename R>
  static int32 ct_get(vec_expand<R, shm_type_container_alloc> &array, int32 id, R *&out)
  {
    if (id < 0 || id >= array.size() || array.get(out, id) != 0 || out->container_id != id)
      return LBERR_OBJ_NOT_HAVE;
    return 0;
  }

  template <typename R>
  static int32 ct_add(vec_expand<R, shm_type_container_alloc> &array, R &reg, int32 &out)
  {
    // 先决定下标再一次发布完整记录，避免发布后补写 container_id 的中间态。
    int32 id = 0;
    R old;
    for (; id <= array.max_index(); ++id)
      if (array.read(old, id) != 0)
        break;
    reg.container_id = id;
    int32 ret = array.write(reg, id);
    if (ret == 0)
      out = id;
    return ret;
  }

  template <typename R>
  static int32 ct_nth(vec_expand<R, shm_type_container_alloc> &array, int32 idx)
  {
    for (auto it = array.begin(0); it != array.end(); ++it)
      if (idx-- == 0)
        return it->container_id;
    return -1;
  }

  static int64 ct_block_off()
  {
    return (int64)ALIGN_UP(sizeof(vec_fixed_head), vec_fixed<shm_container_blk_addr>::data_align());
  }

  static int32 ct_bind_blocks(shm_block_pool &pool, shm_data_addr addr, int32 pages,
                              int32 count, vec_fixed<shm_container_blk_addr> &array, int32 is_writer = 1)
  {
    if (count <= 0 || !ct_range_ok(pool, addr, pages))
      return LBERR_ARGV_WRONG;
    char *mem = pool.addr2page(addr);
    int64 bytes = (int64)pages * pool.get_page_size() - ct_block_off();
    if (mem == nullptr || bytes < array.need_data_size(count))
      return LBERR_ARGV_WRONG;
    if (array.is_inited())
      return 0;
    return array.init(reinterpret_cast<vec_fixed_head *>(mem), mem + ct_block_off(), bytes, count, is_writer);
  }

  // 块记录的写句柄只借用登记账的共享页。vec_fixed 的写者 close 会清共享头；
  // 这里就地重建仅含指针和下标的本地句柄，把共享头留给登记账销毁。
  static void ct_unbind_blocks(vec_fixed<shm_container_blk_addr> &array)
  {
    new (&array) vec_fixed<shm_container_blk_addr>();
  }

  static int32 ct_take_blocks(shm_block_pool &pool, int32 count, shm_data_addr &addr, int32 &pages)
  {
    if (count <= 0 || count > 0x7ffffff0)
      return LBERR_ARGV_WRONG;
    char *mem = nullptr;
    return ct_take(pool, ct_block_off() + vec_fixed<shm_container_blk_addr>::need_data_size(count),
                    vec_fixed<shm_container_blk_addr>::data_align(), addr, pages, mem);
  }

  static int32 ct_enum_blocks(shm_block_pool &pool, vec_fixed<shm_container_blk_addr> &array,
                              int32 data_num, std::vector<pool_block_inargv> &out)
  {
    std::vector<pool_block_inargv> result;
    for (auto it = array.begin(0); it != array.end(); ++it)
    {
      shm_data_addr addr = it->addr;
      if (!ct_range_ok(pool, addr, it->pages) || it->data_num != data_num)
        return LBERR_ARGV_WRONG;
      pool_block_inargv block = {};
      block.block_pos = it.pos();
      block.block_mem_size = (int64)it->pages * pool.get_page_size();
      block.block_mem = pool.addr2page(addr);
      if (block.block_mem == nullptr)
        return LBERR_OBJ_INIT_FAIL;
      result.push_back(block);
    }
    out.swap(result);
    return 0;
  }

  static void ct_free_blocks(shm_block_pool &pool, shm_data_addr addr, int32 pages, int32 count)
  {
    vec_fixed<shm_container_blk_addr> array;
    if (ct_bind_blocks(pool, addr, pages, count, array) != 0)
      return; // 账坏时不猜位置归还，避免误还其他容器的页。
    for (auto it = array.begin(0); it != array.end(); ++it)
    {
      shm_container_blk_addr block = *it;
      array.remove(it.pos());
      ct_return(pool, block.addr, block.pages);
    }
    array.close();
    ct_return(pool, addr, pages);
  }

  static void ct_dispose(shm_block_pool &pool, que_reg &r) { ct_return(pool, r.blk_addr, r.blk_pages); }
  static void ct_dispose(shm_block_pool &pool, vfix_reg &r) { ct_return(pool, r.blk_addr, r.blk_pages); }
  static void ct_dispose(shm_block_pool &pool, pfix_reg &r) { ct_return(pool, r.blk_addr, r.blk_pages); }
  static void ct_dispose(shm_block_pool &pool, hfix_reg &r) { ct_return(pool, r.blk_addr, r.blk_pages); }
  static void ct_dispose(shm_block_pool &pool, vexp_reg &r)
  {
    ct_return(pool, r.cur_addr, r.cur_pages);
    if (!ct_same(r.cur_addr, r.pend_addr))
      ct_return(pool, r.pend_addr, r.pend_pages);
    pool.release_smblock(r.head);
  }
  static void ct_dispose(shm_block_pool &pool, hexp_reg &r)
  {
    ct_free_blocks(pool, r.kv_blk_addr, r.kv_blk_pages,
                   (int32)(((int64)r.max_kv_num + r.kv_per_block - 1) / r.kv_per_block));
    ct_return(pool, r.bask_old, r.bask_old_pages);
    if (!ct_same(r.bask_old, r.bask_new))
      ct_return(pool, r.bask_new, r.bask_new_pages);
    pool.release_smblock(r.head);
  }
  static void ct_dispose(shm_block_pool &pool, pexp_reg &r)
  {
    ct_free_blocks(pool, r.data_blk_addr, r.data_blk_pages,
                   (int32)(((int64)r.max_cache_num + r.it_num - 1) / r.it_num));
    pool.release_smblock(r.head);
  }

  template <typename R>
  static int32 ct_destroy(shm_block_pool &pool, vec_expand<R, shm_type_container_alloc> &array, int32 id)
  {
    R *record = nullptr;
    int32 ret = ct_get(array, id, record);
    if (ret != 0)
      return ret;
    R copy = *record;
    if (!array.remove(id))
      return LBERR_OBJ_NOT_HAVE;
    ct_dispose(pool, copy); // 先销登记再归还，销毁中断最多泄漏，不保留已还页的登记。
    return 0;
  }

  template <typename R>
  static void ct_close_registry(shm_block_pool &pool, shm_type_container_head &reg,
                                 shm_type_container_alloc &alloc, vec_expand<R, shm_type_container_alloc> &array)
  {
    if (!array.is_inited() && reg.head.state == 1 &&
        ct_bind_registry(pool, reg, alloc, array) != 0)
      return;
    if (array.is_inited())
    {
      for (auto it = array.begin(0); it != array.end(); ++it)
        ct_destroy(pool, array, it.pos());
      array.close();
    }
    ct_return(pool, reg.cur_addr, reg.cur_pages);
    if (!ct_same(reg.cur_addr, reg.pend_addr))
      ct_return(pool, reg.pend_addr, reg.pend_pages);
    shm_addr_init(reg.cur_addr);
    shm_addr_init(reg.pend_addr);
  }

  int32 shm_type_container_alloc::init(shm_block_pool *tp, shm_type_container_head *tcon)
  {
    if (tp == nullptr || tcon == nullptr || tcon->expand_max <= 0)
      return LBERR_ARGV_WRONG;
    pool = tp;
    container = tcon;
    return 0;
  }
  int64 shm_type_container_alloc::alloc(void *&out, int64 bytes, size_t align)
  {
    out = nullptr;
    return pool && container ? ct_vec_alloc(*pool, *container, out, bytes, align) : 0;
  }
  void shm_type_container_alloc::release(void *buf, int64, size_t)
  {
    if (pool && container)
      ct_vec_release(*pool, *container, buf);
  }

  int32 shm_vexp_alloc::init(shmem_containers *owner, int32 id)
  {
    if (owner == nullptr)
      return LBERR_ARGV_WRONG;
    vexp_reg reg;
    int32 ret = owner->get_item(id, reg);
    if (ret == 0)
    {
      manager = owner;
      container_id = id;
    }
    return ret;
  }
  int64 shm_vexp_alloc::alloc(void *&out, int64 bytes, size_t align)
  {
    out = nullptr;
    return manager ? manager->alloc_vec_data(container_id, out, bytes, align) : 0;
  }
  void shm_vexp_alloc::release(void *buf, int64 bytes, size_t align)
  {
    if (manager)
      manager->release_vec_data(container_id, buf, bytes, align);
  }

  shm_hexp_alloc::shm_hexp_alloc(const shm_hexp_alloc &other)
      : manager(other.manager), container_id(other.container_id), data_blks() {}
  shm_hexp_alloc::~shm_hexp_alloc() { ct_unbind_blocks(data_blks); }
  int32 shm_hexp_alloc::init(shmem_containers *owner, int32 id)
  {
    if (owner == nullptr)
      return LBERR_ARGV_WRONG;
    ct_unbind_blocks(data_blks);
    int32 ret = owner->bind_blocks(CT_HASH_EXPAND, id, data_blks);
    manager = ret == 0 ? owner : nullptr;
    container_id = ret == 0 ? id : -1;
    return ret;
  }
  int64 shm_hexp_alloc::alloc(void *&out, int64 bytes, size_t align, int32 pos)
  {
    out = nullptr;
    return manager ? manager->alloc_block(CT_HASH_EXPAND, container_id, data_blks, out, bytes, align, pos) : 0;
  }
  void shm_hexp_alloc::release(void *buf, int64 bytes, size_t align, int32 pos)
  {
    if (manager)
      manager->release_block(CT_HASH_EXPAND, container_id, data_blks, buf, bytes, align, pos);
  }
  int64 shm_hexp_alloc::bask_alloc(void *&out, int64 bytes, size_t align)
  {
    out = nullptr;
    return manager ? manager->alloc_basket(container_id, out, bytes, align) : 0;
  }
  void shm_hexp_alloc::bask_release(void *buf, int64 bytes, size_t align)
  {
    if (manager)
      manager->release_basket(container_id, buf, bytes, align);
  }

  shm_pexp_alloc::shm_pexp_alloc(const shm_pexp_alloc &other)
      : manager(other.manager), container_id(other.container_id), data_blks() {}
  shm_pexp_alloc::~shm_pexp_alloc() { ct_unbind_blocks(data_blks); }
  int32 shm_pexp_alloc::init(shmem_containers *owner, int32 id)
  {
    if (owner == nullptr)
      return LBERR_ARGV_WRONG;
    ct_unbind_blocks(data_blks);
    int32 ret = owner->bind_blocks(CT_POOL_EXPAND, id, data_blks);
    manager = ret == 0 ? owner : nullptr;
    container_id = ret == 0 ? id : -1;
    return ret;
  }
  int64 shm_pexp_alloc::alloc(void *&out, int64 bytes, size_t align, int32 pos)
  {
    out = nullptr;
    return manager ? manager->alloc_block(CT_POOL_EXPAND, container_id, data_blks, out, bytes, align, pos) : 0;
  }
  void shm_pexp_alloc::release(void *buf, int64 bytes, size_t align, int32 pos)
  {
    if (manager)
      manager->release_block(CT_POOL_EXPAND, container_id, data_blks, buf, bytes, align, pos);
  }

  shmem_containers::~shmem_containers() { close(); }
  bool shmem_containers::is_inited() const { return root != nullptr; }

  int32 shmem_containers::init(shm_block_pool *block_pool, shm_ct_root &root_page)
  {
    if (root != nullptr)
      return pool == block_pool && root == &root_page ? 0 : LBERR_OBJ_STATE_LIMIT;
    if (block_pool == nullptr || block_pool->get_cur_area_num() == 0 ||
        (size_t)block_pool->get_page_size() < sizeof(root_page))
      return LBERR_ARGV_WRONG;
    int64 magic = atomic_load64(&root_page.magic);
    if (magic != 0 && magic != SHM_CT_MAGIC)
      return LBERR_ARGV_WRONG;
    if (magic == 0)
    {
      std::memset(static_cast<void *>(&root_page), 0, sizeof(root_page));
      shm_addr_init(root_page.seg_addr);
      for (int32 i = 0; i < 7; ++i)
      {
        auto &r = root_page.type_cons[i];
        shm_addr_init(r.cur_addr);
        shm_addr_init(r.pend_addr);
        r.expand_max = 64;
        r.container_type = CT_TYPES[i];
      }
      atomic_store64(&root_page.magic, SHM_CT_MAGIC);
    }
    for (int32 i = 0; i < 7; ++i)
    {
      auto &r = root_page.type_cons[i];
      if (r.container_type != CT_TYPES[i] || type_alloc[i].init(block_pool, &r) != 0)
        return LBERR_ARGV_WRONG;
    }
    pool = block_pool;
    root = &root_page;
    return 0;
  }

  void shmem_containers::close()
  {
    if (root == nullptr)
      return;
    clock_guard<cmutex> guard(op_lock);
    atomic_store64(&root->magic, 0);
    ct_close_registry(*pool, root->type_cons[0], type_alloc[0], que_container);
    ct_close_registry(*pool, root->type_cons[1], type_alloc[1], vfix_container);
    ct_close_registry(*pool, root->type_cons[2], type_alloc[2], vexp_container);
    ct_close_registry(*pool, root->type_cons[3], type_alloc[3], hfix_container);
    ct_close_registry(*pool, root->type_cons[4], type_alloc[4], hexp_container);
    ct_close_registry(*pool, root->type_cons[5], type_alloc[5], pfix_container);
    ct_close_registry(*pool, root->type_cons[6], type_alloc[6], pexp_container);
    std::memset(static_cast<void *>(root), 0, sizeof(*root));
    root = nullptr;
    pool = nullptr;
  }

  int32 shmem_containers::ensure_container(int32 type)
  {
    if (root == nullptr)
      return LBERR_OBJ_INIT_FAIL;
    switch (type)
    {
    case CT_QUE_SEQ_FIXED: case CT_QUE_SEQ_BUF: case CT_QUE_CCW_FIXED: case CT_QUE_CCW_BUF:
      return ct_bind_registry(*pool, root->type_cons[0], type_alloc[0], que_container);
    case CT_VEC_FIXED: return ct_bind_registry(*pool, root->type_cons[1], type_alloc[1], vfix_container);
    case CT_VEC_EXPAND: return ct_bind_registry(*pool, root->type_cons[2], type_alloc[2], vexp_container);
    case CT_HASH_FIXED:
      return ct_bind_registry(*pool, root->type_cons[3], type_alloc[3], hfix_container);
    case CT_HASH_EXPAND: return ct_bind_registry(*pool, root->type_cons[4], type_alloc[4], hexp_container);
    case CT_POOL_FIXED: return ct_bind_registry(*pool, root->type_cons[5], type_alloc[5], pfix_container);
    case CT_POOL_EXPAND: return ct_bind_registry(*pool, root->type_cons[6], type_alloc[6], pexp_container);
    default: return LBERR_ARGV_WRONG;
    }
  }

  int32 shmem_containers::bind_blocks(int32 type, int32 id, vec_fixed<shm_container_blk_addr> &blocks)
  {
    clock_guard<cmutex> guard(op_lock);
    return bind_blocks_locked(type, id, blocks);
  }
  int32 shmem_containers::bind_blocks_locked(int32 type, int32 id, vec_fixed<shm_container_blk_addr> &blocks)
  {
    int32 ret = ensure_container(type);
    if (ret != 0)
      return ret;
    if (type == CT_HASH_EXPAND)
    {
      hexp_reg *r = nullptr;
      ret = ct_get(hexp_container, id, r);
      if (ret != 0)
        return ret;
      if (r->kv_per_block <= 0 || r->max_kv_num <= 0)
        return LBERR_ARGV_WRONG;
      return ct_bind_blocks(*pool, r->kv_blk_addr, r->kv_blk_pages,
                              (int32)(((int64)r->max_kv_num + r->kv_per_block - 1) / r->kv_per_block), blocks);
    }
    if (type == CT_POOL_EXPAND)
    {
      pexp_reg *r = nullptr;
      ret = ct_get(pexp_container, id, r);
      if (ret != 0)
        return ret;
      if (r->it_num <= 0 || r->max_cache_num <= 0)
        return LBERR_ARGV_WRONG;
      return ct_bind_blocks(*pool, r->data_blk_addr, r->data_blk_pages,
                              (int32)(((int64)r->max_cache_num + r->it_num - 1) / r->it_num), blocks);
    }
    return LBERR_ARGV_WRONG;
  }

  int64 shmem_containers::alloc_vec_data(int32 id, void *&out, int64 bytes, size_t align)
  {
    out = nullptr;
    clock_guard<cmutex> guard(op_lock);
    if (ensure_container(CT_VEC_EXPAND) != 0)
      return 0;
    vexp_reg *r = nullptr;
    return ct_get(vexp_container, id, r) == 0 ? ct_vec_alloc(*pool, *r, out, bytes, align) : 0;
  }
  void shmem_containers::release_vec_data(int32 id, void *buf, int64, size_t)
  {
    clock_guard<cmutex> guard(op_lock);
    if (ensure_container(CT_VEC_EXPAND) != 0)
      return;
    vexp_reg *r = nullptr;
    if (ct_get(vexp_container, id, r) == 0)
      ct_vec_release(*pool, *r, buf);
  }

  int64 shmem_containers::alloc_basket(int32 id, void *&out, int64 bytes, size_t align)
  {
    out = nullptr;
    clock_guard<cmutex> guard(op_lock);
    if (ensure_container(CT_HASH_EXPAND) != 0)
      return 0;
    hexp_reg *r = nullptr;
    if (ct_get(hexp_container, id, r) != 0 ||
        (shm_addr_page_valid(r->bask_old) && !ct_same(r->bask_old, r->bask_new)))
      return 0; // 上一轮换页未归还旧页时，不覆盖任一槽。
    char *mem = nullptr;
    shm_data_addr addr;
    int32 pages = 0;
    if (ct_take(*pool, bytes, align, addr, pages, mem) != 0)
      return 0;
    r->bask_old_pages = r->bask_new_pages;
    shm_addr_set(r->bask_old, r->bask_new);
    r->bask_new_pages = pages;
    shm_addr_set(r->bask_new, addr);
    out = mem;
    return (int64)pages * pool->get_page_size();
  }
  void shmem_containers::release_basket(int32 id, void *buf, int64, size_t)
  {
    if (buf == nullptr)
      return;
    clock_guard<cmutex> guard(op_lock);
    if (ensure_container(CT_HASH_EXPAND) != 0)
      return;
    hexp_reg *r = nullptr;
    if (ct_get(hexp_container, id, r) != 0)
      return;
    shm_data_addr old = r->bask_old, next = r->bask_new;
    if (shm_addr_page_valid(old) && buf == pool->addr2page(old))
    {
      int32 pages = r->bask_old_pages;
      if (ct_same(old, next))
      {
        shm_addr_init(r->bask_old);
        shm_addr_init(r->bask_new);
        r->bask_old_pages = r->bask_new_pages = 0;
      }
      else
      {
        r->bask_old_pages = r->bask_new_pages;
        shm_addr_set(r->bask_old, next);
      }
      ct_return(*pool, old, pages);
    }
    else if (shm_addr_page_valid(next) && buf == pool->addr2page(next))
    {
      int32 pages = r->bask_new_pages;
      // 新页供给失败回滚：旧页重新成为当前页，下一次换页仍能正常申请。
      r->bask_new_pages = r->bask_old_pages;
      shm_addr_set(r->bask_new, old);
      ct_return(*pool, next, pages);
    }
  }

  int64 shmem_containers::alloc_block(int32 type, int32 id, vec_fixed<shm_container_blk_addr> &blocks,
                                      void *&out, int64 bytes, size_t align, int32 pos)
  {
    out = nullptr;
    clock_guard<cmutex> guard(op_lock);
    if (bind_blocks_locked(type, id, blocks) != 0 || pos < 0 || pos >= blocks.size())
      return 0;
    shm_container_blk_addr existing;
    if (blocks.read(existing, pos) == 0)
      return 0;
    int32 data_num = 0, standard = 0;
    if (type == CT_HASH_EXPAND)
    {
      hexp_reg *r = nullptr;
      if (ct_get(hexp_container, id, r) != 0)
        return 0;
      data_num = r->kv_per_block;
      standard = r->kv_blk_size;
    }
    else
    {
      pexp_reg *r = nullptr;
      if (ct_get(pexp_container, id, r) != 0)
        return 0;
      data_num = r->it_num;
    }
    int32 pages = ct_pages(*pool, bytes, align);
    if (pages == 0 || (standard > 0 && (int64)pages * pool->get_page_size() != standard))
      return 0;
    shm_container_blk_addr record = {};
    char *mem = nullptr;
    if (ct_take(*pool, bytes, align, record.addr, record.pages, mem) != 0)
      return 0;
    record.data_num = data_num;
    if (blocks.write(record, pos) != 0)
    {
      ct_return(*pool, record.addr, record.pages);
      return 0;
    }
    out = mem;
    return (int64)record.pages * pool->get_page_size();
  }
  void shmem_containers::release_block(int32 type, int32 id, vec_fixed<shm_container_blk_addr> &blocks,
                                       void *buf, int64 bytes, size_t, int32 pos)
  {
    if (buf == nullptr)
      return;
    clock_guard<cmutex> guard(op_lock);
    if (bind_blocks_locked(type, id, blocks) != 0 || pos < 0 || pos >= blocks.size())
      return;
    shm_container_blk_addr record;
    if (blocks.read(record, pos) != 0 || buf != pool->addr2page(record.addr) ||
        bytes != (int64)record.pages * pool->get_page_size())
      return;
    if (blocks.remove(pos))
      ct_return(*pool, record.addr, record.pages);
  }

  int32 shmem_containers::create_que(int32 type, int64 bytes, int64 design, int32 align,
                                     int32 &out_id, que_comm_head *&out_head, char *&out_buf)
  {
    clock_guard<cmutex> guard(op_lock);
    if (root == nullptr)
      return LBERR_OBJ_INIT_FAIL;
    if (type < CT_QUE_SEQ_FIXED || type > CT_QUE_CCW_BUF || bytes <= 0 || design < 0 || !ct_align_ok(align))
      return LBERR_ARGV_WRONG;
    int64 off = (int64)ALIGN_UP(sizeof(que_comm_head), (size_t)align);
    if (bytes > std::numeric_limits<int64>::max() - off)
      return LBERR_ARGV_WRONG;
    int32 ret = ensure_container(type);
    if (ret != 0)
      return ret;
    que_reg reg = {};
    char *mem = nullptr;
    ret = ct_take(*pool, off + bytes, align, reg.blk_addr, reg.blk_pages, mem);
    if (ret != 0)
      return ret;
    reg.que_size = bytes;
    reg.design = design;
    reg.align_byte = align;
    reg.que_type = type;
    ret = ct_add(que_container, reg, out_id);
    if (ret != 0)
      ct_dispose(*pool, reg);
    else
    {
      out_head = reinterpret_cast<que_comm_head *>(mem);
      out_buf = mem + off;
    }
    return ret;
  }
  int32 shmem_containers::open_que(int32 id, que_comm_head *&out_head, char *&out_buf, que_reg &out_reg)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_QUE_SEQ_FIXED);
    que_reg *r = nullptr;
    if (ret == 0)
      ret = ct_get(que_container, id, r);
    if (ret != 0)
      return ret;
    if (!ct_align_ok(r->align_byte) || !ct_range_ok(*pool, r->blk_addr, r->blk_pages))
      return LBERR_ARGV_WRONG;
    int64 off = (int64)ALIGN_UP(sizeof(que_comm_head), (size_t)r->align_byte);
    if (r->que_size <= 0 || r->que_size > (int64)r->blk_pages * pool->get_page_size() - off ||
        r->que_type < CT_QUE_SEQ_FIXED || r->que_type > CT_QUE_CCW_BUF)
      return LBERR_ARGV_WRONG;
    char *mem = pool->addr2page(r->blk_addr);
    if (mem == nullptr)
      return LBERR_OBJ_INIT_FAIL;
    out_reg = *r;
    out_head = reinterpret_cast<que_comm_head *>(mem);
    out_buf = mem + off;
    return 0;
  }

  int32 shmem_containers::create_vec_fixed(int32 num, int64 bytes, size_t align,
                                        int32 &out_id, vec_fixed_head *&out_head, void *&out_data)
  {
    clock_guard<cmutex> guard(op_lock);
    if (root == nullptr)
      return LBERR_OBJ_INIT_FAIL;
    if (num <= 0 || bytes <= 0 || !ct_align_ok(align))
      return LBERR_ARGV_WRONG;
    int64 off = (int64)ALIGN_UP(sizeof(vec_fixed_head), align);
    if (bytes > std::numeric_limits<int64>::max() - off)
      return LBERR_ARGV_WRONG;
    int32 ret = ensure_container(CT_VEC_FIXED);
    if (ret != 0)
      return ret;
    vfix_reg reg = {};
    char *mem = nullptr;
    ret = ct_take(*pool, off + bytes, align, reg.blk_addr, reg.blk_pages, mem);
    if (ret != 0)
      return ret;
    reg.design_num = num;
    reg.data_align = (int32)align;
    ret = ct_add(vfix_container, reg, out_id);
    if (ret != 0)
      ct_dispose(*pool, reg);
    else
    {
      out_head = reinterpret_cast<vec_fixed_head *>(mem);
      out_data = mem + off;
    }
    return ret;
  }
  int32 shmem_containers::open_vec_fixed(int32 id, vec_fixed_head *&out_head, void *&out_data, vfix_reg &out_reg)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_VEC_FIXED);
    vfix_reg *r = nullptr;
    if (ret == 0)
      ret = ct_get(vfix_container, id, r);
    if (ret != 0)
      return ret;
    if (r->design_num <= 0 || !ct_align_ok(r->data_align) || !ct_range_ok(*pool, r->blk_addr, r->blk_pages))
      return LBERR_ARGV_WRONG;
    int64 off = (int64)ALIGN_UP(sizeof(vec_fixed_head), (size_t)r->data_align);
    char *mem = pool->addr2page(r->blk_addr);
    if (mem == nullptr || off >= (int64)r->blk_pages * pool->get_page_size())
      return LBERR_OBJ_INIT_FAIL;
    out_reg = *r;
    out_head = reinterpret_cast<vec_fixed_head *>(mem);
    out_data = mem + off;
    return 0;
  }

  int32 shmem_containers::create_pool_fixed(int32 num, int64 bytes, size_t align,
                                        int32 &out_id, pool_fixed_head *&out_head, void *&out_data)
  {
    clock_guard<cmutex> guard(op_lock);
    if (root == nullptr)
      return LBERR_OBJ_INIT_FAIL;
    if (num <= 0 || bytes <= 0 || !ct_align_ok(align))
      return LBERR_ARGV_WRONG;
    int64 off = (int64)ALIGN_UP(sizeof(pool_fixed_head), align);
    if (bytes > std::numeric_limits<int64>::max() - off)
      return LBERR_ARGV_WRONG;
    int32 ret = ensure_container(CT_POOL_FIXED);
    if (ret != 0)
      return ret;
    pfix_reg reg = {};
    char *mem = nullptr;
    ret = ct_take(*pool, off + bytes, align, reg.blk_addr, reg.blk_pages, mem);
    if (ret != 0)
      return ret;
    reg.design_num = num;
    reg.data_align = (int32)align;
    ret = ct_add(pfix_container, reg, out_id);
    if (ret != 0)
      ct_dispose(*pool, reg);
    else
    {
      out_head = reinterpret_cast<pool_fixed_head *>(mem);
      out_data = mem + off;
    }
    return ret;
  }
  int32 shmem_containers::open_pool_fixed(int32 id, pool_fixed_head *&out_head, void *&out_data, pfix_reg &out_reg)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_POOL_FIXED);
    pfix_reg *r = nullptr;
    if (ret == 0)
      ret = ct_get(pfix_container, id, r);
    if (ret != 0)
      return ret;
    if (r->design_num <= 0 || !ct_align_ok(r->data_align) || !ct_range_ok(*pool, r->blk_addr, r->blk_pages))
      return LBERR_ARGV_WRONG;
    int64 off = (int64)ALIGN_UP(sizeof(pool_fixed_head), (size_t)r->data_align);
    char *mem = pool->addr2page(r->blk_addr);
    if (mem == nullptr || off >= (int64)r->blk_pages * pool->get_page_size())
      return LBERR_OBJ_INIT_FAIL;
    out_reg = *r;
    out_head = reinterpret_cast<pool_fixed_head *>(mem);
    out_data = mem + off;
    return 0;
  }

  int32 shmem_containers::create_hash_fixed(int32 type, int32 num, int32 multi,
                                            int64 basket_bytes, int64 kv_bytes, size_t basket_align, size_t kv_align,
                                            int32 &out_id, hashmap_fixed_head *&out_head, void *&out_basket, void *&out_kv)
  {
    clock_guard<cmutex> guard(op_lock);
    if (root == nullptr)
      return LBERR_OBJ_INIT_FAIL;
    if (type != CT_HASH_FIXED || num <= 0 || multi <= 0 ||
        basket_bytes <= 0 || kv_bytes <= 0 || !ct_align_ok(basket_align) || !ct_align_ok(kv_align))
      return LBERR_ARGV_WRONG;
    int64 off_b = (int64)ALIGN_UP(sizeof(hashmap_fixed_head), basket_align);
    int64 max = std::numeric_limits<int64>::max();
    if (basket_bytes > max - off_b - (int64)kv_align)
      return LBERR_ARGV_WRONG;
    int64 off_k = (int64)ALIGN_UP(off_b + basket_bytes, kv_align);
    if (kv_bytes > max - off_k)
      return LBERR_ARGV_WRONG;
    int32 ret = ensure_container(type);
    if (ret != 0)
      return ret;
    hfix_reg reg = {};
    char *mem = nullptr;
    ret = ct_take(*pool, off_k + kv_bytes, kv_align, reg.blk_addr, reg.blk_pages, mem);
    if (ret != 0)
      return ret;
    reg.it_num = num;
    reg.basket_multi = multi;
    reg.off_basket = off_b;
    reg.off_kv = off_k;
    reg.bask_bytes = basket_bytes;
    reg.kv_bytes = kv_bytes;
    ret = ct_add(hfix_container, reg, out_id);
    if (ret != 0)
      ct_dispose(*pool, reg);
    else
    {
      out_head = reinterpret_cast<hashmap_fixed_head *>(mem);
      out_basket = mem + off_b;
      out_kv = mem + off_k;
    }
    return ret;
  }
  int32 shmem_containers::open_hash_fixed(int32 id, hashmap_fixed_head *&out_head,
                                          void *&out_basket, void *&out_kv, hfix_reg &out_reg)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_HASH_FIXED);
    hfix_reg *r = nullptr;
    if (ret == 0)
      ret = ct_get(hfix_container, id, r);
    if (ret != 0)
      return ret;
    int64 total = (int64)r->blk_pages * pool->get_page_size();
    if (!ct_range_ok(*pool, r->blk_addr, r->blk_pages) || r->it_num <= 0 || r->basket_multi <= 0 ||
        r->off_basket < (int64)sizeof(hashmap_fixed_head) || r->bask_bytes <= 0 ||
        r->off_basket > total || r->bask_bytes > total - r->off_basket ||
        r->off_kv < r->off_basket + r->bask_bytes || r->off_kv > total ||
        r->kv_bytes <= 0 || r->kv_bytes > total - r->off_kv)
      return LBERR_ARGV_WRONG;
    char *mem = pool->addr2page(r->blk_addr);
    if (mem == nullptr)
      return LBERR_OBJ_INIT_FAIL;
    out_reg = *r;
    out_head = reinterpret_cast<hashmap_fixed_head *>(mem);
    out_basket = mem + r->off_basket;
    out_kv = mem + r->off_kv;
    return 0;
  }

  int32 shmem_containers::create_vec_expand(int32 num, int32 expand_max, int64 bytes,
                                            int32 &out_id, vec_expand_head *&out_head, void *&out_data,
                                            int64 &out_bytes, shm_vexp_alloc &sup)
  {
    // 登记发布和供给器绑定分别取锁；删除须遵守业务先关闭实例的约定。
    int32 id = -1;
    char *mem = nullptr, *head_mem = nullptr;
    vexp_reg reg = {};
    {
      clock_guard<cmutex> guard(op_lock);
      if (root == nullptr)
        return LBERR_OBJ_INIT_FAIL;
      if (num < 0 || expand_max <= 0 || ct_pages(*pool, bytes, CACHE_ALIGN_SIZE) == 0)
        return LBERR_ARGV_WRONG;
      int32 ret = ensure_container(CT_VEC_EXPAND);
      if (ret != 0)
        return ret;
      ret = pool->take_smblock(head_mem, reg.head);
      if (ret != 0)
        return ret;
      std::memset(head_mem, 0, shm_smblock_size);
      shm_addr_init(reg.pend_addr);
      reg.init_num = num;
      reg.expand_max = expand_max;
      ret = ct_take(*pool, bytes, CACHE_ALIGN_SIZE, reg.cur_addr, reg.cur_pages, mem);
      if (ret != 0)
      {
        pool->release_smblock(reg.head);
        return ret;
      }
      ret = ct_add(vexp_container, reg, id);
      if (ret != 0)
      {
        ct_dispose(*pool, reg);
        return ret;
      }
    }
    int32 ret = sup.init(this, id);
    if (ret != 0)
    {
      destroy_vec_expand(id);
      return ret;
    }
    out_id = id;
    out_head = reinterpret_cast<vec_expand_head *>(head_mem);
    out_data = mem;
    out_bytes = (int64)reg.cur_pages * page_bytes();
    return 0;
  }
  int32 shmem_containers::open_vec_expand(int32 id, vec_expand_head *&out_head, void *&out_data,
                                          int64 &out_bytes, int32 &out_num, int32 &out_max, shm_vexp_alloc &sup)
  {
    vexp_reg reg;
    vec_expand_head *head = nullptr;
    void *data = nullptr;
    {
      clock_guard<cmutex> guard(op_lock);
      int32 ret = ensure_container(CT_VEC_EXPAND);
      vexp_reg *r = nullptr;
      if (ret == 0)
        ret = ct_get(vexp_container, id, r);
      if (ret != 0)
        return ret;
      head = reinterpret_cast<vec_expand_head *>(pool->addr2smblock(r->head));
      if (head == nullptr)
        return LBERR_OBJ_INIT_FAIL;
      ret = ct_vec_check(*pool, *head, r->cur_addr, r->cur_pages, r->pend_addr);
      if (ret != 0)
        return ret;
      if (r->init_num < 0 || r->expand_max <= 0)
        return LBERR_ARGV_WRONG;
      reg = *r;
      data = pool->addr2page(reg.cur_addr);
    }
    int32 ret = sup.init(this, id);
    if (ret != 0)
      return ret;
    out_head = head;
    out_data = data;
    out_bytes = (int64)reg.cur_pages * page_bytes();
    out_num = reg.init_num;
    out_max = reg.expand_max;
    return 0;
  }

  int32 shmem_containers::create_hash_expand(int32 per_block, int32 max_num, int32 init_num,
                                             int64 block_bytes, int32 &out_id,
                                             hashmap_expand_head *&out_head, shm_hexp_alloc &sup)
  {
    int32 id = -1;
    char *head_mem = nullptr;
    {
      clock_guard<cmutex> guard(op_lock);
      if (root == nullptr)
        return LBERR_OBJ_INIT_FAIL;
      int32 pages = ct_pages(*pool, block_bytes, CACHE_ALIGN_SIZE);
      if (per_block <= 0 || max_num <= 0 || init_num < 0 || init_num > max_num || pages == 0 ||
          pool->get_page_size() > 16384 || (int64)pages * pool->get_page_size() > std::numeric_limits<int32>::max())
        return LBERR_ARGV_WRONG;
      int32 ret = ensure_container(CT_HASH_EXPAND);
      if (ret != 0)
        return ret;
      hexp_reg reg = {};
      ret = pool->take_smblock(head_mem, reg.head);
      if (ret != 0)
        return ret;
      std::memset(head_mem, 0, shm_smblock_size);
      shm_addr_init(reg.bask_old);
      shm_addr_init(reg.bask_new);
      reg.kv_blk_size = pages * pool->get_page_size();
      reg.kv_per_block = per_block;
      reg.max_kv_num = max_num;
      reg.init_kv_num = init_num;
      int32 count = (int32)(((int64)max_num + per_block - 1) / per_block);
      ret = ct_take_blocks(*pool, count, reg.kv_blk_addr, reg.kv_blk_pages);
      if (ret == 0)
        ret = ct_add(hexp_container, reg, id);
      if (ret != 0)
      {
        ct_return(*pool, reg.kv_blk_addr, reg.kv_blk_pages);
        pool->release_smblock(reg.head);
        return ret;
      }
    }
    int32 ret = sup.init(this, id);
    if (ret != 0)
    {
      destroy_hash_expand(id);
      return ret;
    }
    out_id = id;
    out_head = reinterpret_cast<hashmap_expand_head *>(head_mem);
    return 0;
  }
  int32 shmem_containers::open_hash_expand(int32 id, hashmap_expand_head *&out_head,
                                           hashmap_block_inargv &out_old, hashmap_block_inargv &out_new,
                                           std::vector<pool_block_inargv> &out_kv, shm_hexp_alloc &sup, hexp_reg &out_reg)
  {
    int32 ret = sup.init(this, id);
    if (ret != 0)
      return ret;
    clock_guard<cmutex> guard(op_lock);
    hexp_reg *r = nullptr;
    ret = ct_get(hexp_container, id, r);
    if (ret != 0)
      return ret;
    hashmap_expand_head *head = reinterpret_cast<hashmap_expand_head *>(pool->addr2smblock(r->head));
    if (head == nullptr)
      return LBERR_OBJ_INIT_FAIL;
    hashmap_block_inargv old = {}, next = {};
    if (shm_addr_page_valid(r->bask_old))
    {
      if (!ct_range_ok(*pool, r->bask_old, r->bask_old_pages))
        return LBERR_ARGV_WRONG;
      old.block_mem = pool->addr2page(r->bask_old);
      old.block_mem_size = (int64)r->bask_old_pages * pool->get_page_size();
    }
    if (shm_addr_page_valid(r->bask_new))
    {
      if (!ct_range_ok(*pool, r->bask_new, r->bask_new_pages))
        return LBERR_ARGV_WRONG;
      next.block_mem = pool->addr2page(r->bask_new);
      next.block_mem_size = (int64)r->bask_new_pages * pool->get_page_size();
    }
    vec_fixed<shm_container_blk_addr> records;
    ret = ct_bind_blocks(*pool, r->kv_blk_addr, r->kv_blk_pages,
                         (int32)(((int64)r->max_kv_num + r->kv_per_block - 1) / r->kv_per_block), records, 0);
    if (ret == 0)
      ret = ct_enum_blocks(*pool, records, r->kv_per_block, out_kv);
    if (ret != 0)
      return ret;
    out_head = head;
    out_old = old;
    out_new = next;
    out_reg = *r;
    return 0;
  }

  int32 shmem_containers::create_pool_expand(int32 per_block, int32 max_num, int64 block_bytes,
                                             int32 &out_id, pool_expand_head *&out_head, shm_pexp_alloc &sup)
  {
    int32 id = -1;
    char *head_mem = nullptr;
    {
      clock_guard<cmutex> guard(op_lock);
      if (root == nullptr)
        return LBERR_OBJ_INIT_FAIL;
      if (per_block <= 0 || max_num <= 0 || ct_pages(*pool, block_bytes, CACHE_ALIGN_SIZE) == 0)
        return LBERR_ARGV_WRONG;
      int32 ret = ensure_container(CT_POOL_EXPAND);
      if (ret != 0)
        return ret;
      pexp_reg reg = {};
      ret = pool->take_smblock(head_mem, reg.head);
      if (ret != 0)
        return ret;
      std::memset(head_mem, 0, shm_smblock_size);
      reg.it_num = per_block;
      reg.max_cache_num = max_num;
      int32 count = (int32)(((int64)max_num + per_block - 1) / per_block);
      ret = ct_take_blocks(*pool, count, reg.data_blk_addr, reg.data_blk_pages);
      if (ret == 0)
        ret = ct_add(pexp_container, reg, id);
      if (ret != 0)
      {
        ct_return(*pool, reg.data_blk_addr, reg.data_blk_pages);
        pool->release_smblock(reg.head);
        return ret;
      }
    }
    int32 ret = sup.init(this, id);
    if (ret != 0)
    {
      destroy_pool_expand(id);
      return ret;
    }
    out_id = id;
    out_head = reinterpret_cast<pool_expand_head *>(head_mem);
    return 0;
  }
  int32 shmem_containers::open_pool_expand(int32 id, pool_expand_head *&out_head,
                                           std::vector<pool_block_inargv> &out_blocks,
                                           shm_pexp_alloc &sup, pexp_reg &out_reg)
  {
    int32 ret = sup.init(this, id);
    if (ret != 0)
      return ret;
    clock_guard<cmutex> guard(op_lock);
    pexp_reg *r = nullptr;
    ret = ct_get(pexp_container, id, r);
    if (ret != 0)
      return ret;
    pool_expand_head *head = reinterpret_cast<pool_expand_head *>(pool->addr2smblock(r->head));
    if (head == nullptr)
      return LBERR_OBJ_INIT_FAIL;
    vec_fixed<shm_container_blk_addr> records;
    ret = ct_bind_blocks(*pool, r->data_blk_addr, r->data_blk_pages,
                         (int32)(((int64)r->max_cache_num + r->it_num - 1) / r->it_num), records, 0);
    if (ret == 0)
      ret = ct_enum_blocks(*pool, records, r->it_num, out_blocks);
    if (ret != 0)
      return ret;
    out_head = head;
    out_reg = *r;
    return 0;
  }

  int32 shmem_containers::destroy_que(int32 id)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_QUE_SEQ_FIXED);
    return ret == 0 ? ct_destroy(*pool, que_container, id) : ret;
  }
  int32 shmem_containers::get_item(int32 id, que_reg &out)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_QUE_SEQ_FIXED);
    que_reg *r = nullptr;
    if (ret == 0)
      ret = ct_get(que_container, id, r);
    if (ret == 0)
      out = *r;
    return ret;
  }

  int32 shmem_containers::destroy_vec_fixed(int32 id)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_VEC_FIXED);
    return ret == 0 ? ct_destroy(*pool, vfix_container, id) : ret;
  }
  int32 shmem_containers::get_item(int32 id, vfix_reg &out)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_VEC_FIXED);
    vfix_reg *r = nullptr;
    if (ret == 0)
      ret = ct_get(vfix_container, id, r);
    if (ret == 0)
      out = *r;
    return ret;
  }

  int32 shmem_containers::destroy_vec_expand(int32 id)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_VEC_EXPAND);
    return ret == 0 ? ct_destroy(*pool, vexp_container, id) : ret;
  }
  int32 shmem_containers::get_item(int32 id, vexp_reg &out)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_VEC_EXPAND);
    vexp_reg *r = nullptr;
    if (ret == 0)
      ret = ct_get(vexp_container, id, r);
    if (ret == 0)
      out = *r;
    return ret;
  }

  int32 shmem_containers::destroy_hash_fixed(int32 id)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_HASH_FIXED);
    return ret == 0 ? ct_destroy(*pool, hfix_container, id) : ret;
  }
  int32 shmem_containers::get_item(int32 id, hfix_reg &out)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_HASH_FIXED);
    hfix_reg *r = nullptr;
    if (ret == 0)
      ret = ct_get(hfix_container, id, r);
    if (ret == 0)
      out = *r;
    return ret;
  }

  int32 shmem_containers::destroy_hash_expand(int32 id)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_HASH_EXPAND);
    return ret == 0 ? ct_destroy(*pool, hexp_container, id) : ret;
  }
  int32 shmem_containers::get_item(int32 id, hexp_reg &out)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_HASH_EXPAND);
    hexp_reg *r = nullptr;
    if (ret == 0)
      ret = ct_get(hexp_container, id, r);
    if (ret == 0)
      out = *r;
    return ret;
  }

  int32 shmem_containers::destroy_pool_fixed(int32 id)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_POOL_FIXED);
    return ret == 0 ? ct_destroy(*pool, pfix_container, id) : ret;
  }
  int32 shmem_containers::get_item(int32 id, pfix_reg &out)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_POOL_FIXED);
    pfix_reg *r = nullptr;
    if (ret == 0)
      ret = ct_get(pfix_container, id, r);
    if (ret == 0)
      out = *r;
    return ret;
  }

  int32 shmem_containers::destroy_pool_expand(int32 id)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_POOL_EXPAND);
    return ret == 0 ? ct_destroy(*pool, pexp_container, id) : ret;
  }
  int32 shmem_containers::get_item(int32 id, pexp_reg &out)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(CT_POOL_EXPAND);
    pexp_reg *r = nullptr;
    if (ret == 0)
      ret = ct_get(pexp_container, id, r);
    if (ret == 0)
      out = *r;
    return ret;
  }

  int32 shmem_containers::count(int32 type)
  {
    clock_guard<cmutex> guard(op_lock);
    int32 ret = ensure_container(type);
    if (ret != 0)
      return ret;
    switch (type)
    {
    case CT_QUE_SEQ_FIXED: case CT_QUE_SEQ_BUF: case CT_QUE_CCW_FIXED: case CT_QUE_CCW_BUF: return que_container.readable_num();
    case CT_VEC_FIXED: return vfix_container.readable_num();
    case CT_VEC_EXPAND: return vexp_container.readable_num();
    case CT_HASH_FIXED: return hfix_container.readable_num();
    case CT_HASH_EXPAND: return hexp_container.readable_num();
    case CT_POOL_FIXED: return pfix_container.readable_num();
    case CT_POOL_EXPAND: return pexp_container.readable_num();
    default: return LBERR_ARGV_WRONG;
    }
  }

  int32 shmem_containers::get_container_id(int32 type, int32 idx)
  {
    clock_guard<cmutex> guard(op_lock);
    if (idx < 0)
      return -1;
    int32 ret = ensure_container(type);
    if (ret != 0)
      return -1;
    switch (type)
    {
    case CT_QUE_SEQ_FIXED: case CT_QUE_SEQ_BUF: case CT_QUE_CCW_FIXED: case CT_QUE_CCW_BUF: return ct_nth(que_container, idx);
    case CT_VEC_FIXED: return ct_nth(vfix_container, idx);
    case CT_VEC_EXPAND: return ct_nth(vexp_container, idx);
    case CT_HASH_FIXED: return ct_nth(hfix_container, idx);
    case CT_HASH_EXPAND: return ct_nth(hexp_container, idx);
    case CT_POOL_FIXED: return ct_nth(pfix_container, idx);
    case CT_POOL_EXPAND: return ct_nth(pexp_container, idx);
    default: return -1;
    }
  }

  char *shmem_containers::addr2page(shm_data_addr &a) { return root ? pool->addr2page(a) : nullptr; }
  char *shmem_containers::addr2smblock(shm_data_addr &a) { return root ? pool->addr2smblock(a) : nullptr; }
  int32 shmem_containers::page_bytes() const { return root ? pool->get_page_size() : 0; }

} // namespace lb_common
