# 🚀 16. Launcher 编排与调度器

Launcher 是 VLink 的轻量级模块与进程编排系统，面向自动驾驶与具身智能的多节点部署场景。设计坚持三项核心原则：

1. **一份模块代码，插件与进程无感切换**：业务节点只需继承 `vlink::LauncherModule`（或消息驱动基类 `vlink::LauncherComponent<Msg0T, AuxMsgT...>` / 协程基类 `vlink::LauncherCoroutineModule`）并导出动态库（参考 Apollo Cyber RT `mainboard` 与 ROS 2 `ComponentContainer`），在 TOML 清单中修改 `mode = "plugin"` / `mode = "process"`，或通过 CLI `--unit-mode plugin|process` 即可在同地址空间插件与独立托管进程之间切换，无需改动源码或重新编译。
2. **最大化复用 VLink 基础库与原生通信**：直接复用 `Process`（含 POSIX 进程组 / Windows Job 隔离）、`Publisher`/`Subscriber`/`Server`/`Client`（含 `bitsery` 二进制编解码与可选 `Security*` 加密，全部关闭服务发现 `set_discovery_enabled(false)`）、`ProxyServer`（默认内嵌，按需提供 Iceoryx RouDi 与可视化代理后端）、`Plugin`、`MessageLoop`、`MultiLoop`、`Schedule`、`MpmcQueue`、`GraphTask`、`Timer`、`WheelTimer`、`DeadlineTimer`、`ElapsedTimer`、`CancellationSource`/`CancellationToken`、`Coroutine`（C++20 可选）与 `Utils`，并同步提供 Python 绑定（`vlink.Launcher` / `vlink.LauncherClient` / `vlink.LauncherScheduler` / `vlink.LauncherNotify`）。
3. **收敛克制的编排与跨平台守护**：提供同地址空间的同步/协程混合 DAG 任务编排、普通/无锁/优先级队列、类 systemd 功能组（`[[group]]`）硬/软依赖、基于 VLink 原生 RPC 的心跳看门狗与跨终端/跨机管控、Linux cgroup v2 / Windows Job 资源配额，保持 C++17 基线兼容。

![Launcher 总体架构](images/launcher-architecture.png)

---

## 🧩 16.1 统一模块接口、无感切换与 C++ 示例

所有类型均位于扁平 `namespace vlink` 下：业务模块仅需包含客户端总头 `<vlink/external/launcher_api.h>`（无 TOML 或进程编排依赖），编排器控制面包含 `<vlink/external/launcher_server.h>`。

### 16.1.1 通用/定时模块（`LauncherModule`）与三形态导出

| 钩子 | 调用时机 | 约束与说明 |
| ---- | -------- | ---------- |
| `on_init(ctx)` | 初始化阶段（运行于所属 `MessageLoop`） | 返回 `false` 中止启动并逆拓扑序回滚 |
| `on_start(ctx)` | 初始化成功后激活阶段 | 可调用 `ctx.add_timer(...)` / `ctx.exec(...)` / `ctx.co_spawn(...)` |
| `on_tick(ctx)` | `period_ms > 0` 周期触发，或 `deterministic` 帧触发 | 不可长时间阻塞事件循环 |
| `on_stop(ctx)` | 停机阶段 1（逆拓扑序，循环仍存活） | 释放订阅者等循环绑定资源；托管定时器已自动撤销 |

```cpp
#include <vlink/base/bytes.h>
#include <vlink/base/logger.h>
#include <vlink/external/launcher_api.h>
#include <vlink/publisher.h>

class SensorModule final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    topic_ = ctx.resolve_url(ctx.get_string("topic", "shm://sensor/lidar"));
    pub_ = std::make_unique<vlink::Publisher<vlink::Bytes>>(topic_);
    return pub_->has_inited();
  }

  bool on_start(vlink::LauncherContext& ctx) override {
    (void)ctx.set_status("streaming");
    return true;
  }

  void on_tick(vlink::LauncherContext& ctx) override {
    ++seq_;
    (void)ctx.heartbeat();
    const std::string payload = "frame-" + std::to_string(seq_);
    (void)pub_->publish(vlink::Bytes::shallow_copy(reinterpret_cast<const uint8_t*>(payload.data()), payload.size()));
  }

  void on_stop(vlink::LauncherContext& ctx) override {
    (void)ctx;
    pub_.reset();
  }

 private:
  std::string topic_;
  uint64_t seq_{0};
  std::unique_ptr<vlink::Publisher<vlink::Bytes>> pub_;
};
```

同一份 `SensorModule` 支持三种导出/运行形态：

```cpp
// 形态 A：单模块动态库插件（清单中 class 可省略，支持 plugin / process 无感切换）
VLINK_LAUNCHER_MODULE(SensorModule)

// 形态 B：多模块动态库插件（同一 .so 导出多个类，供多实例与 [[group]] 共置加载）
VLINK_LAUNCHER_MODULE_BEGIN()
  VLINK_LAUNCHER_MODULE_CLASS(SensorModule)
  VLINK_LAUNCHER_MODULE_CLASS(PerceptionComponent)
VLINK_LAUNCHER_MODULE_END()

// 形态 C：独立可执行程序（无需手写 main，自带 --name/--params/--remaps/--period-ms 等参数）
VLINK_LAUNCHER_MAIN(SensorModule)
```

### 16.1.2 Cyber RT 风格多通道融合组件（`LauncherComponent<Msg0T, AuxMsgT...>`）

