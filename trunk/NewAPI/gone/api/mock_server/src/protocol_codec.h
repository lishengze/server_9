#pragma once
#include "support.h"
namespace mock_server {
/// 现实对象：柜台编解码器。只转换字节和字段，不保存客户或规则状态。
class ProtocolCodec {
public:
  /// 现实操作：选择一个柜台的当前API线格式。
  explicit ProtocolCodec(std::string protocol);
  /// 现实操作：判断柜台帧是否完整并返回完整帧长。
  size_t frame_size(const std::vector<char> &buffer, size_t maximum) const;
  /// 现实操作：读取一条柜台消息的有类型字段。
  Event decode(const std::vector<char> &frame, bool response = false) const;
  /// 现实操作：按当前柜台字段定义生成一条完整消息。
  std::vector<char> encode(uint32_t message, const Json &fields,
                           bool response = true) const;
  /// 现实操作：查询柜台消息的默认字段及白名单。
  Json defaults(uint32_t message, bool response = true) const;
  /// 现实操作：查询所选柜台类型。
  const std::string &protocol() const;

private:
  std::string protocol_;
};
} // namespace mock_server
