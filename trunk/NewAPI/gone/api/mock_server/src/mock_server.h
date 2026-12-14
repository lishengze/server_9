#pragma once
#include "mock_endpoint.h"
#include "scenario_engine.h"
namespace mock_server {
/// 现实对象：模拟运行。单事件线程组织端口、规则和证据，不解释交易字段。
class MockServer {
public:
  /// 现实操作：加载一次模拟运行的配置和控制入口。
  MockServer(Json configuration, std::string run, std::string directory,
             int control_read = -1, int control_write = -1);
  /// 现实操作：释放运行中的系统事件句柄。
  ~MockServer();
  /// 现实操作：监听端口并运行至用例结束，返回脚本结果。
  int run();

private:
  ConnectionSession *connection(ConnectionToken token);
  Json endpoint_snapshot() const;
  void control();
  void control_reply(Json message);
  void flush_control();
  void update_epoll();
  void close_connection(ConnectionToken token);
  void finish(int code, const std::string &reason);
  ScenarioCatalog catalog_;
  ClientRegistry clients_;
  RunReport report_;
  std::vector<std::unique_ptr<MockEndpoint>> endpoints_;
  ProtocolCodec c98_, fast_;
  std::unique_ptr<ScenarioEngine> engine_;
  std::string run_, directory_, control_input_;
  int epoll_ = -1, timer_ = -1, signal_ = -1;
  int control_read_, control_write_;
  uint64_t next_connection_ = 1, command_sequence_ = 0;
  std::set<int> registered_;
  std::deque<std::string> control_output_;
  size_t control_offset_ = 0, control_bytes_ = 0;
  bool stopping_ = false;
  int outcome_ = 2;
  Millis started_ = 0, finishing_ = 0;
};
} // namespace mock_server
