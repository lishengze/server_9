#pragma once

/**
 * @file mem_rw_state.h
 * @brief 内存读写状态控制模块
 *
 * 现实机制：一个受控数据格 = 一份数据 + 一个 64 位控制字，
 * 控制字管这格的并发归属权：谁在写、数据可否读、是否有待删除
 * 请求、数据是第几版。
 *
 * 位布局（基础位＋附加位模型）：
 * - bit0 已初始化位（基础态）：有数据 / 无数据
 * - bit1 在写位（附加）：写者持权在途，叠加在基础态之上，不清基础态
 * - bit2 脏位（附加）：数据待重写，随下一次写发布清除
 * - bit3 待删除位（附加）：删除请求在途；谁设置谁清除（删除者负责）
 * - bit4-63 版本号：发布 +1、删除 +1（抢权不递增），60 位单调
 * 空闲 = 四个状态位全零。常见组合：已初始化+在写＝覆写在途；
 * 已初始化+在写+待删除＝删除在途的覆写；已初始化+待删除＝
 * 写已发布、删除者正在收尾。
 * 状态与版本合成一个字做原子 CAS，同生同变；读者复制数据前后
 * 各取一次整个控制字，一比对即可察觉复制期间发生过的任何写动
 * （含完整完成的写），不会拿到新旧混合的数据。
 *
 * 状态迁移（记版本 v）：
 * - 写者抢权：可写态（无待删除在途）--CAS--> 原状态+在写（版本不动，
 *   多写互斥点）；待删除在途时不可抢，写直接失败
 * - 写者发布：-在写、+已初始化、-脏、版本+1；待删除位保留不动
 *   （谁设置谁清除）——被贴标的写照常发布、返回成功，删除者随后收尾
 * - 删除直删：已初始化 --CAS--> 空闲，版本+1；已空闲直接成功（幂等）
 * - 删除贴标与收尾：写在途时 +待删除；写者发布后删除者见无写在途，
 *   CAS 转空闲（版本+1）完成清除；新写抢先占入则重新贴标再来一轮
 * - 崩溃恢复（删除为先）：待删除在途（无论是否在写）--> 空闲，版本+1；
 *   在写且未初始化 --> 空闲（版本保留）；在写且已初始化 -->
 *   已初始化+脏、版本+1（数据按"已发布但不可信"处理，轮询方能察觉换代）；
 *   其余（已初始化含脏、空闲）不动
 *
 * 场景接口一览（位编码与协议细节全部私有，使用方只见场景）：
 * - write / read / read_ver / remove：多线程写 / 复制读 / 按版本轮询读 / 删除
 * - read/read_ver 可传写进程 pid：写进程已死时读自旋快速失败返回，
 *   不再死等（写进程重启 recover 前的止血，读方不代为清理格子）
 * - set / get / reset：同线程读写场景（读写删都在同一线程，无并发者）
 * - recover：写进程崩溃后逐格恢复在途残留
 * - is_inited / is_free / is_dirty / version：状态查询
 *
 * 跨架构顺序性（不依赖 x86 强序假设，ARM 下同样正确）：
 * - 写路径：数据存储靠发布 CAS 的 release 语义先行可见（表 1）
 * - 读路径：入口 acquire 取字后复制；复制与复检之间有整字屏障——
 *   弱序架构（ARM）上编译为 dmb ish 保证复制先于复检，强序架构
 *   （x86）上由编译器合法消除，两侧均正确
 * - 同地址两次读控制字的单调性由架构一致性保证
 *
 * 限制：
 * - 32 位 ARM（armv7）上 64 位原子操作由 ldrexd/strexd 或 libatomic
 *   实现，要求控制字 8 字节对齐（本类独占槽头时天然满足），
 *   链接时可能需要 -latomic（与库内 shmem_pool 的 64 位原子同约束）
 *
 * @note 类保持平凡可复制，可整体放入共享内存按裸内存搬运
 */

#include "comm_errno.h"
#include "comm_sys.h"
#include "matomic.h"
#include "mlock.h"
#include "mutils.h"

#include <type_traits>

namespace lb_common
{

