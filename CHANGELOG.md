# 🗒️ 更新日志

## v2.6.0 (2027/01/10)

### 新增功能

- **仿真时钟** C++ 和 Python 新增 `Clock`，支持暂停、步进、变速和外部时钟插件。`MessageLoop` 可用 `set_sim_lock(true)` 跟随仿真时间，`LauncherScheduler` 和 `TriggerRecorder` 默认开启。
- **时间对齐** C++ 和 Python 新增 `TimeSynchronizer`，支持多路消息精确匹配和近似滑窗对齐，可直接绑定 `Subscriber` 和 `Getter`。
- **仿真录放** 录制时间戳可跟随仿真时间，回放可用 `set_drive_clock(true)` 驱动进程时钟。`kEpochStart` 支持显式零起点，`has_start_timestamp()` 可判断起点是否有效。
- **`vlink-parse`** 支持按 FlatBuffers 嵌套字段和数组下标过滤、导出、扫描和切片。

### 改进

- **基础库** `MessageLoop` 默认定时器上限从 100 提至 256，降低高频定时器抖动并减少任务分配与空闲唤醒。优化 `Bytes` 构造与拷贝移动、内存池、自旋锁、日志模板与 `FastStream`、压缩和 UTF-8 校验。
- **通信** 优化进程内直连 RPC、异步应答和 SOME/IP 编解码。新增 `Serializer::with_serialized_view()`，减少 FlatBuffers、安全通信和 C/Python 绑定的中间拷贝。
- **零拷贝** 复用创建和序列化缓冲区，优化点云降采样、Tensor 解析和 FastBuffer 资源查找。新增 `PointCloud::type_name()`。
- **录制** VDB 和 VCAP 默认压缩等级从 `3` 降至 `1`。分包和 VDB 容量限制按压缩前载荷计算。优化 VDB 稳态写入缓存、Bag 回放与游标读取及触发快照归并。
- **录制统计** `vlink-bag record` 按话题汇总接收、提交、超限、拒写和丢样数。`TriggerRecorder` 和 `vlink-trigger` 支持查看触发窗口帧数和间隔。
- **服务发现** 新端点按 20 ms 批量公告，保留 500 ms 全量心跳。回放起播时所有话题共用订阅匹配时限，已有匹配时为 250 ms，否则为 500 ms。
- **Launcher** `status`、`top` 和 C++ 查询接口新增组件处理与丢弃计数。优化单步调度、状态查询和日志批量写入。
- **构建** 仅支持 64 位目标，静态库默认启用 PIC，支持随包安装 `iox-roudi`。内置 toml++ 升至 3.5.3，`unordered_dense` 替换 robin-map。
- **发布** Debian 运行库改为 `libvlink2.6`。Linux 发行包可从版本标签发布，Python wheel 改由独立工作流发布。

### 修复

- **调度** 修复满队列替换时丢失任务、单工作线程阻塞自投递导致死锁、消息循环重入和协程访问已销毁循环的问题。
- **节点与代理** 节点重启后忽略旧回调。修复服务启动时漏接请求、进程内路由互扰、字段快照失效、Proxy 漏发及 URL 分隔符丢失的问题。
- **传输后端** SHM 和 SHM2 按监听状态启停服务，修正并发发送序号。修复 Windows 下 OpenSOMEIP UDP 丢包、Zenoh Pico 重订阅后发布失效和 MQTT 离线阻塞的问题。
- **录制回放** 修复分片校验、写入失败漏报、跳转与重启状态错乱及空包无限循环的问题。修正插件绑定冲突、VCAP 过滤失效和 `BagProcessor` 回调内析构问题。时钟回拨后重置触发窗口，自动命名的录制成功后才轮转旧文件。克隆、合并和查看时保留未知丢样率。
- **Launcher** 修复配置展开、工作线程校验和宿主超时继承问题。远端单元失败时及时返回，修正调度耗时统计。
- **C API** 同步调用异常转换为返回码，`vlink_reply` 仅可在当前请求回调内应答一次。
- **CLI** `vlink-eproto` 和 `vlink-efbs` 首次发布前最多等待 1 秒匹配订阅者，有限次发布和回放正常结束时等待可靠 DDS 确认。修正基准背压统计、报告和窄屏显示。
- **可视化** 修复 Viewer 时间精度、视频时间戳、标注缩放和解压失败后残留旧数据的问题。改善 Player 启停响应，修正 WebViz 桥接计时和离线转换错误报告。
- **构建** 修复 CMake 静态链接与交叉编译、vcpkg 经典模式依赖查找、Windows Conan 链接和 Debian 本地依赖打包问题。

## v2.5.1 (2026/12/20)

- **Linux 打包** 补齐发行版软件包的共享内存、Fast DDS、Cyclone DDS 和 SOME/IP 后端。
- **构建** 新增 Yocto 层，vcpkg 清单移至仓库根目录。手写 CDR 类型需定义 `VLINK_SUPPORT_CDR` 并链接 Fast CDR。
- **发布** Linux 发行版和 Python wheel 支持手动指定打包修订号，wheel 单元测试默认开启。
- **Launcher** 修复 macOS 下无法检测标准输入管道关闭的问题。

