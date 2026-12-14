#include "messages_agw_external.h"
#include "protocol_codec.h"
#include <cstring>
#include <stdexcept>
namespace mock_server {
#include "c98_fields.inc"
}
#include "field_access.inc"
namespace mock_server {
// Before invoking vendor decoding, validate repeated-group counts without
// allocating objects.
template <class T>
void preflight(const T &v, const char *data, size_t size, size_t &offset);
template <size_t N>
void preflight(const std::array<char, N> &, const char *, size_t size,
               size_t &offset) {
  if (N > size - offset)
    throw std::runtime_error("short 98 fixed field");
  offset += N;
}
template <class T>
void preflight(const std::vector<T> &, const char *data, size_t size,
               size_t &offset) {
  if (size - offset < 4)
    throw std::runtime_error("short 98 group length");
  uint32_t n;
  std::memcpy(&n, data + offset, 4);
  offset += 4;
  if (n > 16384 || n > size - offset)
    throw std::runtime_error("98 group limit");
  T sample{};
  for (uint32_t i = 0; i < n; ++i)
    preflight(sample, data, size, offset);
}
template <class T>
void preflight(const T &v, const char *data, size_t size, size_t &offset) {
  if constexpr (std::is_integral_v<T>) {
    if (sizeof(T) > size - offset)
      throw std::runtime_error("short 98 field");
    offset += sizeof(T);
  } else if constexpr (std::is_same_v<T, std::string>) {
    if (size - offset < 4)
      throw std::runtime_error("short 98 string size");
    uint32_t n;
    std::memcpy(&n, data + offset, 4);
    offset += 4;
    if (n > size - offset)
      throw std::runtime_error("short 98 string");
    offset += n;
  } else {
    size_t end = size;
    bool prefix = group_length(v);
    if (prefix) {
      if (size - offset < 4)
        throw std::runtime_error("short 98 group prefix");
      uint32_t len;
      std::memcpy(&len, data + offset, 4);
      if (len < 4 || len > size - offset)
        throw std::runtime_error("invalid 98 group length");
      end = offset + len;
      offset += 4;
    }
    visit_fields(v, [&](const char *, const auto &x) {
      preflight(x, data, end, offset);
    });
    if (prefix && offset != end)
      throw std::runtime_error("98 group field/length mismatch");
  }
}
template <class T> Json read98(const char *data, size_t size) {
  T msg;
  size_t offset = 0;
  preflight(msg, data, size, offset);
  if (offset != size)
    throw std::runtime_error("98 trailing bytes");
  if (msg.PopFields(data, size, false, false) != mp::kSuccess)
    throw std::runtime_error("98 decode failed");
  return field_json(msg);
}
template <class T> std::vector<char> write98(const Json &fields) {
  T msg;
  field_set(msg, fields, ' ');
  if (msg.GetSize() > (1u << 20))
    throw std::runtime_error("98 body too large");
  mp::SerializeBuffer buf;
  if (msg.PushFields(buf, false) != mp::kSuccess)
    throw std::runtime_error("98 encode failed");
  if (!buf.Size())
    return {};
  return {buf.Begin(), buf.Begin() + buf.Size()};
}
template <class T> Json defaults98() {
  T msg;
  return field_json(msg);
}
Json decode98(uint32_t id, const char *data, size_t size, bool response) {
  if (id == 190001 && response)
    return read98<atp::gw::AgwMsgOrderStatusAck>(data, size);
#define C98_ACTION(T) read98<T>(data, size)
  switch (id) {
#include "c98_dispatch.inc"
  default:
    throw std::runtime_error("unsupported 98 message " + std::to_string(id));
  }
#undef C98_ACTION
}
std::vector<char> encode98(uint32_t id, const Json &fields, bool response) {
  if (id == 190001 && response)
    return write98<atp::gw::AgwMsgOrderStatusAck>(fields);
#define C98_ACTION(T) write98<T>(fields)
  switch (id) {
#include "c98_dispatch.inc"
  default:
    throw std::runtime_error("unsupported 98 message " + std::to_string(id));
  }
#undef C98_ACTION
}
Json defaults98(uint32_t id, bool response) {
  if (id == 190001 && response)
    return defaults98<atp::gw::AgwMsgOrderStatusAck>();
#define C98_ACTION(T) defaults98<T>()
  switch (id) {
#include "c98_dispatch.inc"
  default:
    throw std::runtime_error("unsupported 98 message " + std::to_string(id));
  }
#undef C98_ACTION
}
} // namespace mock_server