  /**
   * @brief 内存读写状态控制类：一格数据的并发归属权
   *
   * 单个 int64 控制字 + 一份 T 数据 + 完整的写者/读者/删除者/恢复
   * 场景接口。数据路径纯原子操作（matomic.h），自旋节流沿用 atomic_lock
   * 方式；多格数据（如数组）时一格一个本类实例，各自独立互斥。
   *
   * 场景返回约定：int32 错误码（0=成功，负值=失败）；
   * set/reset 为同线程契约场景（不可能失败）无返回值。
   *
   * 使用示例（多线程写读一格）：
   * @code
   * mem_rw_state<item_t> cell;
   * if (cell.write(val) == 0)       // 多线程写
   * {
   *   item_t out;
   *   cell.read(out);               // 多线程复制读
   * }
   * @endcode
   * 同线程读写场景（读写删都在本线程，无并发者）：
   * @code
   * cell.set(val);                  // 写
   * item_t *p = NULL;
   * if (cell.get(p) == 0) { ... }   // 取到指针，直接用 p
   * cell.reset();                   // 删除
   * @endcode
   *
   * @tparam T 数据类型，必须为平凡可复制类型
   */
  template <typename T>
  class mem_rw_state
  {
  public:
    /**
     * @brief 构造函数，控制字置 (版本 0, 空闲)，数据不初始化
     */
    mem_rw_state() { atomic_store64(&word, 0); }

    /**
     * @brief 复位控制字为 (版本 0, 空闲)
     *
     * 供重新初始化格子使用；须保证复位时无他人在途操作。
     */
    void init() { atomic_store64(&word, 0); }

    // --------------------------
    // 写场景
    // --------------------------

    /**
     * @brief 多线程写一份数据（抢权 -> 复制 -> 发布）
     *
     * CAS 在当前状态上附设"在写"位（多写互斥点，抢不到自旋重抢），
     * 复制数据后发布：去掉在写、置已初始化、清脏、版本+1。
     * 抢权时发现待删除在途立即失败；抢到写权后才被贴待删除不算失败，
     * 照常发布（数据有效片刻，删除者随后收尾取走）。
     *
     * @param[in] val 完整数据
     * @return 0=覆盖写成功，1= 首次写成功；
     *         LBERR_OBJ_STATE_LIMIT=待删除在途，写失败
     */
    FORCE_INLINE int32 write(const T &val)
    {
      int32 rc = writer_acquire();
      if (unlikely(rc < 0))
        return rc;
      data = val;              // 已持写权，数据区独占
      return writer_publish(); // 发布已初始化（被贴待删除也照常发布）
    }

    /**
     * @brief 读写在同一线程的写入（复制 -> 发布）
     *
     * 同线程读写契约：本线程是该格唯一写者（读写删同线程，无并发者），
     * 不做互斥抢权、不做状态防护，直接写数据后发布：置已初始化、
     * 清脏、版本+1。并发场景不可用本接口（改用 write）。
     *
     * @param[in] val
     * @return 0=覆盖写成功，1= 首次写成功
     */
    FORCE_INLINE int32 set(const T &val)
    {
      data = val; // 先写数据后发布控制字（RELEASE）
      int64 n = (word + ST_ADD_VER);
      int32 rc = 0;
      if ((word & ST_INITED) == 0)
      {
        rc = 1;
        n |= ST_INITED;
      }
      else if (unlikely((n & ST_DIRTY) != 0))
      {
        n -= ST_DIRTY;
      }
      atomic_store64(&word, n);
      return rc;
    }

    // --------------------------
    // 读场景
    // --------------------------

