# 🔒 QoS 配置教程

本目录讲解 vlink QoS（Quality of Service）系统：自定义 `vlink::Qos` 策略、注册命名 profile、在 URL 中按名引用。QoS 主要在 DDS 家族后端（`dds://` / `ddsc://` / `ddsr://`）与 `zenoh://` 上生效；`intra://`、`shm://`、`someip://`、`mqtt://`、`fdbus://` 等后端忽略 vlink Qos，它们各自具备独立的可靠性机制。

## 📂 子示例索引

| 示例 | 主题 | 关键 API |
|------|------|---------|
| `qos_basics/` | Qos 结构、`DdsTransport::register_qos`、URL `?qos=name` 引用 | `vlink::Qos`、`DdsTransport::register_qos` |

> `History` / `depth` 对内存占用与晚加入语义的影响（含 `Qos::resource_limits`、URL `?depth=`），以及内置 `QosProfile::*` 预设，均整合进顶层 `doc/05-qos.md`，本目录不再单列子示例。

## 🧩 概念模型

`vlink::Qos` 聚合若干正交子策略，按机制划分如下：

| 子策略 | 取值 | 语义 |
|--------|------|------|
| `reliability` | `kBestEffort` / `kReliable` | 是否对丢失样本重传 |
| `history` | `kKeepLast(depth)` / `kKeepAll` | 缓存最近 depth 条或全部 |
| `durability` | `kVolatile` / `kTransientLocal` | 是否向晚加入订阅者补送历史样本 |
| `publish_mode` | `kSync` / `kASync` | 发布是否阻塞至样本下发 |
| `deadline` / `lifespan` / `resource_limits` | 时长 / 容量上限 | 时序约束与内存上限 |

默认构造的 `Qos` 为 `valid=false`，注册时被忽略；须先置 `valid=true` 方才生效。

所有内置 `QosProfile::*` 均默认构造 Liveliness、Deadline 与 Lifespan，使三者的时长字段都为 `-1`。自定义有限 Lifespan 依赖通信主机之间可靠的时钟同步，否则接收端可能提前丢弃样本。

## 🧭 常见组合

| 组合 | 用途 |
|------|------|
| `BestEffort + KeepLast(浅) + Volatile + ASync` | 传感器高频流（吞吐优先，可丢帧） |
| `Reliable + KeepLast(5) + Volatile + Sync` | 离散控制事件 |
| `Reliable + KeepLast(1) + TransientLocal + Sync` | 字段状态同步 |
| `Reliable + KeepAll + Volatile + Sync` | RPC 调用 |
| `Reliable + KeepAll + TransientLocal + Sync` | 启用重传的报警，并补送晚加入者 |

## 🚦 网络优先级

```cpp
vlink::Subscriber<int> sub("ddsc://vehicle/speed", vlink::InitType::kWithoutInit);
if (sub.set_network_priority(6) && sub.init()) {
  sub.listen([](const int& speed) { std::cout << speed << std::endl; });
}
```

Cyclone DDS 的 Raw Ethernet 单播数据按订阅端公布的地址打标。下例在原生 XML 的 `Domain` 内将分区 `6` 映射到 VLAN 100、PCP 6。两端分别填写本机接口和 MAC，等级 0 可同样配置为 `0.*` 和 `.100.0`。

```xml
<General>
  <Transport>raweth</Transport>
  <Interfaces><NetworkInterface name="eth0"/></Interfaces>
</General>
<Partitioning>
  <NetworkPartitions>
    <NetworkPartition Name="high" Address="raweth/02:11:22:33:44:01.100.6"/>
  </NetworkPartitions>
  <PartitionMappings>
    <PartitionMapping DCPSPartitionTopic="6.*" NetworkPartition="high"/>
  </PartitionMappings>
</Partitioning>
```

`dds://` 在发送端设置等级，写入 Fast DDS 的 DataWriter QoS。Fast DDS 2.10 不按此值设置报文标记。

`ddsr://` 由 RTI 原生传输配置控制映射。例如将 UDPv4 的 `transport_priority_mask` 设为 7，`transport_priority_mapping_low` 和 `transport_priority_mapping_high` 分别设为 0 和 224，等级 6 对应 DSCP 48。默认掩码 0 不打标。

`zenoh://` 在发布端设置等级。zenoh-c 两端启用多链路和 QoS，关闭 lowlatency，接收端监听 `tcp/192.0.2.20:7447`，发送端配置如下。等级 6 和 0 分别使用 DSCP 46 和 0。链路缺失时 Zenoh 可能回退到其他链路。

```json
{
  "mode": "peer",
  "transport": { "unicast": { "max_links": 2, "qos": { "enabled": true } } },
  "connect": {
    "endpoints": [
      "tcp/192.0.2.20:7447?prio=0-2;rel=1#dscp=0xb8",
      "tcp/192.0.2.20:7447?prio=3-7;rel=1#dscp=0x00"
    ]
  }
}
```

## 🖼️ 配图

![QoS 配置数据流](qos_basics/images/qos-basic-config.png)

## 🔗 共同前置

- `../url_guide/url_basics/` —— URL 结构，特别是 query 参数中 `?qos=...` / `?depth=...` 的语法。
- `../communication/` —— 三种通信模型的基本用法，QoS 是这些原语的可调参数。

## 📚 参考

- 顶层 `doc/05-qos.md` —— QoS 完整规范，含 vlink Qos 字段与 DDS QoS 的对应关系，及内置 `QosProfile::*` 预设
- 顶层 `doc/13-integration.md` —— `VLINK_QOS_CONFIG` 等环境变量
- `include/vlink/extension/qos.h` —— `Qos` 结构定义
- `include/vlink/extension/qos_profile.h` —— 内置预设
- `include/vlink/transports/dds_transport.h` / `ddsc_transport.h` / `zenoh_transport.h` —— 各后端注册接口
