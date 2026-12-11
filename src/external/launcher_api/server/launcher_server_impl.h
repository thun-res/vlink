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
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "./launcher_internal.h"
#include "./launcher_protocol.h"

namespace vlink {

[[maybe_unused]] static constexpr uint32_t kLauncherMaxRestartBackoffMs = 30000U;
[[maybe_unused]] static constexpr size_t kLauncherInvalidIndex = std::numeric_limits<size_t>::max();
[[maybe_unused]] static constexpr size_t kLauncherMaxLifecycleEvents = 128U;

[[nodiscard]] inline int launcher_clamp_timeout_ms(uint32_t timeout_ms) noexcept {
  static constexpr auto kMaxIntMs = static_cast<uint32_t>(std::numeric_limits<int>::max());
  return static_cast<int>(std::min(timeout_ms, kMaxIntMs));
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

// NOLINTNEXTLINE(clang-analyzer-optin.performance.Padding)
struct Launcher::Impl final {
  enum class ContainerKind : uint8_t {
    kPluginModule = 0,
    kProcessHost = 1,
    kRawProcess = 2,
  };

  struct UnitRuntime final {
    std::string name;
    std::string group;
    bool is_module{true};
    bool is_dedicated{false};
    bool required{false};
    bool selected{false};
    UnitMode mode{UnitMode::kPlugin};
    size_t runner_index{kLauncherInvalidIndex};
    ModuleSpec module_spec;
    ProcessSpec process_spec;

    UnitState state{UnitState::kPending};
    int64_t pid{-1};
    int exit_code{0};
    uint32_t restart_count{0};
    std::string status_text;
    bool has_user_status{false};
    uint64_t status_seq{0};
    std::string last_error;
    std::string limit_status;
    std::string cgroup_path;
    std::string cached_host_key;
    std::vector<std::string> cached_colocated_units;

    std::shared_ptr<LauncherModuleFactory> factory;
    std::shared_ptr<LauncherScheduler> dedicated_scheduler;
    std::unique_ptr<LauncherContext> ctx;
    std::unique_ptr<LauncherModule> module;
    CancellationSource cancel_source;
    std::unique_ptr<Timer> tick_timer;

    std::atomic<bool> active{false};
    std::shared_ptr<LauncherInFlightTracker> tick_tracker{std::make_shared<LauncherInFlightTracker>()};
    std::atomic<uint64_t> last_heartbeat_ms{0};
    uint64_t generation{0};
    bool self_stop_requested{false};
    bool manually_stopped{false};
    bool stopped_phase1{false};
    bool orphaned{false};
    std::vector<std::string> hard_deps;
  };

  struct OrphanHolder final {
    std::shared_ptr<LauncherScheduler> scheduler;
    std::shared_ptr<UnitRuntime> unit;
  };

  struct ProcessRunner final {
    std::string key;
    ContainerKind kind{ContainerKind::kRawProcess};
    std::vector<size_t> member_indices;
    ProcessPolicy policy;
    bool required{false};
    uint32_t delay_ms{0};

    std::string host_spec_json;

    std::shared_ptr<Process> process;
    LauncherLimitGuard limit_guard;
    uint64_t generation{0};
    uint32_t restart_count{0};
    bool handshake_in_progress{false};
    bool exit_handled{false};
    bool manually_stopped{false};
    bool pending_restart{false};
    bool restart_immediate{false};
    DeadlineTimer next_restart_deadline;

    int32_t notify_owner_pid{0};
    bool notify_ready_flag{false};
    bool host_handshake_done{false};
    bool host_handshake_ok{false};
    std::string host_handshake_err;
    std::atomic<uint64_t> notify_last_heartbeat_ms{0};
  };

  struct StartupStep final {
    ContainerKind kind{ContainerKind::kPluginModule};
    size_t unit_index{0};
    size_t runner_index{0};
  };

  Config config;
  std::string source_config_path;
  bool is_managed_host{false};
  bool defer_proxy_stop{false};

  mutable std::mutex mtx;
  mutable std::mutex control_mtx;
  ConditionVariable cv;
  std::atomic<bool> running{false};
  std::atomic<bool> starting{false};
  std::atomic<bool> serve_armed_stop{false};
  std::atomic<bool> stop_requested{false};
  std::atomic<bool> required_failed{false};
  std::atomic<bool> state_dirty{false};
  uint64_t run_epoch{0};
  uint64_t wait_wakeup_gen{0};
  ElapsedTimer uptime_timer;
  uint64_t next_event_seq{0};
  std::deque<LifecycleEvent> event_log;
  std::unordered_set<std::string> dirty_status_units;

  Plugin plugin;
  launcher::TransportOpts active_transport;
  std::string notify_url;
  std::shared_ptr<LauncherNotifySrv> notify_srv;
  ConditionVariable notify_cv;
#ifdef VLINK_ENABLE_PROXY
  std::unique_ptr<ProxyServer> embedded_proxy;
#endif
  bool proxy_active{false};
  bool proxy_use_iox_active{false};
  std::unordered_map<std::string, std::shared_ptr<LauncherModuleFactory>> factory_cache;
  std::unordered_set<std::string> pinned_libs;
  std::vector<OrphanHolder> orphans;

  std::shared_ptr<LauncherScheduler> shared_scheduler;
  std::vector<std::shared_ptr<UnitRuntime>> units;
  std::map<std::string, size_t, std::less<>> unit_index_by_name;
  std::vector<std::unique_ptr<ProcessRunner>> runners;
  std::unordered_map<std::string, size_t> runner_index_by_key;
  std::vector<StartupStep> started_steps;
  std::vector<std::string> active_unit_order;
  std::vector<std::string> container_order;

  void record_event_locked(std::string_view unit_name, std::string_view group_name, std::string_view kind,
                           std::string detail);

  void fail_unit(UnitRuntime& unit, const std::string& err, std::string* error_msg);

  void fail_runner(const ProcessRunner& runner, const std::string& err, std::string* error_msg);

  void schedule_runner_restart_locked(ProcessRunner& runner, const std::string& reason);

  bool set_config_impl(Config&& cfg, std::string* error_msg, bool apply_group_defaults, bool preserve_source = false);

  bool wait_interruptible(uint32_t delay_ms);

  [[nodiscard]] LauncherScheduler* unit_scheduler(const UnitRuntime& unit) const noexcept;

  [[nodiscard]] uint32_t effective_stop_timeout(const ProcessPolicy& policy) const noexcept;

  [[nodiscard]] uint32_t effective_start_timeout(const ProcessPolicy& policy) const noexcept;

  [[nodiscard]] const GroupSpec* find_group_spec(std::string_view gname) const noexcept;

  void shutdown_all_four_phases();

  [[nodiscard]] std::vector<UnitStatus> capture_units_locked() const;

  [[nodiscard]] std::vector<LifecycleEvent> capture_events_locked(size_t max_count) const;

  bool ensure_embedded_proxy_started(std::string* error_msg);

  void stop_embedded_proxy();

  bool start_locked(const Filter& filter, std::string* error_msg);

  static void invoke_unit_tick(const std::weak_ptr<UnitRuntime>& weak_unit);

  void release_plugin_unit(const std::shared_ptr<UnitRuntime>& unit,
                           const std::shared_ptr<LauncherScheduler>& preserved_shared = nullptr);

  std::shared_ptr<LauncherModuleFactory> load_factory(const std::string& lib_name, std::string* error_msg);

  bool start_notify_rpc_server(std::string* error_msg);

  bool build_host_specs(const std::unordered_map<std::string_view, const LauncherDagNode*>& active_node_by_name,
                        std::string* error_msg);

  bool start_plugin_unit(size_t unit_idx, std::string* error_msg);

  bool stop_plugin_unit_phase1(size_t unit_idx, std::string* error_msg = nullptr);

  bool handle_runner_exit_locked(ProcessRunner& runner, int exit_code, Process::ExitStatus exit_status);

  void on_runner_exited(size_t runner_idx, uint64_t expected_gen, int exit_code, Process::ExitStatus exit_status);

  bool start_process_runner(size_t runner_idx, bool is_restart, std::string* error_msg);

  void stop_process_runner(size_t runner_idx, bool manual_stop = false);

  [[nodiscard]] bool group_exists_locked(std::string_view group) const noexcept;

  static void fill_control_result(ControlResult* res, bool ok, std::string_view code, std::string message,
                                  std::string hint = {}, std::vector<std::string> affected = {});

  static bool fail_control(ControlResult* res, std::string* error_msg, std::string_view code, std::string message,
                           std::string hint = {}, std::vector<std::string> affected = {});

  bool check_colocated_refusal_locked(const UnitRuntime& unit, std::string_view action, ControlResult* res,
                                      std::string* error_msg) const;

  bool check_upstream_hard_deps_locked(const std::unordered_set<std::string>& starting_set, std::string_view target,
                                       ControlResult* res, std::string* error_msg) const;

  bool check_downstream_hard_deps_locked(const std::unordered_set<std::string>& stopping_set, std::string_view target,
                                         ControlResult* res, std::string* error_msg) const;

  [[nodiscard]] std::vector<std::string> collect_group_container_targets_locked(std::string_view group,
                                                                                bool reverse) const;

  bool start_group_locked(std::string_view group, std::string* error_msg, ControlResult* res = nullptr);

  bool stop_group_locked(std::string_view group, std::string* error_msg, bool skip_dep_check = false,
                         ControlResult* res = nullptr, bool manual_stop = false);

  bool start_unit_locked(std::string_view name, std::string* error_msg, bool allow_colocated = false,
                         bool skip_dep_check = false, ControlResult* res = nullptr);

  bool stop_unit_locked(std::string_view name, std::string* error_msg, bool allow_colocated = false,
                        bool skip_dep_check = false, ControlResult* res = nullptr, bool manual_stop = false);

  bool restart_unit_locked(std::string_view name, std::string* error_msg, ControlResult* res = nullptr);

  bool restart_group_locked(std::string_view group, std::string* error_msg, ControlResult* res = nullptr);
};

}  // namespace vlink
