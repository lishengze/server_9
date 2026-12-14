#pragma once
// 现实对象：无
// 测试边界: 已发布二进制(libg1api.so)的虚表布局镜像。
//
// 背景: 仓库内的 include/api_interface.h、include/api_callback.h 与
// api/lib/libg1api.so 不是同一次构建的产物。发布的库在 api_interface 中
// 增加了 fund_transfer，在 api_callback 中增加了 on_fund_transfer_rsp，
// 导致其后的所有虚函数槽位整体后移一位。直接用仓库头文件调用库，会把
// start() 派发到 credit_max_order_qty_query() 上(现象: start 返回 -22),
// 回调也会把 on_link_status 派发到 on_credit_max_order_qty_query_ans 上。
//
// 本文件只做"槽位对齐": 保证 api_interface/api_callback 的虚函数顺序与
// 已发布二进制一致。业务请求/应答结构体仍使用仓库头文件中的真实定义，
// 因此字段访问逻辑不受影响；新增的 fund_transfer 仅占位，测试不调用它。
//
// 该镜像的合法性由 abi::verify_shipped_library() 在运行期用 dlsym 校验:
// 只有当库确实导出了 fund_transfer 符号时才允许使用本镜像。

#include "api_callback.h"
#include "api_interface.h"
#include <dlfcn.h>
#include <stdexcept>
#include <string>

namespace lb_api
{
  // 已发布库中存在、仓库头文件中缺失的请求/应答类型。
  // 测试不构造、不传递这两个对象，仅用于声明虚函数签名占位。
  struct BTFundTransferReq;
  struct BTFundTransferRsp;
} // namespace lb_api

namespace mock_server
{
namespace abi
{

  /// 与已发布 libg1api.so 的 api_interface 虚表一致的接口镜像。
  /// 槽位: 0/1 析构, 2 login, 3 logout, 4 order_insert, 5 order_cancel,
  ///       6 fund_transfer, 7 order_query, 8 order_batch_query, 9 trade_query,
  ///       10 trade_batch_query, 11 fund_query, 12 position_query,
  ///       13 max_order_qty_query, 14 total_fund_asset_query,
  ///       15 fund_maxdraw_query, 16 cust_margin_avl_query,
  ///       17 asset_debts_query, 18 credit_max_order_qty_query,
  ///       19 start, 20 stop
  class api_interface_v2
  {
  public:
    virtual ~api_interface_v2() {}
    virtual int32_t login(const lb_api::LoginReq &req) = 0;
    virtual int32_t logout(const lb_api::LogoutReq &req) = 0;
    virtual int32_t order_insert(const lb_api::OrderReq &req) = 0;
    virtual int32_t order_cancel(const lb_api::CancelReq &req) = 0;
    // 仅占位: 已发布库新增的转账接口, 仓库头文件未声明, 测试不调用。
    virtual int32_t fund_transfer(const lb_api::BTFundTransferReq &req) = 0;
    virtual int32_t order_query(const lb_api::OrderQueryReq &req) = 0;
    virtual int32_t order_batch_query(const lb_api::OrderBatchQueryReq &req) = 0;
    virtual int32_t trade_query(const lb_api::TradeQueryReq &req) = 0;
    virtual int32_t trade_batch_query(const lb_api::TradeBatchQueryReq &req) = 0;
    virtual int32_t fund_query(const lb_api::FundQueryReq &req) = 0;
    virtual int32_t position_query(const lb_api::PositionQueryReq &req) = 0;
    virtual int32_t max_order_qty_query(const lb_api::MaxOrderQtyQueryReq &req) = 0;
    virtual int32_t total_fund_asset_query(const lb_api::TotalFundAssetQueryReq &req) = 0;
    virtual int32_t fund_maxdraw_query(const lb_api::FundMaxdrawQueryReq &req) = 0;
    virtual int32_t cust_margin_avl_query(const lb_api::CustMarginAvlQueryReq &req) = 0;
    virtual int32_t asset_debts_query(const lb_api::AssetDebtsQueryReq &req) = 0;
    virtual int32_t credit_max_order_qty_query(const lb_api::CreditMaxOrderQtyQueryReq &req) = 0;
    virtual int32_t start() = 0;
    virtual void stop() = 0;
  };

