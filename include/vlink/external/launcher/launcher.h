/*
 * Copyright (C) 2026 by Thun Lu. All rights reserved.
 * Author: Thun Lu <thun.lu@zohomail.cn>
 * Repo:   https://github.com/thun-res/vlink
 *  _    __   __      _           __
 * | |  / /  / /     (_) ____    / /__
 * | | / /  / /     / / / __ \  / //_/
 * | |/ /  / /___  / / / / / / / ,<
 * |___/  /_____/ /_/ /_/ /_/ /_/|_|
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/**
 * @file launcher.h
 * @brief Lightweight TOML-driven launcher orchestrator for plugins, hosted modules, and processes.
 *
 * @details
 * @c vlink::Launcher loads a declarative TOML manifest (or programmatic @c Launcher::Config),
 * validates dependency DAGs, starts units in deterministic topological order, monitors child
 * processes with systemd-style watchdog heartbeats, exponential restart backoff, and OS resource
 * quotas, and shuts down every unit in strict reverse topological order.
 *
 * @par Architecture Diagram
 * @code
 *  +-------------------------------------------------------------------+
 *  |                         vlink::Launcher                           |
 *  |  TOML Config  -->  DAG Validator  -->  Topological Orchestrator   |
 *  |        +---------------------+-----------------------+            |
 *  |        |                     |                       |            |
 *  |        v                     v                       v            |
 *  |  In-Process Plugins   Managed Group Host     External [[process]] |
 *  |  (LauncherScheduler)  (vlink-launcher host)  (vlink::Process)     |
 *  |                              |                       |            |
 *  |                              +-----------+-----------+            |
 *  |                                          v                        |
 *  |                  VLink Native RPC (No Discovery)  |  cgroup v2 / Win Job |
 *  +-------------------------------------------------------------------+
 * @endcode
 *
 * @par Unit Lifecycle States
 * | State        | Value | Description                                                    |
 * | ------------ | ----- | -------------------------------------------------------------- |
 * | @c kPending  |   0   | Registered in manifest but not yet started                     |
 * | @c kStarting |   1   | Spawning or waiting for module/process ready handshake         |
 * | @c kRunning  |   2   | Active and healthy                                             |
 * | @c kStopping |   3   | Graceful shutdown in progress                                  |
 * | @c kStopped  |   4   | Stopped cleanly                                                |
 * | @c kFailed   |   5   | Startup failure, abnormal exit, or watchdog timeout exhaustion |
 * | @c kStandby  |   6   | Selected but waiting for an explicit start command             |
 *
 * @par Example
 * @code
 * vlink::Launcher launcher;
 * std::string err;
 * if (launcher.load_file("launch.toml", &err) && launcher.start({}, &err)) {
 *   const int rc = launcher.wait();
 *   return rc;
 * }
 * @endcode
 *
 * @see module.h, component.h, scheduler.h, ../launcher_server.h
 */

#pragma once

#undef VLINK_LAUNCHER_SERVER_EXPORT
#ifdef VLINK_LAUNCHER_SERVER_LIBRARY_STATIC
#define VLINK_LAUNCHER_SERVER_EXPORT
#elif defined(_WIN32) || defined(__CYGWIN__)
#ifdef VLINK_LAUNCHER_SERVER_LIBRARY
#define VLINK_LAUNCHER_SERVER_EXPORT __declspec(dllexport)
#else
#define VLINK_LAUNCHER_SERVER_EXPORT __declspec(dllimport)
#endif
#else
#define VLINK_LAUNCHER_SERVER_EXPORT __attribute__((visibility("default")))
#endif

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "../../base/functional.h"
#include "../../base/macros.h"
#include "./scheduler.h"

namespace vlink {

/**
 * @class Launcher
 * @brief Declarative orchestrator managing plugins, hosted modules, functional groups, and processes.
 */
class VLINK_LAUNCHER_SERVER_EXPORT Launcher final {
 public:
  /**
   * @enum UnitMode
   * @brief Execution placement for a @c ModuleSpec.
   */
  enum class UnitMode : uint8_t {
    kPlugin = 0,   ///< Load and execute inside the launcher's own address space.
    kProcess = 1,  ///< Load and execute inside a managed @c vlink-launcher @c host child process.
  };

  /**
   * @enum RestartPolicy
   * @brief Automatic restart behaviour for managed child processes.
   */
  enum class RestartPolicy : uint8_t {
    kNo = 0,         ///< Do not restart after exit.
    kOnFailure = 1,  ///< Restart only on non-zero exit code, signal termination, or watchdog expiry.
    kAlways = 2,     ///< Always restart unless shutdown was requested.
  };

  /**
   * @enum UnitState
   * @brief Observed lifecycle state of a managed unit.
   */
  enum class UnitState : uint8_t {
    kPending = 0,   ///< Registered but not yet started.
    kStarting = 1,  ///< Starting or awaiting module/process initialization handshake.
    kRunning = 2,   ///< Running normally.
    kStopping = 3,  ///< Shutting down.
    kStopped = 4,   ///< Stopped cleanly.
    kFailed = 5,    ///< The unit failed during startup, execution or shutdown.
    kStandby = 6,   ///< Selected for on-demand startup, waiting for a start command.
  };

  /**
   * @struct ResourceLimit
   * @brief Optional per-process resource quota applied via Linux cgroup v2 or OS-native mechanisms.
   */
  struct ResourceLimit final {
    uint32_t cpu_quota_pct{0U};  ///< CPU quota percentage (100 = 1 core, 200 = 2 cores; @c 0 = unlimited).
    uint64_t memory_mb{0U};      ///< Memory ceiling in MiB (@c 0 = unlimited).
    uint32_t max_pids{0U};       ///< Maximum processes/threads (@c 0 = unlimited).
    std::vector<uint32_t> cpus;  ///< Allowed CPU IDs for the process (empty sets no affinity limit).

    /**
     * @brief Reports whether any process resource constraint is configured.
     *
     * @return @c true when at least one constraint is configured.
     */
    [[nodiscard]] VLINK_LAUNCHER_SERVER_EXPORT bool enabled() const noexcept;
  };

  /**
   * @struct ProcessPolicy
   * @brief Shared lifecycle timeout, restart, and resource quota parameters for process-backed units.
   */
  struct ProcessPolicy final {
    RestartPolicy restart{RestartPolicy::kNo};  ///< Restart policy on exit or watchdog expiry.
    uint32_t restart_delay_ms{500U};            ///< Base backoff delay before restart (ms).
    uint32_t max_restarts{5U};                  ///< Maximum restart attempts; @c 0 means unlimited.
    uint32_t stop_timeout_ms{0U};               ///< Graceful stop timeout; @c 0 inherits global default.
    uint32_t start_timeout_ms{0U};              ///< Startup ready handshake timeout; @c 0 inherits default.
    uint32_t watchdog_ms{0U};                   ///< Watchdog heartbeat timeout; @c 0 disables watchdog.
    ResourceLimit limits;                       ///< Optional per-process resource limits (Linux cgroup v2 / Win Job).
  };

