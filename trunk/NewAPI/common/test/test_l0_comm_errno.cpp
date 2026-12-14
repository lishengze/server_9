// test_l0_comm_errno.cpp —— L0 错误码体系与 lb_comm_err 结构 单元测试
//
// 测试目标: 验证 comm_errno.h 的错误码契约与 lb_comm_err 转换函数。
//   - LBERR_* 范围 -1..-39 共 39 个负值错误码 + 0 成功
//   - perror_lb(o_errmsg, err_code) 把负值错误码翻译为人类可读中文消息，
//     并自动 strerror() 拼接 errno 文本到 err_msg
//   - lb_comm_err::clear() 把 err_code/err_msg_len 置 0，err_msg[0] 置 \0
// 测试场景覆盖:
//   1. perror_lb_mem_alloc_fail —— 已知错误码 LBERR_MEM_ALLOC_FAIL 翻译后 err_msg 非空
//   2. clear_resets_fields —— clear() 后 err_code/err_msg_len=0、err_msg[0]=\0
//   3. err_code_zero_is_success —— 成功码 0 翻译后消息含"成功"且 err_msg_len>0
//   4. unknown_error_codes —— -40 / -100 / INT_MIN 未知错误码走"未知错误"分支
//   5. all_lberr_codes_fill_msg —— -1..-39 全 39 个错误码都填入非空 err_msg
//   6. errno_appends_sys_msg —— 设置 errno=ENOENT，perror_lb 拼接 ",No such file" 后缀
// 测试类型: 正常路径 / 边界条件 / 错误码
//
#include "lbtest.h"
#include "comm_errno.h"

#include <cerrno>
#include <climits>
#include <cstring>

using namespace lb_common;

TEST(comm_errno, perror_lb_mem_alloc_fail) {
    lb_comm_err e;
    e.clear();
    perror_lb(e, LBERR_MEM_ALLOC_FAIL);
    EXPECT_EQ(e.err_code, LBERR_MEM_ALLOC_FAIL);
    EXPECT_TRUE(e.err_msg_len > 0);
    EXPECT_TRUE(e.err_msg[0] != '\0');
}

TEST(comm_errno, clear_resets_fields) {
    lb_comm_err e;
    perror_lb(e, LBERR_OBJ_OPEN_FAIL);
    EXPECT_TRUE(e.err_msg_len > 0);
    e.clear();
    EXPECT_EQ(e.err_code, 0);
    EXPECT_EQ(e.err_msg_len, 0);
    EXPECT_EQ(e.err_msg[0], '\0');
    EXPECT_EQ((int)std::strlen(e.err_msg), 0);
}

TEST(comm_errno, err_code_zero_is_success) {
    lb_comm_err e;
    e.clear();
    perror_lb(e, 0);
    EXPECT_EQ(e.err_code, 0);
    EXPECT_TRUE(e.err_msg_len > 0);
    // 成功消息
    EXPECT_TRUE(std::strstr(e.err_msg, "\xe6\x88\x90\xe5\x8a\x9f") != NULL); // "成功" UTF-8
}

TEST(comm_errno, unknown_error_codes) {
    lb_comm_err e;
    // err_code = -40 超出已知 -1..-39 范围，应走 "未知错误"
    e.clear();
    perror_lb(e, -40);
    EXPECT_EQ(e.err_code, -40);
    EXPECT_TRUE(e.err_msg_len > 0);
    EXPECT_TRUE(std::strstr(e.err_msg, "\xe6\x9c\xaa\xe7\x9f\xa5\xe9\x94\x99\xe8\xaf\xaf") != NULL);

    e.clear();
    perror_lb(e, -100);
    EXPECT_EQ(e.err_code, -100);
    EXPECT_TRUE(std::strstr(e.err_msg, "\xe6\x9c\xaa\xe7\x9f\xa5\xe9\x94\x99\xe8\xaf\xaf") != NULL);

    e.clear();
    perror_lb(e, INT_MIN);
    EXPECT_EQ(e.err_code, INT_MIN);
    EXPECT_TRUE(std::strstr(e.err_msg, "\xe6\x9c\xaa\xe7\x9f\xa5\xe9\x94\x99\xe8\xaf\xaf") != NULL);
}

TEST(comm_errno, all_lberr_codes_fill_msg) {
    // LBERR_ARGV_WRONG(-1) ~ LBERR_CH_LINK_BROKEN(-39) 都应填入非空 err_msg
    const int codes[] = {
        LBERR_ARGV_WRONG, LBERR_NOT_SUPPORT, LBERR_MEM_ALLOC_FAIL,
        LBERR_ATTR_INIT_FAIL, LBERR_ATTR_GET_FAIL, LBERR_ATTR_SET_FAIL,
        LBERR_OBJ_OPEN_FAIL, LBERR_OBJ_INIT_FAIL, LBERR_OBJ_START_FAIL,
        LBERR_OBJ_STOP_FAIL, LBERR_OBJ_CLOSE_FAIL, LBERR_OBJ_HAVE_EXIST,
        LBERR_OBJ_NOT_HAVE, LBERR_OBJ_READ_FAIL, LBERR_OBJ_READ_PART,
        LBERR_OBJ_WRITE_FAIL, LBERR_OBJ_WRITE_PART, LBERR_OBJ_IS_EMPTY,
        LBERR_OBJ_IS_FULL, LBERR_OBJ_STATE_LIMIT, LBERR_OBJ_NUM_LIMIT,
        LBERR_OBJ_ADD_FAIL, LBERR_OBJ_MOD_FAIL, LBERR_OBJ_DEL_FAIL,
        LBERR_OBJ_FIND_FAIL, LBERR_OBJ_WAIT_FAIL, LBERR_TIME_WAIT_OUT,
        LBERR_TIME_TAKE_FAIL, LBERR_SHM_MAP_FAIL, LBERR_LOCK_NOT_CONSIST,
        LBERR_LOCK_NOT_RECOVER, LBERR_LOCK_TAKE_FAIL, LBERR_REF_ADD_FAIL,
        LBERR_CH_CONNECT_FAIL, LBERR_CH_LISTEN_FAIL, LBERR_CH_ACCEPT_FAIL,
        LBERR_CH_EPOLL_FAIL, LBERR_CH_BIND_FAIL, LBERR_CH_LINK_BROKEN,
    };
    int count = (int)(sizeof(codes) / sizeof(codes[0]));
    EXPECT_EQ(count, 39);
    for (int i = 0; i < count; ++i) {
        lb_comm_err e;
        e.clear();
        perror_lb(e, codes[i]);
        EXPECT_EQ(e.err_code, codes[i]);
        EXPECT_TRUE(e.err_msg_len > 0);
        EXPECT_TRUE(e.err_msg[0] != '\0');
    }
}

TEST(comm_errno, errno_appends_sys_msg) {
    // 设置 errno=ENOENT，perror_lb 应把 "No such file..." 拼接到 err_msg 后
    int saved = errno;
    errno = ENOENT;
    lb_comm_err e;
    e.clear();
    perror_lb(e, LBERR_OBJ_OPEN_FAIL);
    EXPECT_EQ(e.err_code, LBERR_OBJ_OPEN_FAIL);
    // 应包含 ",No such file" 后缀（中文消息 + 逗号 + strerror(ENOENT)）
    EXPECT_TRUE(std::strstr(e.err_msg, ",No such file") != NULL);
    errno = saved;
}
