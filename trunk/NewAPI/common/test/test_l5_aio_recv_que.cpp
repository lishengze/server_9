// test_l5_aio_recv_que.cpp —— L5 aio_recv_que 共享 que 接收缓存 单元测试
//
// 测试目标: 验证 aio_recv_buf 三选一中的"共享 que_swr_buf"路径（零拷贝）。
//   - aio_recv_que 基于 que_swr_buf（单写单读无锁）
//   - build_buf 自管（buf_size 被钳到 >= maxmsglen*16 且 < 65536 时升到 65536）
//   - recv_msg + cmt_deal + cmt_buf + read_buf
//   - 内部维护 buf_pos = 队列中的 offset
//   - 零拷贝风格适合广播/流式，非请求应答
// 测试场景覆盖:
//   1. build_basic —— build_buf 后 is_init=true，buf_size 钳到 ≥ 65536
//   2. is_complete_true_when_empty —— 空 recvlen 时 is_complete=true
//   3. recv_msg_basic —— 对端 raw 写，recv_msg 拿到一致内容
//   4. msg_addr_matches_underlying_queue —— buf_addr 与 que 写入位置匹配，
//      read_buf 拿到的内容 == out.pmsg，cmt_deal + cmt_buf 推进
//   5. close_buf_releases_queue —— close 后再 build 正常
// 测试类型: 正常路径 / 边界条件
//
#include "lbtest.h"
#include "aio_recv_que.h"
#include "que_swr_buf.h"
#include "tcp_ch.h"
#include "comm_sock.h"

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

// 1. build_buf + is_init
TEST(aio_recv_que, build_basic) {
    aio_recv_que q;
    EXPECT_FALSE(q.is_init());
    aio_attr attr;
    attr.maxmsglen = 256;
    attr.oncerecvlen = 128;
    attr.buf_size = 4096;
    int32 r = q.build_buf(attr);
    EXPECT_EQ(r, 0);
    EXPECT_TRUE(q.is_init());
    // buf_size 被钳到 >= maxmsglen*16，且 < 65536 时升到 65536
    EXPECT_GE(attr.buf_size, 65536);
}

// 2. is_complete 在 recvlen=0 时为 true
TEST(aio_recv_que, is_complete_true_when_empty) {
    aio_recv_que q;
    aio_attr attr;
    attr.maxmsglen = 64;
    attr.oncerecvlen = 32;
    attr.buf_size = 4096;
    ASSERT_EQ(q.build_buf(attr), 0);
    EXPECT_TRUE(q.is_complete());
}

// 3. recv_msg 后 is_complete 取决于是否处理完
TEST(aio_recv_que, recv_msg_basic) {
    aio_recv_que q;
    aio_attr attr;
    attr.maxmsglen = 128;
    attr.oncerecvlen = 64;
    attr.buf_size = 4096;
    ASSERT_EQ(q.build_buf(attr), 0);

    int port = 0;
    int sfd = reserve_listen_loopback(port);
    ASSERT_TRUE(sfd >= 0);

    // 直接在 TEST 内构造 tcp_ch 避免 by-value helper 的 RVO 风险
    channel_attr ch_attr{};
    ch_attr.family = CHANNEL_FAMILY_IPV4;
    ch_attr.tcpdelayack = 1;
    csock_addr remote;
    std::strncpy(remote.ip, "127.0.0.1", sizeof(remote.ip) - 1);
    remote.port = port;
    tcp_ch ch;
    ASSERT_EQ(ch.connect_ch(ch_attr, nullptr, 0, &remote, nullptr, nullptr), 1);

    int newfd = ::accept(sfd, nullptr, nullptr);
    ASSERT_TRUE(newfd >= 0);
    int fl = ::fcntl(newfd, F_GETFL, 0);
    ::fcntl(newfd, F_SETFL, fl & ~O_NONBLOCK);

    const char* msg = "que-recv-msg";
    ::send(newfd, msg, std::strlen(msg), 0);

    aio_msg out;
    int32 r = q.recv_msg(ch, out);
    EXPECT_GT(r, 0);
    if (r > 0) {
        EXPECT_EQ((int)out.msglen, (int)std::strlen(msg));
        EXPECT_TRUE(std::memcmp(out.pmsg, msg, std::strlen(msg)) == 0);
    }

    ::close(newfd);
    ch.close_ch();
    ::close(sfd);
}

