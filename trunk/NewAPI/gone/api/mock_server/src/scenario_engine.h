#pragma once
#include "client_registry.h"
#include "run_report.h"
#include "scenario_catalog.h"
#include "scenario_instance.h"
namespace mock_server {
/// 现实对象：无
/// Engine独占的回放条目值，索引为组、分区和记录号。
struct ReplayRecord {
  std::string group;
  uint16_t partition = 0;
  int64_t index = 0;
  PendingFrame frame;
};
/// 现实对象：规则执行实例、回放消息记录。唯一管理流程、编号和回放集合。
class ScenarioEngine {
public:
  /// 现实操作：连接规则、客户表、证据与端口操作接口。
  ScenarioEngine(const ScenarioCatalog &catalog, const ClientRegistry &clients,
                 RunReport &report, Transport transport,
                 const ProtocolCodec &c98, const ProtocolCodec &fast);
  /// 现实操作：将请求或共享连接事件交给相应流程。
  void dispatch(Event event);
  /// 现实操作：推进到期的流程候选及端口恢复动作。
  void tick(Millis now);
  /// 现实操作：读取规则队列下一次需要唤醒的期限。
  Millis next_due() const;
  /// 现实操作：通知所有相关流程原连接断开。
  void on_disconnect(const Event &event);
  /// 现实操作：登记消息实际写完并发布通道或同步完成通知。
  void sent(const PendingFrame &frame);
  /// 现实操作：读取是否仍有必须完成的规则目标。
  Json status() const;
  /// 现实操作：停止流程和全部未执行动作。
  void stop();

private:
  Json context(const Event &event) const;
  void advance(uint64_t flow);
  void send(ScenarioInstance &flow, const Json &step);
  void replay(const Event &request);
  void broadcast(const Event &event);
  void validate_capacity() const;
  void schedule(uint64_t flow);
  void unschedule(uint64_t flow);
  void cancel_pending(uint64_t flow, uint64_t epoch);
  const ScenarioCatalog &catalog_;
  const ClientRegistry &clients_;
  RunReport &report_;
  Transport transport_;
  const ProtocolCodec &c98_, &fast_;
  uint64_t next_flow_ = 1, event_sequence_ = 0, next_batch_ = 1;
  std::map<uint64_t, std::unique_ptr<ScenarioInstance>> flows_;
  std::map<std::string, size_t> hits_;
  std::map<std::string, uint64_t> order_numbers_;
  std::map<std::string, int64_t> fpga_sequences_;
  std::map<std::pair<std::string, uint16_t>, int64_t> c98_sequences_;
  std::vector<ReplayRecord> replay_;
  size_t replay_bytes_ = 0;
  std::set<std::pair<std::string, uint16_t>> blocked_partitions_;
  std::map<std::string, std::deque<PendingFrame>> deferred_;
  std::map<std::string, ConnectionToken> syncing_;
  std::deque<Event> sync_requests_;
  std::deque<Event> notifications_;
  RuleSpec fault_rule_;
  // 定时动作按期限和登记次序排序；值只引用流程编号和动作代次。
  std::map<std::pair<Millis, uint64_t>, std::pair<uint64_t, uint64_t>> timers_;
  uint64_t next_schedule_ = 1;
};
} // namespace mock_server
