#pragma once

/**
 * @file hash_vec.h
 * @brief 固定大小哈希占位映射模块（单进程版与多进程共享内存版）
 *
 * 现实对象：一本固定页数的"编号占位登记簿"——登记 key 到数组槽位的占位。
 * 数据本体不进登记簿，放在配套的定长数组（vec_fixed.h 的 vec_fixed）里：
 * 先用本登记簿按 key 查/占槽位号，再拿槽位号到数组取数据。
 *
 * 本文件包含两个类：
 *
 * 1. hash_sp_pos - 固定大小的特殊用途哈希映射（单进程版）
 *    限制：
 *       - 大小固定，初始时设置元素个数，不可动态扩充
 *       - key 必须为 POD 类型
 *    特征：
 *       - 内部按 [头部|篮子数组|键值对数组] 存放，只登记 key→数组槽位
 *       - 查找/插入/删除使用数组槽位号（从 0 编号，-1 表示无/空）
 *       - 可三块连续整块内部申请，也可挂接外部内存（共享内存等）
 *       - 写走互斥自旋锁（*_mth 接口）保证单一写入，读可不加锁；
 *         不带锁接口要求读写在同一线程
 *
 * 2. hash_mp_pos - 共享内存多进程版（派生自 hash_sp_pos）
 *    - 单进程写、多线程读场景，不支持删除
 *    - 内存恒为外部共享内存挂接；接口名与单线程版一致
 *      （find 即无锁读，insert 内部加锁）
 *    - 写进程崩溃后由重启挂接收拾残留：不可达孤儿按可信键重挂，活键不丢
 *
 * 配套的定长数据数组原 vec_fix_mem 已由 vec_fixed.h（vec_fixed）取代。
 */

#include "comm_errno.h"
#include "comm_sys.h"
#include "matomic.h"
#include "mlock.h"
#include "mutils.h"

#include <cstring>
#include <iostream>
#include <new>
#include <vector>

namespace lb_common
{
  /**
   * @brief 哈希表头部结构
   *
   * 存储哈希表的全局信息和状态。外部挂接模式下整体放在共享内存里，
   * 各进程挂接同一份。
   *
   * 现实对象：占位登记簿的首页账面——登记数、容量、篮子数与写锁，
   * 外部挂接时各方共读同一份。
   */
  struct hash_vec_head
  {
    atomic_lock m_lock; ///< 写互斥自旋锁：共享内存下跨进程串行化写者（读者不加锁）
    int32 i_num;        ///< 已登记元素数量（在链键值对个数），原子访问
    int32 kv_num;       ///< 键值对总容量（槽位总数），立头后不变
    int16 is_inshm;     ///< 内存归属：0=本类内部申请（close 整块释放），1=外部挂接（close 只解绑）
    int16 is_init;      ///< 立头完成标记：1=头部与数据区已就绪，可挂接
    int64 basket_size;  ///< 篮子数量（2 的幂），立头后不变
  };

  /**
   * @brief 固定大小的特殊用途哈希映射类，仅用于单进程
   *
   * 这是一个固定大小的哈希表，用于key的检索和数组中内存的占位。
   * 主要与数组内存联合使用，支持共享内存存储。
   *
   * 现实对象：一本单进程用的编号占位登记簿——登记 key 到配套数组的
   * 槽位号，数据本体在数组里，不进登记簿。
   *
   * @tparam K 键类型，必须为POD类型
   * @tparam HASH 哈希函数类型
   */
  template <typename K, typename HASH>
  class hash_sp_pos
  {
  protected:
    /**
     * @brief 哈希表键值对节点结构
     *
     * 存储单个键及其在数组中的占位信息
     *
     * 现实对象：登记簿上的一行登记——一个键，加同篮冲突链指针与占用标记。
     *
     * @tparam T_K 键类型
     */
    template <typename T_K>
    struct hash_pos_kv
    {
      T_K key;        ///< 键（空闲槽保留旧值不清理，靠 m_pos 判占用）
      int32 next_pos; ///< 同篮子冲突链下一个节点的槽位号，-1=链尾
      int32 m_pos;    ///< 占用标记：>=0=该槽已占位（恒等于自身下标），-1=空闲

      /**
       * @brief 初始化节点为空闲
       *
       * 现实操作：把这行登记收成空白行（占用标记与链指针置空；键保留旧值）。
       */
      void init()
      {
        next_pos = -1;
        m_pos = -1;
      }
    };
    using m_kv = hash_pos_kv<K>;

    uint64 hash_mask;    ///< 哈希掩码，等于篮子数量-1；0=未初始化
    int32 *basket;       ///< 篮子数组指针，篮子项存冲突链首节点槽位号
    m_kv *kv_vec;        ///< 键值对数组指针，下标即数组槽位号
    hash_vec_head *head; ///< 头部结构指针

    /**
     * @brief 在篮子冲突链上找指定槽位号
     *
     * @param[out] o_prev 找到时返回前一节点（链首命中为 nullptr）
     * @param[in] basket_pos 篮子下标
     * @param[in] pos 要找的槽位号
     * @return int32 0=该槽位在链上（已登记），LBERR_OBJ_NOT_HAVE=不在
     */
    FORCE_INLINE int32 find_basket_pos(m_kv *&o_prev, uint64 basket_pos, int32 pos)
    {
      m_kv *prev = nullptr;
      int32 tpos = atomic_load32(basket + basket_pos);
      while (tpos >= 0)
      {
        if (tpos == pos)
        {
          o_prev = prev;
          return 0;
        }
        m_kv &pkv = kv_vec[tpos];
        prev = &pkv;
        tpos = pkv.next_pos;
      }
      return LBERR_OBJ_NOT_HAVE;
    }