    /**
     * @brief 多线程复制读一份数据
     *
     * 入口只认"已初始化"；碰"正在写"自旋等写完；复制完成后复检控制字——
     * 复制期间状态或版本动过（新写、删除、换代任一）就整读重来；
     * 状态稳定才返回，不会拿到新旧混合的数据（崩溃恢复后的脏槽例外：
     * 数据已发布但不可信，写者重写前可读，可信与否见 is_dirty）。
     *
     * @param[out] o_val 输出参数，复制出的数据
     * @param[in] write_pid 写进程 pid，多进程共享内存读时传入：自旋等写
     *   期间周期查该进程是否存活（每轮自旋让出前查一次），已死则不再
     *   死等、快速失败返回 LBERR_OBJ_WAIT_FAIL（格子卡"在写"，
     *   须等写进程重启 recover）。
     *   传 0 不检查（写进程自身/同进程读建议传 0：查自己的 pid 恒活，
     *   白付开销）。契约：须传当前写进程的 pid，写进程重启换 pid 后
     *   读方要刷新；收到 WAIT_FAIL 先刷新 pid 重读一次，仍失败才按
     *   写者已死处理
     * @return 0=成功；LBERR_OBJ_NOT_HAVE=空闲（未写入或已删除）；
     *         LBERR_OBJ_STATE_LIMIT=待删除在途（不可读）；
     *         LBERR_OBJ_WAIT_FAIL=写进程已死（write_pid>0 时）
     */
    FORCE_INLINE int32 read(T &o_val, int64 write_pid = 0)
    {
      int64 w1 = 0;
      do
      {
        int32 ret = reader_entry(w1, write_pid);
        if (unlikely(ret != 0))
          return ret;
        o_val = data; // 复制一份数据
        if (likely(reader_stable(w1)))
          break;
        // 复制期间控制字动过：整读重来
      } while (true);
      return 0;
    }

    /**
     * @brief 多线程按版本读：数据换了新版本才复制
     *
     * 轮询接口：调用方传入上次见到的版本号；当前可读版本更大时复制数据、
     * 更新版本引用并返回 1；不大于传入版本时不复制、版本引用不动、返回 0。
     * 版本随每次写入递增，删除不产生可读新版本（版本号也随删除 +1），
     * 删除后重写的新数据版本必大于旧版本。
     * 崩溃恢复会把在途写槽发布成新版本（带脏标记），轮询方能察觉这次换代
     * （该份数据在写者重写前不可信，见 is_dirty）。
     *
     * @param[out] o_val 输出参数，复制出的数据（返回 1 时有效）
     * @param[in,out] io_ver 版本引用：传入上次见到的版本，返回 1 时更新
     * @param[in] write_pid 写进程 pid，多进程共享内存读时传入：自旋等写
     *   期间周期查该进程是否存活（每轮自旋让出前查一次），已死则快速
     *   失败返回 LBERR_OBJ_WAIT_FAIL（格子卡"在写"，须等写进程重启
     *   recover）。传 0 不检查（写进程
     *   自身/同进程读建议传 0）。契约：须传当前写进程的 pid，写进程
     *   重启换 pid 后读方要刷新；收到 WAIT_FAIL 先刷新 pid 重读一次，
     *   仍失败才按写者已死处理
     * @return 1=有新版本，已复制并更新 io_ver；0=无新版本，未复制；
     *         LBERR_OBJ_NOT_HAVE=空闲（无数据可读）；
     *         LBERR_OBJ_STATE_LIMIT=待删除在途（不可读）；
     *         LBERR_OBJ_WAIT_FAIL=写进程已死（write_pid>0 时）
     */
    FORCE_INLINE int32 read_ver(T &o_val, int64 &io_ver, int64 write_pid = 0)
    {
      int64 w1 = 0;
      do
      {
        int32 ret = reader_entry(w1, write_pid);
        if (unlikely(ret != 0))
          return ret;
        if ((w1 >> 4) <= io_ver)
          return 0;
        o_val = data; // 复制一份数据
        if (likely(reader_stable(w1)))
        {
          io_ver = (w1 >> 4);
          break;
        }
        // 复制期间控制字动过：整读重来
      } while (true);
      return 1;
    }

    /**
     * @brief 读写在同一线程零拷贝读：取数据指针
     *
     * 同线程读写契约：格子已初始化即返回指针，直指格内数据，调用方
     * 可直接读写该份数据。并发场景不可用本接口（改用 read/read_ver）。
     *
     * @param[out] o_buf 输出参数，返回数据指针
     * @return 0=成功；LBERR_OBJ_NOT_HAVE=未初始化（未写入或已删除）
     */
    FORCE_INLINE int32 get(T *&o_buf)
    {
      if (unlikely((load() & ST_INITED) == 0))
        return LBERR_OBJ_NOT_HAVE;
      o_buf = &data;
      return 0;
    }

