#pragma once

/**
 * @file hash_map_mth.h
 * @brief 多线程哈希映射模块
 *
 * 这是一个可动态扩展的支持多线程的哈希map。
 *
 * 限制：
 *    1. key, value应尽量为POD类型，不应含虚接口
 *    2. value应当尽量小，过大或非POD类型应存指针
 *    3. 一般用于全局性缓存池，而非临时
 *    4. 初始化尽量单线程
 *    5. 只增不删、无遍历：不提供单键删除与遍历接口，只能按已知 key 查找，
 *       重置只能 clear() 整表清空
 *
 * 特征：
 *    1. 使用表级的原子读写自旋锁支持多线程查找插入（无删除接口，只增表）
 *    2. 通过扩展时，新申请篮子数组，复制旧篮子后，再更新篮子指针来
 *       拆分查找和扩展，使扩展独立不影响查找，从而实现非对称锁。
 *    3. 使用全局扩展锁互斥保证唯一扩展（clear/init 同样经它串行）
 *    4. 扩展采用非一次性重新哈希，而在后续插入时按步长哈希。
 *       为此，篮子大小设定为2的幂，篮子项内分单双冲突链表，
 *       扩展按2倍扩展，这样扩展后，篮子i的单数冲突表在篮子i+n中（n为原大小）
 *       双数仍保持在i中
 *    5. 无锁读发布契约：插入时节点 key/val/next 先写、链头经原子 release
 *       发布；find(need_lock=0) 以原子 acquire 读链头，配对建立 happens-before，
 *       在不扩容的前提下支持"并发插入 + 无锁 find"（详见 find 注释）
 *
 * @note 使用模板实现，N为哈希块大小
 */

#include "comm_errno.h"
#include "comm_sys.h"
// #include "matomic.h"
#include "mlock.h"
#include "mutils.h"

#include <new>

namespace lb_common
{
  /**
   * @brief 多线程哈希映射类
   *
   * 这是一个支持动态扩展的多线程安全哈希表，使用分离锁策略优化并发性能。
   * 支持高并发的读、写和插入操作；不提供单键删除与遍历，重置只能 clear() 整表清空。
   *
   * @tparam N 哈希块大小，每个块包含的键值对数量
   * @tparam K 键类型
   * @tparam V 值类型
   * @tparam HASH 哈希函数类型
   */
  // V 应当尽量小，大的应存指针
  template <int32 N, typename K, typename V, typename HASH>
  class hash_map_mth
  {
  private:
    /**
     * @brief 哈希表键值对节点结构
     *
     * 用于存储哈希表中的单个键值对，支持链表冲突解决
     *
     * @tparam T_K 键类型
     * @tparam T_V 值类型
     */
    template <typename T_K, typename T_V>
    struct hash_mth_kv
    {
      T_K key;           ///< 键
      hash_mth_kv *next; ///< 指向下一个冲突节点的指针
      T_V val;           ///< 值
      int32 pos;         ///< 在块中的位置索引
      int32 next_free;   ///< 下一个空闲位置的索引
    };
    using m_kv = hash_mth_kv<K, V>;

    /**
     * @brief 哈希表篮子结构
     *
     * 每个篮子包含两个链表：偶数链表和奇数链表
     * 用于支持动态扩展时的增量重新哈希
     */
    struct hash_mth_basket
    {
      int32 need_rehash; ///< 是否需要重新哈希的标志
      m_kv *list_even;   ///< 偶数哈希值的链表头
      m_kv *list_odd;    ///< 奇数哈希值的链表头
    };

    /**
     * @brief 哈希表键值对块管理类
     *
     * 管理固定大小的键值对存储块，支持快速分配和回收
     *
     * @tparam N_B 块大小，每个块包含的键值对数量
     */
    template <int32 N_B>
    class hash_kv_block
    {
    protected:
      int32 free_pos;          ///< 当前空闲位置索引
      hash_kv_block *next;     ///< 指向下一个空闲块的指针
      hash_kv_block *all_next; ///< 指向所有已分配块的链表指针
      m_kv datas[N_B];         ///< 存储键值对的数组

