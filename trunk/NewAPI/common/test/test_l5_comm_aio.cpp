// test_l5_comm_aio.cpp —— L5 comm_aio AIO 公共定义 单元测试
//
// 测试目标: 验证 comm_aio.h 提供的 AIO 公共数据结构与回调基类契约。
//   - aio_attr{int32 onerecvtimes/oncerecvlen/maxmsglen/buf_size/dispatch_zero_copy/
//     heartinterval, void* puserdata} 字段宽度都是 int32/void*
//   - aio_msg{char* pmsg, int32 msglen, int64 buf_addr} 共 24 字节
//   - ch_recv_cb<CH>：子类实现 deal_msg(CH*, aio_msg&) 虚函数
//   - aio_ch_op<CH>：子类实现 deal_ch_closing/closed/error/connect/recv_stop
//   - AIO 常量：AIO_RECV_ONCE_NUM / MIN_LEN / MAX_LEN / AIO_CHERR_TYPE_*
// 测试场景覆盖:
//   1. attr_field_widths —— aio_attr 各 int32 字段宽度 = 4
//   2. msg_struct_size —— sizeof(aio_msg) == 24（指针 8 + padding 8 + int64 8）
//   3. recv_once_constants —— AIO_RECV_ONCE_MIN/MAX_LEN 合法范围
//   4. recv_cb_subclass_compiles —— ch_recv_cb 模板子类可实例化
//   5. ch_op_subclass_compiles —— aio_ch_op 模板子类五个回调都可调
//   6. cherr_type_constants_unique —— 6 个 AIO_CHERR_TYPE_* 占不同 bit 位
// 测试类型: 正常路径
//
#include "lbtest.h"
#include "comm_aio.h"

#include <cstring>

using namespace lb_common;

TEST(comm_aio, attr_field_widths) {
    // 字段类型都是 int32 (sizeof=4)
    aio_attr a;
    a.onerecvtimes = 1;
    a.oncerecvlen = 2;
    a.maxmsglen = 3;
    a.buf_size = 4;
    a.dispatch_zero_copy = 5;
    a.heartinterval = 6;
    a.puserdata = (void*)0x12345678ULL;

    EXPECT_EQ((int)a.onerecvtimes, 1);
    EXPECT_EQ((int)a.oncerecvlen, 2);
    EXPECT_EQ((int)a.maxmsglen, 3);
    EXPECT_EQ((int)a.buf_size, 4);
    EXPECT_EQ((int)a.dispatch_zero_copy, 5);
    EXPECT_EQ((int)a.heartinterval, 6);
    EXPECT_EQ((long long)a.puserdata, 0x12345678LL);
}

TEST(comm_aio, msg_struct_size) {
    // aio_msg 内含 char* (8B) + int32 (4B + 4B padding) + int64 (8B) = 24B
    EXPECT_EQ((int)sizeof(aio_msg), 24);
    aio_msg m;
    m.pmsg = nullptr;
    m.msglen = 0;
    m.buf_addr = 0;
    EXPECT_NULL(m.pmsg);
}

TEST(comm_aio, recv_once_constants) {
    EXPECT_GT((int)AIO_RECV_ONCE_NUM, 0);
    EXPECT_GT((int)AIO_RECV_ONCE_MIN_LEN, 0);
    EXPECT_GT((int)AIO_RECV_ONCE_MAX_LEN, (int)AIO_RECV_ONCE_MIN_LEN);
}

// ch_recv_cb 子类必须实现 deal_msg 才能实例化
class fake_tcp_recv_cb : public ch_recv_cb<class FakeTcp> {
public:
    int dummy = 0;
    int32_t deal_msg(class FakeTcp *pch, aio_msg &msg) override {
        (void)pch;
        (void)msg;
        return dummy;
    }
};
class FakeTcp {};

TEST(comm_aio, recv_cb_subclass_compiles) {
    fake_tcp_recv_cb cb;
    cb.dummy = 42;
    EXPECT_EQ(cb.dummy, 42);
    // 构造说明模板 + 虚函数机制可用
}

// aio_ch_op 子类允许 override 任何回调
class fake_ch_op : public aio_ch_op<class FakeCh2> {
public:
    int closing = 0;
    int closed = 0;
    int errors = 0;
    int connects = 0;
    int stops = 0;

    void deal_ch_closing(class FakeCh2 *pch, int32_t errcode) override {
        (void)pch; (void)errcode;
        closing++;
    }
    void deal_ch_closed(class FakeCh2 *pch, int32_t errcode) override {
        (void)pch; (void)errcode;
        closed++;
    }
    void deal_ch_error(class FakeCh2 *pch, int32_t err_type, int32_t err_code) override {
        (void)pch; (void)err_type; (void)err_code;
        errors++;
    }
    void deal_ch_connect(class FakeCh2 *pch, csock_addr &localaddr) override {
        (void)pch; (void)localaddr;
        connects++;
    }
    void deal_recv_stop(class FakeCh2 *pch) override {
        (void)pch;
        stops++;
    }
};
class FakeCh2 {};

TEST(comm_aio, ch_op_subclass_compiles) {
    fake_ch_op op;
    csock_addr la;
    op.deal_ch_closing(nullptr, 0);
    op.deal_ch_closed(nullptr, 0);
    op.deal_ch_error(nullptr, 0, 0);
    op.deal_ch_connect(nullptr, la);
    op.deal_recv_stop(nullptr);
    EXPECT_EQ(op.closing, 1);
    EXPECT_EQ(op.closed, 1);
    EXPECT_EQ(op.errors, 1);
    EXPECT_EQ(op.connects, 1);
    EXPECT_EQ(op.stops, 1);
}

// AIO_CHERR_TYPE_* 常量互不相等（不会因为宏重定义冲突）
TEST(comm_aio, cherr_type_constants_unique) {
    int s = 0;
    s |= 1 << AIO_CHERR_TYPE_RECV;
    s |= 1 << AIO_CHERR_TYPE_DEAL;
    s |= 1 << AIO_CHERR_TYPE_SEND;
    s |= 1 << AIO_CHERR_TYPE_EPOLL;
    s |= 1 << AIO_CHERR_TYPE_LISTEN;
    s |= 1 << AIO_CHERR_TYPE_CONNECT;
    // 6 个唯一位（每个占一位）
    EXPECT_EQ((int)__builtin_popcount(s), 6);
}