继承 `vlink::LauncherComponent<PrimaryT, AuxT...>` 即可声明式订阅主通道与任意数量辅通道，框架自动完成 URL `resolve_url()`、辅通道最新样本缓存（不可变 `shared_ptr` 锁内零深拷贝）、单组件串行（single-flight strand，杜绝 `Mode::kMulti` 下算子并发重入）、`latest_only` 丢旧保新防延迟雪崩、有界队列 `max_queue`（默认 64）以及停机排空：

```cpp
#include <vlink/base/bytes.h>
#include <vlink/external/launcher_api.h>

class PerceptionComponent final : public vlink::LauncherComponent<vlink::Bytes, std::string> {
 public:
  // 默认通道列表、继承模块优先级、开启 latest_only（丢旧保新）
  PerceptionComponent()
      : LauncherComponent({"shm://sensor/lidar", "shm://sensor/imu"}, vlink::MessageLoop::kNoPriority, true) {}

 protected:
  bool on_component_start(vlink::LauncherContext& ctx) override {
    (void)ctx.set_status("fusing");
    return true;
  }

  void on_proc(vlink::LauncherContext& ctx, const vlink::Bytes& lidar, const std::string& imu) override {
    (void)ctx.heartbeat();
    // lidar 为拥有所有权的深拷贝副本；此处可安全消费并与最新 imu 姿态融合
    VLOG_I("Fused lidar=", lidar.size(), "B imu=", imu, " proc=", processed_count(), " drop=", dropped_count());
  }
};
```

TOML 清单中可通过 `params = { channels = [...], latest_only = true, max_queue = 32 }` 覆盖默认通道与背压策略；同进程拆分为跨进程时，只需在 `remaps` 中将 `intra://` 映射为 `shm://` 或 `dds://`，业务代码零改动。

### 16.1.3 可选 C++20 协程模块（`LauncherCoroutineModule`）

`LauncherModule` 虚表在 C++17 与 C++20 下保持完全一致。启用 C++20（`VLINK_ENABLE_COROUTINE`）时，可直接继承 `vlink::LauncherCoroutineModule` 编写挂起式异步任务，停机时框架先触发 `cancellation_token()` 再等待协程帧彻底销毁后调用 `on_coro_stop()`：

```cpp
#ifdef VLINK_ENABLE_COROUTINE
class HealthCoroModule final : public vlink::LauncherCoroutineModule {
 protected:
  vlink::Co::Task<void> on_run(vlink::LauncherContext& ctx) override {
    uint64_t beat = 0;

    while (!ctx.cancellation_token().is_cancellation_requested()) {
      ++beat;
      co_await ctx.co_exec(vlink::Schedule::Config(0U, vlink::MessageLoop::kNoPriority, 0U, 50U),
                           [&ctx, beat]() { (void)ctx.set_status("coro#" + std::to_string(beat)); });
      co_await ctx.delay_ms(150);
    }
  }
};
#endif
```

`LauncherContext` 提供的常用能力：
- 强类型参数读取：`get_bool` / `get_int` / `get_double` / `get_string` / `get_strings` / `params_json`
- 显式地址重映射：`resolve_url(url)`
- 协作取消令牌：`cancellation_token()`
- 继承模块优先级的任务与超时信封：`post` / `post_handle`（自动挂载取消令牌）/ `exec(Schedule::Config, cb)` / C++20 `co_exec`
- 模块级托管定时器：`add_timer` / `post_delayed` / `cancel_timer`（停机自动撤销）
- 心跳与状态上报：`heartbeat` / `set_status` / `request_stop` 与底层 `loop()` / `scheduler()` 访问

---

## ⚙️ 16.2 调度器与任务编排（`LauncherScheduler`）

`vlink::LauncherScheduler`（`vlink/external/launcher/scheduler.h`）直接构建于 `MessageLoop`、`MultiLoop`、`Schedule`、`GraphTask`、`Timer`、`WheelTimer`、`CancellationSource` 与 `ElapsedTimer` 之上：

| 配置项 | 可选值 | 默认值 | 说明 |
| ------ | ------ | ------ | ---- |
| `mode` | `single` \| `multi` \| `deterministic` | `single` | 单 `MessageLoop` / `MultiLoop` 并行池 / 确定性单轮帧调度 |
| `queue` | `normal` \| `lockfree` \| `priority` | `normal` | 对应 `MessageLoop::kNormalType` / `kLockfreeType` (`MpmcQueue`) / `kPriorityType` |
| `strategy` | `optimization` \| `pop` \| `block` | `optimization` | 队列满背压策略（`MessageLoop::Strategy`） |
| `threads` | `1..64` | `2` | `mode = "multi"` 时的工作线程数 |
| `os_policy` | `default` \| `fifo` \| `rr` | `default` | OS 线程调度策略（POSIX `SCHED_OTHER`/`SCHED_FIFO`/`SCHED_RR`，无权限时告警降级） |
| `os_priority` | 整数 | `0` | OS 线程优先级（复用 `Utils::set_thread_priority`） |
| `cpu_mask` | `uint32_t` 位掩码 | `0` | 线程 CPU 亲和性（Linux/Windows/QNX 生效，`0` 不绑核） |
| `tick_ms` | `uint32_t` | `0` | `deterministic` 自动帧周期（`0` 表示由 `step()` / `co_step()` 手动驱动） |
| `wheel_slots` | `8..4096` | `64` | 时间轮（`WheelTimer`）槽位数（首次注册 `kWheel` 定时器时惰性启动） |
| `wheel_tick_ms` | `1..1000` | `10` | 时间轮刻度分辨率（毫秒） |

### C++ 使用示例（确定性 DAG + 超时信封 + 时间轮定时器）