  /// 与已发布 libg1api.so 的 api_callback 虚表一致的回调镜像。
  /// 槽位: 0/1 析构, 2 login, 3 logout, 4 order_rtn, 5 trade_rtn, 6 cancel_rsp,
  ///       7 fund_transfer_rsp, 8 order_query, 9 trade_query, 10 fund_query,
  ///       11 position, 12 max_order_qty, 13 total_fund_asset, 14 fund_maxdraw,
  ///       15 cust_margin_avl, 16 asset_debts, 17 credit_max_order_qty,
  ///       18 link_status, 19 counter_status, 20 event
  ///
  /// 槽位来源(实测): libg1api.so 的 callback_manager::do_work() 在派发前用
  /// "vtable[slot] == api_callback 默认实现" 判断用户是否重写, 其反汇编直接
  /// 给出了各槽偏移, 例如 on_cancel_rsp=0x30, on_fund_transfer_rsp=0x38,
  /// on_order_query_ans=0x40, on_link_status=0x90, on_event=0xa0。
  /// 即转账应答紧跟 on_cancel_rsp, 而不是仓库头文件里的 on_fund_query_ans 之后。
  /// 位置放错会让 order_query/trade_query/fund_query 的应答错投到相邻回调上
  /// (现象: order_query 应答以 trade_query 类型送达)。
  class api_callback_v2
  {
  public:
    virtual ~api_callback_v2() {}
    virtual void on_login(const lb_api::LoginAns &ans) {}
    virtual void on_logout(const lb_api::LogoutAns &ans) {}
    virtual void on_order_rtn(const lb_api::StreamInfo &si,
                              const lb_api::OrderRtn &rtn) {}
    virtual void on_trade_rtn(const lb_api::StreamInfo &si,
                              const lb_api::TradeRtn &rtn) {}
    virtual void on_cancel_rsp(const lb_api::StreamInfo &si,
                               const lb_api::CancelRsp &rsp) {}
    // 仅占位: 已发布库新增的转账应答, 仓库头文件未声明, 测试不关心其内容。
    virtual void on_fund_transfer_rsp(const lb_api::BTFundTransferRsp &rsp) {}
    virtual void on_order_query_ans(const lb_api::OrderRtn *ans_arr,
                                    const lb_api::QueryAnsCtl &ctl) {}
    virtual void on_trade_query_ans(const lb_api::TradeInfo *ans_arr,
                                    const lb_api::QueryAnsCtl &ctl) {}
    virtual void on_fund_query_ans(const lb_api::CustFundInfo &info) {}
    virtual void on_position_query_ans(const lb_api::CustPositionInfo *ans_arr,
                                       const lb_api::QueryAnsCtl &ctl) {}
    virtual void on_max_order_qty_query_ans(
        const lb_api::CustMaxOrderQtyInfo &info) {}
    virtual void on_total_fund_asset_query_ans(
        const lb_api::CustTotalFundAssetInfo *ans_arr,
        const lb_api::QueryAnsCtl &ctl) {}
    virtual void on_fund_maxdraw_query_ans(
        const lb_api::CustFundMaxdrawInfo *ans_arr,
        const lb_api::QueryAnsCtl &ctl) {}
    virtual void on_cust_margin_avl_query_ans(
        const lb_api::CustMarginAvlInfo &info) {}
    virtual void on_asset_debts_query_ans(const lb_api::AssetDebtsInfo &info) {}
    virtual void on_credit_max_order_qty_query_ans(
        const lb_api::CreditMaxOrderQtyInfo &info) {}
    virtual void on_link_status(lb_api::counter_type counter, int32_t link_type,
                                int32_t status) {}
    virtual void on_counter_status(lb_api::counter_type counter,
                                   const char *branch_id,
                                   const char *fund_account_id,
                                   int32_t status) {}
    virtual void on_event(lb_api::api_event_type type, int32_t err_code,
                          const char *err_desc) {}
  };

  inline api_interface_v2 *face(lb_api::api_interface *api)
  {
    return reinterpret_cast<api_interface_v2 *>(api);
  }
  inline const api_interface_v2 *face(const lb_api::api_interface *api)
  {
    return reinterpret_cast<const api_interface_v2 *>(api);
  }

  /// 已发布库导出的 fund_transfer 符号(mangled)。存在即代表库与仓库头文件
  /// 存在上述槽位差异, 必须走本文件的镜像访问。
  inline const char *const *guard_symbols()
  {
    static const char *const symbols[] = {
        "_ZN6lb_api8api_implINS_17gw_counter_directENS_20single_socket_engineIS1_"
        "EEE13fund_transferERKNS_17BTFundTransferReqE",
        "_ZN6lb_api8api_implINS_19fpga_counter_directENS_20single_socket_engineIS1_"
        "EEE13fund_transferERKNS_17BTFundTransferReqE",
        "_ZN6lb_api8api_implINS_20fpga_counter_gatewayENS_11idle_engineIS1_"
        "EEE13fund_transferERKNS_17BTFundTransferReqE",
        nullptr};
    return symbols;
  }

  /// 校验当前进程加载的 API 二进制是否为本镜像对应的版本。
  /// 不匹配时立即失败, 避免静默地把 start() 派发到错误的虚函数槽位上。
  inline void verify_shipped_library()
  {
    static bool verified = false;
    if (verified)
      return;
    std::string missing;
    for (const char *const *symbol = guard_symbols(); *symbol; ++symbol)
      if (!dlsym(RTLD_DEFAULT, *symbol))
        missing += std::string("\n  ") + *symbol;
    if (!missing.empty())
      throw std::runtime_error(
          "loaded API binary lacks fund_transfer symbols; its vtable layout "
          "differs from mock_server/tests/api_abi.h:" +
          missing);
    verified = true;
  }

} // namespace abi
} // namespace mock_server
