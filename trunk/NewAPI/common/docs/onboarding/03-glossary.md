---
purpose: GLOSSARY
audience: AI agents and humans reading lbcommon source / docs
source-of-truth: yes
last-reviewed: 2026-11-30
---

# Glossary：lbcommon 专用术语表

> lbcommon 有大量自创命名和缩写。第一次遇到时读本表。
> 术语按"主题"分组；同义词/相关词互相链接。

## 1. 命名空间与代码风格

| 术语 | 含义 | 详见 |
|------|------|------|
| `lb_common` | lbcommon 强制命名空间，所有公共类型都在内 | [README §命名空间](../README.md#命名空间) |
| 全小写下划线命名 | 类/结构体/函数/变量全部 `snake_case`，**无 `_t`/`_s` 后缀**（与 POSIX 区分） | [README §命名规范](../README.md#命名规范) |
| `o_` 前缀 | 输出参数（`o_errmsg`, `o_netaddr`）| [README §变量命名](../README.md#变量命名) |
| `i_` 前缀 | 输入参数（少用）| 同上 |
| `p` 前缀 | 指针（`pch`, `pmsg`, `pbuf`）| 同上 |
| 模板参数单大写字母 | `T`, `N`, `K`, `V`, `CH`, `MT` | 同上 |
| `LBERR_xxx` | 错误码宏（**负值**，范围 `-1 ~ -39`）| [00-AI-QUICKSTART §5](./00-AI-QUICKSTART.md#5-错误码范围速查完整定义见-includecomm_errnoh) |
| `lb_log` / `lb_log_hand` | 日志主类 + 每线程私有句柄（流式 API）| `mlog.h` |

## 2. 队列族命名编码（关键！）

队列类名按「**提交模型 + 数据形态**」编码（swr/mth/proc/spw 旧段已随队列重构退役）：

| 段 | 含义 | 例 |
|----|------|-----|
| `seq` | 顺序提交：写者占位后按占位先后顺序提交，读端只见完整元素 | `que_seq_buf`、`que_seq_fixed<T>` |
| `ccw` | 检查提交写：前沿有洞（他人在填）就离开，由在填者/后到者扫链收尾提交 | `que_ccw_buf`、`que_ccw_fixed<T>` |
| `_buf` | 变长字节流（seq_buf 不存长度，读者自备；ccw_buf 带 16B 头免自备）| `que_seq_buf` |
| `_fixed<T>` | 定长数据，POD 模板 | `que_seq_fixed<T>` |

接口后缀：

| 后缀 | 含义 |
|------|------|
| 无后缀 | 单线程版（基础接口）|
| `_mth` | 多线程版（CAS + 忙等）；多进程身份不是后缀——经 init 的 `proc_flag` 分（写进程 1 / 读进程 2）|

详见 [队列.md §1](../使用范式/队列.md#1-命名约定选型前提)。

## 3. 锁族命名

| 类 | 含义 |
|----|------|
| `atomic_lock` | CAS 自旋互斥锁（单进程，**不支持递归**）|
| `atomic_rwlock` | CAS 自旋读写锁（单进程，**写优先**）|
| `cspinlock` | pthread_spin 自旋锁（单进程）|
| `cmutex` | pthread 睡眠互斥锁（单进程，**不支持递归**——默认属性）|
| `rwlock` | pthread 读写锁（单进程，**读者优先**——glibc 默认 PREFER_READER_NP；写优先用 `atomic_rwlock`）|
| `cmutex_proc` | **多进程** pthread mutex + robust（必须放共享内存）|
| `clock_guard<T>` | RAII 模板（构造 lock，析构 unlock）|

详见 [锁与同步.md §2](../使用范式/锁与同步.md#2-mlock6-种锁选型矩阵--raii-守卫)。

## 4. 网络/AIO 关键术语

| 术语 | 含义 | 详见 |
|------|------|------|
| `aio_tcp<B, RC>` | AIO TCP 模板类，B=缓存类型，RC=接收缓存策略 | `aio_tcp.h` |
| `tcp_buf_ch` | `aio_tcp<char, aio_recv_buf>` 预定义——每通道独占独立缓存（最简）| [网络.md §1](../使用范式/网络.md#12-异步框架层--3-缓存策略) |
| `tcp_mtu_pool_ch` | `aio_tcp<aio_mtu_pool, aio_recv_mtu_pool>` 预定义——共享 `pool_fixed` 缓存 | 同上 |
| `tcp_que_ch` | `aio_tcp<que_seq_buf, aio_recv_que>` 预定义——共享 `que_seq_buf` 缓存（**零拷贝，但仅适合流式广播**）| 同上 |
| `aio_attr` | AIO 配置结构（`onerecvtimes`、`maxmsglen`、`buf_size`、`dispatch_zero_copy`、`heartinterval`）| `comm_aio.h` |
| `aio_msg` | AIO 消息（`pmsg` + `msglen` + `buf_addr`）| `comm_aio.h` |
| `channel_attr` | 通道属性（`family`、缓冲大小等）| `comm_sock.h` |
| `CHANNEL_FAMILY_IPV4` | IPv4 地址族（**唯一支持**；IPv6 已定义但未实现）| [网络.md §1.1](../使用范式/网络.md#11-协议层comm_sock) |
| `csock_addr` | 套接字地址封装（IP + port）| `comm_sock.h` |
| `deal_msg` | 纯虚消息回调，返回 `>0=处理长度 / =0=未处理 / <0=错误` | `comm_aio.h` §`ch_recv_cb` |
| `deal_ch_error / closing / closed / connect` | 通道生命周期回调（`aio_ch_op` 默认空实现）| `comm_aio.h` |
| `deal_ch_closing` | 首次关闭成功回调**一次**——"不再可见" | [网络.md §5](../使用范式/网络.md#5-tcp_ch-引用计数state_machineh-的-src_stat_ref) |
| `deal_ch_closed` | 引用归零后回调——**真正释放资源** | 同上 |
| `dispatch_zero_copy` | 接收消息分发到其他线程处理时是否零拷贝（`aio_attr` 字段）| [网络.md §4](../使用范式/网络.md#4-3-种缓存策略--dispatch_zero_copy) |
| `dispatch_deal_end` | 零拷贝时，分发线程处理完通知缓存可复用 | 同上 |
| `onload` | Solarflare kernel-bypass 加速（当前**注释掉**，需手动开）| [网络.md §发送模式](../使用范式/网络.md#发送模式与线程安全) |

## 5. 引用计数与状态机（`state_machine.h`）

| 术语 | 含义 |
|------|------|
| `src_stat_ref` | "状态 + 引用计数合一" 结构，单 `int64` 高位状态 + 低 48 位计数 |
| `to_init / end_init` | CLOSED → INITING → INITED 转移 |
| `set_work / stop_work` | INITED ↔ WORK |
| `to_close` | WORK → CLOSING；ref==0 直接 → CLOSED |
| `add_ref / sub_ref` | 引用 +1/-1；sub_ref 归零 + 已 to_close → 自动转 CLOSED |
| `is_work / is_close / is_free` | 状态查询（WORK / ≤CLOSING / CLOSED）|
| `src_async_ctl` | 异步事件投递控制（最多一个异步事件在飞）|
| `spin_state_lock` | 单 `int32` 自旋状态锁（主状态 + SEND/RECV 附加位）|

状态机：`CLOSED → INITING → INITED → WORK → CLOSING → CLOSED`

详见 [锁与同步.md §3](../使用范式/锁与同步.md#3-state_machine状态机3-个类)。

## 6. 内存池族

| 术语 | 含义 |
|------|------|
| `pool_fixed<T>` | 固定容量池，描述头固定大小（空闲号栈在数据块；内部申请整块连续；最轻量）；支持共享内存挂接——占有进程申请/释放，其他进程 `pos2buf` 只读 |
| `pool_expand<T,ALLOC>` | 可动态扩充的固定大小池（块等宽按需扩充、空块整块归还、块槽位复用；全局位置号＝块槽位号×每块格数＋块内号；共享内存重启按供给方账本恢复——不支持多进程读；查询为无锁块级估算）|
| `shm_block_pool` | 共享内存页和小块池（area→page→block→data，**仅单进程写**）|
| `shm_data_addr` | 四级地址结构（area/page/block/data），8 字节整体原子读写，可与 int64 位置编码互转|
| `addr2page/addr2smblock` | 用 `shm_data_addr` 在已打开的池中换算页或小块地址；读进程按只读约定使用 |
| `take / release` | **pool_fixed / pool_expand 单线程** 申请/释放（按位置号/全局位置号）|
| `take_mth / release_mth` | **pool_fixed / pool_expand 多线程** 申请/释放（头部自旋锁；单线程 `take/release`）|
| 重复释放检查 | `pool_fixed`/`pool_expand` 归还接口无重复归还识别（空闲账是编号栈、无使用标志数组，配对契约归调用方，仅栈下界保护；pool_expand 另有号复用坑——全局号释放后不得再用，块槽位复用后旧号指到新块格子）|
| `shmem_containers` | 借用调用方的池和根页，登记七类容器并在重启后按需挂接。 |

详见 [内存池.md §1-§4、§11](../使用范式/内存池.md)。

## 7. 线程组

| 术语 | 含义 |
|------|------|
| `simple_thread` | 单线程封装（`do_work` + `need_work` 虚函数；忙轮询/等待触发两模式）|
| `mthread` | epoll + 事件队列线程（多生产者投递，单线程消费）|
| `mthread_pool` | 持 N 个 mthread，按负载或轮询分配 |
| `timer_thread` | timerfd + epoll 定时器线程 |
| `timer_order_list` | 有序链表定时器（最小 10us，插入 O(n)）|
| `event_op` | 纯虚事件回调基类 `void deal(char* pbuf)` |
| `event_info` | `{ event_op *op; char buf[48]; }`（buf 必须 POD）|
| `time_event_op` | 纯虚定时器回调 `void deal_timer(is_period, timer, pbuf)` |
| `time_event_info` | `{ op, isperiod, timer, char buf[48]; }`（POD）|
| `epoll_event_op` | epoll fd 事件回调基类（`deal_event/deal_error/deal_close/get_fd/set_event`）|
| `wait_poll_one / wait_poll_multi` | 单/多事件 epoll 封装 |
| `event_wake` | eventfd 封装（信号量/计数器两模式）|
| `eventfd` | Linux 内核事件通知 fd（`event_wake` 底层）|
| `do_work / need_work` | simple_thread 虚函数（必 override / 默认 FALSE）|
| `to_stop() / join()` | 显式停止线程；`join()` 自动先 to_stop。析构行为分两类：`timer_thread` **不自动停**（必须显式调）；`mthread`/`simple_thread` **自动** to_stop+join |
| `g_signal_stopctl` | 全局信号停止标志（`install_signal_hand` 设置 SIGTERM/SIGQUIT 处理）|

详见 [线程.md](../使用范式/线程.md)。

## 8. 哈希与数据结构

| 术语 | 含义 |
|------|------|
| `hash_str` | 变长字符串哈希函数（`\0` 结尾，~32 字节）|
| `hash_fm8<N>` | 定长键哈希（N 是 8 的倍数 ≤64）|
| `hash_fm4<N>` | 定长键哈希（4 字节对齐，N%8==0 实际 4 字节步进）|
| `hashmap_fixed<K,V,HASH>` | 固定容量键值哈希表（key→val 值直接入册，key/val 须平凡可复制；**支持共享内存挂接**，可删除，支持 begin/end 只读遍历）|
| `vec_fixed<T>` | 定长受控数据格数组（每格 mem_rw_state：原子协议、只读迭代器、崩溃恢复、**删顶位号复用**；单线程接口 + `_mth` 多线程接口）|
| `vec_expand<T,ALLOC>` | 动态扩容受控数据格数组（**只扩不缩、扩容搬迁换块**；单线程接口 + `_mth` 组持操作锁；空洞由 insert 复用、扩容边界兜底不白扩；内存经 ALLOC 供给器）|
| `mem_rw_state<T>` | 单格数据的并发归属权（写/读/删/崩溃恢复场景，60 位版本号单调；单线程 + `_mth` 双组接口，数据项按是否进共享内存区分要求）|
| `ring_window<N,K,V,CMP>` | 有序环形窗口（**从大到小**，N 必须 2 的幂）|
| `ring_range_buf` | 多窗口二级索引（只增不减）|

详见 [哈希与数据结构.md](../使用范式/哈希与数据结构.md)。

## 9. 心跳与重连

| 术语 | 含义 |
|------|------|
| `heart_manage` | 心跳超时检测：`check_timeout` = `now - last_heart >= interval*3`（3 倍间隔无任何链路活动；无 msg_count 机制）|
| `heart.on_msg()` | **在 `deal_recv` 内被注释**——必须业务在 `deal_msg` 回调里手动调 `on_com_msg()`/`on_heart_msg()`；与 on_heart 等价，原子刷新 last_heart |
| `heart.on_heart()` | 收到心跳应答时调（刷新 last_heart，与 on_msg 等价）|
| `heart.check_send()` | 距 last_send ≥ interval 返回 true，发送心跳 |
| `reconnect_ctl` | 断线重连控制（`max_reconnect=0`=无限；首连重试也纳入计数与上限门）|
| `set_connected / set_disconnected` | 前者无条件置 m_happen_connected=1 并清零计数；后者无条件记录 m_disconnect_time |
| `m_happen_connected` | 曾成功连接过标志——==0 时 check_reconnect 走首连路径（递增计数、无间隔节流）|
| `m_disconnect_time` | 上次断线/上次重连时间（==0 时不等间隔立即触发）|

详见 [网络.md §6/§7](../使用范式/网络.md#6-heart_manage-心跳)。

## 10. 内存与对齐

| 术语 | 含义 |
|------|------|
| `CACHE_ALIGN_SIZE` | 64 字节缓存行对齐（所有热路径结构体用 `alignas(64)` 防伪共享）|
| `SIMD_ALIGN_SIZE` | x86_64=32B / ARM=16B SIMD 对齐 |
| `ALIGN_UP / ALIGN_OFF / IS_ALIGN` | 对齐工具宏 |
| `CPU_PAUSE` | 自旋优化提示（x86 `pause`，aarch64 `yield`，riscv64 `nop`）|
| `likely() / unlikely()` | 分支预测提示宏 |
| `FORCE_INLINE` | 强制内联（`__attribute__((always_inline))` 等）|
| `POD` | "Plain Old Data"——无虚函数/无复杂构造析构的类型（lbcommon 三池 + 定长队列的硬性约束）|
| `offsetof` | 编译期偏移宏（`data2it`/`pos2blk` 反算地址的根因——见 [内存池.md §5](../使用范式/内存池.md#5-pod-限制强制)）|
| `str_copy_format / str_format` | `comm_utils` 字符串复制/格式化（高性能版：截断时写满 `dst_size` 字节，**不保证 NUL 终止**）|
| `str_copy_safe / str_format_safe` | `comm_utils` 安全版（**保证 NUL 终止**：最多写 `dst_size-1` 字符；`str_copy_safe` 需显式传 `src_size`）|

详见 `comm_sys.h` + [内存池.md §5](../使用范式/内存池.md#5-pod-限制强制)。

## 11. 返回值约定

队列占位和读取得到正的位置号，满或空返回 0。内存池 `take` 返回非负槽位号（含 0），失败返回负值。`init` 和哈希表的 `find` 通常以 0 表示成功。见 [返回值速查](./00-AI-QUICKSTART.md#4-契约三元式速查)。

`connect_ch`（`tcp_ch` 与 `aio_tcp` 一致）为三态 `1=同步成功 / 0=异步进行中 / <0=失败`；同步成功与异步完成均回调 `deal_ch_connect`，同步失败（`<0`）**无任何回调**（调用方按返回值清理）。

## 12. 跨仓库与记忆

| 术语 | 含义 |
|------|------|
| `committed docs` | 跨仓库 AI 接入的唯一可靠通道——业务项目 `add_subdirectory` 时自动带入 |
| 头文件注释 | 内在契约（判定顺序/状态机/生命周期）的第一权威——打开源码即见 |
| 使用方记忆池 | 业务项目会话自带的记忆（按会话启动目录分池）。common 的交界教训写在使用方池并标注作用面；common 仓自身不建工程记忆 |
| 契约回流 | 使用方发现 common 文档/注释与代码不符 → 回报 common 仓修 docs（源代码只读，见 QUICKSTART §8 契约），不只留使用方池 |

详见 [00-AI-QUICKSTART §8 知识接入契约](./00-AI-QUICKSTART.md#8-知识接入契约业务项目-ai-必读)。

## 13. 下一步

- 选哪个组件：[04-decision-trees.md](./04-decision-trees.md)
- 怎么拼：[05-business-recipes.md](./05-business-recipes.md)
- 坑点：[06-pitfalls-index.md](./06-pitfalls-index.md)
- 不支持：[07-limitations.md](./07-limitations.md)
