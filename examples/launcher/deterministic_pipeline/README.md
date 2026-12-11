# 示例 2：确定性自动驾驶 DAG 数据流与帧诊断（deterministic_pipeline）

演示 5 节点真实 VLink Pub/Sub 数据流流水线：
- `camera`（`CameraDriverModule`）每帧发布图像帧元数据；
- `perception`（`PerceptionModule`）与 `localization`（`LocalizationModule`）并发消费图像帧，前者同时演示 `WheelTimer`、`ctx.exec(Schedule::Config)` 预算监控与 C++20 协程健康检查；
- `planner`（`PlannerModule`，`LauncherComponent<Bytes, std::string>`）多通道融合障碍物与最新位姿输出轨迹；
- `control`（`ControlRtModule`）运行在独立 `dedicated` + `lockfree` 实时控制调度器上消费轨迹指令。

`main.cc` 直接加载 `pipeline.toml`，通过 `Launcher::step()` 逐帧确定性推进共享进程内 DAG 并打印 `dag_diagnostics()` 各 DAG 节点回调微秒耗时（注：`LauncherComponent::on_proc` 消息融合与 `dedicated` 独立控制循环在各自队列异步执行，不计入单步 DAG 回调耗时）。

## 运行示例（在仓库根目录执行）

```bash
./build/output/bin/vlink-launcher graph examples/launcher/deterministic_pipeline/pipeline.toml
./build/output/bin/vlink-launcher run examples/launcher/deterministic_pipeline/pipeline.toml
./build/output/bin/example_launcher_pipeline ./build/output/lib examples/launcher/deterministic_pipeline/pipeline.toml
```
