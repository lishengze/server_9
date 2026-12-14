#include "driver.h"
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <signal.h>
#include <sys/poll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
namespace mock_server {
namespace {
volatile sig_atomic_t interrupted = 0;
void supervisor_signal(int signal_number) { interrupted = signal_number; }
void save(const std::string &path, const Json &j) {
  std::ofstream out(path);
  out << dump(j) << '\n';
  if (!out)
    throw std::runtime_error("cannot save " + path);
}
void append(std::ofstream &out, size_t &bytes, Json j) {
  j.set("time_ms", number(now_ms()));
  auto line = dump(j) + "\n";
  if (bytes + line.size() > (64u << 20))
    throw std::runtime_error("driver log capacity");
  bytes += line.size();
  out << line;
  out.flush();
  if (!out)
    throw std::runtime_error("driver log write");
}
void write_line(int fd, const Json &j, Millis deadline) {
  auto line = dump(j) + "\n";
  if (line.size() > (64u << 10))
    throw std::runtime_error("control command too long");
  size_t offset = 0;
  while (offset < line.size()) {
    if (now_ms() >= deadline)
      throw std::runtime_error("control write deadline");
    auto n = write(fd, line.data() + offset, line.size() - offset);
    if (n > 0)
      offset += size_t(n);
    else if (n < 0 &&
             (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
      pollfd p{fd, POLLOUT, 0};
      poll(&p, 1, 10);
    } else
      throw std::runtime_error("control write failed");
  }
}
Json read_line(int fd, std::string &buffer, Millis deadline) {
  while (true) {
    auto pos = buffer.find('\n');
    if (pos != std::string::npos) {
      if (pos + 1 > (64u << 10))
        throw std::runtime_error("control response too long");
      auto j = parse_json(buffer.substr(0, pos));
      buffer.erase(0, pos + 1);
      return j;
    }
    if (buffer.size() > (64u << 10))
      throw std::runtime_error("control response too long");
    if (now_ms() >= deadline)
      throw std::runtime_error("control read deadline");
    pollfd p{fd, POLLIN, 0};
    int result = poll(&p, 1, 10);
    if (result < 0 && errno != EINTR)
      throw std::runtime_error("control poll");
    char b[4096];
    auto n = read(fd, b, sizeof(b));
    if (n > 0)
      buffer.append(b, size_t(n));
    else if (!n)
      throw std::runtime_error("control EOF");
    else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
      throw std::runtime_error("control read");
  }
}
Json connection_attempts(const std::string &directory, const Json &endpoint,
                         int link_type) {
  Json records = array();
  std::regex pattern(
      R"(socket link connect (error|ok),link_type=([0-9]+),active_link=([0-9]+),(?:have_switch=[0-9]+,)?remote_ip=([0-9.]+),remote_port=([0-9]+),?(?:ret=(-?[0-9]+))?)");
  size_t bytes = 0;
  std::error_code ec;
  if (!std::filesystem::exists(directory))
    return records;
  for (const auto &file :
       std::filesystem::recursive_directory_iterator(directory))
    if (file.is_regular_file() && file.path().extension() == ".log") {
      std::ifstream input(file.path());
      std::string line;
      size_t lineno = 0;
      while (std::getline(input, line)) {
        ++lineno;
        bytes += line.size();
        if (line.size() > 65536 || bytes > (64u << 20))
          throw std::runtime_error("API log evidence limit");
        std::smatch match;
        if (!std::regex_search(line, match, pattern))
          continue;
        if (match[4].str() != text(endpoint, "host") ||
            std::stoi(match[5]) != integer(endpoint, "port") ||
            (link_type >= 0 && std::stoi(match[2]) != link_type))
          continue;
        Json record = object();
        record.set("result", Json(match[1].str()));
        record.set("link_type", number(std::stoi(match[2])));
        record.set("active_link", number(std::stoi(match[3])));
        record.set("file", Json(file.path().string()));
        record.set("line", number(lineno));
        record.set("raw", Json(line));
        records.push_back(record);
        if (records.size() > 16384)
          throw std::runtime_error("too many API connection records");
      }
    }
  return records;
}
size_t directory_size(const std::string &directory) {
  size_t size = 0;
  std::error_code ec;
  for (auto it = std::filesystem::recursive_directory_iterator(directory, ec);
       !ec && it != std::filesystem::recursive_directory_iterator();
       it.increment(ec))
    if (it->is_regular_file(ec))
      size += it->file_size(ec);
  if (ec)
    throw std::runtime_error("cannot inspect run directory");
  return size;
}
void terminate_group(pid_t pid) {
  kill(-pid, SIGTERM);
  Millis end = now_ms() + 2000;
  while (now_ms() < end) {
    int status;
    pid_t got = waitpid(-pid, &status, WNOHANG);
    if (got < 0 && errno == ECHILD)
      return;
    usleep(10000);
  }
  kill(-pid, SIGKILL);
  for (;;) {
    int status;
    auto n = waitpid(-pid, &status, 0);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      break;
  }
}
} // namespace
int run_worker(const std::string &case_path, const std::string &server,
               const std::string &directory) {
  signal(SIGPIPE, SIG_IGN);
  rlimit files{64u << 20, 64u << 20};
  if (setrlimit(RLIMIT_FSIZE, &files))
    return 2;
  Json result = object();
  result.set("outcome", number(2));
  pid_t child = -1;
  int in = -1, out = -1;
  std::unique_ptr<ApiCaller> caller;
  CallbackCollector collector;
  try {
    auto test = read_json(case_path);
    only_keys(test,
              {"name", "environment", "api", "steps", "deadline_ms", "mode"});
    auto name = text(test, "name");
    auto mode = text(test, "mode", "assert");
    if (mode != "assert" && mode != "observe")
      throw std::runtime_error("unknown case mode");
    auto environment = test["environment"];
    if (environment.is_string()) {
      auto p = std::filesystem::path(case_path).parent_path() /
               environment.as_string();
      environment = read_json(p.string());
    }
    save(directory + "/case.json", test);
    save(directory + "/environment.json", environment);
    auto deadline = now_ms() + integer(test, "deadline_ms", 60000);
    if (integer(test, "deadline_ms", 60000) <= 0)
      throw std::runtime_error("invalid deadline");
    int requests[2], responses[2];
    if (pipe(requests) || pipe(responses))
      throw std::runtime_error("control pipes");
    child = fork();
    if (child < 0)
      throw std::runtime_error("server fork");
    if (!child) {
      close(requests[1]);
      close(responses[0]);
      std::string rd = std::to_string(requests[0]),
                  wr = std::to_string(responses[1]),
                  cfg = directory + "/environment.json",
                  dir = directory + "/server";
      execl(server.c_str(), server.c_str(), "--config", cfg.c_str(), "--run-id",
            name.c_str(), "--output", dir.c_str(), "--control-read", rd.c_str(),
            "--control-write", wr.c_str(), nullptr);
      _exit(127);
    }
    close(requests[0]);
    close(responses[1]);
    in = responses[0];
    out = requests[1];
    nonblocking(in);
    nonblocking(out);
    fcntl(in, F_SETFD, FD_CLOEXEC);
    fcntl(out, F_SETFD, FD_CLOEXEC);
    std::string buffer;
    uint64_t event_seq = 0, command_seq = 0;
    auto response = [&](Millis until) {
      auto j = read_line(in, buffer, std::min(deadline, until));
      if (integer(j, "v") != 1 || text(j, "run_id") != name ||
          integer(j, "event_seq") <= int64_t(event_seq))
        throw std::runtime_error("invalid control response envelope");
      event_seq = integer(j, "event_seq");
      if (text(j, "type") == "error" || text(j, "type") == "fatal")
        throw std::runtime_error("server: " + text(j, "message"));
      return j;
    };
    auto ready = response(now_ms() + 5000);
    if (text(ready, "type") != "ready")
      throw std::runtime_error("server not ready");
    Json endpoints = object();
    for (size_t i = 0; i < ready["endpoints"].size(); ++i) {
      auto p = ready["endpoints"][i];
      auto group = text(p, "group_id");
      if (!endpoints.has(group))
        endpoints.set(group, object());
      Json item = object();
      item.set("host", p["address"]);
      item.set("port", p["port"]);
      endpoints[group].set(text(p, "role"), item);
    }
    save(directory + "/ready.json", ready);
    auto library_hash = hash_file(API_BINARY);
    auto source_manifest = read_json(SOURCE_MANIFEST);
    save(directory + "/source-manifest.json", source_manifest);
    result.set("source_manifest_sha256", Json(hash_file(SOURCE_MANIFEST)));
    result.set("api_library_sha256", Json(library_hash));
    std::ofstream log(directory + "/callbacks.jsonl");
    size_t log_bytes = 0, pending_bytes = 0;
    std::deque<Json> pending;
    Json ctx = object();
    ctx.set("vars", object());
    std::map<std::string, size_t> counts;
    caller = std::make_unique<ApiCaller>(
        collector, test.has("api") ? test["api"] : object(), endpoints,
        directory + "/api_log");
    auto drain = [&] {
      if (collector.failed())
        throw std::runtime_error("callback queue failed");
      for (auto &e : collector.take()) {
        append(log, log_bytes, e);
        ++counts[text(e, "type")];
        if (text(e, "type") == "driver_error")
          throw std::runtime_error(text(e, "message"));
        size_t size = dump(e).size();
        if (pending.size() >= 8192 || size > (16u << 20) - pending_bytes)
          throw std::runtime_error("unmatched callback capacity");
        pending_bytes += size;
        pending.push_back(std::move(e));
      }
    };
    auto command = [&](Json j) {
      j.set("v", number(1));
      j.set("run_id", Json(name));
      j.set("seq", number(++command_seq));
      write_line(out, j, std::min(deadline, now_ms() + 5000));
      auto ack = response(now_ms() + 5000);
      if (text(ack, "type") != "ack" ||
          integer(ack, "seq") != int64_t(command_seq) || !boolean(ack, "ok"))
        throw std::runtime_error("bad control acknowledgement");
      drain();
      return ack;
    };
    auto log_matches = [&](const Json &step) {
      const auto group = text(step, "group"), role = text(step, "role");
      const auto minimum = integer(step, "min_count", 1);
      if (minimum <= 0)
        throw std::runtime_error("log count must be positive");
      auto records = connection_attempts(directory + "/api_log/" + group,
                                         endpoints[group][role],
                                         integer(step, "link_type", -1));
      size_t found = 0;
      for (size_t n = 0; n < records.size(); ++n)
        if (text(records[n], "result") == text(step, "result", "error"))
          ++found;
      save(directory + "/connection-attempts.json", records);
      return found >= size_t(minimum);
    };
    std::vector<Json> deferred_logs;
    const auto &steps = test["steps"];
    if (!steps.is_array())
      throw std::runtime_error("driver steps required");
    bool finished = false;
    size_t assertions = 0, api_assertions = 0;
    for (size_t i = 0; i < steps.size(); ++i) {
      if (now_ms() >= deadline)
        throw std::runtime_error("worker deadline");
      drain();
      auto step = evaluate(steps[i], ctx);
      auto action = text(step, "action");
      if (action == "call") {
        only_keys(step, {"action", "command"});
        caller->submit(step["command"]);
      } else if (action == "wait" || action == "absent") {
        only_keys(step, {"action", "match", "count", "timeout_ms", "capture"});
        int64_t wanted = integer(step, "count", 1),
                timeout = integer(step, "timeout_ms", 5000);
        if (wanted <= 0 || timeout < 0)
          throw std::runtime_error("invalid wait limits");
        auto until = std::min(deadline, now_ms() + timeout);
        int64_t found = 0;
        while (true) {
          drain();
          for (auto it = pending.begin(); it != pending.end();) {
            if (matches(step["match"], *it)) {
              if (action == "absent")
                throw std::runtime_error("unexpected callback: " + dump(*it));
              if (text(*it, "type") != "call_begin")
                ++api_assertions;
              if (step.has("capture"))
                ctx["vars"].set(text(step, "capture"), *it);
              pending_bytes -= dump(*it).size();
              it = pending.erase(it);
              if (++found == wanted)
                break;
            } else
              ++it;
          }
          if (found == wanted && action == "wait")
            break;
          if (now_ms() >= until) {
            if (action == "wait")
              throw std::runtime_error("callback timeout at step " +
                                       std::to_string(i) + ": " +
                                       dump(step["match"]));
            break;
          }
          poll(nullptr, 0, 5);
        }
        ++assertions;
        if (action == "absent")
          ++api_assertions;
      } else if (action == "gate") {
        only_keys(step, {"action", "name", "scope"});
        step.set("type", Json("gate"));
        Json j = object();
        j.set("type", Json("gate"));
        j.set("name", step["name"]);
        j.set("scope", step["scope"]);
        command(j);
      } else if (action == "inspect") {
        only_keys(step, {"action", "match", "capture"});
        Json j = object();
        j.set("type", Json("inspect"));
        auto ack = command(j);
        if (step.has("match") && !matches(step["match"], ack["snapshot"]))
          throw std::runtime_error("inspect assertion failed");
        if (step.has("capture"))
          ctx["vars"].set(text(step, "capture"), ack["snapshot"]);
        ++assertions;
      } else if (action == "wait_server") {
        only_keys(step, {"action", "match", "timeout_ms"});
        auto until =
            std::min(deadline, now_ms() + integer(step, "timeout_ms", 5000));
        for (;;) {
          Json j = object();
          j.set("type", Json("inspect"));
          auto ack = command(j);
          if (matches(step["match"], ack["snapshot"]))
            break;
          if (now_ms() >= until)
            throw std::runtime_error("server condition timeout");
          poll(nullptr, 0, 20);
        }
        ++assertions;
      } else if (action == "wait_log") {
        only_keys(step, {"action", "group", "role", "result", "link_type",
                         "min_count", "timeout_ms", "after_shutdown"});
        if (boolean(step, "after_shutdown")) {
          deferred_logs.push_back(step);
          continue;
        }
        auto until =
            std::min(deadline, now_ms() + integer(step, "timeout_ms", 5000));
        for (;;) {
          drain();
          if (log_matches(step))
            break;
          if (now_ms() >= until)
            throw std::runtime_error(
                "not_covered: API connection log evidence missing");
          poll(nullptr, 0, 100);
        }
        ++assertions;
      } else if (action == "finish") {
        only_keys(step, {"action"});
        if (i + 1 != steps.size())
          throw std::runtime_error("finish must be final");
        Json j = object();
        j.set("type", Json("finish"));
        command(j);
        auto summary = response(now_ms() + 5000);
        if (text(summary, "type") != "summary" ||
            integer(summary, "outcome") != 0)
          throw std::runtime_error("server finish failed: " + dump(summary));
        save(directory + "/server-summary.json", summary);
        finished = true;
      } else
        throw std::runtime_error("unknown driver action " + action);
    }
    if (!finished || !assertions ||
        (mode == "assert" && (!api_assertions || counts["call_begin"] == 0)))
      throw std::runtime_error("case requires finish and assertions; assert "
                               "mode also requires actual API call evidence");
    caller->shutdown();
    caller.reset();
    drain();
    // API 实例释放后日志已关闭；此时核对证据不依赖运行期的刷盘频率。
    for (const auto &step : deferred_logs) {
      if (!log_matches(step))
        throw std::runtime_error("not_covered: API connection log evidence missing after shutdown");
      ++assertions;
    }
    int status = 0;
    auto until = std::min(deadline, now_ms() + 2000);
    for (;;) {
      auto got = waitpid(child, &status, WNOHANG);
      if (got == child)
        break;
      if (got < 0) {
        if (errno == EINTR)
          continue;
        throw std::runtime_error("server wait failed");
      }
      if (now_ms() >= until)
        throw std::runtime_error("server did not exit");
      poll(nullptr, 0, 10);
    }
    child = -1;
    if (!WIFEXITED(status) || WEXITSTATUS(status))
      throw std::runtime_error("server abnormal exit");
    Json totals = object();
    for (auto &[type, n] : counts)
      totals.set(type, number(n));
    result.set("outcome", number(mode == "observe" ? 3 : 0));
    result.set("status", Json(mode == "observe" ? "observed" : "passed"));
    result.set("assertions", number(assertions));
    result.set("api_assertions", number(api_assertions));
    result.set("callbacks", totals);
    result.set("api_library_sha256", Json(library_hash));
    result.set("reason", Json("API assertions and server finish passed"));
  } catch (const std::exception &e) {
    result.set("reason", Json(e.what()));
    std::cerr << "mock_check: " << e.what() << '\n';
    if (out >= 0) {
      close(out);
      out = -1;
    }
    if (child > 0)
      kill(child, SIGTERM); /* API shutdown may block; outer supervisor owns the
                               deadline. */
    if (caller) {
      caller->shutdown();
      caller.reset();
    }
  }
  if (in >= 0)
    close(in);
  if (out >= 0)
    close(out);
  save(directory + "/worker-result.json", result);
  return integer(result, "outcome");
}
int run_supervisor(const std::string &exe, const std::string &case_path,
                   const std::string &server, const std::string &directory) {
  interrupted = 0;
  signal(SIGINT, supervisor_signal);
  signal(SIGTERM, supervisor_signal);
  auto test = read_json(case_path);
  auto duration = integer(test, "deadline_ms", 60000);
  if (duration <= 0 || duration > 3600000)
    throw std::runtime_error("case deadline outside 1..3600000 ms");
  if (std::filesystem::exists(directory))
    throw std::runtime_error(
        "run directory already exists; choose a new output directory");
  std::filesystem::create_directories(directory);
  if (prctl(PR_SET_CHILD_SUBREAPER, 1))
    throw std::runtime_error("cannot enable child reaper");
  pid_t child = fork();
  if (child < 0)
    throw std::runtime_error("worker fork");
  if (!child) {
    setpgid(0, 0);
    execl(exe.c_str(), exe.c_str(), "--worker", "--case", case_path.c_str(),
          "--server", server.c_str(), "--output", directory.c_str(), nullptr);
    _exit(127);
  }
  setpgid(child, child);
  Millis until = now_ms() + duration;
  int status = 0;
  std::string failure;
  for (;;) {
    auto got = waitpid(child, &status, WNOHANG);
    if (got == child)
      break;
    if (got < 0 && errno != EINTR) {
      failure = "worker wait failed";
      break;
    }
    if (interrupted) {
      failure = "supervisor interrupted";
      break;
    }
    if (now_ms() >= until) {
      failure = "outer process deadline exceeded";
      break;
    }
    try {
      if (directory_size(directory) > (256u << 20)) {
        failure = "run directory exceeded 256 MiB soft limit";
        break;
      }
    } catch (const std::exception &e) {
      failure = e.what();
      break;
    }
    poll(nullptr, 0, 100);
  }
  terminate_group(child);
  Json result = object();
  result.set("case", Json(text(test, "name")));
  result.set("outcome", number(2));
  if (failure.empty() && WIFEXITED(status) &&
      (WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 3)) {
    try {
      auto worker = read_json(directory + "/worker-result.json"),
           summary = read_json(directory + "/server-summary.json");
      if ((integer(worker, "outcome") != 0 &&
           integer(worker, "outcome") != 3) ||
          integer(worker, "outcome") != WEXITSTATUS(status) ||
          integer(summary, "outcome"))
        throw std::runtime_error("reports disagree");
      result = worker;
      result.set("case", Json(text(test, "name")));
    } catch (const std::exception &e) {
      failure = e.what();
    }
  } else if (failure.empty()) {
    failure = "worker failed or crashed";
    try {
      auto worker = read_json(directory + "/worker-result.json");
      failure += ": " + text(worker, "reason");
    } catch (...) {
    }
  }
  if (!failure.empty())
    result.set("reason", Json(failure));
  save(directory + "/result.json", result);
  std::cout << dump(result) << '\n';
  return integer(result, "outcome");
}
} // namespace mock_server
