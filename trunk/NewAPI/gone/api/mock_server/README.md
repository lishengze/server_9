# API 柜台消息模拟后台

模拟器程序、配置、测试和构建产物均在本目录。仓库内 `api/include/api_interface.h`、`api/include/api_callback.h` 与已发布 `api/lib/libg1api.so` 不是同一次构建的产物：发布库多出 `fund_transfer` / `on_fund_transfer_rsp` 两个虚函数，其后所有虚表槽位整体后移。测试因此不直接用仓库头文件调用发布库，而是在 `tests/api_abi.h` 中镜像发布二进制的虚表，并在运行期用 `dlsym` 校验；详见下文“与已发布库的 ABI 对齐”。本轮改动只在 `api/mock_server` 内，未改 `api/src`、`api/include` 和公共协议。

后台按配置运行 **98＋个微** 或 **98＋FPGA**，以不同端口表示柜台、FPGA 主备与直连核心。客户资料和应答内容来自配置；成交、撤单、废单、无应答、延迟、断线与回放由有限步骤控制，不处理真实资金、持仓、撮合或跨程序路由。

**当前验证状态（2026-11-30）：`lb_api::api_errno` 已由 -1~-40 迁移到 -2501~-2540（`include/api_errno.h`，`mock_server/config/cases/agw_login_disconnect.json` 的期望值同步 -22→-2522）；迁移后的新库真实 API 套件 19/19 通过、自测 4/4（不含 network）。** 上一轮 2026-11-24：真实 API 套件 19/19 通过；自测 4/4（不含 network，network 为既有随机失败，见下）。 API 现按 `-march=x86-64-v3 -mtune=generic` 构建（`api/CMakeLists.txt` 的 `API_MARCH` 可改，默认 `x86-64-v3`，设 `native` 可恢复旧行为），产物不再绑定编译机微架构。新库 md5 `aaf4f6352d8ea1c25e7d58096168d08d`（sha256 `5b2e6bf3…`）已替换 `api/lib/libg1api.so`，上一版库备份 `libg1api.so.bak-before-v3-20261124`（md5 `77c74d19…`）。反汇编复核：无 AVX-512 指令，仅 AVX2/BMI2 基线；运行时仍要求 `GLIBC_2.34` / `GLIBCXX_3.4.29`。`gewei_login_disconnect` 继续通过：gewei 链路回调 1→0→1、断开后可重连并再次登录成功（`runs/suite-newapi-6-v3-20261124/14-gewei_login_disconnect/callbacks.jsonl`）。套件报告 `runs/suite-newapi-6-v3-20261124/suite-result.json`，指纹与 ISA 证据 `runs/suite-newapi-6-v3-20261124/isa.txt`，构建日志同目录；CTest `network` 偶发失败的取证与根因见 `runs/suite-newapi-6-v3-20261124/ctest-notes.md`（与本次重编无关：`mock_server` 不链接也不加载 `libg1api.so`，换回旧库同样复现）。详见[实施与验证](docs/实施与验证.md)。既有委托回归 743/743（2026-11-05 基线）。2026-11-05 的 15/15 与 FPGA 主备切换记录见[最终验证记录](work/final-submit/结果.txt)。此前各阶段记录保留历史结果。

## 构建与自测

在仓库根目录执行；需要 Linux、C++17 编译器、CMake 3.20+、Python 3、OpenSSL 开发库（Ubuntu 的 `libssl-dev`）、已有 `api/lib/libg1api.so`。

```bash
cmake -S api/mock_server -B api/mock_server/build
cmake --build api/mock_server/build -j4
ctest --test-dir api/mock_server/build --output-on-failure
```

构建只读取当前协议声明和供应商编码实现。`mock_check` 链接已有 API 动态库，不调用 API 的父构建、不重编或覆盖 API 库。另一个已获认可的库可用 `-DAPI_LIBRARY=/绝对路径/libg1api.so` 指定；注意运行期守卫只接受含 `fund_transfer` 符号的发布库，换成其他布局的库会立即失败，需要同步调整 `tests/api_abi.h`。

## 单独运行后台

```bash
api/mock_server/build/mock_server --config api/mock_server/config/98-gewei.json --validate
api/mock_server/build/mock_server --config api/mock_server/config/98-gewei.json --run-id manual-01
```

三份入口配置：

| 配置 | 端口 |
| --- | --- |
| `config/98-gewei.json` | 98＝19098；个微＝19099 |
| `config/98-fpga-gateway.json` | 98＝19098；FPGA 主＝19099、备＝19100 |
| `config/98-fpga-direct.json` | 上述三个端口，加核心＝19101 |

这些示例共用端口，应分别启动。单独运行默认总截止 60 秒；可改 `limits.deadline_ms`。没有驱动发 `finish` 时，到期或收到终止信号会按未完成退出，不冒称 API 验收成功。日志默认放 `runs/<run-id>/`；每次使用不同 run-id 保存证据。

## 使用真实 API 驱动

```bash
api/mock_server/build/mock_check --case api/mock_server/config/cases/gewei_three_fills_api_units.json
```

驱动先启动后台，收到端口就绪通知后才创建 API。外层进程负责总截止，工作进程阻塞也会终止并回收整个子进程组。每次结果保存在独立 `runs/` 子目录，包含配置、API 调用与回调、后台收发字节、连接记录、原始 API 日志和最终结果。

批量执行并保存总报告：

