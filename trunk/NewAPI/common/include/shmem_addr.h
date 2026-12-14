#pragma once

/**
 * @file shmem_addr.h
 * @brief 共享内存池中的地址
 *
 * 四级地址单元：区域(area) → 页(page) → 页内块(block) → 数据(data)。
 * 8 字节整体编码，全部读写经 matomic 原子操作完成，跨线程/跨进程传递不撕裂。
 */

#include "comm_sys.h"
#include "matomic.h"
#include <cstring>

namespace lb_common
{

    /**
     * @brief 共享内存数据地址结构体
     *
     * 用于标识共享内存中数据的精确位置。
     *
     * @note 字段顺序与宽度是跨进程 ABI 约定：block_id(2B) + data_id(1B) + area_id(1B) + page_id(4B)，
     *       alignas(8) 保证可按单个 int64 原子读写。
     */
    struct alignas(8) shm_data_addr
    {
        /** @brief 块ID，标识数据所在的内存页的块 id */
        int16 block_id;
        /** @brief 数据ID，标识数据在块中的位置 */
        int8 data_id;
        /** @brief 区域ID，标识数据所在的共享内存区域 */
        int8 area_id;
        /** @brief page ID，标识数据所在的区域的内存页 id */
        int32 page_id;
    };

    /**
     * @brief 原子初始化共享内存地址单元为无效值
     *
     * @param[out] addr 要初始化的地址单元
     */
    STATIC_FORCE_INLINE void shm_addr_init(shm_data_addr &addr)
    {
        shm_data_addr t;
        t.block_id = -1;
        t.data_id = -1;
        t.area_id = -1;
        t.page_id = -1;
        atomic_store64(reinterpret_cast<int64 *>(&addr), *(reinterpret_cast<int64 *>(&t)));
    }

    /**
     * @brief 原子设置共享内存页的地址
     *
     * @param[out] o_dst 目标地址单元
     * @param[in] area_id 要设置的区域 id
     * @param[in] page_id 要设置的页 id
     *
     * @note 整址原子读源、整址原子写目标，读到的是源的某个完整版本
     */
    STATIC_FORCE_INLINE void shm_addr_set(shm_data_addr &o_dst, int8 area_id, int32 page_id)
    {
        shm_data_addr t;
        t.block_id = -1;
        t.data_id = -1;
        t.area_id = area_id;
        t.page_id = page_id;
        atomic_store64(reinterpret_cast<int64 *>(&o_dst), *(reinterpret_cast<int64 *>(&t)));
    }

    /**
     * @brief 原子拷贝共享内存地址单元
     *
     * @param[out] o_dst 目标地址单元
     * @param[in] src 源地址单元
     *
     * @note 整址原子读源、整址原子写目标，读到的是源的某个完整版本
     */
    STATIC_FORCE_INLINE void shm_addr_set(shm_data_addr &o_dst, shm_data_addr &src)
    {
        atomic_store64(reinterpret_cast<int64 *>(&o_dst), atomic_load64(reinterpret_cast<const int64 *>(&src)));
    }

    /**
     * @brief 原子由页地址派生数据地址（设置块ID与数据ID）
     *
     * @param[out] o_dst 目标地址单元
     * @param[in] src_page 源页地址（提供区域ID与页ID）
     * @param[in] block_id 要设置的块ID
     * @param[in] data_id 要设置的数据ID，默认 -1（负值=未设置，与有效性判定 >=0 对齐）
     *
     * @note 源的 block_id/data_id 被参数覆盖，区域ID与页ID整址快照保留
     */
    STATIC_FORCE_INLINE void shm_addr_set(shm_data_addr &o_dst, shm_data_addr &src_page, int16 block_id, int8 data_id = -1)
    {
        shm_data_addr t;
        int64 pos = atomic_load64(reinterpret_cast<const int64 *>(&src_page));
        std::memcpy(&t, &pos, sizeof(t));
        t.block_id = block_id;
        t.data_id = data_id;
        atomic_store64(reinterpret_cast<int64 *>(&o_dst), *(reinterpret_cast<int64 *>(&t)));
    }

