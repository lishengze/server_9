#include "driver.h"
#include <cstring>
#include <filesystem>
#include <future>
#include <stdexcept>
namespace mock_server {
#include "api_fields.inc"
}
#include "field_access.inc"
namespace mock_server {
namespace {
void checked(int result, const std::string &what) {
  if (result)
    throw std::runtime_error(what + ": " + std::to_string(result));
}
Json call_event(const char *type, const Json &cmd, int result = 0) {
  Json j = object();
  j.set("type", Json(type));
  j.set("group", Json(text(cmd, "group")));
  j.set("operation", Json(text(cmd, "operation")));
  j.set("id", Json(text(cmd, "id")));
  j.set("result", number(result));
  return j;
}
} // namespace
ApiCaller::ApiCaller(CallbackCollector &c, Json config, Json endpoints,
                     std::string dir)
    : collector_(c), configuration_(std::move(config)),
      endpoints_(std::move(endpoints)), log_directory_(std::move(dir)) {
  thread_ = std::thread([this] { run(); });
}
ApiCaller::~ApiCaller() { shutdown(); }
void ApiCaller::submit(Json command) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_ || commands_.size() >= 256)
    throw std::runtime_error("API command queue unavailable");
  commands_.push_back(std::move(command));
  changed_.notify_one();
}
void ApiCaller::shutdown() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
    changed_.notify_one();
  }
  if (thread_.joinable())
    thread_.join();
}
void ApiCaller::run() {
  try {
    abi::verify_shipped_library();
    for (;;) {
      Json cmd;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait(lock, [this] { return stopping_ || !commands_.empty(); });
        if (stopping_)
          break;
        cmd = commands_.front();
        commands_.pop_front();
      }
      if (text(cmd, "operation") == "parallel_login") {
        const auto &calls = cmd["calls"];
        if (!calls.is_array() || calls.size() != 2 ||
            text(calls[0], "operation") != "login" ||
            text(calls[1], "operation") != "login" ||
            text(calls[0], "group") != text(calls[1], "group"))
          throw std::runtime_error(
              "parallel_login requires two same-instance logins");
        // Lifetime stays with this thread until both borrowed login calls
        // return.
        auto group = text(calls[0], "group");
        if (!instances_.count(group))
          throw std::runtime_error("start API before parallel login");
        std::promise<void> ready, start;
        auto ready_future = ready.get_future();
        auto start_future = start.get_future().share();
        std::exception_ptr failure;
        std::thread auxiliary([&] {
          ready.set_value();
          start_future.wait();
          try {
            collector_.push(call_event("call_begin", calls[1]));
            int result = call(calls[1]);
            collector_.push(call_event("call_end", calls[1], result));
          } catch (...) {
            failure = std::current_exception();
          }
        });
        ready_future.wait();
        start.set_value();
        try {
          collector_.push(call_event("call_begin", calls[0]));
          int result = call(calls[0]);
          collector_.push(call_event("call_end", calls[0], result));
        } catch (...) {
          auxiliary.join();
          throw;
        }
        auxiliary.join();
        if (failure)
          std::rethrow_exception(failure);
      } else {
        collector_.push(call_event("call_begin", cmd));
        int result = call(cmd);
        collector_.push(call_event("call_end", cmd, result));
      }
    }
  } catch (const std::exception &e) {
    Json j = object();
    j.set("type", Json("driver_error"));
    j.set("message", Json(e.what()));
    collector_.push(j);
  }
  for (auto &[group, api] : instances_) {
    abi::face(api)->stop();
    lb_api::api_interface::release_instance(api);
  }
  instances_.clear();
}
int ApiCaller::call(const Json &cmd) {
  auto group = text(cmd, "group");
  auto operation = text(cmd, "operation");
  if (operation == "start") {
    if (instances_.count(group))
      throw std::runtime_error("API already started");
    if (!endpoints_.has(group))
      throw std::runtime_error("unknown API group");
    auto c = configuration_.has(group) ? configuration_[group] : object();
    only_keys(c, {"market_type", "need_multi_cust", "callback_mode",
                  "heartbeat_interval",
                  "agw_user_login_timeout", "counter98_mode", "98agw_user",
                  "98agw_user_password", "counter98_report_sync"});
    auto *cfg = lb_api::api_config::create_config();
    lb_api::api_interface *api = nullptr;
    try {
      bool fpga = endpoints_[group].has("fpga_gw_primary");
      int multi = integer(c, "need_multi_cust", fpga ? 1 : 0);
      auto set = [&](const char *key, int value) {
        checked(cfg->set_attr(key, int32_t(value)), key);
      };
      set("fast_counter_type", fpga ? 2 : 1);
      set("need_multi_cust", multi);
      set("speed_link_type", fpga && multi ? 0 : 1);
      checked(
          cfg->set_attr("market_type", int8_t(integer(c, "market_type", 101))),
          "market_type");
      set("log_level", 0);
      set("log_queue_size_mb", 0);
      set("agw_user_login_timeout", integer(c, "agw_user_login_timeout", 2));
      set("heartbeat_interval", integer(c, "heartbeat_interval", 5));
      set("callback_mode", integer(c, "callback_mode", 0));
      set("counter98_mode", integer(c, "counter98_mode", 0));
      checked(cfg->set_attr("api_instance_name", group), "instance name");
      auto log = log_directory_ + "/" + group;
      std::filesystem::create_directories(log);
      checked(cfg->set_attr("log_output_dir", log), "log directory");
      checked(cfg->set_attr("98agw_user", text(c, "98agw_user", "mock_agw")),
              "agw user");
      checked(cfg->set_attr("98agw_user_password",
                            text(c, "98agw_user_password", "mock_password")),
              "agw password");
      auto address = [&](const char *name, const std::string &role) {
        const auto &j = endpoints_[group][role];
        lb_api::net_addr addr{};
        auto host = text(j, "host");
        if (host.size() >= sizeof(addr.ip))
          throw std::runtime_error("API IP too long");
        std::memcpy(addr.ip, host.data(), host.size());
        addr.port = integer(j, "port");
        checked(cfg->set_attr(name, addr), name);
      };
      address("counter98_addr", "c98");
      address("speed_counter_addr", fpga ? "fpga_gw_primary" : "gewei");
      if (fpga)
        address("speed_counter_addr_bak", "fpga_gw_backup");
      std::map<uint16_t, int64_t> sync;
      if (c.has("counter98_report_sync")) {
        const auto &s = c["counter98_report_sync"];
        for (auto &key : s.keys()) {
          auto p = std::stoul(key);
          if (p > 65535 || std::to_string(p) != key || !s[key].is_int())
            throw std::runtime_error("bad sync cursor");
          sync[uint16_t(p)] = s[key].as_int();
        }
      } else
        sync[0] = -1;
      checked(cfg->set_attr("counter98_report_sync", sync), "sync map");
      checked(lb_api::api_interface::create_instance(
                  api, *cfg,
                  reinterpret_cast<lb_api::api_callback *>(&collector_)),
              "create API");
      lb_api::api_config::destroy_config(cfg);
      cfg = nullptr;
      instances_[group] = api;
      return abi::face(api)->start();
    } catch (...) {
      if (cfg)
        lb_api::api_config::destroy_config(cfg);
      if (api && !instances_.count(group))
        lb_api::api_interface::release_instance(api);
      throw;
    }
  }
  auto it = instances_.find(group);
  if (it == instances_.end())
    throw std::runtime_error("API group not started");
  auto *api = it->second;
  auto args = cmd.has("args") ? cmd["args"] : object();
#define CALL(name, Type)                                                       \
  if (operation == #name) {                                                    \
    lb_api::Type req{};                                                        \
    field_set(req, args, '\0');                                                \
    return abi::face(api)->name(req);                                          \
  }
  CALL(login, LoginReq)
  CALL(logout, LogoutReq) CALL(order_insert, OrderReq)
      CALL(order_cancel, CancelReq) CALL(order_query, OrderQueryReq) CALL(
          order_batch_query, OrderBatchQueryReq) CALL(trade_query,
                                                      TradeQueryReq)
          CALL(trade_batch_query, TradeBatchQueryReq) CALL(
              fund_query, FundQueryReq) CALL(position_query, PositionQueryReq)
              CALL(max_order_qty_query, MaxOrderQtyQueryReq)
                  CALL(total_fund_asset_query, TotalFundAssetQueryReq)
                      CALL(fund_maxdraw_query, FundMaxdrawQueryReq)
                          CALL(cust_margin_avl_query, CustMarginAvlQueryReq)
                              CALL(asset_debts_query, AssetDebtsQueryReq)
                                  CALL(credit_max_order_qty_query,
                                       CreditMaxOrderQtyQueryReq)
#undef CALL
                                      throw std::runtime_error(
                                          "unknown API operation " + operation);
}
} // namespace mock_server
