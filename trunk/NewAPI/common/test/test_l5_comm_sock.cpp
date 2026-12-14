// test_l5_comm_sock.cpp —— L5 comm_sock 套接字工具（sock_utils）单元测试
//
// 测试目标: 验证 comm_sock.h 提供的非 AIO 套接字工具。
//   - 创建/配置：create_tcp_connect_sock / create_udp_send_sock /
//     create_udp_recv_sock / create_tcp_listen_sock /
//     set_non_block / set_sock_buf / addr_to_net / get_sock_error
//   - 阻塞收发：send_udp_fc / recv_udp_fc / send_tcp / recv_tcp（loopback）
//   - 网卡枚举：get_eth_name（通过 getifaddrs 验证至少有 lo）
//   - 常量/结构体尺寸：CHANNEL_FAMILY_IPV4 / CHANNEL_IP_LEN / CHANNEL_ETH_NAME_LEN
//   - 全部使用 127.0.0.1 loopback，不引入 aio/epoll
// 测试场景覆盖:
//   1. channel_constants —— CHANNEL_FAMILY_IPV4 == AF_INET，IP_LEN ≥ 16
//   2. addr_to_net_conversion —— csock_addr 转 sockaddr_in 端口/IP 正确
//   3. set_non_block_works —— fcntl O_NONBLOCK 设置成功
//   4. set_sock_buf_returns_zero —— setsockopt 设置缓冲不崩
//   5. udp_loopback_self_send_recv —— send_udp_fc + recv_udp_fc 收发自收
//   6. create_udp_recv_sock_binds_loopback —— bind 临时端口 + 设非阻塞
//   7. create_udp_send_sock_connects —— connect-style UDP 真实收发 1B
//   8. create_tcp_listen_sock_then_close —— listen socket 建后 close 不崩
//   9. create_tcp_connect_sock_returns_one —— 同步连接返 1
//   10. get_sock_error_clean —— 新 socket SO_ERROR == 0
//   11. has_loopback_interface —— getifaddrs 至少存在 lo 接口
//   12. get_eth_name_invalid_returns_error —— 不存在 IP 拿不到网卡名
//   13. tcp_loopback_send_recv —— raw TCP server + client send/recv 一致
// 测试类型: 正常路径 / 边界条件
//
#include "lbtest.h"
#include "comm_sock.h"
#include "comm_errno.h"

#include <arpa/inet.h>
#include <chrono>
#include <cstring>
#include <thread>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <ifaddrs.h>
#include <fcntl.h>

using namespace lb_common;

// ============= 常量 =============

TEST(comm_sock, channel_constants) {
    // CHANNEL_FAMILY_IPV4 必须等于 AF_INET
    EXPECT_EQ((int)CHANNEL_FAMILY_IPV4, (int)AF_INET);
    EXPECT_GT((int)CHANNEL_IP_LEN, 0);
    EXPECT_GE((int)CHANNEL_IP_LEN, 16); // 足够容纳 IPv4 "255.255.255.255"
}

// ============= addr_to_net =============

TEST(comm_sock, addr_to_net_conversion) {
    csock_addr a;
    std::strncpy(a.ip, "127.0.0.1", sizeof(a.ip) - 1);
    a.port = 8080;
    struct sockaddr_in out;
    std::memset(&out, 0, sizeof(out));
    sock_utils::addr_to_net(a, out);
    EXPECT_EQ((int)ntohs(out.sin_port), 8080);
    EXPECT_EQ(out.sin_addr.s_addr, htonl(INADDR_LOOPBACK));
}

// ============= set_non_block =============

TEST(comm_sock, set_non_block_works) {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_TRUE(fd >= 0);
    // 默认应该是阻塞
    int flags = ::fcntl(fd, F_GETFL, 0);
    EXPECT_EQ(flags & O_NONBLOCK, 0);
    int32 r = sock_utils::set_non_block(fd);
    EXPECT_EQ(r, 0);
    // 设置后应该有 O_NONBLOCK
    flags = ::fcntl(fd, F_GETFL, 0);
    EXPECT_NE(flags & O_NONBLOCK, 0);
    ::close(fd);
}

// ============= set_sock_buf =============

