// test_api_misc - api 杂项单测（逻辑 seam，机制类「现实对象：无」）
//
// 三块：
// 1. api_config 补覆盖：既有 test/test_api_config.cpp 已测 int32/int8/net_addr/char* 四路 set、
//    need_multi_cust get、copy_from、validate 12 例组合矩阵——本文件不重复，补：
//    int16/int64/string/bool/map 重载正反例、未知属性名拒、属性类型不符拒（check_attr_type
//    负路径）、全部属性默认值回读、非法值钳制/拒绝语义、validate 地址缺失分支。
// 2. api_strerror：全部枚举值→文案非空且不落 default；抽钉精确文案；未知值→"unknown error"。
// 3. api_interface::create_instance（src/api_instance.cpp:42）错误码矩阵：
//    柜台类型×need_multi_cust×speed_link_type 非法组合→UNSUPPORT_COUNTER/UNSUPPORT_LINK/
//    CFG_INVALID/TRANS_TYPE/INVALID_PARAM 各分支；成功路径不测（init 会落盘写日志文件，
//    方案纸已裁）。
// 口径来源：方案纸 api/claude-task/2026-11-04-单测补齐.md（测试安排 test_api_misc 行）＋
// include/api_config.h / include/api_errno.h 接口契约。
// 链接策略：预编译库 lib/libg1api.so（socket-only 变体，无 HAS_TCPDIRECT——与 build 目录
// flags.make 核对一致）；tcpdirect 相关断言按 socket-only 变体钉现状。

#include "api_callback.h"
#include "api_config.h"
#include "api_errno.h"
#include "api_interface.h"
#include "order_trade_type.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <string>

using namespace lb_api;

static int g_failed = 0;
static int g_passed = 0;

#define CHECK_EQ(actual, expected, msg)                                        \
  do                                                                           \
  {                                                                            \
    if ((actual) == (expected))                                                \
    {                                                                          \
      ++g_passed;                                                              \
    }                                                                          \
    else                                                                       \
    {                                                                          \
      ++g_failed;                                                              \
      std::printf("FAIL: %s (line %d): expect %d, got %d\n", msg, __LINE__,    \
                  static_cast<int>(expected), static_cast<int>(actual));       \
    }                                                                          \
  } while (0)

#define CHECK_TRUE(actual, msg)                                                \
  do                                                                           \
  {                                                                            \
    if ((actual) ? true : false)                                               \
    {                                                                          \
      ++g_passed;                                                              \
    }                                                                          \
    else                                                                       \
    {                                                                          \
      ++g_failed;                                                              \
      std::printf("FAIL: %s (line %d): expect true, got false\n", msg,         \
                  __LINE__);                                                   \
    }                                                                          \
  } while (0)

#define CHECK_STR(actual, expected, msg)                                       \
  do                                                                           \
  {                                                                            \
    if (std::strcmp((actual), (expected)) == 0)                                \
    {                                                                          \
      ++g_passed;                                                              \
    }                                                                          \
    else                                                                       \
    {                                                                          \
      ++g_failed;                                                              \
      std::printf("FAIL: %s (line %d): expect \"%s\", got \"%s\"\n", msg,      \
                  __LINE__, (expected), (actual));                             \
    }                                                                          \
  } while (0)

static constexpr const char *UNKNOWN_ATTR = "no_such_attr";

// ---- 1. api_config 补覆盖 ----
/// int32 属性默认值用例行
/// 现实对象：无
struct int32_default_case
{
  const char *name;
  int32_t expect;
};

static void test_config_defaults()
{
  api_config *cfg = api_config::create_config();

  // int32 族默认值（api_config.h 属性名常量注释＋构造函数初值）
  const int32_default_case cases[] = {
      {config_name::fast_counter_type, 0},        // fixed_98 占位
      {config_name::need_multi_cust, 0},          // 不支持多客户
      {config_name::speed_link_type_name, 1},     // socket_single
      {config_name::callback_mode_name, 0},       // direct
      {config_name::send_poll_num, 6},
      {config_name::recv_poll_num, 4},
      {config_name::heartbeat_interval, 5},
      {config_name::speed_engine_cpu, -1},        // 不绑定
      {config_name::mgmt_engine_cpu, -1},
      {config_name::callback_thread_cpu, -1},
      {config_name::send_queue_size_mb, 2},
      {config_name::callback_queue_size_mb, 8},
      {config_name::callback_wait_ms, 100},
      {config_name::multi_io_wait_ms, 1},
      {config_name::agw_user_login_timeout, 10},
      {config_name::counter98_mode, 0},           // 同步登录
      {config_name::log_queue_size_mb, 8},
      {config_name::log_level, 1},                // 通知
  };
  for (const int32_default_case &c : cases)
  {
    int32_t v = -999;
    CHECK_EQ(cfg->get_attr(c.name, v), LBAPI_OK, "default get ret");
    CHECK_EQ(v, c.expect, "default value");
  }

  // int8 族默认值
  int8_t mkt = -1;
  CHECK_EQ(cfg->get_attr(config_name::market_type, mkt), LBAPI_OK, "default market_type ret");
  CHECK_EQ((int32_t)mkt, 0, "default market_type value");

  // string 族默认值（char* 与 std::string 两路 get）
  char buf[256];
  CHECK_EQ(cfg->get_attr(config_name::solarflare_iface, buf, sizeof(buf)), LBAPI_OK,
           "default solarflare_iface ret");
  CHECK_STR(buf, "", "default solarflare_iface");
  CHECK_EQ(cfg->get_attr(config_name::agw98_user, buf, sizeof(buf)), LBAPI_OK,
           "default agw98_user ret");
  CHECK_STR(buf, "", "default agw98_user");
  CHECK_EQ(cfg->get_attr(config_name::agw98_user_password, buf, sizeof(buf)), LBAPI_OK,
           "default agw98_user_password ret");
  CHECK_STR(buf, "", "default agw98_user_password");
  CHECK_EQ(cfg->get_attr(config_name::api_instance_name, buf, sizeof(buf)), LBAPI_OK,
           "default api_instance_name ret");
  CHECK_STR(buf, "", "default api_instance_name");
  std::string sdir;
  CHECK_EQ(cfg->get_attr(config_name::log_output_dir, sdir), LBAPI_OK,
           "default log_output_dir ret");
  CHECK_TRUE(sdir == std::string("./api_log"), "default log_output_dir value");

  // net_addr 族默认值（空 ip + 0 端口，四个地址同形）
  const char *addr_names[] = {
      config_name::speed_counter_addr,
      config_name::speed_counter_addr_bak,
      config_name::counter98_addr,
      config_name::counter98_addr_bak,
  };
  for (const char *name : addr_names)
  {
    net_addr a{"filled", -1};
    CHECK_EQ(cfg->get_attr(name, a), LBAPI_OK, "default addr ret");
    CHECK_STR(a.ip, "", "default addr ip");
    CHECK_EQ(a.port, 0, "default addr port");
  }

  // map 族默认值（空 map）
  std::map<uint16_t, int64_t> ms;
  CHECK_EQ(cfg->get_attr(config_name::counter98_report_sync, ms), LBAPI_OK,
           "default report_sync ret");
  CHECK_TRUE(ms.empty(), "default report_sync empty");

  api_config::destroy_config(cfg);
}