  /**
   * @struct SchedulerOverride
   * @brief Optional per-module or per-group scheduler overrides; unset fields inherit from base @c Config.
   */
  struct SchedulerOverride final {
    bool dedicated{true};                                      ///< Allocate a private @c LauncherScheduler in plugin.
    std::optional<LauncherScheduler::Mode> mode;               ///< Optional execution mode override.
    std::optional<LauncherScheduler::QueueType> queue;         ///< Optional queue backend override.
    std::optional<LauncherScheduler::QueueStrategy> strategy;  ///< Optional back-pressure strategy override.
    std::optional<uint32_t> threads;                           ///< Optional worker thread count override.
    std::optional<LauncherScheduler::OsPolicy> os_policy;      ///< Optional OS thread scheduling policy override.
    std::optional<int> os_priority;                            ///< Optional OS thread priority override.
    std::optional<std::vector<uint32_t>> cpus;                 ///< Ordered CPU IDs (empty clears inherited affinity).
    std::optional<bool> pin_workers;                           ///< Pin each multi-mode worker to its CPU by index.
    std::optional<uint32_t> tick_ms;                           ///< Optional deterministic auto-tick period override.
    std::optional<uint32_t> wheel_slots;                       ///< Optional timing wheel bucket count override.
    std::optional<uint32_t> wheel_tick_ms;                     ///< Optional timing wheel resolution override (ms).
  };

  /**
   * @struct GroupSpec
   * @brief Functional group whose process-mode modules may share a host (@c [[group]]).
   */
  struct GroupSpec final {
    std::string name;                            ///< Unique group name.
    bool enabled{true};                          ///< When @c false, disables all units belonging to this group.
    bool autostart{true};                        ///< When @c false, selected members wait for an explicit start.
    bool required{false};                        ///< TOML default for member required flags.
    bool colocate{false};                        ///< Run process-mode modules together in one host.
    uint32_t delay_ms{0U};                       ///< TOML default for member startup delays (ms).
    std::vector<std::string> depends_on;         ///< Hard deps (units or groups; systemd @c Requires + @c After).
    std::vector<std::string> after;              ///< Soft ordering dependencies (units or groups; systemd @c After).
    std::optional<SchedulerOverride> scheduler;  ///< Shared scheduler override for process group.
    ProcessPolicy policy;                        ///< Shared host policy and TOML defaults for members.
  };

  /**
   * @struct ModuleSpec
   * @brief Declarative specification of one @c [[module]] entry.
   */
  struct ModuleSpec final {
    std::string name;                                 ///< Unique unit name.
    std::string lib;                                  ///< Shared library stem or path.
    std::string class_name;                           ///< Exported module class; empty for single-class.
    UnitMode mode{UnitMode::kPlugin};                 ///< Plugin vs managed process mode.
    std::string process_name;                         ///< Optional Linux/Android host @c comm (up to 15 bytes).
    std::string group;                                ///< Optional functional / process group name.
    bool enabled{true};                               ///< Whether this unit participates in launch.
    bool required{false};                             ///< Fatal failure triggers launcher shutdown.
    uint16_t priority{MessageLoop::kNormalPriority};  ///< Task / deterministic ordering priority.
    uint32_t period_ms{0U};                           ///< Periodic @c on_tick() interval in ms.
    uint32_t delay_ms{0U};                            ///< Startup delay after dependencies are ready.
    std::vector<std::string> depends_on;              ///< Hard upstream units or groups (@c Requires + @c After).
    std::vector<std::string> after;                   ///< Soft ordering upstream units or groups (@c After only).
    ProcessPolicy policy;                             ///< Process restart & timeout settings.
    std::string scheduler_group;                 ///< Named in-process scheduler, mutually exclusive with @c scheduler.
    std::optional<SchedulerOverride> scheduler;  ///< Optional local scheduler settings.
    std::string params_json{"{}"};               ///< Module parameters serialized as JSON object.
    std::unordered_map<std::string, std::string> remaps;  ///< Explicit URL remap rules.
  };

  /**
   * @struct ProcessSpec
   * @brief Declarative specification of one raw external @c [[process]] entry.
   */
  struct ProcessSpec final {
    std::string name;                                  ///< Unique unit name.
    std::string cmd;                                   ///< Executable path or command name.
    std::vector<std::string> args;                     ///< Command-line arguments.
    std::string cwd;                                   ///< Optional working directory.
    std::string group;                                 ///< Optional functional group name.
    std::unordered_map<std::string, std::string> env;  ///< Extra environment overrides (parent env inherited).
    bool enabled{true};                                ///< Whether this unit participates in launch.
    bool required{false};                              ///< Fatal failure triggers launcher shutdown.
    bool notify_ready{false};                          ///< Wait for @c LauncherNotify::ready() before downstream.
    uint32_t delay_ms{0U};                             ///< Startup delay after dependencies are ready (ms).
    std::vector<std::string> depends_on;               ///< Hard upstream units or groups (@c Requires + @c After).
    std::vector<std::string> after;                    ///< Soft ordering upstream units or groups (@c After only).
    ProcessPolicy policy;                              ///< Process restart & timeout settings.
  };

  /**
   * @struct TransportConfig
   * @brief Internal VLink transport settings for Launcher control, status, announce, and notify channels.
   *
   * @details
   * All internal Launcher channels disable VLink discovery (@c set_discovery_enabled(false)) so they never pollute
   * business topic listings.  @c url_prefix selects the VLink transport scheme and optional topic prefix (e.g.
   * @c "dds://", @c "shm://", @c "shm2://", @c "zenoh://", @c "shm://robot1/").  Empty @c url_prefix resolves from
   * @c VLINK_LAUNCHER_URL_PREFIX or defaults to the highest-priority compiled transport (@c "dds://" -> @c "ddsc://"
   * -> @c "ddsr://" -> @c "zenoh://" -> @c "shm2://" -> @c "shm://" -> @c "intra://").  QoS query parameters are only
   * attached on transports that support them (@c dds/@c ddsc/@c ddsr/@c zenoh).  Optional @c announce_url /
   * @c status_url / @c control_url / @c notify_url override individual channels with full explicit VLink URLs (empty
   * by default). On @c intra, @c shm and @c shm2, instance stop uses a separate event on @c control_url
   * (@c stop or the configured event followed by @c .stop).
   */
  struct TransportConfig final {
    VLINK_LAUNCHER_SERVER_EXPORT TransportConfig();

