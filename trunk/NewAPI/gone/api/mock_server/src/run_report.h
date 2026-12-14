#pragma once
#include "support.h"
#include <fstream>
namespace mock_server {
/// 现实对象：运行证据。唯一记录请求、命中、写出、错误和有界统计。
class RunReport {
public:
  /// 现实操作：为一次模拟打开证据文件。
  RunReport(std::string run, std::string path, size_t maximum);
  /// 现实操作：追加一个模拟事件并返回证据序号。
  uint64_t record(const std::string &type, const Json &details);
  /// 现实操作：读取运行的有界统计与最近事件。
  Json snapshot() const;
  /// 现实操作：生成本次模拟的最终摘要。
  Json finalize(int outcome, const std::string &reason) const;

private:
  std::string run_, path_;
  size_t maximum_, written_ = 0;
  uint64_t sequence_ = 0;
  std::ofstream output_;
  std::map<std::string, uint64_t> counts_;
  std::deque<Json> recent_;
};
} // namespace mock_server
