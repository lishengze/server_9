#pragma once
#include "support.h"
namespace mock_server {
/// 现实对象：规则执行实例。一轮规则的请求副本、变量、当前步骤和候选等待。
class ScenarioInstance {
public:
  /// 现实操作：为命中的规则建立独立流程。
  ScenarioInstance(uint64_t id, const RuleSpec &rule, Event request,
                   Json context);
  /// 现实操作：读取流程编号、动作代次及归属。
  uint64_t id() const;
  /// 现实操作：读取流程动作代次。
  uint64_t epoch() const;
  /// 现实操作：读取流程触发请求。
  const Event &request() const;
  /// 现实操作：读取流程所用规则。
  const RuleSpec &rule() const;
  /// 现实操作：读取本轮表达式所需的只读上下文。
  const Json &context() const;
  /// 现实操作：取出流程的下一个步骤。
  std::optional<Json> next();
  /// 现实操作：在流程前端加入已选分支步骤。
  void prepend(const Json &steps);
  /// 现实操作：登记流程的一组互斥等待条件。
  void wait(const Json &branches, Millis now);
  /// 现实操作：尝试由一个事件推进流程唯一等待分支。
  bool resume(const Event &event, Millis now);
  /// 现实操作：查询流程是否正在等待。
  bool waiting() const;
  /// 现实操作：查看流程下次到期时间。
  Millis due() const;
  /// 现实操作：保存本轮规则变量。
  void set_variable(const std::string &name, const Json &value);
  /// 现实操作：暂停流程等待符合配置的断线恢复。
  void disconnected();
  /// 现实操作：为恢复流程登记经过验证的新连接。
  void recovered(ConnectionToken connection);
  /// 现实操作：读取显式恢复发送的目标连接。
  ConnectionToken resume_target() const;
  /// 现实操作：判断流程是否等待连接恢复。
  bool recovering() const;
  /// 现实操作：统计流程持有的未执行动作数。
  size_t action_count() const;

private:
  uint64_t id_, epoch_ = 1;
  const RuleSpec &rule_;
  Event request_;
  Json context_;
  std::deque<Json> steps_;
  Json branches_;
  Millis waiting_since_ = 0;
  bool waiting_ = false, recovering_ = false;
  ConnectionToken resume_target_;
};
} // namespace mock_server
