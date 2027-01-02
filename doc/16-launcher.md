# 🚀 16. Launcher 编排与调度器

Launcher 是 VLink 的轻量级模块与进程编排系统。业务模块以动态库形式交付，部署时由 TOML 清单指定运行方式。同一模块既可作为插件加载到当前进程，也可交由独立宿主进程加载，切换部署方式无需修改模块源码或重新编译。已有可执行程序可直接纳入进程守护。

**编排**决定单元的进程归属、启停顺序与故障处理策略，**调度**决定进程内任务的执行顺序、周期与并发方式。Launcher 复用 VLink 原生通信实现跨进程管控，通过内嵌 `ProxyServer` 提供业务观测与转发能力。

![Launcher 总体架构](images/launcher-architecture.png)

---

## 🚀 16.1 快速开始

`vlink-launcher` 提供统一的启动与运维入口。一个运行中的 Launcher 为一个**实例**（Instance），每个受管模块或外部程序为一个**单元**（Unit）。`exec` 直接运行单个模块，`run` 按清单编排多个单元。

以 [seamless_switch](../examples/launcher/seamless_switch) 为例，以下命令在仓库根目录执行。`ENABLE_LAUNCHER` 默认开启，编译分类示例需启用 `ENABLE_EXAMPLES_ALL`。

```bash
cmake -S . -B build -DENABLE_LAUNCHER=ON -DENABLE_EXAMPLES_ALL=ON
cmake --build build --target vlink-launcher launcher_switch_module
source build/output/vlink-setup.sh

# 枚举插件导出的模块类，单独运行 SensorModule
vlink-launcher list launcher_switch_module
vlink-launcher exec launcher_switch_module --class SensorModule --name sensor --period-ms 100 --no-proxy
```

`exec` 用 `--name` 指定实例与单元名。省略时取 `--class`，两者都省略时使用传入的库名或路径末尾的文件名，保留原扩展名。`--period-ms 100` 使调度器每 100 ms 调用一次 `on_tick()`。`--no-proxy` 关闭内嵌代理，实例管控仍可用。使用支持跨进程通信的管控后端时，可在另一终端通过实例名查询状态并请求停机。

```bash
source build/output/vlink-setup.sh
vlink-launcher ps
vlink-launcher status sensor
vlink-launcher stop sensor
```

`ps` 默认从订阅就绪起最多监听 3500 毫秒，收到首个有效通告后在剩余时间内再收集最多 550 毫秒。指定 `--timeout-ms` 时按固定窗口监听（最长 10 秒）。`status` 中的 `running` 表示单元生命周期状态，`streaming` 为模块通过 `ctx.set_status()` 上报的业务状态。

调试单个模块时，可直接用 `--params` 传入 JSON 对象。下面将采样周期改为 200 ms，`SensorModule` 发布 5 组数据后调用 `ctx.request_stop()`，命令随之退出。

```bash
vlink-launcher exec launcher_switch_module --class SensorModule --name sensor \
    --period-ms 200 --params '{"step":1,"max_samples":5}' --no-proxy
```

示例模块用 `step` 指定序号增量，`max_samples` 指定发布组数。`--period-ms` 由 Launcher 解析。下文将这两类参数分别写入清单的 `params` 和 `period_ms`。

---

## 📄 16.2 TOML 清单与部署方式

### 16.2.1 模块声明与启动

将 §16.1 的启动参数写入 `sensor.toml`。`[launcher]` 的 `name` 标识实例，`[[module]]` 的 `name` 标识实例内的模块。`lib` 指定插件库，单模块库可省略 `class`，多模块库需指定导出类名。

```toml
[launcher]
name = "demo"

[proxy]
enabled = false

[[module]]
name = "sensor"
lib = "launcher_switch_module"
class = "SensorModule"
mode = "plugin"
period_ms = 100
```

```bash
vlink-launcher validate --deployment sensor.toml     # 校验清单与部署依赖
vlink-launcher run sensor.toml --dry-run             # 预览启动顺序
vlink-launcher sensor.toml                           # 等价于 vlink-launcher run sensor.toml
```

运行期以 `vlink-launcher status demo --unit sensor` 查询指定单元，以 `vlink-launcher stop demo` 停止整个实例。

### 16.2.2 插件与托管进程切换

| 清单声明 | 运行位置 | 适用场景 |
| --- | --- | --- |
| `[[module]]`，`mode = "plugin"`（默认） | Launcher 进程内 | 同进程通信、共享调度与本地调试 |
| `[[module]]`，`mode = "process"` | `vlink-launcher host` 子进程 | 故障隔离、自动重启与进程资源限额 |
| `[[process]]`，`cmd` 与 `args` | 外部进程 | 已有可执行程序的启停与守护 |

在 `[[module]]` 中设置 `process_name = "camera"`，可在 Linux 和 Android 上指定托管宿主的进程名（`comm`），按 UTF-8 字符边界截取前 15 字节。共享宿主的模块可只指定一次，多个非空值须一致。省略、留空或使用插件模式时保留原名。

`--unit-mode` 临时覆盖清单中所有模块的部署方式，不影响外部进程。模式校验先于单元筛选，即使指定 `--only`，其他模块也要满足该模式的要求。停止前一实例后，以进程模式启动同一清单，`status` 中即可查看宿主 PID。

```bash
vlink-launcher inspect sensor.toml --unit-mode process
vlink-launcher run sensor.toml --unit-mode process
```

### 16.2.3 业务参数与 URL 重映射

模块通过 `LauncherContext` 读取 `params`，创建通信端点前调用 `ctx.resolve_url()` 应用 `remaps`。在 `[launcher.remaps]` 中声明所有启用模块共用的映射，`[module.remaps]` 的同名键优先。加载 TOML 时将结果展开到模块，程序化配置直接设置 `ModuleSpec::remaps`。**切换部署方式不会自动改变业务 URL**。

在 `sensor.toml` 的基础上增加订阅端，另存为 `pair.toml`。两个模块使用同一个动态库。`consumer` 先建立订阅，`sensor` 再按 100 ms 的周期发布雷达与 IMU 数据。

```toml
[launcher]
name = "pair"

[proxy]
enabled = false

[[module]]
name = "consumer"
lib = "launcher_switch_module"
class = "ConsumerModule"

[module.params]
channels = ["shm://launcher/lidar", "shm://launcher/imu"]
latest_only = true

[module.remaps]
"shm://" = "intra://"

[[module]]
name = "sensor"
lib = "launcher_switch_module"
class = "SensorModule"
depends_on = ["consumer"]
required = true
period_ms = 100

[module.params]
lidar_topic = "shm://launcher/lidar"
imu_topic = "shm://launcher/imu"
step = 1
max_samples = 5

[module.remaps]
"shm://" = "intra://"
```

```bash
vlink-launcher validate --deployment pair.toml
vlink-launcher run pair.toml --only sensor --dry-run
vlink-launcher run pair.toml
```

预览结果中 `consumer` 排在 `sensor` 前面。运行时可看到 `fused #` 日志。将 `max_samples` 改为 0 可持续发布。`required = true` 使传感器主动停止时整个实例随之退出。

**子表归属。** `[module.params]` 和 `[module.remaps]` 均归属最近一个 `[[module]]`。`period_ms`、`depends_on` 等模块字段应写在子表之前。将 `period_ms` 误写到 `[module.params]` 中时，它只会作为业务参数传入模块。

`resolve_url()` 优先匹配完整 URL，其次匹配最长路径前缀。前缀映射时，目标 URL 的同名查询参数优先。单个 URL 内的重复键由 URL 解析器拒绝。

| 匹配项 | 目标 | 原始 URL | 解析结果 |
| --- | --- | --- | --- |
| `shm://` | `intra://` | `shm://launcher/imu` | `intra://launcher/imu` |
| `intra://cam` | `dds://robot/cam` | `intra://cam/left` | `dds://robot/cam/left` |
| `intra://cam` | `dds://robot/cam` | `intra://camera/left` | `intra://camera/left` |

发布端与订阅端需分别配置映射。将两个模块拆到不同进程时，`intra://` 无法跨进程传输，应同步更换两端的通信后端。

[seamless_switch](../examples/launcher/seamless_switch) 的两份清单复用同一组传感器与融合模块。`plugin_mode.toml` 将逻辑前缀 `sensor://` 映射为 `intra://launcher/`，发布 5 组样本后自动退出。`process_group_mode.toml` 将两个模块分置于独立宿主，将同一前缀映射为 `shm2://launcher/`，需启用 Iceoryx2 后端。

```bash
vlink-launcher examples/launcher/seamless_switch/plugin_mode.toml
vlink-launcher examples/launcher/seamless_switch/process_group_mode.toml  # Ctrl+C 停止
```

### 16.2.4 清单拆分与机型覆盖

多机型共用模块定义时，可以按子系统拆分清单，在入口文件顶部列出基础文件与机型差异。以下路径相对声明它们的文件，未设置 `MODEL` 时使用 `sim.toml`。

```toml
include = ["common/sensors.toml", "common/control.toml"]
overlay = ["models/${MODEL:-sim}.toml"]
```

加载顺序为 `include` 列表、本文件、`overlay` 列表，最后按顺序应用各个 `--overlay`。同一层内多处 `include` 同一文件只加载一次，循环引用报错。每个覆盖文件独立组合，同一引用链最多嵌套 64 个文件，TOML 文本和文件累计读取上限为 16 MiB。命令行和 API 额外传入的覆盖文件相对当前工作目录。

- **具名项**。普通清单的 `[[module]]`、`[[process]]`、`[[group]]`、`[[scheduler_group]]` 追加合并，重名报错。覆盖层按类型与 `name` 更新原项，未匹配的项追加到末尾。
- **字段**。表按键递归合并，标量和普通数组以后写为准。例如 `params = { step = 2 }` 保留其他参数，`depends_on = []` 清除已有硬依赖。
- **条件**。组、模块和外部进程可写 `when = { MODEL = "pro", LIDAR = "on" }`。所有环境变量都与给定的非空字符串相等，并且自身及所属组均启用时才生效。覆盖层中的 `when` 替换整组条件，`when = {}` 清除限制。可选上游用 `after` 排序，硬依赖不能指向禁用单元。