      friend class hash_map_mth;

    public:
      /**
       * @brief 从块中获取一个空闲的键值对节点
       *
       * @param[out] o_buf 输出参数，返回获取到的节点指针
       * @return int32 0表示成功，LBERR_OBJ_IS_EMPTY表示块已满
       */
      FORCE_INLINE int32 get(m_kv *&o_buf)
      {
        if (likely(free_pos != -1))
        {
          o_buf = &(datas[free_pos]);
          free_pos = o_buf->next_free;
          return 0;
        }
        return LBERR_OBJ_IS_EMPTY;
      }
      /**
       * @brief 将节点归还到块中
       *
       * @param[in] pbuf 要归还的节点指针
       */
      FORCE_INLINE void back(m_kv *pbuf)
      {
        pbuf->next = NULL;
        pbuf->next_free = free_pos;
        free_pos = pbuf->pos;
      }

      /**
       * @brief 初始化块，设置空闲链表
       */
      void init()
      {
        free_pos = 0;
        next = NULL;
        all_next = NULL;

        datas[N_B - 1].next = NULL;
        datas[N_B - 1].pos = N_B - 1;
        datas[N_B - 1].next_free = -1;

        for (int32 i = N_B - 2; i >= 0; --i)
        {
          datas[i].next = NULL;
          datas[i].pos = i;
          datas[i].next_free = i + 1;
        }
      }
      /**
       * @brief 构造函数
       */
      hash_kv_block()
      {
        free_pos = 0;
        next = NULL;
        all_next = NULL;
      };
      /**
       * @brief 析构函数
       */
      ~hash_kv_block() {};
    };

    atomic_rwlock data_lock;     ///< 数据读写锁，保护哈希表数据结构
    int32 hash_bit;              ///< 哈希位数，2的幂数
    uint64 hash_mask;            ///< 哈希掩码，等于(2^hash_bit - 1)
    hash_mth_basket *basks;      ///< 篮子数组指针
    uint64 num;                  ///< 当前存储的键值对数量
    uint64 rehash_pos;           ///< 重新哈希的位置指针
    hash_kv_block<N> *kv_pool;   ///< 空闲块链表头指针
    rwlock exp_lock;             ///< 扩展互斥锁（扩容/clear/init 串行化）
    hash_kv_block<N> *alloc_kvs; ///< 所有已分配块的链表头指针

  public:
    /**
     * @brief 查找指定键的值
     *
     * @param[out] o_val 输出参数，返回找到的值
     * @param[in] key 要查找的键
     * @param[in] need_lock 是否需加锁。need_lock=0 仅限以下两种场景：
     *   1) map 构造完成后只读，无任何并发写；
     *   2) 并发插入（写侧由写锁串行）+ 多读者无锁 find，且必须同时满足：
     *      a. init 在所有读写线程启动前完成；
     *      b. 容量预留足够，插入总数 < 篮子数/2，扩容永不触发
     *         （扩容会 delete 旧篮子数组，无锁读者将读到已释放内存）；
     *      c. 只插入、不 update、不 clear（就地改值/整表释放与无锁读竞态）。
     *      发布可见性由链头 release/acquire 原子配对保证：读到链头即可读到
     *      节点完整的 key/val/next；挂链之前的插入对读者暂不可见（最终可见）。
     * @return int32
     * 0表示成功，LBERR_OBJ_NOT_HAVE表示键不存在，
     * LBERR_OBJ_STATE_LIMIT表示未初始化/已销毁（状态限制错误，统一码）
     */
    int32 find(V &o_val, const K &key, int32 need_lock = 1)
    {
      if (unlikely(0 == hash_mask))
        return LBERR_OBJ_STATE_LIMIT;

      uint64 tk = HASH()(key);
      int32 ret = 0;

      if (need_lock == 1)
      {
        data_lock.read_lock();
        ret = find_basket(o_val, key, basks[tk & hash_mask]);
        data_lock.read_unlock();
      }
      else
      {
        ret = find_basket(o_val, key, basks[tk & hash_mask]);
      }

      return ret;
    }