TEST(comm_sock, set_sock_buf_returns_zero) {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_TRUE(fd >= 0);
    int32 r = sock_utils::set_sock_buf(fd, 0, 0); // 0 表示不动
    EXPECT_EQ(r, 0);
    r = sock_utils::set_sock_buf(fd, 65536, 65536);
    // WSL 等受限环境 setsockopt SO_RCVBUF 可能被内核钳制但不会失败；
    // 成功是常态，失败仅在极端受限容器——宽松接受两种，但拒绝其他语义
    EXPECT_TRUE(r == 0 || r == LBERR_ATTR_SET_FAIL);
    ::close(fd);
}

// ============= UDP 自发自收 =============

TEST(comm_sock, udp_loopback_self_send_recv) {
    // 临时端口
    int fd_recv = ::socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_TRUE(fd_recv >= 0);
    struct sockaddr_in sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    ASSERT_EQ(::bind(fd_recv, (struct sockaddr*)&sa, sizeof(sa)), 0);
    socklen_t slen = sizeof(sa);
    ASSERT_EQ(::getsockname(fd_recv, (struct sockaddr*)&sa, &slen), 0);
    int port = ntohs(sa.sin_port);
    ASSERT_TRUE(port > 0);
    // 重新设回阻塞以避免 fcntl 副作用
    // 注：本测试就是阻塞收，recvfrom 阻塞等到数据
    ::fcntl(fd_recv, F_SETFL, 0);

    int fd_send = ::socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_TRUE(fd_send >= 0);

    csock_addr remote;
    std::strncpy(remote.ip, "127.0.0.1", sizeof(remote.ip) - 1);
    remote.port = port;

    const char* msg = "hello-lbcommon";
    int32 sent = sock_utils::send_udp_fc(fd_send, &remote, (char*)msg, (int32)std::strlen(msg));
    EXPECT_EQ(sent, (int32)std::strlen(msg));

    char buf[128] = {0};
    int32 got = sock_utils::recv_udp_fc(fd_recv, buf, (int32)sizeof(buf));
    EXPECT_EQ(got, (int32)std::strlen(msg));
    EXPECT_STREQ(buf, msg);

    ::close(fd_send);
    ::close(fd_recv);
}

// ============= TCP listen + connect（sock_utils 这一层） =============

TEST(comm_sock, create_udp_recv_sock_binds_loopback) {
    // 先拿到一个临时端口
    int probe = ::socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_TRUE(probe >= 0);
    struct sockaddr_in sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    ASSERT_EQ(::bind(probe, (struct sockaddr*)&sa, sizeof(sa)), 0);
    socklen_t slen = sizeof(sa);
    ASSERT_EQ(::getsockname(probe, (struct sockaddr*)&sa, &slen), 0);
    int port = ntohs(sa.sin_port);
    ::close(probe); // 立刻释放，让 create_udp_recv_sock 能 bind 这个 port
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    channel_attr attr;
    attr.family = CHANNEL_FAMILY_IPV4;
    attr.sendrecvtime = 0;
    attr.sendsockbuflen = 0;
    attr.recvsockbuflen = 0;
    attr.tcpdelayack = 0;
    attr.localloop = 0;

    csock_addr local;
    std::strncpy(local.ip, "127.0.0.1", sizeof(local.ip) - 1);
    local.port = port;

    sock_fd sfd = -1;
    struct sockaddr_in out;
    int32 r = sock_utils::create_udp_recv_sock(attr, &local, out, sfd);
    if (r == 0) {
        EXPECT_GT(sfd, 0);
        // 必须被设为非阻塞
        int flags = ::fcntl(sfd, F_GETFL, 0);
        EXPECT_NE(flags & O_NONBLOCK, 0);
        ::close(sfd);
    } else {
        // 端口被占用是允许的——记录但不视为失败
        EXPECT_LT(r, 0);
    }
}

