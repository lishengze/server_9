#pragma once
#include "support.h"
namespace mock_server {
/// 现实对象：客户身份对应表。唯一持有配置身份，不持有动态登录状态。
class ClientRegistry {
public:
  /// 现实操作：加载并校验本次运行的客户对应表。
  ClientRegistry(const Json &customers, const Limits &limits);
  /// 现实操作：按组和客户标识读取客户资料。
  const ClientFixture &get(const std::string &group,
                           const std::string &id) const;
  /// 现实操作：根据请求中的资金账号或板卡用户识别配置客户。
  std::string resolve(const Event &event) const;
  /// 现实操作：读取某端口组配置的客户标识。
  std::vector<std::string> clients(const std::string &group) const;

private:
  std::map<std::pair<std::string, std::string>, ClientFixture> clients_;
};
} // namespace mock_server
