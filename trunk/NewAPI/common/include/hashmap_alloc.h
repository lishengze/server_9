#pragma once

/**
 * @file hashmap_alloc.h
 * @brief 纯堆可动态扩充键值哈希表模块（单进程，new/delete 直管内存）
 *
 * 现实对象：一本可增容的键值登记簿。登记行（kv 节点）按"块"整批进货
 * （hash_kv_block<N>，每块 N 行，new/delete 直管）；块内空闲行号走
 * free_arr 栈，有空位的块挂空闲块链（free_blocks）、行满的块挂满块链
 * （full_blocks）——双链互通，块满/复活 O(1) 迁移，块被还空时整块
 * delete 归还内存。目录（篮子数组）随装载翻倍扩容并按步长增量分拣
 * （挂链＋奇偶链机制）。无共享内存、无供给器模板参数——定位是进程内
 * 缓存表（一般用于全局性缓存池，而非临时）。
 *
 * 接口按场景分两组（家族口径）：
 *   - 单线程组（find/get/update/insert/erase）：读写都发生在本线程、
 *     无并发者，全程不加锁（含扩容路径）
 *   - 多线程组（find_mth/get_mth/update_mth/insert_mth/erase_mth）：
 *     数据读写锁保护，任意并发安全（find_mth 读者并行）
 *   两组不可混用于同一并发场景（无锁版在多线程下是数据竞争）
 *
 * 并发模型：
 *   - 数据锁（data_lock，atomic_rwlock）：篮子/链/块链/块内栈账/在链数
 *     由它保护——find_mth/get_mth 持读锁，链手术（挂链/摘链/分拣）与
 *     块账变动（发号/还号/块迁移/空块删除）持写锁
 *   - 扩容互斥（expand_lock，rwlock 读写锁）：写者=翻倍者与 clear/init
 *     （串行化）；读者=rd_iterator 终身持有（迭代期挡换数组——提交与
 *     旧数组 delete 都发生在拿过扩容写锁之后，持读锁期间缓存页必不过
 *     期）。翻倍先在新数组上抄旧链头（数据锁外，读者照常读旧数组），
 *     提交在数据写锁内。抄头期间旧链头冻结：expanding 标记置起后直插/注销
 *     写路径见它放锁让路重试——挂链/摘链改的都是链头，不冻结则抄页
 *     可能漏抄新挂的行或抄走已删的行；update 只改节点 val 不动链，
 *     不须让路。置起与清回（提交/失败）都在数据写锁内——拿锁者见到
 *     的标记与当前数组状态永远一致
 *   - 无锁读发布契约（沿家族）：插入时节点 key/val/next 先写完、链头
 *     经原子 release 发布；find()（无锁版）以原子 acquire 读链头，配对
 *     建立 happens-before。无锁读只允许"并发 insert_mth 且容量预留足
 *     够、扩容永不触发"（扩容会 delete 旧篮子数组，无锁读者踩已释放
 *     内存）；**有 erase/update 流量时必须改用 find_mth**（erase 还块
 *     可能整块 delete，无锁读者踩已释放内存；update 就地改值撕裂）
 *
 * 内存特征：
 *   - 峰值内存受装载驱动：装载过半（在链数×2 >= 篮子数）篮子数组翻倍；
 *     kv 块按需一块一块 new，erase 还空整块 delete——峰值受实际在链数
 *     驱动，无容量上限参数（区别于容量受控的 hashmap_expand）；在链数
 *     实际上限 int32 正域（计数与阈值判定均为 32 位）
 *   - 懒申开张：init(0) 零资源立头（不立篮子、不预申请块），读写接口
 *     对空表安全（查改删同"键不存在"口径），首个 insert 才建目录
 *     （按 2×块大小折篮）并按需进块
 *   - 块一旦分配槽位号不变：erase 归还的槽位经 free_arr 栈复用
 *
 * 限制：
 *    1. 键值类型 K/V 必须为平凡可复制类型（static_assert 编译期强制），
 *       不应含虚接口；V 应当尽量小，过大或非 POD 应存指针
 *    2. 遍历只读只向前：弱一致迭代走 rd_iterator（begin() 起、支持 for
 *       循环；契约与限制见其注释）；写入型遍历（边遍边改）不支持
 *    3. init 必须单线程调用（立头期间无并发保护）；close 无——析构即
 *       合账（clear + 释放篮子数组与全部块）
 *
 * @tparam K 键类型
 * @tparam V 值类型
 * @tparam HASH 哈希函数类型（仿函数：HASH()(key) 返回 uint64）
 * @tparam N 每块 kv 节点数（块大小，编译期定；默认 67——块头 20B＋
 *           free_arr 67×4B＝288B＝9×32：8 字节对齐的 K/V 下 datas 数组
 *           在块内恰起始于 32 字节边界且零垫齐，用户裁定）
 */

#include "comm_errno.h"
#include "comm_sys.h"
#include "matomic.h"
#include "mlock.h"
#include "mutils.h"

#include <new>
#include <type_traits>
#include <utility>
#include <vector>

#include <sched.h>

namespace lb_common
{
  /**
   * @brief 纯堆可动态扩充键值哈希表类（操作类）
   *
   * 现实对象：登记簿管理员——手上篮子数组（目录）管键到行的索引，货仓
   * （块链）管行的进销存（按块进货、栈发号回收、空块整块退货）；登记
   * （insert）、查账（find/get）、改值（update）、注销（erase）、换大
   * 目录（扩容＋按步长分拣）、整本清仓（clear）。
   */
  template <typename K, typename V, typename HASH, int32 N = 67>
  class hashmap_alloc
  {
  private:
    struct hash_basket; ///< 篮子类型前向声明（公共段 rd_iterator 的成员声明引用；定义殿后——首个声明定访问域，与殿后定义同域）

  public:
    // ==================== 单线程读写接口（读写在同一线程）====================

    /**
     * @brief 读写在同一线程：按键查找并拷贝取出值（无锁）
     *
     * 现实操作：在登记簿目录上按 key 查登记行，把值拷贝一份交给调用方。
     *
     * 成对读（无锁版防撕裂组合）：先原子读掩码、后原子读篮子数组——
     * 掩码只增且提交侧先发布数组后发布掩码，掩码读到新值即与其发布
     * store 建立同步、其后的数组读必见新数组（"掩码新而数组旧"不可
     * 达）；可达的最坏组合是镜像的"掩码旧而数组新"——小掩码的索引
     * 进大数组恒在界内，只是错篮漏查（属无锁读的最终可见语义）。并发
     * 前提见文件头"无锁读发布契约"。
     * @param[out] o_val 输出参数，返回找到的值（未找到时不改动）
     * @param[in] key 要查找的键
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在，
     * LBERR_OBJ_STATE_LIMIT 表示未初始化
     */
    int32 find(V &o_val, const K &key)
    {
      if (unlikely(1 != atomic_load32(&is_init)))
        return LBERR_OBJ_STATE_LIMIT;
      uint64 tmask = __atomic_load_n(&hash_mask, __ATOMIC_ACQUIRE);
      if (unlikely(0 == tmask))
        return LBERR_OBJ_NOT_HAVE; // 懒申空表（目录未立）：同"键不存在"口径
      uint64 tk = (uint64)HASH()(key);
      hash_basket *tb = atomic_load_ptr(&basks);
      m_kv *tp = find_node(key, tb[tk & tmask]);
      if (likely(NULL != tp))
      {
        o_val = tp->val;
        return 0;
      }
      return LBERR_OBJ_NOT_HAVE;
    }

    /**
     * @brief 读写在同一线程：按键查找并零拷贝取值地址（无锁）
     *
     * 现实操作：查到登记行后把行内值的地址交给调用方（免拷贝）。
     *
     * 同 find 的无锁路径与并发前提；返回地址的时效：该键被 erase/clear
     * 或所在块被还空删除后失效，时效由使用方契约保证。
     * @param[out] o_val 输出参数，返回值地址（未找到时不改动）
     * @param[in] key 要查找的键
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在，
     * LBERR_OBJ_STATE_LIMIT 表示未初始化
     */
    int32 get(V *&o_val, const K &key)
    {
      if (unlikely(1 != atomic_load32(&is_init)))
        return LBERR_OBJ_STATE_LIMIT;
      uint64 tmask = __atomic_load_n(&hash_mask, __ATOMIC_ACQUIRE);
      if (unlikely(0 == tmask))
        return LBERR_OBJ_NOT_HAVE; // 懒申空表（目录未立）
      uint64 tk = (uint64)HASH()(key);
      hash_basket *tb = atomic_load_ptr(&basks);
      m_kv *tp = find_node(key, tb[tk & tmask]);
      if (likely(NULL != tp))
      {
        o_val = &(tp->val);
        return 0;
      }
      return LBERR_OBJ_NOT_HAVE;
    }

    /**
     * @brief 读写在同一线程：按键就地改值（回调式，无锁）——唯一的 update
     *
     * 现实操作：查到登记行后把行内值的引用交给回调就地改——改哪些字段
     * 由回调决定、值经捕获列表带入，免整值两次拷贝；整值替换也是它：
     * update(key, [](V &v){ v = newval; })。
     *
     * 就地改写已发布节点的 val，与无锁读并存在数据竞争，无锁读契约场景
     * 下禁止调用（见 find 注释）；lambda 不得抛异常（抛出会留下半改的
     * 值），lambda 内不得再调本表接口（自嵌调用破坏现场）。
     * @param[in] key 要改值的键
     * @param[in] func 值更新回调（形如 void(V &val)，就地改 val 的部分字段）
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在，
     * LBERR_OBJ_STATE_LIMIT 表示未初始化
     */
    template <typename F>
    int32 update(const K &key, F func)
    {
      if (unlikely(1 != atomic_load32(&is_init)))
        return LBERR_OBJ_STATE_LIMIT; // 未初始化
      if (unlikely(0 == hash_mask))
        return LBERR_OBJ_NOT_HAVE; // 懒申空表（目录未立）
      uint64 tk = (uint64)HASH()(key);
      m_kv *tp = find_node(key, basks[tk & hash_mask]);
      if (likely(NULL != tp))
      {
        func(tp->val);
        return 0;
      }
      return LBERR_OBJ_NOT_HAVE;
    }

