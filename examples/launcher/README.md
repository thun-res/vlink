# Launcher 示例

## 运行第一个插件

在仓库根目录执行。以下命令使用 Bash，构建目录为 `build`，可替换为自己的目录。

```bash
cmake -S . -B build -DENABLE_LAUNCHER=ON -DENABLE_EXAMPLES_ALL=ON
cmake --build build --target vlink-launcher launcher_switch_module
source build/output/vlink-setup.sh
vlink-launcher validate --deployment examples/launcher/seamless_switch/plugin_mode.toml
vlink-launcher examples/launcher/seamless_switch/plugin_mode.toml
```

[清单](seamless_switch/plugin_mode.toml) 启动传感器和消费者，发布 5 组样本后自动退出。要持续运行传感器，可在同一终端单独启动它。

```bash
vlink-launcher exec launcher_switch_module --class SensorModule --name sensor --period-ms 100 --no-proxy
```

在另一终端进入仓库根目录，查看 `sensor` 的状态（`streaming`），然后停止实例。

```bash
source build/output/vlink-setup.sh
vlink-launcher status sensor
vlink-launcher stop sensor
```

## 示例目录

执行 `cmake --build build` 构建其余示例。每个终端都在仓库根目录执行 `source build/output/vlink-setup.sh`，让 Launcher 能通过 `PATH` 找到外部服务。

| 示例 | 适合了解 |
| ---- | -------- |
| [seamless_switch](seamless_switch) | 同一模块如何在插件、托管进程与独立程序之间切换 |
| [deterministic_pipeline](deterministic_pipeline) | 手动推进 DAG、按录包逐帧回放并检查节点耗时 |
| [watchdog_daemon](watchdog_daemon) | 外部服务如何上报就绪、发送心跳并在超时后重启 |
| [controllers](controllers) | 如何让两台常驻控制器等待主控通过 DDS 并发启动业务组 |
| [robot_stack](robot_stack) | 如何编排多个进程组，用 CLI、C++ 或 Python 从另一终端运维 |

跨进程的 `shm2://` 示例需要构建 Iceoryx2 后端（`iceoryx2-c`，`SKIP_SHM2=OFF`），无需启动 RouDi。更多配置见[第 16 章](../../doc/16-launcher.md)。

## 常驻协程唤醒基准

配置时增加 `-DENABLE_CXX_STD_20=ON`。在支持协程的工具链上运行以下命令。

```bash
cmake --build build --target example_launcher_routine_bench
example_launcher_routine_bench
```

[基准程序](routine_bench.cc) 输出吞吐量与投递到开始执行的 P50、P99、P99.9 和最大延迟（微秒）。协程从调用 `notify()` 开始计时，普通任务从调用 `post()` 开始计时。

- 单个发送线程分别唤醒 1,000 和 10,000 个协程，对照 FIFO 和同优先级的优先队列下的共享分发、匿名绑定和具名绑定。
- 4 个发送线程并发投递 8,000 个任务，分别使用 2、4、8、16 个工作线程。`post` 和 `post_after_bind` 对比普通任务在启用定向队列前后的开销，`mixed` 各投递一半普通任务和定向协程，`named` 测量具名协程。
- `saturated` 阻塞工作线程 0 并填满它的定向队列，测量工作线程 1 上 1,000 个协程的恢复延迟。
