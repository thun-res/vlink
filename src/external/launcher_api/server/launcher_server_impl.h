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

#pragma once

#include <vlink/external/launcher/launcher.h>
//
#include <vlink/base/cancellation.h>
#include <vlink/base/condition_variable.h>
#include <vlink/base/deadline_timer.h>
#include <vlink/base/elapsed_timer.h>
#include <vlink/base/plugin.h>
#include <vlink/base/process.h>
#include <vlink/base/timer.h>
#include <vlink/external/launcher/module.h>
#ifdef VLINK_ENABLE_PROXY
#include <vlink/external/proxy_server.h>
#endif
//
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../launcher_log.h"
#include "./launcher_internal.h"
#include "./launcher_process_stats.h"
#include "./launcher_protocol.h"

namespace vlink {

[[maybe_unused]] static constexpr uint32_t kLauncherMaxRestartBackoffMs = 30000U;
[[maybe_unused]] static constexpr int kLauncherHostMemberFailureExit = 2;
[[maybe_unused]] static constexpr size_t kLauncherInvalidIndex = std::numeric_limits<size_t>::max();

[[nodiscard]] inline int launcher_clamp_timeout_ms(int64_t timeout_ms) noexcept {
  return static_cast<int>(std::min<int64_t>(timeout_ms, std::numeric_limits<int>::max()));
}

[[nodiscard]] inline int64_t launcher_watchdog_remaining(uint64_t now_ms, uint64_t last_ms,
                                                         uint32_t watchdog_ms) noexcept {
  if (watchdog_ms == 0U || last_ms == 0U) {
    return -1;
  }

  const uint64_t elapsed = now_ms > last_ms ? now_ms - last_ms : 0U;
  return elapsed > watchdog_ms ? 0 : static_cast<int64_t>(watchdog_ms - elapsed) + 1;
}

[[nodiscard]] inline uint32_t launcher_compute_backoff_ms(uint32_t base_ms, uint32_t attempt) noexcept {
  if (base_ms == 0U) {
    return 0U;
  }

  uint64_t delay = base_ms;

  for (uint32_t i = 0; i < attempt && delay < kLauncherMaxRestartBackoffMs; ++i) {
    delay <<= 1U;
  }

  return static_cast<uint32_t>(std::min<uint64_t>(delay, kLauncherMaxRestartBackoffMs));
}

template <typename ChannelT>
[[nodiscard]] bool launcher_open_channel(std::shared_ptr<ChannelT>& out, const std::string& url,
                                         const launcher::TransportOpts& opts, std::string* error_msg) {
  try {
    auto channel = std::make_shared<ChannelT>(url, opts);

    if VUNLIKELY (!channel->init()) {
      launcher_set_error(error_msg, "Failed to initialize VLink launcher channel '" + url + "'.");
      return false;
    }

    out = std::move(channel);
    return true;
  } catch (const Exception::RuntimeError& ex) {
    launcher_set_error(error_msg, ex.what());
    return false;
  }
}

// Launcher::Impl
// NOLINTNEXTLINE(clang-analyzer-optin.performance.Padding)
struct Launcher::Impl final {
  enum class ContainerKind : uint8_t {
    kPluginModule = 0,
    kProcessHost = 1,
    kRawProcess = 2,
  };

  enum class StopReason : uint8_t {
    kNormal,
    kManual,
    kWatchdog,
  };

  struct UnitRuntime final {
    std::string name;
    std::string group;
    bool is_module{true};
    bool is_dedicated{false};
    bool required{false};
    bool selected{false};
    bool notify_ready{false};
    UnitMode mode{UnitMode::kPlugin};
    size_t runner_index{kLauncherInvalidIndex};
    size_t spec_index{kLauncherInvalidIndex};
    uint32_t watchdog_ms{0U};
    uint32_t max_restarts{0U};

    UnitState state{UnitState::kPending};
    int64_t pid{-1};
    int exit_code{0};
    uint32_t restart_count{0U};
    std::string status_text;
    bool has_user_status{false};
    bool status_dirty{false};
    std::string last_error;
    std::string cached_host_key;

