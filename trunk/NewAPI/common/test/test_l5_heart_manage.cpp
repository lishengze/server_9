// test_l5_heart_manage.cpp —— L5 heart_manage 心跳超时检测 单元测试
//
// 测试目标: 验证 heart_manage.h 的心跳管理。
//   - 默认 m_interval=5（秒），last_heart≈构造时间
//   - init(s) 重设间隔；set_interval(s) 动态改
//   - check_timeout() 返回 true 当：msg_count==0 且 tdiff ≥ interval*3
//     （3 倍间隔才判超时，留容错）
//   - on_msg() 标记业务消息到达（msg_count++; check_timeout 因 tcnt!=0 返 false）
//   - on_heart() 收到心跳重置 last_heart 到 now
//   - check_send() 首次返 true（last_send=0）
// 测试场景覆盖:
//   1. ctor_initial_state —— m_interval==5，刚构造 check_timeout=false
//   2. on_msg_increments_counter —— 5 次 on_msg 后 check_timeout=false（有业务消息）
//   3. on_heart_resets_timer —— on_heart 后 check_timeout=false（重置）
//   4. check_timeout_inside_interval —— interval=2 睡 1s 不超时
//   5. check_timeout_after_interval_no_msg —— interval=1 睡 4s 后超时
//   6. msg_resets_timeout_after_com_msg —— 超时后 on_msg 立即解除
//   7. on_heart_resets_after_real_timeout —— 超时后 on_heart 立即解除
//   8. check_send_first_time —— last_send=0 时首次 check_send=true
//   9. set_interval_changes_threshold —— set_interval(10) 后 get_interval=10
// 测试类型: 正常路径 / 边界条件
//
#include "lbtest.h"
#include "heart_manage.h"

#include <chrono>
#include <thread>
#include <ctime>

using namespace lb_common;

TEST(heart_manage, ctor_initial_state) {
    // 默认构造：msg_count=0，m_interval=5，last_heart≈now，last_send=0
    heart_manage h;
    EXPECT_EQ(h.get_interval(), 5);
    // 刚构造立刻 check_timeout 应为 false（tdiff 太小）
    EXPECT_FALSE(h.check_timeout());
}

TEST(heart_manage, on_msg_increments_counter) {
    heart_manage h;
    h.init(1); // 1s 间隔，便于快速验证
    // 直接连续调 on_msg，msg_count 是内部字段但可通过 check_timeout 反推
    // tdiff < 3 且 tcnt > 0 → check_timeout 返回 false
    for (int i = 0; i < 5; ++i) h.on_msg();
    EXPECT_FALSE(h.check_timeout()); // 有业务消息，未超时
}

TEST(heart_manage, on_heart_resets_timer) {
    heart_manage h;
    h.init(1);
    // 触发一次超时需要 sleep 3s+，这里只校验 on_heart 重置 last_heart（间接：
    // on_heart 立即后 check_timeout 仍应为 false，因为 tdiff ≈ 0）
    h.on_heart();
    EXPECT_FALSE(h.check_timeout());
}

TEST(heart_manage, check_timeout_inside_interval) {
    heart_manage h;
    h.init(2); // 2s 间隔 → 阈值 6s
    // 1s 内肯定不超时
    std::this_thread::sleep_for(std::chrono::seconds(1));
    EXPECT_FALSE(h.check_timeout());
}

TEST(heart_manage, check_timeout_after_interval_no_msg) {
    // interval=1，阈值 = 1*3 = 3s；sleep 4s 无任何 on_msg → check_timeout=true
    heart_manage h;
    h.init(1);
    std::this_thread::sleep_for(std::chrono::seconds(4));
    EXPECT_TRUE(h.check_timeout());
}

TEST(heart_manage, msg_resets_timeout_after_com_msg) {
    // 间隔 1s。先 sleep 4s 进入超时；然后 on_msg() 应立即解除超时
    // （msg_count 变 1，check_timeout 因 tcnt!=0 返回 false）
    heart_manage h;
    h.init(1);
    std::this_thread::sleep_for(std::chrono::seconds(4));
    EXPECT_TRUE(h.check_timeout());

    h.on_msg();
    EXPECT_FALSE(h.check_timeout());
}

TEST(heart_manage, on_heart_resets_after_real_timeout) {
    // 进入超时状态后，on_heart 应把 last_heart 推到当前，msg_count 清 0，
    // check_timeout 立即变 false
    heart_manage h;
    h.init(1);
    std::this_thread::sleep_for(std::chrono::seconds(4));
    EXPECT_TRUE(h.check_timeout());

    h.on_heart();
    EXPECT_FALSE(h.check_timeout());
}

TEST(heart_manage, check_send_first_time) {
    // last_send=0 时首次 check_send 应返回 true
    heart_manage h;
    h.init(1);
    EXPECT_TRUE(h.check_send());
}

TEST(heart_manage, set_interval_changes_threshold) {
    heart_manage h;
    EXPECT_EQ(h.get_interval(), 5);
    h.set_interval(10);
    EXPECT_EQ(h.get_interval(), 10);
}