    std::string url_prefix;    ///< VLink URL prefix (e.g. @c "dds://", @c "shm://", @c "shm2://", @c "shm://robot1/").
    std::string announce_url;  ///< Optional full URL override for announce channel (empty = default from prefix).
    std::string status_url;    ///< Optional full URL override for status RPC channel (empty = default from prefix).
    std::string control_url;   ///< Optional full URL override for control RPC channel (empty = default from prefix).
    std::string notify_url;    ///< Optional full URL override for host/watchdog notify RPC (empty = default).
    int domain_id{0};          ///< Transport domain ID (@c 0..255).
    bool native_mode{true};    ///< Bind internal channels to local loopback by default (@c false allows LAN control).
    bool security{true};       ///< Enable VLink AEAD encryption on internal channels (default @c true).
    std::string security_key;  ///< Required for encrypted remote mode and non-loopback network addresses.
    std::string allow_ip;      ///< Optional explicit bind IP (overrides @c native_mode loopback IP).
    std::string peer_ip;       ///< Peer IP or comma-separated Zenoh endpoints (default TCP port 7447).
  };

  /**
   * @struct ProxyConfig
   * @brief Embedded @c ProxyServer configuration (enabled by default when @c VLINK_ENABLE_PROXY is built).
   *
   * @details
   * Allows a single @c vlink-launcher instance to host both Iceoryx RouDi (@c use_iox = true for @c shm:// topics)
   * and the VLink proxy backend for @c vlink-viewer / @c vlink-webviz / @c vlink-monitor.  Started before units
   * launch and stopped after all units shut down.  Automatically disabled inside managed host worker subprocesses.
   */
  struct ProxyConfig final {
    /**
     * @struct BridgeConfig
     * @brief Optional Controller bridge parameters connecting the embedded @c ProxyServer to a remote proxy domain.
     */
    struct BridgeConfig final {
      int domain_id{0};          ///< Remote proxy DDS domain ID (@c 0..255).
      std::string dds_impl;      ///< Remote DDS implementation (@c "dds", @c "ddsc", @c "ddsr"; empty inherits proxy).
      std::string security_key;  ///< Remote proxy security key (empty = default slot).
      bool native_mode{false};   ///< Loopback-only DDS binding for bridge client.
      bool reliable{false};      ///< Use reliable DDS QoS for bridged data transport.
      bool enable_tcp{false};    ///< Use TCP transport for bridged data transport.
      bool match_version{true};  ///< Reject remote proxy with mismatched @c VLINK_VERSION.
      std::string allow_ip;      ///< Local bind IP for bridge DDS sockets.
      std::string peer_ip;       ///< Remote unicast discovery IP for bridge DDS sockets.
      int buf_size{0};           ///< Bridge DDS socket buffer size in bytes (@c 0 = default).
      int mtu_size{0};           ///< Bridge DDS fragment MTU in bytes (@c 0 = default).
    };

    bool enabled{true};                      ///< Enable embedded @c ProxyServer (default @c true; needs ENABLE_PROXY).
    bool async{false};                       ///< Forward proxy data asynchronously on @c ProxyForwardLoop.
    bool reliable{false};                    ///< Use reliable DDS QoS for proxy data channels.
    bool enable_tcp{false};                  ///< Use TCP transport for proxy DDS data channels.
    bool direct{false};                      ///< Use direct local SHM channels for proxy data.
    bool native_mode{false};                 ///< Loopback-only DDS binding for proxy (@c false allows LAN Viewer).
    int domain_id{0};                        ///< Proxy DDS domain ID (@c 0..255).
    uint32_t buf_size{0U};                   ///< Proxy DDS socket buffer size in bytes (@c 0 = built-in default).
    uint32_t mtu_size{0U};                   ///< Proxy DDS fragment MTU in bytes (@c 0 = built-in default).
    double max_packet_size{4.0};             ///< Maximum relayed payload in MiB (@c 0 disables limit).
    std::string security_key;                ///< Proxy security key (empty = default slot).
    std::string allow_ip;                    ///< Proxy bind IP (empty = any interface).
    std::string peer_ip;                     ///< Proxy unicast peer IP (empty = multicast).
    std::string dds_impl;                    ///< Proxy DDS backend (@c "dds", @c "ddsc", @c "ddsr"; empty = auto).
    bool use_iox{false};                     ///< Start embedded Iceoryx RouDi before launching units.
    bool iox_monitoring{true};               ///< Enable Iceoryx introspection.
    int iox_strategy{3};                     ///< Iceoryx memory strategy (@c 1 mini, @c 2 low, @c 3 middle, @c 4 high).
    std::string iox_config;                  ///< Optional custom Iceoryx RouDi TOML path (supports @c ${this_dir}).
    uint16_t runnable_version_major{1U};     ///< Required major ABI version for proxy runnable plugins.
    uint16_t runnable_version_minor{0U};     ///< Required minor ABI version for proxy runnable plugins.
    std::string runnable_prefix;             ///< Library filename prefix for proxy runnable plugin discovery.
    std::vector<std::string> runnable_list;  ///< Ordered @c RunablePluginInterface plugins loaded by embedded proxy.
    std::optional<BridgeConfig> bridge;      ///< Optional Controller bridge to a remote proxy domain.
    std::string bridge_filter{"shm://,shm2://,intra://"};  ///< Space/comma URL filters for bridging (empty = all).
    bool bridge_subscribe{false};                          ///< Forward local publishers to matching remote subscribers.
    bool callback_mode{false};  ///< Replace internal proxy channels with in-process callback mode.
  };

  /**
   * @struct Config
   * @brief Complete launch manifest parsed from TOML or built programmatically.
   */
  struct Config final {
    std::string name{"vlink-launcher"};    ///< Launcher instance name.
    std::vector<std::string> plugin_dirs;  ///< Extra directories prepended to plugin search paths.
    std::string host_bin;                  ///< Optional explicit host binary path (programmatic override).
    uint32_t stop_timeout_ms{3000U};       ///< Default graceful shutdown timeout (ms).
    uint32_t start_timeout_ms{10000U};     ///< Default startup budget (ms). Zero leaves no time for readiness.
    std::string log_center_url;            ///< Receive @c vlink-launcher_log records here.  Empty disables collection.
    TransportConfig transport;             ///< Internal VLink transport configuration (default @c dds or fallback).
    ProxyConfig proxy;                     ///< Embedded @c ProxyServer / Iceoryx RouDi configuration.
    LauncherScheduler::Config scheduler;   ///< Default in-process scheduler configuration.
    std::vector<LauncherScheduler::Config> scheduler_groups;  ///< Named shared schedulers, instantiated per process.
    std::vector<GroupSpec> groups;                            ///< Declared functional / process groups.
    std::map<std::string, std::string> start_groups;          ///< Peer instance names mapped to groups to start.
    std::vector<ModuleSpec> modules;                          ///< Declared module units.
    std::vector<ProcessSpec> processes;                       ///< Declared external process units.
  };

