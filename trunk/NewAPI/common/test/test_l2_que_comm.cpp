// test_l2_que_comm.cpp —— L2 que_comm 队列公共定义 单元测试
//
// 测试目标: 验证 que_comm.h 跨队列共享的契约常量与 POD 类型约束。
//   - QUE_USER_DATA_LEN=48：每条定长队列条目尾部的 user_data 字段长度（API 契约）
//   - QUE_LOOP_BUSY_COUNT：CPU_PAUSE 忙等循环计数器（>0 即有效）
//   - que_fixed_it<V>：定长队列条目容器，含 V 数据 + next_free 链 + tail user_data；
//     默认 alignas(8)，sizeof/alignof/trivial/standard_layout 都受契约约束
// 测试场景覆盖:
//   1. user_data_len_constant —— QUE_USER_DATA_LEN 必须为 48
//   2. fixed_it_aligned_8 —— que_fixed_it<int/int64/double> alignof ≥ 8
//   3. fixed_it_size_includes_padding —— sizeof(que_fixed_it<V>) ≥ sizeof(V)
//   4. fixed_it_is_trivial —— is_trivial / is_standard_layout 都为 true（POD）
//   5. busy_count_constant —— QUE_LOOP_BUSY_COUNT > 0
// 测试类型: 正常路径
//
#include "lbtest.h"
#include "que_comm.h"
#include "comm_sys.h"

#include <cstdint>
#include <type_traits>

using namespace lb_common;

TEST(que_comm, user_data_len_constant) {
    // QUE_USER_DATA_LEN 必须是 48（API 契约）
    EXPECT_EQ((int)QUE_USER_DATA_LEN, 48);
}

TEST(que_comm, fixed_it_aligned_8) {
    // 默认情况下 que_fixed_it<V> 应至少 8 字节对齐
    EXPECT_GE((int)alignof(que_fixed_it<int>), 8);
    EXPECT_GE((int)alignof(que_fixed_it<int64>), 8);
    EXPECT_GE((int)alignof(que_fixed_it<double>), 8);
}

TEST(que_comm, fixed_it_size_includes_padding) {
    // 因为 alignas(8)，sizeof 必须 >= sizeof(V)，且向 8 的倍数对齐
    EXPECT_GE((int)sizeof(que_fixed_it<int>), (int)sizeof(int));
    EXPECT_GE((int)sizeof(que_fixed_it<int64>), (int)sizeof(int64));
}

TEST(que_comm, fixed_it_is_trivial) {
    // POD/trivial 保证：可以 memcpy、可以用 offsetof
    EXPECT_TRUE(std::is_trivial<que_fixed_it<int>>::value);
    EXPECT_TRUE(std::is_trivial<que_fixed_it<int64>>::value);
    EXPECT_TRUE(std::is_standard_layout<que_fixed_it<int>>::value);
}

TEST(que_comm, busy_count_constant) {
    // QUE_LOOP_BUSY_COUNT 应是正数
    EXPECT_GT((int)QUE_LOOP_BUSY_COUNT, 0);
}
