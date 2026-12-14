#include "callback_collector.h"
#include <cstring>
namespace mock_server {
#include "api_fields.inc"
}
#include "field_access.inc"
namespace mock_server {
namespace {
Json event(const char *type, Json fields) {
  Json e = object();
  e.set("type", Json(type));
  e.set("fields", std::move(fields));
  return e;
}
Json stream_json(const lb_api::StreamInfo &s) {
  Json j = object();
  j.set("counter", number(int32_t(s.counter)));
  j.set("partno", number(s.partno));
  j.set("stream_seq", number(s.stream_seq));
  return j;
}
Json ctl_json(const lb_api::QueryAnsCtl &c) {
  Json j = object();
  j.set("count", number(c.count));
  j.set("is_last", number(c.is_last));
  j.set("client_req_no", number(c.client_req_no));
  return j;
}
template <class T>
Json query(const char *name, const T *p, const lb_api::QueryAnsCtl &c) {
  if (c.count < 0 || size_t(c.count) > (1u << 20) / sizeof(T) ||
      (c.count && !p))
    throw std::runtime_error("invalid callback array");
  Json a = array();
  for (int i = 0; i < c.count; ++i)
    a.push_back(field_json(p[i]));
  auto j = event(name, a);
  j.set("ctl", ctl_json(c));
  return j;
}
std::string bounded(const char *s, size_t n) {
  if (!s)
    return "";
  return std::string(s, strnlen(s, n));
}
} // namespace
void CallbackCollector::push(Json e) {
  try {
    auto size = dump(e).size();
    std::lock_guard<std::mutex> lock(mutex_);
    if (size > (1u << 20) || queue_.size() >= 8192 ||
        size > (16u << 20) - bytes_) {
      failed_ = true;
      return;
    }
    bytes_ += size;
    queue_.push_back(std::move(e));
  } catch (...) {
    failed_ = true;
  }
}
std::vector<Json> CallbackCollector::take() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<Json> out;
  while (!queue_.empty()) {
    out.push_back(std::move(queue_.front()));
    queue_.pop_front();
  }
  bytes_ = 0;
  return out;
}
bool CallbackCollector::failed() const { return failed_; }
#define SINGLE(method, Type, name)                                             \
  void CallbackCollector::method(const lb_api::Type &v) {                      \
    try {                                                                      \
      push(event(name, field_json(v)));                                        \
    } catch (...) {                                                            \
      failed_ = true;                                                          \
    }                                                                          \
  }
SINGLE(on_login, LoginAns, "login")
SINGLE(on_logout, LogoutAns, "logout")
SINGLE(on_fund_query_ans, CustFundInfo, "fund_query")
SINGLE(on_max_order_qty_query_ans, CustMaxOrderQtyInfo, "max_order_qty_query")
SINGLE(on_cust_margin_avl_query_ans, CustMarginAvlInfo, "cust_margin_avl_query")
SINGLE(on_asset_debts_query_ans, AssetDebtsInfo, "asset_debts_query")
SINGLE(on_credit_max_order_qty_query_ans, CreditMaxOrderQtyInfo,
       "credit_max_order_qty_query")
#undef SINGLE
#define STREAM(method, Type, name)                                             \
  void CallbackCollector::method(const lb_api::StreamInfo &s,                  \
                                 const lb_api::Type &v) {                      \
    try {                                                                      \
      auto e = event(name, field_json(v));                                     \
      e.set("stream", stream_json(s));                                         \
      push(e);                                                                 \
    } catch (...) {                                                            \
      failed_ = true;                                                          \
    }                                                                          \
  }
STREAM(on_order_rtn, OrderRtn, "order")
STREAM(on_trade_rtn, TradeRtn, "trade")
STREAM(on_cancel_rsp, CancelRsp, "cancel")
#undef STREAM
#define ARRAY(method, Type, name)                                              \
  void CallbackCollector::method(const lb_api::Type *v,                        \
                                 const lb_api::QueryAnsCtl &c) {               \
    try {                                                                      \
      push(query(name, v, c));                                                 \
    } catch (...) {                                                            \
      failed_ = true;                                                          \
    }                                                                          \
  }
ARRAY(on_order_query_ans, OrderRtn, "order_query")
ARRAY(on_trade_query_ans, TradeInfo, "trade_query")
ARRAY(on_position_query_ans, CustPositionInfo, "position_query")
ARRAY(on_total_fund_asset_query_ans, CustTotalFundAssetInfo,
      "total_fund_asset_query")
ARRAY(on_fund_maxdraw_query_ans, CustFundMaxdrawInfo, "fund_maxdraw_query")
#undef ARRAY
void CallbackCollector::on_link_status(lb_api::counter_type c, int32_t type,
                                       int32_t status) {
  try {
    Json j = object();
    j.set("counter", number(int32_t(c)));
    j.set("link_type", number(type));
    j.set("status", number(status));
    push(event("link_status", j));
  } catch (...) {
    failed_ = true;
  }
}
void CallbackCollector::on_counter_status(lb_api::counter_type c,
                                          const char *branch, const char *fund,
                                          int32_t status) {
  try {
    Json j = object();
    j.set("counter", number(int32_t(c)));
    j.set("branch_id", Json(bounded(branch, lb_api::MAX_BRANCH_ID_LEN)));
    j.set("fund_account_id",
          Json(bounded(fund, lb_api::MAX_FUND_ACCOUNT_ID_LEN)));
    j.set("status", number(status));
    push(event("counter_status", j));
  } catch (...) {
    failed_ = true;
  }
}
void CallbackCollector::on_event(lb_api::api_event_type type, int32_t error,
                                 const char *description) {
  try {
    Json j = object();
    j.set("event_type", number(int32_t(type)));
    j.set("err_code", number(error));
    j.set("description", Json(bounded(description, lb_api::MAX_ERR_DESC_LEN)));
    push(event("event", j));
  } catch (...) {
    failed_ = true;
  }
}
} // namespace mock_server
