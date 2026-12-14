#pragma once

/**
 * @file shmem_containers.h
 * @brief 共享内存多容器管理器：多种容器（队列/数组/哈希/内存池）在
 * 共享内存里的创建、销毁与崩溃恢复登记
 *
 * 现实图景：一个写进程用 shm_block_pool 管一片共享内存（若干命名区域、
 * 每区域一排页，另有 128 字节小块），要在里面放数量不定的队列、数组、
 * 哈希表、内存池——它们的位置必须记在共享内存自己身上，进程崩了重启
 * 还能逐一找回。本类就是这本登记账的管理者：
 * - 调用方为登记账预留根页并保存其共享内存地址，根页保存身份
 *   标记和七个分类登记数组的头与数据块位置；
 * - 七个动态数组分别登记队列、定容数组、动态数组、定容哈希表、动态
 *   哈希表、定容内存池和动态内存池；container_id 是所属数组的下标；
 * - 不会扩容的容器（4 种队列/vec_fixed/pool_fixed/hashmap_fixed）头和
 *   数据放同一块连续页，一次借定终身不搬；会扩容的三种
 *   （vec_expand/hashmap_expand/pool_expand）头住 128 字节小块（地址
 *   终身不变），数据块另借，换块时新地址写回所属分类数组中的记录；
 * - hashmap_expand 的 kv 块、pool_expand 的块各有一个定容记录数组：
 *   [vec_fixed_head | 对齐垫 | 记录格子区] 同次申请、同次归还，头和
 *   格子区均不随分类登记数组扩容而搬迁；记录下标就是块槽位号。
 *
 * 崩溃恢复：调用方挂池，按保存的地址找到根页 → 登记账 init
 * （核身份标记）→ 挂接七个分类数组读取位置 → 业务拿着位置调各容器自己的
 * init 做互核挂接（头里记的大小与传入值对不上即拒，库内建）。
 * 动态数组搬迁提交与崩溃恢复的遗留问题见 shm_type_container_head。
 *
 * @note 【严重】init/close 必须单线程调用（使用线程已停止）；建/删/查
 *       多线程安全（进程内互斥锁保护登记数组，池借还自身线程安全）
 * @note 删容器前业务必须先 close 自己的容器实例；供给器运行期更新
 *       通过管理器和 container_id 在锁内查找、更新记录，与删容器不并发
 *       （实例已 close 才允许删）；供给器不得长期保存记录地址
 * @note 调用方管理池映射和根页；同一池可供其他管理器借还页和小块。
 *       业务容器 close 完成后即可销毁本次供给器，管理器最后关闭
 * @note 仅写进程使用（单写进程契约）；读者进程要位置由写进程另行告知
 */

#include "shmem_pool.h"
#include "shmem_addr.h"
#include "que_comm.h"
#include "vec_fixed.h"
#include "vec_expand.h"
#include "hashmap_fixed.h"
#include "hashmap_expand.h"
#include "pool_fixed.h"
#include "pool_expand.h"
#include "mlock.h"
#include "matomic.h"
#include "comm_errno.h"
#include "comm_sys.h"
#include "mutils.h"

#include <cstddef>
#include <vector>

namespace lb_common
{
  class shmem_containers;

  /** @brief 容器类型；四种队列共用队列登记数组 */
  enum shm_ct_type
  {
    CT_QUE_SEQ_FIXED = 0, ///< que_seq_fixed：单线程定容环形队列
    CT_QUE_SEQ_BUF,       ///< que_seq_buf：变长缓冲环形队列（单进程多线程/多进程读）
    CT_QUE_CCW_FIXED,     ///< que_ccw_fixed：并发写定容环形队列
    CT_QUE_CCW_BUF,       ///< que_ccw_buf：并发写变长缓冲环形队列
    CT_VEC_FIXED,         ///< vec_fixed：定容数组
    CT_VEC_EXPAND,        ///< vec_expand：动态扩容数组（数据块会搬迁）
    CT_HASH_FIXED,        ///< hashmap_fixed：定容哈希表（单进程）
    CT_HASH_EXPAND = 8,   ///< 编号 7 已停用； hashmap_expand：动态扩充哈希表（篮子换页、kv 块增减）
    CT_POOL_FIXED,        ///< pool_fixed：定容内存池
    CT_POOL_EXPAND,       ///< pool_expand：动态扩充内存池（块增减）
  };