## v2.5.0 (2026/12/20)

### 新增功能

- **网络优先级** 新增 `set_network_priority()`，支持 Fast DDS 和 RTI Connext 传输优先级、Cyclone DDS 网络分区和 Zenoh 发布、请求优先级。
- **SOME/IP** 默认使用无需守护进程的 OpenSOMEIP（`someip://`、`osomeip://`）。原后端改用 `vsomeip://`，也可设 `VLINK_SOMEIP_BIND=vsomeip` 沿用原 URL。`TransportType` 新增 `kVSomeip`，C++ 应用和后端插件须重新编译。
- **Launcher** 默认启用，提供 `vlink-launcher`、C++ 和 Python 接口。同一模块可作为插件、托管进程或独立程序运行，支持 TOML 配置、按依赖分组启停、DAG 调度、状态诊断、看门狗重启和资源限额。

### 改进

- **SIMD** 默认启用，优化点云垂直排布、批量量化、字节转换和可视化处理。仅含 XYZ 的点云可用 `fill_v3f` 或 `fill_v3d` 批量写入。可用 `-DENABLE_SIMD=OFF` 关闭。
- **序列化** 减少 Protobuf 和 SOME/IP 的重复计长，以及通过共享内存发布 FlatBuffers 对象、字符串和 POD 值时的中间拷贝。
- **`MessageLoop`** 可在批次内优先分发新到的高优先级任务，`MultiLoop` 按优先级取任务。覆写 `on_task_changed` 时，第二个参数须从 `uint32_t` 改为 `TaskInfo`。
- **Launcher** 新增 `fifo` 队列别名和 C++20 常驻协程 `LauncherRoutine`，可在 `status` 和 `top` 查看协程耗时。`Process::set_create_group` 支持进程组或 Job 隔离。
- **协程** 在循环关闭或重启时取消待恢复的 `schedule`、`yield` 和 `delay_ms`，调用方须单独捕获 `Exception::OperationCancelled`。
- **`Plugin::load`** 在 `function_name` 前新增 `resolved_path`，无需路径时传 `nullptr`。
- **ARXML 生成器** 可为显式选择的非结构服务原型生成单成员载荷。
- **SOME/IP** 支持 `someip://<service>/<instance>/<id>[?groups=...]`。16 位 ID 仅按十进制或 `0x` 十六进制解析。`SomeipTransport` 和 `VSomeipTransport` 的 `.event` 须改为 `.method`。
- **OpenSOMEIP** 支持 SD 发现、E2E 保护和按句柄指定 `someip.cfg`。UDP-TP 和 TCP 单条载荷上限提升至 16 MiB。
- **`vlink-bench` 和 `vlink-check`** 支持两种 SOME/IP 后端，Shell 补全和构建脚本同步更新。
- **MQTT** 支持退避重连、认证、遗嘱和保留消息、`#raw` 透传及大载荷零拷贝接收。`VLINK_MQTT_CLIENT_ID` 改为完整 ID，多进程须留空或分别指定。
- **MQTT 域隔离** 防止通配订阅跨域误收。非零域收发端须同步升级并重新发布保留消息，域 0 和 `#raw` 格式不变。

### 修复

- **节点** 重启后清除旧连接状态和应答，DDS 解绑后停止旧通知。共享订阅的统计开关互不干扰。
- **调度器** 退出时停止领取新任务。修复 `MultiLoop` 任务抛出 `std::exception` 导致进程退出、`LauncherComponent` 重启后回调重叠的问题。
- **RPC** 连接检查跨毫秒边界时不再多扣 1 ms。
- **OpenSOMEIP** 启用 SD 后，同机晚接入的订阅者也能收到单播消息。
- **DDS** 修复 Fast DDS 3.x 分片填充与长度不符，以及 CycloneDDS 0.11 的组播、静态 peer、多网卡和 MTU 适配问题。UDP 静态 `VLINK_DDS_PEER` 支持 `IPv4:端口`。
- **Foxglove** 修复仅声明 `foxglove.sdk.v1` 的客户端握手失败的问题，保留 `foxglove.websocket.v1` 支持。

## v2.4.0 (2026/11/30)

### 改进