    std::shared_ptr<LauncherModuleFactory> factory;
    std::shared_ptr<LauncherScheduler> scheduler;
    std::unique_ptr<LauncherContext> ctx;
    std::unique_ptr<LauncherModule> module;
    std::optional<CancellationSource> cancel_source;
    std::unique_ptr<Timer> tick_timer;

    std::atomic<bool> active{false};
    std::shared_ptr<LauncherInFlightTracker> tick_tracker;
    uint64_t ready_since_ms{0U};
    std::atomic<uint64_t> last_heartbeat_ms{0U};
    uint64_t generation{0U};
    bool self_stop_requested{false};
    bool manually_stopped{false};
    bool stopped_phase1{false};
    bool orphaned{false};
    std::vector<std::string> hard_deps;

    [[nodiscard]] int64_t watchdog_remaining(uint64_t now_ms) const noexcept {
      return launcher_watchdog_remaining(now_ms, last_heartbeat_ms.load(std::memory_order_acquire), watchdog_ms);
    }

    [[nodiscard]] const std::string& control_target() const noexcept {
      return runner_index == kLauncherInvalidIndex ? name : cached_host_key;
    }

    [[nodiscard]] UnitState effective_state() const noexcept {
      if (state == UnitState::kRunning && mode == UnitMode::kPlugin && !active.load(std::memory_order_acquire)) {
        return UnitState::kStopping;
      }

      return state;
    }
  };

  struct ProcessRunner final {
    std::string key;
    ContainerKind kind{ContainerKind::kRawProcess};
    std::vector<size_t> member_indices;
    std::shared_ptr<std::vector<std::string>> host_members;
    ProcessPolicy policy;
    bool required{false};

    std::string host_spec_line;

    std::shared_ptr<Process> process;
    LauncherLimitGuard limit_guard;
    uint64_t generation{0U};
    uint32_t restart_count{0U};
    bool handshake_in_progress{false};
    bool exit_handled{false};
    bool manually_stopped{false};
    bool pending_restart{false};
    DeadlineTimer next_restart_deadline;
    DeadlineTimer stop_deadline;
    uint64_t diagnostics_requested_ms{0U};
    uint64_t diagnostics_received_ms{0U};
    uint64_t perf_until_ms{0U};
    uint64_t routines_until_ms{0U};
    std::shared_ptr<const launcher::StatusRespPacket> diagnostics;

    int32_t notify_owner_pid{0};
    uint64_t handshake_ms{0U};
    bool host_handshake_ok{false};
    std::string host_handshake_err;
    std::atomic<uint64_t> notify_last_heartbeat_ms{0U};

    [[nodiscard]] bool can_restart(bool failed) const noexcept {
      return (policy.restart == RestartPolicy::kAlways || (failed && policy.restart == RestartPolicy::kOnFailure)) &&
             (policy.max_restarts == 0U || restart_count < policy.max_restarts);
    }

    [[nodiscard]] int64_t watchdog_remaining(uint64_t now_ms) const noexcept {
      return launcher_watchdog_remaining(now_ms, notify_last_heartbeat_ms.load(std::memory_order_acquire),
                                         policy.watchdog_ms);
    }

    [[nodiscard]] int64_t supervision_remaining(uint64_t now_ms) const noexcept {
      return stop_deadline.is_valid() ? stop_deadline.remaining_time() : watchdog_remaining(now_ms);
    }
  };

  struct RunState final {
    bool failed{false};
    size_t startup_failure{kLauncherInvalidIndex};
  };

  struct StartupStep final {
    ContainerKind kind{ContainerKind::kPluginModule};
    size_t unit_index{0U};
    size_t runner_index{0U};
  };

  Config config;
  std::string source_config_path;
  bool is_managed_host{false};
  bool host_start_cancelled{false};
  bool defer_proxy_stop{false};

