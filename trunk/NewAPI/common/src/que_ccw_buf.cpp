
#include "que_ccw_buf.h"

#include "comm_errno.h"
#include "mutils.h"
#include <cstring>
#include <sched.h>

namespace lb_common
{

  // align_byte 合法性：8 到 CACHE_ALIGN_SIZE 之间的 2 的幂（下界与
  // que_seq_buf 同一裁定）。上界依据：缓冲起点只保证 CACHE_ALIGN_SIZE
  // 对齐、位置计数器从 CACHE_ALIGN_SIZE 起步、环形容量是 2 的幂——更大
  // 的对齐值这条链上兑现不了，静默放行会让调用方误以为拿到了所传的
  // 对齐，故越界直接判非法（init 报参数错误）
  static inline bool is_valid_align_byte(int32 align_byte)
  {
    return (align_byte >= 8) && (align_byte <= CACHE_ALIGN_SIZE) &&
           ((align_byte & (align_byte - 1)) == 0);
  }

  int64 que_ccw_buf::write_get(char *&o_data, int32 len)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    if (unlikely(len <= 0 || (int64)len >= mask))
      return LBERR_ARGV_WRONG;

    int32 tlen = ALIGN_UP(len + sizeof(ccw_qit_head), head->align_n);
    int64 tc = atomic_load64(&head->wrcmt);
    if (unlikely(tc + tlen - atomic_load64(&head->rdcmt) > mask))
      return 0;

