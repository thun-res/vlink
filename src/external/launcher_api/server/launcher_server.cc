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
#include <vlink/base/condition_variable.h>
#include <vlink/base/deadline_timer.h>
#include <vlink/base/elapsed_timer.h>
#include <vlink/base/helpers.h>
#include <vlink/base/logger.h>
#include <vlink/base/message_loop.h>
#include <vlink/base/utils.h>
#include <vlink/base/uuid.h>
#ifdef VLINK_ENABLE_PROXY
#include <vlink/external/proxy_server.h>
#endif
//
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "./launcher_server_impl.h"

namespace vlink {

void Launcher::Impl::record_event_locked(std::string_view unit_name, std::string_view group_name, std::string_view kind,
                                         std::string detail) {
  LifecycleEvent ev;
  ev.seq = ++next_event_seq;
  ev.timestamp_ns = ElapsedTimer::get_sys_timestamp(ElapsedTimer::kNano);
  ev.unit = launcher_truncate_utf8(unit_name, launcher::kMaxNameSize);
  ev.group = launcher_truncate_utf8(group_name, launcher::kMaxNameSize);
  ev.event = launcher_truncate_utf8(kind, launcher::kMaxShortSize);
  ev.detail = launcher_truncate_utf8(detail, launcher::kMaxDetailSize);

  if (event_log.size() >= kLauncherMaxLifecycleEvents) {
    event_log.pop_front();
  }

  event_log.push_back(std::move(ev));
  state_dirty.store(true, std::memory_order_release);
}

void Launcher::Impl::fail_unit(UnitRuntime& unit, const std::string& err, std::string* error_msg) {
  const std::string bounded_err = launcher_truncate_utf8(err, launcher::kMaxDetailSize);

  {
    std::lock_guard lock(mtx);
    unit.state = UnitState::kFailed;
    unit.last_error = bounded_err;

    if (!unit.has_user_status) {
      unit.status_text.clear();
    }

    record_event_locked(unit.name, unit.group, "failed", bounded_err);
  }

  VLOG_E("Launcher: ", err);
  launcher_set_error(error_msg, err);
}

void Launcher::Impl::fail_runner(const ProcessRunner& runner, const std::string& err, std::string* error_msg) {
  const std::string bounded_err = launcher_truncate_utf8(err, launcher::kMaxDetailSize);

  {
    std::lock_guard lock(mtx);

    for (const size_t uidx : runner.member_indices) {
      units[uidx]->state = UnitState::kFailed;
      units[uidx]->pid = -1;
      units[uidx]->last_error = bounded_err;

      if (!units[uidx]->has_user_status) {
        units[uidx]->status_text.clear();
      }

      record_event_locked(units[uidx]->name, units[uidx]->group, "failed", bounded_err);
    }
  }

  VLOG_E("Launcher: ", err);
  launcher_set_error(error_msg, err);
}

void Launcher::Impl::schedule_runner_restart_locked(ProcessRunner& runner, const std::string& reason) {
  const uint32_t delay = launcher_compute_backoff_ms(runner.policy.restart_delay_ms, runner.restart_count);
  runner.pending_restart = true;
  runner.restart_immediate = (delay == 0U);
  runner.next_restart_deadline = DeadlineTimer(static_cast<int64_t>(delay));
  ++wait_wakeup_gen;

  const std::string bounded_reason = launcher_truncate_utf8(reason, launcher::kMaxDetailSize);

  for (const size_t uidx : runner.member_indices) {
    units[uidx]->state = UnitState::kFailed;
    units[uidx]->last_error = bounded_reason;
    record_event_locked(units[uidx]->name, units[uidx]->group, "restart_scheduled",
                        reason + " (backoff " + std::to_string(delay) + "ms)");
  }
}

bool Launcher::Impl::set_config_impl(Config&& cfg, std::string* error_msg, bool apply_group_defaults,
                                     bool preserve_source) {
  if VUNLIKELY (running.load(std::memory_order_acquire) || starting.load(std::memory_order_acquire) ||
                defer_proxy_stop) {
    launcher_set_error(error_msg, "Cannot modify configuration while launcher is running.");
    return false;
  }

  if (apply_group_defaults) {
    launcher_apply_group_defaults(cfg);
  }

  if VUNLIKELY (!launcher_validate_config(cfg, Filter{}, nullptr, error_msg, nullptr, nullptr, is_managed_host)) {
    return false;
  }

  {
    std::lock_guard lock(mtx);
    config = std::move(cfg);

    if (!preserve_source) {
      source_config_path.clear();
    }
  }

  return true;
}

bool Launcher::Impl::wait_interruptible(uint32_t delay_ms) {
  if (delay_ms == 0U) {
    return !stop_requested.load(std::memory_order_acquire);
  }

  DeadlineTimer deadline(static_cast<int64_t>(delay_ms));
  std::unique_lock lock(mtx);

  while (!stop_requested.load(std::memory_order_acquire)) {
    const int64_t rem = deadline.remaining_time();

    if (rem <= 0) {
      return true;
    }

    (void)cv.wait_for(lock, std::chrono::milliseconds(std::min<int64_t>(rem, 50)),
                      [this]() { return stop_requested.load(std::memory_order_acquire); });
  }

  return false;
}

LauncherScheduler* Launcher::Impl::unit_scheduler(const UnitRuntime& unit) const noexcept {
  if (unit.is_dedicated) {
    return unit.dedicated_scheduler.get();
  }

  return shared_scheduler.get();
}

uint32_t Launcher::Impl::effective_stop_timeout(const ProcessPolicy& policy) const noexcept {
  return (policy.stop_timeout_ms > 0U) ? policy.stop_timeout_ms : config.stop_timeout_ms;
}

uint32_t Launcher::Impl::effective_start_timeout(const ProcessPolicy& policy) const noexcept {
  return (policy.start_timeout_ms > 0U) ? policy.start_timeout_ms : config.start_timeout_ms;
}

const Launcher::GroupSpec* Launcher::Impl::find_group_spec(std::string_view gname) const noexcept {
  for (const auto& grp : config.groups) {
    if (grp.name == gname) {
      return &grp;
    }
  }

  return nullptr;
}

void Launcher::Impl::shutdown_all_four_phases() {
  std::vector<StartupStep> reverse_steps;

  {
    std::lock_guard lock(mtx);
    reverse_steps.assign(started_steps.rbegin(), started_steps.rend());
    started_steps.clear();
  }

  for (const auto& step : reverse_steps) {
    if (step.kind == ContainerKind::kPluginModule) {
      stop_plugin_unit_phase1(step.unit_index);
    } else {
      stop_process_runner(step.runner_index);
    }
  }

  std::vector<std::shared_ptr<LauncherScheduler>> deds_to_stop;
  std::shared_ptr<LauncherScheduler> sched_to_stop;
  bool shared_has_orphan = false;

  {
    std::lock_guard lock(mtx);
    sched_to_stop = std::move(shared_scheduler);
    deds_to_stop.reserve(units.size());

    for (auto& unit : units) {
      if (unit->orphaned) {
        if (unit->is_dedicated && unit->dedicated_scheduler) {
          unit->dedicated_scheduler->loop().quit(true);
        } else if (unit->is_module && unit->mode == UnitMode::kPlugin) {
          shared_has_orphan = true;
        }
      } else if (unit->dedicated_scheduler) {
        deds_to_stop.push_back(unit->dedicated_scheduler);
      }
    }
  }

  for (auto& ded : deds_to_stop) {
    ded->stop();
  }

  if (sched_to_stop) {
    if VUNLIKELY (shared_has_orphan) {
      sched_to_stop->loop().quit(true);
    } else {
      sched_to_stop->stop();
    }
  }

  for (const auto& step : reverse_steps) {
    if (step.kind != ContainerKind::kPluginModule) {
      continue;
    }

    release_plugin_unit(units[step.unit_index], shared_has_orphan ? sched_to_stop : nullptr);
  }

  deds_to_stop.clear();
  sched_to_stop.reset();

  if (pinned_libs.empty()) {
    factory_cache.clear();
    plugin.clear();
  } else {
    for (auto it = factory_cache.begin(); it != factory_cache.end();) {
      if (pinned_libs.find(it->first) == pinned_libs.end()) {
        const std::string lib_name = it->first;
        it = factory_cache.erase(it);
        (void)plugin.unload<LauncherModuleFactory>(lib_name);
      } else {
        ++it;
      }
    }
  }

  std::shared_ptr<LauncherNotifySrv> notify_to_close;

  {
    std::lock_guard lock(mtx);
    notify_to_close = std::move(notify_srv);
    notify_url.clear();
  }

  notify_to_close.reset();

  if (!defer_proxy_stop) {
    stop_embedded_proxy();
  }
}

std::vector<Launcher::UnitStatus> Launcher::Impl::capture_units_locked() const {
  const uint64_t now_ms = ElapsedTimer::get_cpu_timestamp();
  std::vector<Launcher::UnitStatus> result;
  result.reserve(units.size());

  for (const auto& unit : units) {
    if (!unit->selected) {
      continue;
    }

    Launcher::UnitStatus st;
    st.name = unit->name;
    st.group = unit->group;
    st.is_module = unit->is_module;
    st.mode = unit->mode;
    st.state = unit->state;
    st.pid = unit->pid;
    st.exit_code = unit->exit_code;
    st.restart_count = unit->restart_count;
    st.status_text = launcher_truncate_utf8(unit->status_text, launcher::kMaxTextSize);
    st.last_error = launcher_truncate_utf8(unit->last_error, launcher::kMaxDetailSize);
    st.limit_status = launcher_truncate_utf8(unit->limit_status, launcher::kMaxNameSize);
    st.cgroup_path = launcher_truncate_utf8(unit->cgroup_path, launcher::kMaxPathSize);
    st.required = unit->required;
    st.ready = (unit->state == Launcher::UnitState::kRunning);
    st.manually_stopped = unit->manually_stopped;
    st.host_key = launcher_truncate_utf8(unit->cached_host_key, launcher::kMaxTextSize);
    st.colocated_units = unit->cached_colocated_units;

    if (unit->is_module) {
      st.notify_ready = (unit->mode == Launcher::UnitMode::kProcess);
      st.watchdog_ms = unit->module_spec.policy.watchdog_ms;
      st.max_restarts = unit->module_spec.policy.max_restarts;
    } else {
      st.notify_ready = unit->process_spec.notify_ready;
      st.watchdog_ms = unit->process_spec.policy.watchdog_ms;
      st.max_restarts = unit->process_spec.policy.max_restarts;
    }

    if (unit->is_module && unit->mode == Launcher::UnitMode::kPlugin) {
      const uint64_t last_hb = unit->last_heartbeat_ms.load(std::memory_order_acquire);

      if (last_hb > 0U && now_ms >= last_hb) {
        st.heartbeat_age_ms = static_cast<int64_t>(now_ms - last_hb);
      }
    } else if (unit->runner_index != kLauncherInvalidIndex && unit->runner_index < runners.size()) {
      const auto& runner = *runners[unit->runner_index];
      st.watchdog_ms = runner.policy.watchdog_ms;
      st.max_restarts = runner.policy.max_restarts;
      st.manually_stopped = unit->manually_stopped || runner.manually_stopped;

      if (runner.pending_restart && !runner.manually_stopped) {
        st.next_restart_ms =
            runner.restart_immediate ? 0 : std::max<int64_t>(0, runner.next_restart_deadline.remaining_time());
      }

      if (!notify_url.empty()) {
        const uint64_t last_hb = runner.notify_last_heartbeat_ms.load(std::memory_order_acquire);

        if (last_hb > 0U && now_ms >= last_hb) {
          st.heartbeat_age_ms = static_cast<int64_t>(now_ms - last_hb);
        }
      }
    }

    result.push_back(std::move(st));
  }

  return result;
}

std::vector<Launcher::LifecycleEvent> Launcher::Impl::capture_events_locked(size_t max_count) const {
  std::vector<Launcher::LifecycleEvent> out;

  if (event_log.empty()) {
    return out;
  }

  const size_t total = event_log.size();
  const size_t take = (max_count == 0U || max_count >= total) ? total : max_count;
  out.reserve(take);

  for (size_t i = total - take; i < total; ++i) {
    out.push_back(event_log[i]);
  }

  return out;
}

bool Launcher::Impl::ensure_embedded_proxy_started(std::string* error_msg) {
  if (is_managed_host || !config.proxy.enabled) {
    return true;
  }

#ifdef VLINK_ENABLE_PROXY
  {
    std::lock_guard lock(mtx);

    if (embedded_proxy != nullptr) {
      return true;
    }
  }

  ProxyServer::Config pcfg;
  pcfg.async = config.proxy.async;
  pcfg.reliable = config.proxy.reliable;
  pcfg.enable_tcp = config.proxy.enable_tcp;
  pcfg.direct = config.proxy.direct;
  pcfg.native_mode = config.proxy.native_mode;
  pcfg.domain_id = config.proxy.domain_id;
  pcfg.buf_size = config.proxy.buf_size;
  pcfg.mtu_size = config.proxy.mtu_size;
  pcfg.max_packet_size = config.proxy.max_packet_size;
  pcfg.security_key = config.proxy.security_key;
  pcfg.allow_ip = config.proxy.allow_ip;
  pcfg.peer_ip = config.proxy.peer_ip;
  pcfg.dds_impl = config.proxy.dds_impl.empty() ? std::string("dds") : launcher_to_lower_ascii(config.proxy.dds_impl);
  pcfg.use_iox = config.proxy.use_iox;
  pcfg.iox_monitoring = config.proxy.iox_monitoring;
  pcfg.iox_strategy = config.proxy.iox_strategy;
  pcfg.iox_config = config.proxy.iox_config;
  pcfg.runnable_version_major = config.proxy.runnable_version_major;
  pcfg.runnable_version_minor = config.proxy.runnable_version_minor;
  pcfg.runnable_prefix = config.proxy.runnable_prefix;
  pcfg.runnable_list = config.proxy.runnable_list;
  pcfg.bridge_filter = config.proxy.bridge_filter;
  pcfg.bridge_subscribe = config.proxy.bridge_subscribe;
  pcfg.callback_mode = config.proxy.callback_mode;

  if (config.proxy.bridge.has_value()) {
    const auto& br = *config.proxy.bridge;
    ProxyAPI::Config bcfg;
    bcfg.role = ProxyAPI::kController;
    bcfg.domain_id = br.domain_id;
    bcfg.dds_impl = br.dds_impl.empty() ? pcfg.dds_impl : launcher_to_lower_ascii(br.dds_impl);
    bcfg.security_key = br.security_key;
    bcfg.native = br.native_mode;
    bcfg.reliable = br.reliable;
    bcfg.direct = false;
    bcfg.enable_tcp = br.enable_tcp;
    bcfg.match_version = br.match_version;
    bcfg.allow_ip = br.allow_ip;
    bcfg.peer_ip = br.peer_ip;
    bcfg.buf_size = br.buf_size;
    bcfg.mtu_size = br.mtu_size;
    pcfg.bridge = std::move(bcfg);
  }

  try {
    auto proxy = std::make_unique<ProxyServer>(pcfg);

    if VUNLIKELY (!proxy->async_run()) {
      launcher_set_error(error_msg, "Failed to start embedded ProxyServer message loop.");
      return false;
    }

    std::lock_guard lock(mtx);
    embedded_proxy = std::move(proxy);
    proxy_active = true;
    proxy_use_iox_active = pcfg.use_iox;
  } catch (const std::exception& ex) {
    launcher_set_error(error_msg, "Failed to start embedded ProxyServer: " + std::string(ex.what()));
    return false;
  }

  return true;
#else
  if (config.proxy.use_iox) {
    launcher_set_error(error_msg, "Embedded Iceoryx RouDi ([proxy].use_iox = true) requires ENABLE_PROXY=ON.");
    return false;
  }

  VLOG_W("Launcher: Embedded [proxy] enabled in config, but VLink was built with ENABLE_PROXY=OFF.");
  return true;
#endif
}

void Launcher::Impl::stop_embedded_proxy() {
#ifdef VLINK_ENABLE_PROXY
  std::unique_ptr<ProxyServer> proxy_to_stop;
#endif

  {
    std::lock_guard lock(mtx);
#ifdef VLINK_ENABLE_PROXY
    proxy_to_stop = std::move(embedded_proxy);
#endif
    proxy_active = false;
    proxy_use_iox_active = false;
  }

#ifdef VLINK_ENABLE_PROXY
  proxy_to_stop.reset();
#endif
}

bool Launcher::Impl::start_locked(const Filter& filter, std::string* error_msg) {
  if VUNLIKELY (running.load(std::memory_order_acquire)) {
    launcher_set_error(error_msg, "Launcher is already running.");
    return false;
  }

  if (!serve_armed_stop.load(std::memory_order_acquire)) {
    stop_requested.store(false, std::memory_order_release);
  }

  starting.store(true, std::memory_order_release);

  struct StartingGuard final {
    std::atomic<bool>& starting_flag;
    std::atomic<bool>& dirty_flag;

    ~StartingGuard() {
      starting_flag.store(false, std::memory_order_release);
      dirty_flag.store(true, std::memory_order_release);
    }
  } starting_guard{starting, state_dirty};

  std::vector<std::string> unit_order;
  std::vector<std::string> container_order;
  std::vector<LauncherDagNode> active_nodes;

  if VUNLIKELY (!launcher_validate_config(config, filter, &unit_order, error_msg, &container_order, &active_nodes,
                                          is_managed_host)) {
    return false;
  }

  std::unordered_map<std::string_view, const LauncherDagNode*> active_node_by_name;
  active_node_by_name.reserve(active_nodes.size());

  for (const auto& node : active_nodes) {
    active_node_by_name.emplace(node.name, &node);
  }

  if VUNLIKELY (stop_requested.load(std::memory_order_acquire)) {
    launcher_set_error(error_msg, "Startup interrupted by stop request.");
    return false;
  }

  required_failed.store(false, std::memory_order_release);

  const std::unordered_set<std::string> active_set(unit_order.begin(), unit_order.end());
  std::unordered_map<std::string, size_t> group_runner_index;
  bool need_shared_scheduler = false;

  {
    std::lock_guard lock(mtx);
    ++run_epoch;
    uptime_timer.start();
    next_event_seq = 0U;
    event_log.clear();
    dirty_status_units.clear();
    units.clear();
    unit_index_by_name.clear();
    runners.clear();
    started_steps.clear();
    active_unit_order = unit_order;
    this->container_order = container_order;

    for (const auto& mod : config.modules) {
      auto entry = std::make_shared<UnitRuntime>();
      const UnitMode eff_mode = filter.mode.value_or(mod.mode);
      const bool is_selected = (active_set.find(mod.name) != active_set.end());
      entry->name = mod.name;
      entry->group = mod.group;
      entry->is_module = true;
      entry->is_dedicated = (eff_mode == UnitMode::kPlugin && mod.scheduler.has_value() && mod.scheduler->dedicated);
      entry->required = mod.required;
      entry->selected = is_selected;
      entry->mode = eff_mode;
      entry->module_spec = mod;
      entry->module_spec.mode = eff_mode;

      auto nit = active_node_by_name.find(mod.name);

      if (nit != active_node_by_name.end()) {
        entry->hard_deps = nit->second->deps;
      }

      if (is_selected && eff_mode == UnitMode::kPlugin && !entry->is_dedicated) {
        need_shared_scheduler = true;
      }

      const size_t uidx = units.size();
      unit_index_by_name.emplace(mod.name, uidx);
      units.push_back(std::move(entry));
    }

    for (const auto& proc : config.processes) {
      auto entry = std::make_shared<UnitRuntime>();
      entry->name = proc.name;
      entry->group = proc.group;
      entry->is_module = false;
      entry->required = proc.required;
      entry->selected = (active_set.find(proc.name) != active_set.end());
      entry->mode = UnitMode::kProcess;
      entry->process_spec = proc;

      auto nit = active_node_by_name.find(proc.name);

      if (nit != active_node_by_name.end()) {
        entry->hard_deps = nit->second->deps;
      }

      const size_t uidx = units.size();
      unit_index_by_name.emplace(proc.name, uidx);
      units.push_back(std::move(entry));
    }

    for (const auto& uname : unit_order) {
      const size_t uidx = unit_index_by_name[uname];
      UnitRuntime& unit = *units[uidx];

      if (!unit.is_module) {
        auto runner = std::make_unique<ProcessRunner>();
        runner->key = unit.name;
        runner->kind = ContainerKind::kRawProcess;
        runner->member_indices.push_back(uidx);
        runner->policy = unit.process_spec.policy;
        runner->required = unit.process_spec.required;
        runner->delay_ms = unit.process_spec.delay_ms;
        const size_t ridx = runners.size();
        unit.runner_index = ridx;
        runners.push_back(std::move(runner));
      } else if (unit.mode == UnitMode::kProcess) {
        if (!unit.group.empty()) {
          auto git = group_runner_index.find(unit.group);

          if (git == group_runner_index.end()) {
            auto runner = std::make_unique<ProcessRunner>();
            runner->key = "group:" + unit.group;
            runner->kind = ContainerKind::kProcessHost;
            const GroupSpec* gspec = find_group_spec(unit.group);

            if (gspec != nullptr) {
              runner->policy = gspec->policy;
              runner->required = gspec->required;
              runner->delay_ms = gspec->delay_ms;
            } else {
              runner->policy = unit.module_spec.policy;
              runner->delay_ms = unit.module_spec.delay_ms;
            }

            const size_t ridx = runners.size();
            git = group_runner_index.emplace(unit.group, ridx).first;
            runners.push_back(std::move(runner));
          }

          const size_t ridx = git->second;
          unit.runner_index = ridx;
          runners[ridx]->member_indices.push_back(uidx);
          runners[ridx]->required = runners[ridx]->required || unit.required;

          if (runners[ridx]->member_indices.size() == 1U) {
            runners[ridx]->delay_ms = unit.module_spec.delay_ms;
          } else {
            runners[ridx]->delay_ms = 0U;
          }
        } else {
          auto runner = std::make_unique<ProcessRunner>();
          runner->key = unit.name;
          runner->kind = ContainerKind::kProcessHost;
          runner->member_indices.push_back(uidx);
          runner->policy = unit.module_spec.policy;
          runner->required = unit.required;
          runner->delay_ms = unit.module_spec.delay_ms;
          const size_t ridx = runners.size();
          unit.runner_index = ridx;
          runners.push_back(std::move(runner));
        }
      }
    }

    runner_index_by_key.clear();
    runner_index_by_key.reserve(runners.size());

    for (size_t ridx = 0; ridx < runners.size(); ++ridx) {
      runner_index_by_key.emplace(runners[ridx]->key, ridx);
    }

    for (const auto& unit_ptr : units) {
      auto& u = *unit_ptr;

      if (u.is_module && u.mode == UnitMode::kPlugin) {
        u.cached_host_key = u.is_dedicated ? ("<dedicated:" + u.name + ">") : "<in-process>";
      } else if (u.runner_index != kLauncherInvalidIndex && u.runner_index < runners.size()) {
        const auto& runner = *runners[u.runner_index];
        u.cached_host_key = runner.key;

        if (runner.member_indices.size() > 1U) {
          u.cached_colocated_units.reserve(runner.member_indices.size() - 1U);

          for (const size_t midx : runner.member_indices) {
            if (units[midx]->name != u.name) {
              u.cached_colocated_units.push_back(units[midx]->name);
            }
          }
        }
      }
    }

    active_transport = launcher::to_transport_opts(config.transport);
  }

  if VUNLIKELY (!ensure_embedded_proxy_started(error_msg)) {
    shutdown_all_four_phases();
    return false;
  }

  if VUNLIKELY (!start_notify_rpc_server(error_msg)) {
    shutdown_all_four_phases();
    return false;
  }

  if VUNLIKELY (!build_host_specs(active_node_by_name, error_msg)) {
    shutdown_all_four_phases();
    return false;
  }

  if (need_shared_scheduler) {
    auto new_sched = std::make_shared<LauncherScheduler>(config.scheduler);
    new_sched->set_auto_tick_armed(false);

    if (config.scheduler.mode == LauncherScheduler::Mode::kDeterministic ||
        config.scheduler.mode == LauncherScheduler::Mode::kMulti) {
      std::unordered_set<std::string> shared_plugin_names;

      for (const auto& uname : unit_order) {
        const size_t uidx = unit_index_by_name[uname];
        const UnitRuntime& unit = *units[uidx];

        if (unit.is_module && unit.mode == UnitMode::kPlugin && !unit.is_dedicated) {
          shared_plugin_names.insert(uname);
        }
      }

      for (const auto& uname : unit_order) {
        if (shared_plugin_names.find(uname) == shared_plugin_names.end()) {
          continue;
        }

        const size_t uidx = unit_index_by_name[uname];
        std::weak_ptr<UnitRuntime> weak_unit = units[uidx];
        std::vector<std::string> intra_deps;
        auto nit = active_node_by_name.find(uname);

        if VLIKELY (nit != active_node_by_name.end()) {
          for (const auto& dep : nit->second->deps) {
            if (shared_plugin_names.find(dep) != shared_plugin_names.end() &&
                std::find(intra_deps.begin(), intra_deps.end(), dep) == intra_deps.end()) {
              intra_deps.push_back(dep);
            }
          }

          for (const auto& dep : nit->second->soft_deps) {
            if (shared_plugin_names.find(dep) != shared_plugin_names.end() &&
                std::find(intra_deps.begin(), intra_deps.end(), dep) == intra_deps.end()) {
              intra_deps.push_back(dep);
            }
          }
        }

        (void)new_sched->add_task(
            units[uidx]->name, [weak_unit]() { invoke_unit_tick(weak_unit); }, std::move(intra_deps),
            units[uidx]->module_spec.priority);
      }
    }

    if VUNLIKELY (!new_sched->start()) {
      launcher_set_error(error_msg, "Failed to start shared scheduler.");
      shutdown_all_four_phases();
      return false;
    }

    std::lock_guard lock(mtx);
    shared_scheduler = std::move(new_sched);
  }

  running.store(true, std::memory_order_release);

  for (const auto& ckey : container_order) {
    if VUNLIKELY (stop_requested.load(std::memory_order_acquire)) {
      launcher_set_error(error_msg, "Startup interrupted by stop request.");
      running.store(false, std::memory_order_release);
      shutdown_all_four_phases();
      return false;
    }

    const std::string_view ckey_view(ckey);

    if (Helpers::has_startwith(ckey_view, kLauncherGroupPrefix)) {
      auto git = group_runner_index.find(std::string(ckey_view.substr(kLauncherGroupPrefix.size())));

      if (git == group_runner_index.end()) {
        continue;
      }

      const size_t ridx = git->second;

      if VUNLIKELY (!start_process_runner(ridx, false, error_msg)) {
        running.store(false, std::memory_order_release);
        shutdown_all_four_phases();
        return false;
      }

      std::lock_guard lock(mtx);
      started_steps.push_back(StartupStep{ContainerKind::kProcessHost, 0, ridx});
    } else if (Helpers::has_startwith(ckey_view, kLauncherUnitPrefix)) {
      const auto uit = unit_index_by_name.find(ckey_view.substr(kLauncherUnitPrefix.size()));

      if VUNLIKELY (uit == unit_index_by_name.end()) {
        continue;
      }

      const size_t uidx = uit->second;
      UnitRuntime& unit = *units[uidx];

      if (unit.is_module && unit.mode == UnitMode::kPlugin) {
        if VUNLIKELY (!start_plugin_unit(uidx, error_msg)) {
          running.store(false, std::memory_order_release);
          shutdown_all_four_phases();
          return false;
        }

        std::lock_guard lock(mtx);
        started_steps.push_back(StartupStep{ContainerKind::kPluginModule, uidx, 0});
      } else {
        const size_t ridx = unit.runner_index;

        if VUNLIKELY (!start_process_runner(ridx, false, error_msg)) {
          running.store(false, std::memory_order_release);
          shutdown_all_four_phases();
          return false;
        }

        std::lock_guard lock(mtx);
        started_steps.push_back(StartupStep{runners[ridx]->kind, uidx, ridx});
      }
    }
  }

  const uint64_t armed_ms = ElapsedTimer::get_cpu_timestamp();

  {
    std::lock_guard lock(mtx);

    for (const auto& unit_ptr : units) {
      if (unit_ptr->is_module && unit_ptr->mode == UnitMode::kPlugin && unit_ptr->state == UnitState::kRunning) {
        unit_ptr->last_heartbeat_ms.store(armed_ms, std::memory_order_release);
      }
    }
  }

  if (shared_scheduler) {
    shared_scheduler->set_auto_tick_armed(true);
  }

  return true;
}

bool Launcher::ResourceLimit::enabled() const noexcept {
  return cpu_quota_pct > 0U || memory_mb > 0U || max_pids > 0U || cpu_mask > 0U;
}

Launcher::Launcher() : impl_(std::make_unique<Impl>()) {}

Launcher::~Launcher() {
  stop();

  if VUNLIKELY (impl_ && (!impl_->orphans.empty() || !impl_->pinned_libs.empty())) {
    static std::mutex pin_mtx;
    static auto* pinned_impls = new (std::nothrow) std::vector<std::unique_ptr<Impl>>();

    if VUNLIKELY (pinned_impls == nullptr) {
      return;
    }

    std::lock_guard lock(pin_mtx);
    pinned_impls->push_back(std::move(impl_));
  }
}

bool Launcher::load_file(std::string_view path, std::string* error_msg) {
  return launcher_load_file_with_overrides(*this, path, {}, Filter{}, error_msg);
}

bool Launcher::load_toml(std::string_view toml_content, std::string_view base_dir, std::string* error_msg) {
  std::lock_guard ctrl_lock(impl_->control_mtx);

  if VUNLIKELY (impl_->running.load(std::memory_order_acquire) || impl_->starting.load(std::memory_order_acquire) ||
                impl_->defer_proxy_stop) {
    launcher_set_error(error_msg, "Cannot load configuration while launcher is running.");
    return false;
  }

  Config parsed;

  if VUNLIKELY (!launcher_parse_toml_config(toml_content, base_dir, parsed, error_msg)) {
    return false;
  }

  if VUNLIKELY (!impl_->set_config_impl(std::move(parsed), error_msg, false, true)) {
    return false;
  }

  impl_->source_config_path.clear();
  return true;
}

bool Launcher::set_config(const Config& config, std::string* error_msg) {
  return set_config(Config(config), error_msg);
}

bool Launcher::set_config(Config&& config, std::string* error_msg) {
  std::lock_guard ctrl_lock(impl_->control_mtx);
  return impl_->set_config_impl(std::move(config), error_msg, true, false);
}

const Launcher::Config& Launcher::config() const noexcept { return impl_->config; }

bool Launcher::validate(const Filter& filter, std::string* error_msg) const {
  std::lock_guard ctrl_lock(impl_->control_mtx);
  return launcher_validate_config(impl_->config, filter, nullptr, error_msg, nullptr, nullptr, impl_->is_managed_host);
}

bool Launcher::validate_deployment(const Filter& filter, std::vector<DeploymentCheckItem>& out_items,
                                   std::string* error_msg) const {
  out_items.clear();
  Config cfg_copy;
  std::vector<std::string> active_order;

  {
    std::lock_guard ctrl_lock(impl_->control_mtx);

    if VUNLIKELY (!launcher_validate_config(impl_->config, filter, &active_order, error_msg, nullptr, nullptr,
                                            impl_->is_managed_host)) {
      return false;
    }

    cfg_copy = impl_->config;
  }

  out_items = launcher_validate_deployment(cfg_copy, filter, active_order);
  size_t failures = 0U;

  for (const auto& item : out_items) {
    if (!item.ok) {
      ++failures;
    }
  }

  if VUNLIKELY (failures > 0U) {
    launcher_set_error(error_msg, "Deployment check failed (" + std::to_string(failures) + " issue(s) across " +
                                      std::to_string(out_items.size()) + " check(s)).");
    return false;
  }

  return true;
}

bool Launcher::start(const Filter& filter, std::string* error_msg) {
  std::lock_guard ctrl_lock(impl_->control_mtx);

  if VUNLIKELY (impl_->starting.load(std::memory_order_acquire) || impl_->defer_proxy_stop) {
    launcher_set_error(error_msg,
                       impl_->defer_proxy_stop ? "Launcher is still shutting down." : "Launcher is already starting.");
    return false;
  }

  return impl_->start_locked(filter, error_msg);
}

void Launcher::stop() {
  request_stop();

  std::lock_guard ctrl_lock(impl_->control_mtx);

  if (!impl_->running.exchange(false, std::memory_order_acq_rel)) {
    return;
  }

  impl_->shutdown_all_four_phases();
}

void Launcher::request_stop() noexcept {
  {
    std::lock_guard lock(impl_->mtx);
    impl_->stop_requested.store(true, std::memory_order_release);
  }

  impl_->cv.notify_all();
  impl_->notify_cv.notify_all();
}

int Launcher::wait() {
  uint64_t my_epoch = 0U;

  {
    std::lock_guard lock(impl_->mtx);
    my_epoch = impl_->run_epoch;
  }

  const uint32_t host_wd_ms = impl_->is_managed_host ? LauncherNotify::watchdog_ms() : 0U;
  const uint64_t host_hb_interval =
      (host_wd_ms > 0U) ? static_cast<uint64_t>(std::clamp<uint32_t>(host_wd_ms / 3U, 10U, 200U)) : 0U;
  uint64_t last_host_hb_ms = 0U;

  std::vector<std::pair<size_t, uint64_t>> due_runners;
  std::vector<std::pair<size_t, uint64_t>> timed_out_runners;
  std::vector<std::tuple<std::string, uint64_t, uint32_t>> timed_out_plugins;
  std::vector<std::pair<std::string, uint64_t>> self_stopped_plugins;
  std::vector<std::tuple<std::string, std::string, uint64_t>> dirty_host_statuses;

  while (impl_->running.load(std::memory_order_acquire) && !impl_->stop_requested.load(std::memory_order_acquire)) {
    due_runners.clear();
    timed_out_runners.clear();
    timed_out_plugins.clear();
    self_stopped_plugins.clear();
    dirty_host_statuses.clear();
    bool epoch_changed = false;
    bool all_host_units_healthy = true;

    {
      std::unique_lock lock(impl_->mtx);

      if VUNLIKELY (impl_->run_epoch != my_epoch) {
        epoch_changed = true;
      } else {
        const uint64_t now_ms = ElapsedTimer::get_cpu_timestamp();
        std::optional<int64_t> next_wait_ms;

        auto clamp_wait = [&next_wait_ms](int64_t candidate_ms) {
          const int64_t clamped = std::max<int64_t>(1, candidate_ms);

          if (!next_wait_ms.has_value() || clamped < *next_wait_ms) {
            next_wait_ms = clamped;
          }
        };

        if (host_hb_interval > 0U) {
          const uint64_t since_hb =
              (last_host_hb_ms > 0U && now_ms >= last_host_hb_ms) ? (now_ms - last_host_hb_ms) : host_hb_interval;
          const int64_t rem_hb = (since_hb >= host_hb_interval) ? 0 : static_cast<int64_t>(host_hb_interval - since_hb);

          if (rem_hb > 0) {
            clamp_wait(rem_hb);
          }
        }

        for (size_t i = 0; i < impl_->runners.size(); ++i) {
          const auto& runner = *impl_->runners[i];

          if (runner.pending_restart && !runner.manually_stopped) {
            const int64_t rem = runner.next_restart_deadline.remaining_time();

            if (runner.restart_immediate || rem <= 0) {
              due_runners.emplace_back(i, runner.generation);
            } else {
              clamp_wait(rem);
            }
          } else if (runner.process && runner.process->is_running() && runner.policy.watchdog_ms > 0U &&
                     !impl_->notify_url.empty()) {
            const uint64_t last_hb = runner.notify_last_heartbeat_ms.load(std::memory_order_acquire);

            if VUNLIKELY (last_hb > 0U && now_ms > last_hb && (now_ms - last_hb) > runner.policy.watchdog_ms) {
              timed_out_runners.emplace_back(i, runner.generation);
            } else if (last_hb > 0U) {
              const uint64_t elapsed = (now_ms >= last_hb) ? (now_ms - last_hb) : 0U;
              const int64_t rem = static_cast<int64_t>(runner.policy.watchdog_ms - elapsed) + 1;
              clamp_wait(rem);
            } else {
              clamp_wait(static_cast<int64_t>(std::min<uint32_t>(runner.policy.watchdog_ms, 50U)));
            }
          }
        }

        for (const auto& unit_ptr : impl_->units) {
          auto& unit = *unit_ptr;

          if (unit.is_module && unit.mode == UnitMode::kPlugin && unit.state == UnitState::kRunning) {
            if (unit.self_stop_requested) {
              unit.self_stop_requested = false;
              self_stopped_plugins.emplace_back(unit.name, unit.generation);
              continue;
            }

            const uint32_t eff_unit_wd = unit.module_spec.policy.watchdog_ms;

            if (eff_unit_wd > 0U) {
              const uint64_t last_hb = unit.last_heartbeat_ms.load(std::memory_order_acquire);

              if VUNLIKELY (last_hb > 0U && now_ms > last_hb && (now_ms - last_hb) > eff_unit_wd) {
                if ((impl_->is_managed_host && impl_->units.size() <= 1U) || unit.required) {
                  all_host_units_healthy = false;
                }

                if (!(impl_->is_managed_host && impl_->units.size() <= 1U)) {
                  timed_out_plugins.emplace_back(unit.name, unit.generation, eff_unit_wd);
                }
              } else if (!(impl_->is_managed_host && impl_->units.size() <= 1U)) {
                if (last_hb > 0U) {
                  const uint64_t elapsed = (now_ms >= last_hb) ? (now_ms - last_hb) : 0U;
                  const int64_t rem = static_cast<int64_t>(eff_unit_wd - elapsed) + 1;
                  clamp_wait(rem);
                } else {
                  clamp_wait(static_cast<int64_t>(std::min<uint32_t>(eff_unit_wd, 50U)));
                }
              }
            }
          }
        }

        if (impl_->is_managed_host && !impl_->dirty_status_units.empty()) {
          for (const auto& dname : impl_->dirty_status_units) {
            auto uit = impl_->unit_index_by_name.find(dname);

            if (uit != impl_->unit_index_by_name.end()) {
              const auto& dunit = *impl_->units[uit->second];
              dirty_host_statuses.emplace_back(dname, dunit.status_text, dunit.status_seq);
            }
          }

          impl_->dirty_status_units.clear();
        }

        const bool need_host_hb_now =
            (host_hb_interval > 0U && all_host_units_healthy &&
             (last_host_hb_ms == 0U || now_ms < last_host_hb_ms || (now_ms - last_host_hb_ms) >= host_hb_interval));

        if (due_runners.empty() && timed_out_runners.empty() && timed_out_plugins.empty() &&
            self_stopped_plugins.empty() && dirty_host_statuses.empty() && !need_host_hb_now &&
            !impl_->stop_requested.load(std::memory_order_acquire)) {
          const uint64_t obs_wakeup_gen = impl_->wait_wakeup_gen;
          auto wake_pred = [this, my_epoch, obs_wakeup_gen]() {
            if (impl_->stop_requested.load(std::memory_order_acquire) || impl_->run_epoch != my_epoch ||
                impl_->wait_wakeup_gen != obs_wakeup_gen || !impl_->dirty_status_units.empty()) {
              return true;
            }

            for (const auto& unit : impl_->units) {
              if (unit->self_stop_requested && unit->state == UnitState::kRunning) {
                return true;
              }
            }

            for (const auto& runner : impl_->runners) {
              if (runner->pending_restart && !runner->manually_stopped &&
                  (runner->restart_immediate || runner->next_restart_deadline.remaining_time() <= 0)) {
                return true;
              }
            }

            return false;
          };

          if (next_wait_ms.has_value()) {
            (void)impl_->cv.wait_for(lock, std::chrono::milliseconds(*next_wait_ms), wake_pred);
          } else {
            impl_->cv.wait(lock, wake_pred);
          }
        }
      }
    }

    if VUNLIKELY (epoch_changed) {
      break;
    }

    auto maybe_send_host_hb = [&last_host_hb_ms, host_hb_interval, all_host_units_healthy]() {
      if (host_hb_interval > 0U && all_host_units_healthy) {
        const uint64_t now_ms = ElapsedTimer::get_cpu_timestamp();

        if (last_host_hb_ms == 0U || now_ms < last_host_hb_ms || (now_ms - last_host_hb_ms) >= host_hb_interval) {
          last_host_hb_ms = now_ms;
          (void)LauncherNotify::heartbeat();
        }
      }
    };

    maybe_send_host_hb();

    for (const auto& [dname, dstatus, dseq] : dirty_host_statuses) {
      maybe_send_host_hb();
      uint32_t status_budget_ms = 1000U;

      if (host_wd_ms > 0U) {
        const uint64_t now_ms = ElapsedTimer::get_cpu_timestamp();
        const uint64_t since_hb = (last_host_hb_ms > 0U && now_ms >= last_host_hb_ms) ? (now_ms - last_host_hb_ms) : 0U;
        const uint64_t safe_cap = (host_wd_ms > 40U) ? (host_wd_ms / 2U) : 20U;
        const uint64_t rem_wd = (safe_cap > since_hb) ? (safe_cap - since_hb) : 20U;
        status_budget_ms = static_cast<uint32_t>(std::clamp<uint64_t>(rem_wd, 20U, 1000U));
      }

      if (!launcher_notify_host_unit_status(dname, dstatus, status_budget_ms)) {
        std::lock_guard lock(impl_->mtx);

        if (impl_->run_epoch == my_epoch) {
          auto uit = impl_->unit_index_by_name.find(dname);

          if (uit != impl_->unit_index_by_name.end() && impl_->units[uit->second]->status_seq == dseq &&
              impl_->units[uit->second]->state == UnitState::kRunning) {
            impl_->dirty_status_units.insert(dname);
          }
        }
      }
    }

    maybe_send_host_hb();

    for (const auto& [uname, expected_gen] : self_stopped_plugins) {
      if (impl_->stop_requested.load(std::memory_order_acquire)) {
        break;
      }

      bool did_stop = false;
      bool stop_ok = true;
      bool stop_host_too = false;
      ControlResult stop_res;

      {
        std::lock_guard ctrl_lock(impl_->control_mtx);

        {
          std::lock_guard lock(impl_->mtx);

          if VUNLIKELY (impl_->run_epoch != my_epoch) {
            continue;
          }

          auto uit = impl_->unit_index_by_name.find(uname);

          if (uit == impl_->unit_index_by_name.end() || impl_->units[uit->second]->generation != expected_gen) {
            continue;
          }

          stop_host_too = impl_->units[uit->second]->required || (impl_->units.size() == 1U);
        }

        stop_ok = impl_->stop_unit_locked(uname, nullptr, true, true, &stop_res, false);
        did_stop = true;
      }

      if (did_stop && impl_->is_managed_host) {
        std::string detail = "requested self stop";

        if (!stop_ok) {
          detail = stop_res.message.empty() ? "self stop failed" : stop_res.message;
        }

        (void)launcher_notify_host_unit_state(uname, !stop_ok, detail);

        if (stop_host_too || !stop_ok) {
          if (!stop_ok) {
            impl_->required_failed.store(true, std::memory_order_release);
          }

          impl_->stop_requested.store(true, std::memory_order_release);
        }
      }
    }

    for (const auto& [ridx, expected_gen] : timed_out_runners) {
      if (impl_->stop_requested.load(std::memory_order_acquire)) {
        break;
      }

      std::lock_guard ctrl_lock(impl_->control_mtx);

      {
        std::lock_guard lock(impl_->mtx);

        if VUNLIKELY (impl_->run_epoch != my_epoch || ridx >= impl_->runners.size()) {
          continue;
        }

        const auto& runner = *impl_->runners[ridx];

        if (runner.generation != expected_gen || !runner.process || !runner.process->is_running()) {
          continue;
        }
      }

      VLOG_E("Launcher: Watchdog timeout (", impl_->runners[ridx]->policy.watchdog_ms, "ms) on '",
             impl_->runners[ridx]->key, "'; terminating.");
      impl_->stop_process_runner(ridx, false);

      if (impl_->stop_requested.load(std::memory_order_acquire)) {
        break;
      }

      std::lock_guard lock(impl_->mtx);

      if VUNLIKELY (impl_->run_epoch != my_epoch || ridx >= impl_->runners.size()) {
        break;
      }

      auto& runner = *impl_->runners[ridx];
      const bool should_restart =
          !runner.manually_stopped &&
          (runner.policy.restart == RestartPolicy::kOnFailure || runner.policy.restart == RestartPolicy::kAlways) &&
          (runner.policy.max_restarts == 0U || runner.restart_count < runner.policy.max_restarts);

      if (should_restart) {
        impl_->schedule_runner_restart_locked(runner, "Watchdog timeout; scheduling restart.");
      } else {
        for (const size_t uidx : runner.member_indices) {
          impl_->units[uidx]->state = UnitState::kFailed;
          impl_->units[uidx]->last_error = "Watchdog timeout.";
          impl_->record_event_locked(impl_->units[uidx]->name, impl_->units[uidx]->group, "watchdog_timeout",
                                     "watchdog timeout (" + std::to_string(runner.policy.watchdog_ms) + "ms)");
        }

        if (runner.required) {
          impl_->required_failed.store(true, std::memory_order_release);
          impl_->stop_requested.store(true, std::memory_order_release);
        }
      }
    }

    for (const auto& [uname, expected_gen, wd_ms] : timed_out_plugins) {
      if (impl_->stop_requested.load(std::memory_order_acquire)) {
        break;
      }

      std::lock_guard ctrl_lock(impl_->control_mtx);

      {
        std::lock_guard lock(impl_->mtx);

        if VUNLIKELY (impl_->run_epoch != my_epoch) {
          continue;
        }

        auto uit = impl_->unit_index_by_name.find(uname);

        if (uit == impl_->unit_index_by_name.end() || impl_->units[uit->second]->generation != expected_gen ||
            impl_->units[uit->second]->state != UnitState::kRunning) {
          continue;
        }
      }

      VLOG_E("Launcher: Watchdog timeout (", wd_ms, "ms) on plugin '", uname, "'.");
      const bool stop_ok = impl_->stop_unit_locked(uname, nullptr, true, true, nullptr, false);

      if (impl_->is_managed_host && impl_->units.size() > 1U) {
        (void)launcher_notify_host_unit_state(uname, true, "Watchdog timeout.");
      }

      if (impl_->stop_requested.load(std::memory_order_acquire)) {
        break;
      }

      std::lock_guard lock(impl_->mtx);

      if VUNLIKELY (impl_->run_epoch != my_epoch) {
        break;
      }

      auto uit = impl_->unit_index_by_name.find(uname);

      if (uit != impl_->unit_index_by_name.end()) {
        auto& unit = *impl_->units[uit->second];
        unit.state = UnitState::kFailed;
        unit.last_error = "Watchdog timeout.";
        impl_->record_event_locked(unit.name, unit.group, "watchdog_timeout",
                                   "watchdog timeout (" + std::to_string(wd_ms) + "ms)");

        if (unit.required || !stop_ok || (impl_->is_managed_host && impl_->units.size() <= 1U)) {
          impl_->required_failed.store(true, std::memory_order_release);
          impl_->stop_requested.store(true, std::memory_order_release);
        }
      }
    }

    for (const auto& [ridx, expected_gen] : due_runners) {
      if (impl_->stop_requested.load(std::memory_order_acquire)) {
        break;
      }

      std::lock_guard ctrl_lock(impl_->control_mtx);

      bool deps_ready = true;

      {
        std::lock_guard lock(impl_->mtx);

        if VUNLIKELY (impl_->run_epoch != my_epoch || ridx >= impl_->runners.size()) {
          continue;
        }

        auto& runner = *impl_->runners[ridx];

        if (!runner.pending_restart || runner.manually_stopped || runner.generation != expected_gen) {
          continue;
        }

        std::unordered_set<std::string> restarting_set;
        restarting_set.reserve(runner.member_indices.size());

        for (const size_t uidx : runner.member_indices) {
          restarting_set.insert(impl_->units[uidx]->name);
        }

        std::string dep_err;

        if VUNLIKELY (!impl_->check_upstream_hard_deps_locked(restarting_set, runner.key, nullptr, &dep_err)) {
          runner.pending_restart = false;
          runner.restart_immediate = false;
          const std::string bounded_err = launcher_truncate_utf8(dep_err, launcher::kMaxDetailSize);

          for (const size_t uidx : runner.member_indices) {
            impl_->units[uidx]->last_error = bounded_err;
            impl_->record_event_locked(impl_->units[uidx]->name, impl_->units[uidx]->group, "restart_skipped",
                                       bounded_err);
          }

          if (runner.required) {
            impl_->required_failed.store(true, std::memory_order_release);
            impl_->stop_requested.store(true, std::memory_order_release);
          }

          deps_ready = false;
        }
      }

      if (!deps_ready) {
        continue;
      }

      std::string err;

      if (!impl_->start_process_runner(ridx, true, &err)) {
        VLOG_E("Launcher: Restart failed for '", impl_->runners[ridx]->key, "': ", err);

        std::lock_guard lock(impl_->mtx);

        if VUNLIKELY (impl_->run_epoch != my_epoch || ridx >= impl_->runners.size()) {
          break;
        }

        auto& runner = *impl_->runners[ridx];
        const bool can_retry = !runner.manually_stopped &&
                               (runner.policy.max_restarts == 0U || runner.restart_count < runner.policy.max_restarts);

        if (can_retry && !impl_->stop_requested.load(std::memory_order_acquire)) {
          impl_->schedule_runner_restart_locked(runner, "Restart failed; scheduling retry.");
        } else if (runner.required) {
          impl_->required_failed.store(true, std::memory_order_release);
          impl_->stop_requested.store(true, std::memory_order_release);
        }
      }
    }
  }

  const bool failed = impl_->required_failed.load(std::memory_order_acquire);

  {
    std::lock_guard ctrl_lock(impl_->control_mtx);
    bool same_epoch = false;

    {
      std::lock_guard lock(impl_->mtx);
      same_epoch = (impl_->run_epoch == my_epoch);
    }

    if (same_epoch && impl_->running.exchange(false, std::memory_order_acq_rel)) {
      impl_->stop_requested.store(true, std::memory_order_release);
      impl_->shutdown_all_four_phases();
    }
  }

  return failed ? 1 : 0;
}

static std::vector<Launcher::DagTaskDiag> collect_dag_diagnostics(
    const std::vector<std::shared_ptr<LauncherScheduler>>& scheds) {
  std::vector<Launcher::DagTaskDiag> out;

  for (const auto& sched : scheds) {
    const auto stats = sched->task_stats();

    if (stats.empty()) {
      continue;
    }

    const auto& scfg = sched->config();
    const uint32_t budget_ms = (scfg.mode == LauncherScheduler::Mode::kDeterministic) ? scfg.tick_ms : 0U;

    for (const auto& ts : stats) {
      Launcher::DagTaskDiag d;
      d.scheduler = launcher_truncate_utf8(scfg.name, launcher::kMaxNameSize);
      d.budget_ms = budget_ms;
      d.name = launcher_truncate_utf8(ts.name, launcher::kMaxNameSize);
      d.runs = ts.runs;
      d.failures = ts.failures;
      d.last_us = ts.last_us;
      d.max_us = ts.max_us;
      d.enabled = ts.enabled;
      out.push_back(std::move(d));
    }
  }

  return out;
}

static std::atomic<int> g_serve_signal_seq{0};
static std::atomic<bool> g_serve_active{false};

static void launcher_serve_signal_handler(int sig) {
#ifdef _WIN32
  (void)std::signal(sig, launcher_serve_signal_handler);
#else
  (void)sig;
#endif
  (void)g_serve_signal_seq.fetch_add(1, std::memory_order_relaxed);
}

int Launcher::serve(const Filter& filter, bool register_state, std::string* error_msg) {
  bool expected_active = false;

  if VUNLIKELY (!g_serve_active.compare_exchange_strong(expected_active, true, std::memory_order_acq_rel)) {
    launcher_set_error(error_msg, "Another Launcher::serve() instance is already active in this process.");
    return 1;
  }

  struct ServeActiveGuard final {
    Launcher::Impl* impl_ptr{nullptr};
#ifdef _WIN32
    using SignalHandler = void (*)(int);
    SignalHandler prev_int{SIG_ERR};
    SignalHandler prev_term{SIG_ERR};
#else
    struct sigaction prev_int{};
    struct sigaction prev_term{};
    struct sigaction prev_hup{};
    bool have_int{false};
    bool have_term{false};
    bool have_hup{false};
#endif

    void install_signals() {
#ifdef _WIN32
      prev_int = std::signal(SIGINT, launcher_serve_signal_handler);
      prev_term = std::signal(SIGTERM, launcher_serve_signal_handler);
#else
      struct sigaction act{};
      act.sa_handler = launcher_serve_signal_handler;
      sigemptyset(&act.sa_mask);
      act.sa_flags = 0;
      have_int = (::sigaction(SIGINT, &act, &prev_int) == 0);
      have_term = (::sigaction(SIGTERM, &act, &prev_term) == 0);
      have_hup = (::sigaction(SIGHUP, &act, &prev_hup) == 0);
#endif
    }

    ~ServeActiveGuard() {
      if (impl_ptr != nullptr) {
        std::lock_guard ctrl_lock(impl_ptr->control_mtx);
        impl_ptr->serve_armed_stop.store(false, std::memory_order_release);
        impl_ptr->starting.store(false, std::memory_order_release);
        impl_ptr->defer_proxy_stop = false;

        if (!impl_ptr->running.load(std::memory_order_acquire)) {
          impl_ptr->stop_embedded_proxy();
        }
      }

#ifdef _WIN32
      if (prev_int != SIG_ERR) {
        (void)std::signal(SIGINT, prev_int);
      }

      if (prev_term != SIG_ERR) {
        (void)std::signal(SIGTERM, prev_term);
      }
#else
      if (have_int) {
        (void)::sigaction(SIGINT, &prev_int, nullptr);
      }

      if (have_term) {
        (void)::sigaction(SIGTERM, &prev_term, nullptr);
      }

      if (have_hup) {
        (void)::sigaction(SIGHUP, &prev_hup, nullptr);
      }
#endif
      g_serve_active.store(false, std::memory_order_release);
    }
  } serve_guard;

  std::string cfg_name;
  std::string cfg_path;
  TransportConfig raw_tr_cfg;
  launcher::TransportOpts tr_opts;
  bool prestart_shm_proxy = false;

  {
    std::lock_guard ctrl_lock(impl_->control_mtx);

    if VUNLIKELY (impl_->running.load(std::memory_order_acquire) || impl_->starting.load(std::memory_order_acquire) ||
                  impl_->defer_proxy_stop) {
      launcher_set_error(error_msg, "Launcher is already running.");
      return 1;
    }

    cfg_name = impl_->config.name;
    cfg_path = impl_->source_config_path;
    raw_tr_cfg = impl_->config.transport;
    tr_opts = launcher::to_transport_opts(raw_tr_cfg);
    const auto uses_shm = [&tr_opts](std::string_view full_url) {
      const std::string s = full_url.empty() ? tr_opts.scheme : launcher::extract_url_scheme(full_url);
      return launcher::resolve_effective_scheme(s) == "shm";
    };
    const bool any_shm_channel = uses_shm(tr_opts.announce_url) || uses_shm(tr_opts.status_url) ||
                                 uses_shm(tr_opts.control_url) || uses_shm(tr_opts.notify_url);
    prestart_shm_proxy = (register_state && any_shm_channel && !impl_->is_managed_host && impl_->config.proxy.enabled &&
                          impl_->config.proxy.use_iox);
    impl_->stop_requested.store(false, std::memory_order_release);
    impl_->serve_armed_stop.store(true, std::memory_order_release);
    impl_->starting.store(true, std::memory_order_release);
    impl_->defer_proxy_stop = true;
    serve_guard.impl_ptr = impl_.get();
  }

  const launcher::TransportOpts raw_opts = launcher::to_raw_transport_opts(raw_tr_cfg);

  if VUNLIKELY (!launcher::validate_transport_opts(raw_opts, cfg_name, error_msg)) {
    return 1;
  }

  if (prestart_shm_proxy) {
    if VUNLIKELY (!impl_->ensure_embedded_proxy_started(error_msg)) {
      return 1;
    }
  }

  const int start_sig_seq = g_serve_signal_seq.load(std::memory_order_relaxed);
  serve_guard.install_signals();

  const int32_t self_pid = Utils::get_pid();
  const uint64_t self_start = Utils::get_process_start_time(self_pid);
  const std::string self_host = launcher_truncate_utf8(Utils::get_host_name(), launcher::kMaxNameSize);
  const std::string bounded_cfg_name = launcher_truncate_utf8(cfg_name, launcher::kMaxNameSize);
  const std::string bounded_cfg_path = launcher_truncate_utf8(cfg_path, launcher::kMaxPathSize);
  const std::string inst_token = launcher_sanitize_token(cfg_name);

  if (register_state) {
    if (!tr_opts.native_mode && tr_opts.security && tr_opts.security_key.empty()) {
      VLOG_W(
          "Launcher: Remote mode (--remote / native_mode=false) is using VLink's built-in default security key; "
          "configure [launcher].security_key or VLINK_LAUNCHER_KEY for production isolation.");
    }

    const std::string status_url = launcher::make_status_url(tr_opts, inst_token);
    auto probe_cli = std::make_shared<LauncherStatusCli>(status_url, tr_opts);
    (void)probe_cli->init();

    if (probe_cli->has_inited() && probe_cli->wait_for_connected(std::chrono::milliseconds(200))) {
      launcher::StatusReqPacket probe_req;
      probe_req.max_events = 0U;
      probe_req.include_dag = false;
      launcher::StatusRespPacket probe_resp;

      if (probe_cli->invoke(probe_req, probe_resp, std::chrono::milliseconds(250))) {
        launcher_set_error(error_msg, "Launcher instance '" + cfg_name + "' conflicts with already running instance '" +
                                          probe_resp.info.name + "' (pid=" + std::to_string(probe_resp.info.pid) +
                                          ").");
        return 1;
      }
    }
  }

  {
    std::lock_guard lock(impl_->mtx);
    impl_->uptime_timer.start();
  }

  auto build_announce_pkt = [this, &bounded_cfg_name, &bounded_cfg_path, &self_host, self_pid,
                             self_start](std::string_view phase_override = {}) -> launcher::InstanceAnnouncePacket {
    launcher::InstanceAnnouncePacket pkt;
    pkt.name = bounded_cfg_name;
    pkt.pid = self_pid;
    pkt.start_time = self_start;
    pkt.hostname = self_host;
    pkt.config_path = bounded_cfg_path;

    const bool is_starting_now = impl_->starting.load(std::memory_order_acquire);
    const bool is_running_now = !is_starting_now && is_running();

    if (!phase_override.empty()) {
      pkt.phase = std::string(phase_override);
    } else if (is_starting_now) {
      pkt.phase = "starting";
    } else if (is_running_now) {
      pkt.phase = "running";
    } else {
      pkt.phase = "stopping";
    }

    pkt.running = phase_override.empty() ? is_running_now : false;

    std::lock_guard lock(impl_->mtx);
    pkt.proxy_enabled = impl_->proxy_active;
    pkt.proxy_use_iox = impl_->proxy_use_iox_active;

    if (impl_->uptime_timer.is_active()) {
      const int64_t up = impl_->uptime_timer.get();
      pkt.uptime_ms = (up > 0) ? static_cast<uint64_t>(up) : 0U;
    }

    for (const auto& u : impl_->units) {
      if (!u->selected) {
        continue;
      }

      ++pkt.unit_count;

      if (u->state == UnitState::kRunning) {
        ++pkt.running_count;
      } else if (u->state == UnitState::kFailed) {
        ++pkt.failed_count;
      }
    }

    return pkt;
  };

  auto build_status_resp = [this, &bounded_cfg_name, &bounded_cfg_path, &self_host, self_pid,
                            self_start](const launcher::StatusReqPacket& req) -> InstanceInfo {
    InstanceInfo resp;
    resp.name = bounded_cfg_name;
    resp.pid = self_pid;
    resp.start_time = self_start;
    resp.hostname = self_host;
    resp.config_path = bounded_cfg_path;

    const bool is_starting_now = impl_->starting.load(std::memory_order_acquire);
    const bool is_running_now = !is_starting_now && is_running();

    if (is_starting_now) {
      resp.phase = "starting";
    } else if (is_running_now) {
      resp.phase = "running";
    } else {
      resp.phase = "stopping";
    }

    resp.running = is_running_now;

    std::vector<std::shared_ptr<LauncherScheduler>> scheds;

    {
      std::lock_guard lock(impl_->mtx);
      resp.proxy_enabled = impl_->proxy_active;
      resp.proxy_use_iox = impl_->proxy_use_iox_active;

      if (impl_->uptime_timer.is_active()) {
        const int64_t up = impl_->uptime_timer.get();
        resp.uptime_ms = (up > 0) ? static_cast<uint64_t>(up) : 0U;
      }

      resp.units = impl_->capture_units_locked();

      if (req.max_events > 0U) {
        resp.events = impl_->capture_events_locked(static_cast<size_t>(req.max_events));
      }

      if (req.include_dag) {
        scheds.reserve(impl_->units.size() + 1U);

        if (impl_->shared_scheduler) {
          scheds.push_back(impl_->shared_scheduler);
        }

        for (const auto& unit : impl_->units) {
          if (unit->is_dedicated && unit->dedicated_scheduler) {
            scheds.push_back(unit->dedicated_scheduler);
          }
        }
      }
    }

    resp.unit_count = static_cast<uint32_t>(resp.units.size());

    for (const auto& st : resp.units) {
      if (st.state == UnitState::kRunning) {
        ++resp.running_count;
      } else if (st.state == UnitState::kFailed) {
        ++resp.failed_count;
      }
    }

    if (req.include_dag) {
      resp.dag_tasks = collect_dag_diagnostics(scheds);
      static constexpr size_t kMaxDiagTasks = 256U;

      if (resp.dag_tasks.size() > kMaxDiagTasks) {
        std::partial_sort(resp.dag_tasks.begin(), resp.dag_tasks.begin() + static_cast<std::ptrdiff_t>(kMaxDiagTasks),
                          resp.dag_tasks.end(),
                          [](const DagTaskDiag& a, const DagTaskDiag& b) { return a.max_us > b.max_us; });
        resp.dag_tasks.resize(kMaxDiagTasks);
      }
    }

    return resp;
  };

  auto execute_control_req = [this, self_pid, &cfg_name](const launcher::ControlReqPacket& req,
                                                         const DeadlineTimer& req_deadline,
                                                         const std::string& rid) -> ControlResult {
    ControlResult res;
    res.request_id = rid;

    if VUNLIKELY (!req.target_name.empty() && req.target_name != cfg_name) {
      res.ok = false;
      res.code = "INSTANCE_MISMATCH";
      res.message =
          "Target launcher instance name mismatch (expected '" + req.target_name + "', actual '" + cfg_name + "').";
      return res;
    }

    if VUNLIKELY (req.expected_pid > 0 && req.expected_pid != self_pid) {
      res.ok = false;
      res.code = "PID_MISMATCH";
      res.message = "Target launcher instance PID mismatch (expected " + std::to_string(req.expected_pid) +
                    ", actual " + std::to_string(self_pid) + ").";
      return res;
    }

    if VUNLIKELY (req.op > static_cast<uint8_t>(ControlOp::kStopInstance)) {
      res.ok = false;
      res.code = "UNSUPPORTED_OP";
      res.message = "Unsupported control operation code.";
      return res;
    }

    const auto op = static_cast<ControlOp>(req.op);
    const std::string& target_name = req.target;
    const bool is_group_op =
        (op == ControlOp::kStartGroup || op == ControlOp::kStopGroup || op == ControlOp::kRestartGroup);

    if VUNLIKELY (req_deadline.remaining_time() <= 0) {
      res.ok = false;
      res.code = "TIMEOUT";
      res.message = "Control request expired before execution.";

      std::lock_guard lock(impl_->mtx);
      impl_->record_event_locked(is_group_op ? "" : target_name, is_group_op ? target_name : "", "control_expired",
                                 "[req=" + rid + "] " + std::string(launcher_to_string(op)) + " skipped after timeout");
      return res;
    }

    if (impl_->starting.load(std::memory_order_acquire)) {
      res.ok = false;
      res.code = "STARTING";
      res.message = "Launcher instance is still starting; retry after startup completes.";
      res.hint = "Inspect live progress with 'vlink-launcher status' or wait with 'wait-ready'.";

      std::lock_guard lock(impl_->mtx);
      impl_->record_event_locked(is_group_op ? "" : target_name, is_group_op ? target_name : "", "control_failed",
                                 "[req=" + rid + "] " + std::string(launcher_to_string(op)) + ": STARTING");
      return res;
    }

    std::lock_guard ctrl_lock(impl_->control_mtx);

    if VUNLIKELY (req_deadline.remaining_time() <= 0) {
      res.ok = false;
      res.code = "TIMEOUT";
      res.message = "Control request expired while waiting for control lock.";
      std::lock_guard lock(impl_->mtx);
      impl_->record_event_locked(
          is_group_op ? "" : target_name, is_group_op ? target_name : "", "control_expired",
          "[req=" + rid + "] " + std::string(launcher_to_string(op)) + " expired waiting for lock");
      return res;
    }

    std::string err;
    bool ok = false;

    switch (op) {
      case ControlOp::kStartUnit:
        ok = impl_->start_unit_locked(target_name, &err, false, false, &res);
        break;
      case ControlOp::kStopUnit:
        ok = impl_->stop_unit_locked(target_name, &err, false, false, &res, true);
        break;
      case ControlOp::kRestartUnit:
        ok = impl_->restart_unit_locked(target_name, &err, &res);
        break;
      case ControlOp::kStartGroup:
        ok = impl_->start_group_locked(target_name, &err, &res);
        break;
      case ControlOp::kStopGroup:
        ok = impl_->stop_group_locked(target_name, &err, false, &res, true);
        break;
      case ControlOp::kRestartGroup:
        ok = impl_->restart_group_locked(target_name, &err, &res);
        break;
      default:
        err = "Unsupported control operation.";
        break;
    }

    if (!ok) {
      res.ok = false;

      if (res.code.empty() || res.code == "OK") {
        res.code = "ERROR";
      }

      if (res.message.empty()) {
        res.message = err.empty() ? "Control operation failed." : err;
      }
    }

    res.request_id = rid;

    {
      std::lock_guard lock(impl_->mtx);
      impl_->record_event_locked(is_group_op ? "" : target_name, is_group_op ? target_name : "",
                                 res.ok ? "control_ok" : "control_failed",
                                 "[req=" + rid + "] " + std::string(launcher_to_string(op)) + ": " +
                                     (res.message.empty() ? res.code : res.message));
    }

    return res;
  };

  struct ServeChannelsGuard final {
    std::mutex watch_mtx;
    ConditionVariable watch_cv;
    bool watch_done{false};
    bool ctl_loop_started{false};
    std::atomic<bool> stop_rpc_replied{false};
    MessageLoop ctl_loop{MessageLoop::kNormalType};
    std::thread sig_watch;
    std::shared_ptr<LauncherAnnouncePub> announce_pub;
    std::shared_ptr<LauncherStatusSrv> status_srv;
    std::shared_ptr<LauncherControlSrv> control_srv;
    MoveFunction<launcher::InstanceAnnouncePacket()> final_stopping_pkt;

    void shutdown() {
      {
        std::lock_guard lock(watch_mtx);
        watch_done = true;
      }

      watch_cv.notify_all();

      if (sig_watch.joinable()) {
        sig_watch.join();
      }

      if (announce_pub && announce_pub->has_inited() && final_stopping_pkt) {
        (void)announce_pub->publish(final_stopping_pkt(), true);
      }

      if (control_srv) {
        control_srv->visit([](auto& srv) { (void)srv.detach(); });
      }

      if (ctl_loop_started) {
        ctl_loop.quit(true);
        ctl_loop.wait_for_quit();
        ctl_loop_started = false;
      }

      if (stop_rpc_replied.load(std::memory_order_acquire) && control_srv) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
      }

      control_srv.reset();
      status_srv.reset();
      announce_pub.reset();
    }

    ~ServeChannelsGuard() { shutdown(); }
  } channels;