  /**
   * @struct UnitStatus
   * @brief Runtime status snapshot of one managed unit.
   */
  struct UnitStatus final {
    std::string name;                      ///< Unit name.
    std::string group;                     ///< Group name (if any).
    bool is_module{true};                  ///< @c true for @c [[module]], @c false for @c [[process]].
    UnitMode mode{UnitMode::kPlugin};      ///< Effective execution mode.
    UnitState state{UnitState::kPending};  ///< Current lifecycle state.
    int64_t pid{-1};                       ///< Child OS PID when process-backed and running, else @c -1.
    int exit_code{0};                      ///< Last recorded exit code.
    uint32_t restart_count{0U};            ///< Number of restarts performed so far.
    std::string status_text;               ///< Latest status text reported via @c LauncherNotify / @c LauncherContext.
    std::string last_error;                ///< Diagnostic message for the most recent failure.
    std::string limit_status;              ///< Summary of applied OS/cgroup resource limits (empty if none).
    std::string cgroup_path;               ///< Active Linux cgroup v2 directory path (Linux only, else empty).
    bool required{false};                  ///< Whether failure triggers launcher-wide shutdown.
    bool ready{false};                     ///< Whether the unit is running, including any required handshake.
    bool notify_ready{false};              ///< Whether the process or module host uses a ready handshake.
    uint64_t ready_age_ms{0U};             ///< Continuous time in the current ready state.
    bool manually_stopped{false};          ///< Whether stopped explicitly by operator control (suppresses restart).
    uint32_t watchdog_ms{0U};              ///< Effective watchdog timeout in ms (@c 0 when disabled).
    uint32_t max_restarts{0U};             ///< Configured restart limit (@c 0 = unlimited).
    int64_t heartbeat_age_ms{-1};          ///< Milliseconds since last heartbeat, or @c -1 if unavailable.
    int64_t next_restart_ms{-1};           ///< Remaining backoff countdown in ms when restarting, else @c -1.
    std::string host_key;                  ///< Execution container key (e.g. @c "<in-process>", @c "group:foo").
    std::shared_ptr<const std::vector<std::string>> host_members;  ///< Shared process members, including this unit.

    /**
     * @brief Counts other modules sharing this process host.
     */
    [[nodiscard]] VLINK_LAUNCHER_SERVER_EXPORT size_t colocated_count() const noexcept;

    /**
     * @brief Returns the names of other modules on this host in declaration order.
     */
    [[nodiscard]] VLINK_LAUNCHER_SERVER_EXPORT std::vector<std::string> colocated_units() const;
  };

  /**
   * @struct LifecycleEvent
   * @brief Bounded diagnostic record of a unit or group lifecycle transition.
   */
  struct LifecycleEvent final {
    uint64_t seq{0U};           ///< Monotonic event sequence number within the launcher run.
    uint64_t timestamp_ns{0U};  ///< Wall-clock UTC timestamp in nanoseconds.
    std::string unit;           ///< Unit name (or empty for launcher-wide events).
    std::string group;          ///< Group name (if any).
    std::string event;          ///< Event kind (e.g. @c "ready", @c "stopped", @c "restart_scheduled", @c "failed").
    std::string detail;         ///< Human-readable diagnostic detail.
  };

  /**
   * @struct SchedulerDiag
   * @brief One in-process scheduler and its assigned plugin modules.
   */
  struct SchedulerDiag final {
    LauncherScheduler::Config config;    ///< Effective scheduler configuration.
    LauncherScheduler::Stats stats;      ///< Runtime sample taken at query time.
    std::vector<uint32_t> unit_indices;  ///< Indices into InstanceInfo::units or status() for the same launch.
  };

  /**
   * @struct DagTaskDiag
   * @brief Lightweight per-task execution latency and frame-budget snapshot from deterministic/DAG schedulers.
   */
  struct DagTaskDiag final {
    std::string scheduler;         ///< Scheduler display name, which need not be unique.
    uint32_t scheduler_index{0U};  ///< Zero-based index into @c InstanceInfo::schedulers in this snapshot.
    uint32_t budget_ms{0U};        ///< Configured frame budget (@c tick_ms; @c 0 when manual step / unconstrained).
    std::string name;              ///< DAG task name.
    uint64_t runs{0U};             ///< Successful execution count.
    uint64_t failures{0U};         ///< Failed execution count.
    uint64_t last_us{0U};          ///< Most recent execution duration in microseconds.
    uint64_t max_us{0U};           ///< Maximum observed execution duration in microseconds.
    bool enabled{true};            ///< Whether the task is currently enabled.
    uint32_t sample_count{0U};     ///< Executions in the requested performance window.
    uint64_t p50_us{0U};           ///< Median duration in microseconds.
    uint64_t p95_us{0U};           ///< 95th percentile duration in microseconds.
    uint64_t p99_us{0U};           ///< 99th percentile duration in microseconds.
    double rate_hz{0.0};           ///< Observed execution rate in Hz.
  };

  /**
   * @struct ProcessDiag
   * @brief Snapshot of one live process. Negative measurements indicate unavailable data.
   */
  struct ProcessDiag final {
    int64_t pid{-1};                  ///< OS process identifier.
    double cpu_percent{-1.0};         ///< CPU usage since the last sample. One busy core is 100 percent.
    int64_t rss_bytes{-1};            ///< Resident memory or working set, in bytes.
    int32_t threads{-1};              ///< Number of threads.
    int64_t uptime_ms{-1};            ///< Time since process creation.
    uint64_t memory_limit_bytes{0U};  ///< Configured memory limit, zero if unspecified.
    uint32_t cpu_quota_pct{0U};       ///< Configured CPU quota, zero if unspecified.
  };

  /**
   * @struct DeploymentCheckItem
   * @brief Single deployment pre-flight check entry produced by @c Launcher::validate_deployment().
   */
  struct DeploymentCheckItem final {
    std::string unit;           ///< Unit name, @c "<host>" for the loader or @c "<proxy>" for the embedded proxy.
    std::string kind;           ///< Check kind (@c "host", @c "plugin", @c "command", @c "cwd", @c "proxy").
    std::string target;         ///< Configured target name/path (e.g. library name, command, directory).
    bool ok{false};             ///< @c true when the resource was resolved and verified on this host.
    std::string resolved_path;  ///< Resolved filesystem path when found.
    std::string detail;         ///< Diagnostic note or failure reason.
  };

