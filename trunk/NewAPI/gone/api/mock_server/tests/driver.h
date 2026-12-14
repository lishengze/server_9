#pragma once
#include "api_interface.h"
#include "callback_collector.h"
#include <thread>
namespace mock_server {
/// 现实对象：无
/// 测试驱动调用边界，独占API生命周期并接受有界命令。
class ApiCaller {
public:
  ApiCaller(CallbackCollector &collector, Json configuration, Json endpoints,
            std::string log_directory);
  ~ApiCaller();
  void submit(Json command);
  void shutdown();

private:
  void run();
  int call(const Json &command);
  CallbackCollector &collector_;
  Json configuration_, endpoints_;
  std::string log_directory_;
  std::thread thread_;
  std::mutex mutex_;
  std::condition_variable changed_;
  std::deque<Json> commands_;
  bool stopping_ = false;
  std::map<std::string, lb_api::api_interface *> instances_;
};
int run_worker(const std::string &case_path, const std::string &server,
               const std::string &directory);
int run_supervisor(const std::string &executable, const std::string &case_path,
                   const std::string &server, const std::string &directory);
} // namespace mock_server
