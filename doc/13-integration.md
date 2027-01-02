# 🪛 13. 集成与扩展

本章覆盖 VLink 在语言、框架、部署三处边界的对外接口。三者均在不改动业务通信代码的前提下把 VLink 接入更大的系统，并保持 URL 通信契约（见 [概述](00-overview.md)）的不变量：通信端点是 URL，承载是字节，行为可由配置外置。它们按"开发期编码 → 链接期装配 → 运行期注入"的时间顺序级联，构成从源码到现场的完整集成面。

| 集成面 | 章节 | 边界 | 作用 |
| --- | --- | --- | --- |
| **C API** | 13.1–13.8 | 语言 | 以稳定 C ABI 投影六原语数据面，使 C / Python / Go / Rust 等无法实例化 C++ 模板的语言接入 VLink |
| **扩展开发** | 13.9–13.17 | 框架 | 以稳定接口与插件机制开放扩展点：URL 重映射、动态类型、功能组件、子系统后端替换 |
| **环境变量** | 13.18–13.27 | 部署 | 通常提供全局缺省兜底；remap/bind 等部署变量可显式覆盖源码 URL |

![C API 封装架构](images/c-api-wrapper.png)

---

## 🌐 C API：多语言集成

VLink C API 以稳定的 C ABI 暴露六个通信原语的数据面，适用于跨语言互操作。C 源文件可由 C 编译器编译，底层实现依赖 C++ 运行库。静态链接时，CMake 项目需启用 `CXX` 语言。URL 语义、通信模型和传输后端与 C++ API 一致。

### 🧩 13.1 设计模型

C ABI 无法承载 C++ 模板与异常，因此 C API 对核心能力做了四点收敛。理解这四点即可解释后续全部接口的形态与约束。

| 机制 | 规则 | 工程含义 |
| --- | --- | --- |
| 统一载荷 | 所有消息以 `data + size` 字节缓冲区进出，对应 C++ 侧的 `vlink::Bytes` | 序列化/反序列化由调用方负责；C API 不感知消息结构 |
| 句柄模式 | 每个原语对应一个不透明句柄结构体，`create` 分配、`destroy` 释放，成对调用 | 句柄即资源所有权凭证；`native_handle` 外的字段为内部保留，禁止读写 |
| 统一返回码 | 所有报错函数返回 `vlink_ret_t`，仅 `0`（`VLINK_RET_NO_ERROR`）为成功 | 异常被转换为返回码；调用方必须逐次检查符号常量，不可把所有非负值视作成功 |
| 序列化声明 | 创建接口接收 `vlink_schema_info_t`，声明字节如何被解读 | 供发现、代理、录制、可视化识别话题类型；不参与编解码本身 |

**覆盖范围。** C API 覆盖六原语数据面（创建/销毁、发布/订阅、请求/响应、读写字段），并扩展支持消息级安全加密与传输层 TLS。它不覆盖 QoS、Bag 录制与服务发现，这些能力仍需 C++ API。`url` 参数格式（`<scheme>://<topic>`）与切换后端的语义同 C++：模型语义见 [通信模型](02-communication.md)，后端清单见 [传输后端与 URL](04-transport.md)。

![跨平台支持](images/cross-platform-support.png)

### 🚀 13.2 快速开始

#### 13.2.1 构建集成

C API 由构建开关 `ENABLE_C_API` 控制，编译为独立库，导出链接别名 `vlink::c_api`：

```cmake
find_package(vlink REQUIRED COMPONENTS c_api)
target_link_libraries(my_c_app PRIVATE vlink::c_api)
```

头文件为纯 C 头（`extern "C"` 保护，C 与 C++ 均可包含）：

```c
#include <vlink/external/c_api.h>
```

#### 13.2.2 最小 Publisher 与 Subscriber

```c
#include <vlink/external/c_api.h>
#include <stdio.h>
#include <string.h>

static void on_message(const uint8_t* data, const size_t size, void* user_data) {
    (void)user_data;
    printf("recv: %.*s\n", (int)size, (const char*)data);
}

int main(void) {
    vlink_schema_info_t schema = {.ser = "bytes", .schema = VLINK_SCHEMA_RAW};

    vlink_subscriber_handle_t sub;
    vlink_create_subscriber("dds://example/hello", &schema, &sub, on_message, NULL);

    vlink_publisher_handle_t pub;
    vlink_create_publisher("dds://example/hello", &schema, &pub);

    vlink_wait_for_subscribers(pub, 5000);

    const char* msg = "hello vlink";
    vlink_publish(pub, (const uint8_t*)msg, strlen(msg));

    vlink_destroy_publisher(&pub);
    vlink_destroy_subscriber(&sub);
    return 0;
}
```

回调中的 `data` 仅在回调执行期间有效，需外带时必须在回调内拷贝。可运行示例见 `examples/c_api/c_pubsub`（演示 Event 模型的发布/订阅全流程）；RPC、Field、安全等其余原语的用法参照本章接口说明与 13.5–13.6，整体说明见 [快速开始](01-started.md)。

### 📦 13.3 核心类型

#### 13.3.1 返回码 `vlink_ret_t`

返回码将 C++ 侧的异常与状态转换为整数；调用方据其区分"可重试的状态"与"编程错误"。

| 返回码 | 值 | 含义与处理 |
| --- | --- | --- |
| `VLINK_RET_NO_ERROR` | 0 | 成功 |
| `VLINK_RET_UNEXPECTED_ERROR` | 1 | 条件尚未满足（如暂无订阅者）；稍后重试 |
| `VLINK_RET_INVALID_ERROR` | 2 | 空指针、参数非法或句柄无效；属调用方编程错误 |
| `VLINK_RET_MEMORY_ERROR` | 3 | 分配失败或输出缓冲区容量不足（见 `vlink_get`） |
| `VLINK_RET_RUNTIME_ERROR` | 4 | 运行期状态错误或同步调用中的非分配异常 |
| `VLINK_RET_TRANSFER_ERROR` | 5 | 收发失败（无对端、加解密失败）；待对端就绪后重试 |
| `VLINK_RET_UNKNOWN_ERROR` | -1 | 未分类内部错误；记录并上报 |

#### 13.3.2 句柄类型

六种句柄一一对应六个原语，均为不透明 POD 结构体。调用方仅通过 `create` / `destroy` 管理其生命周期，不得读写结构体内部字段。

| 句柄类型 | 对应原语 | 通信模型 |
| --- | --- | --- |
| `vlink_publisher_handle_t` | Publisher | Event 发布 |
| `vlink_subscriber_handle_t` | Subscriber | Event 订阅 |
| `vlink_server_handle_t` | Server | Method 服务端 |
| `vlink_client_handle_t` | Client | Method 客户端 |
| `vlink_setter_handle_t` | Setter | Field 写入 |
| `vlink_getter_handle_t` | Getter | Field 读取 |

#### 13.3.3 回调类型

回调执行上下文随后端与模式而异：intra `#direct` 可在发起 publish/invoke/set 的调用线程同步触发，其他模式通常由后端 delivery context 触发；注册检测回调时若状态已满足也可能同步触发。`data` 指针仅在回调期内有效。回调体应短小、非阻塞，并避免在其中调用可能形成重入或等待环的 VLink API（见 13.8.1）。

| 回调类型 | 签名 | 触发时机 |
| --- | --- | --- |
| `vlink_connect_callback_t` | `void (*)(bool is_connected, void* user_data)` | Publisher / Client 连接状态变化 |
| `vlink_msg_callback_t` | `void (*)(const uint8_t* data, size_t size, void* user_data)` | Subscriber 收到消息 / Getter 推送更新 |
| `vlink_req_callback_t` | `void (*)(const uint8_t* data, size_t size, void* user_data)` | Server 收到请求 |
| `vlink_resp_callback_t` | `void (*)(const uint8_t* data, size_t size, void* user_data)` | Client 收到响应 |

#### 13.3.4 序列化声明 `vlink_schema_info_t`

`vlink_schema_info_t` 在创建节点时声明该话题字节的序列化语义，供发现、代理、录制与可视化识别类型；它不参与编解码本身。

```c
typedef enum {
    VLINK_SCHEMA_UNKNOWN     = 0,
    VLINK_SCHEMA_RAW         = 1,
    VLINK_SCHEMA_ZEROCOPY    = 2,
    VLINK_SCHEMA_PROTOBUF    = 3,
    VLINK_SCHEMA_FLATBUFFERS = 4,
    VLINK_SCHEMA_CDR         = 5,
} vlink_schema_t;

typedef struct {
    const char*    ser;     /* 类型名 / 序列化标识，如 "demo.proto.PointCloud" */
    vlink_schema_t schema;  /* 粗粒度 schema 家族 */
} vlink_schema_info_t;
```

约束：

- `ser` 与 `schema` 须同时提供或同时省略；只填一侧返回 `VLINK_RET_INVALID_ERROR`。
- `schema_info == NULL`，或 `ser` 为空且 `schema == VLINK_SCHEMA_UNKNOWN`，等价于不显式声明。
- 始终引用枚举名而非裸整数。

序列化类型族与编解码机制见 [消息序列化](03-serialization.md)。

### 📇 13.4 高频接口概览

下列接口覆盖三种通信模型的数据面，是绝大多数集成所需的全部入口。带安全/TLS 的变体见 13.6。

#### 13.4.1 Event（Publisher / Subscriber）

| 函数 | 语义 |
| --- | --- |
| `vlink_create_publisher(url, schema, handle)` | 创建并初始化 Publisher |
| `vlink_destroy_publisher(handle)` | 销毁并释放资源 |
| `vlink_publish(handle, data, size)` | 发布消息；无订阅者返回 `TRANSFER_ERROR` |
| `vlink_publish_by_force(handle, data, size)` | 跳过订阅者在线检查并提交传输；迟到可见性仍取决于后端 durability/QoS |
| `vlink_wait_for_subscribers(handle, timeout_ms)` | 阻塞至有订阅者或超时 |
| `vlink_has_subscribers(handle)` | 非阻塞查询是否有订阅者 |
| `vlink_detect_subscribers(handle, cb, user_data)` | 注册连接状态变化回调 |
| `vlink_create_subscriber(url, schema, handle, msg_cb, user_data)` | 创建 Subscriber 并注册收消息回调；`msg_cb` 不可为 `NULL` |
| `vlink_destroy_subscriber(handle)` | 销毁并释放资源 |

#### 13.4.2 Method（Server / Client）

| 函数 | 语义 |
| --- | --- |
| `vlink_create_server(url, schema, handle, req_cb, user_data)` | 创建 Server 并注册请求回调 |
| `vlink_destroy_server(handle)` | 销毁并释放资源，含请求/响应协调状态 |
| `vlink_reply(handle, data, size)` | 在请求回调内提供响应；回调外调用返回 `RUNTIME_ERROR` |
| `vlink_create_client(url, schema, handle)` | 创建 Client |
| `vlink_destroy_client(handle)` | 销毁并释放资源 |
| `vlink_invoke(handle, data, size, resp_cb, user_data)` | 发请求并注册响应回调；不需响应时 `resp_cb` 传 `NULL` |
| `vlink_wait_for_server(handle, timeout_ms)` | 阻塞至 Server 可用或超时 |
| `vlink_has_server(handle)` | 非阻塞查询是否已连接 Server |
| `vlink_detect_server(handle, cb, user_data)` | 注册连接状态变化回调 |

#### 13.4.3 Field（Setter / Getter）

| 函数 | 语义 |
| --- | --- |
| `vlink_create_setter(url, schema, handle)` | 创建 Setter |
| `vlink_destroy_setter(handle)` | 销毁并释放资源 |
| `vlink_set(handle, data, size)` | 写入最新字段值并广播 |
| `vlink_create_getter(url, schema, handle, msg_cb, user_data)` | 创建 Getter；`msg_cb` 为 `NULL` 走轮询、非 `NULL` 走推送。初始化或注册监听失败返回 `VLINK_RET_TRANSFER_ERROR` |
| `vlink_destroy_getter(handle)` | 销毁并释放资源 |
| `vlink_get(handle, data, size)` | 轮询读取最新值至调用方缓冲区 |

### 🔧 13.5 关键用法与边界条件

#### 13.5.1 载荷生命周期

发送类函数（`vlink_publish` / `vlink_publish_by_force` / `vlink_invoke` / `vlink_set`）对 `data` 做浅拷贝：缓冲区只需在函数返回前有效，返回后即可复用或释放。回调入参 `data` 仅回调期内有效，需外带时在回调内拷贝至自有缓冲区，切勿保存裸指针。

同步派发时，C++ 回调抛出异常前可能已有对端收到消息。发送函数返回错误时，不应据此假定消息未送达。注册连接检测时，同步回调抛出异常会返回错误，已注册的回调仍然有效。同步回调中不可对同一句柄重入 `vlink_set`。

#### 13.5.2 请求—响应协议

`vlink_reply` 必须在 `vlink_req_callback_t` 内调用。请求处理流程如下：

- 在请求回调内调用 `vlink_reply(handle, data, size)` 提供非空响应；回调返回后该响应被发往客户端。
- 不调用 `vlink_reply` 或传 `size == 0`，请求以空响应完成。
- 回调正常返回或抛出异常后再调用 `vlink_reply`，均返回 `VLINK_RET_RUNTIME_ERROR`。

惯例是将 Server 句柄自身作为 `user_data` 传入，便于在回调内取得句柄：

```c
static void on_request(const uint8_t* data, const size_t size, void* user_data) {
    vlink_server_handle_t* handle = (vlink_server_handle_t*)user_data;
    vlink_reply(handle, data, size);
}

vlink_schema_info_t schema = {.ser = "demo.raw.Echo", .schema = VLINK_SCHEMA_RAW};
vlink_server_handle_t server;
vlink_create_server("dds://echo", &schema, &server, on_request, &server);
```

#### 13.5.3 Getter 推送与轮询

创建 Getter 时 `msg_callback` 的取值决定工作模式：传非 `NULL` 走推送模式，每次值更新触发回调；传 `NULL` 走轮询模式，由调用方用 `vlink_get` 主动读取最新值。

安全 Getter 的推送回调与并发 `vlink_get` 共享鉴权结果；不同密文鉴权失败后，读取返回 `VLINK_RET_TRANSFER_ERROR`，直到收到合法更新，已鉴权当前值的重复投递不清除缓存。已有 Field 初值可能在创建返回前触发回调，`user_data` 须提前准备。轮询模式仍在读取时解密，重复读取复用已鉴权的当前值。

#### 13.5.4 `vlink_get` 的缓冲区契约

`vlink_get` 的 `*size` 是双向参数：入参为缓冲区容量，出参为实际数据大小。容量不足时返回 `VLINK_RET_MEMORY_ERROR` 并把所需大小写回 `*size`（`data` 不被修改）。分配失败也返回此码，但容量不变。尚无可用值或解密失败时返回 `VLINK_RET_TRANSFER_ERROR`。

