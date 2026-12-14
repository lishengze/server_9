#pragma once

/**
 * @file shmem_pool.h
 * @brief 单写进程、多线程使用的共享内存页池和固定 128 字节小块池。
 *
 * 其他进程仅按 shmem_addr.h 的地址访问 POD 数据。普通页内部布局由调用者管理。
 * 分配标识字节数组为恢复依据；故障允许泄漏，不得重复分配仍被占用的位置。
 */
#include "shmem_addr.h"
#include "mlock.h"
#include <cstdint>
#include <cstring>

namespace lb_common
{

  constexpr int32 shm_page_min_size = 4096;
  constexpr int32 shm_page_max_size = (2 << 20);
  constexpr int8 shm_area_max_num = 127;
  // 小块大小由池约定固定，不作为实例成员保存。
  constexpr int16 shm_smblock_size = 128;

  /** 内存布局计算与定位的纯函数集合；无现实对象、无状态。 */
  namespace shm_calc_mem
  {
    /** @brief 头部加编号数组后按 8 字节对齐的标识字节偏移。 */
    int32 calc_byte_off(int32 head_size, int32 it_num, int32 arr_it_size);
    /** @brief 数据区起始偏移：编号数组、标识字节之后按单位大小对齐。 */
    int32 calc_data_off(int32 head_size, int32 it_num, int32 arr_it_size,
                        int32 it_size);
    /** @brief 计算内存内最多装下多少个单位；连一个单位都装不下返回错误。 */
    int32 calc_iterm_num(int64 mem_size, int32 head_size, int32 it_size,
                         int32 arr_it_size, int32 &o_it_num);

    FORCE_INLINE int8 *byte_start(void *base, int32 offset)
    {
      return static_cast<int8 *>(base) + offset;
    }

    FORCE_INLINE int8 *byte_get(void *base, int32 offset, int32 id)
    {
      return static_cast<int8 *>(base) + offset + id;
    }

    // 从后往前，查看使用标识数组，找到空闲数量，返回起始位置
    int32 byte_take_from_end(int8 *bytes, int32 total, int32 need_num);

    // 从后往前，查看使用标识数组，重建空闲数组
    template <typename Id>
    void byte_rebuild_free(int8 *bytes, Id *frees, Id &pos, Id total)
    {
      Id i = total - 1;
      Id i_free = total;
      for (; i >= 0; i--)
      {
        if (bytes[i] == 0)
        {
          frees[--i_free] = i;
        }
      }
      pos = static_cast<Id>(i_free);
    }

    // 从后往前，插回连续数量的空闲到空闲数组
    template <typename Id>
    void free_seq_back(Id *frees, Id &pos, Id start, int32 back_num)
    {
      Id i_free = pos;
      for (int32 i = back_num - 1; i >= 0; i--)
      {
        frees[--i_free] = start + i;
      }
      pos = static_cast<Id>(i_free);
    }
  }

