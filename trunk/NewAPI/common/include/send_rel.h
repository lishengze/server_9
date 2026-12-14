#pragma once

/**
 * @file send_rel.h
 * @brief TCP 发送方可靠消息仓模块（按用户框架实现：两队列两线程+重放兜底）
 *
 */

#include "aio_tcp.h"
#include "comm_errno.h"
#include "comm_sys.h"
#include "matomic.h"
#include "que_ccw_buf.h"
#include "simple_thread.h"
#include "wait_poll.h"

#include <fcntl.h>
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <new>

namespace lb_common
{
  constexpr int32 SEND_REL_FILE_MAX_LINE = (256 << 10); // 单个数据文件中最大消息个数
  constexpr int32 SEND_REL_FILE_WRITE_BAT = 4096;       // 小消息合并写文件的缓冲字节数
  constexpr int32 SEND_REL_INDEX_BAT_NUM = 128;         // 每个索引锚点中的消息数量
  constexpr int32 SEND_REL_INDEX_CACHE_MAX = 2048;      // 最大缓存的索引锚点数量=256k 个消息索引,保证可缓存单个数据文件的消息
  constexpr int32 SEND_REL_FILE_PATH_LEN = 128;
  constexpr int32 SEND_REL_FILE_NAME_LEN = 128;
  constexpr int32 SEND_REL_MAX_MSG_LEN = 65536;      // 最大消息长度
  constexpr int32 SEND_REL_QUE_MIN_SIZE = (8 << 20); // 队列最小大小，若大消息较多，建议最小64M

  /**
   * @brief 仓的共享内存账本（存可靠队列 userdata，跨重启存活，24B≤48B）
   *
   * 现实对象：发送线程、写文件线程各自在共享可靠队列中的处理位置，以及发送线程下一条消息的号。
   * 冻结期间写线程可以继续处理消息，队列回收位置停在冻结点。
   */
  struct send_rel_attr
  {
    int64 sender_pos; ///< 发送线程已处理到的队列位置（下一条待处理槽，本条发送或跳过直发后更新）
    int64 writer_pos; ///< 写线程下一条要处理的队列位置，文件停写后仍继续推进。
    int64 seqno;      ///< 发送线程下一条可靠消息的号，从 1 开始。
  };

  /**
   * @brief 可靠队列记录头：每条可靠消息的序号、长度和类型
   *
   * 现实对象：可靠队列中一条消息的记录头。紧随队列段头，用户消息从本头之后开始。
   */
  struct send_rel_qhead
  {
    int64 seqno; ///< 0=未盖号（生产初值）；>0=已盖号终态；-1=已消费（落文件收账毒化）
    int32 len;   ///< 用户消息长度
    int32 type;  ///< 可靠队列只存消息，类型为 0。
  };

  /// 现实对象：尽力队列中的消息或控制通知的记录头。
  struct send_unrel_qhead
  {
    ///< 0=消息；1=重传事件（内容为重传起始序号）；2=关闭链接（内容为空）
    int32 type;
    int32 len;
  };

  /**
   * @brief WAL 文件记录头：文件内每条记录前的 16 字节账
   *
   * 现实对象：留底房里每件货的入库牌——文件里没有队列段头，长度账必须
   * 随记录自带：msg_len 记货物本身字节，mem_len 记消息区垫到 8 对齐后
   * 的占宽（含尾垫），两者互核可识坏账。文件记录布局
   * [本头16B | 用户消息 | 尾垫至8对齐]，步进 = 16 + mem_len。
   */
  struct send_rel_file_head
  {
    int64 seqno;   ///< 可靠号（文件内恒>0；-1 毒化只发生在队列侧）
    int32 msg_len; ///< 用户消息字节数（不含尾垫）
    int32 mem_len; ///< 消息区8字节对齐后长度（含尾垫；步进口径）
  };

  /**
   * @brief WAL 锚点：每批一锚，常驻内存，重传起点定位用
   *
   * 现实对象：一批连续的 128 条可靠消息在数据文件中的位置和总字节数。
   */
  struct send_rel_anchor
  {
    int64 seqno;    ///< 批首 seqno（定位键）
    int32 mem_size; ///< 批内写入文件的总大小，8字节对齐
    int32 file_no;  ///< 批所在文件编号
    int64 file_off; ///< 批头在文件内偏移
  };

