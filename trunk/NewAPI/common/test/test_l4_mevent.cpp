// test_l4_mevent.cpp —— L4 event_op / time_event_op 抽象基类 单元测试
//
// 测试目标: 验证 mevent.h 提供的两个事件回调抽象基类与对应 POD 数据结构。
//   - event_op：deal(char *pbuf) 虚函数，对应 event_info{op*, char buf[56]} POD
//   - time_event_op：deal_timer(int32 is_period, int32 timer_us, char *pbuf) 虚函数，
//     对应 time_event_info{op*, int32 isperiod, int32 timer, char buf[48]} POD
//   - buf 长度是 API 固定常量（56/48）
// 测试场景覆盖:
//   1. event_op_subclass_counts_calls —— deal 调 3 次（含 nullptr），call_count=3
//   2. event_info_size_and_layout —— sizeof(event_info) == sizeof(op*) + 56
//   3. time_event_op_subclass_counts_calls —— deal_timer 单次/周期性分别被调
//   4. time_event_info_size_and_layout —— sizeof(time_event_info) == op* + 4 + 4 + 48
//   5. virtual_dispatch_via_base_pointer —— 基类指针虚函数分派正确
//   6. time_virtual_dispatch_via_base_pointer —— time 基类指针虚函数分派正确
// 测试类型: 正常路径
//
#include "lbtest.h"
#include "mevent.h"

#include <cstring>

using namespace lb_common;

// ---------- event_op 子类 ----------
class counter_event_op : public event_op {
public:
    int call_count = 0;
    char last_buf[64];
    void deal(char *pbuf) override {
        ++call_count;
        if (pbuf) std::strncpy(last_buf, pbuf, sizeof(last_buf) - 1);
    }
};

// ---------- time_event_op 子类 ----------
class counter_time_event_op : public time_event_op {
public:
    int call_count = 0;
    int32 last_isperiod = -1;
    int32 last_timer = -1;
    char last_buf[64];
    void deal_timer(int32 is_period, int32 timer, char *pbuf) override {
        ++call_count;
        last_isperiod = is_period;
        last_timer = timer;
        if (pbuf) std::strncpy(last_buf, pbuf, sizeof(last_buf) - 1);
    }
};

TEST(mevent, event_op_subclass_counts_calls) {
    counter_event_op op;
    char buf1[] = "hello";
    char buf2[] = "world";
    op.deal(buf1);
    op.deal(buf2);
    op.deal(nullptr);
    EXPECT_EQ(op.call_count, 3);
    EXPECT_STREQ(op.last_buf, "world");
}

TEST(mevent, event_info_size_and_layout) {
    // event_info 必须 POD，含 op 指针 + 56 字节 buf
    EXPECT_EQ((int)sizeof(event_info), (int)(sizeof(event_op *) + 56));
    event_info ei;
    std::memset(&ei, 0, sizeof(ei));
    counter_event_op op;
    ei.op = &op;
    std::strcpy(ei.buf, "payload");
    EXPECT_EQ(ei.op, &op);
    EXPECT_STREQ(ei.buf, "payload");
    // 56 字节固定缓冲
    EXPECT_EQ((int)sizeof(ei.buf), 56);
}

TEST(mevent, time_event_op_subclass_counts_calls) {
    counter_time_event_op top;
    char buf[] = "tick";
    top.deal_timer(1, 1000, buf);    // 周期性, timer=1000us
    top.deal_timer(0, 2000, nullptr); // 单次, timer=2000us
    EXPECT_EQ(top.call_count, 2);
    EXPECT_EQ(top.last_isperiod, 0);
    EXPECT_EQ(top.last_timer, 2000);
}

TEST(mevent, time_event_info_size_and_layout) {
    // time_event_info 必须 POD：op 指针 + isperiod + timer + 48 字节 buf
    EXPECT_EQ((int)sizeof(time_event_info),
              (int)(sizeof(time_event_op *) + sizeof(int32) + sizeof(int32) + 48));
    time_event_info tei;
    std::memset(&tei, 0, sizeof(tei));
    counter_time_event_op top;
    tei.op = &top;
    tei.isperiod = 1;
    tei.timer = 5000;
    std::strcpy(tei.buf, "tm");
    EXPECT_EQ(tei.op, &top);
    EXPECT_EQ(tei.isperiod, 1);
    EXPECT_EQ(tei.timer, 5000);
    EXPECT_EQ((int)sizeof(tei.buf), 48);
}

TEST(mevent, virtual_dispatch_via_base_pointer) {
    // 用基类指针调用 deal，确认虚函数分派正确
    counter_event_op op;
    event_op *base = &op;
    char buf[] = "dispatched";
    base->deal(buf);
    EXPECT_EQ(op.call_count, 1);
    EXPECT_STREQ(op.last_buf, "dispatched");
}

TEST(mevent, time_virtual_dispatch_via_base_pointer) {
    counter_time_event_op top;
    time_event_op *base = &top;
    char buf[] = "ticked";
    base->deal_timer(1, 100, buf);
    EXPECT_EQ(top.call_count, 1);
    EXPECT_EQ(top.last_timer, 100);
    EXPECT_STREQ(top.last_buf, "ticked");
}