```cpp
#include <vlink/external/launcher_api.h>

vlink::LauncherScheduler::Config cfg;
cfg.name = "ad-frame-sched";
cfg.mode = vlink::LauncherScheduler::Mode::kDeterministic;
cfg.queue = vlink::MessageLoop::kPriorityType;

vlink::LauncherScheduler sched(cfg);
sched.add_task("camera", []() { /* grab frame */ }, {}, 300);
sched.add_task("perception", []() { /* detect */ }, {"camera"}, 250);
sched.add_task("localization", []() { /* pose */ }, {"camera"}, 150);
sched.add_task("planner", []() { /* plan */ }, {"perception", "localization"}, 100);

if (sched.start()) {
  // 1. 确定性单步帧推进与动态消融（ablation）
  (void)sched.step();
  (void)sched.set_task_enabled("localization", false);
  (void)sched.step();

  // 2. 复用 MessageLoop::exec_task 的排队/执行超时信封
  vlink::Schedule::Config budget(0U, vlink::MessageLoop::kHighestPriority, /*schedule_timeout_ms=*/20U,
                                 /*execution_timeout_ms=*/15U);
  sched.exec(budget, []() { /* latency-sensitive work */ })
      .on_schedule_timeout([]() { VLOG_W("Dropped stale task"); })
      .on_execution_timeout([]() { VLOG_W("Execution budget exceeded"); });

  // 3. O(1) 哈希时间轮定时器（跨线程借 MessageLoop::get_alive_state() 安全回投）
  auto tid = sched.add_timer(50U, []() { /* periodic housekeeping */ }, true,
                             vlink::MessageLoop::kNormalPriority, vlink::LauncherScheduler::TimerBackend::kWheel);

  // 4. 队列观测、帧耗时统计与优雅排空
  (void)sched.wait_for_idle(2000);
  for (const auto& st : sched.task_stats()) {
    VLOG_I(st.name, " runs=", st.runs, " last_us=", st.last_us, " max_us=", st.max_us);
  }
  (void)sched.cancel_timer(tid);
  sched.stop();  // 触发 cancellation_token() 级联取消待执行任务并停止循环
}
```

- **双后端定时器**：`add_timer(interval_ms, cb, repeat, priority, backend)` 与 `post_delayed(delay_ms, task, priority, backend)` 支持 `TimerBackend::kEvent`（`vlink::Timer`）与 `TimerBackend::kWheel`（`vlink::WheelTimer`），支持回调内安全自取消与停机自动清空。
- **同步与协程混合 DAG**：`add_task` 与 C++20 `add_co_task` 支持 Kahn 拓扑排序与环检测（就绪节点按 `priority` 降序、注册序升序决胜）；`add_edge` / `remove_task` / `set_task_enabled` / `task_stats` / `export_dot` 覆盖构图、消融与观测全链路。
- **OS 调度边界**：`os_policy` 与 `cpu_mask` 在 `single`、`deterministic`、`multi`（含内部 worker 线程）及插件 `[module.scheduler]` 独立循环线程上均自动生效；硬实时确定性模块推荐配置独立单循环。

---

## 🌀 16.3 可选 C++20 协程调度

开启 `ENABLE_CXX_STD_20=ON` 且工具链具备 `<coroutine>`（定义 `VLINK_ENABLE_COROUTINE`）时，`LauncherScheduler`、`LauncherContext` 与 `LauncherCoroutineModule` 全面复用 `vlink::Co`：

| 入口 | 能力 | 说明 |
| ---- | ---- | ---- |
| `LauncherCoroutineModule` | 声明式协程模块 | 覆写 `on_run(ctx)` / `on_coro_stop(ctx)`，自动托管启动与退订排空 |
| `LauncherScheduler::co_spawn(task, [on_done], prio)` | 托管协程派发 | 纳入活跃协程计数，`stop()` 自动排空并保证协程帧先于 `on_done` 销毁 |
| `LauncherScheduler::add_co_task(name, factory, deps, prio)` | 协程 DAG 节点 | 与同步任务混合编排，支持手动 `step()`/`co_step()` 与自动 `tick_ms` |
| `LauncherScheduler::co_step()` | 协程内单步驱动 | 非阻塞 `co_await sched.co_step()` 执行整轮 DAG（`kMulti` 纯同步 DAG 复用 `GraphTask` + `Co::await_future` 真并行） |
| `schedule` / `yield` / `delay_ms` / `co_exec` | 调度原语与超时信封 | `LauncherScheduler` 与 `LauncherContext` 均提供（自动继承模块 `priority`，`delay_ms` 感知取消信号以加速停机排空，`co_exec` 桥接 `vlink::Co::exec`） |
| `LauncherScheduler::co_when_all` / `co_sequence` | 结构化并发 | 并发聚合 / 顺序串行多个 `Co::Task` |
| `active_coroutines()` | 在途计数查询 | 便于诊断与停机观测 |

关闭 `ENABLE_CXX_STD_20=OFF` 时，Launcher 与所有模块在 C++17 下零改动正常编译运行。

---

## 🗂️ 16.4 功能组（`[[group]]`）与类 systemd 依赖关系

`[[group]]` 将逻辑功能子系统、默认守护策略、资源配额模板与托管进程容器统一起来：

