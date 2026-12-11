# 示例 2：确定性自动驾驶 DAG 数据流与帧诊断（deterministic_pipeline）

演示 5 节点真实 VLink Pub/Sub 数据流流水线：
- `camera`（`CameraDriverModule`）每帧发布图像帧元数据；
- `perception`（`PerceptionModule`）与 `localization`（`LocalizationModule`）并发消费图像帧，前者同时演示 `WheelTimer`、`ctx.exec(Schedule::Config)` 预算监控与 C++20 协程健康检查；
- `planner`（`PlannerModule`，`LauncherComponent<Bytes, std::string>`）多通道融合障碍物与最新位姿输出轨迹；
- `control`（`ControlRtModule`）运行在独立 `dedicated` + `lockfree` 实时控制调度器上消费轨迹指令。

`main.cc` 直接加载 `pipeline.toml`，通过 `Launcher::step()` 逐帧确定性推进并打印 `dag_diagnostics()` 每节点微秒耗时。

## 运行示例（在仓库根目录执行）

```bash
./build/output/bin/vlink-launcher graph examples/launcher/deterministic_pipeline/pipeline.toml
./build/output/bin/vlink-launcher run examples/launcher/deterministic_pipeline/pipeline.toml
./build/output/bin/example_launcher_pipeline ./build/output/lib examples/launcher/deterministic_pipeline/pipeline.toml
```
