// test_l5_aio_udp.cpp —— L5 aio_udp AIO UDP 框架 单元测试
//
// 测试目标: 验证 aio_udp<aio_recv_buf> / aio_udp<aio_recv_que> 两种 AIO UDP。
//   - UDP 单线程语义：发送端 connect-style 单向，接收端 bind 端口
//   - udp_buf_ch = aio_udp<char, aio_recv_buf>（通道私有缓存）
//   - udp_que_ch = aio_udp<que_swr_buf, aio_recv_que>（共享 que 零拷贝）
//   - 注意：udp_mtu_pool_ch 触发 aio_recv_pool 的 take 类型 bug，跳过其功能测试
// 测试场景覆盖:
//   1. buf_init_close —— udp_buf_ch init + close 触发 deal_ch_closed
//   2. send_recv_short —— udp_buf_ch 用 raw 发一条 "aio-udp-short"，callback 收到
//   3. recv_que_zero_copy —— udp_que_ch 同样收发自收，验证零拷贝版本类型匹配
//   4. close_clean —— close 后 deal_ch_closed 触发
//   5. dropped_packets_handled —— start_ch 前发 5 条容错（不崩）
// 端口策略：reserve_udp 仅用于探测空闲端口，探测后立即关闭 fd 再 init_ch。
//   （历史写法把预留 fd 一直持有：预留 fd 无 SO_REUSEADDR，Linux 要求同址重绑
//    双方都设，导致 init_ch 必然 EADDRINUSE、全部用例走恒真 else 分支空转。）
// 测试类型: 正常路径 / 边界条件
//
#include "lbtest.h"
#include "aio_udp.h"
#include "aio_recv_buf.h"
#include "aio_recv_que.h"
#include "mthread.h"
#include "comm_sock.h"
#include "comm_errno.h"
#include "barrier.h"

#include <arpa/inet.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <chrono>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>

using namespace lb_common;

using udp_ch_t = udp_buf_ch;       // aio_udp<char, aio_recv_buf>
using udp_que_t = udp_que_ch;      // aio_udp<que_swr_buf, aio_recv_que>

namespace {

struct mthread_guard {
    mthread t;
    bool inited = false;
    bool ran = false;
    void init() {
        if (t.init_th(0, 64, 128, 4, 50) == 0) {
            inited = true;
            if (t.run() == 0) ran = true;
        }
    }
    void stop() {
        if (ran) { t.to_stop(); t.join(); }
    }
    bool ok() const { return ran; }
    ~mthread_guard() { stop(); }
};

// 模板回调：兼容所有 aio_udp<...>
template <class CH>
class recv_cb_base : public ch_recv_cb<CH> {
public:
    int count = 0;
    int total_bytes = 0;
    std::mutex mtx;
    std::condition_variable cv;
    std::string last_msg;

    int32 deal_msg(CH *pch, aio_msg &msg) override {
        (void)pch;
        std::lock_guard<std::mutex> lk(mtx);
        if (msg.pmsg && msg.msglen > 0) {
            last_msg.assign(msg.pmsg, msg.msglen);
            total_bytes += msg.msglen;
        }
        count++;
        cv.notify_all();
        return msg.msglen > 0 ? msg.msglen : 1;
    }
    bool wait_for(int n, int timeout_ms = 2000) {
        std::unique_lock<std::mutex> lk(mtx);
        return cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                           [&] { return count >= n; });
    }
};

template <class CH>
class ch_op_base : public aio_ch_op<CH> {
public:
    int closing = 0, closed = 0, errors = 0;
    std::mutex mtx;
    std::condition_variable cv;

    void deal_ch_closing(CH *pch, int32 errcode) override { (void)pch; (void)errcode; std::lock_guard<std::mutex> lk(mtx); closing++; }
    void deal_ch_closed(CH *pch, int32 errcode) override { (void)pch; (void)errcode; std::lock_guard<std::mutex> lk(mtx); closed++; cv.notify_all(); }
    void deal_ch_error(CH *pch, int32_t et, int32_t ec) override { (void)pch; (void)et; (void)ec; std::lock_guard<std::mutex> lk(mtx); errors++; }
    void deal_ch_connect(CH *pch, csock_addr &la) override { (void)pch; (void)la; }
    void deal_recv_stop(CH *pch) override { (void)pch; }
    bool wait_closed(int timeout_ms = 2000) {
        std::unique_lock<std::mutex> lk(mtx);
        return cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                           [&] { return closed > 0; });
    }
};

