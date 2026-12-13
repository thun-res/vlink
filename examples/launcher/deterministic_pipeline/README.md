# 确定性调度与帧诊断

按[示例首页](../README.md)构建并加载环境。在仓库根目录执行以下命令。

```bash
pipeline=examples/launcher/deterministic_pipeline/pipeline.toml
vlink-launcher graph "$pipeline" --text
vlink-launcher graph "$pipeline" --schedulers --text
vlink-launcher graph "$pipeline" --schedulers > tasks.dot
example_launcher_pipeline

# 按清单中的 tick_ms = 100 自动推进，按 Ctrl+C 退出
vlink-launcher run "$pipeline"
```

数据从 `camera` 流向 `perception` 和 `localization`，再由 `planner` 融合并发给 `control`。清单中的 `depends_on` 让订阅者先于发布者启动，因此 `graph` 展示的依赖方向与消息流向相反。

[main.cc](main.cc) 将 `tick_ms` 设为 0，调用 8 次 `Launcher::step()`。`dag_diagnostics()` 统计 `graph --schedulers` 列出的 4 个节点的 `on_tick()` 耗时。异步消息回调 `on_proc()` 和独立调度器上的 `control` 不计入这组数据。

从其他目录运行时，可用 `example_launcher_pipeline <插件目录> <清单路径>` 显式指定路径。
