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

#include <vlink/external/launcher/launcher.h>
//
#include <vlink/base/helpers.h>
#include <vlink/impl/url.h>
//
#include <nlohmann/json.hpp>
//
#include <algorithm>
#include <cmath>
#include <limits>
#include <queue>
#include <unordered_map>
#include <unordered_set>

#include "./launcher_internal.h"

namespace vlink {

static bool validate_proxy_config(const Launcher::ProxyConfig& proxy, std::string* error_msg) {
  if (proxy.domain_id < 0 || proxy.domain_id > 255) {
    launcher_set_error(error_msg, "proxy.domain_id must be in [0, 255].");
    return false;
  }

  const auto valid_dds_impl = [enabled = proxy.enabled](std::string_view name) {
    if (!enabled && name.find("${") != std::string_view::npos) {
      return true;
    }

    const std::string impl = launcher_to_lower_ascii(name);
    return impl.empty() || impl == "dds" || impl == "ddsc" || impl == "ddsr";
  };

  if (!valid_dds_impl(proxy.dds_impl)) {
    launcher_set_error(error_msg, "proxy.dds_impl must be 'dds', 'ddsc', or 'ddsr'.");
    return false;
  }

  if (proxy.bridge.has_value()) {
    const auto& br = *proxy.bridge;

    if (br.domain_id < 0 || br.domain_id > 255) {
      launcher_set_error(error_msg, "proxy.bridge.domain_id must be in [0, 255].");
      return false;
    }

    if (proxy.direct) {
      launcher_set_error(error_msg, "proxy.bridge cannot be enabled when proxy.direct is true.");
      return false;
    }

    if (br.domain_id == proxy.domain_id) {
      launcher_set_error(error_msg, "proxy.bridge.domain_id cannot equal proxy.domain_id (loop risk).");
      return false;
    }

    if (!valid_dds_impl(br.dds_impl)) {
      launcher_set_error(error_msg, "proxy.bridge.dds_impl must be 'dds', 'ddsc', or 'ddsr'.");
      return false;
    }

    if (br.buf_size < 0 || br.mtu_size < 0) {
      launcher_set_error(error_msg, "proxy.bridge.buf_size and mtu_size must be >= 0.");
      return false;
    }
  }

  if (proxy.iox_strategy < 1 || proxy.iox_strategy > 4) {
    launcher_set_error(error_msg, "proxy.iox_strategy must be in [1, 4].");
    return false;
  }

  const double max_packet_bytes = proxy.max_packet_size * 1024.0 * 1024.0;

  if (!std::isfinite(max_packet_bytes) || max_packet_bytes < 0.0 ||
      max_packet_bytes >= std::ldexp(1.0, std::numeric_limits<size_t>::digits)) {
    launcher_set_error(error_msg, "proxy.max_packet_size must be a finite value in valid MiB range.");
    return false;
  }

  return true;
}

static std::string serialize_host_spec(
    const Launcher::Config& config, const std::string& key, const std::vector<const LauncherDagNode*>& members,
    const Launcher::GroupSpec* group, const LauncherSharedHosts& shared_hosts,
    const std::unordered_map<std::string_view, const LauncherScheduler::Config*>& scheduler_groups) {
  const auto& first = config.modules[members.front()->order];
  const bool single = members.size() == 1U;
  const auto scheduler = single
                             ? launcher_resolve_scheduler_config(config.scheduler, first.scheduler, first.name, group)
                             : launcher_resolve_scheduler_config(config.scheduler, std::nullopt, key, group);
  nlohmann::ordered_json root;
  root["name"] = key;
  root["plugin_dirs"] = config.plugin_dirs;
  const bool shared = shared_hosts.find(first.group) != shared_hosts.end();
  const uint32_t base_stop_ms = (shared && group != nullptr && group->policy.stop_timeout_ms > 0U)
                                    ? group->policy.stop_timeout_ms
                                    : config.stop_timeout_ms;
  const uint32_t base_start_ms = (shared && group != nullptr && group->policy.start_timeout_ms > 0U)
                                     ? group->policy.start_timeout_ms
                                     : config.start_timeout_ms;
  root["stop_timeout_ms"] = single && first.policy.stop_timeout_ms > 0U ? first.policy.stop_timeout_ms : base_stop_ms;
  root["start_timeout_ms"] =
      single && first.policy.start_timeout_ms > 0U ? first.policy.start_timeout_ms : base_start_ms;
  root["scheduler"] = scheduler;

  const auto& process_name = !shared ? first.process_name : shared_hosts.at(first.group).process_name;

  if (!process_name.empty()) {
    root["process_name"] = process_name;
  }

  std::unordered_set<std::string_view> names;
  std::unordered_set<std::string_view> scheduler_names;

  for (const auto* node : members) {
    names.insert(node->name);
    const auto& name = config.modules[node->order].scheduler_group;

    if (!name.empty() && scheduler_names.insert(name).second) {
      root["scheduler_groups"].push_back(*scheduler_groups.at(name));
    }
  }

  auto local_deps = [&names](const std::vector<std::string>& deps) {
    auto items = nlohmann::ordered_json::array();

    for (const auto& dep : deps) {
      if (names.count(dep) != 0U) {
        items.push_back(dep);
      }
    }

    return items;
  };

  auto& mods = root["modules"];

  for (const auto* node : members) {
    const auto& mod = config.modules[node->order];
    nlohmann::ordered_json m;
    m["name"] = mod.name;
    m["lib"] = mod.lib;
    m["class"] = mod.class_name;
    m["group"] = mod.group;
    m["required"] = mod.required;
    m["priority"] = mod.priority;
    m["period_ms"] = mod.period_ms;
    m["delay_ms"] = single ? 0U : mod.delay_ms;
    m["stop_timeout_ms"] = mod.policy.stop_timeout_ms;
    m["start_timeout_ms"] = mod.policy.start_timeout_ms;
    m["watchdog_ms"] = mod.policy.watchdog_ms;
    m["depends_on"] = local_deps(node->deps);
    m["after"] = local_deps(node->soft_deps);
    m["params_json"] = mod.params_json;
    m["remaps"] = mod.remaps;

    if (!mod.scheduler_group.empty()) {
      m["scheduler_group"] = mod.scheduler_group;
    } else if (!single && mod.scheduler.has_value() && mod.scheduler->dedicated) {
      m["scheduler"] = launcher_resolve_scheduler_config(scheduler, mod.scheduler, mod.name);
    }

    mods.push_back(std::move(m));
  }

  return root.dump();
}

static bool validate_name(const std::string& name, const char* kind, size_t max_size, std::string* error_msg) {
  if VUNLIKELY (name.empty()) {
    launcher_set_error(error_msg, std::string(kind) + " name cannot be empty.");
    return false;
  }

  if VUNLIKELY (name.size() > max_size) {
    launcher_set_error(error_msg, std::string(kind) + " name '" + name + "' exceeds maximum length of " +
                                      std::to_string(max_size) + " bytes.");
    return false;
  }

  if VUNLIKELY (launcher_has_reserved_prefix(name)) {
    launcher_set_error(error_msg,
                       std::string(kind) + " name '" + name + "' cannot use reserved prefix 'group:' or 'unit:'.");
    return false;
  }

  if VUNLIKELY (name.front() == '-' || name.find(',') != std::string::npos ||
                Helpers::trim_string_view(name).size() != name.size()) {
    launcher_set_error(error_msg, std::string(kind) + " name '" + name +
                                      "' cannot start with '-', contain ',' or have surrounding whitespace.");
    return false;
  }

  return true;
}

static bool validate_start_groups(const Launcher::Config& config, const launcher::TransportOpts& tr,
                                  std::string* error_msg) {
  if (config.start_groups.empty()) {
    return true;
  }

  if (config.start_timeout_ms == 0U || config.start_groups.size() > launcher::kMaxUnitListSize) {
    launcher_set_error(error_msg, "launcher.start_groups requires a positive startup timeout and at most " +
                                      std::to_string(launcher::kMaxUnitListSize) + " targets.");
    return false;
  }

  if (!config.transport.status_url.empty() || !config.transport.control_url.empty()) {
    launcher_set_error(error_msg,
                       "Use url_prefix instead of fixed status_url or control_url with launcher.start_groups.");
    return false;
  }

  for (const auto& [instance, group] : config.start_groups) {
    if (!validate_name(instance, "Target instance", launcher::kMaxNameSize, error_msg) ||
        !validate_name(group, "Target group", launcher::kMaxNameSize - kLauncherGroupPrefix.size(), error_msg)) {
      return false;
    }

    int32_t pid = 0;

    if (launcher_parse_decimal_pid(instance, pid)) {
      launcher_set_error(error_msg, "launcher.start_groups requires an instance name, not a PID: " + instance);
      return false;
    }

    if (instance == config.name) {
      launcher_set_error(error_msg,
                         "launcher.start_groups requires a different instance name, got '" + instance + "'.");
      return false;
    }

    if (!launcher::validate_instance_urls(tr, instance, error_msg)) {
      return false;
    }
  }

  return true;
}

struct LauncherUnitMeta final {
  const std::string& name;
  const std::string& group;
  bool enabled{true};
  bool is_module{true};
  Launcher::UnitMode mode{Launcher::UnitMode::kPlugin};
  uint16_t priority{MessageLoop::kNormalPriority};
  size_t order{0U};
  const std::vector<std::string>& raw_deps;
  const std::vector<std::string>& raw_after;
  std::vector<std::string> deps;
  std::vector<std::string> soft_deps;
};

static void apply_unit_exclusions(const std::vector<LauncherUnitMeta>& units,
                                  const std::unordered_map<std::string, size_t>& indices,
                                  const std::vector<std::string>& excluded, std::unordered_set<std::string>& selected,
                                  std::vector<LauncherSelection>* selection) {
  std::vector<std::vector<size_t>> dependents(units.size());

  for (const auto& unit : units) {
    for (const auto& dep : unit.deps) {
      dependents[indices.at(dep)].push_back(unit.order);
    }
  }

  std::queue<size_t> pending;
  auto skip = [&pending, &selected, &units, selection](size_t index, std::string_view source) {
    if (selected.erase(units[index].name) == 0U) {
      return;
    }

    pending.push(index);

    if (selection) {
      auto& item = (*selection)[index];
      item.reason = source.empty() ? "skip" : "skipped_dependency";
      item.source = source;
    }
  };

  for (const auto& name : excluded) {
    skip(indices.at(name), {});
  }

  while (!pending.empty()) {
    const auto index = pending.front();
    pending.pop();

    for (const auto child : dependents[index]) {
      skip(child, units[index].name);
    }
  }
}

static bool add_shared_member(LauncherSharedHost& host, const Launcher::Config& config,
                              const Launcher::GroupSpec& group, const Launcher::ModuleSpec& mod,
                              std::string* error_msg) {
  const auto& defaults = group.policy;
  const auto& policy = mod.policy;

  if (host.members == 0U) {
    host.key = "group:" + group.name;
    host.policy = Launcher::ProcessPolicy{defaults};
    host.policy.stop_timeout_ms = 0U;
    host.policy_source = defaults.restart != Launcher::RestartPolicy::kNo || defaults.watchdog_ms > 0U
                             ? "group '" + group.name + "'"
                             : "default";
    host.limits_source = defaults.limits.enabled() ? "group '" + group.name + "'" : "none";
  }

  if (!mod.process_name.empty()) {
    if (host.process_name.empty()) {
      host.process_name = mod.process_name;
    } else if VUNLIKELY (host.process_name != mod.process_name) {
      launcher_set_error(error_msg, "Conflicting process_name values in group '" + group.name + "'.");
      return false;
    }
  }

  if VUNLIKELY (defaults.restart == Launcher::RestartPolicy::kNo &&
                host.policy.restart != Launcher::RestartPolicy::kNo && policy.restart != Launcher::RestartPolicy::kNo &&
                !launcher_same_restart_policy(host.policy, policy)) {
    launcher_set_error(error_msg, "Conflicting restart policies in group '" + group.name +
                                      "'. Set restart, max_restarts and restart_delay_ms on [[group]].");
    return false;
  }

  if VUNLIKELY (!defaults.limits.enabled() && host.policy.limits.enabled() && policy.limits.enabled() &&
                !launcher_same_resource_limit(host.policy.limits, policy.limits)) {
    launcher_set_error(
        error_msg, "Conflicting resource limits in group '" + group.name + "'. Set shared limits on [group.limits].");
    return false;
  }

  ++host.members;
  host.uses_named |= !mod.scheduler_group.empty();
  host.uses_default |= mod.scheduler_group.empty() && (!mod.scheduler || !mod.scheduler->dedicated);
  const uint32_t default_stop_ms = defaults.stop_timeout_ms > 0U ? defaults.stop_timeout_ms : config.stop_timeout_ms;
  const uint32_t default_start_ms =
      defaults.start_timeout_ms > 0U ? defaults.start_timeout_ms : config.start_timeout_ms;
  const uint64_t stop_ms = policy.stop_timeout_ms > 0U ? policy.stop_timeout_ms : default_stop_ms;
  host.policy.stop_timeout_ms = static_cast<uint32_t>(
      std::min<uint64_t>(host.policy.stop_timeout_ms + stop_ms, std::numeric_limits<uint32_t>::max()));
  host.policy.start_timeout_ms =
      std::max(host.policy.start_timeout_ms, policy.start_timeout_ms > 0U ? policy.start_timeout_ms : default_start_ms);

  const bool use_watchdog =
      policy.watchdog_ms > 0U && (host.policy.watchdog_ms == 0U || policy.watchdog_ms < host.policy.watchdog_ms);
  const bool use_restart =
      host.policy.restart == Launcher::RestartPolicy::kNo && policy.restart != Launcher::RestartPolicy::kNo;

  if (use_restart || use_watchdog) {
    const bool mixed =
        host.policy.restart != Launcher::RestartPolicy::kNo || (host.policy.watchdog_ms > 0U && !use_watchdog);
    host.policy_source = mixed ? "mixed" : "unit '" + mod.name + "'";
  }

  if (use_restart) {
    host.policy.restart = policy.restart;
    host.policy.max_restarts = policy.max_restarts;
    host.policy.restart_delay_ms = policy.restart_delay_ms;
  }

  if (!host.policy.limits.enabled() && policy.limits.enabled()) {
    host.policy.limits = Launcher::ResourceLimit{policy.limits};
    host.limits_source = "unit '" + mod.name + "'";
  }

  if (use_watchdog) {
    host.policy.watchdog_ms = policy.watchdog_ms;
  }

  return true;
}

static bool validate_module_runtime(const Launcher::ModuleSpec& mod, Launcher::UnitMode eff_mode,
                                    const LauncherScheduler::Config& base_sched, std::string* error_msg) {
  std::optional<LauncherScheduler::Config> resolved;

  if (mod.scheduler) {
    resolved = launcher_resolve_scheduler_config(base_sched, mod.scheduler, mod.name);

    if (!launcher_validate_scheduler_config(*resolved, error_msg)) {
      return false;
    }
  }

  const auto& eff_sched = resolved ? *resolved : base_sched;

  if VUNLIKELY (eff_sched.mode == LauncherScheduler::Mode::kDeterministic && mod.period_ms > 0U) {
    launcher_set_error(error_msg,
                       "Module '" + mod.name +
                           "' cannot set period_ms > 0 under deterministic scheduler (use scheduler.tick_ms or "
                           "step()).");
    return false;
  }

  if VUNLIKELY (eff_mode == Launcher::UnitMode::kProcess && eff_sched.mode == LauncherScheduler::Mode::kDeterministic &&
                eff_sched.tick_ms == 0U) {
    launcher_set_error(error_msg,
                       "Process-mode module '" + mod.name +
                           "' uses deterministic scheduler with tick_ms = 0; set tick_ms > 0 for remote process "
                           "execution.");
    return false;
  }

  if VUNLIKELY (eff_mode == Launcher::UnitMode::kProcess && mod.params_json.size() >= kLauncherMaxHostSpecBytes) {
    launcher_set_error(error_msg, "Module '" + mod.name + "' params_json exceeds 4 MiB host specification limit.");
    return false;
  }

  if (mod.params_json == "{}") {
    return true;
  }

  const auto params = nlohmann::ordered_json::parse(mod.params_json, nullptr, false);

  if VUNLIKELY (!params.is_object()) {
    launcher_set_error(error_msg, "Module '" + mod.name + "' params_json must be a valid JSON object.");
    return false;
  }

  if VUNLIKELY (!launcher_valid_routines(params, eff_sched)) {
    launcher_set_error(error_msg, "Module '" + mod.name +
                                      "' has invalid params.launcher_routines. "
                                      "Requires C++20 coroutines, a FIFO or priority queue, priority 1..65535 "
                                      "and a valid multi worker when binding.");
    return false;
  }

  return true;
}

bool launcher_validate_config(const Launcher::Config& config, const Launcher::Filter& filter, std::string* error_msg,
                              bool is_managed_host, const LauncherPlan& plan) {
  if VUNLIKELY (config.name.empty()) {
    launcher_set_error(error_msg, "Launcher instance name must not be empty.");
    return false;
  }

  if VUNLIKELY (config.name.front() == '-') {
    launcher_set_error(error_msg, "Launcher instance name cannot start with '-'.");
    return false;
  }

  if VUNLIKELY (config.name.size() > launcher::kMaxNameSize) {
    launcher_set_error(error_msg, "Launcher instance name exceeds maximum length of " +
                                      std::to_string(launcher::kMaxNameSize) + " bytes.");
    return false;
  }

  bool native_intra = false;

  if (!is_managed_host) {
    const auto raw = launcher::to_raw_transport_opts(config.transport);

    if (!launcher::validate_transport_opts(raw, config.name, error_msg)) {
      return false;
    }

    if (!launcher::validate_full_channel_url(config.log_center_url, "launcher.log_center_url", error_msg)) {
      return false;
    }

    const auto tr = launcher::normalize_transport_opts(raw);

    if (!validate_start_groups(config, tr, error_msg)) {
      return false;
    }

    const auto notify_url = tr.notify_url.empty()
                                ? launcher::make_notify_url(tr, std::string(launcher::kNotifySessionBytes * 2U, '0'))
                                : tr.notify_url;
    native_intra = launcher::resolve_channel_scheme(notify_url, tr) == "intra" ||
                   Url::inspect_transport(notify_url, tr.scheme).scheme == "intra";
  }

  if (!validate_proxy_config(config.proxy, error_msg)) {
    return false;
  }

  static constexpr uint64_t kMaxMemoryMiB =
      static_cast<uint64_t>(std::numeric_limits<size_t>::max()) / (1024ULL * 1024ULL);

  auto validate_limits = [error_msg](const auto& spec, const char* kind) {
    const auto& limits = spec.policy.limits;

    if VUNLIKELY (limits.memory_mb > kMaxMemoryMiB) {
      launcher_set_error(error_msg,
                         std::string(kind) + " '" + spec.name + "' limits.memory_mb overflows host memory byte limit.");
      return false;
    }

    return launcher_validate_cpus(limits.cpus, error_msg);
  };

  if (!launcher_validate_scheduler_config(config.scheduler, error_msg)) {
    return false;
  }

  std::unordered_map<std::string_view, const LauncherScheduler::Config*> scheduler_groups;
  scheduler_groups.reserve(config.scheduler_groups.size());

  for (const auto& sched : config.scheduler_groups) {
    if VUNLIKELY (sched.name.empty() || sched.name.size() > launcher::kMaxNameSize) {
      launcher_set_error(
          error_msg, "Scheduler group name must contain 1 to " + std::to_string(launcher::kMaxNameSize) + " bytes.");
      return false;
    }

    if VUNLIKELY (!scheduler_groups.emplace(sched.name, &sched).second) {
      launcher_set_error(error_msg, "Duplicate scheduler group name: " + sched.name);
      return false;
    }

    if (!launcher_validate_scheduler_config(sched, error_msg)) {
      return false;
    }
  }

  std::unordered_map<std::string_view, LauncherScheduler::Config> group_schedulers;
  auto base_scheduler = [&config, &scheduler_groups, &group_schedulers](const Launcher::ModuleSpec& mod,
                                                                        bool host) -> const LauncherScheduler::Config& {
    if (!mod.scheduler_group.empty()) {
      return *scheduler_groups.at(mod.scheduler_group);
    }

    if (host) {
      const auto it = group_schedulers.find(mod.group);
      if (it != group_schedulers.end()) {
        return it->second;
      }
    }

    return config.scheduler;
  };

  std::unordered_map<std::string_view, const Launcher::GroupSpec*> declared_groups;
  declared_groups.reserve(config.groups.size());

  static constexpr size_t kMaxGroupNameSize = launcher::kMaxNameSize - kLauncherGroupPrefix.size();

  for (const auto& grp : config.groups) {
    if (!validate_name(grp.name, "Group", kMaxGroupNameSize, error_msg)) {
      return false;
    }

    if VUNLIKELY (!declared_groups.emplace(grp.name, &grp).second) {
      launcher_set_error(error_msg, "Duplicate group name: " + grp.name);
      return false;
    }

    if (!validate_limits(grp, "Group")) {
      return false;
    }

    if (grp.scheduler.has_value()) {
      auto& grp_sched = group_schedulers[grp.name];
      grp_sched = launcher_resolve_scheduler_config(config.scheduler, grp.scheduler, grp.name);

      if (!launcher_validate_scheduler_config(grp_sched, error_msg)) {
        return false;
      }
    }
  }

  std::vector<LauncherUnitMeta> all_units;
  all_units.reserve(config.modules.size() + config.processes.size());
  std::unordered_map<std::string, size_t> unit_index;
  std::unordered_set<std::string> known_groups;

  for (const auto& grp : config.groups) {
    known_groups.insert(grp.name);
  }

  const auto valid_mode = [](Launcher::UnitMode mode) {
    return mode == Launcher::UnitMode::kPlugin || mode == Launcher::UnitMode::kProcess;
  };

  if VUNLIKELY (filter.mode && !valid_mode(*filter.mode)) {
    launcher_set_error(error_msg, "Invalid module mode in filter.");
    return false;
  }

  for (const auto& mod : config.modules) {
    if VUNLIKELY (!valid_mode(mod.mode)) {
      launcher_set_error(error_msg, "Invalid mode for module '" + mod.name + "'.");
      return false;
    }

    if (!mod.group.empty()) {
      if (!validate_name(mod.group, "Group", kMaxGroupNameSize, error_msg)) {
        return false;
      }

      known_groups.insert(mod.group);
    }
  }

  for (const auto& proc : config.processes) {
    if (!proc.group.empty()) {
      if (!validate_name(proc.group, "Group", kMaxGroupNameSize, error_msg)) {
        return false;
      }

      known_groups.insert(proc.group);
    }
  }

  for (const auto& mod : config.modules) {
    if (!validate_name(mod.name, "Module", launcher::kMaxNameSize, error_msg)) {
      return false;
    }

    if VUNLIKELY (known_groups.find(mod.name) != known_groups.end()) {
      launcher_set_error(error_msg, "Module name '" + mod.name + "' conflicts with group name '" + mod.name + "'.");
      return false;
    }

    if VUNLIKELY (mod.lib.empty()) {
      launcher_set_error(error_msg, "Module '" + mod.name + "' requires a non-empty 'lib'.");
      return false;
    }

    if VUNLIKELY (mod.priority == 0U) {
      launcher_set_error(error_msg, "Module '" + mod.name + "' priority must be >= 1.");
      return false;
    }

    const Launcher::UnitMode eff_mode = filter.mode.value_or(mod.mode);

    if VUNLIKELY (eff_mode == Launcher::UnitMode::kProcess && mod.process_name.find('\0') != std::string::npos) {
      launcher_set_error(error_msg, "Module '" + mod.name + "' process_name cannot contain a null byte.");
      return false;
    }

    if (!mod.scheduler_group.empty()) {
      if VUNLIKELY (mod.scheduler.has_value()) {
        launcher_set_error(error_msg, "Module '" + mod.name + "' cannot specify both scheduler_group and scheduler.");
        return false;
      }

      if VUNLIKELY (scheduler_groups.find(mod.scheduler_group) == scheduler_groups.end()) {
        launcher_set_error(
            error_msg, "Module '" + mod.name + "' references unknown scheduler_group '" + mod.scheduler_group + "'.");
        return false;
      }
    }

    if VUNLIKELY (eff_mode == Launcher::UnitMode::kPlugin && mod.scheduler.has_value() && !mod.scheduler->dedicated) {
      launcher_set_error(error_msg, "Plugin module '" + mod.name +
                                        "' specifies a per-module scheduler table without dedicated = true.");
      return false;
    }

    if (!validate_limits(mod, "Module")) {
      return false;
    }

    const auto& base_sched = base_scheduler(mod, eff_mode == Launcher::UnitMode::kProcess);

    if (!validate_module_runtime(mod, eff_mode, base_sched, error_msg)) {
      return false;
    }

    const auto dgit = declared_groups.find(mod.group);
    const bool grp_enabled = (dgit == declared_groups.end()) || dgit->second->enabled;

    const size_t idx = all_units.size();

    if VUNLIKELY (!unit_index.emplace(mod.name, idx).second) {
      launcher_set_error(error_msg, "Duplicate unit name: " + mod.name);
      return false;
    }

    const bool eff_enabled = mod.enabled && grp_enabled;

    all_units.push_back(LauncherUnitMeta{
        mod.name, mod.group, eff_enabled, true, eff_mode, mod.priority, idx, mod.depends_on, mod.after, {}, {}});
  }

  for (const auto& proc : config.processes) {
    if (!validate_name(proc.name, "Process", launcher::kMaxNameSize, error_msg) || !validate_limits(proc, "Process")) {
      return false;
    }

    if VUNLIKELY (known_groups.find(proc.name) != known_groups.end()) {
      launcher_set_error(error_msg, "Process name '" + proc.name + "' conflicts with group name '" + proc.name + "'.");
      return false;
    }

    if VUNLIKELY (proc.cmd.empty()) {
      launcher_set_error(error_msg, "Process '" + proc.name + "' requires a non-empty 'cmd'.");
      return false;
    }

    const size_t idx = all_units.size();

    if VUNLIKELY (!unit_index.emplace(proc.name, idx).second) {
      launcher_set_error(error_msg, "Duplicate unit name: " + proc.name);
      return false;
    }

    bool eff_enabled = proc.enabled;

    if (!proc.group.empty()) {
      auto dgit = declared_groups.find(proc.group);

      if (dgit != declared_groups.end() && !dgit->second->enabled) {
        eff_enabled = false;
      }
    }

    all_units.push_back(LauncherUnitMeta{proc.name,
                                         proc.group,
                                         eff_enabled,
                                         false,
                                         Launcher::UnitMode::kProcess,
                                         MessageLoop::kNormalPriority,
                                         idx,
                                         proc.depends_on,
                                         proc.after,
                                         {},
                                         {}});
  }

  std::unordered_map<std::string_view, std::vector<size_t>> group_members;

  for (const auto& u : all_units) {
    if (!u.group.empty()) {
      group_members[u.group].push_back(u.order);
    }
  }

  auto expand_group_closure = [&known_groups, &declared_groups, &group_members, &unit_index, &all_units, error_msg](
                                  const std::string& owner_label, const std::string& owner_group,
                                  const std::string& root_group, bool is_hard,
                                  std::vector<size_t>& out_targets) -> bool {
    if VUNLIKELY (known_groups.find(root_group) == known_groups.end()) {
      launcher_set_error(error_msg, owner_label + " references unknown group '" + root_group + "'.");
      return false;
    }

    std::queue<std::string> pending_groups;
    std::unordered_set<std::string> visited_groups;
    pending_groups.push(root_group);
    visited_groups.insert(root_group);

    while (!pending_groups.empty()) {
      const std::string gname = std::move(pending_groups.front());
      pending_groups.pop();

      if VUNLIKELY (gname == owner_group && (is_hard || gname == root_group)) {
        std::string msg = owner_label;
        msg.append(" has a dependency cycle through group '").append(gname).append("'.");
        launcher_set_error(error_msg, msg);
        return false;
      }

      auto dgit = declared_groups.find(gname);

      if (is_hard && dgit != declared_groups.end() && !dgit->second->enabled) {
        std::string msg = owner_label;
        msg.append(" depends on disabled group '").append(gname).append("'.");
        launcher_set_error(error_msg, msg);
        return false;
      }

      if (dgit != declared_groups.end() && !dgit->second->enabled) {
        continue;
      }

      auto mit = group_members.find(gname);

      if (mit != group_members.end()) {
        const size_t before = out_targets.size();

        for (const size_t index : mit->second) {
          if (all_units[index].enabled) {
            out_targets.push_back(index);
          }
        }

        if (!is_hard) {
          continue;
        }

        if VUNLIKELY (out_targets.size() == before) {
          std::string msg = owner_label;
          msg.append(" depends on group '").append(gname).append("' whose members are all disabled.");
          launcher_set_error(error_msg, msg);
          return false;
        }
      }

      if (dgit == declared_groups.end()) {
        continue;
      }

      auto enqueue_dep = [&gname, &known_groups, &unit_index, &all_units, &out_targets, &visited_groups,
                          &pending_groups, error_msg](const std::string& dep_target, bool dep_is_hard) -> bool {
        const auto unit = unit_index.find(dep_target);
        std::string next_group;

        if (Helpers::has_startwith(dep_target, kLauncherGroupPrefix)) {
          next_group = dep_target.substr(kLauncherGroupPrefix.size());
        } else if (unit != unit_index.end()) {
          const auto& target_unit = all_units[unit->second];

          if (dep_is_hard && !target_unit.enabled) {
            std::string msg = "Group '";
            msg.append(gname).append("' depends on disabled unit '").append(dep_target).append("'.");
            launcher_set_error(error_msg, msg);
            return false;
          }

          if (target_unit.enabled) {
            out_targets.push_back(unit->second);
          }

          return true;
        } else if (known_groups.find(dep_target) != known_groups.end()) {
          next_group = dep_target;
        } else {
          return true;
        }

        if (!next_group.empty() && visited_groups.insert(next_group).second) {
          pending_groups.push(std::move(next_group));
        }

        return true;
      };

      for (const auto& dep : dgit->second->depends_on) {
        if (!enqueue_dep(dep, is_hard)) {
          return false;
        }
      }

      if (!is_hard) {
        for (const auto& dep : dgit->second->after) {
          if (!enqueue_dep(dep, false)) {
            return false;
          }
        }
      }
    }

    return true;
  };

  auto resolve_target = [&known_groups, &unit_index, &expand_group_closure, error_msg](
                            const std::string& owner_label, const std::string& owner_group, const std::string& target,
                            bool is_hard, std::vector<size_t>& out_targets) -> bool {
    if (Helpers::has_startwith(target, kLauncherGroupPrefix)) {
      return expand_group_closure(owner_label, owner_group, target.substr(kLauncherGroupPrefix.size()), is_hard,
                                  out_targets);
    }

    const auto unit = unit_index.find(target);

    if (unit != unit_index.end()) {
      out_targets.push_back(unit->second);
      return true;
    }

    if (known_groups.find(target) != known_groups.end()) {
      return expand_group_closure(owner_label, owner_group, target, is_hard, out_targets);
    }

    if (is_hard) {
      launcher_set_error(error_msg, owner_label + " depends on unknown unit or group '" + target + "'.");
      return false;
    }

    launcher_set_error(error_msg, owner_label + " specifies unknown 'after' unit or group '" + target + "'.");
    return false;
  };

  auto declared_group = [&declared_groups](std::string_view name) -> const Launcher::GroupSpec* {
    if (Helpers::has_startwith(name, kLauncherGroupPrefix)) {
      name.remove_prefix(kLauncherGroupPrefix.size());
    }

    const auto it = declared_groups.find(name);
    return it == declared_groups.end() ? nullptr : it->second;
  };

  std::vector<size_t> targets;
  std::vector<LauncherDagNode> group_dag_nodes;
  group_dag_nodes.reserve(config.groups.size());

  for (size_t gi = 0; gi < config.groups.size(); ++gi) {
    const auto& grp = config.groups[gi];

    if (!grp.enabled) {
      continue;
    }

    const std::string glabel = "Group '" + grp.name + "'";
    const bool empty_group = group_members.count(grp.name) == 0U;
    LauncherDagNode gnode;

    auto collect_group_edge = [&resolve_target, &glabel, &grp, &targets, &declared_group, &group_members, empty_group,
                               &gnode](const std::string& dep, bool is_hard) -> bool {
      targets.clear();

      if (!resolve_target(glabel, grp.name, dep, is_hard, targets)) {
        return false;
      }

      const auto* target = declared_group(dep);

      if (empty_group && target && target->enabled && group_members.count(target->name) == 0U) {
        (is_hard ? gnode.deps : gnode.soft_deps).push_back(target->name);
      }

      return true;
    };

    for (const auto& dep : grp.depends_on) {
      if (!collect_group_edge(dep, true)) {
        return false;
      }
    }

    for (const auto& dep : grp.after) {
      if (!collect_group_edge(dep, false)) {
        return false;
      }
    }

    if (empty_group) {
      gnode.name = grp.name;
      gnode.order = gi;
      group_dag_nodes.push_back(std::move(gnode));
    }
  }

  if (!group_dag_nodes.empty()) {
    const auto gdag = launcher_compute_topological_order(group_dag_nodes, "group");

    if VUNLIKELY (!gdag.ok) {
      launcher_set_error(error_msg, "Group dependency cycle: " + gdag.error);
      return false;
    }
  }

  std::vector<size_t> seen(all_units.size(), all_units.size());

  for (auto& u : all_units) {
    if (!u.enabled) {
      continue;
    }

    const auto* group = declared_group(u.group);
    const std::string ulabel = "Unit '" + u.name + "'";
    const std::string glabel = group ? "Group '" + u.group + "'" : "";

    for (const bool hard : {true, false}) {
      auto append = [&u, hard, &resolve_target, &targets, &seen, &all_units](const std::string& label,
                                                                             const std::string& dep) {
        targets.clear();

        if (!resolve_target(label, u.group, dep, hard, targets)) {
          return false;
        }

        auto& out = hard ? u.deps : u.soft_deps;

        for (const size_t index : targets) {
          if (seen[index] != u.order) {
            seen[index] = u.order;
            out.push_back(all_units[index].name);
          }
        }

        return true;
      };

      auto collect = [hard, &append, &declared_group, &group_members](const std::string& label,
                                                                      const std::vector<std::string>& deps,
                                                                      const std::vector<std::string>& after) {
        for (const auto& dep : deps) {
          if (!hard) {
            const auto* target = declared_group(dep);

            if (!target || group_members.count(target->name) != 0U) {
              continue;
            }
          }

          if (!append(label, dep)) {
            return false;
          }
        }

        return hard || std::all_of(after.begin(), after.end(),
                                   [&append, &label](const std::string& dep) { return append(label, dep); });
      };

      if (!collect(ulabel, u.raw_deps, u.raw_after) || (group && !collect(glabel, group->depends_on, group->after))) {
        return false;
      }
    }
  }

  for (const auto& name : filter.only) {
    if VUNLIKELY (unit_index.find(name) == unit_index.end()) {
      launcher_set_error(error_msg, "Filter --only references unknown unit '" + name + "'.");
      return false;
    }
  }

  for (const auto& name : filter.skip) {
    if VUNLIKELY (unit_index.find(name) == unit_index.end()) {
      launcher_set_error(error_msg, "Filter --skip references unknown unit '" + name + "'.");
      return false;
    }
  }

  std::unordered_set<std::string> selected;
  const bool select_all = filter.only.empty() && filter.groups.empty();
  auto* selection = plan.selection;

  if (selection) {
    selection->clear();
    selection->reserve(all_units.size());

    for (const auto& u : all_units) {
      auto& item = selection->emplace_back();
      item.name = u.name;
      item.reason = select_all ? "default" : "filtered";

      if (!u.enabled) {
        const auto* group = declared_group(u.group);
        item.reason = "disabled";

        if (group && !group->enabled) {
          item.reason = "disabled_group";
          item.source = u.group;
        }
      }
    }
  }

  if (select_all) {
    for (const auto& u : all_units) {
      if (u.enabled) {
        selected.insert(u.name);
      }
    }
  } else {
    std::queue<std::string> bfs;

    auto select = [&selected, &bfs, selection, &unit_index](const std::string& name, std::string_view reason,
                                                            std::string_view source) {
      const bool added = selected.insert(name).second;

      if (added) {
        bfs.push(name);
      }

      if (selection && (added || reason == "group")) {
        auto& item = (*selection)[unit_index.at(name)];

        if (added || item.reason == "group_dependency") {
          item.reason = reason;
          item.source = source;
        }
      }
    };

    for (const auto& name : filter.only) {
      select(name, "only", {});
    }

    for (const auto& gname : filter.groups) {
      targets.clear();

      if (!expand_group_closure("Filter --group", "", gname, true, targets)) {
        return false;
      }

      for (const size_t index : targets) {
        const auto& unit = all_units[index];
        select(unit.name, unit.group == gname ? "group" : "group_dependency", gname);
      }
    }

    while (!bfs.empty()) {
      const std::string cur = std::move(bfs.front());
      bfs.pop();
      const auto& meta = all_units[unit_index[cur]];

      if VUNLIKELY (!meta.enabled) {
        launcher_set_error(error_msg, "Selected unit or dependency '" + cur + "' is disabled.");
        return false;
      }

      for (const auto& dep : meta.deps) {
        select(dep, "dependency", cur);
      }
    }
  }

  if (!filter.skip.empty()) {
    apply_unit_exclusions(all_units, unit_index, filter.skip, selected, selection);
  }

  if VUNLIKELY (selected.empty() && (!filter.only.empty() || !filter.skip.empty() || !filter.groups.empty())) {
    launcher_set_error(error_msg, "No active units remain after applying the selection filters.");
    return false;
  }

  if VUNLIKELY (selected.size() > launcher::kMaxUnitListSize) {
    launcher_set_error(error_msg, "Active unit count (" + std::to_string(selected.size()) +
                                      ") exceeds protocol limit (" + std::to_string(launcher::kMaxUnitListSize) + ").");
    return false;
  }

  if (native_intra) {
    for (const auto& u : all_units) {
      if (selected.find(u.name) != selected.end() && (!u.is_module || u.mode == Launcher::UnitMode::kProcess)) {
        launcher_set_error(error_msg, "Effective 'intra://' notify channel cannot supervise cross-process unit '" +
                                          u.name + "'; use a cross-process prefix such as 'dds://' or 'shm2://'.");
        return false;
      }
    }
  }

  const auto autostart = [&declared_group](const LauncherUnitMeta& unit) {
    const auto* group = declared_group(unit.group);
    return group == nullptr || group->autostart;
  };
  std::vector<LauncherDagNode> active_nodes;
  active_nodes.reserve(selected.size());

  for (auto& u : all_units) {
    if (selected.find(u.name) == selected.end()) {
      continue;
    }

    if (selection) {
      (*selection)[u.order].selected = true;
    }

    const bool start = autostart(u);

    for (const auto& dep : u.deps) {
      if VUNLIKELY (selected.find(dep) == selected.end()) {
        launcher_set_error(error_msg,
                           "Active unit '" + u.name + "' depends on disabled or unknown unit '" + dep + "'.");
        return false;
      }

      if VUNLIKELY (start && !autostart(all_units[unit_index.at(dep)])) {
        launcher_set_error(error_msg, "Automatic unit '" + u.name + "' depends on standby unit '" + dep + "'.");
        return false;
      }
    }

    auto& soft = u.soft_deps;
    soft.erase(std::remove_if(soft.begin(), soft.end(),
                              [&selected](const std::string& dep) { return selected.find(dep) == selected.end(); }),
               soft.end());

    active_nodes.push_back({u.name, u.group, u.priority, u.order, std::move(u.deps), std::move(soft), {}, start});
  }

  const auto unit_dag = launcher_compute_topological_order(active_nodes, "unit");

  if (!unit_dag.ok) {
    launcher_set_error(error_msg, unit_dag.error);
    return false;
  }

  LauncherSharedHosts shared_hosts;
  std::unordered_map<std::string, std::vector<const LauncherDagNode*>> hosts;

  for (const size_t idx : unit_dag.topo_indices) {
    const auto& node = active_nodes[idx];
    const auto& unit = all_units[node.order];

    if (!unit.is_module || unit.mode != Launcher::UnitMode::kProcess) {
      continue;
    }

    const auto* group = declared_group(unit.group);
    const std::string* key = &unit.name;

    if (group && group->colocate) {
      auto& host = shared_hosts[unit.group];

      if (!add_shared_member(host, config, *group, config.modules[node.order], error_msg)) {
        return false;
      }

      key = &host.key;
    }

    if (plan.deployment || plan.host_specs != nullptr) {
      hosts[*key].push_back(&node);
    }
  }

  for (auto& [name, host] : shared_hosts) {
    host.policy.stop_timeout_ms =
        std::max(host.policy.stop_timeout_ms, declared_groups.at(name)->policy.stop_timeout_ms);
  }

  std::unordered_map<std::string, size_t> container_index;
  std::vector<LauncherDagNode> collapsed_nodes;
  collapsed_nodes.reserve(active_nodes.size());

  auto unit_container_key = [&all_units, &unit_index, &shared_hosts](const std::string& unit_name) -> std::string {
    const auto& meta = all_units[unit_index.at(unit_name)];

    if (meta.is_module && meta.mode == Launcher::UnitMode::kProcess) {
      const auto it = shared_hosts.find(meta.group);

      if (it != shared_hosts.end()) {
        return it->second.key;
      }
    }

    return "unit:" + unit_name;
  };

  for (const auto& node : active_nodes) {
    const auto& unit = all_units[node.order];

    if (unit.is_module && unit.mode == Launcher::UnitMode::kProcess) {
      const auto& mod = config.modules[node.order];
      const auto it = shared_hosts.find(mod.group);
      const bool shared = it != shared_hosts.end();

      if VUNLIKELY (shared && it->second.members > 1U && mod.scheduler && !mod.scheduler->dedicated) {
        launcher_set_error(error_msg, "Grouped module '" + mod.name + "' in group '" + mod.group +
                                          "' specifies a per-module scheduler table without dedicated = true.");
        return false;
      }

      const auto& limits = shared ? it->second.policy.limits : mod.policy.limits;

      if (!limits.cpus.empty()) {
        const auto& base_sched = base_scheduler(mod, true);
        const auto& cpus = mod.scheduler && mod.scheduler->cpus ? *mod.scheduler->cpus : base_sched.cpus;

        for (const uint32_t cpu : cpus) {
          if VUNLIKELY (std::find(limits.cpus.begin(), limits.cpus.end(), cpu) == limits.cpus.end()) {
            launcher_set_error(error_msg, "Module '" + mod.name + "' scheduler.cpus contains CPU " +
                                              std::to_string(cpu) + " outside host limits.cpus.");
            return false;
          }
        }
      }
    }

    auto key = unit_container_key(node.name);
    const auto [it, inserted] = container_index.try_emplace(key, collapsed_nodes.size());

    if (inserted) {
      collapsed_nodes.push_back({std::move(key), {}, node.priority, node.order, {}, {}, {}});
    }

    auto& container = collapsed_nodes[it->second];
    container.priority = std::max(container.priority, node.priority);

    for (const auto& dep : node.deps) {
      auto dep_key = unit_container_key(dep);

      if (dep_key != container.name) {
        container.deps.push_back(std::move(dep_key));
      }
    }

    for (const auto& dep : node.soft_deps) {
      auto dep_key = unit_container_key(dep);

      if (dep_key != container.name) {
        container.soft_deps.push_back(std::move(dep_key));
      }
    }
  }

  const auto collapsed_dag = launcher_compute_topological_order(collapsed_nodes, "container");

  if VUNLIKELY (!collapsed_dag.ok) {
    launcher_set_error(error_msg, "Grouping introduces an inter-group dependency cycle: " + collapsed_dag.error);
    return false;
  }

  for (const auto& [key, members] : hosts) {
    std::string spec;

    try {
      spec = serialize_host_spec(config, key, members, declared_group(members.front()->group), shared_hosts,
                                 scheduler_groups);
    } catch (const nlohmann::ordered_json::type_error& e) {
      launcher_set_error(error_msg, "Failed to serialize host specification for '" + key + "': " + e.what());
      return false;
    }

    if VUNLIKELY (spec.size() > kLauncherMaxHostSpecBytes) {
      launcher_set_error(error_msg, "Serialized host specification for '" + key + "' exceeds 4 MiB limit.");
      return false;
    }

    if (plan.host_specs != nullptr) {
      spec.push_back('\n');
      plan.host_specs->emplace(key, std::move(spec));
    }
  }

  if (plan.order != nullptr) {
    plan.order->clear();
    plan.order->reserve(unit_dag.topo_indices.size());

    for (const size_t idx : unit_dag.topo_indices) {
      if (plan.nodes != nullptr) {
        plan.order->push_back(active_nodes[idx].name);
      } else {
        plan.order->push_back(std::move(active_nodes[idx].name));
      }
    }
  }

  if (plan.containers != nullptr) {
    plan.containers->clear();
    plan.containers->reserve(collapsed_dag.topo_indices.size());

    for (const size_t idx : collapsed_dag.topo_indices) {
      plan.containers->push_back(std::move(collapsed_nodes[idx].name));
    }
  }

  if (plan.nodes != nullptr && plan.schedulers) {
    std::vector<std::pair<const LauncherSharedHost*, const LauncherScheduler::Config*>> shared(all_units.size());
    plan.nodes->clear();
    plan.nodes->reserve(active_nodes.size());

    for (const size_t idx : unit_dag.topo_indices) {
      auto& node = active_nodes[idx];
      const auto& unit = all_units[node.order];

      if (!unit.is_module) {
        continue;
      }

      const auto& mod = config.modules[node.order];
      const bool host = unit.mode == Launcher::UnitMode::kProcess;
      const auto it = host ? shared_hosts.find(mod.group) : shared_hosts.end();
      const auto* group = it == shared_hosts.end() ? nullptr : &it->second;
      const bool isolated = host && (group == nullptr || group->members == 1U);
      const bool dedicated = !isolated && mod.scheduler && mod.scheduler->dedicated;
      const auto& base = base_scheduler(mod, host);
      const auto mode = mod.scheduler ? mod.scheduler->mode.value_or(base.mode) : base.mode;

      if (mode == LauncherScheduler::Mode::kSingle || (dedicated && mode != LauncherScheduler::Mode::kDeterministic)) {
        continue;
      }

      if (isolated || dedicated) {
        node.deps.clear();
        node.soft_deps.clear();
      } else {
        auto& scheduler = shared[node.order];
        scheduler = {group, &base};
        launcher_filter_task_deps(node, [&shared, &unit_index, &scheduler](const std::string& dep) {
          return shared[unit_index.at(dep)] == scheduler;
        });
      }

      if (host) {
        node.group = group ? "host group \"" + mod.group + "\"" : "host unit \"" + mod.name + "\"";
      } else {
        node.group = "in-process";
      }

      if (dedicated) {
        node.scheduler = "dedicated \"" + mod.name;
      } else if (!mod.scheduler_group.empty()) {
        node.scheduler = "scheduler_group \"" + mod.scheduler_group;
      } else if (host && !isolated) {
        node.scheduler = "shared \"group:" + mod.group;
      } else {
        node.scheduler = "shared \"" + (isolated ? mod.name : base.name);
      }

      node.scheduler += "\" (";
      node.scheduler += launcher_to_string(mode);
      node.scheduler += ')';
      plan.nodes->push_back(std::move(node));
    }
  } else if (plan.nodes != nullptr) {
    *plan.nodes = std::move(active_nodes);
  }

  if (plan.shared_hosts) {
    *plan.shared_hosts = std::move(shared_hosts);
  }

  return true;
}

static bool scheduler_config_from_json(const nlohmann::ordered_json& obj, LauncherScheduler::Config& out,
                                       std::string* error_msg) {
  if VUNLIKELY (!obj.is_object()) {
    launcher_set_error(error_msg, "Host spec scheduler must be a JSON object.");
    return false;
  }

  out.name = obj.value("name", out.name);
  out.threads = obj.value("threads", out.threads);
  out.os_priority = obj.value("os_priority", out.os_priority);
  out.pin_workers = obj.value("pin_workers", out.pin_workers);
  out.tick_ms = obj.value("tick_ms", out.tick_ms);
  out.wheel_slots = obj.value("wheel_slots", out.wheel_slots);
  out.wheel_tick_ms = obj.value("wheel_tick_ms", out.wheel_tick_ms);

  const auto cpus = obj.find("cpus");

  if (cpus != obj.end()) {
    if VUNLIKELY (!cpus->is_array()) {
      launcher_set_error(error_msg, "Host spec scheduler.cpus must be an array of CPU IDs.");
      return false;
    }

    out.cpus.reserve(cpus->size());

    for (const auto& cpu : *cpus) {
      if VUNLIKELY (!cpu.is_number_unsigned() || cpu.get<uint64_t>() > std::numeric_limits<uint32_t>::max()) {
        launcher_set_error(error_msg, "Host spec scheduler.cpus must contain uint32 values.");
        return false;
      }

      out.cpus.push_back(cpu.get<uint32_t>());
    }
  }

  if VUNLIKELY (!launcher_parse_scheduler_mode(obj.value("mode", std::string("single")), out.mode) ||
                !launcher_parse_queue_type(obj.value("queue", std::string("normal")), out.queue) ||
                !launcher_parse_queue_strategy(obj.value("strategy", std::string("optimization")), out.strategy) ||
                !launcher_parse_os_policy(obj.value("os_policy", std::string("default")), out.os_policy)) {
    launcher_set_error(error_msg, "Invalid scheduler enum in host spec JSON.");
    return false;
  }

  return true;
}

bool launcher_deserialize_host_spec(std::string_view json_text, Launcher::Config& out_config,
                                    std::string& out_process_name, std::string* error_msg) {
  out_config = Launcher::Config{};
  out_config.proxy.enabled = false;

  try {
    const nlohmann::ordered_json root = nlohmann::ordered_json::parse(json_text);

    if VUNLIKELY (!root.is_object()) {
      launcher_set_error(error_msg, "Host spec root must be a JSON object.");
      return false;
    }

    out_config.name = root.value("name", std::string("vlink-launcher-host"));
    out_process_name = root.value("process_name", std::string{});
    out_config.stop_timeout_ms = root.value("stop_timeout_ms", 3000U);
    out_config.start_timeout_ms = root.value("start_timeout_ms", 10000U);

    if (root.contains("plugin_dirs") && root["plugin_dirs"].is_array()) {
      for (const auto& dir : root["plugin_dirs"]) {
        if (dir.is_string()) {
          out_config.plugin_dirs.push_back(dir.get<std::string>());
        }
      }
    }

    if (root.contains("scheduler") && !scheduler_config_from_json(root["scheduler"], out_config.scheduler, error_msg)) {
      return false;
    }

    const auto groups = root.find("scheduler_groups");

    if (groups != root.end()) {
      if VUNLIKELY (!groups->is_array()) {
        launcher_set_error(error_msg, "Host spec scheduler_groups must be an array.");
        return false;
      }

      out_config.scheduler_groups.reserve(groups->size());

      for (const auto& group : *groups) {
        if VUNLIKELY (!group.contains("name")) {
          launcher_set_error(error_msg, "Host spec scheduler group requires a name.");
          return false;
        }

        if (!scheduler_config_from_json(group, out_config.scheduler_groups.emplace_back(), error_msg)) {
          return false;
        }
      }
    }

    if VUNLIKELY (!root.contains("modules") || !root["modules"].is_array()) {
      launcher_set_error(error_msg, "Host spec requires 'modules' array.");
      return false;
    }

    for (const auto& item : root["modules"]) {
      if (!item.is_object()) {
        continue;
      }

      Launcher::ModuleSpec spec;
      spec.mode = Launcher::UnitMode::kPlugin;
      spec.name = item.value("name", std::string{});
      spec.lib = item.value("lib", std::string{});
      spec.class_name = item.value("class", std::string{});
      spec.group = item.value("group", std::string{});
      spec.scheduler_group = item.value("scheduler_group", std::string{});
      spec.required = item.value("required", false);
      spec.priority = item.value("priority", static_cast<uint16_t>(MessageLoop::kNormalPriority));
      spec.period_ms = item.value("period_ms", 0U);
      spec.delay_ms = item.value("delay_ms", 0U);
      spec.policy.stop_timeout_ms = item.value("stop_timeout_ms", 0U);
      spec.policy.start_timeout_ms = item.value("start_timeout_ms", 0U);
      spec.policy.watchdog_ms = item.value("watchdog_ms", 0U);
      spec.params_json = item.value("params_json", std::string("{}"));

      if (item.contains("depends_on") && item["depends_on"].is_array()) {
        for (const auto& dep : item["depends_on"]) {
          if (dep.is_string()) {
            spec.depends_on.push_back(dep.get<std::string>());
          }
        }
      }

      if (item.contains("after") && item["after"].is_array()) {
        for (const auto& dep : item["after"]) {
          if (dep.is_string()) {
            spec.after.push_back(dep.get<std::string>());
          }
        }
      }

      if (item.contains("remaps") && item["remaps"].is_object()) {
        for (auto it = item["remaps"].begin(); it != item["remaps"].end(); ++it) {
          if (it.value().is_string()) {
            spec.remaps.emplace(it.key(), it.value().get<std::string>());
          }
        }
      }

      if (item.contains("scheduler") && item["scheduler"].is_object()) {
        LauncherScheduler::Config dedicated_cfg;

        if (!scheduler_config_from_json(item["scheduler"], dedicated_cfg, error_msg)) {
          return false;
        }

        Launcher::SchedulerOverride ov;
        ov.dedicated = true;
        ov.mode = dedicated_cfg.mode;
        ov.queue = dedicated_cfg.queue;
        ov.strategy = dedicated_cfg.strategy;
        ov.threads = dedicated_cfg.threads;
        ov.os_policy = dedicated_cfg.os_policy;
        ov.os_priority = dedicated_cfg.os_priority;
        ov.cpus = std::move(dedicated_cfg.cpus);
        ov.pin_workers = dedicated_cfg.pin_workers;
        ov.tick_ms = dedicated_cfg.tick_ms;
        ov.wheel_slots = dedicated_cfg.wheel_slots;
        ov.wheel_tick_ms = dedicated_cfg.wheel_tick_ms;
        spec.scheduler = std::move(ov);
      }

      out_config.modules.push_back(std::move(spec));
    }

    return true;
  } catch (const std::exception& ex) {
    out_config = Launcher::Config{};
    launcher_set_error(error_msg, std::string("Host spec JSON error: ") + ex.what());
    return false;
  }
}

}  // namespace vlink
