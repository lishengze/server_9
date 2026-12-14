#include "gw_head.h"
#include "protocol_codec.h"
#include <cstring>
#include <stdexcept>
#include <string>
namespace mock_server {
#include "fte_fields.inc"
}
#include "field_access.inc"
namespace mock_server {
namespace {
/// 失败诊断用: 把不可解析的报文体按十六进制写入异常信息, 便于定位协议差异。
inline std::string hexdump(const char *data, size_t size) {
  size_t n = size < 256 ? size : 256;
  static const char *digits = "0123456789abcdef";
  std::string out;
  out.reserve(n * 2);
  for (size_t i = 0; i < n; ++i) {
    unsigned char c = static_cast<unsigned char>(data[i]);
    out.push_back(digits[c >> 4]);
    out.push_back(digits[c & 0x0f]);
  }
  return out;
}
} // namespace
template <class T> Json readfte(uint32_t id, const char *data, size_t size) {
  T m;
  m.reset();
  if (size != sizeof(T) || !m.decode(data, size))
    throw std::runtime_error("bad FTE message " + std::to_string(id) +
                             ": body " + std::to_string(size) + " != " +
                             std::to_string(sizeof(T)) + " hex=" +
                             hexdump(data, size));
  return field_json(m);
}
/// 已发布 api/lib/libg1api.so 的委托/撤单请求体比仓库 gw_head.h 中的定义多 2 字节
/// 尾部字段（已发布库与仓库源码树不同源, 见 tests/api_abi.h）。实测报文在其后
/// 追加 2 个 0 字节, 仓库布局内的字段偏移完全一致, 因此按 sizeof(T) 解析并允许
/// 尾部多出这 2 字节; 其余长度仍视为协议错误。
constexpr size_t kOrderBodyTail = 2;
template <class T>
Json readfte_order(uint32_t id, const char *data, size_t size) {
  T m;
  m.reset();
  if ((size != sizeof(T) && size != sizeof(T) + kOrderBodyTail) ||
      !m.decode(data, size))
    throw std::runtime_error("bad FTE message " + std::to_string(id) +
                             ": body " + std::to_string(size) + " not in {" +
                             std::to_string(sizeof(T)) + "," +
                             std::to_string(sizeof(T) + kOrderBodyTail) +
                             "} hex=" + hexdump(data, size));
  return field_json(m);
}
template <class T> std::vector<char> writefte(const Json &j) {
  T m;
  m.reset();
  field_set(m, j, ' ');
  std::vector<char> b(sizeof(T));
  if (m.encode(b.data(), b.size()) != b.size())
    throw std::runtime_error("FTE encode size");
  return b;
}
template <class T> Json defaultsfte() {
  T m;
  m.reset();
  return field_json(m);
}
#define FTE_CASES(OP)                                                          \
  case 1001:                                                                   \
    return OP(gw_message::LogOnReq);                                           \
  case 2001:                                                                   \
    return OP(gw_message::LogOnAns);                                           \
  case 1002:                                                                   \
    return OP(gw_message::LogOutReq);                                          \
  case 2002:                                                                   \
    return OP(gw_message::LogOutAns);                                          \
  case 1009:                                                                   \
    return OP(gw_message::GatewayLogOnReq);                                    \
  case 2009:                                                                   \
    return OP(gw_message::GatewayLogOnAns);                                    \
  case 1003:                                                                   \
  case 1005:                                                                   \
  case 1006:                                                                   \
  case 1010:                                                                   \
    return OP(gw_message::TradeOrderReq);                                      \
  case 1004:                                                                   \
    return OP(gw_message::CancelOrderReq);                                     \
  case 9:                                                                      \
    return OP(gw_message::RejectMsg);
Json decodefte(uint32_t id, const char *data, size_t size) {
  if (id == 3) {
    if (size)
      throw std::runtime_error("FTE heartbeat body");
    return object();
  }
  if (id == 2003 || id == 2004 || id == 2005 || id == 2010) {
    if (size < sizeof(gw_message::TradeOrderER))
      throw std::runtime_error("short FTE ER " + std::to_string(id) + ": body " +
                               std::to_string(size));
    gw_message::TradeOrderER m;
    m.reset();
    if (!m.decode(data, size))
      throw std::runtime_error("bad FTE ER " + std::to_string(id) + ": body " +
                               std::to_string(size));
    if (m.no_security > 16384 ||
        size !=
            sizeof(m) + m.no_security * sizeof(gw_message::ConstituentStock))
      throw std::runtime_error("FTE constituent count");
    Json j = field_json(m), a = array();
    for (size_t i = 0; i < m.no_security; ++i)
      a.push_back(readfte<gw_message::ConstituentStock>(
          id, data + sizeof(m) + i * sizeof(gw_message::ConstituentStock),
          sizeof(gw_message::ConstituentStock)));
    j.set("constituents", a);
    return j;
  }
  switch (id) {
  // 委托/撤单请求: 允许已发布库多写的 2 字节尾部(见 readfte_order)。
  case 1003:
  case 1005:
  case 1006:
  case 1010:
    return readfte_order<gw_message::TradeOrderReq>(id, data, size);
  case 1004:
    return readfte_order<gw_message::CancelOrderReq>(id, data, size);
  default:
    break;
  }
#define OP(T) readfte<T>(id, data, size)
  switch (id) {
    FTE_CASES(OP) default : throw std::runtime_error("unsupported FTE message");
  }
#undef OP
}
std::vector<char> encodefte(uint32_t id, const Json &j) {
  if (id == 3) {
    only_keys(j, {});
    return {};
  }
  if (id == 2003 || id == 2004 || id == 2005 || id == 2010) {
    Json base = object();
    for (auto &k : j.keys())
      if (k != "constituents")
        base.set(k, j[k]);
    Json a = j.has("constituents") ? j["constituents"] : array();
    if (!a.is_array() || a.size() > 16384)
      throw std::runtime_error("FTE constituents limit");
    if (base.has("no_security") &&
        integer(base, "no_security") != int64_t(a.size()))
      throw std::runtime_error("FTE constituent count mismatch");
    base.set("no_security", number(a.size()));
    auto b = writefte<gw_message::TradeOrderER>(base);
    for (size_t i = 0; i < a.size(); ++i) {
      auto x = writefte<gw_message::ConstituentStock>(a[i]);
      b.insert(b.end(), x.begin(), x.end());
    }
    return b;
  }
#define OP(T) writefte<T>(j)
  switch (id) {
    FTE_CASES(OP) default : throw std::runtime_error("unsupported FTE message");
  }
#undef OP
}
Json defaultsfte(uint32_t id) {
  if (id == 3)
    return object();
  if (id == 2003 || id == 2004 || id == 2005 || id == 2010) {
    auto j = defaultsfte<gw_message::TradeOrderER>();
    j.set("constituents", array());
    return j;
  }
#define OP(T) defaultsfte<T>()
  switch (id) {
    FTE_CASES(OP) default : throw std::runtime_error("unsupported FTE message");
  }
#undef OP
}
#undef FTE_CASES
} // namespace mock_server