    /**
     * @brief 读写在同一线程：登记键值对（键已存在返回 HAVE_EXIST 不改值，无锁）
     *
     * 现实操作：查重后落一行新登记——从有空位的块领一行（块链空则整块
     * new 进货）、写 key/val、挂到篮子链头；装载过半先换大一倍目录再
     * 登记（单线程无并发者，全程无锁含扩容路径）。每次插入顺带推进
     * 最多 REHASH_STEP=5 个篮子的增量分拣。
     *
     * "有则改无则插"组合：先 insert()，返回 LBERR_OBJ_HAVE_EXIST 再调
     * update()（有删除流量时键可能被并发 erase，返 NOT_HAVE 时重走组合）。
     * @param[in] key 要登记的键
     * @param[in] val 要登记的值
     * @return int32 0 成功，LBERR_OBJ_HAVE_EXIST 表示键已存在，
     * LBERR_MEM_ALLOC_FAIL 表示内存分配失败（结构与存量数据完好，可重试），
     * LBERR_OBJ_STATE_LIMIT 表示未初始化
     */
    int32 insert(const K &key, const V &val)
    {
      if (unlikely(1 != atomic_load32(&is_init)))
        return LBERR_OBJ_STATE_LIMIT; // 未初始化
      uint64 tk = (uint64)HASH()(key);

      while (true)
      {
        // 查重最先（用户裁定）：命中只付一趟链走查——到阈值后命中重键不再
        // 白翻页（翻页不增行，阈值条件翻完仍成立与否与命中无关）。懒申空
        // 表（掩码 0、basks 未立）跳过查重直接走建目录
        if (likely(0 != hash_mask))
        {
          hash_basket &tb = basks[tk & hash_mask];
          m_kv *tdummy = NULL; // 仅判存在（insert 语义不改正值）
          // 查重（待分拣篮子由 insert_find_basket 边分拣边查偶数链——
          // 机制约定"待分拣篮子的键全在偶数链"）
          if (unlikely(0 == insert_find_basket(key, tb, tdummy)))
            return LBERR_OBJ_HAVE_EXIST;
        }

        if (unlikely(need_expand()))
        {
          // 未命中且到阈值：换大篮子数组（单线程直建直提交；懒申空表首插
          // 按 2×块大小折篮建初始目录）。翻页后直落发布段（不再重查——
          // 单线程键集不变、装载率翻倍后减半必不连翻）
          bool tfresh = (0 == hash_mask);
          uint64 ts = tfresh ? ((uint64)1 << (uint64)comm_utils::calc_power((int64)N * 2))
                             : (hash_mask + 1) * 2;
          hash_basket *tnb = NULL;
          int64 tn = expand(tnb, ts);
          if (unlikely(tn <= 0))
          {
            if (unlikely(0 == tn))
              continue; // 防御：请求大小不大于当前（正常不可达）
            return (int32)tn;
          }
          hash_basket *tob = basks;
          change_basket(tnb, (uint64)tn, tfresh);
          if (likely(NULL != tob))
            delete[] tob;
          // 翻页后直落发布段（不再 continue 重走）：单线程装载率翻倍后减
          // 半必不连翻；发布段按新掩码重取篮子，新键挂新页正确链
        }

        m_kv *tnkv = NULL;
        if (unlikely(0 != alloc_kv(tnkv)))
        {
          // 有空位的块耗尽：整块 new 进货挂空闲块链，直接从新块取格直落
          // 发布（单线程键集不变，查重已过）
          hash_kv_block *tnblk = new (std::nothrow) hash_kv_block;
          if (unlikely(NULL == tnblk))
            return LBERR_MEM_ALLOC_FAIL;
          tnblk->init();
          push_block(tnblk, free_blocks);
          alloc_kv(tnkv); // 新块全空刚挂链头，必然可取（不再 continue 重走循环）
        }

        // 无锁读发布契约：key/val/next 先写完，链头经原子 release 发布
        // （到达此处=查重未命中且无需翻页，篮子稳定；重取引用防 continue 重走后篮子已变）
        hash_basket &tb = basks[tk & hash_mask];
        tnkv->key = key;
        tnkv->val = val;
        insert_newkv(tb, tk, tnkv);
        return 0;
      }
    }

    /**
     * @brief 读写在同一线程：不存在则插入、存在则整值更新（无锁）
     *
     * 现实操作：查重命中就地把该行值改成新值（免"先 insert 撞 HAVE_EXIST
     * 再 update"两趟）；未命中落一行新登记（同 insert 全流程含扩容）。
     * 查重与改值/落行一步完成（单线程无并发者）。
     * @param[in] key 要登记/改值的键
     * @param[in] val 新值（插入与更新同值语义）
     * @return int32 1=新插入，0=更新了已存在的键，
     * LBERR_MEM_ALLOC_FAIL 表示内存分配失败（结构与存量数据完好，可重试），
     * LBERR_OBJ_STATE_LIMIT 表示未初始化
     */
    int32 insert_update(const K &key, const V &val)
    {
      if (unlikely(1 != atomic_load32(&is_init)))
        return LBERR_OBJ_STATE_LIMIT;
      uint64 tk = (uint64)HASH()(key);

      while (true)
      {
        // 查重最先（用户裁定）：命中（=更新）只付一趟链走查——到阈值后命中
        // 不再白翻页（更新不增行）。懒申空表跳过查重直接走建目录
        if (likely(0 != hash_mask))
        {
          hash_basket &tb = basks[tk & hash_mask];
          m_kv *thit = NULL;
          if (unlikely(0 == insert_find_basket(key, tb, thit)))
          {
            thit->val = val; // 命中：就地整值更新（所在块必有在用行，无还块面）
            return 0;
          }
        }

        if (unlikely(need_expand()))
        {
          // 未命中且到阈值：翻页后 continue 重查（键集不变必未命中，重走
          // insert_find_basket 顺带分拣新页待分拣篮子）
          bool tfresh = (0 == hash_mask);
          uint64 ts = tfresh ? ((uint64)1 << (uint64)comm_utils::calc_power((int64)N * 2))
                             : (hash_mask + 1) * 2;
          hash_basket *tnb = NULL;
          int64 tn = expand(tnb, ts);
          if (unlikely(tn <= 0))
          {
            if (unlikely(0 == tn))
              continue;
            return (int32)tn;
          }
          hash_basket *tob = basks;
          change_basket(tnb, (uint64)tn, tfresh);
          if (likely(NULL != tob))
            delete[] tob;
          // 翻页后直落发布段：单线程必不连翻，发布段按新掩码重取篮子
        }

        m_kv *tnkv = NULL;
        if (unlikely(0 != alloc_kv(tnkv)))
        {
          hash_kv_block *tnblk = new (std::nothrow) hash_kv_block;
          if (unlikely(NULL == tnblk))
            return LBERR_MEM_ALLOC_FAIL;
          tnblk->init();
          push_block(tnblk, free_blocks);
          alloc_kv(tnkv); // 新块全空刚挂链头，必然可取（不再 continue 重走循环）
        }

        // 无锁读发布契约：key/val/next 先写完，链头经原子 release 发布
        // （到达此处=查重未命中且无需翻页，篮子稳定；重取引用防 continue 重走后篮子已变）
        hash_basket &tb = basks[tk & hash_mask];
        tnkv->key = key;
        tnkv->val = val;
        insert_newkv(tb, tk, tnkv);
        return 1;
      }
    }

    /**
     * @brief 读写在同一线程：按键注销登记（无锁）
     *
     * 现实操作：查到登记行后摘链、行还回所属块（块满则复活迁回空闲块
     * 链）；块被还空时整块 delete 归还内存。
     *
     * 摘链与还行先摘后还：摘链后行即不可达，还行后槽位可被再发。有并发
     * 时不可用本接口（改用 erase_mth）。
     * @param[in] key 要注销的键
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在，
     * LBERR_OBJ_STATE_LIMIT 表示未初始化
     */
    int32 erase(const K &key)
    {
      if (unlikely(1 != atomic_load32(&is_init)))
        return LBERR_OBJ_STATE_LIMIT; // 未初始化
      if (unlikely(0 == hash_mask))
        return LBERR_OBJ_NOT_HAVE; // 懒申空表（目录未立）
      uint64 tk = (uint64)HASH()(key);
      hash_basket &tb = basks[tk & hash_mask];
      m_kv *tp = erase_unlink_list(tb.list_even, key); // 先偶数链
      if (likely(NULL == tp))
        tp = erase_unlink_list(tb.list_odd, key); // 再奇数链
      if (unlikely(NULL == tp))
        return LBERR_OBJ_NOT_HAVE;
      __atomic_fetch_sub(&num, 1, __ATOMIC_RELAXED);
      free_kv(tp); // 摘链后还行（可能满块复活/空块删除）
      return 0;
    }