    /**
     * @brief 在篮子冲突链上按 key 找节点
     *
     * @param[out] o_prev 找到时返回前一节点（链首命中为 nullptr）
     * @param[in] basket_pos 篮子下标
     * @param[in] key 要找的键
     * @return int32 找到的槽位号（>=0），LBERR_OBJ_NOT_HAVE=键不存在
     */
    FORCE_INLINE int32 find_basket_key(m_kv *&o_prev, uint64 basket_pos, const K &key)
    {
      m_kv *prev = nullptr;
      int32 tpos = atomic_load32(basket + basket_pos);
      while (tpos >= 0)
      {
        m_kv &pkv = kv_vec[tpos];
        if (pkv.key == key)
        {
          o_prev = prev;
          return tpos;
        }
        prev = &pkv;
        tpos = pkv.next_pos;
      }
      return LBERR_OBJ_NOT_HAVE;
    }

    /**
     * @brief 把槽位从篮子冲突链上摘下，节点收成空闲
     *
     * @param[in] basket_pos 篮子下标
     * @param[in] tprev 前一节点（nullptr=链首命中）
     * @param[in] tpos 要摘下的槽位号
     */
    FORCE_INLINE void del_basket_pos(uint64 basket_pos, m_kv *tprev, int32 tpos)
    {
      m_kv &pkv = kv_vec[tpos];
      // 先取后继、先改链后收节点：任何一步 core 都不会把链上后继切丢
      // （摘链后新读者不再走到本节点；已走进旧链的读者经 next 正常走完）
      int32 tnext = pkv.next_pos;
      if (nullptr == tprev)
      {
        atomic_store32(basket + basket_pos, tnext);
      }
      else
      {
        atomic_store32(&tprev->next_pos, tnext);
      }
      // 已摘链。摘链可见后才置空占位：此后任何 core，节点要么不可达但
      // 已占位、要么不可达且已置空，恢复（recover）都有归宿
      atomic_write_fence();
      pkv.m_pos = -1;
      // 此处core：不可达但已占位——恢复按可信键重新挂回＝回滚本次删除（活键不丢）
      pkv.next_pos = -1;
      // 此处core：不可达且已置空——恢复收成空闲＝按删除已完成收尾
      atomic_fetch_sub32(&head->i_num, 1);
      // 此处core：仅 i_num 多减 1——恢复重数修正
    }

    /**
     * @brief 计算篮子数量：不小于 容量×篮子倍数 的最小 2 的幂
     *
     * @param[in] it_num 键值对容量
     * @param[in] basket_multi 篮子倍数（篮子数约为容量的几倍）
     * @return int64 篮子数量
     */
    static int64 calc_basket_num(int32 it_num, int32 basket_multi)
    {
      int32 tn = comm_utils::calc_power((int64)it_num * (int64)basket_multi);
      if (unlikely(tn < 1))
        tn = 1; // 至少 2 个篮子：掩码 0 是未初始化哨兵，不能当合法掩码
      if (unlikely(tn > 30))
        tn = 30; // 上限 2^30 个篮子（约 4GB），防指数饱和溢出
      return ((int64)1 << tn);
    }

    /**
     * @brief 校验并只读绑定已立头的表（不写共享内存一个字节）
     *
     * 两条路径共用：重启再挂（绑定后接锁复位与 recover）、多进程读者
     * 只读挂接（hash_mp_pos::init 读者路径）。参数与对齐校验、头部须
     * 已立头（is_init=1）、容量与篮子数须与立头时一致（防两代参数混挂），
     * 通过后绑定本实例指针。
     *
     * @param[in] mem_head 头部内存首址
     * @param[in] mem_basket 篮子数组首址
     * @param[in] mem_data 数据区首址
     * @param[in] basket_multi 篮子倍数
     * @param[in] it_num 键值对容量
     * @return int32 0=成功；LBERR_ARGV_WRONG=指针为空/未对齐/参数非法/容量或篮子数不符；
     *         LBERR_OBJ_INIT_FAIL=头部尚未立头
     */
    int32 bind_attach(hash_vec_head *mem_head, int32 *mem_basket, void *mem_data,
                      int32 basket_multi, int32 it_num)
    {
      if (unlikely(NULL == mem_head || NULL == mem_basket || NULL == mem_data))
        return LBERR_ARGV_WRONG;
      if (unlikely(it_num <= 0 || basket_multi <= 0))
        return LBERR_ARGV_WRONG;
      if (unlikely(((uint64)mem_data & (uint64)(alignof(m_kv) - 1)) != 0))
        return LBERR_ARGV_WRONG; // 键值对节点错位：键与链指针的访问被破坏
      if (unlikely(((uint64)mem_basket & 3ull) != 0))
        return LBERR_ARGV_WRONG; // 篮子项做 4 字节原子访问
      if (unlikely(((uint64)mem_head & (uint64)(alignof(hash_vec_head) - 1)) != 0))
        return LBERR_ARGV_WRONG; // 头内 int64/自旋锁做原子访问
      if (unlikely(atomic_load16(&mem_head->is_init) != 1))
        return LBERR_OBJ_INIT_FAIL;

      int64 bnum = calc_basket_num(it_num, basket_multi);
      if (unlikely(mem_head->kv_num != it_num || mem_head->basket_size != bnum))
        return LBERR_ARGV_WRONG;
      head = mem_head;
      basket = mem_basket;
      kv_vec = reinterpret_cast<m_kv *>(mem_data);
      hash_mask = (uint64)(mem_head->basket_size - 1);
      return 0;
    }