  /**
   * @struct InstanceInfo
   * @brief Live runtime snapshot of a running @c Launcher server discovered over VLink.
   */
  struct InstanceInfo final {
    std::string name;                       ///< Launcher instance name.
    int32_t pid{0};                         ///< Process ID of the running launcher server.
    uint64_t start_time{0U};                ///< OS process start-time token.
    std::string hostname;                   ///< Hostname reported by the launcher server.
    std::string config_path;                ///< Source TOML manifest path (empty when configured programmatically).
    bool running{false};                    ///< Whether the instance reported itself as running.
    bool proxy_enabled{false};              ///< Whether the embedded @c ProxyServer is active.
    bool proxy_use_iox{false};              ///< Whether embedded Iceoryx RouDi is active.
    std::string phase;                      ///< Lifecycle phase (@c "starting", @c "running", or @c "stopping").
    uint64_t uptime_ms{0U};                 ///< Elapsed server uptime in milliseconds.
    uint32_t unit_count{0U};                ///< Total managed unit count (available even in @c list_instances()).
    uint32_t running_count{0U};             ///< Currently running unit count.
    uint32_t failed_count{0U};              ///< Currently failed unit count.
    std::vector<UnitStatus> units;          ///< Latest published unit status table.
    uint32_t pending_hosts{0U};             ///< Active hosts awaiting a recent scheduler snapshot.
    uint64_t oldest_event_seq{0U};          ///< First retained sequence number, or zero for an empty event log.
    std::vector<ProcessDiag> processes;     ///< Optional process samples, including the parent launcher.
    std::vector<LifecycleEvent> events;     ///< Bounded recent lifecycle event history.
    std::vector<DagTaskDiag> dag_tasks;     ///< Optional DAG task latency & budget snapshots (empty when unused).
    std::vector<SchedulerDiag> schedulers;  ///< Local and optionally managed host scheduler diagnostics.
  };

  /**
   * @struct RoutineDiag
   * @brief A named routine and its owning scheduler in the same snapshot.
   */
  struct RoutineDiag final {
    uint32_t scheduler_index{0U};           ///< Index into @c InstanceInfo::schedulers.
    LauncherScheduler::RoutineStats stats;  ///< Routine state and timing.
  };

  /**
   * @brief Primary sample counts for a running message-driven component since its last start.
   */
  struct ComponentDiag final {
    uint32_t unit_index{0U};  ///< Index into @c InstanceInfo::units in the same snapshot.
    uint64_t processed{0U};   ///< Completed on_proc calls.
    uint64_t dropped{0U};     ///< Pending samples overwritten, evicted or discarded.
  };

  /**
   * @struct StatusSnapshot
   * @brief Status and optional coroutine diagnostics from one query.
   * @details Local schedulers and managed hosts share a limit of 1024 named routines.
   *          At the limit, additional routines may be missing from the snapshot.
   */
  struct StatusSnapshot final {
    InstanceInfo info;                  ///< Instance and scheduler state.
    std::vector<RoutineDiag> routines;  ///< Live named routines when DAG diagnostics were requested.
  };

  /**
   * @enum ControlOp
   * @brief Cross-process runtime control operation dispatched to a live @c Launcher server.
   */
  enum class ControlOp : uint8_t {
    kStartUnit = 0,     ///< Start a stopped unit.
    kStopUnit = 1,      ///< Stop a running unit (suppressing automatic restarts).
    kRestartUnit = 2,   ///< Restart a unit in-place.
    kStartGroup = 3,    ///< Start all stopped units in a group.
    kStopGroup = 4,     ///< Stop all running units in a group.
    kRestartGroup = 5,  ///< Restart a group.
    kStopInstance = 6,  ///< Gracefully shut down the launcher server instance.
  };

  /**
   * @struct ControlResult
   * @brief Structured response returned by @c Launcher::control_instance().
   */
  struct ControlResult final {
    bool ok{false};                           ///< @c true when the operation succeeded.
    std::string request_id;                   ///< Correlates with @c events(). Empty before dispatch.
    std::string code;                         ///< Machine-readable status code (e.g. @c "OK", @c "COLOCATED_UNIT").
    std::string message;                      ///< Human-readable result or error summary.
    std::string hint;                         ///< Optional actionable operator hint on refusal.
    bool dry_run{false};                      ///< True for non-mutating control previews.
    std::vector<std::string> stop_order;      ///< Stop targets in execution order for a preview.
    std::vector<std::string> start_order;     ///< Start targets in execution order for a preview.
    std::vector<std::string> affected_units;  ///< Affected or blocking unit names (if applicable).
  };

  /**
   * @struct ReadyResult
   * @brief Outcome of @c Launcher::wait_instance_ready().
   */
  struct ReadyResult final {
    bool ready{false};      ///< All requested units are ready.
    bool timed_out{false};  ///< The wait budget expired before readiness.
    std::string detail;     ///< Readiness summary or reason for failure.
  };

  /**
   * @struct Filter
   * @brief Optional unit selection and mode override filter applied at launch time.
   */
  struct Filter final {
    std::vector<std::string> only;    ///< Start only these units plus their transitive @c depends_on.
    std::vector<std::string> skip;    ///< Skip these units and any downstream unit depending on them.
    std::vector<std::string> groups;  ///< Start only units belonging to these groups plus dependencies.
    std::optional<UnitMode> mode;     ///< Optional global deployment mode override for all @c [[module]].
  };

  /**
   * @brief Constructs an empty launcher with default configuration.
   */
  Launcher();

  /**
   * @brief Destroys the launcher, stopping any running units cleanly.
   */
  ~Launcher();

  /**
   * @brief Loads the composed TOML manifest, resolving includes and overlays relative to each declaring file.
   *
   * @param path       Path to the TOML manifest file.
   * @param error_msg  Optional output receiving a parse or validation error.
   * @param overlays   Additional overlay files, applied in order relative to the working directory.
   * @return @c true on success.
   */
  [[nodiscard]] bool load_file(std::string_view path, std::string* error_msg = nullptr,
                               const std::vector<std::string>& overlays = {});

  /**
   * @brief Parses and loads a TOML manifest from an in-memory string.
   *
   * @param toml_content  TOML document text.
   * @param base_dir      Base directory for manifest paths and @c ${this_dir} (empty uses cwd).
   * @param error_msg     Optional output receiving a parse or validation error.
   * @param overlays      Additional overlay files, applied in order relative to the working directory.
   * @return @c true on success.
   */
  [[nodiscard]] bool load_toml(std::string_view toml_content, std::string_view base_dir = {},
                               std::string* error_msg = nullptr, const std::vector<std::string>& overlays = {});

  /**
   * @brief Replaces the active configuration programmatically.
   *
   * @details
   * Member settings are used as supplied.  TOML loading resolves group defaults before installation.
   * Co-located modules still share the host's restart policy and resource limits.
   *
   * @param config     Configuration to validate and install.
   * @param error_msg  Optional output receiving a validation error.
   * @return @c true when valid and installed (must be stopped).
   */
  [[nodiscard]] bool set_config(const Config& config, std::string* error_msg = nullptr);