- **QoS 预设**：内置 `QosProfile` 默认 `Liveliness` 改为无限租约（`-1`），旧版有限租约 DDS 读端须同步升级或显式设置。
- **安全初始化**：新增 `Security::init_openssl_crypto()`。
- **传输后端**：实现由 `modules/` 迁至 `src/transports/`，公共头文件由 `vlink/modules/*_conf.h` 改为 `vlink/transports/*_transport.h`。`Conf`、`DdsConf` 等类型改为 `Transport`、`DdsTransport`（不兼容更改）。
- **传输插件**：`ConfPluginInterface` 改为 `TransportPluginInterface`，外部插件须重新编译。优先读取 `VLINK_TRANSPORT_PLUGINS`，未设置或为空时沿用 `VLINK_URL_PLUGINS`。
- **进程内发布**：异步发布可移交自有 `Bytes`，借用载荷在入队前取得快照。Python 发布可直接移交已有快照。新增 `PublisherImpl::write(Bytes&&)` 虚函数，C++ 传输插件须重新编译。
- **内存池**按大小直接定位二次幂档位，回收时减少空闲链表扫描。
- **CPU 采样**支持关闭服务发现的节点。
- **基础库调度与日志**：`MessageLoop` 与 `ThreadPool` 热路径采用短暂自旋与精确睡眠追踪降低唤醒开销，`MpmcQueue` 消除非二次幂容量的热路径除法，`LoggerBackend` 通过前缀栈拼接与线程 ID 缓存提升日志吞吐，`Timer::has_callback()` 无锁化。
- **Bag 录放与 MCAP**：`BagWriter::push(Frame&&)` 和 `operator<<(Frame&&)` 支持移交自有载荷，写入新增无插件快路径与 VCAP 256 KiB 输出缓冲；64 位只读回放启用 VCAP `mmap` 与 VDB 256 MiB `mmap`，全速回放跳过逐帧计时锁，并升级内嵌 MCAP 至 `v2.2.0`（硬件 CRC32、消息头合并写入及解析修复）。VDB 和 MCAP 的自动时间戳跨循环启动保持连续，Python writer 在启动前释放时也会处理已入队的帧。
- **Python 发布**：无订阅者时，`publish()` 和 `publish_fbb()` 跳过大缓冲区的快照复制，包括安全发布时传入的借用缓冲区。
- **Linux 打包**：新增 Arch、Debian 和 Fedora 源码配方，支持从 GitHub Release 向 Ubuntu PPA 等渠道投递。
- **Python 打包**：新增基于 `scikit-build-core` 的跨平台 wheel 和 PyPI 发布流程，Python 绑定移入 `vlink/` 包。已发布的 wheel 包含 11 个 CLI；源码打包配置另含 Foxglove 实时桥接 `vlink-foxglove` 和离线转换工具 `vlink-bag2mcap`。
- **订阅接收复用**：Subscriber 默认复用支持类型的解码对象，可用 `Serializer::is_reuse_supported<T>()` 查询能力，用 `set_reuse_enabled(false)` 关闭。
- **Cyclone DDS**：0.10 在非 SHM 场景使用定制原生 raw `sertype` 减少编解码拷贝，0.10/11 均支持批量 `take` 并在异常退出读取作用域时归还借用样本。
- **Zenoh 与共享内存**：Zenoh 大载荷支持自有 `Bytes` 零拷贝发送并去除订阅回调全局工厂锁；SHM / SHM2 跳过无循环预扫描并批量排空事件。
- **零拷贝类型**：`VLINK_ZEROCOPY_TYPE(T, reuse, borrow)` 分别声明接收复用和载荷借用。使用开发版单参数宏的类型须补上这两个标记。
- **ProxyServer**：新增进程内回调模式及 Python 绑定，默认仍使用内部 DDS；使用方须重新编译。
- **Native 地址**：新增 `VLINK_DISCOVERY_NATIVE_IP` 回退。
- **发现配置**：环境变量由 `VLINK_DISCOVER_*` 统一更名为 `VLINK_DISCOVERY_*`，启动配置须同步更新，不保留旧名称别名。发现基准端口由 `51600` 调整为 `29600`，同一发现域的进程须同步升级。
- **LZAV 压缩**：升级至 LZAV 7.2，默认压缩输出切换为 Format 4（显式启用压缩的 `.vdb`/`.vdbx` 记录及 `Bytes::compress_data()` 载荷无法由 `v2.3.0` 及更早版本解压），默认仍兼容解压 Format 3，已移除 Format 2 解码支持。
- **可视化源码**：Qt 桌面套件和 WebViz 桥接分别迁至 `viz/viewer/` 和 `viz/webviz/`。

### 修复