    /**
     * @brief 收拾写者崩溃残留在表里的中间状态（重启再挂路径专用）
     *
     * 前提：此刻旧写者已死、无并发写者（崩溃重启场景）；读者无锁只读，
     * 期间读到的是收拾过程中的某个完整链表快照，收拾完成后最终一致。
     * 崩溃可能落在 insert/del_basket_pos 的任何一步（各步影响与归宿见
     * 其行内注释），按节点状态分四类收拾：
     * 1. 在链且已占位：正常活键，不动
     * 2. 在链但占位已空：旧删除写序的残留（现行写序下不会出现）——
     *    补完摘链，按删除已完成收尾
     * 3. 不可达但已占位：插入中断（占位已置、未挂链）或删除中断（已摘
     *    链、占位未置空）。占位置位前键已落定（见 insert 的写序屏障），
     *    键可信——按 key 重新挂回：插入中断＝补完本次插入，删除中断＝
     *    回滚本次删除。两类统一重挂，已发布的活键不丢
     * 4. 不可达且已置空：删除收尾中断——收成空闲槽
     * 最后重数在链键数，修正计数（插/删任一步 core 造成的计数漂移一并
     * 归零）。收拾过程自身再 core，下次重挂按同一规则收敛：重挂是原子
     * 发布、摘链先接后继，单调推进不回退。
     */
    void recover()
    {
      int32 tn = head->kv_num;
      std::vector<int32> reach((size_t)tn, 0);
      int32 cnt = 0;
      // 第一遍：逐篮走链标记可达节点；防御性摘除"在链但占位已空"的
      // 旧写序残留（补完摘链，链上后继经 tnext 原样保留）
      for (uint64 b = 0; b <= hash_mask; ++b)
      {
        m_kv *tprev = nullptr;
        int32 tpos = atomic_load32(basket + b);
        while (tpos >= 0)
        {
          m_kv *tpkv = kv_vec + tpos;
          if (unlikely(tpkv->m_pos < 0))
          {
            int32 tnext = tpkv->next_pos;
            tpkv->next_pos = -1;
            if (nullptr == tprev)
              atomic_store32(basket + b, tnext);
            else
              atomic_store32(&tprev->next_pos, tnext);
            tpos = tnext;
            continue;
          }
          reach[(size_t)tpos] = 1;
          ++cnt;
          tprev = tpkv;
          tpos = tpkv->next_pos;
        }
      }
      // 第二遍：不可达节点按占位状态分类收尾
      for (int32 i = 0; i < tn; ++i)
      {
        if (likely(0 != reach[(size_t)i]))
          continue;
        m_kv *tpkv = kv_vec + i;
        if (tpkv->m_pos >= 0)
        {
          // 不可达但已占位：键可信，按 key 重新挂回（补完插入／回滚删除）
          uint64 tk = HASH()(tpkv->key);
          tk = (tk & hash_mask);
          tpkv->next_pos = atomic_load32(basket + tk);
          atomic_store32(basket + tk, i);
          reach[(size_t)i] = 1;
          ++cnt;
        }
        else
        {
          // 不可达且已置空：删除收尾中断，收成空闲（清残留链指针）
          tpkv->init();
        }
      }
      atomic_store32(&head->i_num, cnt);
    }

  public:
    /**
     * @brief 读写在同一个线程中时，查找指定键的位置索引
     *
     * 现实操作：在登记簿上按 key 查登记，把对应的数组槽位号交给调用方。
     *
     * @param[out] o_pos 输出参数，返回找到的数组位置（未找到置 -1）
     * @param[in] key 要查找的键
     * @return int32 0 成功，
     * LBERR_OBJ_IS_EMPTY表示哈希表为空，LBERR_OBJ_NOT_HAVE表示键不存在
     */
    int32 find(int32 &o_pos, const K &key)
    {
      if (unlikely(0 == hash_mask))
        return LBERR_OBJ_IS_EMPTY;

      m_kv *tprev = nullptr;
      uint64 tk = HASH()(key);
      int32 kv_pos = find_basket_key(tprev, (tk & hash_mask), key);
      if (likely(kv_pos >= 0))
      {
        o_pos = kv_pos;
        return 0;
      }
      o_pos = -1;
      return kv_pos;
    }
    /**
     * @brief 多线程读写时，查找指定键的位置索引
     *
     * 现实操作：在登记簿上按 key 查登记（持写锁串行，多线程安全），返回数组槽位号。
     *
     * @param[out] o_pos 输出参数，返回找到的数组位置（未找到置 -1）
     * @param[in] key 要查找的键
     * @return int32 0 成功，
     * LBERR_OBJ_IS_EMPTY表示哈希表为空，LBERR_OBJ_NOT_HAVE表示键不存在
     */
    int32 find_mth(int32 &o_pos, const K &key)
    {
      head->m_lock.lock();
      int32 ret = find(o_pos, key);
      head->m_lock.unlock();
      return ret;
    }