    int64 wr = (tc & mask);
    // 保证不会写到末尾反转，wr 永远不会为0
    if (likely(wr + tlen <= mask))
    {
      o_data = (pbuf + wr + sizeof(ccw_qit_head));
    }
    else
    {
      tc += (mask + 1 - wr);
      if (unlikely(tc + tlen - atomic_load64(&head->rdcmt) > mask))
        return 0;
      o_data = (pbuf + sizeof(ccw_qit_head));
    }
    return tc;
  }
  int64 que_ccw_buf::write(const char *userdata, int32 len)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    if (unlikely(len <= 0 || (int64)len >= mask))
      return LBERR_ARGV_WRONG; // 参数类运行时检查（与 seq_buf 统一裁定）：长度非法或装不进环

    int32 tlen = ALIGN_UP(len + sizeof(ccw_qit_head), head->align_n);
    int64 tc = atomic_load64(&head->wrcmt);
    if (unlikely(tc + tlen - atomic_load64(&head->rdcmt) > mask))
      return 0;

    ccw_qit_head *thead;
    int64 wr = (tc & mask);
    // 保证不会写到末尾反转，wr 永远不会为0
    if (likely(wr + tlen <= mask))
    {
      thead = (ccw_qit_head *)(pbuf + wr);
      thead->seq = tc;
      thead->user_len = len;
      thead->mem_len = tlen;
      std::memcpy((pbuf + wr + sizeof(ccw_qit_head)), userdata, len);
    }
    else
    {
      int64 tn = tc + (mask + 1 - wr);
      if (unlikely(tn + tlen - atomic_load64(&head->rdcmt) > mask))
        return 0;
      // 跳缝落位：先记缝（roundend=拉回前的提交前沿），再放数据
      atomic_store64(&head->roundend, tc);
      tc = tn;
      thead = (ccw_qit_head *)pbuf;
      thead->seq = tn;
      thead->user_len = len;
      thead->mem_len = tlen;
      std::memcpy((pbuf + sizeof(ccw_qit_head)), userdata, len);
    }
    atomic_store64(&head->wrcmt, tc + thead->mem_len);
    return tc;
  }

  int64 que_ccw_buf::write_get_mth(char *&o_data, int32 len)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    if (unlikely(len <= 0 || (int64)len >= mask))
      return LBERR_ARGV_WRONG;

    int32 tlen = ALIGN_UP(len + sizeof(ccw_qit_head), head->align_n);

    do
    {
      int64 wr = atomic_load64(&head->wrpos);
      if (unlikely(wr + tlen - atomic_load64(&head->rdcmt) > mask - (int64)sizeof(ccw_qit_head)))
      {
        return 0;
      }

      int64 t;
      int64 ret;
      int64 toff = (wr & mask);
      if (likely(toff + tlen <= mask - (int64)sizeof(ccw_qit_head)))
      {
        t = wr + tlen;
        ret = wr;
      }
      else
      {
        ret = wr + (mask + 1 - toff);
        t = ret + tlen;
        if (t - atomic_load64(&head->rdcmt) > mask - (int64)sizeof(ccw_qit_head))
        {
          return 0;
        }
      }

      ccw_qit_head *thead = (ccw_qit_head *)(pbuf + (ret & mask));
      // 拿写侧占位锁：竞争即重装（失败退回循环头重新 load 前沿）——不
      // 原地自旋等锁占缓存行，持锁者的临界区仅复核+清牌+推进几条指令
      int32 tlk = 0;
      if (unlikely(!atomic_cas32_weak(&head->wlock, &tlk, 1)))
        continue; // 锁被抢走：重装 wrpos 重来
      if (unlikely(atomic_load64(&head->wrpos) != wr))
      {
        atomic_store32(&head->wlock, 0);
        continue;
      }

      if ((ret & mask) == 0)
      {
        ccw_qit_head *roundhead = (ccw_qit_head *)(pbuf + (wr & mask));
        roundhead->seq = 0; // 跳缝缝边格同样普通清写（同下，wrpos 携带可见性）
        atomic_store64(&head->roundend, wr);
        atomic_memory_fence();
      }
      // 清牌 → 推进占位：顺序不可变。seq 清零是普通写，可见性由紧随
      // 的 wrpos 推进（atomic RELEASE）统一携带——release 保证程序序
      // 在前的所有写（含普通写）先于本写可见，观察到 wrpos 推进者必已
      // 见到 seq=0，旧字节进不了扫链视野。格上字段的可见性由两级发布
      // 点携带：清牌由 wrpos 推进（RELEASE），长账与载荷由发布（seq 的
      // RELEASE，见 write_cmt_mth）
      thead->seq = 0;
      atomic_store64(&head->wrpos, t);
      // 解锁（RELEASE）：推进先于解锁可见
      atomic_store32(&head->wlock, 0);

      // 长账锁外写：扫链收段只认 seq（此刻=0 在填），读不到长账；
      // 发布（seq=流水号）在其后，x86 TSO 下"长账→seq"的普通写顺序
      // 对外恒定，扫链先读 seq 再读 mem_len（load 序不重排）必见本对
      thead->user_len = len;
      thead->mem_len = tlen;

      o_data = (pbuf + (ret & mask) + sizeof(ccw_qit_head));
      return ret;
    } while (1);
  }

  void que_ccw_buf::write_cmt_mth(int64 getpos, int32 len)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    assert(len > 0 && (int64)len < mask && getpos > 0);

    // 发布自己的牌子：数据已齐,已写好（atomic RELEASE——release 携带
    // 程序序在前的所有写：长账与载荷随之可见；扫链 acquire 读到本值即
    // 与发布者建立同步，按序读长账必见全一对）
    ccw_qit_head *thead = (ccw_qit_head *)(pbuf + (getpos & mask));
    atomic_store64(&thead->seq, getpos);
    atomic_seq_fence();

    check_write_cmt(getpos);
  }

  int64 que_ccw_buf::check_write_cmt(int64 getpos)
  {
    int32 tctl = 0;
    int64 endpos = atomic_load64(&head->wrpos);
    int64 wr = getpos; // atomic_load64(&head->wrcmt);

    // 每个写者必须全量检查提交,抢占提交成功者，继续
    while (1)
    {
      if (unlikely(wr >= endpos))
      {
        int64 tw = atomic_load64(&head->wrpos);
        if (tw <= endpos)
          break;
        endpos = tw;
        tctl = 0;
        continue;
      }

      int64 cur = atomic_load64(&head->wrcmt);
      if (likely(cur == wr))
      {
        int64 cmt = check_write_pos(wr, endpos);
        if (cmt == cur)
          return getpos;
        if (likely(atomic_cas64(&head->wrcmt, &wr, cmt)))
        {
          wr = cmt;
          tctl = 0;
        }
        continue;
      }
      else if (cur < wr)
      {
        if ((wr & mask) == 0)
        {
          wr = cur;
          tctl = 0;
          continue;
        }
        break;
      }
      else if (tctl == 1)
      {
        break;
      }
      tctl = 1;
      wr = cur;
    }
    return getpos;
  }

  int64 que_ccw_buf::check_write_pos(int64 startpos, int64 endpos)
  {
    int64 wr = startpos;

    // 每个写者必须全量检查提交,抢占提交成功者，继续
    while (wr < endpos)
    {
      ccw_qit_head *thead = (ccw_qit_head *)(pbuf + (wr & mask));
      int64 seq = atomic_load64(&thead->seq);
      if (likely(seq == wr))
      {
        wr += atomic_load32(&thead->mem_len);
      }
      else if ((wr & mask) <= (endpos & mask))
      {
        // 没有反转下一轮
        break;
      }
      else
      {
        // 反正下一轮
        if (wr != atomic_load64(&head->roundend))
          break;
        wr += (mask + 1 - (wr & mask));
      }
    }
    return wr;
  }

  int64 que_ccw_buf::write_mth(const char *userdata, int32 len)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    if (unlikely(userdata == NULL || len <= 0 || (int64)len >= mask))
      return LBERR_ARGV_WRONG;

    char *pmem = NULL;
    int64 getpos = write_get_mth(pmem, len);
    if (unlikely(getpos == 0))
      return 0;
    std::memcpy(pmem, userdata, len);

    // 发布后与两步接口走同一条运行时规则：预算内等不到前沿就离开，
    // 本段由在填的前任收尾扫链（或后到的提交者）发布（atomic RELEASE，
    // 可见性同 write_cmt_mth 注：载荷在前发布在后，release 携带）
    ccw_qit_head *thead = (ccw_qit_head *)(pbuf + (getpos & mask));
    atomic_store64(&thead->seq, getpos);
    atomic_seq_fence();

    check_write_cmt(getpos);
    return getpos;
  }

  int64 que_ccw_buf::read_get(char *&o_data)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    int64 wr = atomic_load64(&head->wrcmt);
    int64 rd = atomic_load64(&head->rdcmt);
    if (unlikely(rd >= wr))
      return 0;

    int64 t = (rd & mask);
    o_data = (pbuf + t + sizeof(ccw_qit_head));
    t = (wr & mask) - t;
    if (likely(t > 0))
    {
      return rd;
    }

    int64 tre = atomic_load64(&head->roundend);
    if (tre >= wr || tre < rd)
    {
      return 0;
    }
    t = tre - rd;
    if (t > 0)
    {
      return rd;
    }

    t = (rd & mask);
    if (t != 0)
    {
      rd += (mask + 1 - t);
    }
    t = wr - rd;
    if (t > 0)
    {
      atomic_store64(&head->rdcmt, rd);
      o_data = (pbuf) + (rd & mask) + sizeof(ccw_qit_head);
      return rd;
    }
    return 0;
  }
  int64 que_ccw_buf::read_get(char *&o_data, int64 read_pos)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    assert(read_pos > 0);
    int64 wr = atomic_load64(&head->wrcmt);
    int64 rd = read_pos;
    if (unlikely(rd >= wr))
      return 0;
    int64 t = atomic_load64(&head->rdcmt);
    if (unlikely(rd < t))
    {
      rd = t;
    }

    t = (rd & mask);
    o_data = (pbuf + t + sizeof(ccw_qit_head));
    t = (wr & mask) - t;
    if (likely(t > 0))
    {
      return rd;
    }

    int64 tre = atomic_load64(&head->roundend);
    if (tre >= wr || tre < rd)
    {
      return 0;
    }
    t = tre - rd;
    if (t > 0)
    {
      return rd;
    }

    t = (rd & mask);
    if (t != 0)
    {
      rd += (mask + 1 - t);
    }
    t = wr - rd;
    if (t > 0)
    {
      o_data = (pbuf) + (rd & mask) + sizeof(ccw_qit_head);
      return rd;
    }
    return 0;
  }

  int64 que_ccw_buf::pop_mth(void *o_buf, int32 buf_size)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    if (unlikely(NULL == o_buf || buf_size <= 0))
      return LBERR_ARGV_WRONG;

    char *tp = nullptr;
    int32 tlen;
    int32 tuser;
    int64 rd;
    int64 canrd;
    while (1)
    {
      rd = atomic_load64(&head->rdpos);
      canrd = read_get(tp, rd);
      if (unlikely(canrd == 0))
        return 0;

      ccw_qit_head *thead = (ccw_qit_head *)(pbuf + (canrd & mask));
      tuser = atomic_load32(&thead->user_len);
      tlen = atomic_load32(&thead->mem_len);
      if (unlikely(tuser > buf_size))
        return LBERR_OBJ_NUM_LIMIT;

      if (likely(atomic_cas64_weak(&head->rdpos, &rd, canrd + tlen)))
        break;
    }

    // 数据有效到 rdcmt 追上本段为止：更早的抢段者只会把 rdcmt 推到
    // 本段起点，不会越过——拷贝期间空间不会被回收
    std::memcpy(o_buf, tp, tuser);

    // 按抢段顺序推进 rdcmt（与写侧顺序提交同型）
    int32 i = QUE_LOOP_BUSY_COUNT;
    while (1)
    {
      int64 pos = atomic_load64(&head->rdcmt);
      if (pos == rd)
      {
        atomic_store64(&head->rdcmt, canrd + tlen);
        break;
      }
      else if (pos > rd)
      {
        break; // 已被推进过本段（防御分支）
      }

      i--;
      if (i == 0)
      {
        // rdcmt 的推进者是同一 pop_mth 路径上的前一个读者（用户线程），
        // 紧自旋会饿死它——让出 CPU
        i = QUE_LOOP_BUSY_COUNT / 2;
        sched_yield();
      }
    }

    return canrd;
  }

  int64 que_ccw_buf::need_buf_size(int64 que_size)
  {
    int32 t = comm_utils::calc_power(que_size);
    return (1L << t);
  }

  void que_ccw_buf::clear_uncommit(int64 from_pos, int64 to_pos)
  {
    int64 ring = mask + 1;
    if (unlikely(to_pos <= from_pos))
      return;
    if (unlikely(to_pos - from_pos >= ring))
    {
      std::memset(pbuf, 0, (size_t)ring);
      return;
    }
    if (to_pos > from_pos)
    {
      check_write_cmt(from_pos);
    }
    int64 ts = atomic_load64(&head->wrcmt);
    int64 a = ts & mask;
    int64 b = to_pos & mask;
    if (likely(a <= b))
    {
      std::memset(pbuf + a, 0, (size_t)(b - a));
    }
    else
    {
      std::memset(pbuf + a, 0, (size_t)(ring - a));
      std::memset(pbuf, 0, (size_t)b);
    }
  }

  void que_ccw_buf::init_set(int64 tsize, int32 align_byte, int64 mem_size)
  {
    std::memset(head, 0, sizeof(que_comm_head));
    atomic_store64(&head->wrcmt, CACHE_ALIGN_SIZE);
    atomic_store64(&head->roundend, 0);
    atomic_store64(&head->wrpos, CACHE_ALIGN_SIZE);
    atomic_store64(&head->rdcmt, CACHE_ALIGN_SIZE);
    atomic_store64(&head->rdpos, CACHE_ALIGN_SIZE);
    atomic_store64(&head->mask, tsize - 1);
    head->align_n = align_byte;
    head->wlock = 0;           // 全零基底上显式清锁（防旧值冒充占用标记）
    head->mem_size = mem_size; // 记缓冲供给值（挂接按供给值精确互核）
    mask = tsize - 1;
  }
  bool que_ccw_buf::check_head(int64 tsize, int32 align_byte, int64 que_size)
  {
    if (unlikely(head->mem_size != que_size ||
                 head->mask + 1 != tsize ||
                 head->align_n != align_byte))
      return false;
    return true;
  }
  int32 que_ccw_buf::init(int64 que_size, int32 align_byte)
  {
    if (unlikely(que_size <= 0 || !is_valid_align_byte(align_byte)))
      return LBERR_ARGV_WRONG;
    if (unlikely(NULL != head))
      return 0; // 已初始化静默成功，重复 init 须先 close()

    int64 tnum = need_buf_size(que_size);
    // 最小容量：位置计数器从 CACHE_ALIGN_SIZE 起步且"位置模环不为 0"
    // 是缝处理的前提，折算容量小于它则环形语义立不住
    if (unlikely(tnum < (int64)CACHE_ALIGN_SIZE * 8))
      return LBERR_ARGV_WRONG;
    // 头部与环形缓冲一次申请成连续一块：[que_comm_head | 环形缓冲]
    char *tmem = (char *)(comm_utils::aligned_malloc((size_t)(sizeof(que_comm_head) + tnum),
                                                     CACHE_ALIGN_SIZE));
    if (unlikely(NULL == tmem))
    {
      return LBERR_MEM_ALLOC_FAIL;
    }

    head = (que_comm_head *)tmem;
    pbuf = tmem + sizeof(que_comm_head);
    init_set(tnum, align_byte, tnum); // 内部申请：自申请缓冲，供给值恰为取整容量
    // 缓冲整体清零：段头全为 seq=0，永远对不上任何扫描位置（流水号
    // 从 CACHE_ALIGN_SIZE 起步），天然防旧账冒充
    std::memset(pbuf, 0, (size_t)tnum);
    atomic_store32(&head->is_inshm, 0);
    atomic_store32(&head->is_init, 1); // 头部备好后最后置位
    return 0;
  }
  int32 que_ccw_buf::init(que_comm_head *mem_head, char *mem_que, int64 que_size,
                          int64 design_size, int32 is_continue, int32 align_byte,
                          int32 proc_flag)
  {
    if (unlikely(NULL == mem_head || NULL == mem_que))
      return LBERR_ARGV_WRONG;
    if (unlikely(design_size <= 0 || !is_valid_align_byte(align_byte)))
      return LBERR_ARGV_WRONG; // 容量即 design_size（取整定容），防零/负容量立头
    if (unlikely(proc_flag < 0 || proc_flag > 2))
      return LBERR_ARGV_WRONG; // 进程模式仅 0=单进程读写 1=单写进程 2=读进程
    if (unlikely(NULL != head))
      return 0; // 已初始化静默成功，重复 init 须先 close()
    // 头部 int64 计数器做原子访问，头部错位会踩坏原子操作
    if (unlikely(((uint64)mem_head & (uint64)(alignof(que_comm_head) - 1)) != 0))
      return LBERR_ARGV_WRONG;
    // 缓冲起点按 align_byte 校验（段头 int64 原子访问需 ≥8、段起点按
    // align_n 对齐；≤ 缓存行大小，不必行对齐）：位置按 align_n 对齐推进，
    // 起点达标则段地址达标
    if (unlikely(((uint64)mem_que & (uint64)(align_byte - 1)) != 0))
      return LBERR_ARGV_WRONG;

    // 容量=design_size 按 2 的幂向上取整（与内部申请版同口径；容量
    // 不从内存大小反算），que_size 只校验装得下（缓冲可以给大）
    int64 tnum = need_buf_size(design_size);
    // 最小容量：与内部申请版同一条裁定（×8 下限，见该处注释）
    if (unlikely(tnum < (int64)CACHE_ALIGN_SIZE * 8))
      return LBERR_ARGV_WRONG; // 折算容量小于最小容量，环形语义立不住
    if (unlikely(que_size < tnum))
      return LBERR_ARGV_WRONG; // 缓冲装不下取整后的设计容量

    head = mem_head;
    pbuf = mem_que;

    if (proc_flag != 2)
    {
      if (likely(atomic_load32(&head->is_init) == 1))
      {
        // 已有队列（is_init=1）：不重建结构；挂接输入须与初建一致
        // （缓冲供给值/掩码/对齐逐项对账——两次输入一致性），不一致
        // 报错——不以传入参数覆盖头部记录
        if (unlikely(!check_head(tnum, align_byte, que_size)))
        {
          // 失败必须解绑指针：否则下次 init 被"已初始化静默返回 0"
          // 的闸门挡住，对象带着半挂接状态假成功
          head = NULL;
          pbuf = NULL;
          return LBERR_ARGV_WRONG;
        }
        mask = head->mask;
        // 收拾崩溃残留的占位锁（持锁者死亡=写侧卡死，违约后重挂必须清）
        atomic_store32(&head->wlock, 0);
        // 写侧收拾：完全重置仅单进程挂接（proc_flag=0）可用，多进程
        // 场景 reset_wrpos 内一律按继续处理（写侧归初始位会作废跨
        // 进程读者的位置基线，见该函数）；顺带清掉上次崩溃留下的死占位
        reset_wrpos(is_continue, proc_flag);
        if (proc_flag == 0)
        {
          // 单进程读写身份：读侧一并收拾；多进程读位置归读方，不动
          reset_rdpos(is_continue);
        }
        return 0;
      }

      init_set(tnum, align_byte, que_size); // mem_size 记本次缓冲供给值（可给大）
      std::memset(pbuf, 0, (size_t)tnum);
      atomic_store32(&head->wlock, 0); // 收拾上次初始化中途崩溃的锁残留
      atomic_store32(&head->is_inshm, 1);
      atomic_store32(&head->is_init, 1);
    }
    else
    {
      // 读进程身份：不碰任何位置计数器，只等写进程把头部立起来
      // （最多约 10 秒：写进程还没起来或已死，报状态限制错误）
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
      // 头已立起：挂接参数须与初建一致（缓冲供给值/掩码/对齐逐项对账）
      if (unlikely(!check_head(tnum, align_byte, que_size)))
      {
        head = NULL;
        pbuf = NULL;
        return LBERR_NOT_SUPPORT;
      }
      mask = head->mask;
    }

    return 0;
  }
  void que_ccw_buf::reset_wrpos(int32 is_continue, int32 proc_flag)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    if (is_continue == 0 && proc_flag == 0)
    {
      // 完全重置（仅单进程模式）：写侧计数归初始位（丢弃全部已写内容），
      // 整个环形缓冲清零——旧段头的 seq 与新流水号重叠会在扫链中整段
      // 冒充已发布、把上一轮残留数据泄漏给读者，必须清；数据同时作废，
      // 等于清空重来
      atomic_store64(&head->wrcmt, CACHE_ALIGN_SIZE);
      atomic_store64(&head->wrpos, CACHE_ALIGN_SIZE);
      atomic_store64(&head->roundend, 0);
      std::memset(pbuf, 0, (size_t)(mask + 1));
      return;
    }

    // 继续或多进程场景：保住写提交，只收拾死占位
    if (atomic_load64(&head->wrcmt) < CACHE_ALIGN_SIZE)
      atomic_store64(&head->wrcmt, CACHE_ALIGN_SIZE);

    int64 tw = atomic_load64(&head->wrcmt);
    int64 oldpos = atomic_load64(&head->wrpos);
    if (atomic_load64(&head->roundend) > tw)
      atomic_store64(&head->roundend, tw);

    // 关键：先清未提交区再拉回 wrpos——拉回后 [wrcmt, 旧wrpos) 的流水号
    // 会重新分配给新写者，旧段头的 seq 恰好等于未来扫描位置，不清零
    // 会被扫链误认成本轮段。该区只有未提交/已死数据，无已提交可读内容
    clear_uncommit(tw, oldpos);

    atomic_store64(&head->wrpos, tw);
  }

  void que_ccw_buf::reset_rdpos(int32 is_continue)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    if (atomic_load64(&head->rdcmt) < CACHE_ALIGN_SIZE)
      atomic_store64(&head->rdcmt, CACHE_ALIGN_SIZE);
    if (atomic_load64(&head->rdpos) < CACHE_ALIGN_SIZE)
      atomic_store64(&head->rdpos, CACHE_ALIGN_SIZE);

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
      atomic_store64(&head->rdcmt, tw);
      atomic_store64(&head->rdpos, tw);
    }
    else
    {
      // 继续模式：rdpos/rdcmt 对账（pop_mth 抢段在途的收拾），按较大值
      // 对齐——死抢段跳过（rdcmt 前推到 rdpos，越过的死抢段不再读）
      int64 tr = atomic_load64(&head->rdcmt);
      int64 trp = atomic_load64(&head->rdpos);
      if (trp < tr)
        atomic_store64(&head->rdpos, tr);
      else
        atomic_store64(&head->rdcmt, trp);
    }
  }

  void que_ccw_buf::close()
  {
    que_comm_head *th = atomic_load_ptr(&head);
    if (unlikely(NULL == th))
      return; // 可重入：已关闭直接返回

    // 可并行：CAS 抢独占清理权，仅一方完成解绑与释放，其余直接返回
    if (likely(atomic_cas_ptr(&head, &th, (que_comm_head *)NULL)))
    {
      atomic_store_ptr(&pbuf, (char *)NULL);
      mask = 0;
      if (atomic_load32(&th->is_inshm) == 0)
      {
        // 内部申请版：头部与缓冲同块连续分配，一次释放整块
        comm_utils::aligned_free((void *)th);
      }
      // 共享内存版：只解绑本实例，共享头部与缓冲原样留给其他挂接方
    }
  }

} // namespace lb_common