  if (register_state) {
    channels.final_stopping_pkt = [&build_announce_pkt]() { return build_announce_pkt("stopping"); };
    channels.ctl_loop.set_name("launcher-ctl");
    channels.ctl_loop_started = channels.ctl_loop.async_run();

    channels.announce_pub = std::make_shared<LauncherAnnouncePub>(launcher::make_announce_url(tr_opts), tr_opts);
    (void)channels.announce_pub->init();

    channels.status_srv = std::make_shared<LauncherStatusSrv>(launcher::make_status_url(tr_opts, inst_token), tr_opts);
    (void)channels.status_srv->init();

    const std::string ctl_url = launcher::make_control_url(tr_opts, inst_token);
    channels.control_srv = std::make_shared<LauncherControlSrv>(ctl_url, tr_opts);
    (void)channels.control_srv->init();

    if VUNLIKELY (!channels.ctl_loop_started || !channels.announce_pub->has_inited() ||
                  !channels.status_srv->has_inited() || !channels.control_srv->has_inited()) {
      launcher_set_error(error_msg, "Failed to initialize VLink RPC server channels for '" + cfg_name + "'.");
      return 1;
    }

    const bool status_listening = channels.status_srv->listen(
        [&build_status_resp](const launcher::StatusReqPacket& req, launcher::StatusRespPacket& resp) {
          resp.info = build_status_resp(req);
        });

    const std::string eff_ctl_scheme = launcher::resolve_effective_scheme(launcher::extract_url_scheme(ctl_url));
    const bool use_async_reply = launcher::scheme_supports_qos(eff_ctl_scheme);
    bool control_listening = false;

    auto try_handle_stop_instance = [this, self_pid, &cfg_name, &channels](const launcher::ControlReqPacket& req,
                                                                           const std::string& rid,
                                                                           ControlResult& out_res) -> bool {
      if (req.op != static_cast<uint8_t>(ControlOp::kStopInstance)) {
        return false;
      }

      out_res.request_id = rid;

      if VUNLIKELY (!req.target_name.empty() && req.target_name != cfg_name) {
        out_res.ok = false;
        out_res.code = "INSTANCE_MISMATCH";
        out_res.message = launcher_truncate_utf8(
            "Target launcher instance name mismatch (expected '" + req.target_name + "', actual '" + cfg_name + "').",
            launcher::kMaxDetailSize);
        return true;
      }

      if VUNLIKELY (req.expected_pid > 0 && req.expected_pid != self_pid) {
        out_res.ok = false;
        out_res.code = "PID_MISMATCH";
        out_res.message = "Target launcher instance PID mismatch (expected " + std::to_string(req.expected_pid) +
                          ", actual " + std::to_string(self_pid) + ").";
        return true;
      }

      out_res.ok = true;
      out_res.code = "OK";
      out_res.message = "Stop requested.";

      {
        std::lock_guard lock(impl_->mtx);
        impl_->record_event_locked("", "", "control_ok", "[req=" + rid + "] stop_instance: Stop requested.");
      }

      channels.stop_rpc_replied.store(true, std::memory_order_release);
      return true;
    };

    if (use_async_reply) {
      std::weak_ptr<LauncherControlSrv> weak_ctl_srv = channels.control_srv;
      control_listening = channels.control_srv->listen_for_reply(
          [this, &channels, &execute_control_req, try_handle_stop_instance, weak_ctl_srv](
              uint64_t rpc_id, const launcher::ControlReqPacket& req) {
            std::string rid = req.request_id.empty() ? Uuid::random_hex(12) : launcher_sanitize_token(req.request_id);
            ControlResult stop_res;

            if (try_handle_stop_instance(req, rid, stop_res)) {
              const bool should_stop = stop_res.ok;
              auto srv = weak_ctl_srv.lock();

              if (srv) {
                launcher::ControlRespPacket pkt;
                pkt.result = std::move(stop_res);
                (void)srv->reply(rpc_id, pkt);
              }

              if (should_stop) {
                request_stop();
              }

              return;
            }

            const uint32_t req_timeout_ms = std::max<uint32_t>(req.timeout_ms, 50U);
            DeadlineTimer req_deadline(static_cast<int64_t>(req_timeout_ms));
            std::string rid_copy = rid;

            const bool posted = channels.ctl_loop.post_task(
                [&execute_control_req, weak_ctl_srv, rpc_id, req, req_deadline, rid = std::move(rid)]() {
                  ControlResult res = execute_control_req(req, req_deadline, rid);
                  auto srv = weak_ctl_srv.lock();

                  if (srv) {
                    launcher::ControlRespPacket pkt;
                    pkt.result = std::move(res);
                    (void)srv->reply(rpc_id, pkt);
                  }
                });

            if VUNLIKELY (!posted) {
              auto srv = weak_ctl_srv.lock();

              if (srv) {
                launcher::ControlRespPacket pkt;
                pkt.result.ok = false;
                pkt.result.request_id = std::move(rid_copy);
                pkt.result.code = "SHUTTING_DOWN";
                pkt.result.message = "Launcher instance is shutting down.";
                (void)srv->reply(rpc_id, pkt);
              }
            }
          });
    } else {
      channels.control_srv->visit([&channels](auto& srv) { (void)srv.attach(&channels.ctl_loop); });
      control_listening =
          channels.control_srv->listen([this, &channels, &execute_control_req, try_handle_stop_instance](
                                           const launcher::ControlReqPacket& req, launcher::ControlRespPacket& resp) {
            const std::string rid =
                req.request_id.empty() ? Uuid::random_hex(12) : launcher_sanitize_token(req.request_id);

            if (try_handle_stop_instance(req, rid, resp.result)) {
              if (resp.result.ok && !channels.ctl_loop.post_task([this]() {
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    request_stop();
                  })) {
                request_stop();
              }

              return;
            }

            const uint32_t req_timeout_ms = std::max<uint32_t>(req.timeout_ms, 50U);
            DeadlineTimer req_deadline(static_cast<int64_t>(req_timeout_ms));
            resp.result = execute_control_req(req, req_deadline, rid);
          });
    }

    if VUNLIKELY (!status_listening || !control_listening) {
      launcher_set_error(error_msg, "Failed to bind VLink RPC listeners for '" + cfg_name + "'.");
      return 1;
    }

    (void)channels.announce_pub->publish(build_announce_pkt(), true);
  }