- **Android Fast DDS**：修复注册主题类型时的崩溃。
- **异步 RPC** 优先交付已收到的应答。Python Future 取消后可唤醒等待方，交付结果时发生的 Python 异常由 `result()` 原样抛出。
- **任务队列**在关闭时等待并发投递结束。同步消息循环因异常退出时，剩余批次的任务标记为已丢弃，可再次启动循环。
- **并发通信**修复 SHM 并发发送时的序号错配，保持 SHM2 的通知间隔。Fast DDS 可并发回复不同的 CDR 请求。
- **零拷贝载荷**：Getter 和 Client 通过 `Serializer::deserialize_owned<TypeT>()` 保留接收载荷，借用的数据通过消息的 `deep_copy` 取得所有权。
- **Getter**：回调返回且新值构造成功后才更新缓存。跨库传递 `Getter`、`Setter`、`Server` 或其安全变体实例的 C++ 组件须统一重新编译。
- **Python 通信**在查询订阅者、回复 RPC 和读写字段时释放 GIL，避免与正在分发的 Python 回调互相等待。
- **Rerun 时间轴**：映射的发送时间写入独立 `send_time` 轴，保留录制时间轴。
- **Viewer 点云**：对话框完成初始化后再接收数据，UI 刷新与后台接收共享只读帧快照。
- **Native 发现**：Player / bag play 使用节点级回环公告，取消播放时修改全局发现配置；接收端始终监听回环，修复先启动 Proxy 后播放时偶发缺失 URL。WebViz / Proxy 创建的 Native 节点同步限制公告范围。新增 `Process.native` 及 Python 绑定，使用方须重新编译。
- **SHM/Player**：关闭运行时前等待发现任务结束，修复停止 SHM 播放后关闭 Proxy 的资源释放竞争。
- **Proxy 控制与重连**：异步控制按序发布，同步发布成功后清除待发旧控制。重连补发未生效的控制，旧会话清理与新会话隔离；信息订阅缺失保留 5 秒宽限期。
- **iceoryx**：放宽资源名字符限制，禁止运行时名称包含 IPC 分隔符逗号；修复 2.0.8 运行时重启后共享内存地址登记残留。
- **Proxy/WebViz DDS**：修复代理通讯参数覆盖业务端点配置，恢复仅 native 模式覆盖业务绑定 IP。
- **Fast-DDS Topic**：修复创建与销毁竞争，统一复用时的类型与 QoS 校验，兼容 2.x/3.x 查找接口。
- **RTI DDS Topic**：修复创建与销毁竞争，复用时校验类型与 QoS。
- **DDS/ddsc 初始化**：六种通信角色创建失败时抛出异常。
- **核心通信**：`NodeImpl` 新增 `LoopGate` 同步 `MessageLoop` 投递与 `detach()`；修复 `Server`/`Setter`/序列化/URL 解析及回调重入问题，外部 C++ 组件与后端插件须重新编译。
- **传输后端**：Fast DDS 启用 TLS 时关闭明文 UDP/SHM 且纯 TCP `dds.peer` 改用 TCPv4；修复 CDR 序号、SHM 外部 RouDi 重启地址残留、SHM2 锁与投递及其他后端生命周期问题，移除控制 SHM2 普通 `Bytes` 发布时借用缓冲区的阈值 `VLINK_SHM2_LOAN_MIN`。
- **消息安全**：配置 `verify_key_pem` 或 `private_key_pem` 时拒绝对称消息。
- **基础库与零拷贝**：修复 `MultiLoop`、`Process`、协程、图任务、定时器及日志的并发与边界问题；校验点云字段读取边界和对象数组指针对齐，构造 `FastBufferPool` 时同步初始化 `FastBufferManager`。
- **录制与发现**：修复 Bag 插件并发注销回调、`VDB`/`VCAP` 分包轮转失败处理及 `TriggerRecorder`、服务发现的边界问题。Bag 插件须重新编译。
- **C/Python 绑定**：修复 C API 边界校验及 Python 退出期回调处理。Python 零拷贝解析器固定输入，支持按 `Field` 取值。
- **CLI 工具**：统一终止信号清理，修复 `bag`、`bench`、`check`、`efbs`/`eproto`、`monitor`、`parse` 与 `trigger` 的边界、统计、兼容及补全问题。

## v2.3.0 (2026/09/30)

### 新增功能

- **Proxy 桥接与配置**：支持跨域镜像与下发、URL 过滤及全部启动参数的 JSON 配置；主动采集下发默认关闭，WebViz 本地代理同步支持。
- **FastBuffer**：新增通用 CPU/GPU 缓冲区、发布池与 CUDA、HIP、hbmem、`shm` 提供者。
- **Python 接口补齐**：补齐 ProxyAPI/ProxyServer（含桥接配置）、发现消息循环、Bag 插件、点云与对象数组深拷贝、日志回调重置接口。
- **Bag 拼包**：新增 `vlink-bag merge`，支持 `clone` 的选项、进度显示和覆盖确认。
- **Bag 分包轮转**：`BagWriter::Config` 与 `vlink-bag record` 新增 `max_split_count`，超限时删除最旧分包。
- **VCAP 块校验开关**：`BagWriter::Config`、TriggerRecorder、Python API 与录制 CLI 可启用 MCAP chunk CRC；默认关闭，VDB 不受影响。
- **DDS 非阻塞发送**：新增 `VLINK_DDS_NOBLOCK` 与节点属性 `dds.noblock`，支持发送缓冲区满时丢包而不阻塞。
- **发现多网卡**：新增 `VLINK_DISCOVER_IP`，DiscoveryReporter 逐地址发送、DiscoveryViewer 逐地址加入发现组播；未设置时收发仍按系统路由走。
- **发现进程地址**：`ip` 改为 `ip_list`，合并多网卡重复进程，地址按数值排序、独立过期；同步 CLI、Viewer 及绑定，API/ABI 与 Proxy 协议不兼容旧版。
- **发现域隔离**：新增 `VLINK_DISCOVER_DOMAIN`（0–255，默认 0），发现端口取 `51600 + domain`。
- **日志 PID 隔离**：新增 `VLINK_LOG_PID_ENABLE`，置 `1` 时默认日志目录追加 `<PID>` 子目录，同名多实例不再共享轮转文件集；默认关闭，目录布局与旧版本一致。

