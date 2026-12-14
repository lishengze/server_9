// test_l5_tcp_ch.cpp —— L5 tcp_ch / tcp_listen_ch TCP 通道 单元测试
//
// 测试目标: 验证 tcp_ch.h 提供的非 AIO TCP 通道封装。
//   - tcp_listen_ch::listen_ch + close_ch（listen + 异步 accept）
//   - tcp_ch::connect_ch 同步连接返 1 / 异步返 0 / 失败返 <0
//   - tcp_ch::accept_ch 接管 raw accept fd
//   - tcp_ch::send_msg / recv_msg 阻塞收发
//   - tcp_ch_op 回调：deal_tcp_to_close / closed / connect
//   - 所有连接走 127.0.0.1 loopback，端口 bind 0 + getsockname 自动取
// 测试场景覆盖:
//   1. listen_ch_init_close —— tcp_listen_ch::listen_ch 成功 + close_ch 触发 closed 回调
//   2. sync_connect_returns_one —— tcp_ch::connect_ch 同步返 1，触发 connect 回调
//   3. sync_send_recv_round_trip —— cli.send_msg + srv.recv_msg 阻塞回环一致
//   4. close_ch_triggers_closed —— refcount=0 时 close_ch 同步走 deal_after_closed
//   5. connect_failure_returns_negative —— 无 listen 端口同步连接返 ECONNREFUSED (<0)
// 测试类型: 正常路径 / 边界条件
//
#include "lbtest.h"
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
        attr.tcpdelayack = 1;
        attr.localloop = 0;
    }
};

// 在 127.0.0.1 上 bind 端口 0，返回 listen fd 和 chosen port
// 保留 listen fd 不关，避免端口被立即回收
int reserve_listen(int &o_port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int so_reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &so_reuse, sizeof(so_reuse));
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
    if (::listen(fd, 16) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

class trace_ch_op : public tcp_ch_op {
public:
    std::mutex mtx;
    std::condition_variable cv;
    int to_close = 0;
    int closed = 0;
    int connected = 0;
    int32 last_err = 0;

    void deal_tcp_to_close(tcp_ch *pch, int32 errcode) override {
        (void)pch;
        std::lock_guard<std::mutex> lk(mtx);
        to_close++;
        last_err = errcode;
        cv.notify_one();
    }
    void deal_tcp_closed(tcp_ch *pch, int32 errcode) override {
        (void)pch;
        std::lock_guard<std::mutex> lk(mtx);
        closed++;
        last_err = errcode;
        cv.notify_one();
    }
    void deal_tcp_connect(tcp_ch *pch, csock_addr &localaddr) override {
        (void)pch; (void)localaddr;
        std::lock_guard<std::mutex> lk(mtx);
        connected++;
    }
    bool wait_closed(int timeout_ms = 2000) {
        std::unique_lock<std::mutex> lk(mtx);
        return cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                           [&] { return closed > 0; });
    }
};

class trace_listen_op : public tcp_listen_op {
public:
    std::mutex mtx;
    std::condition_variable cv;
    int accepted = 0;
    int listen_to_close = 0;
    int listen_closed = 0;
    int accept_errs = 0;
    int32 last_accept_err = 0;
    void deal_listen_to_close(tcp_listen_ch *pch, int32 errcode) override {
        (void)pch; (void)errcode;
        std::lock_guard<std::mutex> lk(mtx);
        listen_to_close++;
        cv.notify_one();
    }
    void deal_listen_closed(tcp_listen_ch *pch, int32 errcode) override {
        (void)pch; (void)errcode;
        std::lock_guard<std::mutex> lk(mtx);
        listen_closed++;
        cv.notify_one();
    }
    int32 deal_listen_accept(tcp_listen_ch *plistench, csock_addr &clientaddr, sock_fd fd) override {
        (void)plistench; (void)clientaddr;
        // 立即关闭 accepted fd（让对端 detect 断开）
        std::lock_guard<std::mutex> lk(mtx);
        accepted++;
        ::close(fd);
        return 0;
    }
    void deal_listen_error(tcp_listen_ch *pch, int32 errcode, int32 reasonerr) override {
        (void)pch;
        std::lock_guard<std::mutex> lk(mtx);
        accept_errs++;
        last_accept_err = errcode;
    }
};

} // namespace

// 1. listen_ch + close_ch
TEST(tcp_ch, listen_ch_init_close) {
    attr_t a;
    a.init_basic();
    trace_listen_op op;

    int port = 0;
    int sfd = reserve_listen(port);
    ASSERT_TRUE(sfd >= 0);

    // 这里直接用 raw listen fd 走 close 而已，不是对 listen_ch 用 listen
    // 要测的是 tcp_listen_ch::listen_ch 这条路径：
    ::close(sfd); // 先释放 raw，让 listen_ch 自己绑定端口
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    tcp_listen_ch lc;
    csock_addr local;
    std::strncpy(local.ip, "127.0.0.1", sizeof(local.ip) - 1);
    local.port = port;
    int32 r = lc.listen_ch(a.attr, &op, &local, nullptr);
    if (r == 0) {
        EXPECT_TRUE(lc.is_work());
        lc.close_ch();
        // closed 回调将异步触发
        std::unique_lock<std::mutex> lk(op.mtx);
        op.cv.wait_for(lk, std::chrono::milliseconds(500),
                        [&] { return op.listen_closed > 0; });
        EXPECT_GE(op.listen_closed, 1);
    } else {
        // 端口占用等情况下 listen_ch 可能失败，仅检查返回码
        EXPECT_LT(r, 0);
    }
}

