---
purpose: PITFALLS-INDEX
audience: AI agents and humans encountering bugs or unusual behavior
source-of-truth: yes (single-page index; deep details in 使用范式/*.md "避坑" sections)
last-reviewed: 2026-11-30
---

# Pitfalls Index：跨模块坑点单页索引

> lbcommon 6 个组都有各自"避坑"节，本文件把它们合并成**单页索引**——按"症状"或"业务场景"分组。
> 完整原理链接到对应 [使用范式/*.md](../使用范式/) 章节。

## 1. 网络/AIO 坑点

| # | 症状 / 触发场景 | 原因 | 正确做法 | 详见 |
|---|----------------|------|----------|------|
| N1 | 多线程 send 后对端收到乱序废包 | `send_msg` 非线程安全，字节流交错 | 4 种串行化模式（推荐事件投递）| [网络.md §发送模式](../使用范式/网络.md#发送模式与线程安全) |
| N2 | `deal_ch_closed` 不触发，对象永不释放 | `delive_ch_event(needadd=1)` 未配 `end_ch_event(1)` | 严格 1:1 配对 | [网络.md §5](../使用范式/网络.md#5-tcp_ch-引用计数state_machineh-的-src_stat_ref) |
| N3 | 连接断了但应用不释放对象 | 在 `deal_ch_closing` 释放了 | **必须**在 `deal_ch_closed`（引用归零）才释放 | 同上 |
| N4 | 心跳超时误判（业务正常但被踢） | `deal_recv` 内 `heart.on_msg()` 被注释，业务没手动调 `on_com_msg()` | `deal_msg` 回调里手动 `on_com_msg()` | [网络.md §6](../使用范式/网络.md#6-heart_manage-心跳) |
| N5 | 异步连接失败但收不到回调 | 异步失败不走 `deal_ch_closing`，走 `deal_after_closed` → `deal_ch_closed` | `deal_ch_closed` 必须能处理"连接失败" errcode | [网络.md §2/§9](../使用范式/网络.md#9-避坑) |
| N6 | 响应发不出去 / 关联不到原连接 | 用了 `aio_recv_que` 但消息中没有携带回复所需的连接身份 | 改用 `aio_recv_buf` 或 `aio_recv_pool` | [网络.md §1.2](../使用范式/网络.md#12-异步框架层--3-缓存策略) |
| N7 | 缓存泄漏 | `dispatch_zero_copy=1` 但没调 `dispatch_deal_end` | 零拷贝分发后必须调 | [网络.md §4](../使用范式/网络.md#4-3-种缓存策略--dispatch_zero_copy) |
| N8 | `connect_ch` 返回值混淆 | 三态 `1=同步成功/0=异步进行中/<0=失败`（`tcp_ch` 与 `aio_tcp` 一致，未归一化）| `ret==1` 直接用；`ret==0` 等回调；`ret<0` **无回调**须自行清理 | [网络.md §2](../使用范式/网络.md#2-aio_tcp-完整生命周期) |
| N9 | 首连反复失败后不再重试 | 首连重试也递增 `m_reconnect_count` 并受 `max_reconnect` 上限门约束 | 需无限首连重试：`max_reconnect=0` 或周期 `reset_reconnect_count()` | [网络.md §7](../使用范式/网络.md#7-reconnect_ctl-重连) |
| N10 | 以为心跳有 `msg_count` 计数机制 | 旧版机制已移除——现 `on_msg`/`on_heart` 等价，都原子刷新 `last_heart` | 超时判定 = 3×interval 无任何链路活动；业务保活须在 `deal_msg` 手动调 `on_com_msg()` | [网络.md §6](../使用范式/网络.md#6-heart_manage-心跳) |

## 2. 队列坑点

| # | 症状 / 触发场景 | 原因 | 正确做法 | 详见 |
|---|----------------|------|----------|------|
| Q1 | 申请项数与实际容量不同 | 队列将容量向上取到 2 的幂 | 如 `init(1023)` 的定长队列容量为 1024 | [队列.md §5.1](../使用范式/队列.md#51-2-的幂--mask所有队列通用) |
| Q2 | 读出来的数据错位 / 长度不对 | `que_seq_buf` 不存单条数据长度 | 读者必须自备长度编解码；或用 `que_ccw_buf::read_cmt()`（无参版读 head 的 `mem_len`）| [队列.md §1/§3.2](../使用范式/队列.md#1-命名约定选型前提) |
| Q3 | 队列假满 / 卡死 | `write_get` 后忘了 `write_cmt` | 严格 `write_get → write_cmt` 配对 | [队列.md §8.4](../使用范式/队列.md#8-避坑) |
| Q4 | 假满（读侧）| `read_get` 后忘了 `read_cmt` | `read_cmt(len)` 提交对应长度 | 同上 |
| Q5 | 多线程下数据损坏 | 用了无后缀接口（如 `write_get`）| 多线程并发**只能**用 `_mth` 后缀接口（`write_get_mth`/`write_cmt_mth`）| [队列.md §6](../使用范式/队列.md#6-线程安全边界) |
| Q6 | CPU 飙高 / 上下文切换抖动 | `write_cmt_mth`/`pop_mth` 内层 `QUE_LOOP_BUSY_COUNT`(30000) 忙等 | 设计取舍；高并发考虑业务降速 | [队列.md §8.5](../使用范式/队列.md#8-避坑) |
| Q7 | 误判定长队列已满 | 混淆容量和掩码 | `mask = 容量 - 1`，空队列初始化为 1024 项时可写满 1024 项 | [队列.md §5.3](../使用范式/队列.md#53-满判定) |
| Q8 | 写进程崩溃后队列在填段数据丢 | ccw 系写进程重启（`proc_flag=1`）收拾写侧：卡住的提交链段（已填未发布）作废 | 业务须容忍；写侧限单进程，写线程异常终止会卡提交链直至写进程重启 | [队列.md §4](../使用范式/队列.md#4-跨进程队列语义ccw-系) |
| Q9 | 重置位置或 `close` 后数据错乱 | 在还有读写活动时调 | 必须无任何读写时调 | [队列.md §8.8](../使用范式/队列.md#8-避坑) |

## 3. 锁与同步坑点

| # | 症状 / 触发场景 | 原因 | 正确做法 | 详见 |
|---|----------------|------|----------|------|
| L1 | 自旋锁卡死 | `atomic_lock` 同线程二次 lock | `atomic_lock` **不支持递归**——单进单出 | [锁与同步.md §2](../使用范式/锁与同步.md#2-mlock6-种锁选型矩阵--raii-守卫) |
| L2 | `cas_weak` 死循环 / 错过更新 | 弱 CAS 可能"值相等也返回 false" | 弱 CAS **必须**包在循环里且有退出条件 | [锁与同步.md §1.3](../使用范式/锁与同步.md#13-强-cas-vs-弱-cas关键选型) |
| L3 | 自旋锁持锁期间 IO/系统调用 → CPU 100% | `atomic_lock`/`atomic_rwlock`/`spin_state_lock` 满自旋 | 临界区必须**极短**；长临界区用 `cmutex`/`rwlock` | [锁与同步.md §7.6](../使用范式/锁与同步.md#7-避坑) |
| L4 | 多锁死锁 | 加锁顺序不一致 | 全局统一加锁顺序（源码不强制）| [锁与同步.md §7.4](../使用范式/锁与同步.md#7-避坑) |
| L5 | 读者延迟大 | `atomic_rwlock` **写优先**（写等待阻塞新读）；`rwlock` 反向——读者优先，写者可能饥饿 | 设计取舍；按读写比选型 | [锁与同步.md §2](../使用范式/锁与同步.md#2-mlock6-种锁选型矩阵--raii-守卫) |
| L6 | 跨进程锁崩溃后不可用 | `cmutex_proc` robust 仅在 `_POSIX_THREAD_ROBUST_MUTEXES` 定义时生效 | 必须检查 lock 返回码；`EOWNERDEAD` 调 `pthread_mutex_consistent` | [锁与同步.md §2/§7.7](../使用范式/锁与同步.md#7-避坑) |
| L7 | 数据竞争（原子 ≠ 线程安全）| 单变量原子，多变量组合仍需锁/屏障 | 写端 `atomic_write_fence` + 读端 `atomic_read_fence` 必须配对 | [锁与同步.md §1/§7.1](../使用范式/锁与同步.md#7-避坑) |
| L8 | 多进程 `eventfd` 用错模式 | 信号量模式 vs 计数器模式 | 信号量 `init(1)`：逐项唤醒；计数器 `init(0)`：单次通知 | [锁与同步.md §5](../使用范式/锁与同步.md#5-wait_wakeeventfd-封装event_wake) |
| L9 | `wait_poll_multi::remove_wake` 期间收到 fd 事件 | 延迟删除 | 子类需容忍"已标记删除但仍收事件" | [锁与同步.md §4.3](../使用范式/锁与同步.md#43-wait_poll_multi多事件) |

## 4. 内存池坑点

| # | 症状 / 触发场景 | 原因 | 正确做法 | 详见 |
|---|----------------|------|----------|------|
| P1 | 偏移错位 / 段错误 | T 有 vtable / 复杂构造析构 | T **必须** POD（无虚函数 / 无复杂构造析构）| [内存池.md §5](../使用范式/内存池.md#5-pod-限制强制) |
| P2 | 空闲槽位号重复 | 同一位置归还两次 | 单线程用 `release(pos)`，多线程用 `release_mth(pos)`；每个位置只归还一次 | [内存池.md §3.2](../使用范式/内存池.md#32-重复释放检查关键避坑) |
| P3 | 调用 `get/take` 后读 `o_block` 段错误 | 失败时 `o_block` 未设或为 NULL | 必查返回值 `ret<0`；不可读 `o_block` | [内存池.md §8](../使用范式/内存池.md#8-错误码与失败语义) |
| P4 | `init` 不生效（静默返回 0）| `pool_fixed`/`pool_expand`/哈希表 重复 init 静默成功 | **必须**先 `close()` 才能真正重置 | [内存池.md §8](../使用范式/内存池.md#8-错误码与失败语义) |
| P5 | 共享内存链表被破坏 | 读进程绕过池接口，直接修改分配记录| 读进程**只**能 `addr2page/addr2smblock` 只读访问 | [内存池.md §4.4](../使用范式/内存池.md#44-读进程操作边界重要) |
| P6 | 跨进程寻址错乱 | 不同进程用了不同版本 lbcommon 头文件 | 所有进程用**同一份**头文件（`shm_data_addr` ABI 敏感）| [内存池.md §4.3](../使用范式/内存池.md#43-四级寻址-shm_data_addr) |

## 5. 线程/定时器坑点

| # | 症状 / 触发场景 | 原因 | 正确做法 | 详见 |
|---|----------------|------|----------|------|
| T1 | pthread 句柄泄漏 / UAF | 析构未自动停线程 | **必须**显式 `to_stop()` + `join()`（pool 用 `destroy()`）| [线程.md §6](../使用范式/线程.md#6-生命周期统一) |
| T2 | 事件队列卡死 | `get_event` 后忘 `cmt_event` / `deal_queue` 忘 `read_cmt` | 严格配对 | [线程.md §8.3](../使用范式/线程.md#8-避坑) |
| T3 | `simple_thread` 两种模式互调 | `busyround==0` vs `>0` | 两者互斥；等待触发下 `loopround<10` 抬到 10 | [线程.md §8.6](../使用范式/线程.md#8-避坑) |
| T4 | CPU 100% / 不休眠 | `mthread` 用纯忙轮询（`waitms<=0 && eventq_size>=32`）| 省 CPU 必须 `waitms>0` | [线程.md §3.4](../使用范式/线程.md#34-模式判定_f_mthread_func) |
| T5 | 定时不准确 | 最小 10us 粒度 + timerfd 调度 | 10us 软上限；上千定时器考虑分层时间轮 | [线程.md §8.4-§8.5](../使用范式/线程.md#8-避坑) |
| T6 | 绑核失败 | `init_set_cpu` 同时设 SCHED_RR 最高优先级 | 需 root / CAP_SYS_NICE | [线程.md §8.8](../使用范式/线程.md#8-避坑) |
| T7 | 投递事件到错误的线程 | `assign_thread` fallback 到 `ths[0]`（无 running 时）| 投递前 `is_running()` 自查 | [线程.md §8.9](../使用范式/线程.md#8-避坑) |
| T8 | SIGTERM 不能优雅退出 | 没调 `install_signal_hand` | 主线程早调 `install_signal_hand()` | [线程.md §6](../使用范式/线程.md#6-生命周期统一) |
| T9 | `event_info.buf[48]` / `time_event_info.buf[48]` 字段传非 POD | memcpy 传递 | buf 必须 POD | [线程.md §7](../使用范式/线程.md#7-回调基类meventh) |

## 6. 哈希/数据结构坑点

| # | 症状 / 触发场景 | 原因 | 正确做法 | 详见 |
|---|----------------|------|----------|------|
| H1 | 遍历时错过新插入的键 | 哈希表提供弱一致只读迭代 | 用 begin/end 遍历，遵守该表的并发与扩容约定 | [哈希与数据结构.md §8](../使用范式/哈希与数据结构.md#8-迭代遍历) |
| H2 | `hashmap_fixed` 重复 key / 竞态 | `insert`（无锁，同线程）与 `insert_mth`（加锁）混用 | 同线程只 `insert`，多线程只 `insert_mth`，**不要混用** | [哈希与数据结构.md §4.1](../使用范式/哈希与数据结构.md#41-hashmap_fixed-的插入与查找) |
| H3 | `vec_fixed` 报 `LBERR_OBJ_IS_FULL` | 容量固定，`push_back`/`push_back_mth`、`insert`/`insert_mth` 位号用尽 | 删非顶位的空洞用 `insert`/`insert_mth` 复用、删最高位自动回收位号；满则换更大容量重建 | [哈希与数据结构.md §10](../使用范式/哈希与数据结构.md#10-避坑) |
| H4 | `ring_window<N,...>` 编译失败 | N 不是 2 的幂 | N **必须** 2 的幂（`static_assert` 强制）| [哈希与数据结构.md §7](../使用范式/哈希与数据结构.md#7-ring_window-有序窗口) |
| H7 | 哈希表存大对象 | value 拷贝开销 | value 尽量小；大的或非 POD 存指针 | [哈希与数据结构.md §10.6](../使用范式/哈希与数据结构.md#10-避坑) |
| H9 | `find()`（无锁版）崩溃或脏读 | 违反无锁读契约：扩容触发（旧目录页被归还）或并发 erase/update | 无锁版仅限同线程或"并发 insert_mth 且容量预留扩容永不触发"；有删除/改值流量一律 `find_mth` | [哈希与数据结构.md §4.2](../使用范式/哈希与数据结构.md#42-hashmap_expand同套接口分组findgetinsertupdateerase--单线程_mth) |
| H10 | `vec_fixed` 位号"重复"了 | 删最高位槽后最大索引回退，`push_back`/`push_back_mth` 复用该位号（**有意语义**）| 位号全局唯一需自行记账；重发位号上新数据版本必大于旧（read_ver_mth 单调）| [哈希与数据结构.md §10.10](../使用范式/哈希与数据结构.md#10-避坑) |
| H11 | 并发路径调 `vec_fixed` 单线程组接口数据竞争 | 单线程组（read/read_ver/get/write/remove/push_back/insert，普通访问）与 `_mth` 组（原子协议）是**两种场景**；原 set/reset 已并名为 write/remove | 同线程用单线程组；多线程/跨进程用 read_mth/read_ver_mth/write_mth/remove_mth/push_back_mth/insert_mth | [哈希与数据结构.md §4.4](../使用范式/哈希与数据结构.md#44-vec_fixed单线程接口无后缀vs-多线程接口_mth-后缀两种场景不可混用) |
| H12 | 共享内存读者实例误用单线程组接口 | 读者挂接不写共享内存一个字节（`get` 零拷贝直写会破坏不变量；直拷 `read` 在写进程并发写下会撕裂）；读者身份由调用方遵守，接口不逐次验证 | 读者取数走 `read_mth`/`read_ver_mth`/`rd_iterator`；写由写者进程做；运行前用 `is_inited()` 判定 | [哈希与数据结构.md §10.12](../使用范式/哈希与数据结构.md#10-避坑) |

## 7. 通用坑点

| # | 症状 / 触发场景 | 原因 | 正确做法 | 详见 |
|---|----------------|------|----------|------|
| G1 | 运行时出现 `Illegal instruction` | 程序使用了部署 CPU 不支持的指令 | 核对库和业务代码的编译参数，并检查部署 CPU 是否支持 POPCNT | [02 §5](./02-integration-guide.md#5-编译选项对齐) |
| G2 | undefined reference to pthread_create | 链 lib 时丢 pthread | 不要绕过 `target_link_libraries(lbcommon)` 直接链 `.a` | [02 §9](./02-integration-guide.md#9-故障排查) |
| G3 | `fatal error: aio_tcp.h: No such file` | include 路径未传 | 检查 `target_link_libraries(... lbcommon)` | 同上 |
| G4 | 异常中断 / 程序崩溃 | lbcommon **不支持异常** | 业务代码不要 `throw` | [07-limitations §2](./07-limitations.md#2-异常) |
| G5 | IPv6 不可用 | IPv6 已定义但未实现 | 用 IPv4 | [07-limitations §1](./07-limitations.md#11-ipv6) |
| G6 | 跨进程 ABI 不一致 | 不同进程用了不同 lbcommon 头文件 | 所有进程用**同一份**头文件 | [02 §4.3](./02-integration-guide.md#43-abi-约束共享内存场景) |
| G7 | 多个业务模块都 link lbcommon 但状态错乱 | 静态库多份副本 | 默认 OK（每个可执行文件自带）；改 SHARED 时注意版本一致 | [02 §4](./02-integration-guide.md#4-链接与-abi-注意) |

## 8. 紧急排错流程

```
1. 看返回码（按 00-AI-QUICKSTART §5 定位范围）
2. perror_lb(o_errmsg, ret) 查人类可读消息
3. 在本文件按症状搜关键字
4. 查对应 使用范式/*.md 的"避坑"小节
5. 仍不解 → 直接读 include/*.h 头文件 + 对应 .cpp 实现
```

## 9. 下一步

- 不支持项：[07-limitations.md](./07-limitations.md)
- 决策树：[04-decision-trees.md](./04-decision-trees.md)
- 仓库导航：[../README.md](../README.md)
