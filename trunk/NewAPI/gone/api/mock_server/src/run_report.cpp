#include "run_report.h"
#include <stdexcept>
namespace mock_server {
RunReport::RunReport(std::string run, std::string path, size_t max)
    : run_(std::move(run)), path_(std::move(path)), maximum_(max),
      output_(path_, std::ios::binary | std::ios::trunc) {
  if (!output_)
    throw std::runtime_error("cannot open event log");
}
uint64_t RunReport::record(const std::string &type, const Json &details) {
  Json j = object();
  j.set("run_id", Json(run_));
  j.set("event_seq", number(++sequence_));
  j.set("time_ms", number(now_ms()));
  j.set("type", Json(type));
  j.set("details", details);
  std::string line = dump(j) + "\n";
  if (line.size() > maximum_ - written_)
    throw std::runtime_error("event log size limit");
  output_.write(line.data(), line.size());
  output_.flush();
  if (!output_)
    throw std::runtime_error("event log write failed");
  written_ += line.size();
  ++counts_[type];
  Json brief = object();
  brief.set("type", Json(type));
  brief.set("event_seq", number(sequence_));
  brief.set("time_ms", j["time_ms"]);
  recent_.push_back(brief);
  if (recent_.size() > 1024)
    recent_.pop_front();
  return sequence_;
}
Json RunReport::snapshot() const {
  Json j = object(), counts = object(), recent = array();
  for (auto &[k, n] : counts_)
    counts.set(k, number(n));
  for (auto &v : recent_)
    recent.push_back(v);
  j.set("counts", counts);
  j.set("recent", recent);
  j.set("event_seq", number(sequence_));
  j.set("log_bytes", number(written_));
  return j;
}
Json RunReport::finalize(int outcome, const std::string &reason) const {
  Json j = snapshot();
  j.set("v", number(1));
  j.set("type", Json("summary"));
  j.set("run_id", Json(run_));
  j.set("outcome", number(outcome));
  j.set("reason", Json(reason));
  j.set("log_path", Json(path_));
  return j;
}
} // namespace mock_server
