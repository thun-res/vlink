# 同一模块的四种运行方式

按[示例首页](../README.md)构建并加载环境。前两条命令使用同一份 `SensorModule` 和 `ConsumerModule`，通过清单中的 `mode` 与 `remaps` 切换部署方式。

```bash
# 同进程插件通过 intra:// 通信，传感器发布 5 组样本后退出
vlink-launcher run examples/launcher/seamless_switch/plugin_mode.toml

# sensors 与 perception 分别运行在独立宿主中，通过 shm2:// 通信，按 Ctrl+C 退出
vlink-launcher run examples/launcher/seamless_switch/process_group_mode.toml

# 只运行传感器，分别使用插件入口与 VLINK_LAUNCHER_MAIN 独立入口
vlink-launcher exec launcher_switch_module --class SensorModule --params '{"max_samples":5}' --period-ms 100
example_launcher_switch_standalone --params '{"max_samples":5}' --period-ms 100
```
