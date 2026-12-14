#pragma once

/**
 * @file que_seq_buf.h
 * @brief 顺序提交变长数据队列模块（由 que_mth_buf 更名重构）
 *
 * 单进程内多线程并发读写的变长数据队列：环形缓冲区 + 原子操作，搬运
 * 可 memcpy 的变长元素。多线程写者先在写位置上原子占位（wrpos CAS），
 * 随后按占位先后顺序提交（wrcmt 顺序推进），读端只看到按顺序提交完整
 * 的元素——写是"顺序提交"的，故名 que_seq_buf。
 *
 * 现实对象：一条环形字节传送带——单进程内多条线程共用的货道，写端把
 * 可 memcpy 的变长货件按对齐字节摆上传送带，读端按提交顺序取货。
 *
 * 场景归属（本次基础库数据结构重构的五种场景）：
 *   1. 单进程单线程 + 内部申请（new/malloc 路径）：init(que_size)
 *   2. 单进程单线程 + 共享内存：init(mem_head, mem_que, que_size,
 *      design_size, ...)
 *   3. 单进程多线程 + 内部申请：同 1，用 *_mth 接口
 *   4. 单进程多线程 + 共享内存：同 2，用 *_mth 接口
 *   5. 单进程多线程写 + 多进程多线程读 + 共享内存：可用，按 proc_flag
 *      分身份挂接——单写进程传 1（恢复时只收拾写侧，顺带清死占位），
 *      读进程传 2（只等头部就位，不碰任何位置计数器）。功能取舍：写侧
 *      限单进程（写者死占位无跨进程崩溃检测，多进程写已在本组队列重构
 *      中整体裁剪）；读侧 rdcmt 是全队一条消费水位线（轮询消费/分工
 *      消费，非每读者独立游标的广播；多读者安全推进配方——各读者独立
 *      游标、第三方遍历取最小值提交，见 read_cmt_mth 注）；不登记
 *      写进程 pid（que_comm_head
 *      无此字段），需判写者存活由使用方经 get_user_data() 自理
 *
 * 内存结构：内部描述控制结构 que_comm_head（读写计数、掩码、对齐值、
 * is_inshm/is_init 标志）+ 操作类（持 head/mask/pbuf 三个成员；mask 为
 * 头部掩码的进程内缓存，init 后不变——掩码与 wrcmt/wrpos 同处头部
 * 一条 64 字节缓存行，写侧并发时该行在核间弹跳，热路径读缓存不碰
 * 争用行）。
 * 内部申请版头与缓冲一次申请成连续一块 [que_comm_head | 环形缓冲]；
 * 共享内存版头部与缓冲由外部布局（头部首址按 alignof(que_comm_head)、
 * 缓冲起点按 align_byte 对齐——段/元素对齐的语义前提，不必缓存行
 * 对齐；缓冲须装得下取整容量，可给大，首用记入 mem_size 供挂接精确
 * 互核）。首次 init 立起头部并把 is_init 最后置 1；再挂接时 is_init
 * 已置位即走恢复路径（按 is_continue 参照 reset_wrpos/reset_rdpos
 * 收拾位置），不重建结构；挂接参数（缓冲供给值/掩码/对齐）与初建
 * 不一致时报错拒绝挂接。容量（字节）：内外两版同口径——都按设计
 * 容量取 2 的幂向上取整；共享内存版容量即 design_size（不从内存
 * 大小反算），que_size 只校验装得下取整容量。
 *
 * 主要特性与约定（沿袭原 que_mth_buf）：
 * - 变长元素不存数据长度：写入者保证每次写入完整，读者须自备长度知识
 *   并提交匹配的长度；因读者未知长度，不支持多读的 Pop 读
 * - 队列容量按 2 的幂向上取整（need_buf_size），实际容量可能大于传入值
 * - 单线程接口（write/write_get/write_cmt/read_get/read_cmt）与多线程
 *   接口（*_mth：CAS+忙等）分开提供
 * - 读写接口按固定配对使用，不可交叉混配（错配会错账或写侧假死）：
 *   写侧三选一——write 一步式；write_get + write_cmt 两步式（getpos
 *   用 write_get 返回值，len 与之逐条一致）；write_get_mth +
 *   write_cmt_mth 多线程两步式（参数规则同前）
 *   读侧两选一——read_get(单参) + read_cmt(len) 长度式（len 必须
 *   等于该条写入时的 len，逐读逐提交，一条一清）；
 *   read_get(read_pos) + read_cmt(next_pos) 位置式（下一位置用
 *   next_pos 计算）。位置式读不可改用 read_cmt(len) 长度式提交：
 *   read_pos 已被 read_get 跳缝对齐而 rdcmt 停在缝边，长度式提交
 *   跨缝不推进缝宽，每圈漏记一段，写侧渐进假死
 *
 * 严重警告：init（两个重载都是）只允许单线程调用，且不可与任何读写、
 * reset_wrpos/reset_rdpos、close 并发！init 会 memset 重建或恢复性改写
 * 全部位置计数器，并发调用直接导致数据错位与静默损坏。close 可重入可
 * 并行（多线程同时 close 安全，仅一方执行释放），但仍须保证调用时已
 * 无其他线程在使用队列。
 */

