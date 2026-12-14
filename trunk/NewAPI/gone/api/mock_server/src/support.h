#pragma once
#include "json_utils.h"
#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace mock_server {
using Json = mock::JsonValue;
using Clock = std::chrono::steady_clock;
using Millis = int64_t;
Json object();
Json array();
Json number(int64_t value);
Json parse_json(const std::string &text);
Json read_json(const std::string &path, size_t maximum = 16u << 20);
std::string dump(const Json &value);
std::string text(const Json &value, const std::string &key,
                 const std::string &fallback = "");
int64_t integer(const Json &value, const std::string &key,
                int64_t fallback = 0);
bool boolean(const Json &value, const std::string &key, bool fallback = false);
void only_keys(const Json &value, std::initializer_list<const char *> keys);
const Json &lookup(const Json &value, const std::string &path);
Json evaluate(const Json &expression, const Json &context);
bool matches(const Json &condition, const Json &context);
Millis now_ms();
void nonblocking(int fd);
std::string hash_file(const std::string &path);

/// 现实对象：无
/// 一次运行的资源约束值，在加载后只读。
struct Limits {
  size_t groups = 8, customers = 128, endpoints = 32, connections = 256;
  size_t flows = 4096, actions = 16384, frame_bytes = 1u << 20;
  size_t send_bytes = 4u << 20, total_send_bytes = 32u << 20;
  size_t config_bytes = 16u << 20, log_bytes = 64u << 20;
  size_t replay_bytes = 32u << 20, replay_count = 16384;
  size_t control_line = 64u << 10, control_bytes = 1u << 20;
  Millis deadline_ms = 60000;
};
/// 现实对象：无
/// 端口不可变配置，不含运行连接或监听句柄。
struct EndpointSpec {
  std::string group, id, role, protocol, host;
  uint16_t port = 0;
  bool enabled = true;
};
/// 现实对象：无
/// 客户表内一条不可变配置，不记录登录进度。
struct ClientFixture {
  std::string group, id;
  Json fields;
};
/// 现实对象：无
/// 仅作连接引用，编号与代次均不复用。
struct ConnectionToken {
  uint64_t id = 0, generation = 0;
};
/// 现实对象：无
/// 按值复制的外来事件，不拥有连接或客户。
struct Event {
  std::string kind, group, endpoint, role, protocol, client;
  ConnectionToken connection;
  uint32_t message = 0;
  Json fields;
  uint64_t sequence = 0;
};
Json event_meta(const Event &event);

/// 现实对象：无
/// 连接发送队列中的完整帧及完成证据。
struct PendingFrame {
  std::vector<char> bytes;
  size_t offset = 0;
  uint64_t flow = 0, epoch = 0;
  bool required = true;
  Event completion;
};
/// 现实对象：无
/// 不可变规则条目，进度归ScenarioInstance。
struct RuleSpec {
  std::string id, scope, disconnect;
  int priority = 0;
  size_t max_hits = 0, min_hits = 0;
  Json match, steps;
};
/// 现实对象：无
/// Engine向端口持有者发操作请求的单向接口。
struct Transport {
  std::function<void(ConnectionToken, PendingFrame)> send;
  std::function<void(ConnectionToken)> close;
  std::function<void(const std::string &, const std::string &, bool)> listen;
  std::function<std::vector<ConnectionToken>(
      const std::string &, const std::string &, const std::string &)>
      resolve;
  std::function<Json()> endpoints;
  std::function<void(uint64_t, uint64_t)> cancel_frames;
  std::function<size_t()> pending_bytes;
  std::function<void(ConnectionToken, const std::string &, bool)> bind;
};
} // namespace mock_server
