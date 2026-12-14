#include "connection_session.h"
#include <cerrno>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>
namespace mock_server {
ConnectionSession::ConnectionSession(int fd, ConnectionToken token,
                                     const EndpointSpec &e, const Limits &l)
    : fd_(fd), token_(token), endpoint_(e), limits_(l) {
  nonblocking(fd_);
}
ConnectionSession::~ConnectionSession() {
  if (fd_ >= 0)
    ::close(fd_);
}
ConnectionToken ConnectionSession::token() const { return token_; }
int ConnectionSession::fd() const { return fd_; }
const EndpointSpec &ConnectionSession::endpoint() const { return endpoint_; }
bool ConnectionSession::closed() const { return closed_; }
size_t ConnectionSession::pending_bytes() const { return pending_bytes_; }
bool ConnectionSession::pending_required() const {
  for (const auto &frame : outgoing_)
    if (frame.required)
      return true;
  return false;
}
std::vector<Event> ConnectionSession::receive(const ProtocolCodec &codec) {
  std::vector<Event> events;
  size_t received = 0;
  char buffer[8192];
  while (received < 65536) {
    ssize_t n = recv(fd_, buffer, sizeof(buffer), 0);
    if (n == 0) {
      closed_ = true;
      break;
    }
    if (n < 0) {
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        break;
      closed_ = true;
      break;
    }
    received += n;
    if (received_.size() + size_t(n) > 2 * limits_.frame_bytes)
      throw std::runtime_error("receive queue limit");
    received_.insert(received_.end(), buffer, buffer + n);
    for (;;) {
      auto size = codec.frame_size(received_, limits_.frame_bytes);
      if (!size)
        break;
      std::vector<char> frame(received_.begin(), received_.begin() + size);
      auto e = codec.decode(frame);
      std::string raw;
      raw.reserve(frame.size() * 2);
      const char *hex = "0123456789abcdef";
      for (unsigned char b : frame) {
        raw += hex[b >> 4];
        raw += hex[b & 15];
      }
      e.fields.set("_wire_hex", Json(raw));
      e.connection = token_;
      e.group = endpoint_.group;
      e.endpoint = endpoint_.id;
      e.role = endpoint_.role;
      events.push_back(std::move(e));
      received_.erase(received_.begin(), received_.begin() + size);
    }
  }
  return events;
}
void ConnectionSession::queue_send(PendingFrame f) {
  if (closed_)
    throw std::runtime_error("send on closed connection");
  if (f.bytes.empty() || f.bytes.size() > limits_.frame_bytes ||
      f.bytes.size() > limits_.send_bytes - pending_bytes_)
    throw std::runtime_error("connection send limit");
  pending_bytes_ += f.bytes.size();
  outgoing_.push_back(std::move(f));
}
std::vector<PendingFrame> ConnectionSession::flush() {
  std::vector<PendingFrame> done;
  size_t budget = 65536;
  while (!outgoing_.empty() && budget && !closed_) {
    auto &f = outgoing_.front();
    size_t count = std::min(budget, f.bytes.size() - f.offset);
    ssize_t n = ::send(fd_, f.bytes.data() + f.offset, count, MSG_NOSIGNAL);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        break;
      closed_ = true;
      break;
    }
    if (n == 0) {
      closed_ = true;
      break;
    }
    f.offset += n;
    pending_bytes_ -= n;
    budget -= n;
    if (f.offset == f.bytes.size()) {
      done.push_back(std::move(f));
      outgoing_.pop_front();
    }
  }
  return done;
}
void ConnectionSession::begin_close() { closed_ = true; }
void ConnectionSession::cancel(uint64_t flow, uint64_t epoch) {
  for (auto it = outgoing_.begin(); it != outgoing_.end();) {
    if (it->flow == flow && it->epoch < epoch && (it->offset == 0 || closed_)) {
      pending_bytes_ -= it->bytes.size() - it->offset;
      it = outgoing_.erase(it);
    } else
      ++it;
  }
}
void ConnectionSession::bind(const std::string &client, bool agw) {
  if (agw)
    agw_ready_ = true;
  if (!client.empty())
    clients_.insert(client);
}
bool ConnectionSession::bound(const std::string &client) const {
  return endpoint_.protocol == "98"
             ? agw_ready_
             : client.empty() || clients_.count(client) > 0;
}
} // namespace mock_server