static void test_config_reserved_overloads()
{
  api_config *cfg = api_config::create_config();

  // 预留重载（int16/int64/bool）：对任何属性名恒 UNSUPPORTED_OP（不查属性表，钉现状）
  CHECK_EQ(cfg->set_attr(config_name::send_poll_num, static_cast<int16_t>(6)),
           LBAPI_ERR_UNSUPPORTED_OP, "set int16 reserved");
  CHECK_EQ(cfg->set_attr(config_name::send_poll_num, static_cast<int64_t>(6)),
           LBAPI_ERR_UNSUPPORTED_OP, "set int64 reserved");
  CHECK_EQ(cfg->set_attr(config_name::send_poll_num, true), LBAPI_ERR_UNSUPPORTED_OP,
           "set bool reserved");
  CHECK_EQ(cfg->set_attr(config_name::agw98_user, static_cast<int16_t>(6)),
           LBAPI_ERR_UNSUPPORTED_OP, "set int16 on string attr name");
  int16_t v16 = 0;
  int64_t v64 = 0;
  bool vb = false;
  CHECK_EQ(cfg->get_attr(config_name::send_poll_num, v16), LBAPI_ERR_UNSUPPORTED_OP,
           "get int16 reserved");
  CHECK_EQ(cfg->get_attr(config_name::send_poll_num, v64), LBAPI_ERR_UNSUPPORTED_OP,
           "get int64 reserved");
  CHECK_EQ(cfg->get_attr(config_name::send_poll_num, vb), LBAPI_ERR_UNSUPPORTED_OP,
           "get bool reserved");
  CHECK_EQ(cfg->get_attr(UNKNOWN_ATTR, v16), LBAPI_ERR_UNSUPPORTED_OP,
           "get int16 unknown attr (reserved, no table check)");

  // nullptr 属性名：全部重载 INVALID_PARAM
  CHECK_EQ(cfg->set_attr(nullptr, static_cast<int32_t>(1)), LBAPI_ERR_INVALID_PARAM,
           "set int32 null name");
  CHECK_EQ(cfg->set_attr(nullptr, static_cast<int8_t>(1)), LBAPI_ERR_INVALID_PARAM,
           "set int8 null name");
  CHECK_EQ(cfg->set_attr(nullptr, static_cast<int16_t>(1)), LBAPI_ERR_INVALID_PARAM,
           "set int16 null name");
  CHECK_EQ(cfg->set_attr(nullptr, static_cast<int64_t>(1)), LBAPI_ERR_INVALID_PARAM,
           "set int64 null name");
  CHECK_EQ(cfg->set_attr(nullptr, true), LBAPI_ERR_INVALID_PARAM, "set bool null name");
  CHECK_EQ(cfg->set_attr(nullptr, "x"), LBAPI_ERR_INVALID_PARAM, "set char* null name");
  CHECK_EQ(cfg->set_attr(nullptr, std::string("x")), LBAPI_ERR_INVALID_PARAM,
           "set string null name");
  CHECK_EQ(cfg->set_attr(nullptr, net_addr{"1.1.1.1", 1}), LBAPI_ERR_INVALID_PARAM,
           "set net_addr null name");
  {
    std::map<uint16_t, int64_t> m;
    CHECK_EQ(cfg->set_attr(nullptr, m), LBAPI_ERR_INVALID_PARAM, "set map null name");
  }
  {
    int16_t a = 0;
    int64_t b = 0;
    bool c = false;
    int8_t d = 0;
    int32_t e = 0;
    CHECK_EQ(cfg->get_attr(nullptr, a), LBAPI_ERR_INVALID_PARAM, "get int16 null name");
    CHECK_EQ(cfg->get_attr(nullptr, b), LBAPI_ERR_INVALID_PARAM, "get int64 null name");
    CHECK_EQ(cfg->get_attr(nullptr, c), LBAPI_ERR_INVALID_PARAM, "get bool null name");
    CHECK_EQ(cfg->get_attr(nullptr, d), LBAPI_ERR_INVALID_PARAM, "get int8 null name");
    CHECK_EQ(cfg->get_attr(nullptr, e), LBAPI_ERR_INVALID_PARAM, "get int32 null name");
  }

  api_config::destroy_config(cfg);
}