    /**
     * @brief 更新已存在键的值
     *
     * 持写锁就地更新值。"插入或更新"语义的组合方式：
     *   - 单写者（全部写操作在同一线程序列内）：update 未命中转 insert_new；
     *   - 多写者：insert_new 不查重，不能用此组合——update 放锁到 insert_new
     *     拿锁之间键可被他人插入，产生不可清除的重复节点。安全做法是先
     *     insert(val, key)，若返回 LBERR_OBJ_HAVE_EXIST（键已在）再
     *     update(val, key)：本表无删除接口，键一旦存在不会消失，后续
     *     update 必命中。
     *
     * @note 就地改写已发布节点的 val，与 find(need_lock=0) 并发时存在数据竞争，
     *       无锁读契约场景下禁止调用（见 find 的 need_lock 注释）
     *
     * @param[in] val 新值
     * @param[in] key 要查找的键
     * @return int32 0表示成功，LBERR_OBJ_NOT_HAVE表示键不存在，
     * LBERR_OBJ_STATE_LIMIT表示未初始化/已销毁（状态限制错误，统一码）
     */
    int32 update(V &val, const K &key)
    {
      if (unlikely(hash_mask == 0))
        return LBERR_OBJ_STATE_LIMIT;

      uint64 tk = HASH()(key);
      data_lock.write_lock();
      hash_mth_basket &tb = basks[tk & hash_mask];
      m_kv *tp = tb.list_even;
      while (NULL != tp)
      {
        if (tp->key == key)
        {
          tp->val = val;
          data_lock.write_unlock();
          return 0;
        }
        tp = tp->next;
      }
      tp = tb.list_odd;
      while (NULL != tp)
      {
        if (tp->key == key)
        {
          tp->val = val;
          data_lock.write_unlock();
          return 0;
        }
        tp = tp->next;
      }
      data_lock.write_unlock();
      return LBERR_OBJ_NOT_HAVE;
    }

