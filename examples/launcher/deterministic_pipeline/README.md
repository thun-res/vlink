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

每帧由 `camera` 写入帧号，`localization` 和 `perception` 分别计算位置和车辆数，`planner` 只融合帧号相同的结果。四个模块通过 `intra://...#direct` 的 `Setter` / `Getter` 同步传递数值。`control` 先于 `planner` 启动，在独立调度器上异步接收轨迹。

启用 C++20 协程且 `enable_coro = true` 时，`perception` 在 `on_tick()` 中通知常驻协程，后者按模块优先级恢复并上报最新帧号。连续通知可合并，`step()` 不等待状态上报。

[main.cc](main.cc) 将 `tick_ms` 设为 0，默认合成 8 帧，每次调用 `Launcher::step()` 后核对 `planner` 的输出帧号。`dag_diagnostics()` 统计 `graph --schedulers` 列出的 4 个节点的 `on_tick()` 耗时。异步消息回调 `on_proc()` 和独立调度器上的 `control` 不计入这组数据。

从其他目录运行时，可用 `example_launcher_pipeline <插件目录> <清单路径>` 显式指定路径。

## 录制并逐帧回放

用[进程级自动录制](../../../doc/09-recording.md#-910-进程级自动录制)保存一次合成演示，再将 `--bag <文件>` 放在命令末尾。

```bash
VLINK_BAG_PATH=frames.vcap example_launcher_pipeline
example_launcher_pipeline --bag frames.vcap
```

`BagReader::read_next()` 按包内顺序读取 `intra://ad/camera/front#direct`。每条 `Set` 记录携带一个本机字节序的 `uint64_t` 帧号，程序经同步通道送入 `camera`，立即推进一帧。帧号可不连续，`Get` 记录不会重复触发计算。以上两次运行应均显示 4 个节点各 `runs=8`，最终状态为 `planner:frame#8`。

回放时忽略 `VLINK_BAG_PATH`，避免自动录制覆盖输入包。读取失败、没有匹配的 `Set` 记录、帧号解码失败或输出帧号不符时，示例打印错误并以非零状态退出。