static void test_config_unknown_attr()
{
  api_config *cfg = api_config::create_config();

  // 未知属性名：各族 set/get 均 CFG_INVALID
  CHECK_EQ(cfg->set_attr(UNKNOWN_ATTR, static_cast<int32_t>(1)), LBAPI_ERR_CFG_INVALID,
           "set int32 unknown");
  CHECK_EQ(cfg->set_attr(UNKNOWN_ATTR, static_cast<int8_t>(1)), LBAPI_ERR_CFG_INVALID,
           "set int8 unknown");
  CHECK_EQ(cfg->set_attr(UNKNOWN_ATTR, "x"), LBAPI_ERR_CFG_INVALID, "set char* unknown");
  CHECK_EQ(cfg->set_attr(UNKNOWN_ATTR, std::string("x")), LBAPI_ERR_CFG_INVALID,
           "set string unknown");
  CHECK_EQ(cfg->set_attr(UNKNOWN_ATTR, net_addr{"1.1.1.1", 1}), LBAPI_ERR_CFG_INVALID,
           "set net_addr unknown");
  {
    std::map<uint16_t, int64_t> m;
    CHECK_EQ(cfg->set_attr(UNKNOWN_ATTR, m), LBAPI_ERR_CFG_INVALID, "set map unknown");
  }
  {
    int8_t a = 0;
    int32_t b = 0;
    char c[8];
    std::string d;
    net_addr e;
    std::map<uint16_t, int64_t> f;
    CHECK_EQ(cfg->get_attr(UNKNOWN_ATTR, a), LBAPI_ERR_CFG_INVALID, "get int8 unknown");
    CHECK_EQ(cfg->get_attr(UNKNOWN_ATTR, b), LBAPI_ERR_CFG_INVALID, "get int32 unknown");
    CHECK_EQ(cfg->get_attr(UNKNOWN_ATTR, c, sizeof(c)), LBAPI_ERR_CFG_INVALID,
             "get char* unknown");
    CHECK_EQ(cfg->get_attr(UNKNOWN_ATTR, d), LBAPI_ERR_CFG_INVALID, "get string unknown");
    CHECK_EQ(cfg->get_attr(UNKNOWN_ATTR, e), LBAPI_ERR_CFG_INVALID, "get net_addr unknown");
    CHECK_EQ(cfg->get_attr(UNKNOWN_ATTR, f), LBAPI_ERR_CFG_INVALID, "get map unknown");
  }

  api_config::destroy_config(cfg);
}