### 改进

- **消息拷贝**：减少共享内存回复、加密响应及混合类型 RPC 中 Bytes 请求的拷贝，字符串反序列化复用目标缓冲。
- **基础库热路径**：减少 Base64 解码拷贝、进程缓冲搬移与调度开销。
- **Python 绑定结构**：按功能拆分绑定实现，保持导入方式不变。
- **WebViz 重构**：统一消息解析、字段映射与实时/离线转换，支持 Foxglove 全部官方 FBS 类型及 Rerun 数据 Archetype。
- **Monitor hostname 过滤**：新增 `--hostname`，按 URL 关联进程的 hostname 关键字筛选。
- **eproto / efbs 终端显示**：各类订阅内容超过终端显示宽度时主动换行，并在终端尺寸变化时重新分页，暂停状态下同步重排。
- **Native DDS 地址**：CLI、Proxy、Viewer 与 WebViz 在 native 模式下创建的 DDS 节点从 `VLINK_DDS_NATIVE_IP` 读取 IP。
- **vlink-check diag**：VLink 发现项在设置 `VLINK_DISCOVER_IP` 后校验其地址是否存在于本机，未设置时仍检查 `239.255.0.100` 路由。
- **发现热路径**：收包批量投递，快照仅在内容变化时重建，上报按 500ms 节流。
- **日志热路径**：减少重复初始化检查，回溯回调交换复用缓冲以消除逐条拷贝。
- **日志环境变量**：`VLINK_LOG_ENABLE_UTC` 更名为 `VLINK_LOG_UTC_ENABLE`，语义不变；旧名不再识别，部署环境须同步更新。
- **发现端口**：发现通道 UDP 基础端口由 `51694` 改为 `51600`（实际端口为 `51600 + VLINK_DISCOVER_DOMAIN`）；新旧版本进程互不发现，须同批升级并同步防火墙规则；域 `94` 的端口与旧版本默认端口重合，滚动升级期间避免使用。
- **内存池热路径**：free-list 分片数按硬件并发度取值，消除超过 8 线程后的吞吐崩塌；命中与释放计数移入分片锁内，去掉每次分配的原子累加；直通与超大块路径在默认对齐下改用普通 `operator new`，计数按线程条带化，全哨兵配置跳过档位扫描。
- **内存池回收**：`trim()` 改为锁外分组，不再毫秒级阻塞并发分配。
- **内存池档位**：新增 `VLINK_MEMORY_LAZY_SCALE=1` / `MemoryPool::Config::lazy_scale`（默认关闭），开启后懒增长单次安装上限随档位配额放大；`Config` 新增字段，使用它的外部 C++ 二进制需重新构建。

### 修复