    /**
     * @brief 插入新的键值对（不查重，调用方必须保证键不存在）
     *
     * @note 本函数不做键存在性检查：同键重复插入会静默产生重复节点——
     *       find 只命中链头新者，size 多计，旧节点无删除接口可清除，
     *       只能 clear() 整表重置。需要查重请用 insert()。
     *
     * @param[in] val 要插入的值
     * @param[in] key 要插入的键
     * @return int32 0表示成功，LBERR_MEM_ALLOC_FAIL表示内存分配失败，
     * LBERR_OBJ_STATE_LIMIT表示未初始化/已销毁（状态限制错误，统一码）
     */
    int32 insert_new(V &val, const K &key)
    {
      // hash_kv_block<N> *tblk = NULL;
      // P1-20: 未 init 直接 insert 会触发扩展，expand 返回 0（ts<=hash_mask+1=1），
      // insert_new 看到 tnum_basks==0 后 continue → 死循环。
      // 修复：入口判 hash_mask==0 返回错误（业务必须先 init）。
      if (unlikely(hash_mask == 0)) {
        return LBERR_OBJ_STATE_LIMIT;
      }
      uint64 tk = HASH()(key);
      m_kv *tnkv = NULL;

      while (true)
      {
        data_lock.write_lock();

        uint64 tcur_size = hash_mask > 0 ? (hash_mask + 1) : 0;
        if (unlikely((num << 1) >= tcur_size))
        {
          data_lock.write_unlock(); // 让读继续可读

          // 若插入数量超过篮子大小的1/2，则扩展篮子大小*2
          exp_lock.write_lock(); // 扩展互斥
          hash_mth_basket *tpn_basks = NULL;
          int64 tnum_basks = expand(tpn_basks, tcur_size * 2);
          if (unlikely(tnum_basks <= 0))
          {
            exp_lock.write_unlock();

            if (tnum_basks == 0) // 其他已经扩展
              continue;
            return LBERR_MEM_ALLOC_FAIL;
          }

          hash_mth_basket *tpold_basks;
          data_lock.write_lock();
          hash_bit += 1;
          tpold_basks = basks;
          basks = tpn_basks;
          hash_mask = tnum_basks - 1;
          rehash_pos = 0;
          data_lock.write_unlock();
          exp_lock.write_unlock();

          if (NULL != tpold_basks)
            delete[] tpold_basks;

          continue;
        }

        int32 ret = alloc_kv(tnkv);
        if (ret < 0)
        {
          data_lock.write_unlock();

          hash_kv_block<N> *tnblk = new (std::nothrow) hash_kv_block<N>;
          if (NULL == tnblk)
            return LBERR_MEM_ALLOC_FAIL;
          tnblk->init();

          data_lock.write_lock();
          tnblk->next = kv_pool;
          kv_pool = tnblk;
          tnblk->all_next = alloc_kvs;
          alloc_kvs = tnblk;
          alloc_kv(tnkv);
        }

        hash_mth_basket &tbask = basks[tk & hash_mask];
        // 落点篮子还挂着待分拣标记时，先分拣偶数链再挂新节点。
        // 机制约定"待分拣篮子的键全在偶数链"（insert 查重的 insert_find_basket
        // 依赖它只扫偶数链）；不先分拣，本键按哈希位挂进奇数链就打破该约定，
        // 随后带查重的 insert 会漏查再插一份同键节点，且无删除接口可清除。
        if (tbask.need_rehash == 1)
        {
          rehash_basket(tbask);
        }
        // 无锁读发布契约：key/val/next 必须先于链头的原子 release 发布完成，
        // find(need_lock=0) 经 acquire 读到链头后即可安全读这些字段
        tnkv->key = key;
        tnkv->val = val;
        if (((tk >> hash_bit) & 1) == 0)
        {
          tnkv->next = tbask.list_even;
          atomic_store_ptr(&tbask.list_even, tnkv);
        }
        else
        {
          tnkv->next = tbask.list_odd;
          atomic_store_ptr(&tbask.list_odd, tnkv);
        }
        num++;

        ret = 7;
        // 每次新插入，最多扫描 7 个篮子做增量 rehash（其中仅 need_rehash==1 的
        // 才真正搬移），多次插入逐步推进，最终所有篮子都会 rehash 过
        while (ret > 0 && rehash_pos <= hash_mask)
        {
          if (basks[rehash_pos].need_rehash == 1)
          {
            rehash_basket(basks[rehash_pos]);
          }
          ++rehash_pos;
          --ret;
        }
        data_lock.write_unlock();
        return 0;
      }
      // 完全不可达（编译器可能产生 -Wunreachable-code 警告，且会被优化掉）。
      // 已删除。
    }