  channels.sig_watch = std::thread([this, start_sig_seq, &channels, &build_announce_pkt]() {
    ElapsedTimer announce_elapsed;
    announce_elapsed.start();
    std::unique_lock lock(channels.watch_mtx);

    while (!channels.watch_done) {
      channels.watch_cv.wait_for(lock, std::chrono::milliseconds(25), [this, &channels]() {
        return channels.watch_done || (channels.announce_pub && channels.announce_pub->has_inited() &&
                                       impl_->state_dirty.load(std::memory_order_acquire));
      });

      if (g_serve_signal_seq.load(std::memory_order_relaxed) != start_sig_seq) {
        request_stop();
      }

      if (!channels.watch_done && channels.announce_pub && channels.announce_pub->has_inited() &&
          (impl_->state_dirty.exchange(false, std::memory_order_acq_rel) || announce_elapsed.get() >= 250)) {
        lock.unlock();
        (void)channels.announce_pub->publish(build_announce_pkt(), true);
        (void)announce_elapsed.restart();
        lock.lock();
      }
    }
  });

  if VUNLIKELY (g_serve_signal_seq.load(std::memory_order_relaxed) != start_sig_seq) {
    launcher_set_error(error_msg, "Startup interrupted by termination signal.");
    return 1;
  }

  bool started = false;

