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
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "./launcher_common.h"

namespace vlink {

[[maybe_unused]] static constexpr std::string_view kLauncherGroupPrefix = "group:";
[[maybe_unused]] static constexpr std::string_view kLauncherUnitPrefix = "unit:";

inline bool launcher_has_reserved_prefix(std::string_view name) noexcept {
  return Helpers::has_startwith(name, kLauncherGroupPrefix) || Helpers::has_startwith(name, kLauncherUnitPrefix);
}

inline bool launcher_same_resource_limit(const Launcher::ResourceLimit& lhs,
                                         const Launcher::ResourceLimit& rhs) noexcept {
  return lhs.cpu_quota_pct == rhs.cpu_quota_pct && lhs.memory_mb == rhs.memory_mb && lhs.max_pids == rhs.max_pids &&
         lhs.cpu_mask == rhs.cpu_mask;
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

  if (lim.cpu_mask > 0U) {
    if (!out.empty()) {
      out.push_back(',');
    }

    out += "mask=" + Helpers::format_hex_number(static_cast<uint64_t>(lim.cpu_mask));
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

inline void launcher_apply_transport_env_defaults(Launcher::TransportConfig& transport) {
  const auto env_tr = launcher::load_transport_opts_from_env();
  transport.url_prefix = env_tr.url_prefix;
  transport.announce_url = env_tr.announce_url;
  transport.status_url = env_tr.status_url;
  transport.control_url = env_tr.control_url;
  transport.notify_url = env_tr.notify_url;
  transport.domain_id = env_tr.domain_id;
  transport.native_mode = env_tr.native_mode;
  transport.security = env_tr.security;
  transport.security_key = env_tr.security_key;
  transport.allow_ip = env_tr.allow_ip;
  transport.peer_ip = env_tr.peer_ip;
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

  launcher_apply_transport_env_defaults(out_config.transport);

  const auto proxy_env = launcher_parse_bool_str(Utils::get_env("VLINK_LAUNCHER_PROXY"));

  if (proxy_env.has_value()) {
    out_config.proxy.enabled = *proxy_env;
  }

  const auto iox_env = launcher_parse_bool_str(Utils::get_env("VLINK_LAUNCHER_USE_IOX"));

  if (iox_env.has_value()) {
    out_config.proxy.use_iox = *iox_env;
  }
}

[[nodiscard]] inline LauncherScheduler::Config launcher_resolve_scheduler_config(
    const LauncherScheduler::Config& base, const std::optional<Launcher::SchedulerOverride>& override_cfg,
    const std::string& fallback_name) {
  LauncherScheduler::Config resolved = base;

  if (!fallback_name.empty()) {
    resolved.name = fallback_name;
  }

  if (!override_cfg.has_value()) {
    return resolved;
  }

  if (override_cfg->mode.has_value()) {
    resolved.mode = *override_cfg->mode;
  }

  if (override_cfg->queue.has_value()) {
    resolved.queue = *override_cfg->queue;
  }

  if (override_cfg->strategy.has_value()) {
    resolved.strategy = *override_cfg->strategy;
  }

  if (override_cfg->threads.has_value()) {
    resolved.threads = *override_cfg->threads;
  }

  if (override_cfg->os_policy.has_value()) {
    resolved.os_policy = *override_cfg->os_policy;
  }

  if (override_cfg->os_priority.has_value()) {
    resolved.os_priority = *override_cfg->os_priority;
  }

  if (override_cfg->cpu_mask.has_value()) {
    resolved.cpu_mask = *override_cfg->cpu_mask;
  }

  if (override_cfg->tick_ms.has_value()) {
    resolved.tick_ms = *override_cfg->tick_ms;
  }

  if (override_cfg->wheel_slots.has_value()) {
    resolved.wheel_slots = *override_cfg->wheel_slots;
  }

  if (override_cfg->wheel_tick_ms.has_value()) {
    resolved.wheel_tick_ms = *override_cfg->wheel_tick_ms;
  }

  return resolved;
}

inline void launcher_merge_shared_host_policy(Launcher::ProcessPolicy& host_pol,
                                              const Launcher::ProcessPolicy& member_pol,
                                              std::string* restart_source = nullptr,
                                              std::string* limits_source = nullptr, std::string_view member_name = {}) {
  if (host_pol.restart == Launcher::RestartPolicy::kNo && member_pol.restart != Launcher::RestartPolicy::kNo) {
    host_pol.restart = member_pol.restart;
    host_pol.max_restarts = member_pol.max_restarts;
    host_pol.restart_delay_ms = member_pol.restart_delay_ms;

    if (restart_source != nullptr && !member_name.empty()) {
      *restart_source = "unit '" + std::string(member_name) + "'";
    }
  }

  if (!host_pol.limits.enabled() && member_pol.limits.enabled()) {
    host_pol.limits = member_pol.limits;

    if (limits_source != nullptr && !member_name.empty()) {
      *limits_source = "unit '" + std::string(member_name) + "'";
    }
  }

  if (member_pol.watchdog_ms > 0U) {
    host_pol.watchdog_ms =
        (host_pol.watchdog_ms == 0U) ? member_pol.watchdog_ms : std::min(host_pol.watchdog_ms, member_pol.watchdog_ms);
  }

  if (member_pol.stop_timeout_ms > host_pol.stop_timeout_ms) {
    host_pol.stop_timeout_ms = member_pol.stop_timeout_ms;
  }

  if (member_pol.start_timeout_ms > host_pol.start_timeout_ms) {
    host_pol.start_timeout_ms = member_pol.start_timeout_ms;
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

[[nodiscard]] inline std::string launcher_format_scheduler_summary(const LauncherScheduler::Config& sched) {
  std::string out = std::string(launcher_to_string(sched.mode)) + "/" + std::string(launcher_to_string(sched.queue));

  if (sched.mode == LauncherScheduler::Mode::kMulti && sched.threads > 0U) {
    out += " (" + std::to_string(sched.threads) + " threads)";
  } else if (sched.mode == LauncherScheduler::Mode::kDeterministic && sched.tick_ms > 0U) {
    out += " (tick=" + std::to_string(sched.tick_ms) + "ms)";
  }

  return out;
}

VLINK_LAUNCHER_SERVER_EXPORT Launcher::ProxyConfig launcher_get_proxy_config(const Launcher& launcher);

VLINK_LAUNCHER_SERVER_EXPORT Launcher::TransportConfig launcher_get_transport_config(const Launcher& launcher);

VLINK_LAUNCHER_SERVER_EXPORT bool launcher_mutate_config(Launcher& launcher,
                                                         MoveFunction<void(Launcher::Config&)>&& mutator,
                                                         std::string* error_msg);

VLINK_LAUNCHER_SERVER_EXPORT bool launcher_load_file_with_overrides(Launcher& launcher, std::string_view path,
                                                                    MoveFunction<void(Launcher::Config&)>&& mutator,
                                                                    const Launcher::Filter& filter,
                                                                    std::string* error_msg);

VLINK_LAUNCHER_SERVER_EXPORT std::vector<LauncherInspectHost> launcher_resolve_inspect_hosts(
    const Launcher::Config& cfg, const Launcher::Filter& filter, const std::vector<std::string>& order);

}  // namespace vlink
