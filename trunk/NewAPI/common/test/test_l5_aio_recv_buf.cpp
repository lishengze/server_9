// test_l5_aio_recv_buf.cpp —— L5 aio_recv_buf 通道私有接收缓存 单元测试
//
// 测试目标: 验证 aio_recv_buf 单线程语义（每通道独占缓存，无共享）。
//   - build_buf(attr)：分配，is_init=true，buf_size=maxmsglen（被钳）
//   - is_complete()：始终 true（实现定义，永远可 recv）
//   - recv_msg(ch, o_msg)：从 ch 读取一段数据填到 o_msg；非阻塞无数据返 0
//   - cmt_deal(dlen)：推进接收偏移（dlen<=0 等价丢消息）
//   - close_buf + rebuild：释放后能再 build
//   - 用 tcp_ch + raw listen/accept 做最简回环对端
// 测试场景覆盖:
//   1. default_uninitialized —— 默认构造 is_init=false
//   2. build_buf_sets_state —— build_buf 后 is_init=true，buf_size 正确
//   3. build_buf_clamps_oncerecvlen —— oncerecvlen 过大被钳到 AIO_RECV_ONCE_MAX_LEN
//   4. is_complete_always_true —— build_buf 后 is_complete 永真
//   5. recv_then_cmt_deal —— 对端 raw 写，recv_msg 拿到并验证内容
//   6. close_buf_then_rebuild —— close 后 rebuild 正常
//   7. cmt_deal_negative_drops —— cmt_deal(-1) 不崩
// 测试类型: 正常路径 / 边界条件
//
#include "lbtest.h"
#include "aio_recv_buf.h"
#include "tcp_ch.h"
#include "comm_sock.h"
#include "comm_errno.h"

#include <arpa/inet.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <chrono>
#include <thread>

using namespace lb_common;

namespace {

int reserve_listen_loopback(int &o_port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int so_reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &so_reuse, sizeof(so_reuse));
    struct sockaddr_in sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    if (::bind(fd, (struct sockaddr*)&sa, sizeof(sa)) != 0) { ::close(fd); return -1; }
    socklen_t slen = sizeof(sa);
    ::getsockname(fd, (struct sockaddr*)&sa, &slen);
    o_port = ntohs(sa.sin_port);
    if (::listen(fd, 8) != 0) { ::close(fd); return -1; }
    return fd;
}

} // namespace

// 1. 默认未初始化
TEST(aio_recv_buf, default_uninitialized) {
    aio_recv_buf buf;
    EXPECT_FALSE(buf.is_init());
}

// 2. build_buf 后 is_init，buf_size == maxmsglen
TEST(aio_recv_buf, build_buf_sets_state) {
    aio_recv_buf buf;
    aio_attr attr;
    attr.maxmsglen = 1024;
    attr.oncerecvlen = 256;
    int32 r = buf.build_buf(attr);
    EXPECT_EQ(r, 0);
    EXPECT_TRUE(buf.is_init());
    EXPECT_EQ(attr.buf_size, 1024);
}

// 3. oncerecvlen 越界会被 clamp 到 [AIO_RECV_ONCE_MIN_LEN, AIO_RECV_ONCE_MAX_LEN]
TEST(aio_recv_buf, build_buf_clamps_oncerecvlen) {
    aio_recv_buf buf;
    aio_attr attr;
    attr.maxmsglen = 4096;
    attr.oncerecvlen = 999999; // 过大
    ASSERT_EQ(buf.build_buf(attr), 0);
    EXPECT_LE((int)attr.oncerecvlen, (int)AIO_RECV_ONCE_MAX_LEN);
}

// 4. is_complete 始终 true（实现定义）
TEST(aio_recv_buf, is_complete_always_true) {
    aio_recv_buf buf;
    aio_attr attr;
    attr.maxmsglen = 64;
    attr.oncerecvlen = 32;
    ASSERT_EQ(buf.build_buf(attr), 0);
    EXPECT_TRUE(buf.is_complete());
}

// 5. recv_msg 流程：用一对同步 socket 让对端写入，ch.recv_msg 应能读出来
//    buf.cmt_deal(dlen) 推进
TEST(aio_recv_buf, recv_then_cmt_deal) {
    aio_recv_buf buf;
    aio_attr attr;
    attr.maxmsglen = 128;
    attr.oncerecvlen = 32;
    ASSERT_EQ(buf.build_buf(attr), 0);

    // 服务端 raw listen
    int port = 0;
    int sfd = reserve_listen_loopback(port);
    ASSERT_TRUE(sfd >= 0);

    // 客户端 tcp_ch
    channel_attr ch_attr{};
    ch_attr.family = CHANNEL_FAMILY_IPV4;
    ch_attr.tcpdelayack = 1;
    csock_addr remote;
    std::strncpy(remote.ip, "127.0.0.1", sizeof(remote.ip) - 1);
    remote.port = port;
    tcp_ch ch;
    ASSERT_EQ(ch.connect_ch(ch_attr, NULL, 0, &remote, NULL, NULL), 1);

    int newfd = ::accept(sfd, nullptr, nullptr);
    ASSERT_TRUE(newfd >= 0);

    // 把服务端置阻塞
    int fl = ::fcntl(newfd, F_GETFL, 0);
    ::fcntl(newfd, F_SETFL, fl & ~O_NONBLOCK);

    // 对端写入
    const char* msg = "aio-buf-recv";
    int32 sent = ::send(newfd, msg, std::strlen(msg), 0);
    EXPECT_EQ(sent, (int32)std::strlen(msg));

    aio_msg out;
    int32 r = buf.recv_msg(ch, out);
    EXPECT_GT(r, 0);
    EXPECT_EQ(r, out.msglen);
    EXPECT_EQ((int)out.msglen, (int)std::strlen(msg));
    EXPECT_TRUE(std::memcmp(out.pmsg, msg, std::strlen(msg)) == 0);

    // cmt_deal 推进：返回 dlen <= 实际 recv 长度
    buf.cmt_deal(out.msglen);
    // 再次 recv 应返回 0（无新数据 — non-blocking + 已读走）
    aio_msg out2;
    int32 r2 = buf.recv_msg(ch, out2);
    EXPECT_EQ(r2, 0);

    ::close(newfd);
    ch.close_ch();
    ::close(sfd);
}

// 6. close_buf 释放内部 curbuf（再 build_buf 应能重建）
TEST(aio_recv_buf, close_buf_then_rebuild) {
    aio_recv_buf buf;
    aio_attr attr;
    attr.maxmsglen = 64;
    attr.oncerecvlen = 32;
    ASSERT_EQ(buf.build_buf(attr), 0);
    ASSERT_TRUE(buf.is_init());
    buf.close_buf();
    EXPECT_FALSE(buf.is_init());

    attr.maxmsglen = 256;
    attr.oncerecvlen = 0;
    ASSERT_EQ(buf.build_buf(attr), 0);
    EXPECT_TRUE(buf.is_init());
    EXPECT_EQ(attr.buf_size, 256);
}

// 7. cmt_deal 负值 → 等价于丢消息（recvlen = 0）
TEST(aio_recv_buf, cmt_deal_negative_drops) {
    aio_recv_buf buf;
    aio_attr attr;
    attr.maxmsglen = 64;
    attr.oncerecvlen = 32;
    ASSERT_EQ(buf.build_buf(attr), 0);
    // 我们无法直接访问 recvlen，但代码上 cmt_deal(-1) 把 recvlen=0
    // 不崩即过
    buf.cmt_deal(-1);
    EXPECT_TRUE(buf.is_complete());
}