    /**
     * @brief 原子由块地址派生数据地址（设置数据ID）
     *
     * @param[out] o_dst 目标地址单元
     * @param[in] src_block 源块地址（提供区域ID、页ID与块ID）
     * @param[in] data_id 要设置的数据ID
     *
     * @note 源的 data_id 被参数覆盖，区域ID、页ID、块ID整址快照保留
     */
    STATIC_FORCE_INLINE void shm_addr_set(shm_data_addr &o_dst, shm_data_addr &src_block, int8 data_id)
    {
        shm_data_addr t;
        int64 pos = atomic_load64(reinterpret_cast<const int64 *>(&src_block));
        std::memcpy(&t, &pos, sizeof(t));
        t.data_id = data_id;
        atomic_store64(reinterpret_cast<int64 *>(&o_dst), *(reinterpret_cast<int64 *>(&t)));
    }

    /**
     * @brief 原子判断页地址是否有效：page_id >= 0
     *
     * @param[in] addr 要检查的地址单元
     * @return true 页层有效，false 无效
     *
     * @note 整址原子快照后判断；并发写者整址替换地址时，本函数基于某个完整版本判定
     */
    STATIC_FORCE_INLINE bool shm_addr_page_valid(shm_data_addr &addr)
    {
        shm_data_addr t;
        int64 pos = atomic_load64(reinterpret_cast<const int64 *>(&addr));
        std::memcpy(&t, &pos, sizeof(t));
        return (t.area_id >= 0 && t.page_id >= 0);
    }

    /**
     * @brief 原子判断块地址是否有效：block_id >= 0 && page_id >= 0
     *
     * @param[in] addr 要检查的地址单元
     * @return true 块层有效，false 无效
     *
     * @note 整址原子快照后判断；并发写者整址替换地址时，本函数基于某个完整版本判定
     */
    STATIC_FORCE_INLINE bool shm_addr_block_valid(shm_data_addr &addr)
    {
        shm_data_addr t;
        int64 pos = atomic_load64(reinterpret_cast<const int64 *>(&addr));
        std::memcpy(&t, &pos, sizeof(t));
        return (t.block_id >= 0 && t.area_id >= 0 && t.page_id >= 0);
    }

    /**
     * @brief 原子判断数据地址是否有效：data_id >= 0 && block_id >= 0 && page_id >= 0
     *
     * @param[in] addr 要检查的地址单元
     * @return true 数据层有效，false 无效
     *
     * @note 整址原子快照后判断；并发写者整址替换地址时，本函数基于某个完整版本判定
     */
    STATIC_FORCE_INLINE bool shm_addr_data_valid(shm_data_addr &addr)
    {
        shm_data_addr t;
        int64 pos = atomic_load64(reinterpret_cast<const int64 *>(&addr));
        std::memcpy(&t, &pos, sizeof(t));
        return (t.data_id >= 0 && t.block_id >= 0 && t.area_id >= 0 && t.page_id >= 0);
    }

    /**
     * @brief 原子转换共享内存地址到 int64
     *
     * @param[in] addr 要读取的地址单元
     * @return 整址的 8 字节内存镜像（小端下为 block_id | data_id<<16 | area_id<<24 | page_id<<32）
     *
     * @note shm_data_addr 为 alignas(8) 的 8 字节结构，按 int64 整址原子读取，不撕裂；
     *       镜像值可跨线程/跨进程传递后经 shm_pos_to_addr 还原
     */
    STATIC_FORCE_INLINE int64 shm_addr_to_pos(shm_data_addr &addr)
    {
        return atomic_load64(reinterpret_cast<const int64 *>(&addr));
    }

    /**
     * @brief 原子转换 int64 为共享内存地址
     *
     * @param[out] o_dst 目标地址单元
     * @param[in] pos 整址内存镜像（通常来自 shm_addr_to_pos 或对端进程传递）
     *
     * @note 按 int64 整址原子写入，读者要么看到旧地址、要么看到新地址，不会混合
     */
    STATIC_FORCE_INLINE void shm_pos_to_addr(shm_data_addr &o_dst, int64 pos)
    {
        atomic_store64(reinterpret_cast<int64 *>(&o_dst), pos);
    }
}