    /**
     * @brief 读写在同一线程零拷贝按版本读：数据换了新版本才给指针
     *
     * 同 get 的契约；附带版本轮询：传入上次见到的版本号，当前已初始化
     * 版本更大时更新版本引用、给出数据指针并返回 1；不大于传入版本时
     * 不动版本引用、不动 o_buf、返回 0。
     *
     * @param[out] o_buf 输出参数，返回数据指针（返回 1 时有效）
     * @param[in,out] io_ver 版本引用：传入上次见到的版本，返回 1 时更新
     * @return 1=有新版本，o_buf 与 io_ver 已更新；
     *         0=无新版本，两者都不动；
     *         LBERR_OBJ_NOT_HAVE=未初始化（未写入或已删除）
     */
    FORCE_INLINE int32 get(T *&o_buf, int64 &io_ver)
    {
      int64 w = load();
      if (unlikely((w & ST_INITED) == 0))
        return LBERR_OBJ_NOT_HAVE;
      w = (w >> 4);
      if (w <= io_ver)
        return 0;
      io_ver = w;
      o_buf = &data;
      return 1;
    }

    // --------------------------
    // 删除场景
    // --------------------------

    /**
     * @brief 删除一格（多线程，自旋到删除完成）
     * @return 已初始化返回true
     *
     * 待删除位谁设置谁清除，全部转换由删除者完成：
     * - 无写在途：已初始化 --CAS--> 空闲（版本+1）返回；已空闲直接
     *   返回（幂等）
     * - 有写在途：CAS 附设待删除位，随后自旋检查；写者发布不去除
     *   待删除位（谁设置谁清除），删除者见无写在途后 CAS 转空闲
     *   （版本+1）完成清除并返回
     * - 见到他人待删除位：自旋等其清除；期间若格子又被新写占入，
     *   重新贴标再来一轮（删除持续到完成）
     *
     * 删除已初始化格时版本+1，轮询方版本单调不回退。
     */
    bool remove()
    {
      int32 spin = 0;
      int32 my_del = 0;
      while (true)
      {
        int64 w = load();
        if (unlikely((w & ST_WRITING) != 0))
        {
          if ((w & ST_DEL_WAIT) == 0)
          {
            if (cas(w, w | ST_DEL_WAIT))
              my_del = 1;
          }
          spin_step(spin);
          continue;
        }

        if ((w & ST_DEL_WAIT) == 0)
        {
          if (unlikely((w & ST_INITED) == 0))
            return false;
          if (cas(w, (((w >> 4) + 1) << 4)))
            return true;
          spin_step(spin);
        }
        else
        {
          if (my_del == 1)
          {
            if (cas(w, (((w >> 4) + 1) << 4)))
              // 贴标收尾：删的是已发布数据则报 true——与直删分支、文档
              // "已初始化返回true"、vec_fixed 的可读数量配对一致。
              // 原判断反向：发布后收走的删除漏减计数（多线程冒烟测出 +2 漂移）
              return ((w & ST_INITED) != 0);
          }
          spin_step(spin);
        }
      }
    }

    /**
     * @brief 同线程删除一格
     * @return 已初始化返回true
     *
     * 同线程读写契约：已初始化则置空闲（版本+1）；未初始化不动。
     * 并发场景不可用本接口（改用 remove）。
     */
    FORCE_INLINE bool reset()
    {
      int64 w = load();
      if (unlikely((w & ST_INITED) == 0))
        return false;
      atomic_store64(&word, (((w >> 4) + 1) << 4));
      return true;
    }

    // --------------------------
    // 崩溃恢复场景
    // --------------------------

