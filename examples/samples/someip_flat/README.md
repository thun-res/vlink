# 🚗 someip_flat —— SOME/IP + FlatBuffers 三模型示例

用 `someip://`（OpenSOMEIP 默认后端，亦支持 `osomeip://`；若同时链接 `vlink::vsomeip` 或启用 `VLINK_TRANSPORT_PLUGINS=auto`，亦可通过 `vsomeip://` 或 `VLINK_SOMEIP_BIND=vsomeip` 切换至 vsomeip）搭配 FlatBuffers 零拷贝序列化，在单进程内跑通 Method / Event / Field 三种通信模型。典型场景：AUTOSAR Adaptive / 车载以太网服务栈，SOME/IP 为强制协议，FlatBuffers 只读零拷贝降低单帧 CPU 开销。

## 🧩 核心 API

| API | 用途 |
|-----|------|
| `Client<ReqT>::send(req)` | 单向发送请求（Client 无 Resp 模板参数即为发送模式） |
| `Server<Req*>::listen(cb)` | 注册回调接收请求，回调入参仅回调内有效 |
| `client.wait_for_connected()` | 阻塞直到 SOME/IP 服务发现匹配到 Server |
| `Publisher<MsgT>::publish(msg)` | 发布事件 |
| `Subscriber<Msg*>::listen(cb)` | 订阅事件 |
| `Setter<T>::set(v)` / `Getter<T>::get()` | 设置 / 读取最新字段值 |

FlatBuffers 类型约定（框架自动识别，无需手动设置编解码）：`fbs::XxxT` 为值类型（可写，发送 / 本地构造用）；`fbs::Xxx*` 为只读指针（零拷贝读，接收用，仅回调内有效）。

## ⚡ 最小可运行片段

```cpp
// Method —— fire-and-forget RPC
vlink::Server<fbs::Request*> server("someip://0x1/0x2/0x0003");
server.listen([](const fbs::Request* req) { VLOG_I("type:", req->type()); });

vlink::Client<fbs::RequestT> client("someip://0x1/0x2/0x0003");
fbs::RequestT req;
req.type = 100;
client.wait_for_connected();   // 等待服务发现匹配
client.send(req);              // 单向发送

// Event —— Pub/Sub（省略 ?groups= 时默认以 Event ID 独立成组）
vlink::Subscriber<fbs::Message*> sub("someip://0x1/0x3/0x8003?groups=0x1|0x2");
sub.listen([](const fbs::Message* msg) { VLOG_I("event:", msg->type()); });
vlink::Publisher<fbs::MessageT> pub("someip://0x1/0x3/0x8003?groups=0x1|0x2");

// Field —— 状态读写（Setter/Getter 自动启用 field 语义）
vlink::Setter<fbs::MessageT> setter("someip://0x1/0x4/0x8004?groups=0x1|0x2");
vlink::Getter<fbs::MessageT> getter("someip://0x1/0x4/0x8004?groups=0x1|0x2");
```

## 🔗 SOME/IP URL 格式

服务 / 实例 / 接口 ID 使用 16 位数值，支持十进制与 `0x` 十六进制（前导 `0` 按十进制解析）；多个事件组用 `|` 分隔：

```text
# 推荐三段式写法（按节点类型自动推导 Method / Event / Field）：
someip://服务ID/实例ID/接口ID[?groups=组ID][#tcp|#udp]

# 亦兼容显式查询参数写法：
someip://服务ID/实例ID?method=方法ID
someip://服务ID/实例ID?groups=组ID&event=事件ID[&field=1]
```

亦可在 OpenSOMEIP 的进程级 JSON 配置（`VLINK_SOMEIP_CFG` / `SomeipTransport::load_global_config_file()`，示例见 `src/transports/someip/etc/someip_config.json` 与 `someip_mappings_config.json`）的 `"mappings"` 数组中将业务命名 URL（如 `someip://hal/imu`）展开映射到对应的 `service` / `instance` / `method` / `groups` / `field` / `protocol` 及全量根节点传输/SD/E2E 参数；单节点独立配置也可通过句柄 `set_property("someip.cfg", path)` 指定（详见 [doc/13-integration.md](../../../doc/13-integration.md#13253-someip--osomeip--vsomeip)）。

## 🧭 模型选择

| 场景 | 模型 |
|------|------|
| 请求响应或单向命令下发 | Method（本例为无 Resp 的 fire-and-forget） |
| 一对多广播、订阅者随到随收 | Event |
| 仅关心最新状态值、晚加入者也立即获取 | Field（`Setter` / `Getter` 自动开启，或显式 `&field=1`） |

换后端时通信原语和消息处理逻辑可保持不变，但须把 SOME/IP 的 service/instance/event/method URL 改为目标后端合法地址；换 Protobuf / CDR 等消息类型时，框架按类型自动识别序列化策略。

## 🚀 运行

```bash
cmake -B build -S . -DCMAKE_PREFIX_PATH=<vlink安装路径>
cmake --build build
./build/output/bin/sample_someip_flat
```

OpenSOMEIP 默认后端开箱直连，无需外部守护进程；若需切换到 vsomeip 后端，需同时启用 `vlink::vsomeip`（或通过 `VLINK_TRANSPORT_PLUGINS=auto` 加载已安装的 `vlink-vsomeip` 插件）并配置对应的 vsomeip 环境。

## 📚 相关文档

- 传输后端与 URL 详解：[doc/04-transport.md](../../../doc/04-transport.md)
- samples 索引：[samples/README.md](../README.md)
