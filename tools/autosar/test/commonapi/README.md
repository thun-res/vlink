# OpenSOMEIP 与 CommonAPI SOME/IP 跨栈测试

VLink 端通过当前工作树的 OpenSOMEIP 后端读写 ARXML 生成类型。对端只链接 CommonAPI 与 vsomeip，
使用 Franca FIDL/FDEPL 生成的 Proxy 和 Stub。两个进程分别运行在独立 Linux 网络命名空间，通过
veth 和 SOME/IP-SD 通信。每项交换服务端角色，校验应用端解码、发现与订阅报文、传输协议、请求与响应 ID
及载荷字节。线上期望值独立于两套 C++ 序列化器。

## 用例

| 部署或模型 | 线上检查 |
| --- | --- |
| `baseline` | 双向 UDP/TCP RPC、UDP/TCP 事件、单向请求、字段设置后读回、订阅前已缓存的字段初始值、32 个异步 RPC 的逐会话关联、服务下线及重发现、不同实例 ID 的隔离 |
| `mixed`、`le8`、`lewide` | 结构、字符串、数组长度宽度分别为 4/2/1、1/1/1、2/4/2 字节，后两组配置小端标量。每组执行 UDP/TCP RPC 和 UDP 事件 |
| `utf16be`、`utf16le` | 大端标量与两种 UTF-16 编码独立部署，分别验证空串、多语言文本、BOM、终止符、数组和后续字段 |
| `bulk`、`aligned` | 8 KiB 字节数组的 TCP 往返与事件，以及常规载荷在 16 位对齐配置下的往返与事件 |
| `vehicle` | 同一车辆状态结构的大端与小端部署，包括 ARXML 初始值、枚举、布尔、浮点、带负数的坐标、定长窗口、变长对象数组、字节数组和二维矩阵 |
| `advanced` | UTF-16BE 补充平面字符、空及非空 map、UInt16 数组、UInt16/UInt32 两种 union 分支。此部署将数组及 map 的长度宽度设为 4 字节 |
| `ucm` | 从未经修改的 AUTOSAR/capi 模型生成 `SwNameVersionType`，在测试 RPC 中与独立的 FIDL 结构体双向收发 |
| `hello_echo`、`hello_event` | 使用 AUTOSAR/capi HelloWorld 的服务 101、实例 29、方法 32000 和事件组 1，核对 UDP 字符串 Echo 与字节数组事件。事件号 1 对应线上 Notification ID `0x8001` |

字段远程读写通过 VLink RPC 绑定 getter/setter 方法 ID；字段初始通知单独使用 VLink 的 `Setter`/`Getter`。
重发现用例在首个 RPC 返回后关闭服务进程，待原客户端观测到服务失效，再启动新进程。抓包需有 StopOffer
或前一 Offer 的 TTL 届满，以及后续 Offer 和第二个成功的 RPC。

HelloWorld 的字符串和字节向量可由 `--type` 生成类型别名。VLink 端用单成员 SOME/IP 聚合表达参数列表。
直接对该样例的 `EchoMethod/msg`、`EchoMethod/echo` 和 `testEvent` 使用 `--prototype --strict`
会得到 `top-level SOME/IP payload must resolve to a structure`。这里运行的是按该模型构建的两个测试端点。

## 复跑

本次使用 Linux x86-64、OpenSOMEIP 0.2.2、vsomeip 3.4.10、CommonAPI Core/SOME-IP Runtime 3.2.4
和两套 3.2.15 生成器。运行依赖允许创建用户及网络命名空间的 Linux、iproute2、util-linux、
tcpdump、tshark、xmllint、Python 3、Java 和 C++17。

在仓库根执行以下命令。示例复用本次工作区的 SDK 和输入目录。其他机器应将 `d/sdk` 指向当前工作树
构建的 VLink OpenSOMEIP 后端，将 `p/sdk` 和生成器路径指向对应版本的 CommonAPI 工具链。

```bash
d="$PWD/build-ai/commonapi-interop-expanded"
p="$PWD/build-ai/commonapi-interop"
export PYTHONPYCACHEPREFIX="$d/__pycache__"
export LD_LIBRARY_PATH="$d/sdk/lib:$p/sdk/lib:/usr/local/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
cmake -S tools/autosar/test/commonapi -B "$d/scenario" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release "-DCMAKE_PREFIX_PATH=$d/sdk;$p/sdk" \
    -DAUTOSAR_R25_11_XSD="$d/schema/AUTOSAR_00054.xsd" -DAUTOSAR_CAPI_MODELS="$d/upstream" \
    -DCORE_GENERATOR="$p/deps/core-generator/commonapi-core-generator-linux-x86_64" \
    -DSOMEIP_GENERATOR="$p/deps/someip-generator/commonapi-someip-generator-linux-x86_64"
jobs=$(lscpu -p=CORE,SOCKET | awk -F, '!/^#/ && $1 ~ /^[0-9]+$/ && $2 ~ /^[0-9]+$/ {c[$1,$2]=1} END {n=length(c); print (n > 1 ? n - 1 : 1)}')
cmake --build "$d/scenario" --parallel "$jobs"
ctest --test-dir "$d/scenario" --output-on-failure --output-junit "$d/interop.xml"
```

`AUTOSAR_R25_11_XSD` 指向官方压缩包中的 Schema（保留同目录的 `xml.xsd`）。`AUTOSAR_CAPI_MODELS`
是外部输入目录，使用 AUTOSAR/capi 提交 `112916a45757acefad9388ebba1c811cecb9c970`。
从 `isoft/arxmls/models/common/` 取 `base_type.arxml`、`AUTOSAR_MOD_StandardTypes.arxml` 和
`shared_types.arxml`，从 `isoft/arxmls/models/platform_components/ucm/service_interface/` 取
`common.arxml`，从 `samples/helloworld-cm/model/library_common/` 取 `service_interfaces.arxml`
和 `service_interfaces_someip_deployments.arxml`，保留原文件名。HelloWorld 实例 ID 来自 machine2 的
`service_instances_someip_deployments.arxml`。这些外部模型声明 R20-11，使用 `AUTOSAR_00049.xsd` 校验。
[官方 R25-11 Schema](https://www.autosar.org/fileadmin/standards/R25-11/FO/AUTOSAR_FO_MMOD_XMLSchema.zip) ·
[官方 R20-11 Schema](https://www.autosar.org/fileadmin/standards/R20-11/FO/AUTOSAR_MMOD_XMLSchema.zip) ·
[AUTOSAR/capi 原始模型](https://github.com/AUTOSAR/capi/tree/112916a45757acefad9388ebba1c811cecb9c970)

每个网络用例的 `<profile>/<服务端>_server_<模式>/` 目录保留两端日志、vsomeip 配置、`wire.pcap`
与消息摘要 `wire.txt`。Wireshark 中将 UDP 30490 及业务端口 31542（按场景选择 UDP/TCP）解码为 SOME/IP。
`lewide` 和 `aligned` 保留真实互通断言，当前版本不兼容时 CTest 返回非零。

本地生成器与编解码测试使用相同的 R25-11 Schema 另行运行，含 108 组部署组合：

```bash
mkdir -p "$d/tmp"
TMPDIR="$d/tmp" AUTOSAR_R25_11_XSD="$d/schema/AUTOSAR_00054.xsd" \
    VLINK_AUTOSAR_TEST_LINKER_FILE="$d/sdk/lib/libvlink.so" VLINK_AUTOSAR_TEST_RUNTIME_DIR="$d/sdk/lib" \
    python3 tools/autosar/test/arxml_to_vlink_someip_test.py -v
```
