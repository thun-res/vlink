# 同一模块的四种运行方式

按[示例首页](../README.md)构建并加载环境，在仓库根目录执行。跨进程示例需要启用 Iceoryx2。

```bash
demo=examples/launcher/seamless_switch

# 同进程插件通过 intra:// 通信，传感器发布 5 组样本后退出
vlink-launcher run "$demo/plugin_mode.toml"

# sensors 与 perception 分别运行在独立宿主中，通过 shm2:// 通信，按 Ctrl+C 退出
vlink-launcher run "$demo/process_group_mode.toml"

# 只运行传感器，分别使用插件入口与 VLINK_LAUNCHER_MAIN 独立入口
vlink-launcher exec launcher_switch_module --class SensorModule --params '{"max_samples":5}' --period-ms 100 --no-proxy
example_launcher_switch_standalone --params '{"max_samples":5}' --period-ms 100
```

[插件清单](plugin_mode.toml) 在 `[launcher.remaps]` 中统一将逻辑前缀 `sensor://` 映射到 `intra://launcher/`。发布端和订阅端都使用 `sensor://lidar` 和 `sensor://imu`，创建端点前由 `ctx.resolve_url()` 解析。模块可用自己的 `remaps` 覆盖同名映射。

[进程清单](process_group_mode.toml) 用 `include` 引入插件清单，再用 `overlay` 加载[宿主配置](process_hosts.toml)，将公共映射改为 `shm2://launcher/`。`sensor` 用 `depends_on = []` 清除对 `consumer` 的依赖，由组配置指定先启动 `sensors`，再启动 `perception`。

## 100 Hz 消息驱动的融合协程

配置时增加 `-DENABLE_CXX_STD_20=ON`。[覆盖配置](routines.toml) 让传感器每 10 ms 发布一组数据，将 `consumer/on_proc` 绑定到工作线程 1，优先级为 350。按 Ctrl+C 停止并查看处理和丢弃计数。

```bash
demo=examples/launcher/seamless_switch
vlink-launcher run "$demo/plugin_mode.toml" --overlay "$demo/routines.toml"

# 在另一终端查看融合组件处理和丢弃的主消息数，以及协程运行统计
vlink-launcher status seamless-routines --unit consumer --schedulers --json
vlink-launcher top seamless-routines --unit consumer --schedulers
```

在启动命令后加 `--unit-mode process` 可切换到托管进程。两个模块共用同一宿主，仍通过 `intra://` 通信。

## 切换到轻量机型

[轻量机型配置](lite.toml) 将采样周期从 120 ms 改为 240 ms，序号步长改为 2。插件模式仍发布 5 组样本。`consumer` 仅在 `SWITCH_FUSION=on` 时启用。插件模式按优先级先启动订阅端，进程模式沿用宿主组的启动顺序。

```bash
demo=examples/launcher/seamless_switch

# 默认实例名为 seamless-lite-demo，调度图中只有 sensor
vlink-launcher graph "$demo/plugin_mode.toml" --overlay "$demo/lite.toml" --schedulers --text

# 启用融合并指定实例名，日志中的 lidar-frame 序号按 2 递增
vlink-launcher run "$demo/plugin_mode.toml" --overlay "$demo/lite.toml" \
    --env SWITCH_FUSION=on --env SWITCH_INSTANCE=demo-02
```