  {
    std::lock_guard ctrl_lock(impl_->control_mtx);
    started = impl_->start_locked(filter, error_msg);
    impl_->serve_armed_stop.store(false, std::memory_order_release);
  }

  if VUNLIKELY (!started) {
    impl_->starting.store(false, std::memory_order_release);
    return 1;
  }

  if (channels.announce_pub && channels.announce_pub->has_inited()) {
    {
      std::lock_guard lock(channels.watch_mtx);
      impl_->state_dirty.store(true, std::memory_order_release);
    }

    channels.watch_cv.notify_all();
  }

  const int rc = wait();
  channels.shutdown();
  return rc;
}

bool Launcher::step() {
  std::shared_ptr<LauncherScheduler> sched;

  {
    std::lock_guard lock(impl_->mtx);

    if VUNLIKELY (!impl_->running.load(std::memory_order_acquire) || !impl_->shared_scheduler) {
      return false;
    }

    sched = impl_->shared_scheduler;
  }

  return sched->step();
}

bool Launcher::is_running() const noexcept {
  return impl_->running.load(std::memory_order_acquire) && !impl_->starting.load(std::memory_order_acquire);
}

std::vector<std::string> Launcher::startup_order(const Filter& filter) const {
  std::lock_guard ctrl_lock(impl_->control_mtx);
  std::vector<std::string> order;
  (void)launcher_validate_config(impl_->config, filter, &order, nullptr, nullptr, nullptr, impl_->is_managed_host);
  return order;
}