- **Proxy 桥接**：联合主机名、IP 与 machine-id 判断同机，以兼容的发现来源标记防止回流，镜像与下发 Pub 均可发现；绑定参数统一为 `allow_ip`。
- **零拷贝**：修复 Client 留存 CPU 响应的载荷生命周期、混合类型 RPC 与 Python 发送丢失 loan 身份，以及自身视图赋值和点云转置覆盖源数据的问题。
- **Viewer 套件**：修复递归消息与字段编辑、录放状态、图表与三维渲染及资源释放，减少载荷拷贝、重复解析与 URL 扫描。
- **Extension**：修复 Bag 录放与 Schema、空 Protobuf、URL 重映射、插件启动、SQLite 关闭构建及 OpenSSL 退出期线程资源泄漏，减少 Schema 拷贝。
- **发现卡顿丢报**：消息循环饥饿时延迟执行而非丢弃发现任务，过期阈值随调度间隔放宽，避免快照误清空。
- **Proxy 业务线程**：心跳与控制任务迁到 ProxyServer 自身循环，异步转发改用独立循环，避免被批量转发阻塞而心跳断连；订阅拆除增加 3 轮缺失滞回。
- **时间命名分包**：同一毫秒内按大小连续分包时追加序号，避免 `record/clone/merge` 覆盖已写分包。
- **Bag 同戳顺序**：SQLite 读取以录制行序打破相同时间戳的并列，避免复合索引按 URL 重排消息。
- **Bag 强制录制**：`vlink-bag record -g` 改为跳过服务发现，直接订阅 `-u` 指定的 URL 并按原始字节录制；此前仅跳过收集等待，订阅仍依赖发现结果。
- **通信后端**：修复回调分发、嵌套同步请求死锁、Zenoh 字段通知生命周期与共享订阅暂停隔离；SHM / SHM2 服务命名变更，需同批升级。
- **公共通信接口**：修复 Field 去重、连接回调取消，以及安全退出的锁顺序死锁。
- **安全 RPC**：修复同步 Bytes RPC 解密失败仍返回成功，以及同步响应加密失败后自动应答后端发送明文的问题。
- **Field 录放**：统一触发录制、节点隐式录制（含 Python）、CLI 与 Viewer 的 Field 动作和回放路由，补齐后端角色适配与初值接收；`NodeImpl` 增加初始化角色，应用、绑定及后端插件需同批重新编译，Proxy 两端需同步更新。
- **URL 插件赋值**：修复复制赋值后仍保留旧后端配置的问题。
- **基础任务调度**：修复图依赖传播、移动参数及返回类型推导、协程生命周期与 deferred future 等待。
- **基础库**：修复并发与生命周期问题，以及计时、终端输出、插件多继承和智能指针识别错误；十六进制输出统一大写。
- **定时器与日志**：修复定时器计数、回调状态与生命周期；修复 handler/回溯重入、退出期 TLS、首次 Trace、运行期开启文件通道及控制台 flush，磁盘故障后仍可控制台重放。日志宏内联调用的内部接口有变化，应用与日志插件需重新编译。
- **进程与系统工具**：修复进程参数与回调、键盘与信号处理及退出顺序，以及时区、环境变量、DDS 地址和 macOS 信号量问题。
- **Python 稳定性**：修复浅视图与空数据深拷贝的生命周期问题，以及满队列投递、日志回调并发替换、Process 重启、Timer 回调释放、异步 RPC 与自定义加解密的并发死锁；补齐 UUID 序列构造。
- **C API**：修复安全 Getter 更新与读取交叠时的防重放误拒绝，以及 Schema 枚举窄化校验遗漏。
- **后端初始化清理**：修复 SHM 监听器满载时的异常终止，以及 SHM、SHM2、Zenoh 部分初始化失败后的空对象清理崩溃；Getter 传播接收注册失败并回滚初始化，DDS 双向 Server 拒绝缺失响应 writer 的监听。
- **日志格式化**：修复 `VLOG_*` 传入 `std::hex` 等标准操纵符时的编译错误。
- **Bag 克隆与退出**：防止克隆覆盖源包及关联文件，修复 RPC 过滤、时间换算和初始化/退出异常；明确单 `.vcap` 不支持修改标签。
- **Parse 导出与切片**：修复二进制导出缓冲生命周期和 JSON 错误处理；保护源包及关联文件。
- **消息调试**：修复 eproto/efbs 刷新丢失、根路径和资源释放问题，支持显式空文本输入，并完善后端初始化失败处理。
- **Monitor / List / Check**：修正监控采样与过滤统计、同名进程计数和 Cyclone DDS URI 诊断；隐藏 TLS 密码，处理监控重复初始化异常。
- **Bench 正确性**：修正测量窗口、统计与图表，修复参数校验、取消响应和初始化/JSON 异常处理，保留已有输出目录权限。
- **Foxglove 协议与路由**：完善多输出路由和动态 Schema 同步，修复发布 ID 冲突、连接图、参数订阅及 RPC 调用状态。
- **WebViz 数据与退出**：修复退出崩溃、障碍物快照残留及 Rerun 共享实体清理、重连和 YUV 色彩问题；离线导出禁止覆盖源 Bag 及其链接别名。
- **Monitor 动态刷新**：URL 上下线导致列表排序变化时保持当前选中的 URL 与详情面板；选中 URL 下线时清除选择，避免跳转到其他 URL。
- **CLI 修复**：`bag fix` 按实际数据重算计数；`parse --hz` 在 bag 下按帧时间计时；`bench` 非法 URL 不再中止进程；`trigger` 拒绝负毫秒字段。

## v2.2.0 (2026/08/30)

### 新增功能

- **MessageLoop 回调分发**：intra、FDBUS 与 SOME/IP 节点支持 `attach()` / `detach()`；intra queue 绑定后直接投递目标 loop。
- **SOME/IP payload 序列化**：新增 `Serializer::kSomeipType` 与一组 `VLINK_SOMEIP_*` 宏，按字段自动生成 `Bytes` 编解码，覆盖嵌套结构、容器、map、union 与 TLV，并可配置大小端、AUTOSAR alignment 和长度宽度；头文件 `include/vlink/extension/someip_serializer.h` 需显式包含。
- **AUTOSAR SOME/IP 生成器**：支持合并多个 ARXML，并可按类型或 package 生成带依赖关系和汇总入口的多个头文件；生成注释保留类型、字段、上限、`INIT-VALUE` 来源及实际 deployment 信息，直接字段的 maximum 同步用于接收校验或截断。
- **自研日志后端**：新增公开的 `LoggerBackend`，支持异步写入、队列背压、周期刷新、固定/时间戳轮转、UTC 和 backtrace。
- **格式化修饰符**：`vlink::format` 与 `MLOG_*` 支持完整的 std::format 风格 spec，含动态宽度/精度、`long double`、`nullptr`、`format_as` 扩展点、`{:?}` 和返回 `std::string` 的 `format()`；无效 spec 宽容忽略，不抛异常。

### 改进