```c
uint8_t buf[256];
size_t  size = sizeof(buf);
int ret = vlink_get(getter, buf, &size);

if (ret == VLINK_RET_MEMORY_ERROR && size > sizeof(buf)) {
    uint8_t* big = malloc(size);
    if (big) {
        ret = vlink_get(getter, big, &size);
        free(big);
    }
}
```

### 🔒 13.6 安全加密与传输层 TLS

C API 提供两层正交的加密能力：消息级 AEAD 加密（应用层，端到端）与传输层 TLS（信道级，逐跳）。二者相互独立，可单独或叠加使用。

![安全管线](images/security-pipeline.png)

#### 13.6.1 消息级加密

启用消息加密的节点必须用 `vlink_create_secure_*()` 系列创建——加密在节点初始化时一次性装配，没有运行期开关。配置经 `vlink_security_config_t` 传入，推荐先用 `vlink_security_config_init()` 取默认值（PBKDF2 迭代 200000，重放窗口置 4096 即启用重放保护），再按需覆盖字段：

```c
vlink_security_config_t cfg;
vlink_security_config_init(&cfg);
cfg.passphrase       = "correct horse battery staple";
cfg.pbkdf2_salt      = my_salt;
cfg.pbkdf2_salt_size = my_salt_size;

vlink_publisher_handle_t pub;
vlink_create_secure_publisher("dds://secure/topic", &schema, &pub, &cfg);
```

六个原语均有对应的 secure 创建函数，签名与普通版一致、末尾增加一个 `const vlink_security_config_t*`：

| 函数 | 适用 |
| --- | --- |
| `vlink_create_secure_publisher` / `vlink_create_secure_subscriber` | Event 加密收发 |
| `vlink_create_secure_server` / `vlink_create_secure_client` | Method 加密请求/响应 |
| `vlink_create_secure_setter` / `vlink_create_secure_getter` | Field 加密读写 |

`vlink_security_config_t` 支持三种密钥模式，由填入的字段决定：对称（`key` 或 `passphrase` + `pbkdf2_salt`）、RSA 混合（`public_key_pem` / `private_key_pem`）、自定义回调（`encrypt_callback` / `decrypt_callback`，二者同时安装时覆盖内置路径）。低频选项（AAD 绑定、重放窗口、RSA-PSS 签名密钥）置于 `advanced` 子结构。各算法语义与字段含义见 [安全加密](07-security.md)。

#### 13.6.2 独立加解密

不绑定节点、仅需直接加解密缓冲区时，使用独立 Security 句柄：

```c
vlink_security_handle_t sec = vlink_security_create(&cfg);

uint8_t* cipher = NULL;
size_t   cipher_size = 0;
vlink_security_encrypt(sec, plain, plain_size, &cipher, &cipher_size);
/* 使用 cipher */
vlink_security_free_buffer(cipher);

vlink_security_destroy(sec);
```

`vlink_security_decrypt` 用法对称。输出缓冲区由 C API 分配、由调用方经 `vlink_security_free_buffer` 释放；空输入返回 `VLINK_RET_INVALID_ERROR`；认证失败（密文被篡改、密钥错误、签名无效或重放）返回 `VLINK_RET_TRANSFER_ERROR`。

#### 13.6.3 传输层 TLS

需要信道级 TLS（当前支持 `mqtt://`、`dds://`、`ddsc://`、`ddsr://`、`zenoh://`；`someip://` / `vsomeip://` 不消费 `ssl.*` 配置）时，用 `*_with_ssl_options` 系列创建。配置先经 `vlink_ssl_options_init()` 取默认值（`verify_peer` 默认为 1）：

```c
vlink_ssl_options_t opt;
vlink_ssl_options_init(&opt);
opt.ca_file   = "/etc/certs/ca.pem";
opt.cert_file = "/etc/certs/client.pem";
opt.key_file  = "/etc/certs/client-key.pem";

vlink_publisher_handle_t pub;
vlink_create_publisher_with_ssl_options("mqtt://sensor/data", &schema, &pub, &opt);
```

六个原语均有 `vlink_create_<role>_with_ssl_options`；同时需要消息加密与 TLS 时使用 `vlink_create_secure_<role>_with_ssl_options`。这些接口会把配置写入节点属性，只有支持 TLS 的后端会据此建立 TLS 通道。`vlink_ssl_options_t` 字段：`verify_peer`（非零校验对端证书）、`ca_file` / `cert_file` / `key_file` / `key_password`、`server_name`（SNI）、`ciphers`。TLS 必须在传输连接建立前装配，因此应通过上述创建函数注入；句柄级 `vlink_<role>_set_ssl_options` 针对已初始化句柄返回 `VLINK_RET_RUNTIME_ERROR`。

### 🔗 13.7 跨语言绑定

任何支持 C FFI 的语言均可调用 C API。下面给出三种语言的核心片段，要点是声明与 `vlink_schema_info_t`、句柄结构体匹配的 ABI 布局，并正确管理生命周期。

#### 13.7.1 Python

vlink 为 Python 提供两条路径，**首选原生绑定**：