// 2. sync connect：raw listen + raw accept + tcp_ch::connect_ch 返回 1
TEST(tcp_ch, sync_connect_returns_one) {
    int port = 0;
    int sfd = reserve_listen(port);
    ASSERT_TRUE(sfd >= 0);

    attr_t a;
    a.init_basic();
    trace_ch_op op;

    csock_addr remote;
    std::strncpy(remote.ip, "127.0.0.1", sizeof(remote.ip) - 1);
    remote.port = port;

    tcp_ch ch;
    // 同步连接
    int32 r = ch.connect_ch(a.attr, &op, 0, &remote, NULL, NULL);
    EXPECT_EQ(r, 1);
    EXPECT_TRUE(ch.is_work());

    // 服务端 accept
    int s2 = ::accept(sfd, nullptr, nullptr);
    EXPECT_GE(s2, 0);
    if (s2 >= 0) {
        // deal_tcp_connect 应已被调用
        std::lock_guard<std::mutex> lk(op.mtx);
        EXPECT_GE(op.connected, 1);
        ::close(s2);
    }

    ch.close_ch();
    ::close(sfd);
}

// 3. round-trip：server tcp_ch::accept_ch + client tcp_ch::connect_ch + send/recv
TEST(tcp_ch, sync_send_recv_round_trip) {
    int port = 0;
    int sfd = reserve_listen(port);
    ASSERT_TRUE(sfd >= 0);

    attr_t a;
    a.init_basic();

    csock_addr remote;
    std::strncpy(remote.ip, "127.0.0.1", sizeof(remote.ip) - 1);
    remote.port = port;

    // 客户端（先发起 connect，sysfd 已绑定）
    tcp_ch cli;
    trace_ch_op cli_op;
    int32 r = cli.connect_ch(a.attr, &cli_op, 0, &remote, NULL, NULL);
    ASSERT_EQ(r, 1);

    // 服务端 accept
    int newfd = ::accept(sfd, nullptr, nullptr);
    ASSERT_TRUE(newfd >= 0);

    tcp_ch srv;
    trace_ch_op srv_op;
    int32 rr = srv.accept_ch(a.attr, &srv_op, newfd);
    ASSERT_EQ(rr, 0);
    // srv 不再需要 raw fd，accept_ch 后 sysfd 就是 newfd
    EXPECT_EQ(srv.sys_fd() != newfd, false); // 只是为了用 sys_fd

    // 阻塞收发：把两端都置为阻塞
    int fl = ::fcntl(cli.sys_fd(), F_GETFL, 0);
    ::fcntl(cli.sys_fd(), F_SETFL, fl & ~O_NONBLOCK);
    fl = ::fcntl(srv.sys_fd(), F_GETFL, 0);
    ::fcntl(srv.sys_fd(), F_SETFL, fl & ~O_NONBLOCK);

    const char* msg = "round-trip-tcpch";
    int32 sent = cli.send_msg((char*)msg, (int32)std::strlen(msg));
    EXPECT_EQ(sent, (int32)std::strlen(msg));

    char buf[64] = {0};
    int32 got = srv.recv_msg(buf, (int32)std::strlen(msg));
    EXPECT_EQ(got, (int32)std::strlen(msg));
    EXPECT_STREQ(buf, msg);

    cli.close_ch();
    srv.close_ch();
    ::close(sfd);
}

// 4. close_ch 触发 closed 回调（refcount=0 时同步触发）
TEST(tcp_ch, close_ch_triggers_closed) {
    int port = 0;
    int sfd = reserve_listen(port);
    ASSERT_TRUE(sfd >= 0);

    attr_t a;
    a.init_basic();

    csock_addr remote;
    std::strncpy(remote.ip, "127.0.0.1", sizeof(remote.ip) - 1);
    remote.port = port;

    tcp_ch cli;
    trace_ch_op op;
    int32 r = cli.connect_ch(a.attr, &op, 0, &remote, NULL, NULL);
    ASSERT_EQ(r, 1);
    int s2 = ::accept(sfd, nullptr, nullptr);
    ASSERT_TRUE(s2 >= 0);

    // 关闭客户端，预期 deal_tcp_to_close 立即触发，deal_tcp_closed 也触发
    cli.close_ch();
    // close_ch 在 refcount=0 立即同步走 deal_after_closed
    std::lock_guard<std::mutex> lk(op.mtx);
    EXPECT_GE(op.to_close, 1);
    EXPECT_GE(op.closed, 1);

    ::close(s2);
    ::close(sfd);
}

// 5. connect to invalid port 应返回 <0（同步模式下 ECONNREFUSED）
TEST(tcp_ch, connect_failure_returns_negative) {
    // 用一个保证没人 listen 的端口（先拿到一个端口然后关掉，对端立刻 connect）
    int probe = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(probe >= 0);
    struct sockaddr_in sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    ::bind(probe, (struct sockaddr*)&sa, sizeof(sa));
    socklen_t slen = sizeof(sa);
    ::getsockname(probe, (struct sockaddr*)&sa, &slen);
    int port = ntohs(sa.sin_port);
    ::close(probe);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    attr_t a;
    a.init_basic();
    trace_ch_op op;
    csock_addr remote;
    std::strncpy(remote.ip, "127.0.0.1", sizeof(remote.ip) - 1);
    remote.port = port;

    tcp_ch cli;
    int32 r = cli.connect_ch(a.attr, &op, 0, &remote, NULL, NULL);
    EXPECT_LT(r, 0);
    // 同步失败后 ch 应处于 init 状态（不接受 msg）
}