- **QoS 预设调整**：`kLarge` 更名为 `kStream`（URL 名 `stream`），history 由 KeepLast(500) 调整为 KeepLast(100)；`kBest` 的 history 由 KeepLast(200) 调整为 KeepLast(10)，避免饱和链路上过深的写者历史持续重传消费端已追不上的样本。
- **日志后端配置**：CMake `ENABLE_LOG_BACKEND` / Conan `enable_log_backend` 取代原后端选择项；Android/QNX CMake 与 Android.bp 默认使用平台日志，其余构建默认启用自研后端；移除 spdlog、Quill、DLT 及其开关和依赖。
- **日志后端迁移**：原 CMake `SELECT_LOG_BACKEND` / Conan `select_log_backend` 已删除；改用 `LoggerBackend` 时设置新开关为 `ON`，在 Android、QNX、Linux 上改用平台日志时设置为 `OFF`；旧 `VLINK_ENABLE_LOG_{SPD,QUI,DLT,NAT}` 特性宏不再提供。
- **日志插件与热路径**：`LoggerPluginInterface` 新增 `flush()`，钩子改为 `noexcept`，修复初始化递归与卸载排空；日志宏通过运行期级别过滤后才求值参数。现有插件需适配并重新编译。
- **MessageLoop 背压**：普通与优先级满队列阻塞改为在容量释放或退出时唤醒；全局阻塞策略也会响应策略切换，避免固定 1 ms 轮询。
- **内存池增长粒度**：惰性增长改为按最多 64 KiB（且不小于单块）的小 chunk 安装，限定触发增长线程的单次缺页突发；预分配与分配/释放热路径不变，惰性层 chunk 数量相应增多。
- **SHM 初始化**：内置内存策略调整为 1 mini / 2 低 / 3 中 / 4 高，默认使用 3；原 1 / 2 / 3 档调用方需对应迁移为 2 / 3 / 4。`vlink-check`、`vlink-bench` 与 SHM 单元测试自启 RouDi 时使用 2。

### 修复

- **QoS 时间约束默认值**：所有内置 `QosProfile` 均默认构造 Deadline 与 Lifespan，使其时长字段统一为 `-1`，避免预设额外施加发布周期约束，并防止跨机时钟偏差导致样本被过早丢弃；自定义 QoS 仍可显式配置有限值。
- **边界正确性**：自定义日志 handler 异常不再越过 `noexcept` 边界，C 风格超长日志不再写入截断 NUL；修复 signed `__int128_t` 构造丢失高 64 位。
- **RPC 超时判定**：请求按绝对截止时间等待并拒绝截止时间之后到达的响应，避免调度延迟导致超时响应被误判为成功。
- **SHM 并发发布**：序列化共享同一地址的 Publisher 对底层发布端口的 loan、归还和发送操作，避免多发布者并发破坏端口状态。
- **Windows 退出挂死**：新增 `Utils::is_terminating()` 探测进程终止阶段；终止期间各模块单例改为泄漏式释放、析构跳过跨线程清理，避免 `ExitProcess` 后 DLL 卸载回调中的锁死锁。

## v2.1.0 (2026/07/26)

### 新增功能

- **日志限频**：C++ 新增线程安全的调用点级 `VLOG_{T,D,I,W,E}_EVERY_MS(interval_ms, ...)` 宏，支持按周期抑制重复日志且不求值被抑制的日志参数。
- **CLI/dump 改名**：`cli/dump` 已彻底改为 `cli/parse`，命令由 `vlink-dump` / `dump` 改为 `vlink-parse` / `parse`，构建开关由 `ENABLE_CLI_DUMP` 改为 `ENABLE_CLI_PARSE`；不提供旧名称兼容入口。
- **零拷贝解析**：新增统一的 C++ / Python `MessageParser`，支持反射解析、零拷贝视图和通用文本渲染；Parse、Viewer、Analyzer、eproto 与 efbs 已接入。
- **PointCloud**：C++ / Python 新增 `get_key_list()` 字段描述接口；Python `Key.type` 返回 `PointCloud.Type` 枚举。
- **CameraFrame**：扩展 Raw、Bayer、YUV 和压缩图像格式，新增编码辅助函数、Python 绑定与自动解码模式，线上枚举值保持兼容。
- **Trigger**：新增 `vlink-trigger`、`TriggerRecorder` 及 Python 绑定，支持触发前后数据缓存、Bag 落盘、历史轮转和完成回调插件。
- **Bag 插件**：新增读会话 `on_reset()`，回放前补全序列化和 Schema 类型。`on_read()` / `on_write()` 改为纯虚函数，并移除版本查询接口；插件仍声明 2.0，但需按新头文件适配并重新构建。
- **Viewer 感知显示**：新增可配置的 Protobuf / FlatBuffers 消息映射，覆盖目标、雷达、车道、轨迹、停车位、占据栅格和车辆 HUD。
- **原生 DDS CDR**：支持 FastDDS IDL、ROS 2 消息及按类型名加入 Topic，并支持 CDR 录制、回放和发现上报。

### 改进

