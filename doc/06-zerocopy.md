# 💨 6. 零拷贝

零拷贝是 VLink 在数据路径上施加的一类非侵入能力：削减大负载在收发链路上的内存复制，使相机帧、点云、栅格地图、张量、目标列表、音频等传感器数据的搬运延迟与带宽消耗降至最低。它遵循统一的 URL 契约（[传输后端与 URL](04-transport.md)、[QoS 配置](05-qos.md)）——业务代码仍只面对六个通信原语，能力以“领域容器作为消息类型 `T`”或“借贷接口 `loan()`”的形式接入，调用方式不因启用而改变。安全节点可以使用共享内存后端，但会关闭 transport loan，并先生成密文缓冲区；因此[安全加密](07-security.md)与零拷贝接口可组合，却不会保留端到端零拷贝路径。

![零拷贝分层](images/zerocopy-layers.png)

---

## ⚡ 6.1 零拷贝的两层机制

大负载传感器数据（相机帧、点云、栅格地图、张量、目标列表、音频）在通信链路中反复复制，会成为延迟与带宽的主要来源。VLink 通过两条互相独立、可叠加的机制消除这类复制，二者作用于数据路径的不同阶段：

- **传输层零拷贝（loan）**：`shm://` / `shm2://`（以及显式开启共享内存的 `zenoh://`）允许发布端从共享内存池借出缓冲区并就地写入，订阅端经指针收到同一块内存，避免一次发送侧用户态 payload 复制。作用于跨进程搬运阶段。
- **容器层零拷贝**：`vlink::zerocopy` 命名空间下的领域容器在反序列化时使内部指针直接指向接收缓冲区，负载数据不被复制。作用于解码阶段，与后端无关。

两层的组合效果取决于后端：

| 后端 | 容器层借用 | 传输层 loan | 数据路径 |
| --- | :---: | :---: | --- |
| `shm://` / `shm2://` | 是 | 是 | transport 可借贷，接收容器不复制 payload |
| `zenoh://?shm=1` | 是 | 是 | transport 可借贷，接收容器不复制 payload |
| `dds://` / `intra://` 等 | 是 | 否 | 仅容器层借用 |