  /**
   * @brief 管理共享内存区域、私有页及固定小块；仅一个进程可申请、归还。
   *
   * 申请归还均支持多线程。连续页不跨区域，连续小块不跨专用页。
   * 归还提供起始地址和数量，允许分段归还，禁止归还仍被使用的内存。
   * init/close/recover/rebuild 要求本进程其他使用线程已停止；同一组区域
   * 只允许一个写池实例。读进程无需取得共享区域锁。
   */
  class shm_block_pool
  {
  public:
    /** @brief 一次共享内存申请的区域头；free_pages 后放置按 8 字节对齐的页标识字节数组。 */
    struct shmem_area_info
    {
      /** @brief 仅区域 0 使用，保护所有区域、小块页的分配记录及空闲链表。 */
      atomic_lock mlock;
      /** @brief 区域初始化完成标记，1 表示可挂接。 */
      int16 state;
      /** @brief 配置的区域数量上限。 */
      int8 max_area_num;
      /** @brief 已登记区域数量，仅区域 0 使用，最多 127。 */
      int8 area_num;
      /** @brief 下一个有空闲页的区域编号。 */
      int8 next_free_area;
      /** @brief 空闲区域链表头，仅区域 0 使用；链头可以暂满，后续区域至少有一页空闲，-1 表示空链表。 */
      int8 first_free_area;
      /** @brief 区域编号，0～126。 */
      int8 area_id;
      /** @brief 页大小的二进制位数，12～21。 */
      int32 page_size_bits;
      /** @brief 小块空闲页链表头，仅区域 0 使用；允许头页暂时满。 */
      shm_data_addr small_block_page;
      /** @brief 第一页的偏移，包含数组、位图和页对齐留空。 */
      int32 page_start_off;
      /** @brief 页分配标识字数组map相对区域起址的偏移，1 为已分配。 */
      int32 bytemap_off;
      /** @brief 空闲页数组的空闲部分起点；此前内容不使用。 */
      int32 free_page_pos;
      /** @brief 区域内可分配的总页数。 */
      int32 total_page_num;
      /** @brief 每个区域的映射字节数。 */
      int64 area_size;
      /** @brief 空闲页编号数组，长度为 total_page_num。 */
      int32 free_pages[0];
    };

    /** @brief 固定小块专用页的描述头；free_blocks 后放置小块分配标识字节数组。 */
    struct shmem_smblock_page
    {
      /** @brief 本页的区域、页地址。 */
      shm_data_addr addr;
      /** @brief 小块空闲页链表中的后继页。 */
      shm_data_addr next_free;
      /** @brief 第一个小块相对本页的偏移，按 128 字节对齐。 */
      int32 block_start_off;
      /** @brief 小块分配标识字数组map相对本页的偏移，1 为已分配。 */
      int32 bytemap_off;
      /** @brief 空闲小块数组的空闲部分起点。 */
      int16 free_block_pos;
      /** @brief 本页可分配的固定小块总数。 */
      int16 total_block_num;
      /** @brief 空闲小块编号数组，长度为 total_block_num。 */
      int16 free_blocks[0];
    };

  public:
    /** @brief 构造尚未初始化的池。 */
    shm_block_pool();
    /** @brief 解除本进程映射，保留共享内存名称和内容。 */
    ~shm_block_pool();
    shm_block_pool(const shm_block_pool &) = delete;
    shm_block_pool &operator=(const shm_block_pool &) = delete;

    /** @brief 按区域和页编号取得页起址，忽略块、数据编号。 */
    char *addr2page(shm_data_addr &addr);
    /** @brief 按固定小块编号取得小块起址，忽略数据编号。 */
    char *addr2smblock(shm_data_addr &addr);
    /** @brief 申请一个私有页；成功后才公布指针和地址。 */
    int32 take_page(char *&o_mem, shm_data_addr &o_addr);
    /** @brief 归还一个私有页。地址只核区域号与页号，不校验块号；不得传入小块专用页地址或非本方申请的地址，此类误用不设防，会破坏分配账。 */
    int32 release_page(shm_data_addr &addr);
    /** @brief 申请一个特用小块。 */
    int32 take_smblock(char *&o_mem, shm_data_addr &o_addr);
    /** @brief 归还一个特用小块。 */
    int32 release_smblock(shm_data_addr &addr);

    /** @brief 申请连续多个私有页，不跨区域。链头可以取尽，后续区域取后至少留一页。扫描和重建较慢，建议启动时用于固定资源。 */
    int32 take_pages(char *&o_mem, shm_data_addr &o_addr, int32 count);
    /** @brief 归还连续页；先清分配字节，再写空闲数组。必须与申请数量一致配对。地址只核区域号与页号，不得传入小块专用页地址或非本方申请的地址，此类误用不设防。 */
    int32 release_pages(shm_data_addr &addr, int32 count);
    /** @brief 申请连续小块，不跨页；整页容量优先复用链上全空页、否则取新页，整页取用为私有页不入空闲链，首次归还时按满页接回链头。部分申请最多查前两页，恰好取尽的非头页满页摘链。 */
    int32 take_smblocks(char *&o_mem, shm_data_addr &o_addr, int32 count);
    /** @brief 按起始地址和数量归还连续小块。必须与申请数量一致配对 */
    int32 release_smblocks(shm_data_addr &addr, int32 count);

