#pragma once

#include <cstdint>

namespace lb_api {

/// API错误码定义
/// 0=成功, 正值=错误

enum api_errno : int32_t {
  // ---- 成功 ----
  LBAPI_OK = 0,
  LBAPI_ERR_INVALID_PARAM = 2501,    ///< 无效参数
  LBAPI_ERR_UNSUPPORTED_TYPE = 2502, ///< 不支持的类型
  LBAPI_ERR_UNSUPPORTED_OP = 2503,   ///< 不支持的操作
  LBAPI_ERR_STATE_LIMITED = 2504,    ///< 状态错误(init/start调用时序不对)
  LBAPI_ERR_CFG_INVALID = 2505,      ///< 配置错误
  LBAPI_ERR_TRANS_TYPE = 2506,       ///< 类型转换错误
  LBAPI_ERR_UNSUPPORT_LINK = 2507,   ///< 不支持的链接
  LBAPI_ERR_UNSUPPORT_COUNTER = 2508,///< 不支持的柜台
  LBAPI_ERR_LOG_INIT = 2509,         ///< 日志初始化失败
  LBAPI_ERR_QUEUE_INIT = 2510,       ///< 队列初始化失败
  LBAPI_ERR_THREAD_INIT = 2511,      ///< 线程初始化失败
  LBAPI_ERR_TIMER_INIT = 2512,       ///< 定时器初始化失败
  LBAPI_ERR_ATTR_INIT = 2513,        ///< 资源属性初始化失败
  LBAPI_ERR_LINK_INIT = 2514,        ///< 链接对象初始化失败
  LBAPI_ERR_COUNTER_INIT = 2515,     ///< 柜台对象初始化失败
  LBAPI_ERR_THRAD_START = 2516,      ///< 启动线程失败
  LBAPI_ERR_LINK_ADDR = 2517,        ///< 链接地址错误
  LBAPI_ERR_LINK_CONNECT = 2518,     ///< 建立连接错误
  LBAPI_ERR_NO_SOLARFLARE = 2519,    ///< 无solarflare网卡
  LBAPI_ERR_LINK_CONNECT_REPEAT = 2520, ///< 重复链接
  LBAPI_ERR_LINK_START_RECV = 2521,  ///< 启动链接接收失败
  LBAPI_ERR_LINK_DISCONNECTED = 2522,///< 物理断线
  LBAPI_ERR_LINK_HEART_TIMEOUT = 2523, ///< 心跳超时
  LBAPI_ERR_COUNTER_OFFLINE = 2524,  ///< 柜台客户状态不正常
  LBAPI_ERR_SEND_QUEUE_FULL = 2525,  ///< 发送队列已满
  LBAPI_ERR_MSG_LEN = 2526,          ///< 消息长度错误
  LBAPI_ERR_MSG_TYPE = 2527,         ///< 消息类型错误
  LBAPI_ERR_BUILD_MSG = 2528,        ///< 构建消息失败
  LBAPI_ERR_SEND_MSG = 2529,         ///< 发送消息失败
  LBAPI_ERR_LOGIN_FAIL = 2530,       ///< 登陆失败
  LBAPI_ERR_LOGIN_TIMEOUT = 2531,    ///< 登陆超时
  LBAPI_ERR_ADD_TIMER = 2532,        ///< 添加定时事件失败
  LBAPI_ERR_ADD_WAKEFD = 2533,       ///< 添加触发事件失败
  LBAPI_ERR_NOT_LOG_AGW = 2534,      ///< 未登陆agw用户
  LBAPI_ERR_NOT_LOG_CUST = 2535,     ///< 柜台投资者未登陆
  LBAPI_ERR_NO_SEC = 2536,           ///< 证券信息不存在
  LBAPI_ERR_ALLOC_MEM = 2537,        ///< 获取内存失败
  LBAPI_ERR_NO_CUST = 2538,          ///< 客户信息不存在
  LBAPI_ERR_INSERT_MAP = 2539,       ///< 插入 map 失败
  LBAPI_ERR_FIND_MAP = 2540,         ///< 查找 map 失败
  LBAPI_ERR_COUNTER = 2541           ///< 统一柜台(98后端)错误码: key_error_code 非数字串
};

/// 获取错误码对应的错误信息
/// @param err  错误码
/// @return 错误描述字符串(静态存储, 无需释放)
const char *api_strerror(int32_t err);

} // namespace lb_api