    /**
     * @brief 读写在同一线程：按键注销登记并带回旧值（无锁）
     *
     * 现实操作：注销前把该行的值拷贝一份交给调用方。同 erase 的机制与
     * 契约。
     * @param[out] o_val 输出参数，返回被注销的旧值（键不存在时不改动）
     * @param[in] key 要注销的键
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在，
     * LBERR_OBJ_STATE_LIMIT 表示未初始化
     */
    int32 erase(V &o_val, const K &key)
    {
      if (unlikely(1 != atomic_load32(&is_init)))
        return LBERR_OBJ_STATE_LIMIT; // 未初始化
      if (unlikely(0 == hash_mask))
        return LBERR_OBJ_NOT_HAVE; // 懒申空表（目录未立）
      uint64 tk = (uint64)HASH()(key);
      hash_basket &tb = basks[tk & hash_mask];
      m_kv *tp = erase_unlink_list(tb.list_even, key, &o_val); // 先偶数链
      if (likely(NULL == tp))
        tp = erase_unlink_list(tb.list_odd, key, &o_val); // 再奇数链
      if (unlikely(NULL == tp))
        return LBERR_OBJ_NOT_HAVE;
      __atomic_fetch_sub(&num, 1, __ATOMIC_RELAXED);
      free_kv(tp);
      return 0;
    }

    // ==================== 多线程读写接口（_mth 后缀）====================

    /**
     * @brief 多线程读写：按键查找并拷贝取出值（数据读锁，读者并行）
     *
     * 现实操作：同 find（查账拷值），持读锁与链手术写者（含换篮子数组）
     * 互斥，任意并发安全；多个读者可并行。
     *
     * 弱一致并读且满足无锁读契约时用 find() 更快（免锁，见其注释）。
     * @param[out] o_val 输出参数，返回找到的值（未找到时不改动）
     * @param[in] key 要查找的键
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在，
     * LBERR_OBJ_STATE_LIMIT 表示未初始化
     */
    int32 find_mth(V &o_val, const K &key)
    {
      if (unlikely(1 != atomic_load32(&is_init)))
        return LBERR_OBJ_STATE_LIMIT;
      if (unlikely(0 == __atomic_load_n(&hash_mask, __ATOMIC_ACQUIRE)))
        return LBERR_OBJ_NOT_HAVE; // 懒申空表（目录未立）
      uint64 tk = (uint64)HASH()(key);
      data_lock.read_lock();
      hash_basket *tb = atomic_load_ptr(&basks);
      m_kv *tp = find_node(key, tb[tk & hash_mask]);
      if (likely(NULL != tp))
      {
        o_val = tp->val;
        data_lock.read_unlock();
        return 0;
      }
      data_lock.read_unlock();
      return LBERR_OBJ_NOT_HAVE;
    }

    /**
     * @brief 多线程读写：按键查找并零拷贝取值地址（数据读锁）
     *
     * 现实操作：同 get（查行给值地址），持读锁任意并发安全；地址时效见
     * get（读锁不保护离开临界区后的地址存续）。
     * @param[out] o_val 输出参数，返回值地址（未找到时不改动）
     * @param[in] key 要查找的键
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在，
     * LBERR_OBJ_STATE_LIMIT 表示未初始化
     */
    int32 get_mth(V *&o_val, const K &key)
    {
      if (unlikely(1 != atomic_load32(&is_init)))
        return LBERR_OBJ_STATE_LIMIT;
      if (unlikely(0 == __atomic_load_n(&hash_mask, __ATOMIC_ACQUIRE)))
        return LBERR_OBJ_NOT_HAVE; // 懒申空表（目录未立）
      uint64 tk = (uint64)HASH()(key);
      data_lock.read_lock();
      hash_basket *tb = atomic_load_ptr(&basks);
      m_kv *tp = find_node(key, tb[tk & hash_mask]);
      if (likely(NULL != tp))
      {
        o_val = &(tp->val);
        data_lock.read_unlock();
        return 0;
      }
      data_lock.read_unlock();
      return LBERR_OBJ_NOT_HAVE;
    }

    /**
     * @brief 多线程读写：按键就地改值（回调式，数据写锁）——唯一的 update
     *
     * 现实操作：持数据写锁查行并把值引用交给回调就地改——查行与改值在
     * 同一临界区，读-改-写原子：并发对同键的多次部分更新不互相覆盖
     * （对比"find_mth 拷出→改→写回"两步间的丢更新）。
     *
     * lambda 不得抛异常（抛出跳过解锁，表被卡死）；lambda 内不得再调
     * 本表接口（写锁不可重入，自死锁）。
     * @param[in] key 要改值的键
     * @param[in] func 值更新回调（形如 void(V &val)，就地改 val 的部分字段）
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在，
     * LBERR_OBJ_STATE_LIMIT 表示未初始化
     */
    template <typename F>
    int32 update_mth(const K &key, F func)
    {
      if (unlikely(1 != atomic_load32(&is_init)))
        return LBERR_OBJ_STATE_LIMIT;
      if (unlikely(0 == __atomic_load_n(&hash_mask, __ATOMIC_ACQUIRE)))
        return LBERR_OBJ_NOT_HAVE; // 懒申空表（目录未立）
      uint64 tk = (uint64)HASH()(key);
      data_lock.write_lock();
      m_kv *tp = find_node(key, basks[tk & hash_mask]);
      if (likely(NULL != tp))
      {
        func(tp->val);
        data_lock.write_unlock();
        return 0;
      }
      data_lock.write_unlock();
      return LBERR_OBJ_NOT_HAVE;
    }

    /**
     * @brief 多线程读写：登记键值对（数据写锁串行写者；扩容经扩容互斥）
     *
     * 现实操作：同 insert（查重落行），多线程场景使用。领行/退行/块账
     * 变动都在数据写锁内（块链与块内栈账无自有锁，靠数据锁保护——与
     * hashmap_expand 的"池自带锁、两锁不嵌套"不同型：本表块账简单，
     * 不值得另养一把锁）；装载阈值触发的换数组走扩容互斥（expand_lock
     * 串行化翻倍者，抄头在数据锁外、读者照常读旧数组；抄头期间本接口
     * 与 erase_mth 见 expanding 标记放锁让路重试）。
     *
     * 与无锁版 find() 并发时受无锁读契约约束（见 find 注释）。
     * @param[in] key 要登记的键
     * @param[in] val 要登记的值
     * @return int32 0 成功，LBERR_OBJ_HAVE_EXIST 表示键已存在，
     * LBERR_MEM_ALLOC_FAIL 表示内存分配失败（可重试），
     * LBERR_OBJ_STATE_LIMIT 表示未初始化
     */
    int32 insert_mth(const K &key, const V &val)
    {
      if (unlikely(1 != atomic_load32(&is_init)))
        return LBERR_OBJ_STATE_LIMIT; // 懒申空表不早退：循环内经扩容路径建目录
      uint64 tk = (uint64)HASH()(key);

      while (true)
      {
        data_lock.write_lock();
        if (unlikely(0 != atomic_load32(&expanding)))
        {
          // 换数组抄头中：旧链头冻结，直插让路（重走全程）
          data_lock.write_unlock();
          sched_yield();
          continue;
        }
        if (unlikely(need_expand()))
        {
          data_lock.write_unlock(); // 让读继续可读
          int32 rc = expand_once_mth();
          if (unlikely(0 != rc))
            return rc;
          continue; // 重查阈值与 expanding
        }

        // 先查重后领格（同临界区）：命中不碰块账，省一趟领退与块迁移
        hash_basket &tb = basks[tk & hash_mask];
        m_kv *tdummy = NULL; // 仅判存在（insert 语义不改正值）
        if (unlikely(0 == insert_find_basket(key, tb, tdummy)))
        {
          data_lock.write_unlock();
          return LBERR_OBJ_HAVE_EXIST;
        }

        m_kv *tnkv = NULL;
        if (unlikely(0 != alloc_kv(tnkv)))
        {
          // 有空位的块耗尽：放锁整块 new，再加锁挂空闲块链后重走全程
          // （阈值与篮子数组均可能已变，重查重防并发插入）
          data_lock.write_unlock();
          hash_kv_block *tnblk = new (std::nothrow) hash_kv_block;
          if (unlikely(NULL == tnblk))
            return LBERR_MEM_ALLOC_FAIL;
          tnblk->init();
          data_lock.write_lock();
          push_block(tnblk, free_blocks);
          data_lock.write_unlock();
          continue;
        }

        // 无锁读发布契约：key/val/next 先写完，链头经原子 release 发布
        tnkv->key = key;
        tnkv->val = val;
        insert_newkv(tb, tk, tnkv);
        data_lock.write_unlock();
        return 0;
      }
    }

    /**
     * @brief 多线程读写：不存在则插入、存在则整值更新（数据写锁，读-判-改/落原子）
     *
     * 现实操作：同 insert_update 的语义，多线程场景使用——查重与改值/落行
     * 在同一数据写锁临界区，并发对同键的 upsert 串行化不丢更新；领行/退行
     * 同临界区（块账归数据锁）；换数组抄头期间让路重试（同 insert_mth）。
     * @param[in] key 要登记/改值的键
     * @param[in] val 新值（插入与更新同值语义）
     * @return int32 1=新插入，0=更新了已存在的键，
     * LBERR_MEM_ALLOC_FAIL 表示内存分配失败（可重试），
     * LBERR_OBJ_STATE_LIMIT 表示未初始化
     */
    int32 insert_update_mth(const K &key, const V &val)
    {
      if (unlikely(1 != atomic_load32(&is_init)))
        return LBERR_OBJ_STATE_LIMIT;
      uint64 tk = (uint64)HASH()(key);

      while (true)
      {
        data_lock.write_lock();
        if (unlikely(0 != atomic_load32(&expanding)))
        {
          data_lock.write_unlock(); // 换数组抄头中：让路重走
          sched_yield();
          continue;
        }
        if (unlikely(need_expand()))
        {
          data_lock.write_unlock();
          int32 rc = expand_once_mth();
          if (unlikely(0 != rc))
            return rc;
          continue;
        }

        // 先查重后领格（同临界区）：命中就地改值（未领格，省一趟领退）
        hash_basket &tb = basks[tk & hash_mask];
        m_kv *thit = NULL;
        if (unlikely(0 == insert_find_basket(key, tb, thit)))
        {
          thit->val = val; // 命中：就地整值更新（同临界区，不丢更新）
          data_lock.write_unlock();
          return 0;
        }

        m_kv *tnkv = NULL;
        if (unlikely(0 != alloc_kv(tnkv)))
        {
          data_lock.write_unlock();
          hash_kv_block *tnblk = new (std::nothrow) hash_kv_block;
          if (unlikely(NULL == tnblk))
            return LBERR_MEM_ALLOC_FAIL;
          tnblk->init();
          data_lock.write_lock();
          push_block(tnblk, free_blocks);
          data_lock.write_unlock();
          continue; // 重走（重查重防并发插入）
        }

        tnkv->key = key;
        tnkv->val = val;
        insert_newkv(tb, tk, tnkv);
        data_lock.write_unlock();
        return 1;
      }
    }