    /**
     * @brief 读写在同一个线程中时，校验指定槽位是否已登记（占位有效）
     *
     * 现实操作：校验某数组槽位的登记是否在册（占位是否有效）。
     *
     * 用该槽上的键计算篮子再查链：槽未登记时其键是残留值/0，
     * 落到错误的篮子也查不到该槽位，结果仍为未登记。
     *
     * @param[in] pos 要校验的数组位置
     * @return int32 0 成功，
     * LBERR_OBJ_IS_EMPTY表示哈希表为空，LBERR_OBJ_NOT_HAVE表示该位置未登记
     */
    int32 find(int32 pos)
    {
      if (unlikely(0 == hash_mask))
        return LBERR_OBJ_IS_EMPTY;
      if (unlikely(pos < 0 || pos >= head->kv_num))
        return LBERR_ARGV_WRONG;

      m_kv *tprev = nullptr;
      uint64 tk = HASH()(kv_vec[pos].key);
      return find_basket_pos(tprev, (tk & hash_mask), pos);
    }

    /**
     * @brief 多线程读写时，校验指定槽位是否已登记（占位有效）
     *
     * 现实操作：校验某数组槽位的登记是否在册（持写锁串行，多线程安全）。
     *
     * @param[in] pos 要校验的数组位置
     * @return int32 0 成功，
     * LBERR_OBJ_IS_EMPTY表示哈希表为空，LBERR_OBJ_NOT_HAVE表示该位置未登记
     */
    int32 find_mth(int32 pos)
    {
      head->m_lock.lock();
      int32 ret = find(pos);
      head->m_lock.unlock();
      return ret;
    }

    /**
     * @brief 读写在同一个线程中时，插入键值对，检查重复，若重复返回错误
     *
     * 现实操作：在登记簿上为 key 占住指定数组槽位（先查重，键已登记则报已存在）。
     *
     * @param[in] pos 要占位的数组位置（由调用方分配，如数组的追加/插洞结果）
     * @param[in] key 要插入的键
     * @return int32 0 成功，
     * LBERR_OBJ_IS_EMPTY表示哈希表为空，LBERR_OBJ_HAVE_EXIST表示key已插入，
     * LBERR_OBJ_WRITE_FAIL表示该位置已被其他键占用
     */
    int32 insert(int32 pos, const K &key)
    {
      if (unlikely(0 == hash_mask))
        return LBERR_OBJ_IS_EMPTY;
      if (unlikely(pos < 0 || pos >= head->kv_num))
        return LBERR_ARGV_WRONG;

      uint64 tk = HASH()(key);
      tk = (tk & hash_mask);
      int32 thead = atomic_load32(basket + tk);
      int32 tpos = thead;
      while (tpos >= 0)
      {
        m_kv &pkv = kv_vec[tpos];
        if (pkv.key == key)
          return LBERR_OBJ_HAVE_EXIST;
        tpos = pkv.next_pos;
      }

      m_kv &pkv = kv_vec[pos];
      if (unlikely(pkv.m_pos >= 0))
      {
        return LBERR_OBJ_WRITE_FAIL;
      }
      pkv.key = key;
      pkv.next_pos = thead;
      // 键与链指针先落定、占位标记后置位：占位一置位，键即为可信——
      // 恢复（recover）据此把不可达孤儿按 key 重新挂回
      atomic_write_fence();
      pkv.m_pos = pos;
      // 此处core：节点已占位但未挂链（不可达孤儿）——恢复按可信键重新挂回＝补完本次插入
      atomic_store32(basket + tk, pos);
      // 此处core：已入链，仅 i_num 少加 1——恢复重数在链键数修正
      atomic_fetch_add32(&head->i_num, 1);
      return 0;
    }
    /**
     * @brief 多线程插入键值对，检查重复，若重复返回错误
     *
     * 现实操作：在登记簿上为 key 占住指定数组槽位（持写锁串行，先查重）。
     *
     * @param[in] pos 要占位的数组位置
     * @param[in] key 要插入的键
     * @return int32 0 成功，
     * LBERR_OBJ_IS_EMPTY表示哈希表为空，LBERR_OBJ_HAVE_EXIST表示key已插入，
     * LBERR_OBJ_WRITE_FAIL表示该位置已被其他键占用
     */
    int32 insert_mth(int32 pos, const K &key)
    {
      head->m_lock.lock();
      int32 ret = insert(pos, key);
      head->m_lock.unlock();
      return ret;
    }

    /**
     * @brief 读写在同一个线程中时，按键删除键值对
     *
     * 现实操作：把 key 的登记销掉，把腾出的数组槽位号交还调用方。
     *
     * @param[out] o_pos 输出参数，返回删除的数组位置（未找到置 -1）
     * @param[in] key 要删除的键
     * @return int32 0 成功，
     * LBERR_OBJ_IS_EMPTY表示哈希表为空，LBERR_OBJ_FIND_FAIL表示未找到
     */
    int32 erase(int32 &o_pos, const K &key)
    {
      if (unlikely(0 == hash_mask))
      {
        o_pos = -1;
        return LBERR_OBJ_IS_EMPTY;
      }

      m_kv *tprev = nullptr;
      uint64 tk = HASH()(key);
      tk = (tk & hash_mask);
      int32 tpos = find_basket_key(tprev, tk, key);
      if (likely(tpos >= 0))
      {
        del_basket_pos(tk, tprev, tpos);
        o_pos = tpos;
        return 0;
      }
      o_pos = -1;
      return LBERR_OBJ_FIND_FAIL;
    }
    /**
     * @brief 多线程读写时，按键删除键值对
     *
     * 现实操作：把 key 的登记销掉（持写锁串行），交还数组槽位号。
     *
     * @param[out] o_pos 输出参数，返回删除的数组位置（未找到置 -1）
     * @param[in] key 要删除的键
     * @return int32 0 成功，
     * LBERR_OBJ_IS_EMPTY表示哈希表为空，LBERR_OBJ_FIND_FAIL表示未找到
     */
    int32 erase_mth(int32 &o_pos, const K &key)
    {
      head->m_lock.lock();
      int32 ret = erase(o_pos, key);
      head->m_lock.unlock();
      return ret;
    }

