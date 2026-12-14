#include "scenario_catalog.h"
#include <algorithm>
#include <cctype>
#include <stdexcept>
namespace mock_server {
namespace {
bool safe_id(const std::string &s) {
  if (s.empty() || s.size() > 64)
    return false;
  for (unsigned char c : s)
    if (!std::isalnum(c) && c != '_' && c != '-')
      return false;
  return true;
}
bool dynamic(const Json &j) {
  if (j.is_object()) {
    if (j.has("from") || j.has("op"))
      return true;
    for (auto &k : j.keys())
      if (dynamic(j[k]))
        return true;
  } else if (j.is_array())
    for (size_t i = 0; i < j.size(); ++i)
      if (dynamic(j[i]))
        return true;
  return false;
}
size_t positive(const Json &j, const char *k, size_t fallback) {
  int64_t n = integer(j, k, fallback);
  if (n <= 0 || uint64_t(n) > (1ull << 32))
    throw std::runtime_error(std::string("invalid limit ") + k);
  return size_t(n);
}
void expression(const Json &j, size_t depth = 0) {
  if (depth > 32)
    throw std::runtime_error("expression depth");
  if (j.is_object()) {
    if (j.has("from")) {
      only_keys(j, {"from"});
      auto p = text(j, "from");
      bool ok = false;
      for (auto prefix :
           {"request.", "event.", "client.", "vars.", "meta.", "endpoints."})
        if (p.rfind(prefix, 0) == 0)
          ok = true;
      if (!ok)
        throw std::runtime_error("unknown expression source " + p);
      return;
    }
    if (j.has("op")) {
      only_keys(j, {"op", "args"});
      auto op = text(j, "op");
      if (std::set<std::string>{"add", "sub", "eq", "ne", "lt", "le", "gt",
                                "ge", "and", "or"}
              .count(op) == 0)
        throw std::runtime_error("unknown expression op");
      if (!j["args"].is_array() ||
          (op != "and" && op != "or" && j["args"].size() != 2))
        throw std::runtime_error("bad expression args");
    }
    for (auto &k : j.keys())
      expression(j[k], depth + 1);
  } else if (j.is_array())
    for (size_t i = 0; i < j.size(); ++i)
      expression(j[i], depth + 1);
}
void template_fields(const Json &j, const Json &defaults) {
  if (!j.is_object())
    throw std::runtime_error("template fields must be object");
  for (auto &k : j.keys())
    if (!defaults.has(k))
      throw std::runtime_error("unknown template field " + k);
  expression(j);
}
} // namespace
ScenarioCatalog::ScenarioCatalog(const Json &c) {
  only_keys(c, {"schema_version", "pair", "limits", "endpoints", "clients",
                "templates", "rules"});
  if (integer(c, "schema_version") != 1)
    throw std::runtime_error("schema version must be 1");
  pair_ = text(c, "pair");
  if (pair_ != "98+gewei" && pair_ != "98+fpga")
    throw std::runtime_error("unsupported pair");
  if (c.has("limits")) {
    auto &l = c["limits"];
    only_keys(l, {"groups", "customers", "endpoints", "connections", "flows",
                  "actions", "frame_bytes", "send_bytes", "total_send_bytes",
                  "config_bytes", "log_bytes", "replay_bytes", "replay_count",
                  "control_line", "control_bytes", "deadline_ms"});
#define LIMIT(n) limits_.n = positive(l, #n, limits_.n)
    LIMIT(groups);
    LIMIT(customers);
    LIMIT(endpoints);
    LIMIT(connections);
    LIMIT(flows);
    LIMIT(actions);
    LIMIT(frame_bytes);
    LIMIT(send_bytes);
    LIMIT(total_send_bytes);
    LIMIT(config_bytes);
    LIMIT(log_bytes);
    LIMIT(replay_bytes);
    LIMIT(replay_count);
    LIMIT(control_line);
    LIMIT(control_bytes);
    LIMIT(deadline_ms);
#undef LIMIT
  }
  if (limits_.frame_bytes > (1u << 20) || limits_.frame_bytes < 52 ||
      limits_.send_bytes < limits_.frame_bytes ||
      limits_.total_send_bytes < limits_.send_bytes ||
      limits_.control_bytes < limits_.control_line ||
      limits_.control_line > (64u << 10))
    throw std::runtime_error("inconsistent or unsupported limits");
  if (dump(c).size() > limits_.config_bytes)
    throw std::runtime_error("configuration size limit");
  const auto &ports = c["endpoints"];
  if (!ports.is_array() || ports.size() > limits_.endpoints)
    throw std::runtime_error("endpoint limit/type");
  std::set<std::pair<std::string, std::string>> keys;
  std::set<std::pair<std::string, int64_t>> addresses;
  std::map<std::string, std::set<std::string>> groups;
  for (size_t i = 0; i < ports.size(); ++i) {
    const auto &j = ports[i];
    only_keys(j, {"group", "id", "role", "host", "port", "enabled"});
    EndpointSpec e;
    e.group = text(j, "group");
    e.id = text(j, "id");
    e.role = text(j, "role");
    e.host = text(j, "host", "127.0.0.1");
    int64_t p = integer(j, "port");
    e.enabled = boolean(j, "enabled", true);
    if (!safe_id(e.group) || !safe_id(e.id) || p < 0 || p > 65535 ||
        (!e.enabled && p == 0))
      throw std::runtime_error("invalid endpoint");
    e.port = uint16_t(p);
    e.protocol = e.role == "c98" ? "98" : e.role == "gewei" ? "gewei" : "fpga";
    if (e.protocol == "fpga" &&
        std::set<std::string>{"fpga_gw_primary", "fpga_gw_backup", "fpga_core"}
                .count(e.role) == 0)
      throw std::runtime_error("unknown endpoint role");
    if ((pair_ == "98+gewei" && e.protocol == "fpga") ||
        (pair_ == "98+fpga" && e.protocol == "gewei"))
      throw std::runtime_error("pair/role mismatch");
    if (!keys.insert({e.group, e.id}).second ||
        !groups[e.group].insert(e.role).second)
      throw std::runtime_error("duplicate endpoint/role");
    if (e.port && !addresses.insert({e.host, e.port}).second)
      throw std::runtime_error("duplicate listening address");
    endpoints_.push_back(e);
  }
  if (groups.empty() || groups.size() > limits_.groups)
    throw std::runtime_error("group limit");
  for (auto &[g, roles] : groups) {
    if (!roles.count("c98") || (pair_ == "98+gewei" && !roles.count("gewei")) ||
        (pair_ == "98+fpga" &&
         (!roles.count("fpga_gw_primary") || !roles.count("fpga_gw_backup"))))
      throw std::runtime_error("missing endpoint role");
  }
  if (!c["clients"].is_array())
    throw std::runtime_error("clients array required");
  std::map<std::string, size_t> clients;
  for (size_t i = 0; i < c["clients"].size(); ++i) {
    auto g = text(c["clients"][i], "group");
    if (!groups.count(g))
      throw std::runtime_error("client references unknown group");
    ++clients[g];
  }
  for (auto &[g, roles] : groups)
    if (!clients[g] || (roles.count("fpga_core") && clients[g] != 1))
      throw std::runtime_error("FPGA direct requires one client per group");
  const auto &templates = c["templates"];
  if (!templates.is_object())
    throw std::runtime_error("templates object required");
  for (auto &name : templates.keys()) {
    auto j = templates[name];
    only_keys(j, {"protocol", "message", "fields"});
    ProtocolCodec codec(text(j, "protocol"));
    int64_t id = integer(j, "message");
    if (id < 0 || id > UINT32_MAX)
      throw std::runtime_error("invalid message id");
    template_fields(j["fields"], codec.defaults(uint32_t(id)));
    if (!dynamic(j["fields"]))
      codec.encode(uint32_t(id), j["fields"]);
    templates_.emplace(name, std::move(j));
  }
  const auto &rules = c["rules"];
  if (!rules.is_array())
    throw std::runtime_error("rules array required");
  std::set<std::string> ids, patterns;
  for (size_t i = 0; i < rules.size(); ++i) {
    const auto &j = rules[i];
    only_keys(j, {"id", "scope", "disconnect", "priority", "max_hits",
                  "min_hits", "match", "steps"});
    RuleSpec r;
    r.id = text(j, "id");
    r.scope = text(j, "scope", "customer");
    r.disconnect = text(j, "disconnect", "cancel");
    auto priority = integer(j, "priority");
    auto max = integer(j, "max_hits"), min = integer(j, "min_hits");
    if (!safe_id(r.id) || priority < INT32_MIN || priority > INT32_MAX ||
        max < 0 || min < 0 || (max && min > max))
      throw std::runtime_error("invalid rule limits");
    r.priority = int(priority);
    r.max_hits = max;
    r.min_hits = min;
    r.match = j["match"];
    r.steps = j["steps"];
    if (!r.match.is_object() && !r.match.is_bool())
      throw std::runtime_error("rule match must be object/bool");
    expression(r.match);
    if (!ids.insert(r.id).second ||
        !patterns.insert(std::to_string(r.priority) + ":" + dump(r.match))
             .second)
      throw std::runtime_error("duplicate rule/predicate");
    if (std::set<std::string>{"run", "group", "customer"}.count(r.scope) == 0 ||
        std::set<std::string>{"cancel", "await_reconnect", "await_98_sync"}
                .count(r.disconnect) == 0)
      throw std::runtime_error("invalid rule scope/disconnect");
    validate_steps(r.steps, 0);
    rules_.push_back(std::move(r));
  }
}
void ScenarioCatalog::validate_steps(const Json &steps, size_t depth) const {
  if (!steps.is_array() || depth > 24 || steps.size() > limits_.actions)
    throw std::runtime_error("step array/depth/action limit");
  for (size_t i = 0; i < steps.size(); ++i) {
    const auto &s = steps[i];
    auto op = text(s, "action");
    if (op == "send" || op == "resume_send" || op == "remember") {
      only_keys(s, {"action", "template", "fields", "target", "required",
                    "retain", "partition", "anomaly"});
      auto name = text(s, "template");
      if (!templates_.count(name))
        throw std::runtime_error("unknown template " + name);
      if (s.has("fields")) {
        const auto &t = templates_.at(name);
        ProtocolCodec codec(text(t, "protocol"));
        template_fields(s["fields"], codec.defaults(integer(t, "message")));
      }
    } else if (op == "delay") {
      only_keys(s, {"action", "ms"});
      auto ms = integer(s, "ms");
      if (ms < 0 || ms > limits_.deadline_ms)
        throw std::runtime_error("delay outside deadline");
    } else if (op == "await") {
      only_keys(s, {"action", "match", "timeout_ms", "then", "timeout"});
      expression(s["match"]);
      if (integer(s, "timeout_ms", -1) < 0 ||
          integer(s, "timeout_ms") > limits_.deadline_ms)
        throw std::runtime_error("await deadline required");
      if (s.has("then"))
        validate_steps(s["then"], depth + 1);
      if (s.has("timeout"))
        validate_steps(s["timeout"], depth + 1);
    } else if (op == "select") {
      only_keys(s, {"action", "branches"});
      const auto &b = s["branches"];
      if (!b.is_array() || !b.size())
        throw std::runtime_error("select branches required");
      bool timer = false;
      for (size_t n = 0; n < b.size(); ++n) {
        only_keys(b[n], {"match", "after_ms", "steps"});
        if (b[n].has("after_ms")) {
          auto ms = integer(b[n], "after_ms");
          if (ms < 0 || ms > limits_.deadline_ms)
            throw std::runtime_error("branch timeout");
          timer = true;
        } else
          expression(b[n]["match"]);
        if (b[n].has("after_ms") == b[n].has("match"))
          throw std::runtime_error("branch needs exactly one trigger");
        validate_steps(b[n]["steps"], depth + 1);
      }
      if (!timer)
        throw std::runtime_error("select needs a deadline branch");
    } else if (op == "outage") {
      only_keys(s, {"action", "endpoint", "duration_ms"});
      auto ms = integer(s, "duration_ms", -1);
      if (ms < 0 || ms > limits_.deadline_ms)
        throw std::runtime_error("outage duration");
    } else if (op == "close")
      only_keys(s, {"action"});
    else if (op == "listen")
      only_keys(s, {"action", "endpoint", "enabled"});
    else if (op == "set") {
      only_keys(s, {"action", "name", "value"});
      expression(s["value"]);
    } else if (op == "end")
      only_keys(s, {"action"});
    else if (op == "replay")
      only_keys(s, {"action"});
    else if (op == "fail")
      only_keys(s, {"action", "reason"});
    else
      throw std::runtime_error("unknown action " + op);
  }
}
const Limits &ScenarioCatalog::limits() const { return limits_; }
const std::vector<EndpointSpec> &ScenarioCatalog::endpoints() const {
  return endpoints_;
}
const std::vector<RuleSpec> &ScenarioCatalog::rules() const { return rules_; }
const Json &ScenarioCatalog::message_template(const std::string &name) const {
  return templates_.at(name);
}
const std::string &ScenarioCatalog::pair() const { return pair_; }
} // namespace mock_server
