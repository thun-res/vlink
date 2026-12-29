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
#include <vlink/external/launcher/component.h>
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
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "./launcher_server_impl.h"

namespace vlink {

// Launcher::Impl
void Launcher::Impl::record_event_locked(std::string_view unit_name, std::string_view group_name, std::string_view kind,
                                         std::string_view detail) {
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

    if (unit.required && !starting.load(std::memory_order_acquire) && !stop_requested()) {
      fail_run_locked();
    }
  }

  VLOG_E("Launcher: ", err);
  launcher_set_error(error_msg, err);
}

void Launcher::Impl::fail_runner(ProcessRunner& runner, bool is_restart, const std::string& err,
                                 std::string* error_msg) {
  const std::string bounded_err = launcher_truncate_utf8(err, launcher::kMaxDetailSize);

  {
    std::lock_guard lock(mtx);

    for (const size_t uidx : runner.member_indices) {
      units[uidx]->state = UnitState::kFailed;
      units[uidx]->manually_stopped = false;
      units[uidx]->pid = -1;
      units[uidx]->last_error = bounded_err;

      if (!units[uidx]->has_user_status) {
        units[uidx]->status_text.clear();
      }

      record_event_locked(units[uidx]->name, units[uidx]->group, "failed", bounded_err);
    }

    if ((is_restart || (!starting.load(std::memory_order_acquire) && !stop_requested())) &&
        finish_runner_locked(runner, true, "Restart failed; scheduling retry.")) {
      cv.notify_all();
    }
  }

  VLOG_E("Launcher: ", err);
  launcher_set_error(error_msg, err);
}

bool Launcher::Impl::finish_runner_locked(ProcessRunner& runner, bool failed, const std::string& reason,
                                          size_t failed_unit) {
  if (runner.manually_stopped) {
    return false;
  }

  if (stop_requested()) {
    current_run->failed |= failed && runner.required && runner.exit_handled;
    return false;
  }

  ++wait_wakeup_gen;

  if (!runner.can_restart(failed)) {
    if (failed && runner.required) {
      current_run->failed = true;

      if (starting.load(std::memory_order_acquire)) {
        current_run->startup_failure = failed_unit;
      }
    } else if (starting.load(std::memory_order_acquire) ||
               std::none_of(runner.member_indices.begin(), runner.member_indices.end(),
                            [this](size_t i) { return units[i]->self_stop_requested; })) {
      return true;
    }

    mark_stop_requested();
    return true;
  }

  const uint32_t delay = launcher_compute_backoff_ms(runner.policy.restart_delay_ms, runner.restart_count);
  runner.pending_restart = true;
  runner.next_restart_deadline.set_deadline(delay);

  const std::string detail = reason + " (backoff " + std::to_string(delay) + "ms)";

  for (const size_t uidx : runner.member_indices) {
    units[uidx]->self_stop_requested = false;
    record_event_locked(units[uidx]->name, units[uidx]->group, "restart_scheduled", detail);
  }

  return true;
}

bool Launcher::Impl::can_modify_config(std::string* error_msg) const {
  if VUNLIKELY (running.load(std::memory_order_acquire) || starting.load(std::memory_order_acquire) ||
                defer_proxy_stop) {
    launcher_set_error(error_msg, "Cannot modify configuration while launcher is running.");
    return false;
  }

  return true;
}

bool Launcher::Impl::set_config_impl(Config&& cfg, std::optional<std::string_view> path, std::string* error_msg,
                                     const Filter& filter, const LauncherPlan& plan) {
  cfg.log_center_url = Helpers::trim_string(cfg.log_center_url);

  if VUNLIKELY (!launcher_validate_config(cfg, filter, error_msg, is_managed_host, plan)) {
    return false;
  }

  {
    std::lock_guard lock(mtx);
    config = std::move(cfg);

    if (path) {
      source_config_path = *path;
    }
  }

  return true;
}

int64_t Launcher::Impl::limit_start_wait(std::unique_lock<std::mutex>& lock, int64_t remaining,
                                         const LauncherScheduler* busy_scheduler) {
  const bool armed = !starting.load(std::memory_order_acquire) && !stop_requested();
  const uint64_t now_ms = armed ? ElapsedTimer::get_cpu_timestamp() : 0U;

  for (size_t i = 0; i < runners.size(); ++i) {
    const auto& peer = *runners[i];

    if (peer.exit_handled || !peer.process || (!armed && !peer.stop_deadline.is_valid())) {
      continue;
    }

    const auto rem = peer.supervision_remaining(now_ms);

    if (rem < 0 || !peer.process->is_running()) {
      continue;
    }

    if (rem == 0) {
      lock.unlock();
      stop_process_runner(i, StopReason::kWatchdog);
      lock.lock();
      return 0;
    }

    remaining = std::min(remaining, rem);
  }

  if (armed && !is_managed_host) {
    for (const auto& unit : units) {
      if (!unit->is_module || unit->mode != UnitMode::kPlugin || unit->state != UnitState::kRunning ||
          unit->self_stop_requested || unit->watchdog_ms == 0U || unit->scheduler.get() == busy_scheduler) {
        continue;
      }

      const auto rem = unit->watchdog_remaining(now_ms);

      if (rem == 0) {
        if (!unit->required) {
          lock.unlock();
          (void)stop_unit_locked(unit->name, nullptr, true, true, nullptr, StopReason::kWatchdog);
          lock.lock();
        }

        if (unit->required || unit->orphaned) {
          current_run->failed = true;
          mark_stop_requested();
          cv.notify_all();
        }

        return 0;
      }

      if (rem > 0) {
        remaining = std::min(remaining, rem);
      }
    }
  }

  return remaining;
}

bool Launcher::Impl::wait_interruptible(uint32_t delay_ms) {
  if (delay_ms == 0U) {
    return !stop_requested();
  }

  DeadlineTimer deadline(static_cast<int64_t>(delay_ms));
  std::unique_lock lock(mtx);

  while (!stop_requested()) {
    const int64_t rem = deadline.remaining_time();

    if (rem <= 0) {
      return true;
    }

    const auto wait_ms = limit_start_wait(lock, std::min<int64_t>(rem, 50));

    if (wait_ms > 0) {
      (void)cv.wait_for(lock, std::chrono::milliseconds(wait_ms));
    }
  }

  return false;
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
    reverse_steps.swap(started_steps);
  }

  cv.notify_all();
  std::reverse(reverse_steps.begin(), reverse_steps.end());

  bool shutdown_failed = false;

  for (const auto& step : reverse_steps) {
    if (step.kind == ContainerKind::kPluginModule) {
      const auto& unit = *units[step.unit_index];

      if (unit.stopped_phase1) {
        shutdown_failed |= unit.required && unit.orphaned;
        continue;
      }

      std::string error;

      if (!stop_plugin_unit_phase1(step.unit_index, &error)) {
        shutdown_failed |= unit.required;

        if (is_managed_host) {
          (void)launcher_notify_host_unit(unit.name, launcher::kNotifyUnitFailed, error);
        }
      }
    } else if (!stop_process_runner(step.runner_index) && runners[step.runner_index]->required) {
      shutdown_failed = true;
    }
  }

  std::vector<std::shared_ptr<LauncherScheduler>> scheds;
  std::unordered_set<LauncherScheduler*> pinned;

  {
    std::lock_guard lock(mtx);
    current_run->failed |= shutdown_failed;
    scheds = capture_schedulers_locked();
    shared_schedulers.clear();

    for (auto& unit : units) {
      if VUNLIKELY (unit->orphaned) {
        pinned.insert(unit->scheduler.get());
        orphans.push_back(unit);
      } else {
        unit->scheduler.reset();
      }
    }
  }

  for (const auto& sched : scheds) {
    if VUNLIKELY (pinned.count(sched.get()) != 0U) {
      sched->loop().quit(true);
    } else {
      sched->stop();
    }
  }

  for (const auto& step : reverse_steps) {
    if (step.kind == ContainerKind::kPluginModule) {
      release_plugin_unit(units[step.unit_index]);
    }
  }

  scheds.clear();

  factory_cache.clear();
  plugin.clear();

  std::shared_ptr<LauncherNotifySrv> notify_to_close;

  {
    std::lock_guard lock(mtx);
    notify_to_close = std::move(notify_srv);
    notify_transport = {};
  }

  notify_to_close.reset();
  log_center.reset();

  if (!defer_proxy_stop) {
    stop_embedded_proxy();
  }
}

std::vector<std::shared_ptr<LauncherScheduler>> Launcher::Impl::capture_schedulers_locked(
    std::vector<SchedulerDiag>* diagnostics, std::vector<ComponentDiag>* components) const {
  std::vector<std::shared_ptr<LauncherScheduler>> scheds;
  scheds.reserve(shared_schedulers.size());

  std::unordered_map<const LauncherScheduler*, size_t> indices;

  if (diagnostics) {
    diagnostics->resize(shared_schedulers.size());

    if (shared_schedulers.size() > 1U) {
      indices.reserve(shared_schedulers.size());
    }
  }

  for (const auto& [name, sched] : shared_schedulers) {
    if (diagnostics && shared_schedulers.size() > 1U) {
      indices.emplace(sched.get(), scheds.size());
    }

    scheds.push_back(sched);
  }

  uint32_t index = 0U;

  for (const auto& unit : units) {
    if (!unit->selected) {
      continue;
    }

    const uint32_t unit_index = index++;

    if (!unit->scheduler) {
      continue;
    }

    if (components && unit->effective_state() == UnitState::kRunning) {
      const auto* component = dynamic_cast<const LauncherComponentBase*>(unit->module.get());

      if (component) {
        const auto [processed, dropped] = component->sample_counts();
        components->push_back({unit_index, processed, dropped});
      }
    }

    if (unit->is_dedicated) {
      scheds.push_back(unit->scheduler);

      if (diagnostics) {
        diagnostics->emplace_back().unit_indices.push_back(unit_index);
      }
    } else if (diagnostics && !shared_schedulers.empty()) {
      const size_t sched_index = shared_schedulers.size() == 1U ? 0U : indices.at(unit->scheduler.get());
      (*diagnostics)[sched_index].unit_indices.push_back(unit_index);
    }
  }

  return scheds;
}