  mutable std::mutex mtx;
  mutable std::mutex control_mtx;
  std::mutex process_io_mtx;
  ConditionVariable cv;
  std::atomic<bool> running{false};
  std::atomic<bool> starting{false};
  std::atomic<bool> serve_armed_stop{false};
  std::atomic<uint64_t> stop_requested_ms{0U};
  std::atomic<bool> state_dirty{false};
  std::shared_ptr<RunState> current_run;
  uint64_t wait_wakeup_gen{0U};
  ElapsedTimer uptime_timer;
  uint64_t next_event_seq{0U};
  std::deque<LifecycleEvent> event_log;
  LauncherProcessSampler process_sampler;

  Plugin plugin;
  launcher::TransportOpts notify_transport;
  std::shared_ptr<LauncherNotifySrv> notify_srv;
  std::unique_ptr<Subscriber<launcher::LogPacket>> log_center;
  ConditionVariable notify_cv;
#ifdef VLINK_ENABLE_PROXY
  std::unique_ptr<ProxyServer> embedded_proxy;
#endif
  bool proxy_active{false};
  bool proxy_use_iox_active{false};
  std::unordered_map<std::string, std::shared_ptr<LauncherModuleFactory>> factory_cache;
  std::vector<std::shared_ptr<UnitRuntime>> orphans;

  std::map<std::string, std::shared_ptr<LauncherScheduler>, std::less<>> shared_schedulers;
  std::vector<std::shared_ptr<UnitRuntime>> units;
  std::map<std::string, size_t, std::less<>> unit_index_by_name;
  std::vector<std::unique_ptr<ProcessRunner>> runners;
  std::unordered_map<std::string, size_t> runner_index_by_key;
  std::vector<StartupStep> started_steps;
  std::vector<std::string> active_unit_order;
  std::vector<std::string> container_order;

  [[nodiscard]] bool stop_requested() const noexcept { return stop_requested_ms.load(std::memory_order_acquire) != 0U; }

  void mark_stop_requested() noexcept {
    uint64_t expected = 0U;
    stop_requested_ms.compare_exchange_strong(expected, ElapsedTimer::get_cpu_timestamp(), std::memory_order_release);
  }

  void fail_run_locked() {
    current_run->failed = true;
    mark_stop_requested();
    cv.notify_all();
  }

  [[nodiscard]] uint64_t shutdown_time_ms() const noexcept {
    return starting.load(std::memory_order_acquire) ? 0U : stop_requested_ms.load(std::memory_order_acquire);
  }

  void record_event_locked(std::string_view unit_name, std::string_view group_name, std::string_view kind,
                           std::string_view detail);

  void fail_unit(UnitRuntime& unit, const std::string& err, std::string* error_msg);

  void fail_runner(ProcessRunner& runner, bool is_restart, const std::string& err, std::string* error_msg);

  bool finish_runner_locked(ProcessRunner& runner, bool failed, const std::string& reason,
                            size_t failed_unit = kLauncherInvalidIndex);

  [[nodiscard]] bool can_modify_config(std::string* error_msg) const;

  bool set_config_impl(Config&& cfg, std::optional<std::string_view> path, std::string* error_msg,
                       const Filter& filter = {}, const LauncherPlan& plan = {});

  [[nodiscard]] int64_t limit_start_wait(std::unique_lock<std::mutex>& lock, int64_t remaining,
                                         const LauncherScheduler* busy_scheduler = nullptr);

  bool wait_interruptible(uint32_t delay_ms);

  [[nodiscard]] uint32_t effective_stop_timeout(const ProcessPolicy& policy) const noexcept;

  [[nodiscard]] uint32_t effective_start_timeout(const ProcessPolicy& policy) const noexcept;

  [[nodiscard]] const GroupSpec* find_group_spec(std::string_view gname) const noexcept;

  void shutdown_all_four_phases();

  [[nodiscard]] std::vector<std::shared_ptr<LauncherScheduler>> capture_schedulers_locked(
      std::vector<SchedulerDiag>* diagnostics = nullptr, std::vector<ComponentDiag>* components = nullptr) const;

  void capture_unit_locked(const UnitRuntime& unit, uint64_t now_ms, UnitStatus& st) const;

  [[nodiscard]] std::vector<UnitStatus> capture_units_locked() const;

  [[nodiscard]] std::vector<LifecycleEvent> capture_events_locked(size_t max_count, uint64_t since_seq = 0U) const;