    /**
     * @brief 初始化或挂接；写进程挂接已有池时自动恢复空闲记录。
     * @param prev_name 名称前缀，区域名为 <前缀>_area_<编号>。
     * @param tarea_size 区域字节数，包含区域头和页管理记录。
     * @param tpage_size 页大小，4 KiB～2 MiB 的 2 的幂。
     * @param max_areas 区域数量上限，1～127。
     * @param is_writer 1 为唯一写进程，0 为只读使用者。
     * @return 成功 0，失败为 LBERR 错误码。
     */
    int32 init(const char *prev_name, int64 tarea_size, int32 tpage_size,
               int8 max_areas, bool is_writer = true);
    /** @brief 丢弃全部分配记录，重建空池；所有业务地址必须事先作废。 */
    int32 rebuild();
    /** @brief 解除全部本进程映射，不删除共享内存或修改分配记录。 */
    void close();

    /** @brief 本次启动时，第一个区域的共享内存是否已存在。 */
    FORCE_INLINE bool is_shm_exist() const { return shm_exist; }
    /** @brief 区域的页容量，申请归还页的最大数量。 */
    FORCE_INLINE int32 get_area_page_num() const { return area_page_num; }
    /** @brief 配置的页大小。 */
    FORCE_INLINE int32 get_page_size() const { return (1 << page_size_bits); }
    /** @brief 池已登记区域数量，读端也读取共享头中的最新计数；未初始化或关闭后返回 0。 */
    FORCE_INLINE int8 get_cur_area_num() const
    {
      if (likely(nullptr != area0))
        return __atomic_load_n(&area0->area_num, __ATOMIC_ACQUIRE);
      return 0;
    }
    /** @brief 配置的区域数量上限。 */
    FORCE_INLINE int8 get_max_area_num() const { return max_area_num; }
    /** @brief 每个区域的配置字节数，包含管理记录。 */
    FORCE_INLINE int64 get_area_size() const { return area_size; }
    /** @brief 小块空闲页的小块容量，申请归还小块的最大数量。 */
    FORCE_INLINE int16 get_max_smblock_num() const { return page_smblock_num; }
    /** @brief 内部小块的固定大小。 */
    FORCE_INLINE int16 get_smblock_size() const { return shm_smblock_size; }

  private:
    /** @brief 首区域映射，保存全池分配锁和共享链表头地址。 */
    shmem_area_info *area0;
    /** @brief 有空闲页的区域链表头缓存，随共享头在区域锁内更新。 */
    shmem_area_info *free_area;
    /** @brief 本实例是否为唯一分配归还者。 */
    bool is_write;
    /** @brief 本次初始化是否挂接已有共享内存。 */
    bool shm_exist;
    /** @brief 区域数量上限，1～127。 */
    int8 max_area_num;
    /** @brief 小块空闲页的小块容量，申请归还小块的最大数量。 */
    int16 page_smblock_num;
    /** @brief 小块空闲页链表头缓存，随共享头在区域锁内更新。 */
    shmem_smblock_page *free_small_page;
    /** @brief 本进程各区域映射指针；初始化后容量固定，指针原子发布。 */
    shmem_area_info *area_mems[shm_area_max_num];
    /** @brief 串行处理本进程映射及扩区，mmap 时不持区域自旋锁。 */
    cmutex map_lock;
    /** @brief 区域的页容量，申请归还页的最大数量。 */
    int32 area_page_num;
    /** @brief 页大小的二进制位数，12～21。 */
    int32 page_size_bits;
    /** @brief 区域映射长度，mmap 和解除映射使用。 */
    int64 area_size;
    /** @brief 共享内存区域名称前缀。 */
    char shm_name[232];