    /**
     * @brief 插入键值对（键已存在返回 LBERR_OBJ_HAVE_EXIST，不更新值）
     *
     * 与insert_new的区别是会先检查键是否已存在
     *
     * @param[in] val 要插入的值
     * @param[in] key 要插入的键
     * @return int32
     * 0表示成功，LBERR_OBJ_HAVE_EXIST表示键已存在，LBERR_MEM_ALLOC_FAIL表示内存分配失败，
     * LBERR_OBJ_STATE_LIMIT表示未初始化/已销毁（状态限制错误，统一码）
     */
    int32 insert(V &val, const K &key)
    {
      // hash_kv_block<N> *tblk = NULL;
      // P1-20: 同 insert_new，未 init 时死循环（expand 返回 0 后 continue）。
      if (unlikely(hash_mask == 0)) {
        return LBERR_OBJ_STATE_LIMIT;
      }
      uint64 tk = HASH()(key);
      m_kv *tnkv = NULL;

      while (true)
      {
        data_lock.write_lock();

        uint64 tcur_size = hash_mask > 0 ? (hash_mask + 1) : 0;
        if (unlikely((num << 1) >= tcur_size))
        {
          data_lock.write_unlock(); // 让读继续可读

          // 若插入数量超过篮子大小的1/2，则扩展篮子大小*2
          exp_lock.write_lock(); // 扩展互斥
          hash_mth_basket *tpn_basks = NULL;
          int64 tnum_basks = expand(tpn_basks, tcur_size * 2);
          if (unlikely(tnum_basks <= 0))
          {
            exp_lock.write_unlock();

            if (tnum_basks == 0) // 其他已经扩展
              continue;
            return LBERR_MEM_ALLOC_FAIL;
          }

          hash_mth_basket *tpold_basks;
          data_lock.write_lock();
          hash_bit += 1;
          tpold_basks = basks;
          basks = tpn_basks;
          hash_mask = tnum_basks - 1;
          rehash_pos = 0;
          data_lock.write_unlock();
          exp_lock.write_unlock();

          if (NULL != tpold_basks)
            delete[] tpold_basks;

          continue;
        }

        int32 ret = alloc_kv(tnkv);
        if (ret < 0)
        {
          data_lock.write_unlock();

          hash_kv_block<N> *tnblk = new (std::nothrow) hash_kv_block<N>;
          if (NULL == tnblk)
            return LBERR_MEM_ALLOC_FAIL;
          tnblk->init();

          data_lock.write_lock();
          tnblk->next = kv_pool;
          kv_pool = tnblk;
          tnblk->all_next = alloc_kvs;
          alloc_kvs = tnblk;
          alloc_kv(tnkv);
        }

        CACHE_PREFETCH_TMP((void *)tnkv, 1);

        hash_mth_basket &tbask = basks[tk & hash_mask];
        ret = insert_find_basket(key, tbask);
        if (ret == 0)
        {
          kv_pool->back(tnkv);
          data_lock.write_unlock();
          return LBERR_OBJ_HAVE_EXIST;
        }

        tnkv->key = key;
        tnkv->val = val;

        if (((tk >> hash_bit) & 1) == 0)
        {
          tnkv->next = tbask.list_even;
          atomic_store_ptr(&tbask.list_even, tnkv);
        }
        else
        {
          tnkv->next = tbask.list_odd;
          atomic_store_ptr(&tbask.list_odd, tnkv);
        }
        num++;

        ret = 7;
        // 每次新插入，最多扫描 7 个篮子做增量 rehash（其中仅 need_rehash==1 的
        // 才真正搬移），多次插入逐步推进，最终所有篮子都会 rehash 过
        while (ret > 0 && rehash_pos <= hash_mask)
        {
          if (basks[rehash_pos].need_rehash == 1)
          {
            rehash_basket(basks[rehash_pos]);
          }
          ++rehash_pos;
          --ret;
        }
        data_lock.write_unlock();
        return 0;
      }
    }

    /**
     * @brief 清空哈希表数据（保留篮子数组 basks；全部 kv 节点块被释放，下次插入重新分配）
     */
    void clear()
    {
      exp_lock.write_lock();
      data_lock.write_lock();

      if (NULL != basks)
      {
        for (uint64 i = 0; i < hash_mask + 1; i++)
        {
          basks[i].need_rehash = 0;
          basks[i].list_even = NULL;
          basks[i].list_odd = NULL;
        }
      }
      num = 0;
      rehash_pos = hash_mask + 1;

      kv_pool = NULL;
      while (NULL != alloc_kvs)
      {
        hash_kv_block<N> *tpb = alloc_kvs;
        alloc_kvs = alloc_kvs->all_next;
        delete tpb;
      }
      alloc_kvs = NULL;

      data_lock.write_unlock();
      exp_lock.write_unlock();
    }

    /**
     * @brief 获取哈希表中元素的数量
     *
     * @return uint64 元素数量
     */
    FORCE_INLINE uint64 size() const { return num; }
    /**
     * @brief 获取篮子数组的大小
     *
     * @return uint64 篮子数量
     */
    FORCE_INLINE uint64 basket_size() const { return (hash_mask > 0 ? (hash_mask + 1) : 0); }