    /**
     * @brief 多线程读写：按键注销登记（数据写锁；换数组抄头期间让路重试）
     *
     * 现实操作：同 erase（摘链还行），多线程场景使用。摘链与还行（含
     * 满块复活/空块删除）都在同一数据写锁临界区（块账靠数据锁保护）。
     * @param[in] key 要注销的键
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在，
     * LBERR_OBJ_STATE_LIMIT 表示未初始化
     */
    int32 erase_mth(const K &key)
    {
      if (unlikely(1 != atomic_load32(&is_init)))
        return LBERR_OBJ_STATE_LIMIT;
      if (unlikely(0 == __atomic_load_n(&hash_mask, __ATOMIC_ACQUIRE)))
        return LBERR_OBJ_NOT_HAVE; // 懒申空表（目录未立）
      uint64 tk = (uint64)HASH()(key);

      while (true)
      {
        data_lock.write_lock();
        if (unlikely(0 != atomic_load32(&expanding)))
        {
          data_lock.write_unlock(); // 换数组抄头中：让路重试
          sched_yield();
          continue;
        }
        hash_basket &tb = basks[tk & hash_mask];
        m_kv *tp = erase_unlink_list(tb.list_even, key); // 先偶数链
        if (likely(NULL == tp))
          tp = erase_unlink_list(tb.list_odd, key); // 再奇数链
        if (unlikely(NULL == tp))
        {
          data_lock.write_unlock();
          return LBERR_OBJ_NOT_HAVE;
        }
        __atomic_fetch_sub(&num, 1, __ATOMIC_RELAXED);
        free_kv(tp);
        data_lock.write_unlock();
        return 0;
      }
    }

    /**
     * @brief 多线程读写：按键注销登记并带回旧值（数据写锁）
     *
     * 现实操作：同 erase_mth，注销前把旧值拷贝一份交给调用方。
     * @param[out] o_val 输出参数，返回被注销的旧值（键不存在时不改动）
     * @param[in] key 要注销的键
     * @return int32 0 成功，LBERR_OBJ_NOT_HAVE 表示键不存在，
     * LBERR_OBJ_STATE_LIMIT 表示未初始化
     */
    int32 erase_mth(V &o_val, const K &key)
    {
      if (unlikely(1 != atomic_load32(&is_init)))
        return LBERR_OBJ_STATE_LIMIT;
      if (unlikely(0 == __atomic_load_n(&hash_mask, __ATOMIC_ACQUIRE)))
        return LBERR_OBJ_NOT_HAVE; // 懒申空表（目录未立）
      uint64 tk = (uint64)HASH()(key);

      while (true)
      {
        data_lock.write_lock();
        if (unlikely(0 != atomic_load32(&expanding)))
        {
          data_lock.write_unlock(); // 换数组抄头中：让路重试
          sched_yield();
          continue;
        }
        hash_basket &tb = basks[tk & hash_mask];
        m_kv *tp = erase_unlink_list(tb.list_even, key, &o_val); // 先偶数链
        if (likely(NULL == tp))
          tp = erase_unlink_list(tb.list_odd, key, &o_val); // 再奇数链
        if (unlikely(NULL == tp))
        {
          data_lock.write_unlock();
          return LBERR_OBJ_NOT_HAVE;
        }
        __atomic_fetch_sub(&num, 1, __ATOMIC_RELAXED);
        free_kv(tp);
        data_lock.write_unlock();
        return 0;
      }
    }

    /**
     * @brief 只读弱一致迭代器（多线程协议；begin() 持扩容读锁、析构放）
     *
     * 现实对象：抄账员——对登记簿做一趟只读盘点（逐行抄下键值副本交给
     * 调用方，不动账面）；盘点期间扩容换目录被挡（持扩容读锁）。
     *
     * 一名抄账员：构造（只在 begin() 里，私有）时让位自旋（expand_waiters
     * ≠0=换数组/clear 写者在途，sched_yield 等它清场——防读者优先下写
     * 者饿死）后拿扩容读锁，缓存篮子数组与掩码快照并扫到首条；持锁期间
     * 换数组不可能发生（提交在扩容写锁内、旧数组 delete 在写锁之后——
     * 释页时刻不存在持缓存页的活迭代器），缓存终身有效。++ 前移一条，
     * 必要时逐行拿数据读锁把整行偶+奇两条链的键值对抄进自带缓冲（一行
     * 一条锁段，锁内链结构与节点内容完整一致——erase 还空整块 delete
     * 也在数据写锁内，不会踩已还块），解引用给的是缓冲内副本的引用
     * （活到下一次 ++/reset）。多迭代器并行（扩容读锁多读者）。表无序，
     * 只支持从头遍历（无按 key 续遍——从任意键起遍历对无序表无意义）。
     *
     * 弱一致口径：begin 时在链的键与游标推进行到各篮时在链的键各恰好吐
     * 一次（迭代期换数组被挡、行号不动——不重不漏）；已过游标的行新插
     * 的键忽略（豁免），未到的行到达时在链即吐；并发 erase 的键吐到与
     * 否随该行快照时点。
     *
     * 与 hashmap_expand 版同形同纪律（非拷贝、无 begin(from)、拷贝移动
     * 赋值全删）；C++17 保证省略使 begin() 按值返回原地构造不发生拷贝
     * 移动，for 循环不需要它们。与 vec rd_iterator（拷贝式）的差别根由
     * 同 expand：本表换数组释放旧数组且行号跨扩容重排（旧奇链搬
     * 行+旧篮子数），vec 槽位号跨搬迁稳定。
     *
     * 契约：
     * - 循环体内不得调本表任何插入系接口（insert/insert_update 的单线
     *   程与 _mth 两形态同此——到阈值触发换数组=写锁睡等自己手里的读
     *   锁，自死锁）；erase/update 不碰扩容锁，无碍
     * - 迭代器不得做长寿对象（类成员/全局/容器囤放=长期占读锁，换数组
     *   与 clear 被挡、阈值插入睡死）；只在使用的那个作用域里 begin
     * - 重开一轮不支持 `it = m.begin()` 赋值（禁移动）——换作用域重新
     *   begin
     * - 析构前迭代器必须已结束（容器通用契约）：析构清数据删目录数组
     *   还全部 kv 块，活迭代器缓存的页与逐行扫的块都被释放，且 reset()
     *   放锁需要宿主在场
     * - 存在迭代器期间写操作必须走 _mth 接口（单线程组与本迭代器混用
     *   是数据竞争）
     *
     * @note 表未初始化：断言拦截；release 防御落终点态（不拿锁，解引用
     *       断言拦、与 end() 相等——构造函数报不了错码的兜底）；懒申
     *       空表（目录未立）同为立即终点，不算错误
     */
    class rd_iterator
    {
    public:
      /**
       * @brief 析构：持锁则放扩容读锁（循环 break/return 同样走到这里）
       *
       * 现实操作：收工离场——放下扩容读锁。
       */
      ~rd_iterator()
      {
        reset();
      }

      /**
       * @brief 前移到下一条（缓冲推进；缓冲尽则推进行：数据读锁内整行
       *        偶+奇链抄进缓冲）
       *
       * 现实操作：盘点推进到下一行登记。
       * @return 自增后的迭代器自身；已在终点再自增是空操作
       */
      rd_iterator &operator++()
      {
        if (unlikely(is_end()))
          return *this; // 终点再自增：空操作（防越界续扫）
        ++bpos;
        // bpos==buf.size() 时当前条目恰是缓冲最后一条（buf[size-1]）仍须吐出；
        // 越过 size（已吐尽）才推进到下一行/篮
        if (unlikely(bpos > buf.size()))
          scan(); // 缓冲尽：推进到下一个非空行（行走尽落终点态）
        return *this;
      }

      /**
       * @brief 当前条目（缓冲内副本的引用；活到下一次 ++/reset，支持 auto &[k, v]）
       *
       * 现实操作：把当前盘到的登记行的键值抄本交给调用方。
       */
      const std::pair<K, V> &operator*() const
      {
        assert(NULL != host && !finished && bpos > 0 && bpos <= buf.size());
        return buf[bpos - 1];
      }

      /**
       * @brief 当前条目指针（缓冲内副本；时效同 operator*）
       *
       * 现实操作：同 operator*（指针形态，走 it->first/it->second）。
       */
      const std::pair<K, V> *operator->() const
      {
        return &(operator*());
      }

