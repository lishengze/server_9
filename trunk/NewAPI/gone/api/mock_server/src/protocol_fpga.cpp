#include "g1trademsg.h"
#include "protocol_codec.h"
#include <cstring>
#include <stdexcept>
namespace mock_server {
#include "g1_fields.inc"
}
#include "field_access.inc"
namespace mock_server {
template <class T> Json readg1(const char *data, size_t n) {
  if (n != sizeof(T))
    throw std::runtime_error("G1 body size mismatch");
  T m;
  std::memcpy(&m, data, n);
  return field_json(m);
}
template <class T> std::vector<char> writeg1(const Json &j) {
  T m;
  std::memset(&m, 0, sizeof(m));
  field_set(m, j, '\0');
  std::vector<char> b(sizeof(m));
  std::memcpy(b.data(), &m, sizeof(m));
  return b;
}
template <class T> Json defaultsg1() {
  T m;
  std::memset(&m, 0, sizeof(m));
  return field_json(m);
}
#define G1_CASES(OP)                                                           \
  case 1001:                                                                   \
    return OP(order_req);                                                      \
  case 1002:                                                                   \
    return OP(cancel_req);                                                     \
  case 1004:                                                                   \
    return OP(sec_info_req);                                                   \
  case 1005:                                                                   \
    return OP(login_req);                                                      \
  case 2001:                                                                   \
    return OP(order_rtn);                                                      \
  case 2002:                                                                   \
    return OP(trade_rtn);                                                      \
  case 2003:                                                                   \
    return OP(cancel_rsp);                                                     \
  case 2006:                                                                   \
    return OP(login_ans);                                                      \
  case 2007:                                                                   \
    return OP(fpga_user_state);
Json decodeg1(uint32_t id, const char *data, size_t n) {
  if (id == 1003 || id == 2004) {
    if (n)
      throw std::runtime_error("API G1 heartbeat must have no body");
    return object();
  }
  if (id == 2005) {
    if (n < sizeof(sec_push_head))
      throw std::runtime_error("short securities header");
    sec_push_head h;
    std::memcpy(&h, data, sizeof(h));
    if (n != sizeof(h) + h.cur_num * sizeof(sec_push_info))
      throw std::runtime_error("securities count mismatch");
    Json j = object(), a = array();
    j.set("head", field_json(h));
    for (size_t i = 0; i < h.cur_num; ++i)
      a.push_back(readg1<sec_push_info>(
          data + sizeof(h) + i * sizeof(sec_push_info), sizeof(sec_push_info)));
    j.set("items", a);
    return j;
  }
  if (id == 2008) {
    if (n < sizeof(g1_gw_rej_head))
      throw std::runtime_error("short rejection");
    g1_gw_rej_head h;
    std::memcpy(&h, data, sizeof(h));
    Json j = object();
    j.set("reject", field_json(h));
    if (h.rej_msg_id != 1001 && h.rej_msg_id != 1002)
      throw std::runtime_error("unsupported rejected type");
    j.set("original", decodeg1(h.rej_msg_id, data + sizeof(h), n - sizeof(h)));
    return j;
  }
#define OP(T) readg1<T>(data, n)
  switch (id) {
    G1_CASES(OP) default : throw std::runtime_error("unsupported G1 message");
  }
#undef OP
}
std::vector<char> encodeg1(uint32_t id, const Json &j) {
  if (id == 1003 || id == 2004) {
    only_keys(j, {});
    return {};
  }
  if (id == 2005) {
    only_keys(j, {"head", "items"});
    auto a = j["items"];
    if (!a.is_array() || a.size() > 65535)
      throw std::runtime_error("securities array limit");
    Json h = j["head"];
    if (h.has("cur_num") && integer(h, "cur_num") != int64_t(a.size()))
      throw std::runtime_error("securities count mismatch");
    h.set("cur_num", number(a.size()));
    if (!h.has("total_num"))
      h.set("total_num", number(a.size()));
    auto b = writeg1<sec_push_head>(h);
    for (size_t i = 0; i < a.size(); ++i) {
      auto x = writeg1<sec_push_info>(a[i]);
      b.insert(b.end(), x.begin(), x.end());
    }
    return b;
  }
  if (id == 2008) {
    only_keys(j, {"reject", "original"});
    auto h = j["reject"];
    int64_t ref = integer(h, "rej_msg_id");
    if (ref != 1001 && ref != 1002)
      throw std::runtime_error("G1 reject must refer to order/cancel");
    auto b = writeg1<g1_gw_rej_head>(h),
         x = encodeg1(uint32_t(ref), j["original"]);
    b.insert(b.end(), x.begin(), x.end());
    return b;
  }
#define OP(T) writeg1<T>(j)
  switch (id) {
    G1_CASES(OP) default : throw std::runtime_error("unsupported G1 message");
  }
#undef OP
}
Json defaultsg1(uint32_t id) {
  if (id == 1003 || id == 2004)
    return object();
  if (id == 2005) {
    Json j = object();
    j.set("head", defaultsg1<sec_push_head>());
    j.set("items", array());
    return j;
  }
  if (id == 2008) {
    Json j = object();
    j.set("reject", defaultsg1<g1_gw_rej_head>());
    j.set("original", object());
    return j;
  }
#define OP(T) defaultsg1<T>()
  switch (id) {
    G1_CASES(OP) default : throw std::runtime_error("unsupported G1 message");
  }
#undef OP
}
#undef G1_CASES
} // namespace mock_server
