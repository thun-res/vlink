# src/external/python_api/examples — VLink Python 教学示例

本目录收录 **教学性** 的 Python 脚本，目的是帮助读者从零理解 VLink 的 Python
绑定如何使用。每个文件都是 **独立可运行** 的——可以直接 `python3 xxx.py`
执行，看到每个 demo 的 `[OK]` 行。

> 与 `src/external/python_api/test/` 的区别：`test/` 验证绑定契约（断言+回归），
> 而 `examples/` 用同样的代码风格 **讲清楚 API 的使用方式**，注释解释
> "WHY"，每个函数都可以直接复制成新脚本的起点。

---

## 文件清单

| 文件 | 主题 | 行数 |
|---|---|---|
| `demo_vlink_communication.py` | 三种通信模型完整演示 | ~1100 |
| `demo_vlink_bag.py`    | bag 记录与回放（数据闭环）| ~700 |
| `launcher_demo.py`     | Launcher 调度器、配置对象与进程监督演示 | ~110 |

---

## `demo_vlink_communication.py` 章节速查

| Section | 演示函数 | 主题 |
|---|---|---|
| **1. Event · 原始字节** | `demo_pubsub_bytes` | Python `bytes` 通过 `Publisher` / `Subscriber` |
| | `demo_pubsub_vlink_bytes` | `vlink.Bytes` 类（`create` / `from_bytes`） |
| **2. Event · Schema 负载** | `demo_pubsub_protobuf` | Protobuf 消息（依赖 `google.protobuf` 与 `*_pb2.py`） |
| | `demo_pubsub_flatbuffers` | FlatBuffers 消息（依赖 `flatbuffers` 与 `flatc --python` 产物） |
| **3. Event · 零拷贝容器** | `demo_pubsub_raw_data` | `RawData` |
| | `demo_pubsub_camera_frame` | `CameraFrame` |
| | `demo_pubsub_point_cloud` | `PointCloud`（含 schema 编码 size_num/type_num 与 `set_vertical`） |
| | `demo_pubsub_proxy_data` | `ProxyData`（路由元数据封装） |
| | `demo_pubsub_occupancy_grid` | `OccupancyGrid`（占据栅格） |
| | `demo_pubsub_tensor` | `Tensor`（NN 输入输出） |
| | `demo_pubsub_object_array` | `ObjectArray` + 嵌套 `Object` POD |
| | `demo_pubsub_audio_frame` | `AudioFrame`（PCM 音频帧） |
| | `demo_pubsub_fast_buffer` | `FastBuffer`（插件缓冲区，显式 Host 读取） |
| **4. Method · RPC** | `demo_rpc_sync` | `Client.invoke(req)` 同步调用 |
| | `demo_rpc_async` | `Client.invoke_async(req, cb)` 异步回调 |
| | `demo_rpc_with_zerocopy` | RPC 负载是 `Tensor`（模拟推理服务） |
| **5. Field · 状态同步** | `demo_field_push` | `Getter.listen(cb)` 推式订阅 |
| | `demo_field_pull` | `Getter.get()` 拉式读取 Getter 已接收的最新值 |
| **6. 多路时间对齐** | `demo_time_synchronizer` | `TimeSynchronizer` 多频传感器滑窗时间戳对齐 |

需要 Future 时可用 `client.async_invoke(b"ping").result(timeout=2.0)`。超时只结束本次等待。

通用骨架（Section 1-3）：

```text
1. 先建 Subscriber 并 listen()，再建 Publisher（避免 wait_for_subscribers 错过匹配）
2. publisher.wait_for_subscribers(timeout_ms=2000)
3. 序列化 -> publish()
4. threading.Event 等待回调累计完成
5. publisher.deinit() / subscriber.deinit()
```

### SOME/IP payload 边界

`VLINK_SOMEIP_FIELDS(...)` 是 C++ 结构体宏，不会映射为 Python 字典或类的自动编解码器。Python
通信节点统一以 `vlink.Bytes` 承载原始负载；需要经 `someip://` 发送结构化 SOME/IP 数据时，应先由
C++ codec 或外部编码器生成 payload，再用 `vlink.Bytes.from_bytes()` 交给节点。`someip://` 只选择
传输后端，不会自动把 Python 对象编码为 SOME/IP 字段。

### ProxyServer 进程内回调

同时启用 `ENABLE_PROXY` 和 `ENABLE_PYTHON_API` 后，可直接接收已发现的业务话题，无需创建 `ProxyAPI`：

```python
import vlink

cfg = vlink.ProxyServer.Config()
cfg.callback_mode = True
server = vlink.ProxyServer(cfg)
server.register_data_callback(lambda data: print(data.url, len(data.raw)))
server.register_info_callback(lambda infos: print("topics:", len(infos)))
server.register_time_callback(lambda system_us, boot_us: None)
try:
    if not server.async_run():
        raise RuntimeError("ProxyServer startup failed")
    control = vlink.ProxyAPI.Control()
    control.mode = vlink.ProxyAPI.Mode.ObserveAll
    control.filter_str = "dds://camera/"
    if not server.send_control(control):
        raise RuntimeError("ProxyServer control rejected")
    input("按回车结束监听：")
finally:
    server.close()
```

