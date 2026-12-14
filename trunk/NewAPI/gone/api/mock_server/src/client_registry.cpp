#include "client_registry.h"
#include <stdexcept>
namespace mock_server {
ClientRegistry::ClientRegistry(const Json &customers, const Limits &limits) {
  if (!customers.is_array())
    throw std::runtime_error("clients must be an array");
  std::map<std::string, size_t> counts;
  std::set<std::pair<std::string, std::string>> funds;
  std::set<std::tuple<std::string, int64_t, int64_t>> boards;
  for (size_t i = 0; i < customers.size(); ++i) {
    const auto &c = customers[i];
    only_keys(c, {"group", "id", "fields"});
    ClientFixture f{text(c, "group"), text(c, "id"), c["fields"]};
    if (f.group.empty() || f.id.empty() || !f.fields.is_object())
      throw std::runtime_error("invalid client identity");
    only_keys(f.fields,
              {"fund_account_id", "cust_id", "branch_id", "account_id",
               "sh_account_id", "sz_account_id", "password", "board_no",
               "user_id", "session_id", "agw_session", "market_id",
               "market_type", "partition", "trade_ip", "trade_port",
               "order_way_ext", "user_info", "client_feature_code"});
    for (auto name : {"fund_account_id", "cust_id", "branch_id", "account_id"})
      if (text(f.fields, name).empty())
        throw std::runtime_error(std::string("client missing ") + name);
    if (!funds.insert({f.group, text(f.fields, "fund_account_id")}).second)
      throw std::runtime_error("duplicate fund account within group");
    if (f.fields.has("board_no") || f.fields.has("user_id")) {
      auto board = integer(f.fields, "board_no"),
           user = integer(f.fields, "user_id");
      if (board < 0 || board > 65535 || user < 0 || user > 65535 ||
          !boards.insert({f.group, board, user}).second)
        throw std::runtime_error("duplicate/invalid FPGA identity");
    }
    if (++counts[f.group] > limits.customers || counts.size() > limits.groups)
      throw std::runtime_error("client capacity limit");
    if (!clients_.emplace(std::make_pair(f.group, f.id), std::move(f)).second)
      throw std::runtime_error("duplicate client id");
  }
}
const ClientFixture &ClientRegistry::get(const std::string &g,
                                         const std::string &id) const {
  auto it = clients_.find({g, id});
  if (it == clients_.end())
    throw std::runtime_error("unknown client " + g + "/" + id);
  return it->second;
}
std::vector<std::string> ClientRegistry::clients(const std::string &g) const {
  std::vector<std::string> out;
  for (auto &[key, f] : clients_)
    if (f.group == g)
      out.push_back(f.id);
  return out;
}
std::string ClientRegistry::resolve(const Event &e) const {
  if (!e.client.empty()) {
    get(e.group, e.client);
    return e.client;
  }
  std::string fund = text(e.fields, "fund_account_id");
  int64_t board = integer(e.fields, "board_no", -1),
          user = integer(e.fields, "user_id", -1);
  if (e.fields.has("header")) {
    if (board < 0)
      board = integer(e.fields["header"], "board_no", -1);
    if (user < 0)
      user = integer(e.fields["header"], "user_id", -1);
  }
  bool board_request =
      e.protocol == "fpga" && (e.message == 1001 || e.message == 1002);
  if (fund.empty() && !board_request)
    return "";
  std::string found;
  for (const auto &[key, f] : clients_) {
    if (f.group != e.group)
      continue;
    bool match = !fund.empty() ? text(f.fields, "fund_account_id") == fund
                               : integer(f.fields, "board_no", -2) == board &&
                                     integer(f.fields, "user_id", -2) == user;
    if (match) {
      if (!found.empty())
        throw std::runtime_error("ambiguous client");
      found = f.id;
    }
  }
  if (found.empty())
    throw std::runtime_error("message has unknown client identity");
  return found;
}
} // namespace mock_server
