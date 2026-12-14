---
purpose: AI-QUICKSTART
audience: AI agents developing business code on lbcommon
source-of-truth: yes (for entry decisions and iron rules only; API details in 使用范式/*.md)
last-reviewed: 2026-11-30
---

# lbcommon AI 入口（30 秒读完）

> 你是 AI，正在为基于 `lbcommon` 的业务项目编写代码。本文件是你**进入项目后第一份必读**。
> 严格按本文件的路由表与铁律行动。**违反铁律 = 数据损坏或对象永不释放**。

## 1. 必读清单（按顺序）

| # | 文件 | 用途 | 期望耗时 |
|---|------|------|----------|
| 1 | [01-getting-started.md](./01-getting-started.md) | TCP 回显客户端与配套服务端，从 clone 到跑通 | 5 min |
| 2 | [02-integration-guide.md](./02-integration-guide.md) | CMake `add_subdirectory(./common)`、链接标志、命名空间 | 3 min |
| 3 | [03-glossary.md](./03-glossary.md) | 必须知道的术语（src_stat_ref、swr/mth/proc/spw、_buf/_fixed 等）| 5 min |
| 4 | [04-decision-trees.md](./04-decision-trees.md) | 选哪个组件（队列/锁/内存池/线程/网络）| 按需 |
| 5 | [07-limitations.md](./07-limitations.md) | **不要尝试这些事**（不支持的清单）| 3 min |

读完 1-3 + 5 即可动手；4 与 06 在选型/排错时按需查。

## 2. 路由表（按业务意图直达入口）

| 业务场景 | 入口文件 | 关键类/函数 |
|----------|----------|-------------|
| 写 TCP 服务器 | [05-business-recipes.md §1](./05-business-recipes.md#1-网络服务器组装mthread--aio_tcp--que_seq_buf) | `aio_tcp` + `mthread` + `que_seq_buf` |
| TCP 客户端长连接（带心跳/重连）| [05-business-recipes.md §3](./05-business-recipes.md#3-重连心跳组装aio_tcp--heart_manage--reconnect_ctl--timer_thread) | `aio_tcp` + `heart_manage` + `reconnect_ctl` + `timer_thread` |
| 跨进程共享数据（单写多读）| [05-business-recipes.md §2](./05-business-recipes.md#2-跨进程共享组装shmem_pool--que_ccw_buf-或-que_ccw_fixed) | `shm_block_pool` + `que_ccw_buf` 或 `que_ccw_fixed` |
| 高频线程间消息 | [../使用范式/队列.md §2](../使用范式/队列.md#2-选型决策树) | `que_seq_buf` 或 `que_seq_fixed<T>` |
| 多线程任务池 | [../使用范式/线程.md §1](../使用范式/线程.md#1-选型决策树) | `mthread_pool` |
| 定时任务（周期/单次）| [../使用范式/线程.md §5](../使用范式/线程.md#5-timer_thread--timer_order_list-定时器) | `timer_thread` |
| 固定容量键值索引（启动加载）| [../使用范式/哈希与数据结构.md §2](../使用范式/哈希与数据结构.md#2-选型决策树) | `hashmap_fixed`|
| UDP 单播/组播 | [../使用范式/网络.md §1](../使用范式/网络.md#11-协议层comm_sock) | `aio_udp` |
| 进程级优雅退出 | [../使用范式/线程.md §6](../使用范式/线程.md#6-生命周期统一) | `install_signal_hand` |

## 3. 铁律（违反即数据损坏或引用泄漏）

| # | 铁律 | 违反后果 | 详见 |
|---|------|----------|------|
| 1 | `aio_tcp::send_msg` **非线程安全**；多线程并发 send 会让两条消息字节流交错拼接 | 对端收到乱序废包 | [网络.md §发送模式](../使用范式/网络.md#发送模式与线程安全) |
| 2 | `delive_ch_event(needadd=1)` 必须配 `end_ch_event(1)`；漏配 → 对象永不 `deal_after_closed` | 引用泄漏 | [网络.md §5](../使用范式/网络.md#5-tcp_ch-引用计数state_machineh-的-src_stat_ref) |
| 3 | `deal_ch_closed`（不是 `deal_ch_closing`）才释放对象资源 | use-after-free | [网络.md §5](../使用范式/网络.md#5-tcp_ch-引用计数state_machineh-的-src_stat_ref) |
| 4 | `que_seq_buf` **不存数据长度**；读者必须自备长度知识 | 后续所有消息读错位 | [队列.md §1](../使用范式/队列.md#1-命名约定选型前提) |
| 5 | `atomic_lock` **不支持递归**；同线程二次 lock = 死锁 | 永久阻塞 | [锁与同步.md §2](../使用范式/锁与同步.md#2-mlock6-种锁选型矩阵--raii-守卫) |
| 6 | `shmem_pool` **仅单进程写**；读进程只能 `addr2page/addr2smblock` 只读访问；申请、归还接口限写端 | 读端申请或归还返回状态错误 | [内存池.md §4.4](../使用范式/内存池.md#44-读进程操作边界重要) |
| 7 | 队列 `init(que_size)` 传非 2 的幂会被 `calc_power` **安全向上取整**（实际容量变大，`get_size()` 可查）；需精确容量须传 2 的幂 | 容量与预期不符（不会数据错乱）| [队列.md §5.1](../使用范式/队列.md#51-2-的幂--mask所有队列通用) |
| 8 | 所有定长队列 `<T>` 与 `pool_fixed<T>` / `pool_expand<T>` 的 T 必须 **POD**（无虚函数/无复杂构造析构；static_assert 强制）| 池不调 T 构造/析构且共享内存跨进程须同布局 | [内存池.md §5](../使用范式/内存池.md#5-pod-限制强制) |
| 9 | `aio_tcp` 的 `heart.on_msg()` **在 `deal_recv` 内被注释**——必须在 `deal_msg` 回调里**手动**调 `on_com_msg()` / `on_heart_msg()` | 心跳 3 倍超时误判 | [网络.md §6](../使用范式/网络.md#6-heart_manage-心跳) |
| 10 | `aio_tcp::connect_ch` 异步连接失败**不走** `deal_ch_closing`；直接 `deal_after_closed` → `deal_ch_closed` | 用户在 `deal_ch_closed` 必须能处理"连接失败" errcode | [网络.md §2/§9](../使用范式/网络.md#2-aio_tcp-完整生命周期) |
| 11 | `timer_thread` 析构**不自动停**线程——必须先 `to_stop()`+`join()`；`mthread`/`simple_thread` 析构**会自动** to_stop+join（阻塞至退出，勿在其工作线程内析构/delete 自身）| timer_thread：句柄泄漏 + use-after-free | [线程.md §6](../使用范式/线程.md#6-生命周期统一) |
| 12 | 弱 CAS（`*_weak`）**必须包在循环里**且有退出条件 | 死循环或错过更新 | [锁与同步.md §1.3](../使用范式/锁与同步.md#13-强-cas-vs-弱-cas关键选型) |

## 4. 契约三元式速查

不同接口对 0 的解释不同。

| 接口 | 成功 | 暂时不可用或出错 |
|------|------|------------------|
| 队列 `write_get` / `read_get` | 正的位置号 | 满或空返回 0 |
| `pool_fixed::take` | 非负槽位号，0 是有效槽位 | 池空返回 `LBERR_OBJ_IS_EMPTY` |
| `hashmap_fixed::find` | 0，值拷入输出参数 | 查无此键返回 `LBERR_OBJ_NOT_HAVE` |
| 常规 `init` | 0 | 负错误码，可用 `perror_lb` 取得说明 |

`connect_ch`（`tcp_ch` 与 `aio_tcp` 一致）另有三种返回结果：

| 返回值 | 含义 | 后续动作 |
|--------|------|----------|
| `1` | 同步连接成功 | `deal_ch_connect` 已回调；可直接 `start_ch`/收发 |
| `0` | 异步进行中 | 等回调 `deal_ch_connect`；**异步失败走 `deal_after_closed`→`deal_ch_closed`，不走 `deal_ch_closing`** |
| `< 0` | 失败 | **无任何回调**——调用方按返回值自行清理 |

> 注意：`deal_ch_connect` 仅主动 connect 触发；accept 侧不触发（`accept_ch` 返回 0 即 WORK，直接收发）。

## 5. 错误码范围速查（完整定义见 `include/comm_errno.h`）

| 范围 | 类别 | 典型码 |
|------|------|--------|
| `-1 ~ -10` | 基础（参数/属性/对象生命周期）| `LBERR_ARGV_WRONG(-1)`、`LBERR_NOT_SUPPORT(-2)`、`LBERR_MEM_ALLOC_FAIL(-3)` |
| `-11 ~ -20` | 对象状态/读写 | `LBERR_OBJ_NOT_HAVE(-13)`、`LBERR_OBJ_IS_EMPTY(-18)`、`LBERR_OBJ_IS_FULL(-19)` |
| `-21 ~ -27` | 数量/时间 | `LBERR_OBJ_NUM_LIMIT(-21)`、`LBERR_TIME_WAIT_OUT(-27)` |
| `-28 ~ -29` | 时间/共享内存 | `LBERR_TIME_TAKE_FAIL(-28)`、`LBERR_SHM_MAP_FAIL(-29)` |
| `-30 ~ -33` | 锁/引用 | `LBERR_LOCK_NOT_CONSIST(-30)`、`LBERR_LOCK_TAKE_FAIL(-32)`、`LBERR_REF_ADD_FAIL(-33)` |
| `-34 ~ -39` | 通道 | `LBERR_CH_CONNECT_FAIL(-34)`、`LBERR_CH_LINK_BROKEN(-39)` |

## 6. 不要做这些事

> **不支持**：`CHANNEL_FAMILY_IPV6`（仅定义未实现） / UDP 广播（未设 `SO_BROADCAST`，发广播地址 `EACCES`） / Windows / macOS / 异常（throw/catch） / `main()` demo（库内无 main）。
> 详见 [07-limitations.md](./07-limitations.md)。

## 7. 出错怎么办

1. 看返回码，定位范围（按 §5）
2. 调 `perror_lb(o_errmsg, ret)` 取人类可读消息
3. 查 [06-pitfalls-index.md](./06-pitfalls-index.md) 是否命中已知坑
4. 查对应 [使用范式/*.md](../使用范式/) 详解
5. 仍不解 → 直接读 `include/*.h` 头文件与对应 `.cpp` 实现

## 8. 知识接入契约（业务项目 AI 必读）

业务项目仓库（与 `common/` 同级，CMake `add_subdirectory(./common)`）中的 AI 通过相对路径访问 common 的知识：

```
../common/docs/onboarding/00-AI-QUICKSTART.md   ← 本文件
../common/docs/onboarding/01-getting-started.md
../common/docs/onboarding/03-glossary.md
../common/include/aio_tcp.h                       ← 直接读头文件获取精确接口
../common/docs/使用范式/网络.md
```

三条契约：

1. **知识闭环**：common 的全部知识（契约/避坑/设计决策）都在 committed 文档与头文件注释里，打开即得——无需、也不应依赖任何外部记忆系统。
2. **教训归属**：你在业务项目里踩的坑与修复套路，写进**你自己项目的记忆池**并标注作用面（涉及 common 哪个组件/契约），不要试图写回 common 仓。
3. **契约回流**：若发现 common 文档/头文件注释与实际代码行为不符（契约失实），这是 common 的缺陷——回报 common 仓修正文档（common 源代码只读，修正由维护者执行），不要只记在自己池里。

## 9. 配套结构

| 路径 | 内容 |
|------|------|
| `docs/onboarding/` | 本目录（AI 入口）|
| `docs/使用范式/*.md` | 6 个组级深度手册（队列/线程/内存池/网络/锁同步/哈希数据结构）|
| `docs/架构范式.md` | 3 个跨组系统组装模式（网络服务器/跨进程共享/重连心跳）|
| `docs/README.md` | 仓库导航（含场景速查 + 命名规范 + 分层）|
| `include/*.h` | 50 个头文件（header-heavy / inline 优先）|

## 10. 延伸阅读

- 选型 → [04-decision-trees.md](./04-decision-trees.md)
- 坑点 → [06-pitfalls-index.md](./06-pitfalls-index.md)
- 不支持项 → [07-limitations.md](./07-limitations.md)
- 跨组组装 → [../架构范式.md](../架构范式.md)
- 仓库导航 → [../README.md](../README.md)