// 4. msg_addr_matches：recv 拿到的 buf_addr 加上 cmt_len，read_buf/get_data 应对得上
TEST(aio_recv_que, msg_addr_matches_underlying_queue) {
    aio_recv_que q;
    aio_attr attr;
    attr.maxmsglen = 64;
    attr.oncerecvlen = 32;
    attr.buf_size = 4096;
    ASSERT_EQ(q.build_buf(attr), 0);

    int port = 0;
    int sfd = reserve_listen_loopback(port);
    ASSERT_TRUE(sfd >= 0);

    // 直接在 TEST 内构造 tcp_ch 避免 by-value helper 的 RVO 风险
    channel_attr ch_attr{};
    ch_attr.family = CHANNEL_FAMILY_IPV4;
    ch_attr.tcpdelayack = 1;
    csock_addr remote;
    std::strncpy(remote.ip, "127.0.0.1", sizeof(remote.ip) - 1);
    remote.port = port;
    tcp_ch ch;
    ASSERT_EQ(ch.connect_ch(ch_attr, nullptr, 0, &remote, nullptr, nullptr), 1);

    int newfd = ::accept(sfd, nullptr, nullptr);
    ASSERT_TRUE(newfd >= 0);
    int fl = ::fcntl(newfd, F_GETFL, 0);
    ::fcntl(newfd, F_SETFL, fl & ~O_NONBLOCK);

    const char* msg = "addr-match";
    ::send(newfd, msg, std::strlen(msg), 0);

    aio_msg out;
    std::memset(&out, 0, sizeof(out));   // 零初始化：recv 失败时不使用未定值
    int32 r = q.recv_msg(ch, out);
    // 失败必须中止本用例：后续 read_buf/cmt 都以成功拿到 buf_addr 为前提，
    // 旧写法"EXPECT 后继续"会在 r<=0 时用未初始化的 buf_addr 索引队列（UB）
    ASSERT_TRUE(r > 0);
    // buf_addr > 0 说明从 que 拿到了写入位置
    EXPECT_GT(out.buf_addr, (int64)0);
    EXPECT_NOT_NULL(out.pmsg);

    // read_buf 通过 buf_addr 取数据
    char *pret = nullptr;
    q.read_buf(pret, out.buf_addr);
    EXPECT_NOT_NULL(pret);
    // 内容应与发送的 msg 一致（out.pmsg 指向队列同一位置，与其自比较无鉴别力）
    EXPECT_EQ(std::memcmp(pret, msg, std::strlen(msg)), 0);

    // cmt_deal + cmt_buf
    q.cmt_deal(out.msglen); // write_cmt
    q.cmt_buf(out.buf_addr, out.msglen); // read_cmt
    EXPECT_TRUE(q.is_complete());

    ::close(newfd);
    ch.close_ch();
    ::close(sfd);
}

// 5. close_buf 释放
TEST(aio_recv_que, close_buf_releases_queue) {
    aio_recv_que q;
    aio_attr attr;
    attr.maxmsglen = 64;
    attr.oncerecvlen = 32;
    attr.buf_size = 4096;
    ASSERT_EQ(q.build_buf(attr), 0);
    ASSERT_TRUE(q.is_init());
    q.close_buf();
    EXPECT_FALSE(q.is_init());

    // 再 build
    ASSERT_EQ(q.build_buf(attr), 0);
    EXPECT_TRUE(q.is_init());
}