- **统一开关与默认模板**：`enabled = false` 一键禁用整组所有成员；`required`、`delay_ms`、`restart`、`watchdog_ms` 与 `[group.limits]` 作为组内成员的默认值（成员可按需覆盖）；`[group.scheduler]` 作为同组 `mode = "process"` 托管容器进程的默认共享调度器（声明 `[module.scheduler]` 时默认 `dedicated = true` 分配独立调度器）。
- **类 systemd 硬依赖与软顺序**：
  - `depends_on`（硬依赖 = systemd `Requires=` + `After=`）：可写在 `[[group]]`、`[[module]]`、`[[process]]` 上，目标支持单元名、`"group:<组名>"` 或未重名组名；`--only` / `--group` 自动递归拉起上游，`--skip` 级联跳过下游，DOT 图中渲染为实线边。
  - `after`（软顺序 = systemd `After=`）：仅约束同时启用时的启停顺序；上游被 `--skip` 或 `enabled = false` 禁用时下游仍正常启动，DOT 图中渲染为虚线边（`[style=dashed]`）。
- **共置容器与运行期组控**：同 `group` 下处于 `mode = "process"` 的 `[[module]]` 自动合入同一个 `vlink-launcher host` 子进程共享 `intra://` 零拷贝；运行期可通过 `Launcher::start_group(group)`、`stop_group(group)` 与 `restart_group(group)` 整组启停。

### C++ 编排器控制面示例（`launcher_server.h`）

```cpp
#include <vlink/external/launcher_server.h>

vlink::Launcher launcher;
std::string err;

if (!launcher.load_file("robot_stack.toml", &err)) {
  VLOG_E("Config error: ", err);
  return 1;
}

// 方式 A：程序化启动、分组热重启与确定性单步推进
vlink::Launcher::Filter filter;
filter.groups = {"perception"};  // 自动拉起 hard depends_on 的 sensors 组
if (!launcher.start(filter, &err)) {
  VLOG_E("Start failed: ", err);
  return 1;
}
(void)launcher.step();
(void)launcher.restart_group("perception", &err);
launcher.stop();

// 方式 B：作为带信号管理、VLink 原生控制通道与内嵌 ProxyServer 的常驻守护服务运行
int rc = launcher.serve({}, /*register_state=*/true, &err);

// 跨进程/跨主机查询与控制（与 vlink-launcher ps/status/top/stop 使用同一套 VLink RPC）
for (const auto& inst : vlink::Launcher::list_instances()) {
  VLOG_I("Instance ", inst.name, " host=", inst.hostname, " pid=", inst.pid, " proxy=", inst.proxy_enabled);
}
vlink::LauncherClient cli("robot-stack");
vlink::Launcher::InstanceInfo info;
if (cli.query(info)) {
  VLOG_I("Phase=", info.phase, " units=", info.units.size());
}
(void)vlink::Launcher::stop_instance("robot-stack", 5000U, &err);
```

---

## 🛡️ 16.5 类 systemd 进程守护、VLink 原生内部通信与内嵌 ProxyServer

Launcher 内部所有控制面与守护通道（实例通告、状态查询、启停控制、宿主就绪握手与客户端心跳看门狗）均与 `ProxyServer` / `ProxyAPI` 保持一致，直接基于 VLink 原生 `Publisher`/`Subscriber`/`Server`/`Client` 与 `bitsery` 二进制协议实现，**不依赖本地状态目录、临时握手文件或共享内存槽**：

- **默认传输、加密与零污染发现**：默认使用 `dds://`（编译裁剪 DDS 时自动依次回退 `ddsc` → `ddsr` → `zenoh` → `shm2` → `shm` → `intra`），默认 `native_mode = true`（通过 `Utils::get_native_ip()` 默认绑定本机回环 `127.0.0.1`，可由 `VLINK_DDS_NATIVE_IP` 覆盖；开启 `native_mode = false` / `--remote` 即可支持局域网远程运维），在启用 `VLINK_ENABLE_SECURITY` 时默认开启端到端加密通道（`security = true`，可通过 `security = false`、`--no-security` 或 `VLINK_LAUNCHER_SECURITY=0` 关闭）。所有内部节点在初始化前统一调用 `set_discovery_enabled(false)`，绝不污染业务 `vlink-list` / `vlink-monitor` / `ProxyServer` 拓扑。
- **内置 4 条控制通道**（仅 DDS 家族与 Zenoh 附加 `qos=...`，`shm`/`shm2` 仅附加 `domain=<d>`，`intra` 在 `domain > 0` 时使用路径 `d<d>/` 隔离）：
  - `<url_prefix>launcher/announce/v1`（DDS/Zenoh 带 `?qos=poor&domain=<d>`）：实例周期通告（支撑 `ps` 发现与 PID 解析）
  - `<url_prefix>launcher/status/<inst>/v1`（DDS/Zenoh 带 `?qos=method&domain=<d>`）：实例/单元/事件/DAG 诊断快照 RPC（支撑 `status` / `top` / `events` / `wait-ready`）
  - `<url_prefix>launcher/control/<inst>/v1`（DDS/Zenoh 带 `?qos=method&domain=<d>`）：单元/组启停重启与整实例优雅停机 RPC（支撑 `start-unit` / `stop-unit` / `restart-unit` / `*-group` / `stop`）
  - `<url_prefix>launcher/notify/<session>/v1`（DDS/Zenoh 带 `?qos=method&domain=<d>`）：托管宿主就绪/错误握手与 `LauncherNotify` 心跳看门狗 RPC（首次 `Attach` 认领 `owner_pid`，阻止子孙进程冒充喂狗）
- **内嵌 `ProxyServer` 与 Iceoryx RouDi（默认开启）**：在开启 `ENABLE_PROXY=ON` 时，TOML `[proxy]` 默认 `enabled = true`。Launcher 会在启动任何业务单元**之前**先拉起内嵌 `ProxyServer`（若配置 `use_iox = true` 或 `--use-iox` 则同步托管 Iceoryx RouDi，使下游 `shm://` 零拷贝节点与 `vlink-viewer` / `vlink-webviz` / `vlink-monitor` 开箱即用），并在四阶段停机卸载全部业务单元**之后**再关闭 `ProxyServer`。托管子进程 `vlink-launcher host` 内部会自动强制关闭内嵌代理，避免重复初始化。