// 默认专用别名
using recv_cb_t_udp = recv_cb_base<udp_ch_t>;
using ch_op_t_udp   = ch_op_base<udp_ch_t>;
using recv_cb_t_que = recv_cb_base<udp_que_t>;
using ch_op_t_que   = ch_op_base<udp_que_t>;

// 探测一个空闲 UDP 端口：bind port 0 → 读回端口 → 关闭 fd 归还。
// 调用方应在此之后立刻 init_ch 抢占该端口（同进程测试环境无竞争方）。
int probe_udp_port() {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    if (::bind(fd, (struct sockaddr*)&sa, sizeof(sa)) != 0) { ::close(fd); return -1; }
    socklen_t slen = sizeof(sa);
    ::getsockname(fd, (struct sockaddr*)&sa, &slen);
    int port = ntohs(sa.sin_port);
    ::close(fd);
    return port;
}

void fill_udp_attr(aio_attr &ba, channel_attr &ca, int maxlen = 4096) {
    std::memset(&ba, 0, sizeof(ba));
    ba.maxmsglen = maxlen;
    ba.oncerecvlen = maxlen;
    ba.buf_size = 4096;
    ba.dispatch_zero_copy = 0;
    ba.heartinterval = 0;

    std::memset(&ca, 0, sizeof(ca));
    ca.family = CHANNEL_FAMILY_IPV4;
    ca.sendrecvtime = 0;
    ca.sendsockbuflen = 0;
    ca.recvsockbuflen = 0;
    ca.tcpdelayack = 0;
    ca.localloop = 1;
}

// 本地 sender：独立的发送 socket（不与通道共用端口）
struct udp_sender {
    int fd = -1;
    bool open() { fd = ::socket(AF_INET, SOCK_DGRAM, 0); return fd >= 0; }
    bool send(int port, const char *msg) {
        struct sockaddr_in bsa;
        std::memset(&bsa, 0, sizeof(bsa));
        bsa.sin_family = AF_INET;
        bsa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bsa.sin_port = htons(port);
        return ::sendto(fd, msg, std::strlen(msg), 0,
                        (struct sockaddr*)&bsa, sizeof(bsa)) == (ssize_t)std::strlen(msg);
    }
    ~udp_sender() { if (fd >= 0) ::close(fd); }
};

void fill_local_addrs(csock_addr &local, csock_addr &dummy_remote, int port) {
    std::strncpy(local.ip, "127.0.0.1", sizeof(local.ip) - 1);
    local.ip[sizeof(local.ip) - 1] = '\0';
    local.port = port;
    // aio_udp::init_ch 要求 premote 不 NULL（即使是 recv-only），传 dummy
    std::strncpy(dummy_remote.ip, "127.0.0.1", sizeof(dummy_remote.ip) - 1);
    dummy_remote.ip[sizeof(dummy_remote.ip) - 1] = '\0';
    dummy_remote.port = 1;
}

} // namespace

// 1. udp_buf_ch init + close
TEST(aio_udp, buf_init_close) {
    mthread_guard mt;
    mt.init();
    ASSERT_TRUE(mt.ok());

    int port = probe_udp_port();
    ASSERT_TRUE(port > 0);

    aio_attr ba;
    channel_attr ca;
    fill_udp_attr(ba, ca, 256);

    recv_cb_t_udp rcv;
    ch_op_t_udp cop;
    udp_ch_t ch;

    csock_addr local, dummy_remote;
    fill_local_addrs(local, dummy_remote, port);

    ASSERT_EQ(ch.init_ch(ba, ca, 1, 0, &rcv, &cop, &dummy_remote, &local), 0);
    EXPECT_TRUE(ch.is_work());
    ch.close_ch();
    EXPECT_TRUE(cop.wait_closed(2000));
}

