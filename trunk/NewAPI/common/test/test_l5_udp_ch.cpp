// test_l5_udp_ch.cpp —— L5 udp_ch UDP 通道 单元测试
//
// 测试目标: 验证 udp_ch.h 提供的非 AIO UDP 通道封装。
//   - udp_ch::init_ch 单播模式（isrecv=0/ismulti=0 send-only，isrecv=1/ismulti=0 recv-only）
//   - udp_ch::send_msg / recv_msg 同步收发（点对点回环）
//   - udp_ch::close_ch 触发 deal_udp_to_close / deal_udp_closed 回调
//   - 单播/组播（ismulti=1）模式入口在头文件中预留，测试仅覆盖单播
// 测试场景覆盖:
//   1. recv_only_init_close —— init_ch isrecv=1 单播 + close_ch 触发 closed
//   2. send_only_init_close —— init_ch isrecv=0 单播 + send_msg 给 raw recv 端
//   3. udp_ch_self_send_recv —— RX udp_ch + TX udp_ch 互发互收阻塞
//   4. close_ch_triggers_closed —— close_ch 同步触发 to_close + closed 回调
// 测试类型: 正常路径 / 边界条件
//
#include "lbtest.h"
#include "udp_ch.h"
#include "comm_sock.h"
#include "comm_errno.h"

#include <arpa/inet.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <chrono>
#include <thread>
#include <mutex>
#include <condition_variable>

using namespace lb_common;

namespace {

struct attr_t {
    channel_attr attr{};
    void init_basic() {
        attr.family = CHANNEL_FAMILY_IPV4;
        attr.sendrecvtime = 0;
        attr.sendsockbuflen = 0;
        attr.recvsockbuflen = 0;
        attr.tcpdelayack = 0;
        attr.localloop = 1;
    }
};

// 用 raw UDP socket 占一个临时端口（保留 fd 不关，使端口不回收）
int reserve_udp(int &o_port) {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    if (::bind(fd, (struct sockaddr*)&sa, sizeof(sa)) != 0) {
        ::close(fd);
        return -1;
    }
    socklen_t slen = sizeof(sa);
    ::getsockname(fd, (struct sockaddr*)&sa, &slen);
    o_port = ntohs(sa.sin_port);
    return fd;
}

class trace_udp_op : public udp_ch_op {
public:
    std::mutex mtx;
    std::condition_variable cv;
    int to_close = 0;
    int closed = 0;
    int32 last_err = 0;
    void deal_udp_to_close(udp_ch *pch, int32_t errcode) override {
        (void)pch;
        std::lock_guard<std::mutex> lk(mtx);
        to_close++;
        last_err = errcode;
    }
    void deal_udp_closed(udp_ch *pch, int32_t errcode) override {
        (void)pch;
        std::lock_guard<std::mutex> lk(mtx);
        closed++;
        last_err = errcode;
        cv.notify_one();
    }
};

} // namespace

// 1. recv-only init + close
TEST(udp_ch, recv_only_init_close) {
    int port = 0;
    int reserved = reserve_udp(port);
    ASSERT_TRUE(reserved >= 0);

    attr_t a;
    a.init_basic();
    trace_udp_op op;

    csock_addr local;
    std::strncpy(local.ip, "127.0.0.1", sizeof(local.ip) - 1);
    local.port = port;

    // 释放预留端口后再让 udp_ch bind 同一端口
    ::close(reserved);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    udp_ch ch;
    // isrecv=1, ismulti=0
    // 真实失败即硬失败，不再 silent 通过
    int32 r = ch.init_ch(a.attr, &op, 1, 0, NULL, &local);
    ASSERT_EQ(r, 0);
    EXPECT_TRUE(ch.is_work());
    EXPECT_GT(ch.sys_fd(), 0);
    ch.close_ch();
    std::unique_lock<std::mutex> lk(op.mtx);
    op.cv.wait_for(lk, std::chrono::milliseconds(500),
                   [&] { return op.closed > 0; });
    EXPECT_GE(op.closed, 1);
}