static void test_config_type_mismatch()
{
  api_config *cfg = api_config::create_config();

  // 属性类型不符（check_attr_type 负路径）：值类型与属性表登记类型错配 → TRANS_TYPE
  // int32 属性接错类型
  CHECK_EQ(cfg->set_attr(config_name::fast_counter_type, static_cast<int8_t>(1)),
           LBAPI_ERR_TRANS_TYPE, "int8 onto int32 attr");
  CHECK_EQ(cfg->set_attr(config_name::fast_counter_type, "gewei"), LBAPI_ERR_TRANS_TYPE,
           "char* onto int32 attr");
  CHECK_EQ(cfg->set_attr(config_name::fast_counter_type, net_addr{"1.1.1.1", 1}),
           LBAPI_ERR_TRANS_TYPE, "net_addr onto int32 attr");
  {
    std::map<uint16_t, int64_t> m;
    CHECK_EQ(cfg->set_attr(config_name::fast_counter_type, m), LBAPI_ERR_TRANS_TYPE,
             "map onto int32 attr");
  }
  // int8 属性（market_type）接错类型
  CHECK_EQ(cfg->set_attr(config_name::market_type, static_cast<int32_t>(101)),
           LBAPI_ERR_TRANS_TYPE, "int32 onto int8 attr");
  CHECK_EQ(cfg->set_attr(config_name::market_type, "SH"), LBAPI_ERR_TRANS_TYPE,
           "char* onto int8 attr");
  CHECK_EQ(cfg->set_attr(config_name::market_type, net_addr{"1.1.1.1", 1}),
           LBAPI_ERR_TRANS_TYPE, "net_addr onto int8 attr");
  {
    std::map<uint16_t, int64_t> m;
    CHECK_EQ(cfg->set_attr(config_name::market_type, m), LBAPI_ERR_TRANS_TYPE,
             "map onto int8 attr");
  }
  // string 属性接错类型
  CHECK_EQ(cfg->set_attr(config_name::agw98_user, static_cast<int32_t>(1)),
           LBAPI_ERR_TRANS_TYPE, "int32 onto string attr");
  CHECK_EQ(cfg->set_attr(config_name::agw98_user, static_cast<int8_t>(1)),
           LBAPI_ERR_TRANS_TYPE, "int8 onto string attr");
  CHECK_EQ(cfg->set_attr(config_name::agw98_user, net_addr{"1.1.1.1", 1}),
           LBAPI_ERR_TRANS_TYPE, "net_addr onto string attr");
  {
    std::map<uint16_t, int64_t> m;
    CHECK_EQ(cfg->set_attr(config_name::agw98_user, m), LBAPI_ERR_TRANS_TYPE,
             "map onto string attr");
  }
  // net_addr 属性接错类型
  CHECK_EQ(cfg->set_attr(config_name::counter98_addr, static_cast<int32_t>(1)),
           LBAPI_ERR_TRANS_TYPE, "int32 onto addr attr");
  CHECK_EQ(cfg->set_attr(config_name::counter98_addr, static_cast<int8_t>(1)),
           LBAPI_ERR_TRANS_TYPE, "int8 onto addr attr");
  CHECK_EQ(cfg->set_attr(config_name::counter98_addr, "10.1.1.1"), LBAPI_ERR_TRANS_TYPE,
           "char* onto addr attr");
  {
    std::map<uint16_t, int64_t> m;
    CHECK_EQ(cfg->set_attr(config_name::counter98_addr, m), LBAPI_ERR_TRANS_TYPE,
             "map onto addr attr");
  }
  // map 属性接错类型
  CHECK_EQ(cfg->set_attr(config_name::counter98_report_sync, static_cast<int32_t>(1)),
           LBAPI_ERR_TRANS_TYPE, "int32 onto map attr");
  CHECK_EQ(cfg->set_attr(config_name::counter98_report_sync, static_cast<int8_t>(1)),
           LBAPI_ERR_TRANS_TYPE, "int8 onto map attr");
  CHECK_EQ(cfg->set_attr(config_name::counter98_report_sync, "1:2"), LBAPI_ERR_TRANS_TYPE,
           "char* onto map attr");
  CHECK_EQ(cfg->set_attr(config_name::counter98_report_sync, net_addr{"1.1.1.1", 1}),
           LBAPI_ERR_TRANS_TYPE, "net_addr onto map attr");

  // get 侧类型不符
  {
    int8_t a = 0;
    int32_t b = 0;
    std::string c;
    net_addr d;
    std::map<uint16_t, int64_t> e;
    CHECK_EQ(cfg->get_attr(config_name::fast_counter_type, a), LBAPI_ERR_TRANS_TYPE,
             "get int8 from int32 attr");
    CHECK_EQ(cfg->get_attr(config_name::agw98_user, b), LBAPI_ERR_TRANS_TYPE,
             "get int32 from string attr");
    CHECK_EQ(cfg->get_attr(config_name::counter98_addr, c), LBAPI_ERR_TRANS_TYPE,
             "get string from addr attr");
    CHECK_EQ(cfg->get_attr(config_name::counter98_report_sync, b), LBAPI_ERR_TRANS_TYPE,
             "get int32 from map attr");
    CHECK_EQ(cfg->get_attr(config_name::market_type, d), LBAPI_ERR_TRANS_TYPE,
             "get net_addr from int8 attr");
  }

  api_config::destroy_config(cfg);
}

static void test_config_string_overload()
{
  api_config *cfg = api_config::create_config();

  // std::string 重载正向：set 后两路 get 均可回读
  CHECK_EQ(cfg->set_attr(config_name::solarflare_iface, std::string("eth0")), LBAPI_OK,
           "set string solarflare_iface");
  std::string s;
  CHECK_EQ(cfg->get_attr(config_name::solarflare_iface, s), LBAPI_OK,
           "get string solarflare_iface");
  CHECK_TRUE(s == std::string("eth0"), "string round-trip solarflare_iface");
  char buf[64];
  CHECK_EQ(cfg->get_attr(config_name::solarflare_iface, buf, sizeof(buf)), LBAPI_OK,
           "get char* solarflare_iface");
  CHECK_STR(buf, "eth0", "char* round-trip solarflare_iface");

  CHECK_EQ(cfg->set_attr(config_name::log_output_dir, std::string("/tmp/api_misc_log")),
           LBAPI_OK, "set string log_output_dir");
  CHECK_EQ(cfg->get_attr(config_name::log_output_dir, s), LBAPI_OK, "get string log_output_dir");
  CHECK_TRUE(s == std::string("/tmp/api_misc_log"), "string round-trip log_output_dir");

  // char* 重载负向：值空指针拒（属性名先过类型检查，故非 string 属性名先报 TRANS_TYPE）
  CHECK_EQ(cfg->set_attr(config_name::agw98_user, static_cast<const char *>(nullptr)),
           LBAPI_ERR_INVALID_PARAM, "set char* null value");

  // char* get 负向：出参空指针/缓冲长度<=0 拒
  CHECK_EQ(cfg->get_attr(config_name::agw98_user, nullptr, 64), LBAPI_ERR_INVALID_PARAM,
           "get char* null buf");
  CHECK_EQ(cfg->get_attr(config_name::agw98_user, buf, 0), LBAPI_ERR_INVALID_PARAM,
           "get char* zero buf_len");

  api_config::destroy_config(cfg);
}

