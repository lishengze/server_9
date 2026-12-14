#include "protocol_codec.h"
#include <arpa/inet.h>
#include <cstring>
#include <stdexcept>
namespace mock_server {
Json decode98(uint32_t, const char *, size_t, bool);
std::vector<char> encode98(uint32_t, const Json &, bool);
Json defaults98(uint32_t, bool);
Json decodefte(uint32_t, const char *, size_t);
std::vector<char> encodefte(uint32_t, const Json &);
Json defaultsfte(uint32_t);
Json decodeg1(uint32_t, const char *, size_t);
std::vector<char> encodeg1(uint32_t, const Json &);
Json defaultsg1(uint32_t);
namespace {
template <class T> T read_at(const std::vector<char> &b, size_t offset) {
  T n;
  std::memcpy(&n, b.data() + offset, sizeof(n));
  return n;
}
template <class T> void write_at(std::vector<char> &b, size_t offset, T n) {
  std::memcpy(b.data() + offset, &n, sizeof(n));
}
uint32_t checksum(const std::vector<char> &b, size_t n) {
  uint32_t s = 0;
  for (size_t i = 0; i < n; ++i)
    s += uint8_t(b[i]);
  return s & 255;
}
} // namespace
ProtocolCodec::ProtocolCodec(std::string protocol)
    : protocol_(std::move(protocol)) {
  if (protocol_ != "98" && protocol_ != "gewei" && protocol_ != "fpga")
    throw std::runtime_error("unknown protocol");
}
const std::string &ProtocolCodec::protocol() const { return protocol_; }
size_t ProtocolCodec::frame_size(const std::vector<char> &b,
                                 size_t maximum) const {
  size_t header = protocol_ == "gewei" ? 8 : 16,
         tail = protocol_ == "fpga" ? 0 : 4;
  if (b.size() < header)
    return 0;
  uint32_t body = read_at<uint32_t>(b, protocol_ == "98" ? 12 : 4);
  if (protocol_ == "gewei")
    body = ntohl(body);
  if (maximum < header + tail || body > maximum - header - tail)
    throw std::runtime_error("frame size limit");
  size_t total = header + body + tail;
  return b.size() < total ? 0 : total;
}
Event ProtocolCodec::decode(const std::vector<char> &b, bool response) const {
  if (b.empty() || frame_size(b, 1u << 20) != b.size())
    throw std::runtime_error("incomplete or extra frame");
  Event e;
  e.protocol = protocol_;
  e.kind = "message";
  e.message = read_at<uint32_t>(b, 0);
  size_t h = protocol_ == "gewei" ? 8 : 16, t = protocol_ == "fpga" ? 0 : 4;
  if (protocol_ == "gewei")
    e.message = ntohl(e.message);
  if (t &&
      ntohl(read_at<uint32_t>(b, b.size() - t)) != checksum(b, b.size() - t))
    throw std::runtime_error("checksum mismatch");
  if (protocol_ == "98") {
    uint16_t ver = read_at<uint16_t>(b, 4);
    if (ver != (e.message <= 6 ? 0 : 2))
      throw std::runtime_error("98 message version mismatch");
    e.fields = decode98(e.message, b.data() + h, b.size() - h - t, response);
  } else if (protocol_ == "gewei")
    e.fields = decodefte(e.message, b.data() + h, b.size() - h - t);
  else {
    e.fields = decodeg1(e.message, b.data() + h, b.size() - h);
    Json head = object();
    head.set("board_no", number(read_at<uint16_t>(b, 8)));
    head.set("user_id", number(read_at<uint16_t>(b, 10)));
    head.set("session_id", number(read_at<uint32_t>(b, 12)));
    e.fields.set("header", head);
  }
  return e;
}
std::vector<char> ProtocolCodec::encode(uint32_t id, const Json &fields,
                                        bool response) const {
  std::vector<char> body;
  Json header = object();
  if (protocol_ == "98")
    body = encode98(id, fields, response);
  else if (protocol_ == "gewei")
    body = encodefte(id, fields);
  else {
    Json f = object();
    for (auto &k : fields.keys())
      if (k != "header")
        f.set(k, fields[k]);
    if (fields.has("header"))
      header = fields["header"];
    only_keys(header, {"board_no", "user_id", "session_id"});
    body = encodeg1(id, f);
  }
  size_t h = protocol_ == "gewei" ? 8 : 16, t = protocol_ == "fpga" ? 0 : 4;
  if (body.size() + h + t > (1u << 20))
    throw std::runtime_error("encoded frame limit");
  std::vector<char> b(h + body.size() + t, 0);
  if (!body.empty())
    std::memcpy(b.data() + h, body.data(), body.size());
  write_at(b, 0, protocol_ == "gewei" ? htonl(id) : id);
  uint32_t n = uint32_t(body.size());
  write_at(b, protocol_ == "98" ? 12 : 4, protocol_ == "gewei" ? htonl(n) : n);
  if (protocol_ == "98")
    write_at<uint16_t>(b, 4, id <= 6 ? 0 : 2);
  if (protocol_ == "fpga") {
    int64_t board = integer(header, "board_no"),
            user = integer(header, "user_id"),
            session = integer(header, "session_id");
    if (board < 0 || board > 65535 || user < 0 || user > 65535 || session < 0 ||
        session > UINT32_MAX)
      throw std::runtime_error("G1 header field range");
    write_at<uint16_t>(b, 8, board);
    write_at<uint16_t>(b, 10, user);
    write_at<uint32_t>(b, 12, session);
  }
  if (t)
    write_at(b, b.size() - t, htonl(checksum(b, b.size() - t)));
  return b;
}
Json ProtocolCodec::defaults(uint32_t id, bool response) const {
  if (protocol_ == "98")
    return defaults98(id, response);
  if (protocol_ == "gewei")
    return defaultsfte(id);
  auto j = defaultsg1(id);
  Json h = object();
  h.set("board_no", number(0));
  h.set("user_id", number(0));
  h.set("session_id", number(0));
  j.set("header", h);
  return j;
}
} // namespace mock_server