// 2. send-only init
TEST(udp_ch, send_only_init_close) {
    attr_t a;
    a.init_basic();
    trace_udp_op op;

    // 目标：recv 端用 raw udp socket（不经过 udp_ch）做个对照
    int recvfd = ::socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_TRUE(recvfd >= 0);
    struct sockaddr_in bsa;
    std::memset(&bsa, 0, sizeof(bsa));
    bsa.sin_family = AF_INET;
    bsa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bsa.sin_port = 0;
    ASSERT_EQ(::bind(recvfd, (struct sockaddr*)&bsa, sizeof(bsa)), 0);
    socklen_t slen = sizeof(bsa);
    ::getsockname(recvfd, (struct sockaddr*)&bsa, &slen);
    int port = ntohs(bsa.sin_port);
    // 阻塞模式收
    int fl = ::fcntl(recvfd, F_GETFL, 0);
    ::fcntl(recvfd, F_SETFL, fl & ~O_NONBLOCK);

    csock_addr remote;
    std::strncpy(remote.ip, "127.0.0.1", sizeof(remote.ip) - 1);
    remote.port = port;

    udp_ch ch;
    // isrecv=0, ismulti=0 — send-only 不 bind，init 必须成功
    int32 r = ch.init_ch(a.attr, &op, 0, 0, &remote, NULL);
    ASSERT_EQ(r, 0);
    EXPECT_TRUE(ch.is_work());
    const char* msg = "udp-send-test";
    int32 sent = ch.send_msg((char*)msg, (int32)std::strlen(msg));
    EXPECT_EQ(sent, (int32)std::strlen(msg));
    char buf[64] = {0};
    int32 got = ::recv(recvfd, buf, sizeof(buf) - 1, 0);
    EXPECT_EQ(got, (int32)std::strlen(msg));
    EXPECT_STREQ(buf, msg);
    ch.close_ch();
    ::close(recvfd);
}

// 3. 双向 udp_ch（recv 端用 udp_ch, send 端 raw）—— 简化：用一对 udp_ch 不容易跨 self 通信
//    改为：两个 udp_ch（一个 recv-only 一个 send-only），互送
TEST(udp_ch, udp_ch_self_send_recv) {
    attr_t a;
    a.init_basic();
    trace_udp_op op_rx, op_tx;

    // RX 端 udp_ch：绑 127.0.0.1 上某端口
    int reserved = -1;
    int rxport = 0;
    {
        reserved = ::socket(AF_INET, SOCK_DGRAM, 0);
        ASSERT_TRUE(reserved >= 0);
        struct sockaddr_in sa;
        std::memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sa.sin_port = 0;
        ::bind(reserved, (struct sockaddr*)&sa, sizeof(sa));
        socklen_t slen = sizeof(sa);
        ::getsockname(reserved, (struct sockaddr*)&sa, &slen);
        rxport = ntohs(sa.sin_port);
        ::close(reserved);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    csock_addr rxlocal;
    std::strncpy(rxlocal.ip, "127.0.0.1", sizeof(rxlocal.ip) - 1);
    rxlocal.port = rxport;

    udp_ch rx;
    int32 r1 = rx.init_ch(a.attr, &op_rx, 1, 0, NULL, &rxlocal);
    ASSERT_EQ(r1, 0);  // 真实失败即硬失败
    EXPECT_TRUE(rx.is_work());

    csock_addr txremote;
    std::strncpy(txremote.ip, "127.0.0.1", sizeof(txremote.ip) - 1);
    txremote.port = rxport;
    udp_ch tx;
    int32 r2 = tx.init_ch(a.attr, &op_tx, 0, 0, &txremote, NULL);
    ASSERT_EQ(r2, 0);
    EXPECT_TRUE(tx.is_work());
    const char* msg = "pkt-from-tx";
    int32 sent = tx.send_msg((char*)msg, (int32)std::strlen(msg));
    EXPECT_EQ(sent, (int32)std::strlen(msg));
    char buf[64] = {0};
    int32 got = rx.recv_msg(buf, (int32)sizeof(buf) - 1);
    EXPECT_EQ(got, (int32)std::strlen(msg));
    EXPECT_STREQ(buf, msg);
    tx.close_ch();
    rx.close_ch();
}

// 4. close_ch 触发 callback
TEST(udp_ch, close_ch_triggers_closed) {
    attr_t a;
    a.init_basic();
    trace_udp_op op;

    int reserved = ::socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_TRUE(reserved >= 0);
    struct sockaddr_in sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    ::bind(reserved, (struct sockaddr*)&sa, sizeof(sa));
    socklen_t slen = sizeof(sa);
    ::getsockname(reserved, (struct sockaddr*)&sa, &slen);
    int port = ntohs(sa.sin_port);
    ::close(reserved);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    csock_addr local;
    std::strncpy(local.ip, "127.0.0.1", sizeof(local.ip) - 1);
    local.port = port;

    udp_ch ch;
    int32 r = ch.init_ch(a.attr, &op, 1, 0, NULL, &local);
    ASSERT_EQ(r, 0);
    ch.close_ch();
    // 同步走 deal_after_close
    std::lock_guard<std::mutex> lk(op.mtx);
    EXPECT_GE(op.to_close, 1);
    EXPECT_GE(op.closed, 1);
}