std::string Launcher::export_dot(const Filter& filter) const {
  std::lock_guard ctrl_lock(impl_->control_mtx);
  std::vector<LauncherDagNode> nodes;

  if VUNLIKELY (!launcher_validate_config(impl_->config, filter, nullptr, nullptr, nullptr, &nodes,
                                          impl_->is_managed_host)) {
    return "";
  }

  return launcher_format_dot_graph(impl_->config.name, nodes);
}

std::vector<Launcher::UnitStatus> Launcher::status() const {
  std::lock_guard lock(impl_->mtx);
  return impl_->capture_units_locked();
}

std::vector<Launcher::LifecycleEvent> Launcher::events(size_t max_count) const {
  std::lock_guard lock(impl_->mtx);
  return impl_->capture_events_locked(max_count);
}

std::vector<Launcher::DagTaskDiag> Launcher::dag_diagnostics() const {
  std::vector<std::shared_ptr<LauncherScheduler>> scheds;

  {
    std::lock_guard lock(impl_->mtx);
    scheds.reserve(impl_->units.size() + 1U);

    if (impl_->shared_scheduler) {
      scheds.push_back(impl_->shared_scheduler);
    }

    for (const auto& unit : impl_->units) {
      if (unit->is_dedicated && unit->dedicated_scheduler) {
        scheds.push_back(unit->dedicated_scheduler);
      }
    }
  }

  return collect_dag_diagnostics(scheds);
}