    /**
     * @brief 初始化哈希表
     *
     * @param[in] init_num 初始容量，小于等于0时使用默认值
     * @return int32 0表示成功，其他值表示错误
     */
    int32 init(int64 init_num)
    {
      if (init_num <= 0)
      {
        init_num = N * 2;
      }

      int32 tn = comm_utils::calc_power(init_num);
      int64 ts = (1LL << tn);

      exp_lock.write_lock();
      data_lock.write_lock();

      if (hash_mask > 0)
      {
        data_lock.write_unlock();
        exp_lock.write_unlock();
        return 0;
      }

      hash_bit = 0;
      hash_mask = 0;
      basks = NULL;
      num = 0;
      rehash_pos = 0;
      kv_pool = NULL;
      alloc_kvs = NULL;

      hash_mth_basket *tpbask = NULL;
      int32 ret = expand(tpbask, ts);
      if (ret < 0)
      {
        data_lock.write_unlock();
        exp_lock.write_unlock();
        return ret;
      }

      hash_bit = tn;
      hash_mask = ts - 1;
      basks = tpbask;
      num = 0;
      rehash_pos = ts;

      hash_kv_block<N> *tnblk = new (std::nothrow) hash_kv_block<N>;
      if (NULL == tnblk)
      {
        data_lock.write_unlock();
        exp_lock.write_unlock();
        return LBERR_MEM_ALLOC_FAIL;
      }
      tnblk->init();

      tnblk->next = kv_pool;
      kv_pool = tnblk;
      tnblk->all_next = alloc_kvs;
      alloc_kvs = tnblk;

      data_lock.write_unlock();
      exp_lock.write_unlock();
      return 0;
    }

    /**
     * @brief 构造函数
     */
    hash_map_mth() : hash_bit(0), hash_mask(0), basks(NULL), num(0), rehash_pos(0), kv_pool(NULL), alloc_kvs(NULL)
    {
      data_lock.init();
    };
    /**
     * @brief 析构函数
     */
    ~hash_map_mth()
    {
      clear();
      if (NULL != basks)
      {
        delete[] basks;
        basks = NULL;
        hash_bit = 0;
        hash_mask = 0;
      }
    };

    // P1-18: 持有 basks、kv_pool、alloc_kvs 等裸资源，禁止拷贝构造/赋值避免双重释放。
    hash_map_mth(const hash_map_mth &) = delete;
    hash_map_mth &operator=(const hash_map_mth &) = delete;
    hash_map_mth(hash_map_mth &&) = delete;
    hash_map_mth &operator=(hash_map_mth &&) = delete;

  private:
    /**
     * @brief 在指定篮子中查找键值对
     *
     * @param[out] o_val 输出参数，返回找到的值
     * @param[in] key 要查找的键
     * @param[in] tb 篮子引用
     * @return int32 0表示成功，LBERR_OBJ_NOT_HAVE表示键不存在
     */
    int32 find_basket(V &o_val, const K &key, hash_mth_basket &tb)
    {
      // 链头用原子 acquire 读，与插入侧的 release 发布配对：
      // 读到链头后，节点的 key/val/next 必为发布前写入的完整值
      m_kv *tp = atomic_load_ptr(&tb.list_even);
      while (NULL != tp)
      {
        if (tp->key == key)
        {
          o_val = tp->val;
          return 0;
        }
        tp = tp->next;
      }
      tp = atomic_load_ptr(&tb.list_odd);
      while (NULL != tp)
      {
        if (tp->key == key)
        {
          o_val = tp->val;
          return 0;
        }
        tp = tp->next;
      }
      return LBERR_OBJ_NOT_HAVE;
    }

