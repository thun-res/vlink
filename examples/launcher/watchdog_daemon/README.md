# 外部服务的就绪通知与看门狗

按[示例首页](../README.md)构建并加载环境。[服务进程](daemon_service.cc) 初始化后调用 `LauncherNotify::ready()`，随后通过 `heartbeat()` 和 `set_status()` 上报心跳与状态。

```bash
# 故障演练，观察超时与重启，达到重启上限后自动结束
example_launcher_watchdog_demo

# 正常运行，按 Ctrl+C 退出
vlink-launcher run examples/launcher/watchdog_daemon/watchdog.toml
```

故障演练通过 `--hang-after 3` 让服务发出 3 次心跳后停止上报。正常运行时，可在另一终端执行 `vlink-launcher status watchdog-daemon-demo` 查看服务状态。