这里的两层组合表示 transport 提供 loan 且接收容器不做 payload 解码复制，不保证调用方本地 payload 到接收端全程零复制：普通 `Publisher<zerocopy容器>` 的 `operator>>` 仍可能把本地 payload 复制进 transport loan。发布端要直接就地写共享池，应使用 [6.10](#-610-传输层-loan) 的显式 `Publisher<Bytes>::loan()` 路径；若同进程通信走 `intra://`，还可用 `VLINK_INTRA_DATA_DECLARE` 直传 `shared_ptr<IntraDataType>` 彻底跳过序列化（见 [传输后端与 URL §4.6.1](04-transport.md#-461-intra--进程内通信)）。完整后端参数见 [传输后端与 URL](04-transport.md)。

`FastBuffer` 通过插件导入共享资源，机制与下面的 CPU 领域容器不同，见 [6.13](#-613-fastbuffer-插件缓冲区)。

### 6.1.1 容器选型概览

每个领域容器都作为 `Publisher<T>` / `Subscriber<T>` 的消息类型 `T` 使用，按数据语义选择。选定容器后，收发即为常规的发布/订阅用法（见 [通信模型](02-communication.md)）。

| 容器 | 适用数据 | 典型后端 | 结构图 |
| --- | --- | --- | --- |
| `CameraFrame` | 图像帧 / 编码图像 / 编码视频 | `shm://`、`dds://` | camera-frame-structure |
| `PointCloud` | 激光雷达 / 深度点云 | `shm://`、`dds://` | point-cloud-structure |
| `OccupancyGrid` | 2D 占据 / 代价 / SDF 地图 | `shm://`、`dds://` | occupancy-grid-structure |
| `Tensor` | 神经网络张量输入/输出 | `shm://`、`dds://` | tensor-structure |
| `ObjectArray` | 3D 检测 / 跟踪目标列表 | 任意 | — |
| `AudioFrame` | PCM / 编码音频帧 | 任意 | — |
| `RawData` | 自定义二进制负载 | 任意 | — |
| `ProxyData` | 代理层消息信封及原始载荷 | 任意 | proxy-data-structure |
| `FastBuffer` | GPU 图像、张量、点云及其他不透明缓冲区 | 同机、兼容插件 | fastbuffer-layout |

```cpp
vlink::Publisher<vlink::zerocopy::CameraFrame> pub("shm://camera/front");
vlink::Subscriber<vlink::zerocopy::PointCloud>  sub("dds://lidar/points");
```

> 序列化机制见 [消息序列化](03-serialization.md)；`shm` / `shm2` / `zenoh` 传输配置见 [传输后端与 URL](04-transport.md)；`Bytes` 用法见 [基础库](08-base-library.md)。完整示例见 `examples/zerocopy/zerocopy_basic`。

---

## 🧩 6.2 通用容器接口

七个容器共享同一套元数据、方法与所有权模型。本节集中阐述共性，后续各容器节只列各自特有的字段与枚举。

![Header 数据结构](images/header-structure.png)

### 6.2.1 公共元数据 header

七个容器（含 `RawData`）均内嵌一个 `Header header` 成员（40 字节、序列化时随负载一并写入），承载序列号、坐标系标识与时间戳。常用四字段：

| 字段 | 类型 | 含义 |
| --- | --- | --- |
| `header.frame_id` | `char[16]` | 坐标系 / 传感器标识（可不带终止符，读取用 `header.frame_id_view()`） |
| `header.seq` | `uint32_t` | 单调递增序列号，在 `UINT32_MAX` 处回绕，用于检测丢帧 |
| `header.time_meas` | `uint64_t` | 采集时间戳（自 UNIX 纪元起的纳秒） |
| `header.time_pub` | `uint64_t` | 发布时间戳（自 UNIX 纪元起的纳秒） |

`time_pub - time_meas` 为采集到发布的处理延迟；订阅端用「接收时刻 − `time_pub`」估算传输延迟。两个时间戳均为「自 UNIX 纪元起的纳秒」，应用层用标准库取得：

```cpp
// 返回自 UNIX 纪元起的纳秒时间戳，供 header 填写
static uint64_t now_ns() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
}
```

后续各容器示例中省略其余 header 赋值，发布前按下例填写：

```cpp
frame.header.seq       = seq++;
frame.header.time_meas = capture_ts_ns;
frame.header.time_pub  = now_ns();
```

### 6.2.2 公共方法

| 方法 | 语义 |
| --- | --- |
| `create(size)` | 分配并拥有 `size` 字节缓冲区，随后写入 `data()` |
| `data()` / `size()` | 只读负载指针 / 负载字节数 |
| `shallow_copy(ptr, size)` | 借用外部指针，不复制数据（仅五个字节容器） |
| `shallow_copy(other)` | 借用同类对象的缓冲区，并复制其 `header` |
| `deep_copy(ptr, size)`（仅五个字节容器）/ `deep_copy(other)` | 深拷贝，得到独立的拥有缓冲区 |
| `move_copy(other)` | 转移所有权，`other` 随后失效 |
| `is_valid()` | 负载非空且有效 |
| `is_owner()` | 是否拥有当前缓冲区，决定析构是否释放 |
| `check_valid(bytes)` | 快速检查线格式的长度、魔数和主版本，载荷布局在反序列化时校验 |
| `clear()` | 释放拥有的缓冲区并归零字段 |

`PointCloud` 与 `ObjectArray` 为变长记录容器，接口有所不同：`PointCloud` 以 Schema 创建（`create_v3f<...>(count, names)` 等）、`size()` 返回点数、负载指针为 `get_internal_data()`；`ObjectArray` 以 `create(count)` 预分配、`count()` 返回记录数、`objects(i)` 取记录。这两个容器只提供同类对象的 `shallow_copy(other)` / `deep_copy(other)`，没有裸指针 `(ptr, size)` 重载。其余五个容器（`CameraFrame`、`OccupancyGrid`、`Tensor`、`AudioFrame`、`RawData`）适用上表的 `create(size)` / `data()` / `size()` 字节语义，并同时提供 `(ptr, size)` 与 `(other)` 两种借用/拷贝重载。

发布与订阅容器时序列化由框架自动完成。手工编码时，若输出 loan 长度不匹配，或调整输出大小会释放源载荷，`operator>>` 返回 `false`；如果输入 `Bytes` 借用了目标容器拥有的缓冲区，`operator<<` 也会返回 `false`。

### 6.2.3 所有权与借用

内存所有权由创建方式决定，经 `is_owner()` 区分：

| 创建方式 | `is_owner()` | 析构行为 |
| --- | :---: | --- |
| `create(size)` / `deep_copy(...)` | `true` | 释放缓冲区 |
| `shallow_copy(...)` | `false` | 不释放 |
| `move_copy(other)` | 继承 `other` | 取决于源 |

借用（`shallow_copy`）时容器仅持有指针，**源缓冲区的生存期必须覆盖容器的生存期**，否则 `data()` 悬空。边界条件见 [6.11](#-611-生命周期约束)。

---

## 📷 6.3 CameraFrame：图像与编码视频帧

![CameraFrame 数据结构](images/camera-frame-structure.png)

头文件 `include/vlink/zerocopy/camera_frame.h`。携带分辨率、像素格式、通道、采集频率等元数据与像素缓冲区，同时支持原始像素（YUV/RGB/Mono/Bayer/OpenCV 数值格式）与编码帧（JPEG/PNG/WebP/MJPEG/H.26x/AV1）。

常用元数据 setter：`set_width(w)`、`set_height(h)`、`set_format(fmt)`、`set_channel(ch)`、`set_freq(hz)`、`set_stream(s)`（仅编码视频）。对应 getter 为去掉 `set_` 前缀的同名方法。

- 像素格式 `Format`：原始格式 `kFormatYuv420`、`kFormatNv12`、`kFormatNv21`、`kFormatYuyv`、`kFormatBgr888Packed`、`kFormatRgb888Packed`、`kFormatRgb888Planar`、`kFormatMono8`、`kFormatMono16`、`kFormatRgba8888Packed`、`kFormatBgra8888Packed`，通用 OpenCV/ROS 数值格式 `kFormatUint8C1` 到 `kFormatFloat64C4`，Bayer 格式 `kFormatBayerRggb8` 到 `kFormatBayerGrbg16`；编码格式 `kFormatJpeg`、`kFormatPng`、`kFormatMjpeg`、`kFormatH264`、`kFormatH265`、`kFormatH266`、`kFormatAv1`、`kFormatWebp`。
- 编码名转换：`CameraFrame::format_from_encoding("32FC1")` 可从 ROS/OpenCV/codec 名称得到 `Format`；`encoding_from_format(fmt)` 返回规范编码名。
- 原始图像转换用 `convert_to_rgb888(output, stride)` 或 `convert_to_gray8(output, stride)`，直接写入调用方缓冲区。行步长按字节计，默认紧密排列。
- 视频流帧类型 `Stream`（编码视频）：`kStreamI`（关键帧）、`kStreamP`（前向预测帧）、`kStreamB`（双向预测帧）。

```cpp
static constexpr uint32_t kW = 1920;
static constexpr uint32_t kH = 1080;

vlink::Publisher<vlink::zerocopy::CameraFrame> pub("shm://camera/front");
pub.wait_for_subscribers();

vlink::zerocopy::CameraFrame frame;
frame.header.time_pub = now_ns();
frame.set_width(kW);
frame.set_height(kH);
frame.set_format(vlink::zerocopy::CameraFrame::kFormatNv12);
frame.create(kW * kH * 3 / 2);
camera_driver_fill(const_cast<uint8_t*>(frame.data()), frame.size());
pub.publish(frame);
```

```cpp
vlink::Subscriber<vlink::zerocopy::CameraFrame> sub("shm://camera/front");
sub.listen([](const vlink::zerocopy::CameraFrame& frame) {
  if (!frame.is_valid()) {
    return;
  }

  const uint8_t* plane = frame.data();
  process(plane, frame.width(), frame.height());
});
```

编码视频流：发布端经 `shallow_copy(data, size)` 避免先把编码器输出复制进容器，并以 `set_format(kFormatH264)`、`set_format(kFormatH265)`、`set_format(kFormatH266)` 或 `set_format(kFormatAv1)` 与 `set_stream(...)` 标注；普通发布仍会由容器序列化器把 payload 复制进 transport buffer，订阅端再按 `format()` / `stream()` 路由至解码器。

---

## ☁️ 6.4 PointCloud：带 Schema 的点云

![PointCloud 数据结构](images/point-cloud-structure.png)

头文件 `include/vlink/zerocopy/point_cloud.h`。点云容器自带字段 Schema（字段名与类型），收发两端无需额外协议约定即可解读每个点的各字段。最常用的是 `v3f` 系列（XYZ 以 `float` 存储）：

| 方法 | 语义 |
| --- | --- |
| `create_v3f<ExtraT...>(count, names)` | 创建 XYZ + 附加字段的点云，预留 `count` 个点 |
| `push_value_v3f(x, y, z, extras...)` | 追加一个点 |
| `get_value_v3f(index)` | 读第 `index` 个点的 XYZ，返回 `Vector3f` |
| `PointCloud::type_name(type)` | 返回字段类型名，未知类型返回空字符串视图 |
| `get_key_list()` | 按打包顺序返回字段名、逻辑类型和存储字节数；量化点云的前三个坐标仍报告为浮点逻辑类型 |
| `get_key_map()` + `get_value<T>(index, key_map, "field")` | 按字段名读任意字段 |

`size()` 返回当前点数，`pack_size()` 返回单点字节数。需要双精度坐标时改用 `create_v3d` / `push_value_v3d` / `get_value_v3d`。

```cpp
vlink::zerocopy::PointCloud pc;
pc.header.time_pub = now_ns();
pc.create_v3f<float>(100000, {"intensity"});

for (size_t i = 0; i < 100000; ++i) {
  pc.push_value_v3f(x[i], y[i], z[i], intensity[i]);
}

pub.publish(pc);
```

```cpp
sub.listen([](const vlink::zerocopy::PointCloud& pc) {
  if (!pc.is_valid()) {
    return;
  }

  auto key_map = pc.get_key_map();

  for (size_t i = 0; i < pc.size(); ++i) {
    vlink::zerocopy::PointCloud::Vector3f p = pc.get_value_v3f(i);
    float intensity = pc.get_value<float>(i, key_map, "intensity");
    consume(p.x, p.y, p.z, intensity);
  }
});
```

仅含 XYZ 的点云可用 `fill_v3f` 或 `fill_v3d` 从对应的 `Vector3f` 或 `Vector3d` 数组批量覆盖。
输入点数须在预留容量内，量化时跳过越界点，实际写入数由 `size()` 返回。
量化点云可用 `unpack_xyz(dst, offset, count)` 将 XYZ 展开为 `float` 并保留后续字段，输出每点占 `pack_size() + 6` 字节。

海量点云可按需启用以下带宽优化：

| 优化 | 接口 | 效果 |
| --- | --- | --- |
| 精度量化 | `create_v3f(count, names, extent)` | 传入坐标绝对值上界 `extent`，XYZ 按 `int16_t` 量化存储（约省一半带宽），`get_value_v3f` 读取时自动反量化；坐标落在 `(-extent, +extent)` 之外的点在 `push_value_v3f` 时被直接丢弃（非饱和） |
| 垂直排布 | `set_vertical(true)` | 序列化负载按字段成列（SoA），更利于下游熵编码；内存布局不变 |
| 体素降采样 | `downsample(level)`（`level` 取 `1..255`） | 已量化（`extent>0`）且拥有缓冲区的点云原地保留每体素的首个点。借用缓冲区时无法降采样，非空垂直排布点云反序列化后拥有缓冲区 |

启用 `ENABLE_SIMD` 后，批量量化和常见垂直布局按目标指令集加速。体素降采样的 SIMD 路径适用于小端平台上每点 8 字节、量化体素宽度为 2 的幂的布局，其他情况沿用标量实现。

垂直序列化复用输出 `Bytes` 时，若会覆盖或释放源点数据，则返回 `false` 且不修改输出；可改用独立输出缓冲区。

---

## 🗺️ 6.5 OccupancyGrid：2D 占据与代价地图

![OccupancyGrid 数据结构](images/occupancy-grid-structure.png)

头文件 `include/vlink/zerocopy/occupancy_grid.h`。按行主序存储 `width × height` 个同质单元格，内嵌世界坐标变换、阈值、地图 ID 等元数据，语义对齐 ROS `nav_msgs/OccupancyGrid` 并支持更高位宽的单元格类型。

常用 setter：`set_width(w)`、`set_height(h)`、`set_resolution(米/格)`、`set_origin_x/y/z/yaw(...)`、`set_cell_type(t)`、`set_default_value(v)`、`set_occupied_threshold(t)` / `set_free_threshold(t)`、`set_map_id("name")`。

- 单元格类型 `CellType`：`kCellInt8`（ROS 风格 `-1 / 0..100`）、`kCellUint8`（0..254 代价图，255 表示 unknown）、`kCellUint16`（高分辨率代价图）、`kCellFloat32`（概率 / 对数几率 / SDF）。`cell_size()` 返回单元格字节数。
- `to_occupancy` 将原始栅格转换为有符号占用值，`count_above` 一次统计超过两个阈值的格数。`to_grayscale` 将浮点栅格映射为灰度图。
- `(origin_x, origin_y)` 为第 0 行 0 列单元格的左下角，地图绕原点旋转 `origin_yaw` 弧度（遵循 REP-103）。

```cpp
vlink::zerocopy::OccupancyGrid og;
og.header.time_pub = now_ns();
og.set_map_id("global");
og.set_width(400);
og.set_height(400);
og.set_resolution(0.05F);
og.set_origin_x(-10.0F);
og.set_origin_y(-10.0F);
og.set_cell_type(vlink::zerocopy::OccupancyGrid::kCellInt8);
og.set_default_value(-1);

const size_t cells = static_cast<size_t>(og.width()) * og.height() * og.cell_size();
og.create(cells);
std::memset(const_cast<uint8_t*>(og.data()), 0, cells);

pub.publish(og);
```

---

## 🧮 6.6 Tensor：N 维神经网络张量

![Tensor 数据结构](images/tensor-structure.png)

头文件 `include/vlink/zerocopy/tensor.h`。最多 8 维，同时存形状 `shape` 与步长 `strides`，可无损往返非连续视图（如 NCHW 切片）。适用于神经网络输入/输出、特征图、语言模型隐藏态等。

常用 setter：`set_shape(shape, rank)`（同步推导 `strides` 与 `num_elements`）、`set_dtype(t)`、`set_layout("NCHW")`、`set_device(d)`、`set_name(sv)`、`set_model_id(sv)`。量化张量另填 `set_quant_scale` / `set_quant_zero_point`。

- 元素类型 `DataType`：`kInt8`、`kUint8`、`kInt32`、`kInt64`、`kFloat16`、`kBfloat16`、`kFloat32`、`kFloat64` 等。`element_size()` 返回单元素字节数。
- `Tensor::check_bool_data(data, count)` 检查连续布尔张量的每个字节是否为 0 或 1。
- 设备提示 `Device`：`kDeviceCpu`、`kDeviceGpu`、`kDeviceNpu`、`kDeviceDsp`。

```cpp
vlink::zerocopy::Tensor t;
t.header.time_pub = now_ns();
t.set_name("image");
t.set_layout("NCHW");
t.set_dtype(vlink::zerocopy::Tensor::kFloat32);
t.set_device(vlink::zerocopy::Tensor::kDeviceGpu);

uint32_t shape[] = {1, 3, 224, 224};
t.set_shape(shape, 4);

t.create(t.num_elements() * t.element_size());
fill_input(const_cast<uint8_t*>(t.data()), t.size());

pub.publish(t);
```

---

## 🚗 6.7 ObjectArray：3D 检测与跟踪目标列表

头文件 `include/vlink/zerocopy/object_array.h`。变长数组容器，每个 `Object` 记录一个障碍物的姿态、尺寸、运动学、分类与跟踪 ID。`Object` 字段全部公开，可直接读写。

- 容器方法：`create(count)` 预分配 `count` 个槽位、`push_value(obj)` 追加、`objects(i)` 取第 `i` 项只读指针、`count()` 当前数量；元数据 `set_source_id("name")`、`set_channel(c)`。
- `Object` 常用字段：`label[32]`（类别名）、`position[3]`、`size[3]`、`yaw`、`velocity[3]`、`acceleration[3]`、`score`（置信度）、`class_id`、`track_id`、`motion_state`、`source_type`。
- 运动状态 `MotionState`：`kMotionStationary`、`kMotionMoving`、`kMotionStopped`、`kMotionParked`。
- 来源传感器 `SourceType`：`kSourceLidar`、`kSourceCamera`、`kSourceRadar`、`kSourceFusion`、`kSourceUltrasonic`。

```cpp
vlink::zerocopy::ObjectArray arr;
arr.header.time_pub = now_ns();
arr.set_source_id("fusion_v2");
arr.create(256);

vlink::zerocopy::ObjectArray::Object obj;
std::strncpy(obj.label, "car", sizeof(obj.label) - 1);
obj.position[0]  = 12.0F;
obj.size[0]      = 4.5F;
obj.yaw          = 0.1F;
obj.score        = 0.92F;
obj.track_id     = 42;
obj.motion_state = vlink::zerocopy::ObjectArray::kMotionMoving;
obj.source_type  = vlink::zerocopy::ObjectArray::kSourceFusion;
arr.push_value(obj);

pub.publish(arr);
```

借用的记录地址未对齐时，`objects(i)` 返回 `nullptr`，仍可用 `get_value(i, obj)` 读取。

---

## 🔊 6.8 AudioFrame：音频帧（PCM / 编码）

头文件 `include/vlink/zerocopy/audio_frame.h`。传输一段原始 PCM 或编码音频，适用于麦克风采集、TTS 输出、车机语音、车载娱乐音频流等。

常用 setter：`set_sample_rate(hz)`、`set_num_channels(c)`、`set_num_samples(n)`、`set_format(f)`、`set_layout(l)`、`set_codec("PCM")`、`set_language("zh")`（供语音识别使用）。

- 采样/编码格式 `Format`：`kFormatPcmS16`、`kFormatPcmS24`、`kFormatPcmS32`、`kFormatPcmF32`、`kFormatPcmU8`、`kFormatOpus`、`kFormatAac`、`kFormatMp3`、`kFormatFlac`。
- 通道布局 `Layout`：`kLayoutInterleaved`（`L,R,L,R...`）、`kLayoutPlanar`（各通道独立平面）。

```cpp
vlink::zerocopy::AudioFrame frame;
frame.header.time_pub = now_ns();
frame.set_sample_rate(48000);
frame.set_num_channels(2);
frame.set_num_samples(960);
frame.set_format(vlink::zerocopy::AudioFrame::kFormatPcmS16);
frame.set_layout(vlink::zerocopy::AudioFrame::kLayoutInterleaved);
frame.set_codec("PCM");

const size_t payload = frame.num_samples() * frame.num_channels() * sizeof(int16_t);
frame.create(payload);
capture_pcm(const_cast<uint8_t*>(frame.data()), payload);

pub.publish(frame);
```

---

## 📦 6.9 RawData：自定义二进制负载

头文件 `include/vlink/zerocopy/raw_data.h`。最简容器，仅封装一个 `Header` 与一段无类型字节缓冲区，适合承载自定义协议结构体。经 `create(size)` 分配后写入 `data()`，订阅端按约定结构体解读；`shallow_copy(ptr, size)` 可避免先复制进本地容器，但普通发布仍会把 payload 复制进 transport buffer。

```cpp
struct MyProtocol {
  uint32_t cmd;
  uint32_t flags;
  float    payload[256];
};

vlink::zerocopy::RawData rd;
rd.header.time_pub = now_ns();
rd.create(sizeof(MyProtocol));
auto* proto = reinterpret_cast<MyProtocol*>(const_cast<uint8_t*>(rd.data()));
proto->cmd = 0x1001;
pub.publish(rd);
```

```cpp
sub.listen([](const vlink::zerocopy::RawData& rd) {
  if (!rd.is_valid() || rd.size() < sizeof(MyProtocol)) {
    return;
  }

  const auto* proto = reinterpret_cast<const MyProtocol*>(rd.data());
  handle(proto->cmd);
});
```

代理层另有内部容器 `ProxyData`（`include/vlink/zerocopy/proxy_data.h`），供 VLink 代理路由使用，普通应用一般不直接操作。

![ProxyData 数据结构](images/proxy-data-structure.png)

### 6.9.1 统一只读解析 `MessageParser`

需要在运行期按序列化类型读取消息的工具和扩展，应包含 `<vlink/zerocopy/message_parser.h>` 并使用 `vlink::zerocopy::MessageParser`。解析器统一识别 `RawData`、`CameraFrame`、`PointCloud`、`ProxyData`、`OccupancyGrid`、`Tensor`、`ObjectArray`、`AudioFrame` 与 `FastBuffer` 九种类型；CLI、viewer、analyzer、Web 桥接和 Python 绑定的通用字段读取使用这一入口，避免各层重复维护类型识别、边界检查与字段类型转换。为避免热路径回退，viewer 和 Web 可视化中 CameraFrame / PointCloud 的专用实时渲染可以直接调用对应容器 codec，绕过通用字段解析器。各容器 codec 仍是底层序列化实现。

```cpp
vlink::zerocopy::MessageParser parser;

if (!parser.parse(serialized_type, bytes)) {
  return;
}

vlink::zerocopy::MessageParser::Value value;

if (parser.value("header.time_meas", value)) {
  consume(value);
}

if (parser.value("data", 3, "track_id", value)) {
  consume(value);
}
```

根字段使用点路径，例如 `header.frame_id`、`width`、`dtype`。变长集合通过 `value(collection, index, field, out)` 读取：`PointCloud.data[N].field` 与 `ObjectArray.data[N].field` 读取记录字段，`OccupancyGrid.data[N].value` 和 `Tensor.data[N].value` 读取标量，张量按当前 `shape` 的逻辑行优先顺序展开并按 `strides` 定位。空秩、零维长或载荷不足时，数据集合长度为 0。`Tensor.shape[N].value` / `strides[N].value` 读取维度信息。`collection_size()` 提供统一的边界；`fields()` 与 `element_fields()` 可用于动态 UI 或 schema 构建。

`Field` 描述符除字段名与 `Value` 类型外，还带有呈现语义：`enum_kind` 标明字段编码的内置枚举（供解析出符号名）、`is_time` 标明纳秒时间戳、`is_bool` 标明布尔、`is_reserved` 标明可隐藏的保留槽。基于这些元数据，同一头文件提供一个纯反射驱动的可读渲染器 `format_message(parser, options)`：它遍历 `fields()` / `element_fields()` 生成规范文本，包括 `header {}`、PointCloud 的 `protocol {}` 与逐点展开、Tensor shape、枚举符号名、日期、十六进制和布尔；其他二进制集合保持摘要形式。`vlink-parse`、`vlink-efbs`、`vlink-eproto` 共用这一渲染器，输出保持一致。

`Value` 保留 `int64_t` / `uint64_t` 的整数精度。只有调用 `numeric(..., double&, &precision_loss)` 为 ExprTk 等浮点计算显式转换时，超过 IEEE-754 精确整数范围的值才会通过 `precision_loss` 报告精度损失。解析得到的容器可能借用输入 `Bytes` 的存储，因而输入缓冲区必须至少与解析器同寿命，并且在解析器有效期间不得修改其内容、大小、容量或底层存储。Python 的 `parse()` / `parse_type()` 成功后会保活并固定输入 `Bytes`。释放解析结果前，对输入调用 `clear()` 或 `resize()` 会抛出 `BufferError`，调用方仍须避免原地改写内容。

---

## 🚀 6.10 传输层 loan

![SHM 零拷贝流程](images/shm-zerocopy-flow.png)

loan 作用于跨进程搬运阶段：发布端从共享内存池借出缓冲区写数据，订阅端收到指向同一块内存的指针。`is_support_loan()` 仅在 `shm://`、`shm2://` 以及显式开启共享内存的 `zenoh://?shm=1` 上返回 `true`；其余后端返回 `false`，此时 `loan()` 返回空 `Bytes`，照常用 `publish()` 发布即可，仅不享受传输层零拷贝。

| 方法 | 语义 |
| --- | --- |
| `is_support_loan()` | 查询当前后端是否支持 loan |
| `loan(size)` | 从共享内存池借出 `size` 字节缓冲区，失败返回空 `Bytes` |
| `return_loan(bytes)` | 归还借出但未发布的缓冲区 |

Zenoh 的 `is_support_loan()` 表示配置已启用借用能力，不要求 lazy provider 此刻已经就绪。小于 loan 阈值或 provider 尚在初始化时，`loan()` 可以返回普通拥有型 `Bytes`；provider 就绪后的大消息自动使用 SHM，无需重新初始化节点。可用 `Bytes::is_loaned()` 区分实际借用与普通缓冲。

```cpp
vlink::Publisher<vlink::Bytes> pub("shm://camera/raw");
pub.wait_for_subscribers();

if (pub.is_support_loan()) {
  vlink::Bytes buf = pub.loan(1920 * 1080 * 3 / 2);

  if (!buf.empty()) {
    camera_driver_fill(buf.data(), buf.size());
    if (!pub.publish(buf)) {
      pub.return_loan(buf);
    }
  }
}
```

边界条件：借出后若未 `publish()`，必须显式 `pub.return_loan(buf)`，否则共享内存池会耗尽；`publish()` 返回 `false` 时同样应调用 `return_loan()`——对已被后端消费的缓冲区该调用是无害空操作。

订阅端在回调返回后自动归还 loan；若需在回调外继续使用数据，应在回调内完成拷贝（如容器的 `deep_copy`）。

SHM、SHM2、Zenoh 的 Client 将请求交给后端后，由后端消费借用；未连接、等待超时或请求未提交时由 Client 归还。自动序列化在交付后端之前失败时，仍由公共序列化调用方归还。

显式借用也适用于混合类型 RPC：`Client<Bytes, T>` 直接发送借出的请求；`Server<T, Bytes>` 的同步回调可将 `loan()` 结果移动到响应出参，由后端消费。

> 安全端点发送前会生成密文缓冲区。`is_support_loan()` 只反映传输能力，因此安全发布、RPC 请求和响应都应使用普通缓冲区。已经显式借出的块须由调用方通过 `return_loan()` 归还。容器层借用不受影响，加密管线见 [安全加密](07-security.md)。

loan 的完整传输配置见 [传输后端与 URL](04-transport.md)。

---

## ⏳ 6.11 生命周期约束

本节描述 CPU 领域容器的借用；FastBuffer 的资源引用见 [6.13](#-613-fastbuffer-插件缓冲区)。

`Getter` 缓存和 `Client` 的同步出参、optional 与 future 为上述 CPU 容器保留独立载荷。`Subscriber` 和 `Client` 的回调接收遵循下述借用约束。PointCloud 的 vertical 解码本身已有独立存储，直接转移即可。

借用机制（`shallow_copy`、容器反序列化、loan）只持有指针，不复制数据。两条约束可避免悬空：

**约束一：源缓冲区的生存期必须覆盖借用它的容器。** 容器反序列化后 `data()` 指向接收 `Bytes` 的内部存储，`Bytes` 必须在容器之后析构。

```cpp
vlink::Bytes bytes = recv();
vlink::zerocopy::RawData rd;
rd << bytes;
process(rd);
```

上例中 `bytes` 在 `rd` 之前声明、在同一作用域内更晚析构，`rd.data()` 在 `process` 期间始终有效。若 `bytes` 先于 `rd` 离开作用域，`rd.data()` 即悬空。

**约束二：`move_copy` 后源对象失效。** 转移所有权后源对象 `is_valid()` 为 `false`，不可再用。`shallow_copy(other)` 复制 `header` 但数据仍为借用，源对象同样须更长寿；需要独立缓冲区时改用 `deep_copy()`。

---

## ⚖️ 6.12 容器与裸 Bytes 的对照

| 维度 | 裸 `Bytes` | zerocopy 容器 |
| --- | --- | --- |
| 元数据 | 无 | 宽高 / 格式 / 形状 / 时间戳 / 类别等 |
| payload 解码拷贝 | 无，回调直接接收 `Bytes` 视图（回调返回后接收缓冲自动归还） | 无（容器内部借用接收缓冲区） |
| 格式校验 | 无 | 有（`check_valid`） |
| 跨语言互操作 | 需自行约定协议 | 内置 Schema（`PointCloud` / `Tensor`） |
| 适用场景 | 通用小消息 | 传感器 / 模型 / 地图 / 检测 / 音频大负载 |

判据：小消息或已有自定义序列化时用 `Bytes`；传感器领域大负载可用对应领域容器取得结构化元数据与接收侧 payload 借用。普通容器发布仍可能复制进 transport buffer；发布端要直接写共享池须使用 `Publisher<Bytes>::loan()`。

---

## 🧩 6.13 FastBuffer 插件缓冲区

`vlink::zerocopy::FastBuffer` 持有资源地址、Header、动态 CPU 元数据和预留字段，支持 GPU、普通内存及插件提供的共享、DMA 或虚拟内存。它不限定相机语义；张量、点云、深度图和模型中间结果都可以使用，格式、形状与步长由应用约定在 Metadata buffer 中。

![FastBuffer 布局与数据路径](images/fastbuffer-layout.png)

| 对象部分 | 字节数 | 含义 |
| --- | ---: | --- |
| Header | 40 | 序号、时间戳等 |
| Buffer | 32 | 本进程地址、大小、资源句柄、设备及内存类型 |
| Metadata 指针 | 8 | 独立分配的可变长 CPU Bytes |
| reserved_buf_ / reserved_buf2_ | 16 | 2 个 uint64_t，复制与序列化保留 |
| 总计 | 96 | 本地对象布局，不作为线格式契约 |

包含 `<vlink/zerocopy/fast_buffer.h>` 即可使用。该头文件不依赖插件接口；`MemoryType`、`Config`、`Access` 和 `Storage` 均由 FastBuffer 定义，枚举底层类型为 `uint8_t`。插件接口、Manager 与发布池分别位于同目录的 `fast_buffer_plugin_interface.h`、`fast_buffer_manager.h`、`fast_buffer_pool.h`。

首次构造 `FastBuffer` 或 `FastBufferPool` 时初始化进程内 `vlink::FastBufferManager` 单例。`VLINK_FASTBUFFER_PLUGIN` 未设置或为空时使用普通 CPU 内存；为 `shm` 时使用命名共享内存分配的 CPU 内存，可跨进程共享；其余值按 `Plugin` 规则加载指定插件，显式失败不会回退到 CPU。后续修改环境变量不切换插件。插件由 Manager 持有，FastBuffer 不保存插件指针。Manager 统一管理本地引用。所有支持共享的插件都由核心的共享内存控制块协调跨进程生命周期，插件只负责导出、导入、释放和销毁原生资源；hbmem 的 SDK 引用只维持导入映射的存活，复用与释放同样以读者表为准。

| 操作 | 行为 |
| --- | --- |
| `create(size, config)` | 请求指定内存域；不支持则失败 |
| `address()` | 返回本进程不透明地址；不能据此认定 CPU 可访问 |
| `map(access)` / `unmap(access)` | 成对进行 CPU 访问与必要缓存维护；设备专用内存可不支持 |
| `copy_to_host()` / `copy_from_host()` | 显式 CPU 数据传输 |
| `shallow_copy()` | 保留同一资源与元数据，源对象释放后仍可使用 |
| 拷贝 / `deep_copy()` | 复制实际数据与元数据，得到独立资源 |
| `set_metadata()` / `get_metadata()` | 设置或读取可变长 CPU 元数据；拥有型右值可移动 |
| `get_reserved()` / `get_reserved2()` | 分别访问两个 uint64_t 预留字段 |

### 6.13.1 发布池与跨进程生命周期

发布方通过 `vlink::zerocopy::FastBufferPool` 复用分配：`create(size, depth, config)` 一次分配 `depth` 个等长缓冲；`acquire(buffer)` 先清空 `buffer`，再按轮转顺序取出既无本地持有者、也无存活导入进程引用的槽位，没有可用槽位时返回 `false`，由发布方决定丢帧或稍后重试；`clear()` 释放池的引用，已取出的缓冲继续有效。池由单线程驱动。

核心为每个已导出的分配维护一个共享内存控制块，保存协议 ID、大小、所有者身份、generation 与最多 32 个读者进程的身份表，其后紧随插件原生描述符。生命周期规则：

- 复用或退休分配前先递增 generation。携带旧 generation 的描述符导入失败，消息按队列溢出丢弃，发布方不需要导入确认；`depth` 应大于最慢订阅者的队列深度加其保留的帧数。
- 进程身份为 PID 加内核启动时间；参与共享的进程须处于同一 PID 与 time 命名空间（Linux 记录 `/proc/self/ns/pid`、`/proc/self/ns/time`，启动时间随读取方的 time 偏移变化），不同命名空间的导入失败、扫描跳过。`acquire()` 与最终释放遇到读者表非空时逐项检测存活，已崩溃的读者进程直接清除；导入时检测所有者存活，所有者已崩溃则导入失败，unlink 其控制块并调用插件 `destroy_handle()` 清理原生命名资源。Linux、QNX 上 Manager 构造时扫描 `/dev/shm`（QNX 为 `/dev/shmem`）中同协议、所有者已死的控制块并同样清理，其他协议的残留留给其自身 provider 的进程；内置 `shm` provider 的每个分配段自带所有者身份，未导出的分配同样在构造时回收。macOS 无法枚举 POSIX 共享内存，残留只能由后续导入清理。存活检测把"进程存在但不可检视"视为存活，不会误清跨用户的活进程。
- 任何调用都不等待其他进程。最终释放时若仍有存活读者，分配进入 Manager 的退休列表，由后续创建、释放或非空池的 `acquire()` 回收；Manager 析构时仍被引用的分配记录日志后照常释放，效果与进程退出一致，读者已建立的映射在平台允许时继续有效。
- 读者进程首次导入某个 generation 时附加控制块并调用插件导入；本地引用仍存续期间的重复导入共享同一本地资源，只增加本地引用，全部释放后再导入需重新附加。导入方再导出时使用其导入时的 generation，owner 退休后的分配不会重新可导入。`acquire()` 交付前同步 provider，本地读者已释放但未完成的设备任务先于复用完成。

线格式为 `magic(4) + version(4) + 固定元数据(88) + 动态元数据(M) + payload(N) + magic(4)`，固定开销 100 字节。共享模式的 payload 是 40 字节的控制块名称加 generation，插件原生描述符保存在控制块内；Host 模式保存实际字节。普通 CPU 默认实现没有跨进程共享描述符，序列化会复制数据；`shm` 与 GPU 插件只传递描述符，payload 留在原分配中。共享模式支持 Linux、macOS、Windows、QNX；Android 缺少命名共享内存，该模式使用 Host 字节传递，内置 `shm` provider 在 Android 不可用。

`MessageParser` 的解析与打印只读取元数据，不加载 GPU 插件，也不解引用设备地址；打印支持数值与枚举名称，2 个预留槽以隐藏根字段 `reserved`、`reserved2` 暴露。类型化复制使用 `copy_to<FastBuffer::Metadata>()`。Python 提供 `FastBuffer`、`FastBufferPool`、配置、元数据、预留槽及显式 Host 复制；`address()` 同样不是可直接读取的 CPU 指针。

FastBuffer 不内置录制转换。需要录制时，可通过已有的 `BagPluginInterface::on_write()` 在资源仍有效时调用 `copy_to_host()`，转换为 RawData、CameraFrame 等消息，并同步更新 `ser_type` 与 `schema_type`；共享描述符本身不适合离线回放。

共享资源的生命周期契约见 [FastBufferPluginInterface](../include/vlink/zerocopy/fast_buffer_plugin_interface.h)。

三个独立实现与构建入口见 [examples/fastbuffer](../examples/fastbuffer/README.md)。不支持的内存域或原生导入操作返回失败，不以 CPU 拷贝冒充 GPU 零拷贝。

---

## 🔗 相关文档

- [通信模型](02-communication.md) —— Publisher / Subscriber 收发用法与节点生命周期
- [消息序列化](03-serialization.md) —— 序列化类型与零拷贝读写的关系
- [传输后端与 URL](04-transport.md) —— shm / shm2 / zenoh 传输与 loan 配置
- [QoS 配置](05-qos.md) —— 可靠性、历史深度与 profile
- [安全加密](07-security.md) —— 序列化之后的认证加密管线；启用后 transport loan 被关闭
- [基础库](08-base-library.md) —— `Bytes` 类 API 与基础组件
