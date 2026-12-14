#pragma once

/**
 * @file que_ccw_buf.h
 * @brief 检查提交写变长数据队列模块（由 que_proc_buf 更名重构）
 *
 * 单进程多线程写 + 多进程读的变长数据队列：环形缓冲区 + 原子操作，
 * 搬运可 memcpy 的变长元素，每元素带 16 字节 ccw_qit_head 头部。
 * 与 que_seq_buf 的显著不同：写者不再按占位顺序死等提交——提交检查
 * 扫链一轮，前沿有洞（他人在填）就离开（数据已填完、只差发布），由
 * 在填的前任或后到的写者扫链收尾提交（检查提交，check-commit-write，
 * 故名 que_ccw_buf）。
 *
 * 现实对象：一条环形字节传送带——多个写者同时往带上摆货，谁先摆完
 * 谁先走；走得早的货留在带上等最后一个摆完的人顺带把账一起结了。
 *
 * 场景归属（本次基础库数据结构重构的五种场景）：
 *   1. 单进程单线程 + 内部申请（new/malloc 路径）：init(que_size)
 *   2. 单进程单线程 + 共享内存：init(mem_head, mem_que, que_size,
 *      design_size, ...)
 *   3. 单进程多线程 + 内部申请：同 1，用 *_mth 接口
 *   4. 单进程多线程 + 共享内存：同 2，用 *_mth 接口
 *   5. 单进程多线程写 + 多进程多线程读 + 共享内存：可用，按 proc_flag
 *      分身份挂接——单写进程传 1（恢复时只收拾写侧），读进程传 2
 *      （只等头部就位，不碰任何位置计数器）。功能取舍：写侧限单进程
 *      （不判写线程死亡，写线程在填充中异常终止会使提交链卡住，只能
 *      reset 收拾）；读侧 rdcmt 是全队一条消费水位线（轮询/分工消费，
 *      非每读者独立游标的广播）；不登记写进程 pid（que_comm_head 无此
 *      字段），需判写者存活由使用方经 get_user_data() 自理
 *
 * 内存结构：描述控制结构 que_comm_head（读写计数、roundend 缝标记、
 * 掩码、对齐值、is_inshm/is_init）+ 操作类（只持 head/mask/pbuf
 * 三个成员；mask 为头部掩码的缓存，init 后不变）。内部申请版头与缓冲
 * 一次申请成连续一块 [que_comm_head | 环形缓冲]；共享内存版两者由外部
 * 布局（头部首址按 alignof(que_comm_head)、缓冲起点按 align_byte 对齐
 * ——段头 int64 原子访问需 ≥8、段起点按 align_n 对齐，不必缓存行对齐；
 * 缓冲须装得下取整容量，可给大，首用记入 mem_size 供挂接精确互核）。
 * 容量（字节）：内外两版同口径——都按设计容量取 2 的幂向上取整；
 * 共享内存版容量即 design_size（不从内存大小反算），que_size 只校验
 * 装得下取整容量。
 *
 * 每元素头部 ccw_qit_head{seq, user_len, mem_len}（嵌在类内，对外只
 * 暴露 QIT_HEAD_SIZE 常数），元素占用 = ALIGN_UP(len + QIT_HEAD_SIZE,
 * align_byte)。提交协议（四句规则）：
 *   1. 占位（写侧占位锁 wlock 的临界区）：CAS 拿锁（失败即重装前沿
 *      重来，不原地自旋等锁）→ 锁内复核 wrpos 未被推进（拿锁期间落伍/
 *      被抢先者还锁重装——落伍者从不碰格子）→ 跳缝占位者先清缝边格
 *      （旧前沿格）seq=0 再记 roundend=缝前末位置 → 先清本格 seq=0 再
 *      推进 wrpos（顺序不可变：seq 清写是普通写，紧随的 wrpos 推进是
 *      atomic RELEASE——release 携带程序序在前的所有写，观察到 wrpos
 *      推进者必已见到 seq=0）→ 还锁 → 锁外写 user_len/mem_len 长账。
 *      锁的作用仅此一处：把"复核 wrpos→清牌→推进"框成不可分割的临界
 *      区，杜绝落伍写者清牌打穿活数据（曾为无锁先清牌后占位，变长载
 *      荷可周期性复现旧字节，ABA 窗口实测数据损坏，故改锁）；扫链的
 *      安全不靠锁，靠本句的可见序（见第 3 句）
 *   2. 填完：只发布 seq=本段流水号（atomic RELEASE，seq 最后写；发布
 *      在长账与载荷之后，release 携带它们——扫链 acquire 读到流水号
 *      即与发布者同步，按序读长账必见成对值。两级发布链：清牌由 wrpos
 *      推进携带，长账/载荷由本发布携带）
 *   3. 提交 = 从 wrcmt 向位置增大方向扫链（不持锁）：牌子 seq==扫描
 *      位置的段逐个收进来；seq=0（在填）→ 停；扫描位置在缝边
 *      （(cmt&mask) ≥ 前沿物理位）且 wr==roundend → 跨缝跳到下一圈
 *      环首继续。无锁扫链的安全前提即第 1 句的可见序：扫链者只扫
 *      [wrcmt, wrpos) 区间，能扫到某格必已观察到 wrpos 越过该格，而
 *      占位者推进 wrpos 前 seq=0 必已可见——旧字节进不了扫链视野
 *   4. 提交检查扫链一轮即离开：自己正好在提交链前沿就收尾（顺带把先
 *      离开写者的段一起发布）；前面有洞（他人在填）就离开——数据已
 *      填完只差发布，由在填的前任收尾扫链或后到的提交者发布，不丢。
 *      写线程在填充中异常终止属违约：提交链卡在该处，只能 reset_wrpos
 *      收拾（无判死机制；持锁中死亡同属违约，重挂/完全重置时 init
 *      收拾 wlock 残留）
 *
 * 主要特性与约定：
 * - 每条带 16 字节头部（seq 新鲜度记号 + user_len/mem_len），容量预算
 *   须按 ALIGN_UP(len + QIT_HEAD_SIZE, align_byte) 计算（QIT_HEAD_SIZE=16）
 * - 数据对齐限制：align_byte 对齐的是**段起点**（16 字节牌所在处），
 *   数据载荷固定挂在牌后 16 字节处——载荷对齐恒为 min(align_byte, 16)：
 *   align_byte ≥ 32 时载荷只有 16 对齐，满足不了要求 32/64 字节对齐的
 *   载荷场景（需要 SIMD 对齐载荷请勿按 align_byte ≥ 32 选用本队列）。
 *   align_byte 只接受 8 ≤ 值 ≤ CACHE_ALIGN_SIZE 的 2 的幂（缓冲起点与
 *   初始位置只保证到 CACHE_ALIGN_SIZE，更大的值整条对齐链兑现不了）；
 *   且按它对齐后的最小元素（len=1）须装得进折算容量。任一不满足
 *   init 都报参数错误（LBERR_ARGV_WRONG）
 * - 变长元素必须可 memcpy；读者可无长度知识（头部有 user_len/mem_len，
 *   read_cmt() 无参版自动按头部提交）
 * - 队列容量（字节）：内外两版同口径——都按设计容量取 2 的幂向上
 *   取整；共享内存版容量即 design_size，que_size 只校验装得下
 * - 单线程接口（write/write_get/write_cmt）与多线程接口（*_mth）分开
 *   提供，两类接口不可混用
 * - 读写接口按固定配对使用，不可交叉混配（错配会错账、撕裂或卡链）：
 *   写侧三选一——write 一步式；write_get + write_cmt 两步式（getpos
 *   用 write_get 返回值，len 与之逐条一致）；write_get_mth +
 *   write_cmt_mth 多线程两步式（参数规则同前）
 *   读侧三选一——pop / pop_mth 抢段式（取货提交一体）；read_get(单参)
 *   + read_cmt() 或 read_cmt(len) 长度式（len 必须等于该条写入时的
 *   len，即牌子 user_len，断言把关；逐读逐提交，一条一清）；
 *   read_get(read_pos) + read_cmt_pos()/read_cmt_mth() 位置式（下一
 *   位置用 next_pos 计算）。位置式读不可改用 read_cmt(len) 长度式
 *   提交：read_pos 已被 read_get 跳缝对齐而 rdcmt 停在缝边，长度式
 *   提交跨缝不推进缝宽，每圈漏记一段，写侧渐进假死
 *
 * 严重警告：init（两个重载都是）只允许单线程调用，且不可与任何读写、
 * reset_wrpos/reset_rdpos、close 并发！init 会 memset 重建或恢复性改写
 * 位置计数器，并发调用直接导致数据错位与静默损坏。close 可重入可并行
 * （多线程同时 close 安全，仅一方执行释放），但仍须保证调用时已无其他
 * 线程在使用队列。
 */