    /**
     * @brief 读写在同一个线程中时，按槽位删除键值对
     *
     * 现实操作：按数组槽位销掉登记，该槽收回成可再占。
     *
     * @param[in] pos 要删除的数组位置
     * @return int32 0 成功，
     * LBERR_OBJ_IS_EMPTY表示哈希表为空，LBERR_OBJ_FIND_FAIL表示该位置未登记
     */
    int32 erase(int32 pos)
    {
      if (unlikely(0 == hash_mask))
        return LBERR_OBJ_IS_EMPTY;
      if (unlikely(pos < 0 || pos >= head->kv_num))
        return LBERR_ARGV_WRONG;

      m_kv *tprev = nullptr;
      uint64 tk = HASH()(kv_vec[pos].key);
      tk = (tk & hash_mask);
      int32 ret = find_basket_pos(tprev, tk, pos);
      if (likely(0 == ret))
      {
        del_basket_pos(tk, tprev, pos);
        return 0;
      }
      return LBERR_OBJ_FIND_FAIL;
    }

    /**
     * @brief 多线程读写时，按槽位删除键值对
     *
     * 现实操作：按数组槽位销掉登记（持写锁串行）。
     *
     * @param[in] pos 要删除的数组位置
     * @return int32 0 成功，
     * LBERR_OBJ_IS_EMPTY表示哈希表为空，LBERR_OBJ_FIND_FAIL表示该位置未登记
     */
    int32 erase_mth(int32 pos)
    {
      head->m_lock.lock();
      int32 ret = erase(pos);
      head->m_lock.unlock();
      return ret;
    }

    /**
     * @brief 获取当前登记的元素数量
     *
     * 现实操作：报登记簿当前在册登记数。
     *
     * @return int32 元素数量
     */
    FORCE_INLINE int32 size() const { return (hash_mask > 0 ? head->i_num : 0); }
    /**
     * @brief 获取空闲位置数量
     *
     * 现实操作：报登记簿尚可占用的空槽数。
     *
     * @return int32 空闲位置数量
     */
    FORCE_INLINE int32 free_num() const { return (hash_mask > 0 ? (head->kv_num - head->i_num) : 0); }
    /**
     * @brief 获取总容量
     *
     * 现实操作：报登记簿的登记页总槽位数（容量）。
     *
     * @return int32 总容量
     */
    FORCE_INLINE int32 total_num() const { return (hash_mask > 0 ? head->kv_num : 0); }
    /**
     * @brief 获取篮子数组大小
     *
     * 现实操作：报登记簿的分档（篮子）数量。
     *
     * @return int64 篮子数量
     */
    FORCE_INLINE int64 basket_size() const { return (hash_mask > 0 ? (hash_mask + 1) : 0); }

    /**
     * @brief 计算指定容量所需的数据区字节数（键值对数组）
     *
     * 现实操作：算给定容量的登记页（键值对数组）需要的内存字节数。
     *
     * 供外部挂接模式分配内存：头部（sizeof(hash_vec_head)）与篮子区
     * （need_basket_size）另算。三块内存互不要求连续；数据块首址须按
     * alignof(键值对节点) 对齐（init 挂接时校验）。
     *
     * @param[in] it_num 键值对容量
     * @return int64 数据区字节数
     */
    static int64 need_data_size(int32 it_num)
    {
      return ((int64)sizeof(m_kv) * (int64)it_num);
    }

    /**
     * @brief 计算篮子区字节数
     *
     * 现实操作：算给定容量与倍数的分档区（篮子数组）需要的内存字节数。
     *
     * 篮子数 = 不小于 容量×篮子倍数 的最小 2 的幂（至少 2、至多 2^30），
     * 每项 4 字节。挂接双方须用相同的 (it_num, basket_multi) 算出同一篮子数。
     *
     * @param[in] it_num 键值对容量
     * @param[in] basket_multi 篮子倍数
     * @return int64 篮子区字节数
     */
    static int64 need_basket_size(int32 it_num, int32 basket_multi)
    {
      return (calc_basket_num(it_num, basket_multi) * (int64)sizeof(int32));
    }