    /**
     * @brief 在插入时查找篮子中的键，同时进行重新哈希
     *
     * @param[in] key 要查找的键
     * @param[in] tb 篮子引用
     * @return int32 0表示键已存在，LBERR_OBJ_NOT_HAVE表示键不存在
     */
    int32 insert_find_basket(const K &key, hash_mth_basket &tb)
    {
      if (tb.need_rehash == 0)
      {
        V tf_val;
        return find_basket(tf_val, key, tb);
      }

      // 发生篮子扩展，并且该篮子未重新hash
      // 遍历链表，查看是否存在并重新hash每项
      int32 ret = LBERR_OBJ_NOT_HAVE;
      m_kv *tprev = NULL;
      m_kv *tp = tb.list_even;
      while (NULL != tp)
      {
        if (tp->key == key)
        {
          ret = 0;
        }

        int64 tk = HASH()(tp->key);
        // tk>>hash_bit 等价于 tk/(hash_mask+1)
        if (((tk >> hash_bit) & 1) == 0)
        {
          // tk>>hash_bit为双数，保持在原篮子的双数
          tprev = tp;
          tp = tp->next;
        }
        else
        {
          m_kv *tnext = tp->next;
          if (NULL == tprev)
          {
            tb.list_even = tnext;
          }
          else
          {
            tprev->next = tnext;
          }
          tp->next = tb.list_odd;
          tb.list_odd = tp;
          tp = tnext;
        }
      }
      tb.need_rehash = 0;
      return ret;
    }

    /**
     * @brief 从空闲块链表中分配一个键值对节点
     *
     * @param[out] o_buf 输出参数，返回分配到的节点指针
     * @return int32 0表示成功，LBERR_MEM_ALLOC_FAIL表示分配失败
     */
    FORCE_INLINE int32 alloc_kv(m_kv *&o_buf)
    {
      while (NULL != kv_pool)
      {
        if (0 == kv_pool->get(o_buf))
          return 0;
        kv_pool = kv_pool->next;
      }
      return LBERR_MEM_ALLOC_FAIL;
    }
    /**
     * @brief 重新哈希指定篮子
     *
     * 将偶数链表中需要移动的节点移动到奇数链表
     *
     * @param[in] tb 篮子引用
     */
    void rehash_basket(hash_mth_basket &tb)
    {
      m_kv *tprev = NULL;
      m_kv *tp = tb.list_even;
      while (NULL != tp)
      {
        uint64 tk = HASH()(tp->key);
        if (((tk >> hash_bit) & 1) == 0)
        {
          tprev = tp;
          tp = tp->next;
        }
        else
        {
          m_kv *tnext = tp->next;
          if (NULL == tprev)
          {
            tb.list_even = tnext;
          }
          else
          {
            tprev->next = tnext;
          }
          tp->next = tb.list_odd;
          tb.list_odd = tp;
          tp = tnext;
        }
      }
      tb.need_rehash = 0;
    }

    /**
     * @brief 扩展哈希表篮子数组
     *
     * @param[out] o_baskets 输出参数，返回新的篮子数组指针
     * @param[in] ts 新的篮子数量
     * @return int64 新篮子数量，负数表示错误
     *
     * @note 本函数对旧篮子链头的读不持数据锁（调用方仅持扩展写锁），
     *       当前正确性依赖以下前提，新增改链/删除类接口前必须重审此处：
     *       1. num 只增不减（本表无单键删除接口）：扩容窗口内阈值条件
     *          (num<<1)>=篮子数 持续成立，并发插入只能去排扩展锁队，
     *          改链头的直插路径在旧数组存活期间不可达；
     *       2. 所有改链操作（挂链、分拣迁移）都经阈值判定后执行；
     *       3. 旧数组 delete 的安全性依赖发布在数据写锁内完成、加锁读者
     *          全程持读锁；find(need_lock=0) 的契约另行禁止扩容场景。
     */
    int64 expand(hash_mth_basket *&o_baskets, uint64 ts)
    {
      if (unlikely(ts <= hash_mask + 1))
      {
        return 0;
      }
      // 直接申请新的内存
      hash_mth_basket *tpm = new (std::nothrow) hash_mth_basket[ts];
      if (NULL == tpm)
        return LBERR_MEM_ALLOC_FAIL;

      uint64 i = 0;
      if (hash_mask == 0)
      {
        for (i = 0; i < ts; i++)
        {
          tpm[i].need_rehash = 0;
          tpm[i].list_even = NULL;
          tpm[i].list_odd = NULL;
        }
        o_baskets = tpm;
        return ts;
      }

      // 将原篮子按单双复制到新篮子内存，
      // 原双数复制到新篮子相同桶的双数
      // 原单数复制到新篮子的+原篮子数量的扩展桶的双数
      uint64 old_size = (hash_mask + 1);
      for (i = 0; i < old_size; i++)
      {
        tpm[i].need_rehash = 1;
        tpm[i].list_even = basks[i].list_even;
        tpm[i].list_odd = NULL;
      }
      for (i = old_size; i < ts; i++)
      {
        tpm[i].need_rehash = 1;
        tpm[i].list_even = basks[i - old_size].list_odd;
        tpm[i].list_odd = NULL;
      }

      o_baskets = tpm;
      return ts;
    }

  };

} // namespace lb_common