  /// 现实对象：发送线程重传时打开的文件、读到的位置和待发的完整消息。
  struct send_rel_file_reader
  {
    send_rel_anchor pos{};          ///< 本次定位的锚点，文件编号 0 表示尚未定位。
    int32 read_fd = -1;             ///< 当前读数据文件fd，fd <0 ，表示没定位打开过数据文件
    int32 read_len = 0;             ///< 本次读取到 buf 的长度
    int64 read_max_seqno = 0;       ///< 本次读取的最大序号，下一次+1开始
    int64 read_file_off = 0;        ///< 本次读取到的文件off
    char buf[SEND_REL_MAX_MSG_LEN]; ///< 去除send_rel_file_head 的真实的多个消息，每个消息必须完整

    /// 现实操作：关闭重传文件并清除本次读取的位置。
    void close()
    {
      if (read_fd >= 0)
      {
        ::close(read_fd);
        read_fd = -1;
      }
      pos = {};
      read_max_seqno = 0;
      read_len = 0;
      read_file_off = 0;
    }
  };

  // 落地文件的操作
  // 每满 128 条消息，即使缓冲区不足 4K，也先 write 数据文件，再 write 这批的索引。
  // 当前文件满行且索引写完后才能创建下一文件。进程崩溃后从文件的有效末尾续写。
  // 现实对象：一组连续编号的数据文件和这组文件共用的索引。
  class send_rel_file
  {
  private:
    int32 cur_file_no;                       ///< 当前数据文件编号，从 1 开始
    int32 cur_line;                          ///< 已写入的文件行数
    int32 buf_used;                          ///< buf 已写入大小
    int32 data_fd;                           ///< 数据文件fd
    int64 write_seqno;                       ///< 已刷新写入文件的seqno，原子操作
    int64 next_seqno;                        ///< 下一条待收消息的序号，从 1 开始连续递增，-1 表示序号用尽
    char write_buf[SEND_REL_FILE_WRITE_BAT]; ///< 等待写入数据文件的完整记录
    ///< 当前锚点的数组的位置=（anchor_start + anchor_num）%SEND_REL_INDEX_CACHE_MAX
    int64 write_anchor_seqno;                          ///< 当前批首条消息序号
    int32 write_anchor_num;                            ///< 当前批已收下的消息数，含写缓冲中的记录
    int32 write_anchor_memsize;                        ///< 当前批记录总字节数，含记录头和尾垫
    int64 write_anchor_fileoff;                        ///< 当前锚点已写入文件的起始位置
    atomic_lock anchor_lock;                           ///< 锚点表互斥
    int32 anchor_fd;                                   ///< 索引锚点文件fd，只有一个
    int32 anchor_start;                                ///< 有效锚点的起始位置
    int32 anchor_num;                                  ///< 有效锚点的数量
    send_rel_anchor anchors[SEND_REL_INDEX_CACHE_MAX]; ///< 锚点环形数组
    char prename[256];                                 ///< 文件路径+文件名前缀

    // ---- 实现域工具（私有机械，非设计面） ----
    /// 打开数据文件（file_flag,0- 读写打开，1-读写+不存在则创建，2-只读）
    int32 open_data(int32 file_no, int32 file_flag);
    /// 将缓冲中的记录顺序写入数据文件，成功后发布末尾位置和序号
    int32 flush_data_buf();
    int32 flush_anchor();
    void reset_files();

  public:
    /**
     * @brief 构造：全状态复位（fd 无效、游标零位）
     */
    /// 现实操作：准备一组尚未打开的数据文件和索引。
    send_rel_file();

    /**
     * @brief 析构：关文件收摊（自动 close）
     */
    /// 现实操作：刷新缓冲并关闭文件。
    ~send_rel_file();

    /// 现实操作：把本轮收下的消息写进文件，满批时一并写入索引。
    int32 flush_all();

    /// 现实操作：停止追加数据和索引，保留已写完整的消息供重传。由初始化或写线程调用。
    void stop_writing(int32 errcode);

    /// 现实操作：查询已经写进数据文件的最大可靠号。
    inline int64 max_write_seqno() const
    {
      return atomic_load64(&write_seqno);
    }
    /// 现实操作：收下下一条可靠消息。1 表示有数据已刷出，0 表示已收下或已写过。
    int32 write_data(char *pdata, int32 data_len, int64 seqno);
    /// 现实操作：打开连续编号的数据文件和对应索引，从有效末尾恢复。
    int32 init_file(const char *file_path, const char *file_prename,
                    int32 is_continue);
    /// 现实操作：从指定号起读取完整消息，返回去掉记录头和填充后的总字节数。
    int32 read_data(send_rel_file_reader &o_reader, int64 start_seqno, int32 max_msglen = SEND_REL_MAX_MSG_LEN);

    /**
     * 现实操作：刷出待写消息并关闭数据文件和索引。
     */
    void close();
  };

