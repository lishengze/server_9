
#include "que_seq_buf.h"
#include "comm_errno.h"
#include "mutils.h"
#include <cstring>
#include <sched.h>

namespace lb_common
{

  // align_byte 合法性：8 到 CACHE_ALIGN_SIZE 之间的 2 的幂。上界依据
  // （与 que_ccw_buf 同一裁定）：位置计数器从 CACHE_ALIGN_SIZE 起步、
  // 环形容量是 2 的幂——更大的对齐值这条链上兑现不了（64 不是 128 的
  // 倍数，元素起点对不齐），静默放行会让调用方误以为拿到了所传的对齐，
  // 故越界直接判非法（init 报参数错误）
  static inline bool is_valid_align_byte(int32 align_byte)
  {
    return (align_byte >= 8) && (align_byte <= CACHE_ALIGN_SIZE) &&
           ((align_byte & (align_byte - 1)) == 0);
  }

  int64 que_seq_buf::write_get(char *&o_data, int32 len)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    if (unlikely(len <= 0 || len >= mask))
      return LBERR_ARGV_WRONG;

    len = ALIGN_UP(len, head->align_n);

    int64 tc = atomic_load64(&head->wrcmt);
    if (unlikely(tc + len - atomic_load64(&head->rdcmt) > mask))
      return 0;

