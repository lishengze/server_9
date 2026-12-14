#pragma once

/**
 * @file que_comm.h
 * @brief 队列通信公共定义模块
 *
 * 提供队列相关的公共定义、常量和数据结构
 * 包括队列项结构体、对齐宏定义等
 */

#include "mlock.h"

namespace lb_common
{

  /**
   * @brief 用户数据长度定义
   *
   * 定义队列中每个用户数据的最大长度为48字节
   */
  constexpr int32 QUE_USER_DATA_LEN = 48;

  /**
   * @brief 队列循环忙等待计数
   *
   * 定义队列操作时的忙等待循环次数上限。
   * 10000 次 CPU_PAUSE 在现代 CPU 上约消耗几十微秒,扩到 30000 让无锁竞争路径
   * 减少 sched_yield 调用次数（sched_yield 是 syscall,开销远大于 CPU_PAUSE hint）。
   */
  constexpr int32 QUE_LOOP_BUSY_COUNT = 30000;

  struct alignas(CACHE_ALIGN_SIZE) que_comm_head
  {
    int64 wrcmt;                      ///< 写提交计数器（原子操作）
    int64 wrpos;                      ///< 写位置计数器（原子操作）
    int64 roundend;                   ///< buf类型队列的环形缓冲区结束位置（原子操作）
    int64 mask;                       ///< 掩码，用于快速取模运算
    int32 align_n;                    ///< 对齐字节数
    int32 iterm_size;                 ///< fixed类型队列的每项大小
    int32 wlock;                      ///< 写侧占位锁（que_ccw_buf 占位临界区互斥；写身份 init 初建/挂接时收拾残留，读进程身份不清；0=空闲，非0=占用标记）
    int32 is_inshm;                   ///< 是否使用共享内存
    int32 is_init;                    ///< 是否初始化
    int64 mem_size;                   ///< 环形缓冲区大小（不含本头部；挂接对账用，各队列 init 时登记）
    int64 rdcmt;                      ///< 读提交计数器（原子操作）
    int64 rdpos;                      ///< 读位置计数器（原子操作）
    char userdata[QUE_USER_DATA_LEN]; ///< 用户数据缓冲区
  };

} // namespace lb_common