  // ==================== 七类容器的位置记录（container_id 为所属分类数组下标）====================

  /**
   * @brief 队列的位置记录（头与环形缓冲同块连续页）
   * @note 现实对象：共享内存中的一个队列（的位置与容量参数）。
   *       is_continue/proc_flag 这类启动策略与挂接身份不入账——同一条
   *       队列每次启动可换策略，由业务自己传给队列 init
   */
  struct que_reg
  {
    shm_data_addr blk_addr; ///< [队列头 | 对齐垫 | 环形缓冲] 整块起始页
    int32 blk_pages;        ///< 整块页数（借还配对与实供字节换算：页数×页大小）
    int32 align_byte;       ///< 缓冲对齐字节数（buf 系用）——布局事实：重开
                            ///< 按它算缓冲起点，须与建时一致
    int64 que_size;         ///< 环形缓冲字节数（不含头；挂接与头内 mem_size 互核）
    int64 design;           ///< 容量参数：fixed 系=设计项数、buf 系=设计字节数（按 type 解释）
    int32 que_type;         ///< 队列的类型
    int32 container_id;     ///< 在其类型的容器中的索引
  };

  /** @brief vec_fixed 的位置记录（头与格子区同块连续页）
   *  @note 现实对象：共享内存中的一个定容数组（的位置与容量参数） */
  struct vfix_reg
  {
    shm_data_addr blk_addr; ///< [数组头 | 对齐垫 | 格子数组] 整块起始页
    int32 blk_pages;        ///< 整块页数
    int32 design_num;       ///< 容量（格数；挂接互核参数）
    int32 data_align;       ///< 格子区对齐（create 时业务传入，重开照账不猜）
    int32 container_id;     ///< 在其类型的容器中的索引
  };

  /** @brief vec_expand 的位置记录（头住小块，数据块会搬迁）
   *  @note 现实对象：共享内存中的一个动态数组（头位置与当前/在途数据块） */
  struct vexp_reg
  {
    shm_data_addr head;      ///< 头所在的 128 字节小块（地址终身不变）
    shm_data_addr cur_addr;  ///< 当前数据块起始页
    int32 cur_pages;         ///< 当前数据块页数
    int32 pend_pages;        ///< 在途块页数
    shm_data_addr pend_addr; ///< 搬迁在途的新块起始页（-1=无搬迁）
    int32 init_num;          ///< 初始容量（挂接互核参数）
    int32 expand_max;        ///< 扩展增量封顶（挂接互核参数）
    int32 container_id;      ///< 在其类型的容器中的索引
    int32 _rsv;
  };

  /** @brief 动态数组的共享内存供给器；通过管理器和编号查找当前登记记录
   *  现实对象：一个动态数组的数据块借还记录 */
  class shm_vexp_alloc
  {
  private:
    shmem_containers *manager = nullptr; ///< 动态数组所属的共享内存容器管理器
    int32 container_id = -1;             ///< 动态数组在 vexp_container 中的下标

  public:
    /** @brief 按管理器和动态数组编号绑定供给器；管理器须比供给器存活更久
     *  现实操作：对一个动态数组绑定数据块供给器 */
    int32 init(shmem_containers *tmanager, int32 tcontainer_id);
    /** @brief 取一块更大的新数据块：借连续页并记入 pend（在途块）
     *  现实操作：对一个动态数组取新数据块并把新块位置记入登记格 */
    int64 alloc(void *&o_buf, int64 bytes, size_t align);
    /** @brief 归还数据块：还的是 pend 本块=供给失败回滚（清 pend）；还的
     *        是旧块=搬迁已提交（cur←pend 转正）
     *  现实操作：对一个动态数组归还旧数据块并把登记格当前块转正 */
    void release(void *buf, int64 bytes, size_t align);
  };