    /**
     * @brief 初始化：指定容量与篮子倍数，内部整块申请内存
     *
     * 现实操作：新开一本登记簿——内部整块申请内存，立首页、清分档、清登记页。
     *
     * 三块内存连续一起申请再切分：[头部 | 篮子数组 | 键值对数组]，
     * 头部居块首，篮子数组与键值对数组各按自身对齐取整偏移。
     * 篮子置 -1（链尾哨兵），键值对节点收成空闲（键清零），全部就绪后
     * 置 is_init。close 时整块释放。
     * 已初始化时静默返回 0（与 vec_fixed::init 一致），重复 init 须先 close()。
     *
     * @param[in] it_num 键值对容量
     * @param[in] basket_multi 篮子倍数（篮子数约为容量的几倍）
     * @return 0=成功（含重复调用静默成功）；LBERR_ARGV_WRONG=参数非法；
     *         LBERR_MEM_ALLOC_FAIL=内存申请失败
     */
    int32 init(int32 it_num, int32 basket_multi)
    {
      if (unlikely(it_num <= 0 || basket_multi <= 0))
        return LBERR_ARGV_WRONG;
      if (unlikely(NULL != head))
        return 0;

      int64 bnum = calc_basket_num(it_num, basket_multi);
      int64 bask_bytes = bnum * (int64)sizeof(int32);
      int64 talign = ((int64)alignof(m_kv) > (int64)alignof(hash_vec_head))
                         ? (int64)alignof(m_kv)
                         : (int64)alignof(hash_vec_head);
      int64 basket_off = ALIGN_UP((int64)sizeof(hash_vec_head), (int64)alignof(int32));
      int64 data_off = ALIGN_UP(basket_off + bask_bytes, (int64)alignof(m_kv));
      int64 buf_size = data_off + (int64)sizeof(m_kv) * (int64)it_num;

      char *buf = static_cast<char *>(::operator new((size_t)buf_size,
                                                     std::align_val_t(talign),
                                                     std::nothrow_t()));
      if (unlikely(NULL == buf))
        return LBERR_MEM_ALLOC_FAIL;
      std::memset((void *)buf, 0, (size_t)buf_size); // 键清零：空闲槽的键可确定地参与哈希

      head = new (buf) hash_vec_head();
      basket = reinterpret_cast<int32 *>(buf + basket_off);
      kv_vec = reinterpret_cast<m_kv *>(buf + data_off);
      hash_mask = (uint64)(bnum - 1);
      head->m_lock.init();
      head->i_num = 0;
      head->kv_num = it_num;
      head->is_inshm = 0; // 内部申请：close 时整块释放
      head->basket_size = bnum;
      for (int64 i = 0; i < bnum; ++i)
        basket[i] = -1; // 链尾哨兵
      for (int32 i = 0; i < it_num; ++i)
        kv_vec[i].init();
      atomic_store16(&head->is_init, 1); // 头与数据备好后放行挂接方
      return 0;
    }

    /**
     * @brief 初始化：挂接外部内存（共享内存或调用方自管内存）
     *
     * 现实操作：把登记簿安到调用方给的内存上——首用则立头建册；重启再挂
     * 则复位残留锁并收拾崩溃残册。
     *
     * 三块内存（头部/篮子/数据）由调用方分配，互不要求连续；对齐要求由
     * 本函数校验。分两条路径：
     * - 头部未立头（is_init != 1）：首次立头——先把 is_init 清 0（建册
     *   中途 core，下次仍走立头路径重建，不会挂上半本残册），再头部各
     *   字段就位、篮子置 -1、键值对节点收成空闲，最后置 is_init 放行
     * - 头部已立头（is_init == 1）：重启再挂——校验容量与篮子数与立头时
     *   一致（防两代参数混挂）后绑定，先复位旧写者崩溃可能持锁而死的
     *   锁，再收拾崩溃残留（见 recover：insert/del_basket_pos 各步 core
     *   的影响与归宿在其行内注释逐处标注，不可达孤儿按可信键重新挂回，
     *   已发布的活键不丢）。此路径写共享内存（锁复位＋恢复），多进程
     *   只读挂接不走此路径（hash_mp_pos::init 读者走只读绑定 bind_attach）
     *
     * 已初始化时静默返回 0，重复 init 须先 close()。
     *
     * @param[in] mem_head 头部内存首址（按 alignof(hash_vec_head) 对齐）
     * @param[in] mem_basket 篮子数组首址（4 字节对齐，可容纳篮子区大小）
     * @param[in] mem_data 数据区首址（按 alignof(键值对节点) 对齐，可容纳数据区大小）
     * @param[in] basket_multi 篮子倍数（须与立头时一致）
     * @param[in] it_num 键值对容量（须与立头时一致）
     * @return 0=成功（含重复调用静默成功）；LBERR_ARGV_WRONG=指针为空/未对齐/
     *         参数非法/容量或篮子数与头部记录不符
     */
    int32 init(hash_vec_head *mem_head, int32 *mem_basket, void *mem_data,
               int32 basket_multi, int32 it_num)
    {
      if (unlikely(NULL == mem_head))
        return LBERR_ARGV_WRONG;
      if (unlikely(NULL != head))
        return 0;

      if (atomic_load16(&mem_head->is_init) != 1)
      {
        // 首次立头：三块内存可为含残留旧值的复用页，这里全部重写
        if (unlikely(NULL == mem_basket || NULL == mem_data))
          return LBERR_ARGV_WRONG;
        if (unlikely(it_num <= 0 || basket_multi <= 0))
          return LBERR_ARGV_WRONG;
        if (unlikely(((uint64)mem_data & (uint64)(alignof(m_kv) - 1)) != 0))
          return LBERR_ARGV_WRONG; // 键值对节点错位：键与链指针的访问被破坏
        if (unlikely(((uint64)mem_basket & 3ull) != 0))
          return LBERR_ARGV_WRONG; // 篮子项做 4 字节原子访问
        if (unlikely(((uint64)mem_head & (uint64)(alignof(hash_vec_head) - 1)) != 0))
          return LBERR_ARGV_WRONG; // 头内 int64/自旋锁做原子访问

        int64 bnum = calc_basket_num(it_num, basket_multi);
        atomic_store16(&mem_head->is_init, 0); // 先清立头标记：建册中途 core，下次仍走立头重建
        head = mem_head;
        basket = mem_basket;
        kv_vec = reinterpret_cast<m_kv *>(mem_data);
        hash_mask = (uint64)(bnum - 1);
        mem_head->m_lock.init();
        mem_head->i_num = 0;
        mem_head->kv_num = it_num;
        mem_head->is_inshm = 1; // 外部挂接：close 只解绑不释放
        mem_head->basket_size = bnum;
        for (int64 i = 0; i < bnum; ++i)
          basket[i] = -1;                                         // 链尾哨兵
        std::memset(mem_data, 0, (size_t)need_data_size(it_num)); // 键清零
        for (int32 i = 0; i < it_num; ++i)
          kv_vec[i].init();
        atomic_store16(&mem_head->is_init, 1); // 头与数据备好后放行挂接方
      }
      else
      {
        // 重启再挂已立头的表：校验一致后绑定，复位残留锁并收拾崩溃残留
        int32 ret = bind_attach(mem_head, mem_basket, mem_data, basket_multi, it_num);
        if (unlikely(0 != ret))
          return ret;
        mem_head->m_lock.init(); // 旧写者崩溃可能持锁而死：先复位再开门
        recover();
      }
      return 0;
    }