[轻量机型示例](../examples/launcher/seamless_switch/README.md#切换到轻量机型) 通过同一份覆盖文件选择是否启用融合。预检和运行可使用相同的 `--env` 与 `--overlay` 参数。

```bash
demo=examples/launcher/seamless_switch
vlink-launcher inspect "$demo/plugin_mode.toml" --overlay "$demo/lite.toml"
vlink-launcher run "$demo/plugin_mode.toml" --overlay "$demo/lite.toml" --env SWITCH_FUSION=on
```

---

## 🗂️ 16.3 功能组、依赖关系与运行期控制

### 16.3.1 功能组与启停顺序

`[[group]]` 按功能组织单元，统一配置启用状态、守护策略与资源限额。同组的 `mode = "process"` 模块默认各自运行在独立宿主中。在 `[[group]]` 中设置 `colocate = true` 后，这些模块共用一个宿主进程，筛选后仅剩一个成员时仍按组的共置策略运行。`[[process]]` 成员仍以独立进程运行。

TOML 在加载时展开组默认值，成员显式设置的字段优先。C++ 和 Python 的 `set_config()` 保留成员的 `required`、`delay_ms` 和 `policy` 原值。程序化创建成员时可先赋值 `worker.policy = group.policy`，再修改个别字段。共置宿主仍按 §16.4.2 选取进程策略。

| 依赖 | 启动语义 | 筛选行为 | DOT 图 |
| --- | --- | --- | --- |
| `depends_on`（硬依赖） | 上游就绪后启动下游 | `--only` / `--group` 递归纳入上游，`--skip` 跳过上游时级联跳过下游 | 实线 |
| `after`（软顺序） | 仅约束共同启用时的顺序 | 不主动拉起上游，上游缺席时下游仍可启动 | 虚线 |

依赖可声明在组、模块或外部进程上，目标为单元名或 `group:<组名>`。组名无歧义时可省略前缀。依赖方向与消息流向相互独立，例如发布者可通过 `depends_on` 等待订阅者先就绪。

以 [robot_stack.toml](../examples/launcher/robot_stack/robot_stack.toml) 为例，`sensor_fusion` 通过 `group = "perception"` 加入感知组，该组声明 `depends_on = ["group:sensors"]`。`control_rt` 与 `health_daemon` 仅声明 `after = ["group:perception"]`。单独选择感知组时，启动顺序为 `lidar_imu_driver` → `sensor_fusion`。

以下节选感知组及其成员。组内托管进程异常退出后，首次重启等待 200 ms，最多重启 3 次。`[group.limits]` 配置宿主进程的资源限额。

```toml
[[group]]
name = "perception"
depends_on = ["group:sensors"]
restart = "on_failure"
restart_delay_ms = 200
max_restarts = 3
watchdog_ms = 2000

[group.limits]
memory_mb = 512
max_pids = 32

[[module]]
name = "sensor_fusion"
group = "perception"
lib = "launcher_switch_module"
class = "ConsumerModule"
mode = "process"
priority = 250
params = { channels = ["shm://robot/lidar", "shm://robot/imu"], latest_only = true }
remaps = { "shm://" = "shm2://" }
```

若在 `perception` 组中设置 `colocate = true` 并再加入一个进程模式的模块，两者共享宿主 PID 和进程配额。组配置了 `restart = "on_failure"` 时，单个成员设置 `restart = "no"` 不会取消宿主的重启策略。需要分别重启、限制内存或隔离故障的模块，应分配到不同宿主。可通过 `inspect` 核对实际划分。

### 16.3.2 部署预检与实例启动

该示例依赖 DDS、Iceoryx2 与内嵌代理。沿用 §16.1 的构建环境，外部服务 `example_launcher_watchdog_service` 由 `PATH` 定位。

```bash
cmake --build build
stack=examples/launcher/robot_stack/robot_stack.toml
vlink-launcher validate --deployment "$stack"
vlink-launcher inspect "$stack" --only sensor_fusion --explain
vlink-launcher doctor "$stack"
vlink-launcher run "$stack" --group perception --dry-run
vlink-launcher run "$stack"                          # 启动完整实例
```

- **清单校验**。`validate` 检查字段、重名、缺失依赖与环。显式指定 `--only`、`--group` 或 `--skip` 后若无活动单元，校验失败。未指定筛选条件时允许空实例。`--deployment` 进一步检查内嵌 RouDi 所需的 Proxy 和 SHM 构建支持、宿主程序、插件库、导出类、外部命令与工作目录，并确认筛选后每个托管宿主的序列化配置不超过 4 MiB。进程模式按目标宿主目录搜索插件，由预检进程加载验证。
- **拓扑与策略**。`inspect` 列出宿主划分、守护策略与配额来源。其 `depends_on` 和 `after` 与 `graph` 一致，反映组依赖展开和筛选后的启动顺序。`inspect` 的 `host_key` 区分调度上下文，`status` 的 `host_key` 表示运行宿主，跨命令关联使用单元名。`graph` 展示启动依赖，加 `--schedulers` 切换为调度任务图。终端默认列出节点和前驱，重定向或管道默认导出 Graphviz DOT。也可指定 `--text`、`--dot` 或 `--json`。
- **启动预览**。`run --dry-run` 在应用命令行覆盖后输出单元的依赖顺序。共置模块随宿主一起启动，实际就绪顺序可通过 `events` 查看。`inspect` 与 `run --dry-run` 的 JSON 输出分别以 `transport`、`proxy` 表示管控与代理配置。

加 `--explain` 后，`inspect` 的 `selection` 列出每个单元是否选中、原因和直接来源。例如 `dependency` 指明哪个单元需要该上游，`skipped_dependency` 指明哪个依赖被跳过。条件禁用与所属组禁用分开显示。解释模式省略外部命令参数。

`doctor` 检查本机构建和管控后端，指定清单时还执行部署预检，会加载插件库，请仅检查可信清单。用 `doctor --instance <实例名或 PID>` 查询运行状态、心跳、故障以及本进程和托管宿主的调度器与 DAG 任务。未收到宿主诊断时显示警告。检查结果分为 `pass`、`warn`、`fail`，有失败项返回 1。动态插件未验证时只给出提示。

对照以下命令，可观察硬依赖与软顺序在筛选时的区别。

```bash
vlink-launcher run "$stack" --only sensor_fusion --dry-run
vlink-launcher run "$stack" --only control_rt --dry-run
vlink-launcher run "$stack" --skip lidar_imu_driver --dry-run
vlink-launcher graph "$stack" > robot.dot
pipeline=examples/launcher/deterministic_pipeline/pipeline.toml
vlink-launcher graph "$pipeline" --schedulers
vlink-launcher graph "$pipeline" --schedulers > tasks.dot
dot -Tsvg tasks.dot -o tasks.svg
```

第一条同时选中 `lidar_imu_driver`，第二条仅选中 `control_rt`，第三条将 `sensor_fusion` 一并跳过。单独启动 `control_rt` 时，若没有其他进程发布雷达数据，单元可处于 `running` 状态而没有 `on_proc()` 回调。

调度图按宿主和调度器分组，只列出注册到任务图的模块以及同一调度器内的依赖。示例中 5 个模块有 4 个进入共享任务图，独立单线程的 `control` 仅出现在启动图。图中不包含周期定时器或消息传递路径。启动图用实线表示 `depends_on`，虚线表示 `after`。进入调度图后，两者都成为任务前驱，统一用实线表示。运行期帧耗时用 `status --schedulers` 查看（§16.6.1）。

### 16.3.3 在线运维与交互式 TUI

实例在启动阶段即对外通告（`phase = "starting"`）。`ps --json` 在未发现实例时输出 `[]`，发现通道初始化或监听失败时返回非零退出码。自动化脚本通过 `wait-ready` 等待实例或指定单元就绪，`status --json` 获取结构化快照。等待期间遇到手动停止的单元会继续等待其启动，发现目标身份不匹配时立即失败。`wait-ready` 就绪时返回 0，超时返回 2，其他错误返回 1。以下命令在另一终端执行。

```bash
vlink-launcher wait-ready robot-stack-demo --group perception --stable-ms 2000 --timeout-ms 10000
vlink-launcher status robot-stack-demo --group perception --summary
vlink-launcher status robot-stack-demo --failed --json
vlink-launcher status robot-stack-demo --perf --watch --json
vlink-launcher top robot-stack-demo --processes
vlink-launcher restart-group robot-stack-demo perception --dry-run
vlink-launcher events robot-stack-demo --follow --json
vlink-launcher status robot-stack-demo --unit health_daemon
vlink-launcher top robot-stack-demo                  # q 退出界面，实例继续运行
vlink-launcher restart-unit robot-stack-demo health_daemon
vlink-launcher restart-group robot-stack-demo perception
vlink-launcher events robot-stack-demo --group perception --last 10
```

`start-unit` / `stop-unit` / `restart-unit` 操作单个单元，`start-group` / `stop-group` / `restart-group` 操作本次启动选中的组成员。成员全部被过滤时返回 `EXCLUDED`。控制请求以 `request_id` 关联生命周期事件。服务端跳过排队期间已过期的请求并记录 `control_expired`。`TIMEOUT` 表示等待超时，`RPC_FAILED` 表示控制调用提前失败。两者都不能证明操作未执行，可通过 `events` 核对。`events` 按记录中的 `--unit` 和 `--group` 取交集，再用 `--last` 选最近的事件。组操作以 `@组名` 标识。

六个单元和组控制命令支持 `--dry-run`。预演检查当前状态、共置约束与依赖，给出影响单元和容器的启停顺序，不执行控制或写入生命周期事件。预演不锁定后续执行状态，也无法预测业务钩子失败。

例如维护传感器驱动时，先停止依赖它的感知组，恢复时先启动传感器组。以下命令在完整实例运行期间执行。

```bash
vlink-launcher stop-group robot-stack-demo perception
vlink-launcher stop-group robot-stack-demo sensors
vlink-launcher start-group robot-stack-demo sensors
vlink-launcher wait-ready robot-stack-demo --unit lidar_imu_driver --timeout-ms 10000
vlink-launcher start-group robot-stack-demo perception
vlink-launcher status robot-stack-demo --unit sensor_fusion --json
vlink-launcher stop robot-stack-demo
```

- **硬依赖**。单独启动下游前，先确认上游已就绪。仍有运行中的硬依赖下游时，禁止单独停止上游。上游运行期崩溃不会自动终止下游。
- **共置宿主**。多个模块共享宿主时，启停与重启以组为单位。成员正在停止时不能启动该组。部分成员自行停止后，`start-group` 返回 `HOST_RUNNING`。需要重建整个宿主时显式执行 `restart-group`。最后一个成员停止时，宿主退出。所有成员均正常停止时，`on_failure` 不触发重启。
- **手动停机**。手动停止抑制自动重启并取消待执行的退避，显式启动或重启可恢复运行。

- `wait-ready --group` 等待组内所有活动单元，与 `--unit` 互斥。`--stable-ms` 要求每个匹配单元连续就绪指定时长，重启后重新计时，已经持续就绪的时间计入。就绪持续时间与业务心跳分开统计。
- `status --group` 选择功能组，`--failed` 仅列失败单元，`--summary` 汇总筛选结果。这些筛选可组合，搭配 `--watch` 输出连续快照。单元详情的 `ready_source` 区分插件钩子、宿主握手、进程创建和显式通知。
- `events --follow` 增量轮询，`--interval-ms` 为 100 至 60000 毫秒，默认 500。加 `--json` 每行输出一条事件。`--since-seq N` 只取序号大于 N 的事件，未指定 `--last` 时取全部匹配项。游标只在本次实例运行中有效，早于保留窗口会报告缺口并返回 1。
- `status` 和 `top` 的 `--processes` 按 PID 聚合父进程、托管宿主和外部进程。显示 CPU、RSS、线程数和运行时长，限额为配置值。CPU 以一核为 100%，首次采样或平台不支持时显示 `-`，JSON 值为 -1。采样按需触发，同一实例约 200 毫秒内复用结果。
- `--schedulers` 含托管宿主按需回传的调度器快照，名称带 PID 前缀。`scheduler_index` 指向同一快照的 `schedulers` 数组，不能跨快照复用。`pending_hosts` 表示尚未返回所需近期快照的活动宿主数。单独使用 `--perf` 时，结果不含具名协程和组件计数，联用 `--schedulers --perf` 可同时查看调度详情和任务性能。`--perf` 显示每个 DAG 任务最近 5 秒、最多 256 次执行的频率和 P50、P95、P99，含失败执行和协程等待。调度器收到最后一次性能查询后 5 秒暂停采样，未采集期间不补记。无样本时以 `sample_count=0` 表示，不能解释为耗时为零。单次查询及低频刷新会短暂等待采样。

`top` 与 `status --watch` 在交互终端下启用 TUI，查询期间可操作界面。刷新失败时保留上次快照并标记 `[STALE]`。使用内嵌 RouDi 的 `shm://` 管控连接断开时，监视客户端随之退出。退出时先恢复终端，再等待在途请求结束。`--plain`、管道输出或 `NO_COLOR` 非空时使用纯文本。`run` 与 `exec` 的纯文本启动信息包含实例名、PID 和监控命令。纯文本模式下，若 `NO_COLOR` 为空，子进程会继承 `NO_COLOR=1`。

交互界面底栏显示页码、快捷键和统计，下划线标记当前视图及已开启的选项。单元筛选后，`Visible` 显示可见数与总数，各状态仍按全部单元统计。按 `?` 查看操作说明。客户端查询耗时在 JSON 中以微秒记录为 `query_us`。调度器的帧耗时见 §16.6.1。

`status --json` 用 `host_key` 标识宿主，`colocated_count` 表示同宿主的其他模块数。指定 `--unit` 时还会列出 `colocated_units`。`status --watch --json` 每行输出一帧快照（NDJSON）。`status --schedulers --json` 的 `dag_tasks` 最多包含 1024 个任务。使用 `--json` 时，参数解析失败会返回含 `"ok": false` 和 `error` 的对象。

| 操作 | 按键 |
| --- | --- |
| 选择单元、切换单元与组、查看详情与事件 | `↑/↓` 或 `j/k`、`g`、`Enter` 或 `d`、`e` |
| 切换至调度器、搜索调度器或成员、展开详情 | `t`、`i` 或 `/`、`Enter` 或 `d` |
| 直达单元、组、调度器、进程视图 | `1`、`2`、`3`、`4` |
| 切换进程视图、轮换 CPU / RSS / PID 排序 | `p`、`o` |
| 搜索、状态筛选、排序、紧凑布局 | `i` 或 `/`、`f`、`o`、`c` |
| 关闭搜索框并保留筛选 | `Enter` 或 `Esc` |
| 启动、停止、重启 | `s`、`x`、`r`。启动时若目标名称被截断，或从共享宿主的单元行启动整组，需确认完整目标 |
| 调节刷新间隔、暂停、立即刷新、帮助、退出 | `+/-`、`Space`、`.`、`?`、`q` |

### 16.3.4 多控制器协同启动

[控制器示例](../examples/launcher/controllers/README.md)中，A、B 各自运行 Launcher，持有本地清单。两端的 `[[group]]` 设 `autostart = false`，业务组进入 `standby`，可以用 `status` 或 `doctor --instance` 确认控制器在线。`wait-ready` 仍等待业务实际就绪。自动启动的单元不能硬依赖待命单元。

主控用 `vlink-launcher run master.toml` 启动，按实例名指定每台控制器要启动的组。

```toml
[launcher]
name = "master"
url_prefix = "dds://"
start_timeout_ms = 10000

[launcher.start_groups]
controller-a = "business"
controller-b = "business"

[proxy]
enabled = false
```

主控复用当前管控配置，按实例名生成地址。不要指定固定的 `status_url` 或 `control_url`。跨机配置见 §16.4.3。各实例必须使用唯一名称。`--only`、`--skip` 和 `--group` 只筛选本地单元。

主控先并发查询和预演所有目标组，全部通过后才发出启动指令。两阶段绑定同一批实例并共用启动超时，最多同时处理 4 个目标。各端按自己的依赖顺序启动，主控核对就绪后再启动本地业务。已就绪成员不重复启动。并发发令不保证首帧时刻一致。

`events master` 中的 `remote_group_ready` 记录本次核对结果。实际发令后若部分失败，主控返回失败，其他控制器保留当前状态。超时不代表指令未执行，应先查询各端状态。停止主控不会停止从端，后续启停、看门狗和恢复仍由各自的 Launcher 负责。

---

## 🛡️ 16.4 进程守护与内嵌代理

### 16.4.1 就绪通知与心跳看门狗

外部进程默认使用 `notify_ready = false`，创建成功即视为就绪。若首次启动交接时已发现进程异常退出且没有安排重启，即使是可选单元也会启动失败并回滚。交接成功后的退出按 `restart` 和 `required` 处理。若下游依赖服务完成初始化，需设置 `notify_ready = true`，由服务通过 `LauncherNotify` 显式通知就绪。以下为 [watchdog.toml](../examples/launcher/watchdog_daemon/watchdog.toml) 的核心配置。

```toml
[[process]]
name = "heartbeat_daemon"
cmd = "example_launcher_watchdog_service"
args = ["--hang-after", "0"]
notify_ready = true
watchdog_ms = 500
required = true
restart = "on_failure"
restart_delay_ms = 200
max_restarts = 3

[process.limits]
memory_mb = 256
max_pids = 16
```

| 生命周期 | 外部进程 | 插件模块 |
| --- | --- | --- |
| 初始化完成 | 调用 `LauncherNotify::ready()` | `on_init()` 和 `on_start()` 成功返回 |
| 仍在正常工作 | 定期调用 `LauncherNotify::heartbeat()` | 定期调用 `ctx.heartbeat()` |
| 当前业务进度 | `LauncherNotify::set_status(...)` | `ctx.set_status(...)` |
| 停机 | 退出前调用 `LauncherNotify::stopping()` | 响应取消请求，排空后执行 `on_stop()` |

`LauncherNotify::is_active()` 首次连接和握手共用 800 ms 超时，适合在初始化时调用。`LauncherNotify::stop_requested()`（Python 同名方法）检查父进程是否已关闭标准输入管道，不读取数据或发送 RPC。

**首次连接和状态上报不刷新心跳。** 独立入口与托管模块均由业务代码显式发送心跳，`on_tick()` 返回不会自动续期。启用看门狗后，心跳间隔需小于 `watchdog_ms`。[服务进程](../examples/launcher/watchdog_daemon/daemon_service.cc) 通过 `LauncherNotify::watchdog_ms()` 读取超时值，在业务循环中发送心跳。

下面是简化后的服务循环。`g_stop_service` 为退出信号置位的原子变量。服务完成初始化后才报告就绪，在每轮工作完成后发送心跳。按上述配置，心跳间隔约为 166 ms。

```cpp
using vlink::LauncherNotify;

const uint32_t watchdog_ms = LauncherNotify::watchdog_ms();
const uint32_t interval_ms = watchdog_ms > 0U ? std::max(30U, watchdog_ms / 3U) : 100U;

(void)LauncherNotify::set_status("initialized");
(void)LauncherNotify::ready();

while (!g_stop_service.load(std::memory_order_acquire) && !LauncherNotify::stop_requested()) {
  // Run one iteration of the service.
  if (watchdog_ms > 0U) {
    (void)LauncherNotify::heartbeat();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
}

(void)LauncherNotify::stopping();
```

已有程序若未接入 `LauncherNotify`，可仅配置 `cmd`、`args` 和 `restart`，保留 `notify_ready = false`、`watchdog_ms = 0`。此时 Launcher 可检测进程退出，无法判断业务循环是否停滞。若只有独立定时器持续发送心跳，业务线程阻塞也可能无法被发现。

托管宿主在本地监督各模块，向父进程发送宿主心跳。共置成员各自的 `watchdog_ms` 独立生效。若模块收到首条数据后才发送心跳，需为其他宿主的启动和首条数据的到达留出时间。单元未就绪或父端无法获取成员心跳年龄时 `heartbeat_age_ms` 为 `-1`。

[watchdog_daemon](../examples/launcher/watchdog_daemon) 给出完整接入方式。运行 `example_launcher_watchdog_demo`，服务在 3 次心跳后停止上报，可从事件中观察超时、退避重启与重试耗尽。

```bash
# 正常运行，按 Ctrl+C 停止
vlink-launcher run examples/launcher/watchdog_daemon/watchdog.toml

# 模拟业务停滞，观察每次重启后服务 PID 的变化
example_launcher_watchdog_demo
```

### 16.4.2 超时与重启策略

| 策略 | 作用 |
| --- | --- |
| `start_timeout_ms` / `stop_timeout_ms` | 全局默认分别为 10000 和 3000 毫秒。单元设为 0 时继承默认值。最终启动预算为 0 时，插件和需要就绪握手的进程无法启动 |
| `watchdog_ms` | 默认 0，关闭心跳超时检查。启用时，父进程和托管宿主分别在各自的启动流程完成后开始计时。全局停机以首次请求时刻为界，保留此前已发生的心跳超时 |
| `restart` | 进程退出后，`no`（默认）不重启，`on_failure` 在失败时重启，`always` 在正常退出后也重启 |
| `restart_delay_ms` / `max_restarts` | 默认从 500 毫秒开始指数退避，上限 30 秒。默认最多重启 5 次，0 表示不限次数 |
| `required` | 必需单元失败且无法再重启时，实例进入停机流程 |

自动重启与强制回收的边界是进程。共置宿主的重启策略和资源配额分别按整套配置选取。组启用的配置优先，否则取成员启用的配置。多个成员提供同一套配置时必须一致。进程内插件的回调、任务、协程排空和停止钩子各自使用停机超时，定时器取消另有等待时间。父进程收到整进程停机通知后开始计算停机超时，即使未启用看门狗也生效。重复通知不续期，已过期的心跳仍按超时处理。父进程在期限内未观察到退出，即使最终退出码为 0 也按失败处理。共置宿主按启动顺序的逆序逐个停止模块，父进程以各成员生效的 `stop_timeout_ms` 之和与组级停机超时中的较大值作为等待上限。

下游退避到期后，若未就绪的硬依赖均在等待自动重启，下游会等待它们恢复，期间不消耗重试次数。上游进程已进入限时停机且仍有重启机会时，先等退出结果。若有上游无法自动恢复，则跳过下游重启，必需下游失败时实例停机。

单独向托管宿主发送 `SIGTERM`、`SIGINT` 或 POSIX 的 `SIGHUP` 时，宿主先排空并停止模块，再以 `128 + 信号编号` 退出。父进程仍在运行时按失败执行重启策略。父进程主动停机时，正常清理仍算成功。

以 `restart_delay_ms = 200`、`max_restarts = 3` 为例，连续失败时依次等待 200、400、800 ms。初次启动不计入重启次数。排查异常退出时，可结合 `status --json` 中的 `exit_code`、`restart_count`、`next_restart_ms` 和 `last_error` 与 `events` 的时间顺序定位失败阶段。

托管宿主共用进程级日志。启用文件日志并设置 `VLINK_LOG_DIR`、`VLINK_LOG_PID_ENABLE=1` 后，可按 `status --json` 中的 `host_key` 和 `pid` 定位宿主日志。轮转设置见[日志配置](08-base-library.md#-82-logger-日志系统)。

### 16.4.3 管控通道与 ProxyServer

Launcher 通过 VLink 原生通信实现实例通告、状态查询、启停控制与心跳监督，内部端点关闭业务服务发现。内嵌 [ProxyServer](12-observability.md) 负责业务观测与转发，两者的 DDS 域、网络范围与密钥独立配置。

| 配置 | 作用 | 默认行为 |
| --- | --- | --- |
| `[launcher]` | 管控通道，`url_prefix` / `domain_id` / `native_mode` | 本机管控，启用安全支持时默认加密，`intra://` 除外 |
| `[proxy]` | 业务代理，`dds_impl` / `domain_id` / `native_mode` | 构建启用 `ENABLE_PROXY` 时默认开启，可用 `--no-proxy` 关闭 |
| `[proxy].use_iox` | 为 `shm://` 启动 Iceoryx RouDi | 默认关闭。`--use-iox` 同时开启代理，与 `--no-proxy` 互斥。`shm2://` 无需 RouDi |

代理先于业务单元启动，晚于业务单元关闭。托管宿主不重复启动代理。省略 `dds_impl` 时按 `dds`、`ddsc`、`ddsr` 的顺序选择已编译的 DDS 后端。启动时指定 `-d 7`，运维端需使用相同管控域，如 `vlink-launcher status demo -d 7`，观测端仍使用 `[proxy].domain_id`。

例如将 §16.2 的 `sensor.toml` 中的 `[launcher]` 与 `[proxy]` 替换为以下配置，保留原有 `[[module]]`。管控端使用域 7，业务代理使用域 0，均限制在本机。

```toml
[launcher]
name = "demo"
domain_id = 7
native_mode = true

[proxy]
enabled = true
domain_id = 0
native_mode = true
use_iox = false
```

```bash
vlink-launcher run sensor.toml

# 在另一终端执行
vlink-launcher ps -d 7
vlink-launcher status demo -d 7
vlink-launcher stop demo -d 7
```

同一进程只运行一个 `ProxyServer`。已有代理时，设置 `[proxy].enabled = false` 或使用 `--no-proxy`。已有外部 RouDi 时，保持 `use_iox = false`。`callback_mode = true` 会关闭代理的 Viewer 通道，Launcher 不提供回调接入。`[launcher].domain_id` 不会改写模块通过 `Publisher`、`Subscriber` 创建的业务端点。发现同进程 `intra://` 端点不保证代理已订阅。纯进程内通道还需配置传输绑定、代理内的业务接口或对应的桥接发布端。进程内共享的裸对象无法直接镜像。

使用 `VLINK_INTRA_BIND` 绑定管控后端时，Launcher 按生效的后端生成通道地址、域和 QoS。显式指定的完整通道地址应在两端保持一致。

跨机管控需在两端配置 `--remote`，按需指定 `--allow-ip`、`--peer-ip`。启用加密时，跨机模式或显式指定非回环网络地址都需要两端配置相同的非空 `security_key` 或 `VLINK_LAUNCHER_KEY`。父子进程通知使用独立的会话密钥。实例不可见时，核对 `--no-state`、`--url-prefix`、域、加密设置及自定义通道 URL。

### 16.4.4 集中接收 Logger 日志

同进程的模块直接使用所在进程的 Logger。要汇聚其他进程的日志，在接收端的 `[launcher]` 中设置 `log_center_url`，默认关闭。日志通道与管控通道地址独立。同机可用 `shm://launcher/log?depth=64`，需运行 RouDi。跨机可用 `dds://launcher/log?domain=42&depth=64`。

[示例清单](../src/external/launcher_api/etc/launcher_example.toml)给出了配对配置。共享库构建时编译 `vlink-launcher_log` 和 `example_launcher_watchdog_service`。取消一条 `log_center_url` 的注释，再启用 `health_service` 下的 `[process.env]`、`VLINK_LOG_PLUGIN` 和对应的 `VLINK_LAUNCHER_LOG_URL`。两端的完整地址要一致。SHM 还可通过 `[proxy]` 的 `use_iox = true` 启动内嵌 RouDi。

独立启动的发送端也可直接设置以下环境变量。业务代码仍调用 Logger。

```bash
export VLINK_PLUGIN_DIR="$VLINK_ROOT_DIR/lib"
export VLINK_LOG_PLUGIN=vlink-launcher_log
export VLINK_LAUNCHER_LOG_URL='shm://launcher/log?depth=64'
```

跨机时，发送端设置 `VLINK_LAUNCHER_NATIVE=0`，接收端使用 `--remote`。日志使用普通发布订阅，以明文发送，请部署在可信网络内并避免记录敏感内容。管控通道的加密设置独立生效。接收端不要启用转发插件。

发送沿用 Logger 文件通道的级别过滤。队列最多保留 256 条待发送记录，满时拒绝新记录。单条正文最多 16 KiB。接收端按来源时间、主机、所属 Launcher 实例、应用和 PID 标记日志，远端 Fatal 按 Error 输出并保留 Fatal 标记。日志转发不保证持久送达，连接建立前的历史记录不补发。

---

## 🧩 16.5 统一模块接口与 C++ 插件开发

业务模块包含 `<vlink/external/launcher_api.h>`，链接 `vlink::launcher_api`。模块生命周期与部署方式解耦，插件与托管进程共用同一套回调接口。

### 16.5.1 通用模块（`LauncherModule`）

| 钩子 | 调用时机 | 约束与说明 |
| ---- | -------- | ---------- |
| `on_init(ctx)` | 初始化阶段（运行于所属 `MessageLoop`） | 返回 `false` 中止启动并逆拓扑序回滚 |
| `on_start(ctx)` | 初始化成功后激活阶段 | 可调用 `ctx.add_timer(...)` / `ctx.exec(...)` / `ctx.co_spawn(...)` / `ctx.spawn_routine(...)` |
| `on_tick(ctx)` | `single` 和 `multi` 按 `period_ms` 周期触发，共享 `multi` 和 `deterministic` 也可由 `step()` 推进 | `multi` 下周期回调与手动单步可能并发，手动驱动时设 `period_ms = 0` |
| `on_stop(ctx)` | 停机阶段，在途任务排空后 | 释放通信端点等循环绑定资源 |

模块通过 `ctx.request_stop()` 异步请求正常停止。在 `on_init()` 中发出请求并返回 `true` 时，仍会进入 `on_start()`，随后正常停机。若该模块为必需单元或本次只启动了这一个单元，实例也会退出。进程模式下先按重启策略处理，无后续重启时实例才退出。唯一的可选模块自停时若停止钩子抛出异常，模块保留失败状态，实例正常退出。

以下周期模块（`sensor_module.cc`）在每次 `on_tick()` 时发布递增序号。`period_ms` 由清单指定，`params` 提供业务参数。涉及通信端点时，需在构造端点前完成 URL 重映射。

```cpp
#include <vlink/external/launcher_api.h>
#include <vlink/publisher.h>

#include <cstdint>
#include <memory>
#include <string>

class SensorModule final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    const auto topic = ctx.resolve_url(ctx.get_string("topic", "intra://sensor/imu"));
    pub_ = std::make_unique<vlink::Publisher<std::string>>(topic);
    return pub_->has_inited();
  }

  void on_tick(vlink::LauncherContext& ctx) override {
    (void)pub_->publish(std::to_string(++seq_));
    (void)ctx.heartbeat();
  }

  void on_stop(vlink::LauncherContext&) override { pub_.reset(); }

 private:
  uint64_t seq_{0};
  std::unique_ptr<vlink::Publisher<std::string>> pub_;
};

VLINK_LAUNCHER_MODULE(SensorModule)
```

| 导出方式 | 适用场景 |
| --- | --- |
| `VLINK_LAUNCHER_MODULE(T)` | 单模块动态库 |
| `VLINK_LAUNCHER_MODULE_BEGIN()` / `VLINK_LAUNCHER_MODULE_CLASS(T)` / `VLINK_LAUNCHER_MODULE_END()` | 同一动态库注册多个类，见 [plugin.cc](../examples/launcher/seamless_switch/plugin.cc) |
| `VLINK_LAUNCHER_MAIN(T)` | 生成独立入口。确定性模式用 `--tick-ms` 驱动，其他模式可用 `--period-ms`。排空或停止钩子失败时返回非零退出码 |

### 16.5.2 多通道融合组件（`LauncherComponent`）

`LauncherComponent<PrimaryT, AuxT...>` 订阅 1 个主通道和最多 31 个辅通道。**各辅通道至少收到一条样本后**，后续主消息才触发 `on_proc()`，并携带各辅通道的最新样本。此前的主消息不计入 `dropped_count()`。同一组件的 `on_proc()` 串行执行。

[seamless_switch/modules.h](../examples/launcher/seamless_switch/modules.h) 给出雷达与 IMU 双路发布、融合的完整实现。`params.channels` 按主通道、辅通道的顺序配置 URL。`latest_only = true` 仅保留最新一条待处理主消息，关闭时使用有界 FIFO 队列，`max_queue` 默认 64，满时淘汰最旧消息。可用 `dropped_count()` 查看累计丢弃数。

默认使用普通任务分批处理，阻塞策略下队列已满时会丢弃待处理样本，避免阻塞订阅线程。启用 C++20 协程后，可设置 `params.launcher_routines.on_proc`，由常驻协程读取同一缓冲区。队列满时异步等待投递，样本仍按 `latest_only` 和 `max_queue` 规则保留。见 [100 Hz 融合示例](../examples/launcher/seamless_switch/README.md)。

`status --schedulers --json` 的 `components` 按单元列出本次启动以来正常完成的 `on_proc()` 次数（`processed`）和丢弃的待处理主消息数（`dropped`）。覆盖旧样本、队列满时淘汰和清空待处理队列都计入丢弃，不能据此推算通信丢包率。组件重启后重新计数。普通模块和未取得统计的单元不列出。

`top --schedulers` 按 `d` 查看所选调度器内累计丢弃最多的组件，使用 `--unit` 查看指定组件。单独使用 `--perf` 时，查询结果不包含组件计数。

组件异步处理消息，需要保留 `Bytes` 的独立副本。大帧只在进程内传递时，可用 [`VLINK_INTRA_DATA_DECLARE`](04-transport.md#-461-intra--进程内通信) 声明共享消息类型，发布后不要再修改数据。

以下组件（`fusion_module.cc`）可直接替换 §16.2.3 的订阅端。模板参数依次对应雷达数据 `Bytes` 与 IMU 字符串，基类负责读取 `channels`、应用 URL 映射并创建订阅端点。

```cpp
#include <vlink/base/logger.h>
#include <vlink/external/launcher_api.h>

#include <string>

class FusionModule final : public vlink::LauncherComponent<vlink::Bytes, std::string> {
 public:
  FusionModule() : LauncherComponent({"intra://launcher/lidar", "intra://launcher/imu"}) {}

 protected:
  void on_proc(vlink::LauncherContext& ctx, const vlink::Bytes& lidar, const std::string& imu) override {
    VLOG_I("Fused ", lidar.to_string_view(), " + ", imu);
    (void)ctx.heartbeat();
  }
};

VLINK_LAUNCHER_MODULE(FusionModule)
```

按 §16.7.1 构建插件后，将 `pair.toml` 中 `consumer` 的 `lib` 改为新生成的动态库路径，`class` 改为 `"FusionModule"`。例如清单位于工程根目录时，Linux 下可写为 `lib = "${this_dir}/out/libfusion_module.so"`。若要按队列处理待消费的雷达数据，可将该模块的参数表替换为下列配置。

```toml
[module.params]
channels = ["shm://launcher/lidar", "shm://launcher/imu"]
latest_only = false
max_queue = 16
```

例如依次收到 IMU 1、雷达 A、雷达 B、IMU 2、雷达 C。在无丢弃的情况下，三次回调收到的组合依次为 `A + 1`、`B + 1`、`C + 2`。辅通道更新本身不会触发回调。需要按时间戳或帧号配对时，应在业务层检查样本对应关系。

---

## ⚙️ 16.6 调度器与任务编排（`LauncherScheduler`）

### 16.6.1 调度模式与确定性单步

`single` 通过单个 `MessageLoop` 串行执行任务，`multi` 通过 `MultiLoop` 并行执行独立任务。含协程的任务图按拓扑顺序逐个执行。`deterministic` 将本轮任务组织为有向无环图（DAG），按依赖关系推进。`step()` 成功表示调度完成，节点的业务异常仍需检查 `TaskStats::failures` 或输出帧号。在同一共享调度器的 DAG 帧内，`depends_on` 和 `after` 约束 `on_tick()` 的先后关系，独立的 `period_ms` 定时回调不受此约束。跨调度器的依赖仍约束启动顺序，帧间同步与异步消息到达时序由应用协调。

确定性调度以 `tick_ms` 指定帧周期，模块不得再指定正的 `period_ms`。`tick_ms = 0` 时由应用调用 `step()` 或 `co_step()` 手动推进，托管进程的确定性调度器要求 `tick_ms > 0`。自动 `tick_ms` 使用默认非严格 `Timer`：在仿真时钟下大步长快进只触发一轮而不逐周期补跑 DAG；需要严格逐帧复现时在同进程中设 `tick_ms = 0` 并手动推进。

例如将 §16.2.3 的 `pair.toml` 改为自动帧调度，在第一个 `[[module]]` 前加入以下配置，并删除 `sensor` 的 `period_ms`。两个插件共享调度器，每 100 ms 推进一帧。

```toml
[scheduler]
mode = "deterministic"
queue = "priority"
tick_ms = 100
```

若只让这两个模块共用一条线程，可保留原 `pair.toml` 中的 `period_ms`，在第一个 `[[module]]` 前声明调度组，并在两个 `[[module]]` 中分别加入 `scheduler_group = "sensors"`。

```toml
[[scheduler_group]]
name = "sensors"
mode = "single"
```

`group` 决定功能分组，`colocate` 控制组内托管模块是否共用进程，`scheduler_group` 选择进程内的共享调度器。`[group.scheduler]` 只设置进程宿主的默认调度器。`plugin` 和 `process` 模块均可引用调度组。同一进程内的同名组共用一个调度器，不同进程各自创建。

若将上述调度组改为 `mode = "deterministic"` 并删除 `period_ms`，默认 `tick_ms = 0`。在应用中启动这两个插件后，调用 `launcher.step("sensors")` 推进一帧。`launcher.step()` 只推进本进程的默认共享调度器。指定的调度组在本进程中未启动时，`step()` 返回 `false`。

需要隔离耗时回调时，可为指定模块设置独立调度器。下面节选 [pipeline.toml](../examples/launcher/deterministic_pipeline/pipeline.toml) 中 `control` 的配置。该组件由消息触发，使用独立线程处理控制任务。

```toml
[[module]]
name = "control"
lib = "launcher_pipeline_module"
class = "ControlRtModule"
mode = "plugin"
params = { channels = ["intra://ad/planner/trajectory"], latest_only = true }

[module.scheduler]
dedicated = true
mode = "single"
queue = "lockfree"
```

这里的 `lockfree` 队列不按任务优先级排序。`control` 使用独立线程，其他模块的长回调不会占用这条线程。若还要固定执行位置，可在 `[module.scheduler]` 中指定单个逻辑 CPU，例如 `cpus = [2]`。

要限制调度器可用的逻辑 CPU，可设置 `cpus`。例如让两个工作线程分别运行在 CPU 3 和 CPU 1 上，分发线程可在这两个 CPU 之间调度。

```toml
[scheduler]
mode = "multi"
threads = 2
cpus = [3, 1]
pin_workers = true
```

`pin_workers = false` 时，各线程共享整个 CPU 集合。逐线程绑核后，普通任务仍由空闲线程领取。固定常驻协程的执行位置还需指定 `worker`（§16.6.2）。若上级配置已开启逐线程绑核，独立调度器切换为 `single` 时应显式关闭。

使用 `vlink-launcher exec` 或独立模块入口时，对应参数为 `--mode multi --threads 2 --cpus 3,1 --pin-workers`。

`queue = "fifo"` 是默认队列 `normal` 的别名，按入队顺序分发。`queue = "priority"` 时，`priority` 越大越优先，同优先级按入队顺序分发。新到的高优先级任务可以在当前批次内提前分发。`multi` 模式下，工作线程领取待执行任务时也按优先级选择。队列优先级不会抢占正在执行的回调，也不会改变操作系统的线程优先级，详见 [MessageLoop](08-base-library.md#-86-messageloop-消息循环)。

`vlink-launcher exec` 可用 `--queue fifo` 或 `--queue priority --priority 350`。`vlink-launcher inspect` 显示模块优先级，队列名统一输出为 `normal`、`lockfree` 或 `priority`。`--os-policy fifo` 单独控制系统线程策略。

线程调度策略由 `os_policy`、`os_priority` 指定。系统权限或 CPU 集合受限时，调度器会告警并继续运行。可在 `start()` 成功后通过 `policy_applied()`、`affinity_applied()` 检查分发线程和所有工作线程是否均已应用配置。

**查看调度器运行状态**

将 `pair.toml` 中的 `max_samples` 改为 0，启动实例后在另一终端执行以下命令。

```bash
vlink-launcher top pair --schedulers
vlink-launcher status pair --schedulers --unit sensor --json
```

`top` 中按 `t` 可来回切换。调度视图只读，列出目标 Launcher 及托管宿主的调度器。宽屏下 `MODE/QUEUE` 同时显示调度模式和队列类型。`--unit` 选中模块所在的调度器，队列与帧统计由同一调度器的所有成员共享。

| 观察项 | 含义 |
| --- | --- |
| `CPU!` / `OS!` | 至少一条线程未能应用指定的 CPU 亲和性或线程调度策略。 |
| `QUEUED` / `PENDING` | 前者是分发队列中等待的任务数，后者是 `multi` 已交给工作线程池但尚未结束的任务数，包含执行中的任务。 |
| `STEP/BUDGET` / `OVER` | 当前帧或最近完成帧的耗时与设定周期。`OVER` 列累计已完成且耗时超过 `tick_ms` 的帧数。 |

例如 `QUEUED` 持续为零而 `PENDING` 持续增长，可先检查工作线程上的长回调。`period_ms` 定时回调不计作 DAG 帧。程序中可用 `sched.stats()` 读取单个调度器的快照。

按名称查询单个单元可用 `launcher.unit_status("sensor")`。名称不存在或未选中时，C++ 返回 `std::nullopt`，Python 返回 `None`。

`launcher.scheduler_diagnostics()` 返回各调度器的配置与统计。`unit_indices` 对应本次启动的 `launcher.status()` 下标。通过 `LauncherClient` 查询时，用同一快照的 `info.units` 解析这些下标。只需单元状态时，调用 `client.query(info, 0U, false, 2000)` 可省去事件和调度诊断。

C++ 用 `Launcher::StatusSnapshot` 接收 `client.query(snapshot, options)` 的结果。设置 `options.include_dag = true` 后，`snapshot.routines` 包含具名协程，`scheduler_index` 指向 `snapshot.info.schedulers`。调用 `client.query(snapshot, components, options)` 可同时取得 `std::vector<Launcher::ComponentDiag>`，其中 `unit_index` 指向 `snapshot.info.units`。查询托管进程时再打开 `include_hosts`，若 `pending_hosts` 非零，可稍后重查。Python 的 `query()` 仍返回 `InstanceInfo`。

在仿真或离线回放中，可直接使用 `LauncherScheduler` 注册任务，由应用决定何时推进下一帧。

```cpp
#include <vlink/base/logger.h>
#include <vlink/external/launcher_api.h>

#include <cstdint>

int main() {
  vlink::LauncherScheduler::Config cfg;
  cfg.mode = vlink::LauncherScheduler::Mode::kDeterministic;

  vlink::LauncherScheduler sched(cfg);
  sched.add_task("camera", []() { VLOG_I("capture"); }, {}, 300);
  sched.add_task("perception", []() { VLOG_I("detect"); }, {"camera"}, 250);
  sched.add_task("localization", []() { VLOG_I("locate"); }, {"camera"}, 260);
  sched.add_task("planner", []() { VLOG_I("plan"); }, {"perception", "localization"}, 200);

  if (!sched.start()) {
    return 1;
  }

  const bool ok = sched.step();

  for (const auto& task : sched.task_stats()) {
    CLOG_I("%s runs=%ju last_us=%ju", task.name.c_str(),
           static_cast<uintmax_t>(task.runs), static_cast<uintmax_t>(task.last_us));
  }

  sched.stop();
  return ok ? 0 : 1;
}
```

`add_task` 的第三个参数为前置任务列表。就绪节点按优先级降序、同优先级按注册顺序调度。`task_stats()` 提供各任务的运行次数、失败次数与耗时。

上例中 `camera` 完成后，`localization` 和 `perception` 同时就绪，优先级较高的 `localization` 先执行。`planner` 等待两者完成。执行顺序为 `capture` → `locate` → `detect` → `plan`。

[deterministic_pipeline](../examples/launcher/deterministic_pipeline) 中 `Launcher::step()` 推进共享调度器上的 4 个节点。`example_launcher_pipeline --bag frames.vcap` 每读取一条相机 `Set` 记录就推进一帧并核对规划输出。帧内数据通过 `intra://...#direct` 的 `Setter` / `Getter` 同步传递。`step()` 不等待异步消息回调 `on_proc()` 或独立调度器上的 `control` 完成。同一调度器中的其他任务仍可能增加排队时间。`Launcher::dag_diagnostics()` 只返回本进程的任务统计。查看托管宿主的任务统计可用 `status --schedulers` 或 `top --perf`。

### 16.6.2 任务时限、定时器与协程

`LauncherScheduler` 的业务循环默认开启 `set_sim_lock(true)`，随进程级 `Clock` 暂停和变速。确定性单步统计按实际执行耗时计算。启用 `watchdog_ms` 后，心跳仍按物理时间检查。仿真暂停或慢放时，仅靠 `on_tick()` 上报心跳可能超时。

| 入口 | 语义 |
| --- | --- |
| `post` / `post_handle` | 异步投递任务，后者返回可跟踪的任务句柄 |
| `exec(Schedule::Config, cb)` | `ctx.exec` 随模块停止、`sched.exec` 随本轮调度器停止而取消，未开始的任务跳过整条回调链，仍在等待延迟到期的任务提前回收。执行超时在回调返回后报告，不抢占正在执行的任务 |
| `add_timer` / `post_delayed` / `cancel_timer` | 周期与延迟任务，支持事件定时器（`kEvent`）和时间轮（`kWheel`） |
| `co_exec(Schedule::Config, cb)` | 以协程等待任务完成。收到取消请求时跳过尚未开始执行的回调 |
| `co_spawn` / `add_co_task` / `co_step` | 托管协程、注册协程 DAG 节点、异步推进一轮任务 |
| `spawn_routine` | 启动可通知、取消和查询状态的常驻协程，返回 `LauncherRoutine` |
| `co_when_all` / `co_sequence` | 并发聚合或顺序执行多个协程 |

周期任务也可由模块自行注册。例如在 §16.5.1 的 `SensorModule` 中增加以下方法，每秒上报一次当前序号。此例在默认的 `single` 模式下运行，定时器与 `on_tick()` 串行访问 `seq_`。

```cpp
bool on_start(vlink::LauncherContext& ctx) override {
  const auto id = ctx.add_timer(1000, [this, &ctx]() {
    (void)ctx.set_status("seq=" + std::to_string(seq_));
  });
  return id > 0;
}
```

每个 `MessageLoop` 默认最多同时注册 256 个事件定时器，共享调度器上的模块共用该额度。在 `multi` 模式中，工作线程领取周期事件时若同一定时器的上次回调仍在执行，会跳过本次触发。

`add_timer()` 和 `post_delayed()` 默认使用 `TimerBackend::kEvent`（非严格 `Timer`，仿真时钟大步长快进会合并跳过漏掉的周期），也可选 `TimerBackend::kWheel`。时间轮按 `wheel_tick_ms` 推进并在仿真快进时按周期补发，到期后将回调投递给调度器（受循环队列容量与策略约束）。协程的 `delay_ms()` 独立等待截止时间。需要周期唤醒常驻协程时，可在时间轮回调里调用 `notify()`，由协程用 `self.wait()` 等待，未消费的通知会合并。

通过 `ctx` 创建的定时器随模块停机一并取消。`ctx.cancel_timer(id)` 只能取消当前上下文创建的定时器。切换到 `multi` 后，不同任务可能并发读写模块成员，需为共享状态提供同步。

Launcher 以 C++17 为基线。启用 `ENABLE_CXX_STD_20` 且工具链支持协程时，`VLINK_ENABLE_COROUTINE` 生效。协程模块继承 `LauncherCoroutineModule`，在 `on_run(ctx)` 中通过 `ctx.cancellation_token()` 响应停机请求，排空后执行 `on_coro_stop(ctx)`。普通模块可用 `ctx.co_spawn()` 启动一次性任务，或用 `ctx.spawn_routine()` 启动等待消息的常驻协程，见 [pipeline_modules.h](../examples/launcher/deterministic_pipeline/pipeline_modules.h)。

常驻协程支持 `fifo`（`normal`）和 `priority`。`ctx.spawn_routine()` 默认继承模块的调度器和优先级，`sched.spawn_routine()` 默认使用普通优先级。首次投递遇到队满会立即返回 `kInvalid` 句柄。已启动协程的唤醒会重试，直到投递成功或目标循环关闭。协程通过自身的 `self.yield()` 重新排队、`self.delay_ms(ms)` 延时或 `self.wait()` 等待通知，这三种恢复都沿用启动优先级和工作线程设置。其他等待操作遵循各自的调度规则。

具名协程可按模块单独配置。以下参数用于 `[[module]]`，对应的调度器须为 `multi` 且至少有两个工作线程。

```toml
params = { launcher_routines = { report = { priority = 350, worker = 1 } } }
```

调用 `ctx.spawn_routine("report", body, 200, 0)` 时，上述配置将优先级改为 350，指定编号为 1 的工作线程。未配置的字段沿用调用参数。优先级范围为 1–65535，`worker` 从 0 开始，`-1`（C++ 默认值，亦可在配置中显式指定）表示共享调度。工作线程编号属于模块所在的调度器，调度器分组仍由模块的 `scheduler_group` 决定。同一模块内，具名协程在退出前一直占用名称，包括收到取消请求后的清理阶段。未启用协程的构建会拒绝非空的 `launcher_routines`。

`inspect` 显示配置覆盖项。`status --schedulers --json` 按需采集 `routines`，本地调度器与所有托管宿主共用 1024 条具名协程记录的上限。`routine_limit_reached` 为 `true` 表示快照已达上限，可能有遗漏。`--unit` 在采集后筛选。`top --schedulers` 达到上限时显示 `Routine limit reached`，按 `d` 查看快照中所选调度器历史等待最长的活动协程。

`routine_stats()` 中 `resumes` 包含首次执行，`migrations` 统计恢复线程变化。等待耗时从就绪算到恢复执行，扣除主动休眠时间。运行耗时从恢复算到下一次协作挂起。两者均提供最近值和最大值，单位为微秒。

消息回调先保存数据，再调用句柄的 `notify()`。提前到达的通知会保留，直到 `wait()` 恢复前的多次通知合并为一次。需要逐条处理时由应用维护消息队列。调用 `cancel()` 或停止所属模块、调度器会请求取消，以上三个等待操作在协作取消时返回 `false`。若在调度器内部调用 `stop()` 或排空超时，循环关闭导致恢复失败时会抛出 `Exception::OperationCancelled`。取消尚未开始的协程会释放业务回调和在途计数，已入队的启动任务仍占用队列槽位直到出队。模块排空会等待正在执行的协程取消回调返回。丢弃句柄不会取消协程。

下面的协程模块每隔 200 ms 恢复一次。`co_await ctx.delay_ms()` 挂起当前协程，所属线程可继续处理其他任务。取消请求也可唤醒等待中的协程，恢复后需检查取消状态。

```cpp
#include <vlink/external/launcher_api.h>

#ifdef VLINK_ENABLE_COROUTINE
class PollModule final : public vlink::LauncherCoroutineModule {
 protected:
  vlink::Co::Task<void> on_run(vlink::LauncherContext& ctx) override {
    const auto token = ctx.cancellation_token();
    while (!token.is_cancellation_requested()) {
      (void)ctx.heartbeat();
      co_await ctx.delay_ms(200);
    }
  }
};

VLINK_LAUNCHER_MODULE(PollModule)
#endif
```

---

## 🔌 16.7 编排器集成与生命周期

### 16.7.1 CMake 集成

以下以默认的共享库安装为例。`vlink::launcher_server`（别名 `vlink::launcher`）提供清单解析、进程编排与跨进程客户端接口，传递依赖 `vlink::launcher_api`。仅开发业务模块时只需后者。

```cmake
cmake_minimum_required(VERSION 3.16)
project(launcher_demo LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(vlink REQUIRED COMPONENTS launcher_api launcher_server all)

# 业务插件使用 Launcher API 和已安装的通信后端
add_library(sensor_module SHARED sensor_module.cc)
target_link_libraries(sensor_module PRIVATE vlink::launcher_api vlink::all)

add_library(fusion_module SHARED fusion_module.cc)
target_link_libraries(fusion_module PRIVATE vlink::launcher_api vlink::all)

# 自定义 C++ 编排宿主（链接 launcher_server，自动传递 launcher_api）
add_executable(my_orchestrator main.cc)
target_link_libraries(my_orchestrator PRIVATE vlink::launcher_server)
```

将以上内容保存为 `CMakeLists.txt`，与 §16.5 的 `sensor_module.cc`、`fusion_module.cc` 和下一节的 `main.cc` 放在同一目录。以下以 Linux 单配置构建为例，假定 VLink 已安装至 `/opt/vlink`，且已加载安装环境。

```bash
cmake -S . -B out -DCMAKE_PREFIX_PATH=/opt/vlink
cmake --build out
vlink-launcher list "$PWD/out/libsensor_module.so"
vlink-launcher exec "$PWD/out/libsensor_module.so" --name imu --period-ms 100 \
    --params '{"topic":"intra://demo/imu"}' --no-proxy
```

按 Ctrl+C 停止。§16.5.1 的 `SensorModule` 为本节编写的单通道模块，使用 `topic` 参数。§16.2 的 `launcher_switch_module` 中也有一个名为 `SensorModule` 的类，使用 `lidar_topic` 和 `imu_topic` 两个参数。加载时由 `lib` 确定动态库。

### 16.7.2 C++ 编排器与运维客户端

| 运行方式 | 调用顺序与职责 |
| --- | --- |
| 应用自行驱动 | `load_file()` → `start()` → 业务逻辑 → `stop()` |
| 持续监督 | `start()` 成功后调用 `wait()` 驱动看门狗与自动重启，其他线程通过 `request_stop()` 请求退出 |
| 常驻服务 | `serve()` 统一处理启动、信号、管控与停机 |

`load_file()`、`load_toml()` 与 `set_config()` 先校验基础配置。`config()` 借用当前配置，若其他线程可能更换配置，使用 `config_snapshot()` 获取副本。`export_dot()` 导出启动图，`export_dot({}, true)` 导出调度图。两种图都能通过首个参数 `Filter` 选择单元。

以下服务端（`main.cc`）从命令行接收清单路径，校验通过后进入监督循环。

```cpp
#include <vlink/base/logger.h>
#include <vlink/external/launcher_server.h>

#include <string>

int main(int argc, char** argv) {
  if (argc != 2) {
    VLOG_E("Usage: my_orchestrator <manifest.toml>");
    return 1;
  }

  vlink::Launcher launcher;
  std::string err;

  if (!launcher.load_file(argv[1], &err)) {
    VLOG_E("Config error: ", err);
    return 1;
  }

  const int rc = launcher.serve({}, true, &err);
  if (rc != 0) {
    VLOG_E("Launcher failed: ", err);
  }
  return rc;
}
```

将下列清单保存为工程根目录下的 `imu.toml`。`${this_dir}` 展开为清单所在目录，因此从其他工作目录启动时也能找到插件。

```toml
[launcher]
name = "imu-demo"
plugin_dirs = ["${this_dir}/out"]

[proxy]
enabled = false

[[module]]
name = "imu"
lib = "sensor_module"
period_ms = 100
watchdog_ms = 1000
required = true
params = { topic = "intra://demo/imu" }
```

```bash
./out/my_orchestrator imu.toml

# 在另一终端执行
vlink-launcher wait-ready imu-demo --unit imu --timeout-ms 5000
vlink-launcher status imu-demo
vlink-launcher stop imu-demo
```

`serve()` 阻塞至服务退出。运行期由另一进程通过实例名或 PID 连接服务端。`Launcher::wait_instance_ready()` 返回 `ReadyResult`，通过 `ready`、`timed_out` 和 `detail` 判断结果。`LauncherClient::query()` 查询快照，`control()` 执行单元或组操作，`Launcher::stop_instance()` 请求实例停机。完整调用见 [ops_client.cc](../examples/launcher/robot_stack/ops_client.cc)。

`LauncherClient` 首次成功查询后绑定本轮 `serve()`。直接调用 `control()` 时，客户端先在控制超时内查询实例标识。实例重启后，即使名称和 PID 不变，也需重新创建客户端或重开 `top`。等待过程中发现同名实例已替换时，`stop` 结束对原实例的等待，`wait-ready` 报告实例已变更。未收到停机回执时，仅网络断开不足以确认实例已退出。`wait-ready` 遇到短暂失联会在剩余期限内继续查询。同一管控域内应使用唯一实例名。

以下函数复用一个 `LauncherClient` 查询状态并重启指定单元。查询超时与控制超时分别以毫秒指定，重启超时需覆盖停机和重新启动所需的时间。

```cpp
bool restart_imu() {
  vlink::LauncherClient client("imu-demo");
  vlink::Launcher::InstanceInfo info;
  std::string err;
  if (!client.query(info, 2000, &err)) {
    VLOG_E("Query failed: ", err);
    return false;
  }

  vlink::Launcher::ControlResult result;
  if (!client.control(vlink::Launcher::ControlOp::kRestartUnit, "imu", result, 10000, &err)) {
    VLOG_E("Restart failed: ", result.code, " ", result.message);
    return false;
  }
  VLOG_I("Restarted imu, request_id=", result.request_id);
  return true;
}
```

### 16.7.3 Python API

构建时启用 `ENABLE_PYTHON_API=ON` 与 `ENABLE_LAUNCHER=ON`。Python 进程直接加载插件时，先执行 `source build/output/vlink-setup.sh` 和 `export VLINK_LAUNCHER_PLUGIN_DIR="$VLINK_ROOT_DIR/lib"`。

```python
import vlink

with vlink.Launcher() as launcher:
    if not launcher.load_file("examples/launcher/robot_stack/robot_stack.toml"):
        raise RuntimeError(launcher.last_error())
    if not launcher.start() or not launcher.restart_group("perception"):
        raise RuntimeError(launcher.last_error())
```

`Launcher` 退出 `with` 时自动停机。加载、配置或启动返回 `False` 时用 `last_error()` 查看原因。`validate()` 返回 `(ok, error)`，`validate_deployment()` 返回 `(ok, items, error)`。`launcher.config()` 返回当前配置的独立副本。`load_file(path, overlays=[...])` 和 `load_toml(text, base_dir, overlays=[...])` 按 §16.2.4 组合清单。使用 §16.6.1 的手动帧调度配置时，调用 `launcher.step(scheduler_group="sensors")` 推进指定调度组。

也可直接构造 `vlink.Launcher.Config()`，将 `ModuleSpec` 或 `ProcessSpec` 列表赋给 `cfg.modules` 或 `cfg.processes`，调用 `launcher.set_config(cfg)` 安装。列表、映射、可选的 `scheduler` 和 `bridge` 读取时返回副本，修改后需整体赋回。`launcher.export_dot(schedulers=True)` 返回调度图的 DOT 文本。

Python 可整体赋值 `cfg.start_groups = {"controller-a": "business", "controller-b": "business"}`，`cfg.log_center_url` 指定日志接收地址。待命状态为 `Launcher.UnitState.Standby`。

C++ 的 `LauncherClient::QueryOptions` 和 Python 的 `LauncherClient.query()` 可按需指定 `processes`、`include_hosts`、`perf`、`events_only` 和 `since_seq`。直接调用时首次只建立采样基线，后续查询再读取数据。Python 的 `control(..., dry_run=True)` 返回预演结果，`wait_instance_ready()` 支持 `group_filter` 和 `stable_ms`。

跨进程管理示例见 [ops_client.py](../examples/launcher/robot_stack/ops_client.py) 和 [launcher_demo.py](../src/external/python_api/examples/launcher_demo.py)。后者的 `--sensor` 入口可直接用作 `[[process]]` 的 Python 子进程示例，包含就绪通知、业务心跳与停止处理。`wait_instance_ready()` 返回与 C++ 相同的 `ReadyResult`。`LauncherClient.query()`、`query_instance()`、`list_instances()`、`list_modules()` 和 `stop_instance()` 失败时抛出 `RuntimeError`，`stop_instance()` 成功时返回 `None`。

连接 §16.3 的 `robot-stack-demo` 可读取单元状态及重启次数。`LauncherClient` 退出 `with` 时自动调用 `close()`，已发起的操作可继续完成。

```python
import vlink

with vlink.LauncherClient("robot-stack-demo") as client:
    info = client.query(2000)

for unit in info.units:
    print(unit.name, unit.state, unit.pid, unit.restart_count, unit.status_text)
```

### 16.7.4 四阶段安全停机

`Launcher::stop()` 按逆拓扑序停止单元。外部进程主动返回非零退出码或超过停机期限才被强制回收时，标记为失败。必需单元停机失败（含手动停止或重启时的清理失败）会触发实例停机，`wait()` 和 `serve()` 返回非零值。共置宿主会上报失败的成员，手动停止或重启该组会返回失败。插件回调结束前，模块对象、上下文及其动态库均需保持有效。

![模块生命周期与四阶段安全停机](images/launcher-lifecycle.png)

1. **逻辑停机**。发出取消请求，停止定时器，等待在途回调、任务与协程排空。排空成功后才调用 `on_stop()`。进程内插件的停止钩子抛出标准异常时，停止操作报告失败，已排空的模块仍可释放。托管宿主通过标准输入关闭接收停机通知，超时后强制回收。
2. **停止调度器**。停止独立与共享调度器，限时等待托管协程退出。在调度器回调中调用 `LauncherScheduler::stop()` 仅发起退出请求，最后一个持有者应在调度器线程之外释放。模块回调使用 `ctx.request_stop()` 请求停机。
3. **逆序析构**。按逆拓扑序析构模块与上下文，保留未排空的对象及其动态库。
4. **卸载插件**。释放工厂句柄，卸载不再被引用的动态库。

---

## 📚 16.8 配置与平台参考

### 16.8.1 清单字段

完整清单可对照 [robot_stack.toml](../examples/launcher/robot_stack/robot_stack.toml) 和[随工具提供的示例清单](../src/external/launcher_api/etc/launcher_example.toml)。

实例名、单元名和功能组名不能为空或以 `-` 开头。实例名和单元名最多 256 字节，功能组名最多 250 字节。单元名和功能组名不能含逗号或首尾空白，`group:` 和 `unit:` 是保留前缀。

| 配置 | 常用字段与作用 |
| --- | --- |
| `[launcher]` | `name` 指定实例名，`plugin_dirs` 指定优先搜索的插件目录。路径可用 `${this_dir}` 表示清单所在目录。`start_timeout_ms`、`stop_timeout_ms` 配置全局超时 |
| `[proxy]` | `enabled` 控制内嵌代理，`use_iox` 控制 RouDi。`dds_impl`、`domain_id`、`native_mode` 配置代理网络，`[proxy.bridge]` 配置跨域桥接 |
| `[launcher.start_groups]` | 主控启动时按实例名启动远端组，见 §16.3.4 |
| `[scheduler]` | 配置默认共享调度器。`[group.scheduler]` 覆盖组内托管宿主的默认配置。声明 `[module.scheduler]` 时默认 `dedicated = true` |
| `[[scheduler_group]]` | `name` 必填且唯一。调度参数使用 §16.8.2 的默认值，不继承 `[scheduler]` 或 `[group.scheduler]`。模块通过 `scheduler_group` 引用，与 `[module.scheduler]` 互斥 |
| `[[group]]` | `enabled` 控制整组是否入选。`autostart` 默认为 `true`，设为 `false` 使入选成员等待启动指令。`colocate` 默认为 `false`，只影响托管模块。`required`、`delay_ms`、`restart`、`watchdog_ms` 和 `[group.limits]` 为成员提供默认值。多个模块共用宿主时，宿主策略由组和成员共同决定 |
| `[[module]]` | `lib` 和 `class` 选择模块，`mode` 决定部署位置。`params` 传递业务参数，不能包含 NaN、Inf 或日期时间。`remaps` 配置地址映射 |
| `[[process]]` | `cmd`、`args` 指定外部程序与参数，`notify_ready` 决定是否等待显式就绪。`[process.limits]` 配置进程限额 |

`vlink-launcher` 可显式使用 `--server` / `--cli` 前缀，`host` 由 Launcher 自动调用。`run`、`validate`、`inspect` 和 `graph` 都接受可重复的 `--env KEY=VALUE` 和 `--overlay FILE`。前者在读取清单前设置变量，外部进程直接继承该值，清单中被覆盖的同名 `env` 项不再展开。

若只有某个外部程序需要特定的工作目录和环境变量，可在对应的 `[[process]]` 下设置。以下假定部署目录包含 `bin/` 和 `conf/`，清单位于 `conf/` 下。

```toml
[[process]]
name = "recorder"
cmd = "${this_dir}/../bin/recorder"
args = ["--config", "${this_dir}/recorder.toml", "--label", "front camera"]
cwd = "${this_dir}/.."
env = { LOG_LEVEL = "info", DATA_DIR = "${this_dir}/../data" }
after = ["group:sensors"]
```

`cmd` 只写程序名或路径，`args` 中每个元素为一个参数，`"front camera"` 会作为单个参数传入。`env` 的值须为字符串。

清单字符串值（包括 `params` 和 `remaps` 的值）支持 `${this_dir}`、`${VAR}` 和 `${VAR:-默认值}`，只展开一次。`${this_dir}` 取声明该字段的文件所在目录，内存清单使用 `base_dir`。变量未设置或为空时使用默认值，启用项引用无默认值的缺失变量会报错。禁用项仍检查结构和枚举值，具名项的 `name` 在合并前展开。默认值不支持嵌套引用，`$${VAR}` 表示字面量 `${VAR}`。`when` 的匹配值按字面比较。

### 16.8.2 调度器参数

| 配置项 | 可选值 | 默认值 | 说明 |
| ------ | ------ | ------ | ---- |
| `mode` | `single` \| `multi` \| `deterministic` | `single` | 单 `MessageLoop` / `MultiLoop` 并行池 / 确定性单轮帧调度 |
| `queue` | `normal` \| `lockfree` \| `priority` | `normal` | `fifo` 是 `normal` 的别名。对应 `MessageLoop::kNormalType` / `kLockfreeType` (`MpmcQueue`) / `kPriorityType` |
| `strategy` | `optimization` \| `pop` \| `block` | `optimization` | 分发队列满时的背压策略。`multi` 的工作线程池有独立队列，分发端设为 `block` 仍可能淘汰工作队列中的可丢弃任务 |
| `threads` | `1..64` | `2` | `mode = "multi"` 时的工作线程数 |
| `os_policy` | `default` \| `fifo` \| `rr` | `default` | 默认继承线程策略，POSIX 可选 `SCHED_FIFO` / `SCHED_RR` |
| `os_priority` | 整数 | `0` | OS 线程优先级，`fifo` / `rr` 下 `0` 取该策略的最低优先级 |
| `cpus` | 非负整数数组 | `[]` | 逻辑 CPU 编号，不可重复，空数组沿用系统亲和性 |
| `pin_workers` | 布尔值 | `false` | 仅用于 `multi`，启用时按 `cpus` 顺序逐线程绑核，编号数须等于 `threads` |
| `tick_ms` | `uint32_t` | `0` | `deterministic` 自动帧周期。设为 `0` 时手动调用 `step()` 或 `co_step()`。托管进程的确定性调度器要求 `tick_ms > 0` |
| `wheel_slots` | `8..4096` | `64` | 时间轮（`WheelTimer`）槽位数（首次注册 `kWheel` 定时器时惰性启动） |
| `wheel_tick_ms` | `1..1000` | `10` | 时间轮刻度分辨率（毫秒） |

### 16.8.3 管控通道

内部节点关闭业务服务发现。管控默认使用 `dds://`，裁剪相应后端时按 `ddsc`、`ddsr`、`zenoh`、`shm2`、`shm`、`intra` 顺序选择可用后端。跨终端管理需要支持跨进程通信的后端。

| 默认路径（接在 `url_prefix` 之后） | 用途 | 覆盖字段 |
| --- | --- | --- |
| `launcher/announce/v1` | 周期通告、实例发现与 PID 解析 | `announce_url` |
| `launcher/status/<实例>/v1` | 查询状态、事件与就绪条件 | `status_url` |
| `launcher/control/<实例>/v1` | 启停、重启与整实例停机 | `control_url` |
| `launcher/notify/<会话>/v1` | 宿主握手、就绪通知与心跳 | `notify_url` |

默认路径中的实例名保留 ASCII 字母、数字、下划线和连字符，其他字节转义为 `.HH`（两位十六进制）。长度限制按转义后的地址计算。

DDS 系列和 Zenoh 在地址中附加 `domain` 和 `qos`，通告使用 `poor`，其余使用 `method`。`shm` 和 `shm2` 附加 `domain`，`intra` 在非零域使用路径前缀 `d<域号>/`。这三种同步传输通过 `control_url` 的独立 `event=stop` 处理整实例停机，避免等待单元或组重启。已有 `event` 值时追加 `.stop`，派生地址也受长度限制。

使用 zenoh-c 时，管控通道默认在回环地址上监听并进行组播发现，无需本机运行 `zenohd`。`allow_ip` 指定本机地址。本机模式或指定 `allow_ip` 时，各管控会话使用系统分配的端口，避免多个会话或子进程争用 `VLINK_ZENOH_LISTEN` 中的固定端口。`peer_ip` 可用逗号分隔多个地址，例如 `192.0.2.1:7448,[::1]:7449`。省略协议和端口时使用 TCP 和 7447，`tcp/192.0.2.1:7447` 这样的完整端点原样传递。zenoh-pico 使用连接地址，不提供相同的本机监听约束。

### 16.8.4 环境变量

加载 TOML 时，命令行显式参数优先于清单字段，未指定的字段依次采用环境变量和内置默认值。直接调用 `set_config()` 时，调度模式、队列、启动与停机超时及代理开关取自 `Config`。插件目录按搜索顺序叠加。

| 环境变量 | 作用 |
| --- | --- |
| `VLINK_LAUNCHER_URL_PREFIX` / `VLINK_LAUNCHER_DOMAIN` | 管控通道 URL 前缀与域 ID（0..255） |
| `VLINK_LAUNCHER_{ANNOUNCE,STATUS,CONTROL,NOTIFY}_URL` | 分别指定 4 条管控通道的完整 URL，最长 120 字节。`shm://` 和 `shm2://` 的地址与 `event` 各限 80 字节 |
| `VLINK_LAUNCHER_NATIVE` / `VLINK_LAUNCHER_ALLOW_IP` / `VLINK_LAUNCHER_PEER_IP` | 本机模式、绑定地址与对端 IP / Zenoh 端点列表 |
| `VLINK_LAUNCHER_SECURITY` / `VLINK_LAUNCHER_KEY` | 管控通道加密开关与自定义密钥。启用安全支持时默认开启加密，`intra://` 除外 |
| `VLINK_LAUNCHER_LOG_URL` | `vlink-launcher_log` 明文发送地址，见 §16.4.4 |
| `VLINK_LAUNCHER_PROXY` / `VLINK_LAUNCHER_USE_IOX` | 内嵌代理与 Iceoryx RouDi 开关 |
| `VLINK_LAUNCHER_PLUGIN_DIR` | 以逗号分隔插件搜索目录，保留目录内的空格。优先级位于 `plugin_dirs` 之后、`VLINK_PLUGIN_DIR` 之前 |
| `VLINK_LAUNCHER_HOST_BIN` | 指定托管宿主程序 `vlink-launcher` 的路径 |
| `VLINK_LAUNCHER_CGROUP_ROOT` | Linux cgroup v2 父目录 |
| `VLINK_LAUNCHER_STOP_TIMEOUT_MS` / `VLINK_LAUNCHER_START_TIMEOUT_MS` | 默认停机与启动超时（ms） |
| `VLINK_LAUNCHER_MODE` / `VLINK_LAUNCHER_QUEUE` | 默认调度模式与队列类型 |

### 16.8.5 进程配额与平台差异

`cpu_quota_pct`、`memory_mb`、`max_pids` 和 `cpus` 在进程启动后应用，生效前已派生的子进程可能不受限。`max_pids` 在 Linux 上计入线程，在 Windows 上只计算进程。检查 `UnitStatus::limit_status` 可确认实际生效的限额，Linux 下还可查看 `cgroup_path`。若同时配置宿主的 `limits.cpus` 和调度器的 `cpus`，线程使用的 CPU 必须在宿主允许的集合内。

| 能力 | Linux（非 Android） | Windows | macOS | Android / QNX |
| ---- | ------------------- | ------- | ----- | --- |
| 进程组 / 子树回收 | `setpgid` + `-pgid` + cgroup v2 `cgroup.kill` | `CREATE_SUSPENDED` + Job Object (`KILL_ON_JOB_CLOSE`) | `setpgid` + `-pgid` | `setpgid` + `-pgid` |
| 进程资源限额（`[*.limits]`） | 原生 **cgroup v2**（`cpu.max` / `memory.max` / `pids.max` / `cpuset.cpus`+`mems`）；无权限时 `cpus` 回退 `sched_setaffinity`，其余告警降级 | 嵌套 Job Object（`JOB_MEMORY` / `ACTIVE_PROCESS` / `AFFINITY` / `CPU_RATE_CONTROL_HARD_CAP`） | 告警降级（不误用虚拟内存限额） | 告警降级 |

Linux 下建议为 Launcher 单独委托 cgroup v2 目录。若父目录中还有其他进程，Launcher 不会迁移它们，未启用的控制器可能无法生效。`limits.cpus` 只能部分生效时，Launcher 会告警并尝试恢复原有 CPU 范围，其他配额仍独立生效。

Linux 下主进程被 `SIGKILL` 终止时，外部进程可能成为孤儿进程。停机时 Launcher 关闭外部进程的标准输入。POSIX 下，外部进程尚未通知停机且期限未到时，Launcher 还会发送 `SIGTERM`，外部进程应处理该信号以执行清理。正常返回非零或因其他信号退出均视为失败。Windows 下外部进程应响应输入管道关闭，超过 `stop_timeout_ms` 后强制回收并报告超时。