### 外部进程心跳接入示例（`LauncherNotify`）

```cpp
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>

#include <vlink/external/launcher_api.h>

int main() {
  std::atomic<bool> running{true};
  const uint32_t wd_ms = vlink::LauncherNotify::watchdog_ms();
  const uint32_t interval_ms = (wd_ms > 0U) ? std::max<uint32_t>(30U, wd_ms / 3U) : 200U;

  // 1. 完成自身初始化后发出就绪信号（配合 TOML notify_ready = true 放行下游）
  (void)vlink::LauncherNotify::set_status("initialized");
  (void)vlink::LauncherNotify::ready();

  // 2. 运行期定期通过 VLink RPC 喂狗与状态更新
  while (running.load(std::memory_order_acquire)) {
    (void)vlink::LauncherNotify::heartbeat();
    (void)vlink::LauncherNotify::set_status("healthy");
    std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
  }

  // 3. 优雅退出前标记 stopping
  (void)vlink::LauncherNotify::stopping();
  return 0;
}
```

- **模块统一接入**：业务 `LauncherModule` / `LauncherComponent` 只需调用 `ctx.heartbeat()` 与 `ctx.set_status(...)`，插件模式本地直写状态（省去 RPC），托管进程模式自动通过 VLink `notify` RPC 通道上报父 Launcher。
- **看门狗与指数退避重启**：超时未喂狗或异常退出后按进程组/cgroup 彻底回收，按 `restart`（`no` / `on_failure` / `always`）、`restart_delay_ms`（指数退避，上限 30s）与 `max_restarts` 自动拉起；`required = true` 耗尽后触发全局优雅停机。看门狗检测与自动重启由 `Launcher::wait()` 驱动。

### 跨平台支持矩阵（Linux / Windows / macOS / QNX）

| 能力 | Linux（非 Android） | Windows | macOS | QNX |
| ---- | ------------------- | ------- | ----- | --- |
| 进程组 / 子树回收 | `setpgid` + `-pgid` + cgroup v2 `cgroup.kill` | `CREATE_SUSPENDED` + Job Object (`KILL_ON_JOB_CLOSE`) | `setpgid` + `-pgid` | `setpgid` + `-pgid` |
| 进程资源限额（`[*.limits]`） | 原生 **cgroup v2**（`cpu.max` / `memory.max` / `pids.max` / `cpuset.cpus`+`mems`）；无权限时 `cpu_mask` 回退 `sched_setaffinity`，其余告警降级 | 嵌套 Job Object（`JOB_MEMORY` / `ACTIVE_PROCESS` / `AFFINITY` / `CPU_RATE_CONTROL_HARD_CAP`） | 告警降级（不误用虚拟内存限额） | 告警降级（不误用进程外线程接口） |
| 线程策略与绑核（`LauncherScheduler`） | `SCHED_FIFO`/`RR`/`OTHER` + `pthread_setaffinity_np` | `SetThreadPriority` + `SetThreadAffinityMask` | `pthread_setschedparam` | `SCHED_FIFO`/`RR`/`OTHER` + `ThreadCtl(_NTO_TCTL_RUNMASK)` |
| 内部管控与心跳（`LauncherNotify` / `LauncherClient`） | VLink 原生 RPC（按 `url_prefix` 路由，无服务发现） | VLink 原生 RPC（按 `url_prefix` 路由，无服务发现） | VLink 原生 RPC（按 `url_prefix` 路由，无服务发现） | VLink 原生 RPC（按 `url_prefix` 路由，无服务发现） |
| 内嵌 `ProxyServer` / RouDi | 默认启用（支持 `use_iox`） | 默认启用（Proxy 转发） | 默认启用（支持 `use_iox`） | 默认启用（按构建裁剪） |

每个进程实际生效的配额会诚实记录在 `UnitStatus::limit_status`（如 `cgroup2(cpu,mem,pids)`、`job(mem,pids,affinity)`、`affinity`），Linux 下还会提供 `UnitStatus::cgroup_path`。

---

## 📄 16.6 TOML 清单规范

清单只包含 6 个顶层键：`[launcher]`、`[proxy]`、`[scheduler]`、`[[group]]`、`[[module]]`、`[[process]]`。未知键、重名、缺失依赖、循环依赖、跨组循环依赖、`params` 中的 NaN/Inf/日期时间均在解析校验阶段报错；路径字段支持 `${this_dir}` 展开。