/*
 * ============ 未来方案备忘：只读迭代器（块竞技场遍历，方案C）——仅设计，未实现 ============
 * 适用判定：在线/高频只读遍历（写流量不能停）用本方案；低频审计导出改用
 * "持数据读锁整表拷贝快照"（工程更小、语义为完全一致快照），不必采用本方案。
 *
 * 【核心思路】
 * 本表只增不删，所有节点都活在 hash_kv_block<N> 大块里、按 alloc_kvs 链串起，
 * 块一旦分配永不移动，只有 clear() 会释放。迭代器不走篮子数组——因此与扩容
 * （换篮子数组/删旧数组）和待分拣状态（need_rehash）天然解耦，沿块链逐块
 * 访问节点即可遍历全表。
 *
 * 【需要补的三件事】
 * 1. 节点"已挂链"标志（发布契约扩展一位）
 *    - hash_mth_kv 增加一个标志字段；
 *    - 插入路径在写完 key/val 之后、链头 release 原子发布之前置位；
 *    - 用途：区分"已挂链的活节点"与"查重退还的空槽/从未使用的槽"；
 *    - back() 归还节点（insert 查重命中路径）时标志不置位。
 * 2. 迭代器活动计数（原子整数）
 *    - 迭代器构造/首次取块时 +1，析构时 -1；
 *    - clear() 删块之前等计数归零（clear 罕见，自旋+yield 可接受）；
 *    - 防饿死：clear 先置"关闭中"标志，新迭代器看到即拒绝构造；
 *    - find/insert/update 一律不触碰该计数，常态热路径零成本。
 * 3. 逐块短数据读锁
 *    - 读每块槽位内容时持 data_lock 读锁，与"正在填充节点"的插入互斥，
 *      避免读到半截 key/val；
 *    - 块间放锁；块的 all_next 指针创建后不再改写，链向遍历本身无需锁，
 *      块的存活由第 2 条保证。
 *
 * 【语义】
 * - 弱一致：分配序（不是哈希序），迭代开始后新插入的键可能看不到；
 * - 每个活节点恰访问一次（无删除接口保证）；
 * - 同键重复节点（insert_new 误用产生）会如实访问两次；
 * - 值为逐块读取时刻的点值，遍历期间被 update 改过的值前后可能不一致。
 *
 * 【性能特征（对正常操作的影响）】
 * - find（加锁/无锁）、update：零影响；
 * - insert：挂链前多写一个标志（与 key/val 同节点同临界区，实测免费）；
 *   与迭代器的逐块短读锁交错仅微秒级等待，无全停、无阈值引爆点；
 * - 扩容完全不受影响（迭代器不碰篮子数组、不持 exp_lock）；
 * - clear 需等迭代结束。
 *
 * 【明确不做的事（历史教训）】
 * - 不做"回调式 for_each 把用户代码夹进持锁区间"——用户代码里调 insert
 *   撞扩容阈值会自死锁（旧迭代器已删除的 P1 问题）；
 * - 不做全程持 exp_lock 读锁的迭代器（方案B）：迭代期间扩容被挡，表到
 *   阈值后所有写者停摆至迭代结束；
 * - 不做无锁遍历+延迟回收（方案D）：分拣迁移对链头是普通写，需全部改
 *   原子写并引入纪元/风险指针回收框架，代价过高。
 *
 * 【实施规模估计】
 * 节点加一字段、插入路径加一行、活动计数与 clear 等待、迭代器类本体，
 * 连同契约测试约一二百行。
 * ========================================================================================== */