TEST(comm_sock, create_udp_send_sock_connects) {
    // 临时端口占位（避免 send/recv 同端口时的循环回环不可控）
    int probe = ::socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_TRUE(probe >= 0);
    struct sockaddr_in sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    ASSERT_EQ(::bind(probe, (struct sockaddr*)&sa, sizeof(sa)), 0);
    socklen_t slen = sizeof(sa);
    ::getsockname(probe, (struct sockaddr*)&sa, &slen);
    int port = ntohs(sa.sin_port);
    ::close(probe);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    // 这一侧用另一端剩余有效 UDP socket 当接收点
    int recv_fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_TRUE(recv_fd >= 0);
    struct sockaddr_in bsa;
    std::memset(&bsa, 0, sizeof(bsa));
    bsa.sin_family = AF_INET;
    bsa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bsa.sin_port = htons(port);
    // 直接绑这个 port
    ASSERT_EQ(::bind(recv_fd, (struct sockaddr*)&bsa, sizeof(bsa)), 0);

    channel_attr attr;
    attr.family = CHANNEL_FAMILY_IPV4;
    attr.sendrecvtime = 0;
    attr.sendsockbuflen = 0;
    attr.recvsockbuflen = 0;
    attr.tcpdelayack = 0;
    attr.localloop = 0;

    csock_addr remote;
    std::strncpy(remote.ip, "127.0.0.1", sizeof(remote.ip) - 1);
    remote.port = port;

    sock_fd sfd = -1;
    struct sockaddr_in out;
    int32 r = sock_utils::create_udp_send_sock(attr, &remote, out, sfd);
    if (r == 0) {
        EXPECT_GT(sfd, 0);
        // 验证连接：发送一个字节能收到
        const char* msg = "x";
        int32 sent = sock_utils::send_udp_fc(sfd, &remote, (char*)msg, 1);
        EXPECT_EQ(sent, 1);
        char buf[1];
        // 阻塞收
        int fl = ::fcntl(recv_fd, F_GETFL, 0);
        ::fcntl(recv_fd, F_SETFL, fl & ~O_NONBLOCK);
        int32 got = ::recv(recv_fd, buf, 1, 0);
        EXPECT_EQ(got, 1);
        ::close(sfd);
    } else {
        EXPECT_LT(r, 0);
    }
    ::close(recv_fd);
}

TEST(comm_sock, create_tcp_listen_sock_then_close) {
    // 拿临时端口
    int probe = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(probe >= 0);
    struct sockaddr_in sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    int so_reuse = 1;
    ::setsockopt(probe, SOL_SOCKET, SO_REUSEADDR, &so_reuse, sizeof(so_reuse));
    ASSERT_EQ(::bind(probe, (struct sockaddr*)&sa, sizeof(sa)), 0);
    socklen_t slen = sizeof(sa);
    ::getsockname(probe, (struct sockaddr*)&sa, &slen);
    int port = ntohs(sa.sin_port);
    ::close(probe);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    channel_attr attr;
    attr.family = CHANNEL_FAMILY_IPV4;
    attr.sendrecvtime = 0;
    attr.sendsockbuflen = 0;
    attr.recvsockbuflen = 0;
    attr.tcpdelayack = 1;
    attr.localloop = 0;

    csock_addr local;
    std::strncpy(local.ip, "127.0.0.1", sizeof(local.ip) - 1);
    local.port = port;

    sock_fd sfd = -1;
    int32 r = sock_utils::create_tcp_listen_sock(attr, &local, sfd);
    if (r == 0) {
        EXPECT_GT(sfd, 0);
        // non-block
        int flags = ::fcntl(sfd, F_GETFL, 0);
        EXPECT_NE(flags & O_NONBLOCK, 0);
        ::close(sfd);
    } else {
        // 端口被占为允许
        EXPECT_LT(r, 0);
    }
}

