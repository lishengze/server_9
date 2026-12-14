#include "scenario_instance.h"
#include <algorithm>
#include <stdexcept>
namespace mock_server {
namespace {
size_t count_actions(const Json &j) {
  size_t n = 0;
  if (j.is_array()) {
    for (size_t i = 0; i < j.size(); ++i)
      n += count_actions(j[i]);
  } else if (j.is_object()) {
    if (j.has("action"))
      ++n;
    for (auto &k : j.keys())
      if (k == "steps" || k == "then" || k == "timeout" || k == "branches")
        n += count_actions(j[k]);
  }
  return n;
}
} // namespace
ScenarioInstance::ScenarioInstance(uint64_t id, const RuleSpec &rule,
                                   Event request, Json ctx)
    : id_(id), rule_(rule), request_(std::move(request)),
      context_(std::move(ctx)), branches_(array()) {
  prepend(rule.steps);
}
uint64_t ScenarioInstance::id() const { return id_; }
uint64_t ScenarioInstance::epoch() const { return epoch_; }
const Event &ScenarioInstance::request() const { return request_; }
const RuleSpec &ScenarioInstance::rule() const { return rule_; }
const Json &ScenarioInstance::context() const { return context_; }
std::optional<Json> ScenarioInstance::next() {
  if (waiting_ || recovering_ || steps_.empty())
    return {};
  Json j = steps_.front();
  steps_.pop_front();
  return j;
}
void ScenarioInstance::prepend(const Json &steps) {
  if (!steps.is_array())
    throw std::runtime_error("steps must be an array");
  for (size_t i = steps.size(); i > 0; --i)
    steps_.push_front(steps[i - 1]);
}
void ScenarioInstance::wait(const Json &branches, Millis now) {
  branches_ = branches;
  waiting_since_ = now;
  waiting_ = true;
}
bool ScenarioInstance::resume(const Event &e, Millis now) {
  if (!waiting_ || recovering_)
    return false;
  Json ctx = context_;
  ctx.set("event", e.fields);
  ctx.set("meta", event_meta(e));
  size_t chosen = branches_.size();
  for (size_t i = 0; i < branches_.size(); ++i) {
    auto &b = branches_[i];
    bool ok = b.has("after_ms")
                  ? e.kind == "timer" &&
                        now - waiting_since_ >= integer(b, "after_ms")
                  : e.kind != "timer" && matches(b["match"], ctx);
    if (ok) {
      if (chosen != branches_.size() && e.kind != "timer")
        throw std::runtime_error("ambiguous select branches");
      if (chosen == branches_.size() ||
          integer(b, "after_ms", INT64_MAX) <
              integer(branches_[chosen], "after_ms", INT64_MAX))
        chosen = i;
    }
  }
  if (chosen == branches_.size())
    return false;
  Json next = branches_[chosen]["steps"];
  context_ = std::move(ctx);
  branches_ = array();
  waiting_ = false;
  ++epoch_;
  prepend(next);
  return true;
}
bool ScenarioInstance::waiting() const { return waiting_; }
Millis ScenarioInstance::due() const {
  if (!waiting_ || recovering_)
    return INT64_MAX;
  Millis due = INT64_MAX;
  for (size_t i = 0; i < branches_.size(); ++i)
    if (branches_[i].has("after_ms"))
      due = std::min(due, waiting_since_ + integer(branches_[i], "after_ms"));
  return due;
}
void ScenarioInstance::set_variable(const std::string &name, const Json &v) {
  if (name.empty() || name.find('.') != std::string::npos)
    throw std::runtime_error("invalid variable name");
  context_["vars"].set(name, v);
}
void ScenarioInstance::disconnected() {
  recovering_ = true;
  ++epoch_;
}
void ScenarioInstance::recovered(ConnectionToken c) {
  resume_target_ = c;
  recovering_ = false;
}
ConnectionToken ScenarioInstance::resume_target() const {
  return resume_target_;
}
bool ScenarioInstance::recovering() const { return recovering_; }
size_t ScenarioInstance::action_count() const {
  size_t n = 0;
  for (auto &s : steps_)
    n += count_actions(s);
  n += count_actions(branches_);
  return n;
}
} // namespace mock_server
