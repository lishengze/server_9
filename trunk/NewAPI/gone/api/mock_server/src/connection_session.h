#pragma once
#include "protocol_codec.h"
namespace mock_server {
/// 现实对象：API连接。独占socket、缓存和动态绑定，普通回复不得换代次。
class ConnectionSession {
public:
  /// 现实操作：接管一条API接入连接。
  ConnectionSession(int fd, ConnectionToken token, const EndpointSpec &endpoint,
                    const Limits &limits);
  /// 现实操作：关闭API连接并释放缓存。
  ~ConnectionSession();
  ConnectionSession(const ConnectionSession &) = delete;
  ConnectionSession &operator=(const ConnectionSession &) = delete;
  /// 现实操作：读取连接引用。
  ConnectionToken token() const;
  /// 现实操作：读取连接的系统句柄。
  int fd() const;
  /// 现实操作：读取连接所属端口。
  const EndpointSpec &endpoint() const;
  /// 现实操作：收取并解码完整API消息。
  std::vector<Event> receive(const ProtocolCodec &codec);
  /// 现实操作：将完整回报加入连接发送队列。
  void queue_send(PendingFrame frame);
  /// 现实操作：实际写出回报并返回已完成帧的证据。
  std::vector<PendingFrame> flush();
  /// 现实操作：读取连接待发字节量。
  size_t pending_bytes() const;
  /// 现实操作：判断连接是否仍有必须写完的回报。
  bool pending_required() const;
  /// 现实操作：标记该API连接进入关闭处理，保留队列供取消及丢失检查。
  void begin_close();
  /// 现实操作：撤销流程过期帧；存活连接已开始的帧仍必须完成。
  void cancel(uint64_t flow, uint64_t epoch);
  /// 现实操作：记录该连接成功应答建立的发送身份。
  void bind(const std::string &client, bool agw);
  /// 现实操作：判断连接是否对应目标客户。
  bool bound(const std::string &client) const;
  /// 现实操作：读取连接是否已断开或已进入关闭处理。
  bool closed() const;

private:
  int fd_;
  ConnectionToken token_;
  const EndpointSpec &endpoint_;
  const Limits &limits_;
  bool closed_ = false, agw_ready_ = false;
  std::set<std::string> clients_;
  std::vector<char> received_;
  std::deque<PendingFrame> outgoing_;
  size_t pending_bytes_ = 0;
};
} // namespace mock_server