- **原生 nanobind 绑定（首选）**：源码位于 `src/external/python_api/`（`vlink_python.cc` 负责初始化，各功能由独立 `.cc` 注册，`vlink/__init__.py` 负责导出），编译产出 `vlink` 包（含 `_vlink_nanobind` 扩展与 `__init__.py`，由 `from ._vlink_nanobind import *` 再导出；pip wheel 另在 `site-packages/` 顶层提供独立 CLI 入口 `_vlink_cli.py`）。它是一等公民的面向对象 API，无需手写 ABI 声明，并自动管理生命周期。支持通过 `pip install vlink` 安装预编译 wheel（覆盖 Linux `manylinux_2_28` x86_64/aarch64、macOS 15+ arm64、Windows x64，Python 3.9–3.14；默认包含 `intra`/`shm`/`dds`/`ddsc`/`someip` 后端、`security`/`sqlite`/`zstd`、`ProxyAPI`/`ProxyServer`、`Launcher`/`LauncherClient`/`LauncherScheduler`/`LauncherNotify` 及命令行工具：`vlink-info`、`vlink-bag`、`vlink-eproto`、`vlink-efbs`、`vlink-list`、`vlink-monitor`、`vlink-parse`、`vlink-check`、`vlink-bench`、`vlink-trigger`、`vlink-proxy`、`vlink-launcher`）；从当前仓库根执行 `pip install .` 还会安装 `vlink-foxglove` 和 `vlink-bag2mcap`。源码构建需 CMake ≥ 3.20、C++17 编译器与 OpenSSL 开发库（Linux 另需 `patch` 与 `libacl` 开发包，如 Debian/Ubuntu 的 `libacl1-dev` 或 RHEL/AlmaLinux 的 `libacl-devel`；Windows 若使用动态 OpenSSL 须确保其 DLL 可加载，或加 `-C cmake.define.ENABLE_CPM_OPENSSL=ON` 静态构建），CPM 默认联网拉取依赖，可用 `-C cmake.define.<OPT>=<VAL>` 覆盖 CMake 选项；亦可直接通过 CMake 开启 `ENABLE_PYTHON_API=ON` 构建（默认 `OFF`，依赖已安装 `nanobind`）。导出的主要类/接口如下，完整清单以 `src/external/python_api/vlink/__init__.py` 的 `__all__` 为准：
  - 收发端点：`Publisher`、`Subscriber`、`Server`、`Client`、`Setter`、`Getter`、`FireForgetServer`、`FireForgetClient`；
  - 安全版端点：`Security`、`SecurityConfig`、`SecurityConfigAdvanced`、`SecurityPublisher`、`SecuritySubscriber`、`SecurityServer`、`SecurityClient`、`SecuritySetter`、`SecurityGetter`、`SecurityFireForgetServer`、`SecurityFireForgetClient`、`SslOptions`；
  - 录制/回放与发现：`BagWriter`、`BagReader`、`TriggerRecorder`、`DiscoveryViewer`；
  - Proxy（同时启用 `ENABLE_PROXY`）：`ProxyAPI`、`ProxyServer`，含各自的 `Config`、控制/发现/数据类型、服务端回调模式及桥接配置；
  - Launcher（同时启用 `ENABLE_LAUNCHER`）：`Launcher`、`LauncherClient`、`LauncherScheduler`、`LauncherNotify`，支持 TOML 清单加载/校验/启停、单步确定性 DAG 调度、内嵌 `ProxyServer`（`ProxyConfig` / `BridgeConfig`）、跨进程实例发现/状态与 DAG 诊断查询、单单元/功能组热重启与 VLink 原生 RPC 看门狗通知；
  - QoS 与杂项：`Qos`、`QosProfile`、`UrlRemap`、`Logger`（含 `log_trace`/`log_debug`/`log_info`/`log_warn`/`log_error`/`log_fatal`）、`Status`；
  - 基础类型与工具：`Bytes`、`Frame`、`Uuid`、`Version`、`SchemaData`、`SampleLostInfo`、`Clock`、`ElapsedTimer`、`DeadlineTimer`、`Timer`、`WheelTimer`、`TimeSynchronizer`、`MessageLoop`、`MultiLoop`、`ThreadPool`、`SpinLock`、`CpuProfiler`、`CpuProfilerGuard`、`MemoryPool`、`Process`、`utils`、`helpers`、`quantize`；
  - 各类枚举：`ImplType`、`TransportType`、`InitType`、`SecurityType`、`ActionType`、`SchemaType`、`LogLevel`、`StatusType`、`ClockMode`、`TimeSyncPolicy` 等。

  具体方法签名以 `src/external/python_api/` 下各功能绑定文件为准，注册入口见 `vlink_python.cc`，示例可参考 `src/external/python_api/examples/`。

  | 文件 | 职责 |
  | --- | --- |
  | `types.cc`、`buffer.cc` | 基础枚举、Frame、Version、SchemaData、Uuid 与 Bytes buffer 协议 |
  | `zerocopy.cc` | 零拷贝容器、统一消息解析器与输入所有权保护 |
  | `logging.cc` | Logger 与日志函数 |
  | `runtime.cc` | 消息循环、线程池、定时器、逻辑时钟、多路时间对齐、锁、性能计时与内存池 |
  | `process.cc`、`utils.cc` | 子进程、系统工具、字符串辅助与量化 |
  | `qos.cc`、`security.cc` | QoS、状态类型与安全配置 |
  | `communication.cc` | 六种通信原语及安全版本 |
  | `discovery.cc`、`bag.cc` | 发现与 URL 重映射、录制回放与插件 |
  | `proxy.cc` | Proxy 客户端、服务端及跨域桥接配置（`ENABLE_PROXY`） |
  | `launcher.cc` | Launcher 编排器、`LauncherClient` 跨进程控制、调度器与看门狗通知（`ENABLE_LAUNCHER`） |
  | `callbacks.h/.cc`、`ownership.h/.cc` | 共用 GIL、回调生命周期与 Python 对象所有权管理 |
  | `bindings.h`、`buffer.h`、`strings.h` | 注册声明、buffer 转换与 UTF-8 辅助 |

  所有功能文件共同编译为同一个 `_vlink_nanobind` 扩展，与 `__init__.py` 共同构成 `vlink` 包（CMake 常规安装到 `<libdir>/python/vlink/`，wheel 安装到 `site-packages/vlink/`），公开导入方式保持 `import vlink`。

  Python 生命周期与可修改数据的约定：

  - 普通通信端点发送真实 loan 时会移动其存储，原 Python `Bytes` 随即清空；发送返回失败也不恢复该对象。无订阅者而提前拒绝发布时保留原 loan，调用方仍须归还；未初始化的 Setter 只保存快照。发送前须释放该 loan 的 `memoryview` 等借用视图，否则抛出 `BufferError`。普通缓冲区继续按快照发送，安全端点仍不支持显式 loan。
  - `Publisher.publish()` 和 `publish_fbb()` 接受 `bytes`、`bytearray`、连续 `memoryview` 和 `vlink.Bytes`。需要复制快照的缓冲区达到 64 KiB 时，默认 `force=False` 会先查询订阅者，没有订阅者就返回 `False`。`SecurityPublisher` 收到其他端点借出的 `Bytes` 时也按此规则复制，原 loan 仍由调用方归还。
  - `Client.async_invoke(data)` 返回 `concurrent.futures.Future`。`result(timeout=...)` 取得应答字节，或抛出交付应答时的 Python 异常。提交失败或 `SecurityClient` 应答解密失败时，`result()` 抛出 `RuntimeError`；回调接口 `invoke_async()` 跳过解密失败的应答。`interrupt()`、`deinit()` 和客户端析构会取消待应答的 Future。DDS 系列客户端成功 `detach()` 时也会取消旧绑定下待应答的 Future。`wait()` 和 `as_completed()` 可立即观察到取消，已发出的请求仍可能在服务端执行。

  - `DiscoveryViewer` 继承 `MessageLoop`：注册发现回调后调用 `async_run()`，结束时调用 `quit()` 和 `wait_for_quit(timeout_ms)`；构造本身不启动发现消息处理。
  - `ProxyAPI`、`ProxyServer` 同样通过 `async_run()` 启动、`close()` 停止并等待退出；每进程只构造一个 `ProxyServer`。服务端关闭会停止业务转发，重启后客户端需重新发送 Control。不得从 Python 回调内同步 `close()` 或等待服务端退出，可调用 `quit()` 后由外部等待。`ProxyServer.Config.bridge` 接收远端 `ProxyAPI.Config` 或 `None`，过滤使用 `bridge_filter`，主动采集下发由默认关闭的 `bridge_subscribe` 控制，桥接语义见 [12.12–12.13](12-observability.md)。Python 中异步字段/参数命名为 `async_`。
  - `ProxyAPI.register_*_callback(None)` 注销回调。Info 与 Data 回调交付可保留的快照；`ProxyAPI.Data.raw` 是不可变 `bytes`，接收复制一次，可修改输入赋值时复制，发送借用并保活 `bytes`。不得在该 API 自身回调或工作线程的 Logger 回调中替换回调、`close()` 或 `wait_for_quit()`，这些操作抛出 `RuntimeError`；可调用 `quit()` 后由外部等待。回调内释放最后引用会延后原生对象销毁。独立 `ProxyAPI` 停启后需重新发送所需 Control。
  - `ProxyServer.Config.callback_mode = True` 使用进程内控制与回调，默认 `False` 保留内部 Proxy DDS 通道。启动前注册 `register_data_callback`、`register_info_callback`、`register_time_callback`，启动后调用 `send_control(control)`；返回值仅表示控制入队。运行中注册或清空回调抛出 `RuntimeError`，生命周期操作须由应用串行执行。Data 使用同一 `ProxyAPI.Data` 类型，载荷复制一次为独立 `bytes`，Info 为可保留快照；回调异常沿用绑定层的不可传播异常报告。`close()` 等待退出并清空回调，再次启动前需重新注册和发送 Control；C++ 回调借用载荷，见 [12.13](12-observability.md#-1213-代理监控proxyserver-嵌入式用法)。
  - `MessageLoop` 的投递接口在等待队列容量时释放 GIL，使 `Block` 策略下的 Python 消费回调可以继续执行。
  - `Security` 加解密及状态查询在原生调用期间释放 GIL；加解密保留不可变 `bytes` 输入，可修改缓冲区则先复制，以保证并发调用时的输入快照。
  - `ProxyData.raw()` 返回借用的 `Bytes`，其 `memoryview` 只读。只要该 `Bytes`、派生视图或借用消息仍存活，父对象的 `clear()`、`create()`、`from_bytes()` 就会抛出 `BufferError`。将非空只读借用缓冲区传给 `FastBuffer.copy_to_host()` 同样会抛出 `BufferError`。
  - `PointCloud.deep_copy(source)`、`ObjectArray.deep_copy(source)` 显式复制元数据与载荷，非空结果拥有独立存储；空结果保留元数据但不借用源指针。自复制返回 `False`。
  - `Logger.register_console_handler(None)`、`register_file_handler(None)` 释放 Python 回调并恢复对应默认输出；并发注册与清除按安装顺序串行执行，旧回调在释放注册锁后销毁。允许从日志回调内部替换或清除 handler，该注册在本次回调返回后生效。
  - `BagReader`、`BagWriter` 均提供 `bind_bag_interface(plugin)` 和 `clear_bag_interface()`，接收 `Plugin.load_bag_plugin()` 返回的接口并持有共享所有权。替换或解绑须在读写停止后执行，并会排空旧插件。插件实例已绑定到其他读写器、在该对象的 Python 回调中修改绑定或另一线程正在修改同一绑定或排空插件时，抛出 `RuntimeError`。

- **ctypes-over-C-API（轻量替代）**：当不便编译原生绑定时，可直接用 `ctypes` 调用 C API 共享库，无需额外构建步骤，但需手写与 `vlink_schema_info_t`、句柄结构体匹配的 ABI 布局并自行管理生命周期：

```python
import ctypes

lib = ctypes.CDLL("libvlink-c_api.so")

class SchemaInfo(ctypes.Structure):
    _fields_ = [("ser", ctypes.c_char_p), ("schema", ctypes.c_int)]

class PublisherHandle(ctypes.Structure):
    _fields_ = [("native_handle", ctypes.c_void_p), ("reserved", ctypes.c_void_p * 8)]

lib.vlink_create_publisher.argtypes = [ctypes.c_char_p, ctypes.POINTER(SchemaInfo), ctypes.POINTER(PublisherHandle)]
lib.vlink_publish.argtypes = [PublisherHandle, ctypes.POINTER(ctypes.c_uint8), ctypes.c_size_t]

pub = PublisherHandle()
schema = SchemaInfo(b"bytes", 1)  # VLINK_SCHEMA_RAW
lib.vlink_create_publisher(b"dds://python/topic", ctypes.byref(schema), ctypes.byref(pub))

msg = b"hello from python"
buf = (ctypes.c_uint8 * len(msg)).from_buffer_copy(msg)
lib.vlink_publish(pub, buf, len(msg))
lib.vlink_destroy_publisher(ctypes.byref(pub))
```

#### 13.7.2 Go（cgo）

```go
package main

/*
#cgo LDFLAGS: -lvlink-c_api
#include <vlink/external/c_api.h>
#include <stdlib.h>
*/
import "C"
import "unsafe"

func main() {
    url := C.CString("dds://go/topic")
    ser := C.CString("bytes")
    defer C.free(unsafe.Pointer(url))
    defer C.free(unsafe.Pointer(ser))

    schema := C.vlink_schema_info_t{ser: ser, schema: C.VLINK_SCHEMA_RAW}
    var pub C.vlink_publisher_handle_t
    C.vlink_create_publisher(url, &schema, &pub)
    defer C.vlink_destroy_publisher(&pub)

    msg := []byte("hello from go")
    C.vlink_publish(pub, (*C.uint8_t)(unsafe.Pointer(&msg[0])), C.size_t(len(msg)))
}
```

#### 13.7.3 Rust（FFI）

```rust
use std::ffi::CString;
use std::os::raw::{c_char, c_int, c_void};

#[repr(C)]
struct SchemaInfo { ser: *const c_char, schema: c_int }
#[repr(C)]
struct PublisherHandle { native_handle: *mut c_void, reserved: [*mut c_void; 8] }

extern "C" {
    fn vlink_create_publisher(url: *const c_char, schema: *const SchemaInfo, handle: *mut PublisherHandle) -> c_int;
    fn vlink_publish(handle: PublisherHandle, data: *const u8, size: usize) -> c_int;
    fn vlink_destroy_publisher(handle: *mut PublisherHandle) -> c_int;
}

fn main() {
    let url = CString::new("dds://rust/topic").unwrap();
    let ser = CString::new("bytes").unwrap();
    let schema = SchemaInfo { ser: ser.as_ptr(), schema: 1 };  // VLINK_SCHEMA_RAW
    let mut pub_h = PublisherHandle { native_handle: std::ptr::null_mut(), reserved: [std::ptr::null_mut(); 8] };

    let msg = b"hello from rust";
    unsafe {
        vlink_create_publisher(url.as_ptr(), &schema, &mut pub_h);
        vlink_publish(pub_h, msg.as_ptr(), msg.len());
        vlink_destroy_publisher(&mut pub_h);
    }
}
```

### ⚖️ 13.8 约束与正确性

#### 13.8.1 线程安全

| 操作 | 线程安全性 |
| --- | --- |
| 同一句柄的 `create` / `destroy` | 不安全，不可并发 |
| 同一 Publisher 并发 `vlink_publish` | 安全 |
| 不同句柄之间并发操作 | 安全，各自独立 |
| `vlink_reply` 在请求回调外调用 | 返回 `VLINK_RET_RUNTIME_ERROR` |
| 回调内调用其它 VLink API | 视传输层而定，通常不安全；建议改用队列转发后处理 |

#### 13.8.2 内存与资源管理

- `create` 与 `destroy` 必须成对；遗漏 `destroy` 将泄漏内存与传输资源。
- `vlink_get` 的缓冲区由调用方分配并管理，`*size` 入参必须是真实容量。
- 独立加解密的输出缓冲区由 `vlink_security_free_buffer` 释放，不可用其它释放器。
- 载荷生命周期规则（发送类函数浅拷贝、回调入参仅回调期有效）见 13.5.1。

#### 13.8.3 Python 零拷贝动态解析

nanobind 模块提供 `ZeroCopyMessageParser`，用于按运行期序列化类型读取九种内置零拷贝消息。`parse(serialized_type, bytes)` 自动识别类型，`parse_type(type, bytes)` 可在类型已知时避免重复识别；解析成功后通过 `value(path)`、`value_at(collection, index, field)`、`collection_size()`、`fields()` 与 `element_fields()` 访问消息。字段不存在或下标越界时读取方法返回 `None`，不会越界访问。

```python
parser = vlink.ZeroCopyMessageParser()

if parser.parse("vlink::zerocopy::ObjectArray", wire):
    count = parser.collection_size("data")
    label = parser.value_at("data", 0, "label") if count else None
    track_id = parser.value_at("data", 0, "track_id") if count else None
```

`value_at()` 接受字段名或 `element_fields()` 返回的 `Field`，64 位整数保留原始精度。解析成功后，输入 `Bytes` 保持固定，直到解析器清空、重新解析或析构。期间 `clear()`、`resize()` 会抛出 `BufferError`，调用方仍须避免原地改写内容。C++ 调用方也应遵守 [零拷贝生命周期约束](06-zerocopy.md#-611-生命周期约束)。

---

## 🧩 扩展开发：插件与自定义传输

VLink 在不修改框架本体的前提下，以稳定接口与插件机制向应用开放扩展点。本节先建立扩展机制的分类模型，再依使用频度给出接口与最小示例；框架内部使用的扩展接口仅作索引，指向对应专文。

![插件架构](images/plugin-architecture.png)

### 🗂️ 13.9 扩展机制的分类与选型

VLink 的扩展点按调用主体分为两类，决定其在文档中的展开深度。

- **应用向扩展**：由应用代码直接构造与调用，解决配置注入、动态类型、功能组件解耦等日常工程问题。
- **框架内扩展**：由 VLink 运行时或特定工具链在内部加载，应用一般不直接构造，仅在实现自定义后端时按接口契约提供实现。

两类扩展在实现形态上又分为**值类型**（`UrlRemap`、`DynamicData`，直接实例化使用）与**插件接口**（继承抽象接口、编译为共享库、经 `Plugin` 动态加载）。

| 扩展 | 头文件 | 用途 | 类别 |
| --- | --- | --- | --- |
| `UrlRemap` | `extension/url_remap.h` | 运行时按 JSON 表重映射 URL，免重编切换后端 | 应用向·值类型 |
| `DynamicData` | `extension/dynamic_data.h` | 传输编译期未知类型的消息（类型擦除） | 应用向·值类型 |
| `Plugin` | `base/plugin.h` | 动态库加载器：类型安全加载、版本校验、生命周期管理 | 应用向·加载器 |
| `LoggerPluginInterface` | `base/logger_plugin_interface.h` | 将日志输出接入第三方框架 | 应用向·插件 |
| `ClockPluginInterface` | `base/clock_plugin_interface.h` | 接入外部仿真器或硬件同步时钟源，见 [基础库 §8.18](08-base-library.md#-818-clock-逻辑时钟与仿真时间源) | 应用向·插件 |
| `RunablePluginInterface` | `extension/runnable_plugin_interface.h` | 携带自身事件循环的自包含可运行组件 | 应用向·插件 |
| `ConvertPluginInterface` | `extension/convert_plugin_interface.h` | Foxglove / Rerun 可视化消息转换 | 应用向·插件 |
| `SchemaPluginInterface` | `extension/schema_plugin_interface.h` | Protobuf / FlatBuffers schema 反射注册 | 进阶·插件 |
| `FastBufferPluginInterface` | `zerocopy/fast_buffer_plugin_interface.h` | 通用内存分配、CPU 访问及跨进程资源共享，见 [零拷贝 §6.13](06-zerocopy.md#-613-fastbuffer-插件缓冲区) | 框架内·插件 |
| `BagPluginInterface` | `extension/bag_plugin_interface.h` | 录制 / 回放时改写 URL 与帧 | 框架内·插件 |
| `TriggerPluginInterface` | `extension/trigger_plugin_interface.h` | 观察触发录制生命周期，dump 完成后上传 / 归档 | 框架内·插件 |
| `TransportPluginInterface` | `impl/transport_plugin_interface.h` | 加载共享传输后端 | 框架内·插件 |
| `DiscoveryReporter` | `extension/discovery_reporter.h` | 节点上线 / 下线上报 | 框架内 |

实现插件接口涉及三个宏：`VLINK_PLUGIN_REGISTER(Iface)` 在接口与实现类内注入由类型名派生的插件 ID，`VLINK_PLUGIN_DECLARE(ImplType, major, minor)` 在实现 `.cc` 中导出构造 / 析构入口并声明版本，`VLINK_PLUGIN_EXPORT` 为共享库符号可见性修饰符。

`TriggerPluginInterface` 实现声明 ABI `2.0`，并通过 `init(config)` 接收宿主原样传入的配置字符串；字符串可由插件自行解释为 JSON、文件路径或其他格式。`vlink-trigger daemon` 在绑定插件和启动 recorder 前调用一次 `init()`，返回 `false` 时拒绝启动。

`BagPluginInterface` 接口版本为 `2.0`。读侧 `on_read()` 接收已填充有效序列化元数据的 `Frame`；每个顶层回放会话开始前调用 `on_reset()` 丢弃前一中断会话的缓存状态，只有自然完成的回放轮次及解绑时调用 `flush()` 排空尾帧。若 reader 在轮次边界排空前观察到 `stop()` / `jump()`，则跳过 `flush()`，由下一会话的 `on_reset()` 丢弃缓存。实现重排缓冲的插件通常分别转发到 `BagProcessor::reset()` / `flush()`，并使用当前头文件重新构建、声明 `VLINK_PLUGIN_DECLARE(Impl, 2, 0)`。

`TriggerRecorder` 对 bag 插件采用纯接口注入：它只接受宿主通过 `bind_bag_interface()` 绑定的 `shared_ptr<BagPluginInterface>`，不接收库名、搜索目录，也不调用 `Plugin::load()`。应用宿主可直接构造实现，或自行用 `Plugin` 完成库搜索、ABI 校验与实例创建后再绑定；`vlink-trigger daemon` 的 `bag_plugin` / `bag_plugin_dir` 正是 CLI 宿主层配置，不属于 `TriggerRecorder::Config`。

> QoS 与安全相关扩展见 [QoS 配置](05-qos.md)、[安全加密](07-security.md)；录制 / 回放扩展见 [录制与回放](09-recording.md)。

### 🔀 13.10 UrlRemap：URL 运行时重映射

URL 即通信契约（见 [概述](00-overview.md)），但契约值在源码中确定后，量产部署仍可能需要改变后端或 topic 名。`UrlRemap` 从 JSON 文件加载一张「原 URL → 目标 URL」映射表，在运行时替换节点使用的地址，使后端切换退化为修改配置文件而非重新编译。

#### 13.10.1 配置格式与匹配语义

配置为平坦 JSON 对象，键为原 URL 或其子串，值为目标 URL：

```json
{
    "intra://sensor/lidar": "dds://vehicle/lidar",
    "shm://camera/front":   "dds://camera/front",
    "dds://old/topic":      "ddsc://new/topic"
}
```

`convert()` 返回首条「键为输入 URL 子串」的规则对应的值；无匹配则原样返回输入。匹配按文件中的规则顺序进行，故较具体的规则应排在前面，避免被宽泛子串规则提前命中。

#### 13.10.2 接口

| 方法 | 语义 |
| --- | --- |
| `bool load(file_path)` | 加载 JSON；已加载状态下返回 `false`，需先 `unload` |
| `bool unload()` | 卸载并清空规则表 |
| `bool reload(file_path)` | 等价于 `unload()` 后 `load()` |
| `const std::string& convert(url)` | 转换 URL；无匹配返回原 URL |
| `bool is_valid()` | 是否已成功加载 |
| `void set_enable_log(enable)` | 启用 / 关闭每次转换的 INFO 日志 |
| `const std::string& get_error_string()` | 加载失败时的错误描述 |

#### 13.10.3 用法

```cpp
#include <vlink/extension/url_remap.h>

vlink::UrlRemap remap;
remap.set_enable_log(true);

if (!remap.load("/etc/vlink/remap.json")) {
    VLOG_E("failed to load remap: ", remap.get_error_string());
    return;
}

vlink::Publisher<vlink::Bytes> pub(remap.convert("intra://sensor/lidar"));
```

**边界条件**：`UrlRemap` 非线程安全，`load` / `unload` / `reload` / `convert` 须在同一线程调用，或由调用方加锁。`is_valid()` 为 `false` 时 `convert()` 返回原 URL，不抛异常。除显式构造 `UrlRemap` 外，同一映射表亦可经环境变量 `VLINK_URL_REMAP` 全局注入（见 13.20），无需改动任何代码。全局实例在进程首次使用 URL 时加载一次，不监听文件变化；修改映射文件后须重启进程。只有应用显式持有的 `UrlRemap` 才能由调用方同步后执行 `reload()`。

### 🎭 13.11 DynamicData：动态类型消息

事件 / 方法 / 字段三种模型的消息类型均为编译期模板参数，序列化策略据此推导（见 [消息序列化](03-serialization.md)）。当通道两端在编译期无法共享具体类型——例如网关按运行时配置转发任意 topic——需要一种类型擦除的载体。`DynamicData` 将任意 VLink 兼容消息连同类型名标签打包为字节缓冲，在编译期不感知类型的通道上传输，由接收端按类型名还原。它与 `Publisher<DynamicData>` / `Subscriber<DynamicData>` 配合使用。

#### 13.11.1 接口

| 方法 | 语义 |
| --- | --- |
| `DynamicData& load(type_name, value)` | 将消息连同类型名打包，返回自身以支持链式 `publish` |
| `T as<T>()` | 还原为具体类型 `T` 并返回 |
| `bool convert(T& out)` | 还原到出参，成功返回 `true` |
| `const std::string_view& get_type()` | 返回类型名标签 |
| `bool is_empty()` | 是否为空 |
| `operator>> / operator<<` | 与 `Bytes` 互转，用于自定义传输或落盘 |

**约束**：类型名标签连同结尾 NUL 须短于 20 字节（即名称至多 18 字符，前 20 字节为内联类型名区）；不可嵌套打包另一个 `DynamicData`，亦不支持 CDR 类型；违规用法在编译期被 `static_assert` 拦截。

#### 13.11.2 用法

```cpp
#include <vlink/extension/dynamic_data.h>
#include <vlink/vlink.h>

vlink::Publisher<vlink::DynamicData> pub("dds://dynamic/event");

MyProtoMsg msg;
msg.set_value(42);
pub.publish(vlink::DynamicData().load("MyProtoMsg", msg));

vlink::Subscriber<vlink::DynamicData> sub("dds://dynamic/event");
sub.listen([](const vlink::DynamicData& dd) {
    if (dd.get_type() == "MyProtoMsg") {
        auto received = dd.as<MyProtoMsg>();
    }
});
```

与 `Bytes` 互转，适用于自定义传输或持久化：

```cpp
vlink::Bytes wire;
vlink::DynamicData dd;
dd.load("SomeType", some_msg);
dd >> wire;

vlink::DynamicData decoded;
decoded << wire;
```

### 🔌 13.12 Plugin：动态库加载器

`Plugin` 封装跨平台动态库加载，提供类型安全的接口查找、版本校验与生命周期管理。它是所有插件接口（日志、可运行、转换等）的统一加载入口。

#### 13.12.1 接口

| 方法 | 语义 |
| --- | --- |
| `load<Iface>(lib_name, major, minor)` | 加载插件，返回接口 `shared_ptr`；失败返回 `nullptr` |
| `has_loaded<Iface>(lib_name)` | 查询是否已加载 |
| `unload<Iface>(lib_name)` | 卸载指定插件 |
| `clear()` | 卸载全部插件 |

版本校验规则：`major` 须与插件声明一致，插件声明的 `minor` 须不低于调用方要求，否则加载失败。返回的 `shared_ptr` 在最后一个引用释放时销毁插件实例；`Plugin` 注册表仍持有共享库跟踪项。需要卸载时先释放全部接口引用，再调用 `unload()`（或 `clear()`）；注册表项移除且所有引用释放后，共享库才最终解除映射。

#### 13.12.2 库名与搜索路径

`load()` 接受插件**基础名**，框架按平台补全前缀与后缀：

| 平台 | 前缀 | 后缀 | 示例（基础名 `my_plugin`） |
| --- | --- | --- | --- |
| Linux | `lib` | `.so` | `libmy_plugin.so` |
| macOS | `lib` | `.dylib` | `libmy_plugin.dylib` |
| Windows (MSVC) | 无 | `.dll` | `my_plugin.dll` |
| Windows (MinGW) | `lib` | `.dll` | `libmy_plugin.dll` |

默认搜索顺序：

- 环境变量 `VLINK_PLUGIN_DIR` 列出的目录（逗号或空格分隔，最高优先级）
- 当前工作目录
- 应用目录及其 `../lib64`、`../lib`、`./lib64`、`./lib`。应用目录默认为可执行文件所在目录，可通过 `Plugin::default_search_path(app_dir)` 指定
- 系统目录 `/lib64`、`/lib`

`load()` 的 `search_paths` 可替换默认搜索路径，`dir_name` 指定每个搜索目录下的子目录。例如 `dir_name="plugins"` 会依次检查 `<search_path>/plugins/<library>`。传入 `resolved_path` 可在加载成功后获取实际选中的路径。`VLINK_PLUGIN_DIR` 的运行期定义见 13.20。

#### 13.12.3 用法

```cpp
vlink::Plugin plugin;

auto backend = plugin.load<vlink::LoggerPluginInterface>("my_logger", 1, 0);
if (backend) {
    backend->init("my_app");
}

backend.reset();
plugin.unload<vlink::LoggerPluginInterface>("my_logger");
```

### 🏗️ 13.13 插件实现的统一流程

各类插件接口的实现遵循同一模板，差异仅在于继承的接口与重写的虚函数：

1. 接口类内以 `VLINK_PLUGIN_REGISTER(Iface)` 注入插件 ID；
2. 实现类继承接口、实现全部纯虚函数，并同样写一次 `VLINK_PLUGIN_REGISTER`；
3. 实现 `.cc` 末尾以 `VLINK_PLUGIN_DECLARE(ImplType, major, minor)` 导出入口；
4. CMake 编译为 `SHARED` 库；
5. 宿主以 `Plugin::load<Iface>()` 加载。

构造入口返回注册接口的地址，析构入口通过该接口的虚析构释放实现对象，支持多重继承和虚继承。接口析构可为 `protected`。存在接口地址偏移的旧插件须用当前头文件重新构建。

以一个自定义监控插件为例。

**monitor_plugin.h（接口）**

```cpp
#pragma once
#include <vlink/base/plugin.h>
#include <string>

class MonitorPluginInterface {
    VLINK_PLUGIN_REGISTER(MonitorPluginInterface)
public:
    virtual ~MonitorPluginInterface() = default;

    virtual bool init(const std::string& config_path) = 0;
    virtual void report(const std::string& metric, double value) = 0;
    virtual void shutdown() = 0;
};
```

**prometheus_monitor.cc（实现与导出）**

```cpp
#include "monitor_plugin.h"

class PrometheusMonitor : public MonitorPluginInterface {
    VLINK_PLUGIN_REGISTER(MonitorPluginInterface)
public:
    bool init(const std::string& config_path) override { return true; }
    void report(const std::string& metric, double value) override {}
    void shutdown() override {}
};

VLINK_PLUGIN_DECLARE(PrometheusMonitor, 1, 0)
```

**CMakeLists.txt**

```cmake
add_library(prometheus_monitor SHARED prometheus_monitor.cc)
target_link_libraries(prometheus_monitor vlink::vlink prometheus-cpp::core)
```

**宿主加载**

```cpp
vlink::Plugin plugin;
auto monitor = plugin.load<MonitorPluginInterface>("prometheus_monitor", 1, 0);

if (!monitor) {
    VLOG_E("failed to load monitor plugin");
    return;
}

monitor->init("/etc/monitor.json");
monitor->report("cpu_usage", 0.35);
monitor->shutdown();
```

### 📝 13.14 LoggerPluginInterface：自定义日志后端

实现 `LoggerPluginInterface` 可将 VLink 文件通道转发至自定义滚动日志、远程日志服务等外部系统。内置的 `vlink-launcher_log` 转发插件及其配置见 [Launcher 集中日志](16-launcher.md#1644-集中接收-logger-日志)。接口包含三个钩子。

| 方法 | 语义 |
| --- | --- |
| `bool init(app_name) noexcept` | 初始化后端 |
| `bool log(int level, str) noexcept` | 输出一条日志，`level` 为级别整数 |
| `void flush() noexcept` | 排空此前由 `log()` 接受的插件内部异步任务 |

`level` 与 `Logger::Level` 的对照：`0` Trace、`1` Debug、`2` Info、`3` Warn、`4` Error、`5` Fatal。

通过 `VLINK_LOG_PLUGIN` 加载时，插件的 `init()` 在 Logger 单例完成构造后执行并支持同线程 Logger
重入，因此可在其中创建 `Publisher` 等 VLink 通信节点。初始化期间其他线程不会等待，可继续向
控制台输出，但日志不会进入尚未就绪的插件。`log()` 可能被多个日志线程并发调用；其同线程调用链
产生的 VLink 日志仍按控制台配置处理，但不会再次进入同一插件。

```cpp
#include <cstdio>
#include <mutex>
#include <string>
#include <vlink/base/logger_plugin_interface.h>

class CustomLoggerPlugin : public vlink::LoggerPluginInterface {
    VLINK_PLUGIN_REGISTER(vlink::LoggerPluginInterface)

public:
    ~CustomLoggerPlugin() override {
        if (file_ != nullptr) {
            (void)std::fclose(file_);
        }
    }

    bool init(std::string_view app_name) noexcept override {
        const auto path = "/var/log/" + std::string(app_name) + ".log";
        file_ = std::fopen(path.c_str(), "ab");
        return file_ != nullptr;
    }

    bool log(int level, std::string_view str) noexcept override {
        (void)level;
        std::lock_guard lock(mtx_);

        if (file_ == nullptr) {
            return false;
        }

        return std::fwrite(str.data(), 1U, str.size(), file_) == str.size() &&
               std::fputc('\n', file_) != EOF;
    }

    void flush() noexcept override {
        std::lock_guard lock(mtx_);

        if (file_ != nullptr) {
            (void)std::fflush(file_);
        }
    }

private:
    std::mutex mtx_;
    std::FILE* file_{nullptr};
};

VLINK_PLUGIN_DECLARE(CustomLoggerPlugin, 1, 0)
```

手工加载后可直接调用插件接口；要替换 Logger 文件通道，需在 Logger 首次使用前通过环境变量
`VLINK_LOG_PLUGIN` 注入。控制台通道仍独立按自身级别与回调处理（日志后端总览见
[基础库](08-base-library.md)，环境变量见 13.21）：

```cpp
vlink::Plugin plugin;
auto backend = plugin.load<vlink::LoggerPluginInterface>("custom_logger_plugin", 1, 0);
if (backend) {
    backend->init("my_app");
    backend->flush();
}
```

### ⚙️ 13.15 RunablePluginInterface：可运行插件

`RunablePluginInterface`（类名拼写 `Runable` 为源码约定，单 n）继承自 `MessageLoop`，使插件携带自身事件循环线程，成为可独立持有订阅、定时器、状态机的自包含组件。实现需重写两个生命周期钩子。

| 方法 | 调用时机 |
| --- | --- |
| `on_init()` | `async_run()` 成功后调用，在此创建订阅、定时器等运行期资源 |
| `on_deinit()` | 卸载前调用，释放 `on_init()` 创建的全部资源 |

**实现**

```cpp
#include <vlink/extension/runnable_plugin_interface.h>
#include <vlink/vlink.h>

class MySensorPlugin : public vlink::RunablePluginInterface {
    VLINK_PLUGIN_REGISTER(vlink::RunablePluginInterface)
public:
    void on_init() override {
        sub_ = std::make_unique<vlink::Subscriber<vlink::Bytes>>("dds://sensor/lidar");
        sub_->listen([](const vlink::Bytes& data) {
            VLOG_I("received lidar data, size=", data.size());
        });
    }

    void on_deinit() override { sub_.reset(); }

private:
    std::unique_ptr<vlink::Subscriber<vlink::Bytes>> sub_;
};

VLINK_PLUGIN_DECLARE(MySensorPlugin, 1, 0)
```

**加载与运行**

```cpp
vlink::Plugin plugin;
auto instance = plugin.load<vlink::RunablePluginInterface>("my_sensor_plugin", 1, 0);

if (instance) {
    instance->async_run();
    instance->on_init();
    /* 应用运行 */
    instance->on_deinit();
    instance->quit();
    instance->wait_for_quit();
}
```

> Proxy 加载可运行插件的场景见 [可观测性](12-observability.md)。

### 🎨 13.16 ConvertPluginInterface：Foxglove / Rerun 桥接

`ConvertPluginInterface` 供 `vlink-foxglove` 与 `vlink-rerun` 桥接器使用，将 VLink 的序列化字节流转换为目标可视化后端能解析的格式。接口不依赖任何第三方库，便于外部独立实现。

| 目标 | payload 格式 | `type_name` 含义 |
| --- | --- | --- |
| `Target::kFoxglove` | FlatBuffer / Protobuf 二进制 | Foxglove schema 名 |
| `Target::kRerun` | UTF-8 JSON（描述 Rerun archetype） | Rerun archetype 名 |

核心虚函数：

| 方法 | 语义 |
| --- | --- |
| `init(config)` | 加载后调用，返回 `false` 则卸载 |
| `can_convert(ser_type, target)` | 是否处理某序列化类型与目标的组合 |
| `get_schema(ser_type, target, info)` | 注册通道并在转换后更新动态 schema 元数据 |
| `convert(ser_type, raw, target, payload)` | 将每条消息的 `raw` 转为目标格式 |

Rerun 目标的 JSON payload 约定（节选）：

```json
{ "positions": [[1.0,2.0,3.0]], "colors": [[255,0,0,255]], "radii": [0.1] }
```

```json
{ "media_type": "image/jpeg", "blob": {"base64": "<base64>"} }
```

JSON 字段采用所链接 SDK 的官方组件结构，完整表示规则见 [§11.2.7](11-visualization.md#-1127-自定义消息映射)。字节数据放在对应组件字段内；例如 `EncodedImage.blob` 接受 `{"base64":"..."}`，Tensor 使用 `data.shape` 和 `data.buffer` 的带类型 union。

**边界条件**：匹配的显式映射优先，其次是已识别的原生零拷贝转换，再由插件处理其声明支持的类型。显式映射或插件转换失败均报告失败。`get_timestamp()` 在 `convert()` 成功后读取，动态输出 Schema 也在转换后刷新。`convert()` 可能被多个回调线程并发调用，实现须自行保证线程安全。该插件可经环境变量 `VLINK_CONVERT_PLUGIN` 注入（见 13.20），可视化对接整体见 [数据可视化](11-visualization.md)。

### 🔬 13.17 SchemaPluginInterface：schema 反射注册

`SchemaPluginInterface` 为 bag、MCAP、WebViz 与命令行的动态解析流水线提供统一的 schema 注册能力，覆盖 Protobuf（`FileDescriptorSet` 与动态消息原型）与 FlatBuffers（BFBS 与运行时 `Parser`）。多数情况下继承现成的 `SchemaPluginBase`，仅需重写 `get_version_info()`：

```cpp
#include <vlink/extension/schema_plugin_base.h>

class MySchemaPlugin : public vlink::SchemaPluginBase {
public:
    vlink::SchemaPluginInterface::VersionInfo get_version_info() const override {
        return {"MySchemaPlugin", "1.0.0", __DATE__ " " __TIME__, "", ""};
    }
};

VLINK_PLUGIN_DECLARE(MySchemaPlugin, 1, 0)
```

Protobuf 的 generated descriptors 已随库链接，框架按类型名直接查找，无需手动注册。FlatBuffers 无全局描述符池，需将已编译进库的 BFBS 在类外静态注册一次：

```cpp
VLINK_REGISTER_FLATBUFFERS("my.pkg.MyMessage", MyMessageBinarySchema);
```

进程内通过 `SchemaPluginManager` 单例取用，路径来自 `get()` 参数或环境变量 `VLINK_SCHEMA_PLUGIN`（见 13.20）：

```cpp
auto& mgr = vlink::SchemaPluginManager::get("my_schema_plugin");

if (mgr.is_valid()) {
    auto iface = mgr.get_interface();
    auto schema = iface->search_schema("my_package.MyMessage", vlink::SchemaType::kProtobuf);
}
```

框架内扩展接口主要由 VLink 运行时或特定工具链宿主装配，应用代码一般不直接构造：`BagPluginInterface` 由宿主加载或创建后绑定到录制 / 回放组件，组件自身只依赖接口（详见 [录制与回放](09-recording.md)）；`DiscoveryReporter` 用于节点上线 / 下线上报，可经 `VLINK_DISCOVERY_DISABLE`、`VLINK_DISCOVERY_NATIVE`、`VLINK_DISCOVERY_IP` 控制（详见 [可观测性](12-observability.md)）；`TransportPluginInterface` 为已识别的传输后端提供外部 `Transport` 工厂，不能注册新的 URL scheme（详见 [传输后端与 URL](04-transport.md)）。

---

## 🌱 环境变量：运行时配置

VLink 专有环境变量统一以 `VLINK_` 前缀命名。对 domain/QoS/depth 等同一后端参数，它们通常作为 URL/Transport 缺省时的全局兜底；`VLINK_URL_REMAP`、`VLINK_DDS_BIND`、`VLINK_SOMEIP_BIND`、`VLINK_INTRA_BIND` 则是有意覆盖显式 URL 的部署级例外。本节界定这些优先级与作用域，并给出查看当前生效值的方法。

### 🪜 13.18 配置来源与优先级

domain/QoS/depth 等后端参数可由三处声明，遵循就近覆盖原则。优先级由高到低如下，高优先级来源存在时覆盖低优先级来源。

| 优先级 | 来源 | 作用域 | 示例 |
| --- | --- | --- | --- |
| 高 | URL 查询参数 | 单个节点 | `dds://speed?qos=sensor` |
| 中 | `Transport` 字段 | 单类后端 | `vlink::DdsTransport("speed", /*domain=*/7)` |
| 低 | 环境变量 | 全局进程 | `VLINK_DDS_DOMAIN=7` |

由此确立两条使用原则：

- 切换后端的首选方式仍是修改 URL 前缀（`dds://` → `ddsc://`），其语义最显式、作用域最精确。
- 环境变量适用于不改动代码的全局重映射或参数兜底，例如将进程内所有 `dds://` 节点整体绑定到 CycloneDDS 实现。
- URL remap 与 DDS/SOMEIP/intra bind 变量会在 URL 解析阶段主动覆盖源码中的 scheme/完整 URL，不遵循上表的“环境变量最低”规则；应只在部署层需要全局改写时启用。

### ⭐ 13.19 高频变量概览

下列变量覆盖最常见的部署调整需求，可作为快速入口。完整定义见后续分节。

| 变量 | 作用 |
| --- | --- |
| `VLINK_TRANSPORT_PLUGINS` | `auto` 按需加载未链接的已知共享后端，`none` 关闭插件加载，其他非空值为显式预加载列表（模式值大小写不敏感） |
| `VLINK_DDS_BIND` | 将所有 `dds://` 整体绑定到指定 DDS 实现（`ddsc`/`ddsr`） |
| `VLINK_SOMEIP_BIND` | 将 `someip://` 整体绑定到指定 SOME/IP 实现（`someip`/`osomeip`/`vsomeip`） |
| `VLINK_INTRA_BIND` | 将所有 `intra://` 重定向到其他 scheme（`shm`/`dds` 等） |
| `VLINK_LOG_LEVEL` | 全局日志级别（`0`=TRACE … `6`=OFF，也接受对应英文名称） |
| `VLINK_DDS_IP` | 指定 DDS 单播 IP，多网卡主机通常必设；未设置时取 `VLINK_DISCOVERY_IP` |
| `VLINK_DDS_NATIVE_IP` | 本地模式 DDS IP；未设置或为空时依次取 `VLINK_DISCOVERY_NATIVE_IP`、`127.0.0.1` |

```bash
export VLINK_DDS_BIND=ddsc
export VLINK_LOG_LEVEL=3
./my_vlink_app
```

### 🧰 13.20 核心运行时

控制插件加载、资源路径与内存池行为，与具体传输后端无关。这些变量是扩展机制的运行期注入面：`VLINK_TRANSPORT_PLUGINS` 以 `auto` / `none` / 显式后端列表三种互斥模式控制已知传输插件；`VLINK_PLUGIN_DIR` 影响 13.12 的搜索路径，`VLINK_CONVERT_PLUGIN` 注入 13.16 的转换插件、`VLINK_SCHEMA_PLUGIN` 注入 13.17 的 schema 插件，`VLINK_URL_REMAP` 等价于 13.10 的 `UrlRemap` 全局形式。

| 变量 | 类型 | 说明 |
| --- | --- | --- |
| `VLINK_TRANSPORT_PLUGINS` | 模式或名称列表 | 最终值为 `auto`（大小写不敏感）时，未链接的已知 transport 在 URL 首次使用时尝试加载固定的 `vlink-<transport>`；最终值为空或为 `none`（大小写不敏感）时关闭插件加载；其他非空值是逗号或空格分隔的显式预加载基础名列表（可省略 `vlink-`，不含路径、平台库前缀与 `.so` / `.dylib` / `.dll` 后缀）。三种模式互斥，设置在进程级插件管理器首次初始化时读取一次；仅适用于共享库，不加载静态归档（Unix `.a` / Windows 静态 `.lib`）；分包的运行时组件即包含所需加载名称；已链接后端优先，未知 scheme 不支持 |
| `VLINK_URL_PLUGINS` | 同上 | `VLINK_TRANSPORT_PLUGINS` 未设置或为空时读取；两者都为空时关闭插件加载 |
| `VLINK_SCHEMA_PLUGIN` | 路径或插件名 | Schema 插件共享库路径或基础名 |
| `VLINK_FASTBUFFER_PLUGIN` | 路径、插件名或 `shm` | 首次构造 `FastBuffer` 或 `FastBufferPool` 时解析一次；未设置或空值使用普通 CPU 内存，`shm` 使用可跨进程共享的 CPU 内存，显式加载失败不回退 |
| `VLINK_CONVERT_PLUGIN` | 路径或插件名 | 转换插件路径或基础名；WebViz 桥接及 `vlink-bag2mcap`/`vlink-bag2rrd` 在未传 `--convert_plugin` 时读取 |
| `VLINK_PROTO_DIR` | 目录路径 | `.proto` 搜索目录，亦可经 `vlink-eproto import <dir>` 持久化 |
| `VLINK_FBS_DIR` | 目录路径 | `.fbs` 搜索目录，亦可经 `vlink-efbs import <dir>` 持久化 |
| `VLINK_PLUGIN_DIR` | 目录列表 | 插件共享库搜索目录，逗号或空格分隔，插入默认路径之前 |
| `VLINK_CLOCK_PLUGIN` | `system` / `sim` / 插件名或路径 | 首次读取 `vlink::Clock` 前若未通过 API 选定时间源，未设置或 `system` 使用系统时钟，`sim` 启用内置仿真时钟，其余值加载 `ClockPluginInterface` 插件（失败回退至系统时钟） |
| `VLINK_CLOCK_CONFIG` | 字符串 | `VLINK_CLOCK_PLUGIN` 加载外部时钟插件时传给 `ClockPluginInterface::init()` 的配置文本 |
| `VLINK_CLOCK_RATE` / `VLINK_CLOCK_PAUSED` / `VLINK_CLOCK_START_NS` | 浮点数 / 布尔值 / 纳秒整数 | `VLINK_CLOCK_PLUGIN=sim` 时的初始倍速（`0` 为手动步进）、初始暂停标志（`1`、`true` 或 `TRUE` 表示暂停）与起始纳秒时间戳 |
| `VLINK_TMP_DIR` | 目录路径 | 临时文件目录 |
| `VLINK_LOCK_DIR` | 目录路径 | 锁文件目录 |
| `VLINK_URL_REMAP` | 文件路径 | URL 重映射 JSON 文件，按子串匹配，对应 13.10 的 `UrlRemap` |
| `VLINK_INTRA_BIND` | 字符串 | 将所有 `intra://` 重定向到其他 scheme（`shm`、`dds` 等） |
| `VLINK_QOS_CONFIG` | 文件路径 | 全局 QoS 配置文件路径，URL `?qos=profile` 优先级更高，见 [QoS 配置](05-qos.md) |
| `VLINK_MEMORY_LEVEL` | 数字 | 内存池档位（`0`..`9`，默认 `3`）：`0` 为直通（每次直接向系统申请释放），`1`..`9` 选择内置金字塔，数值越大各档配额越大：预分配时常驻内存更多；开启 `VLINK_MEMORY_LAZY_SCALE` 后懒增长单次安装的 chunk 也随配额放大。仅在调用 `Bytes::init_memory_pool()` 构建全局内存池后生效 |
| `VLINK_MEMORY_PREALLOC` | `1`/`0` | `1` 时构建全局内存池时按各档 `blocks_per_chunk` 配额预分配满（尽力而为），消除热路径首次分配延迟；否则按需懒加载 |
| `VLINK_MEMORY_BATCH_SIZE` | 正整数 | 覆盖 `MemoryPool::get_default_config()` 的 `batch_size`（默认 `16`），限制空 free-list shard 一次从其他 shard 转移的节点数；仅影响默认/全局配置，显式传入的 `MemoryPool::Config` 不受影响；首次读取后固定 |
| `VLINK_MEMORY_LAZY_SCALE` | `1`/`0` | `1` 时懒增长单次安装的 chunk 上限取该档配额的 1/16（不低于 32 KiB 或一个块），档位越高上游分配越少、首次触达突发越大；默认关闭，上限为 64 KiB，单块更大时至少安装一块。仅影响默认/全局配置，显式 `Config` 用 `lazy_scale` 字段 |

```bash
# 显式预加载
export VLINK_TRANSPORT_PLUGINS="zenoh,ddsc"

# 或改用按需加载模式（与显式列表互斥）
# export VLINK_TRANSPORT_PLUGINS=auto

# 或显式关闭插件加载
# export VLINK_TRANSPORT_PLUGINS=none
export VLINK_PROTO_DIR=/opt/vlink/proto
export VLINK_FBS_DIR=/opt/vlink/fbs
```

### 📋 13.21 日志控制

内置日志系统 `vlink::Logger` 的级别、目录与轮转策略均可经环境变量调整。日志级别取值：`0`=TRACE、`1`=DEBUG、`2`=INFO、`3`=WARN、`4`=ERROR、`5`=FATAL、`6`=OFF；也可填写 `Trace`、`Debug`、`Info`、`Warn`、`Error`、`Fatal`、`Off`，并支持全大写或全小写。控制台与文件级别可分别覆盖全局级别。

CMake 在桌面/Linux 默认启用自研后端，在 Android/QNX 默认关闭；Conan 默认启用
自研后端，Android.bp 使用平台日志。CMake 可通过 `ENABLE_LOG_BACKEND=ON|OFF` 显式切换；
关闭时在 Android、QNX 或 Linux 上使用平台日志。

| 变量 | 类型 | 说明 |
| --- | --- | --- |
| `VLINK_LOG_LEVEL` | 数字或英文名称 | 全局日志级别（`0`..`6` 或对应英文名称） |
| `VLINK_LOG_CONSOLE_LEVEL` | 数字或英文名称 | 控制台级别，覆盖全局 |
| `VLINK_LOG_FILE_LEVEL` | 数字或英文名称 | 文件与自定义日志插件级别，覆盖全局；`Off` 不加载插件 |
| `VLINK_LOG_DIR` | 目录路径 | 默认日志根目录，其下按 `<应用名>` 分目录 |
| `VLINK_LOG_PID_ENABLE` | `1`/`0` | `=1` 在应用名目录下再按 `<PID>` 隔离，供同名多实例并存 |
| `VLINK_LOG_CONSOLE_UNORDER` | `1`/`0` | 非同步控制台输出，吞吐更高 |
| `VLINK_LOG_CONSOLE_FMT` | `1`/`0` | 启用扩展控制台格式 |
| `NO_COLOR` | 非空字符串 | 关闭控制台日志着色（`TERM=dumb` 时也关闭） |
| `VLINK_LOG_UTC_ENABLE` | `1`/`0` | 使用 UTC 时间戳 |
| `VLINK_LOG_MAX_SIZE` | 数字 | 单文件最大字节数，超过后轮转（默认 10 MiB） |
| `VLINK_LOG_MAX_COUNT` | 数字 | 时间戳策略文件保留目标（1..10000）；固定文件名策略备份数（0..200000，另有一个活动文件） |
| `VLINK_LOG_FLUSH_DELAY` | 数字 | 异步 Sink 刷新间隔，毫秒（默认 500）；后端细节见下文 |
| `VLINK_LOG_PLUGIN` | 插件名 | 首次使用 Logger 前设置的文件通道插件基础名；仅在文件级别低于 `Off` 时加载 |
| `VLINK_LOG_STORE_STRATEGY` | `1`/`0` | `1`：固定文件名大小轮转；`0`：时间戳文件大小轮转 |
| `VLINK_LOG_OPEN_APPEND` | `1`/`0` | `1`：启动时继续活动/最新文件；`0`：启动新文件或轮转既有活动文件 |
| `VLINK_LOG_BLOCK_SYNC` | `1`/`0` | `1`：队列满时阻塞生产线程；`0`：普通记录非阻塞并允许丢弃（默认）；Error/Fatal 仍阻塞保护 |
| `VLINK_LOG_WRITE_DEPTH` | 数字 | `LoggerBackend` 的 MessageLoop dispatcher 队列槽数（默认 8192 条） |

`VLINK_LOG_WRITE_DEPTH` 是 `LoggerBackend` 的 `MessageLoop` dispatcher 待处理槽数，
worker 交换出的当前处理批次不再占用这些槽。
`VLINK_LOG_BLOCK_SYNC=0` 时，自研后端淘汰 dispatcher 队列中的较旧普通记录，
Error/Fatal 始终受保护并等待容量。设为 `1` 时生产线程等待队列腾出空间。

`VLINK_LOG_FLUSH_DELAY` 在自研后端中驱动周期 flush，Error 及以上另触发 flush；
周期任务与文件写入在同一 `MessageLoop` 串行执行。设为 `0` 时每条记录都触发
flush。

自研后端的轮转文件集按单写入者设计。同名多实例并存时设置 `VLINK_LOG_PID_ENABLE=1`
按 PID 隔离默认目录；显式指定路径或直接使用 `LoggerBackend` 时，多个活动实例须独占不同的文件集。flush 不承诺断电持久性；需要
系统级持久化或多进程汇聚时，应使用专用日志服务。

```bash
export VLINK_LOG_CONSOLE_LEVEL=4
export VLINK_LOG_FILE_LEVEL=0
export VLINK_LOG_DIR=/var/log/vlink
```

### 🔎 13.22 发现与诊断

| 变量 | 类型 | 默认 | 说明 |
| --- | --- | --- | --- |
| `VLINK_DISCOVERY_DISABLE` | `1`/`0` | `0` | `=1` 关闭节点发现，减少 UDP 广播开销 |
| `VLINK_DISCOVERY_NATIVE` | `1`/`0` | `0` | `=1` 仅发现本机节点，组播绑定到 `127.0.0.1` |
| `VLINK_DISCOVERY_NATIVE_IP` | IP | `127.0.0.1` | 本地模式地址，在 `VLINK_DDS_NATIVE_IP` 未设置或为空时使用；空值跳过 |
| `VLINK_DISCOVERY_IP` | IP 列表 | 空 | 发现组播使用的本机 IPv4 地址列表（逗号或空格分隔）：普通节点的 Reporter 逐地址发送、Viewer 逐地址加组；空值时网络接口按系统路由选择；Viewer 始终额外加入回环组；同时是 `VLINK_DDS_IP` 的缺省值，只限制发现请用 `VLINK_DISCOVERY_NATIVE=1` |
| `VLINK_DISCOVERY_DOMAIN` | `0`–`255` | `0` | 发现域：UDP 端口取 `29600 + domain` 以隔离发现通道，组播地址与路由不变；须在所有进程上设为同一值；非十进制数字或超出 `[0,255]` 的值会告警并回落到 `0`；该值在进程内读取一次，此后修改无效 |
| `VLINK_PROFILER_ENABLE` | `1`/`0` | `0` | `=1` 启用内置 CPU 性能分析 |

### 🛰️ 13.23 DDS 传输

影响 `dds://`、`ddsc://`、`ddsr://` 后端，详见 [传输后端与 URL](04-transport.md)。各变量是否生效取决于当前实际启用的 DDS 实现。IP 与 peer 列表以逗号或空格分隔。

本地模式地址优先级为 `VLINK_DDS_NATIVE_IP` → `VLINK_DISCOVERY_NATIVE_IP` → `127.0.0.1`，空值跳过。Native `bag play` 和 Player 在发布节点初始化前设置 `dds.ip` 和 `discovery.native=1`，不修改进程环境变量。发现公告固定由回环接口发送，组播 TTL 为 0；自定义 Native DDS 地址也不会扩大公告范围。Player 切回普通模式后，新节点使用原有 DDS 与发现配置。该属性在发现注册时固定，运行中修改属性不会改变已注册节点的范围。

| 变量 | 类型 | 说明 |
| --- | --- | --- |
| `VLINK_DDS_DOMAIN` | 数字 | DDS Domain ID |
| `VLINK_DDS_IP` | IP 列表 | DDS 单播 IP，多网卡时通常必设；未设置时取 `VLINK_DISCOVERY_IP` |
| `VLINK_DDS_NATIVE_IP` | IP | CLI、Proxy、Viewer、Player 与 WebViz 的本地模式 DDS 地址；未设置或为空时依次取 `VLINK_DISCOVERY_NATIVE_IP`、`127.0.0.1`，覆盖该节点的 `VLINK_DDS_IP` 缺省值 |
| `VLINK_DDS_IP_FILTER` | `1`/`0` | 仅使用当前可用地址 |
| `VLINK_DDS_MULTICAST_IP` | IP 列表 | DDS 组播 IP |
| `VLINK_DDS_PEER` | 字符串 | DDS 静态对端列表。Fast DDS 在 UDP 与纯 TCP/TLS 下均支持 `IPv4:端口`（分别指定对端 RTPS 发现端口或 TCP 监听端口；UDP 与 TCP 同开时静态 peer 走 UDP），单写 IPv4 时按当前 domain 的 RTPS 单播端口探测 |
| `VLINK_DDS_BUF` | 数字 | DDS 缓冲区大小 |
| `VLINK_DDS_MTU` | 数字 | 传输层最大消息大小（MTU） |
| `VLINK_DDS_UDP` / `_TCP` / `_SHM` | 字符串 | 对应传输层配置 |
| `VLINK_DDS_NOBLOCK` | `1`/`0` | 发送缓冲区满时丢包而不阻塞，默认 `0` |
| `VLINK_DDS_LESS_MEMORY` | `1`/`0` | 低内存使用模式 |
| `VLINK_DDS_DEBUG` | `1`/`0` | 启用 DDS 调试日志 |
| `VLINK_DDS_BIND` | 字符串 | 将所有 `dds://` 整体重定向到某实现：`dds`（Fast-DDS）、`ddsf`（`dds` 的别名）、`ddsc`（CycloneDDS）、`ddsr`（RTI Connext） |
| `VLINK_DDS_EVENT_QOS` / `_METHOD_QOS` / `_FIELD_QOS` | 字符串 | 三种模型的默认 QoS 配置，URL `?qos=profile` 优先级更高，见 [QoS 配置](05-qos.md) |
| `VLINK_FASTDDS_QOS_FILE` | 文件路径 | Fast-DDS QoS XML 路径 |
| `VLINK_CYCLONEDDS_URI` | URI | CycloneDDS 配置 URI |

Fast DDS 纯 TCP（`dds.tcp=1`、`dds.udp=0`）或 TLS 静态发现至少需要一端监听已知端口。例如，监听端在初始化前设置节点属性 `dds.tcp.port=5100`，连接端设置 `dds.peer=192.168.1.100:5100`。默认端口为 `0`，由系统分配。绑定多个 IPv4 地址时应指定固定端口，使每个接口的监听端口与公告一致。同机独立 participant 应使用不同的固定端口。

`ddsc://` 的 `VLINK_DDS_MULTICAST_IP`（或节点属性 `dds.multicast.ip`）只控制组播范围：空值仅允许 SPDP 发现组播，非空允许全部组播，不采用填写的地址或列表。

```bash
export VLINK_DDS_BIND=ddsc
export VLINK_DDS_IP="192.168.1.100,192.168.1.101"
```

### 🧠 13.24 共享内存传输（SHM / SHM2）

| 变量 | 类型 | 说明 |
| --- | --- | --- |
| `VLINK_SHM_DEBUG` | `1`/`0` | 启用 `shm://`（Iceoryx）调试日志 |
| `VLINK_SHM_DEPTH` | 数字 | `shm://` 缓冲深度 |
| `VLINK_SHM2_DEBUG` | `1`/`0` | 启用 `shm2://`（Iceoryx2）调试日志 |
| `VLINK_SHM2_DEPTH` | 数字 | `shm2://` 缓冲深度 |
| `VLINK_SHM2_CONFIG` | 文件路径 | Iceoryx2 配置文件路径 |
| `VLINK_SHM2_NOTIFY_EVERY` | 数字 | 每 N 条消息通知一次消费者（默认 `1`）；仅在 `wait <= 0` 时生效，`wait > 0` 时逐条通知以避免等待超时 |

共享内存后端依赖共享内存守护进程，推荐经 `vlink-proxy -l 3` 按默认内存策略内嵌启动，详见 [可观测性](12-observability.md)。

### 🚌 13.25 其他后端

#### 13.25.1 zenoh://

多值列表以逗号或空格分隔；`zenoh-pico` 下 `VLINK_ZENOH_LISTEN` 仅取首个端点。zenoh-c 的解析优先级为 JSON5 配置文件 < `VLINK_ZENOH_*` 环境变量 < `ZenohTransport::set_global_property()` < URL/显式 `ZenohTransport` < 节点 `set_property()`；未设置的环境变量不会覆盖配置文件已有值。

| 变量 | 类型 | 说明 |
| --- | --- | --- |
| `VLINK_ZENOH_CONFIG` | 文件路径 | Zenoh JSON5 配置文件（仅 zenoh-c） |
| `VLINK_ZENOH_DEBUG` | `1`/`0` | 启用 Zenoh runtime 调试日志（默认 `0`，仅 zenoh-c 构建生效） |
| `VLINK_ZENOH_DOMAIN` | 数字 | Zenoh Domain ID |
| `VLINK_ZENOH_MODE` | 字符串 | 运行模式；未设置时沿用后端配置（zenoh-c 默认 `peer`，pico 默认 `client`）；pico 仅支持 `peer`/`client` |
| `VLINK_ZENOH_IP` | IP 列表 | 连接地址简写，自动补传输协议和端口 7447；与 DDS 的本地网卡配置含义不同 |
| `VLINK_ZENOH_PEER` | 端点列表 | 完整连接端点，例如 `tcp/192.168.1.100:7447`；可明确指定协议和端口 |
| `VLINK_ZENOH_LISTEN` | 端点列表 | 本地监听端点，例如 `tcp/0.0.0.0:7447` |
| `VLINK_ZENOH_MULTICAST` / `_MULTICAST_IF` / `_MULTICAST_TTL` | 地址 / 字符串 / 数字 | 组播地址 / 网卡 / TTL；pico 的 peer 组播需要网卡且不支持 TTL |
| `VLINK_ZENOH_GOSSIP` | `1`/`0` | Gossip 发现；未设置时沿用配置（仅 zenoh-c） |
| `VLINK_ZENOH_ALLOWED_LOCALITY` | 字符串 | 允许通信来源：`local`（仅会话内）/ `remote`（仅远端）/ 其它视作 `any`（默认 `any`），仅带 `Z_FEATURE_UNSTABLE_API` 的 zenoh-c |
| `VLINK_ZENOH_RX_BUF` / `_MAX_MSG` | 数字 | 接收缓冲 / 最大消息大小（仅 zenoh-c） |
| `VLINK_ZENOH_TX_QUEUE_DATA` / `_TX_QUEUE_RT` | 数字 | 数据 / 实时发送队列深度（仅 zenoh-c，1–16） |
| `VLINK_ZENOH_LOWLATENCY` / `_QOS` / `_COMPRESSION` | `1`/`0` | 低延迟 / QoS / 压缩开关（仅 zenoh-c） |
| `VLINK_ZENOH_TIMESTAMPS` | `1`/`0` | Zenoh 原生时间戳开关（zenoh-c / pico） |
| `VLINK_ZENOH_EVENT_QOS` / `_METHOD_QOS` / `_FIELD_QOS` | 字符串 | 三种模型默认 QoS 配置 |
| `VLINK_ZENOH_BATCH_ENABLED` / `_BATCH_TIME_LIMIT_MS` | 布尔 / 数字 | 批量发送开关与聚合时窗（仅 zenoh-c） |
| `VLINK_ZENOH_SHM` / `_SHM_MODE` / `_SHM_SIZE` / `_SHM_THRESHOLD` / `_SHM_LOAN_THRESHOLD` / `_SHM_BLOCKING` | 见说明 | Zenoh 共享内存：开关、初始化模式、池大小、自动提升阈值、loan 阈值、满池是否阻塞；需带 unstable SHM 的 zenoh-c |

同名节点属性使用 `zenoh.*` 键（如 `zenoh.mode`、`zenoh.peer`、`zenoh.listen`、`zenoh.qos`、`zenoh.batch_enabled`）；通用 `qos`、`depth` 属性会更新 endpoint 配置。节点属性须配合 `InitType::kWithoutInit` 在显式 `init()` 前设置。异步 Server reply 的已克隆 query 保留期限由 `zenoh.deferred_timeout_ms` 控制，默认 60000 毫秒；客户端有限调用超时更短时采用更短值，无限调用不设置回收期限。zenoh-pico 仅消费 mode、IP/peer/listen、multicast 及其编译特性可表达的子集；TLS 需 `Z_FEATURE_LINK_TLS=1`，SHM 不支持，其他不支持项会被忽略或给出警告。

```bash
export VLINK_ZENOH_CONFIG=/etc/vlink/zenoh.json5
export VLINK_ZENOH_PEER="tcp/192.168.1.100:7447"
export VLINK_ZENOH_SHM=1
```

常见部署可直接选择以下配置，应用继续使用原有 `zenoh://业务地址`：

```bash
# 同一局域网自动发现：选择本地组播网卡，无需同时指定组播地址
export VLINK_ZENOH_MODE=peer
export VLINK_ZENOH_MULTICAST_IF=eth0

# 连接指定 router：在另一部署配置中使用完整端点
export VLINK_ZENOH_MODE=client
export VLINK_ZENOH_PEER="tcp/192.168.1.100:7447"
```

环境变量应在进程启动前设置，后端会缓存读取结果。zenoh-c 可单独设置组播网卡或 TTL，未指定的组播地址沿用原配置；URL 的 `#tcp`、`#udp` 等显式传输片段会关闭组播发现。pico 的 `#tcp`/`#tls` 须配合 `_PEER`、`_IP` 或 `_LISTEN`，不会自动开启监听；`_LISTEN` 必须使用非零端口，同主机不同 TCP session 应配置不同监听端口。需要跨 zenoh-c/pico 复用部署配置时，连接地址优先使用完整 `_PEER` 端点。

#### 13.25.2 mqtt://

解析优先级：`默认值 < 环境变量（VLINK_MQTT_*） < 全局属性（MqttTransport::set_global_property） < URL/显式 MqttTransport（#fragment、?domain=、?qos=） < 节点属性（set_property，配合 InitType::kWithoutInit 在 init() 前设置）`。TLS 证书、主机名校验与加密套件复用通用 `ssl.*` / `VLINK_SSL_*`（支持全局属性与节点属性，Paho 具备 `verify` 字段时 `ssl.verify` 同时控制证书链与主机名校验）；未知 `mqtt.*` 属性会告警并忽略。全局属性空字符串视为未设置（不覆盖环境变量），节点属性空字符串可清除上层 `mqtt.*` 覆盖（`mqtt.domain`/`mqtt.qos` 回退至 URL/构造参数，`ssl.*` 按通用 `SslOptions` 环境变量回退）。密码不输出到日志，MQTT 传输日志与 `MqttTransport` 输出会对 Broker URI 脱敏。

| 环境变量 | 节点/全局属性 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `VLINK_MQTT_BROKER` | `mqtt.broker` | `tcp://localhost:1883` | Broker 连接 URI（支持 `tcp://`/`ssl://`/`tls://`/`mqtts://`/`ws://`/`wss://`）；`#fragment` 覆盖全局与环境变量，节点 `mqtt.broker` 优先级最高 |
| `VLINK_MQTT_CLIENT_ID` | `mqtt.client_id` | 自动生成 | 精确客户端 ID（未设置时自动生成 `vlink_mqtt_<domain>_<12位随机UUID>`；显式设置时原样使用，多进程共用环境配置时应留空或按进程分配不同值；同进程内对同一 Broker 复用同一显式 ID 时会话参数应保持一致） |
| `VLINK_MQTT_USERNAME` | `mqtt.username` | 空 | Broker 认证用户名 |
| `VLINK_MQTT_PASSWORD` | `mqtt.password` | 空 | Broker 认证密码 |
| `VLINK_MQTT_DOMAIN` | `mqtt.domain` | `0` | 非负域 ID，参与会话隔离和普通报文匹配，`#raw` 不按域过滤报文 |
| `VLINK_MQTT_QOS` | `mqtt.qos` | `1` | MQTT QoS 级别（`0`/`1`/`2`） |
| `VLINK_MQTT_CLEAN_SESSION` | `mqtt.clean_session` | `true` | 清理会话标志 |
| `VLINK_MQTT_KEEPALIVE` | `mqtt.keepalive` | `60` | 心跳保活间隔（秒，`0`–`65535`） |
| `VLINK_MQTT_CONNECT_TIMEOUT` | `mqtt.connect_timeout` | `5` | 建连超时（秒，`> 0`） |
| `VLINK_MQTT_AUTO_RECONNECT` | `mqtt.auto_reconnect` | `true` | 建连失败或断线后是否自动重连 |
| `VLINK_MQTT_RECONNECT_INTERVAL_MS` | `mqtt.reconnect_interval_ms` | `1000` | 首次重连与指数退避基准间隔（毫秒，`>= 10`） |
| `VLINK_MQTT_RECONNECT_MAX_INTERVAL_MS` | `mqtt.reconnect_max_interval_ms` | `30000` | 指数退避最大间隔上限（毫秒，不小于基准间隔） |
| `VLINK_MQTT_RECONNECT_MAX_RETRIES` | `mqtt.reconnect_max_retries` | `0` | 后台重连连续失败最大次数（`0` 表示无限重试；建连并恢复订阅成功后自动清零） |
| — | `mqtt.retained` | `false` | 设置 MQTT 发布报文的 RETAIN 标志（仅作用于 `Publisher`/`Setter`，不用于 RPC 请求与响应；Broker 仅对新的底层订阅重放保留消息，未发出新的底层 SUBSCRIBE 时不会重复触发重放） |
| — | `mqtt.will.topic` | 空 | 遗嘱消息（LWT）主题（非空时启用 LWT） |
| — | `mqtt.will.payload` | 空 | 遗嘱消息载荷（按长度透传，支持二进制与空载荷，上限 65535 字节） |
| — | `mqtt.will.qos` | `0` | 遗嘱消息 QoS（`0`/`1`/`2`） |
| — | `mqtt.will.retained` | `false` | 遗嘱消息保留标志 |

说明：会话按解析后的有效 `domain` 与规范化会话配置在 `MqttFactory` 进程连接池内复用，并在进程退出或工厂清理时统一断开销毁；`mqtt.qos`、`mqtt.retained` 与 URL `#raw` 为端点级属性，不参与会话隔离键，因此同域同会话配置下开启 `mqtt.retained` 或 `#raw` 的端点仍与普通端点复用同一条 TCP 连接。MQTT 载荷默认携带 32 字节 `MqttHeader`；添加 `#raw`（支持与 Broker 片段通过 `#` 或 `,` 组合，如 `#tcp://ip:1883#raw`、`#raw,tcp://ip:1883`、`#127.0.0.1:1883#raw`）时，`Publisher`/`Subscriber`/`Setter`/`Getter` 省略头部以兼容第三方标准 MQTT 客户端（接收端大载荷在多订阅/事件循环派发时复用底层缓冲；`#raw` 保持原主题不追加 `_<domain>` 后缀，并忽略 `?event=` 过滤与延迟/丢包统计；`Server`/`Client` RPC 不支持 `#raw` 并保留 `MqttHeader`）。普通模式（非 `#raw`）下不允许非零 `domain` 搭配末级通配符 `+`/`#`；由于 URL 语法以 `#` 起始片段，订阅多级通配符 `#` 需直接构造 `MqttTransport("sensors/#", ...)`；发布/RPC 主题与 `mqtt.will.topic` 不允许包含 `+`/`#` 通配符。接收回调内（含绑定 `MessageLoop` 的异步回调）可调用 `MqttTransport::current_message_info()` 读取当前消息的原生 `topic`（通配符订阅下为实际命中的完整主题）、`qos`、`retained` 与 `dup`；回调外返回 `nullptr`，其中 `topic` 视图仅在回调执行期间有效。

#### 13.25.3 someip:// / osomeip:// / vsomeip://

| 变量 | 类型 | 说明 |
| --- | --- | --- |
| `VLINK_SOMEIP_BIND` | `someip` / `osomeip` / `vsomeip` | 运行时覆盖 `someip://`、`osomeip://`、`vsomeip://` 的底层后端 |
| `VLINK_SOMEIP_REMAP` | 文件路径 | 两个后端共用的独立 topic 映射 JSON，如 `{"hal/imu":"0x1234/1/0x8010"}`（亦支持带 `someip://`/`osomeip://`/`vsomeip://` 前缀或 `?groups=&event=` 查询写法）；优先于配置文件中的 `"mappings"` 数组。解析 URL 时按完整 topic 匹配，调用方附带的查询参数与 `#tcp`/`#udp` 片段覆盖映射值 |
| `VLINK_SOMEIP_CFG` | 文件路径 | OpenSOMEIP JSON 配置文件路径（示例：`src/transports/someip/etc/someip_config.json` 与 `someip_mappings_config.json`），支持内置 `"mappings"` 数组及其逐服务参数 |
| `VLINK_SOMEIP_TRANSPORT` | `udp` / `tcp` | OpenSOMEIP L4 传输协议 |
| `VLINK_SOMEIP_LOCAL_IP` | IPv4 地址 | OpenSOMEIP 本地绑定地址 |
| `VLINK_SOMEIP_LOCAL_PORT` | 端口号 | OpenSOMEIP 本地端口覆盖 |
| `VLINK_SOMEIP_REMOTE_IP` | IPv4 地址 | OpenSOMEIP 远端对端地址 |
| `VLINK_SOMEIP_REMOTE_PORT` | 端口号 | OpenSOMEIP 远端对端端口覆盖 |
| `VLINK_SOMEIP_CLIENT_ID` | 整数 | OpenSOMEIP 客户端 ID 覆盖 |
| `VLINK_SOMEIP_INTERFACE_VERSION` | 整数 | OpenSOMEIP 接口主版本号 |
| `VLINK_SOMEIP_SD` | `true` / `false` | 是否启用 OpenSOMEIP 标准服务发现（SD） |
| `VLINK_SOMEIP_SD_MULTICAST_IP` | IPv4 组播地址 | OpenSOMEIP SD 组播地址（默认 `224.224.224.245`） |
| `VLINK_SOMEIP_SD_MULTICAST_PORT` | 端口号 | OpenSOMEIP SD UDP 端口（默认 `30490`） |
| `VLINK_SOMEIP_E2E` | `true` / `false` | 是否启用 OpenSOMEIP E2E 保护 |
| `VLINK_SOMEIP_E2E_DATA_ID` | `0`–`65535`（支持 `0x`） | E2E Data ID（缺省绑定当前 Service ID） |
| `VLINK_SOMEIP_E2E_CRC` | `true` / `false` | 是否启用 E2E CRC 校验（默认 `true`，非法值告警并保持默认） |
| `VLINK_SOMEIP_E2E_CRC_TYPE` | `0`/`1`/`2` 或 `crc8`/`crc16`/`crc32` | OpenSOMEIP Basic Profile CRC 位宽（`0`/8 位、`1`/16 位默认、`2`/32 位） |
| `VLINK_SOMEIP_E2E_OFFSET_BITS` | 默认构建 `64`–`576`，按 8 位对齐 | E2E 头偏移位（默认 `64`；超出 `64` 位的前缀字节发送端填零、接收端剥离） |
| `VLINK_VSOMEIP_CFG` | 文件路径或目录 | vsomeip 原生 JSON 配置文件或目录路径（示例：`src/transports/vsomeip/etc/vsomeip_config.json`），设置时优先于 `VSOMEIP_CONFIGURATION` |

生效边界与节点属性（`set_property` / `SomeipTransport::set_global_property`）：

- 配置文件选择（互斥取其一）：`节点 someip.cfg > 进程默认 JSON（VLINK_SOMEIP_CFG / SomeipTransport::load_global_config_file）`。`someip.cfg`（别名 `osomeip.cfg`）为**节点级属性**（通过句柄 `set_property("someip.cfg", path)` 配合 `InitType::kWithoutInit` 在 `init()` 前设置，仅作用于该节点且不污染其他节点）；进程级配置与命名 URL 映射的 `mappings[]` 解析使用 `VLINK_SOMEIP_CFG` 或 `SomeipTransport::load_global_config_file()`。
- 字段覆盖优先级：
  - 未指定节点 `someip.cfg`：`默认值 < 进程默认 JSON < 环境变量（VLINK_SOMEIP_*） < 全局属性 < URL 片段（#tcp / #udp）或全局映射 protocol < 节点属性`；
  - 指定节点 `someip.cfg`：`默认值 < 节点 someip.cfg < URL 片段（#tcp / #udp）或全局映射 protocol < 同节点其余属性`（隔离全局配置、全局属性与 `VLINK_SOMEIP_*` 环境变量）。
  属性支持 `someip.*` 与 `osomeip.*` 前缀，布尔与协议值大小写不敏感。
- topic 映射优先级：`OpenSOMEIP 配置文件 "mappings"（VLINK_SOMEIP_CFG / SomeipTransport::load_global_config_file） < 环境变量文件（VLINK_SOMEIP_REMAP） < 调用方 URL 的 ?query 与 #tcp/#udp 片段`。`vsomeip://` 的命名 URL 映射使用 `VLINK_SOMEIP_REMAP`。
- `vsomeip` 远端通信需配置对应的 `reliable` 或 `unreliable` 端口。vsomeip3 的事件配置优先（`is_reliable=true` 对应 `#tcp`，`false` 对应 `#udp`）。同一事件组的协议须一致，共享同一事件的节点须使用相同片段并与事件配置一致。
- `VLINK_SOMEIP_LOCAL_PORT` / `VLINK_SOMEIP_REMOTE_PORT` 为进程级覆盖，仅建议单服务调试使用；多服务端口映射请使用 `VLINK_SOMEIP_CFG` 的 `services[]`、`mappings[]` 或节点 `set_property()`。
- 节点属性完整键集合：`someip.cfg`（仅节点级）、`someip.transport`、`someip.local_ip`、`someip.local_port`、`someip.remote_ip`、`someip.remote_port`、`someip.client_id`、`someip.interface_version`、`someip.tcp.magic_cookies`、`someip.sd.enabled`、`someip.sd.multicast_ip`、`someip.sd.multicast_port`、`someip.sd.ttl`、`someip.sd.cyclic_offer_delay`、`someip.sd.initial_delay_min`、`someip.sd.initial_delay_max`、`someip.sd.repetitions_base_delay`、`someip.e2e.enabled`、`someip.e2e.data_id`、`someip.e2e.crc`、`someip.e2e.crc_type`、`someip.e2e.offset_bits`。

**OpenSOMEIP JSON 配置文件（`VLINK_SOMEIP_CFG` / 节点 `someip.cfg`）详解**：

通过 `VLINK_SOMEIP_CFG=/path/to/someip_config.json`、代码调用 `SomeipTransport::load_global_config_file(path)` 或节点句柄 `set_property("someip.cfg", path)` 加载（提供两种模板示例：全局+`services[]` 风格见 `src/transports/someip/etc/someip_config.json`，逐映射明细风格见 `src/transports/someip/etc/someip_mappings_config.json`）。配置支持三类写法并按顺序叠加：**vsomeip 兼容字段 < 顶层原生字段 < `opensomeip` 命名空间字段**，适合单配置文件同时管理全局默认参数与多服务端口映射：

1. **顶层原生字段**（也可放入 `"opensomeip": { ... }` 子对象中覆盖顶层同名键）：

| JSON 字段 | 类型 / 单位 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `transport` | `udp` / `tcp`（或 `unreliable` / `reliable`） | `udp` | 默认 L4 传输协议，大小写不敏感 |
| `local_ip` | IPv4 字符串 | `127.0.0.1` | 本端业务绑定 IP，同时作为 SD 组播出口网卡地址 |
| `local_port` | `0`–`65535` | Server 按服务哈希推导；Client `0`（临时端口） | 本端固定端口；Server 填 `0` 回退至 `services[]` 或默认端口推导 |
| `remote_ip` | IPv4 字符串 | `127.0.0.1` | 非 SD 模式下客户端连接的目标 IP |
| `remote_port` | `0`–`65535` | 同服务端口 | 非 SD 模式下客户端连接的目标端口；SD 模式下由 Offer 覆盖 |
| `client_id` | `0`–`65535`（支持 `0x` 十六进制） | `0`（自动按 PID 派生非零奇数） | SOME/IP 请求头 Client ID |
| `interface_version` | `0`–`255` | `0` | SOME/IP 协议接口主版本号（与对端服务一致） |
| `sd.enabled` | 布尔 | `false` | 是否启用标准 SOME/IP-SD 服务发现（与 `vsomeip` 互通时须为 `true`） |
| `sd.multicast_ip` | IPv4 组播地址 | `224.224.224.245` | SD 组播地址，须为合法 IPv4 组播段，否则自动回退关闭 SD |
| `sd.multicast_port` | `1`–`65535` | `30490` | SD UDP 端口（组播与单播共用） |
| `sd.ttl` | 秒（`1`–`16777215`） | `3600`（样例 JSON 为 `3`） | Offer 与 SubscribeEventgroup 租约时长；客户端按 `max(ttl/2, 500ms)` 自动续约，UDP 服务端按订阅报文实际 TTL 清理静默离线订阅者 |
| `sd.cyclic_offer_delay` | 毫秒（`0`–`3600000`） | `30000`（样例 JSON 为 `2000`） | 服务端周期发送 OfferService 的间隔 |
| `sd.initial_delay_min` | 毫秒（`0`–`60000`） | `0`（样例 JSON 为 `10`） | 服务端首次 Offer 随机退避下限 |
| `sd.initial_delay_max` | 毫秒（`0`–`60000`） | `100` | 服务端首次 Offer 随机退避上限（不小于 `initial_delay_min`） |
| `sd.repetitions_base_delay` | 毫秒（`0`–`60000`） | `2000`（样例 JSON 为 `200`） | 服务端初始重复阶段 Offer 的指数退避基数 |
| `e2e.enabled` | 布尔 | `false` | 是否启用 OpenSOMEIP E2E Basic Profile 保护 |
| `e2e.data_id` | `0`–`65535`（支持 `0x`） | 当前 Service ID | 保护数据标识，可按服务/节点独立指定（共享同一监听端口的节点须保持一致的有效 E2E 参数；JSON 中按服务配置 E2E 请写在 `mappings[]`，`services[]` 不解析 E2E 字段） |
| `e2e.crc` | 布尔 | `true` | 是否启用 CRC 校验（非空非法值告警并保持默认值） |
| `e2e.crc_type` | `0`/`1`/`2` 或 `crc8`/`crc16`/`crc32` | `1`（16 位） | OpenSOMEIP Basic Profile CRC 位宽（`0`=8 位、`1`=16 位、`2`=32 位） |
| `e2e.offset_bits` | 默认构建 `64`–`576`，按 8 位对齐 | `64` | E2E 头偏移位（默认编译期前缀上限 64 字节；发送端填零、接收端剥离） |

2. **`services[]` 逐服务配置**（按 `(service, instance)` 精确匹配，多服务推荐用法）：

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `service` / `instance` | 整数或 `"0x..."` 字符串 | 必填；Service ID 与 Instance ID |
| `unicast` | IPv4 字符串 | 可选；覆盖该服务的本端/对端单播 IP |
| `protocol` | `udp` / `tcp` / `unreliable` / `reliable` | 可选；显式指定该服务协议，缺省时按 `unreliable`/`reliable` 字段推导 |
| `unreliable` | 端口号或 `{"port": N}` | UDP 服务端口 |
| `reliable` | 端口号或 `{"port": N, "enable-magic-cookies": bool}` | TCP 服务端口；对象形式支持开启 SOME/IP TCP Magic Cookies |

3. **`mappings[]` 结构化 URL 映射数组**（仅 OpenSOMEIP 配置文件支持；`opensomeip.mappings` 按 `url` 覆盖顶层同名条目并按最终出现顺序合并服务参数，`VLINK_SOMEIP_REMAP` 环境变量优先级更高）：

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `url` | 字符串 | 是 | 业务 URL（如 `"someip://hal/imu"`、`"osomeip://hal/imu"` 或 `"hal/imu"`，自动剥离 SOME/IP scheme，不含 `?`/`#`） |
| `service` / `instance` | 16 位整数或 `"0x..."` 字符串 | 是 | 非零 Service ID 与 Instance ID |
| `method` | 16 位整数或 `"0x..."` 字符串 | 是 | 统一接口 ID（RPC Method ID 或 Event/Field ID） |
| `groups` | 16 位整数/字符串数组 | 否 | Event Group ID 列表（如 `["0x0001", "0x0002"]`）；省略或为空数组时按 `{method}` 默认成组（`0xFFFF` 回退 `1`），调用方 `?groups=` 可覆盖 |
| `field` | 布尔 | 否 | 是否为 SOME/IP Field；省略时由节点角色推导（`Setter`/`Getter` 默认 `true`），调用方 `?field=` 可覆盖 |
| `protocol` | `udp` / `tcp` | 否 | 该命名 URL 的传输协议，调用方 `#tcp`/`#udp` 片段可覆盖 |
| 顶层原生参数（`transport`、`local_ip`、`local_port`、`remote_ip`、`remote_port`、`client_id`、`interface_version`、`sd`、`e2e`） | 同上表 1 | 否 | 逐条目覆盖根级与 `services[]` 参数，按该条目的 `(service, instance)` 生效（同 SD 域内 Offer 周期、首次延迟与重复退避由该域首个服务确定） |

4. **兼容 `vsomeip.json` 字段**（可直接复用既有 vsomeip 配置中的核心字段）：

- `unicast` → 映射为 `someip.local_ip`；
- `applications[]` → 按当前进程名匹配 `name`，将其 `id` 映射为 `someip.client_id`；
- `service-discovery` 对象中的 `enable` / `multicast` / `port` / `ttl` / `cyclic_offer_delay` / `initial_delay_min` / `initial_delay_max` / `repetitions_base_delay` → 自动映射为对应的 `someip.sd.*` 属性；
- `e2e.e2e_enabled` → 映射为 `someip.e2e.enabled`。

```json
{
  "transport": "udp",
  "local_ip": "10.200.0.2",
  "interface_version": 1,
  "sd": {
    "enabled": true,
    "multicast_ip": "224.224.224.245",
    "multicast_port": 30490,
    "ttl": 3,
    "cyclic_offer_delay": 2000,
    "initial_delay_min": 10,
    "initial_delay_max": 100,
    "repetitions_base_delay": 200
  },
  "e2e": { "enabled": false },
  "services": [
    { "service": "0x1234", "instance": "0x0001", "unreliable": 30509 },
    { "service": "0x5678", "instance": "0x0001", "reliable": { "port": 30510, "enable-magic-cookies": true } }
  ],
  "mappings": [
    {
      "url": "someip://hal/imu",
      "service": "0x1234",
      "instance": "0x0001",
      "method": "0x8010",
      "groups": ["0x0001"],
      "field": false,
      "protocol": "udp"
    },
    {
      "url": "someip://chassis/ctrl",
      "service": "0x5678",
      "instance": "0x0001",
      "method": "0x0001",
      "protocol": "tcp"
    }
  ]
}
```

#### 13.25.4 SSL / TLS

适用于启用 TLS 的连接，包括 `mqtt://`、`dds://`、`ddsc://`、`ddsr://`、`zenoh://`；与 13.6.3 的 `vlink_ssl_options_t` 一一对应，作为其全局兜底。

| 变量 | 类型 | 说明 |
| --- | --- | --- |
| `VLINK_SSL_VERIFY` | `1`/`0` | 是否验证服务器证书；DDSR 设置为 `0` 时告警并保留校验 |
| `VLINK_SSL_CA` | 文件路径 | CA 证书路径 |
| `VLINK_SSL_CERT` | 文件路径 | 客户端证书路径 |
| `VLINK_SSL_KEY` | 文件路径 | 客户端私钥路径 |
| `VLINK_SSL_KEY_PASS` | 字符串 | 私钥密码 |
| `VLINK_SSL_SNI` | 字符串 | TLS SNI 主机名 |
| `VLINK_SSL_CIPHERS` | 字符串 | 允许的密码套件列表 |

### 🧬 13.26 第三方与外部变量

底层 DDS、SOME/IP 等中间件仍尊重各自原生环境变量，VLink 不予拦截。常见者包括 `FASTDDS_DEFAULT_PROFILES_FILE`、`FASTDDS_BUILTIN_TRANSPORTS`、`FASTDDS_STATISTICS`、`CYCLONEDDS_URI`、`VSOMEIP_CONFIGURATION`、`VSOMEIP_APPLICATION_NAME`，以及 Iceoryx 的 `IOX_ROUDI_CONFIG`、`IOX_RUNTIME_PATH`、`IOX_LOG_LEVEL`。其语义与默认值以各上游中间件文档为准。

**Bag 录制**（API 见 [录制与回放](09-recording.md)）：`VLINK_BAG_PATH`（文件路径，设置后启用全局录制，按后缀选择写入器——`.vdb`/`.vdbx` 数据库或 `.vcap`/`.vcapx` MCAP，后缀不支持则不启用）、`VLINK_BAG_TAG`（录制会话标签名）、`VLINK_BAG_DRIVE_CLOCK`（置 `1` 时使 `BagReader` 回放默认以 `kSim` 模式驱动进程 `vlink::Clock`）。

**Launcher**（详见 [Launcher 模块编排](16-launcher.md)）：`VLINK_LAUNCHER_URL_PREFIX`（内部管控与心跳通道 URL 前缀，默认 `dds://`，编译裁剪 DDS 时自动回退可用后端，支持 `shm://`/`shm2://`/`zenoh://` 及自定义路径前缀）、`VLINK_LAUNCHER_{ANNOUNCE,STATUS,CONTROL,NOTIFY}_URL`（4 条内部通道可选完整 URL 覆盖，默认为空）、`VLINK_LAUNCHER_LOG_URL`（`vlink-launcher_log` 明文日志转发目标 URL）、`VLINK_LAUNCHER_DOMAIN`（内部通道域 ID `0..255`）、`VLINK_LAUNCHER_NATIVE`（回环绑定开关，默认 `1`）、`VLINK_LAUNCHER_SECURITY`（内部通道加密开关，启用 `VLINK_ENABLE_SECURITY` 时默认 `1`）、`VLINK_LAUNCHER_KEY`（内部安全通道密钥）、`VLINK_LAUNCHER_ALLOW_IP` / `VLINK_LAUNCHER_PEER_IP`（本机绑定地址与对端 IP / Zenoh 端点列表）、`VLINK_LAUNCHER_PROXY` / `VLINK_LAUNCHER_USE_IOX`（内嵌 `ProxyServer` 与 Iceoryx RouDi 开关）、`VLINK_LAUNCHER_PLUGIN_DIR`（额外模块插件搜索目录）、`VLINK_LAUNCHER_HOST_BIN`（覆写宿主程序 `vlink-launcher` 路径）、`VLINK_LAUNCHER_CGROUP_ROOT`（Linux 委托 cgroup v2 根目录）、`VLINK_LAUNCHER_MODE`（默认调度模式 `single`/`multi`/`deterministic`）、`VLINK_LAUNCHER_QUEUE`（默认调度队列 `normal`（别名 `fifo`）/`lockfree`/`priority`）、`VLINK_LAUNCHER_START_TIMEOUT_MS`（默认启动握手超时，单位 ms）、`VLINK_LAUNCHER_STOP_TIMEOUT_MS`（默认优雅停机超时，单位 ms）。

**基准**　仅 `vlink-bench` 的 `process` 模式生效，用于覆盖子进程协调超时，单位毫秒：`VLINK_BENCH_READY_TIMEOUT_MS`（默认 30000）、`VLINK_BENCH_START_TIMEOUT_MS`（15000）、`VLINK_BENCH_MEASURE_BUFFER_MS`（10000）、`VLINK_BENCH_CLEANUP_TIMEOUT_MS`（3000）。

**交叉编译**　仅 CMake 配置阶段读取，对运行时无影响：`VKIT_HOST_PLATFORM`（宿主平台）/`VKIT_PLATFORM`（目标平台）、`CROSS_COMPILE_PREFIX`、`CC`/`CXX`、`LINUX_INSTALL_PREFIX`、`SYSROOT`、`ANDROID_NDK`/`ANDROID_INSTALL_PREFIX`、`DARWIN_INSTALL_PREFIX`、`QNX_HOST`/`QNX_TARGET`/`QNX_INSTALL_PREFIX`、`WIN32_INSTALL_PREFIX`、`OE_CMAKE_TOOLCHAIN_FILE`，以及代码生成器路径 `VLINK_DDSGEN_PROGRAM`/`VLINK_PROTOC_PROGRAM`/`VLINK_FLATC_PROGRAM`。

**示例自定义变量**　官方示例（helloworld、ping_pong 等）读取各自的 `METHOD_TRANSPORT`/`EVENT_TRANSPORT`/`METHOD_URL` 等变量选择后端。下图描述示例读取环境变量并在缺省时回退默认值的流程。完整清单与运行命令见 [快速开始](01-started.md)。

![环境变量加载流程](images/env-var-loading.png)

### 👁️ 13.27 设置与查看

环境变量可按部署形态在不同层级注入：

```bash
export VLINK_LOG_LEVEL=1 && ./my_app           # 当前 Shell 会话
VLINK_LOG_LEVEL=3 VLINK_DDS_BIND=ddsc ./my_app # 单次命令前缀
echo 'export VLINK_LOG_LEVEL=2' >> ~/.bashrc   # 持久写入 Shell 配置
docker run -e VLINK_LOG_LEVEL=1 -e VLINK_DDS_IP=192.168.1.100 my_image  # 容器
```

systemd Service 在 `[Service]` 段以 `Environment="VLINK_LOG_LEVEL=3"` 注入。

查看当前生效值使用 `vlink-check env`：

```bash
vlink-check env       # 列出内置清单中各变量的当前值
vlink-check env -b    # 仅显示已设置的变量
```

`vlink-check env` 的清单按编译时启用的后端和工具裁剪显示，例如未启用 Zenoh 时不列 `VLINK_ZENOH_*`；未列出并不代表运行时不读取该变量。

---

## 📚 相关文档

- [通信模型](02-communication.md) —— 事件 / 方法 / 字段三种模型语义
- [消息序列化](03-serialization.md) —— 消息序列化类型族与机制
- [传输后端与 URL](04-transport.md) —— 传输后端、URL 与后端切换
- [QoS 配置](05-qos.md) —— QoS profile、可靠性与历史深度
- [安全加密](07-security.md) —— 安全加密算法与字段含义
- [基础库](08-base-library.md) —— base 库组件（含日志后端总览）
- [录制与回放](09-recording.md) —— 录制 / 回放与 Bag 插件
- [CLI 工具](10-cli-tools.md) —— 命令行工具与运行时诊断
- [数据可视化](11-visualization.md) —— Foxglove / Rerun 可视化对接
- [可观测性](12-observability.md) —— 代理层、插件加载与节点发现
- [快速开始](01-started.md) —— `examples/` 可运行示例与自定义变量
- [参考](14-reference.md) —— 环境变量与 API 速查全表
