---
purpose: GETTING-STARTED
audience: AI agents and humans writing their first lbcommon program
source-of-truth: yes (for the working example only; API signatures in include/*.h)
last-reviewed: 2026-11-30
---

# Getting Started：TCP echo 客户端

> 本文件给出**最小可运行**的 lbcommon 用法：从业务项目骨架到 `aio_tcp` 客户端/服务器能发送并接收消息。
> 重点：让你看清 lbcommon 的"回调 + epoll 线程 + 缓存策略"骨架怎么拼起来。
> **这不是生产代码**——生产用 `mthread_pool` + 多连接 + 心跳，详见 [05-business-recipes.md](./05-business-recipes.md)。

## 1. 业务项目目录结构

```
projects/
├── common/         ← lbcommon（本仓库）
└── my_app/         ← 业务项目
    ├── CMakeLists.txt
    └── main.cpp
```

## 2. CMakeLists.txt（业务项目）

```cmake
cmake_minimum_required(VERSION 3.10)
project(my_app CXX)
set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 关键：把 common 作为子目录引入
add_subdirectory(../common ${CMAKE_BINARY_DIR}/lbcommon_build)

# 业务可执行文件
add_executable(my_app main.cpp)

# 链接 lbcommon（自动带入 include 路径与 pthread/rt/dl 依赖）
target_link_libraries(my_app PRIVATE lbcommon)
```

详细 CMake 模板与集成注意见 [02-integration-guide.md](./02-integration-guide.md)。

## 3. main.cpp：hello TCP echo 客户端

下面的客户端连接 `127.0.0.1:9000`，发送 `"hello\n"`，收到 echo 后退出。配套的 echo 服务器在 §5。

```cpp
// my_app/main.cpp
#include <aio_tcp.h>
#include <atomic>
#include <cstdio>
#include <cstring>
using namespace lb_common;

struct echo_handler : ch_recv_cb<tcp_buf_ch>, aio_ch_op<tcp_buf_ch> {
  std::atomic<bool> received{false};
  std::atomic<bool> closed{false};

  int32 deal_msg(tcp_buf_ch *, aio_msg &msg) override {
    if (msg.msglen < 6) return 0;  // 保留半条消息，等下次接收
    received.store(std::memcmp(msg.pmsg, "hello\n", 6) == 0);
    return 6;
  }
  void deal_ch_closed(tcp_buf_ch *, int32) override { closed.store(true); }
};

int main() {
  echo_handler callbacks;
  tcp_buf_ch ch;
  mthread recv_th;
  if (recv_th.init_th(0, 1024, 256, 6, 10) < 0 || recv_th.run() < 0) return 1;

  csock_addr remote{"127.0.0.1", 9000};
  channel_attr attr{};
  attr.family = CHANNEL_FAMILY_IPV4;
  aio_attr buf{};
  buf.maxmsglen = 1024;
  buf.onerecvtimes = 4;
  int32 rc = ch.connect_ch(buf, attr, &callbacks, &callbacks, nullptr, &remote);
  if (rc < 0) { recv_th.join(); return 1; }

  char hello[] = "hello\n";
  rc = ch.send_msg(hello, sizeof(hello) - 1);
  if (rc == sizeof(hello) - 1 && ch.start_ch(&recv_th) == 0) {
    for (int i = 0; i < 500 && !callbacks.received.load() && !callbacks.closed.load(); ++i)
      comm_utils::sleep_ms(10);
  }
  ch.close_ch();
  while (!callbacks.closed.load()) comm_utils::sleep_ms(1);
  recv_th.join();
  if (!callbacks.received.load()) return 1;
  std::puts("收到 6 字节回显");
  return 0;
}
```

## 4. 关键 API 形态速记

| 调用 | 作用 | 返回 |
|------|------|------|
| `mthread::init_th(id,maxpoll,eventq_size,eventq_loop,waitms)` | 配置线程 | 0 成功，负值失败 |
| `mthread::run()` | 启动 pthread | 0 成功，负值失败 |
| `aio_tcp::connect_ch(battr,cattr,rcb,cop,th,&remote,...)` | 客户端建链 | 1 已连接，0 异步等待，负值失败 |
| `aio_tcp::start_ch(&recv_th)` | 把通道加入 th 的 epoll | `0=成功 / <0=失败` |
| `aio_tcp::send_msg(buf,len)` | 同一连接的发送由业务串行化 | 正数为发送长度，0 为尚未发出，负值为错误 |
| `aio_tcp::close_ch(err=0)` | 关闭（首次成功只调一次 deal_ch_closing）| void |
| `aio_tcp::is_work() / is_close() / is_free()` | 状态查询 | bool |

## 5. 配套 echo 服务器（一次连接）

```bash
# 在另一个终端
python3 - <<'PY'
import socket
with socket.socket() as server:
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind(("127.0.0.1", 9000))
    server.listen()
    conn, _ = server.accept()
    with conn:
        while data := conn.recv(4096):
            conn.sendall(data)
PY
```

## 6. 编译运行

```bash
mkdir -p my_app/build
cd my_app/build
cmake -DCMAKE_BUILD_TYPE=Release ..
make -j4
./my_app
# 期望输出：
# 收到 6 字节回显
```

## 7. 常见第一坑

| 现象 | 原因 | 解决 |
|------|------|------|
| 连接失败 | 端口或地址错误 | 检查 `csock_addr.ip` 和 `port`，先启动 §5 的服务器 |
| `start_ch` 返回 `LBERR_ARGV_WRONG` | 接收线程指针为空 | 传入已启动的 `mthread` 地址 |
| `deal_msg` 不触发 | `start_ch` 没调，或 mthread 已退出 | 确认 epoll 路径已挂上 |
| 发送返回 0 | 套接字暂时写不进去，本次尚未发出任何字节 | 在同一条串行发送路径稍后重试 |
| 进程退出后资源未释放 | 对象销毁时还有回调在运行 | 等关闭回调完成，再 join 接收线程后销毁示例中的对象 |
| 多个客户端发消息时数据错乱 | `send_msg` 多线程并发 | 必须串行化（4 种模式见 [网络.md §发送模式](../使用范式/网络.md#发送模式与线程安全)） |

## 8. 下一步

- 多连接/多线程服务器：[05-business-recipes.md §1](./05-business-recipes.md#1-网络服务器组装mthread--aio_tcp--que_seq_buf)
- 跨进程数据共享：[05-business-recipes.md §2](./05-business-recipes.md#2-跨进程共享组装shmem_pool--que_ccw_buf-或-que_ccw_fixed)
- 心跳与重连：[05-business-recipes.md §3](./05-business-recipes.md#3-重连心跳组装aio_tcp--heart_manage--reconnect_ctl--timer_thread)
- API 完整签名：直接读 `../common/include/aio_tcp.h`、`mthread.h`、`comm_sock.h`