    /**
     * @brief 崩溃残留恢复（写进程重启挂接时逐格调用）
     *
     * 崩溃时该格上的操作双方都已死，按当前控制字收拾在途残留，
     * 处理顺序＝删除为先：
     * - 待删除在途（无论是否还在写）：删除意图明确，置空闲（版本+1）
     * - 在写且未初始化（首写在途）：从未发布过数据，置空闲（版本保留）
     * - 在写且已初始化（覆写在途）：该次写从未完整发布，数据不可信，
     *   置为已初始化+脏、版本+1——格子可读可定位，轮询方能从旧版本
     *   察觉这次换代；写者随后可按脏清单重写正确数据，重写发布自动去脏
     * - 无在途（已初始化含脏、空闲）：不动
     */
    void recover()
    {
      int32 spin = 0;
      while (true)
      {
        int64 w = load();
        if ((w & ST_WRITING) == 0 && (w & ST_DEL_WAIT) == 0)
        {
          return;
        }
        // 删除为先，可忽视在写
        if ((w & ST_DEL_WAIT) != 0)
        {
          if (cas(w, (((w >> 4) + 1) << 4)))
            return;
          spin_step(spin);
          continue;
        }
        // 在写的重置
        if ((w & ST_INITED) == 0)
        {
          if (cas(w, ((w >> 4) << 4)))
            return;
        }
        else
        {
          if (cas(w, ((((w >> 4) + 1) << 4) | ST_INITED | ST_DIRTY)))
            return;
        }
        spin_step(spin);
      }
    }

    // --------------------------
    // 状态查询
    // --------------------------

    /**
     * @brief 查询该格当前是否已初始化（有数据，含带脏标记）
     *
     * 已初始化位有效且无待删除在途；覆写在途（已初始化+在写）仍算
     * 已初始化——数据是否稳定请走 read 协议判定。
     * @return true=已初始化
     */
    FORCE_INLINE bool is_inited() const
    {
      int64 w = load();
      return ((w & ST_INITED) != 0 && (w & ST_DEL_WAIT) == 0);
    }

    /**
     * @brief 查询该格当前是否空闲（无数据且无任何在途状态位）
     * @return true=空闲
     */
    FORCE_INLINE bool is_free() const
    {
      return ((load() & ST_STATE_MASK) == 0);
    }

    /**
     * @brief 查询该格是否带脏标记（数据待重写）
     * @return true=带脏标记
     */
    FORCE_INLINE bool is_dirty() const { return (load() & ST_DIRTY) != 0; }

    /**
     * @brief 查询该格当前版本号
     * @return 版本号；从未写入为 0
     */
    FORCE_INLINE int64 version() const { return (load() >> 4); }

  private:
    /** @brief 状态位取值（基础位＋附加位模型，内部编码不外泄） */
    enum
    {
      ST_FREE = 0,    ///< 空闲值：状态位全零（无数据、无在途）
      ST_INITED = 1,  ///< 已初始化位（bit0，基础态）：有数据
      ST_WRITING = 2, ///< 在写位（bit1，附加）：写者持权在途，叠加于基础态，不清基础态
      // bit0 与 bit1 独立并存：已初始化+在写＝覆写在途（组合值 3 合法）
      ST_DIRTY = 4,       ///< 脏位（bit2，附加）：数据待重写，随写发布清除
      ST_DEL_WAIT = 8,    ///< 待删除位（bit3，附加）：删除请求在途，谁设置谁清除
      ST_STATE_MASK = 15, ///< 状态位掩码（bit0-3）
      ST_ADD_VER = 16     ///< 版本递增单位（bit4 起）
    };

    /** @brief 数据类型必须平凡可复制：整体可放共享内存按裸内存搬运 */
    static_assert(std::is_trivially_copyable<T>::value,
                  "mem_rw_state requires trivially copyable T");

    /**
     * @brief 原子读控制字快照
     */
    FORCE_INLINE int64 load() const { return atomic_load64(&word); }

    /**
     * @brief 原子比较交换控制字；失败时 io_expect 写回实际值
     */
    FORCE_INLINE bool cas(int64 &io_expect, int64 to) { return atomic_cas64(&word, &io_expect, to); }

    /**
     * @brief 自旋让步一步
     *
     * 沿用 atomic_lock 的节流方式：计满 SPIN_LOCK_BUSY_COUNT 次
     * sched_yield 让出 CPU，避免与持权线程同核紧自旋互相饿死。
     */
    FORCE_INLINE static void spin_step(int32 &spin)
    {
      spin++;
      if (spin >= SPIN_LOCK_BUSY_COUNT)
      {
        sched_yield();
        spin = 0;
      }
    }