  /** @brief hashmap_fixed 的位置记录（头/篮子/kv 池数据三段同块连续页）
   *  @note 现实对象：共享内存中的一个定容哈希表（的位置与容量参数）。
   *  三段偏移与两段大小都是 create 时算好记下的事实，重开照账取指针，
   *  不按常量重算（业务 K/V 的对齐可达 64，重算会与所立位置不一致） */
  struct hfix_reg
  {
    shm_data_addr blk_addr; ///< [哈希头(含内嵌池头) | 篮子 | kv 池数据块] 整块起始页
    int32 blk_pages;        ///< 整块页数
    int32 it_num;           ///< 键值对总容量（挂接互核参数）
    int64 off_basket;       ///< 篮子段相对整块起点的字节偏移
    int64 off_kv;           ///< kv 池数据段相对整块起点的字节偏移
    int64 bask_bytes;       ///< 篮子段供给字节数（挂接互核参数）
    int64 kv_bytes;         ///< kv 池数据段供给字节数（挂接互核参数）
    int32 basket_multi;     ///< 篮子倍率（挂接互核参数）
    int32 container_id;     ///< 在其类型的容器中的索引
  };

  /** @brief hashmap_expand 的位置记录（头住小块；篮子两槽；kv 块记录页）
   *  @note 现实对象：共享内存中的一个动态哈希表（头位置、篮子双槽与块记录页） */
  struct hexp_reg
  {
    shm_data_addr head;         ///< 头所在的 128 字节小块
    shm_data_addr bask_old;     ///< 篮子旧页（无换页时与 bask_new 同址；首用前为 -1）
    int32 bask_old_pages;       ///< 旧篮子页数
    int32 bask_new_pages;       ///< 新篮子页数
    shm_data_addr bask_new;     ///< 篮子新页（换页期一旧一新）
    shm_data_addr kv_blk_addr;  ///< kv 块记录数组整块起始页：[头 | 对齐垫 | 记录格子区]，下标=块槽位号
    int32 kv_blk_pages;         ///< kv 块记录数组整块页数（包含头、对齐垫和格子区）
    int32 kv_blk_size;          ///< 一个 kv 数据块的内存大小（字节），不是记录数组大小
    int32 kv_per_block;         ///< 每块 kv 数（挂接互核参数）
    int32 max_kv_num;           ///< 最大 kv 数（挂接互核参数）
    int32 init_kv_num;          ///< 初始预留 kv 数（挂接互核参数）
    int32 container_id;         ///< 在其类型的容器中的索引
  };

  /** @brief 动态哈希表或动态内存池的一个数据块的位置与容量
   *  现实对象：共享内存中的一个容器数据块 */
  struct shm_container_blk_addr
  {
    shm_data_addr addr; ///< 地址
    int32 pages;        ///< 页数
    int32 data_num;     ///< 该数据块能够容纳的数据项数
  };

  /** @brief 动态哈希表的共享内存供给器；块记录数组的头与数据同块固定
   *  现实对象：一个动态哈希表的篮子页与 kv 数据块借还记录 */
  class shm_hexp_alloc
  {
  private:
    shmem_containers *manager = nullptr; ///< 动态哈希表所属的共享内存容器管理器
    int32 container_id = -1;             ///< 动态哈希表在 hexp_container 中的下标
    vec_fixed<shm_container_blk_addr> data_blks; ///< 挂接 kv_blk_addr 整块内固定位置的头和记录格子区

  public:
    shm_hexp_alloc() = default;
    /** @brief 复制管理器与编号，块记录数组在第一次操作时独立挂接
     *  现实操作：无（复制本进程供给器句柄） */
    shm_hexp_alloc(const shm_hexp_alloc &other);
    shm_hexp_alloc &operator=(const shm_hexp_alloc &) = delete;
    /** @brief 仅解除块记录数组的本地绑定，不清共享头、不归还页
     *  现实操作：无（解除本进程供给器句柄） */
    ~shm_hexp_alloc();