- **工程布局**：C / Python 绑定源码迁至 `languages/c_api/` 与 `languages/python_api/`；公开构建开关、CMake target、库名和安装布局保持不变。
- **接收端 loan API 移除**：删除 C++ / Python 的 `set_manual_unloan()` 与 `is_manual_unloan()`；接收缓冲统一在回调后自动归还，发布侧 `loan()` / `return_loan()` 不受影响。
- **传输后端移除**：删除 `modules/ddst` 与 `modules/qnx`，不再支持 `ddst://` 和 `qnx://`；同步移除 `DdstConf` / `QnxConf`、对应 `TransportType` 与启用标志、构建选项、CLI / 补全入口、Python 枚举、测试和文档。QNX 目标操作系统的工具链、原生日志及平台适配不受影响。
- **公共 API**：`TerminalStream` 移至 base，并统一 Bag / Trigger 接口命名；旧接口不再保留。
- **URL 插件**：扩展 `VLINK_URL_PLUGINS`，支持按需自动加载 transport、关闭加载或显式预加载；运行时包可独立完成动态加载。
- **Bag**：公开幂等的 `BagWriter::close()`，并由 `Config::sync_mode` 统一帧、Schema 和插件输出的写入模式。逐调用 `immediate` 参数及受保护 `record()` 签名已调整，外部派生类和既有二进制需适配并重新构建。
- **Bag 性能**：优化异步写入、回放过滤、Schema 持久化和未启用录制时的热路径。
- **基础库**：优化 MemoryPool 和任务调度；`MemoryPool::Config` 新增 `batch_size`，使用该配置的外部 C++ 二进制需重新构建。
- **序列化**：新增 `Serializer::serialize_to_transport()`，修复 transport loan 生命周期并加强边界校验；C 字符串改为仅支持发送，接收端须使用 `std::string`。
- **CDR 数据面**：统一使用含 encapsulation header 的字节负载，接收侧在回调期间直接借用 FastDDS payload；C API、Python API 与构建宏同步支持 CDR / ROS 2。
- **接收回调**：每次投递使用独立值对象，裸 Protobuf 指针也在 Arena 中逐条分配，避免嵌套回调覆盖。
- **Zenoh**：原生 Key Expression 增加 domain / event 隔离；采用该寻址的新旧版本不能互通，升级时需同步通信两端。未设置环境变量时沿用配置文件默认值；zenoh-pico 构建要求启用 local subscriber、local queryable、liveliness 和 matching。
- **Viewer / Webviz**：改进多相机解码、感知帧合并、动态 Schema 解析及多种图像格式在 Foxglove / Rerun 中的展示。
- **Parse**：收紧参数校验，优化 slice / scan 的解析时机、频率限制和同步写入路径，并保证质量与 manifest 输出稳定。
- **eproto / efbs**：兼容较新 Protobuf 版本，统一默认标量、字段顺序、map 排序和 JSON 输出行为。
- **构建与基准**：修正无 intra 构建和 lcov 2.x 排除规则；benchmark 可按 payload 调整 shm2 配置，并改进延迟统计与报告分组。

### 修复

- **Bytes 压缩**：修复错误地将 1 MiB LZAV 哈希缓存大小当作压缩输入上限的问题。
- **DDS**：节点释放时清理回调、请求状态和匹配计数，支持同进程重新初始化；安全处理无数据样本，修复 FastDDS 3 与 CycloneDDS 的内置 Raw 类型互操作，同时修正 DDSR liveliness 配置及无 SSL DDSC 的 TCP 误启用。
- **DDS CDR**：修复类型名兼容、运行中切换类型、RPC 类型一致性、ROS 2 空消息、接收 payload loan 生命周期及旧版 FastDDS 变长 payload 扩容。
- **SHM / SHM2**：回复路径现在返回真实发送结果；SHM2 正确应用 iceoryx 配置，优化大消息 loan、listener 等待和节点生命周期处理。
- **VDB / VCAP**：修复多次回放、停止或跳转后的重排缓存污染；新会话通过 `on_reset()` 清理旧状态，并正确处理自然完成与中断边界。
- **Bag / Trigger**：修复退出崩溃、队列满时丢写、延迟写入错误未上报，以及已放弃的 Trigger dump 残留或重现。
- **Parse**：修复插件解绑死锁、live 资源生命周期、slice / scan 边界遗漏、输入输出碰撞、Schema 插件路径加载和 proxy 包大小处理。
- **图像与 Schema**：加强异常图像尺寸处理；在 efbs、Parse、Viewer 和 Webviz 解码前验证 FlatBuffers Schema 与 payload。
- **Viewer / Webviz**：修复动态 Schema 生命周期、缺失字段默认值、慢客户端队列增长、Rerun 多格式路由及录制关闭错误上报。
- **Intra**：修复回调内注销、嵌套投递、同 pipeline RPC 死锁和跨 event 误连接。
- **Python**：修复状态字典类型读取、零拷贝解析器 use-after-free 和 `vlink` 模块路径；`Bytes` 支持负索引。
- **基础库**：修复 `MemoryResource::is_equal()` 与外部 PMR resource 比较时的未定义行为。

## v2.0.0 (2025/07/01)

- 初始化源码。