    /**
     * @brief 写者抢写权（多线程，自旋互斥）
     *
     * CAS 在当前状态上附设在写位（版本不动，基础态保留）：
     * 他写在途抢不到自旋重抢；待删除在途立即失败。
     * @return 0=抢权成功；LBERR_OBJ_STATE_LIMIT=待删除在途
     */
    FORCE_INLINE int32 writer_acquire()
    {
      int32 spin = 0;
      while (true)
      {
        int64 w = load();
        if (unlikely((w & ST_DEL_WAIT) != 0))
          return LBERR_OBJ_STATE_LIMIT; // 抢权前删除已在途：写失败
        if (unlikely((w & ST_WRITING) != 0))
        {
          spin_step(spin);
          continue;
        }
        if (cas(w, w | ST_WRITING))
        {
          return 0;
        }
        // CAS 失败：ex 已写回最新控制字，重抢
      }
    }

    /**
     * @brief 写者发布（writer_acquire 成功后收尾）
     * @return 0=覆盖写成功，1= 首次写成功
     * 去掉在写位、置已初始化、清脏位、版本+1；待删除位保留不动
     * （谁设置谁清除——被贴标的写照常发布、写不算失败，删除者
     * 随后自旋收尾转空闲）。
     */
    FORCE_INLINE int32 writer_publish()
    {
      while (true)
      {
        int32 rc = 0;
        int64 w = load();
        int64 n = (w + ST_ADD_VER - ST_WRITING);
        if ((w & ST_INITED) == 0)
        {
          n |= ST_INITED;
          rc = 1;
        }
        else if (unlikely((w & ST_DIRTY) != 0))
        {
          n -= ST_DIRTY;
        }
        if (likely(cas(w, n)))
        {
          return rc;
        }
        // CAS 失败：ex 已写回最新控制字，重抢
      }
    }

    /**
     * @brief 读者入口校验（多线程）
     *
     * 只认"已初始化"；碰"正在写"自旋等写完；带待删除标记立即失败。
     * write_pid>0 时每计满一轮自旋（将让出 CPU 前）查一次写进程存活，
     * 已死立即失败返回。
     * @param[out] o_w 当前控制值
     * @param[in] write_pid 写进程 pid（多进程读传入，0=不查存活）
     * @return 0=可读；LBERR_OBJ_NOT_HAVE=空闲；LBERR_OBJ_STATE_LIMIT=待删除在途；
     *         LBERR_OBJ_WAIT_FAIL=写进程已死（write_pid>0 时）
     */
    FORCE_INLINE int32 reader_entry(int64 &o_w, int64 write_pid)
    {
      int32 spin = 0;
      while (true)
      {
        int64 w = load();
        if (unlikely((w & ST_DEL_WAIT) != 0))
          return LBERR_OBJ_STATE_LIMIT; // 待删除在途：不可读
        if ((w & ST_WRITING) == 0)
        {
          if (unlikely((w & ST_INITED) == 0))
            return LBERR_OBJ_NOT_HAVE; // 空闲：未写入或已删除
          o_w = w;
          break;
        }

        spin++;
        if (spin >= SPIN_LOCK_BUSY_COUNT)
        {
          if (write_pid > 0 && comm_utils::exist_pid(write_pid) == 0)
          {
            return LBERR_OBJ_WAIT_FAIL;
          }
          sched_yield();
          spin = 0;
        }
      }
      return 0;
    }

    /**
     * @brief 读者复制后复检（多线程）
     *
     * 内存屏障把调用方的数据复制挡在复检之前，再取控制字与入口快照比对。
     * @param[in] w 入口快照控制字
     * @return true=控制字未动，复制的数据一致；false=动过，须重读
     */
    FORCE_INLINE bool reader_stable(int64 w)
    {
      // 整字屏障：弱序架构（ARM）保证复制先于复检（dmb ish）；
      // 强序架构（x86）由编译器合法消除，不付 mfence 代价
      atomic_memory_fence();
      return load() == w;
    }

    int64 word; ///< 控制字：bit0 已初始化 + bit1 在写 + bit2 脏 + bit3 待删除 + bit4-63 版本
    T data;     ///< 受保护的数据
  };

} // namespace lb_common