    /** @brief 按管理器和动态哈希表编号绑定，并挂接固定地址的块记录数组
     *  @note 管理器须比供给器存活更久；不保存 hexp_reg 的地址
     *  现实操作：对一个动态哈希表绑定篮子页与 kv 数据块供给器 */
    int32 init(shmem_containers *tmanager, int32 tcontainer_id);
    /** @brief 取一页篮子内存：借连续页；旧槽先接住上一块、新页写 new 槽
     *  现实操作：对一个动态哈希表取篮子页并把新页位置记入登记格 */
    int64 bask_alloc(void *&o_buf, int64 bytes, size_t align);
    /** @brief 归还篮子页：换页完成还旧页→双槽同址化；销毁还当前页→双槽清空
     *  现实操作：对一个动态哈希表归还篮子页并整理登记格双槽 */
    void bask_release(void *buf, int64 bytes, size_t align);
    /** @brief 取一块 kv 内存（四参契约）：借连续页并按 block_pos 写记录行
     *  现实操作：对一个动态哈希表取 kv 块并把块位置写入记录页行 */
    int64 alloc(void *&o_buf, int64 bytes, size_t align, int32 block_pos);
    /** @brief 归还 kv 块：先清记录行再还页（崩在中间=泄漏，不重复还）
     *  现实操作：对一个动态哈希表归还 kv 块并清记录页行 */
    void release(void *buf, int64 bytes, size_t align, int32 block_pos);
  };

  /** @brief pool_fixed 的位置记录（头与数据同块连续页）
   *  @note 现实对象：共享内存中的一个定容内存池（的位置与容量参数） */
  struct pfix_reg
  {
    shm_data_addr blk_addr; ///< [池头 | 空闲号栈 | 对齐垫 | T 数组] 整块起始页
    int32 blk_pages;        ///< 整块页数
    int32 design_num;       ///< 容量（格数；挂接互核参数）
    int32 data_align;       ///< 池数据区对齐（create 时业务传入，重开照账不猜）
    int32 container_id;     ///< 在其类型的容器中的索引
  };

  /** @brief pool_expand 的位置记录（头住小块；块记录页）
   *  @note 现实对象：共享内存中的一个动态内存池（头位置与块记录页） */
  struct pexp_reg
  {
    shm_data_addr head;           ///< 头所在的 128 字节小块
    shm_data_addr data_blk_addr;  ///< 数据块记录数组整块起始页：[头 | 对齐垫 | 记录格子区]，下标=块槽位号
    int32 data_blk_pages;         ///< 数据块记录数组整块页数（包含头、对齐垫和格子区）
    int32 it_num;                 ///< 每块格子数（挂接互核参数）
    int32 max_cache_num;          ///< 最大缓存数（挂接互核参数）
    int32 container_id;           ///< 在其类型的容器中的索引
  };

  /** @brief 动态内存池的共享内存供给器；块记录数组的头与数据同块固定
   *  现实对象：一个动态内存池的数据块借还记录 */
  class shm_pexp_alloc
  {
  private:
    shmem_containers *manager = nullptr; ///< 动态内存池所属的共享内存容器管理器
    int32 container_id = -1;             ///< 动态内存池在 pexp_container 中的下标
    vec_fixed<shm_container_blk_addr> data_blks; ///< 挂接 data_blk_addr 整块内固定位置的头和记录格子区

  public:
    shm_pexp_alloc() = default;
    /** @brief 复制管理器与编号，块记录数组在第一次操作时独立挂接
     *  现实操作：无（复制本进程供给器句柄） */
    shm_pexp_alloc(const shm_pexp_alloc &other);
    shm_pexp_alloc &operator=(const shm_pexp_alloc &) = delete;
    /** @brief 仅解除块记录数组的本地绑定，不清共享头、不归还页
     *  现实操作：无（解除本进程供给器句柄） */
    ~shm_pexp_alloc();

    /** @brief 按管理器和动态内存池编号绑定，并挂接固定地址的块记录数组
     *  @note 管理器须比供给器存活更久；不保存 pexp_reg 的地址
     *  现实操作：对一个动态内存池绑定数据块供给器 */
    int32 init(shmem_containers *tmanager, int32 tcontainer_id);
    /** @brief 取一块块内存：借连续页并按 block_pos 写记录行
     *  现实操作：对一个动态内存池取块并把块位置写入记录页行 */
    int64 alloc(void *&o_buf, int64 bytes, size_t align, int32 block_pos);
    /** @brief 归还块：先清记录行再还页
     *  现实操作：对一个动态内存池归还块并清记录页行 */
    void release(void *buf, int64 bytes, size_t align, int32 block_pos);
  };