    /**
     * @brief 关闭哈希表，释放资源
     *
     * 现实操作：合上登记簿退出使用——内部申请的整块内存收回，外部内存只解绑不动。
     *
     * 内部申请的整块内存（头部+篮子+键值对）被释放；外部挂接的内存不动，
     * 头部与数据留在原内存里（其他挂接实例不受影响），仅解绑本实例。
     * 须确保无其他线程使用时调用。
     */
    void close()
    {
      if (unlikely(NULL == head))
        return;

      void *tp = head; // 内部申请时块首即头部
      int16 t_inshm = head->is_inshm;
      hash_mask = 0;
      basket = NULL;
      kv_vec = NULL;
      head = NULL;
      if (t_inshm == 0)
      {
        int64 talign = ((int64)alignof(m_kv) > (int64)alignof(hash_vec_head))
                           ? (int64)alignof(m_kv)
                           : (int64)alignof(hash_vec_head);
        ::operator delete(tp, std::align_val_t(talign), std::nothrow_t());
      }
    }

    /**
     * @brief 构造函数
     *
     * 现实操作：无（机制构造：指针与掩码复位到未开册状态）。
     */
    hash_sp_pos() : hash_mask(0), basket(NULL), kv_vec(NULL), head(NULL) {};
    /**
     * @brief 析构函数，自动调用 close() 释放资源
     *
     * 现实操作：无（机制析构：自动合册）。
     */
    ~hash_sp_pos() { close(); }

    /** @brief 禁用拷贝构造函数（持有内存资源，防止二次释放） */
    hash_sp_pos(const hash_sp_pos &) = delete;
    /** @brief 禁用拷贝赋值操作符 */
    hash_sp_pos &operator=(const hash_sp_pos &) = delete;
  };

  /**
   * @brief 固定大小哈希映射的共享内存多进程版
   *
   * 单进程写、多线程读场景，不支持删除。
   *
   * 现实对象：多个进程共用同一本"编号占位登记簿"——登记簿整体放在共享
   * 内存里，各进程挂接同一份；登记 key 到数组槽位的占位，数据本体在配套
   * 的定长数组（vec_fixed）里。
   *
   * 与单进程版 hash_sp_pos 的差别：
   * - 内存恒为外部共享内存挂接（头部/篮子/数据三块由调用方分配，大小见
   *   need_basket_size/need_data_size），无内部申请入口
   * - 写者单进程（头部自旋锁跨进程串行化写），进程内可多线程写；
   *   读者可多线程、多进程同时无锁查找（单写者发布协议保证读到完整节点）
   * - 不支持删除（erase 系列接口已隐藏）：多进程场景不提供删除语义；
   *   需要删除的场景用单进程版（其重启恢复可收拾删除残留）
   * - 接口名与单线程版一致：find 即无锁读路径，insert 内部已加锁，
   *   多线程/多进程直接调用
   *
   * 写进程崩溃恢复（写者重启再挂时自动进行，收拾规则见
   * hash_sp_pos::recover）：复位旧写者可能持锁而死的锁；不可达但已
   * 占位的节点按可信键重新挂回（插入中断＝补完插入，删除中断＝回滚
   * 删除），不可达且已置空的收成空闲，计数重数——已发布的活键不丢。
   *
   * @tparam K 键类型，必须为POD类型
   * @tparam HASH 哈希函数类型
   */
  template <typename K, typename HASH>
  class hash_mp_pos : private hash_sp_pos<K, HASH>
  {
  private:
    using base_t = hash_sp_pos<K, HASH>;
    using base_t::head;

    int32 is_writer; ///< 写者身份：1=写者（可插入），0=读者（只读挂接）
    int32 new_mem;   ///< 预留：恒为 0（多进程版内存恒为外部挂接）

  public:
    using base_t::basket_size;      ///< 篮子数量
    using base_t::find;             ///< 无锁读：按键查槽位 / 校验槽位（两个重载）
    using base_t::free_num;         ///< 空闲槽位数量
    using base_t::need_basket_size; ///< 篮子区大小计算（静态）
    using base_t::need_data_size;   ///< 数据区大小计算（静态）
    using base_t::size;             ///< 已登记数量
    using base_t::total_num;        ///< 总容量