// 2. send/recv: aio_udp 单线程收，用 raw 发一条
TEST(aio_udp, send_recv_short) {
    mthread_guard mt;
    mt.init();
    ASSERT_TRUE(mt.ok());

    int port = probe_udp_port();
    ASSERT_TRUE(port > 0);

    aio_attr ba;
    channel_attr ca;
    fill_udp_attr(ba, ca, 256);

    recv_cb_t_udp rcv;
    ch_op_t_udp cop;
    udp_ch_t ch;

    csock_addr local, dummy_remote;
    fill_local_addrs(local, dummy_remote, port);

    ASSERT_EQ(ch.init_ch(ba, ca, 1, 0, &rcv, &cop, &dummy_remote, &local), 0);
    EXPECT_EQ(ch.start_ch(&mt.t), 0);

    udp_sender sender;
    ASSERT_TRUE(sender.open());
    const char* msg = "aio-udp-short";
    EXPECT_TRUE(sender.send(port, msg));

    EXPECT_TRUE(rcv.wait_for(1, 2000));
    std::lock_guard<std::mutex> lk(rcv.mtx);
    EXPECT_EQ(rcv.last_msg, std::string(msg));

    ch.close_ch();
    EXPECT_TRUE(cop.wait_closed(2000));
}

// 3. aio_udp<aio_recv_que>（udp_que_ch）：零拷贝风格 —— 验证类型匹配的版本
//    因为 aio_recv_mtu_pool 模板实例化触发 take 失败 bug，跳过 udp_mtu_pool_ch 测试。
TEST(aio_udp, recv_que_zero_copy) {
    mthread_guard mt;
    mt.init();
    ASSERT_TRUE(mt.ok());

    int port = probe_udp_port();
    ASSERT_TRUE(port > 0);

    aio_attr ba;
    channel_attr ca;
    fill_udp_attr(ba, ca, 256);

    recv_cb_t_que rcv;
    ch_op_t_que cop;
    udp_que_t ch;

    csock_addr local, dummy_remote;
    fill_local_addrs(local, dummy_remote, port);

    ASSERT_EQ(ch.init_ch(ba, ca, 1, 0, &rcv, &cop, &dummy_remote, &local), 0);
    ASSERT_EQ(ch.start_ch(&mt.t), 0);

    udp_sender sender;
    ASSERT_TRUE(sender.open());
    const char* msg = "udp-que";
    EXPECT_TRUE(sender.send(port, msg));

    EXPECT_TRUE(rcv.wait_for(1, 2000));
    std::lock_guard<std::mutex> lk(rcv.mtx);
    EXPECT_EQ(rcv.last_msg, std::string(msg));

    ch.close_ch();
    EXPECT_TRUE(cop.wait_closed(2000));
}

// 4. close 干净：不崩溃，closed 回调触发
TEST(aio_udp, close_clean) {
    mthread_guard mt;
    mt.init();
    ASSERT_TRUE(mt.ok());

    int port = probe_udp_port();
    ASSERT_TRUE(port > 0);

    aio_attr ba;
    channel_attr ca;
    fill_udp_attr(ba, ca, 256);

    recv_cb_t_udp rcv;
    ch_op_t_udp cop;
    udp_ch_t ch;

    csock_addr local, dummy_remote;
    fill_local_addrs(local, dummy_remote, port);

    ASSERT_EQ(ch.init_ch(ba, ca, 1, 0, &rcv, &cop, &dummy_remote, &local), 0);
    ch.close_ch();
    EXPECT_TRUE(cop.wait_closed(2000));
}

// 5. 丢包容错：先不调 start_ch，发几条再启动
TEST(aio_udp, dropped_packets_handled) {
    mthread_guard mt;
    mt.init();
    ASSERT_TRUE(mt.ok());

    int port = probe_udp_port();
    ASSERT_TRUE(port > 0);

    aio_attr ba;
    channel_attr ca;
    fill_udp_attr(ba, ca, 256);

    recv_cb_t_udp rcv;
    ch_op_t_udp cop;
    udp_ch_t ch;

    csock_addr local, dummy_remote;
    fill_local_addrs(local, dummy_remote, port);

    ASSERT_EQ(ch.init_ch(ba, ca, 1, 0, &rcv, &cop, &dummy_remote, &local), 0);

    udp_sender sender;
    ASSERT_TRUE(sender.open());
    for (int i = 0; i < 5; ++i) {
        EXPECT_TRUE(sender.send(port, "drop-test"));
    }
    ASSERT_EQ(ch.start_ch(&mt.t), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ch.close_ch();
    EXPECT_TRUE(cop.wait_closed(2000));
}