      /** @brief 初始构造，权限转移，并清除 a */
      rd_iterator(rd_iterator &&a) noexcept
          : host(a.host), holding(a.holding), finished(a.finished), page(a.page), mask(a.mask),
            cursor(a.cursor), buf(std::move(a.buf)), bpos(a.bpos)
      {
        a.host = NULL;
        a.holding = false;
        a.finished = true;
        a.page = NULL;
        a.mask = 0;
        a.cursor = 0;
        a.bpos = 0;
      }

      /**
       * @brief 提前收工：放读锁落空态（幂等；析构同径）
       *
       * 现实操作：提前收工——盘点半途放下扩容读锁离场。
       */
      void reset()
      {
        if (likely(NULL != host && holding))
          host->expand_lock.read_unlock();
        host = NULL;
        holding = false;
        finished = true;
        page = NULL;
        mask = 0;
        cursor = 0;
        bpos = 0; // buf 不清：跨迭代复用，空态下解引用由断言拦
      }

      /** @brief 禁拷贝：扩容读锁持有权独占（两份析构各放一次=无主放锁） */
      rd_iterator(const rd_iterator &) = delete;
      /** @brief 禁拷贝赋值（含 it = m.begin() 重开一轮——换作用域重新 begin） */
      rd_iterator &operator=(const rd_iterator &) = delete;
      /** @brief 禁移动赋值 */
      rd_iterator &operator=(rd_iterator &&) = delete;

      friend inline bool operator==(const rd_iterator &a, const rd_iterator &b)
      {
        if (b.is_end())
          return a.is_end();
        if (!a.is_end())
        {
          if (a.host != b.host || a.cursor != b.cursor)
            return false;
          if (a.bpos < a.buf.size() && b.bpos < b.buf.size())
          {
            return a.buf[a.bpos].first == b.buf[b.bpos].first;
          }
        }
        return false;
      }

      friend inline bool operator!=(const rd_iterator &a, const rd_iterator &b)
      {
        return !(a == b);
      }

    private:
      friend class hashmap_alloc;

      /** @brief 私有构造（begin() 唯一入口）：让位自旋→拿扩容读锁→缓存数组/掩码→扫到首条 */
      explicit rd_iterator(hashmap_alloc &t)
          : host(NULL), holding(false), finished(true), page(NULL), mask(0), cursor(0), buf(), bpos(0)
      {
        assert(t.is_inited());
        if (unlikely(!t.is_inited()))
          return; // 空态兜底：构造报不了错码（断言拦截开发期，release 契约归调用方）
        // 让位自旋：换数组/clear 写者已排队或执行中（expand_waiters>0）先不插队
        // ——glibc rwlock 读者优先，此刻硬上读锁会排到睡等的写者前面
        while (unlikely(atomic_load32(&t.expand_waiters) != 0))
          sched_yield();
        t.expand_lock.read_lock(); // 写者持写锁（抄头窗口）时在此睡等，醒来页已换新
        host = &t;
        holding = true;
        page = t.basks; // 读锁内缓存：换数组提交在扩容写锁内，持读锁期间不可能发生
        mask = t.hash_mask;
        cursor = 0;
        finished = false;
        scan(); // 扫到首条或落终点态（空表/懒申未立页=立即终点）
      }

      rd_iterator() : host(NULL), holding(false), finished(true), page(NULL),
                      mask(0), cursor(0), buf(), bpos(0) {}

      /** @brief 是否空态或已走完（终点哨兵比较口径） */
      bool is_end() const
      {
        return (NULL == host) || finished;
      }

      /** @brief 从游标起扫下一个非空行抄齐（当前条目=该行首条）；行走尽落终点态 */
      void scan()
      {
        const uint64 rows = (0 == mask) ? 0 : (mask + 1);
        while (true)
        {
          if (unlikely(cursor >= rows))
          {
            buf.clear(); // 缓冲清空：当前条目作废（解引用断言拦），++/比较幂等
            bpos = 0;
            finished = true; // 终点态：读锁仍持有到析构/reset（与 end() 相等）
            return;
          }
          const uint64 i = cursor++;
          hash_basket &tb = page[i];

          // 一行一条锁段：数据读锁内走完偶+奇两条链抄齐——锁内无写者手术，
          // 链结构与节点内容完整一致（不会抄到半改键值，也不会踩已还块）；
          // 行内条目可能被并发分拣在偶/奇间搬动，两条链都走即覆盖
          buf.clear();
          bpos = 0;
          host->data_lock.read_lock();
          m_kv *tp = atomic_load_ptr(&tb.list_even);
          while (likely(NULL != tp))
          {
            buf.emplace_back(tp->key, tp->val);
            tp = tp->next;
          }
          tp = atomic_load_ptr(&tb.list_odd);
          while (likely(NULL != tp))
          {
            buf.emplace_back(tp->key, tp->val);
            tp = tp->next;
          }
          host->data_lock.read_unlock();
          if (likely(!buf.empty()))
          {
            bpos = 1; // 当前条目=本行首条
            return;
          }
          // 空行：续推下一行
        }
      }

      hashmap_alloc *host;              ///< 宿主表指针（NULL=空态：未初始化兜底或已收工）
      bool holding;                     ///< 扩容读锁持有标记（空态恒 false；终点态仍持锁到析构）
      bool finished;                    ///< 行走完标记（true=与 end() 相等；锁仍持有到析构/reset）
      hash_basket *page;                ///< 构造时缓存的篮子数组（持读锁期间不换）
      uint64 mask;                      ///< 缓存掩码（篮子数-1；0=懒申空表无目录）
      uint64 cursor;                    ///< 下一个待抄行号
      std::vector<std::pair<K, V>> buf; ///< 当前非空行键值抄本（一行一条锁段抄齐，跨行复用）
      size_t bpos;                      ///< 已吐条数（含当前条目）：operator* 取 buf[bpos-1]
    };

    /**
     * @brief 取只读迭代器（从头遍历的唯一入口）：让位自旋→持扩容读锁→
     *        缓存数组/掩码→扫到首条
     *
     * 现实操作：派抄账员从目录第一行起盘点。
     * @return 从头起的迭代器（表未初始化时断言拦截，release 落终点态）
     * @note C++17 保证省略：auto it = m.begin() 与 for (auto &kv : m)
     *       都原地构造不发生拷贝移动——拷贝移动全删仍可用 for 循环
     */
    rd_iterator begin()
    {
      return rd_iterator(*this); // 单步返回，保证省略免拷贝移动
    }

    /**
     * @brief 取终点哨兵（不拿锁，反复调用零开销）
     *
     * 现实操作：无（机制：发终点空记号供循环比较）。
     */
    rd_iterator end() const { return rd_iterator(); }

    // ==================== 维护接口 ====================

    /**
     * @brief 清空哈希表数据（保留篮子数组；全部 kv 块 delete 归还）
     *
     * 现实操作：整本清仓——持扩容互斥与数据写锁，篮子复位、在链数清零、
     * 分拣推进置末；空闲块链与满块链上的全部块逐块 delete（两条链合起来
     * 即全部块），下次插入重新进货。
     *
     * 慢速维护操作：O(篮子数 + 块数)。
     */
    void clear()
    {
      // 记写者在途（含排队睡等 rd_iterator 排空的时间窗）：新迭代器构造见
      // 计数让位，防读者优先下 clear 与换数组同样被插队饿死
      atomic_fetch_add32(&expand_waiters, 1);
      expand_lock.lock();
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
      __atomic_store_n(&num, 0, __ATOMIC_RELAXED);
      rehash_pos = hash_mask + 1;

      delete_all_blocks();

      data_lock.write_unlock();
      expand_lock.unlock();
      atomic_fetch_sub32(&expand_waiters, 1);
    }

    // ==================== 查询接口 ====================

    /**
     * @brief 判断是否已完成初始化
     *
     * 现实操作：报本实例是否已成功 init 且未销毁（含 init(0) 懒申空表
     * ——掩码为 0 但已立头）。
     * @return true=已初始化可用；false=未初始化
     */
    FORCE_INLINE bool is_inited() const { return 1 == atomic_load32(&is_init); }

    /**
     * @brief 取当前在链键值对数量
     *
     * 现实操作：报账——目录上现有多少行登记（原子读；_mth 并发下为近似
     * 快照）。
     * @return uint64 在链数量；未初始化为 0
     */
    FORCE_INLINE uint64 size() const { return (uint64)(__atomic_load_n(&num, __ATOMIC_RELAXED)); }

    /**
     * @brief 取当前篮子数量
     *
     * 现实操作：报目录大小——2^篮子位数。
     * @return uint64 篮子数；懒申空表（目录未立）与未初始化均为 0
     */
    FORCE_INLINE uint64 basket_size() const
    {
      uint64 tm = __atomic_load_n(&hash_mask, __ATOMIC_ACQUIRE);
      return (tm > 0) ? (tm + 1) : 0;
    }

    // ==================== 控制管理接口（生命周期）====================

