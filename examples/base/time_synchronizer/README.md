# ⏱️ time_synchronizer —— `vlink::TimeSynchronizer` 多路消息滑窗时间对齐

多传感器融合（如 30 Hz 相机 + 10 Hz 激光雷达 + 200 Hz IMU）需要在不同采样率与传输抖动下按纳秒时间戳配对消息。`TimeSynchronizer<MsgsT...>` 位于 `vlink/base/`，既可独立对任意内存消息流做精确（`kPolicyExact`）或近似滑窗（`kPolicyApproximate`）对齐，也可直接通过 `bind()` 接入多路 `Subscriber`。

## 🧩 核心 API

| API | 用途 |
|-----|------|
| `TimeSynchronizer<MsgsT...>(queue_size, max_interval_ns, cb)` | 构造近似时间同步器（默认 `kPolicyApproximate`） |
| `TimeSynchronizer<MsgsT...>(Config, cb)` | 按显式策略（`kPolicyExact` / `kPolicyApproximate`）构造 |
| `set_callback(cb)` | 设置或替换同步元组回调 `void(const MsgsT&...)` |
| `set_timestamp_extractor<I>(fn)` | 为无内置时间戳字段的消息类型自定义纳秒提取函数 |
| `set_inter_message_lower_bound(ch, ns)` | 设置通道最小帧间隔提示，消除同周期慢传感器的等待延迟 |
| `push<I>(msg)` / `push<I>(ts_ns, msg)` | 自动提取或显式指定纳秒时间戳推入第 `I` 路消息 |
| `bind(sub0, sub1, ...)` | 一次性绑定多路 `Subscriber` / `Getter` 的 `listen()` 回调 |
| `flush()` / `clear()` | 流结束时排空满足容差的待定组 / 清空全部滑窗缓冲 |
| `get_stats()` / `reset_stats()` | 读取或清零 `matched` 与 `dropped` 计数 |

## 🚀 最小可运行示例

```cpp
#include <vlink/base/time_synchronizer.h>
#include <vlink/zerocopy/camera_frame.h>
#include <vlink/zerocopy/point_cloud.h>

struct ImuSample {
  uint64_t timestamp{0U};
  float gyro_z{0.0F};
};

int main() {
  vlink::TimeSynchronizer<vlink::zerocopy::CameraFrame, vlink::zerocopy::PointCloud, ImuSample> sync(
      /*queue_size=*/32U, /*max_interval_ns=*/15'000'000ULL,
      [](const auto& cam, const auto& lidar, const ImuSample& imu) {
        // 在此处理时间跨度 <= 15 ms 的对齐元组
        (void)cam;
        (void)lidar;
        (void)imu;
      });

  // 方式一：离线或自定义流水线直接推入（拥有型右值自动零拷贝转移缓冲）
  vlink::zerocopy::CameraFrame cam_frame;
  cam_frame.header.time_meas = 100'000'000ULL;
  cam_frame.create(256U);

  vlink::zerocopy::PointCloud point_cloud;
  point_cloud.header.time_meas = 100'000'000ULL;
  point_cloud.create_v3f<float>(1U, {"intensity"});
  point_cloud.push_value_v3f(1.0F, 2.0F, 0.5F, 1.0F);

  sync.push<0>(std::move(cam_frame));
  sync.push<1>(std::move(point_cloud));
  sync.push<2>(ImuSample{100'000'000ULL, 0.01F});
  sync.flush();

  // 方式二：在线通信直接绑定多路 Subscriber
  // sync.bind(cam_sub, lidar_sub, imu_sub);

  return sync.get_stats().matched == 1U ? 0 : 1;
}
```

在线绑定时，消息类型须支持 VLink 序列化。上面的 `ImuSample` 用于离线推送，三路订阅示例见[同步器测试](../../../test/base/time_synchronizer_test.cc)。

内置零拷贝容器默认优先读取 `header.time_meas`，为 `0` 时自动回退至 `header.time_pub`；`FastBuffer` 与持有自有载荷的 `std::shared_ptr<T>` 保留引用。借用外部数据的 `Frame`、`Bytes` 和零拷贝视图会复制载荷，避免原始缓冲失效。

## 🎯 何时用

- 硬件同步触发或同源拆分的多路流精确配对：使用 `TimeSynchronizerBase::kPolicyExact`。
- 相机、激光雷达、毫米波雷达、IMU 等异频异步传感器融合：使用默认 `kPolicyApproximate` 并设置业务允许的 `max_interval_ns`。
- 双目相机或多雷达等同频低帧率传感器：配合 `set_inter_message_lower_bound()` 在最后一帧到达时立即触发回调，无需等待下一周期样本确认。

## 🔗 参考

- `include/vlink/base/time_synchronizer.h` —— `TimeSynchronizer` 公共头文件
- `doc/08-base-library.md` —— `vlink/base/` 基础库文档
- `doc/06-zerocopy.md` —— 零拷贝容器与 `Header` 时间戳约定