#include "comm_errno.h"
#include "comm_sys.h"
#include "matomic.h"
#include "que_comm.h"

#include <cassert>
#include <cstring>

namespace lb_common
{

  // 内部申请版缓冲起点 = 块首 + sizeof(que_comm_head)，须保持
  // CACHE_ALIGN_SIZE 对齐；头部字段增减时由该断言兜底
  static_assert((sizeof(que_comm_head) % CACHE_ALIGN_SIZE) == 0,
                "que_comm_head size must be multiple of CACHE_ALIGN_SIZE");

  // 快写者自旋预算常数 CCW_FAST_SPIN_COUNT 定义在 que_comm.h——本队列
  // 提交检查为扫链一轮即离开（不自旋），常数由姊妹队列 que_ccw_fixed 使用

  /**
   * @brief 检查提交写变长数据队列操作类（原 que_proc_buf）
   *
   * 现实对象：一条环形字节传送带——多个写者同时摆货、快者先走、慢者
   * 收尾结账；读者按提交顺序取货。
   *
   * 类持三个成员：head（描述控制结构）、mask（头部掩码缓存，init 后
   * 不变，热路径免一次间接寻址）、pbuf（环形缓冲）。内部申请版
   * [head|缓冲] 一次申请；共享内存版两者由外部传入。跨进程写不做。
   *
   * @note 每条带 QIT_HEAD_SIZE(=16) 字节头部，容量按 ALIGN_UP(len+QIT_HEAD_SIZE, align_byte) 预算；align_byte 对齐段起点，数据载荷对齐上限 16（数据对齐限制见文件头）
   * @note 支持多线程并发写入/读取（*_mth 接口）；不支持多进程写
   * @note 接口声明分两组：先单线程读写组，再多线程组（_mth 后缀），
   *       两组内各按 写→读 排列，不混放
   * @note 写线程在填充中异常终止属违约：提交链卡住，只能 reset_wrpos 收拾
   * @note init 全族只允许单线程调用且不可与读写并发；close 可重入可并行，
   *       析构函数自动调用 close；拷贝构造/拷贝赋值已禁用（防双释放）
   * @note 读写操作接口要求初始化后方可使用（流程性前提）：未初始化
   *       误调属流程性错误，由接口入口 assert 拦截（release 构建零开销，
   *       由使用方契约保证），运行前可用 is_inited() 判定；队列是订阅
   *       发布模型，使用方按自身身份调用接口——读进程（proc_flag=2）
   *       不调写侧/读提交侧/reset_* 属使用方契约，不做运行时身份拦截；
   *       纯查询接口（get_free/get_used/get_write_pos/get_read_pos/
   *       get_size/get_user_data）未挂接时安全返回 0/NULL；
   *       read_start 未挂接时不改动引用值
   */
  class que_ccw_buf
  {
  protected:
    /**
     * @brief 元素头部：段的新鲜度记号与长度账目
     *
     * 现实对象：传送带上每件货前面钉的一块小牌子——写着这格货的流水
     * 号（seq）、货有多长（user_len）和占的格子多宽（mem_len）。
     * 占位者在写侧占位锁的临界区内先把本格 seq 清 0（在填标记，普通
     * 写）再推进 wrpos（atomic RELEASE——release 携带程序序在前的普
     * 通写，观察到 wrpos 越过本格的任何线程必已见到 seq=0），还锁后
     * 锁外写长度账；数据填完后只发布 seq=本段流水号（atomic RELEASE，
     * 携带长账与载荷）。扫链者只认"seq==扫描位置"的段：它只扫
     * [wrcmt, wrpos)
     * 区间——能扫到本格的前提是已观察到 wrpos 越过本格，而那之前旧
     * 字节必已被清 0——旧字节（上轮段头/变长载荷任意值，可周期性复
     * 现）不可能被扫链读到，不靠数值识破靠可见序挡在门外（曾信"旧
     * 流水号对不上扫描位置"，变长载荷实测可冒充，ABA 数据损坏，弃）。
     *
     * @note 嵌在类内（对外不可见）：协议细节是本队列的私事，对外只暴露
     *       QIT_HEAD_SIZE 常数供容量预算；其他队列类内定义同名结构互不
     *       相干（各归各类的作用域）
     * @note 声明放在类首：公共常数 QIT_HEAD_SIZE 要取本结构的 sizeof，
     *       静态成员初始化式不是完整类上下文，必须先声明后使用
     */
    struct ccw_qit_head
    {
      int64 seq;      ///< 段流水号 = 写入位置：0=占位在填；=流水号=已发布（最后写）
      int32 mem_len;  ///< 内存对齐后的总长度（含本头部），占位时写入后不变
      int32 user_len; ///< 用户数据长度（占位时一次写就，发布不改它——发布只看 seq）
    };