  /** @brief 一个分类登记数组的固定描述头与数据块位置，放在根页中
   *  @note TODO（遗留，用户要求稍后讨论）：vec_expand 单线程搬迁先归还
   *        旧块再提交头；新旧块页数相同时不能仅凭 mem_size 选块。
   *        分类登记数组和业务动态数组均受影响，须另行讨论提交与恢复协议。
   *  现实对象：一类共享内存容器的登记数组 */
  struct shm_type_container_head
  {
    vec_expand_head head;    ///< 变长数组头
    shm_data_addr cur_addr;  ///< 当前数据块起始页
    int32 cur_pages;         ///< 当前数据块页数
    int32 pend_pages;        ///< 在途块页数
    shm_data_addr pend_addr; ///< 搬迁在途的新块起始页（-1=无搬迁）
    int32 expand_max;        ///< 扩展增量封顶；初始容量传 0，沿用 vec_expand 默认预留，初始无登记项
    int32 container_type;    ///< 容器类型
  };

  /** @brief 分类登记数组的共享内存供给器；描述头固定放在根页中
   *  现实对象：一类共享内存容器登记数组的数据块借还记录 */
  class shm_type_container_alloc
  {
  private:
    shm_block_pool *pool = nullptr; ///< 分类登记数组的数据页来源
    shm_type_container_head *container = nullptr; ///< 根页中的分类数组描述头，位置固定

  public:
    /** @brief 绑定共享内存池与根页中的分类登记数组描述头
     *  现实操作：对一类容器的登记数组绑定数据块供给器 */
    int32 init(shm_block_pool *tp, shm_type_container_head *tcon);
    /** @brief 取一块更大的新数据块：借连续页并记入 pend（在途块）
     *  现实操作：对一类容器的登记数组借新块并记入固定描述头 */
    int64 alloc(void *&o_buf, int64 bytes, size_t align);
    /** @brief 归还数据块：还的是 pend 本块=供给失败回滚（清 pend）；还的
     *        是旧块=搬迁已提交（cur←pend 转正）
     *  现实操作：对一类容器的登记数组归还数据块并更新固定描述头 */
    void release(void *buf, int64 bytes, size_t align);
  };

  // ==================== 根页（七个分类登记数组的固定入口）====================

  /**
   * @brief 根页头（调用方预留的共享内存页页首）：整个登记账的唯一入口
   * @note 现实对象：七个分类登记数组的入口。调用方保存页地址供重启定位；
   *       身份标记最后写（立根中途崩，下次
   *       重立）。池配置（页大小/区域数/区域大小）区域头里都有，此处不抄
   */
  struct shm_ct_root
  {
    int64 magic;            ///< 身份标记（含布局版本；不符=未立根或两代结构，拒挂）
    shm_data_addr seg_addr; ///< 旧段链地址保留字段，当前不使用，置无效地址
    shm_type_container_head type_cons[7]; ///< 按七个分类数组成员的声明顺序排列
  };

  // ==================== 管理器类 ====================

  /** @brief 共享内存容器登记账；管理七个分类数组与容器内存的借还
   *  现实对象：共享内存中的容器位置登记账及其占用的页和小块
   *  @note 单写进程；init/close 单线程。业务须先 close 实例再删除登记。
   *        供给器须在管理器存活期间使用；container_id 删除后可被同类复用。
   */
  class shmem_containers
  {
  public:
    shmem_containers() = default;
    /** @brief 自动销毁全部登记容器；保留数据供重启使用时须直接退出进程
     *  现实操作：对全部登记容器归还内存并拆除登记账 */
    ~shmem_containers();
    shmem_containers(const shmem_containers &) = delete;
    shmem_containers &operator=(const shmem_containers &) = delete;

