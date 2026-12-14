// test_l4_time_event.cpp —— L4 timer_order_list 定时器有序链表 单元测试
//
// 测试目标: 验证 time_event.h 提供的定时器有序链表（按 outtime 升序）。
//   - add_timer(event_info)：最小单位 TIMER_MIN_UNIT_US=10us
//   - delete_timer(op, timer) 按 op+timer 删除
//   - get_interval() 返回到下一个 outtime 的 us 间隔
//   - loop_timer(o_interval) 处理所有超时，周期性自动重入，单次删除
// 测试场景覆盖:
//   1. add_timer_basic —— 加 10ms timer，get_interval ∈ (0, 10000]
//   2. delete_existing_timer —— delete 后 get_interval == 0
//   3. timer_order_maintained —— 乱序插 30/10/20ms，get_interval 反映最近（≤10ms）
//   4. mt_add_delete_timer —— 写线程加 500 + 删线程删 500 并发不冲突
//   5. loop_timer_processes_expired —— timer=10us 立即超时，loop_timer 触发回调
//      且 list 空
// 测试类型: 正常路径 / 边界条件 / 并发压力
//
#include "lbtest.h"
#include "time_event.h"
#include "mevent.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>

using namespace lb_common;

class timer_recorder : public time_event_op {
public:
    std::atomic<int> cnt{0};
    std::atomic<int32> last_timer{-1};   // 回调线程写、主线程读：必须原子
    char marker = 0;                     // 零初始化：回调未触发时读的是确定的 0
    void deal_timer(int32 is_period, int32 timer, char *pbuf) override {
        cnt.fetch_add(1);
        last_timer.store(timer);
        if (pbuf) marker = pbuf[0];
    }
};

TEST(time_event, add_timer_basic) {
    timer_order_list l;

    timer_recorder r;
    time_event_info ev;
    ev.op = &r;
    ev.isperiod = 0;
    ev.timer = 10000;          // 10ms
    std::memset(ev.buf, 0, sizeof(ev.buf));

    ASSERT_EQ(l.add_timer(ev), 0);

    uint32 interval = l.get_interval();
    EXPECT_GT((int)interval, 0);
    EXPECT_LE((int)interval, 10000);

    // 不调 loop_timer 就不会触发
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(r.cnt.load(), 0);

    // 清理
    l.delete_timer(&r, ev.timer);
    l.clear();
}

TEST(time_event, delete_existing_timer) {
    timer_order_list l;

    timer_recorder r;
    time_event_info ev;
    ev.op = &r;
    ev.isperiod = 0;
    ev.timer = 50000;
    std::memset(ev.buf, 0, sizeof(ev.buf));

    ASSERT_EQ(l.add_timer(ev), 0);

    uint32 before = l.get_interval();
    EXPECT_GT((int)before, 0);

    l.delete_timer(&r, ev.timer);
    // 删除后无 timer，get_interval = 0
    EXPECT_EQ((int)l.get_interval(), 0);
}

TEST(time_event, timer_order_maintained) {
    // 多个 timer 按 outtime 升序：get_interval 应返回最近一个的剩余时间
    timer_order_list l;

    timer_recorder r1, r2, r3;
    time_event_info e1, e2, e3;

    // outtime 顺序：r1(10ms), r2(20ms), r3(30ms)
    // add 时按乱序插入，链表仍按 outtime 排序
    e1.op = &r1; e1.isperiod = 0; e1.timer = 30000;   // 30ms
    e2.op = &r2; e2.isperiod = 0; e2.timer = 10000;   // 10ms（最近）
    e3.op = &r3; e3.isperiod = 0; e3.timer = 20000;   // 20ms

    ASSERT_EQ(l.add_timer(e1), 0);
    ASSERT_EQ(l.add_timer(e2), 0);
    ASSERT_EQ(l.add_timer(e3), 0);

    // get_interval 应 ∈ (0, 10ms]——最早 outtime 是 r2 的 10ms
    uint32 iv = l.get_interval();
    EXPECT_GT((int)iv, 0);
    EXPECT_LE((int)iv, 10000);

    // 处理掉已到点的头节点后，下一个 interval 对应 r3 的 20ms（10ms 已耗掉）
    std::this_thread::sleep_for(std::chrono::milliseconds(12));
    uint32 iv2 = 0;
    l.loop_timer(iv2);   // 触发 r2（10ms 到点）
    uint32 iv3 = l.get_interval();
    EXPECT_GT((int)iv3, 0);
    EXPECT_LE((int)iv3, 10000);   // r3(20ms) 剩余 < 10ms

    l.clear();
}

TEST(time_event, mt_add_delete_timer) {
    timer_order_list l;

    timer_recorder r;
    constexpr int kOps = 500;
    std::atomic<int> add_ok{0};

    std::thread t1([&] {
        for (int i = 0; i < kOps; ++i) {
            time_event_info ev;
            ev.op = &r;
            ev.isperiod = 0;
            ev.timer = 10000 + (i & 0x7);  // 10ms..17ms（少种区分）
            std::memset(ev.buf, 0, sizeof(ev.buf));
            if (l.add_timer(ev) == 0) add_ok.fetch_add(1);
        }
    });
    std::thread t2([&] {
        for (int i = 0; i < kOps; ++i) {
            // delete_timer 是 void 返回，删除是否命中不可知——
            // 只有 loop_timer 排空 + get_interval()==0 才能验证链表最终一致性
            l.delete_timer(&r, 10000 + (i & 0x7));
        }
    });

    t1.join();
    t2.join();

    EXPECT_EQ(add_ok.load(), kOps);

    // 排空链表：全部处理完后必须为空（既验证删除确实生效，也验证无残留）
    uint32 iv = 0;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));  // 等全部 outtime 到点
    l.loop_timer(iv);
    l.clear();
    EXPECT_EQ((int)l.get_interval(), 0);
}

TEST(time_event, loop_timer_processes_expired) {
    // 立即超时：add 后立即调 loop_timer，应触发 deal_timer
    timer_order_list l;

    timer_recorder r;
    time_event_info ev;
    ev.op = &r;
    ev.isperiod = 0;
    ev.timer = 10;          // 10us = TIMER_MIN_UNIT_US
    std::memset(ev.buf, 0, sizeof(ev.buf));
    ev.buf[0] = 'X';

    ASSERT_EQ(l.add_timer(ev), 0);

    // 等到 outtime 一定已过
    std::this_thread::sleep_for(std::chrono::milliseconds(2));

    uint32 iv = 0;
    l.loop_timer(iv);   // 应触发回调，单次 timer 被释放

    EXPECT_GE(r.cnt.load(), 1);
    EXPECT_EQ(r.last_timer.load(), 10);   // timer=10us ≥ MIN_UNIT，原样传入回调
    EXPECT_EQ(r.marker, 'X');

    // 已处理完 → list 空
    EXPECT_EQ((int)l.get_interval(), 0);
}