void Launcher::Impl::capture_unit_locked(const UnitRuntime& unit, uint64_t now_ms, UnitStatus& st) const {
  st.name = unit.name;
  st.group = unit.group;
  st.is_module = unit.is_module;
  st.mode = unit.mode;
  st.state = unit.effective_state();
  st.pid = unit.pid;
  st.exit_code = unit.exit_code;
  st.restart_count = unit.restart_count;
  st.status_text = launcher_truncate_utf8(unit.status_text, launcher::kMaxTextSize);
  st.last_error = launcher_truncate_utf8(unit.last_error, launcher::kMaxDetailSize);
  st.required = unit.required;
  st.ready = (st.state == Launcher::UnitState::kRunning);
  st.ready_age_ms = st.ready && now_ms >= unit.ready_since_ms ? now_ms - unit.ready_since_ms : 0U;
  st.manually_stopped = unit.manually_stopped;
  st.host_key = launcher_truncate_utf8(unit.cached_host_key, launcher::kMaxTextSize);

  st.notify_ready = unit.notify_ready;
  st.watchdog_ms = unit.watchdog_ms;
  st.max_restarts = unit.max_restarts;

  if (unit.is_module && unit.mode == Launcher::UnitMode::kPlugin) {
    if (!st.ready) {
      return;
    }

    const uint64_t last_hb = unit.last_heartbeat_ms.load(std::memory_order_acquire);

    if (last_hb > 0U && now_ms >= last_hb) {
      st.heartbeat_age_ms = static_cast<int64_t>(now_ms - last_hb);
    }
  } else if (unit.runner_index < runners.size()) {
    const auto& runner = *runners[unit.runner_index];
    st.host_members = runner.host_members;
    st.max_restarts = runner.policy.max_restarts;
    st.manually_stopped = unit.manually_stopped || runner.manually_stopped;

    if (runner.process && st.pid > 0) {
      st.limit_status = launcher_truncate_utf8(runner.limit_guard.limit_status(), launcher::kMaxNameSize);
      st.cgroup_path = launcher_truncate_utf8(runner.limit_guard.cgroup_path(), launcher::kMaxPathSize);
    }

    if (runner.pending_restart && !runner.manually_stopped) {
      st.next_restart_ms = runner.next_restart_deadline.remaining_time();
    }

    if (st.ready && runner.kind == ContainerKind::kRawProcess && notify_srv) {
      const uint64_t last_hb = runner.notify_last_heartbeat_ms.load(std::memory_order_acquire);

      if (last_hb > 0U && now_ms >= last_hb) {
        st.heartbeat_age_ms = static_cast<int64_t>(now_ms - last_hb);
      }
    }
  }
}

std::vector<Launcher::UnitStatus> Launcher::Impl::capture_units_locked() const {
  const uint64_t now_ms = ElapsedTimer::get_cpu_timestamp();
  std::vector<Launcher::UnitStatus> result;
  result.reserve(active_unit_order.size());

  for (const auto& unit : units) {
    if (unit->selected) {
      capture_unit_locked(*unit, now_ms, result.emplace_back());
    }
  }

  return result;
}

