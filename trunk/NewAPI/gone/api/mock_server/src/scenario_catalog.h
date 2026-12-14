#pragma once
#include "protocol_codec.h"
namespace mock_server {
/// 现实对象：消息规则包。只读持有端口声明、模板与规则，不保存命中计数。
class ScenarioCatalog {
public:
  /// 现实操作：读取并检查本次模拟的规则包。
  explicit ScenarioCatalog(const Json &configuration);
  /// 现实操作：读取规则包的资源限制。
  const Limits &limits() const;
  /// 现实操作：读取模拟端口配置。
  const std::vector<EndpointSpec> &endpoints() const;
  /// 现实操作：读取可匹配的消息规则。
  const std::vector<RuleSpec> &rules() const;
  /// 现实操作：按名称读取消息模板。
  const Json &message_template(const std::string &name) const;
  /// 现实操作：读取本次选择的柜台组合。
  const std::string &pair() const;

private:
  void validate_steps(const Json &steps, size_t depth) const;
  Limits limits_;
  std::string pair_;
  std::vector<EndpointSpec> endpoints_;
  std::vector<RuleSpec> rules_;
  std::map<std::string, Json> templates_;
};
} // namespace mock_server