  /**
   * @brief Replaces the active configuration by move, avoiding deep copies.
   *
   * @param config     Configuration to validate and install.
   * @param error_msg  Optional output receiving a validation error.
   * @return @c true when valid and installed (must be stopped).
   */
  [[nodiscard]] bool set_config(Config&& config, std::string* error_msg = nullptr);

  /**
   * @brief Returns the currently loaded configuration.
   *
   * @return Borrowed reference valid until the next configuration change. Use @c config_snapshot() if another
   *         thread can replace the configuration.
   */
  [[nodiscard]] const Config& config() const noexcept;

  /**
   * @brief Copies the loaded configuration under the state lock.
   *
   * @return An independent snapshot of the active @c Config.
   */
  [[nodiscard]] Config config_snapshot() const;

  /**
   * @brief Validates the loaded configuration and optional selection filter.
   *
   * @param filter     Optional selection filter.
   * @param error_msg  Optional output receiving a diagnostic message on failure.
   * @return @c true when valid.
   */
  [[nodiscard]] bool validate(const Filter& filter = {}, std::string* error_msg = nullptr) const;

  /**
   * @brief Validates manifest deployment readiness on this host using runtime path resolution rules.
   *
   * @details
   * Checks build support for the requested embedded RouDi and verifies that each active unit's host, plugin
   * (and exported module class), external executable command, and working directory resolve on this machine.
   *
   * @param filter     Optional selection filter restricting the checked active units.
   * @param out_items  Receives per-resource check results with resolved paths or failure diagnostics.
   * @param error_msg  Optional output receiving a summary error message when any check fails.
   * @return @c true when both manifest validation and all deployment checks succeed.
   */
  [[nodiscard]] bool validate_deployment(const Filter& filter, std::vector<DeploymentCheckItem>& out_items,
                                         std::string* error_msg = nullptr) const;

  /**
   * @brief Starts the configured peer groups, then starts local automatic units in topological order.
   *
   * @param filter     Optional selection filter.
   * @param error_msg  Optional output receiving a diagnostic message on failure.
   * @return @c true if peer groups are ready and all selected local automatic units started cleanly.
   */
  [[nodiscard]] bool start(const Filter& filter = {}, std::string* error_msg = nullptr);

  /**
   * @brief Stops local units in reverse topological order. Peer groups keep running.
   */
  void stop();

  /**
   * @brief Requests asynchronous shutdown (safe to call from any thread).
   */
  void request_stop() noexcept;

  /**
   * @brief Blocks until @c request_stop() / @c stop() is called or a @c required unit fails.
   *
   * @return @c 0 on clean shutdown, non-zero on a required unit failure, including during shutdown.
   */
  [[nodiscard]] int wait();

  /**
   * @brief Starts and supervises units as a signal-managed launcher server until shutdown.
   *
   * @details
   * Registers termination signals (POSIX @c SIGINT/@c SIGTERM and Windows console signals),
   * optionally exposes VLink native announce/status/control RPC endpoints (discovery disabled)
   * for @c list_instances(), @c query_instance(), @c control_instance(), and @c stop_instance(),
   * starts embedded @c ProxyServer if enabled, blocks in @c wait(), and shuts down cleanly on exit.
   *
   * @param filter          Optional unit selection and mode override filter.
   * @param register_state  Whether to expose VLink RPC control/status/announce endpoints.
   * @param error_msg       Optional output receiving a startup error message on failure.
   * @return @c 0 on clean shutdown, non-zero on startup or required-unit failure.
   *
   * @note At most one @c serve() call may be active per OS process; concurrent calls return @c 1.
   */
  [[nodiscard]] int serve(const Filter& filter = {}, bool register_state = true, std::string* error_msg = nullptr);

  /**
   * @brief Executes one frame on a shared in-process scheduler.
   *
   * @param scheduler_group Name from @c [[scheduler_group]], or empty for the default scheduler.
   *
   * @return @c true when the pass succeeded.
   *
   * @note Thread-safe against concurrent @c stop(); drives shared in-process plugin DAG tasks only.
   */
  [[nodiscard]] bool step(std::string_view scheduler_group = {});

  /**
   * @brief Reports whether the launcher is currently active.
   *
   * @return @c true while running.
   */
  [[nodiscard]] bool is_running() const noexcept;

  /**
   * @brief Starts a single stopped unit by name.
   *
   * @param name       Unit name.
   * @param error_msg  Optional output receiving an error message on failure.
   * @return @c true on success.
   */
  [[nodiscard]] bool start_unit(std::string_view name, std::string* error_msg = nullptr);

  /**
   * @brief Stops a single running unit by name.
   *
   * @param name       Unit name.
   * @param error_msg  Optional output receiving an error message on failure.
   * @return @c true on success.
   */
  [[nodiscard]] bool stop_unit(std::string_view name, std::string* error_msg = nullptr);

  /**
   * @brief Restarts a single unit by stopping and starting it again.
   *
   * @param name       Unit name.
   * @param error_msg  Optional output receiving an error message on failure.
   * @return @c true on success.
   */
  [[nodiscard]] bool restart_unit(std::string_view name, std::string* error_msg = nullptr);

  /**
   * @brief Starts stopped members in topological order. A partially running host requires restart_group().
   *
   * @param group      Group name.
   * @param error_msg  Optional output receiving an error message if the group does not exist or fails to start.
   * @return @c true on success.
   */
  [[nodiscard]] bool start_group(std::string_view group, std::string* error_msg = nullptr);

  /**
   * @brief Stops all running units belonging to a functional / process group in reverse topological order.
   *
   * @param group      Group name.
   * @param error_msg  Optional output receiving an error message if the group does not exist or fails to stop.
   * @return @c true on success.
   */
  [[nodiscard]] bool stop_group(std::string_view group, std::string* error_msg = nullptr);

  /**
   * @brief Restarts a functional / process group by stopping in reverse order then starting in forward order.
   *
   * @param group      Group name.
   * @param error_msg  Optional output receiving an error message on failure.
   * @return @c true on success.
   */
  [[nodiscard]] bool restart_group(std::string_view group, std::string* error_msg = nullptr);

  /**
   * @brief Returns the deterministic startup order of active units for @p filter.
   *
   * @param filter  Optional selection filter.
   * @return Ordered list of unit names.
   */
  [[nodiscard]] std::vector<std::string> startup_order(const Filter& filter = {}) const;

  /**
   * @brief Exports a dependency graph in Graphviz DOT format.
   *
   * @param filter      Optional selection filter.
   * @param schedulers  Export per-scheduler task graphs instead of the startup graph.
   * @return DOT graph description, or an empty string for an invalid selection.
   */
  [[nodiscard]] std::string export_dot(const Filter& filter = {}, bool schedulers = false) const;