  /// 现实对象：业务方的消息处理接口，由调用方持有，直到发送仓关闭。
  class send_rel_op
  {
  public:
    /// 现实操作：首次给可靠消息编号时，将序号写进业务方自己的消息头。
    virtual void set_seqno(char *msg, int32 len, int64 seqno) = 0;
    /// 现实操作：通知业务方一条尽力消息发送失败。消息地址仅在回调期间有效。
    virtual void on_msg_failed(const char *msg, int32 len, int32 err) = 0;
    /// 现实操作：通知业务方重传停止，并给出第一条未确认发全的消息序号。
    virtual void on_resend_failed(int64 seqno, int32 err) = 0;
    virtual ~send_rel_op() = default;
  };

  /// 现实对象：把已编号的可靠消息写进文件并回收对应队列空间的线程。
  class send_rel_writer : public simple_thread
  {
  public:
    /// 现实操作：准备落文件线程的读写位置和冻结状态。
    send_rel_writer();
    /// 现实操作：停止落文件线程并等待退出。
    ~send_rel_writer();
    /// 现实操作：从文件末号和队列中仍保留的记录恢复两个线程的起点。
    int32 init(que_ccw_buf *pq, send_rel_attr *pattr, send_rel_file *pfile,
               int32 cpu_id = -1, int32 tpollms = 5);
    /// 现实操作：启动落文件线程。
    int32 start();
    /// 现实操作：等待落文件线程退出。
    void stop();
    /// 现实操作：通知落文件线程有消息可写。
    void wake_writer() { trigger(); }
    /// 现实操作：请求保留队列空间，供发送线程读原消息重传。
    void stop_cmt();
    /// 现实操作：查询已保留的第一条可靠号，尚未确认时返回零。
    int64 get_stop_seqno();
    /// 现实操作：重传结束后允许落文件线程继续回收。
    void re_cmt();
    /// 现实操作：查询队列可读的第一个可靠号。
    int64 get_cmt_seqno() const { return atomic_load64(&cmt_seqno); }
    /// 现实操作：写入一批已处理的消息，符合回收条件时提交队列。
    void do_work() override;
    /// 现实操作：检查是否还有消息可写或回收请求待处理。
    bool need_work() override;

  protected:
    int64 stop_seqno; ///< 落文件线程发布：0=未确认，正值=冻结后保留的第一条可靠号。
    atomic_lock stop_lock;
    int32 need_stop_cmt; ///< 发送端独写：1=请求保留队列，0=允许回收。
    que_ccw_buf *que;
    send_rel_attr *attr;
    send_rel_file *wal;
    int64 cmt_seqno;  ///< 当前队首可读的第一条可靠号。
    int64 keep_size;  ///< 保存不提交的大小，que_size/4
    int64 file_wrpos; ///< 写入文件成功时的队列位置 <= 文件中 write_seqno 对应的位置

    void check_cmt_read();
    bool set_stop_seqno();
  };

  class send_rel;
  /// 现实对象：给消息编号、从 TCP 发出消息并按请求重传的发送线程。
  class send_rel_sender : public simple_thread
  {
  public:
    /// 现实操作：准备发送线程的通道和重传读器。
    send_rel_sender();
    /// 现实操作：停止发送线程并归还所持连接与文件。
    ~send_rel_sender();
    /// 现实操作：挂接两条队列、文件和业务回调，设置单条消息长度上限。
    int32 init(que_ccw_buf *pq_unrel, que_ccw_buf *pq_rel, send_rel_attr *pattr,
               send_rel_file *pfile, send_rel_writer *pwr, send_rel_op &callbacks,
               int32 cpu_id, int32 tpollms, int32 message_limit);
    /// 现实操作：启动发送线程。
    int32 start();
    /// 现实操作：等待发送线程退出。
    void stop();
    /// 现实操作：发送仓关闭时归还通道引用并关闭重传文件。
    void close();
    /// 现实操作：持有本次 TCP 连接，唤醒发送线程。
    int32 attach_ch(tcp_buf_ch *p);
    /// 现实操作：查询已编号的最大可靠号。
    int64 get_max_seqno() const
    {
      return attr ? atomic_load64(&attr->seqno) - 1 : 0;
    }
    /// 现实操作：查询允许入队的最大用户消息字节数。
    int32 get_max_msglen() const { return max_msglen; }
    /// 现实操作：处理尽力消息、重传和正常可靠发送。
    void do_work() override;
    /// 现实操作：检查是否收到新消息或控制通知。
    bool need_work() override;

  protected:
    friend class send_rel;