启动前注册回调，运行中不可替换；`None` 只能在停止时注销。`data.raw` 为可保留的独立 `bytes`，接收复制一次；回调宜快速入队，网络发送由应用处理。`close()` 等待退出并清空回调。详细契约见 [13.7.1](../../../../doc/13-integration.md#1371-python)。

### 接收后独立修改载荷

需要修改已解析的点云时，显式复制后再改写；`ObjectArray` 同样支持 `deep_copy(source)`：

```python
editable = vlink.PointCloud()
if not editable.deep_copy(received_cloud):
    raise RuntimeError("failed to copy point cloud")
if editable.size():
    editable.set_value_v3f(0, 1.0, 2.0, 3.0)
```

`ProxyData.raw()` 借用载荷，通过 `memoryview` 只读访问。使用后释放 raw、对应的 `memoryview` 和借用它的消息，
再调用父对象的 `clear()` / `create()` / `from_bytes()`；存储仍被借用时这些方法抛出 `BufferError`。

发现与临时日志接管的生命周期示例：

```python
viewer = vlink.DiscoveryViewer()
viewer.register_callback(lambda infos: print(infos))
viewer.async_run()
try:
    input("按回车结束发现监听：")
finally:
    viewer.quit()
    viewer.wait_for_quit(2000)

vlink.Logger.register_console_handler(lambda level, message: print(message))
try:
    vlink.log_info("使用 Python 日志回调")
finally:
    vlink.Logger.register_console_handler(None)
```

同时启用 `ENABLE_PROXY` 时，可直接嵌入跨域桥接服务，或用 `ProxyAPI` 连接现有 proxy：

```python
remote = vlink.ProxyAPI.Config()
remote.domain_id = 10
config = vlink.ProxyServer.Config()
config.domain_id = 0
config.bridge = remote
config.bridge_filter = "shm://,shm2://,intra://"
config.bridge_subscribe = True  # 按远端订阅主动下发本地业务消息；默认关闭
server = vlink.ProxyServer(config)
api_config = vlink.ProxyAPI.Config()
api_config.domain_id = 0
api = vlink.ProxyAPI(api_config)
api.register_info_callback(lambda infos: print([info.url for info in infos]))
server.async_run()
api.async_run()
try:
    input("按回车停止：")
finally:
    api.close()
    server.close()
```

远端域需已有 proxy，`shm://` 还需按部署初始化 RouDi。`ProxyAPI.Control` 的
`url_meta_list` 使用 `ProxyAPI.UrlMeta` 指定 URL、ser、schema 和所需角色；发送前先
`send_control(control)` 建立远端 Publisher，再用 `send_data(ProxyAPI.Data)` 下发已编码的
`raw` 字节。Control 发布成功不代表远端 Publisher 已就绪。回调收到的 Data 可以保留；
回调内停止用 `quit()`，`close()` 与回调替换应在外部执行。

---

## `demo_vlink_bag.py` 章节速查

| Demo | 主题 |
|---|---|
| `demo_bag_simple_record_replay` | 最小化记录/回放循环（5 条消息往返） |
| `demo_bag_with_compression` | `LZAV` 压缩配置（`.vdb` 后端；MCAP 后端使用 Zstd 或 none） |
| `demo_bag_zerocopy_record_replay` | 记录 `CameraFrame` + `OccupancyGrid`，回放时分主题反序列化 |
| `demo_bag_playback_control` | `play / jump / pause / resume`，`rate=100.0` 加速回放 |
| `demo_bag_filter_urls` | `Config.filter_urls` 只回放指定主题子集 |
| `demo_bag_inspect_only` | `get_info()` 元数据只读检视（不回放） |
| `demo_bag_cursor_read` | `open_cursor()` + 迭代器同步拉取帧 |
| `demo_bag_sim_clock` | `Clock` 仿真步进录制与 `BagReader.set_drive_clock()` 驱动逻辑时钟回放 |

`BagReader` 与默认异步 `BagWriter` 生命周期：

```text
1. cls.create(path, ...)            # 工厂；失败返回 None
2. 注册回调（register_*_callback）
3. async_run()                      # 启动后台线程
4. push(...) / play(...)            # 业务调用
5. BagWriter: wait_for_idle(timeout_ms) # 等待已接受写任务完成
6. quit() + wait_for_quit(timeout_ms)   # 停止后台循环
7. BagWriter: close() + 检查 fail()     # 完成 metadata/footer/manifest
```

默认未绑定 bag 插件的异步模式下，`BagWriter.push()` 返回非负时间戳表示队列已接受该帧；返回负值表示因队列或内存限制被拒绝，已接受的写入不会被新帧顶替。绑定插件时返回值遵循插件转发语义。

`BagWriter.Config.sync_mode=True` 时无需 `async_run()`、`wait_for_idle()` 或 `quit()`；创建后直接 `push()`，最后 `close()` 并检查 `fail()`。

`BagWriter.Config.enable_chunk_crc` 和 `TriggerRecorder.Config.enable_chunk_crc` 默认均为 `False`；设为 `True` 时仅对 VCAP/MCAP 输出计算 chunk CRC，VDB 不受影响。

`BagWriter`、`BagReader` 和 `TriggerRecorder` 的 bag 插件均由宿主显式加载并绑定，插件库名不再放进
`TriggerRecorder.Config`：

```python
plugin_host = vlink.Plugin()
bag_plugin = plugin_host.load_bag_plugin("my_bag_plugin", dir_name="plugins")
if bag_plugin is None:
    raise RuntimeError("failed to load bag plugin")

config = vlink.TriggerRecorder.Config()
recorder = vlink.TriggerRecorder(config)
recorder.bind_bag_interface(bag_plugin)
```

普通读写器在 `create()` 后、开始 `push()` / `play()` 前同样调用
`writer.bind_bag_interface(bag_plugin)` 或 `reader.bind_bag_interface(bag_plugin)`。
一个插件实例同一时刻只绑定一个读写器；读写停止后通过 `clear_bag_interface()` 排空并解绑，
再复用该实例。不得在读写器自己的 Python 回调中切换插件，该调用会抛出 `RuntimeError`。

`load_bag_plugin()` 按 `BagPluginInterface` 接口版本 2.0 加载；返回对象可直接交给
`bind_bag_interface()`，`clear_bag_interface()` 用于恢复默认的采集时间顺序。`on_reset()` / `flush()`
属于插件与 C++ 宿主之间的内部生命周期，Python 侧不直接调用。reader 仅在自然完成的回放轮次调用
`flush()`；若在边界排空前观察到 `stop()` / `jump()`，下一会话通过 `on_reset()` 丢弃保留尾帧。

触发生命周期插件（`TriggerPluginInterface`）同样由宿主加载并绑定，`load_trigger_plugin()`
会在加载后调用一次插件的 `init(config)`：

```python
trigger_plugin = plugin_host.load_trigger_plugin("my_trigger_plugin", config="{}")
if trigger_plugin is None:
    raise RuntimeError("failed to load or init trigger plugin")

recorder.bind_trigger_interface(trigger_plugin)
```

`load_trigger_plugin()` 按 `TriggerPluginInterface` ABI 2.0 加载并调用 `init(config)`，加载或
`init()` 任一失败都返回 `None`；`clear_trigger_interface()` 用于解绑。两类插件都必须在
`async_run()` 之前或 recorder 停止后绑定。

---

## 运行

```bash
# 通信教学
python3 demo_vlink_communication.py

# Bag 教学
python3 demo_vlink_bag.py

# Launcher 编排与远程控制教学
python3 launcher_demo.py
```

依赖：
- VLink Python 公开模块 `vlink`（底层 `_vlink_nanobind` 由同名 CMake target 构建；工程名为 `vlink-python_api`）
- `demo_pubsub_protobuf` 需要 `google.protobuf` 及 `protoc --python_out=. test/idl/test.proto` 生成的 `test_pb2.py`
- `demo_pubsub_flatbuffers` 需要 `flatbuffers` Python 模块及 `flatc --python test/idl/test.fbs` 生成的 `fbs/Message.py`

未安装的可选依赖不会让 demo 失败——对应函数打印 `[SKIP]` 并继续执行其余 demo。

---

## 复用这些代码

每个 demo 函数都被设计成 **可整段复制**：
- 去掉 `def demo_xxx():` 一行 + 缩进，就是一个独立脚本
- 在脚本顶部加 `import vlink as _vlink` 即可
- URL 中的 `intra://demo/...` 替换成你的实际 topic
- 主题约定遵循 VLink URL 方案：`<transport>://<topic_path>`，
  传输前缀可换为 `shm://`、`shm2://`、`dds://`、`zenoh://` 等

如果你的代码需要 **跨进程** 通讯（不是本地 `intra://`）：对于地址兼容的话题，可把 URL scheme
换成 `shm://`（共享内存，支持 transport loan）或 `dds://`（DDS 局域网/广域网），
demo 中的所有 Publisher / Subscriber / Server / Client / Setter / Getter
调用结构不需要改动；具体复制语义、依赖与 QoS 随后端而异。

---

## 命名约定

| 前缀 | 含义 |
|---|---|
| `demo_pubsub_*` | Event model 演示（Section 1-3） |
| `demo_rpc_*`    | Method model 演示（Section 4） |
| `demo_field_*`  | Field model 演示（Section 5） |
| `demo_bag_*`    | Bag 记录 / 回放演示 |

---

## 学习路径建议

1. **入门**：先读 `demo_pubsub_bytes`，理解 Pub/Sub 五步骨架
2. **进阶**：读 `demo_pubsub_camera_frame`（零拷贝） + `demo_rpc_sync`（RPC）
3. **应用**：读 `demo_bag_simple_record_replay`，串起 record→replay 数据闭环
4. **生产化**：参考 `demo_pubsub_protobuf` 与 `demo_bag_with_compression`，
   学会跨语言 schema 与 long-running 流的压缩参数
