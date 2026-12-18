# 两台控制器协同启动

按[示例首页](../README.md)构建并加载环境，需启用 DDS。在仓库根目录打开三个终端，分别执行下面三条命令。先让 A、B 常驻，待两个实例均可查询后再启动主控。

```bash
vlink-launcher run examples/launcher/controllers/a.toml
vlink-launcher run examples/launcher/controllers/b.toml
vlink-launcher run examples/launcher/controllers/master.toml
```

[A](a.toml) 和 [B](b.toml) 引入[同一组插件](../seamless_switch/plugin_mode.toml)，再用[业务配置](business.toml)将传感器和消费者放入各自的共享宿主。启动主控前，两端的 `business` 组均为 `standby`。[主控](master.toml) 通过 DDS 预检两端，再并行启动两个组。各宿主通过 `intra://` 持续融合本机样本，终端中可见递增的 `fused #` 计数。

## 单独调试与停止

在另一个终端检查状态。可单独停止、启动 A 的业务组，B 继续运行。

```bash
vlink-launcher events master
vlink-launcher status controller-a --group business
vlink-launcher stop-group controller-a business
vlink-launcher start-group controller-a business
vlink-launcher wait-ready controller-a --group business --stable-ms 1000
```

停止主控后，控制器仍独立运行。结束演示时分别停止三个实例。

```bash
vlink-launcher stop master
vlink-launcher stop controller-a
vlink-launcher stop controller-b
```

## 跨机部署与集中日志

在不同机器上运行 A、B 和主控时，启用安全支持，为三端及运维终端配置相同的 `VLINK_LAUNCHER_KEY`，在上述命令末尾都加 `--remote`。按网络配置指定 `--allow-ip` 和 `--peer-ip`。

可选的 DDS 日志中心需要在 [master.toml](master.toml) 中取消 `log_center_url` 的注释。共享构建中执行 `cmake --build build --target vlink-launcher_log`，将插件所在目录加入 `VLINK_PLUGIN_DIR`。仅在 A、B 启动前设置 `VLINK_LOG_PLUGIN=vlink-launcher_log` 和 `VLINK_LAUNCHER_LOG_URL=dds://launcher/log`。跨机时，发送端还需设置 `VLINK_LAUNCHER_NATIVE=0`。日志走明文通道，请在可信网络中使用。
