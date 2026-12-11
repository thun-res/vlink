# 示例 4：生产级机器人全栈编排与跨终端运维（robot_stack）

演示真实机器人/具身智能/自动驾驶系统的生产级部署与双终端运维闭环：

- **双功能组进程隔离**：`sensors` 组与 `perception` 组分别托管于独立进程，通过 `shm2://` 跨进程通信并配置 `[group.limits]` 资源配额、`watchdog_ms` 看门狗与失败自动重启；
- **硬依赖与软依赖并存**：`perception` 硬依赖 `group:sensors`，独立实时控制插件 `control_rt`（`dedicated` + `lockfree`）与外部 `health_daemon` 软依赖（`after`）`group:perception`；
- **内嵌 `ProxyServer` 与加密内部管控**：默认开启 `[proxy]`（可直接接入 `vlink-viewer` / `vlink-webviz` / `vlink-monitor`），内部控制通道默认走加密 VLink RPC 且关闭服务发现；
- **C++ / Python 跨终端运维客户端**：演示 `Launcher::list_instances()`、`wait_instance_ready()`、`LauncherClient` 查询状态/DAG 耗时/事件及单元/功能组热重启。

## 构建与演练（在仓库根目录执行）

```bash
# 1. 部署预检与进程拓扑检视
./build/output/bin/vlink-launcher validate --deployment examples/launcher/robot_stack/robot_stack.toml
./build/output/bin/vlink-launcher inspect examples/launcher/robot_stack/robot_stack.toml

# 2. 终端 A：启动全栈（带内嵌 ProxyServer 与加密管控通道）
./build/output/bin/vlink-launcher run examples/launcher/robot_stack/robot_stack.toml

# 3. 终端 B：交互式 TUI / CLI / C++ / Python 跨终端运维
./build/output/bin/vlink-launcher top robot-stack-demo
./build/output/bin/example_launcher_ops_client robot-stack-demo --restart-unit health_daemon
python3 examples/launcher/robot_stack/ops_client.py robot-stack-demo --restart-group perception
./build/output/bin/vlink-launcher stop robot-stack-demo
```
