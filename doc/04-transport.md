# 🛤️ 4. 传输后端与 URL

URL 是业务代码与传输实现之间的契约面：其 `scheme` 决定**用哪条链路**，其余地址与参数由具体后端解释。统一通信原语使主要业务逻辑对后端透明，但 SOME/IP、MQTT、FDBUS 等专用协议仍要求各自合法的寻址参数。本章确立 URL 契约的结构模型、各后端选型判据、各后端接入要点、混合桥接与 URL 重映射；以何种**行为**投递（可靠性、历史深度、持久化等 QoS 维度）由支持该能力的后端配置承接，QoS 详见 [QoS 配置](05-qos.md)。

![URL 格式](images/url-format.png)

---

## 🔗 4.1 URL 契约与概念模型

VLink 不自研传输协议，而在成熟后端之上提供一致的编程模型。一次通信由「通信模型 + URL + 核心方法」三要素确定，其中 URL 是业务代码与传输实现之间的唯一契约面：

```text
<transport>://[<host>[:<port>]]/<path>[?<query>][#<fragment>]
|----------|  |--------------|  |-----|  |-------|  |--------|
   传输后端     主机与端口(可选)   路径     配置参数    传输提示
```

| 字段 | 语义 | 必填 | 示例 |
| --- | --- | :---: | --- |
| `transport` | 传输后端标识，决定底层协议与运行时 | 是 | `dds`、`shm`、`intra`、`zenoh` |
| `host` | 主机名或地址，可带端口 | 否 | `127.0.0.1:30490`、`vehicle` |
| `path` | 主题路径，标识通信端点 | 是 | `/chassis/speed` |
| `query` | 配置参数，`&` 分隔 | 否 | `domain=1&depth=10&qos=sensor` |
| `fragment` | 传输提示，部分后端使用 | 否 | `#queue`、`#1M`、`#tcp` |

由此得到一项贯穿全框架的不变量：**统一通信 API 不随后端改变，后端及其地址由 URL 决定。** 对 `intra`、`shm`、DDS、Zenoh 等地址模型兼容的 topic 后端，通常只需改变 `transport` 前缀；SOME/IP、MQTT、FDBUS 等后端须使用其支持的地址格式，但消息处理和通信原语调用代码仍可保持不变。

```cpp
vlink::Publisher<Imu> pub("intra://sensor/imu");   // 进程内
vlink::Publisher<Imu> pub("shm://sensor/imu");     // 同机共享内存（支持 loan）
vlink::Publisher<Imu> pub("dds://sensor/imu");     // 跨机网络
vlink::Publisher<Imu> pub("zenoh://sensor/imu");   // 云边；跨 NAT 需可达 router/显式 endpoint
```

后端可用性由构建期决定：某后端依赖缺失或目标平台不支持时，该后端不参与编译，运行期不可用。构建开关见 [快速开始](01-started.md)。

---

## 🚀 4.2 快速开始

以同机共享内存后端 `shm://` 的基础收发为例，发布端与订阅端共享同一路径，节点构造即可用；下列普通 `float` 发布仍有序列化/复制，显式零拷贝借贷见 [零拷贝](06-zerocopy.md)：

```cpp
#include <vlink/vlink.h>

vlink::Publisher<float> pub("shm://sensor/temperature");
vlink::Subscriber<float> sub("shm://sensor/temperature");

sub.listen([](const float& t) { VLOG_I("recv: ", t); });
pub.wait_for_subscribers(std::chrono::milliseconds(500));
pub.publish(25.6f);
```