Launcher::ProxyConfig launcher_get_proxy_config(const Launcher& launcher) {
  std::lock_guard lock(launcher.impl_->mtx);
  return launcher.impl_->config.proxy;
}

Launcher::TransportConfig launcher_get_transport_config(const Launcher& launcher) {
  std::lock_guard lock(launcher.impl_->mtx);
  return launcher.impl_->config.transport;
}

bool launcher_mutate_config(Launcher& launcher, MoveFunction<void(Launcher::Config&)>&& mutator,
                            std::string* error_msg) {
  std::lock_guard ctrl_lock(launcher.impl_->control_mtx);

  if VUNLIKELY (launcher.impl_->running.load(std::memory_order_acquire) ||
                launcher.impl_->starting.load(std::memory_order_acquire) || launcher.impl_->defer_proxy_stop) {
    launcher_set_error(error_msg, "Cannot modify configuration while launcher is running.");
    return false;
  }

  Launcher::Config updated;

  {
    std::lock_guard lock(launcher.impl_->mtx);
    updated = launcher.impl_->config;
  }

  if (mutator) {
    mutator(updated);
  }

  if VUNLIKELY (!launcher_validate_config(updated, Launcher::Filter{}, nullptr, error_msg, nullptr, nullptr,
                                          launcher.impl_->is_managed_host)) {
    return false;
  }

  {
    std::lock_guard lock(launcher.impl_->mtx);
    launcher.impl_->config = std::move(updated);
  }

  return true;
}