```bash
python3 api/mock_server/tools/run_suite.py --case api/mock_server/config/cases/gewei_login.json
```

不传 `--case` 时枚举全部用例；默认首个失败后将剩余项记为未执行，`--keep-going` 可继续。观察用例返回 3，不计通过。

`config/cases/` 有 19 份 API 验收用例：登录、多客户、同实例并发登录、账户/极速登录失败、**登录连拒两次后第三次成功（98 账户/个微）**、**登录在途无应答断线（98 AGW/个微）**、FPGA 直连、主备、三笔成交、部分成交后撤单、10000 股及十二个查询接口。2026-11-23 重编库执行：19 项全部通过；2026-11-24 以 `x86-64-v3` 基线重编后同样 19/19（`runs/suite-newapi-6-v3-20261124`）；`gewei_login_disconnect` 在链路 closing 时回调断开（`on_link_status(gewei,0)`）、清理在途登录并可重连后再次登录成功。主备失败尝试仍核对 API 日志中的实际地址证据；该日志检查配置 `after_shutdown: true`，在实例停止释放后执行，避免日志缓冲影响在线等待。备用连接与后续委托、三笔成交仍在线断言。

`*_api_units` 的数量 10000 指 API 放大后的数量，即 100 股；`gewei_10000_shares` 的请求数量为 1000000，表示 10000 股。

## 与已发布库的 ABI 对齐

测试进程里加载的是 `api/lib/libg1api.so`，它的虚表与仓库头文件不同源，直接按仓库头文件调用会出现两类错派：

| 差异 | 现象 | 处理 |
| --- | --- | --- |
| `api_interface` 多出 `fund_transfer`（`order_cancel` 之后），其后槽位整体后移一位 | `start()` 派发到 `credit_max_order_qty_query()`，返回 -22 | `tests/api_abi.h` 的 `api_interface_v2` 插入占位槽 |
| `api_callback` 多出 `on_fund_transfer_rsp`（紧跟 `on_cancel_rsp`），其后槽位整体后移一位 | 查询应答错投到相邻回调（`order_query` 应答以 `trade_query` 类型送达） | `api_callback_v2` 按发布库槽位重排 |

两处槽位不是照头文件猜的，而是从发布库本身取证的：

- `api_interface`：`readelf -r -W` 解析 `.data.rel.ro` 中 `vtable for lb_api::api_impl<gw_counter_direct, single_socket_engine<...>>` 的重定位项，得到 login=槽2 … `fund_transfer`=槽6、`order_query`=槽7 … `start`=槽19、`stop`=槽20。
- `api_callback`：反汇编 `lb_api::callback_manager::do_work()`。它逐个用 `vtable[slot] == api_callback 默认实现` 判断用户是否重写，比较偏移直接给出槽位：`on_login`=0x10 … `on_cancel_rsp`=0x30、`on_fund_transfer_rsp`=0x38、`on_order_query_ans`=0x40 … `on_link_status`=0x90(=18)、`on_event`=0xa0(=20)。

`tests/api_abi.h` 只做槽位对齐，业务请求/应答结构体仍用仓库头文件的真实定义，字段访问逻辑不变；`fund_transfer` 仅占位，测试不调用。运行期由 `abi::verify_shipped_library()` 用 `dlsym` 检查发布库确实导出三个 `fund_transfer` 符号，布局不符时立即报错，避免静默错派。回调基类同样是镜像类型（`callback_collector.h` 继承 `abi::api_callback_v2`）。

另一处基于实测差异：发布库写出的个微委托/撤单请求体比仓库 `gw_head.h` 的定义长 2 字节（尾部追加 2 个 0，仓库布局内的字段偏移一致）。`src/protocol_gewei.cpp` 因此受理 `sizeof(T)` 与 `sizeof(T)+2` 两种长度（`kOrderBodyTail = 2`），其余长度仍按协议错误拒绝。

`tests/reconnect_config_test.cpp` 只保留配置面断言（`max_reconnect_count` 不可设置、不可读取、不影响 `copy_from`）。原本的白盒重连用例要构造仓库 `src` 的 `aio_socket_link`，而发布库的 `init` 形参个数与仓库头文件不同，无法在同一进程内安全构造；单/双地址持续重试改由真实 API 套件在链路层覆盖。

## 修改规则

从一份示例复制后修改 JSON。后台配置可先 `--validate` 检查；用例文件含 `api`/`steps`，不能用 `--validate`，直接 `mock_check --case` 运行并在 `runs/` 看结果。例如部分成交后撤单，规则会同时等下一笔成交定时器和该客户的原单撤单请求；先发生的一支继续，另一支取消。成功与拒绝使用相同协议的合法字段，无应答使用显式 `end`。

- [配置使用说明](docs/配置使用说明.md)：实际 JSON 字段、步骤、控制与结果。
- [实施与验证](docs/实施与验证.md)：已测范围、API 阻塞和未完成验收项。
- [原模块设计](../../docs/module-arch/api-模拟后台设计.md)、[规则设计](docs/规则与配置.md)、[消息适配依据](docs/消息适配与验证.md)、[控制合同](docs/contracts/运行控制.md)：已审设计基准，原文的“尚未实现”描述对应设计阶段；实施状态以上述验证记录为准。

当前 API 不再接受 `max_reconnect_count`。单地址无限重连；双地址成功连接过以后，计数达到3次后切换并持续轮换；切换当次连接不计入新地址的3次（已确认接受）。未曾成功连接时不限制次数，双地址交替尝试。