    /** @brief 取得内部区域映射；读进程首次访问时按需挂接已有区域。 */
    shmem_area_info *addr2area(int8 area_id);

    /** @brief 区域锁内检查链头，已满则摘下，让后继区域成为链头。 */
    FORCE_INLINE void drop_full_area_head_locked()
    {
      shmem_area_info *head = free_area;
      if (head && head->free_page_pos == head->total_page_num)
      {
        int8 next = head->next_free_area;
        area0->first_free_area = next;
        head->next_free_area = -1;
        free_area = next < 0 ? nullptr : area_mems[next];
      }
    }
    /** @brief 区域锁内将尚有空闲页的区域接回链头。 */
    FORCE_INLINE void add_area_list_locked(shmem_area_info *area)
    {
      // 暂满的链头收到归还后仍在原位；其他区域入链前，先把仍满的旧头摘掉。
      if (unlikely(area == free_area))
        return;
      drop_full_area_head_locked();
      area->next_free_area = area0->first_free_area;
      area0->first_free_area = area->area_id;
      free_area = area;
    }
    int32 return_page_locked(shmem_area_info *area, shm_data_addr &reladdr);
    /** @brief 区域锁内从空闲区域链表取一页，返回该页地址；无页时返回空指针。 */
    char *take_one_page_locked(shm_data_addr &addr);

    /** @brief 区域锁内摘掉暂满的小块页链头，保留有空闲块的链头。 */
    FORCE_INLINE void drop_full_small_head_locked()
    {
      shmem_smblock_page *head = free_small_page;
      if (head && head->free_block_pos == head->total_block_num)
      {
        shm_addr_set(area0->small_block_page, head->next_free);
        free_small_page = small_page(head->next_free);
        shm_addr_init(head->next_free);
      }
    }

    /** @brief 区域锁内把小块页接到链头；当前头页不重复接链。 */
    FORCE_INLINE void link_small_page_locked(shmem_smblock_page *page)
    {
      if (unlikely(page == free_small_page))
        return;
      drop_full_small_head_locked();
      shm_addr_set(page->next_free, area0->small_block_page);
      shm_addr_set(area0->small_block_page, page->addr);
      free_small_page = page;
    }

    // map_lock -> area0->mlock；不持有自旋锁进行 mmap。
    int32 map_area(shmem_area_info *&o_area, int8 area_id, bool set_used = false);
    void init_area(shmem_area_info *area, int8 area_id, bool set_used = false);
    bool valid_area(shmem_area_info *area, int8 area_id) const;
    /** @brief 区域数自遍历以来未变时，新建并登记一个区域。映射期间释放分配锁。 */
    int32 expand_area_locked(shmem_area_info *&o_area, int8 observed_count, bool set_used = false);
    void add_new_area(shmem_area_info *area);

    shmem_smblock_page *small_page(shm_data_addr &addr);
    /** @brief 用已定位的区域和已校验的页号定位小块页，无需再次查区域。 */
    shmem_smblock_page *small_page(shmem_area_info *area, shm_data_addr &addr);
    FORCE_INLINE bool valid_small_page(shmem_smblock_page *page, shm_data_addr &addr) const
    {
      shm_data_addr self;
      shm_addr_set(self, page->addr);
      return self.page_id == addr.page_id && self.area_id == addr.area_id &&
             page->total_block_num == page_smblock_num;
    }
    void init_small_page(shmem_smblock_page *page, shm_data_addr &addr,
                         bool set_used = false);
    /** @brief 区域锁内取一页并初始化为小块专用页，从中分出首批连续小块。 */
    shmem_smblock_page *take_small_page_locked();
    /** @brief 区域锁内摘除完全空闲的小块页，把该页编号退还区域。 */
    void return_small_page_locked(shmem_area_info *area, shmem_smblock_page *page);

    int32 recover_locked();
    void close_locked();
  };
}