    int64 wr = (tc & mask);
    // 保证不会写到末尾反转，wr 永远不会为0
    if (likely(wr + len <= mask))
    {
      o_data = (pbuf + wr);
    }
    else
    {
      tc += (mask + 1 - wr);
      if (tc + len - atomic_load64(&head->rdcmt) > mask)
        return 0;
      o_data = (pbuf); // + (tc&mask));
    }
    return tc;
  }
  int64 que_seq_buf::write(const char *userdata, int32 len)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    if (unlikely(len <= 0 || len >= mask))
      return LBERR_ARGV_WRONG;

    int32 tlen = ALIGN_UP(len, head->align_n);

    int64 tc = atomic_load64(&head->wrcmt);
    if (unlikely(tc + tlen - atomic_load64(&head->rdcmt) > mask))
      return 0;

    int64 wr = (tc & mask);
    // 保证不会写到末尾反转，wr 永远不会为0
    if (likely(wr + tlen <= mask))
    {
      std::memcpy((pbuf + wr), userdata, len);
    }
    else
    {
      tc += (mask + 1 - wr);
      if (tc + tlen - atomic_load64(&head->rdcmt) > mask)
        return 0;
      std::memcpy(pbuf, userdata, len);
      atomic_store64(&head->roundend, atomic_load64(&head->wrcmt));
    }
    atomic_store64(&head->wrcmt, tc + tlen);
    return tc;
  }
  int64 que_seq_buf::write_get_mth(char *&o_data, int32 len)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    if (unlikely(len <= 0 || len >= mask))
      return LBERR_ARGV_WRONG;

    len = ALIGN_UP(len, head->align_n);

    int64 ret = 0;
    int64 t;
    int64 wr = atomic_load64(&head->wrpos);

    do
    {
      if (unlikely(wr + len - atomic_load64(&head->rdcmt) > mask))
        return 0;

      t = (wr & mask);
      // 保证不会写到末尾反转，t 永远不会为0
      if (likely(t + len <= mask))
      {
        t = wr + len;
        ret = wr;
      }
      else
      {
        ret = wr + (mask + 1 - t);
        t = ret + len;
        if (t - atomic_load64(&head->rdcmt) > mask)
          return 0;
      }

      if (likely(atomic_cas64_weak(&head->wrpos, &wr, t)))
      {
        if ((ret & mask) == 0)
        {
          atomic_store64(&head->roundend, wr);
          atomic_memory_fence();
        }

        o_data = (pbuf + (ret & mask));
        return ret;
      }
    } while (1);
  }
  void que_seq_buf::write_cmt_mth(int64 getpos, int32 len)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    assert(len > 0 && len < mask && getpos > 0); // len=0 禁止：零长提交不推进 wrcmt，顺序提交链断链死等

    int64 oldpos = getpos;
    if (unlikely((mask & oldpos) == 0))
    {
      oldpos = atomic_load64(&head->roundend);
    }

    int32 i = QUE_LOOP_BUSY_COUNT;
    len = ALIGN_UP(len, head->align_n);
    getpos += len;

    // 1) 当持有者异常死掉时本线程可能永久自旋；
    // 2) `oldpos <= wr` 判断在多生产者场景下存在 race，可能错误覆盖别人提交。
    // 改为 CAS 循环：以刚重载的 wr 为比较对象提交本线程的 getpos（oldpos<=wr 仅作闸门）。
    // 注意：若持有者死掉，本类无恢复机制（检查提交机制属 que_ccw_buf，
    // 本类为顺序死等）——写侧将永久忙等，只能销毁重建队列。
    do
    {
      int64 wr = atomic_load64(&head->wrcmt);
      if (unlikely(wr >= getpos))
        return; // 已被其他线程提交到 ≥ getpos

      if (likely(oldpos <= wr))
      {
        if (likely(atomic_cas64_weak(&head->wrcmt, &wr, getpos)))
        {
          return;
        }
        // CAS 失败说明 wrcmt 已被别人更新，重试
        continue;
      }

      // wr 仍在 (oldpos, getpos) 之间，前任持有者未提交，让出 CPU 避免死等。
      i--;
      if (i == 0)
      {
        i = QUE_LOOP_BUSY_COUNT / 2;
        sched_yield();
      }
    } while (1);
  }
  int64 que_seq_buf::write_mth(const char *userdata, int32 len)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    if (unlikely(len <= 0 || len >= mask || userdata == NULL))
    {
      return LBERR_ARGV_WRONG;
    }

    int32 tlen = ALIGN_UP(len, head->align_n);

    int64 ret = 0;
    int64 t;
    int64 wr = atomic_load64(&head->wrpos);

    do
    {
      if (unlikely(wr + tlen - atomic_load64(&head->rdcmt) > mask))
        return 0;

      t = (wr & mask);
      // 保证不会写到末尾反转，t 永远不会为0
      if (likely(t + tlen <= mask))
      {
        t = wr + tlen;
        ret = wr;
      }
      else
      {
        ret = wr + (mask + 1 - t);
        t = ret + tlen;
        if (t - atomic_load64(&head->rdcmt) > mask)
          return 0;
      }
      if (likely(atomic_cas64_weak(&head->wrpos, &wr, t)))
      {
        if ((ret & mask) == 0)
        {
          atomic_store64(&head->roundend, wr);
          atomic_memory_fence();
        }
        break;
      }
    } while (1);

    std::memcpy((pbuf + (ret & mask)), userdata, len);

    write_cmt_mth(ret, len);

    return ret;
  }

  int64 que_seq_buf::read_get(char *&o_data)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    int64 wr = atomic_load64(&head->wrcmt);
    int64 rd = atomic_load64(&head->rdcmt);
    if (unlikely(rd >= wr))
      return 0;

    int64 t = (rd & mask);
    o_data = (pbuf + t);
    // if(likely((wr&mask) != 0)){
    t = (wr & mask) - t;
    if (likely(t > 0))
    {
      return rd;
    }
    //}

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
      o_data = (pbuf) + (rd & mask);
      return rd; //(int32)(t > len?len:t);
    }
    return 0;
  }
  int64 que_seq_buf::read_get(char *&o_data, int64 read_pos)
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
    o_data = (pbuf + t);
    // if(likely((wr&mask) != 0)){
    t = (wr & mask) - t;
    if (likely(t > 0))
    {
      return rd;
    }
    //}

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
      o_data = (pbuf) + (rd & mask);
      return rd; //(int32)(t > len?len:t);
    }
    return 0;
  }

  int64 que_seq_buf::need_buf_size(int64 que_size)
  {
    int32 t = comm_utils::calc_power(que_size);
    return (1L << t);
  }
  void que_seq_buf::init_set(int64 tsize, int32 align_byte, int64 mem_size)
  {
    // 全零基底：头部一次清零。本队列常规读写不推进的字段（rdpos 仅
    // reset_rdpos 收拾、iterm_size 属 fixed 类队列不用）也随之确定化，
    // 共享内存复用时不带旧账；is_inshm/is_init 由各 init 收尾设置。
    std::memset(head, 0, sizeof(que_comm_head));
    atomic_store64(&head->wrcmt, CACHE_ALIGN_SIZE);
    atomic_store64(&head->roundend, 0);
    atomic_store64(&head->wrpos, CACHE_ALIGN_SIZE);
    atomic_store64(&head->rdcmt, CACHE_ALIGN_SIZE);
    atomic_store64(&head->rdpos, CACHE_ALIGN_SIZE);
    head->mask = tsize - 1;
    head->align_n = align_byte;
    mask = tsize - 1; // 进程内缓存：热路径读掩码不碰共享头部的争用行
    head->wlock = 0;
    head->mem_size = mem_size; // 记缓冲供给值（挂接按供给值精确互核）
  }
  bool que_seq_buf::check_head(int64 tsize, int32 align_byte, int64 que_size)
  {
    if (unlikely(head->mem_size != que_size ||
                 head->mask + 1 != tsize ||
                 head->align_n != align_byte))
      return false;
    return true;
  }
  int32 que_seq_buf::init(int64 que_size, int32 align_byte)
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
    // 头部与环形缓冲一次申请成连续一块：[que_comm_head | 环形缓冲]。
    // sizeof(que_comm_head) 是 CACHE_ALIGN_SIZE 的整数倍（头文件有
    // static_assert 兜底），缓冲起点保持行对齐。
    char *tmem = (char *)(comm_utils::aligned_malloc((size_t)(sizeof(que_comm_head) + tnum),
                                                     CACHE_ALIGN_SIZE));
    if (unlikely(NULL == tmem))
    {
      return LBERR_MEM_ALLOC_FAIL;
    }

    head = (que_comm_head *)tmem;
    pbuf = tmem + sizeof(que_comm_head);
    init_set(tnum, align_byte, tnum); // 内部申请：自申请缓冲，供给值恰为取整容量
    atomic_store32(&head->is_inshm, 0);
    atomic_store32(&head->is_init, 1); // 头部备好后最后置位
    return 0;
  }
  int32 que_seq_buf::init(que_comm_head *mem_head, char *mem_que, int64 que_size,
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
    // 缓冲起点按 align_byte 校验（元素对齐的语义前提；≤ 缓存行大小，
    // 不必行对齐）：位置按 align_n 对齐推进，起点达标则元素地址达标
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
        mask = head->mask; // 缓存头部掩码（对账已通过，必与初建一致）
        atomic_store32(&head->wlock, 0);
        // 写侧收拾：完全重置仅单进程挂接（proc_flag=0）可用，多进程
        // 场景 reset_wrpos 内一律按继续处理（写侧归初始位会作废跨
        // 进程读者的位置基线，见该函数）
        reset_wrpos(is_continue, proc_flag);
        if (proc_flag == 0)
        {
          // 单进程读写身份：读侧一并收拾；多进程读位置归读方，不动
          reset_rdpos(is_continue);
        }
        return 0;
      }

      // 全新共享内存（is_init=0，含上次初始化中途崩溃的残留）：完整重建
      init_set(tnum, align_byte, que_size); // mem_size 记本次缓冲供给值（可给大）
      atomic_store32(&head->wlock, 0);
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
      mask = head->mask; // 缓存头部掩码（对账已通过，必与初建一致）
    }

    return 0;
  }
  void que_seq_buf::reset_wrpos(int32 is_continue, int32 proc_flag)
  {
    assert(NULL != head && atomic_load32(&head->is_init) == 1);
    if (is_continue == 0 && proc_flag == 0)
    {
      // 完全重置（仅单进程模式）：写侧计数归初始位（丢弃全部已写内容；
      // 数据字节不动但全部作废），缝标记清零
      atomic_store64(&head->wrcmt, CACHE_ALIGN_SIZE);
      atomic_store64(&head->wrpos, CACHE_ALIGN_SIZE);
      atomic_store64(&head->roundend, 0);
      return;
    }

    // 继续或多进程场景：保住写提交，只拉回 wrpos 清死占位（顺带钳位
    // 缝标记——缝不能越过提交前沿）
    if (atomic_load64(&head->wrcmt) < CACHE_ALIGN_SIZE)
      atomic_store64(&head->wrcmt, CACHE_ALIGN_SIZE);
    int64 tw = atomic_load64(&head->wrcmt);
    if (atomic_load64(&head->roundend) > tw)
      atomic_store64(&head->roundend, tw);
    atomic_store64(&head->wrpos, tw);
  }

  void que_seq_buf::reset_rdpos(int32 is_continue)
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
  }

  void que_seq_buf::close()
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
