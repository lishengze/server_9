#include "mock_server.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <signal.h>
#include <stdexcept>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <unistd.h>
namespace mock_server {
namespace {
std::string evidence_path(const std::string &dir) {
  std::filesystem::create_directories(dir);
  return dir + "/events.jsonl";
}
Event connection_event(ConnectionSession &c, const std::string &kind) {
  Event e;
  e.kind = kind;
  e.group = c.endpoint().group;
  e.endpoint = c.endpoint().id;
  e.role = c.endpoint().role;
  e.protocol = c.endpoint().protocol;
  e.connection = c.token();
  e.fields = object();
  return e;
}
} // namespace
MockServer::MockServer(Json config, std::string run, std::string dir, int rd,
                       int wr)
    : catalog_(config), clients_(config["clients"], catalog_.limits()),
      report_(run, evidence_path(dir), catalog_.limits().log_bytes), c98_("98"),
      fast_(catalog_.pair() == "98+gewei" ? "gewei" : "fpga"),
      run_(std::move(run)), directory_(std::move(dir)), control_read_(rd),
      control_write_(wr) {
  if ((rd < 0) != (wr < 0))
    throw std::runtime_error("both control descriptors required");
  std::ofstream copy(directory_ + "/configuration.json");
  copy << dump(config) << '\n';
  if (!copy)
    throw std::runtime_error("cannot save configuration");
  for (auto &spec : catalog_.endpoints())
    endpoints_.push_back(
        std::make_unique<MockEndpoint>(spec, catalog_.limits()));
  Transport t;
  t.send = [this](ConnectionToken token, PendingFrame frame) {
    auto *c = connection(token);
    if (!c)
      throw std::runtime_error("send refers to a closed connection");
    size_t total = 0;
    for (auto &ep : endpoints_)
      for (auto token : ep->connections())
        total += ep->connection(token.id)->pending_bytes();
    if (frame.bytes.size() > catalog_.limits().total_send_bytes - total)
      throw std::runtime_error("global send capacity");
    c->queue_send(std::move(frame));
  };
  t.close = [this](ConnectionToken token) {
    // A rule explicitly closing a connection also aborts its current sync
    // batch.
    if (auto *c = connection(token)) {
      c->begin_close();
      c->cancel(0, UINT64_MAX);
    }
    close_connection(token);
  };
  t.listen = [this](const std::string &group, const std::string &id,
                    bool available) {
    for (auto &ep : endpoints_)
      if (ep->spec().group == group && ep->spec().id == id) {
        ep->set_available(available);
        Json j = object();
        j.set("group", Json(group));
        j.set("endpoint", Json(id));
        j.set("enabled", Json(available));
        report_.record("listen", j);
        return;
      }
    throw std::runtime_error("unknown listener");
  };
  t.resolve = [this](const std::string &group, const std::string &role,
                     const std::string &client) {
    std::vector<ConnectionToken> found;
    for (auto &ep : endpoints_)
      if (ep->spec().group == group && ep->spec().role == role)
        for (auto token : ep->connections()) {
          auto *c = ep->connection(token.id);
          if (!c->closed() && (client.empty() || c->bound(client)))
            found.push_back(token);
        }
    return found;
  };
  t.bind = [this](ConnectionToken token, const std::string &client, bool agw) {
    auto *c = connection(token);
    if (c && !c->closed())
      c->bind(client, agw);
  };
  t.endpoints = [this] { return endpoint_snapshot(); };
  t.pending_bytes = [this] {
    size_t total = 0;
    for (auto &ep : endpoints_)
      for (auto token : ep->connections())
        total += ep->connection(token.id)->pending_bytes();
    return total;
  };
  t.cancel_frames = [this](uint64_t flow, uint64_t epoch) {
    for (auto &ep : endpoints_)
      for (auto token : ep->connections())
        ep->connection(token.id)->cancel(flow, epoch);
  };
  engine_ = std::make_unique<ScenarioEngine>(catalog_, clients_, report_,
                                             std::move(t), c98_, fast_);
}
MockServer::~MockServer() {
  for (int fd : {signal_, timer_, epoll_, control_read_, control_write_})
    if (fd >= 0)
      ::close(fd);
}
ConnectionSession *MockServer::connection(ConnectionToken token) {
  for (auto &ep : endpoints_)
    if (auto *c = ep->connection(token.id))
      if (c->token().generation == token.generation)
        return c;
  return nullptr;
}
Json MockServer::endpoint_snapshot() const {
  Json all = object();
  for (auto &ep : endpoints_) {
    auto &s = ep->spec();
    if (!all.has(s.group))
      all.set(s.group, object());
    Json j = object();
    j.set("id", Json(s.id));
    j.set("host", Json(s.host));
    j.set("port", number(s.port));
    j.set("enabled", Json(ep->fd() >= 0));
    j.set("connections", number(ep->connections().size()));
    all[s.group].set(s.role, j);
  }
  return all;
}
void MockServer::close_connection(ConnectionToken token) {
  auto *c = connection(token);
  if (!c)
    return;
  auto e = connection_event(*c, "disconnected");
  c->begin_close();
  // Let live rules cancel their own pending frames before destroying the queue.
  // Ended flows no longer own a cancellation: their required frames must
  // finish.
  engine_->on_disconnect(e);
  if (c->pending_required())
    report_.record("required_lost", event_meta(e));
  for (auto &ep : endpoints_)
    if (ep->connection(token.id)) {
      ep->remove(token.id);
      break;
    }
  Json j = object();
  j.set("connection", number(token.id));
  j.set("group", Json(e.group));
  j.set("role", Json(e.role));
  report_.record("disconnected", j);
  engine_->dispatch(e);
}
void MockServer::control_reply(Json j) {
  j.set("v", number(1));
  j.set("run_id", Json(run_));
  j.set("event_seq", number(report_.record("control", j)));
  if (control_write_ < 0)
    return;
  auto line = dump(j) + "\n";
  if (line.size() > catalog_.limits().control_line ||
      line.size() > catalog_.limits().control_bytes - control_bytes_)
    throw std::runtime_error("control output capacity");
  control_bytes_ += line.size();
  control_output_.push_back(std::move(line));
}
void MockServer::flush_control() {
  while (!control_output_.empty()) {
    auto &line = control_output_.front();
    auto n = ::write(control_write_, line.data() + control_offset_,
                     line.size() - control_offset_);
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return;
      if (errno == EINTR)
        continue;
      throw std::runtime_error("control output closed");
    }
    if (!n)
      return;
    control_offset_ += size_t(n);
    control_bytes_ -= size_t(n);
    if (control_offset_ == line.size()) {
      control_output_.pop_front();
      control_offset_ = 0;
    }
  }
}
void MockServer::control() {
  char buffer[4096];
  while (true) {
    auto n = ::read(control_read_, buffer, sizeof(buffer));
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        break;
      if (errno == EINTR)
        continue;
      throw std::runtime_error("control read error");
    }
    if (!n)
      throw std::runtime_error("control EOF before finish");
    control_input_.append(buffer, size_t(n));
    if (control_input_.size() > catalog_.limits().control_bytes)
      throw std::runtime_error("control input capacity");
    size_t end;
    while ((end = control_input_.find('\n')) != std::string::npos) {
      if (end + 1 > catalog_.limits().control_line)
        throw std::runtime_error("control line too long");
      auto j = parse_json(control_input_.substr(0, end));
      control_input_.erase(0, end + 1);
      only_keys(j, {"v", "run_id", "type", "seq", "name", "scope", "reason"});
      if (integer(j, "v") != 1 || text(j, "run_id") != run_ ||
          integer(j, "seq") != int64_t(command_sequence_ + 1))
        throw std::runtime_error("control version/run/sequence mismatch");
      ++command_sequence_;
      auto type = text(j, "type");
      Json reply = object();
      reply.set("type", Json("ack"));
      reply.set("seq", number(command_sequence_));
      reply.set("ok", Json(true));
      if (type == "inspect") {
        Json snap = engine_->status();
        snap.set("endpoints", endpoint_snapshot());
        snap.set("evidence", report_.snapshot());
        reply.set("snapshot", snap);
      } else if (type == "gate") {
        auto &scope = j["scope"];
        only_keys(scope, {"group_id", "fixture_id", "correlation"});
        Event e;
        e.kind = "gate";
        e.group = text(scope, "group_id");
        e.client = text(scope, "fixture_id");
        e.fields = object();
        e.fields.set("name", Json(text(j, "name")));
        e.fields.set("correlation", scope.has("correlation")
                                        ? scope["correlation"]
                                        : object());
        if (e.group.empty() || text(j, "name").empty())
          throw std::runtime_error("gate needs name and group");
        engine_->dispatch(e);
      } else if (type == "finish") {
        control_reply(reply);
        finish(0, "driver finish");
        return;
      } else if (type == "abort") {
        control_reply(reply);
        finish(1, text(j, "reason", "driver abort"));
        return;
      } else
        throw std::runtime_error("unknown control command");
      control_reply(reply);
    }
    if (control_input_.size() > catalog_.limits().control_line)
      throw std::runtime_error("control line too long");
  }
}
void MockServer::update_epoll() {
  Millis deadline = stopping_
                        ? finishing_ + 2000
                        : std::min(started_ + catalog_.limits().deadline_ms,
                                   engine_->next_due());
  itimerspec timer{};
  timer.it_value.tv_sec = deadline / 1000;
  timer.it_value.tv_nsec = (deadline % 1000) * 1000000;
  if (timerfd_settime(timer_, TFD_TIMER_ABSTIME, &timer, nullptr) < 0)
    throw std::runtime_error("timer arm failed");
  std::map<int, uint32_t> desired;
  desired[timer_] = EPOLLIN;
  desired[signal_] = EPOLLIN;
  if (control_read_ >= 0 && !stopping_)
    desired[control_read_] = EPOLLIN;
  if (control_write_ >= 0 && !control_output_.empty())
    desired[control_write_] = EPOLLOUT;
  for (auto &ep : endpoints_) {
    if (ep->fd() >= 0)
      desired[ep->fd()] = EPOLLIN;
    for (auto t : ep->connections()) {
      auto *c = ep->connection(t.id);
      desired[c->fd()] =
          EPOLLIN | (c->pending_bytes() ? uint32_t(EPOLLOUT) : uint32_t(0));
    }
  }
  for (auto fd : registered_)
    if (!desired.count(fd))
      epoll_ctl(epoll_, EPOLL_CTL_DEL, fd, nullptr);
  registered_.clear();
  for (auto [fd, events] : desired) {
    epoll_event ev{};
    ev.events = events;
    ev.data.fd = fd;
    if (epoll_ctl(epoll_, EPOLL_CTL_MOD, fd, &ev) < 0 &&
        epoll_ctl(epoll_, EPOLL_CTL_ADD, fd, &ev) < 0)
      throw std::runtime_error(std::string("epoll register: ") +
                               strerror(errno));
    registered_.insert(fd);
  }
}
void MockServer::finish(int code, const std::string &why) {
  if (stopping_)
    return;
  std::string reason = why;
  auto state = engine_->status();
  size_t pending = 0;
  for (auto &ep : endpoints_)
    for (auto token : ep->connections())
      pending += ep->connection(token.id)->pending_required();
  auto counts = report_.snapshot()["counts"];
  if (code == 0 &&
      (integer(counts, "uncovered", 0) || integer(counts, "required_lost", 0) ||
       integer(state, "missing_rules") || integer(state, "pending_required") ||
       integer(state, "deferred") || integer(state, "syncing") || pending)) {
    code = 1;
    reason = "finish with required rules, flows or frames incomplete";
  }
  stopping_ = true;
  outcome_ = code;
  finishing_ = now_ms();
  engine_->stop();
  for (auto &ep : endpoints_) {
    ep->set_available(false);
    for (auto token : ep->connections())
      ep->remove(token.id);
  }
  auto summary = report_.finalize(code, reason);
  summary.set("pending_required", number(integer(state, "pending_required")));
  summary.set("rule_status", state);
  std::ofstream out(directory_ + "/summary.json");
  out << dump(summary) << '\n';
  if (!out)
    throw std::runtime_error("cannot write summary");
  control_reply(summary);
}
int MockServer::run() {
  started_ = now_ms();
  try {
    signal(SIGPIPE, SIG_IGN);
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    if (sigprocmask(SIG_BLOCK, &mask, nullptr) < 0)
      throw std::runtime_error("signal mask");
    signal_ = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    timer_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    epoll_ = epoll_create1(EPOLL_CLOEXEC);
    if (signal_ < 0 || timer_ < 0 || epoll_ < 0)
      throw std::runtime_error("event descriptors");
    if (control_read_ >= 0) {
      nonblocking(control_read_);
      nonblocking(control_write_);
    }
    Json endpoints = array();
    for (auto &ep : endpoints_) {
      bool enabled = ep->spec().enabled;
      ep->set_available(true);
      if (!enabled)
        ep->set_available(false);
      auto &s = ep->spec();
      Json p = object();
      p.set("group_id", Json(s.group));
      p.set("endpoint_id", Json(s.id));
      p.set("role", Json(s.role));
      p.set("address", Json(s.host));
      p.set("port", number(s.port));
      p.set("enabled", Json(enabled));
      endpoints.push_back(p);
    }
    Json ready = object();
    ready.set("type", Json("ready"));
    ready.set("endpoints", endpoints);
    ready.set("hash", Json(hash_file(directory_ + "/configuration.json")));
    control_reply(ready);
    while (true) {
      if (stopping_ &&
          (control_output_.empty() || now_ms() - finishing_ >= 2000))
        break;
      update_epoll();
      epoll_event events[128];
      int count = epoll_wait(epoll_, events, 128, -1);
      if (count < 0) {
        if (errno == EINTR)
          continue;
        throw std::runtime_error("epoll wait");
      }
      std::set<int> readable;
      for (int i = 0; i < count; ++i)
        if (events[i].events & (EPOLLIN | EPOLLERR | EPOLLHUP))
          readable.insert(events[i].data.fd);
      if (readable.count(timer_)) {
        uint64_t ticks;
        while (::read(timer_, &ticks, sizeof(ticks)) > 0) {
        }
      }
      if (readable.count(signal_)) {
        signalfd_siginfo info{};
        ::read(signal_, &info, sizeof(info));
        finish(1, "interrupted by signal");
      }
      if (!stopping_) {
        for (auto &ep : endpoints_)
          if (ep->fd() >= 0 && readable.count(ep->fd())) {
            for (size_t accepted = 0; accepted < catalog_.limits().connections;
                 ++accepted) {
              size_t total = 0;
              for (auto &p : endpoints_)
                total += p->connections().size();
              auto *c = ep->accept(next_connection_);
              if (!c)
                break;
              if (total >= catalog_.limits().connections) {
                ep->remove(next_connection_);
                throw std::runtime_error("connection capacity");
              }
              ++next_connection_;
              if (ep->spec().role == "fpga_core") {
                auto ids = clients_.clients(ep->spec().group);
                c->bind(ids.front(), false);
              }
              auto event = connection_event(*c, "connected");
              Json evidence = object();
              evidence.set("connection", number(event.connection.id));
              evidence.set("role", Json(event.role));
              evidence.set("group", Json(event.group));
              report_.record("connected", evidence);
              engine_->dispatch(event);
              if (ep->fd() < 0)
                break;
            }
          }
        std::vector<ConnectionToken> tokens;
        for (auto &ep : endpoints_)
          for (auto token : ep->connections())
            tokens.push_back(token);
        std::sort(tokens.begin(), tokens.end(),
                  [](auto a, auto b) { return a.id < b.id; });
        for (auto token : tokens) {
          auto *c = connection(token);
          if (!c || !readable.count(c->fd()))
            continue;
          auto received =
              c->receive(c->endpoint().protocol == "98" ? c98_ : fast_);
          if (c->closed()) {
            if (!received.empty()) {
              auto dropped = event_meta(connection_event(*c, "disconnected"));
              dropped.set("messages", number(received.size()));
              report_.record("received_before_disconnect", dropped);
            }
            close_connection(token);
            continue;
          }
          for (auto &e : received) {
            if (!connection(token))
              break;
            engine_->dispatch(e);
          }
        }
        if (control_read_ >= 0 && readable.count(control_read_))
          control();
        if (!stopping_) {
          engine_->tick(now_ms());
          for (auto token : tokens) {
            auto *c = connection(token);
            if (!c)
              continue;
            for (auto &frame : c->flush()) {
              engine_->sent(frame);
            }
            if (c->closed())
              close_connection(token);
          }
          if (now_ms() - started_ >= catalog_.limits().deadline_ms)
            finish(1, "run deadline exceeded");
        }
      }
      if (control_write_ >= 0)
        flush_control();
    }
  } catch (const std::exception &e) {
    try {
      Json error = object();
      error.set("type", Json("fatal"));
      error.set("code", Json("MOCK_ERROR"));
      error.set("message", Json(e.what()));
      control_reply(error);
      finish(2, e.what());
      Millis until = now_ms() + 2000;
      while (!control_output_.empty() && now_ms() < until) {
        flush_control();
        if (!control_output_.empty()) {
          usleep(1000);
        }
      }
    } catch (...) {
      outcome_ = 2;
    }
  }
  return outcome_;
}
} // namespace mock_server