    /**
     * @brief 初始化哈希表
     *
     * 现实操作：开张——按初始容量折 2 的幂立篮子数组；先备好首个键值块
     * 再提交表状态（块或数组申请失败时表保持未初始化，可整重试，不会
     * 留下半初始化活表）。
     *
     * @note 必须单线程调用（立头期间无并发保护）；已初始化时静默返回 0，
     *       重复 init 须先 clear()＋销毁
     *
     * @param[in] init_num 初始容量（装载过半即翻倍，实际篮子数为其向上
     *            取 2 的幂；<=0=懒申零资源开张——不立篮子不预申请块，首
     *            插按 2×块大小折篮建目录）
     * @return int32 0 成功（含重复调用静默成功）；
     * LBERR_MEM_ALLOC_FAIL 表示内存分配失败
     */
    int32 init(int32 init_num)
    {
      if (init_num < 0)
      {
        init_num = 0; // 负值同 0：懒申开张（用户裁定）
      }

      int32 tn = comm_utils::calc_power(init_num);
      if (unlikely(tn < 1))
        tn = 1; // 容量 1 时 calc_power 得 2^0=1：单篮表 hash_mask=0 与未初始化
                // 哨兵冲突（expand 守卫拒绝建而 init 误当成功），钳到最小 2 篮
      uint64 ts = (uint64)((uint64)1 << tn);

      expand_lock.lock();
      data_lock.write_lock();

      if (unlikely(1 == atomic_load32(&is_init)))
      {
        data_lock.write_unlock();
        expand_lock.unlock();
        return 0; // 已初始化静默返回（含懒申空表——掩码 0 亦是已立头态）
      }

      if (unlikely(0 == init_num)) // 负值已在入口转 0
      {
        // 懒申开张（用户裁定）：不立篮子、不预申请块——零资源立头，首个
        // insert 经扩容路径建目录（按 2×块大小折篮）并按需进块
        hash_bit = 0;
        __atomic_store_n(&hash_mask, 0, __ATOMIC_RELEASE);
        basks = NULL;
        __atomic_store_n(&num, 0, __ATOMIC_RELAXED);
        rehash_pos = 0;
        atomic_store32(&expanding, 0);
        free_blocks = NULL;
        full_blocks = NULL;
        atomic_store32(&is_init, 1); // 放行（最后一步）
        data_lock.write_unlock();
        expand_lock.unlock();
        return 0;
      }

      // 先备货再提交：首块与篮子数组任一失败，表保持未初始化可整重试
      hash_kv_block *tnblk = new (std::nothrow) hash_kv_block;
      if (unlikely(NULL == tnblk))
      {
        data_lock.write_unlock();
        expand_lock.unlock();
        return LBERR_MEM_ALLOC_FAIL;
      }
      tnblk->init();

      hash_basket *tpbask = NULL;
      int64 tnn = expand(tpbask, ts);
      if (unlikely(tnn < 0))
      {
        delete tnblk;
        data_lock.write_unlock();
        expand_lock.unlock();
        return (int32)tnn;
      }

      hash_bit = tn;
      __atomic_store_n(&hash_mask, ts - 1, __ATOMIC_RELEASE);
      atomic_store_ptr(&basks, tpbask);
      __atomic_store_n(&num, 0, __ATOMIC_RELAXED);
      rehash_pos = ts;
      atomic_store32(&expanding, 0);

      free_blocks = NULL;
      full_blocks = NULL;
      push_block(tnblk, free_blocks);

      atomic_store32(&is_init, 1); // 放行（最后一步）
      data_lock.write_unlock();
      expand_lock.unlock();
      return 0;
    }

    /**
     * @brief 构造函数，全部控制量复位到未初始化
     *
     * 现实操作：无（机制构造：数据锁初始化，运行态全部复位到未绑定
     * 状态）。
     */
    hashmap_alloc()
        : data_lock(), hash_bit(0), hash_mask(0), basks(NULL), num(0), is_init(0), expanding(0),
          rehash_pos(0), free_blocks(NULL), expand_waiters(0), expand_lock(), full_blocks(NULL)
    {
      data_lock.init();
    }

    /**
     * @brief 析构函数，自动清仓（clear＋释放篮子数组）
     *
     * 现实操作：无（机制析构：自动合账——全部 kv 块与篮子数组随之
     * 归还内存）。
     */
    ~hashmap_alloc()
    {
      clear();
      if (NULL != basks)
      {
        delete[] basks;
        basks = NULL;
        hash_bit = 0;
        __atomic_store_n(&hash_mask, 0, __ATOMIC_RELEASE);
      }
      atomic_store32(&is_init, 0);
    }

    // 持有 basks、块链等裸资源，禁拷贝/移动避免双重释放
    hashmap_alloc(const hashmap_alloc &) = delete;
    hashmap_alloc &operator=(const hashmap_alloc &) = delete;
    hashmap_alloc(hashmap_alloc &&) = delete;
    hashmap_alloc &operator=(hashmap_alloc &&) = delete;

  private:
    /** @brief 键类型必须为平凡可复制类型（本表对节点只发原始内存，不调构造析构） */
    static_assert(std::is_trivially_copyable<K>::value,
                  "hashmap_alloc requires K to be a trivially copyable type");
    /** @brief 值类型必须为平凡可复制类型（同上） */
    static_assert(std::is_trivially_copyable<V>::value,
                  "hashmap_alloc requires V to be a trivially copyable type");

    static_assert(N > 0, "hashmap_alloc block size N must be >= 1");

    static constexpr int32 REHASH_STEP = 5; ///< 每次插入最多分拣的篮子数。硬约束下限 4：翻倍后装载率 1/4、下次翻页前只有 新篮数/4 次插入，每次推进 STEP 位置须覆盖全部新篮（新篮数/4×STEP ≥ 新篮数）——STEP<4 时分拣未完即翻页，未分拣篮的混合偶链被新位分拣会把键错放进本篮奇链（正确家在 i+旧篮数），find 按 hash 找篮从此漏键（曾按用户裁定试 3，实测三套测试丢键 143+，已回退）

    class hash_kv_block; ///< 块类前向声明（节点持块指针、块含节点数组，互引用）

    /**
     * @brief 键值对节点（块内一格 = 一行登记）
     *
     * 现实对象：登记簿上的一行键值登记——冲突链指针、所属块指针（erase/
     * 查重退还的钥匙：按块入栈、块迁移判断）、键、块内槽位号（退还时入
     * 块的 free_arr 栈）、值。
     */
    struct m_kv
    {
      m_kv *next;         ///< 同篮冲突链下一个节点（NULL=链尾）；挂链头经原子 release 发布
      hash_kv_block *blk; ///< 所属块（还行的钥匙：free_kv 按它入栈/迁移/整块删除）
      K key;              ///< 键
      int32 pos;          ///< 块内槽位号（终身不变；退还时经它入 free_arr）
      V val;              ///< 值
    };

    /**
     * @brief 篮子结构（目录页上的一格）
     *
     * 现实对象：目录上的一行索引——两条冲突链的头与待分拣标记（奇偶链
     * 机制：扩容抄页后行置待分拣、行全在偶数链，分拣按当前最高位拆到
     * 偶/奇两条链）。
     */
    struct hash_basket
    {
      int32 need_rehash; ///< 待分拣标记：1=扩容抄页后未分拣（该篮全部键在偶数链）
      m_kv *list_even;   ///< 偶数链头；挂链头经原子 release 发布
      m_kv *list_odd;    ///< 奇数链头
    };

    /**
     * @brief 键值对块（每块 N 行，new/delete 直管）
     *
     * 现实对象：货仓里的一个货架——N 个格子，空闲格号走 free_arr 栈
     * （free_num 栈计数：0=满、N=全空）；货架挂空闲块链或满块链（双链，
     * 满⇄空闲 O(1) 迁移由表类驱动——块自身无锁，块账靠表的数据锁保护）。
     * 块内格子槽位号终身不变：init 时格子的 blk/pos 定死，发号回收只动
     * free_arr 栈。
     */
    class hash_kv_block
    {
      friend class hashmap_alloc<K, V, HASH, N>; // 外围类驱动块链迁移与栈账（嵌套类对外围类无特权）

    public:
      /**
       * @brief 从块内弹出一个空闲格子
       *
       * 现实操作：栈顶弹号——free_arr 栈按格号发号。
       * @param[out] o_buf 输出参数，返回格子（节点）指针
       * @return int32 0 成功，LBERR_OBJ_IS_EMPTY 表示块已满
       */
      FORCE_INLINE int32 get(m_kv *&o_buf)
      {
        if (unlikely(0 == free_num))
          return LBERR_OBJ_IS_EMPTY;
        o_buf = &datas[free_arr[--free_num]];
        return 0;
      }

      /**
       * @brief 把格子归还回块的空闲栈
       *
       * 现实操作：按格号入栈（调用方持表的数据写锁——块账无自有锁）。
       * @param[in] pbuf 要归还的格子（节点）指针
       */
      FORCE_INLINE void back(m_kv *pbuf)
      {
        free_arr[free_num++] = pbuf->pos;
      }

      /**
       * @brief 报块是否已满（空闲栈空）
       *
       * 现实操作：报货架账——本货架是否一格不剩（满用块，挂在满块链）。
       * @return true=已满
       */
      FORCE_INLINE bool full() const { return 0 == free_num; }

      /**
       * @brief 报块是否全空（空闲栈满）
       *
       * 现实操作：报货架账——本货架是否一格未用（整块可 delete 归还
       * 内存）。
       * @return true=全空
       */
      FORCE_INLINE bool all_free() const { return N == free_num; }

      /**
       * @brief 初始化块：空闲栈码满、双链复位、每格定死 blk/pos
       *
       * 现实操作：新货架上架——N 个格子全部空闲（栈码 0..N-1），格子
       * 的所属块与槽位号一次定死终身不变。
       */
      void init()
      {
        free_num = N;
        next = NULL;
        prev = NULL;
        for (int32 i = 0; i < N; ++i)
        {
          free_arr[i] = i; // 空闲栈码满：栈内容为格号 0..N-1（栈账唯一真相）
          datas[i].next = NULL;
          datas[i].blk = this;
          datas[i].pos = i;
        }
      }

      /**
       * @brief 构造函数
       *
       * 现实操作：无（机制构造：链指针与空闲栈复位到全空；格子的
       * blk/pos 由 init 上架时定死）。
       */
      hash_kv_block() : next(NULL), prev(NULL), free_num(N) {}