std::vector<Launcher::LifecycleEvent> Launcher::Impl::capture_events_locked(size_t max_count,
                                                                            uint64_t since_seq) const {
  std::vector<Launcher::LifecycleEvent> out;

  if (event_log.empty() || since_seq >= event_log.back().seq) {
    return out;
  }

  const size_t total = event_log.size();
  const size_t take = (max_count == 0U || max_count >= total) ? total : max_count;
  const size_t begin =
      std::max(total - take,
               static_cast<size_t>(since_seq < event_log.front().seq ? 0U : since_seq - event_log.front().seq + 1U));
  out.reserve(total - begin);

  for (size_t i = begin; i < total; ++i) {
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
  pcfg.dds_impl = config.proxy.dds_impl.empty() ? std::string(launcher::default_transport_scheme())
                                                : launcher_to_lower_ascii(config.proxy.dds_impl);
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

void Launcher::Impl::begin_run_locked() {
  current_run = std::make_shared<RunState>();
  (void)uptime_timer.restart();
  next_event_seq = 0U;
  event_log.clear();
  units.clear();
  unit_index_by_name.clear();
  runner_index_by_key.clear();
  runners.clear();
  started_steps.clear();
  active_unit_order.clear();
  container_order.clear();
}

bool Launcher::Impl::start_locked(const Filter& filter, std::string* error_msg) {
  if VUNLIKELY (running.load(std::memory_order_acquire)) {
    launcher_set_error(error_msg, "Launcher is already running.");
    return false;
  }

  if (!serve_armed_stop.load(std::memory_order_acquire)) {
    stop_requested_ms.store(0U, std::memory_order_release);
  }

  const bool already_starting = starting.exchange(true, std::memory_order_acq_rel);

  struct StartingGuard final {
    std::atomic<bool>& starting_flag;
    std::atomic<bool>& dirty_flag;

    ~StartingGuard() {
      starting_flag.store(false, std::memory_order_release);
      dirty_flag.store(true, std::memory_order_release);
    }
  };

  StartingGuard starting_guard{starting, state_dirty};

  std::vector<std::string> unit_order;
  std::vector<std::string> ordered_containers;
  std::vector<LauncherDagNode> active_nodes;
  std::unordered_map<std::string, std::string> host_specs;

  LauncherPlan plan{&unit_order, &ordered_containers, &active_nodes};
  LauncherSharedHosts shared_hosts;
  plan.shared_hosts = &shared_hosts;
  plan.host_specs = &host_specs;

  if VUNLIKELY (!launcher_validate_config(config, filter, error_msg, is_managed_host, plan)) {
    return false;
  }

  std::unordered_map<std::string_view, LauncherDagNode*> active_node_by_name;
  active_node_by_name.reserve(active_nodes.size());

  for (auto& node : active_nodes) {
    active_node_by_name.emplace(node.name, &node);
  }

  if VUNLIKELY (stop_requested()) {
    host_start_cancelled = is_managed_host;
    launcher_set_error(error_msg, "Startup interrupted by stop request.");
    return false;
  }

  {
    std::lock_guard lock(mtx);

    if (!already_starting) {
      begin_run_locked();
    }

    active_unit_order = std::move(unit_order);
    container_order = std::move(ordered_containers);

    for (size_t i = 0; i < config.modules.size(); ++i) {
      const auto& mod = config.modules[i];
      auto entry = std::make_shared<UnitRuntime>();
      const UnitMode eff_mode = filter.mode.value_or(mod.mode);
      entry->name = mod.name;
      entry->group = mod.group;
      entry->is_module = true;
      entry->is_dedicated = (eff_mode == UnitMode::kPlugin && mod.scheduler.has_value() && mod.scheduler->dedicated);
      entry->required = mod.required;
      entry->mode = eff_mode;

      const auto nit = active_node_by_name.find(mod.name);
      entry->selected = (nit != active_node_by_name.end());

      if (entry->selected) {
        entry->spec_index = i;
        entry->notify_ready = eff_mode == UnitMode::kProcess;
        entry->watchdog_ms = mod.policy.watchdog_ms;
        entry->max_restarts = mod.policy.max_restarts;
        entry->hard_deps = std::move(nit->second->deps);
      }

      if (entry->selected && eff_mode == UnitMode::kPlugin) {
        entry->tick_tracker = std::make_shared<LauncherInFlightTracker>();

        if (!entry->is_dedicated) {
          auto& sched = shared_schedulers[mod.scheduler_group];

          if (!sched) {
            const auto* named =
                mod.scheduler_group.empty() ? nullptr : launcher_find_scheduler_group(config, mod.scheduler_group);
            sched = std::make_shared<LauncherScheduler>(named ? *named : config.scheduler);
            sched->set_auto_tick_armed(false);
          }

          entry->scheduler = sched;
        }
      }

      const size_t uidx = units.size();
      unit_index_by_name.emplace(mod.name, uidx);
      units.push_back(std::move(entry));
    }

    for (size_t i = 0; i < config.processes.size(); ++i) {
      const auto& proc = config.processes[i];
      auto entry = std::make_shared<UnitRuntime>();
      entry->name = proc.name;
      entry->group = proc.group;
      entry->is_module = false;
      entry->required = proc.required;
      entry->mode = UnitMode::kProcess;

      const auto nit = active_node_by_name.find(proc.name);
      entry->selected = (nit != active_node_by_name.end());

      if (entry->selected) {
        entry->spec_index = i;
        entry->notify_ready = proc.notify_ready;
        entry->watchdog_ms = proc.policy.watchdog_ms;
        entry->max_restarts = proc.policy.max_restarts;
        entry->hard_deps = std::move(nit->second->deps);
      }

      const size_t uidx = units.size();
      unit_index_by_name.emplace(proc.name, uidx);
      units.push_back(std::move(entry));
    }

    for (const auto& name : active_unit_order) {
      const size_t uidx = unit_index_by_name.at(name);
      UnitRuntime& unit = *units[uidx];

      if (!active_node_by_name.at(name)->autostart) {
        unit.state = UnitState::kStandby;
      }

      if (unit.mode == UnitMode::kPlugin) {
        unit.cached_host_key = unit.is_dedicated ? ("<dedicated:" + unit.name + ">") : "<in-process>";
        continue;
      }

      const auto host = unit.is_module ? shared_hosts.find(unit.group) : shared_hosts.end();
      unit.cached_host_key = host == shared_hosts.end() ? unit.name : host->second.key;
      const auto [it, inserted] = runner_index_by_key.try_emplace(unit.cached_host_key, runners.size());

      if (inserted) {
        auto runner = std::make_unique<ProcessRunner>();
        runner->key = unit.cached_host_key;
        runner->kind = unit.is_module ? ContainerKind::kProcessHost : ContainerKind::kRawProcess;
        if (unit.is_module) {
          runner->host_spec_line = std::move(host_specs.at(runner->key));

          if (host != shared_hosts.end()) {
            runner->policy = std::move(host->second.policy);
            runner->host_members = std::make_shared<std::vector<std::string>>();
            runner->host_members->reserve(host->second.members);
          } else {
            runner->policy = config.modules[unit.spec_index].policy;
          }
        } else {
          runner->policy = config.processes[unit.spec_index].policy;
        }

        runners.push_back(std::move(runner));
      }

      unit.runner_index = it->second;
      auto& runner = *runners[unit.runner_index];
      runner.member_indices.push_back(uidx);
      runner.required = runner.required || unit.required;
    }

    if (!shared_hosts.empty()) {
      for (const auto& unit : units) {
        if (unit->runner_index == kLauncherInvalidIndex) {
          continue;
        }

        const auto& members = runners[unit->runner_index]->host_members;

        if (members) {
          members->push_back(unit->name);
        }
      }
    }
  }

  if VUNLIKELY (!ensure_embedded_proxy_started(error_msg)) {
    shutdown_all_four_phases();
    return false;
  }

  if VUNLIKELY (!start_log_center(error_msg) || !start_notify_rpc_server(error_msg)) {
    shutdown_all_four_phases();
    return false;
  }

  for (const auto& name : active_unit_order) {
    const auto& unit = units[unit_index_by_name.at(name)];
    const auto& sched = unit->scheduler;

    if (!sched || sched->config().mode == LauncherScheduler::Mode::kSingle) {
      continue;
    }

    auto& node = *active_node_by_name.at(name);
    node.deps = unit->hard_deps;
    launcher_filter_task_deps(node, [this, &sched](const std::string& dep) {
      const auto it = unit_index_by_name.find(dep);
      return it != unit_index_by_name.end() && units[it->second]->scheduler == sched;
    });

    std::weak_ptr<UnitRuntime> weak_unit = unit;

    if VUNLIKELY (!sched->add_task(
                      name, [weak_unit]() { invoke_unit_tick(weak_unit); }, std::move(node.deps),
                      config.modules[unit->spec_index].priority) ||
                  (!node.autostart && !sched->set_task_enabled(name, false))) {
      launcher_set_error(error_msg, "Failed to register scheduler task '" + name + "'.");
      shutdown_all_four_phases();
      return false;
    }
  }

#if defined(__linux__) && !defined(__ANDROID__)
  for (const auto& runner : runners) {
    if (runner->policy.limits.enabled()) {
      LauncherLimitGuard::prepare_cgroup(runner->policy.limits);
    }
  }
#endif

  for (const auto& [name, sched] : shared_schedulers) {
    if VUNLIKELY (stop_requested()) {
      host_start_cancelled = is_managed_host;
      launcher_set_error(error_msg, "Startup interrupted by stop request.");
      shutdown_all_four_phases();
      return false;
    }

    if VUNLIKELY (!sched->start()) {
      launcher_set_error(error_msg, "Failed to start shared scheduler '" + sched->config().name + "'.");
      shutdown_all_four_phases();
      return false;
    }
  }

  if VUNLIKELY (!config.start_groups.empty() && !start_remote_groups(error_msg)) {
    shutdown_all_four_phases();
    return false;
  }

  running.store(true, std::memory_order_release);

  for (const auto& ckey : container_order) {
    if VUNLIKELY (stop_requested()) {
      host_start_cancelled = is_managed_host;
      launcher_set_error(error_msg, "Startup interrupted by stop request.");
      break;
    }

    const std::string_view key(ckey);
    const size_t uidx = Helpers::has_startwith(key, kLauncherGroupPrefix)
                            ? runners[runner_index_by_key.at(ckey)]->member_indices.front()
                            : unit_index_by_name.find(key.substr(kLauncherUnitPrefix.size()))->second;
    const auto& unit = *units[uidx];
    const size_t ridx = unit.runner_index;
    const auto kind = ridx == kLauncherInvalidIndex ? ContainerKind::kPluginModule : runners[ridx]->kind;

    if (active_node_by_name.at(unit.name)->autostart) {
      const bool started = kind == ContainerKind::kPluginModule ? start_plugin_unit(uidx, error_msg)
                                                                : start_process_runner(ridx, false, error_msg);

      if VUNLIKELY (!started) {
        break;
      }
    }

    std::lock_guard lock(mtx);
    started_steps.push_back({kind, uidx, ridx});
  }

  {
    std::unique_lock lock(mtx);

    if VUNLIKELY (current_run->failed || started_steps.size() != container_order.size()) {
      if (current_run->startup_failure != kLauncherInvalidIndex) {
        const auto& unit = *units[current_run->startup_failure];
        launcher_set_error(error_msg, "Unit '" + unit.name + "': " + unit.last_error);
      }

      lock.unlock();
      running.store(false, std::memory_order_release);
      shutdown_all_four_phases();
      return false;
    }

    const uint64_t armed_ms = ElapsedTimer::get_cpu_timestamp();

    for (const auto& unit_ptr : units) {
      if (unit_ptr->is_module && unit_ptr->mode == UnitMode::kPlugin && unit_ptr->state == UnitState::kRunning) {
        unit_ptr->last_heartbeat_ms.store(armed_ms, std::memory_order_release);
      }
    }

    for (const auto& runner : runners) {
      if (runner->process && runner->policy.watchdog_ms > 0U) {
        runner->notify_last_heartbeat_ms.store(armed_ms, std::memory_order_release);
      }
    }
  }

  for (const auto& [name, sched] : shared_schedulers) {
    sched->set_auto_tick_armed(true);
  }

  return true;
}

// Launcher::ResourceLimit
bool Launcher::ResourceLimit::enabled() const noexcept {
  return cpu_quota_pct > 0U || memory_mb > 0U || max_pids > 0U || !cpus.empty();
}

// Launcher::UnitStatus
size_t Launcher::UnitStatus::colocated_count() const noexcept {
  return host_members && !host_members->empty() ? host_members->size() - 1U : 0U;
}

std::vector<std::string> Launcher::UnitStatus::colocated_units() const {
  std::vector<std::string> names;

  if (host_members) {
    names.reserve(colocated_count());

    for (const auto& member : *host_members) {
      if (member != name) {
        names.push_back(member);
      }
    }
  }

  return names;
}

// Launcher
Launcher::Launcher() : impl_(std::make_unique<Impl>()) {}

Launcher::~Launcher() {
  stop();

  if VUNLIKELY (impl_ && !impl_->orphans.empty()) {
    static std::mutex pin_mtx;
    static auto* pinned_impls = new (std::nothrow) std::vector<std::unique_ptr<Impl>>();

    if VUNLIKELY (pinned_impls == nullptr) {
      return;
    }

    std::lock_guard lock(pin_mtx);
    pinned_impls->push_back(std::move(impl_));
  }
}

bool Launcher::load_file(std::string_view path, std::string* error_msg, const std::vector<std::string>& overlays) {
  return launcher_load_manifest(*this, {path, overlays, std::nullopt, {}, std::nullopt}, {}, {}, error_msg);
}

bool Launcher::load_toml(std::string_view toml_content, std::string_view base_dir, std::string* error_msg,
                         const std::vector<std::string>& overlays) {
  return launcher_load_manifest(*this, {base_dir, overlays, toml_content, {}, std::nullopt}, {}, {}, error_msg);
}

bool Launcher::set_config(const Config& config, std::string* error_msg) {
  return set_config(Config(config), error_msg);
}

bool Launcher::set_config(Config&& config, std::string* error_msg) {
  std::lock_guard ctrl_lock(impl_->control_mtx);

  return impl_->can_modify_config(error_msg) &&
         impl_->set_config_impl(std::move(config), std::string_view{}, error_msg);
}

const Launcher::Config& Launcher::config() const noexcept { return impl_->config; }

Launcher::Config Launcher::config_snapshot() const {
  std::lock_guard lock(impl_->mtx);
  return impl_->config;
}

bool Launcher::validate(const Filter& filter, std::string* error_msg) const {
  return launcher_validate_config(config_snapshot(), filter, error_msg, impl_->is_managed_host);
}

bool Launcher::validate_deployment(const Filter& filter, std::vector<DeploymentCheckItem>& out_items,
                                   std::string* error_msg) const {
  out_items.clear();
  std::vector<std::string> active_order;
  LauncherPlan plan{&active_order};
  plan.deployment = true;

  const auto cfg_copy = config_snapshot();

  if VUNLIKELY (!launcher_validate_config(cfg_copy, filter, error_msg, impl_->is_managed_host, plan)) {
    return false;
  }

  return launcher_check_deployment(cfg_copy, filter, active_order, out_items, error_msg) == 0U;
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
    impl_->mark_stop_requested();
  }

  impl_->cv.notify_all();
  impl_->notify_cv.notify_all();
}

int Launcher::wait() {
  std::shared_ptr<Impl::RunState> run;

  {
    std::lock_guard ctrl_lock(impl_->control_mtx);
    std::lock_guard lock(impl_->mtx);
    run = impl_->current_run;

    if (!run) {
      return 0;
    }
  }

  const uint32_t host_wd_ms = impl_->is_managed_host ? LauncherNotify::watchdog_ms() : 0U;
  const uint32_t host_hb_interval = launcher_heartbeat_interval_ms(host_wd_ms);
  bool host_stopping = false;
  int host_exit_code = 0;
  uint64_t last_host_hb_ms = 0U;
  uint64_t last_host_hb_ack_ms = 0U;
  auto host_hb_remaining = [&last_host_hb_ms, host_hb_interval](uint64_t now_ms) -> int64_t {
    if (last_host_hb_ms == 0U || now_ms < last_host_hb_ms || now_ms - last_host_hb_ms >= host_hb_interval) {
      return 0;
    }

    return static_cast<int64_t>(host_hb_interval - (now_ms - last_host_hb_ms));
  };

  std::vector<std::shared_ptr<Process>> exited_processes;
  std::vector<std::pair<size_t, uint64_t>> due_runners;
  std::vector<std::pair<size_t, uint64_t>> timed_out_runners;
  std::vector<std::pair<std::string, uint64_t>> timed_out_plugins;
  std::vector<std::pair<std::string, uint64_t>> self_stopped_plugins;
  std::vector<std::pair<std::shared_ptr<Impl::UnitRuntime>, std::string>> dirty_host_statuses;

  while (impl_->running.load(std::memory_order_acquire) && !impl_->stop_requested()) {
    due_runners.clear();
    timed_out_runners.clear();
    timed_out_plugins.clear();
    self_stopped_plugins.clear();
    dirty_host_statuses.clear();
    bool run_changed = false;
    bool all_host_units_healthy = true;

    {
      std::unique_lock lock(impl_->mtx);

      if VUNLIKELY (impl_->current_run != run) {
        run_changed = true;
      } else {
        const auto scan_start = std::chrono::steady_clock::now();
        const uint64_t now_ms = ElapsedTimer::get_cpu_timestamp();
        std::optional<int64_t> next_wait_ms;

        auto clamp_wait = [&next_wait_ms](int64_t candidate_ms) {
          const int64_t clamped = std::max<int64_t>(1, candidate_ms);

          if (!next_wait_ms.has_value() || clamped < *next_wait_ms) {
            next_wait_ms = clamped;
          }
        };

        const int64_t rem_hb = host_hb_remaining(now_ms);

        if (rem_hb > 0) {
          clamp_wait(rem_hb);
        }

        for (size_t i = 0; i < impl_->runners.size(); ++i) {
          auto& runner = *impl_->runners[i];

          if (runner.exit_handled && runner.process) {
            exited_processes.push_back(std::move(runner.process));
          }

          if (runner.pending_restart && !runner.manually_stopped) {
            const int64_t rem = runner.next_restart_deadline.remaining_time();

            if (rem > 0) {
              clamp_wait(rem);
            } else if (!due_runners.empty() || !impl_->waiting_for_upstream_locked(runner)) {
              due_runners.emplace_back(i, runner.generation);
            }
          } else if (runner.process && (runner.policy.watchdog_ms > 0U || runner.stop_deadline.is_valid()) &&
                     runner.process->is_running()) {
            const auto rem = runner.supervision_remaining(now_ms);

            if VUNLIKELY (rem == 0) {
              timed_out_runners.emplace_back(i, runner.generation);
            } else if (rem > 0) {
              clamp_wait(rem);
            }
          }
        }

        for (const auto& unit_ptr : impl_->units) {
          auto& unit = *unit_ptr;

          if (unit.status_dirty) {
            dirty_host_statuses.emplace_back(unit_ptr, unit.status_text);
            unit.status_dirty = false;
          }

          if (unit.self_stop_requested && impl_->stops_launcher_on_exit(unit) &&
              (unit.state == UnitState::kRunning || unit.state == UnitState::kStopped ||
               unit.state == UnitState::kFailed)) {
            impl_->mark_stop_requested();
            break;
          }

          if (unit.is_module && unit.mode == UnitMode::kPlugin && unit.state == UnitState::kRunning) {
            if (unit.self_stop_requested) {
              self_stopped_plugins.emplace_back(unit.name, unit.generation);
              continue;
            }

            if (unit.watchdog_ms > 0U) {
              const auto rem = unit.watchdog_remaining(now_ms);

              if VUNLIKELY (rem == 0) {
                if (unit.required) {
                  all_host_units_healthy = false;
                }

                timed_out_plugins.emplace_back(unit.name, unit.generation);
              } else if (rem > 0) {
                clamp_wait(rem);
              }
            }
          }
        }

        const bool need_host_hb_now = host_hb_interval > 0U && all_host_units_healthy && rem_hb == 0;

        if (exited_processes.empty() && due_runners.empty() && timed_out_runners.empty() && timed_out_plugins.empty() &&
            self_stopped_plugins.empty() && dirty_host_statuses.empty() && !need_host_hb_now &&
            !impl_->stop_requested()) {
          const uint64_t obs_wakeup_gen = impl_->wait_wakeup_gen;
          auto wake_pred = [this, &run, obs_wakeup_gen]() {
            return !impl_->running.load(std::memory_order_acquire) || impl_->stop_requested() ||
                   impl_->current_run != run || impl_->wait_wakeup_gen != obs_wakeup_gen;
          };

          if (next_wait_ms.has_value()) {
            (void)impl_->cv.wait_until(lock, scan_start + std::chrono::milliseconds(*next_wait_ms), wake_pred);
          } else {
            impl_->cv.wait(lock, wake_pred);
          }
        }
      }
    }

    if VUNLIKELY (run_changed) {
      break;
    }

    if (!exited_processes.empty()) {
      std::lock_guard ctrl_lock(impl_->control_mtx);

      for (const auto& proc : exited_processes) {
        proc->close(true);
      }

      exited_processes.clear();
    }

    auto maybe_send_host_hb = [&last_host_hb_ms, &last_host_hb_ack_ms, host_hb_interval, &host_hb_remaining,
                               &all_host_units_healthy]() {
      if (host_hb_interval > 0U && all_host_units_healthy) {
        const uint64_t now_ms = ElapsedTimer::get_cpu_timestamp();

        if (host_hb_remaining(now_ms) == 0) {
          last_host_hb_ms = now_ms;

          if (launcher_notify_heartbeat_timed(host_hb_interval)) {
            last_host_hb_ack_ms = now_ms;
          }
        }
      }
    };

    maybe_send_host_hb();

    for (const auto& [unit, text] : dirty_host_statuses) {
      maybe_send_host_hb();

      if (!launcher_forward_status(unit->name, text, host_wd_ms, last_host_hb_ack_ms)) {
        std::lock_guard lock(impl_->mtx);

        if (impl_->current_run == run && unit->state == UnitState::kRunning) {
          unit->status_dirty = true;
        }
      }
    }

    maybe_send_host_hb();

    auto stop_plugin = [this, host_hb_interval, &host_hb_remaining, &maybe_send_host_hb, &all_host_units_healthy,
                        &host_stopping](const Impl::UnitRuntime& unit, Impl::StopReason reason) {
      if (unit.required) {
        impl_->mark_stop_requested();
      }

      if (impl_->is_managed_host && (unit.required || !host_stopping)) {
        if (unit.required || std::none_of(impl_->units.begin(), impl_->units.end(), [&unit](const auto& peer) {
              return peer.get() != &unit && peer->active.load(std::memory_order_acquire);
            })) {
          host_stopping = reason == Impl::StopReason::kNormal
                              ? launcher_notify_host_unit(unit.name, launcher::kNotifyHostSelfStop)
                              : LauncherNotify::stopping();
        } else {
          (void)launcher_notify_host_unit(unit.name, launcher::kNotifyStopping);
        }
      }

      if (unit.required) {
        return true;
      }

      auto stop = [this, &unit, reason, host_stopping]() {
        std::string error;
        const bool ok = impl_->stop_unit_locked(unit.name, &error, true, true, nullptr, reason);

        if (impl_->is_managed_host && (!ok || !host_stopping)) {
          const auto kind = ok ? launcher::kNotifyUnitStopped : launcher::kNotifyUnitFailed;
          (void)launcher_notify_host_unit(unit.name, kind, error);
        }

        return ok;
      };

      if (host_stopping || host_hb_interval == 0U || !all_host_units_healthy) {
        return stop();
      }

      static constexpr int64_t kPluginStopWaitCount = 4;
      DeadlineTimer deadline(kLauncherTimerDrainMs +
                             kPluginStopWaitCount *
                                 impl_->effective_stop_timeout(impl_->config.modules[unit.spec_index].policy));
      std::future<bool> stopped;

      try {
        stopped = std::async(std::launch::async, stop);
      } catch (const std::system_error& ex) {
        VLOG_W("Launcher: Cannot start stop worker for '", unit.name, "', stopping synchronously: ", ex.what());
        return stop();
      }

      while (!deadline.has_expired() && !impl_->stop_requested()) {
        {
          std::lock_guard lock(impl_->mtx);
          const uint64_t now_ms = ElapsedTimer::get_cpu_timestamp();

          for (const auto& peer : impl_->units) {
            if (peer.get() != &unit && peer->required && peer->state == UnitState::kRunning &&
                peer->active.load(std::memory_order_acquire) && peer->watchdog_remaining(now_ms) == 0) {
              all_host_units_healthy = false;
              break;
            }
          }
        }

        if (!all_host_units_healthy) {
          break;
        }

        maybe_send_host_hb();
        const int64_t rem_hb = host_hb_remaining(ElapsedTimer::get_cpu_timestamp());

        if (stopped.wait_for(std::chrono::milliseconds(rem_hb)) == std::future_status::ready) {
          break;
        }
      }

      return stopped.get();
    };

    for (const auto& [uname, expected_gen] : self_stopped_plugins) {
      if (impl_->stop_requested()) {
        break;
      }

      std::lock_guard ctrl_lock(impl_->control_mtx);
      size_t uidx = 0U;

      {
        std::lock_guard lock(impl_->mtx);

        if VUNLIKELY (impl_->current_run != run) {
          continue;
        }

        auto uit = impl_->unit_index_by_name.find(uname);

        if (uit == impl_->unit_index_by_name.end() || impl_->units[uit->second]->generation != expected_gen) {
          continue;
        }

        uidx = uit->second;
      }

      const auto& unit = *impl_->units[uidx];
      const bool stop_ok = stop_plugin(unit, Impl::StopReason::kNormal);

      if (!stop_ok && unit.orphaned) {
        std::lock_guard lock(impl_->mtx);
        run->failed = true;
        impl_->mark_stop_requested();
      }
    }

    for (const auto& [ridx, expected_gen] : timed_out_runners) {
      if (impl_->stop_requested()) {
        break;
      }

      std::lock_guard ctrl_lock(impl_->control_mtx);

      {
        std::lock_guard lock(impl_->mtx);

        if VUNLIKELY (impl_->current_run != run || ridx >= impl_->runners.size()) {
          continue;
        }

        const auto& runner = *impl_->runners[ridx];

        if (runner.generation != expected_gen || !runner.process || !runner.process->is_running()) {
          continue;
        }
      }

      impl_->stop_process_runner(ridx, Impl::StopReason::kWatchdog);
    }

    for (const auto& [uname, expected_gen] : timed_out_plugins) {
      if (impl_->stop_requested()) {
        break;
      }

      std::lock_guard ctrl_lock(impl_->control_mtx);
      size_t uidx = 0U;

      {
        std::lock_guard lock(impl_->mtx);

        if VUNLIKELY (impl_->current_run != run) {
          continue;
        }

        auto uit = impl_->unit_index_by_name.find(uname);

        if (uit == impl_->unit_index_by_name.end() || impl_->units[uit->second]->generation != expected_gen ||
            impl_->units[uit->second]->state != UnitState::kRunning) {
          continue;
        }

        uidx = uit->second;
      }

      auto& unit = *impl_->units[uidx];
      (void)stop_plugin(unit, Impl::StopReason::kWatchdog);

      std::lock_guard lock(impl_->mtx);

      if (unit.required || unit.orphaned) {
        run->failed = true;
        impl_->mark_stop_requested();
      }
    }

    if (impl_->is_managed_host && !impl_->stop_requested() &&
        (!self_stopped_plugins.empty() || !timed_out_plugins.empty())) {
      std::lock_guard lock(impl_->mtx);

      if VUNLIKELY (impl_->current_run != run) {
        break;
      }

      bool done = true;
      bool failed = false;

      for (const auto& unit : impl_->units) {
        if (unit->state == UnitState::kFailed) {
          failed = true;
        } else if (unit->selected && unit->state != UnitState::kStopped) {
          done = false;
          break;
        }
      }

      if (done) {
        if (failed) {
          host_exit_code = impl_->units.size() > 1U ? kLauncherHostMemberFailureExit : 1;
        }

        break;
      }
    }

    for (const auto& [ridx, expected_gen] : due_runners) {
      if (impl_->stop_requested()) {
        break;
      }

      std::lock_guard ctrl_lock(impl_->control_mtx);

      {
        std::lock_guard lock(impl_->mtx);

        if VUNLIKELY (impl_->current_run != run || ridx >= impl_->runners.size()) {
          continue;
        }

        auto& runner = *impl_->runners[ridx];

        if (!runner.pending_restart || runner.manually_stopped || runner.generation != expected_gen ||
            runner.next_restart_deadline.remaining_time() > 0) {
          continue;
        }
      }

      (void)impl_->start_process_runner(ridx, true, nullptr);
    }
  }

  std::lock_guard ctrl_lock(impl_->control_mtx);

  if (impl_->current_run == run && impl_->running.exchange(false, std::memory_order_acq_rel)) {
    impl_->mark_stop_requested();

    if (impl_->is_managed_host && !host_stopping) {
      (void)LauncherNotify::stopping();
    }

    impl_->shutdown_all_four_phases();
  }

  std::lock_guard lock(impl_->mtx);
  return run->failed ? 1 : host_exit_code;
}

static void sample_schedulers(const std::vector<std::shared_ptr<LauncherScheduler>>& scheds,
                              std::vector<Launcher::SchedulerDiag>& diagnostics,
                              std::vector<Launcher::RoutineDiag>* routines = nullptr) {
  for (size_t i = 0; i < scheds.size(); ++i) {
    auto& diag = diagnostics[i];
    diag = {scheds[i]->config(), scheds[i]->stats(), std::move(diag.unit_indices)};
    auto& cfg = diag.config;
    cfg.name.resize(launcher_utf8_safe_prefix_len(cfg.name, launcher::kMaxNameSize));

    if VUNLIKELY (cfg.cpus.size() > launcher::kMaxCpuListSize) {
      cfg.cpus.resize(launcher::kMaxCpuListSize);
    }

    if (routines && routines->size() < launcher::kMaxUnitListSize) {
      for (auto& stats : scheds[i]->routine_stats(launcher::kMaxUnitListSize - routines->size())) {
        routines->push_back({static_cast<uint32_t>(i), std::move(stats)});
      }
    }
  }
}

static std::vector<Launcher::DagTaskDiag> collect_dag_diagnostics(
    const std::vector<std::shared_ptr<LauncherScheduler>>& scheds, bool perf, bool include_name = false) {
  std::vector<Launcher::DagTaskDiag> out;

  for (size_t i = 0U; i < scheds.size(); ++i) {
    const auto& sched = scheds[i];
    auto stats = sched->task_stats(perf);

    if (stats.empty()) {
      continue;
    }

    const auto& scfg = sched->config();
    const uint32_t budget_ms = (scfg.mode == LauncherScheduler::Mode::kDeterministic) ? scfg.tick_ms : 0U;
    const auto name_size = include_name ? launcher_utf8_safe_prefix_len(scfg.name, launcher::kMaxNameSize) : 0U;

    if (out.empty()) {
      out.reserve(stats.size());
    }

    for (auto& ts : stats) {
      auto& d = out.emplace_back();
      d.scheduler_index = static_cast<uint32_t>(i);

      if (name_size != 0U) {
        d.scheduler.assign(scfg.name, 0U, name_size);
      }

      d.budget_ms = budget_ms;
      d.name = ts.name.size() <= launcher::kMaxNameSize ? std::move(ts.name)
                                                        : launcher_truncate_utf8(ts.name, launcher::kMaxNameSize);
      d.runs = ts.runs;
      d.failures = ts.failures;
      d.last_us = ts.last_us;
      d.max_us = ts.max_us;
      d.enabled = ts.enabled;
      d.sample_count = ts.sample_count;
      d.p50_us = ts.p50_us;
      d.p95_us = ts.p95_us;
      d.p99_us = ts.p99_us;
      d.rate_hz = ts.rate_hz;
    }
  }

  return out;
}

void Launcher::Impl::capture_processes_locked(InstanceInfo& info) const {
  info.processes.reserve(runners.size() + 1U);
  info.processes.emplace_back().pid = info.pid;

  for (const auto& runner : runners) {
    if (runner->process && (runner->exit_handled || !runner->process->is_running())) {
      continue;
    }

    int64_t pid = runner->process ? runner->process->get_process_id() : -1;

    if (!runner->process) {
      for (const size_t idx : runner->member_indices) {
        if (units[idx]->pid > 0) {
          pid = units[idx]->pid;
          break;
        }
      }
    }

    if (pid > 0) {
      auto& diag = info.processes.emplace_back();
      diag.pid = pid;
      diag.cpu_quota_pct = runner->policy.limits.cpu_quota_pct;
      diag.memory_limit_bytes = runner->policy.limits.memory_mb * 1024ULL * 1024ULL;
    }
  }
}

void Launcher::Impl::send_host_diagnostics(bool perf, bool include_routines) const {
  launcher::StatusRespPacket packet;
  auto& info = packet.info;
  std::vector<std::shared_ptr<LauncherScheduler>> scheds;

  {
    std::lock_guard lock(mtx);

    if (stop_requested()) {
      return;
    }

    scheds = capture_schedulers_locked(&info.schedulers, include_routines ? &packet.components : nullptr);
    info.units.reserve(units.size());

    for (const auto& unit : units) {
      if (unit->selected) {
        info.units.emplace_back().name = unit->name;
      }
    }
  }

  packet.routines_sampled = include_routines;
  sample_schedulers(scheds, info.schedulers, include_routines ? &packet.routines : nullptr);
  info.dag_tasks = collect_dag_diagnostics(scheds, perf);
  Bytes bytes;

  if ((packet >> bytes) && bytes.size() <= launcher::kMaxDiagnosticsBytes) {
    (void)launcher_notify_host_unit({}, launcher::kNotifyDiagnostics, bytes.to_string_view(), 100U);
  }
}

void Launcher::Impl::request_host_diagnostics(InstanceInfo& info, std::vector<RoutineDiag>* routines,
                                              std::vector<ComponentDiag>* components, bool perf) {
  static constexpr uint64_t kRefreshMs = 200U;
  static constexpr uint64_t kMaxAgeMs = 2000U;
  const bool request_details = routines != nullptr || components != nullptr;
  std::vector<std::shared_ptr<const launcher::StatusRespPacket>> samples;
  std::vector<std::pair<std::shared_ptr<Process>, const char*>> requests;

  {
    std::unique_lock control(control_mtx, std::try_to_lock);

    {
      std::lock_guard lock(mtx);
      const auto now = ElapsedTimer::get_cpu_timestamp();

      for (auto& runner : runners) {
        if (runner->kind != ContainerKind::kProcessHost || !runner->process || runner->exit_handled ||
            !runner->process->is_running()) {
          continue;
        }

        const bool need_details = request_details && now >= runner->routines_until_ms;

        if (runner->diagnostics && now - runner->diagnostics_received_ms <= kMaxAgeMs) {
          samples.push_back(runner->diagnostics);

          if (request_details && !runner->diagnostics->routines_sampled) {
            ++info.pending_hosts;
          }
        } else {
          ++info.pending_hosts;
        }

        const bool upgrade = need_details || (perf && now >= runner->perf_until_ms);

        if (perf && control) {
          runner->perf_until_ms = now + launcher::kSampleWindowMs;
        }

        if (request_details && control) {
          runner->routines_until_ms = now + kMaxAgeMs;
        }

        if (control && !stop_requested() && (upgrade || now - runner->diagnostics_requested_ms >= kRefreshMs)) {
          const bool measure = now < runner->perf_until_ms;
          const bool sample = now < runner->routines_until_ms;

          if (measure) {
            requests.emplace_back(runner->process, sample ? "B" : "P");
          } else {
            requests.emplace_back(runner->process, sample ? "R" : "D");
          }

          runner->diagnostics_requested_ms = now;
        }
      }
    }

    for (const auto& [process, command] : requests) {
      std::lock_guard lock(process_io_mtx);
      (void)process->write(command, 0);
    }
  }

  if (samples.empty()) {
    return;
  }

  std::unordered_map<std::string_view, uint32_t> indices;
  indices.reserve(info.units.size());

  for (size_t i = 0; i < info.units.size(); ++i) {
    indices.emplace(info.units[i].name, static_cast<uint32_t>(i));
  }

  for (const auto& snapshot : samples) {
    const auto& sample = snapshot->info;
    std::vector<uint32_t> mapped;
    mapped.reserve(sample.units.size());
    bool current = false;

    for (const auto& unit : sample.units) {
      const auto it = indices.find(unit.name);

      if (it == indices.end()) {
        break;
      }

      const auto pid = info.units[it->second].pid;

      if (pid > 0 && pid != sample.pid) {
        break;
      }

      current = current || pid == sample.pid;
      mapped.push_back(it->second);
    }

    if (!current || mapped.size() != sample.units.size()) {
      continue;
    }

    const auto scheduler_offset = static_cast<uint32_t>(info.schedulers.size());

    for (const auto& scheduler : sample.schedulers) {
      auto& diag = info.schedulers.emplace_back(scheduler);

      for (auto& index : diag.unit_indices) {
        index = mapped[index];
      }
    }

    for (const auto& routine : snapshot->routines) {
      if (!routines || routines->size() >= launcher::kMaxUnitListSize) {
        break;
      }

      routines->emplace_back(routine).scheduler_index += scheduler_offset;
    }

    if (components) {
      for (const auto& component : snapshot->components) {
        const auto index = mapped[component.unit_index];

        if VLIKELY (info.units[index].pid == sample.pid && info.units[index].state == UnitState::kRunning) {
          components->push_back({index, component.processed, component.dropped});
        }
      }
    }

    for (const auto& task : sample.dag_tasks) {
      auto& diag = info.dag_tasks.emplace_back(task);
      diag.scheduler_index += scheduler_offset;

      if (!perf) {
        diag.sample_count = 0U;
      }
    }
  }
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
  };

  ServeActiveGuard serve_guard;

  std::string cfg_name;
  std::string cfg_path;
  launcher::TransportOpts tr_opts;
  bool can_prestart_shm_proxy = false;

  {
    std::lock_guard ctrl_lock(impl_->control_mtx);

    if VUNLIKELY (impl_->running.load(std::memory_order_acquire) || impl_->starting.load(std::memory_order_acquire) ||
                  impl_->defer_proxy_stop) {
      launcher_set_error(error_msg, "Launcher is already running.");
      return 1;
    }

    cfg_name = impl_->config.name;
    cfg_path = impl_->source_config_path;
    tr_opts = launcher::to_raw_transport_opts(impl_->config.transport);
    can_prestart_shm_proxy =
        register_state && !impl_->is_managed_host && impl_->config.proxy.enabled && impl_->config.proxy.use_iox;

    impl_->stop_requested_ms.store(0U, std::memory_order_release);
    impl_->serve_armed_stop.store(true, std::memory_order_release);
    impl_->starting.store(true, std::memory_order_release);
    impl_->defer_proxy_stop = true;
    serve_guard.impl_ptr = impl_.get();
  }

  if VUNLIKELY (!launcher::validate_transport_opts(tr_opts, cfg_name, error_msg)) {
    return 1;
  }

  const auto uses_shm = [&tr_opts](std::string_view url) {
    return launcher::resolve_channel_scheme(url, tr_opts) == "shm";
  };
  const bool prestart_shm_proxy =
      can_prestart_shm_proxy && (uses_shm(tr_opts.announce_url) || uses_shm(tr_opts.status_url) ||
                                 uses_shm(tr_opts.control_url) || uses_shm(tr_opts.notify_url));

  if VUNLIKELY (prestart_shm_proxy && !impl_->ensure_embedded_proxy_started(error_msg)) {
    return 1;
  }

  const int start_sig_seq = g_serve_signal_seq.load(std::memory_order_relaxed);
  serve_guard.install_signals();

  const int32_t self_pid = Utils::get_pid();
  const uint64_t self_start = Utils::get_process_start_time(self_pid);
  const std::string self_host = launcher_truncate_utf8(Utils::get_host_name(), launcher::kMaxNameSize);
  const std::string bounded_cfg_name = launcher_truncate_utf8(cfg_name, launcher::kMaxNameSize);
  const std::string bounded_cfg_path = launcher_truncate_utf8(cfg_path, launcher::kMaxPathSize);
  const std::string instance_id = register_state ? Uuid::random_hex() : std::string{};

  if (register_state) {
    const std::string status_url = launcher::make_status_url(tr_opts, cfg_name);
    std::shared_ptr<LauncherStatusCli> probe_cli;

    if VUNLIKELY (!launcher_open_channel(probe_cli, status_url, tr_opts, error_msg)) {
      return 1;
    }

    if (probe_cli->wait_for_connected(std::chrono::milliseconds(200))) {
      launcher::StatusReqPacket probe_req;
      probe_req.identity_only = true;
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
    std::lock_guard ctrl_lock(impl_->control_mtx);
    std::lock_guard lock(impl_->mtx);
    impl_->begin_run_locked();
  }

  const auto fill_identity = [this, &bounded_cfg_name, &self_host, self_pid, self_start](auto& info,
                                                                                         bool stopping = false) {
    info.name = bounded_cfg_name;
    info.pid = self_pid;
    info.start_time = self_start;
    info.hostname = self_host;

    const bool active = !stopping && !impl_->stop_requested();

    if (active && impl_->starting.load(std::memory_order_acquire)) {
      info.phase = "starting";
    } else {
      info.running = active && is_running();
      info.phase = info.running ? "running" : "stopping";
    }
  };

  auto build_announce_pkt = [this, &fill_identity, &bounded_cfg_path](bool stopping = false) {
    launcher::InstanceAnnouncePacket pkt;
    fill_identity(pkt, stopping);
    pkt.config_path = bounded_cfg_path;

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

      const UnitState state = u->effective_state();

      if (state == UnitState::kRunning) {
        ++pkt.running_count;
      } else if (state == UnitState::kFailed) {
        ++pkt.failed_count;
      }
    }

    return pkt;
  };

  auto build_status_resp = [this, &fill_identity, &bounded_cfg_path, prestart_shm_proxy](
                               const launcher::StatusReqPacket& req, launcher::StatusRespPacket& packet) {
    auto& resp = packet.info;
    fill_identity(resp);

    if (req.identity_only) {
      resp.proxy_use_iox = prestart_shm_proxy;
      return;
    }

    resp.config_path = bounded_cfg_path;

    std::vector<std::shared_ptr<LauncherScheduler>> scheds;
    auto* components = req.include_components ? &packet.components : nullptr;

    {
      std::lock_guard lock(impl_->mtx);
      resp.proxy_enabled = impl_->proxy_active;
      resp.proxy_use_iox = impl_->proxy_use_iox_active;

      if (impl_->uptime_timer.is_active()) {
        const int64_t up = impl_->uptime_timer.get();
        resp.uptime_ms = (up > 0) ? static_cast<uint64_t>(up) : 0U;
      }

      if (req.max_events > 0U) {
        resp.oldest_event_seq = impl_->event_log.empty() ? 0U : impl_->event_log.front().seq;
        resp.events = impl_->capture_events_locked(req.max_events, req.since_seq);
      }

      if (req.events_only) {
        return;
      }

      resp.units = impl_->capture_units_locked();

      if (req.processes) {
        impl_->capture_processes_locked(resp);
      }

      if (req.include_dag) {
        scheds = impl_->capture_schedulers_locked(&resp.schedulers, components);
      }
    }

    if (req.processes) {
      impl_->process_sampler.sample(resp.processes);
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
      packet.routines_sampled = req.include_routines;
      auto* requested = req.include_routines ? &packet.routines : nullptr;
      sample_schedulers(scheds, resp.schedulers, requested);

      resp.dag_tasks = collect_dag_diagnostics(scheds, req.perf);

      if (req.include_hosts) {
        impl_->request_host_diagnostics(resp, requested, components, req.perf);
      }
    }
  };

  auto execute_control_req = [this](const launcher::ControlReqPacket& req, const DeadlineTimer& req_deadline,
                                    const std::string& rid) -> ControlResult {
    ControlResult res;
    res.request_id = rid;

    res.dry_run = (req.op & launcher::kPreviewControl) != 0U;
    const auto op = static_cast<ControlOp>(req.op & ~launcher::kPreviewControl);

    if VUNLIKELY (op > ControlOp::kStopInstance || (res.dry_run && op == ControlOp::kStopInstance)) {
      res.ok = false;
      res.code = "UNSUPPORTED_OP";
      res.message = "Unsupported control operation code.";
      return res;
    }

    const std::string& target_name = req.target;
    const bool is_group_op =
        (op == ControlOp::kStartGroup || op == ControlOp::kStopGroup || op == ControlOp::kRestartGroup);

    if VUNLIKELY (req_deadline.remaining_time() <= 0) {
      res.ok = false;
      res.code = "TIMEOUT";
      res.message = "Control request expired before execution.";

      if (!res.dry_run) {
        std::lock_guard lock(impl_->mtx);
        impl_->record_event_locked(
            is_group_op ? "" : target_name, is_group_op ? target_name : "", "control_expired",
            "[req=" + rid + "] " + std::string(launcher_to_string(op)) + " skipped after timeout");
      }

      return res;
    }

    if (op == ControlOp::kStopInstance) {
      res.ok = true;
      res.code = "OK";
      res.message = "Stop requested.";
      std::lock_guard lock(impl_->mtx);
      impl_->record_event_locked("", "", "control_ok", "[req=" + rid + "] stop_instance: Stop requested.");
      return res;
    }

    if (impl_->starting.load(std::memory_order_acquire)) {
      res.ok = false;
      res.code = "STARTING";
      res.message = "Launcher instance is still starting; retry after startup completes.";
      res.hint = "Inspect live progress with 'vlink-launcher status' or wait with 'wait-ready'.";

      if (!res.dry_run) {
        std::lock_guard lock(impl_->mtx);
        impl_->record_event_locked(is_group_op ? "" : target_name, is_group_op ? target_name : "", "control_failed",
                                   "[req=" + rid + "] " + std::string(launcher_to_string(op)) + ": STARTING");
      }

      return res;
    }

    std::unique_lock ctrl_lock(impl_->control_mtx, std::defer_lock);

    if (!impl_->stop_requested()) {
      ctrl_lock.lock();
    }

    if VUNLIKELY (req_deadline.remaining_time() <= 0) {
      res.ok = false;
      res.code = "TIMEOUT";
      res.message = "Control request expired while waiting for control lock.";
      if (!res.dry_run) {
        std::lock_guard lock(impl_->mtx);
        impl_->record_event_locked(
            is_group_op ? "" : target_name, is_group_op ? target_name : "", "control_expired",
            "[req=" + rid + "] " + std::string(launcher_to_string(op)) + " expired waiting for lock");
      }

      return res;
    }

    if VUNLIKELY (!ctrl_lock || impl_->stop_requested()) {
      res.code = "SHUTTING_DOWN";
      res.message = "Launcher instance is shutting down.";
      return res;
    }

    std::string err;
    bool ok = false;

    switch (op) {
      case ControlOp::kStartUnit:
        ok = impl_->start_unit_locked(target_name, &err, false, false, &res);
        break;
      case ControlOp::kStopUnit:
        ok = impl_->stop_unit_locked(target_name, &err, false, false, &res);
        break;
      case ControlOp::kRestartUnit:
        ok = impl_->restart_unit_locked(target_name, &err, &res);
        break;
      case ControlOp::kStartGroup:
        ok = impl_->start_group_locked(target_name, &err, &res);
        break;
      case ControlOp::kStopGroup:
        ok = impl_->stop_group_locked(target_name, &err, false, &res);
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

    if (!res.dry_run) {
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
    std::shared_ptr<LauncherControlSrv> stop_srv;
    MoveFunction<launcher::InstanceAnnouncePacket()> final_stopping_pkt;

    ~ServeChannelsGuard() {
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
        if (stop_srv) {
          control_srv->visit([](auto& srv) { (void)srv.detach(); });
        } else {
          ctl_loop.wait_for_idle();
        }
      }

      if (ctl_loop_started) {
        ctl_loop.quit(true);
        ctl_loop.wait_for_quit();
      }

      if (stop_rpc_replied.load(std::memory_order_acquire) && control_srv) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
      }

      if (control_srv) {
        control_srv->visit([](auto& srv) { (void)srv.deinit(); });
      }
    }
  };

  ServeChannelsGuard channels;

  if (register_state) {
    channels.final_stopping_pkt = [&build_announce_pkt]() { return build_announce_pkt(true); };
    channels.ctl_loop.set_name("launcher-ctl");
    channels.ctl_loop_started = channels.ctl_loop.async_run();

    if VUNLIKELY (!channels.ctl_loop_started) {
      launcher_set_error(error_msg, "Failed to start launcher control loop for '" + cfg_name + "'.");
      return 1;
    }

    const std::string ctl_url = launcher::make_control_url(tr_opts, cfg_name);

    if VUNLIKELY (!launcher_open_channel(channels.announce_pub, launcher::make_announce_url(tr_opts), tr_opts,
                                         error_msg) ||
                  !launcher_open_channel(channels.status_srv, launcher::make_status_url(tr_opts, cfg_name), tr_opts,
                                         error_msg) ||
                  !launcher_open_channel(channels.control_srv, ctl_url, tr_opts, error_msg)) {
      return 1;
    }

    const bool status_listening = channels.status_srv->listen(
        [&build_status_resp, &instance_id](const launcher::StatusReqPacket& req, launcher::StatusRespPacket& resp) {
          build_status_resp(req, resp);
          resp.instance_id = instance_id;
        });

    const std::string stop_url = launcher::make_stop_url(tr_opts, cfg_name);
    bool control_listening = false;

    auto handle_immediate = [self_pid, &cfg_name, &instance_id, &channels, &execute_control_req](
                                const launcher::ControlReqPacket& req, const DeadlineTimer& deadline,
                                const std::string& rid, ControlResult& out_res) -> bool {
      if VUNLIKELY (req.target_name != cfg_name || req.instance_id != instance_id) {
        out_res.request_id = rid;
        out_res.ok = false;
        out_res.code = "INSTANCE_MISMATCH";
        out_res.message = "Launcher instance mismatch. Verify the target before reconnecting.";
        return true;
      }

      if VUNLIKELY (req.expected_pid > 0 && req.expected_pid != self_pid) {
        out_res.request_id = rid;
        out_res.ok = false;
        out_res.code = "PID_MISMATCH";
        out_res.message = "Target launcher instance PID mismatch (expected " + std::to_string(req.expected_pid) +
                          ", actual " + std::to_string(self_pid) + ").";
        return true;
      }

      if (req.op != static_cast<uint8_t>(ControlOp::kStopInstance)) {
        return false;
      }

      out_res = execute_control_req(req, deadline, rid);

      if (out_res.ok) {
        channels.stop_rpc_replied.store(true, std::memory_order_release);
      }

      return true;
    };

    if (stop_url == ctl_url) {
      control_listening =
          channels.control_srv->listen_for_reply([this, &channels, &execute_control_req, handle_immediate](
                                                     uint64_t rpc_id, const launcher::ControlReqPacket& req) {
            const DeadlineTimer req_deadline(req.timeout_ms);
            std::string rid = req.request_id.empty() ? Uuid::random_hex(12) : launcher_sanitize_token(req.request_id);
            ControlResult stop_res;

            if (handle_immediate(req, req_deadline, rid, stop_res)) {
              const bool should_stop = stop_res.ok;
              (void)channels.control_srv->reply(rpc_id, launcher::ControlRespPacket{std::move(stop_res)});

              if (should_stop) {
                request_stop();
              }

              return;
            }

            MessageLoop::Callback task = [&channels, &execute_control_req, rpc_id, req, req_deadline, rid]() {
              launcher::ControlRespPacket pkt{execute_control_req(req, req_deadline, rid)};
              (void)channels.control_srv->reply(rpc_id, pkt);
            };

            std::unique_lock lock(channels.watch_mtx);
            const bool posted = !channels.watch_done && channels.ctl_loop.post_task(std::move(task));
            lock.unlock();

            if VUNLIKELY (!posted) {
              launcher::ControlRespPacket pkt;
              pkt.result.request_id = std::move(rid);
              pkt.result.code = "SHUTTING_DOWN";
              pkt.result.message = "Launcher instance is shutting down.";
              (void)channels.control_srv->reply(rpc_id, pkt);
            }
          });
    } else {
      if VUNLIKELY (!launcher_open_channel(channels.stop_srv, stop_url, tr_opts, error_msg)) {
        return 1;
      }

      auto listen = [this, &execute_control_req, handle_immediate](LauncherControlSrv& server, bool stop_only) {
        return server.listen([this, &execute_control_req, handle_immediate, stop_only](
                                 const launcher::ControlReqPacket& req, launcher::ControlRespPacket& resp) {
          const std::string rid =
              req.request_id.empty() ? Uuid::random_hex(12) : launcher_sanitize_token(req.request_id);

          if VUNLIKELY (stop_only != (req.op == static_cast<uint8_t>(ControlOp::kStopInstance))) {
            resp.result.request_id = rid;
            resp.result.code = "UNSUPPORTED_OP";
            resp.result.message = "Unsupported operation on this control channel.";
            return;
          }

          DeadlineTimer req_deadline;
          req_deadline.set_deadline_abs(req.local_deadline_ms);

          if (handle_immediate(req, req_deadline, rid, resp.result)) {
            if (resp.result.ok) {
              request_stop();
            }

            return;
          }

          resp.result = execute_control_req(req, req_deadline, rid);
        });
      };

      channels.control_srv->visit([&channels](auto& srv) { (void)srv.attach(&channels.ctl_loop); });
      control_listening = listen(*channels.control_srv, false) && listen(*channels.stop_srv, true);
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

      if (!impl_->stop_requested() && g_serve_signal_seq.load(std::memory_order_relaxed) != start_sig_seq) {
        request_stop();
      }

      if (!channels.watch_done && channels.announce_pub && channels.announce_pub->has_inited() &&
          (impl_->state_dirty.exchange(false, std::memory_order_acq_rel) || announce_elapsed.get() >= 200)) {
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
    return 1;
  }

  if (channels.announce_pub && channels.announce_pub->has_inited()) {
    {
      std::lock_guard lock(channels.watch_mtx);
      impl_->state_dirty.store(true, std::memory_order_release);
    }

    channels.watch_cv.notify_all();
  }

  return wait();
}

bool Launcher::step(std::string_view scheduler_group) {
  std::shared_ptr<LauncherScheduler> sched;

  {
    std::lock_guard lock(impl_->mtx);

    if VUNLIKELY (!is_running()) {
      return false;
    }

    const auto it = impl_->shared_schedulers.find(scheduler_group);

    if VUNLIKELY (it == impl_->shared_schedulers.end()) {
      return false;
    }

    sched = it->second;
  }

  return sched->step();
}

bool Launcher::is_running() const noexcept {
  return impl_->running.load(std::memory_order_acquire) && !impl_->starting.load(std::memory_order_acquire);
}

std::vector<std::string> Launcher::startup_order(const Filter& filter) const {
  std::vector<std::string> order;
  (void)launcher_validate_config(config_snapshot(), filter, nullptr, impl_->is_managed_host, {&order});
  return order;
}

std::string Launcher::export_dot(const Filter& filter, bool schedulers) const {
  const auto cfg = config_snapshot();
  std::vector<LauncherDagNode> nodes;

  if VUNLIKELY (!launcher_validate_config(cfg, filter, nullptr, impl_->is_managed_host,
                                          {nullptr, nullptr, &nodes, schedulers})) {
    return "";
  }

  return launcher_format_dot_graph(cfg.name, nodes);
}

std::vector<Launcher::UnitStatus> Launcher::status() const {
  std::lock_guard lock(impl_->mtx);
  return impl_->capture_units_locked();
}

std::optional<Launcher::UnitStatus> Launcher::unit_status(std::string_view name) const {
  std::lock_guard lock(impl_->mtx);
  const auto it = impl_->unit_index_by_name.find(name);

  if (it == impl_->unit_index_by_name.end() || !impl_->units[it->second]->selected) {
    return std::nullopt;
  }

  const auto& unit = *impl_->units[it->second];
  std::optional<UnitStatus> result(std::in_place);
  impl_->capture_unit_locked(unit, ElapsedTimer::get_cpu_timestamp(), *result);
  return result;
}

std::vector<Launcher::LifecycleEvent> Launcher::events(size_t max_count) const {
  std::lock_guard lock(impl_->mtx);
  return impl_->capture_events_locked(max_count);
}

std::vector<Launcher::SchedulerDiag> Launcher::scheduler_diagnostics() const {
  std::vector<SchedulerDiag> diagnostics;
  std::vector<std::shared_ptr<LauncherScheduler>> scheds;

  {
    std::lock_guard lock(impl_->mtx);
    scheds = impl_->capture_schedulers_locked(&diagnostics);
  }

  sample_schedulers(scheds, diagnostics);
  return diagnostics;
}

std::vector<Launcher::DagTaskDiag> Launcher::dag_diagnostics() const {
  std::vector<std::shared_ptr<LauncherScheduler>> scheds;

  {
    std::lock_guard lock(impl_->mtx);
    scheds = impl_->capture_schedulers_locked();
  }

  return collect_dag_diagnostics(scheds, false, true);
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

  if VUNLIKELY (!launcher.impl_->can_modify_config(error_msg)) {
    return false;
  }

  auto updated = launcher.config_snapshot();

  if (mutator) {
    mutator(updated);
  }

  return launcher.impl_->set_config_impl(std::move(updated), std::nullopt, error_msg);
}

bool launcher_load_manifest(Launcher& launcher, const LauncherManifestSource& source,
                            MoveFunction<void(Launcher::Config&)>&& mutator, const Launcher::Filter& filter,
                            std::string* error_msg, const LauncherPlan& plan) {
  std::lock_guard ctrl_lock(launcher.impl_->control_mtx);

  if VUNLIKELY (!launcher.impl_->can_modify_config(error_msg)) {
    return false;
  }

  Launcher::Config parsed;

  if VUNLIKELY (!launcher_parse_manifest(source, parsed, error_msg)) {
    return false;
  }

  if (mutator) {
    mutator(parsed);
  }

  const auto path = source.text ? std::string_view{} : source.location;
  return launcher.impl_->set_config_impl(std::move(parsed), path, error_msg, filter, plan);
}

static bool inspect_policy_core_equal(const Launcher::ProcessPolicy& a, const Launcher::ProcessPolicy& b) noexcept {
  return launcher_same_restart_policy(a, b) && a.watchdog_ms == b.watchdog_ms;
}

static std::string inspect_policy_source(const Launcher::ProcessPolicy& eff, const Launcher::GroupSpec* grp,
                                         std::string_view unit_name) {
  const Launcher::ProcessPolicy def;

  if (grp != nullptr && !inspect_policy_core_equal(grp->policy, def)) {
    if (inspect_policy_core_equal(eff, grp->policy)) {
      return "group '" + grp->name + "'";
    }
  } else if (inspect_policy_core_equal(eff, def)) {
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
    s += " (max=" + std::to_string(p.max_restarts) + ", delay=" + std::to_string(p.restart_delay_ms) + "ms)";
  }

  if (p.watchdog_ms > 0U) {
    s += " watchdog=" + std::to_string(p.watchdog_ms) + "ms";
  }

  return s;
}

std::vector<LauncherInspectHost> launcher_resolve_inspect_hosts(const Launcher::Config& cfg,
                                                                const Launcher::Filter& filter,
                                                                const std::vector<std::string>& order,
                                                                const LauncherSharedHosts& shared_hosts,
                                                                const std::vector<LauncherDagNode>& nodes) {
  std::unordered_map<std::string_view, const LauncherDagNode*> by_name;
  by_name.reserve(nodes.size());

  for (const auto& node : nodes) {
    by_name.emplace(node.name, &node);
  }

  std::unordered_map<std::string_view, const Launcher::GroupSpec*> group_map;
  std::unordered_map<std::string_view, const Launcher::ModuleSpec*> mod_map;
  std::unordered_map<std::string_view, const Launcher::ProcessSpec*> proc_map;

  for (const auto& g : cfg.groups) {
    group_map.emplace(g.name, &g);
  }

  for (const auto& m : cfg.modules) {
    mod_map.emplace(m.name, &m);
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
    std::string deps_note;
    const auto it = by_name.find(name);

    if (it != by_name.end()) {
      const auto& node = *it->second;

      if (!node.deps.empty()) {
        deps_note += " depends_on=[" + launcher_join_strings(node.deps, ",") + "]";
      }

      if (!node.soft_deps.empty()) {
        deps_note += " after=[" + launcher_join_strings(node.soft_deps, ",") + "]";
      }
    }

    const auto mit = mod_map.find(name);

    if (mit != mod_map.end()) {
      const auto& m = *mit->second;
      const Launcher::UnitMode eff_mode = filter.mode.value_or(m.mode);
      const auto git = group_map.find(m.group);
      const Launcher::GroupSpec* grp = (git != group_map.end()) ? git->second : nullptr;
      const auto* named = m.scheduler_group.empty() ? nullptr : launcher_find_scheduler_group(cfg, m.scheduler_group);

      if (eff_mode == Launcher::UnitMode::kPlugin) {
        const bool is_ded = (m.scheduler.has_value() && m.scheduler->dedicated);
        std::string hkey;

        if (is_ded) {
          hkey = "inproc:unit:" + m.name;
        } else if (named) {
          hkey = "inproc:scheduler:" + named->name;
        } else {
          hkey = "inproc:shared";
        }

        auto& h = get_or_add_host(hkey);

        if (h.kind.empty()) {
          h.kind = is_ded ? "inproc_dedicated" : "inproc_shared";
          h.group = m.group;

          if (is_ded) {
            h.title = "IN-PROCESS DEDICATED (" + m.name + ")";
            h.scheduler_desc = launcher_format_scheduler_summary(
                launcher_resolve_scheduler_config(cfg.scheduler, m.scheduler, m.name));
            h.scheduler_source = "unit '" + m.name + "'";
          } else {
            h.scheduler_source = named ? "scheduler_group '" + named->name + "'" : "launcher";
            h.title =
                "IN-PROCESS SHARED SCHEDULER (" + (named ? h.scheduler_source : "launcher '" + cfg.name + "'") + ")";
            h.scheduler_desc = launcher_format_scheduler_summary(named ? *named : cfg.scheduler);
          }

          h.policy_desc = "in-process plugin (no OS restart/cgroup)";
          h.policy_source = "n/a";
          h.limits_desc = "-";
          h.limits_source = "n/a";
        } else if (h.group != m.group) {
          h.group.clear();
        }

        h.members.push_back(m.name);
        std::string detail = m.name + "  plugin  lib=" + m.lib;

        if (!m.class_name.empty()) {
          detail += " class=" + m.class_name;
        }

        detail += " priority=" + std::to_string(m.priority);

        if (m.period_ms > 0U) {
          detail += " period=" + std::to_string(m.period_ms) + "ms";
        }

        if (!m.required) {
          detail += " optional";
        }

        detail += deps_note;
        h.member_details.push_back(std::move(detail));
      } else {
        const auto host_it = shared_hosts.find(m.group);
        const auto* host = host_it == shared_hosts.end() ? nullptr : &host_it->second;
        const bool shared_group_host = host != nullptr && host->members > 1U;
        const std::string hkey = host ? "host:" + host->key : "host:unit:" + m.name;
        auto& h = get_or_add_host(hkey);

        if (h.kind.empty()) {
          h.group = m.group;

          if (shared_group_host) {
            h.kind = "shared_process_host";
            h.title = "SHARED PROCESS HOST (group '" + m.group + "', 1 PID)";
            if (host->uses_default) {
              h.scheduler_desc = launcher_format_scheduler_summary(
                  launcher_resolve_scheduler_config(cfg.scheduler, std::nullopt, m.group, grp));
              h.scheduler_source = (grp != nullptr && grp->scheduler) ? ("group '" + grp->name + "'") : "launcher";
            } else {
              h.scheduler_desc = host->uses_named ? "see module schedulers" : "dedicated per module";
              h.scheduler_source = "n/a";
            }

            h.note = "Co-located modules share 1 host PID; use start-group/stop-group/restart-group.";
          } else {
            h.kind = "isolated_process_host";
            h.title = !m.group.empty()
                          ? ("ISOLATED PROCESS HOST (group '" + m.group + "', unit '" + m.name + "', 1 PID)")
                          : ("ISOLATED PROCESS HOST (unit '" + m.name + "', 1 PID)");
            if (named) {
              h.scheduler_desc = launcher_format_scheduler_summary(*named);
              h.scheduler_source = "scheduler_group '" + named->name + "'";
            } else {
              h.scheduler_desc = launcher_format_scheduler_summary(
                  launcher_resolve_scheduler_config(cfg.scheduler, m.scheduler, m.name, grp));

              if (m.scheduler) {
                h.scheduler_source = "unit '" + m.name + "'";
              } else if (grp && grp->scheduler) {
                h.scheduler_source = "group '" + grp->name + "'";
              } else {
                h.scheduler_source = "launcher";
              }
            }
          }

          const auto& policy = host ? host->policy : m.policy;
          h.policy_desc = inspect_format_policy_brief(policy);
          h.policy_source = host ? host->policy_source : inspect_policy_source(m.policy, grp, m.name);
          h.limits_desc = launcher_format_limits_summary(policy.limits);
          h.limits_source = host ? host->limits_source : inspect_limits_source(m.policy.limits, grp, m.name);
        }

        h.members.push_back(m.name);
        std::string detail = m.name + "  process-module  lib=" + m.lib;

        if (shared_group_host && named) {
          detail += " scheduler_group=" + named->name + " " + launcher_format_scheduler_summary(*named);
        } else if (shared_group_host && m.scheduler && m.scheduler->dedicated) {
          detail += " dedicated=" + launcher_format_scheduler_summary(
                                        launcher_resolve_scheduler_config(cfg.scheduler, m.scheduler, m.name, grp));
        }

        if (!m.class_name.empty()) {
          detail += " class=" + m.class_name;
        }

        detail += " priority=" + std::to_string(m.priority);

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

      detail += deps_note;
      h.member_details.push_back(std::move(detail));
    }
  }

  return hosts;
}

}  // namespace vlink
