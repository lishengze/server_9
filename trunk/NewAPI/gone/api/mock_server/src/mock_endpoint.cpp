#include "mock_endpoint.h"
#include <arpa/inet.h>
#include <cerrno>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>
namespace mock_server {
MockEndpoint::MockEndpoint(EndpointSpec e, const Limits &l)
    : spec_(std::move(e)), limits_(l) {}
MockEndpoint::~MockEndpoint() {
  if (fd_ >= 0)
    ::close(fd_);
}
void MockEndpoint::set_available(bool available) {
  if (!available) {
    if (fd_ >= 0)
      ::close(fd_);
    fd_ = -1;
    return;
  }
  if (fd_ >= 0)
    return;
  int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0)
    throw std::runtime_error("socket failed");
  int yes = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(spec_.port);
  if (inet_pton(AF_INET, spec_.host.c_str(), &addr.sin_addr) != 1 ||
      bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0 ||
      listen(fd, 128) < 0) {
    ::close(fd);
    throw std::runtime_error("cannot bind endpoint " + spec_.id);
  }
  socklen_t size = sizeof(addr);
  if (getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &size) < 0) {
    ::close(fd);
    throw std::runtime_error("getsockname failed");
  }
  spec_.port = ntohs(addr.sin_port);
  fd_ = fd;
}
ConnectionSession *MockEndpoint::accept(uint64_t id) {
  int fd = accept4(fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
  if (fd < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
      return nullptr;
    throw std::runtime_error("accept failed");
  }
  std::unique_ptr<ConnectionSession> c;
  try {
    c = std::make_unique<ConnectionSession>(fd, ConnectionToken{id, id}, spec_,
                                            limits_);
  } catch (...) {
    ::close(fd);
    throw;
  }
  auto *ptr = c.get();
  connections_.emplace(id, std::move(c));
  return ptr;
}
int MockEndpoint::fd() const { return fd_; }
const EndpointSpec &MockEndpoint::spec() const { return spec_; }
ConnectionSession *MockEndpoint::connection(uint64_t id) {
  auto it = connections_.find(id);
  return it == connections_.end() ? nullptr : it->second.get();
}
std::vector<ConnectionToken> MockEndpoint::connections() const {
  std::vector<ConnectionToken> v;
  for (auto &[id, p] : connections_)
    v.push_back(p->token());
  return v;
}
void MockEndpoint::remove(uint64_t id) { connections_.erase(id); }
} // namespace mock_server