对这类 topic 地址，将 scheme 换为 `intra://` 或 `dds://` 时通信 API 与业务处理可保持不变；仍须链接并部署目标后端，按需配置发现、QoS 与网络。`shm://` 还要求先运行共享内存守护进程（运行时默认随首个节点自动初始化，按需显式初始化与清理见 [§4.6.2](#-462-shm--共享内存零拷贝)）。

---

## 🧭 4.3 后端选型

按部署拓扑与负载选择后端。优先采用稳定后端（`intra`、`shm`、`dds`、`ddsc`），Beta 后端用于特定平台或协议生态。由于 URL 契约的存在，下表选择可在开发、集成、量产阶段切换而不改业务代码；开发期可统一用 `intra://` 完成端到端验证。

![传输后端决策树](images/transport-decision-tree.png)

| 部署场景 | 推荐后端 | 状态 |
| --- | --- | :---: |
| 同进程模块间通信，要求最低延迟 | `intra://` | 稳定 |
| 同机跨进程大负载（相机帧、点云） | `shm://` | 稳定 |
| 局域网跨机，DDS 生态 | `dds://` / `ddsc://` | 稳定 |
| 同机跨进程共享内存、需要 loan 且进程自治（无守护进程） | `shm2://` | Beta |
| 云边协同、物联网；经可达 router/显式 endpoint 跨 NAT | `zenoh://` | Beta |
| 车载以太网、AUTOSAR 服务化 | `someip://` / `vsomeip://` | Beta |
| 带宽受限的物联网消息分发 | `mqtt://` | Beta |
| 同机标准 IPC，类 D-Bus | `fdbus://` | QNX 稳定，整体 Beta |

---

## 📊 4.4 后端能力概览

全部后端均支持六种节点类型（Publisher/Subscriber、Server/Client、Setter/Getter），三种通信模型可自由混用。后端差异集中在通信范围、零拷贝能力、依赖与成熟度：

| 后端 | 通信范围 | 零拷贝 | 依赖 | 状态 |
| --- | --- | :---: | --- | :---: |
| `intra://` | 进程内 | 是 | 无 | 稳定 |
| `shm://` | 同机跨进程 | 是 | iceoryx + RouDi | 稳定 |
| `dds://` | 跨机 / 局域网 | 否 | Fast-DDS | 稳定 |
| `ddsc://` | 跨机 / 局域网 | 否 | CycloneDDS | 稳定 |
| `shm2://` | 同机跨进程 | 是 | iceoryx2-c | Beta |
| `ddsr://` | 跨机 / 局域网 | 否 | RTI Connext DDS | Beta |
| `zenoh://` | 跨机 / 云边 | 条件支持 | zenoh-c / zenoh-pico | Beta |
| `someip://` / `osomeip://` | 车载以太网 | 否 | OpenSOMEIP（默认） | Beta |
| `vsomeip://` | 车载以太网 | 否 | vsomeip | Beta |
| `mqtt://` | 跨机 / 物联网 | 否 | Paho MQTT C | Beta |
| `fdbus://` | 同机 | 否 | fdbus | QNX 稳定，整体 Beta |

能力边界条件：

- **QoS**：`dds`/`ddsc`/`ddsr` 支持完整 DDS QoS；`shm`/`shm2`/`zenoh`/`mqtt` 支持部分配置；`intra`/`fdbus` 不涉及。作用域与生效模型见 [QoS 配置](05-qos.md)。
- **消息级加密**：`intra` 不支持；`shm`、各 DDS、`zenoh` 等支持，但 `dds://` 配合 CDR 原生类型时不经 VLink 加密管道。详见 [安全加密](07-security.md)。
- **零拷贝**：`shm`/`shm2` 支持 transport loan；只有业务直接写入借出缓冲且后续路径不再复制时才形成发布端端到端零拷贝。`zenoh` 仅在启用 SHM 时提供借用。详见 [零拷贝](06-zerocopy.md)。

---

## ⚙️ 4.5 通用配置：高频查询参数

下列四个参数覆盖多数配置需求，在支持它们的后端上语义一致；后端特有参数见各小节：

| 参数 | 语义 | 示例 |
| --- | --- | --- |
| `?domain=` | 域 ID，不同域互相隔离、不可见 | `?domain=1` |
| `?depth=` | 历史 / 队列深度 | `?depth=10` |
| `?qos=` | 引用命名 QoS Profile | `?qos=sensor` |
| `?event=` | 次级事件过滤名，同一地址下再分流（DDS 系列不支持，改以独立 Topic 区分） | `?event=notify` |

并非每个后端都支持上述全部参数：`?event=` 见于 `intra`/`shm`/`shm2`/`zenoh`/`mqtt`/`fdbus`，DDS 系列无此字段；`?qos=` 仅 DDS 系列与 `zenoh` 支持（`mqtt` 的 `?qos=` 是 MQTT 自身的 0/1/2 级别，含义不同，见 [§4.6.7](#-467-mqtt--fdbusbeta)）。各后端实际接受的参数见对应小节。

两种等价的构造方式：URL 字符串，或参数与查询项一一对应的 `XxxTransport` 对象（参数较多或需复用时更清晰）：

```cpp
vlink::DdsTransport transport("vehicle/speed", /*domain=*/1, /*depth=*/10);
vlink::Publisher<float> pub(transport);  // 等价于 "dds://vehicle/speed?domain=1&depth=10"
```

`?qos=` 的常用方式是引用预置 Profile（如 `?qos=sensor`）；自定义 QoS 经 `XxxTransport::register_qos("name", qos)` 注册后再在 URL 引用。Profile 选型与子策略语义见 [QoS 配置](05-qos.md)。

发布前可阻塞等待订阅者就绪，避免连接类后端（DDS/MQTT）的首条消息丢失；Client 侧对应 `wait_for_connected(timeout)` / `is_connected()`：

```cpp
vlink::Publisher<float> pub("dds://sensor/temperature");

if (pub.wait_for_subscribers(std::chrono::milliseconds(500))) {
    pub.publish(25.6f);
}

if (pub.has_subscribers()) {  // 非阻塞查询
    pub.publish(26.0f);
}
```

---

## 🔌 4.6 各后端接入要点

### 🧵 4.6.1 intra:// — 进程内通信

同一进程内各模块间通信，无内核通信与外部依赖。业务代码使用 `VLINK_INTRA_DATA_DECLARE(TargetType, WrapperName)` 声明专用容器后，`shared_ptr<IntraDataType>` 走共享对象直传（零序列化、仅传递引用计数指针，同时保留按需序列化操作符）；普通消息则仍序列化为 `Bytes` 并在订阅端反序列化。未绑定 `MessageLoop` 时，默认 `#queue` 由 intra pipeline 异步派发，`#direct` 在调用线程内同步执行回调；绑定后直接投递到目标 loop。

异步发布自有 `Bytes` 时，`pub.publish(std::move(bytes))` 可将缓冲区移交给队列。多个 loop 共享同一份载荷。传入左值或借用的字节视图时，队列在同步回调结束后保存快照，`publish()` 返回后即可复用源缓冲区。

```text
intra://<address>[?event=<name>&pipeline=<N>][#queue|#direct]
```

| 参数 | 位置 | 语义 |
| --- | --- | --- |
| `address` | `<host>/<path>` | 主题地址，必填 |
| `event` | `?event=` | 次级事件过滤名 |
| `pipeline` | `?pipeline=` | 队列模式下的工作线程标识，`0` 选默认线程 |
| 投递模式 | `#queue` / `#direct` | 默认 `queue`；`direct` 在发布线程内直接回调 |

```cpp
#include <vlink/vlink.h>

vlink::Publisher<int> pub("intra://sensor/value");
vlink::Subscriber<int> sub("intra://sensor/value");
sub.listen([](const int& v) { VLOG_I("recv: ", v); });
pub.publish(42);
```

#### 零拷贝对象直传：`VLINK_INTRA_DATA_DECLARE`

普通类型通过 `intra://` 发送时仍会经历一次序列化与反序列化；若要在进程内**完全绕开序列化与深拷贝**，请在**命名空间或全局作用域**（不可放在函数体内）使用 `VLINK_INTRA_DATA_DECLARE(target_type, declare_name)` 声明专用消息包装器：

- **`target_type`**：业务载荷类型，编译期经 `static_assert` 校验须受 `Serializer::is_supported` 支持（如 Protobuf、`Bytes`、`std::string`、`CameraFrame` 等）。
- **生成类型**：展开后得到继承 `vlink::IntraDataType` 的 `<declare_name>Type`（内含 `target_type value;` 成员及按需序列化所需的 `operator<<` / `operator>>`、`get_serialized_size()`、`get_serialized_type()`、`get_schema_type()`）与继承 `std::shared_ptr<declare_name##Type>` 的句柄 `<declare_name>`（提供 `<declare_name>::create()` 工厂）。

```cpp
// 在头文件或命名空间作用域声明（不可写在函数内部）
VLINK_INTRA_DATA_DECLARE(vlink::zerocopy::CameraFrame, CameraIntraFrame)

void run_intra_zerocopy(const vlink::zerocopy::CameraFrame& frame) {
    vlink::Publisher<CameraIntraFrame> pub("intra://camera/front");
    vlink::Subscriber<CameraIntraFrame> sub("intra://camera/front");
    sub.listen([](const CameraIntraFrame& msg) { process(msg->value); });

    auto data = CameraIntraFrame::create();
    data->value = frame;
    pub.publish(data);  // 仅传递 shared_ptr 引用，无序列化与 payload 拷贝
}
```

边界条件：未绑定 `MessageLoop` 时，`#direct` 回调在 `publish()` 的调用线程内执行，需避免在回调中重入或持锁等待；仅限同进程，跨进程无效。`VLINK_INTRA_DATA_DECLARE` 生成的类型仅可用于 `intra://`（在其他后端写入会打警告并返回 `false`，不接入消息加密且会触发 `Security*` 编译期 `static_assert`，也不被 `set_record_path()` / `VLINK_BAG_PATH` 直通捕获）；多订阅共享同一 `shared_ptr` 实例，发布后不应再原地修改 `->value`。

### 🗄️ 4.6.2 shm:// — 共享内存零拷贝

同机跨进程的零拷贝 IPC，适用于相机帧、点云等高频大负载传输。受底层限制，地址与事件字符串不超过 80 字符。

```text
shm://<address>[?event=<name>&domain=<N>&depth=<N>&history=<N>&wait=<ms>]
```

| 参数 | 位置 | 语义 |
| --- | --- | --- |
| `address` | `<host>/<path>` | 服务 / 主题名，必填，≤80 字符 |
| `event` | `?event=` | 次级事件名，≤80 字符 |
| `domain` | `?domain=` | 服务命名隔离域，默认 0，不切换 RouDi 实例 |
| `depth` | `?depth=` | 队列容量覆写，默认 0（用 Iceoryx 默认值） |
| `history` | `?history=` | 历史重放计数，默认 0；字段节点默认 1 |
| `wait` | `?wait=<ms>` | 阻塞等待超时，`>0` 启用，仅 Pub/Sub 有效 |

依赖 Iceoryx RouDi 守护进程，所有 `shm://` 业务进程须在其后启动。可外部预先启动 `iox-roudi`，或用 VLink 内置代理一体化拉起（提供 `-c` 配置路径即内嵌 RouDi，兼远程监控）：

```bash
vlink-proxy -c /etc/vlink/iox.toml          # -c <PATH> 拉起内嵌 RouDi（兼远程监控）
vlink-proxy -l 4                            # 按内置高内存策略拉起 RouDi，点云等重载使用
```

指定 `-c` 时以内存池 TOML 为准，`-l` 仅用于未指定自定义配置的内置策略。

> 代理允许同机不同 DDS 域各运行一个实例，但应共享一个 RouDi；完整参数与服务发现/监控见 [可观测性](12-observability.md) §12.12。

外部 RouDi 已运行时，业务代码**一般无需显式调用** `init_runtime()` 与 `deinit_runtime()`——首个 `shm://` 节点构造会自动以 `<app_name>_<pid>` 完成初始化，进程退出时自动清理。仅当需要**自定义固定注册名**，或需在销毁全部 SHM 节点并归还借出缓冲区后**显式等待发现任务结束、再先于静态析构停止同进程 RouDi**时，才按如下方式串行调用（注册名在连接同一 RouDi 的进程间须唯一，且 `deinit_runtime()` 须从发现回调以外的线程调用）：

```cpp
#include <vlink/vlink.h>
#include <vlink/transports/shm_transport.h>

int main() {
    vlink::ShmTransport::init_runtime("my_process");  // 可选：省略时首个 shm:// 节点会自动初始化

    {
        vlink::Publisher<float> pub("shm://sensor/temperature");
        pub.wait_for_subscribers();
        pub.publish(25.6f);
    }

    vlink::ShmTransport::deinit_runtime();            // 可选：省略时进程退出阶段自动清理
    return 0;
}
```

边界条件：`wait>0` 阻塞模式仅对 Publisher/Subscriber 有效，用于 RPC 或字段节点会导致构造失败。`ShmTransport` 另提供 `init_roudi()`（单进程内嵌 RouDi）、`auto_init_roudi()`（自动择优）、`has_roudi_running()` 等运行时入口；零拷贝容器见 [零拷贝](06-zerocopy.md)。

![共享内存零拷贝数据流](images/shm-zerocopy-flow.png)

RPC 与 Field 按 event 隔离原生服务；每个 Getter 使用独立接收端获取当前字段历史，字段至少保留一个历史值。普通 Publisher/Subscriber 仍复用同地址端点。该命名与旧版本不互通，同一 RouDi 下的进程需同批升级。`wait>0` 时，订阅者分布在多个 loop 上的样本要等所有 loop 完成回调后才释放发布端。

### 🆕 4.6.3 shm2:// — Iceoryx2 共享内存（Beta）

Iceoryx2 为下一代实现，进程自治管理共享内存，无需独立守护进程。URL 片段 `#<size>` 设置初始 payload 分配容量，默认 4 KiB，配置上限 32 MiB；底层采用动态 slice 与 BEST_FIT 分配，实际消息可以超过初始容量。

```text
shm2://<address>[?event=<name>&domain=<N>&depth=<N>&history=<N>&wait=<ms>][#<size>]
```

参数与 `shm://` 同义（`depth` 为槽池容量、`history` 为历史重放计数，字段节点默认 1）；`address` 与 `event` 同样受 80 字符限制。`size` 支持 `B`/`K`/`M`/`G` 后缀（不区分大小写），取值范围 `(0, 32MiB]`，如 `#1K`、`#1M`、`#8M`。

```cpp
#include <vlink/vlink.h>

vlink::Publisher<vlink::Bytes> pub("shm2://lidar/pointcloud#4M");
auto buf = vlink::Bytes::create(4 * 1024 * 1024);
pub.publish(buf);

vlink::Subscriber<vlink::Bytes> sub("shm2://lidar/pointcloud#4M");
sub.listen([](const vlink::Bytes& data) {
    process_pointcloud(data.data(), data.size());
});
```

边界条件：`shm2://` 与 `shm://` 互不兼容，两者节点无法互通。RPC 和 Field 按完整 event 隔离原生服务；所有服务名（含普通 Pub/Sub 的通知服务）与旧版本不互通，需同批升级；Field 的每个 Getter 使用独立接收端，以获得所属字段的历史值。普通 Publisher/Subscriber 仍复用同地址端点。`wait>0` 的完成计数按实际服务隔离，不跨 domain 消费，多 loop 订阅的样本在所有 loop 完成回调后才释放发布端。丢样统计按发布者区分序列号。

### 🛰️ 4.6.4 DDS 系列：dds:// / ddsc:// / ddsr://

三者共享同一套 DDS API，仅底层运行时与前缀不同，业务代码不变。均面向局域网多播发现，不提供 NAT 穿透：

| 前缀 | 底层运行时 | 定位 |
| --- | --- | --- |
| `dds://` | eProsima Fast-DDS | 默认主力跨机后端，支持扩展 QoS 与原生类型（`ddsf://` 是 `dds://` 的等价别名） |
| `ddsc://` | Eclipse CycloneDDS | Apache 协议开源生态 |
| `ddsr://` | RTI Connext DDS | 商业 DDS，需 RTI 许可证（Beta） |

以 `dds://` 为例，其余替换前缀即可：

```text
dds://<topic>[?domain=<N>&depth=<N>&qos=<name>]
```

| 参数 | 位置 | 语义 |
| --- | --- | --- |
| `topic` | `<host>/<path>` | DDS Topic 名，必填 |
| `domain` | `?domain=` | Domain ID，默认读环境变量 `VLINK_DDS_DOMAIN`，未设为 0 |
| `depth` | `?depth=` | History 深度覆写，默认 0（沿用 QoS 选定深度） |
| `qos` | `?qos=` | 命名 QoS Profile，与扩展 QoS 互斥 |

```cpp
#include <vlink/vlink.h>

vlink::Publisher<std::string> pub("dds://system/log?qos=event");
pub.publish("System started");

vlink::Subscriber<std::string> sub("dds://system/log?qos=event");
sub.listen([](const std::string& msg) { VLOG_I("recv: ", msg); });
```

边界条件：URL 中显式 `domain=` 优先于环境变量；不同 Domain 的节点互不发现。方法模型的响应 Topic 自动派生（在 Topic 名后追加 `___resp` 后缀），无需手动注册。`dds://`、`ddsr://` 另支持 `?part=`/`?topic=`/`?pub=`/`?sub=`/`?writer=`/`?reader=` 形式的逐实体扩展 QoS（即 `DdsTransport` 的 `qos_ext` 构造重载，与 `?qos=` 互斥）；CDR 原生类型注册的模板入口 `register_topic<T>()` / `register_url<T>()` 仅 `dds://` 提供；XML Profile 加载 `load_global_qos_file()` 与发现快照 `get_discovered_topics()` 仅由 `dds://` 提供；`ddsc://` 最精简，仅支持命名 Profile（`?qos=`），无 `qos_ext`、无 XML 加载、无发现接口。QoS 设置入口见 [QoS 配置](05-qos.md)，环境变量见 [集成](13-integration.md)。

### 🌐 4.6.5 zenoh:// — Zenoh 协议（Beta）

面向云-边-端统一数据管理的协议，支持 P2P 与经 `zenohd` 路由两种部署，适用于跨多网络域（WiFi/5G/以太网）的物联网与云边协同。

```text
zenoh://<address>[?event=<name>&domain=<N>&qos=<name>&depth=<N>&shm=<bool>][#<hint>]
```

| 参数 | 位置 | 语义 |
| --- | --- | --- |
| `address` | `<host>/<path>` | VLink 基础 Key Expression，支持通配符如 `vehicle/*` |
| `event` | `?event=` | 事件标识；与 `domain` 一起进入内部派生 Key Expression |
| `domain` | `?domain=` | 会话 / 域标识 |
| `qos` | `?qos=` | 命名 QoS Profile；只消费 Zenoh 可映射子集 |
| `depth` | `?depth=` | zenoh-c 链路 TX 队列深度，正值限制到 1–16；0 沿用 profile；pico 无对应配置 |
| `shm` | `?shm=` | 启用共享内存借用，`1`/`true` 开启，需带 unstable SHM 的 zenoh-c |
| `fragment` | `#<hint>` | 传输提示，如 `tcp` / `udp` / `unix` / `tcp/host:port` |

```cpp
#include <vlink/vlink.h>

vlink::Publisher<std::string> pub("zenoh://vehicle/123/telemetry?qos=event");
pub.publish("{\"speed\": 80.5}");

vlink::Subscriber<std::string> sub("zenoh://vehicle/123/telemetry?qos=event");
sub.listen([](const std::string& data) { VLOG_I("recv: ", data); });
```

边界条件：VLink 会把 `address`、`domain`、`event` 编码到带 `@vlink/v1` 版本段的内部 Key Expression，并在 attachment 中携带 VLink header；因此原生 Zenoh 应用不能只向原始 `address` 发布便直接互通。该后端覆盖六种 VLink 通信原语所需的 publish/subscribe、query/queryable、liveliness 与 matching，不把 Zenoh 的通用 storage、delete、scouting 或 admin-space 另行暴露为 VLink API。P2P/`zenohd` 部署与配置优先级见 [集成](13-integration.md)，QoS 精确映射见 [QoS 配置](05-qos.md)。`?shm=1` 借用语义见 [零拷贝](06-zerocopy.md)；SHM 另有 `?shm_mode=<lazy|init>`、`?shm_size=`、`?shm_threshold=`、`?shm_loan_threshold=`、`?shm_blocking=` 等细调键。

嵌入式可选择 zenoh-pico。构建时须启用以下特性：

- multi-thread、publication、subscription；
- query、queryable；
- local subscriber、local queryable；
- liveliness、interest、matching。

两个 local 特性用于维持 VLink 复用 session 时的同进程语义。P2P 模式下的远端匹配检测由 liveliness 补齐，不要求开启 multicast declarations。

pico 路径不支持 Zenoh SHM、JSON5 配置文件和 unstable locality 过滤。TLS 仅在 zenoh-pico 以 `Z_FEATURE_LINK_TLS=1` 构建时生效。pico 的 `#tcp`/`#tls` 需显式配置连接端点或 `zenoh.listen`；监听端口必须非零，不自动分配或占用默认端口。zenoh-c 的 SHM/locality 同样取决于对应编译特性。

### 🚗 4.6.6 someip:// / osomeip:// / vsomeip:// — SOME/IP 车载以太网（Beta）

AUTOSAR 标准车载以太网协议，用于 ECU 间通信与 V2X。VLink 提供两套 SOME/IP 传输后端：

- `someip://` / `osomeip://`（OpenSOMEIP）：默认后端，由 `vlink::someip`（`SomeipTransport`）提供；内置 UDP/TCP、SOME/IP-SD 与 E2E，无需外部守护进程。
- `vsomeip://`（vsomeip）：兼容既有 vsomeip3 部署，由 `vlink::vsomeip`（`VSomeipTransport`）提供。
- 可通过环境变量 `VLINK_SOMEIP_BIND=someip|osomeip|vsomeip` 在运行时重绑 `someip://` / `osomeip://` / `vsomeip://`。

OpenSOMEIP（默认集成 v0.2.2 + VLink 补丁）在关闭 E2E 时，默认 `UDP-TP` 与 `#tcp` 的单条业务载荷上限为 16 MiB（`16 * 1024 * 1024` 字节；UDP 大包同时受系统 `net.core.rmem_max` 接收缓冲区限制，大载荷建议优先选用 `#tcp`）。开启 E2E 时，`#tcp` 单条上限按 12 字节 E2E 头与 `offset_bits` 对应前缀字节扣除（默认 `offset_bits=64` 时为 `16 MiB - 12` 字节）；而默认 `UDP + E2E` 不启用 TP 分片，仅走单报上限 `1,416` 字节（默认配置扣除 16 字节 SOME/IP 头与 12 字节 E2E 头后，实际业务载荷上限为 **`1,388` 字节**）。

URL 末尾可加 `#tcp` 或 `#udp` 选择协议。端点由数字 ID 标识，也可在 OpenSOMEIP 的 JSON 配置（`VLINK_SOMEIP_CFG` / `load_global_config_file()`）`"mappings"` 结构化数组或两后端共用的 `VLINK_SOMEIP_REMAP` 文件中将 `someip://hal/imu`、`vsomeip://hal/imu` 等命名 URL 映射到对应 ID（见[映射格式](13-integration.md#13253-someip--osomeip--vsomeip)）。

```text
# 推荐三段式写法（由节点类型自动决定 method / event / field）：
someip://<service>/<instance>/<id>[?groups=<g1|g2>][#tcp|#udp]   # 或 osomeip:// / vsomeip://

# 亦兼容显式查询参数写法（对接 ARXML / 既有配置时可显式指定 groups）：
someip://<service>/<instance>?method=<id>
someip://<service>/<instance>?groups=<g1|g2>&event=<id>[&field=1]
```

| 参数 | 位置 | 语义 |
| --- | --- | --- |
| `service` | `<host>` | Service ID，16 位非零，十进制或 `0x` |
| `instance` | `<path>` 第 1 段 | Instance ID，16 位非零 |
| `id` | `<path>` 第 2 段（推荐） | 16 位接口 ID，统一存入 `SomeipTransport::method` / `VSomeipTransport::method`：`Server`/`Client` 作为 Method ID（建议 `0x0000–0x7FFF`）；`Publisher`/`Subscriber` 作为 Event ID（建议 `0x8000–0xFFFE`）；`Setter`/`Getter` 作为 Event ID 并自动置 `field=true` |
| `groups` | `?groups=g1\|g2` | 可选 Event Group 集合，`\|` 分隔；省略时默认以 `method` 独立成组（`{method}`），对接外部 ECU/ARXML 时显式指定 |
| `method` / `event` / `field` | `?method=` / `?event=` / `?field=` | 兼容显式查询参数：`?method=`（RPC）或 `?event=`（Event/Field）与路径 `<id>` 同时提供且值不一致时解析失败；`?field=0\|1` 控制字段标记 |

```cpp
#include <vlink/vlink.h>

vlink::Publisher<float> pub("someip://0x1234/0x5678/0x8010");
pub.publish(80.5f);

vlink::Subscriber<float> sub("someip://0x1234/0x5678/0x8010");
sub.listen([](const float& v) { VLOG_I("recv: ", v); });

// 对接指定 Eventgroup 时追加 ?groups=；Setter/Getter 无需再手写 &field=1
vlink::Setter<int> gear("someip://0x1234/0x5678/0x8020?groups=0x1");
```

边界条件：`SomeipTransport` 与 `VSomeipTransport` 统一以 `method` 成员承载 Method ID 与 Event ID（无独立 `event` 成员）；三段式写法下，`Setter`/`Getter` 默认自动启用 `field=true`（显式传 `field=0` 会拒绝初始化），Event/Field 省略 `?groups=` 时默认使用 `{method}`（若 `method=0xFFFF` 则回退 `1`）；仍完全兼容旧 `?method=` / `?groups=&event=&field=1` 写法。`someip://` / `osomeip://` 可通过 `SomeipTransport::load_global_config_file()`、`VLINK_SOMEIP_CFG` 或节点属性 `someip.cfg`（等价 `osomeip.cfg`）加载 JSON 配置（含 `"mappings"` 映射数组及其逐服务参数与 `services[]`，示例见 `src/transports/someip/etc/someip_config.json` 与 `src/transports/someip/etc/someip_mappings_config.json`，完整字段与 `vsomeip.json` 兼容说明见 [集成与配置 §13.25.3](13-integration.md#13253-someip--osomeip--vsomeip)）；`vsomeip://` 通过 `VSomeipTransport::load_global_config_file()` 或 `VLINK_VSOMEIP_CFG` / `VSOMEIP_CONFIGURATION` 加载原生 vsomeip 配置（示例见 `src/transports/vsomeip/etc/vsomeip_config.json`）。启用标准 SOME/IP-SD（`someip.sd.enabled=true`）后，`someip://` 与 `vsomeip://` 可跨节点实现 RPC、Event 与 Field 全向互通。

### 📦 4.6.7 mqtt:// / fdbus://（Beta）

**mqtt://** — 面向物联网的轻量发布/订阅，适用于带宽受限、网络不稳定场景，依赖外部 MQTT Broker（Mosquitto、EMQX 等）。`?event=` 设置次级事件名；`?domain=` 设置隔离域，默认读取全局 `mqtt.domain` / `VLINK_MQTT_DOMAIN`（未设置时为 `0`）；`?qos=` 为 MQTT 自身的 0/1/2 级别，默认读取全局 `mqtt.qos` / `VLINK_MQTT_QOS`（未设置时为 `1`）；`#` 片段支持覆盖 Broker 地址（如 `#tcp://ip:1883` 或裸 `#ip:1883`）及附加 `#raw` 关闭默认 32 字节 `MqttHeader`（如 `mqtt://sensor/data#raw` 或 `mqtt://sensor/data#tcp://ip:1883#raw`，用于与第三方标准 MQTT 客户端直接收发裸载荷；`Publisher`/`Subscriber`/`Setter`/`Getter` 生效，`#raw` 下保持原主题不追加 `_<domain>` 后缀，并忽略 `?event=` 过滤与延迟/丢包统计）。普通模式在 `MqttHeader.channel` 高 32 位携带有效域 ID，低 32 位保留事件哈希。域 0 的报文保持不变。旧版非零域报文没有域标识，混部时仍可能被域 0 通配订阅误收。升级时先停旧发布端，清除受影响的保留消息，同步升级非零域收发端后再恢复发布。普通模式不支持非零 `domain` 搭配末级通配符 `+`/`#`；多级通配符 `#` 与 URL `#fragment` 冲突，需直接构造 `MqttTransport("sensors/#", ...)`。接收回调内可通过 `MqttTransport::current_message_info()` 读取当前报文的实际命中 `topic`（含通配符匹配结果）、`qos`、`retained` 与 `dup` 元数据（仅回调期间有效）。完整的环境变量、`MqttTransport::set_global_property()` 与节点级 `mqtt.*` 属性（认证、`client_id`、会话参数、断线指数退避重连、保留消息、遗嘱消息 LWT 与 TLS）见 [集成与配置 §13.25.2](13-integration.md#13252-mqtt)。

```cpp
vlink::Publisher<std::string> pub("mqtt://sensor/data");
pub.publish("{\"temp\": 25.6}");

vlink::Subscriber<std::string> sub("mqtt://sensor/data");
sub.listen([](const std::string& msg) { VLOG_I("recv: ", msg); });
```

**fdbus://** — 同机轻量 IPC，语义类 D-Bus，在 QNX 上稳定支持，也可用于 Android 和 Linux。`?event=` 设置次级事件名；`#svc`（经名称服务发现，默认）或 `#ipc`（直接 P2P）选择模式；`svc` 模式需系统中运行 fdbus 名称服务进程 `name_server`。

```cpp
vlink::Publisher<std::string> pub("fdbus://my_service");
pub.publish("hello from fdbus");

vlink::Subscriber<std::string> sub("fdbus://my_service");
sub.listen([](const std::string& msg) { VLOG_I("recv: ", msg); });
```

---

## 🔀 4.7 后端混合、桥接与重映射

### 🧩 4.7.1 混合与桥接

URL 契约不限制单进程内同时使用多个后端。两种典型组合：

**进程内加速 + 跨机分发**：本地以 `intra://` 做低开销分发，同时以 `dds://` 发往远端；只有 `shared_ptr<IntraDataType>` 专用路径直接共享对象，普通消息仍经 Bytes 编解码。

```cpp
vlink::Publisher<SensorData> intra_pub("intra://sensor/raw");
vlink::Publisher<SensorData> dds_pub("dds://sensor/raw");

SensorData data = read_sensor();
intra_pub.publish(data);
dds_pub.publish(data);
```

**协议桥接**：订阅一个后端、转发至另一后端，打通不同网络段（如将同机共享内存相机帧转发到远端 DDS）。

```cpp
vlink::Subscriber<vlink::Bytes> shm_sub("shm://camera/frame");
vlink::Publisher<vlink::Bytes>  dds_pub("dds://remote/camera/frame");

shm_sub.listen([&dds_pub](const vlink::Bytes& frame) {
    dds_pub.publish(frame);
});
```

### 🔧 4.7.2 全局初始化

多数后端无需手动初始化：节点构造即可用，析构自动清理。少数后端在创建节点前需一次全局初始化：

| 后端 | 初始化 | 清理 |
| --- | --- | --- |
| `intra://` | 无需 | 无需 |
| `shm://` | 守护进程须先运行；可选 `ShmTransport::init_runtime("name")`（省略时随首个节点自动初始化） | 进程退出自动（可选 `ShmTransport::deinit_runtime()`） |
| `shm2://` | 无需（进程自治） | 无需 |
| `dds://` | 可选 `DdsTransport::register_qos()` / `load_global_qos_file()` | 节点析构自动 |
| `ddsc://` | 可选 `DdscTransport::register_qos()` | 节点析构自动 |
| `zenoh://` | 可选 `ZenohTransport::register_qos()` | 节点析构自动 |
| `someip://` / `osomeip://` | 可选 `SomeipTransport::load_global_config_file()` 或节点 `someip.cfg` 属性 | 节点析构自动 |
| `vsomeip://` | 推荐 `VSomeipTransport::load_global_config_file()` | 节点析构自动 |
| `mqtt://` | 无需（依赖外部 Broker） | 节点析构注销端点，连接池随进程退出自动清理 |
| `fdbus://` | 无需（依赖系统级名称服务） | 节点析构自动 |

进程启动时可调用 `vlink::Url::global_init(...)` 预初始化指定的已链接后端；它不控制传输插件发现。插件管理器优先读取 `VLINK_TRANSPORT_PLUGINS`，未设置或为空时读取旧变量 `VLINK_URL_PLUGINS`。最终值选择一种互斥模式：等于 `auto`（大小写不敏感）时，允许未链接的已知后端在对应 URL 首次使用时按固定名称 `vlink-<transport>` 加载；为空或等于 `none`（大小写不敏感）时关闭插件加载；其他非空值仍按逗号或空格分隔的显式预加载列表解析，并在首次 URL 初始化时加载其中列出的已知后端。`auto` / `none` 必须是完整值，不能与后端列表混写。该设置在进程级插件管理器首次初始化时读取一次，此后修改无效。已链接后端始终优先，未知 transport / 自定义 URL scheme 不会通过该机制加载；插件机制只适用于共享库，不会加载静态归档（Unix `.a` / Windows 静态 `.lib`），共享库搜索路径可用 `VLINK_PLUGIN_DIR` 配置。分包安装时，运行时组件已包含这些可加载名称，无需开发组件。

```bash
# 显式预加载固定列表
export VLINK_TRANSPORT_PLUGINS="zenoh,ddsc"

# 或改用按需加载模式（不能与上面的列表同时生效）
# export VLINK_TRANSPORT_PLUGINS=auto

# 或显式关闭插件加载
# export VLINK_TRANSPORT_PLUGINS=none
```

### 🔁 4.7.3 URL 重映射

环境变量 `VLINK_URL_REMAP` 指向一个 JSON 文件，可在不改代码的前提下把指定 URL 映射到完整目标 URL。键可为源 URL 或其子串，仅用于选择规则；命中后返回完整的 value，并不会在原 URL 中执行字符串替换。规则按声明顺序匹配，首个命中生效，因此若要切换多个 topic，须为每个 topic 配置完整目标 URL。

```json
{
    "dds://sensor/imu": "shm://sensor/imu",
    "intra://camera/front": "zenoh://camera/front"
}
```

```bash
export VLINK_URL_REMAP="/etc/vlink/remap.json"
```

亦可在代码中使用 `UrlRemap`：

```cpp
#include <vlink/extension/url_remap.h>

vlink::UrlRemap remap;
remap.load("/etc/vlink/remap.json");
std::string actual = remap.convert("dds://sensor/imu");  // -> "shm://sensor/imu"
```

边界条件：`VLINK_URL_REMAP` 的值是文件路径而非映射规则本身；VLink 首次创建 `Url` 时自动加载并对后续 URL 转换。详见 [集成](13-integration.md)。

---

## 📚 相关文档

| 主题 | 文档 |
| --- | --- |
| 概述与设计立场 | [概述](00-overview.md) |
| 构建开关与端到端验证 | [快速开始](01-started.md) |
| 通信模型与各原语接口 | [通信模型](02-communication.md) |
| 消息序列化与后端配合 | [消息序列化](03-serialization.md) |
| `?qos=` 参数、profile 选型与可靠性约束 | [QoS 配置](05-qos.md) |
| 零拷贝容器与共享内存借用 | [零拷贝](06-zerocopy.md) |
| 消息级加密与后端兼容性 | [安全加密](07-security.md) |
| 共享内存守护进程、监控代理与服务发现 | [可观测性](12-observability.md) |
| 环境变量、URL 重映射与扩展 | [集成](13-integration.md) |
