# Launcher 示例

本目录收录 4 个覆盖算法研发到生产部署全链路的典型 Launcher 示例工程：

| 示例 | 产物 | 核心场景 |
| ---- | ---- | -------- |
| [seamless_switch](seamless_switch) | `liblauncher_switch_module.so` · `example_launcher_switch_standalone` | 基于 `LauncherComponent<Bytes, std::string>` 多通道融合与 `latest_only`，演示同份源码零改动切换：① 单进程插件（`intra://`）、② 双功能组跨进程隔离（`shm2://`）、③ `vlink-launcher exec` 单模块调试、④ `VLINK_LAUNCHER_MAIN` 独立可执行文件 |
| [deterministic_pipeline](deterministic_pipeline) | `liblauncher_pipeline_module.so` · `example_launcher_pipeline` | 5 节点真实 VLink 数据流自动驾驶 DAG（`camera` → `perception` + `localization` → `planner` → 独立 `dedicated` + `lockfree` `control`），覆盖确定性 `Launcher::step()` 单步推进、`dag_diagnostics()` 帧耗时诊断、`WheelTimer`、`exec(Schedule::Config)` 与 C++20 协程 |
| [watchdog_daemon](watchdog_daemon) | `example_launcher_watchdog_service` · `example_launcher_watchdog_demo` | 外部服务 `LauncherNotify::ready()` 就绪门控、`heartbeat()` 喂狗、`set_status()` 状态上报、`[process.limits]` 资源限额、看门狗超时强杀、指数退避重启与 `events()` 生命周期回溯 |
| [robot_stack](robot_stack) | `example_launcher_ops_client` · `ops_client.py` · `robot_stack.toml` | 生产级多进程组编排 + 内嵌 `ProxyServer` + 资源配额 + 硬/软依赖，配套 C++ 与 Python 跨终端运维客户端演示实例发现、就绪等待、DAG 诊断、单单元/功能组热重启与交互 TUI |

构建时启用 `-DENABLE_LAUNCHER=ON -DENABLE_EXAMPLES_ALL=ON`，各子目录 README 提供了可直接执行的完整命令。