```toml
[launcher]
name = "robot-stack"
plugin_dirs = ["${this_dir}/lib"]
stop_timeout_ms = 3000
start_timeout_ms = 10000
url_prefix = "dds://"        # 内部管控/心跳通道 URL 前缀（支持 dds://、shm://、shm2://、zenoh:// 及自定义命名空间前缀如 shm://robot1/）
# announce_url = ""          # 可选完整 URL 覆盖（默认缺省按 url_prefix + domain_id 自动拼装；另支持 status_url / control_url / notify_url）
domain_id = 0                # 内部通道域 ID（0..255）
native_mode = true           # 默认仅回环控制；设为 false 允许局域网远程控制
security = true              # 默认开启内部 VLink 加密通道（可设为 false 切换明文）
# security_key = ""          # 可选加密密钥（空值使用与 [proxy].security_key 相同的 VLink 默认密钥槽；另支持 allow_ip / peer_ip）

[proxy]
enabled = true               # 默认开启内嵌 ProxyServer（ENABLE_PROXY=ON）
use_iox = false              # 设为 true 在启动业务单元前先拉起 Iceoryx RouDi（支持 iox_monitoring/iox_strategy/iox_config）
domain_id = 0                # ProxyServer DDS 域 ID（0..255）
dds_impl = "dds"             # ProxyServer DDS 后端（dds/ddsc/ddsr）
native_mode = false          # 允许局域网 vlink-viewer / vlink-webviz 连接
async = false                # 异步转发开关（另支持 reliable / enable_tcp / direct / callback_mode）
buf_size = 0                 # DDS 收发缓冲字节数（0 默认；另支持 mtu_size / security_key / allow_ip / peer_ip）
max_packet_size = 4.0        # 最大转发包大小（MiB，0 不限制）
# runnable_list = []         # 可选加载 RunablePluginInterface 插件（支持 runnable_prefix / runnable_version_major|minor）
# bridge_filter = "shm://,shm2://,intra://"
# bridge_subscribe = false
# [proxy.bridge]             # 可选远程跨域桥接（支持 domain_id/dds_impl/security_key/native_mode/reliable/enable_tcp/match_version/allow_ip/peer_ip/buf_size/mtu_size）

[scheduler]
mode = "deterministic"
queue = "priority"
tick_ms = 100

[[group]]
name = "sensors"
restart = "on_failure"

[[group]]
name = "perception"
depends_on = ["sensors"]     # 硬依赖（Requires + After）：sensors 就绪后才启动
after = ["telemetry"]        # 软顺序（After）：telemetry 未启用/被跳过时不影响启动
required = true
restart = "on_failure"
max_restarts = 5
watchdog_ms = 2000

[group.scheduler]
mode = "deterministic"
queue = "priority"
tick_ms = 100

[group.limits]
cpu_quota_pct = 200          # 2 核 CPU 上限（Linux cgroup v2 / Windows Job）
memory_mb = 1024             # 1024 MiB 内存上限
max_pids = 64                # 最大进程/线程数
cpu_mask = 0                 # 进程级 CPU 掩码（0 不限制）

[[group]]
name = "telemetry"
enabled = true

[[module]]
name = "lidar"
lib = "launcher_switch_module"
class = "SensorModule"
mode = "process"             # 改为 "plugin" 或合入同组时可加 remaps = { "shm2://" = "intra://" }
group = "sensors"
priority = 200
params = { lidar_topic = "shm2://demo/lidar", imu_topic = "shm2://demo/imu", step = 1 }

[[module]]
name = "fusion"
lib = "launcher_switch_module"
class = "ConsumerModule"
mode = "process"
group = "perception"
priority = 200
params = { channels = ["shm2://demo/lidar", "shm2://demo/imu"], latest_only = true, max_queue = 32 }

[[process]]
name = "health_service"
cmd = "example_launcher_watchdog_service"
group = "telemetry"
notify_ready = true
watchdog_ms = 1000
restart = "on_failure"
```

---

## 🔄 16.7 四阶段安全停机

为消除共享循环、定时器、协程与插件 `dlclose` 之间的悬垂访问风险，`Launcher::stop()` 严格按逆拓扑序执行四阶段停机：

![模块生命周期与四阶段安全停机](images/launcher-lifecycle.png)

1. **阶段 1（逻辑停机）**：触发 `CancellationToken`、停周期 `Timer`、排空在途 `on_tick` 与协程、保护性投递 `on_stop()`；插件回调需协作响应取消令牌并尽快返回（若需硬超时强杀隔离第三方推理算子，应部署为 `mode = "process"` 托管进程）；托管进程先关 `stdin` 优雅退出，超时后沿进程组与 Linux cgroup / Windows Job 强杀回收。
2. **阶段 2（停调度器）**：停止所有独立与共享 `LauncherScheduler` 并排空其托管协程。
3. **阶段 3（逆序析构）**：逆拓扑序析构 `LauncherModule` 与 `LauncherContext`；未排空对象与动态库进入 pin 集合，杜绝 `dlclose` 引发 UAF。
4. **阶段 4（卸载插件）**：释放未被 pin 的工厂句柄并卸载动态库。

> [!NOTE]
> **平台与行为边界**：
> - `depends_on` 仅约束启停拓扑顺序与手动启停校验，运行期上游进程崩溃不会自动级联杀死下游。
> - `limits`（Linux cgroup v2 / CPU 亲和性 / Windows Job）在子进程派生后立即施加，未授权 cgroup 时自动降级并告警。
> - 若 `vlink-launcher` 主进程自身被 `SIGKILL` 意外终止，Linux 下托管原始进程会变为孤儿进程（Windows Job 的 `KILL_ON_JOB_CLOSE` 会随句柄关闭自动回收）。
> - Windows 下无协作 `stdin` 退出的外部 `[[process]]` 在 `stop()` 时走 `TerminateProcess` / Job 强杀回收。

---

## 🖥️ 16.8 库分层、CMake 集成、环境变量、Python API 与命令行

与 `proxy_api` / `proxy_server` / `vlink-proxy` 保持 1:1 对称分层，开启 `ENABLE_LAUNCHER=ON`（默认开启）后生成以下产物：