  /**
   * @brief Returns a thread-safe snapshot of all managed unit statuses.
   *
   * @return Vector of @c UnitStatus records in declaration order.
   */
  [[nodiscard]] std::vector<UnitStatus> status() const;

  /**
   * @brief Returns a snapshot of one selected unit.
   *
   * @param name  Unit name.
   * @return The same record as in @c status(), or @c std::nullopt if the unit is unknown or unselected.
   */
  [[nodiscard]] std::optional<UnitStatus> unit_status(std::string_view name) const;

  /**
   * @brief Returns recent bounded lifecycle events recorded by this launcher instance.
   *
   * @param max_count  Maximum number of trailing events to return (@c 0 returns all retained events).
   * @return Chronologically ordered vector of @c LifecycleEvent records.
   */
  [[nodiscard]] std::vector<LifecycleEvent> events(size_t max_count = 0U) const;

  /**
   * @brief Samples the shared and dedicated schedulers owned by this process.
   *
   * @return One record per scheduler, excluding schedulers in child processes.
   */
  [[nodiscard]] std::vector<SchedulerDiag> scheduler_diagnostics() const;

  /**
   * @brief Returns per-task latency and frame-budget diagnostics from active in-process DAG schedulers.
   *
   * @details Task indices refer to the order of @c scheduler_diagnostics() while scheduler membership is unchanged.
   *
   * @return Vector of @c DagTaskDiag records (empty when no DAG tasks are registered).
   */
  [[nodiscard]] std::vector<DagTaskDiag> dag_diagnostics() const;

  /**
   * @brief Lists all module class names exported by a plugin shared library.
   *
   * @param lib_name     Library stem or filesystem path.
   * @param plugin_dirs  Additional directories prepended to default plugin search paths.
   * @param error_msg    Optional output receiving an error message on failure.
   * @return Exported module class names, or empty on failure.
   */
  [[nodiscard]] static std::vector<std::string> list_modules(std::string_view lib_name,
                                                             const std::vector<std::string>& plugin_dirs = {},
                                                             std::string* error_msg = nullptr);

  /**
   * @brief Discovers all live launcher server instances announcing on the configured VLink transport.
   *
   * @param transport    Optional VLink transport/domain override (defaults to env or compiled default loopback).
   * @param discover_ms  Discovery listen window in milliseconds.
   * @param error_msg    Optional diagnostic, cleared on success even when no instances were found.
   * @return Vector of live @c InstanceInfo summaries, or empty on failure.
   */
  [[nodiscard]] static std::vector<InstanceInfo> list_instances(const TransportConfig& transport = TransportConfig{},
                                                                uint32_t discover_ms = 550U,
                                                                std::string* error_msg = nullptr);

  /**
   * @brief Queries a single live launcher server instance over VLink RPC by instance name or numeric PID.
   *
   * @param target     Instance name or decimal PID string.
   * @param out        Output receiving the matched @c InstanceInfo snapshot.
   * @param error_msg  Optional output receiving an error if not found or ambiguous.
   * @param transport  Optional VLink transport/domain override.
   * @return @c true if uniquely matched and queried.
   */
  [[nodiscard]] static bool query_instance(std::string_view target, InstanceInfo& out, std::string* error_msg = nullptr,
                                           const TransportConfig& transport = TransportConfig{});

  /**
   * @brief Requests graceful shutdown of a live launcher server over VLink control RPC and waits for exit.
   *
   * @param target      Instance name or decimal PID string.
   * @param timeout_ms  Maximum wait time for shutdown completion in milliseconds.
   * @param error_msg   Optional output receiving an error on lookup, RPC, or timeout failure.
   * @param transport   Optional VLink transport/domain override.
   * @return @c true on confirmed shutdown or replacement of the original instance. Network loss alone
   *         does not confirm shutdown when the stop request was not acknowledged.
   */
  [[nodiscard]] static bool stop_instance(std::string_view target, uint32_t timeout_ms = 5000U,
                                          std::string* error_msg = nullptr,
                                          const TransportConfig& transport = TransportConfig{});

  /**
   * @brief Sends a runtime control operation to a running @c Launcher server over VLink RPC.
   *
   * @param target          Instance name or decimal PID string.
   * @param op              Control operation to execute.
   * @param unit_or_group   Target unit or group name (ignored for @c ControlOp::kStopInstance).
   * @param out             Output receiving the structured @c ControlResult.
   * @param timeout_ms      Maximum wait time for completion in milliseconds.
   * @param error_msg       Optional output receiving an error summary on failure.
   * @param transport       Optional VLink transport/domain override.
   * @param dry_run         Preview a unit or group operation without executing it.
   * @return @c true when the operation succeeded on the target instance.
   */
  [[nodiscard]] static bool control_instance(std::string_view target, ControlOp op, std::string_view unit_or_group,
                                             ControlResult& out, uint32_t timeout_ms = 15000U,
                                             std::string* error_msg = nullptr,
                                             const TransportConfig& transport = TransportConfig{},
                                             bool dry_run = false);

  /**
   * @brief Waits until the instance or one named unit is ready, including restarts during the wait.
   *
   * @param target       Instance name or decimal PID string.
   * @param unit_filter  Optional single unit name to wait on (empty waits on all units).
   * @param timeout_ms   Maximum wait duration in milliseconds.
   * @param transport    Optional VLink transport/domain override.
   * @param group_filter  Optional group name, mutually exclusive with @p unit_filter.
   * @param stable_ms     Minimum continuous ready duration required of every matching unit.
   * @return Readiness, timeout indication, and a diagnostic message.
   */
  [[nodiscard]] static ReadyResult wait_instance_ready(std::string_view target, std::string_view unit_filter = {},
                                                       uint32_t timeout_ms = 10000U,
                                                       const TransportConfig& transport = TransportConfig{},
                                                       std::string_view group_filter = {}, uint32_t stable_ms = 0U);

 private:
  VLINK_LAUNCHER_SERVER_EXPORT friend int run_launcher_host();

  VLINK_LAUNCHER_SERVER_EXPORT friend Launcher::ProxyConfig launcher_get_proxy_config(const Launcher& launcher);

  VLINK_LAUNCHER_SERVER_EXPORT friend Launcher::TransportConfig launcher_get_transport_config(const Launcher& launcher);

  VLINK_LAUNCHER_SERVER_EXPORT friend bool launcher_mutate_config(Launcher& launcher,
                                                                  MoveFunction<void(Launcher::Config&)>&& mutator,
                                                                  std::string* error_msg);

  VLINK_LAUNCHER_SERVER_EXPORT friend bool launcher_load_manifest(
      Launcher& launcher, const struct LauncherManifestSource& source, MoveFunction<void(Launcher::Config&)>&& mutator,
      const Launcher::Filter& filter, std::string* error_msg, const struct LauncherPlan& plan);