#include "comm_sys.h"
#include "matomic.h"
#include "que_comm.h"

#include <cassert>

namespace lb_common
{

  // 内部申请版缓冲起点 = 块首 + sizeof(que_comm_head)，须保持
  // CACHE_ALIGN_SIZE 对齐；头部字段增减时由该断言兜底
  static_assert((sizeof(que_comm_head) % CACHE_ALIGN_SIZE) == 0,
                "que_comm_head size must be multiple of CACHE_ALIGN_SIZE");

  /**
   * @brief 顺序提交变长数据队列操作类（原 que_mth_buf）
   *
   * 现实对象：一条环形字节传送带——单进程内多条线程共用的货道。写端把
   * 可 memcpy 的变长货件按 align_byte 对齐摆上传送带；多线程写时先原子
   * 占位再按占位先后顺序提交，读端只看到按顺序提交完整的货件。
   *
   * 类本身只持三个成员：head（描述控制结构，读写计数/掩码/对齐值/
   * is_inshm/is_init 都在它里面，掩码真相在头部、挂接对账用）、mask
   * （头部掩码的进程内缓存，init 后不变，热路径免读争用行）与 pbuf
   * （环形缓冲区）。内部申请版
   * [head|缓冲] 一次申请；共享内存版两者由外部传入。跨进程写与崩溃
   * 检测不做（多进程写已整体裁剪，写者存活检测由读方按头部
   * 自行处理——单写多读场景按 proc_flag 分身份挂接，见文件头
   * 场景 5 的功能取舍）。
   *
   * @note 队列容量建议为 2 的幂（非 2 幂经 calc_power 安全向上取整，实际容量变大）
   * @note 支持多线程并发写入/读取（*_mth 接口）
   * @note 支持内存对齐以提高性能（align_byte：8 到 CACHE_ALIGN_SIZE
   *       之间的 2 的幂——位置计数器从 CACHE_ALIGN_SIZE 起步，更大的
   *       对齐值兑现不了，越界 init 报参数错误）
   * @note 不存储数据长度：写入者保证数据完整性，读者须知道数据长度并提交匹配的长度
   * @note 接口声明分两组：先单线程读写组，再多线程组（_mth 后缀），
   *       两组内各按 写→读 排列，不混放
   * @note init 全族只允许单线程调用且不可与读写并发（见各 init 的严重
   *       警告）；close 可重入可并行，析构函数自动调用 close；拷贝
   *       构造/拷贝赋值已禁用（防双释放）
   * @note 读写操作接口要求初始化后方可使用（流程性前提）：未初始化
   *       误调属流程性错误，由接口入口 assert 拦截（release 构建零开销，
   *       由使用方契约保证），运行前可用 is_inited() 判定；队列是订阅
   *       发布模型，使用方按自身身份调用接口——读进程（proc_flag=2）
   *       不调写侧/读提交侧/reset_* 属使用方契约，不做运行时身份拦截；
   *       纯查询接口（get_free/get_used/get_write_pos/get_read_pos/
   *       get_size/get_user_data）未挂接时
   *       安全返回 0/NULL；read_start 未挂接时不改动引用值（next_pos 读
   *       头部对齐值并带位置/长度断言，按操作接口走 assert）
   */
  class que_seq_buf
  {
  public:
    /**
     * @brief 获取指定位置的数据指针
     *
     * 现实操作：把传送带上指定位置货件的摆放指针交给调用方。
     *
     * @param[in] pos 数据位置
     * @return char* 数据指针
     */
    FORCE_INLINE char *get_data(int64 pos) const
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1); // 未初始化属流程性错误，见 is_inited
      assert(pos > 0);
      return (pbuf + (pos & mask));
    }

    /**
     * @brief 获取写入位置和数据指针（单线程模式）
     *
     * 现实操作：在传送带写端按长度占一段空位，把摆放指针交给调用方。
     * 支持变长数据。
     *
     * @param[out] o_data 输出参数，返回数据指针
     * @param[in] len 要写入的数据长度
     * @return int64 >0表示获取的位置；0表示队列已满；<0为错误码（LBERR_ARGV_WRONG=长度非法或装不进环）
     * @note 仅适用于单线程写入场景
     * @note 两步写第一步，第二步必须 write_cmt(getpos, len) 逐对提交：
     *       getpos 用本函数返回值，len 与本函数一致（同一条货）
     */
    int64 write_get(char *&o_data, int32 len);

    /**
     * @brief 提交写入操作（单线程模式）
     *
     * 现实操作：把占下的空位按长度正式提交，货件对读端可见。
     *
     * @param[in] getpos 写入位置（write_get 的返回值）
     * @param[in] len 写入的数据长度（与 write_get 的 len 逐条一致）
     * @note 仅适用于单线程写入场景；只与 write_get 配对使用，逐占逐提
     */
    FORCE_INLINE void write_cmt(int64 getpos, int32 len)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1); // 未初始化属流程性错误，见 is_inited
      assert(len > 0 && len < mask && getpos > 0);                // len=0 禁止：零长提交不推进 wrcmt，mth 路径会让顺序提交链断链死等

      if (unlikely((getpos & mask) == 0))
      {
        atomic_store64(&head->roundend, atomic_load64(&head->wrcmt));
      }
      atomic_store64(&head->wrcmt, getpos + ALIGN_UP(len, head->align_n));
    }

    /**
     * @brief 写入数据到队列（单线程模式）
     *
     * 现实操作：把一段字节当作货件拷贝摆上传送带并提交。支持变长数据。
     *
     * @param[in] userdata 要写入的用户数据
     * @param[in] len 数据长度
     * @return int64 >0表示写入的位置；0表示队列已满；<0为错误码（LBERR_ARGV_WRONG=长度非法或装不进环）
     * @note 仅适用于单线程写入场景
     */
    int64 write(const char *userdata, int32 len);

    /**
     * @brief 获取读取位置和数据指针（从上次读提交位置读）
     *
     * 现实操作：从上次读提交的位置取下一件货的指针；读位置停在缝边
     * （回绕空洞）时自动把读提交位置推过缝、从环首取货。
     *
     * @param[out] o_data 输出参数，返回数据指针
     * @return int64 >0表示读取位置，0表示队列为空
     * @note 长度式读第一步：第二步必须 read_cmt(len)（len=该条写入时的
     *       len），逐读逐提交，一条一清（本队列无段头，长度由读写双方
     *       按约定对齐）
     */
    int64 read_get(char *&o_data);

    /**
     * @brief 提交读取操作（指定长度）
     *
     * 现实操作：读端按长度提交，释放传送带上的占位。
     *
     * @param[in] len 要增加的长度——必须等于本条写入时的 len，逐读
     *            逐提交（每读一条提交一条，一条一清）
     * @note 只与单参 read_get(o_data) 配对使用
     * @note 不可与 read_get(o_data, read_pos) 位置式读配对：位置式读的
     *       read_pos 已被 read_get 跳缝对齐，而 rdcmt 还停在缝边，长度
     *       式提交跨缝不推进缝宽——每圈漏记一段缝，写侧渐进假死。位置
     *       式读的提交用 read_cmt(next_pos)
     */
    FORCE_INLINE void read_cmt(int32 len)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1); // 未初始化属流程性错误，见 is_inited
      assert(len > 0 && len < mask);                              // 长度类统一裁定：正数且小于容量
      atomic_fetch_add64(&head->rdcmt, ALIGN_UP(len, head->align_n));
    }

    /**
     * @brief 获取下一个位置
     *
     * 现实操作：算出当前货件按对齐推进后的下一件位置。
     *
     * @param[in] curpos 当前位置
     * @param[in] read_len 读取长度
     * @return int64 下一个位置（未挂接时返回 0）
     */
    FORCE_INLINE int64 next_pos(int64 curpos, int32 read_len) const
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);
      assert(read_len > 0 && read_len < mask && curpos > 0); // 长度类统一裁定：正数且小于容量
      return curpos + ALIGN_UP(read_len, head->align_n);
    }

    /**
     * @brief 获取指定读取位置的数据指针
     *
     * 现实操作：从指定位置取货件指针；指定位置落后于读提交位置时自动
     * 对齐到读提交位置。
     *
     * @param[out] o_data 输出参数，返回数据指针
     * @param[in] read_pos 指定的读取位置（上次 read_get 返回值起步，
     *            之后用 next_pos 推进）
     * @return int64 >0表示实际读取位置，0表示队列为空
     * @note 位置式读：提交必须用位置式 read_cmt(next_pos)（下一位置用
     *       next_pos 计算），不可用 read_cmt(len) 长度式提交（跨缝漏
     *       缝宽，见 read_cmt(int32) 注）
     */
    int64 read_get(char *&o_data, int64 read_pos);

    /**
     * @brief 提交读取操作（指定位置）
     *
     * 现实操作：读端把位置推进到指定处（只前进不后退）。
     *
     * @param[in] next_pos 下一个位置（read_get 返回位置经 next_pos 折算）
     * @note 只与 read_get(o_data, read_pos) 位置式读配对使用
     */
    FORCE_INLINE void read_cmt(int64 next_pos)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1); // 未初始化属流程性错误，见 is_inited
      assert(next_pos > 0);

      if (likely(atomic_load64(&head->rdcmt) < next_pos))
      {
        atomic_store64(&head->rdcmt, next_pos);
      }
    }

    /**
     * @brief 获取写入位置和数据指针（多线程模式）
     *
     * 现实操作：多线程并发在传送带写端原子占位（wrpos CAS），把摆放
     * 指针交给调用方。
     *
     * @param[out] o_data 输出参数，返回数据指针
     * @param[in] len 要写入的数据长度
     * @return int64 >0表示获取的位置；0表示队列已满；<0为错误码（LBERR_ARGV_WRONG=长度非法或装不进环）
     * @note 适用于多线程并发写入场景
     * @note 两步写第一步（多线程）：第二步必须 write_cmt_mth(getpos,
     *       len) 逐对提交——getpos 用本函数返回值，len 与本函数一致
     */
    int64 write_get_mth(char *&o_data, int32 len);

    /**
     * @brief 提交写入操作（多线程模式）
     *
     * 现实操作：多线程写者按占位先后顺序提交——忙等前任提交完成后才
     * 推进写提交计数。
     *
     * @param[in] getpos 写入位置（write_get_mth 的返回值）
     * @param[in] len 写入的数据长度（与 write_get_mth 的 len 逐条一致）
     * @note 适用于多线程并发写入场景；只与 write_get_mth 配对使用，逐占逐提
     */
    void write_cmt_mth(int64 getpos, int32 len);

    /**
     * @brief 写入数据到队列（多线程模式）
     *
     * 现实操作：多线程并发把一段字节拷贝摆上传送带并按序提交。
     *
     * @param[in] userdata 要写入的用户数据
     * @param[in] len 数据长度
     * @return int64 >0表示写入的位置；0表示队列已满；<0为错误码（LBERR_ARGV_WRONG=长度非法或装不进环）
     * @note 适用于多线程并发写入场景
     */
    int64 write_mth(const char *userdata, int32 len);

    /**
     * @brief 提交读取操作（指定位置，多线程模式）
     *
     * 现实操作：多线程读端并发推进读位置（CAS，只前进不后退）。
     *
     * @param[in] next_pos 下一个位置
     * @note 适用于多线程并发读取场景
     * @note 多读者安全配方：每读者持独立游标（read_get(o_data, read_pos)
     *       位置式读 + next_pos 推进），各自发布游标；提交不归读者各自为
     *       政——由一方（常为独立协调线程）遍历全部读者游标取最小值调
     *       本接口（只前进语义天然适配单调推进）。水位线因此永不越过
     *       任一在读读者的当前件，写者复用格子的前提（水位线推过该件
     *       末尾）不成立，在读格子不会被覆写。分工消费若由赢家抢到即提
     *       （抢号与放行合一，空间回收最快），输家让位前的乐观读存在撕
     *       裂窗口——输家弃权不记账、账不会错，但读到的字节不保证洁净；
     *       对读到的内容有洁净要求的场景用本配方
     */
    FORCE_INLINE void read_cmt_mth(int64 next_pos)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1); // 未初始化属流程性错误，见 is_inited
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
     * @brief 判断是否已完成初始化
     *
     * 现实操作：报本实例是否已成功 init 且未 close。
     * @return true=已初始化可用；false=未初始化或已关闭
     */
    FORCE_INLINE bool is_inited() const
    {
      return (NULL != head) && (atomic_load32(&head->is_init) == 1);
    }

    /**
     * @brief 获取队列空闲空间数量
     *
     * 现实操作：查传送带上还剩多少空位（字节，考虑多线程在途写入）。
     *
     * @return int64 可用的空闲字节数量（未挂接时返回 0）
     */
    FORCE_INLINE int64 get_free() const
    {
      if (unlikely(NULL == head))
        return 0;
      int64 tcmt = atomic_load64(&head->wrcmt);
      int64 tpos = atomic_load64(&head->wrpos);
      tcmt = tcmt > tpos ? tcmt : tpos;
      tpos = atomic_load64(&head->rdcmt);
      return (mask + 1 - (tcmt - tpos));
    }

    /**
     * @brief 获取队列已使用空间数量
     *
     * 现实操作：查传送带上已占多少（字节，考虑多线程在途写入）。
     *
     * @return int64 已使用的字节数量（未挂接时返回 0）
     */
    FORCE_INLINE int64 get_used() const
    {
      if (unlikely(NULL == head))
        return 0;
      int64 tcmt = atomic_load64(&head->wrcmt);
      int64 tpos = atomic_load64(&head->wrpos);
      return ((tcmt > tpos ? tcmt : tpos) - atomic_load64(&head->rdcmt));
    }

    /**
     * @brief 计算队列所需的缓冲区大小
     *
     * 现实操作：按期望容量算传送带缓冲区实际需要的字节数（2 的幂向上
     * 取整）。共享内存版头部另需 sizeof(que_comm_head) 字节。
     *
     * @param[in] que_size 期望的队列大小
     * @return int64 实际需要的缓冲区大小
     */
    static int64 need_buf_size(int64 que_size);

    /**
     * @brief 初始化队列（内部自动申请内存：new/malloc 路径）
     *
     * 现实操作：立起一条新传送带——头部与环形缓冲一次申请成连续一块
     * [que_comm_head | 环形缓冲]，头部整体清零后设置读写位置/掩码/对齐，
     * is_init 最后置位。
     *
     * @param[in] que_size 队列容量（字节），按 2 的幂向上取整定容
     * @param[in] align_byte 对齐字节数：必须为不小于 8 的 2 的幂（推荐
     *            8 或 SIMD_ALIGN_SIZE=32），否则返回参数错误
     * @return int32 0=成功；LBERR_ARGV_WRONG=参数非法；LBERR_MEM_ALLOC_FAIL=内存申请失败
     *
     * @note 已初始化时静默返回 0，重复 init 须先 close()（与 vec_fixed 一致）
     * @note 严重警告：本接口只允许单线程调用，且不可与任何读写、
     *       reset_wrpos/reset_rdpos、close 并发——init 会重建头部与全部
     *       位置计数器，并发调用导致数据错位与静默损坏
     */
    int32 init(int64 que_size, int32 align_byte = 8);

    /**
     * @brief 初始化队列（共享内存：外部传入头部与缓冲区）
     *
     * 现实操作：在共享内存上立起/恢复传送带。头部 is_init 未置位视为
     * 全新内存：完整初始化头部并把 is_init 最后置 1（中途崩溃，下次
     * 挂接仍按全新重建，不带旧账）；is_init 已置位视为已有队列：不重建
     * 结构，挂接参数对账通过后按身份收拾位置（见 proc_flag）。
     * （取代原接口的 shm_isexist 参数——新建/恢复由头部自判。）
     *
     * 共享内存布局：头部与缓冲由外部申请布局（两者可同块连续，也可分
     * 开放）。容量即 design_size（字节，与内部申请版同口径按 2 的幂向
     * 上取整定容，容量不从内存大小反算）；que_size 只校验装得下取整
     * 后的容量（缓冲可以给大，首用记入头部 mem_size，此后各次挂接须传
     * 同一供给值）。头部首址按 alignof(que_comm_head) 对齐（int64 计数
     * 器做原子访问，错位会踩坏原子操作）；缓冲起点按 align_byte 对齐
     * 即可（元素对齐的语义前提，不必缓存行对齐）。
     *
     * @param[in] mem_head 共享内存中的队列头部（que_comm_head）
     * @param[in] mem_que 共享内存中的环形缓冲区起点（按 align_byte 对齐）
     * @param[in] que_size 队列缓冲区大小（字节，只校验装得下取整容量，
     *            可以给大；首用记入头部 mem_size，此后各次挂接须传
     *            同一供给值）
     * @param[in] design_size 设计容量（字节，按 2 的幂向上取整定容；
     *            已有队列时取整结果须与初建容量一致——挂接双方须一致）
     * @param[in] is_continue 恢复模式：0=完全重置（写侧计数归初始位，
     *            已写内容全部作废——仅 proc_flag=0 单进程挂接生效），
     *            1=继续（保已提交内容，收拾死占位）；proc_flag=2（读
     *            进程）不使用
     * @param[in] align_byte 对齐字节数：8 到 CACHE_ALIGN_SIZE 之间的
     *            2 的幂；全新内存时生效；已有队列须与初建一致，不一致
     *            报错
     * @param[in] proc_flag 进程模式标识：0=单进程读写（默认），恢复时
     *            写读两侧都收拾；1=多进程读场景的单写进程，只收拾写侧
     *            （顺带清掉上次崩溃留下的死占位）；2=读进程，不碰任何
     *            位置计数器，只等写进程把头部立起（约 10 秒超时）
     * @return int32 0=成功；
     *         LBERR_ARGV_WRONG=指针为空/未对齐/design_size 非法或取整
     *         后小于初始位/缓冲装不下取整容量/对齐非法/proc_flag 非法/
     *         写侧身份挂接参数与初建不一致；
     *         LBERR_OBJ_STATE_LIMIT=读进程等待写进程初始化超时；
     *         LBERR_NOT_SUPPORT=读进程挂接参数与初建不一致
     *
     * @note 已初始化时静默返回 0，重复 init 须先 close()；init 失败后
     *       head/pbuf 已解绑，可直接重试
     * @note 严重警告：本接口只允许单线程调用，且不可与任何读写、
     *       reset_wrpos/reset_rdpos、close 并发——恢复/重建都会写共享
     *       头部的位置计数器，与在途读写并发直接导致数据错位与静默
     *       损坏；多个进程挂接同一队列时，各进程的 init 也必须互相错开
     */
    int32 init(que_comm_head *mem_head, char *mem_que, int64 que_size,
               int64 design_size, int32 is_continue, int32 align_byte = 8,
               int32 proc_flag = 0);

    /**
     * @brief 开始读取操作（初始控制）
     *
     * 现实操作：读者在初始化后、动态加入队列读时调用——定位自己的
     * 起始读位置（从当前写提交位置开始追新，或继续上次读位置）。
     *
     * @param[in,out] read_pos 读取位置（引用传入/带回）：传入上次读位置，
     *            带回定位后的起始读位置（未挂接时不改动本值）
     * @param[in] is_continue 0表示从写位置开始，1表示继续模式
     */
    void read_start(int64 &read_pos, int32 is_continue)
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

    /**
     * @brief 重置队列写位置
     *
     * 现实操作：把传送带写侧收拾回一致状态，两分支语义不同——完全
     * 重置（is_continue=0 且单进程模式）：写侧计数归初始位
     * CACHE_ALIGN_SIZE（丢弃全部已写内容；数据字节不动但全部作废），
     * 缝标记清零；继续（is_continue=1，或多进程场景——完全重置不可用，
     * 一律按继续处理）：保住已提交内容，wrpos 拉回 wrcmt 清掉死占位
     * （顺带钳位缝标记）。可用于不再写时应急处理。
     *
     * @param[in] is_continue 0表示完全重置，1表示继续模式
     * @param[in] proc_flag 进程模式：0=单进程（完全重置可用）；非 0=
     *            多进程场景——写侧归初始位会作废跨进程读者的位置基线
     *            （计数窗口为负直至读者重挂），is_continue 一律按 1
     *            处理，只收拾死占位
     * @note 读写都不使用方可调用此函数
     */
    void reset_wrpos(int32 is_continue, int32 proc_flag);

    /**
     * @brief 重置队列读位置
     *
     * 现实操作：把传送带读位置收拾回一致状态（先钳位：rdcmt/rdpos
     * 超过写提交的压回写提交，低于初始位的抬回初始位；再对齐：完全
     * 重置对齐到写提交），可用于不再读时应急处理。本队列无 pop 系
     * 读，rdpos 无常规推进者，继续模式无需对账。
     *
     * @param[in] is_continue 0表示完全重置，1表示继续模式
     * @note 读写都不使用方可调用此函数
     */
    void reset_rdpos(int32 is_continue);

    /**
     * @brief 关闭队列并释放资源
     *
     * 现实操作：收摊——内部申请版（is_inshm=0）把头部+缓冲整块释放；
     * 共享内存版只解绑本实例的 head/pbuf 指针，共享内存里的头部与缓冲
     * 原样保留（is_init 不清，其他挂接方不受影响）。
     *
     * 可重入：重复调用安全（已关闭直接返回）。可并行：多线程同时
     * close 安全——用 head 指针 CAS 抢清理权，仅一方执行解绑与释放。
     *
     * @note 仍须保证调用 close 时已无其他线程在使用队列（close 不等待
     *       在途读写，期间使用队列属调用方违约）
     */
    void close();

    /**
     * @brief 构造函数，全部控制量复位到未初始化
     *
     * 现实操作：造出一条尚未挂带的空队列（head/pbuf 置空、掩码清零）。
     */
    que_seq_buf() : head(NULL), mask(0), pbuf(NULL) {}

    /**
     * @brief 析构函数，自动调用 close() 释放资源
     *
     * 现实操作：对象销毁时收摊——内部申请版整块释放（close 可重入，
     * 已手动收摊过则直接返回）。
     */
    ~que_seq_buf() { close(); }

    /** @brief 禁用拷贝构造函数（头部与缓冲地址为实例私有绑定） */
    que_seq_buf(const que_seq_buf &) = delete;
    /** @brief 禁用拷贝赋值操作符 */
    que_seq_buf &operator=(const que_seq_buf &) = delete;

    /**
     * @brief 获取写提交位置
     *
     * 现实操作：查传送带写端已提交到的位置。
     *
     * @return int64 写提交计数（未挂接时返回 0）
     */
    FORCE_INLINE int64 get_write_pos() const
    {
      if (unlikely(NULL == head))
        return 0;
      return atomic_load64(&head->wrcmt);
    }

    /**
     * @brief 获取读提交位置
     *
     * 现实操作：查传送带读端已提交到的位置。
     *
     * @return int64 读提交计数（未挂接时返回 0）
     */
    FORCE_INLINE int64 get_read_pos() const
    {
      if (unlikely(NULL == head))
        return 0;
      return atomic_load64(&head->rdcmt);
    }

    /**
     * @brief 获取队列容量
     *
     * 现实操作：查传送带一圈的容量（字节）。
     *
     * @return int64 容量字节数（未挂接时返回 0）
     */
    FORCE_INLINE int64 get_size() const
    {
      if (unlikely(NULL == head))
        return 0;
      return (mask + 1);
    }

    /**
     * @brief 获取头部随队携带的用户数据区
     *
     * 现实操作：取头部登记的 48 字节用户数据区（共享内存版各挂接方
     * 共见同一份）。
     *
     * @return char* 用户数据区指针（未挂接时返回 NULL）
     */
    FORCE_INLINE char *get_user_data()
    {
      if (unlikely(NULL == head))
        return NULL;
      return &(head->userdata[0]);
    }

  protected:
    que_comm_head *head; ///< 队列的描述控制结构指针（读写计数/掩码/对齐值/is_inshm/is_init）：内部申请版指向块首，共享内存版指向外部传入的头部
    int64 mask;          ///< 头部掩码的进程内缓存（环形容量-1，init 后不变）：掩码与 wrcmt/wrpos 同处头部一条缓存行，写侧并发时核间弹跳，热路径读本成员不碰争用行
    char *pbuf;          ///< 环形数据缓冲区指针：内部申请版指向块内头部之后，共享内存版指向外部传入的缓冲区

    /**
     * @brief 初始化队列头部参数设置
     *
     * 现实操作：仅全新内存路径使用的内部函数（内部申请版与共享内存版
     * 首建时把头部整体清零后设置基础参数），恢复路径不走此函数。
     * is_inshm/is_init 由各 init 调用方收尾设置；mem_size 登记缓冲供给
     * 值（外部挂接=本次传入的 que_size，可给大；内部申请=自申请环形
     * 缓冲的实际大小，恰为取整容量）——挂接对账按供给值精确互核（两次
     * 输入一致性）。
     *
     * @param[in] tsize 队列缓冲区容量（2 的幂）
     * @param[in] align_byte 对齐字节数（已验证为 8 到 CACHE_ALIGN_SIZE
     *                      的 2 的幂）
     * @param[in] mem_size 缓冲供给值（字节）
     */
    void init_set(int64 tsize, int32 align_byte, int64 mem_size);

    /**
     * @brief 校验已有队列头部与本次挂接参数是否一致
     *
     * 现实操作：对账——把头部登记的缓冲供给值（mem_size，初建时记入
     * 的输入大小）、掩码折算容量（mask+1）、对齐值（align_n）与本次
     * 挂接输入折算出的期望值逐项比对——其中 mem_size 与本次传入的
     * que_size 精确比对（两次输入一致性：换了大小的缓冲即便装得下也
     * 拒）。任一不符说明挂接参数与初建参数不一致，报错拒绝挂接，防止
     * 用错尺寸或对齐静默错位读写。仅在 head 已指向待查头部时调用
     * （init 内部使用）。
     *
     * @param[in] tsize 期望的缓冲区容量（2 的幂，design_size 取整）
     * @param[in] align_byte 期望的对齐字节数
     * @param[in] que_size 本次挂接传入的缓冲大小（字节）
     * @return bool true=三项全部一致；false=任一不符
     */
    bool check_head(int64 tsize, int32 align_byte, int64 que_size);
  };

} // namespace lb_common
