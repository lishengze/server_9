// 检查已删除的重连次数配置：不得被接受，也不得影响配置复制。
//
// 说明：本测试原本还用 aio_socket_link 白盒验证"未连接成功时单/双地址持续重试"。
// 该白盒用例依赖仓库 src 中的 aio_socket_link 实现，而测试链接的是已发布
// api/lib/libg1api.so —— 后者由不同的源码树构建（见 tests/api_abi.h），
// 其 aio_socket_link::init 形参个数与仓库头文件不一致，无法在同一进程内安全构造。
// 单/双地址持续重试的公开行为改由真实 API 套件（gewei_account_retry、fpga_failover 等
// 以及 network 用例）在链路层验证，本测试只保留配置面断言。
#include "api_config.h"
#include <cstdlib>
#include <iostream>
int main() {
  auto require = [](bool ok, const char *message) {
    if (!ok) {
      std::cerr << message << '\n';
      std::exit(1);
    }
  };
  auto *cfg = lb_api::api_config::create_config();
  int32_t value = 0;
  require(cfg->set_attr("max_reconnect_count", int32_t(3)) != 0,
          "removed setting accepted");
  require(cfg->get_attr("max_reconnect_count", value) != 0,
          "removed setting readable");
  auto *copy = lb_api::api_config::create_config();
  require(copy->copy_from(*cfg) == 0,
          "configuration copy still depends on removed setting");
  lb_api::api_config::destroy_config(copy);
  lb_api::api_config::destroy_config(cfg);
  std::cout << "removed reconnect-count configuration: PASS\n";
  return 0;
}
