# 示例 1：插件与进程无感切换（seamless_switch）

演示同一份 C++ 业务模块源码（`SensorModule` + 基于 `LauncherComponent<vlink::Bytes, std::string>` 的 `ConsumerModule`）如何通过 TOML 配置与 `remaps` 零代码切换 4 种部署形态：

1. **同进程插件（`intra://`）**：`plugin_mode.toml` 将 `shm://` 重映射到 `intra://`，所有模块跑在同一进程内零开销调试；
2. **双功能组跨进程隔离（`shm2://`）**：`process_group_mode.toml` 将 `sensor`（`sensors` 组）与 `consumer`（`perception` 组）拆到两个独立宿主进程，通过 `remaps = { "shm://" = "shm2://" }` 实现真实跨进程共享内存通信；
3. **单模块直跑**：`vlink-launcher exec` 无需清单快速调试单个插件模块；
4. **独立可执行文件**：`VLINK_LAUNCHER_MAIN` 直接编译成独立进程运行。

## 运行示例（在仓库根目录执行）

```bash
./build/output/bin/vlink-launcher run examples/launcher/seamless_switch/plugin_mode.toml
./build/output/bin/vlink-launcher run examples/launcher/seamless_switch/process_group_mode.toml
./build/output/bin/vlink-launcher exec launcher_switch_module --class SensorModule --plugin-dir ./build/output/lib --params '{"max_samples":5}' --period-ms 100
./build/output/bin/example_launcher_switch_standalone --params '{"max_samples":5}' --period-ms 100
```