    /** @brief 在已打开的写端池中建立或挂接登记账，核验传入的根页；分类数组在首次按类操作时挂接，
     *         首次申请按 vec_expand 的默认初始容量预留，预留不增加登记数
     *  @param[in] block_pool 已打开的写端池，须非空且有效至 close 完成
     *  @note 首次使用须传入清零的专用根页；重启须传回同一页。页由调用方借还
     *  现实操作：对共享内存容器登记账建立或恢复固定入口 */
    int32 init(shm_block_pool *block_pool, shm_ct_root &root_page);
    /** @brief 销毁登记容器和分类数组，清空根页；调用方可继续使用池并归还根页
     *  @note 业务实例须已停止使用；销毁中崩溃尚未归还的内存可能泄漏
     *  现实操作：对全部登记容器和登记账归还内存 */
    void close();
    /** @brief 是否已成功初始化
     *  现实操作：无（查询本进程句柄） */
    bool is_inited() const;

    /** @brief 按队列类型创建头与缓冲同块的队列，返回队列分类中的 id
     *  @note que_size 为缓冲字节数；design 为设计容量；align_byte 为缓冲对齐
     *  现实操作：对一个队列申请内存并登记位置 */
    int32 create_que(int32 type, int64 que_size, int64 design, int32 align_byte,
                     int32 &o_container_id, que_comm_head *&o_head, char *&o_buf);
    /** @brief 按队列 id 返回头、缓冲和登记参数；业务自行选择启动策略
     *  现实操作：对一个队列读取位置与容量参数 */
    int32 open_que(int32 container_id, que_comm_head *&o_head, char *&o_buf, que_reg &o_reg);
    /** @brief 删除一个已停用的队列
     *  现实操作：对一个队列销去登记并归还内存 */
    int32 destroy_que(int32 container_id);

    /** @brief 创建定容数组；data_bytes/data_align 由业务数组按 T 计算
     *  现实操作：对一个定容数组申请头与数据同块的内存并登记 */
    int32 create_vec_fixed(int32 design_num, int64 data_bytes, size_t data_align,
                           int32 &o_container_id, vec_fixed_head *&o_head, void *&o_data);
    /** @brief 按定容数组 id 返回头、数据和登记参数
     *  现实操作：对一个定容数组读取位置与容量参数 */
    int32 open_vec_fixed(int32 container_id, vec_fixed_head *&o_head, void *&o_data, vfix_reg &o_reg);
    /** @brief 删除一个已停用的定容数组
     *  现实操作：对一个定容数组销去登记并归还内存 */
    int32 destroy_vec_fixed(int32 container_id);

    /** @brief 创建定容内存池；data_bytes/data_align 由业务池按 T 计算
     *  现实操作：对一个定容内存池申请头与数据同块的内存并登记 */
    int32 create_pool_fixed(int32 design_num, int64 data_bytes, size_t data_align,
                            int32 &o_container_id, pool_fixed_head *&o_head, void *&o_data);
    /** @brief 按定容内存池 id 返回头、数据和登记参数
     *  现实操作：对一个定容内存池读取位置与容量参数 */
    int32 open_pool_fixed(int32 container_id, pool_fixed_head *&o_head, void *&o_data, pfix_reg &o_reg);
    /** @brief 删除一个已停用的定容内存池
     *  现实操作：对一个定容内存池销去登记并归还内存 */
    int32 destroy_pool_fixed(int32 container_id);

    /** @brief 创建定容哈希表；三段大小与对齐由业务计算
     *  @note type 取 CT_HASH_FIXED
     *  现实操作：对一个定容哈希表申请头、篮子、kv 数据同块的内存并登记 */
    int32 create_hash_fixed(int32 type, int32 it_num, int32 basket_multi,
                            int64 bask_bytes, int64 kv_bytes, size_t bask_align, size_t kv_align,
                            int32 &o_container_id, hashmap_fixed_head *&o_head,
                            void *&o_basket, void *&o_kv);
    /** @brief 按定容哈希表 id 返回三段地址与登记参数
     *  现实操作：对一个定容哈希表读取位置与容量参数 */
    int32 open_hash_fixed(int32 container_id, hashmap_fixed_head *&o_head,
                          void *&o_basket, void *&o_kv, hfix_reg &o_reg);
    /** @brief 删除一个已停用的定容哈希表
     *  现实操作：对一个定容哈希表销去登记并归还内存 */
    int32 destroy_hash_fixed(int32 container_id);