static void test_config_map_overload()
{
  api_config *cfg = api_config::create_config();

  // map 重载正向：98 回报同步分区表 set/get 往返（含负值哨兵与最大分区号）
  std::map<uint16_t, int64_t> seed;
  seed[1] = 100;
  seed[2] = -1;
  seed[65535] = 9876543210LL;
  CHECK_EQ(cfg->set_attr(config_name::counter98_report_sync, seed), LBAPI_OK,
           "set map counter98_report_sync");
  std::map<uint16_t, int64_t> out;
  CHECK_EQ(cfg->get_attr(config_name::counter98_report_sync, out), LBAPI_OK,
           "get map counter98_report_sync");
  CHECK_TRUE(out == seed, "map round-trip counter98_report_sync");

  // copy_from 带走 map 属性（既有测试只核过 int32 属性的复制）
  api_config *dst = api_config::create_config();
  CHECK_EQ(dst->copy_from(*cfg), LBAPI_OK, "copy_from with map");
  std::map<uint16_t, int64_t> copied;
  CHECK_EQ(dst->get_attr(config_name::counter98_report_sync, copied), LBAPI_OK,
           "get copied map");
  CHECK_TRUE(copied == seed, "copied map value");
  api_config::destroy_config(dst);

  // 清空语义：空 map 覆盖旧值
  std::map<uint16_t, int64_t> empty;
  CHECK_EQ(cfg->set_attr(config_name::counter98_report_sync, empty), LBAPI_OK,
           "set empty map");
  CHECK_EQ(cfg->get_attr(config_name::counter98_report_sync, out), LBAPI_OK, "get after clear");
  CHECK_TRUE(out.empty(), "map cleared");

  api_config::destroy_config(cfg);
}

static void test_config_int8_and_clamp()
{
  api_config *cfg = api_config::create_config();

  // int8 重载正向：market_type 往返
  CHECK_EQ(cfg->set_attr(config_name::market_type, static_cast<int8_t>(102)), LBAPI_OK,
           "set int8 market_type");
  int8_t mkt = 0;
  CHECK_EQ(cfg->get_attr(config_name::market_type, mkt), LBAPI_OK, "get int8 market_type");
  CHECK_EQ((int32_t)mkt, 102, "int8 round-trip market_type");

  // 非法值钳制取默认（api_config.cpp 注释钉明的现状）
  CHECK_EQ(cfg->set_attr(config_name::send_poll_num, static_cast<int32_t>(0)), LBAPI_OK,
           "set send_poll_num=0 ret");
  int32_t v = 0;
  CHECK_EQ(cfg->get_attr(config_name::send_poll_num, v), LBAPI_OK, "get send_poll_num");
  CHECK_EQ(v, 6, "send_poll_num<=0 clamps to 6");
  CHECK_EQ(cfg->set_attr(config_name::recv_poll_num, static_cast<int32_t>(-3)), LBAPI_OK,
           "set recv_poll_num=-3 ret");
  CHECK_EQ(cfg->get_attr(config_name::recv_poll_num, v), LBAPI_OK, "get recv_poll_num");
  CHECK_EQ(v, 4, "recv_poll_num<=0 clamps to 4");
  CHECK_EQ(cfg->set_attr(config_name::heartbeat_interval, static_cast<int32_t>(0)), LBAPI_OK,
           "set heartbeat_interval=0 ret");
  CHECK_EQ(cfg->get_attr(config_name::heartbeat_interval, v), LBAPI_OK, "get heartbeat_interval");
  CHECK_EQ(v, 5, "heartbeat_interval<=0 clamps to 5");

  // 非法值直接拒绝（不静默改值，值保持原样）
  CHECK_EQ(cfg->set_attr(config_name::agw_user_login_timeout, static_cast<int32_t>(0)),
           LBAPI_ERR_CFG_INVALID, "agw_user_login_timeout=0 rejected");
  CHECK_EQ(cfg->get_attr(config_name::agw_user_login_timeout, v), LBAPI_OK,
           "get agw_user_login_timeout after reject");
  CHECK_EQ(v, 10, "agw_user_login_timeout keeps default after reject");
  CHECK_EQ(cfg->set_attr(config_name::counter98_mode, static_cast<int32_t>(2)),
           LBAPI_ERR_CFG_INVALID, "counter98_mode=2 rejected");
  CHECK_EQ(cfg->set_attr(config_name::counter98_mode, static_cast<int32_t>(1)), LBAPI_OK,
           "counter98_mode=1 accepted");
  CHECK_EQ(cfg->get_attr(config_name::counter98_mode, v), LBAPI_OK, "get counter98_mode");
  CHECK_EQ(v, 1, "counter98_mode=1 round-trip");

  api_config::destroy_config(cfg);
}

/// 造一份 validate 全过的基础配置（gewei 单客户＋独占 socket），再按用例挖空/改值
static api_config *make_valid_cfg()
{
  api_config *cfg = api_config::create_config();
  cfg->set_attr(config_name::fast_counter_type, static_cast<int32_t>(counter_type::gewei));
  cfg->set_attr(config_name::speed_link_type_name,
                static_cast<int32_t>(speed_link_type::socket_single));
  cfg->set_attr(config_name::market_type, static_cast<int8_t>(MARKET_TYPE_SZ));
  cfg->set_attr(config_name::speed_counter_addr, net_addr{"10.3.3.3", 33003});
  cfg->set_attr(config_name::counter98_addr, net_addr{"10.3.3.4", 9003});
  cfg->set_attr(config_name::agw98_user, "agw_user_misc");
  cfg->set_attr(config_name::agw98_user_password, "agw_pwd_misc");
  cfg->set_attr(config_name::api_instance_name, "test_api_misc");
  return cfg;
}