      /**
       * @brief 析构函数
       *
       * 现实操作：无（机制析构：格子为平凡内存，无须逐格收拾）。
       */
      ~hash_kv_block() {}

    private:
      hash_kv_block *next; ///< 块链下一块（随块状态属空闲块链或满块链；NULL=链尾）
      hash_kv_block *prev; ///< 块链上一块（O(1) 摘块用；链头时 NULL）
      int32 free_num;      ///< 空闲格计数（free_arr 栈顶计数：0=满用，N=全空闲）
      int32 free_arr[N];   ///< 空闲格号栈（[0, free_num) 段为空闲格号）
      m_kv datas[N];       ///< 格子数组（格号即下标）
    };

    // ---------- 链操作（调用方持数据写锁或单线程契约）----------

    /**
     * @brief 在篮子的偶/奇两条链上定位键所在节点
     *
     * 现实操作：走链对账——偶数链走完走奇数链，逐行比键。链头原子
     * acquire 读与插入侧链头 release 发布配对（无锁读可见性；持锁路径
     * 同样安全）。
     * @param[in] key 要查找的键
     * @param[in] tb 篮子引用
     * @return 命中节点指针；NULL=键不在本篮子
     */
    m_kv *find_node(const K &key, hash_basket &tb)
    {
      m_kv *tp = atomic_load_ptr(&tb.list_even);
      while (NULL != tp)
      {
        if (likely(tp->key == key))
          return tp;
        tp = tp->next;
      }
      tp = atomic_load_ptr(&tb.list_odd);
      while (NULL != tp)
      {
        if (likely(tp->key == key))
          return tp;
        tp = tp->next;
      }
      return NULL;
    }

    /**
     * @brief 插入时查重并顺带分拣待分拣篮子（奇偶链增量分拣机制）
     *
     * 现实操作：待分拣篮子的行全在偶数链——遍历偶数链逐行比键，同时按
     * 当前最高位把奇数位行摘到奇数链（先摘后挂，一次走完），分拣完毕清
     * 标记；已分拣篮子直接走链查重。
     * @param[in] key 要查重的键
     * @param[in,out] tb 篮子引用（待分拣时被分拣）
     * @return 0=键已存在，LBERR_OBJ_NOT_HAVE=键不存在
     */
    int32 insert_find_basket(const K &key, hash_basket &tb, m_kv *&o_node)
    {
      o_node = NULL;
      if (likely(0 == tb.need_rehash))
      {
        m_kv *tp = find_node(key, tb);
        if (likely(NULL != tp))
        {
          o_node = tp;
          return 0;
        }
        return LBERR_OBJ_NOT_HAVE;
      }

      int32 ret = LBERR_OBJ_NOT_HAVE;
      m_kv *tprev = NULL;
      m_kv *tp = tb.list_even;
      while (NULL != tp)
      {
        if (unlikely(tp->key == key))
        {
          ret = 0;     // 查重命中也继续走完：篮子照常分拣归位
          o_node = tp; // 命中节点带出（insert_update 就地改值用）
        }

        uint64 tk = (uint64)HASH()(tp->key); // 无符号：有符号右移位提取是实现定义行为
        if (0 == ((tk >> hash_bit) & 1))
        {
          tprev = tp; // 偶数位行留在偶数链
          tp = tp->next;
        }
        else
        {
          m_kv *tnext = tp->next; // 先摘（偶数链）后挂（奇数链头）
          if (NULL == tprev)
            tb.list_even = tnext;
          else
            tprev->next = tnext;
          tp->next = tb.list_odd;
          tb.list_odd = tp;
          tp = tnext;
        }
      }
      tb.need_rehash = 0;
      return ret;
    }

    /**
     * @brief 分拣一个待分拣篮子（偶数链按当前最高位拆到偶/奇两条链）
     *
     * 现实操作：归位——遍历偶数链，奇数位行摘挂到奇数链头（先摘后挂，
     * 无环无双挂）；已归位的行不动。幂等：重分拣已分拣的篮子一个不搬。
     * @param[in,out] tb 篮子引用
     */
    void rehash_basket(hash_basket &tb)
    {
      m_kv *tprev = NULL;
      m_kv *tp = tb.list_even;
      while (NULL != tp)
      {
        uint64 tk = (uint64)HASH()(tp->key);
        if (0 == ((tk >> hash_bit) & 1))
        {
          tprev = tp;
          tp = tp->next;
          continue;
        }
        m_kv *tnext = tp->next;
        if (NULL == tprev)
          tb.list_even = tnext;
        else
          tprev->next = tnext;
        tp->next = tb.list_odd;
        tb.list_odd = tp;
        tp = tnext;
      }
      tb.need_rehash = 0;
    }

    /**
     * @brief 落一行登记：挂链头（原子发布）、计数、推进增量分拣
     *
     * 现实操作：写完 key/val 后按当前最高位挂到偶/奇链头（链头原子
     * release 发布——无锁读发布契约），在链数加一；顺带从分拣推进位置
     * 起最多看 REHASH_STEP=5 个篮子，待分拣的归位（多次插入逐步推完）。
     * @param[in,out] tbask 篮子引用
     * @param[in] tk 键哈希值
     * @param[in] tnkv 已写好的节点（本调用方独占）
     */
    void insert_newkv(hash_basket &tbask, uint64 tk, m_kv *tnkv)
    {
      if (0 == ((tk >> hash_bit) & 1))
      {
        tnkv->next = tbask.list_even;
        atomic_store_ptr(&tbask.list_even, tnkv);
      }
      else
      {
        tnkv->next = tbask.list_odd;
        atomic_store_ptr(&tbask.list_odd, tnkv);
      }
      __atomic_fetch_add(&num, 1, __ATOMIC_RELAXED);

      int32 times = REHASH_STEP;
      while (times > 0 && rehash_pos <= hash_mask)
      {
        if (unlikely(1 == basks[rehash_pos].need_rehash))
          rehash_basket(basks[rehash_pos]);
        ++rehash_pos;
        --times;
      }
    }

    /**
     * @brief 在一条冲突链上定位键并摘链（erase 系入口的单链分件）
     *
     * 现实操作：从链头逐行比键，命中即摘链——摘的是链头就直接改链头，
     * 摘的是中间行就让前驱接管后继；命中行指针带回（调用方还行），
     * 可选带回旧值。找不到走完即返 NULL。不走分拣（待分拣篮子的行全在
     * 偶数链，走链本就能找到）。
     * @param[in,out] list_head 链头（摘头时改写）
     * @param[in] key 要注销的键
     * @param[out] o_val 旧值带回（NULL 表示不带回）
     * @return 被摘节点指针；NULL=本链无此键
     */
    m_kv *erase_unlink_list(m_kv *&list_head, const K &key, V *o_val = NULL)
    {
      m_kv *tprev = NULL;
      m_kv *tp = list_head;
      while (NULL != tp)
      {
        if (unlikely(tp->key == key))
        {
          if (NULL != o_val)
            *o_val = tp->val;
          if (NULL == tprev)
            list_head = tp->next; // 摘的是链头
          else
            tprev->next = tp->next; // 中间行：前驱接管后继
          return tp;
        }
        tprev = tp;
        tp = tp->next;
      }
      return NULL;
    }

    // ---------- 块账（调用方持数据写锁或单线程契约）----------

    /**
     * @brief 从空闲块链头发一行（块满则迁入满块链）
     *
     * 现实操作：领行——空闲块链头块弹一格；该块弹后满用则摘下改挂满块
     * 链（O(1) 双链迁移）。链空（全部块满）报错由调用方整块进货。
     * @param[out] o_buf 输出参数，返回节点指针
     * @return int32 0 成功，LBERR_MEM_ALLOC_FAIL 表示空闲块链空
     */
    int32 alloc_kv(m_kv *&o_buf)
    {
      while (NULL != free_blocks)
      {
        hash_kv_block *tb = free_blocks;
        if (likely(0 == tb->get(o_buf)))
        {
          if (unlikely(tb->full()))
          {
            // 弹后满用：空闲块链 → 满块链
            unlink_block(tb, free_blocks);
            push_block(tb, full_blocks);
          }
          return 0;
        }
      }
      return LBERR_MEM_ALLOC_FAIL;
    }

    /**
     * @brief 把行还回所属块（满块复活迁回空闲块链；整块还空则 delete 归还）
     *
     * 现实操作：退行——按行的所属块指针入栈；原满块复活（满块链 →
     * 空闲块链，O(1)）；块被还空（空闲栈码满）则摘链整块 delete（内存
     * 归还，对齐家族"空块整还"口径）。调用方此后不得再碰该行。
     * @param[in] pbuf 要归还的节点（摘链后或未发布者）
     */
    void free_kv(m_kv *pbuf)
    {
      hash_kv_block *tb = pbuf->blk;
      bool was_full = tb->full();
      tb->back(pbuf);
      if (unlikely(was_full))
      {
        // 满块复活：满块链 → 空闲块链
        unlink_block(tb, full_blocks);
        push_block(tb, free_blocks);
      }
      else if (unlikely(tb->all_free()))
      {
        // 整块还空：摘链整块归还内存
        unlink_block(tb, free_blocks);
        delete tb;
      }
    }

    /**
     * @brief 头插一块进块链（双链）
     * @param[in] tnblk 要挂入的块
     * @param[in,out] head 链头引用
     */
    FORCE_INLINE void push_block(hash_kv_block *tnblk, hash_kv_block *&head)
    {
      tnblk->prev = NULL;
      tnblk->next = head;
      if (NULL != head)
        head->prev = tnblk;
      head = tnblk;
    }