bool launcher_load_file_with_overrides(Launcher& launcher, std::string_view path,
                                       MoveFunction<void(Launcher::Config&)>&& mutator, const Launcher::Filter& filter,
                                       std::string* error_msg) {
  std::lock_guard ctrl_lock(launcher.impl_->control_mtx);

  if VUNLIKELY (launcher.impl_->running.load(std::memory_order_acquire) ||
                launcher.impl_->starting.load(std::memory_order_acquire) || launcher.impl_->defer_proxy_stop) {
    launcher_set_error(error_msg, "Cannot load configuration while launcher is running.");
    return false;
  }

  Launcher::Config parsed;

  if VUNLIKELY (!launcher_parse_toml_file(path, parsed, error_msg)) {
    return false;
  }

  if (mutator) {
    mutator(parsed);
  }

  if VUNLIKELY (!launcher_validate_config(parsed, filter, nullptr, error_msg, nullptr, nullptr,
                                          launcher.impl_->is_managed_host)) {
    return false;
  }

  {
    std::lock_guard lock(launcher.impl_->mtx);
    launcher.impl_->config = std::move(parsed);
    launcher.impl_->source_config_path.assign(path.data(), path.size());
  }

  return true;
}

static bool inspect_policy_core_equal(const Launcher::ProcessPolicy& a, const Launcher::ProcessPolicy& b) noexcept {
  return a.restart == b.restart && a.max_restarts == b.max_restarts && a.restart_delay_ms == b.restart_delay_ms &&
         a.watchdog_ms == b.watchdog_ms;
}