    /** @brief 创建动态数组；data_bytes 为首块最小字节数，o_bytes 返回整页实供值
     *  @note init_num 为 0 时沿用 vec_expand 默认预留；业务初始化须传 o_bytes
     *  现实操作：对一个动态数组申请头小块与数据页并登记 */
    int32 create_vec_expand(int32 init_num, int32 expand_max, int64 data_bytes,
                            int32 &o_container_id, vec_expand_head *&o_head, void *&o_data,
                            int64 &o_bytes, shm_vexp_alloc &o_sup);
    /** @brief 按动态数组 id 返回头、当前块、参数和供给器；挂接前业务须停止使用
     *  @note 搬迁中崩溃的恢复问题见 shm_type_container_head 的遗留待办
     *  现实操作：对一个动态数组读取位置与容量参数 */
    int32 open_vec_expand(int32 container_id, vec_expand_head *&o_head, void *&o_data,
                          int64 &o_bytes, int32 &o_init_num, int32 &o_expand_max,
                          shm_vexp_alloc &o_sup);
    /** @brief 删除一个已停用的动态数组
     *  现实操作：对一个动态数组销去登记并归还剩余数据块与头小块 */
    int32 destroy_vec_expand(int32 container_id);

    /** @brief 创建动态哈希表的头小块和块记录数组；kv_blk_bytes 为单个 kv 块字节数
     *  @note 篮子页整页供给要求池页大小不超过 16KiB；篮子与 kv 块由业务表按需申请
     *  现实操作：对一个动态哈希表申请头与块记录数组并登记 */
    int32 create_hash_expand(int32 kv_per_block, int32 max_kv_num, int32 init_kv_num,
                             int64 kv_blk_bytes, int32 &o_container_id,
                             hashmap_expand_head *&o_head, shm_hexp_alloc &o_sup);
    /** @brief 按动态哈希表 id 组装篮子双槽与 kv 块挂接参数
     *  现实操作：对一个动态哈希表读取头、篮子和数据块的位置 */
    int32 open_hash_expand(int32 container_id, hashmap_expand_head *&o_head,
                           hashmap_block_inargv &o_old, hashmap_block_inargv &o_new,
                           std::vector<pool_block_inargv> &o_kv,
                           shm_hexp_alloc &o_sup, hexp_reg &o_reg);
    /** @brief 删除一个已停用的动态哈希表
     *  现实操作：对一个动态哈希表销去登记并归还剩余页和头小块 */
    int32 destroy_hash_expand(int32 container_id);

    /** @brief 创建动态内存池的头小块和块记录数组；blk_bytes 为单个数据块最小字节数
     *  现实操作：对一个动态内存池申请头与块记录数组并登记 */
    int32 create_pool_expand(int32 it_num, int32 max_cache_num, int64 blk_bytes,
                             int32 &o_container_id, pool_expand_head *&o_head, shm_pexp_alloc &o_sup);
    /** @brief 按动态内存池 id 组装数据块挂接参数
     *  现实操作：对一个动态内存池读取头和数据块的位置 */
    int32 open_pool_expand(int32 container_id, pool_expand_head *&o_head,
                           std::vector<pool_block_inargv> &o_blocks,
                           shm_pexp_alloc &o_sup, pexp_reg &o_reg);
    /** @brief 删除一个已停用的动态内存池
     *  现实操作：对一个动态内存池销去登记并归还剩余数据块与头小块 */
    int32 destroy_pool_expand(int32 container_id);