    /**
     * @brief 插入键值对（多线程/多进程直接调用，内部加锁）
     *
     * 现实操作：在共享登记簿上为 key 占住指定数组槽位（写者专用；持共享内存写锁跨进程串行，先查重）。
     *
     * 只读挂接的读者实例不可写。头部自旋锁在共享内存里，跨进程串行化
     * 单一写者；读者查找不加锁。
     *
     * @param[in] pos 要占位的数组位置（由调用方分配，如数组的追加/插洞结果）
     * @param[in] key 要插入的键
     * @return int32 0 成功，LBERR_NOT_SUPPORT表示非写者实例不可写
     * （只读挂接或未初始化），其余同 hash_sp_pos::insert_mth
     */
    int32 insert(int32 pos, const K &key)
    {
      if (unlikely(is_writer == 0))
        return LBERR_NOT_SUPPORT;
      return base_t::insert_mth(pos, key);
    }

    /**
     * @brief 初始化：挂接共享内存
     *
     * 现实操作：把本进程挂上共享登记簿——写者首用立头建册、重启收拾残册，读者只读挂接。
     *
     * 三块内存（头部/篮子/数据）由调用方从共享内存分配并传入，大小与
     * 对齐要求见 hash_sp_pos::init（外部内存版）。
     *
     * 写者挂接（is_wr=1，仅单进程，进程内可多线程写）两条路径都由基类
     * init 完成：首用立头建册（置 is_init 放行读者）；重启再挂则校验
     * 一致后复位旧写者残留的锁并收拾崩溃残留（见 hash_sp_pos::recover）。
     *
     * 读者挂接（is_wr=0，可多进程同时挂接）：走只读绑定（bind_attach），
     * 须写者已立头（is_init=1），否则返回 LBERR_OBJ_INIT_FAIL 由调用方
     * 稍后重试（不等待）；本实例不向共享内存写一个字节，写接口对本
     * 实例返回 LBERR_NOT_SUPPORT。
     *
     * 已初始化时静默返回 0，重复 init 须先 close()。
     *
     * @param[in] mem_head 头部内存首址
     * @param[in] mem_basket 篮子数组首址
     * @param[in] mem_data 数据区首址
     * @param[in] basket_multi 篮子倍数（须与立头时一致）
     * @param[in] it_num 键值对容量（须与立头时一致）
     * @param[in] is_wr 1=写者挂接，0=读者挂接
     * @return 0=成功；
     *         LBERR_OBJ_INIT_FAIL=读者挂接时头部尚未立头；
     *         其余同 hash_sp_pos::init（外部内存版）
     */
    int32 init(hash_vec_head *mem_head, int32 *mem_basket, void *mem_data,
               int32 basket_multi, int32 it_num, int32 is_wr)
    {
      if (unlikely(NULL != head))
        return 0; // 已初始化：静默成功（重复 init 须先 close）

      if (unlikely(0 != is_wr))
      {
        // 写者挂接：首用立头／重启收拾（复位锁＋recover）都由基类 init 完成
        int32 ret = base_t::init(mem_head, mem_basket, mem_data, basket_multi, it_num);
        if (unlikely(ret != 0))
          return ret;
        is_writer = 1;
      }
      else
      {
        // 读者挂接：只读绑定（头部未立头返回 INIT_FAIL 由调用方重试），
        // 不写共享内存一个字节
        int32 ret = base_t::bind_attach(mem_head, mem_basket, mem_data, basket_multi, it_num);
        if (unlikely(ret != 0))
          return ret;
        is_writer = 0;
      }
      new_mem = 0;
      return 0;
    }

    /**
     * @brief 关闭，解绑本实例
     *
     * 现实操作：退出共享登记簿的使用——写者退出时标记整表拆除（可重建），读者退出只解绑。
     *
     * 共享内存不释放（释放/解除映射归调用方）。写者关闭＝整表拆除：
     * 复位头部立头标记（is_init=0），同一共享内存段之后可被重新立头
     * （旧数据作废）——写者想跨正常重启保数据时不调用 close，直接
     * 让进程退出（下次以写者身份再挂即走恢复路径）。读者关闭仅解绑，
     * 不动共享内存一个字节。
     * 须确保无其他线程/进程使用时调用。
     */
    void close()
    {
      if (unlikely(NULL == head))
        return;

      hash_vec_head *th = head;
      base_t::close(); // 外部挂接：仅解绑
      if (is_writer == 1)
      {
        // 写者主动关闭＝整表拆除：复位立头标记，同一共享内存段可重新立头
        atomic_store16(&th->is_init, 0);
      }
      is_writer = 0;
      new_mem = 0;
    }

    /**
     * @brief 构造函数
     *
     * 现实操作：无（机制构造：身份与指针复位）。
     */
    hash_mp_pos() : base_t(), is_writer(0), new_mem(0) {}
    /**
     * @brief 析构函数，自动调用 close() 解绑
     *
     * 现实操作：无（机制析构：自动退出使用）。
     */
    ~hash_mp_pos() { close(); }

    /** @brief 禁用拷贝构造函数（挂接共享内存资源，防止误复制） */
    hash_mp_pos(const hash_mp_pos &) = delete;
    /** @brief 禁用拷贝赋值操作符 */
    hash_mp_pos &operator=(const hash_mp_pos &) = delete;
  };

} // namespace lb_common