static std::string inspect_policy_source(const Launcher::ProcessPolicy& eff, const Launcher::GroupSpec* grp,
                                         std::string_view unit_name) {
  const Launcher::ProcessPolicy def;

  if (grp != nullptr && !inspect_policy_core_equal(grp->policy, def) && inspect_policy_core_equal(eff, grp->policy)) {
    return "group '" + grp->name + "'";
  }

  if (inspect_policy_core_equal(eff, def)) {
    return "default";
  }

  return "unit '" + std::string(unit_name) + "'";
}

static std::string inspect_limits_source(const Launcher::ResourceLimit& eff, const Launcher::GroupSpec* grp,
                                         std::string_view unit_name) {
  if (!eff.enabled()) {
    return "none";
  }

  if (grp != nullptr && grp->policy.limits.enabled() && launcher_same_resource_limit(eff, grp->policy.limits)) {
    return "group '" + grp->name + "'";
  }

  return "unit '" + std::string(unit_name) + "'";
}

static std::string inspect_format_policy_brief(const Launcher::ProcessPolicy& p) {
  std::string s = "restart=" + std::string(launcher_to_string(p.restart));

  if (p.restart != Launcher::RestartPolicy::kNo) {
    s += " (max=" + std::to_string(p.max_restarts) + ")";
  }

  if (p.watchdog_ms > 0U) {
    s += " watchdog=" + std::to_string(p.watchdog_ms) + "ms";
  }

  return s;
}

std::vector<LauncherInspectHost> launcher_resolve_inspect_hosts(const Launcher::Config& cfg,
                                                                const Launcher::Filter& filter,
                                                                const std::vector<std::string>& order) {
  const std::unordered_set<std::string> active_set(order.begin(), order.end());
  std::unordered_map<std::string, const Launcher::GroupSpec*> group_map;
  std::unordered_map<std::string, const Launcher::ModuleSpec*> mod_map;
  std::unordered_map<std::string, const Launcher::ProcessSpec*> proc_map;
  std::unordered_map<std::string, size_t> group_proc_mod_counts;

  for (const auto& g : cfg.groups) {
    group_map.emplace(g.name, &g);
  }

  for (const auto& m : cfg.modules) {
    mod_map.emplace(m.name, &m);

    if (active_set.find(m.name) != active_set.end() && !m.group.empty() &&
        filter.mode.value_or(m.mode) == Launcher::UnitMode::kProcess) {
      ++group_proc_mod_counts[m.group];
    }
  }

  for (const auto& p : cfg.processes) {
    proc_map.emplace(p.name, &p);
  }

  std::vector<LauncherInspectHost> hosts;
  std::unordered_map<std::string, size_t> host_index;

  auto get_or_add_host = [&hosts, &host_index](const std::string& key) -> LauncherInspectHost& {
    const auto it = host_index.find(key);

    if (it != host_index.end()) {
      return hosts[it->second];
    }

    host_index.emplace(key, hosts.size());
    hosts.emplace_back();
    hosts.back().host_key = key;
    return hosts.back();
  };

  for (const auto& name : order) {
    const auto mit = mod_map.find(name);

    if (mit != mod_map.end()) {
      const auto& m = *mit->second;
      const Launcher::UnitMode eff_mode = filter.mode.value_or(m.mode);
      const auto git = group_map.find(m.group);
      const Launcher::GroupSpec* grp = (git != group_map.end()) ? git->second : nullptr;

      std::string deps_note;

      if (!m.depends_on.empty()) {
        deps_note += " depends_on=[" + launcher_join_strings(m.depends_on, ",") + "]";
      }

      if (!m.after.empty()) {
        deps_note += " after=[" + launcher_join_strings(m.after, ",") + "]";
      }

      if (eff_mode == Launcher::UnitMode::kPlugin) {
        const bool is_ded = (m.scheduler.has_value() && m.scheduler->dedicated);
        const std::string hkey = is_ded ? ("inproc:unit:" + m.name) : std::string("inproc:shared");
        auto& h = get_or_add_host(hkey);

        if (h.kind.empty()) {
          const LauncherScheduler::Config eff_sched =
              is_ded ? launcher_resolve_scheduler_config(cfg.scheduler, m.scheduler, m.name) : cfg.scheduler;
          h.kind = is_ded ? "inproc_dedicated" : "inproc_shared";
          h.title = is_ded ? ("IN-PROCESS DEDICATED (" + m.name + ")")
                           : ("IN-PROCESS SHARED SCHEDULER (launcher '" + cfg.name + "')");
          h.group = m.group;
          h.scheduler_desc = launcher_format_scheduler_summary(eff_sched);
          h.scheduler_source = is_ded ? ("unit '" + m.name + "'") : std::string("launcher");
          h.policy_desc = "in-process plugin (no OS restart/cgroup)";
          h.policy_source = "n/a";
          h.limits_desc = "-";
          h.limits_source = "n/a";
        }

        h.members.push_back(m.name);
        std::string detail = m.name + "  plugin  lib=" + m.lib;

        if (!m.class_name.empty()) {
          detail += " class=" + m.class_name;
        }

        if (m.period_ms > 0U) {
          detail += " period=" + std::to_string(m.period_ms) + "ms";
        }

        if (!m.required) {
          detail += " optional";
        }

        detail += deps_note;
        h.member_details.push_back(std::move(detail));
      } else {
        const bool shared_group_host = (!m.group.empty() && group_proc_mod_counts[m.group] > 1U);
        const std::string hkey = !m.group.empty() ? ("host:group:" + m.group) : ("host:unit:" + m.name);
        auto& h = get_or_add_host(hkey);

        if (h.kind.empty()) {
          h.group = m.group;
          const LauncherScheduler::Config group_base =
              (grp != nullptr && grp->scheduler.has_value())
                  ? launcher_resolve_scheduler_config(cfg.scheduler, grp->scheduler, grp->name)
                  : cfg.scheduler;

          if (shared_group_host) {
            h.kind = "shared_process_host";
            h.title = "SHARED PROCESS HOST (group '" + m.group + "', 1 PID)";
            Launcher::ProcessPolicy eff_pol = (grp != nullptr) ? grp->policy : Launcher::ProcessPolicy{};
            std::string pol_src = (grp != nullptr && grp->policy.restart != Launcher::RestartPolicy::kNo)
                                      ? ("group '" + grp->name + "'")
                                      : "default";
            std::string lim_src =
                (grp != nullptr && grp->policy.limits.enabled()) ? ("group '" + grp->name + "'") : "none";

            for (const auto& cand_name : order) {
              const auto cmit = mod_map.find(cand_name);

              if (cmit != mod_map.end() && cmit->second->group == m.group &&
                  filter.mode.value_or(cmit->second->mode) == Launcher::UnitMode::kProcess) {
                launcher_merge_shared_host_policy(eff_pol, cmit->second->policy, &pol_src, &lim_src,
                                                  cmit->second->name);
              }
            }

            h.scheduler_desc = launcher_format_scheduler_summary(group_base);
            h.scheduler_source =
                (grp != nullptr && grp->scheduler.has_value()) ? ("group '" + grp->name + "'") : "launcher";
            h.policy_desc = inspect_format_policy_brief(eff_pol);
            h.policy_source = pol_src;
            h.limits_desc = launcher_format_limits_summary(eff_pol.limits);
            h.limits_source = lim_src;
            h.note = "Co-located modules share 1 host PID; use start-group/stop-group/restart-group.";
          } else {
            h.kind = "isolated_process_host";
            h.title = !m.group.empty()
                          ? ("ISOLATED PROCESS HOST (group '" + m.group + "', unit '" + m.name + "', 1 PID)")
                          : ("ISOLATED PROCESS HOST (unit '" + m.name + "', 1 PID)");
            const LauncherScheduler::Config eff_sched =
                launcher_resolve_scheduler_config(group_base, m.scheduler, m.name);
            std::string sched_src = "launcher";

            if (m.scheduler.has_value()) {
              sched_src = "unit '" + m.name + "'";
            } else if (grp != nullptr && grp->scheduler.has_value()) {
              sched_src = "group '" + grp->name + "'";
            }

            h.scheduler_desc = launcher_format_scheduler_summary(eff_sched);
            h.scheduler_source = sched_src;
            h.policy_desc = inspect_format_policy_brief(m.policy);
            h.policy_source = inspect_policy_source(m.policy, grp, m.name);
            h.limits_desc = launcher_format_limits_summary(m.policy.limits);
            h.limits_source = inspect_limits_source(m.policy.limits, grp, m.name);
          }
        }

        h.members.push_back(m.name);
        std::string detail = m.name + "  process-module  lib=" + m.lib;

        if (!m.class_name.empty()) {
          detail += " class=" + m.class_name;
        }

        if (m.period_ms > 0U) {
          detail += " period=" + std::to_string(m.period_ms) + "ms";
        }

        if (!m.required) {
          detail += " optional";
        }

        detail += deps_note;
        h.member_details.push_back(std::move(detail));
      }

      continue;
    }

    const auto pit = proc_map.find(name);

    if (pit != proc_map.end()) {
      const auto& p = *pit->second;
      const auto git = group_map.find(p.group);
      const Launcher::GroupSpec* grp = (git != group_map.end()) ? git->second : nullptr;
      auto& h = get_or_add_host("proc:" + p.name);
      h.kind = "external_process";
      h.title = "EXTERNAL PROCESS (unit '" + p.name + "', 1 PID)";
      h.group = p.group;
      h.scheduler_desc = "OS process";
      h.scheduler_source = "external";
      h.policy_desc = inspect_format_policy_brief(p.policy);
      h.policy_source = inspect_policy_source(p.policy, grp, p.name);
      h.limits_desc = launcher_format_limits_summary(p.policy.limits);
      h.limits_source = inspect_limits_source(p.policy.limits, grp, p.name);

      if (!p.notify_ready) {
        h.note = "notify_ready=false: readiness confirms OS process launch only.";
      }

      h.members.push_back(p.name);
      std::string detail = p.name + "  cmd=" + p.cmd + (p.notify_ready ? "  notify_ready=yes" : "  notify_ready=no");

      if (!p.required) {
        detail += "  optional";
      }

      h.member_details.push_back(std::move(detail));
    }
  }

  return hosts;
}

}  // namespace vlink
