#include "shmem_pool.h"
#include "mutils.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lb_common
{
  int32 shm_calc_mem::calc_byte_off(int32 head_size, int32 it_num, int32 arr_it_size)
  {
    return static_cast<int32>(ALIGN_UP(int64(head_size) + int64(it_num) * arr_it_size, 8));
  }

  int32 shm_calc_mem::calc_data_off(int32 head_size, int32 it_num, int32 arr_it_size,
                                    int32 it_size)
  {
    int64 bits_off = ALIGN_UP(int64(head_size) + int64(it_num) * arr_it_size, 8);
    return static_cast<int32>(ALIGN_UP(bits_off + it_num * sizeof(int8), it_size));
  }

  int32 shm_calc_mem::calc_iterm_num(int64 mem_size, int32 head_size, int32 it_size,
                                     int32 arr_it_size, int32 &o_it_num)
  {
    // 至少要装下管理记录加一个单位，否则参数不可用。
    int64 tmin_size = int64(head_size) + it_size + arr_it_size + 1;
    if (mem_size < tmin_size)
      return LBERR_ARGV_WRONG;

    // 每个成员，附加数组占位+是否使用的单字节
    int64 high = std::min<int64>((mem_size - head_size) / (arr_it_size + sizeof(int8) + it_size), INT32_MAX);
    for (; high > 0; --high)
    {
      int64 bytemap = ALIGN_UP(head_size + high * arr_it_size, 8);
      int64 datastart = ALIGN_UP(bytemap + high * sizeof(int8), it_size);
      if (datastart <= INT32_MAX && datastart + high * it_size <= mem_size)
      {
        o_it_num = static_cast<int32>(high);
        return 0;
      }
    }
    return LBERR_ARGV_WRONG;
  }

  shm_block_pool::shmem_area_info *shm_block_pool::addr2area(int8 area_id)
  {
    if (unlikely(area_id < 0 || area_id >= shm_area_max_num))
      return nullptr;
    // 已映射区域直接返回；只有读端首次挂接时才读取共享区域数量。
    shmem_area_info *area = atomic_load_ptr(&area_mems[area_id]);
    if (area || is_write)
      return area;

    if (!area0 || area_id >= get_cur_area_num())
      return nullptr;

    clock_guard<cmutex> mapping_guard(map_lock);
    area = atomic_load_ptr(&area_mems[area_id]);
    if (!area)
    {
      if (map_area(area, area_id, false) < 0)
        return nullptr;
      atomic_store_ptr(&area_mems[area_id], area);
    }
    return area;
  }

  char *shm_block_pool::addr2page(shm_data_addr &addr)
  {
    shm_data_addr local;
    shm_addr_set(local, addr);
    if (local.page_id < 0 || local.page_id >= area_page_num)
      return nullptr;
    shmem_area_info *area = addr2area(local.area_id);
    if (!area)
      return nullptr;
    int64 offset = int64(local.page_id) << page_size_bits;
    return reinterpret_cast<char *>(area) + area->page_start_off + offset;
  }

  char *shm_block_pool::take_one_page_locked(shm_data_addr &addr)
  {
    drop_full_area_head_locked();
    shmem_area_info *area = free_area;
    if (!area)
      return nullptr;

    // 取尽也保留链头，若下一次申请前归还页，可直接再用。
    // 先删空闲数组，再设置使用标识
    int32 id = area->free_pages[area->free_page_pos++];
    atomic_write_fence();
    *(shm_calc_mem::byte_get(area, area->bytemap_off, id)) = 1;
    shm_addr_set(addr, area->area_id, id);
    int64 offset = int64(id) << page_size_bits;
    return reinterpret_cast<char *>(area) + area->page_start_off + offset;
  }

  int32 shm_block_pool::take_page(char *&o_mem, shm_data_addr &o_addr)
  {
    o_mem = nullptr;
    if (unlikely(!area0 || !is_write))
      return LBERR_OBJ_STATE_LIMIT;
    for (;;)
    {
      area0->mlock.lock();
      o_mem = take_one_page_locked(o_addr);
      if (likely(o_mem != nullptr))
      {
        area0->mlock.unlock();
        return 0;
      }
      int8 observed_count = get_cur_area_num();
      area0->mlock.unlock();

      shmem_area_info *new_area = nullptr;
      map_lock.lock();
      int32 rc = expand_area_locked(new_area, observed_count, false);
      if (likely(rc == 1))
      {
        add_new_area(new_area);
      }
      map_lock.unlock();
      if (unlikely(rc < 0))
      {
        return rc;
      }
    }
  }

  int32 shm_block_pool::release_page(shm_data_addr &addr)
  {
    if (unlikely(!area0 || !is_write))
      return LBERR_OBJ_STATE_LIMIT;
    shm_data_addr reladdr;
    shm_addr_set(reladdr, addr);
    if (unlikely(uint32(reladdr.area_id) >= uint32(get_cur_area_num()) ||
                 uint32(reladdr.page_id) >= uint32(area_page_num)))
      return LBERR_ARGV_WRONG;

    shmem_area_info *area = atomic_load_ptr(&area_mems[reladdr.area_id]);
    if (unlikely(!area))
      return LBERR_ARGV_WRONG;

    area0->mlock.lock();
    int32 rc = return_page_locked(area, reladdr);
    area0->mlock.unlock();
    return rc;
  }

  int32 shm_block_pool::return_page_locked(shmem_area_info *area, shm_data_addr &reladdr)
  {
    if (unlikely(area->free_page_pos > area->total_page_num ||
                 area->free_page_pos <= 0))
    {
      return LBERR_OBJ_STATE_LIMIT;
    }
    bool was_full = area->free_page_pos == area->total_page_num;
    // 重复归还拒绝，不动账本；先清除使用标识，再加入空闲数组
    int8 *used = (shm_calc_mem::byte_get(area, area->bytemap_off, reladdr.page_id));
    if (unlikely(*used == 0))
      return LBERR_OBJ_STATE_LIMIT;
    *used = 0;
    atomic_write_fence();
    area->free_pages[--area->free_page_pos] = reladdr.page_id;
    // 之前无空闲页，当前有了一个空闲，区域加入空闲区域表
    if (was_full)
      add_area_list_locked(area);
    return 0;
  }

  /********* */
  char *shm_block_pool::addr2smblock(shm_data_addr &addr)
  {
    shm_data_addr local;
    shm_addr_set(local, addr);
    if (local.block_id < 0 || local.block_id >= page_smblock_num)
      return nullptr;

    shmem_area_info *area = addr2area(local.area_id);
    if (!area)
      return nullptr;
    int64 offset = int64(local.page_id) << page_size_bits;
    shmem_smblock_page *page = reinterpret_cast<shmem_smblock_page *>(
        reinterpret_cast<char *>(area) + area->page_start_off + offset);
    if (!valid_small_page(page, local))
      return nullptr;
    return reinterpret_cast<char *>(page) + page->block_start_off +
           int32(local.block_id) * shm_smblock_size;
  }

  int32 shm_block_pool::take_smblock(char *&o_mem, shm_data_addr &o_addr)
  {
    o_mem = nullptr;
    if (unlikely(!area0 || !is_write))
      return LBERR_OBJ_STATE_LIMIT;
    for (;;)
    {
      area0->mlock.lock();
      drop_full_small_head_locked();
      shmem_smblock_page *page = free_small_page;
      // 空页懒回收：归还留在链上的全空页，单块申请访问时还给区域。
      while (unlikely(nullptr != page && page->free_block_pos == 0))
      {
        shmem_area_info *tarea = addr2area(page->addr.area_id);
        return_small_page_locked(tarea, page);
        page = free_small_page;
      }
      if (likely(nullptr != page))
      {
        // 先删空闲数组，再设置使用标识
        int16 id = page->free_blocks[page->free_block_pos++];
        atomic_write_fence();
        *shm_calc_mem::byte_get(page, page->bytemap_off, id) = 1;
        o_mem = reinterpret_cast<char *>(page) + page->block_start_off +
                id * shm_smblock_size;
        shm_addr_set(o_addr, page->addr, id, 0);
        area0->mlock.unlock();
        return 0;
      }
      page = take_small_page_locked();
      if (likely(nullptr != page))
      {
        // 初始的空闲块编号和槽位一一对应，直接取。
        // 先删空闲数组，再设置使用标识
        page->free_block_pos = 1;
        atomic_write_fence();
        *(shm_calc_mem::byte_start(page, page->bytemap_off)) = 1;
        o_mem = reinterpret_cast<char *>(page) + page->block_start_off;
        shm_addr_set(o_addr, page->addr, static_cast<int16>(0), 0);
        area0->mlock.unlock();
        return 0;
      }
      int8 observed_count = get_cur_area_num();
      area0->mlock.unlock();

      shmem_area_info *new_area = nullptr;
      map_lock.lock();
      int32 rc = expand_area_locked(new_area, observed_count, false);
      if (likely(rc == 1))
      {
        add_new_area(new_area);
      }
      map_lock.unlock();
      if (unlikely(rc < 0))
      {
        return rc;
      }
    }
  }

  shm_block_pool::shmem_smblock_page *shm_block_pool::take_small_page_locked()
  {
    shm_data_addr addr;
    char *mem = take_one_page_locked(addr);
    if (!mem)
      return nullptr;

    shmem_smblock_page *page = reinterpret_cast<shmem_smblock_page *>(mem);
    init_small_page(page, addr, false);
    link_small_page_locked(page);
    return page;
  }

  void shm_block_pool::init_small_page(shmem_smblock_page *page, shm_data_addr &addr,
                                       bool set_used)
  {
    shm_addr_set(page->addr, addr);
    shm_addr_init(page->next_free);
    page->bytemap_off = shm_calc_mem::calc_byte_off(sizeof(shmem_smblock_page),
                                                    page_smblock_num, sizeof(int16));
    page->block_start_off = shm_calc_mem::calc_data_off(sizeof(shmem_smblock_page),
                                                        page_smblock_num, sizeof(int16), shm_smblock_size);
    page->total_block_num = page_smblock_num;
    int8 *pbytes = shm_calc_mem::byte_start(page, page->bytemap_off);

    if (!set_used)
    {
      std::memset(pbytes, 0, page_smblock_num * sizeof(int8));
      page->free_block_pos = 0;
      for (int16 i = 0; i < page_smblock_num; ++i)
      {
        page->free_blocks[i] = i;
      }
    }
    else
    {
      std::memset(pbytes, 1, page_smblock_num * sizeof(int8));
      page->free_block_pos = page_smblock_num;
      for (int16 i = 0; i < page_smblock_num; ++i)
      {
        page->free_blocks[i] = i;
      }
    }
  }

  int32 shm_block_pool::release_smblock(shm_data_addr &addr)
  {
    if (unlikely(!area0 || !is_write))
      return LBERR_OBJ_STATE_LIMIT;
    shm_data_addr reladdr;
    shm_addr_set(reladdr, addr);
    if (unlikely(uint32(reladdr.area_id) >= uint32(get_cur_area_num()) ||
                 uint32(reladdr.page_id) >= uint32(area_page_num) ||
                 uint32(reladdr.block_id) >= uint32(page_smblock_num)))
      return LBERR_ARGV_WRONG;

    shmem_area_info *area = atomic_load_ptr(&area_mems[reladdr.area_id]);
    if (unlikely(!area))
      return LBERR_ARGV_WRONG;

    area0->mlock.lock();
    shmem_smblock_page *page = small_page(area, reladdr);
    if (unlikely(!page))
    {
      area0->mlock.unlock();
      return LBERR_ARGV_WRONG;
    }
    if (unlikely(page->free_block_pos > page->total_block_num ||
                 page->free_block_pos <= 0))
    {
      area0->mlock.unlock();
      return LBERR_OBJ_STATE_LIMIT;
    }

    bool was_full = page->free_block_pos == page->total_block_num;
    // 重复归还拒绝，不动账本；先清除使用标识，再加入空闲数组
    int8 *used = (shm_calc_mem::byte_get(page, page->bytemap_off, reladdr.block_id));
    if (unlikely(*used == 0))
    {
      area0->mlock.unlock();
      return LBERR_OBJ_STATE_LIMIT;
    }
    *used = 0;
    atomic_write_fence();
    page->free_blocks[--page->free_block_pos] = reladdr.block_id;
    // 全空页留在链上，由单块申请访问时懒回收还给区域
    if (was_full)
      link_small_page_locked(page);
    area0->mlock.unlock();
    return 0;
  }

  void shm_block_pool::return_small_page_locked(shmem_area_info *area, shmem_smblock_page *page)
  {
    // 最后一块归还才查链。先摘掉小块页，再把这一个页号放回区域。
    shmem_smblock_page *prev = nullptr;
    for (shmem_smblock_page *current = free_small_page; current; current = small_page(current->next_free))
    {
      if (current == page)
      {
        if (likely(nullptr == prev))
        {
          shm_addr_set(area0->small_block_page, page->next_free);
          free_small_page = small_page(page->next_free);
          shm_addr_init(page->next_free);
        }
        else
        {
          shm_addr_set(prev->next_free, page->next_free);
          shm_addr_init(page->next_free);
        }
        // 此处 coredump， 该页丢失，设计允许
        shm_data_addr reladdr;
        shm_addr_set(reladdr, page->addr);
        return_page_locked(area, reladdr);
        return;
      }
      prev = current;
    }
  }

  shm_block_pool::shmem_smblock_page *shm_block_pool::small_page(shmem_area_info *area,
                                                                 shm_data_addr &addr)
  {
    shm_data_addr local;
    shm_addr_set(local, addr);
    if (local.page_id < 0 || local.page_id >= area_page_num)
      return nullptr;
    int64 offset = int64(local.page_id) << page_size_bits;
    shmem_smblock_page *page = reinterpret_cast<shmem_smblock_page *>(
        reinterpret_cast<char *>(area) + area->page_start_off + offset);
    return valid_small_page(page, local) ? page : nullptr;
  }

  void shm_block_pool::init_area(shmem_area_info *area, int8 area_id, bool set_used)
  {
    atomic_store16(&area->state, 0);
    area->mlock.init();
    area->max_area_num = max_area_num;
    area->next_free_area = -1;
    area->first_free_area = -1;
    area->area_id = area_id;
    area->area_num = area_id == 0 ? 1 : 0;
    area->page_size_bits = page_size_bits;
    shm_addr_init(area->small_block_page);
    area->page_start_off = shm_calc_mem::calc_data_off(sizeof(shmem_area_info), area_page_num,
                                                       sizeof(int32), get_page_size());
    area->bytemap_off = shm_calc_mem::calc_byte_off(sizeof(shmem_area_info), area_page_num,
                                                    sizeof(int32));
    area->total_page_num = area_page_num;
    area->area_size = area_size;
    int8 *pbytes = shm_calc_mem::byte_start(area, area->bytemap_off);

    if (!set_used)
    {
      std::memset(pbytes, 0, area_page_num * sizeof(int8));
      area->free_page_pos = 0;
      for (int32 i = 0; i < area->total_page_num; ++i)
      {
        area->free_pages[i] = i;
      }
    }
    else
    {
      std::memset(pbytes, 1, area_page_num * sizeof(int8));
      area->free_page_pos = area->total_page_num;
      for (int32 i = 0; i < area->total_page_num; ++i)
      {
        area->free_pages[i] = i;
      }
    }

    atomic_store16(&area->state, 1);
  }

  bool shm_block_pool::valid_area(shmem_area_info *area, int8 area_id) const
  {
    return atomic_load16(&area->state) == 1 &&
           area->area_id == area_id && area->area_size == area_size &&
           area->page_size_bits == page_size_bits &&
           area->max_area_num == max_area_num &&
           area->total_page_num == area_page_num;
  }

  int32 shm_block_pool::map_area(shmem_area_info *&o_area, int8 area_id, bool set_used)
  {
    o_area = nullptr;
    char name[256];
    int id = area_id;
    std::snprintf(name, sizeof(name), "%s_area_%d", shm_name, id);
    void *mem = nullptr;
    int32 rc;
    int fd = ::shm_open(name, O_RDWR, 0);
    if (fd >= 0)
    {
      // 先以独立 fd 核对已有对象大小，再交给 map_shm 打开映射；
      // 两次 open 之间对象若被删建，存在改挂新空区的窗口
      struct stat info;
      if (::fstat(fd, &info) != 0)
      {
        ::close(fd);
        return LBERR_ATTR_GET_FAIL;
      }
      if (info.st_size != area_size)
      {
        ::close(fd);
        return LBERR_ATTR_SET_FAIL;
      }

      ::close(fd);
    }

    rc = comm_utils::map_shm(mem, name, area_size, 0, is_write ? 1 : 0);
    if (rc < 0)
      return rc;

    shmem_area_info *area = static_cast<shmem_area_info *>(mem);

    if (rc == 0)
    {
      if (area_id > 0 && area_id < area0->area_num - 1)
      {
        comm_utils::unmap_shm(mem, area_size);
        return LBERR_MEM_ALLOC_FAIL;
      }
      // 这是写者新建共享内存，初始化
      init_area(area, area_id, set_used);
      o_area = area;
      return 0;
    }
    // 共享内存已存在
    if (is_write)
    {
      if (area->state == 1)
      {
        // 初始化过，审查两次设置是否一致；不符为既有对象属性与本次参数不符
        if (!valid_area(area, id))
        {
          comm_utils::unmap_shm(mem, area_size);
          return LBERR_ATTR_SET_FAIL;
        }
      }
      else
      {
        if (area_id > 0 && area_id < area0->area_num - 1)
        {
          comm_utils::unmap_shm(mem, area_size);
          return LBERR_MEM_ALLOC_FAIL;
        }
        // 未初始化过，初始化
        init_area(area, area_id, set_used);
      }
    }
    else
    {
      // 读者，检查等待初始化
      int32 trytimes = 5000;
      while (atomic_load16(&area->state) != 1 && trytimes > 0)
      {
        comm_utils::sleep_ms(2);
        trytimes--;
      }
      if (atomic_load16(&area->state) != 1)
      {
        comm_utils::unmap_shm(mem, area_size);
        return LBERR_OBJ_STATE_LIMIT;
      }
      // 初始化过，审查设置是否一致
      if (!valid_area(area, id))
      {
        comm_utils::unmap_shm(mem, area_size);
        return LBERR_NOT_SUPPORT;
      }
    }
    o_area = area;
    return rc;
  }

  int32 shm_block_pool::expand_area_locked(shmem_area_info *&o_area, int8 observed_count, bool set_used)
  {
    if (unlikely(observed_count >= max_area_num))
    {
      return LBERR_OBJ_NUM_LIMIT;
    }

    // 另一申请线程已经扩区，交回调用方重新访问空闲区域链表。
    if (get_cur_area_num() != observed_count)
    {
      return 0;
    }

    shmem_area_info *area = nullptr;
    int32 rc;
    // 映射中的系统调用可能响应线程取消；此时也要释放扩区锁。
    pthread_cleanup_push([](void *arg)
                         { static_cast<cmutex *>(arg)->unlock(); }, &map_lock);
    rc = map_area(area, observed_count, set_used);
    pthread_cleanup_pop(0);
    if (unlikely(rc < 0))
    {
      return rc;
    }
    o_area = area;
    atomic_store_ptr(&area_mems[observed_count], area);
    return 1;
  }

  void shm_block_pool::add_new_area(shmem_area_info *area)
  {
    area0->mlock.lock();
    int8 id = area->area_id;
    // 计数发布后，重启会按编号挂接新区；链表和本进程的映射表都可重建。
    __atomic_store_n(&area0->area_num, id + 1, __ATOMIC_RELEASE);
    add_area_list_locked(area);
    area0->mlock.unlock();
  }

  shm_block_pool::shmem_smblock_page *shm_block_pool::small_page(shm_data_addr &addr)
  {
    shm_data_addr local;
    shm_addr_set(local, addr);
    if (local.page_id < 0 || local.page_id >= area_page_num)
      return nullptr;
    shmem_area_info *area = addr2area(local.area_id);
    if (!area)
      return nullptr;
    int64 offset = int64(local.page_id) << page_size_bits;
    shmem_smblock_page *page = reinterpret_cast<shmem_smblock_page *>(
        reinterpret_cast<char *>(area) + area->page_start_off + offset);
    return valid_small_page(page, local) ? page : nullptr;
  }

  int32 shm_block_pool::take_pages(char *&o_mem, shm_data_addr &o_addr, int32 count)
  {
    if (count == 1)
      return take_page(o_mem, o_addr);

    o_mem = nullptr;
    if (unlikely(!area0 || !is_write))
      return LBERR_OBJ_STATE_LIMIT;
    if (unlikely(count < 1 || count > area_page_num))
      return LBERR_ARGV_WRONG;

    if (unlikely(count == area_page_num))
    {
      // 整区申请优先复用空闲链上全空区域，为此单独遍历一次；找不到再扩新区。
      area0->mlock.lock();
      shmem_area_info *prev_area = nullptr;
      for (shmem_area_info *area = free_area; nullptr != area;)
      {
        shmem_area_info *next_area = area->next_free_area >= 0
                                         ? atomic_load_ptr(&area_mems[area->next_free_area])
                                         : nullptr;
        // 全空区域整区取走（含区域 0：全局账在区域头前的独立字段，整取只动页账）；
        // 配对的整区归还为持锁原地重置页账，不重写区域头。
        if (area->free_page_pos == 0)
        {
          // 摘链整取：空闲编号一次取尽，页标识全置已分配，业务地址从该区第 0 页起。
          if (likely(nullptr != prev_area))
            prev_area->next_free_area = area->next_free_area;
          else
          {
            area0->first_free_area = area->next_free_area;
            free_area = next_area;
          }
          area->next_free_area = -1;
          area->free_page_pos = area->total_page_num;
          atomic_write_fence();
          std::memset(shm_calc_mem::byte_start(area, area->bytemap_off), 1,
                      area->total_page_num * sizeof(int8));
          o_mem = reinterpret_cast<char *>(area) + area->page_start_off;
          shm_addr_set(o_addr, area->area_id, 0);
          area0->mlock.unlock();
          return 0;
        }
        prev_area = area;
        area = next_area;
      }
      area0->mlock.unlock();

      shmem_area_info *new_area = nullptr;
      map_lock.lock();
      int8 observed_count = get_cur_area_num();
      int32 rc = expand_area_locked(new_area, observed_count, true);
      if (likely(rc == 1))
      {
        area0->mlock.lock();
        int8 id = new_area->area_id;
        __atomic_store_n(&area0->area_num, id + 1, __ATOMIC_RELEASE);
        area0->mlock.unlock();
        shm_data_addr taddr;
        taddr.block_id = -1;
        taddr.data_id = -1;
        taddr.area_id = id;
        taddr.page_id = 0;
        o_mem = reinterpret_cast<char *>(new_area) + new_area->page_start_off;
        shm_addr_set(o_addr, taddr);
        rc = 0;
      }
      else if (rc == 0)
      {
        rc = LBERR_OBJ_HAVE_EXIST;
      }
      map_lock.unlock();
      return rc;
    }

    // 慢操作，适合程序启动时申请连续的固定资源。一次连续申请只占一个区域。
    for (;;)
    {
      area0->mlock.lock();
      drop_full_area_head_locked();
      shmem_area_info *area = free_area;
      while (nullptr != area)
      {
        // 连续段可以恰好够用，但后续区域的空闲总数必须比申请数多至少一页。
        int32 free_pages = area->total_page_num - area->free_page_pos;
        if (free_pages > count || (area == free_area && free_pages == count))
        {
          int8 *used = shm_calc_mem::byte_start(area, area->bytemap_off);
          int32 i_get = shm_calc_mem::byte_take_from_end(used, area->total_page_num, count);
          if (i_get >= 0)
          {
            // core 在此，故障恢复这些页丢失无法使用，设计允许这样
            shm_calc_mem::byte_rebuild_free(used, area->free_pages,
                                            area->free_page_pos,
                                            area->total_page_num);

            int64 offset = int64(i_get) << page_size_bits;
            o_mem = reinterpret_cast<char *>(area) + area->page_start_off + offset;
            shm_addr_set(o_addr, area->area_id, i_get);
            area0->mlock.unlock();
            return 0;
          }
        }
        if (area->next_free_area >= 0)
          area = atomic_load_ptr(&area_mems[area->next_free_area]);
        else
          area = nullptr;
      }
      int8 observed_count = get_cur_area_num();
      area0->mlock.unlock();

      shmem_area_info *new_area = nullptr;
      map_lock.lock();
      int32 rc = expand_area_locked(new_area, observed_count, false);
      if (likely(rc == 1))
      {
        add_new_area(new_area);
      }
      map_lock.unlock();
      if (unlikely(rc < 0))
      {
        return rc;
      }
    }
  }
  int32 shm_calc_mem::byte_take_from_end(int8 *bytes, int32 total, int32 need_num)
  {
    int32 n_get = 0;
    int32 i = total - 1;
    for (; i >= 0; i--)
    {
      n_get = bytes[i] == 0 ? n_get + 1 : 0;
      if (n_get == need_num)
      {
        std::memset(bytes + i, 1, need_num);
        return i;
      }
    }
    return -1;
  }

  int32 shm_block_pool::release_pages(shm_data_addr &addr, int32 count)
  {
    if (count == 1)
      return release_page(addr);

    if (unlikely(!area0 || !is_write))
      return LBERR_OBJ_STATE_LIMIT;

    shm_data_addr start;
    shm_addr_set(start, addr);
    if (unlikely(count < 1 || uint32(start.area_id) >= uint32(get_cur_area_num()) ||
                 start.page_id < 0 || start.page_id > area_page_num - count))
      return LBERR_ARGV_WRONG;
    shmem_area_info *area = atomic_load_ptr(&area_mems[start.area_id]);
    if (unlikely(!area))
      return LBERR_ARGV_WRONG;

    // 整段先核实：范围内任一页未占用即拒绝，不清任何标识。
    int8 *used = shm_calc_mem::byte_start(area, area->bytemap_off);
    for (int32 i = 0; i < count; ++i)
    {
      if (unlikely(used[start.page_id + i] != 1))
        return LBERR_OBJ_STATE_LIMIT;
    }

    if (unlikely(count == area_page_num))
    {
      // 整区归还是持锁原地重置页账：只清页标识、重建空闲页数组并接回空闲区域链，
      // 不重写区域头——区域 0 的全局账（登记数、分配锁、两条链头）原样保留。
      area0->mlock.lock();
      std::memset(used, 0, area->total_page_num * sizeof(int8));
      atomic_write_fence();
      area->free_page_pos = 0;
      for (int32 i = 0; i < area->total_page_num; ++i)
        area->free_pages[i] = i;
      add_area_list_locked(area);
      area0->mlock.unlock();
      return 0;
    }

    area0->mlock.lock();
    if (unlikely(area->free_page_pos > area->total_page_num ||
                 area->free_page_pos <= 0))
    {
      area0->mlock.unlock();
      return LBERR_OBJ_STATE_LIMIT;
    }

    // 先清除使用标识，再加入空闲数组，再设置数组位置
    std::memset(used + start.page_id, 0, count);
    atomic_write_fence();
    // core 在此，故障恢复这些页丢失无法使用，设计允许这样
    if (likely(area->free_page_pos > count))
    {
      bool was_full = area->free_page_pos == area->total_page_num;
      shm_calc_mem::free_seq_back(area->free_pages, area->free_page_pos,
                                  start.page_id, count);
      if (was_full)
        add_area_list_locked(area);
    }
    else if (area->free_page_pos == count)
    {
      std::memset(used, 0, area->total_page_num);
      area->free_page_pos = 0;
      for (int32 i = 0; i < area->total_page_num; ++i)
      {
        area->free_pages[i] = i;
      }
    }
    else
    {
      shm_calc_mem::byte_rebuild_free(used, area->free_pages,
                                      area->free_page_pos,
                                      area->total_page_num);
    }
    area0->mlock.unlock();
    return 0;
  }

  int32 shm_block_pool::take_smblocks(char *&o_mem, shm_data_addr &o_addr,
                                      int32 count)
  {
    if (count == 1)
      return take_smblock(o_mem, o_addr);

    o_mem = nullptr;
    if (unlikely(!area0 || !is_write))
      return LBERR_OBJ_STATE_LIMIT;
    if (unlikely(count < 1 || count > page_smblock_num))
      return LBERR_ARGV_WRONG;

    if (unlikely(count == page_smblock_num))
    {
      // 整页小块优先复用小块页链上完全空闲的页（整块归还留在链头的），
      // 为此单独遍历一次小块页链；找不到走普通取页。整页取用的页挂回链头暂满。
      char *tpmem = nullptr;
      shm_data_addr tpaddr;
      area0->mlock.lock();
      shmem_smblock_page *prev_page = nullptr;
      for (shmem_smblock_page *page = free_small_page; nullptr != page;)
      {
        shmem_smblock_page *next_page = small_page(page->next_free);
        if (page->free_block_pos == 0)
        {
          // 先摘链再整页标记已分配，最后挂回链头暂满；单块归还能按链找到本页。
          if (likely(nullptr != prev_page))
            shm_addr_set(prev_page->next_free, page->next_free);
          else
          {
            shm_addr_set(area0->small_block_page, page->next_free);
            free_small_page = next_page;
          }
          shm_addr_set(tpaddr, page->addr);
          init_small_page(page, tpaddr, true);
          tpmem = reinterpret_cast<char *>(page);
          o_mem = tpmem + page->block_start_off;
          shm_addr_set(o_addr, tpaddr, static_cast<int16>(0), -1);
          area0->mlock.unlock();
          return 0;
        }
        prev_page = page;
        page = next_page;
      }
      area0->mlock.unlock();

      int32 rc = take_page(tpmem, tpaddr);
      if (unlikely(rc < 0))
      {
        return rc;
      }
      shmem_smblock_page *new_page = reinterpret_cast<shmem_smblock_page *>(tpmem);
      init_small_page(new_page, tpaddr, true);
      o_mem = tpmem + new_page->block_start_off;
      shm_addr_set(o_addr, tpaddr, static_cast<int16>(0), -1);
      return 0;
    }

    // 为快速获取，只看小块页空闲的前两个页是否满足，都不满足，直接申请新页,但不扩内存.
    // 申请不到，则继续再看两页，直到末尾，才扩充区域
    shmem_smblock_page *last_page = nullptr;
    shmem_smblock_page *prev_page = nullptr;
    for (;;)
    {
      shmem_smblock_page *page;
      area0->mlock.lock();
      if (nullptr == last_page)
      {
        drop_full_small_head_locked();
        page = free_small_page;
        prev_page = nullptr;
      }
      else
      {
        page = last_page;
      }

      for (int i = 0; nullptr != page && i < 2; ++i)
      {
        int32 free_num = page->total_block_num - page->free_block_pos;
        if (free_num >= count)
        {
          int8 *used = shm_calc_mem::byte_start(page, page->bytemap_off);
          int32 i_get = shm_calc_mem::byte_take_from_end(used, page->total_block_num, count);
          if (i_get >= 0)
          {
            // core 在此，故障恢复这些页丢失无法使用，设计允许这样
            shm_calc_mem::byte_rebuild_free(used, page->free_blocks,
                                            page->free_block_pos,
                                            page->total_block_num);
            // 恰好取尽的非头页满页摘链，链头暂满留给下次申请摘除。
            if (page->free_block_pos == page->total_block_num &&
                likely(nullptr != prev_page))
            {
              shm_addr_set(prev_page->next_free, page->next_free);
              shm_addr_init(page->next_free);
            }

            int32 offset = i_get * shm_smblock_size;
            o_mem = reinterpret_cast<char *>(page) + page->block_start_off + offset;
            shm_addr_set(o_addr, page->addr, static_cast<int16>(i_get), -1);
            area0->mlock.unlock();
            return 0;
          }
        }
        prev_page = page;
        page = small_page(page->next_free);
        last_page = page;
      }

      // 查链和尝试取新页不放锁，另一线程不能在两者之间拿走最后一页。
      page = take_small_page_locked();
      if (likely(nullptr != page))
      {
        // 初始的空闲块编号和槽位一一对应，直接取。
        // 先删空闲数组，再设置使用标识
        page->free_block_pos = count;
        atomic_write_fence();
        std::memset(shm_calc_mem::byte_start(page, page->bytemap_off), 1, count);
        o_mem = reinterpret_cast<char *>(page) + page->block_start_off;
        shm_addr_set(o_addr, page->addr, static_cast<int16>(0), 0);
        area0->mlock.unlock();
        return 0;
      }
      else if (nullptr != last_page)
      {
        // 不扩充区域，没申请到页，但没到末尾，继续
        area0->mlock.unlock();
        // pthread_yield();
        continue;
      }

      int8 observed_count = get_cur_area_num();
      area0->mlock.unlock();

      shmem_area_info *new_area = nullptr;
      map_lock.lock();
      int32 rc = expand_area_locked(new_area, observed_count, false);
      if (likely(rc == 1))
      {
        add_new_area(new_area);
      }
      map_lock.unlock();
      if (unlikely(rc < 0))
      {
        return rc;
      }
    }
  }

  int32 shm_block_pool::release_smblocks(shm_data_addr &addr, int32 count)
  {
    if (count == 1)
      return release_smblock(addr);

    if (unlikely(!area0 || !is_write))
      return LBERR_OBJ_STATE_LIMIT;

    shm_data_addr start;
    shm_addr_set(start, addr);
    if (count < 1 || uint32(start.area_id) >= uint32(get_cur_area_num()) ||
        start.block_id < 0 || start.block_id > page_smblock_num - count)
      return LBERR_ARGV_WRONG;
    shmem_area_info *area = atomic_load_ptr(&area_mems[start.area_id]);
    if (unlikely(!area))
      return LBERR_ARGV_WRONG;
    shmem_smblock_page *page = small_page(area, start);
    if (unlikely(!page))
      return LBERR_ARGV_WRONG;

    // 整段先核实：范围内任一块未占用即拒绝，不清任何标识。
    int8 *used = shm_calc_mem::byte_start(page, page->bytemap_off);
    for (int32 i = 0; i < count; ++i)
    {
      if (unlikely(used[start.block_id + i] != 1))
        return LBERR_OBJ_STATE_LIMIT;
    }

    if (unlikely(count == page_smblock_num))
    {
      // 整个区域
      start.block_id = -1;
      start.data_id = -1;
      area0->mlock.lock();
      init_small_page(page, start, false);
      link_small_page_locked(page);
      area0->mlock.unlock();
      return 0;
    }

    area0->mlock.lock();
    if (unlikely(page->free_block_pos > page->total_block_num ||
                 page->free_block_pos <= 0))
    {
      area0->mlock.unlock();
      return LBERR_OBJ_STATE_LIMIT;
    }

    // 先清除使用标识，再加入空闲数组，再设置数组位置
    std::memset(used + start.block_id, 0, count);
    atomic_write_fence();
    // core 在此，故障恢复这些页丢失无法使用，设计允许这样
    if (likely(page->free_block_pos > count))
    {
      bool was_full = page->free_block_pos == page->total_block_num;
      shm_calc_mem::free_seq_back(page->free_blocks, page->free_block_pos,
                                  start.block_id, count);
      if (was_full)
        link_small_page_locked(page);
    }
    else if (page->free_block_pos == count)
    {
      bool was_full = page->free_block_pos == page->total_block_num;
      std::memset(used, 0, page->total_block_num);
      page->free_block_pos = 0;
      // 原在链上的页（未满）原地留链；原为满页（只可能在链头或链外）接回链头，
      // 否则整批清空后滞留链外，空闲块再不可用。接链头不产生双引用。
      if (was_full)
        link_small_page_locked(page);
    }
    else
    {
      shm_calc_mem::byte_rebuild_free(used, page->free_blocks,
                                      page->free_block_pos,
                                      page->total_block_num);
    }
    area0->mlock.unlock();
    return 0;
  }

  int32 shm_block_pool::init(const char *prev_name, int64 tarea_size, int32 tpage_size,
                             int8 max_areas, bool is_writer)
  {
    if (!prev_name || !*prev_name ||
        std::strlen(prev_name) > sizeof(shm_name) - 1)
      return LBERR_ARGV_WRONG;
    if (tarea_size <= 0 ||
        tpage_size < shm_page_min_size ||
        tpage_size > shm_page_max_size ||
        (tpage_size & (tpage_size - 1)) != 0 ||
        max_areas < 1 || max_areas > shm_area_max_num) // 上限 127 由 int8 类型本身保证
      return LBERR_ARGV_WRONG;

    int32 tsmblock_num = 0;
    int32 tpage_num = 0;
    int32 rc = shm_calc_mem::calc_iterm_num(tpage_size, sizeof(shmem_smblock_page),
                                            shm_smblock_size, sizeof(int16), tsmblock_num);
    if (rc < 0)
      return rc;
    rc = shm_calc_mem::calc_iterm_num(tarea_size, sizeof(shmem_area_info),
                                      tpage_size, sizeof(int32), tpage_num);
    if (rc)
      return rc;

    clock_guard<cmutex> mapping_guard(map_lock);
    if (area0)
      return LBERR_OBJ_STATE_LIMIT;

    area0 = nullptr;
    free_area = nullptr;
    is_write = is_writer;
    shm_exist = false;
    max_area_num = max_areas;
    page_smblock_num = tsmblock_num;
    free_small_page = nullptr;
    for (int32 i = 0; i < shm_area_max_num; ++i)
    {
      area_mems[i] = nullptr;
    }
    area_page_num = tpage_num;
    page_size_bits = __builtin_ctz(static_cast<uint32>(tpage_size));
    area_size = tarea_size;
    std::memset(shm_name, 0, sizeof(shm_name) - 1);
    std::strncpy(shm_name, prev_name, sizeof(shm_name) - 1);

    shmem_area_info *tfirst_area = nullptr;
    rc = map_area(tfirst_area, 0, false);
    if (rc < 0)
    {
      close_locked();
      return rc;
    }
    atomic_store_ptr(&area_mems[0], tfirst_area);
    shm_exist = (rc == 1);
    // 恢复以首区域为分配锁和链表头载体，先发布；失败路径由 close_locked 清回。
    atomic_store_ptr(&area0, tfirst_area);

    int8 tcur_area_num = __atomic_load_n(&tfirst_area->area_num, __ATOMIC_ACQUIRE);
    if (tcur_area_num < 1 || tcur_area_num > max_area_num)
    {
      close_locked();
      return LBERR_ATTR_SET_FAIL;
    }
    // 写端恢复需要所有已登记区域；读端仅映射区域 0，其他区域按地址挂接。
    if (is_write)
    {
      for (int8 id = 1; id < tcur_area_num; ++id)
      {
        shmem_area_info *tarea = nullptr;
        rc = map_area(tarea, id, false);
        if (rc < 0)
        {
          close_locked();
          return rc;
        }
        atomic_store_ptr(&area_mems[id], tarea);
      }

      // init 要求唯一写者且尚无本进程使用线程，可清除故障遗留的区域锁。
      tfirst_area->mlock.init();
      tfirst_area->mlock.lock();
      rc = recover_locked();
      tfirst_area->mlock.unlock();
      if (rc < 0)
      {
        close_locked();
        return rc;
      }
    }
    return 0;
  }

  shm_block_pool::shm_block_pool()
      : area0(nullptr), free_area(nullptr), is_write(false),
        shm_exist(false), max_area_num(0),
        page_smblock_num(0), free_small_page(nullptr),
        area_mems{}, area_page_num(0),
        page_size_bits(0), area_size(0), shm_name{}
  {
  }

  shm_block_pool::~shm_block_pool()
  {
    close();
  }

  int32 shm_block_pool::recover_locked()
  {
    int64 steps = int64(get_cur_area_num()) * area_page_num;
    shm_data_addr addr;
    shm_addr_set(addr, area0->small_block_page);
    shm_data_addr *prev_addr = &(area0->small_block_page);
    while (true)
    {
      if (!shm_addr_page_valid(addr))
      {
        // 要么链表末尾，要么链表断连,断连丢弃后续
        shm_addr_init(*prev_addr);
        break;
      }
      if (unlikely(steps-- == 0))
      {
        // 走完全池页数仍未见链尾，链已成环，直接丢弃所有。
        shm_addr_init(area0->small_block_page);
        break;
      }
      shmem_area_info *area = addr2area(addr.area_id);
      if (nullptr == area)
      {
        // 有效地址，而区域不在，数据被损坏,断连丢弃后续
        shm_addr_init(*prev_addr);
        break;
      }
      shmem_smblock_page *page = small_page(area, addr);
      if (unlikely(nullptr == page))
      {
        // 有效地址，而页不在，数据被损坏,断连丢弃后续
        shm_addr_init(*prev_addr);
        break;
      }
      int8 *area_used = shm_calc_mem::byte_get(area, area->bytemap_off, addr.page_id);
      *area_used = 1;

      // 后继地址先留存，本页怎么改都不丢未处理页的去路。
      shm_data_addr succ;
      shm_addr_set(succ, page->next_free);

      // 偏移按固定布局写回标准值（可重置不检查），再按块标识重算本页空闲块账。
      page->bytemap_off = shm_calc_mem::calc_byte_off(sizeof(shmem_smblock_page),
                                                      page_smblock_num, sizeof(int16));
      page->block_start_off = shm_calc_mem::calc_data_off(sizeof(shmem_smblock_page),
                                                          page_smblock_num, sizeof(int16),
                                                          shm_smblock_size);

      // 依据使用标识数组重建空闲数组
      shm_calc_mem::byte_rebuild_free(shm_calc_mem::byte_start(page, page->bytemap_off),
                                      page->free_blocks, page->free_block_pos,
                                      page->total_block_num);

      // 只留尚有空闲块的页：满页无论是否链头一律摘链（首次归还时按满页接回），
      // 全空页摘链并清区域页标识还给区域——与遍历开头的强制置 1 配对，
      // 页离链时区域账回到真值。
      if (page->free_block_pos > 0 &&
          page->free_block_pos < page->total_block_num)
      {
        prev_addr = &page->next_free;
      }
      else
      {
        shm_addr_set(*prev_addr, succ);
        shm_addr_init(page->next_free);
        if (page->free_block_pos == 0)
        {
          *area_used = 0;
        }
      }
      shm_addr_set(addr, succ);
    }
    free_small_page = small_page(area0->small_block_page);

    // 区域层只认页标识：空闲页数组与空闲计数逐区重算，空闲区域链从零接回。
    // 编号从大到小入链，链头是编号最小的有空闲区域。
    area0->first_free_area = -1;
    free_area = nullptr;
    for (int8 id = get_cur_area_num(); id-- > 0;)
    {
      shmem_area_info *area = atomic_load_ptr(&area_mems[id]);
      shm_calc_mem::byte_rebuild_free(shm_calc_mem::byte_start(area, area->bytemap_off),
                                      area->free_pages, area->free_page_pos,
                                      area->total_page_num);
      area->next_free_area = -1;
      if (area->free_page_pos < area->total_page_num)
        add_area_list_locked(area);
    }
    return 0;
  }

  int32 shm_block_pool::rebuild()
  {
    if (!area0 || !is_write)
      return LBERR_OBJ_STATE_LIMIT;
    clock_guard<cmutex> mapping_guard(map_lock);
    clock_guard<atomic_lock> allocation_guard(area0->mlock);
    shm_addr_init(area0->small_block_page);
    free_small_page = nullptr;
    area0->first_free_area = -1;
    free_area = nullptr;
    int32 count = __atomic_load_n(&area0->area_num, __ATOMIC_ACQUIRE);
    for (int32 id = count; id-- > 0;)
    {
      shmem_area_info *area = atomic_load_ptr(&area_mems[id]);
      // 丢弃全部分配记录：标识字节清零，空闲数组回到初始状态。
      std::memset(shm_calc_mem::byte_start(area, area->bytemap_off), 0, area->total_page_num);
      for (int32 i = 0; i < area->total_page_num; ++i)
        area->free_pages[i] = i;
      area->free_page_pos = 0;
      add_area_list_locked(area);
    }
    return 0;
  }

  void shm_block_pool::close_locked()
  {
    for (shmem_area_info *&slot : area_mems)
    {
      shmem_area_info *area = atomic_load_ptr(&slot);
      atomic_store_ptr(&slot, static_cast<shmem_area_info *>(nullptr));
      if (area)
        comm_utils::unmap_shm(area, area_size);
    }
    area0 = nullptr;
    free_area = nullptr;
    free_small_page = nullptr;
    area_page_num = 0;
    page_smblock_num = 0;
    shm_exist = false;
  }

  void shm_block_pool::close()
  {
    clock_guard<cmutex> mapping_guard(map_lock);
    close_locked();
  }
}
