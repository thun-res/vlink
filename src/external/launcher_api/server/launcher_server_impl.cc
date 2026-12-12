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
#include <vlink/base/deadline_timer.h>
#include <vlink/base/logger.h>
#include <vlink/base/process.h>
#include <vlink/base/timer.h>
#include <vlink/base/utils.h>
#include <vlink/base/uuid.h>
//
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#undef min
#undef max
#undef GetMessage
#else
#include <poll.h>
#include <unistd.h>
#endif

#include "./launcher_server_impl.h"

namespace vlink {

static bool is_valid_notify_kind(launcher::NotifyKind kind) noexcept {
  switch (kind) {
    case launcher::kNotifyAttach:
    case launcher::kNotifyReady:
    case launcher::kNotifyHeartbeat:
    case launcher::kNotifyStatus:
    case launcher::kNotifyStopping:
    case launcher::kNotifyHostOk:
    case launcher::kNotifyHostErr:
    case launcher::kNotifyUnitStopped:
    case launcher::kNotifyUnitFailed:
      return true;
  }

  return false;
}

static TaskHandle post_nonblocking_hook(LauncherScheduler& sched, MoveFunction<void()>&& fn) {
  auto& loop = sched.loop();
  PostTaskOptions opts;

  if (loop.get_type() != MessageLoop::kLockfreeType) {
    opts.drop_policy = TaskDropPolicy::kProtected;
  }

  opts.overflow_policy = TaskOverflowPolicy::kReject;
  return (loop.get_type() == MessageLoop::kPriorityType)
             ? loop.post_task_with_priority_handle(std::move(fn), MessageLoop::kHighestPriority, opts)
             : loop.post_task_handle(std::move(fn), opts);
}

static bool run_stop_hook(LauncherScheduler* sched, LauncherModule& module, LauncherContext& ctx, uint32_t stop_ms,
                          std::string& error_msg) {
  if VUNLIKELY (sched == nullptr || !sched->is_running()) {
    error_msg = "Cannot run on_stop() for module '" + ctx.name() + "': scheduler is not running.";
    return false;
  }

  auto stop = [&module, &ctx]() {
    try {
      module.on_stop(ctx);
    } catch (const std::exception& ex) {
      VLOG_E("Launcher: Module '", ctx.name(), "' threw in on_stop(): ", ex.what());
    }
  };

  if (sched->loop().is_in_same_thread()) {
    stop();
    return true;
  }

  auto handle = post_nonblocking_hook(*sched, std::move(stop));
  const bool done = handle.wait(launcher_clamp_timeout_ms(stop_ms));

  if (!done) {
    (void)handle.cancel();
  }

  if VLIKELY (handle.state() == TaskExecutionState::kCompleted) {
    return true;
  }

  error_msg = done ? "Failed to execute on_stop() for module '" + ctx.name() + "'."
                   : "Module '" + ctx.name() + "' timed out in on_stop() after " + std::to_string(stop_ms) + "ms.";
  return false;
}

static void refresh_heartbeat(std::atomic<uint64_t>& last_ms, uint32_t watchdog_ms) noexcept {
  const uint64_t now_ms = ElapsedTimer::get_cpu_timestamp();
  uint64_t prev_ms = last_ms.load(std::memory_order_acquire);

  while (now_ms > prev_ms && !launcher_watchdog_expired(now_ms, prev_ms, watchdog_ms)) {
    if VLIKELY (last_ms.compare_exchange_weak(prev_ms, now_ms, std::memory_order_acq_rel, std::memory_order_acquire)) {
      break;
    }
  }
}

// Launcher::Impl
void Launcher::Impl::invoke_unit_tick(const std::weak_ptr<UnitRuntime>& weak_unit, bool periodic) {
  auto unit = weak_unit.lock();

  if VUNLIKELY (!unit) {
    return;
  }

  if VUNLIKELY (!unit->tick_tracker->acquire()) {
    return;
  }

  LauncherInFlightToken guard(unit->tick_tracker);

  if VUNLIKELY (!unit->active.load(std::memory_order_acquire)) {
    return;
  }

  try {
    unit->module->on_tick(*unit->ctx);
  } catch (const std::exception& ex) {
    if (!periodic) {
      throw;
    }

    VLOG_E("Launcher: Module '", unit->name, "' threw in on_tick(): ", ex.what());
  }
}

void Launcher::Impl::release_plugin_unit(const std::shared_ptr<UnitRuntime>& unit) {
  if VUNLIKELY (unit->orphaned) {
    pinned_libs.insert(unit->module_spec.lib);
    return;
  }

  unit->tick_timer.reset();
  unit->module.reset();
  unit->ctx.reset();

  std::shared_ptr<LauncherScheduler> dedicated;

  if (unit->is_dedicated) {
    std::lock_guard lock(mtx);
    dedicated = std::move(unit->scheduler);
  }

  dedicated.reset();
  unit->factory.reset();
}

std::shared_ptr<LauncherModuleFactory> Launcher::Impl::load_factory(const std::string& lib_name,
                                                                    std::string* error_msg) {
  auto it = factory_cache.find(lib_name);

  if (it != factory_cache.end() && it->second != nullptr) {
    return it->second;
  }

  const auto search_paths = launcher_build_plugin_search_paths(config.plugin_dirs);
  auto factory =
      plugin.load<LauncherModuleFactory>(lib_name, kLauncherModuleAbiMajor, kLauncherModuleAbiMinor, "", search_paths);

  if VUNLIKELY (!factory) {
    launcher_set_error(error_msg, "Failed to load module plugin library '" + lib_name + "'.");
    return nullptr;
  }

  factory_cache[lib_name] = factory;
  return factory;
}

bool Launcher::Impl::stops_launcher_on_exit(const UnitRuntime& unit) const noexcept {
  return !is_managed_host && (unit.required || active_unit_order.size() == 1U);
}

bool Launcher::Impl::start_notify_rpc_server(std::string* error_msg) {
  if (runners.empty()) {
    return true;
  }

  const std::string session_id = Utils::get_pid_str() + "_" + Uuid::random_hex(6);
  const std::string nurl = launcher::make_notify_url(active_transport, session_id);
  std::shared_ptr<LauncherNotifySrv> nsrv;

  if VUNLIKELY (!launcher_open_channel(nsrv, nurl, active_transport, error_msg)) {
    return false;
  }

  Impl* impl_ptr = this;
  const bool listening =
      nsrv->listen([impl_ptr](const launcher::NotifyReqPacket& req, launcher::NotifyRespPacket& resp) {
        resp.ok = false;
        resp.watchdog_ms = 0U;

        if VUNLIKELY (!is_valid_notify_kind(req.kind) || req.pid <= 0) {
          return;
        }

        bool wake_notify = false;
        bool wake_main = false;

        {
          std::lock_guard nlock(impl_ptr->mtx);
          const auto rit = impl_ptr->runner_index_by_key.find(req.runner_key);

          if VUNLIKELY (rit == impl_ptr->runner_index_by_key.end() || rit->second >= impl_ptr->runners.size()) {
            return;
          }

          auto& runner_ptr = impl_ptr->runners[rit->second];

          if VUNLIKELY (runner_ptr->generation != req.generation || runner_ptr->exit_handled) {
            return;
          }

          if ((req.kind == launcher::kNotifyHostOk || req.kind == launcher::kNotifyHostErr ||
               req.kind == launcher::kNotifyUnitStopped || req.kind == launcher::kNotifyUnitFailed) &&
              runner_ptr->kind != ContainerKind::kProcessHost) {
            return;
          }

          if (runner_ptr->notify_owner_pid == 0) {
            runner_ptr->notify_owner_pid = req.pid;
          } else if VUNLIKELY (runner_ptr->notify_owner_pid != req.pid) {
            return;
          }

          if (req.kind == launcher::kNotifyAttach || req.kind == launcher::kNotifyReady ||
              req.kind == launcher::kNotifyHeartbeat || req.kind == launcher::kNotifyHostOk) {
            const bool armed = runner_ptr->process && !impl_ptr->starting.load(std::memory_order_acquire);
            refresh_heartbeat(runner_ptr->notify_last_heartbeat_ms, armed ? runner_ptr->policy.watchdog_ms : 0U);
          }

          resp.ok = true;
          resp.watchdog_ms = runner_ptr->policy.watchdog_ms;

          if (req.kind == launcher::kNotifyReady) {
            runner_ptr->notify_ready_flag = true;
            wake_notify = true;
          } else if (req.kind == launcher::kNotifyStatus) {
            const std::string clean = launcher_sanitize_status_text(req.text);

            for (const size_t uidx : runner_ptr->member_indices) {
              if (!req.unit_name.empty() && impl_ptr->units[uidx]->name != req.unit_name) {
                continue;
              }

              impl_ptr->units[uidx]->status_text = clean;
              impl_ptr->units[uidx]->has_user_status = !clean.empty();
            }

            impl_ptr->state_dirty.store(true, std::memory_order_release);
          } else if (req.kind == launcher::kNotifyHostOk) {
            runner_ptr->host_handshake_done = true;
            runner_ptr->host_handshake_ok = true;
            runner_ptr->notify_ready_flag = true;
            wake_notify = true;
          } else if (req.kind == launcher::kNotifyHostErr) {
            runner_ptr->host_handshake_done = true;
            runner_ptr->host_handshake_ok = false;
            runner_ptr->host_handshake_err = req.text;
            wake_notify = true;
          } else if (req.kind == launcher::kNotifyUnitStopped || req.kind == launcher::kNotifyUnitFailed) {
            const std::string_view target_unit = req.unit_name;
            const std::string detail = launcher_sanitize_status_text(req.text);
            const bool is_failed = (req.kind == launcher::kNotifyUnitFailed);

            for (const size_t uidx : runner_ptr->member_indices) {
              auto& unit = *impl_ptr->units[uidx];

              if (unit.name != target_unit) {
                continue;
              }

              if (is_failed) {
                unit.last_error = detail.empty() ? "Co-located unit failed in host process." : detail;
                const auto& members = runner_ptr->member_indices;
                const bool host_stopping =
                    unit.required || std::none_of(members.begin(), members.end(), [impl_ptr, uidx](size_t idx) {
                      const auto state = impl_ptr->units[idx]->state;
                      return idx != uidx && (state == UnitState::kStarting || state == UnitState::kRunning);
                    });

                if (host_stopping) {
                  unit.state = UnitState::kStopping;
                  impl_ptr->state_dirty.store(true, std::memory_order_release);
                  break;
                }
              }

              unit.state = is_failed ? UnitState::kFailed : UnitState::kStopped;
              unit.pid = -1;

              if (!unit.has_user_status) {
                unit.status_text.clear();
              }

              const std::string fallback_detail = is_failed ? "failed in host process" : "stopped in host process";
              impl_ptr->record_event_locked(unit.name, unit.group, is_failed ? "failed" : "stopped",
                                            detail.empty() ? fallback_detail : detail);
              impl_ptr->state_dirty.store(true, std::memory_order_release);

              if (!is_failed && !runner_ptr->manually_stopped && impl_ptr->stops_launcher_on_exit(unit)) {
                const bool will_always_restart = (runner_ptr->policy.restart == RestartPolicy::kAlways) &&
                                                 (runner_ptr->policy.max_restarts == 0U ||
                                                  runner_ptr->restart_count < runner_ptr->policy.max_restarts);

                if (!will_always_restart) {
                  if (impl_ptr->starting.load(std::memory_order_acquire)) {
                    unit.self_stop_requested = true;
                    ++impl_ptr->wait_wakeup_gen;
                  } else {
                    impl_ptr->stop_requested.store(true, std::memory_order_release);
                    wake_notify = true;
                  }

                  wake_main = true;
                }
              }

              break;
            }
          } else if (req.kind == launcher::kNotifyStopping) {
            for (const size_t uidx : runner_ptr->member_indices) {
              auto& unit = *impl_ptr->units[uidx];

              if (!req.unit_name.empty() &&
                  (unit.name != req.unit_name || runner_ptr->kind != ContainerKind::kProcessHost)) {
                continue;
              }

              if (unit.state != UnitState::kStarting && unit.state != UnitState::kRunning) {
                continue;
              }

              unit.state = UnitState::kStopping;

              if (!unit.has_user_status) {
                unit.status_text = "stopping";
              }
            }

            impl_ptr->state_dirty.store(true, std::memory_order_release);
          }
        }

        if (wake_notify) {
          impl_ptr->notify_cv.notify_all();
        }

        if (wake_main) {
          impl_ptr->cv.notify_all();
        }
      });

  if VUNLIKELY (!listening) {
    launcher_set_error(error_msg, "Failed to listen on VLink notify server '" + nurl + "'.");
    return false;
  }

  std::lock_guard lock(mtx);
  notify_url = nurl;
  notify_srv = std::move(nsrv);
  return true;
}

bool Launcher::Impl::build_host_specs(
    const std::unordered_map<std::string_view, const LauncherDagNode*>& active_node_by_name, std::string* error_msg) {
  for (auto& runner : runners) {
    if (runner->kind != ContainerKind::kProcessHost || runner->member_indices.empty()) {
      continue;
    }

    Config host_cfg;
    host_cfg.name = runner->key;
    host_cfg.plugin_dirs = config.plugin_dirs;

    std::unordered_set<std::string_view> member_names;
    std::unordered_set<std::string_view> scheduler_names;

    for (const size_t uidx : runner->member_indices) {
      const auto& member = *units[uidx];
      member_names.insert(member.name);

      if (!member.module_spec.scheduler_group.empty()) {
        scheduler_names.insert(member.module_spec.scheduler_group);
      }
    }

    if (!scheduler_names.empty()) {
      host_cfg.scheduler_groups.reserve(scheduler_names.size());

      for (const auto& sched : config.scheduler_groups) {
        if (scheduler_names.find(sched.name) != scheduler_names.end()) {
          host_cfg.scheduler_groups.push_back(sched);
        }
      }
    }

    const std::string& first_group = units[runner->member_indices[0]]->group;
    const GroupSpec* gspec = first_group.empty() ? nullptr : find_group_spec(first_group);

    if (runner->member_indices.size() == 1U) {
      const auto& only_mod = units[runner->member_indices[0]]->module_spec;

      {
        std::lock_guard lock(mtx);
        runner->policy = only_mod.policy;
        runner->required = only_mod.required;
        runner->delay_ms = only_mod.delay_ms;
      }

      host_cfg.stop_timeout_ms = effective_stop_timeout(runner->policy);
      host_cfg.start_timeout_ms = effective_start_timeout(runner->policy);
      host_cfg.scheduler =
          launcher_resolve_scheduler_config(config.scheduler, only_mod.scheduler, only_mod.name, gspec);
    } else {
      {
        std::lock_guard lock(mtx);

        uint64_t stop_budget_ms = 0U;

        for (const size_t uidx : runner->member_indices) {
          auto& mpol = units[uidx]->module_spec.policy;
          stop_budget_ms += effective_stop_timeout(mpol);
          mpol.start_timeout_ms = effective_start_timeout(mpol);

          if (runner->policy.restart != RestartPolicy::kNo && mpol.restart != RestartPolicy::kNo &&
              mpol.restart != runner->policy.restart) {
            VLOG_W("Launcher: Conflicting restart policy on shared process host '", runner->key, "' member '",
                   units[uidx]->name, "'; keeping host policy '", launcher_to_string(runner->policy.restart), "'.");
          }

          if (runner->policy.limits.enabled() && mpol.limits.enabled() &&
              !launcher_same_resource_limit(runner->policy.limits, mpol.limits)) {
            VLOG_W("Launcher: Conflicting resource limits on shared process host '", runner->key, "' member '",
                   units[uidx]->name, "'; keeping host limits '", launcher_format_limits_summary(runner->policy.limits),
                   "'.");
          }

          launcher_merge_shared_host_policy(runner->policy, mpol);
        }

        runner->policy.stop_timeout_ms = static_cast<uint32_t>(
            std::clamp<uint64_t>(stop_budget_ms, runner->policy.stop_timeout_ms, std::numeric_limits<uint32_t>::max()));
      }

      host_cfg.stop_timeout_ms = config.stop_timeout_ms;
      host_cfg.start_timeout_ms = config.start_timeout_ms;
      host_cfg.scheduler = launcher_resolve_scheduler_config(config.scheduler, std::nullopt, runner->key, gspec);
    }

    for (const size_t uidx : runner->member_indices) {
      ModuleSpec mspec = units[uidx]->module_spec;
      mspec.mode = UnitMode::kPlugin;

      if (runner->member_indices.size() == 1U) {
        mspec.delay_ms = 0U;
        mspec.scheduler.reset();
      }

      std::vector<std::string> intra_deps;
      std::vector<std::string> intra_after;
      auto nit = active_node_by_name.find(mspec.name);

      if VLIKELY (nit != active_node_by_name.end()) {
        for (const auto& dep : nit->second->deps) {
          if (member_names.find(dep) != member_names.end()) {
            intra_deps.push_back(dep);
          }
        }

        for (const auto& dep : nit->second->soft_deps) {
          if (member_names.find(dep) != member_names.end()) {
            intra_after.push_back(dep);
          }
        }
      }

      mspec.depends_on = std::move(intra_deps);
      mspec.after = std::move(intra_after);
      host_cfg.modules.push_back(std::move(mspec));
    }

    runner->host_spec_line = launcher_serialize_host_spec(host_cfg);

    if VUNLIKELY (runner->host_spec_line.size() > kLauncherMaxHostSpecBytes) {
      launcher_set_error(error_msg, "Serialized host specification for '" + runner->key + "' exceeds 4 MiB limit.");
      return false;
    }

    runner->host_spec_line.push_back('\n');
  }

  return true;
}

bool Launcher::Impl::start_plugin_unit(size_t unit_idx, std::string* error_msg) {
  auto unit_sp = units[unit_idx];
  UnitRuntime& unit = *unit_sp;
  std::weak_ptr<UnitRuntime> weak_unit = unit_sp;

  if (unit.module_spec.delay_ms > 0U) {
    {
      std::lock_guard lock(mtx);
      unit.state = UnitState::kStarting;
      unit.manually_stopped = false;
      unit.status_text = "waiting delay (" + std::to_string(unit.module_spec.delay_ms) + "ms)";
      unit.has_user_status = false;
      unit.last_error.clear();
      state_dirty.store(true, std::memory_order_release);
    }

    if VUNLIKELY (!wait_interruptible(unit.module_spec.delay_ms)) {
      std::lock_guard lock(mtx);
      unit.state = UnitState::kStopped;
      unit.status_text.clear();
      state_dirty.store(true, std::memory_order_release);
      launcher_set_error(error_msg, "Startup cancelled before starting module '" + unit.name + "'.");
      return false;
    }
  }

  {
    std::unique_lock lock(mtx);
    unit.manually_stopped = false;
    std::string dep_err;

    if VUNLIKELY (!unit.hard_deps.empty() &&
                  !check_upstream_hard_deps_locked({unit.name}, unit.name, nullptr, &dep_err)) {
      lock.unlock();
      fail_unit(unit, dep_err, error_msg);
      return false;
    }

    unit.state = UnitState::kStarting;
    unit.status_text = launcher_sanitize_status_text("loading plugin '" + unit.module_spec.lib + "'");
    unit.has_user_status = false;
    unit.last_error.clear();
    state_dirty.store(true, std::memory_order_release);
  }

  std::string load_err;
  auto factory = load_factory(unit.module_spec.lib, &load_err);

  if VUNLIKELY (!factory) {
    fail_unit(unit, load_err, error_msg);
    return false;
  }

  std::unique_ptr<LauncherModule> mod;

  try {
    mod = factory->create(unit.module_spec.class_name);
  } catch (const std::exception& ex) {
    fail_unit(unit, "Module class '" + unit.module_spec.class_name + "' constructor threw: " + std::string(ex.what()),
              error_msg);
    return false;
  }

  if VUNLIKELY (!mod) {
    fail_unit(unit,
              "Module class '" + unit.module_spec.class_name + "' not found in library '" + unit.module_spec.lib + "'.",
              error_msg);
    return false;
  }

  if (unit.is_dedicated) {
    const LauncherScheduler::Config ded_cfg =
        launcher_resolve_scheduler_config(config.scheduler, unit.module_spec.scheduler, unit.name);
    auto new_ded = std::make_shared<LauncherScheduler>(ded_cfg);

    if (ded_cfg.mode == LauncherScheduler::Mode::kDeterministic) {
      (void)new_ded->add_task(unit.name, [weak_unit]() { invoke_unit_tick(weak_unit); }, {}, unit.module_spec.priority);
    }

    bool ded_started = false;
    std::string ded_err;

    try {
      ded_started = new_ded->start();
    } catch (const std::exception& ex) {
      ded_err = ex.what();
      ded_started = false;
    }

    if VUNLIKELY (!ded_started) {
      new_ded.reset();
      fail_unit(unit,
                ded_err.empty() ? ("Failed to start dedicated scheduler for module '" + unit.name + "'.")
                                : ("Failed to start dedicated scheduler for module '" + unit.name + "': " + ded_err),
                error_msg);
      return false;
    }

    std::lock_guard lock(mtx);
    unit.scheduler = std::move(new_ded);
  }

  LauncherScheduler* sched = unit.scheduler.get();

  if VUNLIKELY (sched == nullptr || !sched->is_running()) {
    fail_unit(unit, "No active scheduler for plugin module '" + unit.name + "'.", error_msg);
    return false;
  }

  std::unique_ptr<Timer> prepared_tick_timer;

  if (unit.module_spec.period_ms > 0U && sched->config().mode != LauncherScheduler::Mode::kDeterministic) {
    prepared_tick_timer = std::make_unique<Timer>(unit.module_spec.period_ms, Timer::kInfinite,
                                                  [weak_unit]() { invoke_unit_tick(weak_unit, true); });

    if (sched->loop().get_type() == MessageLoop::kPriorityType) {
      prepared_tick_timer->set_priority(unit.module_spec.priority);
    }

    if VUNLIKELY (!prepared_tick_timer->attach(&sched->loop())) {
      prepared_tick_timer.reset();

      if (unit.is_dedicated && unit.scheduler) {
        unit.scheduler->stop();
      }

      release_plugin_unit(unit_sp);
      fail_unit(unit, "Failed to attach periodic tick timer for module '" + unit.name + "'.", error_msg);
      return false;
    }
  }

  uint64_t expected_epoch = 0U;
  CancellationSource local_cancel;

  {
    std::lock_guard lock(mtx);
    expected_epoch = run_epoch;
    unit.cancel_source = local_cancel;

    if (stop_requested.load(std::memory_order_acquire)) {
      local_cancel.request_cancel();
    }
  }

  unit.last_heartbeat_ms.store(ElapsedTimer::get_cpu_timestamp(), std::memory_order_release);

  LauncherContext::InitData init_data;
  init_data.name = unit.name;
  init_data.group = unit.group;
  init_data.params_json = unit.module_spec.params_json;
  init_data.remaps = unit.module_spec.remaps;
  init_data.watchdog_ms = unit.module_spec.policy.watchdog_ms;
  init_data.priority = unit.module_spec.priority;
  init_data.scheduler = sched;
  init_data.cancellation_token = local_cancel.token();
  init_data.heartbeat_callback = [weak_unit]() {
    auto locked_unit = weak_unit.lock();

    if VLIKELY (locked_unit) {
      refresh_heartbeat(locked_unit->last_heartbeat_ms, locked_unit->module_spec.policy.watchdog_ms);
    }
  };
  init_data.status_callback = [this, weak_unit, expected_epoch](std::string_view text) {
    auto locked_unit = weak_unit.lock();

    if VUNLIKELY (!locked_unit) {
      return;
    }

    bool wake_host = false;

    {
      std::lock_guard lock(mtx);

      if VLIKELY (run_epoch == expected_epoch) {
        locked_unit->has_user_status = !text.empty();
        locked_unit->status_text.assign(text.data(), text.size());
        ++locked_unit->status_seq;
        state_dirty.store(true, std::memory_order_release);

        if (is_managed_host) {
          dirty_status_units.insert(locked_unit->name);
          ++wait_wakeup_gen;
          wake_host = true;
        }
      }
    }

    if (wake_host) {
      cv.notify_all();
    }
  };
  init_data.stop_callback = [this, weak_unit, expected_epoch]() {
    auto locked_unit = weak_unit.lock();

    if VUNLIKELY (!locked_unit) {
      return;
    }

    bool stop_all = false;

    {
      std::lock_guard lock(mtx);

      if VUNLIKELY (run_epoch != expected_epoch) {
        return;
      }

      locked_unit->active.store(false, std::memory_order_release);
      stop_all = locked_unit->state == UnitState::kRunning && stops_launcher_on_exit(*locked_unit) &&
                 !starting.load(std::memory_order_acquire);

      if (stop_all) {
        stop_requested.store(true, std::memory_order_release);
      } else {
        locked_unit->self_stop_requested = true;
        ++wait_wakeup_gen;
      }
    }

    cv.notify_all();

    if (stop_all) {
      notify_cv.notify_all();
    }
  };

  unit.factory = std::move(factory);
  unit.ctx = std::make_unique<LauncherContext>(std::move(init_data));
  unit.module = std::move(mod);
  unit.tick_timer = std::move(prepared_tick_timer);

  {
    std::lock_guard lock(mtx);
    ++unit.generation;
    unit.self_stop_requested = false;
    unit.stopped_phase1 = false;
    unit.orphaned = false;
    unit.status_text = "initializing module (on_init/on_start)";
    unit.has_user_status = false;
    state_dirty.store(true, std::memory_order_release);
  }

  bool init_ok = false;
  bool init_finished = true;
  auto on_start_entered = std::make_shared<std::atomic<bool>>(false);
  auto hook_result = std::make_shared<std::atomic<bool>>(false);
  std::string init_err;
  const uint32_t start_ms = effective_start_timeout(unit.module_spec.policy);

  try {
    DeadlineTimer start_dl(static_cast<int64_t>(start_ms));
    LauncherModule* mod_ptr = unit.module.get();
    LauncherContext* ctx_ptr = unit.ctx.get();
    const std::string unit_name = unit.name;
    const CancellationToken cancel_tok = local_cancel.token();
    auto init_err_shared = std::make_shared<std::string>();
    auto handle = post_nonblocking_hook(
        *sched, [mod_ptr, ctx_ptr, unit_name, on_start_entered, hook_result, init_err_shared, cancel_tok]() {
          try {
            if VUNLIKELY (cancel_tok.is_cancellation_requested() || !mod_ptr->on_init(*ctx_ptr)) {
              ctx_ptr->cancel_timers();
              return;
            }

            if VUNLIKELY (cancel_tok.is_cancellation_requested()) {
              ctx_ptr->cancel_timers();
              return;
            }

            on_start_entered->store(true, std::memory_order_release);

            if VUNLIKELY (!mod_ptr->on_start(*ctx_ptr)) {
              return;
            }

            hook_result->store(true, std::memory_order_release);
          } catch (const std::exception& ex) {
            *init_err_shared = "Module '" + unit_name + "' threw during startup: " + ex.what();
          }
        });
    const TaskExecutionState st = handle.state();
    const bool submitted = handle.valid() && st != TaskExecutionState::kRejected &&
                           st != TaskExecutionState::kCancelled && st != TaskExecutionState::kDropped;

    if VUNLIKELY (!submitted) {
      init_err = "Failed to enqueue startup hooks for module '" + unit.name + "' (queue saturated or stopping).";
      init_ok = false;
    } else {
      bool ready = false;

      while (!ready) {
        if (stop_requested.load(std::memory_order_acquire)) {
          local_cancel.request_cancel();
          init_err = "Startup interrupted while initializing module '" + unit.name + "'.";
          break;
        }

        if (start_ms > 0U && start_dl.remaining_time() <= 0) {
          local_cancel.request_cancel();
          init_err =
              "Module '" + unit.name + "' timed out in on_init/on_start after " + std::to_string(start_ms) + "ms.";
          break;
        }

        const int64_t slice_ms = (start_ms > 0U) ? std::clamp<int64_t>(start_dl.remaining_time(), 1, 50) : int64_t{50};

        if (handle.wait(static_cast<int>(slice_ms))) {
          ready = true;
        }
      }

      if (ready) {
        if (!init_err_shared->empty()) {
          init_err = *init_err_shared;
        }

        init_ok = hook_result->load(std::memory_order_acquire);
      } else {
        (void)handle.cancel();
        const uint32_t grace_ms = effective_stop_timeout(unit.module_spec.policy);
        const TaskExecutionState cur_st = handle.state();

        if (cur_st == TaskExecutionState::kCancelled || cur_st == TaskExecutionState::kCompleted ||
            handle.wait(launcher_clamp_timeout_ms(grace_ms))) {
          init_finished = true;
        } else {
          init_finished = false;
        }

        init_ok = false;
      }
    }
  } catch (const std::exception& ex) {
    init_err = "Module '" + unit.name + "' threw during startup: " + ex.what();
    init_ok = false;
  }

  if VUNLIKELY (!init_ok) {
    const std::string err = init_err.empty() ? ("Module '" + unit.name + "' failed on_init/on_start.") : init_err;
    local_cancel.request_cancel();

    if (init_finished) {
      unit.ctx->cancel_timers();
    }

    const uint32_t stop_ms = effective_stop_timeout(unit.module_spec.policy);
    const bool tasks_drained = init_finished && unit.ctx->drain_tasks(stop_ms);
    const bool coros_drained = init_finished && unit.ctx->drain_coroutines(stop_ms);
    bool drained = tasks_drained && coros_drained;

    if (drained && on_start_entered->load(std::memory_order_acquire)) {
      std::string stop_err;
      drained = run_stop_hook(sched, *unit.module, *unit.ctx, stop_ms, stop_err);

      if VUNLIKELY (!drained) {
        VLOG_W("Launcher: ", stop_err);
      }
    }

    if (unit.is_dedicated && unit.scheduler) {
      if (drained) {
        unit.scheduler->stop();
      } else {
        unit.scheduler->loop().quit(true);
      }
    }

    unit.orphaned = !drained;
    release_plugin_unit(unit_sp);
    fail_unit(unit, err, error_msg);
    return false;
  }

  unit.tick_tracker->reset_accepting();
  bool notify_wait = false;

  {
    std::lock_guard lock(mtx);
    unit.last_heartbeat_ms.store(ElapsedTimer::get_cpu_timestamp(), std::memory_order_release);
    const bool active = !unit.self_stop_requested && !stop_requested.load(std::memory_order_acquire);
    unit.active.store(active, std::memory_order_release);
    unit.state = UnitState::kRunning;

    if (!unit.has_user_status) {
      unit.status_text.clear();
    }

    unit.last_error.clear();

    if (active) {
      record_event_locked(unit.name, unit.group, "ready", "plugin started");
    }

    if (unit.self_stop_requested || unit.module_spec.policy.watchdog_ms > 0U) {
      ++wait_wakeup_gen;
      notify_wait = true;
    }
  }

  if (notify_wait) {
    cv.notify_all();
  }

  if (!unit.active.load(std::memory_order_acquire)) {
    return true;
  }

  if (!unit.is_dedicated && unit.scheduler->config().mode != LauncherScheduler::Mode::kSingle) {
    (void)unit.scheduler->set_task_enabled(unit.name, true);
  }

  if (unit.tick_timer) {
    unit.tick_timer->start();
  }

  return true;
}

bool Launcher::Impl::stop_plugin_unit_phase1(size_t unit_idx, std::string* error_msg) {
  auto unit_sp = units[unit_idx];
  UnitRuntime& unit = *unit_sp;

  if VUNLIKELY (unit.orphaned) {
    launcher_set_error(error_msg, "Module '" + unit.name + "' is orphaned and cannot be stopped.");
    return false;
  }

  if (!unit.module || unit.stopped_phase1) {
    return true;
  }

  unit.stopped_phase1 = true;
  CancellationSource local_cancel;

  {
    std::lock_guard lock(mtx);
    unit.state = UnitState::kStopping;
    local_cancel = unit.cancel_source;
  }

  unit.active.store(false, std::memory_order_release);
  local_cancel.request_cancel();

  if (!unit.is_dedicated && unit.scheduler->config().mode != LauncherScheduler::Mode::kSingle) {
    (void)unit.scheduler->set_task_enabled(unit.name, false);
  }

  if (unit.ctx) {
    unit.ctx->cancel_timers();
  }

  if (unit.tick_timer) {
    unit.tick_timer->stop();
  }

  const uint32_t stop_ms = effective_stop_timeout(unit.module_spec.policy);
  const bool ticks_drained = unit.tick_tracker->drain(stop_ms);
  const bool tasks_drained = unit.ctx ? unit.ctx->drain_tasks(stop_ms) : true;
  const bool coros_drained = unit.ctx ? unit.ctx->drain_coroutines(stop_ms) : true;

  std::string stop_err;
  const bool clean = ticks_drained && tasks_drained && coros_drained &&
                     run_stop_hook(unit.scheduler.get(), *unit.module, *unit.ctx, stop_ms, stop_err);

  if VUNLIKELY (!clean) {
    if (stop_err.empty()) {
      stop_err = "Module '" + unit.name + "' failed to drain in-flight tasks/timers/coroutines within " +
                 std::to_string(stop_ms) + "ms.";
    }

    VLOG_E("Launcher: ", stop_err, " Pinning library.");
    unit.orphaned = true;
    pinned_libs.insert(unit.module_spec.lib);
    launcher_set_error(error_msg, stop_err);
  }

  {
    std::lock_guard lock(mtx);
    unit.state = clean ? UnitState::kStopped : UnitState::kFailed;

    if VUNLIKELY (!clean) {
      unit.last_error = stop_err;
    }
  }

  return clean;
}

bool Launcher::Impl::handle_runner_exit_locked(ProcessRunner& runner, int exit_code, Process::ExitStatus exit_status) {
  if (runner.exit_handled) {
    return false;
  }

  runner.exit_handled = true;
  const bool clean_exit = (exit_status == Process::kNormalExitStatus && exit_code == 0);

  for (const size_t uidx : runner.member_indices) {
    units[uidx]->pid = -1;
    units[uidx]->exit_code = exit_code;
  }

  const UnitState final_state = (clean_exit || runner.manually_stopped) ? UnitState::kStopped : UnitState::kFailed;

  for (const size_t uidx : runner.member_indices) {
    if (units[uidx]->state == UnitState::kStopped || units[uidx]->state == UnitState::kFailed) {
      continue;
    }

    units[uidx]->state = final_state;

    if (!units[uidx]->has_user_status) {
      units[uidx]->status_text.clear();
    }

    if (!clean_exit && !runner.manually_stopped) {
      if (units[uidx]->last_error.empty()) {
        units[uidx]->last_error = "Process exited with code " + std::to_string(exit_code) + ".";
      }

      record_event_locked(units[uidx]->name, units[uidx]->group, "failed", units[uidx]->last_error);
    } else {
      record_event_locked(units[uidx]->name, units[uidx]->group, "stopped",
                          "exited with code " + std::to_string(exit_code));
    }
  }

  return finish_runner_locked(runner, !clean_exit,
                              "Exited with code " + std::to_string(exit_code) + ", scheduling restart.");
}

void Launcher::Impl::on_runner_exited(size_t runner_idx, uint64_t expected_gen, int exit_code,
                                      Process::ExitStatus exit_status) {
  bool notify = false;
  std::shared_ptr<Process> exited_proc;
  LauncherLimitGuard exited_limit;

  {
    std::lock_guard lock(mtx);

    if VUNLIKELY (runner_idx >= runners.size()) {
      return;
    }

    ProcessRunner& runner = *runners[runner_idx];

    if (runner.generation != expected_gen) {
      return;
    }

    exited_proc = runner.process;

    if (runner.handshake_in_progress) {
      for (const size_t uidx : runner.member_indices) {
        units[uidx]->pid = -1;
        units[uidx]->exit_code = exit_code;
      }

      notify = false;
    } else {
      notify = handle_runner_exit_locked(runner, exit_code, exit_status);
      exited_limit = std::move(runner.limit_guard);
    }
  }

  if (exited_proc) {
    exited_proc->kill();
  }

  exited_limit.kill_remaining();

  if (notify) {
    cv.notify_all();
  }
}

bool Launcher::Impl::check_runner_deps_locked(const ProcessRunner& runner, std::string* error_msg) const {
  std::unordered_set<std::string> members;
  members.reserve(runner.member_indices.size());

  for (const size_t uidx : runner.member_indices) {
    members.insert(units[uidx]->name);
  }

  return check_upstream_hard_deps_locked(members, runner.key, nullptr, error_msg);
}

bool Launcher::Impl::start_process_runner(size_t runner_idx, bool is_restart, std::string* error_msg) {
  ProcessRunner& runner = *runners[runner_idx];

  if (!is_restart && runner.delay_ms > 0U) {
    {
      std::lock_guard lock(mtx);

      for (const size_t uidx : runner.member_indices) {
        units[uidx]->state = UnitState::kStarting;
        units[uidx]->status_text = "waiting delay (" + std::to_string(runner.delay_ms) + "ms)";
        units[uidx]->has_user_status = false;
        units[uidx]->last_error.clear();
      }

      state_dirty.store(true, std::memory_order_release);
    }

    if VUNLIKELY (!wait_interruptible(runner.delay_ms)) {
      std::lock_guard lock(mtx);

      for (const size_t uidx : runner.member_indices) {
        units[uidx]->state = UnitState::kStopped;
        units[uidx]->status_text.clear();
      }

      state_dirty.store(true, std::memory_order_release);
      launcher_set_error(error_msg, "Startup cancelled before starting process '" + runner.key + "'.");
      return false;
    }
  }

  uint64_t gen = 0;
  std::shared_ptr<Process> prev_proc;
  LauncherLimitGuard prev_limit;

  {
    std::unique_lock lock(mtx);
    std::string dep_err;

    if VUNLIKELY (!is_restart && !check_runner_deps_locked(runner, &dep_err)) {
      lock.unlock();
      fail_runner(runner, is_restart, dep_err, error_msg);
      return false;
    }

    ++runner.generation;
    gen = runner.generation;
    runner.handshake_in_progress = true;
    runner.exit_handled = false;
    runner.manually_stopped = false;
    runner.pending_restart = false;
    runner.notify_owner_pid = 0;
    runner.notify_ready_flag = false;
    runner.host_handshake_done = false;
    runner.host_handshake_ok = false;
    runner.host_handshake_err.clear();
    runner.notify_last_heartbeat_ms.store(ElapsedTimer::get_cpu_timestamp(), std::memory_order_release);
    prev_proc = std::move(runner.process);
    prev_limit = std::move(runner.limit_guard);

    if (is_restart) {
      ++runner.restart_count;
    } else {
      runner.restart_count = 0U;
    }

    const std::string spawn_text =
        (runner.kind == ContainerKind::kProcessHost) ? "spawning host process" : "spawning process";

    for (const size_t uidx : runner.member_indices) {
      units[uidx]->state = UnitState::kStarting;
      units[uidx]->self_stop_requested = false;
      units[uidx]->manually_stopped = false;
      units[uidx]->restart_count = runner.restart_count;
      units[uidx]->status_text = spawn_text;
      units[uidx]->has_user_status = false;
      units[uidx]->last_error.clear();

      if (is_restart) {
        record_event_locked(units[uidx]->name, units[uidx]->group, "restarting",
                            "restart attempt #" + std::to_string(runner.restart_count));
      }
    }

    state_dirty.store(true, std::memory_order_release);
  }

  if (prev_proc) {
    prev_proc->kill();
    prev_limit.kill_remaining();
    prev_proc->close(true);
    prev_proc.reset();
  }

  prev_limit.release();

  auto proc = std::make_shared<Process>();
  proc->set_inherit_environment(true);
  proc->set_create_group(true);
  proc->set_process_mode(Process::kForwardedMode);

  Process::EnvironmentMap env_map;

  const ProcessSpec* raw_spec = (runner.kind == ContainerKind::kRawProcess && !runner.member_indices.empty())
                                    ? &units[runner.member_indices.front()]->process_spec
                                    : nullptr;

  if (raw_spec != nullptr) {
    for (const auto& kv : raw_spec->env) {
      env_map.emplace(kv.first, kv.second);
    }
  }

  const uint32_t start_timeout_ms = effective_start_timeout(runner.policy);

  int64_t host_handshake_ms = 0;

  if (runner.kind == ContainerKind::kProcessHost && start_timeout_ms > 0U) {
    for (const size_t uidx : runner.member_indices) {
      const auto& mspec = units[uidx]->module_spec;
      host_handshake_ms += static_cast<int64_t>(effective_start_timeout(mspec.policy));

      if (runner.member_indices.size() > 1U) {
        host_handshake_ms += static_cast<int64_t>(mspec.delay_ms);
      }
    }

    host_handshake_ms += static_cast<int64_t>(effective_stop_timeout(runner.policy)) + 1000;
  }

  if (!notify_url.empty()) {
    const uint64_t child_start_budget_ms = (runner.kind == ContainerKind::kProcessHost && host_handshake_ms > 0)
                                               ? static_cast<uint64_t>(host_handshake_ms)
                                               : static_cast<uint64_t>(start_timeout_ms);
    env_map[std::string(launcher::kEnvNotifyUrl)] = notify_url;
    env_map[std::string(launcher::kEnvNotifyKey)] = runner.key;
    env_map[std::string(launcher::kEnvNotifyGen)] = std::to_string(gen);
    env_map[std::string(launcher::kEnvWatchdogMs)] = std::to_string(runner.policy.watchdog_ms);
    env_map[std::string(launcher::kEnvNotifyStartMs)] = std::to_string(child_start_budget_ms);
    env_map[std::string(launcher::kEnvNotifyNative)] = active_transport.native_mode ? "1" : "0";
    env_map[std::string(launcher::kEnvNotifySecurity)] = active_transport.security ? "1" : "0";

    if (!active_transport.allow_ip.empty()) {
      env_map[std::string(launcher::kEnvNotifyAllowIp)] = active_transport.allow_ip;
    }

    if (!active_transport.peer_ip.empty()) {
      env_map[std::string(launcher::kEnvNotifyPeerIp)] = active_transport.peer_ip;
    }

    if (!active_transport.security_key.empty()) {
      env_map[std::string(launcher::kEnvNotifySecKey)] = active_transport.security_key;
    }
  }

  if (!env_map.empty()) {
    proc->set_environment(env_map);
  }

  proc->register_finished_callback([this, runner_idx, gen](int code, Process::ExitStatus status) {
    on_runner_exited(runner_idx, gen, code, status);
    notify_cv.notify_all();
  });

  LauncherLimitGuard new_limit;

  if (runner.kind == ContainerKind::kProcessHost) {
    const std::string host_bin = launcher_resolve_host_binary(config.host_bin);
    std::vector<std::string> args = {"host"};
    proc->start(host_bin, args);

    if VUNLIKELY (!proc->wait_for_started(launcher_clamp_timeout_ms(start_timeout_ms))) {
      {
        std::lock_guard lock(mtx);
        ++runner.generation;
        runner.handshake_in_progress = false;
        runner.pending_restart = false;
      }

      proc->close(true);
      fail_runner(runner, is_restart, "Failed to spawn host binary '" + host_bin + "' for '" + runner.key + "'.",
                  error_msg);
      return false;
    }

    if (runner.policy.limits.enabled()) {
      (void)new_limit.apply(proc->get_process_id(), runner.key, runner.policy.limits);
    }

    if VUNLIKELY (start_timeout_ms == 0U ||
                  proc->write(runner.host_spec_line, launcher_clamp_timeout_ms(start_timeout_ms)) !=
                      runner.host_spec_line.size()) {
      {
        std::lock_guard lock(mtx);
        ++runner.generation;
        runner.handshake_in_progress = false;
        runner.pending_restart = false;
      }

      proc->kill();
      new_limit.kill_remaining();
      proc->close(true);
      new_limit.release();
      fail_runner(runner, is_restart, "Failed to send host specification to '" + runner.key + "'.", error_msg);
      return false;
    }

    {
      std::lock_guard lock(mtx);

      for (const size_t uidx : runner.member_indices) {
        auto& unit = *units[uidx];

        if (unit.state == UnitState::kStarting || unit.state == UnitState::kStopping) {
          unit.pid = proc->get_process_id();
        }

        if (unit.state == UnitState::kStarting && !unit.has_user_status) {
          unit.status_text = "waiting host ready handshake";
        }
      }

      state_dirty.store(true, std::memory_order_release);
    }

    DeadlineTimer deadline(host_handshake_ms);
    bool got_handshake = false;
    bool handshake_ok = false;
    std::string handshake_err;

    {
      std::unique_lock lock(mtx);
      auto handshake_pred = [&runner, &proc, this]() {
        return runner.host_handshake_done || !proc->is_running() || stop_requested.load(std::memory_order_acquire);
      };

      if (!handshake_pred() && host_handshake_ms > 0) {
        const int64_t rem = deadline.remaining_time();

        if (rem > 0) {
          (void)notify_cv.wait_for(lock, std::chrono::milliseconds(rem), handshake_pred);
        }
      }

      if (runner.host_handshake_done) {
        got_handshake = true;
        handshake_ok = runner.host_handshake_ok;
        handshake_err = runner.host_handshake_err;
      }
    }

    if VUNLIKELY ((!got_handshake || !handshake_ok) &&
                  !(is_restart && stop_requested.load(std::memory_order_acquire))) {
      std::string err;

      if (!handshake_err.empty()) {
        err = handshake_err;
      } else if (stop_requested.load(std::memory_order_acquire)) {
        err = "Startup interrupted while waiting for host '" + runner.key + "'.";
      } else if (!proc->is_running()) {
        err = "Host process '" + runner.key + "' exited early (code=" + std::to_string(proc->get_exit_code()) + ").";
      } else {
        err = "Timed out waiting for host '" + runner.key + "' ready handshake.";
      }

      {
        std::lock_guard lock(mtx);
        ++runner.generation;
        runner.handshake_in_progress = false;
        runner.pending_restart = false;
      }

      proc->close_write_channel();
      (void)proc->wait_for_finished(200);
      proc->kill();
      new_limit.kill_remaining();
      (void)proc->wait_for_finished(1000);
      proc->close(true);
      new_limit.release();
      fail_runner(runner, is_restart, err, error_msg);
      return false;
    }
  } else {
    if (!raw_spec->cwd.empty()) {
      proc->set_working_directory(raw_spec->cwd);
    }

    proc->start(raw_spec->cmd, raw_spec->args);

    if VUNLIKELY (!proc->wait_for_started(launcher_clamp_timeout_ms(start_timeout_ms))) {
      {
        std::lock_guard lock(mtx);
        ++runner.generation;
        runner.handshake_in_progress = false;
        runner.pending_restart = false;
      }

      proc->close(true);
      fail_runner(runner, is_restart, "Failed to start process '" + runner.key + "' (" + raw_spec->cmd + ").",
                  error_msg);
      return false;
    }

    if (runner.policy.limits.enabled()) {
      (void)new_limit.apply(proc->get_process_id(), runner.key, runner.policy.limits);
    }

    if (raw_spec->notify_ready && !notify_url.empty()) {
      {
        std::lock_guard lock(mtx);

        for (const size_t uidx : runner.member_indices) {
          units[uidx]->pid = proc->get_process_id();

          if (units[uidx]->state == UnitState::kStarting && !units[uidx]->has_user_status) {
            units[uidx]->status_text = "waiting LauncherNotify::ready()";
          }
        }

        state_dirty.store(true, std::memory_order_release);
      }

      DeadlineTimer ready_deadline(static_cast<int64_t>(start_timeout_ms));
      bool ready_ok = false;

      {
        std::unique_lock lock(mtx);
        auto ready_pred = [&runner, &proc, this]() {
          return runner.notify_ready_flag || !proc->is_running() || stop_requested.load(std::memory_order_acquire);
        };

        if (!ready_pred() && start_timeout_ms > 0U) {
          const int64_t rem = ready_deadline.remaining_time();

          if (rem > 0) {
            (void)notify_cv.wait_for(lock, std::chrono::milliseconds(rem), ready_pred);
          }
        }

        ready_ok = runner.notify_ready_flag;
      }

      if VUNLIKELY (!ready_ok && !(is_restart && stop_requested.load(std::memory_order_acquire))) {
        {
          std::lock_guard lock(mtx);
          ++runner.generation;
          runner.handshake_in_progress = false;
          runner.pending_restart = false;
        }

        proc->close_write_channel();
        proc->terminate();
        (void)proc->wait_for_finished(300);
        proc->kill();
        new_limit.kill_remaining();
        (void)proc->wait_for_finished(1000);
        proc->close(true);
        new_limit.release();
        fail_runner(runner, is_restart,
                    "Process '" + runner.key + "' did not signal LauncherNotify::ready() before timeout/exit.",
                    error_msg);
        return false;
      }
    }
  }

  const int64_t child_pid = proc->get_process_id();
  bool aborted_handoff = false;
  bool early_exit_notify = false;
  std::shared_ptr<Process> early_exit_proc;
  LauncherLimitGuard early_exit_limit;

  {
    std::lock_guard lock(mtx);
    runner.handshake_in_progress = false;

    if VUNLIKELY (stop_requested.load(std::memory_order_acquire) || runner.generation != gen) {
      if (runner.generation == gen) {
        ++runner.generation;

        for (const size_t uidx : runner.member_indices) {
          units[uidx]->pid = -1;

          if (units[uidx]->state == UnitState::kStarting || units[uidx]->state == UnitState::kStopping) {
            units[uidx]->state = UnitState::kStopped;
          }

          if (!units[uidx]->has_user_status) {
            units[uidx]->status_text.clear();
          }
        }

        state_dirty.store(true, std::memory_order_release);
      }

      aborted_handoff = true;
    } else {
      runner.process = std::move(proc);
      runner.limit_guard = std::move(new_limit);

      if (runner.process->is_running()) {
        runner.notify_last_heartbeat_ms.store(ElapsedTimer::get_cpu_timestamp(), std::memory_order_release);

        for (const size_t uidx : runner.member_indices) {
          if (units[uidx]->state != UnitState::kStarting) {
            continue;
          }

          units[uidx]->state = UnitState::kRunning;
          units[uidx]->pid = child_pid;

          if (!units[uidx]->has_user_status) {
            units[uidx]->status_text.clear();
          }

          const std::string detail =
              (runner.kind == ContainerKind::kProcessHost || (raw_spec != nullptr && raw_spec->notify_ready))
                  ? ("pid=" + std::to_string(child_pid) + " (ready)")
                  : ("pid=" + std::to_string(child_pid) + " (started, no notify_ready)");
          record_event_locked(units[uidx]->name, units[uidx]->group, "ready", detail);
        }

        if (runner.policy.watchdog_ms > 0U) {
          ++wait_wakeup_gen;
          early_exit_notify = true;
        }
      } else {
        early_exit_proc = runner.process;
        early_exit_limit = std::move(runner.limit_guard);
        early_exit_notify =
            handle_runner_exit_locked(runner, runner.process->get_exit_code(), runner.process->get_exit_status());
      }
    }
  }

  if (early_exit_proc) {
    early_exit_proc->kill();
    early_exit_limit.kill_remaining();
  }

  if (early_exit_notify) {
    cv.notify_all();
  }

  if VUNLIKELY (aborted_handoff) {
    if (proc) {
      proc->kill();
      new_limit.kill_remaining();
      proc->close(true);
    }

    new_limit.release();
    launcher_set_error(error_msg, "Startup cancelled while starting process '" + runner.key + "'.");
    return false;
  }

  return true;
}

void Launcher::Impl::stop_process_runner(size_t runner_idx, ProcessStop reason) {
  const bool manual_stop = reason == ProcessStop::kManual;
  const bool watchdog = reason == ProcessStop::kWatchdog;
  std::shared_ptr<Process> proc;
  LauncherLimitGuard limit_guard;
  ContainerKind kind = ContainerKind::kRawProcess;
  uint32_t stop_timeout_ms = 0;

  {
    std::lock_guard lock(mtx);

    if VUNLIKELY (runner_idx >= runners.size()) {
      return;
    }

    ProcessRunner& runner = *runners[runner_idx];

    if (watchdog && runner.exit_handled) {
      return;
    }

    ++runner.generation;
    runner.pending_restart = false;

    if (manual_stop) {
      runner.manually_stopped = true;
    }

    kind = runner.kind;
    stop_timeout_ms = effective_stop_timeout(runner.policy);
    proc = std::move(runner.process);
    limit_guard = std::move(runner.limit_guard);

    for (const size_t uidx : runner.member_indices) {
      auto& unit = *units[uidx];

      if (manual_stop) {
        unit.manually_stopped = true;
        unit.last_error.clear();
      }

      if (unit.state == UnitState::kRunning || unit.state == UnitState::kStarting) {
        unit.state = UnitState::kStopping;
      }

      if (watchdog && unit.state == UnitState::kStopping) {
        unit.last_error = "Watchdog timeout.";
        record_event_locked(unit.name, unit.group, "watchdog_timeout",
                            "watchdog timeout (" + std::to_string(runner.policy.watchdog_ms) + "ms)");
      }
    }
  }

  if (watchdog) {
    const auto& runner = *runners[runner_idx];
    VLOG_E("Launcher: Watchdog timeout (", runner.policy.watchdog_ms, "ms) on '", runner.key, "'; terminating.");
  }

  if (proc) {
    DeadlineTimer deadline(launcher_clamp_timeout_ms(stop_timeout_ms));
    bool finished = !proc->is_running();
    proc->close_write_channel();

    if (!finished && kind == ContainerKind::kProcessHost) {
#ifdef _WIN32
      const int grace_ms = static_cast<int>(deadline.remaining_time());
#else
      const int grace_ms = static_cast<int>(std::min<int64_t>(deadline.remaining_time(), 200));
#endif
      finished = proc->wait_for_finished(grace_ms);
    }

    if (!finished && !deadline.has_expired()) {
      proc->terminate();
      finished = proc->wait_for_finished(static_cast<int>(deadline.remaining_time()));
    }

    proc->kill();
    limit_guard.kill_remaining();

    if (!finished) {
      (void)proc->wait_for_finished(1000);
    }

    proc->close(true);
  }

  limit_guard.release();

  {
    std::lock_guard lock(mtx);
    auto& runner = *runners[runner_idx];

    for (const size_t uidx : runner.member_indices) {
      auto& unit = *units[uidx];
      unit.pid = -1;

      if (unit.state == UnitState::kStopping || manual_stop) {
        unit.state = watchdog ? UnitState::kFailed : UnitState::kStopped;

        if (!unit.has_user_status) {
          unit.status_text.clear();
        }
      }

      if (manual_stop) {
        record_event_locked(unit.name, unit.group, "manual_stop", "stopped by operator");
      }
    }

    if (watchdog) {
      finish_runner_locked(runner, true, "Watchdog timeout; scheduling restart.");
    }
  }
}

static std::atomic<bool> g_host_signal_stop{false};

static bool poll_stdin_eof_or_stop(const std::atomic<bool>& stop_watch) {
#ifdef _WIN32
  HANDLE stdin_handle = ::GetStdHandle(STD_INPUT_HANDLE);

  if (stdin_handle == INVALID_HANDLE_VALUE || stdin_handle == nullptr) {
    return false;
  }

  while (!stop_watch.load(std::memory_order_acquire) && !g_host_signal_stop.load(std::memory_order_acquire)) {
    DWORD avail = 0;

    if (!::PeekNamedPipe(stdin_handle, nullptr, 0, nullptr, &avail, nullptr)) {
      const DWORD err = ::GetLastError();

      if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED) {
        return true;
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      continue;
    }

    if (avail > 0) {
      char buf[64];
      DWORD read_bytes = 0;

      if (!::ReadFile(stdin_handle, buf, sizeof(buf), &read_bytes, nullptr) || read_bytes == 0) {
        return true;
      }
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
  }

  return false;
#else
  struct pollfd pfd{};
  pfd.fd = STDIN_FILENO;
  pfd.events = POLLIN;

  while (!stop_watch.load(std::memory_order_acquire) && !g_host_signal_stop.load(std::memory_order_acquire)) {
    const int rc = ::poll(&pfd, 1, 50);

    if VUNLIKELY (rc < 0) {
      if (errno == EINTR) {
        continue;
      }

      return false;
    }

    if (rc == 0) {
      continue;
    }

    if ((pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
      return true;
    }

    if ((pfd.revents & POLLIN) != 0) {
      char buf[64];
      const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));

      if (n <= 0) {
        return true;
      }
    }
  }

  return false;
#endif
}

static bool read_stdin_line_unbuffered(std::string& out_line) {
  out_line.clear();
  out_line.reserve(512U);
  bool overflowed = false;
  auto append_chunk = [&out_line, &overflowed](const char* data, size_t len) -> bool {
    const std::string_view chunk(data, len);
    const size_t nl = chunk.find('\n');
    const std::string_view piece = (nl == std::string_view::npos) ? chunk : chunk.substr(0U, nl);

    for (const char ch : piece) {
      if (ch != '\r') {
        if VUNLIKELY (out_line.size() >= kLauncherMaxHostSpecBytes) {
          overflowed = true;
          return true;
        }

        out_line.push_back(ch);
      }
    }

    return nl != std::string_view::npos;
  };
#ifdef _WIN32
  HANDLE stdin_handle = ::GetStdHandle(STD_INPUT_HANDLE);

  if (stdin_handle == INVALID_HANDLE_VALUE || stdin_handle == nullptr) {
    return false;
  }

  char buf[4096];
  DWORD read_bytes = 0;

  while (::ReadFile(stdin_handle, buf, sizeof(buf), &read_bytes, nullptr) && read_bytes > 0U) {
    if (append_chunk(buf, static_cast<size_t>(read_bytes))) {
      break;
    }
  }

  return !overflowed && !out_line.empty();
#else
  char buf[4096];

  while (true) {
    const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));

