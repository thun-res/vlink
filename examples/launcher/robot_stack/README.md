# 多进程组编排与跨终端运维

按[示例首页](../README.md)构建全部示例并加载环境。运行完整实例需要 `seamless_switch` 和 `deterministic_pipeline` 的插件，以及 `watchdog_daemon` 的服务程序。[清单](robot_stack.toml) 使用 DDS 管控通道、`shm2://` 业务通信和内嵌代理（`ENABLE_PROXY=ON`）。启用安全支持时，内部管控通道默认加密。

终端 A 先检查部署依赖与宿主划分，再启动实例。

```bash
vlink-launcher validate --deployment examples/launcher/robot_stack/robot_stack.toml
vlink-launcher inspect examples/launcher/robot_stack/robot_stack.toml
vlink-launcher run examples/launcher/robot_stack/robot_stack.toml
```

`sensors` 和 `perception` 各占一个宿主进程，后者通过 `depends_on` 依赖前者。`control_rt` 使用独立调度器，外部服务 `health_daemon` 由看门狗监督。两者都通过 `after` 排在 `perception` 之后。父进程没有共享 DAG 任务，单步诊断见 [deterministic_pipeline](../deterministic_pipeline)。

终端 B 查看状态（按 `q` 退出仪表盘），然后用 C++ 客户端重启服务。Python 客户端可选，需在配置时加上 `-DENABLE_PYTHON_API=ON` 并构建 Python 绑定。

```bash
vlink-launcher top robot-stack-demo
example_launcher_ops_client robot-stack-demo --restart-unit health_daemon
python3 examples/launcher/robot_stack/ops_client.py robot-stack-demo --restart-group perception
vlink-launcher stop robot-stack-demo
```
