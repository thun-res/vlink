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
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "./launcher_common.h"

namespace vlink {

[[maybe_unused]] static constexpr uint32_t kLauncherMaxLifecycleEvents = 128U;
[[maybe_unused]] static constexpr std::string_view kLauncherGroupPrefix = "group:";
[[maybe_unused]] static constexpr std::string_view kLauncherUnitPrefix = "unit:";

inline bool launcher_parse_decimal_pid(std::string_view text, int32_t& out_pid) noexcept {
  if (text.empty() || text.size() > 10U || text.front() < '0' || text.front() > '9') {
    return false;
  }

  int32_t val = 0;
  const char* begin = text.data();
  const char* end = text.data() + text.size();
  const auto res = std::from_chars(begin, end, val);

  if (res.ec != std::errc() || res.ptr != end || val <= 0) {
    return false;
  }

  out_pid = val;
  return true;
}

inline uint32_t launcher_query_timeout_ms(std::string_view target) noexcept {
  int32_t pid = 0;
  return launcher_parse_decimal_pid(target, pid) ? 6800U : 4000U;
}

inline bool launcher_has_reserved_prefix(std::string_view name) noexcept {
  return Helpers::has_startwith(name, kLauncherGroupPrefix) || Helpers::has_startwith(name, kLauncherUnitPrefix);
}

inline void launcher_link_host_members(std::vector<Launcher::UnitStatus>& units) {
  std::unordered_map<std::string_view, std::shared_ptr<std::vector<std::string>>> hosts;

  for (auto& unit : units) {
    if (unit.is_module && unit.mode == Launcher::UnitMode::kProcess && !unit.group.empty() && !unit.host_key.empty()) {
      auto& members = hosts[unit.host_key];

      if (!members) {
        members = std::make_shared<std::vector<std::string>>();
      }

      members->push_back(unit.name);
      unit.host_members = members;
    }
  }
}

inline bool launcher_same_restart_policy(const Launcher::ProcessPolicy& lhs,
                                         const Launcher::ProcessPolicy& rhs) noexcept {
  return lhs.restart == rhs.restart &&
         (lhs.restart == Launcher::RestartPolicy::kNo ||
          (lhs.max_restarts == rhs.max_restarts && lhs.restart_delay_ms == rhs.restart_delay_ms));
}

inline bool launcher_same_resource_limit(const Launcher::ResourceLimit& lhs,
                                         const Launcher::ResourceLimit& rhs) noexcept {
  return lhs.cpu_quota_pct == rhs.cpu_quota_pct && lhs.memory_mb == rhs.memory_mb && lhs.max_pids == rhs.max_pids &&
         std::is_permutation(lhs.cpus.begin(), lhs.cpus.end(), rhs.cpus.begin(), rhs.cpus.end());
}

inline std::string launcher_format_limits_summary(const Launcher::ResourceLimit& lim) {
  if (!lim.enabled()) {
    return "-";
  }

  std::string out;

  if (lim.cpu_quota_pct > 0U) {
    out += "cpu=" + std::to_string(lim.cpu_quota_pct) + "%";
  }

  if (lim.memory_mb > 0U) {
    if (!out.empty()) {
      out.push_back(',');
    }

    out += "mem=" + std::to_string(lim.memory_mb) + "M";
  }

  if (lim.max_pids > 0U) {
    if (!out.empty()) {
      out.push_back(',');
    }

    out += "pids=" + std::to_string(lim.max_pids);
  }

  if (!lim.cpus.empty()) {
    if (!out.empty()) {
      out.push_back(',');
    }

    out += "cpus=[" + launcher_format_cpus(lim.cpus) + "]";
  }

  return out;
}

inline bool launcher_parse_unit_mode(std::string_view text, Launcher::UnitMode& out) noexcept {
  if (text == "plugin") {
    out = Launcher::UnitMode::kPlugin;
    return true;
  }

  if (text == "process") {
    out = Launcher::UnitMode::kProcess;
    return true;
  }

  return false;
}

inline bool launcher_parse_restart_policy(std::string_view text, Launcher::RestartPolicy& out) noexcept {
  if (text == "no" || text == "never") {
    out = Launcher::RestartPolicy::kNo;
    return true;
  }

  if (text == "on_failure" || text == "on-failure") {
    out = Launcher::RestartPolicy::kOnFailure;
    return true;
  }

  if (text == "always") {
    out = Launcher::RestartPolicy::kAlways;
    return true;
  }

  return false;
}

inline std::string_view launcher_to_string(Launcher::UnitMode mode) noexcept {
  return (mode == Launcher::UnitMode::kProcess) ? "process" : "plugin";
}

inline std::string_view launcher_to_string(Launcher::RestartPolicy policy) noexcept {
  switch (policy) {
    case Launcher::RestartPolicy::kNo:
      return "no";
    case Launcher::RestartPolicy::kOnFailure:
      return "on_failure";
    case Launcher::RestartPolicy::kAlways:
      return "always";
  }

  return "no";
}

inline std::string_view launcher_to_string(Launcher::UnitState state) noexcept {
  switch (state) {
    case Launcher::UnitState::kPending:
      return "pending";
    case Launcher::UnitState::kStarting:
      return "starting";
    case Launcher::UnitState::kRunning:
      return "running";
    case Launcher::UnitState::kStopping:
      return "stopping";
    case Launcher::UnitState::kStopped:
      return "stopped";
    case Launcher::UnitState::kFailed:
      return "failed";
  }

  return "unknown";
}

inline std::string_view launcher_to_string(Launcher::ControlOp op) noexcept {
  switch (op) {
    case Launcher::ControlOp::kStartUnit:
      return "start_unit";
    case Launcher::ControlOp::kStopUnit:
      return "stop_unit";
    case Launcher::ControlOp::kRestartUnit:
      return "restart_unit";
    case Launcher::ControlOp::kStartGroup:
      return "start_group";
    case Launcher::ControlOp::kStopGroup:
      return "stop_group";
    case Launcher::ControlOp::kRestartGroup:
      return "restart_group";
    case Launcher::ControlOp::kStopInstance:
      return "stop_instance";
  }

  return "unknown";
}

inline void launcher_apply_env_defaults(Launcher::Config& out_config) {
  static constexpr auto kMaxTimeoutMs = static_cast<int64_t>(std::numeric_limits<int>::max());
  const std::string stop_ms_env = Helpers::trim_string(Utils::get_env("VLINK_LAUNCHER_STOP_TIMEOUT_MS"));

  if (!stop_ms_env.empty()) {
    const int64_t parsed = Helpers::to_long(stop_ms_env, -1);

    if (parsed >= 0 && parsed <= kMaxTimeoutMs) {
      out_config.stop_timeout_ms = static_cast<uint32_t>(parsed);
    }
  }

  const std::string start_ms_env = Helpers::trim_string(Utils::get_env("VLINK_LAUNCHER_START_TIMEOUT_MS"));

  if (!start_ms_env.empty()) {
    const int64_t parsed = Helpers::to_long(start_ms_env, -1);

    if (parsed >= 0 && parsed <= kMaxTimeoutMs) {
      out_config.start_timeout_ms = static_cast<uint32_t>(parsed);
    }
  }

  const std::string mode_env = launcher_to_lower_ascii(Helpers::trim_string(Utils::get_env("VLINK_LAUNCHER_MODE")));

  if (!mode_env.empty()) {
    LauncherScheduler::Mode mode = out_config.scheduler.mode;

    if (launcher_parse_scheduler_mode(mode_env, mode)) {
      out_config.scheduler.mode = mode;
    }
  }

  const std::string queue_env = launcher_to_lower_ascii(Helpers::trim_string(Utils::get_env("VLINK_LAUNCHER_QUEUE")));

  if (!queue_env.empty()) {
    LauncherScheduler::QueueType queue = out_config.scheduler.queue;

    if (launcher_parse_queue_type(queue_env, queue)) {
      out_config.scheduler.queue = queue;
    }
  }

  const auto proxy_env = launcher_parse_bool_str(Utils::get_env("VLINK_LAUNCHER_PROXY"));

  if (proxy_env.has_value()) {
    out_config.proxy.enabled = *proxy_env;
  }

  const auto iox_env = launcher_parse_bool_str(Utils::get_env("VLINK_LAUNCHER_USE_IOX"));

  if (iox_env.has_value()) {
    out_config.proxy.use_iox = *iox_env;
  }
}

[[nodiscard]] inline const LauncherScheduler::Config* launcher_find_scheduler_group(const Launcher::Config& config,
                                                                                    std::string_view name) noexcept {
  for (const auto& group : config.scheduler_groups) {
    if (group.name == name) {
      return &group;
    }
  }

  return nullptr;
}

[[nodiscard]] inline LauncherScheduler::Config launcher_resolve_scheduler_config(
    const LauncherScheduler::Config& base, const std::optional<Launcher::SchedulerOverride>& override_cfg,
    const std::string& fallback_name, const Launcher::GroupSpec* group = nullptr) {
  LauncherScheduler::Config resolved = base;

  if (!fallback_name.empty()) {
    resolved.name = fallback_name;
  }

  auto apply = [&resolved](const Launcher::SchedulerOverride& cfg) {
    resolved.mode = cfg.mode.value_or(resolved.mode);
    resolved.queue = cfg.queue.value_or(resolved.queue);
    resolved.strategy = cfg.strategy.value_or(resolved.strategy);
    resolved.threads = cfg.threads.value_or(resolved.threads);
    resolved.os_policy = cfg.os_policy.value_or(resolved.os_policy);
    resolved.os_priority = cfg.os_priority.value_or(resolved.os_priority);
    resolved.pin_workers = cfg.pin_workers.value_or(resolved.pin_workers);
    resolved.tick_ms = cfg.tick_ms.value_or(resolved.tick_ms);
    resolved.wheel_slots = cfg.wheel_slots.value_or(resolved.wheel_slots);
    resolved.wheel_tick_ms = cfg.wheel_tick_ms.value_or(resolved.wheel_tick_ms);

    if (cfg.cpus) {
      resolved.cpus = *cfg.cpus;
    }
  };

  if (group != nullptr && group->scheduler) {
    apply(*group->scheduler);
  }

  if (override_cfg) {
    apply(*override_cfg);
  }

  return resolved;
}

inline void launcher_merge_shared_host_policy(Launcher::ProcessPolicy& host_pol,
                                              const Launcher::ProcessPolicy& member_pol,
                                              std::string* policy_source = nullptr,
                                              std::string* limits_source = nullptr, std::string_view member_name = {}) {
  const bool use_watchdog =
      member_pol.watchdog_ms > 0U && (host_pol.watchdog_ms == 0U || member_pol.watchdog_ms < host_pol.watchdog_ms);
  const bool use_restart =
      host_pol.restart == Launcher::RestartPolicy::kNo && member_pol.restart != Launcher::RestartPolicy::kNo;

  if (policy_source != nullptr && !member_name.empty() && (use_restart || use_watchdog)) {
    const bool mixed = host_pol.restart != Launcher::RestartPolicy::kNo || (host_pol.watchdog_ms > 0U && !use_watchdog);
    *policy_source = mixed ? "mixed" : "unit '" + std::string(member_name) + "'";
  }

  if (use_restart) {
    host_pol.restart = member_pol.restart;
    host_pol.max_restarts = member_pol.max_restarts;
    host_pol.restart_delay_ms = member_pol.restart_delay_ms;
  }

  if (!host_pol.limits.enabled() && member_pol.limits.enabled()) {
    host_pol.limits = Launcher::ResourceLimit(member_pol.limits);

    if (limits_source != nullptr && !member_name.empty()) {
      *limits_source = "unit '" + std::string(member_name) + "'";
    }
  }

  if (use_watchdog) {
    host_pol.watchdog_ms = member_pol.watchdog_ms;
  }
}

namespace launcher {

inline TransportOpts to_raw_transport_opts(const Launcher::TransportConfig& cfg) {
  TransportOpts raw;
  raw.url_prefix = cfg.url_prefix;
  raw.announce_url = cfg.announce_url;
  raw.status_url = cfg.status_url;
  raw.control_url = cfg.control_url;
  raw.notify_url = cfg.notify_url;
  raw.domain_id = cfg.domain_id;
  raw.native_mode = cfg.native_mode;
  raw.security = cfg.security;
  raw.security_key = cfg.security_key;
  raw.allow_ip = cfg.allow_ip;
  raw.peer_ip = cfg.peer_ip;
  return raw;
}

inline TransportOpts to_transport_opts(const Launcher::TransportConfig& cfg) {
  return normalize_transport_opts(to_raw_transport_opts(cfg));
}

}  // namespace launcher

struct LauncherInspectHost final {
  std::string host_key;
  std::string kind;
  std::string title;
  std::string group;
  std::string scheduler_desc;
  std::string scheduler_source;
  std::string policy_desc;
  std::string policy_source;
  std::string limits_desc;
  std::string limits_source;
  std::string note;
  std::vector<std::string> members;
  std::vector<std::string> member_details;
};

template <typename JsonT>
inline void to_json(JsonT& out, const LauncherScheduler::Config& cfg) {
  out = {{"name", cfg.name},
         {"mode", launcher_to_string(cfg.mode)},
         {"queue", launcher_to_string(cfg.queue)},
         {"strategy", launcher_to_string(cfg.strategy)},
         {"threads", cfg.threads},
         {"os_policy", launcher_to_string(cfg.os_policy)},
         {"os_priority", cfg.os_priority},
         {"cpus", cfg.cpus},
         {"pin_workers", cfg.pin_workers},
         {"tick_ms", cfg.tick_ms},
         {"wheel_slots", cfg.wheel_slots},
         {"wheel_tick_ms", cfg.wheel_tick_ms}};
}

[[nodiscard]] inline std::string launcher_format_scheduler_summary(const LauncherScheduler::Config& sched) {
  std::string out = std::string(launcher_to_string(sched.mode)) + "/" + std::string(launcher_to_string(sched.queue));

  if (sched.mode == LauncherScheduler::Mode::kMulti && sched.threads > 0U) {
    out += " (" + std::to_string(sched.threads) + " threads)";
  } else if (sched.mode == LauncherScheduler::Mode::kDeterministic) {
    out += sched.tick_ms > 0U ? " (tick=" + std::to_string(sched.tick_ms) + "ms)" : " (tick=manual)";
  }

  if (sched.os_policy != LauncherScheduler::OsPolicy::kDefault || sched.os_priority != 0) {
    out += " os_policy=";
    out += launcher_to_string(sched.os_policy);
    out += " os_priority=" + std::to_string(sched.os_priority);
  }

  if (!sched.cpus.empty()) {
    out += " cpus=[" + launcher_format_cpus(sched.cpus) + "]";
  }

  if (sched.pin_workers) {
    out += " pin_workers=true";
  }

  return out;
}

[[nodiscard]] VLINK_LAUNCHER_SERVER_EXPORT Launcher::ProxyConfig launcher_get_proxy_config(const Launcher& launcher);

VLINK_LAUNCHER_SERVER_EXPORT void launcher_watch_roudi(LauncherClient& client, std::atomic<bool>& stop);

[[nodiscard]] VLINK_LAUNCHER_SERVER_EXPORT Launcher::TransportConfig launcher_get_transport_config(
    const Launcher& launcher);

[[nodiscard]] VLINK_LAUNCHER_SERVER_EXPORT bool launcher_mutate_config(Launcher& launcher,
                                                                       MoveFunction<void(Launcher::Config&)>&& mutator,
                                                                       std::string* error_msg);

struct LauncherPlan final {
  std::vector<std::string>* order{nullptr};
  std::vector<std::string>* containers{nullptr};
  std::vector<LauncherDagNode>* nodes{nullptr};
  bool schedulers{false};
  bool deployment{false};
  std::unordered_map<std::string, std::string>* host_specs{nullptr};
};

struct LauncherManifestSource final {
  std::string_view location;
  const std::vector<std::string>& overlays;
  std::optional<std::string_view> text;
  const std::vector<std::string>& inherited_env;
};

[[nodiscard]] VLINK_LAUNCHER_SERVER_EXPORT bool launcher_load_manifest(
    Launcher& launcher, const LauncherManifestSource& source, MoveFunction<void(Launcher::Config&)>&& mutator,
    const Launcher::Filter& filter, std::string* error_msg, const LauncherPlan& plan = {});

[[nodiscard]] VLINK_LAUNCHER_SERVER_EXPORT size_t launcher_check_deployment(
    const Launcher::Config& cfg, const Launcher::Filter& filter, const std::vector<std::string>& active_order,
    std::vector<Launcher::DeploymentCheckItem>& out_items, std::string* error_msg);

[[nodiscard]] VLINK_LAUNCHER_SERVER_EXPORT std::vector<LauncherInspectHost> launcher_resolve_inspect_hosts(
    const Launcher::Config& cfg, const Launcher::Filter& filter, const std::vector<std::string>& order,
    const std::vector<LauncherDagNode>& nodes = {});

}  // namespace vlink