static void test_validate_addr_missing()
{
  // 对照组：备地址不设也过（仅主地址必须）
  api_config *ok = make_valid_cfg();
  CHECK_EQ(ok->validate(), LBAPI_OK, "validate ok without bak addrs");
  api_config::destroy_config(ok);

  // 98 柜台地址缺失 → LINK_ADDR（未设置过的地址默认即空，直接用一份不设 counter98_addr 的全新配置）
  api_config *c1 = api_config::create_config();
  c1->set_attr(config_name::fast_counter_type, static_cast<int32_t>(counter_type::gewei));
  c1->set_attr(config_name::speed_link_type_name,
               static_cast<int32_t>(speed_link_type::socket_single));
  c1->set_attr(config_name::market_type, static_cast<int8_t>(MARKET_TYPE_SZ));
  c1->set_attr(config_name::speed_counter_addr, net_addr{"10.3.3.3", 33003});
  c1->set_attr(config_name::agw98_user, "agw_user_misc");
  c1->set_attr(config_name::agw98_user_password, "agw_pwd_misc");
  c1->set_attr(config_name::api_instance_name, "test_api_misc");
  CHECK_EQ(c1->validate(), LBAPI_ERR_LINK_ADDR, "validate counter98_addr missing");
  api_config::destroy_config(c1);

  // 98 地址 ip 有但端口 0 → LINK_ADDR
  api_config *c2 = make_valid_cfg();
  CHECK_EQ(c2->set_attr(config_name::counter98_addr, net_addr{"10.3.3.4", 0}), LBAPI_OK,
           "set counter98_addr port=0");
  CHECK_EQ(c2->validate(), LBAPI_ERR_LINK_ADDR, "validate counter98_addr port=0");
  api_config::destroy_config(c2);

  // 极速柜台地址缺失 → LINK_ADDR
  api_config *c3 = api_config::create_config();
  c3->set_attr(config_name::fast_counter_type, static_cast<int32_t>(counter_type::gewei));
  c3->set_attr(config_name::speed_link_type_name,
               static_cast<int32_t>(speed_link_type::socket_single));
  c3->set_attr(config_name::market_type, static_cast<int8_t>(MARKET_TYPE_SZ));
  c3->set_attr(config_name::counter98_addr, net_addr{"10.3.3.4", 9003});
  c3->set_attr(config_name::agw98_user, "agw_user_misc");
  c3->set_attr(config_name::agw98_user_password, "agw_pwd_misc");
  c3->set_attr(config_name::api_instance_name, "test_api_misc");
  CHECK_EQ(c3->validate(), LBAPI_ERR_LINK_ADDR, "validate speed_counter_addr missing");
  api_config::destroy_config(c3);

  // 极速地址 ip 有但端口 -1 → LINK_ADDR
  api_config *c4 = make_valid_cfg();
  CHECK_EQ(c4->set_attr(config_name::speed_counter_addr, net_addr{"10.3.3.3", -1}), LBAPI_OK,
           "set speed_counter_addr port=-1");
  CHECK_EQ(c4->validate(), LBAPI_ERR_LINK_ADDR, "validate speed_counter_addr port=-1");
  api_config::destroy_config(c4);
}

// ---- 2. api_strerror ----

static void test_strerror()
{
  // 全部枚举值（0 与 -1..-40）逐一核：非空且不落 default
  const int32_t all_codes[] = {
      LBAPI_OK,
      LBAPI_ERR_INVALID_PARAM,
      LBAPI_ERR_UNSUPPORTED_TYPE,
      LBAPI_ERR_UNSUPPORTED_OP,
      LBAPI_ERR_STATE_LIMITED,
      LBAPI_ERR_CFG_INVALID,
      LBAPI_ERR_TRANS_TYPE,
      LBAPI_ERR_UNSUPPORT_LINK,
      LBAPI_ERR_UNSUPPORT_COUNTER,
      LBAPI_ERR_LOG_INIT,
      LBAPI_ERR_QUEUE_INIT,
      LBAPI_ERR_THREAD_INIT,
      LBAPI_ERR_TIMER_INIT,
      LBAPI_ERR_ATTR_INIT,
      LBAPI_ERR_LINK_INIT,
      LBAPI_ERR_COUNTER_INIT,
      LBAPI_ERR_THRAD_START,
      LBAPI_ERR_LINK_ADDR,
      LBAPI_ERR_LINK_CONNECT,
      LBAPI_ERR_NO_SOLARFLARE,
      LBAPI_ERR_LINK_CONNECT_REPEAT,
      LBAPI_ERR_LINK_START_RECV,
      LBAPI_ERR_LINK_DISCONNECTED,
      LBAPI_ERR_LINK_HEART_TIMEOUT,
      LBAPI_ERR_COUNTER_OFFLINE,
      LBAPI_ERR_SEND_QUEUE_FULL,
      LBAPI_ERR_MSG_LEN,
      LBAPI_ERR_MSG_TYPE,
      LBAPI_ERR_BUILD_MSG,
      LBAPI_ERR_SEND_MSG,
      LBAPI_ERR_LOGIN_FAIL,
      LBAPI_ERR_LOGIN_TIMEOUT,
      LBAPI_ERR_ADD_TIMER,
      LBAPI_ERR_ADD_WAKEFD,
      LBAPI_ERR_NOT_LOG_AGW,
      LBAPI_ERR_NOT_LOG_CUST,
      LBAPI_ERR_NO_SEC,
      LBAPI_ERR_ALLOC_MEM,
      LBAPI_ERR_NO_CUST,
      LBAPI_ERR_INSERT_MAP,
      LBAPI_ERR_FIND_MAP,
      LBAPI_ERR_COUNTER,
  };
  for (int32_t code : all_codes)
  {
    const char *s = api_strerror(code);
    CHECK_TRUE(s != nullptr && s[0] != '\0', "strerror non-empty");
    CHECK_TRUE(std::strcmp(s, "unknown error") != 0, "strerror not default branch");
  }

  // 抽钉精确文案（枚举两端的值各抽几个）
  CHECK_STR(api_strerror(LBAPI_OK), "success", "text of LBAPI_OK");
  CHECK_STR(api_strerror(LBAPI_ERR_INVALID_PARAM), "invalid parameter",
            "text of ERR_INVALID_PARAM");
  CHECK_STR(api_strerror(LBAPI_ERR_CFG_INVALID), "config invalid", "text of ERR_CFG_INVALID");
  CHECK_STR(api_strerror(LBAPI_ERR_TRANS_TYPE), "type conversion error",
            "text of ERR_TRANS_TYPE");
  CHECK_STR(api_strerror(LBAPI_ERR_UNSUPPORT_LINK), "unsupported link",
            "text of ERR_UNSUPPORT_LINK");
  CHECK_STR(api_strerror(LBAPI_ERR_UNSUPPORT_COUNTER), "unsupported counter",
            "text of ERR_UNSUPPORT_COUNTER");
  CHECK_STR(api_strerror(LBAPI_ERR_NO_SOLARFLARE), "no solarflare interface available",
            "text of ERR_NO_SOLARFLARE");
  CHECK_STR(api_strerror(LBAPI_ERR_FIND_MAP), "find from map failed", "text of ERR_FIND_MAP");

  // 未知值（正值/枚举外负值）→ default 文案
  CHECK_STR(api_strerror(1), "unknown error", "text of unknown +1");
  CHECK_STR(api_strerror(999), "unknown error", "text of unknown +999");
  CHECK_STR(api_strerror(-41), "unknown error", "text of unknown -41");
  CHECK_STR(api_strerror(-100000), "unknown error", "text of unknown -100000");
}