| 产物 | 头文件 | 说明 |
| ---- | ------ | ---- |
| `vlink::launcher_api`（`libvlink-launcher_api`） | `<vlink/external/launcher_api.h>`（收敛 `launcher/{scheduler,module,component}.h`） | 轻量级模块/组件/协程/调度器与 `LauncherNotify` 客户端库，无 TOML 与进程编排依赖 |
| `vlink::launcher_server`（别名 `vlink::launcher`） | `<vlink/external/launcher_server.h>`（含 `launcher/launcher.h`） | 编排器服务端与客户端库：`Launcher::serve()` 信号/VLink RPC 控制面与内嵌 `ProxyServer`、`LauncherClient` 长连接客户端、`list_instances()`/`query_instance()`/`control_instance()`/`stop_instance()`、`run_launcher_host()` |
| `vlink-launcher`（快捷命令 `launcher`） | — | 统一可执行入口，通过子命令或 `--server` / `--cli` 参数区分启动器服务与 CLI 调试控制 |

### CMake 下游集成

```cmake
find_package(vlink REQUIRED COMPONENTS launcher_api launcher_server)

# 业务模块动态库（仅链接轻量的 launcher_api）
add_library(my_perception SHARED perception_module.cc)
target_link_libraries(my_perception PRIVATE vlink::launcher_api)

# 自定义 C++ 编排宿主（链接 launcher_server，自动传递 launcher_api）
add_executable(my_orchestrator main.cc)
target_link_libraries(my_orchestrator PRIVATE vlink::launcher_server)
```

### 统一命令行用法

```bash
# Server 模式（支持显式 --server 前缀、run/exec/host 或直接传 *.toml 简写）
vlink-launcher [--server] run app.toml --dry-run [--json]      # 预览确定性启动顺序
vlink-launcher [--server] run app.toml --use-iox               # 启动同时开启内嵌 Iceoryx RouDi
vlink-launcher [--server] run app.toml --no-proxy --remote -d 7  # 关闭内嵌代理并允许域 7 局域网管控
vlink-launcher [--server] run app.toml --group perception --unit-mode plugin --env LOG_LEVEL=debug
vlink-launcher app.toml                                        # 等价于 vlink-launcher run app.toml
vlink-launcher [--server] exec launcher_switch_module --class SensorModule --period-ms 100

# CLI 调试与运维控制模式（支持 -u/--url-prefix / -d / --remote / --no-security / -k / --allow-ip / --peer-ip）
vlink-launcher [--cli] validate app.toml [--deployment] [--group G] [--unit-mode plugin|process] [--json]
vlink-launcher [--cli] inspect app.toml [--group G] [--unit-mode plugin|process] [--json]  # 按最终进程宿主分组，标注策略/配额来源
vlink-launcher [--cli] graph app.toml [--group G]                                          # 导出带 cluster 分组与虚线 after 边的 DOT 图
vlink-launcher [--cli] list launcher_switch_module [--json]                                # 列出插件导出的模块类
vlink-launcher [--cli] ps [-d 0] [--remote] [--json]                                       # 发现运行中的 launcher 实例
vlink-launcher [--cli] status robot-stack [--unit lidar] [--watch] [--plain|--json]        # 状态/故障原因/退避与交互式键盘 TUI
vlink-launcher [--cli] top robot-stack [--unit lidar] [--interval-ms 500]                  # 直接进入交互式键盘 TUI 仪表盘
vlink-launcher [--cli] start-unit|stop-unit|restart-unit robot-stack lidar [--json]        # 跨终端单单元启停与热重启
vlink-launcher [--cli] start-group|stop-group|restart-group robot-stack perception [--json]  # 跨终端功能组启停与重启
vlink-launcher [--cli] wait-ready robot-stack [--unit lidar] [--timeout-ms 10000] [--json] # 等待就绪（区分就绪/终态失败/超时）
vlink-launcher [--cli] events robot-stack [--unit lidar] [--last 20] [--json]              # 查看有界生命周期事件短历史
vlink-launcher [--cli] stop robot-stack [--timeout-ms 5000] [--json]                       # 通过 VLink RPC 优雅停机
```

**跨终端控制契约与交互 TUI**：

- **手工停止优先级**：`stop-unit` / `stop-group` 会抑制 `restart = "always"` / `"on_failure"` 及在途退避，仅在显式 `start-unit` / `start-group` 或整套实例重启后恢复。
- **共置宿主防误杀**：多模块共享同一托管进程时，单元级命令拒绝执行并列出同宿主成员，提示改用 `*-group`。
- **硬依赖门控**：`start-unit`/`start-group` 在上游 `depends_on` 未运行就绪时拒绝；`stop-unit`/`stop-group` 在仍有运行中的下游 `depends_on` 依赖时拒绝；`after` 仅约束启动顺序，不拦截运行期控制。
- **启动过程可见与请求关联**：`serve()` 在启动阶段即登记实例（`phase = "starting"`）并实时刷新等待条件（延迟、插件加载、宿主握手、`notify_ready`）；控制请求返回 `request_id` 并在 `events` 中以 `[req=<id>]` 记录最终结果，超时后可直接追溯；存在确定性/DAG 任务时，`status` / `top` 同步展示各任务最近/最大耗时与帧预算告警。
- **部署预检**：`validate --deployment` 复用真实运行期路径解析规则，核查活跃单元所需的 `host`、插件库及导出类、外部命令与工作目录。
- **交互式键盘 TUI**（`status --watch` 或 `top` 在 TTY 下自动启用；管道、`NO_COLOR`、`--plain` 自动降级纯文本）：支持 `↑/↓`/`j/k` 移动、`g` 切换 Units/Groups、`s`/`x`/`r` 启停重启（停/重启及共置组内单元升级为组级启停重启均弹确认框）、`Enter`/`d`/`e` 展开详情与事件抽屉、`/` 实时高亮过滤、`f` 状态筛选、`o` 排序、`c` 紧凑模式、`+/-` 调节刷新频率、`Space`/`.` 暂停与即时刷新、`?` 帮助、`q` 退出。

