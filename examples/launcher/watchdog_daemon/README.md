# 示例 3：类 systemd 进程守护与客户端心跳 API（watchdog_daemon）

演示 `vlink::LauncherNotify` 客户端接口与类 systemd 进程守护闭环：

- **`LauncherNotify::ready()` 就绪门控**：服务进程启动初始化完成后调用 `LauncherNotify::ready()`，配合 `notify_ready = true` 确保下游依赖只在服务真正就绪后启动；
- **`LauncherNotify::heartbeat()` 与 `LauncherNotify::set_status()`**：经由 VLink 原生 RPC 心跳通道定期喂狗并上报状态文本（可通过 `Launcher::status()` 或 `vlink-launcher status` 实时查看）；
- **超时强杀与指数退避重启**：`example_launcher_watchdog_demo` 向服务传入 `--hang-after 3` 模拟卡死，验证看门狗超时检测 → 进程组清理 → 自动重启 → 达到 `max_restarts` 后因 `required = true` 级联退出。

## 运行方式（在仓库根目录执行，假设构建目录为 `build/`）

```bash
# 自动演示看门狗超时、重启与状态监控全过程（约 2 秒自动结束）
./build/output/bin/example_launcher_watchdog_demo ./build/output/bin/example_launcher_watchdog_service

# 使用 vlink-launcher 服务长期守护运行（Ctrl+C 优雅退出）
./build/output/bin/vlink-launcher run examples/launcher/watchdog_daemon/watchdog.toml
```