// ---- 3. create_instance 错误码矩阵 ----
/// 伪造配置对象：api_config 的另一个实现（validate 恒过），触发 create_instance 内
/// dynamic_cast<api_config_impl*> 失败的 TRANS_TYPE 分支
/// 现实对象：无
class fake_config : public api_config
{
public:
  int32_t set_attr(const char *, int8_t) override { return LBAPI_ERR_UNSUPPORTED_OP; }
  int32_t set_attr(const char *, int16_t) override { return LBAPI_ERR_UNSUPPORTED_OP; }
  int32_t set_attr(const char *, int32_t) override { return LBAPI_ERR_UNSUPPORTED_OP; }
  int32_t set_attr(const char *, int64_t) override { return LBAPI_ERR_UNSUPPORTED_OP; }
  int32_t set_attr(const char *, const char *) override { return LBAPI_ERR_UNSUPPORTED_OP; }
  int32_t set_attr(const char *, const std::string &) override { return LBAPI_ERR_UNSUPPORTED_OP; }
  int32_t set_attr(const char *, bool) override { return LBAPI_ERR_UNSUPPORTED_OP; }
  int32_t set_attr(const char *, const net_addr &) override { return LBAPI_ERR_UNSUPPORTED_OP; }
  int32_t set_attr(const char *, const std::map<uint16_t, int64_t> &) override
  {
    return LBAPI_ERR_UNSUPPORTED_OP;
  }
  int32_t get_attr(const char *, int8_t &) const override { return LBAPI_ERR_UNSUPPORTED_OP; }
  int32_t get_attr(const char *, int16_t &) const override { return LBAPI_ERR_UNSUPPORTED_OP; }
  int32_t get_attr(const char *, int32_t &) const override { return LBAPI_ERR_UNSUPPORTED_OP; }
  int32_t get_attr(const char *, int64_t &) const override { return LBAPI_ERR_UNSUPPORTED_OP; }
  int32_t get_attr(const char *, char *, int32_t) const override
  {
    return LBAPI_ERR_UNSUPPORTED_OP;
  }
  int32_t get_attr(const char *, std::string &) const override
  {
    return LBAPI_ERR_UNSUPPORTED_OP;
  }
  int32_t get_attr(const char *, bool &) const override { return LBAPI_ERR_UNSUPPORTED_OP; }
  int32_t get_attr(const char *, net_addr &) const override { return LBAPI_ERR_UNSUPPORTED_OP; }
  int32_t get_attr(const char *, std::map<uint16_t, int64_t> &) const override
  {
    return LBAPI_ERR_UNSUPPORTED_OP;
  }
  int32_t validate() const override { return LBAPI_OK; }
  int32_t copy_from(const api_config &) override { return LBAPI_OK; }
};

/// 造 create_instance 用配置：gewei 基础上按用例覆写柜台/多客户/链接类型
static api_config *make_factory_cfg(int fast_ct, int need_multi, int slt)
{
  api_config *cfg = make_valid_cfg();
  cfg->set_attr(config_name::fast_counter_type, static_cast<int32_t>(fast_ct));
  cfg->set_attr(config_name::need_multi_cust, static_cast<int32_t>(need_multi));
  cfg->set_attr(config_name::speed_link_type_name, static_cast<int32_t>(slt));
  return cfg;
}