    /**
     * @brief 从块链摘一块（双链 O(1)；块必在该链上）
     * @param[in] tnblk 要摘的块
     * @param[in,out] head 链头引用
     */
    FORCE_INLINE void unlink_block(hash_kv_block *tnblk, hash_kv_block *&head)
    {
      if (NULL != tnblk->prev)
        tnblk->prev->next = tnblk->next;
      else
        head = tnblk->next;
      if (NULL != tnblk->next)
        tnblk->next->prev = tnblk->prev;
      tnblk->next = NULL;
      tnblk->prev = NULL;
    }

    /** @brief 释放两条块链上的全部块（clear 专用；两链合起来即全部块） */
    void delete_all_blocks()
    {
      hash_kv_block *tp = free_blocks;
      while (NULL != tp)
      {
        hash_kv_block *tn = tp->next;
        delete tp;
        tp = tn;
      }
      free_blocks = NULL;
      tp = full_blocks;
      while (NULL != tp)
      {
        hash_kv_block *tn = tp->next;
        delete tp;
        tp = tn;
      }
      full_blocks = NULL;
    }

    // ---------- 换篮子数组（两阶段提交）----------

    /**
     * @brief 装载阈值判定：在链数×2 >= 篮子数 则翻倍
     *
     * 现实操作：无（机制判定：装载过半换大页。乘法先转 64 位：在链数
     * 近 2^30 时 int32 乘 2 越界）。
     * @return true=需要换页
     */
    FORCE_INLINE bool need_expand() const
    {
      return ((uint64)__atomic_load_n(&num, __ATOMIC_RELAXED) * 2) >= hash_mask;
    }

    /**
     * @brief 申请并抄写新篮子数组（两阶段提交的第一阶段；调用方持扩容
     *        互斥、expanding 已置起或单线程无并发者）
     *
     * 现实操作：领大一倍的新数组——旧偶数链头抄到新数组同行偶数位、旧
     * 奇数链头抄到新数组 +旧篮子数 行偶数位，全部置待分拣（旧数组链头
     * 冻结中，普通读；hash_mask==0 为首用立头，全空无须抄）。
     * @param[out] o_baskets 输出参数，返回新篮子数组指针
     * @param[in] ts 新篮子数（2 的幂）
     * @return int64 新篮子数；0=请求大小不大于当前（他人已扩，防御）；
     * LBERR_MEM_ALLOC_FAIL=内存分配失败
     */
    int64 expand(hash_basket *&o_baskets, uint64 ts)
    {
      if (unlikely(ts <= (hash_mask + 1)))
        return 0;
      hash_basket *tpm = new (std::nothrow) hash_basket[ts];
      if (unlikely(NULL == tpm))
        return LBERR_MEM_ALLOC_FAIL;

      uint64 i = 0;
      if (unlikely(0 == hash_mask))
      {
        // 首用立头：全新空篮子（无可抄）
        for (i = 0; i < ts; i++)
        {
          tpm[i].need_rehash = 0;
          tpm[i].list_even = NULL;
          tpm[i].list_odd = NULL;
        }
        o_baskets = tpm;
        return (int64)ts;
      }

      // 旧偶 → 新 i 偶；旧奇 → 新 i+旧数 偶；全部置待分拣
      uint64 old_size = hash_mask + 1;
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
      return (int64)ts;
    }

    /**
     * @brief 提交换页（两阶段提交的第二阶段；调用方持数据写锁或单线程）
     *
     * 现实操作：按发布序落账——位数 +1 → 篮子指针（原子发布，先于掩码
     * 全局可见，无锁读配对依据）→ 掩码（原子 release）→ 分拣推进清零
     * （新数组全部待分拣）。
     * @param[in] new_basks 新篮子数组（已抄写完成）
     * @param[in] new_bask_size 新篮子数
     */
    FORCE_INLINE void change_basket(hash_basket *new_basks, uint64 new_bask_size, bool fresh)
    {
      // 位数按新大小折算：翻倍＝旧位+1（折算同值），首建＝初始位数
      hash_bit = comm_utils::calc_power((int64)new_bask_size);
      atomic_store_ptr(&basks, new_basks);
      atomic_memory_fence(); // 数组先于掩码全局可见（无锁读不越界的次序依据）
      __atomic_store_n(&hash_mask, new_bask_size - 1, __ATOMIC_RELEASE);
      rehash_pos = fresh ? new_bask_size : 0; // 首建全空无待分拣
    }

    /**
     * @brief 换页临界区（_mth 组）：扩容互斥内权威复查、冻结、锁外建页、提交
     *
     * 现实操作：翻倍者串行进场（expand_lock）——持数据写锁复查阈值仍
     * 成立（不再成立有两种成因：他人已扩完，或并发注销把在链数降回
     * 阈值之下；两种都无须动手），成立则置 expanding 冻结旧链头后放锁；
     * 数据锁外建新页（分配＋抄头，读者照常读旧页，直插/注销见 expanding
     * 让路）；再持数据写锁提交并清 expanding；最后两锁之外 delete 旧
     * 数组（delete 慢，不占锁）。失败路径持数据写锁清标记退出，结构与
     * 存量数据完好可重试。
     * @return 0=已换页（含他人已换/无须换）；负数为内存分配失败类错误码
     */
    int32 expand_once_mth()
    {
      // 记写者在途（含排队睡等 rd_iterator 排空的时间窗）：新迭代器构造见
      // 计数让位自旋，防读者优先下写者被源源新起的迭代插队饿死
      atomic_fetch_add32(&expand_waiters, 1);
      expand_lock.lock(); // 活跃迭代器持读锁期间在此睡等其排空
      data_lock.write_lock();
      if (unlikely(!need_expand()))
      {
        // 权威复查：阈值不再成立——他人已扩或并发注销降载，直接返回
        data_lock.write_unlock();
        expand_lock.unlock();
        atomic_fetch_sub32(&expand_waiters, 1);
        return 0;
      }
      bool tfresh = (0 == __atomic_load_n(&hash_mask, __ATOMIC_ACQUIRE));
      uint64 ts = tfresh ? ((uint64)1 << (uint64)comm_utils::calc_power((int64)N * 2))
                         : ((uint64)__atomic_load_n(&hash_mask, __ATOMIC_ACQUIRE) + 1) * 2;
      atomic_store32(&expanding, 1); // 冻结旧链头（首建无旧链可冻结，置起保持协议统一）
      data_lock.write_unlock();

      hash_basket *tnb = NULL;
      int64 tn = expand(tnb, ts); // 数据锁外建页（旧链头冻结中）
      if (unlikely(tn <= 0))
      {
        data_lock.write_lock();
        atomic_store32(&expanding, 0); // 失败解冻（与置起对称，数据写锁内）
        data_lock.write_unlock();
        expand_lock.unlock();
        atomic_fetch_sub32(&expand_waiters, 1);
        return (0 == tn) ? 0 : (int32)tn; // tn==0 防御：他人已扩，当作无须换
      }

      hash_basket *tob = basks; // 首建时为 NULL（无旧数组）
      data_lock.write_lock();
      change_basket(tnb, (uint64)tn, tfresh); // 提交（翻页 rp 清零/首建 rp 置末）
      atomic_store32(&expanding, 0);          // 解冻：新数组已生效
      data_lock.write_unlock();
      expand_lock.unlock();
      atomic_fetch_sub32(&expand_waiters, 1);

      if (likely(NULL != tob))
        delete[] tob; // 旧数组归还（两锁之外；首建无旧数组）——释页必在
                      // 拿过扩容写锁之后，此刻不可能存在持缓存页的活迭代器
      return 0;
    }

    atomic_rwlock data_lock;    ///< 数据读写锁：篮子/链/块链/块内栈账/在链数（_mth 组）——读者并行，链手术与块账变动写者互斥
    int32 hash_bit;             ///< 篮子位位数（篮子数 = 2^本值；init 定初值，此后只在换页提交时 +1）
    uint64 hash_mask;           ///< 篮子掩码 = 2^hash_bit - 1（0=未初始化哨兵；无锁读经原子 acquire 读它）
    hash_basket *basks;         ///< 当前篮子数组（换页经原子 release 发布；无锁读经 atomic_load_ptr 配对）
    int32 num;                  ///< 在链键值对数量（原子访问；装载阈值判定与 size 查询用）
    int32 is_init;              ///< 立头完成标记（原子访问）：1=已 init 可用；0=未初始化（读写接口返 STATE_LIMIT；clear/查询空转安全）。与掩码分工——掩码 0 既可能是未初始化也可能是懒申空表（init(<=0) 零资源开张），由本标记区分
    int32 expanding;            ///< 换页抄头进行中标记（原子访问，进程本地）：置起期间直插/注销写路径放锁让路——挂链/摘链改的都是链头，不冻结则锁外抄头可能漏抄新挂的行或抄走已删的行；置起/清回都在数据写锁内
    uint64 rehash_pos;          ///< 增量分拣推进位置（[0, 篮子数]；分拣幂等）
    hash_kv_block *free_blocks; ///< 空闲块链头（有空位的块；发号从此链）
    int32 expand_waiters;       ///< 换数组/clear 写者在途计数（原子访问，进程本地）：>0=有写者已排队或执行——rd_iterator 构造见它让位自旋（glibc rwlock 读者优先，不让位则新迭代者源源插队、写者饿死）；进扩容/clear 临界区前 +1、全部退出路径 -1
    rwlock expand_lock;         ///< 扩容读写锁（进程本地）：写者=翻倍者与 clear/init（串行化；lock()/unlock() 别名即写锁）；读者=rd_iterator 终身持有（迭代期挡换数组——提交与旧数组 delete 都在拿过写锁之后，持读锁时缓存页必不过期）
    hash_kv_block *full_blocks; ///< 满块链头（行满的块；erase 复活时迁回空闲块链）
  };

} // namespace lb_common
