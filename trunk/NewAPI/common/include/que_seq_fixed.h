#pragma once

/**
 * @file que_seq_fixed.h
 * @brief 顺序提交写定长数据项队列
 *
 * 单进程多线程读写的定长项队列：环形槽位阵 + 原子操作，搬运可 memcpy
 * 的定长元素。写者先在 wrpos 上 CAS 占位，再按占位先后顺序提交（wrcmt
 * 顺序推进，故名 que_seq_fixed）。关键结构：描述控制结构 que_comm_head
 * （读写计数/掩码/项大小）+ T 数组；元素定长整圈回落无缝，位置即槽号。
 * T 须平凡可复制（编译期强制）；共享内存另须对齐 ≤ CACHE_ALIGN_SIZE，
 * 且须自洽可解释——不得含进程私有指针/句柄（FILE*、pthread_mutex_t、
 * 线程号等），多进程（proc_flag=1/2）各挂接方须同结构定义同编译布局。
 *
 * @note 【严重】init 只允许单线程调用，不可与任何读写、reset_wrpos/
 *       reset_rdpos、close 并发
 * @note 使用细节见 docs/使用范式/队列.md
 */

#include "comm_errno.h"
#include "comm_sys.h"
#include "matomic.h"
#include "mutils.h"
#include "que_comm.h"

#include <cstring>
#include <new>
#include <sched.h>
#include <type_traits>

namespace lb_common
{

  // 内部申请版 T 数组起点 = 块首 + sizeof(que_comm_head)，须保持
  // CACHE_ALIGN_SIZE 对齐；头部字段增减时由该断言兜底
  static_assert((sizeof(que_comm_head) % CACHE_ALIGN_SIZE) == 0,
                "que_comm_head size must be multiple of CACHE_ALIGN_SIZE");

  /**
   * @brief 顺序提交写定长数据项队列操作类
   *
   * 类持三个成员：head（描述控制结构）、mask（头部掩码缓存）、pbuf
   * （T 数组指针，pbuf[pos & mask] 即第 pos 项）。
   *
   * @note T 要求见文件头：平凡可复制；共享内存另须对齐 ≤ CACHE_ALIGN_SIZE
   * @note 位置即项索引（从 1 起步，0=无效返回值）；容量为 2 的幂项数
   * @note 多线程并发读写用 *_mth 接口（写提交为顺序死等）；接口分两组：
   *       先单线程读写组，再多线程组，组内各按 写→读 排列
   * @note 未初始化误调读写接口属流程性错误，入口 assert 拦截（release
   *       零开销），可先用 is_inited() 判定；纯查询接口未挂接时安全返回
   *       0/NULL，read_start 未挂接时不改动引用值；读进程（proc_flag=2）
   *       不调写侧/读提交侧/reset_* 属使用方契约，不做运行时身份拦截
   * @note init 只允许单线程调用且不可与读写并发；close 可重入可并行，
   *       析构自动调用；拷贝构造/拷贝赋值已禁用（防双释放）
   */
  template <class T>
  class que_seq_fixed
  {

  public:
    // ==================== 单线程读写接口（队列：一读线程一写线程）====================

    /**
     * @brief 获取写入位置和数据指针（单线程模式）
     * @param[out] o_data 输出参数，返回数据指针
     * @return int64 >0表示获取的位置（项索引），0表示队列已满
     * @note 两步式写：只占格交指针，填完后须 write_cmt 提交才对读端可见
     */
    FORCE_INLINE int64 write_get(T *&o_data)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);