  struct Impl;
  std::unique_ptr<Impl> impl_;

  VLINK_DISALLOW_COPY_AND_ASSIGN(Launcher)
};

/**
 * @class LauncherClient
 * @brief Persistent VLink RPC client for querying and controlling a live @c Launcher server without per-call
 *        reconnection overhead (ideal for @c top / @c status --watch and embedded dashboards).
 *
 * @note The first successful status exchange binds this client to one @c serve() invocation. Create a new
 *       client after the instance restarts, even if the name and PID are unchanged.
 */
class VLINK_LAUNCHER_SERVER_EXPORT LauncherClient final {
 public:
  /**
   * @brief Creates a persistent client targeting a running @c Launcher instance name or PID.
   *
   * @param target     Instance name or decimal PID string.
   * @param transport  Optional VLink transport/domain override (defaults to env or compiled default loopback).
   */
  explicit LauncherClient(std::string_view target,
                          const Launcher::TransportConfig& transport = Launcher::TransportConfig{});

  /**
   * @brief Closes VLink client handles cleanly.
   */
  ~LauncherClient();

  /**
   * @brief Queries the latest @c Launcher::InstanceInfo snapshot over the persistent VLink RPC channel.
   *
   * @param out         Output snapshot.
   * @param timeout_ms  RPC timeout in milliseconds.
   * @param error_msg   Optional output receiving a diagnostic message on failure.
   * @return @c true on success.
   */
  [[nodiscard]] bool query(Launcher::InstanceInfo& out, uint32_t timeout_ms = 2000U, std::string* error_msg = nullptr);

  /**
   * @brief Optional payloads for a status query.
   */
  struct QueryOptions final {
    uint32_t max_events{0U};    ///< Maximum number of events, zero disables event transfer.
    bool include_dag{false};    ///< Include local scheduler and DAG snapshots.
    bool processes{false};      ///< Sample process resources on the server.
    bool perf{false};           ///< Request rolling task timings and execution rates.
    bool include_hosts{false};  ///< Request managed host scheduler snapshots.
    bool events_only{false};    ///< Omit units and diagnostics when following events.
    uint64_t since_seq{0U};     ///< Exclude events up to and including this sequence.
  };

  /**
   * @brief Queries a status snapshot with explicit diagnostic and cursor options.
   * @param out Output snapshot.
   * @param options Requested payloads.
   * @param timeout_ms Maximum RPC duration in milliseconds.
   * @param error_msg Optional failure diagnostic.
   * @return @c true on success.
   */
  [[nodiscard]] bool query(Launcher::InstanceInfo& out, const QueryOptions& options, uint32_t timeout_ms = 2000U,
                           std::string* error_msg = nullptr);

  /**
   * @brief Queries status including named routines when @c include_dag, @c perf or @c include_hosts is enabled.
   *
   * @param out         Status snapshot and named routine diagnostics.
   * @param options     Requested payloads.
   * @param timeout_ms  Maximum RPC duration in milliseconds.
   * @param error_msg   Optional failure diagnostic.
   * @return @c true on success.
   */
  [[nodiscard]] bool query(Launcher::StatusSnapshot& out, const QueryOptions& options, uint32_t timeout_ms = 2000U,
                           std::string* error_msg = nullptr);

  /**
   * @brief Queries scheduler details with component counters from the same snapshot.
   * @param out         Status and named routine diagnostics.
   * @param components  Available component counters, empty without scheduler diagnostics.
   * @param options     Requested payloads. Enable @c include_hosts for managed hosts.
   * @param timeout_ms  Maximum RPC duration in milliseconds.
   * @param error_msg   Optional failure diagnostic.
   * @return @c true on success.
   */
  [[nodiscard]] bool query(Launcher::StatusSnapshot& out, std::vector<Launcher::ComponentDiag>& components,
                           const QueryOptions& options, uint32_t timeout_ms = 2000U, std::string* error_msg = nullptr);

  /**
   * @brief Queries a lightweight @c Launcher::InstanceInfo snapshot with explicit event/DAG limits.
   *
   * @param out          Output snapshot.
   * @param max_events   Maximum recent lifecycle events to include (@c 0 skips event transfer).
   * @param include_dag  Whether to include scheduler and per-task DAG diagnostics.
   * @param timeout_ms   RPC timeout in milliseconds.
   * @param error_msg    Optional output receiving a diagnostic message on failure.
   * @return @c true on success.
   */
  [[nodiscard]] bool query(Launcher::InstanceInfo& out, uint32_t max_events, bool include_dag,
                           uint32_t timeout_ms = 2000U, std::string* error_msg = nullptr);

  /**
   * @brief Invokes a runtime control operation over the persistent VLink RPC channel.
   *
   * @param op             Control operation.
   * @param unit_or_group  Target unit or group name.
   * @param out            Structured control response.
   * @param timeout_ms     RPC timeout in milliseconds.
   * @param error_msg      Optional output receiving a diagnostic message on failure.
   * @param dry_run        Validate and preview a unit or group action without executing it.
   * @return @c true when the operation succeeded.
   */
  [[nodiscard]] bool control(Launcher::ControlOp op, std::string_view unit_or_group, Launcher::ControlResult& out,
                             uint32_t timeout_ms = 15000U, std::string* error_msg = nullptr, bool dry_run = false);

 private:
  friend class Launcher;
  VLINK_LAUNCHER_SERVER_EXPORT friend void launcher_watch_roudi(LauncherClient& client, std::atomic<bool>& stop);
  VLINK_LAUNCHER_SERVER_EXPORT friend bool launcher_stop_instance(std::string_view target, uint32_t timeout_ms,
                                                                  std::string* error_msg,
                                                                  const Launcher::TransportConfig& transport,
                                                                  void (*on_shm)());

  struct Impl;
  std::unique_ptr<Impl> impl_;

  VLINK_DISALLOW_COPY_AND_ASSIGN(LauncherClient)
};

/**
 * @brief Executes the internal managed process-host loader mode (@c vlink-launcher @c host).
 *
 * @details
 * Reads the host configuration from @c stdin and reports startup readiness / error and periodic watchdogs back to
 * the parent @c Launcher over VLink RPC.
 *
 * @return Process exit code (@c 0 on clean shutdown, non-zero on failure).
 */
VLINK_LAUNCHER_SERVER_EXPORT int run_launcher_host();

/**
 * @brief Dispatches directly into @c run_launcher_host() when invoked with @c host arguments.
 *
 * @param argc       Argument count from @c main().
 * @param argv       Argument vector from @c main().
 * @param exit_code  Receives the host process exit code when handled.
 * @return @c true if host mode was executed and @c main() should return @p exit_code.
 */
VLINK_LAUNCHER_SERVER_EXPORT bool try_run_launcher_host(int argc, char** argv, int& exit_code);

}  // namespace vlink