static void test_create_instance_matrix()
{
  api_callback cb; // 具体回调桩：全默认空实现（api_callback 非纯虚，可直接实例化）
  api_interface *api = nullptr;

  // 回调空指针 → INVALID_PARAM
  {
    api_config *cfg = make_factory_cfg(1, 0, 1);
    api = reinterpret_cast<api_interface *>(0x1); // 污染出参，核失败路径不写实例
    CHECK_EQ(api_interface::create_instance(api, *cfg, nullptr), LBAPI_ERR_INVALID_PARAM,
             "null callback rejected");
    CHECK_TRUE(api == reinterpret_cast<api_interface *>(0x1), "out param untouched");
    api = nullptr; // 污染指针绝不能进 release_instance（其内部 delete 非空指针）
    api_interface::release_instance(api); // nullptr 释放为 no-op
    api_config::destroy_config(cfg);
  }

  // 配置校验失败（market_type 未设）→ create_instance 一律折叠为 CFG_INVALID
  // （不透传 validate 的具体错误码，钉 src/api_instance.cpp:49-53 现状）
  {
    api_config *cfg = api_config::create_config(); // 全默认：validate 必败
    api = nullptr;
    CHECK_EQ(api_interface::create_instance(api, *cfg, &cb), LBAPI_ERR_CFG_INVALID,
             "validate failure folded to CFG_INVALID");
    CHECK_TRUE(api == nullptr, "no instance on validate failure");
    api_config::destroy_config(cfg);
  }

  // 非 api_config_impl 的配置对象（validate 恒过）→ TRANS_TYPE
  {
    fake_config fc;
    api = nullptr;
    CHECK_EQ(api_interface::create_instance(api, fc, &cb), LBAPI_ERR_TRANS_TYPE,
             "non-impl config rejected");
    CHECK_TRUE(api == nullptr, "no instance on trans type");
  }

  /// 错误码矩阵用例行：柜台×多客户×链接类型 → 期望错误码
  /// 现实对象：无
  struct matrix_case
  {
    const char *name;
    int fast_ct;  // 0=fixed_98 / 1=gewei / 2=fpga / 其他=越界值
    int need_multi;
    int slt;      // 0=socket_shared / 1=socket_single / 2=tcpdirect / 其他=越界值
    int expected;
  };
  const matrix_case cases[] = {
      // 越界柜台类型：过 validate 的 fixed_98 检查（!=0 即过），工厂链 else 分支拒
      {"out-of-range counter type", 7, 0, 1, LBAPI_ERR_UNSUPPORT_COUNTER},
      {"negative counter type", -1, 0, 1, LBAPI_ERR_UNSUPPORT_COUNTER},
      // gewei+共享socket：validate 组合校验先拒（CFG_INVALID），到不了工厂
      {"gewei+shared rejected by validate", 1, 0, 0, LBAPI_ERR_CFG_INVALID},
      // gewei+越界链接类型：validate 不识别（仅拒 shared/tcpdirect），工厂 else 分支拒
      {"gewei+out-of-range link type", 1, 0, 7, LBAPI_ERR_UNSUPPORT_LINK},
      // gewei+tcpdirect：socket-only 变体 validate 层先拒（UNSUPPORT_LINK 折叠为
      // CFG_INVALID，api_config.cpp:645 双防线注释），工厂分支不可达
      {"gewei+tcpdirect rejected by validate (socket-only)", 1, 0, 2, LBAPI_ERR_CFG_INVALID},
      // fpga 单客户+越界链接类型：工厂 else 分支拒
      {"fpga single+out-of-range link type", 2, 0, 7, LBAPI_ERR_UNSUPPORT_LINK},
      // fpga 单客户+共享socket：validate 组合校验先拒
      {"fpga single+shared rejected by validate", 2, 0, 0, LBAPI_ERR_CFG_INVALID},
      // fpga 多客户（网关模式）必共享：非共享组合 validate 先拒
      {"fpga multi+single rejected by validate", 2, 1, 1, LBAPI_ERR_CFG_INVALID},
      {"fpga multi+tcpdirect rejected by validate", 2, 1, 2, LBAPI_ERR_CFG_INVALID},
      // fpga 多客户+越界链接类型：非共享即被 validate 拒
      {"fpga multi+out-of-range rejected by validate", 2, 1, 7, LBAPI_ERR_CFG_INVALID},
      // fixed_98：validate 首检即拒（UNSUPPORT_COUNTER 折叠为 CFG_INVALID）
      {"fixed_98 rejected by validate", 0, 0, 1, LBAPI_ERR_CFG_INVALID},
  };
  for (const matrix_case &c : cases)
  {
    api_config *cfg = make_factory_cfg(c.fast_ct, c.need_multi, c.slt);
    api = nullptr;
    CHECK_EQ(api_interface::create_instance(api, *cfg, &cb), c.expected, c.name);
    CHECK_TRUE(api == nullptr, "no instance leaked on failure");
    api_interface::release_instance(api); // 失败路径恒 nullptr，释放为 no-op（保底纪律）
    api_config::destroy_config(cfg);
  }
}

int main()
{
  test_config_defaults();
  test_config_reserved_overloads();
  test_config_unknown_attr();
  test_config_type_mismatch();
  test_config_string_overload();
  test_config_map_overload();
  test_config_int8_and_clamp();
  test_validate_addr_missing();
  test_strerror();
  test_create_instance_matrix();
  std::printf("api misc tests: %d passed, %d failed\n", g_passed, g_failed);
  return g_failed == 0 ? 0 : 1;
}