  public:
    /**
     * @brief 获取指定位置的数据指针
     *
     * 现实操作：把传送带上指定位置货件（跳过 16 字节牌子）的指针交给
     * 调用方。
     *
     * @param[in] pos 数据位置
     * @return char* 数据指针（跳过头部）
     */
    FORCE_INLINE char *get_data(int64 pos) const
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);
      assert(pos > 0);
      return (pbuf + (pos & mask) + sizeof(ccw_qit_head));
    }

    /**
     * @brief 获取指定位置元素的用户数据长度
     *
     * 现实操作：报传送带上指定位置货件的货长（牌子 user_len，含调用方
     * 自加的私有头在内的整段用户区长）。
     *
     * @note 与 get_data(pos) 配套的位置式零拷贝访问口：send_rel 等宿主
     *       在私有头内自记业务长度账时，经此取槽位整段长度
     * @note pos 必须是已发布槽位的段起点（越界/缝内位置返回值无意义）
     */
    FORCE_INLINE int32 get_user_len(int64 pos) const
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);
      assert(pos > 0);
      ccw_qit_head *thead = (ccw_qit_head *)(pbuf + (pos & mask));
      return thead->user_len;
    }

    /**
     * @brief 获取写入位置和数据指针（单线程模式）
     *
     * 现实操作：在传送带写端按长度占一段空位，把摆放指针交给调用方
     * ——牌子由 write_cmt 在提交时一次写全，本步不碰牌子。
     *
     * @param[out] o_data 输出参数，返回数据指针（已跳过头部）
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
     * 现实操作：货摆完后一次写全牌子（seq=流水号/user_len/mem_len）并
     * 直接推进写提交位置——唯一写者自己就是提交链前沿，无需扫链。
     *
     * @param[in] getpos 写入位置（write_get 的返回值）
     * @param[in] len 写入的数据长度（与 write_get 的 len 逐条一致）
     * @note 仅适用于单线程写入场景；只与 write_get 配对使用，逐占逐提
     */
    FORCE_INLINE void write_cmt(int64 getpos, int32 len)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);
      assert(len > 0 && (int64)len < mask && getpos > 0);

      ccw_qit_head *thead = (ccw_qit_head *)(pbuf + (getpos & mask));
      thead->seq = getpos;
      thead->user_len = len;
      thead->mem_len = ALIGN_UP(len + sizeof(ccw_qit_head), head->align_n);

      if (unlikely((getpos & mask) == 0))
      {
        atomic_store64(&head->roundend, atomic_load64(&head->wrcmt));
      }
      atomic_store64(&head->wrcmt, getpos + thead->mem_len);
    }

    /**
     * @brief 写入数据到队列（单线程模式）
     *
     * 现实操作：写牌子、把一段字节拷上带、发布、推进提交位置，一步
     * 完成。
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
     * 现实操作：从上次读提交的位置取下一件货（跳过 16 字节牌子）；读
     * 位置停在缝边（回绕空洞）时自动把读提交位置推过缝、从环首取货。
     *
     * @param[out] o_data 输出参数，返回数据指针
     * @return int64 >0表示读取位置，0表示队列为空
     * @note 读系两步式第一步（单线程）：第二步必须 read_cmt()（无长度
     *       知识，按牌子提交）或 read_cmt(len)（len=该条 user_len），
     *       逐读逐提交，一条一清
     */
    int64 read_get(char *&o_data);

    /**
     * @brief 提交读取操作（根据头部信息）
     *
     * 现实操作：按牌子上记的占宽（mem_len）推进读位置，调用方无需
     * 知道长度。
     *
     * @note 只与单参 read_get(o_data) 配对使用，逐读逐提交
     */
    FORCE_INLINE void read_cmt()
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);
      ccw_qit_head *thead = (ccw_qit_head *)(pbuf + ((atomic_load64(&head->rdcmt)) & mask));
      atomic_fetch_add64(&head->rdcmt, thead->mem_len);
    }

    /**
     * @brief 提交读取操作（指定长度）
     *
     * 现实操作：按调用方给出的用户数据长度折算占宽（含 16 字节牌子）
     * 推进读位置。
     *
     * @param[in] read_len 用户数据长度——必须等于本条写入时的 len
     *            （即牌子 user_len；不一致断言拦截，说明读提交配对错用）
     * @note 只与单参 read_get(o_data) 配对使用，逐读逐提交（每读一条
     *       提交一条，一条一清）
     * @note 不可与 read_get(o_data, read_pos) 位置式读配对：位置式读的
     *       read_pos 已被 read_get 跳缝对齐，而 rdcmt 还停在缝边，长度
     *       式提交跨缝不推进缝宽——每圈漏记一段缝，写侧渐进假死。位置
     *       式读的提交用 read_cmt_pos()/read_cmt_mth()
     */
    FORCE_INLINE void read_cmt(int32 read_len)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);
      ccw_qit_head *thead = (ccw_qit_head *)(pbuf + ((atomic_load64(&head->rdcmt)) & mask));
      assert(thead->user_len == read_len);
      (void)thead; // release 构建断言退化（NDEBUG）时消除未用告警
      atomic_fetch_add64(&head->rdcmt, ALIGN_UP(read_len + sizeof(ccw_qit_head), head->align_n));
    }

    /**
     * @brief 获取下一个位置（根据头部信息）
     *
     * 现实操作：按当前位置牌子的占宽算下一件位置。
     *
     * @param[in] curpos 当前位置
     * @return int64 下一个位置
     */
    FORCE_INLINE int64 next_pos(int64 curpos) const
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);
      assert(curpos > 0);
      ccw_qit_head *thead = (ccw_qit_head *)(pbuf + (curpos & mask));
      return curpos + thead->mem_len;
    }

    /**
     * @brief 获取下一个位置（指定长度）
     *
     * 现实操作：按指定长度折算占宽（含头部）算下一件位置。
     *
     * @param[in] curpos 当前位置
     * @param[in] read_len 用户数据长度——必须等于该条写入时的 len
     *            （牌子 user_len），不一致返回 LBERR_ARGV_WRONG（防错配）
     * @return int64 下一个位置；LBERR_ARGV_WRONG=长度与牌子对不上
     */
    FORCE_INLINE int64 next_pos(int64 curpos, int32 read_len) const
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);
      assert(read_len > 0 && read_len < mask && curpos > 0);
      ccw_qit_head *thead = (ccw_qit_head *)(pbuf + (curpos & mask));
      if (unlikely(thead->user_len != read_len))
        return LBERR_ARGV_WRONG;
      return curpos + ALIGN_UP(read_len + sizeof(ccw_qit_head), head->align_n);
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
     * @note 位置式读：提交必须用位置式 read_cmt_pos()/read_cmt_mth()
     *       （下一位置用 next_pos 计算），不可用 read_cmt(len) 长度式
     *       提交（跨缝漏缝宽，见 read_cmt(int32) 注）
     */
    int64 read_get(char *&o_data, int64 read_pos);

    /**
     * @brief 提交读取操作（指定位置）
     *
     * 现实操作：读端把位置推进到指定处（只前进不后退）。名称与
     * read_cmt(int32) 区分，沿用原接口名。
     *
     * @param[in] next_pos 下一个位置（read_get 返回位置经 next_pos 折算）
     * @note 只与 read_get(o_data, read_pos) 位置式读配对使用
     */
    FORCE_INLINE void read_cmt_pos(int64 next_pos)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);
      assert(next_pos > 0);
      if (likely(atomic_load64(&head->rdcmt) < next_pos))
      {
        atomic_store64(&head->rdcmt, next_pos);
      }
    }

    /**
     * @brief 弹出数据并复制到输出缓冲区（单线程模式）
     *
     * 现实操作：从队列头部取一件货，按牌子上记的货长（user_len）拷进
     * 调用方给的内存并推进读位置——变长队列可行的弹出式读：长度就记
     * 在每段的头部里，调用方只需给足内存。取货前先验段头 seq==位置：
     * 对不上说明读位置停在缝边（回绕空洞，无本圈段头），跳到环首再取
     * ——缝里的旧字节不是本圈段头，不跳会把假条目/上一圈旧账当新货
     * 交付（roundend 只有登记写侧最新一条缝，读者落后一圈以上时对不
     * 上它，故以段头自证、不依赖 roundend）。
     *
     * @param[in] o_buf 输出缓冲区
     * @param[in] buf_size 缓冲区大小（字节）：必须不小于该项头部的
     *            user_len，否则报错返回、不拷贝不推进
     * @return int64 >0表示弹出的位置；0表示队列为空；
     *         <0为错误码（LBERR_ARGV_WRONG=参数非法；
     *         LBERR_OBJ_NUM_LIMIT=缓冲区装不下本项）
     * @note 仅适用于单线程读取场景
     * @note pop 系读（pop/pop_mth：先在 rdpos 抢段再按序推进 rdcmt）与
     *       read_get/read_cmt 系读不可混用——后者直接推进 rdcmt，会越过
     *       已抢走的段：正在拷贝的段被回收（数据撕裂）、抢段者的
     *       rdcmt 轮空卡链，并破坏 rdpos ≥ rdcmt 不变式。一个队列实例
     *       的读者要么全走 pop 系，要么全走 read 系
     */
    FORCE_INLINE int64 pop(void *o_buf, int32 buf_size)
    {
      assert(NULL != head && atomic_load32(&head->is_init) == 1);
      if (unlikely(NULL == o_buf || buf_size <= 0))
        return LBERR_ARGV_WRONG;

      char *tp = nullptr;
      int64 pos = read_get(tp);
      if (unlikely(pos <= 0))
        return 0;

      ccw_qit_head *thead = (ccw_qit_head *)(pbuf + (pos & mask));
      int32 tuser = atomic_load32(&thead->user_len);
      int32 tmem = atomic_load32(&thead->mem_len);
      if (unlikely(tuser > buf_size))
        return LBERR_OBJ_NUM_LIMIT;

      std::memcpy(o_buf, (char *)(thead + 1), tuser);
      atomic_store64(&head->rdcmt, pos + tmem);
      return pos;
    }

    /**
     * @brief 获取写入位置和数据指针（多线程模式）
     *
     * 现实操作：多线程并发在写端占位（写侧占位锁 wlock 的临界区）：
     * 拿锁后复核 wrpos 未被推进（被抢先/落伍者还锁重装，从不碰格子），
     * 先清本格 seq=0（普通写）再推进 wrpos（atomic RELEASE，顺序不可
     * 变——观察到推进者必已见到清牌），还锁后锁外写 user_len/mem_len
     * 长账，把摆放指针交给调用方。跳缝占位者在推进前先清缝边格（旧
     * 前沿格）seq=0 再补记 roundend（缝边格不清则上一圈变长载荷字节
     * 可在缝边扫描中冒充）。调用方填完数据后必须调 write_cmt_mth 发布
     * （seq=流水号）。
     *
     * @param[out] o_data 输出参数，返回数据指针（已跳过头部）
     * @param[in] len 要写入的数据长度
     * @return int64 >0表示获取的位置；0表示队列已满；<0为错误码（LBERR_ARGV_WRONG=长度非法或装不进环）
     * @note 适用于单进程内多线程并发写入场景
     * @note 两步写第一步（多线程）：第二步必须 write_cmt_mth(getpos,
     *       len) 逐对提交——getpos 用本函数返回值，len 与本函数一致
     * @note 占位临界区持 wlock；扫链收段（check_write_cmt）不持锁——
     *       其安全前提是本函数"先清牌后推进 wrpos"的 release 可见序
     *       （扫到某格必已见 wrpos 越过该格，旧字节进不了扫链视野；
     *       协议全貌见文件头提交协议四句规则）
     */
    int64 write_get_mth(char *&o_data, int32 len);

    /**
     * @brief 提交写入操作（多线程模式，检查提交）
     *
     * 现实操作：货摆完先发布自己的牌子（seq=本段流水号），然后做提交
     * 检查：自己正好在提交链前沿就扫链收尾（顺带把先离开写者的段一起
     * 发布）；前面还有洞（他人在填）就离开——数据已完好在带上，在填
     * 的前任收尾扫链或后到的提交者会一并发布，不丢失。
     *
     * @param[in] getpos 写入位置（write_get_mth 的返回值）
     * @param[in] len 写入的数据长度（与 write_get_mth 的 len 逐条一致）
     * @note 适用于单进程内多线程并发写入场景；只与 write_get_mth 配对
     *       使用，逐占逐提
     * @note 返回 void 的前提：写线程不在填充中异常终止（违约则提交链
     *       卡住，只能 reset_wrpos 收拾）
     */
    void write_cmt_mth(int64 getpos, int32 len);

    /**
     * @brief 写入数据到队列（多线程模式，一步式）
     *
     * 现实操作：占位、写牌、拷数据、发布、提交检查一步完成。提交检查
     * 与两步接口同一条运行时规则：扫链一轮，等不到前沿就离开——返回时
     * 本段可能尚未提交（由在填的前任收尾扫链或后到的提交者发布，读者
     * 在提交链闭合后最终可见）；无判死丢弃，不存在需要重写的失败路径。
     *
     * @param[in] userdata 要写入的用户数据
     * @param[in] len 数据长度
     * @return int64 >0表示写入的位置（已占位已发布，可能尚未提交），
     *         0表示队列已满；<0为错误码（LBERR_ARGV_WRONG=长度非法或装不进环）
     * @note 适用于单进程内多线程并发写入场景
     */
    int64 write_mth(const char *userdata, int32 len);

    /**
     * @brief 提交读取操作（指定位置，多线程模式）
     *
     * 现实操作：多线程读端并发推进读位置（CAS，只前进不后退）。
     *
     * @param[in] next_pos 下一个位置（read_get 返回位置经 next_pos 折算）
     * @note 适用于多线程并发读取场景；与 read_get(o_data, read_pos)
     *       位置式读配对使用（多线程各自读、提交合并推进），不可与
     *       read_cmt(len) 长度式提交混用（见 read_cmt(int32) 注）
     * @note 多读者安全配方与 que_seq_buf 同式：各读者独立游标，第三方
     *       遍历取最小值提交（水位线永不越过任一在读读者，在读格子不
     *       被写者复用）；pop_mth 抢段式读自带按序放行（抢到没拷完别人
     *       推不过 rdcmt），无需本配方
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
     * @brief 弹出数据并复制到输出缓冲区（多线程模式）
     *
     * 现实操作：多线程读者先在 rdpos 上 CAS 抢段（各抢各的整段货，
     * 抢段长度从段头部的 mem_len 得知），校验内存装得下后按头部
     * user_len 拷走数据，再按抢段先后顺序推进 rdcmt（与写侧顺序提交
     * 同型）。抢段位置停在缝边（roundend，回绕空洞）时把缝当零长
     * 虚拟段抢走（CAS 跳到环首、按序推 rdcmt 过缝、不拷数据），再继续
     * 抢真段——缝里旧字节不是本圈段头。
     *
     * @param[in] o_buf 输出缓冲区
     * @param[in] buf_size 缓冲区大小（字节）：必须不小于所抢段头部的
     *            user_len，否则报错返回（不抢段、不拷贝、不推进）
     * @return int64 >0表示弹出的位置；0表示队列为空；
     *         <0为错误码（LBERR_ARGV_WRONG=参数非法；
     *         LBERR_OBJ_NUM_LIMIT=缓冲区装不下当前段）
     * @note 适用于多线程并发读取场景
     * @note pop 系读（pop/pop_mth：先在 rdpos 抢段再按序推进 rdcmt）与
     *       read_get/read_cmt 系读不可混用——后者直接推进 rdcmt，会越过
     *       已抢走的段：正在拷贝的段被回收（数据撕裂）、抢段者的
     *       rdcmt 轮空卡链，并破坏 rdpos ≥ rdcmt 不变式。一个队列实例
     *       的读者要么全走 pop 系，要么全走 read 系
     * @note 抢段后线程异常终止会使 rdcmt 卡住（后续读者忙等、空闲空间
     *       冻结，违约），只能 reset_rdpos 收拾（其对账会跳过死抢段）
     */
    int64 pop_mth(void *o_buf, int32 buf_size);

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
     * 现实操作：查传送带上还剩多少空位（字节，考虑多线程在途占位）。
     *
     * @return int64 可用的空闲字节数量（未挂接时返回 0）
     */
    FORCE_INLINE int64 get_free() const
    {
      if (unlikely(NULL == head))
        return 0;
      int64 tcmt = atomic_load64(&head->wrcmt);
      int64 tpos = atomic_load64(&head->wrpos);
      return (mask + 1 - (tcmt > tpos ? tcmt : tpos) + atomic_load64(&head->rdcmt));
    }

    /**
     * @brief 获取队列已使用空间数量
     *
     * 现实操作：查传送带上已占多少（字节，含占位未提交的在途段）。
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
     * 现实操作：按期望容量折算环形缓冲字节数（2 的幂）。共享内存版
     * 头部另需 sizeof(que_comm_head) 字节。
     *
     * @param[in] que_size 期望的队列大小
     * @return int64 实际需要的缓冲区大小
     */
    static int64 need_buf_size(int64 que_size);

    /**
     * @brief 初始化队列（内部自动申请内存：new/malloc 路径）
     *
     * 现实操作：立起一条新传送带——头部与环形缓冲一次申请成连续一块
     * [que_comm_head | 环形缓冲]，头部与缓冲整体清零（头的 seq=0 永远
     * 对不上任何扫描位置，天然防旧账），is_init 最后置位。
     *
     * @param[in] que_size 队列容量（字节），按 2 的幂向上取整定容
     * @param[in] align_byte 段起点对齐字节数：必须为 8 到 CACHE_ALIGN_SIZE
     *            之间的 2 的幂（推荐 8 或 16），且按它对齐后的最小元素
     *            须装得进折算容量，否则返回参数错误。对齐对象是段起点
     *            （16 字节牌），数据载荷对齐上限 16——不能按 32/64 载荷
     *            对齐选用（数据对齐限制见文件头）
     * @return int32 0=成功；LBERR_ARGV_WRONG=参数非法（含对齐值越界、
     *         容量与对齐不匹配）；LBERR_MEM_ALLOC_FAIL=内存申请失败
     *
     * @note 已初始化时静默返回 0，重复 init 须先 close()
     * @note 严重警告：本接口只允许单线程调用，且不可与任何读写、
     *       reset_wrpos/reset_rdpos、close 并发——init 会重建头部与
     *       全部位置计数器，并发调用导致数据错位与静默损坏
     */
    int32 init(int64 que_size, int32 align_byte = 8);

    /**
     * @brief 初始化队列（共享内存：外部传入头部与缓冲区）
     *
     * 现实操作：在共享内存上立起/恢复传送带。头部 is_init 未置位视为
     * 全新内存：头部与环形缓冲整体清零后立头，is_init 最后置 1；置位
     * 视为已有队列：不重建结构，挂接参数对账通过后按身份收拾位置。
     *
     * 共享内存布局：头部与缓冲由外部申请布局。容量即 design_size
     * （字节，与内部申请版同口径按 2 的幂向上取整定容，容量不从内存
     * 大小反算）；que_size 只校验装得下取整后的容量（缓冲可以给大，
     * 首用记入头部 mem_size，此后各次挂接须传同一供给值）。头部首址
     * 按 alignof(que_comm_head) 对齐（int64 计数器做原子访问，错位会
     * 踩坏原子操作）；缓冲起点按 align_byte 对齐即可——段头（int64
     * 原子访问）需 ≥8、段起点按 align_n 对齐（≤ 缓存行大小，不必行
     * 对齐）。
     *
     * @param[in] mem_head 共享内存中的队列头部（que_comm_head）
     * @param[in] mem_que 共享内存中的环形缓冲区起点（按 align_byte 对齐）
     * @param[in] que_size 队列缓冲区大小（字节，只校验装得下取整容量，
     *            可以给大；首用记入头部 mem_size，此后各次挂接须传
     *            同一供给值）
     * @param[in] design_size 设计容量（字节，按 2 的幂向上取整定容；
     *            已有队列时取整结果须与初建容量一致——挂接双方须一致）
     * @param[in] is_continue 恢复模式：0=完全重置（写侧计数归初始位、
     *            整个环形缓冲清零，内容全部作废——仅 proc_flag=0 单
     *            进程挂接生效），1=继续（保已提交内容，收拾死占位）；
     *            proc_flag=2（读进程）不使用
     * @param[in] align_byte 段起点对齐字节数：必须为 8 到 CACHE_ALIGN_SIZE
     *            之间的 2 的幂，且对齐后的最小元素须装得进折算容量
     *            （数据对齐限制见文件头，不满足报参数错误）；全新内存时
     *            生效；已有队列须与初建一致，不一致报错
     * @param[in] proc_flag 进程模式标识：0=单进程读写（默认），恢复时
     *            写读两侧都收拾（清未提交区防流水号重用误认）；1=多
     *            进程读场景的单写进程；2=读
     *            进程，不碰任何位置计数器，只等写进程把头部立起
     *            （约 10 秒超时）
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
     * CACHE_ALIGN_SIZE（丢弃全部已写内容）并把整个环形缓冲清零——
     * 旧段头的 seq 与新流水号重叠时会在扫链中整段冒充已发布、把上一
     * 轮残留数据泄漏给读者，必须清（数据同时作废，等于清空重来）；
     * 继续（is_continue=1，或多进程场景——完全重置不可用，一律按继续
     * 处理）：保住已提交内容，先把 wrpos 拉回 wrcmt 之前清零未提交区
     * 对应的格子（wrpos 拉回后这段流水号会重新分配，旧段头的 seq 恰好
     * 等于未来扫描位置，必须擦掉防误认），再对齐写位置。可用于写者
     * 重启恢复/写侧应急。
     *
     * @param[in] is_continue 0表示完全重置（清空重来），1表示继续（保
     *            已提交内容，收拾死占位）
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
     * 超过写提交的压回写提交，低于初始位的抬回初始位；再对账：继续
     * 模式按 rdpos/rdcmt 较大值对齐——pop_mth 抢段在途的死抢段跳过；
     * 完全重置对齐到写提交）。可用于不再读时应急处理。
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
    que_ccw_buf() : head(NULL), mask(0), pbuf(NULL) {}

    /**
     * @brief 析构函数，自动调用 close() 释放资源
     *
     * 现实操作：对象销毁时收摊——内部申请版整块释放（close 可重入，
     * 已手动收摊过则直接返回）。
     */
    ~que_ccw_buf() { close(); }

    /** @brief 禁用拷贝构造函数（头部与缓冲地址为实例私有绑定） */
    que_ccw_buf(const que_ccw_buf &) = delete;
    /** @brief 禁用拷贝赋值操作符 */
    que_ccw_buf &operator=(const que_ccw_buf &) = delete;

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
    FORCE_INLINE char *get_user_data() const
    {
      if (unlikely(NULL == head))
        return NULL;
      return head->userdata;
    }

  protected:
    que_comm_head *head; ///< 队列的描述控制结构指针
    int64 mask;          ///< 头部掩码的缓存（环形容量-1），init 后不变
    char *pbuf;          ///< 环形数据缓冲区指针：内部申请版指向块内头部之后，共享内存版指向外部传入的缓冲区

    /**
     * @brief 初始化队列头部参数设置
     *
     * 头部整体清零后设置基础参数（读写位置、掩码、对齐值）。仅在全新
     * 内存路径调用，恢复路径不走此函数。is_inshm/is_init 由各
     * init 调用方收尾设置；mem_size 登记缓冲供给值（外部挂接=本次传入
     * 的 que_size，可给大；内部申请=自申请环形缓冲的实际大小，恰为
     * 取整容量）——挂接对账按供给值精确互核（两次输入一致性）。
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
     * 拒）。任一不符说明挂接参数与初建参数不一致，报错拒绝挂接。仅在
     * head 已指向待查头部时调用。
     *
     * @param[in] tsize 期望的缓冲区容量（2 的幂，design_size 取整）
     * @param[in] align_byte 期望的对齐字节数
     * @param[in] que_size 本次挂接传入的缓冲大小（字节）
     * @return bool true=三项全部一致；false=任一不符
     */
    bool check_head(int64 tsize, int32 align_byte, int64 que_size);

    int64 check_write_pos(int64 startpos, int64 endpos);
    /**
     * @brief 发布后的提交检查（write_cmt_mth/write_mth 共用核心）
     *
     */
    int64 check_write_cmt(int64 getpos);

    /**
     * @brief 清零未提交区对应的环形缓冲格子
     *
     * 现实操作：把 [from_pos, to_pos) 覆盖的格子擦干净（牌子全置
     * seq=0）。reset_wrpos 把 wrpos 拉回 wrcmt 后，这段流水号会重新
     * 分配——旧牌子的 seq 恰好等于未来扫描位置，必须擦掉防误认。
     * 该区只有未提交/已死的数据，无已提交可读内容。
     *
     * @param[in] from_pos 起始位置（含）
     * @param[in] to_pos 结束位置（不含）
     */
    void clear_uncommit(int64 from_pos, int64 to_pos);
  };

} // namespace lb_common