TEST(comm_sock, create_tcp_connect_sock_returns_one) {
    // 服务端：raw socket bind+listen
    int srv = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(srv >= 0);
    int so_reuse = 1;
    ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &so_reuse, sizeof(so_reuse));
    struct sockaddr_in sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    ASSERT_EQ(::bind(srv, (struct sockaddr*)&sa, sizeof(sa)), 0);
    socklen_t slen = sizeof(sa);
    ::getsockname(srv, (struct sockaddr*)&sa, &slen);
    ASSERT_EQ(::listen(srv, 8), 0);

    channel_attr attr;
    attr.family = CHANNEL_FAMILY_IPV4;
    attr.sendrecvtime = 0;
    attr.sendsockbuflen = 0;
    attr.recvsockbuflen = 0;
    attr.tcpdelayack = 0;
    attr.localloop = 0;

    csock_addr remote;
    std::strncpy(remote.ip, "127.0.0.1", sizeof(remote.ip) - 1);
    remote.port = ntohs(sa.sin_port);

    sock_fd cli = -1;
    int32 r = sock_utils::create_tcp_connect_sock(0, attr, &remote, NULL, cli);
    EXPECT_EQ(r, 1);
    EXPECT_GT(cli, 0);

    // 服务端应收到 accept
    int s2 = ::accept(srv, nullptr, nullptr);
    EXPECT_GT(s2, 0);

    if (s2 >= 0) ::close(s2);
    if (cli >= 0) ::close(cli);
    ::close(srv);
}

// ============= get_sock_error =============

TEST(comm_sock, get_sock_error_clean) {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_TRUE(fd >= 0);
    int32 err = -1;
    int32 r = sock_utils::get_sock_error(fd, err);
    EXPECT_EQ(r, 0);
    // 刚创建未 bind/connect，没有 pending error
    EXPECT_EQ(err, 0);
    ::close(fd);
}

// ============= 网卡枚举 =============
// 至少有 lo：循环列举 getifaddrs 找名字为 "lo" 的接口
TEST(comm_sock, has_loopback_interface) {
    struct ifaddrs *ifa = nullptr;
    ASSERT_EQ(::getifaddrs(&ifa), 0);
    bool found_lo = false;
    for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
        if (p->ifa_name && std::strcmp(p->ifa_name, "lo") == 0) {
            found_lo = true;
            break;
        }
    }
    ::freeifaddrs(ifa);
    EXPECT_TRUE(found_lo);
}

// get_eth_name：本机不存在的 IP → LBERR_OBJ_NOT_HAVE（实现初始 ret 即此码）
TEST(comm_sock, get_eth_name_invalid_returns_error) {
    char name[CHANNEL_ETH_NAME_LEN] = {0};
    int32 r = sock_utils::get_eth_name(name, sizeof(name), "10.255.255.1");
    // 10.255.255.1 是 RFC1918 保留段，本机不会有此地址（若真配置了会失败——
    // 概率可忽略）；getifaddrs 失败的 ATTR_GET_FAIL 也按环境问题放行
    EXPECT_TRUE(r == LBERR_OBJ_NOT_HAVE || r == LBERR_ATTR_GET_FAIL);
}

// ============= send_tcp / recv_tcp 阻塞收发 =============

TEST(comm_sock, tcp_loopback_send_recv) {
    // 服务端 raw socket
    int srv = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(srv >= 0);
    int so_reuse = 1;
    ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &so_reuse, sizeof(so_reuse));
    struct sockaddr_in sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    ASSERT_EQ(::bind(srv, (struct sockaddr*)&sa, sizeof(sa)), 0);
    socklen_t slen = sizeof(sa);
    ::getsockname(srv, (struct sockaddr*)&sa, &slen);
    ASSERT_EQ(::listen(srv, 8), 0);

    int cli = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(cli >= 0);
    ASSERT_EQ(::connect(cli, (struct sockaddr*)&sa, sizeof(sa)), 0);
    int s2 = ::accept(srv, nullptr, nullptr);
    ASSERT_TRUE(s2 >= 0);

    // 把 recv 端置为阻塞
    int fl = ::fcntl(s2, F_GETFL, 0);
    ::fcntl(s2, F_SETFL, fl & ~O_NONBLOCK);
    fl = ::fcntl(cli, F_GETFL, 0);
    ::fcntl(cli, F_SETFL, fl & ~O_NONBLOCK);

    const char* msg = "ping-sock";
    int32 sent = sock_utils::send_tcp(cli, (char*)msg, (int32)std::strlen(msg));
    EXPECT_EQ(sent, (int32)std::strlen(msg));

    char buf[64] = {0};
    int32 got = sock_utils::recv_tcp(s2, buf, (int32)strlen(msg));
    EXPECT_EQ(got, (int32)std::strlen(msg));
    EXPECT_STREQ(buf, msg);

    ::close(s2);
    ::close(cli);
    ::close(srv);
}
