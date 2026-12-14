#pragma once
#include "connection_session.h"
namespace mock_server {
/// 现实对象：模拟端口。独占监听与接入连接，停监听不暗中关闭已有连接。
class MockEndpoint {
public:
  /// 现实操作：创建配置指定的柜台入口。
  MockEndpoint(EndpointSpec spec, const Limits &limits);
  /// 现实操作：释放柜台入口及它接入的全部连接。
  ~MockEndpoint();
  /// 现实操作：启用或停用模拟端口监听。
  void set_available(bool available);
  /// 现实操作：接纳API新连接并交给该端口持有。
  ConnectionSession *accept(uint64_t id);
  /// 现实操作：读取监听句柄。
  int fd() const;
  /// 现实操作：读取端口的实际绑定地址与角色。
  const EndpointSpec &spec() const;
  /// 现实操作：按编号查找端口上的连接。
  ConnectionSession *connection(uint64_t id);
  /// 现实操作：枚举端口拥有的连接引用。
  std::vector<ConnectionToken> connections() const;
  /// 现实操作：删除已断开的API连接。
  void remove(uint64_t id);

private:
  EndpointSpec spec_;
  const Limits &limits_;
  int fd_ = -1;
  std::map<uint64_t, std::unique_ptr<ConnectionSession>> connections_;
};
} // namespace mock_server