      int64 wr = atomic_load64(&head->wrcmt);
      if (unlikely(wr - atomic_load64(&head->rdcmt) > mask))
      {
        o_data = NULL;
        return 0;
      }
      o_data = &(pbuf[wr & mask]);
      return wr;
    }

    /**
     * @brief 提交写入操作（单线程模式）
     * @param[in] getpos 写入位置
     */
    FORCE_INLINE void write_cmt(int64 getpos)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);
      assert(getpos > 0);
      if (likely(getpos >= head->wrcmt))
        atomic_store64(&head->wrcmt, getpos + 1);
    }

    /**
     * @brief 写入数据到队列（单线程模式：裸字节拷贝并提交，一步完成）
     * @param[in] userdata 要写入的用户数据
     * @return int64 >0表示写入的位置，0表示队列已满
     */
    FORCE_INLINE int64 write(const T &userdata)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);

      int64 wr = atomic_load64(&head->wrcmt);
      if (unlikely(wr - atomic_load64(&head->rdcmt) > mask))
      {
        return 0;
      }
      // 入格：裸字节 memcpy（T 平凡可复制，编译期强制）
      memcpy(&(pbuf[wr & mask]), &userdata, sizeof(T));
      atomic_store64(&head->wrcmt, wr + 1);
      return wr;
    }

    /**
     * @brief 获取指定位置的数据指针
     * @param[in] pos 项位置（索引）
     * @return T* 数据指针
     */
    FORCE_INLINE T *get_data(int64 pos) const
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);
      assert(pos > 0);
      return &(pbuf[pos & mask]);
    }

    /**
     * @brief 获取读取位置和数据指针（单线程模式，从上次读提交位置读）
     * @param[out] o_data 输出参数，返回数据指针
     * @return int64 >0表示读取位置，0表示队列为空
     * @note 零拷贝读到的项在 rdcmt 越过本格前有效（回收前不被复写）
     */
    FORCE_INLINE int64 read_get(T *&o_data) const
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);

      int64 pos = atomic_load64(&head->rdcmt);
      if (unlikely(atomic_load64(&head->wrcmt) <= pos))
      {
        o_data = NULL;
        return 0;
      }
      o_data = &(pbuf[pos & mask]);
      return pos;
    }

    /** @brief 提交读取操作（单项：读端推进一格） */
    FORCE_INLINE void read_cmt()
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);

      atomic_fetch_add64(&head->rdcmt, 1);
    }

    /**
     * @brief 提交读取操作（多项：读端推进指定格数）
     * @param[in] num 要推进的项数
     */
    FORCE_INLINE void read_cmt(int32 num)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);

      assert(num > 0 && num < mask); // 数量类统一裁定：正数且小于容量

      atomic_fetch_add64(&head->rdcmt, num);
    }

    /** @brief 获取下一个位置（curpos+1） */
    FORCE_INLINE int64 next_pos(int64 curpos) const
    {
      assert(curpos > 0);
      return curpos + 1;
    }

    /**
     * @brief 获取下一个位置（多步长）
     * @param[in] curpos 当前位置
     * @param[in] read_num 步长（项数）
     * @return int64 下一个位置
     */
    FORCE_INLINE int64 next_pos(int64 curpos, int32 read_num) const
    {
      assert(read_num > 0 && read_num < mask && curpos > 0);
      return curpos + read_num;
    }

    /**
     * @brief 获取指定读取位置的数据指针（单线程模式；位置落后于读提交
     *        时自动对齐到读提交位置）
     * @param[out] o_data 输出参数，返回数据指针
     * @param[in] read_pos 指定的读取位置
     * @return int64 >0表示实际读取位置，0表示队列为空
     */
    FORCE_INLINE int64 read_get(T *&o_data, int64 read_pos) const
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);
      assert(read_pos > 0);
      if (unlikely(atomic_load64(&head->wrcmt) <= read_pos))
      {
        o_data = NULL;
        return 0;
      }
      int64 rc = atomic_load64(&head->rdcmt);
      if (unlikely(rc > read_pos))
      {
        read_pos = rc;
      }
      o_data = &(pbuf[read_pos & mask]);
      return read_pos;
    }

    /**
     * @brief 提交读取操作（推进到指定位置，只前进不后退）
     * @param[in] next_pos 下一个位置
     */
    FORCE_INLINE void read_cmt(int64 next_pos)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);
      assert(next_pos > 0);
      if (likely(atomic_load64(&head->rdcmt) < next_pos))
      {
        atomic_store64(&head->rdcmt, next_pos);
      }
    }

    /**
     * @brief 弹出数据并复制到输出缓冲区（单线程模式：拷出并推进读位置）
     * @param[out] o_buf 输出缓冲区（可为裸内存，memcpy 拷入）
     * @return int64 返回读取的位置，0表示队列为空
     * @note pop 系读（pop/pop_mth：先在 rdpos 抢格再按序推进 rdcmt）与
     *       read_get/read_cmt 系读不可混用——read 系直接推进 rdcmt 会越过
     *       已抢走的格子：正在拷贝的项被回收（数据撕裂）、抢格者的 rdcmt
     *       轮空卡链，并破坏 rdpos ≥ rdcmt 不变式。一个队列实例的读者
     *       要么全走 pop 系，要么全走 read 系
     */
    FORCE_INLINE int64 pop(T &o_buf)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);

      int64 pos = atomic_load64(&head->rdcmt);
      if (unlikely(atomic_load64(&head->wrcmt) <= pos))
      {
        return 0;
      }
      memcpy(&o_buf, &(pbuf[pos & mask]), sizeof(T)); // 出格：裸字节 memcpy
      atomic_store64(&head->rdcmt, pos + 1);
      return pos;
    }

    /**
     * @brief 查找并复制指定位置的数据（只读定位拷出，不动读位置）
     * @param[out] o_buf 输出缓冲区（可为裸内存，memcpy 拷入）
     * @param[in] pos 要查找的位置
     * @return int32 1表示成功，0表示失败（位置无效或已过期）
     * @note pos 须为 rdcmt ≤ pos < wrcmt 的已提交项（尚未被回收）
     */
    int32 find_copy(T &o_buf, int64 pos) const;

    // ==================== 多线程读写接口（_mth 后缀）====================

    /**
     * @brief 获取写入位置和数据指针（多线程模式：wrpos CAS 占位）
     * @param[out] o_data 输出参数，返回数据指针
     * @return int64 >0表示获取的位置（项索引），0表示队列已满
     * @note 两步式写：只占格交指针，填完后须 write_cmt_mth 提交
     */
    FORCE_INLINE int64 write_get_mth(T *&o_data)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);

      int64 wr = atomic_load64(&head->wrpos);
      do
      {
        if (unlikely(wr - atomic_load64(&head->rdcmt) > mask))
        {
          o_data = NULL;
          return 0;
        }
        if (likely(atomic_cas64_weak(&head->wrpos, &wr, wr + 1)))
        {
          o_data = &(pbuf[wr & mask]);
          return wr;
        }
      } while (1);
    }

    /**
     * @brief 提交写入操作（多线程模式：按占位先后顺序提交，忙等轮到
     *        本人 wrcmt==getpos 才 +1）
     * @param[in] getpos 写入位置
     * @note 前任写线程异常终止会使本函数永久忙等（违约，只能销毁重建）
     */
    FORCE_INLINE void write_cmt_mth(int64 getpos)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);
      assert(getpos > 0);

      int32 i = QUE_LOOP_BUSY_COUNT;
      do
      {
        int64 wr = atomic_load64(&head->wrcmt);
        if (wr == getpos)
        {
          atomic_store64(&head->wrcmt, getpos + 1);
          break;
        }
        else if (wr > getpos)
        {
          break; // 已被推进过本项（防御分支）
        }

        i--;
        if (i == 0)
        {
          i = QUE_LOOP_BUSY_COUNT / 2;
          sched_yield(); // 让出 CPU 给在填的前任写者，避免紧自旋饿死推进者
        }
      } while (1);
    }

    /**
     * @brief 写入数据到队列（多线程模式：占位、拷贝、顺序提交一步完成）
     * @param[in] userdata 要写入的用户数据
     * @return int64 >0表示写入的位置，0表示队列已满
     */
    FORCE_INLINE int64 write_mth(const T &userdata)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);

      T *tdata = NULL;
      int64 wr = write_get_mth(tdata);
      if (unlikely(wr == 0))
        return 0;
      memcpy(tdata, &userdata, sizeof(T)); // 入格：裸字节 memcpy
      write_cmt_mth(wr);
      return wr;
    }

    /**
     * @brief 提交读取操作（多线程模式：CAS 推进读位置，只前进不后退）
     * @param[in] next_pos 下一个位置
     */
    FORCE_INLINE void read_cmt_mth(int64 next_pos)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);
      assert(next_pos > 0);

      int64 pos = atomic_load64(&head->rdcmt);
      do
      {
        if (unlikely(pos >= next_pos))
        {
          break;
        }
        if (likely(atomic_cas64_weak(&head->rdcmt, &pos, next_pos)))
        {
          break;
        }
      } while (1);
    }

    /**
     * @brief 弹出数据并复制到输出缓冲区（多线程模式：rdpos CAS 抢格，
     *        拷走后按抢格顺序推进 rdcmt）
     * @param[out] o_buf 输出缓冲区（可为裸内存，memcpy 拷入）
     * @return int64 返回读取的位置，0表示队列为空
     * @note pop 系与 read 系不可混用（混用后果见 pop 注）
     * @note 抢格后线程异常终止会使 rdcmt 卡住（违约），只能 reset_rdpos
     *       收拾（其对账会跳过死抢格）
     */
    int64 pop_mth(T *o_buf);

    // ==================== 维护与查询接口 ====================

    /** @brief 是否已成功 init 且未 close（false=未初始化或已关闭） */
    FORCE_INLINE bool is_inited() const
    {
      return (NULL != head) && (atomic_load32(&head->is_init) == 1);
    }

    /** @brief 空闲项数（含多线程在途占位；未挂接时返回 0） */
    FORCE_INLINE int64 get_free() const
    {
      if (unlikely(NULL == head))
        return 0;
      int64 tcmt = atomic_load64(&head->wrcmt);
      int64 tpos = atomic_load64(&head->wrpos);
      return (mask + 1 - (tcmt > tpos ? tcmt : tpos) + atomic_load64(&head->rdcmt));
    }

    /** @brief 已使用项数（含占位未提交的在途项；未挂接时返回 0） */
    FORCE_INLINE int64 get_used() const
    {
      if (unlikely(NULL == head))
        return 0;
      int64 tcmt = atomic_load64(&head->wrcmt);
      int64 tpos = atomic_load64(&head->wrpos);
      return ((tcmt > tpos ? tcmt : tpos) - atomic_load64(&head->rdcmt));
    }

    /** @brief 写提交计数（项索引；未挂接时返回 0） */
    FORCE_INLINE int64 get_write_pos() const
    {
      if (unlikely(NULL == head))
        return 0;
      return atomic_load64(&head->wrcmt);
    }

    /** @brief 读提交计数（项索引；未挂接时返回 0） */
    FORCE_INLINE int64 get_read_pos() const
    {
      if (unlikely(NULL == head))
        return 0;
      return atomic_load64(&head->rdcmt);
    }

    /** @brief 容量项数（未挂接时返回 0） */
    FORCE_INLINE int64 get_size() const
    {
      if (unlikely(NULL == head))
        return 0;
      return (mask + 1);
    }

    /** @brief 头部随队携带的 48 字节用户数据区（共享内存版各挂接方共见；未挂接时返回 NULL） */
    FORCE_INLINE char *get_user_data() const
    {
      if (unlikely(NULL == head))
        return NULL;
      return head->userdata;
    }

    /**
     * @brief 读起始定位（读者初始化后动态加入队列读时调用）
     * @param[in,out] read_pos 传入上次读位置，带回定位后的起始读位置
     *            （未挂接时不改动本值）
     * @param[in] is_continue 0=从当前写提交位置开始追新，1=继续上次读位置
     */
    void read_start(int64 &read_pos, int32 is_continue) const;

    /**
     * @brief 重置队列写位置（读写都不使用方可调用）
     * @param[in] is_continue 0=完全重置，1=继续模式
     * @param[in] proc_flag 0=单进程；非 0=多进程场景——写侧归 1 会作废
     *            跨进程读者的位置基线（计数窗口为负直至读者重挂），
     *            is_continue 一律按 1 处理
     * @note 完全重置（仅单进程模式可用）：写侧计数归 1，已写内容全部
     *       作废（数据字节不动，靠位置作废）；继续：保住已提交内容，
     *       wrpos 拉回 wrcmt 清掉死占位
     */
    void reset_wrpos(int32 is_continue, int32 proc_flag);

    /**
     * @brief 重置队列读位置（先钳位再对账；读写都不使用方可调用）
     * @param[in] is_continue 0=完全重置（未读内容作废，对齐到写提交），
     *            1=继续模式（rdpos/rdcmt 按较大值对齐，跳过死抢格）
     */
    void reset_rdpos(int32 is_continue);

    // ==================== 控制管理接口（生命周期）====================

    /**
     * @brief 计算内部申请版所需的槽位阵大小（项数按 2 的幂向上取整）
     * @param[in] item_num 期望的容量项数
     * @return int64 槽位阵字节数（容量项数×sizeof(T)）；共享内存版头部
     *         另需 sizeof(que_comm_head) 字节
     */
    static int64 need_buf_size(int64 item_num);

    /**
     * @brief 初始化队列（内部自动申请内存：头部与 T 数组一次申请成连续
     *        一块，T 数组整体 memset 清零——裸内存清零不构造）
     * @param[in] item_num 期望容量项数（按 2 的幂向上取整定容）
     * @return int32 0=成功；LBERR_ARGV_WRONG=参数非法；
     *         LBERR_MEM_ALLOC_FAIL=内存申请失败
     * @note 已初始化时静默返回 0，重复 init 须先 close()
     * @note 【严重】只允许单线程调用，且不可与任何读写、reset_*、close 并发
     */
    int32 init(int64 item_num);

    /**
     * @brief 初始化队列（共享内存：外部传入头部与 T 数组缓冲区）。头部
     *        is_init 未置位视为全新内存：完整重建头部并把 T 数组清零，
     *        is_init 最后置 1；置位视为已有队列：不重建结构、不清数据
     *        （维持崩溃前的字节状态），对账通过后按身份收拾位置计数器
     * @param[in] mem_head 共享内存中的队列头部（按 alignof(que_comm_head)
     *            对齐）
     * @param[in] mem_que 共享内存中的 T 数组起点（按 alignof(T) 对齐即可，
     *            不必缓存行对齐；起点达标则每项达标）
     * @param[in] que_size 队列缓冲区大小（字节，只校验装得下取整容量，
     *            可给大；首用记入头部 mem_size，此后挂接须传同一供给值）
     * @param[in] design_num 设计容量项数（容量即 design_num 按 2 的幂
     *            向上取整定容，不从内存大小反算；已有队列时取整结果
     *            须与初建容量一致）
     * @param[in] is_continue 恢复模式：0=完全重置（写侧计数归 1，已写
     *            内容全部作废——仅 proc_flag=0 单进程挂接生效），1=继续
     *            （保已提交内容，收拾死占位）；proc_flag=2 不使用
     * @param[in] proc_flag 进程模式：0=单进程读写（默认）；1=多进程读
     *            场景的单写进程（恢复时只收拾写侧）；2=读进程（只等写
     *            进程把头部立起，约 10 秒超时）
     * @return int32 0=成功；LBERR_ARGV_WRONG=指针为空/未对齐/design_num
     *         非法/缓冲装不下取整容量/proc_flag 非法/对齐超限/写侧身份
     *         挂接参数与初建不一致；LBERR_OBJ_STATE_LIMIT=读进程等待
     *         初始化超时；LBERR_NOT_SUPPORT=读进程挂接参数与初建不一致
     * @note 已初始化时静默返回 0，重复 init 须先 close()；init 失败后
     *       head/pbuf 已解绑，可直接重试
     * @note 【严重】只允许单线程调用，且不可与任何读写、reset_*、close
     *       并发；多个进程挂接同一队列时，各进程的 init 也必须互相错开
     */
    int32 init(que_comm_head *mem_head, void *mem_que, int64 que_size,
               int32 design_num, int32 is_continue, int32 proc_flag = 0);

    /**
     * @brief 关闭队列并释放资源：内部申请版整块释放（裸 free，不跑析构
     *        ——从未构造）；共享内存版只解绑本实例指针，头部与数据原样
     *        留给其他挂接方
     * @note 可重入可并行（head 指针 CAS 抢清理权，仅一方执行解绑与释放），
     *       但仍须保证调用时已无其他线程在使用队列
     * @note 析构函数自动调用
     */
    void close();

    /** @brief 构造函数，全部控制量复位到未初始化（head/pbuf 置空） */
    que_seq_fixed() : head(NULL), mask(0), pbuf(NULL) {}

    /** @brief 析构函数，自动调用 close() */
    ~que_seq_fixed() { close(); }

    /** @brief 禁用拷贝构造函数 */
    que_seq_fixed(const que_seq_fixed &) = delete;
    /** @brief 禁用拷贝赋值操作符 */
    que_seq_fixed &operator=(const que_seq_fixed &) = delete;

  protected:
    que_comm_head *head; ///< 队列的描述控制结构（读写计数/掩码/项大小等）
    int64 mask;          ///< 头部掩码的缓存（容量项数-1，init 后不变）：热路径读本成员，不碰头部争用缓存行
    T *pbuf;             ///< T 数组指针（pbuf[pos & mask] 即第 pos 项；搬运为裸字节 memcpy）

    // T 须平凡可复制：整项按裸字节 memcpy 搬运，可整体进共享内存（编译期强制）
    static_assert(std::is_trivially_copyable<T>::value,
                  "que_seq_fixed requires trivially copyable T");

    // 堆模式对齐基数：max(CACHE_ALIGN_SIZE, alignof(T))——过对齐类型不封顶
    static constexpr int32 T_ALIGN =
        ((int32)alignof(T) > (int32)CACHE_ALIGN_SIZE ? (int32)alignof(T) : (int32)CACHE_ALIGN_SIZE);

    /**
     * @brief 头部整体清零后设置基础参数（读写位置、掩码、iterm_size；
     *        仅全新内存路径调用，恢复路径不走此函数；is_inshm/is_init
     *        由各 init 调用方收尾设置）
     * @param[in] tnum 容量项数（2 的幂）
     * @param[in] mem_size 缓冲供给值（字节，记入头部 mem_size——挂接
     *            对账按供给值精确互核）
     */
    void init_set(int64 tnum, int64 mem_size);

    /**
     * @brief 挂接参数对账：头部登记的缓冲供给值（mem_size）、容量项数
     *        （mask+1）、每项大小（iterm_size）、对齐值（align_n）与本次
     *        挂接输入逐项比对——mem_size 精确比对（两次输入一致性：换了
     *        大小的缓冲即便装得下也拒）。任一不符说明挂接参数与初建参数
     *        不一致（典型：元素类型不同的两个队列错挂同一块共享内存），
     *        报错拒绝。仅在 head 已指向待查头部时调用
     * @param[in] tnum 期望的容量项数（2 的幂，design_num 取整）
     * @param[in] que_size 本次挂接传入的缓冲大小（字节）
     * @return bool true=四项全部一致；false=任一不符
     */
    bool check_head(int64 tnum, int64 que_size) const;
  };

  // ---- que_seq_fixed 类外定义（复杂实现，头文件内供各翻译单元实例化）----

  template <class T>
  int32 que_seq_fixed<T>::find_copy(T &o_buf, int64 pos) const
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    assert(pos > 0);
    if (unlikely(pos >= atomic_load64(&head->wrcmt) || pos < atomic_load64(&head->rdcmt)))
    {
      return 0;
    }

    memcpy(&o_buf, &(pbuf[pos & mask]), sizeof(T));

    if (likely(pos >= atomic_load64(&head->rdcmt)))
    {
      return 1;
    }
    return 0;
  }

  template <class T>
  int64 que_seq_fixed<T>::pop_mth(T *o_buf)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);

    int64 rd = atomic_load64(&head->rdpos);
    do
    {
      if (unlikely(atomic_load64(&head->wrcmt) <= rd))
      {
        return 0;
      }
      if (likely(atomic_cas64_weak(&head->rdpos, &rd, rd + 1)))
      {
        break;
      }
    } while (1);

    memcpy(o_buf, &(pbuf[rd & mask]), sizeof(T)); // 出格：裸字节 memcpy

    // 按抢格顺序推进 rdcmt
    int32 i = QUE_LOOP_BUSY_COUNT;
    do
    {
      int64 pos = atomic_load64(&head->rdcmt);
      if (pos == rd)
      {
        atomic_store64(&head->rdcmt, rd + 1);
        break;
      }
      else if (pos > rd)
      {
        break;
      }

      i--;
      if (i == 0)
      {
        // rdcmt 的推进者是同一 pop_mth 路径上的前一个读者（用户线程），
        // 紧自旋会饿死它——让出 CPU
        i = QUE_LOOP_BUSY_COUNT / 2;
        sched_yield();
      }
    } while (1);

    return rd;
  }

  template <class T>
  void que_seq_fixed<T>::read_start(int64 &read_pos, int32 is_continue) const
  {
    if (unlikely(NULL == head))
      return;
    if (is_continue == 0)
    {
      read_pos = atomic_load64(&head->wrcmt);
    }
    else
    {
      int64 tc = atomic_load64(&head->rdcmt);
      if (read_pos < tc)
        read_pos = tc;
    }
  }

  template <class T>
  void que_seq_fixed<T>::reset_wrpos(int32 is_continue, int32 proc_flag)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    if (atomic_load64(&head->wrcmt) < 1)
      atomic_store64(&head->wrcmt, 1);

    // 拉回 wrpos 清掉死占位。数据字节不动——故障恢复只收拾计数器
    if (is_continue == 0 && proc_flag == 0)
    {
      // 完全重置（仅单进程模式）：写侧计数归 1
      atomic_store64(&head->wrcmt, 1);
      atomic_store64(&head->wrpos, 1);
    }
    else
    {
      // 继续或多进程场景：保住写提交，只拉回 wrpos
      atomic_store64(&head->wrpos, atomic_load64(&head->wrcmt));
    }
  }

  template <class T>
  void que_seq_fixed<T>::reset_rdpos(int32 is_continue)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    if (atomic_load64(&head->rdcmt) < 1)
      atomic_store64(&head->rdcmt, 1);
    if (atomic_load64(&head->rdpos) < 1)
      atomic_store64(&head->rdpos, 1);

    int64 tw = atomic_load64(&head->wrcmt);
    if (atomic_load64(&head->rdcmt) > tw)
    {
      atomic_store64(&head->rdcmt, tw);
    }
    if (atomic_load64(&head->rdpos) > tw)
    {
      atomic_store64(&head->rdpos, tw);
    }
    if (is_continue == 0)
    {
      // 完全重置丢弃未读内容 [rdcmt, wrcmt)：只推位置，数据字节不动
      atomic_store64(&head->rdcmt, tw);
      atomic_store64(&head->rdpos, tw);
    }
    else
    {
      // 继续模式：rdpos/rdcmt 对账（pop_mth 抢格在途的收拾），按较大值对齐
      int64 tr = atomic_load64(&head->rdcmt);
      int64 trp = atomic_load64(&head->rdpos);
      if (trp < tr)
        atomic_store64(&head->rdpos, tr);
      else
      {
        // rdcmt 前推到 rdpos：越过的死抢格跳过（对账）
        atomic_store64(&head->rdcmt, trp);
      }
    }
  }

  template <class T>
  int64 que_seq_fixed<T>::need_buf_size(int64 item_num)
  {
    int32 tn = comm_utils::calc_power(item_num);
    int64 tnum = (1L << tn);
    return tnum * (int64)sizeof(T);
  }

  template <class T>
  int32 que_seq_fixed<T>::init(int64 item_num)
  {
    if (unlikely(item_num <= 0))
      return LBERR_ARGV_WRONG;
    if (unlikely(NULL != head))
      return 0; // 已初始化静默成功，重复 init 须先 close()

    int32 tn = comm_utils::calc_power(item_num);
    int64 tnum = (1L << tn);
    // 头部与 T 数组一次申请成连续一块，整块与数组起点均按 T_ALIGN 对齐
    int64 hdr_off = ALIGN_UP((int64)sizeof(que_comm_head), (int64)T_ALIGN);
    char *tmem = (char *)(comm_utils::aligned_malloc((size_t)(hdr_off + tnum * sizeof(T)),
                                                     (size_t)T_ALIGN));
    if (unlikely(NULL == tmem))
    {
      return LBERR_MEM_ALLOC_FAIL;
    }

    head = (que_comm_head *)tmem;
    pbuf = (T *)(tmem + hdr_off);
    init_set(tnum, tnum * (int64)sizeof(T)); // 内部申请：自申请槽位阵，供给值恰为需值
    // T 数组清零：裸内存 memset 不构造，零字节即"空槽"初始态
    std::memset(pbuf, 0, (size_t)(tnum * sizeof(T)));
    atomic_store32(&head->is_inshm, 0);
    atomic_store32(&head->is_init, 1); // 头部备好后最后置位
    return 0;
  }

  template <class T>
  int32 que_seq_fixed<T>::init(que_comm_head *mem_head, void *mem_que, int64 que_size,
                               int32 design_num, int32 is_continue, int32 proc_flag)
  {
    if (unlikely(NULL == mem_head || NULL == mem_que))
      return LBERR_ARGV_WRONG;
    if (unlikely(design_num <= 0))
      return LBERR_ARGV_WRONG; // 容量即 design_num（取整定容），防零/负容量立头
    if (unlikely(proc_flag < 0 || proc_flag > 2))
      return LBERR_ARGV_WRONG; // 进程模式仅 0=单进程读写 1=单写进程 2=读进程
    if (unlikely(NULL != head))
      return 0; // 已初始化静默成功，重复 init 须先 close()
    // 共享内存对齐契约：数据项对齐不得超过 CACHE_ALIGN_SIZE（更大的对齐兑现不了）
    if (unlikely((int64)alignof(T) > (int64)CACHE_ALIGN_SIZE))
      return LBERR_ARGV_WRONG;
    // 头部 int64 计数器做原子访问，头部错位会踩坏原子操作
    if (unlikely(((uint64)mem_head & (uint64)(alignof(que_comm_head) - 1)) != 0))
      return LBERR_ARGV_WRONG;
    // T 数组起点按 alignof(T) 校验（不必行对齐）：起点达标则每项天然达标
    if (unlikely(((uint64)mem_que & (uint64)(alignof(T) - 1)) != 0))
      return LBERR_ARGV_WRONG;

    // 容量=design_num 按 2 的幂向上取整（不从内存大小反算），que_size 只校验装得下
    int32 tn = comm_utils::calc_power(design_num);
    int64 tnum = (1L << tn);
    if (unlikely(que_size < tnum * (int64)sizeof(T)))
      return LBERR_ARGV_WRONG; // 缓冲装不下取整后的设计容量

    head = mem_head;
    pbuf = static_cast<T *>(mem_que);
    // 订阅发布模型不做运行时身份拦截：读进程（proc_flag=2）不调写侧/
    // 读提交侧/reset_* 属使用方契约

    if (proc_flag != 2)
    {
      if (likely(atomic_load32(&head->is_init) == 1))
      {
        // 已有队列：不重建结构、不清数据（维持崩溃前的字节状态）；挂接
        // 参数须与初建一致（逐项对账）——元素类型不同的队列错挂会静默错位
        if (unlikely(!check_head(tnum, que_size)))
        {
          // 失败必须解绑指针：否则下次 init 被"已初始化静默返回 0"闸门挡住，半挂接假成功
          head = NULL;
          pbuf = NULL;
          return LBERR_ARGV_WRONG;
        }
        mask = head->mask;
        head->wlock = 0;
        // 完全重置仅单进程挂接可用；多进程场景 reset_wrpos 内一律按继续处理
        reset_wrpos(is_continue, proc_flag);
        if (proc_flag == 0)
        {
          // 单进程读写身份：读侧一并收拾；多进程读位置归读方，不动
          reset_rdpos(is_continue);
        }
        return 0;
      }

      // 全新共享内存（含上次初始化中途崩溃的残留）：重建头部并清零，is_init 最后置位
      init_set(tnum, que_size); // mem_size 记本次缓冲供给值（可给大）
      // shm 全新内存清零：T 平凡可复制（编译期强制），裸字节清零合法
      std::memset(pbuf, 0, (size_t)(tnum * sizeof(T)));
      atomic_store32(&head->is_inshm, 1);
      atomic_store32(&head->is_init, 1);
    }
    else
    {
      // 读进程身份：不碰任何位置计数器，只等写进程把头部立起（约 10 秒超时）
      int32 trytimes = 5000;
      while (atomic_load32(&head->is_init) != 1 && trytimes > 0)
      {
        comm_utils::sleep_ms(2);
        trytimes--;
      }
      if (unlikely(atomic_load32(&head->is_init) != 1))
      {
        // 失败同样必须解绑指针（同上半挂接状态的缘故）
        head = NULL;
        pbuf = NULL;
        return LBERR_OBJ_STATE_LIMIT;
      }
      // 头已立起：挂接参数须与初建一致（逐项对账）
      if (unlikely(!check_head(tnum, que_size)))
      {
        head = NULL;
        pbuf = NULL;
        return LBERR_NOT_SUPPORT;
      }
      mask = head->mask;
    }

    return 0;
  }

  template <class T>
  void que_seq_fixed<T>::close()
  {
    que_comm_head *th = atomic_load_ptr(&head);
    if (unlikely(NULL == th))
      return; // 可重入：已关闭直接返回

    // 可并行：CAS 抢独占清理权，仅一方完成解绑与释放，其余直接返回
    if (likely(atomic_cas_ptr(&head, &th, (que_comm_head *)NULL)))
    {
      if (atomic_load32(&th->is_inshm) == 0)
      {
        atomic_store_ptr(&pbuf, (T *)NULL);
        mask = 0;
        // 头部与 T 数组同块连续分配，一次释放整块（无析构收尾）
        comm_utils::aligned_free((void *)th);
      }
      else
      {
        atomic_store_ptr(&pbuf, (T *)NULL);
        mask = 0;
      }
      // 共享内存版：只解绑本实例，共享头部与数据原样留给其他挂接方
    }
  }

  template <class T>
  void que_seq_fixed<T>::init_set(int64 tnum, int64 mem_size)
  {
    // 全零基底：头部一次清零（roundend 本队列不用——fixed 等步长整圈回落无缝）
    std::memset(head, 0, sizeof(que_comm_head));
    atomic_store64(&head->wrcmt, 1);
    atomic_store64(&head->wrpos, 1);
    atomic_store64(&head->rdcmt, 1);
    atomic_store64(&head->rdpos, 1);
    atomic_store64(&head->mask, tnum - 1);
    head->iterm_size = (int32)sizeof(T);
    head->align_n = (int32)alignof(T);
    head->wlock = 0;
    head->mem_size = mem_size; // 记缓冲供给值（挂接按供给值精确互核）
    mask = tnum - 1;
  }

  template <class T>
  bool que_seq_fixed<T>::check_head(int64 tnum, int64 que_size) const
  {
    if (unlikely(head->mem_size != que_size ||
                 head->mask + 1 != tnum ||
                 head->iterm_size != (int32)sizeof(T) ||
                 head->align_n != (int32)alignof(T)))
      return false;
    return true;
  }

} // namespace lb_common
