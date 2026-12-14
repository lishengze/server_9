#include "scenario_engine.h"
#include <algorithm>
#include <limits>
#include <stdexcept>
namespace mock_server {
namespace {
Json one_step(const Json &s) {
  Json a = array();
  a.push_back(s);
  return a;
}
bool cancel_message(const Event &e) {
  return e.kind == "message" && ((e.protocol == "98" && e.message == 190001) ||
                                 (e.protocol == "gewei" && e.message == 1004) ||
                                 (e.protocol == "fpga" && e.message == 1002));
}
std::string hit_key(const RuleSpec &r, const Event &e) {
  return r.id + "/" + (r.scope == "run" ? "" : e.group) + "/" +
         (r.scope == "customer" ? e.client : "");
}
} // namespace
ScenarioEngine::ScenarioEngine(const ScenarioCatalog &c,
                               const ClientRegistry &clients, RunReport &r,
                               Transport t, const ProtocolCodec &c98,
                               const ProtocolCodec &fast)
    : catalog_(c), clients_(clients), report_(r), transport_(std::move(t)),
      c98_(c98), fast_(fast) {
  fault_rule_.id = "__endpoint_recovery";
  fault_rule_.scope = "group";
  fault_rule_.disconnect = "cancel";
  fault_rule_.steps = array();
  fault_rule_.match = object();
}
Json ScenarioEngine::context(const Event &e) const {
  Json j = object();
  j.set("meta", event_meta(e));
  j.set("request", e.fields);
  j.set("event", e.fields);
  j.set("vars", object());
  j.set("endpoints", transport_.endpoints());
  j.set("client",
        e.client.empty() ? object() : clients_.get(e.group, e.client).fields);
  return j;
}
void ScenarioEngine::validate_capacity() const {
  size_t n = notifications_.size() + sync_requests_.size();
  for (auto &[id, f] : flows_)
    n += f->action_count();
  if (flows_.size() > catalog_.limits().flows || n > catalog_.limits().actions)
    throw std::runtime_error("rule runtime capacity exceeded");
}
void ScenarioEngine::dispatch(Event e) {
  e.sequence = ++event_sequence_;
  if (e.kind == "message") {
    std::string raw;
    if (e.fields.has("_wire_hex")) {
      raw = text(e.fields, "_wire_hex");
      Json clean = object();
      for (auto &k : e.fields.keys())
        if (k != "_wire_hex")
          clean.set(k, e.fields[k]);
      e.fields = std::move(clean);
    }
    e.client = clients_.resolve(e);
    if (e.fields.has("order_qty")) {
      int64_t q = integer(e.fields, "order_qty");
      if (e.protocol == "fpga" && __builtin_mul_overflow(q, int64_t(100), &q))
        throw std::runtime_error("quantity overflow");
      e.fields.set("qty_api100", number(q));
    }
    if (e.fields.has("order_price"))
      e.fields.set("price_1e4", e.fields["order_price"]);
    else if (e.fields.has("price"))
      e.fields.set("price_1e4", e.fields["price"]);
    auto received = context(e);
    received.set("wire_hex", Json(raw));
    report_.record("received", received);
  }
  if (e.kind == "connected" || e.kind == "disconnected" ||
      e.kind == "channel_ready" || e.kind == "sync_done") {
    broadcast(e);
    if (e.kind == "channel_ready" || e.kind == "sync_done")
      return;
  }
  // Synchronization is group-owned; existing order waiters never consume its
  // request.
  bool sync = e.kind == "message" && e.protocol == "98" && e.message == 5;
  std::vector<uint64_t> resumed;
  if (!sync && e.kind != "connected" && e.kind != "disconnected") {
    for (auto &[id, f] : flows_) {
      if (f->request().group != e.group)
        continue;
      if (!f->request().client.empty() && f->request().client != e.client)
        continue;
      if (f->resume(e, now_ms()))
        resumed.push_back(id);
    }
    if (resumed.size() > 1)
      throw std::runtime_error("ambiguous waiting flows");
    if (!resumed.empty()) {
      auto id = resumed.front();
      if (cancel_message(e)) {
        auto epoch = flows_.at(id)->epoch();
        cancel_pending(id, epoch);
        // Keep explicit remembered history and completed frames. Ordinary
        // retained-but-unsent frames must not reappear in a later replay.
        // A partially written frame remains in its socket queue; sent() makes
        // its retained copy eligible again when the complete frame is written.
        for (auto &record : replay_)
          if (record.frame.flow == id && record.frame.epoch < epoch &&
              !boolean(record.frame.completion.fields, "_remembered", false) &&
              !boolean(record.frame.completion.fields, "_sent", false))
            record.frame.completion.fields.set("_cancelled_before_send",
                                               Json(true));
      }
      advance(id);
      validate_capacity();
      return;
    }
  }
  const RuleSpec *selected = nullptr;
  bool tied = false;
  Json ctx = context(e);
  for (const auto &r : catalog_.rules()) {
    auto key = hit_key(r, e);
    auto it = hits_.find(key);
    size_t hits = it == hits_.end() ? 0 : it->second;
    if (r.max_hits && hits >= r.max_hits)
      continue;
    if (!matches(r.match, ctx))
      continue;
    if (!selected || r.priority > selected->priority) {
      selected = &r;
      tied = false;
    } else if (r.priority == selected->priority)
      tied = true;
  }
  if (tied)
    throw std::runtime_error("ambiguous matching rules");
  if (!selected) {
    if (e.kind == "message" || e.kind == "gate") {
      report_.record("uncovered", ctx);
      if (e.kind == "gate")
        throw std::runtime_error("GATE_TARGET_ERROR");
    }
    return;
  }
  ++hits_[hit_key(*selected, e)];
  Json hit = event_meta(e);
  hit.set("rule", Json(selected->id));
  report_.record("matched", hit);
  if (flows_.size() >= catalog_.limits().flows)
    throw std::runtime_error("flow capacity");
  auto id = next_flow_++;
  auto flow =
      std::make_unique<ScenarioInstance>(id, *selected, e, std::move(ctx));
  auto &order = order_numbers_[e.group];
  if (order >= 9999999999999999ull)
    throw std::runtime_error("simulated order id exhausted");
  flow->set_variable("order_sys_no", number(++order));
  flow->set_variable("order_sys_no_text", Json(std::to_string(order)));
  flows_.emplace(id, std::move(flow));
  advance(id);
  validate_capacity();
}
void ScenarioEngine::advance(uint64_t id) {
  unschedule(id);
  size_t budget = 0;
  while (flows_.count(id)) {
    auto &f = *flows_.at(id);
    if (f.waiting() || f.recovering()) {
      schedule(id);
      return;
    }
    auto next = f.next();
    if (!next) {
      flows_.erase(id);
      return;
    }
    if (++budget > catalog_.limits().actions)
      throw std::runtime_error("step execution limit");
    auto s = *next;
    auto op = text(s, "action");
    if (op == "send" || op == "remember" || op == "resume_send")
      send(f, s);
    else if (op == "end") {
      flows_.erase(id);
      return;
    } else if (op == "set")
      f.set_variable(text(s, "name"), evaluate(s["value"], f.context()));
    else if (op == "delay") {
      Json b = object();
      b.set("after_ms", s["ms"]);
      b.set("steps", array());
      f.wait(one_step(b), now_ms());
      schedule(id);
      return;
    } else if (op == "select") {
      f.wait(s["branches"], now_ms());
      schedule(id);
      return;
    } else if (op == "await") {
      Json branches = array(), success = object(), timeout = object();
      success.set("match", s["match"]);
      success.set("steps", s.has("then") ? s["then"] : array());
      branches.push_back(success);
      timeout.set("after_ms", s["timeout_ms"]);
      Json fail = object();
      fail.set("action", Json("fail"));
      fail.set("reason", Json("await timeout"));
      timeout.set("steps", s.has("timeout") ? s["timeout"] : one_step(fail));
      branches.push_back(timeout);
      f.wait(branches, now_ms());
      schedule(id);
      return;
    } else if (op == "fail")
      throw std::runtime_error(text(s, "reason", "scenario failed"));
    else if (op == "close") {
      auto token = f.request().connection;
      transport_.close(token);
      return;
    } else if (op == "listen")
      transport_.listen(f.request().group, text(s, "endpoint"),
                        boolean(s, "enabled", true));
    else if (op == "replay")
      replay(f.request());
    else if (op == "outage") {
      Event target = f.request();
      std::string endpoint = text(s, "endpoint", target.endpoint);
      Json ports = transport_.endpoints();
      std::string role;
      for (auto &key : ports[target.group].keys())
        if (text(ports[target.group][key], "id") == endpoint)
          role = key;
      if (role.empty())
        throw std::runtime_error("unknown outage endpoint");
      Event control = target;
      control.connection = {};
      control.client.clear();
      auto fid = next_flow_++;
      auto fault = std::make_unique<ScenarioInstance>(fid, fault_rule_, control,
                                                      context(control));
      Json restore = object();
      restore.set("action", Json("listen"));
      restore.set("endpoint", Json(endpoint));
      restore.set("enabled", Json(true));
      Json branch = object();
      branch.set("after_ms", s["duration_ms"]);
      branch.set("steps", one_step(restore));
      fault->wait(one_step(branch), now_ms());
      flows_.emplace(fid, std::move(fault));
      schedule(fid);
      transport_.listen(target.group, endpoint, false);
      auto connections = transport_.resolve(target.group, role, "");
      for (auto token : connections)
        transport_.close(token);
      if (target.connection.id && flows_.count(id) == 0)
        return;
    } else
      throw std::runtime_error("unhandled scenario action");
  }
}
void ScenarioEngine::send(ScenarioInstance &flow, const Json &step) {
  if (flow.resume_target().id && text(step, "action") == "send" &&
      !step.has("target")) {
    report_.record("cancelled_old_send", event_meta(flow.request()));
    return;
  }
  auto spec = catalog_.message_template(text(step, "template"));
  auto ctx = flow.context();
  ctx.set("endpoints", transport_.endpoints());
  Json fields = evaluate(spec["fields"], ctx);
  if (step.has("fields")) {
    auto extra = evaluate(step["fields"], ctx);
    for (auto &k : extra.keys())
      fields.set(k, extra[k]);
  }
  auto protocol = text(spec, "protocol");
  uint32_t message = integer(spec, "message");
  ConnectionToken target = flow.request().connection;
  std::string role = flow.request().role;
  auto group = flow.request().group;
  if (text(step, "action") == "resume_send") {
    target = flow.resume_target();
    if (!target.id)
      throw std::runtime_error("resume_send has no authorized connection");
  }
  if (step.has("target")) {
    role = step["target"].as_string();
    auto candidates = transport_.resolve(group, role, flow.request().client);
    if (candidates.size() != 1)
      throw std::runtime_error("send target missing or ambiguous");
    target = candidates.front();
  }
  if (protocol != (role == "c98" ? "98" : role == "gewei" ? "gewei" : "fpga"))
    throw std::runtime_error("message protocol differs from target");
  if (!flow.request().client.empty()) {
    const auto &client = clients_.get(group, flow.request().client).fields;
    for (auto key : {"fund_account_id", "cust_id", "board_no", "user_id"})
      if (fields.has(key) && client.has(key) &&
          dump(fields[key]) != dump(client[key]))
        throw std::runtime_error(
            std::string("response identity differs from configured client: ") +
            key);
  }
  auto required = [&](std::initializer_list<const char *> names) {
    for (auto name : names)
      if (!fields.has(name))
        throw std::runtime_error(
            std::string("response missing identity/correlation field: ") +
            name);
  };
  if (protocol == "98" && message == 800006)
    required({"cust_id", "client_seq_id", "fund_account_array"});
  else if (protocol == "98" && message >= 100000)
    required({"fund_account_id", "cust_id", "branch_id", "client_seq_id"});
  if (protocol == "gewei" &&
      (message == 2001 || message == 2002 || message == 2003 ||
       message == 2004 || message == 2005 || message == 2010))
    required({"fund_account_id", "cust_id", "branch_id", "account_id",
              "client_seq_id"});
  if (protocol == "gewei" && (message == 2003 || message == 2004 ||
                              message == 2005 || message == 2010))
    required({"order_id"});
  if (protocol == "fpga" && message == 2006)
    required({"fund_account_id", "branch_id", "cust_req_no", "board_no",
              "user_id", "session_id"});
  if (protocol == "fpga" &&
      (message == 2001 || message == 2002 || message == 2003))
    required({"board_no", "user_id", "cust_req_no", "order_sys_no"});
  bool retain =
      boolean(step, "retain", false) || text(step, "action") == "remember";
  bool anomalous = boolean(step, "anomaly", false);
  uint16_t partition = 0;
  int64_t index = 0;
  if (protocol == "98" &&
      (message == 290001 || message == 190001 ||
       std::set<uint32_t>{210115, 210215, 211915, 211215, 7200715, 7201715}
           .count(message))) {
    int64_t p = integer(step, "partition", integer(fields, "partition", 1));
    if (p < 0 || p > 255)
      throw std::runtime_error("98 partition range");
    partition = uint16_t(p);
    auto &seq = c98_sequences_[{group, partition}];
    if (anomalous && fields.has("index"))
      index = integer(fields, "index");
    else {
      if (seq >= INT32_MAX)
        throw std::runtime_error("98 record number exhausted");
      index = ++seq;
    }
    fields.set("partition", number(partition));
    fields.set("index", number(index));
  }
  if (protocol == "fpga" &&
      (message == 2001 || message == 2002 || message == 2003)) {
    auto &seq = fpga_sequences_[group];
    if (!anomalous || !fields.has("session_seq_no")) {
      if (seq == INT64_MAX)
        throw std::runtime_error("FPGA sequence exhausted");
      fields.set("session_seq_no", number(++seq));
    }
  }
  if (protocol == "98" && index > 0 &&
      blocked_partitions_.count({group, partition}))
    retain = true;
  if (protocol == "fpga" && !flow.request().client.empty() &&
      !fields.has("header")) {
    const auto &client = clients_.get(group, flow.request().client).fields;
    Json head = object();
    for (auto key : {"board_no", "user_id", "session_id"})
      head.set(key, number(integer(client, key)));
    fields.set("header", head);
  }
  PendingFrame frame;
  frame.flow = flow.id();
  frame.epoch = flow.epoch();
  frame.required = boolean(step, "required", true);
  frame.bytes = (protocol == "98" ? c98_ : fast_).encode(message, fields);
  frame.completion = flow.request();
  frame.completion.kind = "sent";
  frame.completion.connection = target;
  frame.completion.role = role;
  frame.completion.protocol = protocol;
  frame.completion.message = message;
  frame.completion.fields = fields;
  if (text(step, "action") == "remember")
    frame.completion.fields.set("_remembered", Json(true));
  if (frame.bytes.size() > catalog_.limits().frame_bytes)
    throw std::runtime_error("frame limit");
  if (retain) {
    if (protocol != "98" || index <= 0)
      throw std::runtime_error("remember requires a positive 98 record");
    for (auto &r : replay_)
      if (r.group == group && r.partition == partition && r.index == index)
        throw std::runtime_error("duplicate retained record key");
    if (replay_.size() >= catalog_.limits().replay_count ||
        frame.bytes.size() > catalog_.limits().replay_bytes - replay_bytes_)
      throw std::runtime_error("replay capacity");
    replay_bytes_ += frame.bytes.size();
    replay_.push_back(ReplayRecord{group, partition, index, frame});
  }
  if (text(step, "action") == "remember") {
    blocked_partitions_.insert({group, partition});
    return;
  }
  if (protocol == "98" &&
      (syncing_.count(group) ||
       (index > 0 && blocked_partitions_.count({group, partition})))) {
    size_t bytes = transport_.pending_bytes();
    for (auto &[g, frames] : deferred_)
      for (auto &f : frames)
        bytes += f.bytes.size();
    if (bytes + frame.bytes.size() > catalog_.limits().total_send_bytes)
      throw std::runtime_error("deferred send limit");
    deferred_[group].push_back(std::move(frame));
    return;
  }
  size_t queued = transport_.pending_bytes();
  for (auto &[g, frames] : deferred_)
    for (auto &f : frames)
      queued += f.bytes.size();
  if (queued + frame.bytes.size() > catalog_.limits().total_send_bytes)
    throw std::runtime_error("global send limit");
  report_.record("queued", event_meta(frame.completion));
  transport_.send(target, std::move(frame));
}
void ScenarioEngine::cancel_pending(uint64_t flow, uint64_t epoch) {
  transport_.cancel_frames(flow, epoch);
  // Deferred frames have no written prefix. Cancel by the originating flow,
  // even when its target is a different, still-live connection.
  for (auto &[group, frames] : deferred_)
    for (auto it = frames.begin(); it != frames.end();)
      if (it->flow == flow && it->epoch < epoch)
        it = frames.erase(it);
      else
        ++it;
}
void ScenarioEngine::on_disconnect(const Event &e) {
  if (syncing_.count(e.group) && syncing_.at(e.group).id == e.connection.id)
    syncing_.erase(e.group);
  for (auto &[group, frames] : deferred_)
    for (auto it = frames.begin(); it != frames.end();)
      if (it->completion.connection.id == e.connection.id) {
        auto flow = flows_.find(it->flow);
        bool cancelled =
            flow != flows_.end() &&
            (flow->second->request().connection.id == e.connection.id ||
             flow->second->resume_target().id == e.connection.id);
        if (it->required && !cancelled)
          report_.record("required_lost", event_meta(it->completion));
        it = frames.erase(it);
      } else
        ++it;
  for (auto it = sync_requests_.begin(); it != sync_requests_.end();)
    if (it->connection.id == e.connection.id)
      it = sync_requests_.erase(it);
    else
      ++it;
  std::vector<uint64_t> remove;
  for (auto &[id, f] : flows_) {
    if ((f->request().connection.id != e.connection.id &&
         f->resume_target().id != e.connection.id) ||
        !e.connection.id)
      continue;
    unschedule(id);
    if (f->rule().disconnect == "cancel") {
      cancel_pending(id, UINT64_MAX);
      remove.push_back(id);
    } else {
      f->disconnected();
      cancel_pending(id, UINT64_MAX);
    }
  }
  for (auto id : remove)
    flows_.erase(id);
  for (auto it = notifications_.begin(); it != notifications_.end();)
    if (it->connection.id == e.connection.id)
      it = notifications_.erase(it);
    else
      ++it;
  // The connection owner removes the socket before dispatching disconnected
  // rules, so those rules cannot resolve or recursively close this connection.
}
void ScenarioEngine::broadcast(const Event &e) {
  std::vector<uint64_t> ids;
  for (auto &[id, f] : flows_)
    if (f->request().group == e.group)
      ids.push_back(id);
  for (auto id : ids) {
    if (e.kind == "channel_ready" || e.kind == "sync_done") {
      auto live = transport_.resolve(e.group, e.role, "");
      bool present = false;
      for (auto token : live)
        if (token.id == e.connection.id &&
            token.generation == e.connection.generation)
          present = true;
      if (!present)
        return;
    }
    if (!flows_.count(id))
      continue;
    auto &f = *flows_.at(id);
    if (f.recovering()) {
      bool reconnect = f.rule().disconnect == "await_reconnect" &&
                       e.kind == "channel_ready" &&
                       (e.role == f.request().role ||
                        (e.role.rfind("fpga_gw_", 0) == 0 &&
                         f.request().role.rfind("fpga_gw_", 0) == 0));
      bool sync = f.rule().disconnect == "await_98_sync" &&
                  e.kind == "sync_done" && e.protocol == "98";
      if ((reconnect || sync) &&
          e.connection.generation > std::max(f.request().connection.generation,
                                             f.resume_target().generation) &&
          (e.client.empty() || e.client == f.request().client)) {
        bool covered = true;
        if (sync) {
          for (const auto &r : replay_)
            if (r.frame.flow == id &&
                (!boolean(r.frame.completion.fields, "_cancelled_before_send",
                          false) ||
                 boolean(r.frame.completion.fields, "_sent", false))) {
              auto key = std::to_string(r.partition);
              if (!e.fields.has(key) || integer(e.fields, key, -1) < r.index)
                covered = false;
            }
        }
        if (covered) {
          f.recovered(e.connection);
          if (!f.waiting())
            advance(id);
          else
            schedule(id);
        }
      }
    } else if (f.resume(e, now_ms()))
      advance(id);
  }
}
void ScenarioEngine::replay(const Event &e) {
  if (syncing_.count(e.group)) {
    if (sync_requests_.size() >= catalog_.limits().actions)
      throw std::runtime_error("sync request capacity");
    sync_requests_.push_back(e);
    return;
  }
  std::map<uint16_t, int64_t> cursors;
  bool all = false;
  const auto &a = e.fields["no_parition_array"];
  for (size_t i = 0; i < a.size(); ++i) {
    int64_t p = integer(a[i], "partition"), n = integer(a[i], "index");
    if (p == 0 && n == -1)
      all = true;
    else
      cursors[uint16_t(p)] = n;
  }
  syncing_[e.group] = e.connection;
  Json covered = object();
  for (auto &[p, n] : cursors)
    covered.set(std::to_string(p), number(n));
  for (auto &r : replay_) {
    if (r.group != e.group ||
        (boolean(r.frame.completion.fields, "_cancelled_before_send", false) &&
         !boolean(r.frame.completion.fields, "_sent", false)))
      continue;
    auto it = cursors.find(r.partition);
    if (!all && (it == cursors.end() || r.index <= it->second))
      continue;
    auto frame = r.frame;
    frame.offset = 0;
    // The group sync batch now owns this copy. Original-order cancellation
    // cannot remove history while leaving the batch's sync end behind.
    frame.completion.fields.set("_origin_flow", number(frame.flow));
    frame.flow = 0;
    frame.epoch = 0;
    frame.completion.connection = e.connection;
    frame.completion.fields.set("_replayed", Json(true));
    transport_.send(e.connection, std::move(frame));
    auto key = std::to_string(r.partition);
    covered.set(key, number(std::max(integer(covered, key, -1), r.index)));
  }
  PendingFrame end;
  end.bytes = c98_.encode(6, object());
  end.completion = e;
  end.completion.kind = "sync_done";
  end.completion.fields = covered;
  end.completion.message = 6;
  end.completion.sequence = next_batch_++;
  transport_.send(e.connection, std::move(end));
}
void ScenarioEngine::sent(const PendingFrame &frame) {
  if (notifications_.size() >= catalog_.limits().actions)
    throw std::runtime_error("notification capacity");
  auto e = frame.completion;
  if (e.protocol == "98" && e.kind != "sync_done")
    for (auto &record : replay_)
      if (record.group == e.group &&
          record.frame.flow ==
              uint64_t(integer(e.fields, "_origin_flow", frame.flow)) &&
          record.partition == integer(e.fields, "partition", -1) &&
          record.index == integer(e.fields, "index", -1))
        record.frame.completion.fields.set("_sent", Json(true));
  auto evidence = context(e);
  std::string raw;
  raw.reserve(frame.bytes.size() * 2);
  const char *hex = "0123456789abcdef";
  for (unsigned char b : frame.bytes) {
    raw += hex[b >> 4];
    raw += hex[b & 15];
  }
  evidence.set("wire_hex", Json(raw));
  report_.record("sent", evidence);
  if (e.kind == "sync_done") {
    syncing_.erase(e.group);
    for (auto it = blocked_partitions_.begin();
         it != blocked_partitions_.end();) {
      auto key = std::to_string(it->second);
      bool covered = it->first == e.group && e.fields.has(key);
      if (covered)
        for (const auto &record : replay_)
          if (record.group == e.group && record.partition == it->second &&
              boolean(record.frame.completion.fields, "_remembered", false) &&
              record.index > integer(e.fields, key, -1)) {
            covered = false;
            break;
          }
      if (covered)
        it = blocked_partitions_.erase(it);
      else
        ++it;
    }
    notifications_.push_back(e);
    auto &frames = deferred_[e.group];
    for (auto it = frames.begin(); it != frames.end();) {
      auto &f = *it;
      auto p = integer(f.completion.fields, "partition", -1),
           index = integer(f.completion.fields, "index", -1);
      if (p >= 0 && blocked_partitions_.count({e.group, uint16_t(p)})) {
        ++it;
        continue;
      }
      if (p >= 0 && index <= integer(e.fields, std::to_string(p), -1)) {
        it = frames.erase(it);
        continue;
      }
      transport_.send(f.completion.connection, std::move(f));
      it = frames.erase(it);
    }
    for (auto it = sync_requests_.begin(); it != sync_requests_.end(); ++it)
      if (it->group == e.group) {
        Event next = *it;
        sync_requests_.erase(it);
        replay(next);
        break;
      }
  } else {
    bool ready = (e.protocol == "98" && e.message == 3) ||
                 (e.protocol == "gewei" && e.message == 2001 &&
                  integer(e.fields, "error_code") == 0) ||
                 (e.protocol == "fpga" && e.message == 2006 &&
                  integer(e.fields, "err_code") == 0);
    if (ready) {
      transport_.bind(e.connection, e.client, e.protocol == "98");
      e.kind = "channel_ready";
      if (e.protocol == "98")
        e.client.clear();
      notifications_.push_back(e);
    }
  }
}
void ScenarioEngine::unschedule(uint64_t id) {
  for (auto it = timers_.begin(); it != timers_.end();)
    if (it->second.first == id)
      it = timers_.erase(it);
    else
      ++it;
}
void ScenarioEngine::schedule(uint64_t id) {
  unschedule(id);
  auto it = flows_.find(id);
  if (it == flows_.end())
    return;
  auto due = it->second->due();
  if (due == INT64_MAX)
    return;
  if (timers_.size() >= catalog_.limits().actions ||
      next_schedule_ == UINT64_MAX)
    throw std::runtime_error("timer capacity");
  timers_.emplace(std::make_pair(due, next_schedule_++),
                  std::make_pair(id, it->second->epoch()));
}
Millis ScenarioEngine::next_due() const {
  return !notifications_.empty() ? now_ms()
         : timers_.empty()       ? INT64_MAX
                                 : timers_.begin()->first.first;
}
void ScenarioEngine::tick(Millis now) {
  while (!notifications_.empty()) {
    Event e = notifications_.front();
    notifications_.pop_front();
    dispatch(e);
  }
  size_t budget = 0;
  while (!timers_.empty() && timers_.begin()->first.first <= now) {
    auto task = timers_.begin()->second;
    timers_.erase(timers_.begin());
    auto it = flows_.find(task.first);
    if (it == flows_.end() || it->second->epoch() != task.second)
      continue;
    if (++budget > catalog_.limits().actions)
      throw std::runtime_error("timer dispatch limit");
    Event e = it->second->request();
    e.kind = "timer";
    if (it->second->resume(e, now))
      advance(task.first);
  }
  validate_capacity();
}
Json ScenarioEngine::status() const {
  Json j = object(), hits = object();
  size_t missing = 0;
  for (auto &r : catalog_.rules()) {
    size_t total = 0;
    for (auto &[key, n] : hits_)
      if (key.rfind(r.id + "/", 0) == 0)
        total += n;
    hits.set(r.id, number(total));
    if (total < r.min_hits)
      ++missing;
  }
  j.set("hits", hits);
  j.set("missing_rules", number(missing));
  j.set("pending_required", number(flows_.size()));
  size_t deferred = 0;
  for (auto &[g, frames] : deferred_)
    deferred += frames.size();
  j.set("deferred", number(deferred));
  j.set("syncing", number(syncing_.size()));
  return j;
}
void ScenarioEngine::stop() {
  timers_.clear();
  flows_.clear();
  sync_requests_.clear();
  notifications_.clear();
  deferred_.clear();
  syncing_.clear();
}
} // namespace mock_server
