#pragma once
#include "api_abi.h"
#include "support.h"
#include <atomic>
#include <condition_variable>
#include <mutex>
namespace mock_server {
/// 现实对象：无
/// 测试边界的有界回调副本队列，不保存柜台客户状态。
/// 基类使用 abi::api_callback_v2：已发布库在 on_fund_query_ans 之后插入了
/// on_fund_transfer_rsp，回调槽位整体后移一位（见 api_abi.h）。
class CallbackCollector : public abi::api_callback_v2 {
public:
  void on_login(const lb_api::LoginAns &value) override;
  void on_logout(const lb_api::LogoutAns &value) override;
  void on_order_rtn(const lb_api::StreamInfo &stream,
                    const lb_api::OrderRtn &value) override;
  void on_trade_rtn(const lb_api::StreamInfo &stream,
                    const lb_api::TradeRtn &value) override;
  void on_cancel_rsp(const lb_api::StreamInfo &stream,
                     const lb_api::CancelRsp &value) override;
  void on_order_query_ans(const lb_api::OrderRtn *values,
                          const lb_api::QueryAnsCtl &ctl) override;
  void on_trade_query_ans(const lb_api::TradeInfo *values,
                          const lb_api::QueryAnsCtl &ctl) override;
  void on_fund_query_ans(const lb_api::CustFundInfo &value) override;
  void on_position_query_ans(const lb_api::CustPositionInfo *values,
                             const lb_api::QueryAnsCtl &ctl) override;
  void
  on_max_order_qty_query_ans(const lb_api::CustMaxOrderQtyInfo &value) override;
  void
  on_total_fund_asset_query_ans(const lb_api::CustTotalFundAssetInfo *values,
                                const lb_api::QueryAnsCtl &ctl) override;
  void on_fund_maxdraw_query_ans(const lb_api::CustFundMaxdrawInfo *values,
                                 const lb_api::QueryAnsCtl &ctl) override;
  void
  on_cust_margin_avl_query_ans(const lb_api::CustMarginAvlInfo &value) override;
  void on_asset_debts_query_ans(const lb_api::AssetDebtsInfo &value) override;
  void on_credit_max_order_qty_query_ans(
      const lb_api::CreditMaxOrderQtyInfo &value) override;
  void on_link_status(lb_api::counter_type counter, int32_t type,
                      int32_t status) override;
  void on_counter_status(lb_api::counter_type counter, const char *branch,
                         const char *fund, int32_t status) override;
  void on_event(lb_api::api_event_type type, int32_t error,
                const char *description) override;
  void push(Json event);
  std::vector<Json> take();
  bool failed() const;

private:
  std::mutex mutex_;
  std::deque<Json> queue_;
  size_t bytes_ = 0;
  std::atomic<bool> failed_{false};
};
} // namespace mock_server