    if VUNLIKELY (n < 0) {
      if (errno == EINTR) {
        continue;
      }

      return false;
    }

    if (n == 0 || append_chunk(buf, static_cast<size_t>(n))) {
      break;
    }
  }

  return !overflowed && !out_line.empty();
#endif
}

int run_launcher_host() {
  Utils::set_console_utf8_output();

  struct NotifyShutdownGuard final {
    ~NotifyShutdownGuard() { launcher_notify_shutdown(); }
  } notify_guard;

  std::string spec_line;

  if VUNLIKELY (!read_stdin_line_unbuffered(spec_line)) {
    (void)launcher_notify_host_handshake(false, "Empty host specification on stdin.");
    return 1;
  }

  Launcher::Config host_cfg;
  std::string err;

  if VUNLIKELY (!launcher_deserialize_host_spec(spec_line, host_cfg, &err)) {
    (void)launcher_notify_host_handshake(false, err);
    return 1;
  }

  Logger::init(host_cfg.name);

  Launcher launcher;
  launcher.impl_->is_managed_host = true;

  if VUNLIKELY (!launcher.set_config(std::move(host_cfg), &err)) {
    (void)launcher_notify_host_handshake(false, err);
    return 1;
  }

  g_host_signal_stop.store(false, std::memory_order_release);
  Utils::register_terminate_signal(
      [](int sig) {
        (void)sig;
        g_host_signal_stop.store(true, std::memory_order_release);
      },
      false, false);

  launcher.impl_->serve_armed_stop.store(true, std::memory_order_release);
  std::atomic<bool> watch_stop{false};
  std::thread watcher([&watch_stop, &launcher]() {
    if (poll_stdin_eof_or_stop(watch_stop)) {
      launcher.request_stop();
      return;
    }

    while (!watch_stop.load(std::memory_order_acquire)) {
      if (g_host_signal_stop.load(std::memory_order_acquire)) {
        launcher.request_stop();
        return;
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  });

  struct HostWatcherGuard final {
    std::atomic<bool>& stop_flag;
    std::thread& th;

    ~HostWatcherGuard() {
      stop_flag.store(true, std::memory_order_release);

      if (th.joinable()) {
        th.join();
      }

      Utils::register_terminate_signal(nullptr, false, false);
    }
  } host_guard{watch_stop, watcher};

  const bool started = launcher.start({}, &err);
  launcher.impl_->serve_armed_stop.store(false, std::memory_order_release);

  if VUNLIKELY (!started) {
    (void)launcher_notify_host_handshake(false, err);
    return 1;
  }

  for (const auto& unit : launcher.impl_->units) {
    if (!unit->active.load(std::memory_order_acquire) && !launcher_notify_startup_stop(unit->name)) {
      (void)launcher_notify_host_handshake(false, "Failed to report stopping unit '" + unit->name + "'.");
      return 1;
    }
  }

  if VUNLIKELY (!launcher_notify_host_handshake(true, {})) {
    VLOG_E("Launcher: Host failed to send VLink host-ready handshake; shutting down.");
    launcher.stop();
    return 1;
  }

  if VUNLIKELY (g_host_signal_stop.load(std::memory_order_acquire)) {
    launcher.request_stop();
  }

  const int exit_code = launcher.wait();
  (void)LauncherNotify::stopping();
  return exit_code;
}

bool try_run_launcher_host(int argc, char** argv, int& exit_code) {
  int host_idx = 1;

  if (argc >= 3 && std::string_view(argv[1]) == "--server") {
    host_idx = 2;
  }

  if (argc <= host_idx || std::string_view(argv[host_idx]) != "host") {
    return false;
  }

  for (int i = host_idx + 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);

    if (arg == "-h" || arg == "--help") {
      return false;
    }

    VLOG_E("Launcher: Unknown host argument '", arg, "'.");
    exit_code = 1;
    return true;
  }

  exit_code = run_launcher_host();
  return true;
}

}  // namespace vlink
