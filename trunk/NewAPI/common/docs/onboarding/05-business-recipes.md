---
purpose: BUSINESS-RECIPES
audience: AI agents and humans implementing cross-group assembly patterns
source-of-truth: yes (for the 3 templates; deep rationale in 架构范式.md + 各使用范式)
last-reviewed: 2026-11-30
---

# Business Recipes：3 个跨组组装示例

> 把 lbcommon 多个组件拼成完整业务系统的最小骨架。每个模板可直接抄到业务项目里改业务逻辑。
> 详细原理见 [架构范式.md](../架构范式.md) 与各 [使用范式/*.md](../使用范式/)。

## 1. 网络服务器组装（mthread + aio_tcp + que_seq_buf）

**场景**：高并发 TCP 服务器，epoll 多事件驱动，业务消息跨线程分发。

### 1.1 架构图

```
业务客户端 ──TCP──> [tcp_listen_ch] → accept → [aio_tcp:rx]
                                              │
                                              ├─ deal_msg ──> [业务处理]
                                              │
                                       [recv thread = mthread]
                                              │
                                    ┌─────────┴─────────┐
                                    │                   │
                          delive_ch_event       que_seq_buf
                          (投递业务事件)         (大消息跨线程)
                                    ↓                   ↓
                              [业务线程池]         [消费线程]
```

### 1.2 模板代码（业务事件模式）

```cpp
#include <aio_tcp.h>
#include <mthread.h>
#include <cstdio>
#include <cstring>
#include <thread_comm.h>

using namespace lb_common;

// 每条连接持有一个回调对象，生命周期覆盖接收和所有已投递事件。
class srv_recv_cb : public ch_recv_cb<tcp_buf_ch>, public event_op {
  tcp_buf_ch &ch;
public:
  explicit srv_recv_cb(tcp_buf_ch &channel) : ch(channel) {}

  int32 deal_msg(tcp_buf_ch *pch, aio_msg &msg) override {
    pch->on_com_msg();
    // 本例按本次收到的字节数应答；带消息边界的业务先拆包。
    int32 bytes = msg.msglen;
    int32 rc = pch->delive_recv_event(this, &bytes, sizeof(bytes), 1);
    if (rc < 0) pch->close_ch(rc);
    return bytes;
  }

  void deal(char *data) override {
    int32 bytes;
    std::memcpy(&bytes, data, sizeof(bytes));
    char reply[64];
    int len = std::snprintf(reply, sizeof(reply), "ack:%d\n", bytes);
    int32 sent = ch.send_msg(reply, len);
    if (sent != len) ch.close_ch(sent < 0 ? sent : LBERR_OBJ_IS_FULL);
    ch.end_recv_event(1);  // 归还投递时借的连接引用
  }
};
```

### 1.3 关键约束

- **必须**手动 `on_com_msg()` / `on_heart_msg()`（[网络.md §6](../使用范式/网络.md#6-heart_manage-心跳)）
- **必须**配对 `delive_ch_event(needadd=1)` ↔ `end_ch_event(1)`
- **必须**在 `deal_ch_closed` 才 `delete pch`（不是 `deal_ch_closing`）
- 监听端的 `deal_listen_accept` 返回 `int32`。在回调里用有效的消息和通道回调调用 `accept_ch`；接管 fd 后调用 `start_ch(&recv)`。接管后由通道负责关闭，接收注册失败也应通过 `close_ch` 清理

### 1.4 发送串行化（event_op 投递）

**铁律**：`send_msg` 非线程安全。多线程发送必须封成 `event_op` 投到 recv thread：

```cpp
#include <aio_tcp.h>
using namespace lb_common;

// op 的生命周期覆盖事件执行；处理函数末尾调用 ch.end_recv_event(1)。
int32 post_reply(tcp_buf_ch &ch, event_op &op, int32 bytes) {
  return ch.delive_recv_event(&op, &bytes, sizeof(bytes), 1);
}
```

或用发送线程 + 私有队列（[网络.md §发送模式](../使用范式/网络.md#发送模式与线程安全) §模式 2）。

### 1.5 延伸阅读

- 详细：[架构范式.md §范式 1](../架构范式.md#范式-1网络服务器组装mthread--aio_tcp--que_seq_buf)
- 缓存策略：[网络.md §1](../使用范式/网络.md#12-异步框架层--3-缓存策略)
- 引用计数：[网络.md §5](../使用范式/网络.md#5-tcp_ch-引用计数state_machineh-的-src_stat_ref)

---

## 2. 跨进程共享组装（shmem_pool + que_ccw_buf 或 que_ccw_fixed）

**场景**：进程间共享内存通信，**单进程写 + 多进程读**（如行情分发、主备共享状态）。

### 2.1 架构图

```
                  ┌──────────────────────────────────┐
                  │       共享内存 (SHM)              │
                  │   shm_block_pool + que_ccw_buf  │
                  └──────────────────────────────────┘
                       ↑ 写              ↓ 读
                  ┌─────────┐       ┌─────────────┐
                  │ 写进程  │       │ 多个读进程   │
                  │(创建者) │       │(打开者)      │
                  └─────────┘       └─────────────┘
```

### 2.2 写进程（创建者）

```cpp
shm_block_pool pool;
int32 rc = pool.init("/messages", 2 * 1024 * 1024, 4096, 8, true);
if (rc < 0) return rc;
char *mem = nullptr;
shm_data_addr addr;
rc = pool.take_smblock(mem, addr); // 固定 128 字节，消息结构必须为 POD
if (rc < 0) return rc;
// 将消息写入 mem，通过已初始化的队列传递 addr。
// 确认所有读者不再使用后，由写进程 pool.release_smblock(addr)。
```

### 2.3 读进程（打开者）

```cpp
shm_block_pool pool;
int32 rc = pool.init("/messages", 2 * 1024 * 1024, 4096, 8, false);
if (rc < 0) return rc;
// 从队列取得与写端一致的 shm_data_addr addr。
const char *mem = pool.addr2smblock(addr);
// 检查 mem 非空，再按双方约定的 POD 消息布局读取。
pool.close(); // 只解除本进程映射，不修改分配记录。
```

### 2.4 关键约束

- **写进程**：池 `is_writer=true`、队列挂接 `proc_flag=1`；读进程：池 `is_writer=false`、队列 `proc_flag=2`
- 读进程**只能**调 `addr2page/addr2smblock` 只读访问；申请归还接口仅写端可用，读端调用返回错误
- 所有进程必须用**同一份 lbcommon 头文件**编译（`shm_data_addr` 字段 ABI 一致）
- 启动顺序：创建者先 `init` 完成；队列按其自身规则等 mask，池挂接时检查区域已初始化
- ccw 系崩溃恢复**丢数据**：写进程重启（`proc_flag=1`）收拾写侧，卡住的提交链段（已填未发布）作废（业务须容忍）

### 2.5 延伸阅读

- 详细：[架构范式.md §范式 2](../架构范式.md#范式-2跨进程共享组装shmem_pool--que_ccw_buf)
- 共享内存语义：[内存池.md §5](../使用范式/内存池.md#4-shmem_pool-共享内存语义)
- 队列跨进程语义与崩溃恢复：[队列.md §4](../使用范式/队列.md#4-跨进程队列语义ccw-系)
- 读进程操作边界：[内存池.md §4.4](../使用范式/内存池.md#44-读进程操作边界重要)

---

## 3. 重连心跳组装（aio_tcp + heart_manage + reconnect_ctl + timer_thread）

**场景**：维持长连接活性（行情订阅、交易前置、推送通道）。定时器线程查心跳/重连，接收线程处理连接事件。

### 3.1 架构图

```
[timer_thread]
  ├─ check_reconnect (1Hz)   ──┐
  ├─ check_heart_send (1Hz)   │
  └─ check_heart_timeout      │
                              ↓
                    (投递 LINK_CONNECT / LINK_CLOSE)
                              ↓
[mthread 接收线程]
  ├─ deal_connect_ch ───> start_ch + login
  ├─ deal_close_ch   ───> set_disconnected
  ├─ deal_msg
  │   ├─ 心跳应答 → on_heart_msg
  │   └─ 业务消息 → on_com_msg
  └─ send heartbeat (check_heart_send)
```

### 3.2 模板代码

```cpp
#include <aio_tcp.h>
#include <heart_manage.h>
#include <reconnect_ctl.h>
#include <time_thread.h>
#include <mthread.h>

using namespace lb_common;

// 定时器把长期存活的业务事件投给接收线程，投递失败由调用方处理。
bool post_link_event(mthread &recv, event_op &action) {
  event_info *slot = nullptr;
  int64 pos = 0;
  if (!recv.get_event(slot, pos)) return false;
  slot->op = &action;
  recv.cmt_event(pos);
  return true;
}
```

业务维护连接中、已连接和待重连状态，避免重复投递。未连接时用 `check_reconnect(interval)` 判断是否该投递连接事件。事件在接收线程调用 `connect_ch` 并传入有效的消息和通道回调；成功回调 `deal_ch_connect` 中调用 `set_connected()`、`start_ch(&recv)` 并发起登录。若调用直接返回负值，调用方处理失败。已连接时才检查 `check_heart_send()` 和 `check_heart_timeout()`，将发送心跳或关闭动作投给同一线程。

### 3.3 关键约束

- **业务消息必须在 deal_msg 手动调** `on_com_msg()`（[网络.md §6](../使用范式/网络.md#6-heart_manage-心跳)）
- **首连重试**：`m_happen_connected==0` 时 `check_reconnect` 递增计数返回 true（无间隔节流）——首连与断线重连同受 `max_reconnect` 上限门约束（需无限首连重试：`max_reconnect=0` 或周期 `reset_reconnect_count()`）
- **`set_disconnected` 在 `deal_ch_closed` 调**（不是 `deal_ch_closing`）
- **不在定时器线程直接调** `connect_ch`/`close_ch`——会与接收线程 `deal_msg` 竞争 ch 状态
- 心跳保活：`on_msg`/`on_heart` 等价（都原子刷新 `last_heart`）；超时 = 3×interval 无任何链路活动

### 3.4 生命周期

```
启动顺序：mthread_pool.run() → timer_thread.run()
关闭顺序：timer_thread.to_stop()+join() →
          mthread.to_stop()+join() → delete ch
```

### 3.5 延伸阅读

- 详细：[架构范式.md §范式 3](../架构范式.md#范式-3重连心跳组装reconnect_ctl--heart_manage--aio_tcp)
- 心跳：[网络.md §6](../使用范式/网络.md#6-heart_manage-心跳)
- 重连：[网络.md §7](../使用范式/网络.md#7-reconnect_ctl-重连)
- 定时器：[线程.md §5](../使用范式/线程.md#5-timer_thread--timer_order_list-定时器)

---

## 4. 不属于"跨组组装"但常用的组合

### 4.1 多线程任务池（mthread_pool）

```cpp
#include <mthread.h>
using namespace lb_common;

// 调用方已完成 pool.init(...) 和 pool.run()，处理器保持有效直到事件消费。
bool post_task(mthread_pool &pool, event_op &op) {
  mthread *th = nullptr;
  pool.assign_thread(th, -1);
  event_info *ev = nullptr;
  int64 pos = 0;
  if (!th || !th->is_running() || !th->get_event(ev, pos)) return false;
  ev->op = &op;
  th->cmt_event(pos);
  return true;
}
```

### 4.2 进程级优雅退出

```cpp
#include <thread_comm.h>
using namespace lb_common;

int main() {
  install_signal_hand();    // SIGTERM/SIGQUIT → g_signal_stopctl
  // 所有线程循环查 g_signal_stopctl 自动退出
  // ...
  return 0;
}
```

## 5. 下一步

- 选哪个组件：[04-decision-trees.md](./04-decision-trees.md)
- 坑点：[06-pitfalls-index.md](./06-pitfalls-index.md)
- 不支持项：[07-limitations.md](./07-limitations.md)
- 仓库导航：[../README.md](../README.md)