  bool ensure_embedded_proxy_started(std::string* error_msg);

  void stop_embedded_proxy();

  void begin_run_locked();

  bool start_locked(const Filter& filter, std::string* error_msg);

  void capture_processes_locked(InstanceInfo& info) const;

  void send_host_diagnostics(bool perf, bool include_routines) const;

  void request_host_diagnostics(InstanceInfo& info, std::vector<RoutineDiag>* routines,
                                std::vector<ComponentDiag>* components, bool perf);

  bool start_remote_groups(std::string* error_msg);

  static void invoke_unit_tick(const std::weak_ptr<UnitRuntime>& weak_unit, bool periodic = false);

  void release_plugin_unit(const std::shared_ptr<UnitRuntime>& unit);

  std::shared_ptr<LauncherModuleFactory> load_factory(const std::string& lib_name, std::string* error_msg);

  [[nodiscard]] bool stops_launcher_on_exit(const UnitRuntime& unit) const noexcept;

  bool start_log_center(std::string* error_msg);

  bool start_notify_rpc_server(std::string* error_msg);

  bool start_plugin_unit(size_t unit_idx, std::string* error_msg);

  bool stop_plugin_unit_phase1(size_t unit_idx, std::string* error_msg, StopReason reason = StopReason::kNormal);

  const std::string* reported_failure_locked(const ProcessRunner& runner, int exit_code) const;

  bool handle_runner_exit_locked(ProcessRunner& runner, int exit_code, Process::ExitStatus exit_status,
                                 uint64_t observed_ms);

  void on_runner_exited(size_t runner_idx, uint64_t expected_gen, int exit_code, Process::ExitStatus exit_status);

  [[nodiscard]] bool waiting_for_upstream_locked(const ProcessRunner& runner) const;

  bool check_runner_deps_locked(const ProcessRunner& runner, std::string* error_msg) const;

  void clear_pending_restart_locked(ProcessRunner& runner);

  bool start_process_runner(size_t runner_idx, bool is_restart, std::string* error_msg);

  bool stop_process_runner(size_t runner_idx, StopReason reason = StopReason::kNormal,
                           std::string* error_msg = nullptr);

  bool check_empty_group_locked(std::string_view group, ControlResult* res, std::string* error_msg) const;

  static void fill_control_result(ControlResult* res, bool ok, std::string_view code, std::string message,
                                  std::string hint = {}, std::vector<std::string> affected = {});

  static bool fail_control(ControlResult* res, std::string* error_msg, std::string_view code, std::string message,
                           std::string hint = {}, std::vector<std::string> affected = {});

  bool check_start_allowed(ControlResult* res, std::string* error_msg) const;

  bool check_colocated_refusal_locked(const UnitRuntime& unit, std::string_view action, ControlResult* res,
                                      std::string* error_msg) const;

  bool check_start_targets_locked(const std::unordered_set<std::string>& starting_set, std::string_view target,
                                  ControlResult* res, std::string* error_msg) const;

  bool check_stop_targets_locked(const std::unordered_set<std::string>& stopping_set, std::string_view target,
                                 ControlResult* res, std::string* error_msg) const;

  [[nodiscard]] std::vector<std::string> collect_group_container_targets_locked(std::string_view group,
                                                                                bool reverse) const;

  bool start_group_locked(std::string_view group, std::string* error_msg, ControlResult* res = nullptr);

  bool stop_group_locked(std::string_view group, std::string* error_msg, bool skip_dep_check = false,
                         ControlResult* res = nullptr);

  bool start_unit_locked(std::string_view name, std::string* error_msg, bool allow_colocated = false,
                         bool skip_dep_check = false, ControlResult* res = nullptr);

  bool stop_unit_locked(std::string_view name, std::string* error_msg, bool allow_colocated = false,
                        bool skip_dep_check = false, ControlResult* res = nullptr,
                        StopReason reason = StopReason::kManual);

  bool restart_unit_locked(std::string_view name, std::string* error_msg, ControlResult* res = nullptr);

  bool restart_group_locked(std::string_view group, std::string* error_msg, ControlResult* res = nullptr);
};

}  // namespace vlink