    /** @brief 按类型数出已登记容器；同类队列类型返回共用数组的数量
     *  @return 非负=数量；负值=LBERR 错误码
     *  现实操作：对一类容器统计登记数量 */
    int32 count(int32 type);
    /** @brief 按类型取第 idx 个已登记容器的 id；各次查询为独立快照，越界返回 -1
     *  现实操作：对一类容器读取第 idx 个已登记容器的编号 */
    int32 get_container_id(int32 type, int32 idx);
    /** @brief 按队列 id 复制登记记录
     *  现实操作：对一个队列读取位置与容量记录 */
    int32 get_item(int32 container_id, que_reg &o_reg);
    /** @brief 按定容数组 id 复制登记记录
     *  现实操作：对一个定容数组读取位置与容量记录 */
    int32 get_item(int32 container_id, vfix_reg &o_reg);
    /** @brief 按动态数组 id 复制登记记录
     *  现实操作：对一个动态数组读取位置与容量记录 */
    int32 get_item(int32 container_id, vexp_reg &o_reg);
    /** @brief 按定容哈希表 id 复制登记记录
     *  现实操作：对一个定容哈希表读取位置与容量记录 */
    int32 get_item(int32 container_id, hfix_reg &o_reg);
    /** @brief 按动态哈希表 id 复制登记记录
     *  现实操作：对一个动态哈希表读取位置与容量记录 */
    int32 get_item(int32 container_id, hexp_reg &o_reg);
    /** @brief 按定容内存池 id 复制登记记录
     *  现实操作：对一个定容内存池读取位置与容量记录 */
    int32 get_item(int32 container_id, pfix_reg &o_reg);
    /** @brief 按动态内存池 id 复制登记记录
     *  现实操作：对一个动态内存池读取位置与容量记录 */
    int32 get_item(int32 container_id, pexp_reg &o_reg);

    /** @brief 页地址转本进程指针
     *  现实操作：无（换算共享内存位置） */
    char *addr2page(shm_data_addr &a);
    /** @brief 小块地址转本进程指针
     *  现实操作：无（换算共享内存位置） */
    char *addr2smblock(shm_data_addr &a);
    /** @brief 已初始化的池页大小；未初始化返回 0
     *  现实操作：无（查询池配置） */
    int32 page_bytes() const;

  private:
    shm_block_pool *pool = nullptr; ///< 借用调用方的池，为已登记的容器借还页与小块
    shm_ct_root *root = nullptr;   ///< 根页；未初始化为 nullptr
    shm_type_container_alloc type_alloc[7]; ///< 按下方七个数组的顺序排列，各数组首次 init 时传入对应元素的地址
    vec_expand<que_reg, shm_type_container_alloc> que_container;
    vec_expand<vfix_reg, shm_type_container_alloc> vfix_container;
    vec_expand<vexp_reg, shm_type_container_alloc> vexp_container;
    vec_expand<hfix_reg, shm_type_container_alloc> hfix_container;
    vec_expand<hexp_reg, shm_type_container_alloc> hexp_container;
    vec_expand<pfix_reg, shm_type_container_alloc> pfix_container;
    vec_expand<pexp_reg, shm_type_container_alloc> pexp_container;
    cmutex op_lock; ///< 分类数组的创建、查找、搬迁及供给器记录更新共用此锁

    friend class shm_vexp_alloc;
    friend class shm_hexp_alloc;
    friend class shm_pexp_alloc;
    // 以下入口只供三个供给器调用；管理器在一次持锁期间定位并更新记录。
    int32 ensure_container(int32 type);
    int32 bind_blocks(int32 type, int32 container_id, vec_fixed<shm_container_blk_addr> &blocks);
    int32 bind_blocks_locked(int32 type, int32 container_id, vec_fixed<shm_container_blk_addr> &blocks);
    int64 alloc_vec_data(int32 container_id, void *&o_buf, int64 bytes, size_t align);
    void release_vec_data(int32 container_id, void *buf, int64 bytes, size_t align);
    int64 alloc_basket(int32 container_id, void *&o_buf, int64 bytes, size_t align);
    void release_basket(int32 container_id, void *buf, int64 bytes, size_t align);
    int64 alloc_block(int32 type, int32 container_id, vec_fixed<shm_container_blk_addr> &blocks,
                      void *&o_buf, int64 bytes, size_t align, int32 block_pos);
    void release_block(int32 type, int32 container_id, vec_fixed<shm_container_blk_addr> &blocks,
                       void *buf, int64 bytes, size_t align, int32 block_pos);
  };

} // namespace lb_common