### 环境变量

遵循与 VLink 核心库一致的覆盖优先级（`CLI / API > TOML 显式字段 > VLINK_LAUNCHER_* 环境变量 > 内置默认`）：

| 变量 | 作用 |
| ---- | ---- |
| `VLINK_LAUNCHER_URL_PREFIX` / `VLINK_LAUNCHER_DOMAIN` | 覆盖内部管控/心跳通道的 URL 前缀（默认 `dds://`，裁剪 DDS 时自动回退可用后端；支持 `shm://`、`shm2://`、`zenoh://` 及路径前缀如 `shm://robot1/`）与域 ID（`0..255`，默认 `0`） |
| `VLINK_LAUNCHER_{ANNOUNCE,STATUS,CONTROL,NOTIFY}_URL` | 可选的 4 条内部通道完整 URL 覆盖（默认缺省为空，非空时直接使用完整 URL，如 `dds://my/ctl?qos=method&domain=3` 或 `shm2://my/ctl`） |
| `VLINK_LAUNCHER_NATIVE` / `VLINK_LAUNCHER_ALLOW_IP` / `VLINK_LAUNCHER_PEER_IP` | 控制内部通道本地模式（默认 `1`，通过 `Utils::get_native_ip()` 绑定 `127.0.0.1` 或 `VLINK_DDS_NATIVE_IP`；置 `0` 允许局域网）、本地绑定 IP 与单播对端 IP |
| `VLINK_LAUNCHER_SECURITY` / `VLINK_LAUNCHER_KEY` | 控制内部 VLink 通道加密开关（启用 `VLINK_ENABLE_SECURITY` 时默认 `1` 开启）与自定义加密密钥（`--remote` 生产部署强烈建议显式配置密钥，`vlink-check env` 自动脱敏） |
| `VLINK_LAUNCHER_PROXY` / `VLINK_LAUNCHER_USE_IOX` | 覆盖内嵌 `ProxyServer` 开关（默认 `1` 开启）与 Iceoryx RouDi 开关（默认 `0`） |
| `VLINK_LAUNCHER_PLUGIN_DIR` | 追加 Launcher 模块插件搜索目录（逗号/空格分隔，位于 `plugin_dirs` 之后、`VLINK_PLUGIN_DIR` 之前） |
| `VLINK_LAUNCHER_HOST_BIN` | 覆盖 `mode = "process"` 使用的托管进程加载器路径（`vlink-launcher`） |
| `VLINK_LAUNCHER_CGROUP_ROOT` | Linux 下覆盖 cgroup v2 父目录（适用于容器或 systemd 委托子树） |
| `VLINK_LAUNCHER_STOP_TIMEOUT_MS` / `VLINK_LAUNCHER_START_TIMEOUT_MS` | 覆盖未在 TOML 显式配置时的默认停机/就绪超时（毫秒） |
| `VLINK_LAUNCHER_MODE` / `VLINK_LAUNCHER_QUEUE` | 覆盖未在 TOML 显式配置时的默认调度模式（`single`/`multi`/`deterministic`）与队列后端（`normal`/`lockfree`/`priority`） |

### Python API 示例

开启 `ENABLE_PYTHON_API=ON` 且 `ENABLE_LAUNCHER=ON` 时，Python 包 `vlink` 自动导出 `vlink.Launcher`、`vlink.LauncherClient`、`vlink.LauncherScheduler` 与 `vlink.LauncherNotify`（启停、等待、控制、步进等阻塞调用释放 GIL，支持 `with` 上下文管理）：

```python
import vlink

cfg = vlink.LauncherScheduler.Config()
cfg.mode = vlink.LauncherScheduler.Mode.Deterministic
cfg.queue = vlink.MessageLoopType.Priority

with vlink.LauncherScheduler(cfg) as sched:
    sched.add_task("camera", lambda: print("camera"), [], 300)
    sched.add_task("planner", lambda: print("planner"), ["camera"], 100)
    assert sched.start() and sched.step()

with vlink.Launcher() as launcher:
    assert launcher.load_file("robot_stack.toml"), launcher.last_error()
    assert launcher.start(), launcher.last_error()
    launcher.restart_group("perception")
```

### 完整示例索引

- `examples/launcher/seamless_switch`：基于 `LauncherComponent<vlink::Bytes, std::string>` 多通道融合与 `latest_only`，演示同源码零改动在 `plugin`（`intra://`）/ 双进程组（`shm2://`）/ `exec` / `VLINK_LAUNCHER_MAIN` 间切换；
- `examples/launcher/deterministic_pipeline`：5 节点真实 VLink 数据流自动驾驶 DAG（`camera` → `perception` + `localization` → `planner` → 独立 `dedicated` + `lockfree` `control`），覆盖 `step()` 单步推进、`dag_diagnostics()` 帧耗时诊断、`WheelTimer`、`exec(Schedule::Config)` 与 C++20 协程；
- `examples/launcher/watchdog_daemon`：类 systemd `LauncherNotify::ready()` / `heartbeat()` / `set_status()`、`[process.limits]`、看门狗超时强杀、退避重启与 `events()` 生命周期回溯；
- `examples/launcher/robot_stack`：生产级多进程组全栈编排 + 内嵌 `ProxyServer` + 资源限额 + 硬/软依赖，配套 C++（`ops_client.cc`）与 Python（`ops_client.py`）跨终端运维客户端；
- `src/external/python_api/examples/launcher_demo.py`：Python `LauncherScheduler` + `Launcher` + `LauncherClient` + `LauncherNotify` 端到端教学脚本。