    que_ccw_buf *unrel_que;
    int32 unrel_once_num;
    int32 rel_once_num;
    que_ccw_buf *rel_que;
    send_rel_attr *attr;
    tcp_buf_ch *pch; ///< 当前发送使用的 TCP 连接，持有一份引用。
    send_rel_op *op; ///< 业务方提供的写号与失败通知接口。
    send_rel_file *wal;
    send_rel_writer *pwriter;
    int64 resend_start; ///< 下一条待重传号，零表示没有重传。
    int32 max_msglen;
    int32 read_fail_count;
    send_rel_file_reader reader;

    void detach_ch();
    void end_resend(int32 error);
    // 返回是否处理结束，未结束，应继续投递重传事件
    bool deal_resend(tcp_buf_ch &ch);
    int32 post_event(int32 type, int64 seqno);
  };

  /**
   * @brief 可靠发送仓门面（外部发送者的"一个 aio tcp 类 + 本类"中的本类）
   *
   * 现实对象：仓的柜台。外部持有它一个——生产线程经它入队（转交发货工
   * 人的队列），通道挂/摘、续传请求经它转交，两个工人（发送
   * 线程/WAL 线程）由它启停。init 含全部故障恢复；close 不删 shm 不删
   * 文件（重启续用）。
   */
  class send_rel
  {
  public:
    /**
     * @brief 入可靠队列（单生产线程）
     *
     * 现实操作：把一件完整消息（号字段空着）摆上可靠队列传送带。
     */
    int32 enqueue_rel(const char *pmsg, int32 len);

    /**
     * @brief 入可靠队列（多生产线程并发）
     *
     * 现实操作：多生产线程并发把消息摆上可靠队列传送带。
     */
    int32 enqueue_rel_mth(const char *pmsg, int32 len);

    /**
     * @brief 入不可靠事件消息队列（多生产线程并发）
     *
     * 现实操作：多生产线程并发把消息摆上尽力队列传送带。
     */
    int32 enqueue_unrel_mth(const char *pmsg, int32 len);

    /**
     * @brief 挂接 tcp_buf_ch；已有连接尚未摘除时返回 LBERR_OBJ_HAVE_EXIST。
     *
     * 现实操作：持有该连接的一份引用，用于发送消息。
     */
    int32 attach_ch(tcp_buf_ch *p) { return sender.attach_ch(p); }

    /**
     * @brief 投递关闭通知，发送线程处理后归还连接引用。
     *
     * 现实操作：投递关闭通知。队列满时立即返回 LBERR_OBJ_IS_FULL，可重试。
     */
    int32 detach_ch();

    /**
     * 现实操作：请求从指定可靠号开始补发。队列满时立即返回 LBERR_OBJ_IS_FULL，可重试。
     */
    int32 req_resend(int64 start_seqno);

    /**
     * @brief 已盖章最大号（重传积压期盖章照常，此值≠已上线号）
     *
     * 现实操作：报发号筒当前发到几号。
     */
    int64 max_send_seqno() const { return sender.get_max_seqno(); }

    /// 现实操作：查询数据文件已写入的最大消息号。
    int64 max_write_seqno() const { return rel_file.max_write_seqno(); }

    /**
     * @brief 建仓（含故障恢复；启动前单线程调用一次）
     * 现实操作：恢复可靠队列和数据文件，设置两种队列允许写入的单条消息上限（1～65536 字节）。
     *
     * @return int32 0=成功；负值=错误码
     */
    int32 init(const char *file_path, const char *file_prename,
               que_comm_head *rel_qhead, char *rel_qdata,
               int64 rel_mem_size, int64 rel_design_size,
               send_rel_op &callbacks, int64 unrel_que_size,
               int32 sender_cpuid, int32 writer_cpuid,
               int32 pollms, int32 max_msglen,
               int32 is_continue);

    /// 现实操作：启动发送和落文件线程。
    int32 start();

    /// 现实操作：停止两个线程。
    void stop();

    /// 现实操作：关闭发送仓并保留共享队列和数据文件。
    void close();

    /**
     * @brief 构造：共享内存句柄与映射全空
     *
     * 现实操作：造出柜台本体，两个工人就位、地契全空。
     */
    send_rel() = default;

    /**
     * @brief 析构：自动收摊
     *
     * 现实操作：拆柜台——自动停线程、关文件、解挂由调用方提供的共享队列。
     */
    ~send_rel() { close(); }

    send_rel(const send_rel &) = delete;
    send_rel &operator=(const send_rel &) = delete;

  protected:
    que_ccw_buf rel_que;    ///< 可靠消息队列挂接柄
    que_ccw_buf unrel_que;  ///< 不可靠消息队列挂接柄
    send_rel_sender sender; ///< 发送线程引擎
    send_rel_writer writer; ///< 落文件线程引擎
    send_rel_file rel_file;
  };

} // namespace lb_common
