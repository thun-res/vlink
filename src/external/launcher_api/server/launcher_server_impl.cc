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
#include <vlink/impl/url.h>
//
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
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

#ifdef VLINK_ENABLE_SECURITY
#include <vlink/extension/security.h>
//
#include <openssl/rand.h>
#endif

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
    case launcher::kNotifyHostSelfStop:
    case launcher::kNotifyDiagnostics:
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

  if (sched->loop().is_in_same_thread()) {
    try {
      module.on_stop(ctx);
    } catch (const std::exception& ex) {
      error_msg = "Module '" + ctx.name() + "' threw in on_stop(): " + ex.what();
    }

    return true;
  }

  auto handle = post_nonblocking_hook(*sched, [&module, &ctx]() { module.on_stop(ctx); });
  const bool done = handle.wait(launcher_clamp_timeout_ms(stop_ms));

  if (!done) {
    (void)handle.cancel();
  }

  const auto state = handle.state();

  if VLIKELY (state == TaskExecutionState::kCompleted) {
    return true;
  }

  if (state == TaskExecutionState::kFailed) {
    error_msg = "Module '" + ctx.name() + "' threw in on_stop().";
    return true;
  }

  error_msg = done ? "Failed to execute on_stop() for module '" + ctx.name() + "'."
                   : "Module '" + ctx.name() + "' timed out in on_stop() after " + std::to_string(stop_ms) + "ms.";
  return false;
}

static void refresh_heartbeat(std::atomic<uint64_t>& last_ms, uint32_t watchdog_ms) noexcept {
  const uint64_t now_ms = ElapsedTimer::get_cpu_timestamp();
  uint64_t prev_ms = last_ms.load(std::memory_order_acquire);

  while (now_ms > prev_ms && launcher_watchdog_remaining(now_ms, prev_ms, watchdog_ms) != 0) {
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
    return;
  }

  unit->tick_timer.reset();
  unit->module.reset();
  unit->ctx.reset();
  unit->cancel_source.reset();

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

static void receive_log(const launcher::LogPacket& packet) {
  const auto level = packet.level == Logger::kFatal ? Logger::kError : static_cast<Logger::Level>(packet.level);

  if (!Logger::is_writable(level)) {
    return;
  }

  const auto timestamp = Helpers::format_date(static_cast<int64_t>(packet.timestamp_ns));
  std::string line;
  line.reserve(timestamp.size() + packet.hostname.size() + packet.app.size() + packet.text.size() + 32U);
  line.append("[").append(timestamp).append(" ").append(packet.hostname).append("/").append(packet.app);
  line.append("#").append(std::to_string(packet.pid)).append("] ");
  if (packet.level == Logger::kFatal) {
    line += "[FATAL] ";
  }

  line += packet.text;
  launcher_sanitize_line(line);

  switch (level) {
    case Logger::kTrace:
      Logger::print<Logger::kTrace>(line);
      break;
    case Logger::kDebug:
      Logger::print<Logger::kDebug>(line);
      break;
    case Logger::kInfo:
      Logger::print<Logger::kInfo>(line);
      break;
    case Logger::kWarn:
      Logger::print<Logger::kWarn>(line);
      break;
    default:
      Logger::print<Logger::kError>(line);
      break;
  }
}

bool Launcher::Impl::start_log_center(std::string* error_msg) {
  if (config.log_center_url.empty()) {
    return true;
  }

  const auto log_plugin = launcher_to_lower_ascii(Logger::extract_filename(Utils::get_env("VLINK_LOG_PLUGIN")));

  if (log_plugin == "vlink-launcher_log" || log_plugin == "libvlink-launcher_log.so" ||
      log_plugin == "libvlink-launcher_log.dylib" || log_plugin == "vlink-launcher_log.dll" ||
      log_plugin == "libvlink-launcher_log.dll") {
    launcher_set_error(error_msg, "The log center cannot forward its own logs through vlink-launcher_log.");
    return false;
  }

  if (!launcher::open_log_channel(log_center, config.log_center_url, launcher::to_transport_opts(config.transport),
                                  error_msg)) {
    return false;
  }

  if (!log_center->listen(receive_log)) {
    launcher_set_error(error_msg, "Failed to subscribe to launcher logs.");
    return false;
  }

  return true;
}

bool Launcher::Impl::start_notify_rpc_server(std::string* error_msg) {
  if (runners.empty()) {
    return true;
  }

  auto transport = launcher::to_transport_opts(config.transport);

  if (transport.notify_url.empty()) {
    transport.notify_url = launcher::make_notify_url(transport, Uuid::random_hex(launcher::kNotifySessionBytes));
  }

  if VUNLIKELY (Url::inspect_transport(transport.notify_url, transport.scheme).scheme == "intra") {
    launcher_set_error(error_msg, "The resolved launcher notification URL cannot use intra:// across processes.");
    return false;
  }

  transport.security_key.clear();

#ifdef VLINK_ENABLE_SECURITY
  if (transport.security) {
    Security::init_openssl_crypto();
    auto key = Bytes::create(32U);

    if VUNLIKELY (RAND_bytes(key.data(), static_cast<int>(key.size())) != 1) {
      launcher_set_error(error_msg, "Failed to initialize launcher notification channel key.");
      return false;
    }

    transport.security_key = Bytes::encode_to_base64(key);
  }
#endif

  std::shared_ptr<LauncherNotifySrv> nsrv;

  if VUNLIKELY (!launcher_open_channel(nsrv, transport.notify_url, transport, error_msg)) {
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

        std::shared_ptr<const launcher::StatusRespPacket> diagnostics;

        if (req.kind == launcher::kNotifyDiagnostics) {
          launcher::StatusRespPacket packet;
          const auto bytes = Bytes::shallow_copy(reinterpret_cast<const uint8_t*>(req.text.data()), req.text.size());

          if VUNLIKELY (!(packet << bytes)) {
            return;
          }

          packet.info.pid = req.pid;
          const auto prefix = std::to_string(req.pid) + "/";

          for (auto& diag : packet.info.schedulers) {
            diag.config.name = launcher_truncate_utf8(prefix + diag.config.name, launcher::kMaxNameSize);
          }

          diagnostics = std::make_shared<launcher::StatusRespPacket>(std::move(packet));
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

          if VUNLIKELY (req.generation == 0U || runner_ptr->generation != req.generation || runner_ptr->exit_handled) {
            return;
          }

          const bool self_stop = req.kind == launcher::kNotifyHostSelfStop;
          const bool unit_failed = req.kind == launcher::kNotifyUnitFailed;

          if ((req.kind == launcher::kNotifyHostOk || req.kind == launcher::kNotifyHostErr || self_stop ||
               req.kind == launcher::kNotifyUnitStopped || unit_failed || diagnostics) &&
              runner_ptr->kind != ContainerKind::kProcessHost) {
            return;
          }

          if (runner_ptr->kind == ContainerKind::kRawProcess && runner_ptr->notify_owner_pid == 0) {
            runner_ptr->notify_owner_pid = req.pid;
          } else if VUNLIKELY (runner_ptr->notify_owner_pid != req.pid) {
            return;
          }

          resp.ok = true;
          resp.watchdog_ms = runner_ptr->policy.watchdog_ms;

          if (!runner_ptr->process && !runner_ptr->handshake_in_progress && !unit_failed &&
              req.kind != launcher::kNotifyHostErr) {
            return;
          }

          if (diagnostics) {
            const auto& info = diagnostics->info;

            if (runner_ptr->process && info.units.size() == runner_ptr->member_indices.size() &&
                info.schedulers.size() <= info.units.size() && info.dag_tasks.size() <= info.units.size() &&
                std::all_of(info.units.begin(), info.units.end(), [impl_ptr, &rit](const auto& unit) {
                  const auto it = impl_ptr->unit_index_by_name.find(unit.name);
                  return it != impl_ptr->unit_index_by_name.end() &&
                         impl_ptr->units[it->second]->runner_index == rit->second;
                })) {
              runner_ptr->diagnostics.swap(diagnostics);
              runner_ptr->diagnostics_received_ms = ElapsedTimer::get_cpu_timestamp();
            }

            return;
          }

          const bool handshake = runner_ptr->kind == ContainerKind::kRawProcess
                                     ? req.kind == launcher::kNotifyReady
                                     : (req.kind == launcher::kNotifyHostOk || req.kind == launcher::kNotifyHostErr);

          if (handshake && runner_ptr->handshake_ms == 0U) {
            runner_ptr->handshake_ms = ElapsedTimer::get_cpu_timestamp();
            wake_notify = true;
          }

          if (req.kind == launcher::kNotifyReady || req.kind == launcher::kNotifyHeartbeat ||
              req.kind == launcher::kNotifyHostOk) {
            const bool armed = runner_ptr->process && !impl_ptr->starting.load(std::memory_order_acquire);
            refresh_heartbeat(runner_ptr->notify_last_heartbeat_ms, armed ? runner_ptr->policy.watchdog_ms : 0U);
          }

          if (req.kind == launcher::kNotifyStatus) {
            auto clean = launcher_sanitize_status_text(req.text);

            if (req.unit_name.empty()) {
              for (const size_t uidx : runner_ptr->member_indices) {
                auto& unit = *impl_ptr->units[uidx];
                unit.status_text = clean;
                unit.has_user_status = !clean.empty();
              }
            } else {
              const auto& index = impl_ptr->unit_index_by_name;
              const auto it = index.find(req.unit_name);

              if (it != index.end() && impl_ptr->units[it->second]->runner_index == rit->second) {
                auto& unit = *impl_ptr->units[it->second];
                unit.has_user_status = !clean.empty();
                unit.status_text = std::move(clean);
              }
            }
          } else if (req.kind == launcher::kNotifyHostOk) {
            runner_ptr->host_handshake_ok = true;
          } else if (req.kind == launcher::kNotifyHostErr) {
            runner_ptr->host_handshake_ok = false;
            runner_ptr->host_handshake_err = req.text;
            wake_notify = true;
          } else if (req.kind == launcher::kNotifyUnitStopped || unit_failed) {
            const std::string_view target_unit = req.unit_name;
            const std::string detail = launcher_sanitize_status_text(req.text);

            for (const size_t uidx : runner_ptr->member_indices) {
              auto& unit = *impl_ptr->units[uidx];

              if (unit.name != target_unit) {
                continue;
              }

              if (unit_failed) {
                unit.last_error = detail.empty() ? "Co-located unit failed in host process." : detail;
              }

              const auto& members = runner_ptr->member_indices;
              const bool stop_launcher = impl_ptr->stops_launcher_on_exit(unit);
              const bool host_stopping =
                  stop_launcher ||
                  (unit_failed && std::none_of(members.begin(), members.end(), [impl_ptr, uidx](size_t idx) {
                     const auto state = impl_ptr->units[idx]->state;
                     return idx != uidx && (state == UnitState::kStarting || state == UnitState::kRunning);
                   }));

              if (host_stopping) {
                wake_main = unit.state != UnitState::kStopping;
                unit.state = UnitState::kStopping;
                unit.self_stop_requested |= !unit_failed && stop_launcher;
                impl_ptr->state_dirty.store(true, std::memory_order_release);
                break;
              }

              unit.state = unit_failed ? UnitState::kFailed : UnitState::kStopped;
              unit.pid = -1;

              if (!unit.has_user_status) {
                unit.status_text.clear();
              }

              const std::string fallback_detail = unit_failed ? "failed in host process" : "requested self stop";
              impl_ptr->record_event_locked(unit.name, unit.group, unit_failed ? "failed" : "stopped",
                                            detail.empty() ? fallback_detail : detail);
              wake_main = true;
              break;
            }
          } else if (req.kind == launcher::kNotifyStopping || self_stop) {
            if ((self_stop || req.unit_name.empty()) && !runner_ptr->stop_deadline.is_valid()) {
              const bool armed = runner_ptr->process && !impl_ptr->starting.load(std::memory_order_acquire);
              const uint64_t now = ElapsedTimer::get_cpu_timestamp();

              if (!armed || runner_ptr->watchdog_remaining(now) != 0) {
                const uint32_t timeout = impl_ptr->effective_stop_timeout(runner_ptr->policy);
                runner_ptr->stop_deadline.set_deadline_abs(now + std::max(1U, timeout));
              }

              wake_notify = true;
              wake_main = true;
            }

            for (const size_t uidx : runner_ptr->member_indices) {
              auto& unit = *impl_ptr->units[uidx];

              if (!self_stop && !req.unit_name.empty() &&
                  (unit.name != req.unit_name || runner_ptr->kind != ContainerKind::kProcessHost)) {
                continue;
              }

              if (self_stop && unit.name == req.unit_name && impl_ptr->stops_launcher_on_exit(unit)) {
                unit.self_stop_requested = true;
              }

              if (unit.state != UnitState::kStarting && unit.state != UnitState::kRunning) {
                continue;
              }

              unit.state = UnitState::kStopping;
              wake_main = true;

              if (!unit.has_user_status) {
                unit.status_text = "stopping";
              }
            }

            impl_ptr->state_dirty.store(true, std::memory_order_release);
          }

          if (wake_main) {
            ++impl_ptr->wait_wakeup_gen;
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
    launcher_set_error(error_msg, "Failed to listen on VLink notify server '" + transport.notify_url + "'.");
    return false;
  }

  std::lock_guard lock(mtx);
  notify_transport = std::move(transport);
  notify_srv = std::move(nsrv);
  return true;
}

bool Launcher::Impl::start_plugin_unit(size_t unit_idx, std::string* error_msg) {
  auto unit_sp = units[unit_idx];
  UnitRuntime& unit = *unit_sp;
  std::weak_ptr<UnitRuntime> weak_unit = unit_sp;
  const auto& spec = config.modules[unit.spec_index];
  const uint32_t start_ms = effective_start_timeout(spec.policy);

  if VUNLIKELY (start_ms == 0U) {
    fail_unit(unit, "Module '" + unit.name + "' has no startup time (start_timeout_ms = 0).", error_msg);
    return false;
  }

  if (spec.delay_ms > 0U) {
    {
      std::lock_guard lock(mtx);
      unit.state = UnitState::kStarting;
      unit.manually_stopped = false;
      unit.status_text = "waiting delay (" + std::to_string(spec.delay_ms) + "ms)";
      unit.has_user_status = false;
      unit.last_error.clear();
      state_dirty.store(true, std::memory_order_release);
    }

    if VUNLIKELY (!wait_interruptible(spec.delay_ms)) {
      std::lock_guard lock(mtx);
      host_start_cancelled = is_managed_host;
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

    if VUNLIKELY (!unit.hard_deps.empty() && !check_start_targets_locked({unit.name}, unit.name, nullptr, &dep_err)) {
      lock.unlock();
      fail_unit(unit, dep_err, error_msg);
      return false;
    }

    unit.state = UnitState::kStarting;
    unit.status_text = launcher_sanitize_status_text("loading plugin '" + spec.lib + "'");
    unit.has_user_status = false;
    unit.last_error.clear();
    state_dirty.store(true, std::memory_order_release);
  }

  std::string load_err;
  auto factory = load_factory(spec.lib, &load_err);

  if VUNLIKELY (!factory) {
    fail_unit(unit, load_err, error_msg);
    return false;
  }

  std::unique_ptr<LauncherModule> mod;

  try {
    mod = factory->create(spec.class_name);
  } catch (const std::exception& ex) {
    fail_unit(unit, "Module class '" + spec.class_name + "' constructor threw: " + std::string(ex.what()), error_msg);
    return false;
  }

  if VUNLIKELY (!mod) {
    fail_unit(unit, "Module class '" + spec.class_name + "' not found in library '" + spec.lib + "'.", error_msg);
    return false;
  }

  if (unit.is_dedicated) {
    const LauncherScheduler::Config ded_cfg =
        launcher_resolve_scheduler_config(config.scheduler, spec.scheduler, unit.name);
    auto new_ded = std::make_shared<LauncherScheduler>(ded_cfg);

    if (ded_cfg.mode == LauncherScheduler::Mode::kDeterministic) {
      new_ded->set_auto_tick_armed(false);
      (void)new_ded->add_task(unit.name, [weak_unit]() { invoke_unit_tick(weak_unit); }, {}, spec.priority);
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

  if (spec.period_ms > 0U && sched->config().mode != LauncherScheduler::Mode::kDeterministic) {
    prepared_tick_timer =
        std::make_unique<Timer>(spec.period_ms, Timer::kInfinite, [weak_unit]() { invoke_unit_tick(weak_unit, true); });

    if (sched->loop().get_type() == MessageLoop::kPriorityType) {
      prepared_tick_timer->set_priority(spec.priority);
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

  std::shared_ptr<RunState> expected_run;
  auto& local_cancel = unit.cancel_source.emplace();

  {
    std::lock_guard lock(mtx);
    expected_run = current_run;

    if (stop_requested()) {
      local_cancel.request_cancel();
    }
  }

  unit.last_heartbeat_ms.store(ElapsedTimer::get_cpu_timestamp(), std::memory_order_release);

  LauncherContext::InitData init_data;
  init_data.name = unit.name;
  init_data.group = unit.group;
  init_data.params_json = spec.params_json;
  init_data.remaps = spec.remaps;
  init_data.watchdog_ms = unit.watchdog_ms;
  init_data.priority = spec.priority;
  init_data.cancellation_token = local_cancel.token();
  init_data.heartbeat_callback = [weak_unit]() {
    auto locked_unit = weak_unit.lock();

    if VLIKELY (locked_unit) {
      refresh_heartbeat(locked_unit->last_heartbeat_ms, locked_unit->watchdog_ms);
    }
  };
  init_data.status_callback = [this, weak_unit, expected_run](std::string&& text) {
    auto locked_unit = weak_unit.lock();

    if VUNLIKELY (!locked_unit) {
      return;
    }

    bool wake_host = false;

    {
      std::lock_guard lock(mtx);

      if VLIKELY (current_run == expected_run) {
        locked_unit->has_user_status = !text.empty();
        locked_unit->status_text = std::move(text);

        if (is_managed_host && !locked_unit->status_dirty) {
          locked_unit->status_dirty = true;
          ++wait_wakeup_gen;
          wake_host = true;
        }
      }
    }

    if (wake_host) {
      cv.notify_all();
    }
  };
  init_data.stop_callback = [this, weak_unit, expected_run]() {
    auto locked_unit = weak_unit.lock();

    if VUNLIKELY (!locked_unit) {
      return;
    }

    bool stop_all = false;

    {
      std::lock_guard lock(mtx);

      if VUNLIKELY (current_run != expected_run) {
        return;
      }

      locked_unit->active.store(false, std::memory_order_release);
      const bool armed = locked_unit->state == UnitState::kRunning && !starting.load(std::memory_order_acquire);

      if (armed && locked_unit->watchdog_remaining(ElapsedTimer::get_cpu_timestamp()) == 0) {
        return;
      }

      stop_all = armed && stops_launcher_on_exit(*locked_unit);

      if (stop_all) {
        mark_stop_requested();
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
  unit.ctx = std::make_unique<LauncherContext>(*sched, std::move(init_data));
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
  bool interrupted = false;
  auto on_start_entered = std::make_shared<std::atomic<bool>>(false);
  std::string init_err;

  try {
    DeadlineTimer start_dl(static_cast<int64_t>(start_ms));
    LauncherModule* mod_ptr = unit.module.get();
    LauncherContext* ctx_ptr = unit.ctx.get();
    const std::string unit_name = unit.name;
    const CancellationToken cancel_tok = local_cancel.token();
    struct StartupResult final {
      std::string error;
      uint64_t finished_ms{0U};
    };
    auto result = std::make_shared<StartupResult>();
    auto handle = post_nonblocking_hook(*sched, [mod_ptr, ctx_ptr, unit_name, on_start_entered, result, cancel_tok]() {
      try {
        if VUNLIKELY (cancel_tok.is_cancellation_requested()) {
          return;
        }

        bool ok = mod_ptr->on_init(*ctx_ptr);

        if (ok && !cancel_tok.is_cancellation_requested()) {
          on_start_entered->store(true, std::memory_order_release);
          ok = mod_ptr->on_start(*ctx_ptr);
        }

        if VUNLIKELY (!ok && !cancel_tok.is_cancellation_requested()) {
          result->error = "Module '" + unit_name + "' failed on_init/on_start.";
        }
      } catch (const std::exception& ex) {
        result->error = "Module '" + unit_name + "' threw during startup: " + ex.what();
      }

      result->finished_ms = ElapsedTimer::get_cpu_timestamp();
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
        const auto stop_ms = stop_requested_ms.load(std::memory_order_acquire);

        if (stop_ms != 0U) {
          interrupted = is_managed_host && stop_ms < start_dl.deadline();
          local_cancel.request_cancel();
          init_err = "Startup interrupted while initializing module '" + unit.name + "'.";
          break;
        }

        int64_t slice_ms = std::min<int64_t>(start_dl.remaining_time(), 50);

        if (slice_ms == 0) {
          if (handle.is_done()) {
            ready = true;
            break;
          }

          local_cancel.request_cancel();
          init_err =
              "Module '" + unit.name + "' timed out in on_init/on_start after " + std::to_string(start_ms) + "ms.";
          break;
        }

        if (!runners.empty() || !starting.load(std::memory_order_acquire)) {
          std::unique_lock lock(mtx);
          slice_ms = limit_start_wait(lock, slice_ms, unit.scheduler.get());
        }

        ready = slice_ms > 0 ? handle.wait(static_cast<int>(slice_ms)) : (!stop_requested() && handle.is_done());
      }

      if (ready) {
        init_err = std::move(result->error);

        if (init_err.empty() && result->finished_ms >= start_dl.deadline()) {
          init_err =
              "Module '" + unit.name + "' timed out in on_init/on_start after " + std::to_string(start_ms) + "ms.";
        }

        init_ok = handle.state() == TaskExecutionState::kCompleted && init_err.empty();
      } else {
        (void)handle.cancel();
        init_finished = handle.wait(launcher_clamp_timeout_ms(effective_stop_timeout(spec.policy)));

        if (interrupted && init_finished) {
          const auto state = handle.state();
          interrupted = state == TaskExecutionState::kCancelled || state == TaskExecutionState::kCompleted;

          if (!result->error.empty()) {
            init_err = std::move(result->error);
            interrupted = false;
          }
        }
      }
    }
  } catch (const std::exception& ex) {
    interrupted = false;
    init_err = "Module '" + unit.name + "' threw during startup: " + ex.what();
    init_ok = false;
  }

  if VUNLIKELY (!init_ok) {
    local_cancel.request_cancel();

    unit.ctx->cancel_timers();

    const uint32_t stop_ms = effective_stop_timeout(spec.policy);
    const bool tasks_drained = init_finished && unit.ctx->drain_tasks(stop_ms);
    const bool coros_drained = init_finished && unit.ctx->drain_coroutines(stop_ms);
    bool drained = tasks_drained && coros_drained;

    if (drained && on_start_entered->load(std::memory_order_acquire)) {
      std::string stop_err;
      drained = run_stop_hook(sched, *unit.module, *unit.ctx, stop_ms, stop_err);

      if VUNLIKELY (!stop_err.empty()) {
        if (interrupted) {
          init_err = std::move(stop_err);
          interrupted = false;
        } else {
          VLOG_W("Launcher: ", stop_err);
        }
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

    if (interrupted && drained) {
      host_start_cancelled = true;
      launcher_set_error(error_msg, init_err);
      return false;
    }

    if (init_err.empty()) {
      init_err = "Module '" + unit.name + "' failed on_init/on_start.";
    }

    fail_unit(unit, init_err, error_msg);
    return false;
  }

  unit.tick_tracker->reset_accepting();
  bool notify_wait = false;

  {
    std::lock_guard lock(mtx);
    unit.ready_since_ms = ElapsedTimer::get_cpu_timestamp();
    unit.last_heartbeat_ms.store(unit.ready_since_ms, std::memory_order_release);
    const bool active = !unit.self_stop_requested && !stop_requested();
    unit.active.store(active, std::memory_order_release);
    unit.state = UnitState::kRunning;

    if (!unit.has_user_status) {
      unit.status_text.clear();
    }

    unit.last_error.clear();

    if (active) {
      record_event_locked(unit.name, unit.group, "ready", "plugin started");
    }

    if (unit.self_stop_requested || unit.watchdog_ms > 0U) {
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

  if (unit.is_dedicated) {
    unit.scheduler->set_auto_tick_armed(true);
  } else if (unit.scheduler->config().mode != LauncherScheduler::Mode::kSingle) {
    (void)unit.scheduler->set_task_enabled(unit.name, true);
  }

  if (unit.tick_timer) {
    unit.tick_timer->start();
  }

  return true;
}

bool Launcher::Impl::stop_plugin_unit_phase1(size_t unit_idx, std::string* error_msg, StopReason reason) {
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
  bool watchdog = reason == StopReason::kWatchdog;

  {
    std::lock_guard lock(mtx);
    watchdog = watchdog || (unit.state == UnitState::kRunning && !unit.self_stop_requested &&
                            unit.watchdog_remaining(shutdown_time_ms()) == 0);
    unit.state = UnitState::kStopping;
  }

  unit.active.store(false, std::memory_order_release);
  unit.cancel_source->request_cancel();

  if (unit.is_dedicated) {
    unit.scheduler->set_auto_tick_armed(false);
  } else if (unit.scheduler->config().mode != LauncherScheduler::Mode::kSingle) {
    (void)unit.scheduler->set_task_enabled(unit.name, false);
  }

  if (unit.ctx) {
    unit.ctx->cancel_timers();
  }

  if (unit.tick_timer) {
    unit.tick_timer->stop();
  }

  const uint32_t stop_ms = effective_stop_timeout(config.modules[unit.spec_index].policy);
  DeadlineTimer host_stop_budget;

  if (is_managed_host) {
    host_stop_budget.set_deadline(stop_ms);
  }

  const auto phase_stop_ms = [this, &host_stop_budget, stop_ms]() noexcept -> uint32_t {
    if (!is_managed_host) {
      return stop_ms;
    }

    const int64_t rem = host_stop_budget.remaining_time();
    return rem > 0 ? static_cast<uint32_t>(std::min<int64_t>(rem, stop_ms)) : 0U;
  };
  const bool ticks_drained = unit.tick_tracker->drain(phase_stop_ms());
  const bool tasks_drained = unit.ctx ? unit.ctx->drain_tasks(phase_stop_ms()) : true;
  const bool coros_drained = unit.ctx ? unit.ctx->drain_coroutines(phase_stop_ms()) : true;

  std::string stop_err;
  bool drained = ticks_drained && tasks_drained && coros_drained;

  if (drained) {
    const uint32_t on_stop_ms = phase_stop_ms();

    if (is_managed_host && on_stop_ms == 0U && unit.scheduler && unit.scheduler->is_running() &&
        !unit.scheduler->loop().is_in_same_thread()) {
      stop_err = "Module '" + unit.name + "' timed out before on_stop() within " + std::to_string(stop_ms) + "ms.";
      drained = false;
    } else {
      drained = run_stop_hook(unit.scheduler.get(), *unit.module, *unit.ctx, on_stop_ms, stop_err);
    }
  }

  if (!drained && stop_err.empty()) {
    stop_err = "Module '" + unit.name + "' failed to drain in-flight tasks/timers/coroutines within " +
               std::to_string(stop_ms) + "ms.";
  }

  if VUNLIKELY (watchdog) {
    stop_err.insert(0, stop_err.empty() ? "Watchdog timeout." : "Watchdog timeout. ");
  }

  const bool clean = stop_err.empty();

  if VUNLIKELY (!clean) {
    unit.orphaned = !drained;
    if (watchdog) {
      CLOG_E("Launcher: Plugin '%s' (%ums): %s%s", unit.name.c_str(), unit.watchdog_ms, stop_err.c_str(),
             unit.orphaned ? " Pinning library." : "");
    } else {
      VLOG_E("Launcher: ", stop_err, unit.orphaned ? " Pinning library." : "");
    }
    launcher_set_error(error_msg, stop_err);
  }

  {
    std::lock_guard lock(mtx);
    unit.state = clean ? UnitState::kStopped : UnitState::kFailed;

    if VUNLIKELY (!clean) {
      unit.last_error = stop_err;
      if (unit.required && (reason == StopReason::kManual || stop_requested())) {
        fail_run_locked();
      }

      if (watchdog) {
        record_event_locked(unit.name, unit.group, "watchdog_timeout", unit.last_error);
      }

      record_event_locked(unit.name, unit.group, "failed", unit.last_error);
    } else if (reason == StopReason::kNormal && unit.self_stop_requested && running.load(std::memory_order_acquire)) {
      record_event_locked(unit.name, unit.group, "stopped", "requested self stop");
    }
  }

  return clean;
}

const std::string* Launcher::Impl::reported_failure_locked(const ProcessRunner& runner, int exit_code) const {
  const bool member_failure = runner.kind == ContainerKind::kProcessHost && runner.stop_deadline.is_valid() &&
                              exit_code == kLauncherHostMemberFailureExit;

  for (const size_t uidx : runner.member_indices) {
    const auto& unit = *units[uidx];

    if ((unit.state == UnitState::kStopping || (member_failure && unit.state == UnitState::kFailed)) &&
        !unit.last_error.empty()) {
      return &unit.last_error;
    }
  }

  return nullptr;
}

static bool is_host_signal_exit(int code) noexcept {
#ifndef _WIN32
  if (code == 128 + SIGHUP) {
    return true;
  }
#endif
  return code == 128 + SIGINT || code == 128 + SIGTERM;
}

bool Launcher::Impl::handle_runner_exit_locked(ProcessRunner& runner, int exit_code, Process::ExitStatus exit_status,
                                               uint64_t observed_ms) {
  if (runner.exit_handled) {
    return false;
  }

  runner.exit_handled = true;
  const bool stop_expired = runner.stop_deadline.is_valid() && observed_ms >= runner.stop_deadline.deadline();
  const auto stop_ms = stop_requested_ms.load(std::memory_order_acquire);
  const bool watchdog_expired =
      !runner.stop_deadline.is_valid() && !starting.load(std::memory_order_acquire) &&
      runner.watchdog_remaining(stop_ms == 0U ? observed_ms : std::min(observed_ms, stop_ms)) == 0;
  const bool timed_out = stop_expired || watchdog_expired;
  const bool interrupted =
      runner.kind == ContainerKind::kProcessHost && stop_ms != 0U && is_host_signal_exit(exit_code);
  const bool clean_exit = !timed_out && exit_status == Process::kNormalExitStatus && (exit_code == 0 || interrupted);

  const bool reported =
      !timed_out && exit_status == Process::kNormalExitStatus && reported_failure_locked(runner, exit_code) != nullptr;
  const bool process_failed = !clean_exit && !reported;
  size_t failed_unit = kLauncherInvalidIndex;

  for (const size_t uidx : runner.member_indices) {
    auto& unit = *units[uidx];
    unit.pid = -1;
    unit.exit_code = exit_code;

    if (unit.state == UnitState::kStopped || unit.state == UnitState::kFailed) {
      continue;
    }

    if (!unit.has_user_status) {
      unit.status_text.clear();
    }

    if (process_failed || !unit.last_error.empty()) {
      unit.state = UnitState::kFailed;

      if (failed_unit == kLauncherInvalidIndex) {
        failed_unit = uidx;
      }

      if (timed_out) {
        unit.last_error = stop_expired ? "Stop timeout." : "Watchdog timeout.";
        record_event_locked(unit.name, unit.group, stop_expired ? "stop_timeout" : "watchdog_timeout", unit.last_error);
      } else if (unit.last_error.empty()) {
        unit.last_error = runner.host_handshake_err.empty()
                              ? "Process exited with code " + std::to_string(exit_code) + "."
                              : runner.host_handshake_err;
      }

      record_event_locked(unit.name, unit.group, "failed", unit.last_error);
    } else {
      unit.state = UnitState::kStopped;
      record_event_locked(unit.name, unit.group, "stopped", "exited with code " + std::to_string(exit_code));
    }
  }

  if (timed_out) {
    const char* reason = stop_expired ? "Stop timeout; scheduling restart." : "Watchdog timeout; scheduling restart.";
    return finish_runner_locked(runner, true, reason, failed_unit);
  }

  return finish_runner_locked(runner, !clean_exit,
                              "Exited with code " + std::to_string(exit_code) + ", scheduling restart.", failed_unit);
}

void Launcher::Impl::on_runner_exited(size_t runner_idx, uint64_t expected_gen, int exit_code,
                                      Process::ExitStatus exit_status) {
  const uint64_t observed_ms = ElapsedTimer::get_cpu_timestamp();
  bool notify = false;
  std::shared_ptr<Process> exited_proc;
  LauncherLimitGuard exited_limit;

  {
    std::lock_guard lock(mtx);

    if VUNLIKELY (runner_idx >= runners.size()) {
      return;
    }

    ProcessRunner& runner = *runners[runner_idx];

    if (runner.generation != expected_gen || (!runner.process && !runner.handshake_in_progress)) {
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
      notify = handle_runner_exit_locked(runner, exit_code, exit_status, observed_ms);
      exited_limit = std::move(runner.limit_guard);
    }
  }

  if (exited_proc) {
    std::lock_guard lock(process_io_mtx);
    exited_proc->close(true);
  }

  exited_limit.kill_remaining();

  if (notify) {
    cv.notify_all();
  }
}

bool Launcher::Impl::waiting_for_upstream_locked(const ProcessRunner& runner) const {
  bool waiting = false;

  for (const size_t uidx : runner.member_indices) {
    const auto& unit = *units[uidx];

    for (const auto& dep : unit.hard_deps) {
      const auto& upstream = *units[unit_index_by_name.at(dep)];

      if (upstream.runner_index == unit.runner_index || upstream.effective_state() == UnitState::kRunning) {
        continue;
      }

      if (upstream.runner_index == kLauncherInvalidIndex) {
        return false;
      }

      const auto& peer = *runners[upstream.runner_index];
      const bool stopping = peer.process && peer.stop_deadline.is_valid() && !peer.manually_stopped &&
                            !peer.exit_handled && peer.can_restart(true);

      if (!peer.pending_restart && !stopping) {
        return false;
      }

      waiting = true;
    }
  }

  return waiting;
}

bool Launcher::Impl::check_runner_deps_locked(const ProcessRunner& runner, std::string* error_msg) const {
  std::unordered_set<std::string> members;
  members.reserve(runner.member_indices.size());

  for (const size_t uidx : runner.member_indices) {
    members.insert(units[uidx]->name);
  }

  return check_start_targets_locked(members, runner.key, nullptr, error_msg);
}

void Launcher::Impl::clear_pending_restart_locked(ProcessRunner& runner) {
  if (runner.pending_restart || runner.stop_deadline.is_valid()) {
    runner.pending_restart = false;
    ++wait_wakeup_gen;
    cv.notify_all();
  }
}

bool Launcher::Impl::start_process_runner(size_t runner_idx, bool is_restart, std::string* error_msg) {
  ProcessRunner& runner = *runners[runner_idx];
  const bool is_host = runner.kind == ContainerKind::kProcessHost;
  const size_t first = units[runner.member_indices.front()]->spec_index;
  const auto* raw_spec = is_host ? nullptr : &config.processes[first];
  uint32_t delay_ms = 0U;

  if (!is_restart && runner.member_indices.size() == 1U) {
    delay_ms = raw_spec ? raw_spec->delay_ms : config.modules[first].delay_ms;
  }

  if (delay_ms > 0U) {
    {
      std::lock_guard lock(mtx);
      clear_pending_restart_locked(runner);
      runner.manually_stopped = false;

      for (const size_t uidx : runner.member_indices) {
        units[uidx]->state = UnitState::kStarting;
        units[uidx]->manually_stopped = false;
        units[uidx]->status_text = "waiting delay (" + std::to_string(delay_ms) + "ms)";
        units[uidx]->has_user_status = false;
        units[uidx]->last_error.clear();
      }

      state_dirty.store(true, std::memory_order_release);
    }

    (void)wait_interruptible(delay_ms);
  }

  uint64_t gen = 0;
  std::shared_ptr<Process> prev_proc;
  LauncherLimitGuard prev_limit;

  {
    std::unique_lock lock(mtx);
    std::string dep_err;

    if VUNLIKELY (stop_requested()) {
      for (const size_t uidx : runner.member_indices) {
        if (units[uidx]->state == UnitState::kStarting) {
          units[uidx]->state = UnitState::kStopped;
          units[uidx]->status_text.clear();
        }
      }

      state_dirty.store(true, std::memory_order_release);
      launcher_set_error(error_msg, "Startup cancelled before starting process '" + runner.key + "'.");
      return false;
    }

    runner.manually_stopped = false;

    if VUNLIKELY (!check_runner_deps_locked(runner, &dep_err)) {
      if (!is_restart) {
        lock.unlock();
        fail_runner(runner, false, dep_err, error_msg);
        return false;
      }

      if (waiting_for_upstream_locked(runner)) {
        return false;
      }

      runner.pending_restart = false;
      const std::string bounded_err = launcher_truncate_utf8(dep_err, launcher::kMaxDetailSize);

      for (const size_t uidx : runner.member_indices) {
        units[uidx]->last_error = bounded_err;
        record_event_locked(units[uidx]->name, units[uidx]->group, "restart_skipped", bounded_err);
      }

      if (runner.required) {
        current_run->failed = true;
        mark_stop_requested();
      }

      return false;
    }

    ++runner.generation;
    gen = runner.generation;
    runner.handshake_in_progress = true;
    runner.exit_handled = false;
    runner.diagnostics.reset();
    runner.diagnostics_requested_ms = 0U;
    runner.perf_until_ms = 0U;
    runner.routines_until_ms = 0U;
    runner.notify_owner_pid = 0;
    runner.stop_deadline.reset();
    runner.handshake_ms = 0U;
    runner.host_handshake_ok = false;
    runner.host_handshake_err.clear();
    runner.notify_last_heartbeat_ms.store(ElapsedTimer::get_cpu_timestamp(), std::memory_order_release);
    prev_proc = std::move(runner.process);
    prev_limit = std::move(runner.limit_guard);

    if (is_restart) {
      runner.pending_restart = false;
      ++runner.restart_count;
    } else {
      clear_pending_restart_locked(runner);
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

  const bool wait_ready = is_host || raw_spec->notify_ready;
  const uint32_t start_timeout_ms = effective_start_timeout(runner.policy);

  int64_t host_handshake_ms = 0;

  if (is_host && start_timeout_ms > 0U) {
    const bool shared_group = Helpers::has_startwith(runner.key, kLauncherGroupPrefix);
    const auto* group = (shared_group && !runner.member_indices.empty())
                            ? find_group_spec(config.modules[units[runner.member_indices.front()]->spec_index].group)
                            : nullptr;
    const uint32_t base_start_ms = (group != nullptr && group->policy.start_timeout_ms > 0U)
                                       ? group->policy.start_timeout_ms
                                       : config.start_timeout_ms;

    for (const size_t uidx : runner.member_indices) {
      const auto& mspec = config.modules[units[uidx]->spec_index];
      const uint32_t member_start_ms =
          mspec.policy.start_timeout_ms > 0U ? mspec.policy.start_timeout_ms : base_start_ms;
      host_handshake_ms += static_cast<int64_t>(member_start_ms);

      if (runner.member_indices.size() > 1U) {
        host_handshake_ms += static_cast<int64_t>(mspec.delay_ms);
      }
    }

    host_handshake_ms += static_cast<int64_t>(effective_stop_timeout(runner.policy)) + 1000;
  }

  const auto child_start_budget_ms = is_host ? host_handshake_ms : start_timeout_ms;
  Process::EnvironmentMap env_map = is_host ? Process::EnvironmentMap{} : raw_spec->env;
  env_map.try_emplace("VLINK_LAUNCHER_KEY");
  env_map.try_emplace("VLINK_LAUNCHER_NOTIFY_URL");
  env_map[std::string(launcher::kEnvParentName)] = config.name;
  env_map[std::string(launcher::kEnvNotifyUrl)] = notify_transport.notify_url;
  env_map[std::string(launcher::kEnvNotifyKey)] = runner.key;
  env_map[std::string(launcher::kEnvNotifyGen)] = std::to_string(gen);
  env_map[std::string(launcher::kEnvWatchdogMs)] = std::to_string(runner.policy.watchdog_ms);
  env_map[std::string(launcher::kEnvNotifyStartMs)] = std::to_string(child_start_budget_ms);
  env_map[std::string(launcher::kEnvNotifyNative)] = notify_transport.native_mode ? "1" : "0";
  env_map[std::string(launcher::kEnvNotifySecurity)] = notify_transport.security ? "1" : "0";
  env_map[std::string(launcher::kEnvNotifyAllowIp)] = notify_transport.allow_ip;
  env_map[std::string(launcher::kEnvNotifyPeerIp)] = notify_transport.peer_ip;
  env_map[std::string(launcher::kEnvNotifySecKey)] = notify_transport.security_key;
  proc->set_environment(env_map);

  proc->register_finished_callback([this, runner_idx, gen](int code, Process::ExitStatus status) {
    on_runner_exited(runner_idx, gen, code, status);
    notify_cv.notify_all();
  });

  LauncherLimitGuard new_limit;
  auto fail_start = [this, &runner, is_restart, &proc, &new_limit, error_msg](const std::string& error,
                                                                              bool graceful = false) {
    DeadlineTimer deadline;

    {
      std::lock_guard lock(mtx);
      deadline = runner.stop_deadline;
      ++runner.generation;
      runner.handshake_in_progress = false;
      runner.exit_handled = true;
      runner.pending_restart = false;
    }

    if (graceful) {
      proc->close_write_channel();

#ifndef _WIN32
      if (runner.kind == ContainerKind::kRawProcess && !deadline.is_valid()) {
        proc->terminate();
      }
#endif

      const auto remaining = deadline.is_valid() ? deadline.remaining_time() : effective_stop_timeout(runner.policy);
      (void)proc->wait_for_finished(launcher_clamp_timeout_ms(remaining));
    }

    proc->kill();
    new_limit.kill_remaining();
    (void)proc->wait_for_finished(1000);
    proc->close(true);
    new_limit.release();
    fail_runner(runner, is_restart, error, error_msg);
    return false;
  };

  if VUNLIKELY (wait_ready && start_timeout_ms == 0U) {
    return fail_start("Process '" + runner.key + "' has no startup time (start_timeout_ms = 0).");
  }

  if (is_host) {
    const std::string host_bin = launcher_resolve_host_binary(config.host_bin);
    proc->start(host_bin, {"host"});

    if VUNLIKELY (!proc->wait_for_started(launcher_clamp_timeout_ms(start_timeout_ms))) {
      return fail_start("Failed to spawn host binary '" + host_bin + "' for '" + runner.key + "'.");
    }

    std::lock_guard lock(mtx);
    runner.notify_owner_pid = static_cast<int32_t>(proc->get_process_id());
  } else {
    if (!raw_spec->cwd.empty()) {
      proc->set_working_directory(raw_spec->cwd);
    }

    proc->start(raw_spec->cmd, raw_spec->args);

    if VUNLIKELY (!proc->wait_for_started(launcher_clamp_timeout_ms(start_timeout_ms))) {
      return fail_start("Failed to start process '" + runner.key + "' (" + raw_spec->cmd + ").");
    }
  }

  if (runner.policy.limits.enabled()) {
    (void)new_limit.apply(proc->get_process_id(), runner.key, runner.policy.limits);
  }

  if VUNLIKELY (is_host && proc->write(runner.host_spec_line, launcher_clamp_timeout_ms(start_timeout_ms)) !=
                               runner.host_spec_line.size()) {
    return fail_start("Failed to send host specification to '" + runner.key + "'.");
  }

  bool stop_expired = false;
  std::string handshake_error;

  if (wait_ready) {
    std::unique_lock lock(mtx);
    const int64_t pid = proc->get_process_id();

    for (const size_t uidx : runner.member_indices) {
      auto& unit = *units[uidx];

      if (unit.state == UnitState::kStarting || unit.state == UnitState::kStopping) {
        unit.pid = pid;
      }

      if (unit.state == UnitState::kStarting && !unit.has_user_status) {
        unit.status_text = is_host ? "waiting host ready handshake" : "waiting LauncherNotify::ready()";
      }
    }

    state_dirty.store(true, std::memory_order_release);
    const DeadlineTimer deadline(is_host ? host_handshake_ms : start_timeout_ms);

    while (runner.handshake_ms == 0U && proc->is_running() && !stop_requested()) {
      int64_t remaining = deadline.remaining_time();

      if (runner.stop_deadline.is_valid()) {
        const auto stop_ms = runner.stop_deadline.remaining_time();

        if (stop_ms == 0) {
          stop_expired = true;
          break;
        }

        remaining = std::min(remaining, stop_ms);
      }

      if (remaining <= 0) {
        break;
      }

      remaining = limit_start_wait(lock, remaining);

      if (remaining > 0) {
        (void)notify_cv.wait_for(lock, std::chrono::milliseconds(remaining));
      }
    }

    const bool in_time = runner.handshake_ms != 0U && runner.handshake_ms < deadline.deadline();

    if (!stop_expired && !stop_requested() && (!in_time || (is_host && !runner.host_handshake_ok))) {
      if (!runner.host_handshake_err.empty()) {
        handshake_error = runner.host_handshake_err;
      } else if (!proc->is_running()) {
        handshake_error = std::string(is_host ? "Host process '" : "Process '") + runner.key +
                          "' exited before ready (code=" + std::to_string(proc->get_exit_code()) + ").";
      } else if (!is_host) {
        handshake_error = "Timed out waiting for process '" + runner.key + "' to signal LauncherNotify::ready().";
      } else {
        handshake_error = "Timed out waiting for host '" + runner.key + "' ready handshake.";
      }
    }
  }

  if VUNLIKELY (stop_expired || !handshake_error.empty()) {
    return fail_start(stop_expired ? "Stop timeout." : handshake_error, !stop_expired);
  }

  const int64_t child_pid = proc->get_process_id();
  bool aborted_handoff = false;
  bool early_exit_notify = false;
  bool startup_failed = false;
  std::shared_ptr<Process> early_exit_proc;
  LauncherLimitGuard early_exit_limit;

  {
    std::lock_guard lock(mtx);

    const uint64_t ready_ms = ElapsedTimer::get_cpu_timestamp();

    if (runner.generation == gen) {
      runner.handshake_in_progress = false;
      runner.process = std::move(proc);
      runner.limit_guard = std::move(new_limit);
      runner.notify_last_heartbeat_ms.store(ready_ms, std::memory_order_release);
    }

    aborted_handoff = runner.generation != gen || stop_requested();

    if (!aborted_handoff) {
      if (runner.process->is_running()) {
        for (const size_t uidx : runner.member_indices) {
          if (units[uidx]->state != UnitState::kStarting) {
            continue;
          }

          units[uidx]->ready_since_ms = ready_ms;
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

        if (runner.policy.watchdog_ms > 0U || runner.stop_deadline.is_valid()) {
          ++wait_wakeup_gen;
          early_exit_notify = true;
        }
      } else {
        early_exit_proc = std::move(runner.process);
        early_exit_limit = std::move(runner.limit_guard);
        early_exit_notify =
            handle_runner_exit_locked(runner, early_exit_proc->get_exit_code(), early_exit_proc->get_exit_status(),
                                      ElapsedTimer::get_cpu_timestamp());

        if (!wait_ready && !is_restart && !runner.pending_restart) {
          const auto& unit = *units[runner.member_indices.front()];
          startup_failed = unit.state == UnitState::kFailed;

          if (startup_failed) {
            launcher_set_error(error_msg, "Unit '" + unit.name + "': " + unit.last_error);
          }
        }
      }
    }
  }

  if (early_exit_proc) {
    early_exit_proc->kill();
    early_exit_limit.kill_remaining();
    early_exit_proc->close(true);
  }

  if (early_exit_notify) {
    cv.notify_all();
  }

  if VUNLIKELY (aborted_handoff) {
    if (proc) {
      proc->kill();
      new_limit.kill_remaining();
      proc->close(true);
      new_limit.release();
    } else if (!stop_process_runner(runner_idx, StopReason::kNormal, error_msg)) {
      return false;
    }

    launcher_set_error(error_msg, "Startup cancelled while starting process '" + runner.key + "'.");
    return false;
  }

  return !startup_failed;
}

bool Launcher::Impl::stop_process_runner(size_t runner_idx, StopReason reason, std::string* error_msg) {
  const bool manual_stop = reason == StopReason::kManual;
  bool watchdog = reason == StopReason::kWatchdog;
  std::shared_ptr<Process> proc;
  LauncherLimitGuard limit_guard;
  bool stopping_host = false;
  bool stopping_raw = false;
  uint32_t stop_timeout_ms = 0;
  bool already_stopping = false;
  std::string stop_error;
  DeadlineTimer deadline;

  {
    std::lock_guard lock(mtx);

    if VUNLIKELY (runner_idx >= runners.size()) {
      return true;
    }

    ProcessRunner& runner = *runners[runner_idx];

    if (runner.manually_stopped) {
      return true;
    }

    if (!runner.exit_handled) {
      stopping_host = runner.kind == ContainerKind::kProcessHost;
      stopping_raw = runner.kind == ContainerKind::kRawProcess;
      deadline = runner.stop_deadline;

      if (runner.process && !deadline.is_valid() && runner.watchdog_remaining(shutdown_time_ms()) == 0) {
        watchdog = true;
      }

      already_stopping = deadline.is_valid() || (!watchdog && stopping_raw &&
                                                 units[runner.member_indices.front()]->state == UnitState::kStopping);
    }

    if (reason == StopReason::kWatchdog && (runner.exit_handled || !runner.process || !runner.process->is_running() ||
                                            (already_stopping && !deadline.has_expired()))) {
      return true;
    }

    clear_pending_restart_locked(runner);

    if (manual_stop) {
      runner.manually_stopped = true;
    }

    stop_timeout_ms = effective_stop_timeout(runner.policy);
    proc = std::move(runner.process);
    limit_guard = std::move(runner.limit_guard);

    if (watchdog) {
      stop_error = already_stopping ? "Stop timeout." : "Watchdog timeout.";
    }

    for (const size_t uidx : runner.member_indices) {
      auto& unit = *units[uidx];

      if (manual_stop) {
        unit.self_stop_requested = false;
        unit.manually_stopped = true;

        if (unit.state != UnitState::kStopping && !(already_stopping && unit.state == UnitState::kFailed)) {
          unit.last_error.clear();
        }
      }

      if (unit.state == UnitState::kRunning || unit.state == UnitState::kStarting) {
        unit.state = UnitState::kStopping;
      }

      if (watchdog && unit.state == UnitState::kStopping) {
        unit.last_error = stop_error;
        record_event_locked(unit.name, unit.group, already_stopping ? "stop_timeout" : "watchdog_timeout",
                            unit.last_error);
      }
    }
  }

  if (watchdog) {
    const auto& runner = *runners[runner_idx];
    CLOG_E("Launcher: %s timeout (%ums) on '%s'; terminating.", already_stopping ? "Stop" : "Watchdog",
           already_stopping ? stop_timeout_ms : runner.policy.watchdog_ms, runner.key.c_str());
  }

  int exit_code = 0;
  bool normal_host_exit = false;

  if (proc) {
    if (!deadline.is_valid()) {
      deadline.set_deadline(launcher_clamp_timeout_ms(stop_timeout_ms));
    }

    bool finished = !proc->is_running();

    if (!finished) {
      proc->close_write_channel();
    }

#ifndef _WIN32
    const bool terminate_requested = !finished && stopping_raw && !already_stopping && !deadline.has_expired();

    if (terminate_requested) {
      proc->terminate();
    }
#endif

    if (!finished) {
      finished = proc->wait_for_finished(launcher_clamp_timeout_ms(deadline.remaining_time()));
    }

    proc->kill();
    limit_guard.kill_remaining();

    if (!finished) {
      (void)proc->wait_for_finished(1000);
    }

    exit_code = proc->get_exit_code();

    if (!watchdog) {
      const bool normal_exit = finished && proc->get_exit_status() == Process::kNormalExitStatus;
      normal_host_exit = stopping_host && normal_exit;

      bool raw_failed = !normal_exit || exit_code != 0;
#ifndef _WIN32
      if (terminate_requested && !normal_exit && exit_code == 128 + SIGTERM) {
        raw_failed = false;
      }
#endif

      if (!finished && (already_stopping || stopping_raw)) {
        stop_error = "Stop timeout.";
      } else if (stopping_host && !normal_exit) {
        stop_error = "Module host '" + runners[runner_idx]->key + "'";
        stop_error.append(finished ? " crashed during shutdown." : " timed out during shutdown.");
      } else if (stopping_raw && raw_failed) {
        stop_error = "Process exited with code " + std::to_string(exit_code) + ".";
      }
    }

    proc->close(true);
  }

  limit_guard.release();
  bool wake_main = false;

  {
    std::lock_guard lock(mtx);
    auto& runner = *runners[runner_idx];
    ++runner.generation;

    const auto* reported = normal_host_exit ? reported_failure_locked(runner, exit_code) : nullptr;

    if (normal_host_exit && exit_code != 0 && !is_host_signal_exit(exit_code)) {
      if (reported) {
        stop_error = *reported;
      } else if (!runner.host_handshake_err.empty()) {
        stop_error = runner.host_handshake_err;
      } else {
        stop_error = "Module host '" + runner.key + "' exited with code " + std::to_string(exit_code) + ".";
      }
    }

    if (runner.required && !stop_error.empty() && stop_requested()) {
      current_run->failed = true;
    }

    if (manual_stop && reported) {
      stop_error = *reported;
    }

    for (const size_t uidx : runner.member_indices) {
      auto& unit = *units[uidx];
      unit.pid = -1;

      if (unit.state != UnitState::kStopping && !manual_stop) {
        continue;
      }

      if (proc) {
        unit.exit_code = exit_code;
      }

      if (!unit.has_user_status) {
        unit.status_text.clear();
      }

      if (!reported && !stop_error.empty()) {
        unit.last_error = stop_error;
      }

      if (!unit.last_error.empty()) {
        unit.state = UnitState::kFailed;

        if (manual_stop && unit.required) {
          fail_run_locked();
        }

        record_event_locked(unit.name, unit.group, "failed", unit.last_error);
      } else {
        unit.state = UnitState::kStopped;

        if (manual_stop) {
          record_event_locked(unit.name, unit.group, "manual_stop", "stopped by operator");
        }
      }
    }

    if (watchdog) {
      runner.exit_handled = true;
      wake_main = finish_runner_locked(
          runner, true,
          already_stopping ? "Stop timeout; scheduling restart." : "Watchdog timeout; scheduling restart.");
    }
  }

  if (wake_main) {
    cv.notify_all();
  }

  if VUNLIKELY (!stop_error.empty()) {
    launcher_set_error(error_msg, stop_error);
    return false;
  }

  return true;
}

static std::atomic<int> g_host_stop_signal{0};

template <typename SampleT>
static bool poll_stdin_eof_or_stop(const std::atomic<bool>& stop_watch, const SampleT& sample) {
#ifdef _WIN32
  HANDLE stdin_handle = ::GetStdHandle(STD_INPUT_HANDLE);

  if (stdin_handle == INVALID_HANDLE_VALUE || stdin_handle == nullptr) {
    return false;
  }

  while (!stop_watch.load(std::memory_order_acquire) && g_host_stop_signal.load(std::memory_order_acquire) == 0) {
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

      sample(std::string_view(buf, read_bytes));
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
  }

  return false;
#else
  struct pollfd pfd{};
  pfd.fd = STDIN_FILENO;
  pfd.events = POLLIN;

  while (!stop_watch.load(std::memory_order_acquire) && g_host_stop_signal.load(std::memory_order_acquire) == 0) {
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

      sample(std::string_view(buf, static_cast<size_t>(n)));
    }
  }

  return false;
#endif
}

static bool read_stdin_line_unbuffered(std::string& out_line, std::string& error) {
  out_line.clear();
  out_line.reserve(512U);

  auto append_chunk = [&out_line, &error](const char* data, size_t len) -> bool {
    const std::string_view chunk(data, len);
    const size_t nl = chunk.find('\n');
    const std::string_view piece = (nl == std::string_view::npos) ? chunk : chunk.substr(0U, nl);

    for (const char ch : piece) {
      if (ch != '\r') {
        if VUNLIKELY (out_line.size() >= kLauncherMaxHostSpecBytes) {
          error = "Host specification on stdin exceeds 4 MiB.";
          return true;
        }

        out_line.push_back(ch);
      }
    }

    return nl != std::string_view::npos;
  };

  char buf[4096];

#ifdef _WIN32
  HANDLE stdin_handle = ::GetStdHandle(STD_INPUT_HANDLE);

  if (stdin_handle == INVALID_HANDLE_VALUE || stdin_handle == nullptr) {
    return false;
  }

  DWORD read_bytes = 0;

  while (::ReadFile(stdin_handle, buf, sizeof(buf), &read_bytes, nullptr) && read_bytes > 0U) {
    if (append_chunk(buf, static_cast<size_t>(read_bytes))) {
      break;
    }
  }
#else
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
#endif

  return error.empty() && !out_line.empty();
}

int run_launcher_host() {
  Utils::set_console_utf8_output();

  struct NotifyShutdownGuard final {
    ~NotifyShutdownGuard() { launcher_notify_shutdown(); }
  } notify_guard;

  std::string spec_line;
  std::string err;

  if VUNLIKELY (!read_stdin_line_unbuffered(spec_line, err)) {
    (void)launcher_notify_host_handshake(false, err.empty() ? "Empty host specification on stdin." : err);
    return 1;
  }

  Launcher::Config host_cfg;
  std::string process_name;

  if VUNLIKELY (!launcher_deserialize_host_spec(spec_line, host_cfg, process_name, &err)) {
    (void)launcher_notify_host_handshake(false, err);
    return 1;
  }

  Logger::init(host_cfg.name);

#ifdef __linux__
  if (!process_name.empty()) {
    process_name.resize(launcher_utf8_safe_prefix_len(process_name, 15U));

    if VUNLIKELY (!Utils::set_thread_name(process_name)) {
      VLOG_W("Launcher: Failed to set host process name '", process_name, "'.");
    }
  }
#endif

  Launcher launcher;
  launcher.impl_->is_managed_host = true;

  if VUNLIKELY (!launcher.set_config(std::move(host_cfg), &err)) {
    (void)launcher_notify_host_handshake(false, err);
    return 1;
  }

  g_host_stop_signal.store(0, std::memory_order_release);
  Utils::register_terminate_signal([](int sig) { g_host_stop_signal.store(sig, std::memory_order_release); }, false,
                                   false);

  launcher.impl_->serve_armed_stop.store(true, std::memory_order_release);
  std::atomic<bool> watch_stop{false};
  std::atomic<int> exit_signal{0};
  std::thread watcher([&watch_stop, &exit_signal, &launcher]() {
    const auto sample = [&launcher](std::string_view commands) {
      if (launcher.is_running() && commands.find_first_of("DPRB") != std::string_view::npos) {
        launcher.impl_->send_host_diagnostics(commands.find_first_of("PB") != std::string_view::npos,
                                              commands.find_first_of("RB") != std::string_view::npos);
      }
    };

    if (poll_stdin_eof_or_stop(watch_stop, sample)) {
      launcher.request_stop();
      return;
    }

    while (!watch_stop.load(std::memory_order_acquire)) {
      const int sig = g_host_stop_signal.load(std::memory_order_acquire);

      if (sig != 0) {
        auto& impl = *launcher.impl_;
        std::unique_lock lock(impl.mtx);

        if (impl.stop_requested() ||
            (launcher.is_running() && std::none_of(impl.units.begin(), impl.units.end(), [](const auto& unit) {
               return unit->active.load(std::memory_order_acquire);
             }))) {
          return;
        }

        exit_signal.store(sig, std::memory_order_release);
        impl.mark_stop_requested();
        lock.unlock();
        impl.cv.notify_all();
        impl.notify_cv.notify_all();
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
    if (launcher.impl_->host_start_cancelled &&
        (!launcher.impl_->current_run || !launcher.impl_->current_run->failed)) {
      const int sig = exit_signal.load(std::memory_order_acquire);
      return sig == 0 ? 0 : 128 + sig;
    }

    (void)launcher_notify_host_handshake(false, err);
    return 1;
  }

  for (const auto& unit : launcher.impl_->units) {
    if (!unit->active.load(std::memory_order_acquire) && !launcher_notify_startup_stop(unit->name)) {
      (void)launcher_notify_host_handshake(false, "Failed to report stopping unit '" + unit->name + "'.");
      launcher.stop();
      return 1;
    }
  }

  if VUNLIKELY (!launcher_notify_host_handshake(true, {})) {
    VLOG_E("Launcher: Host failed to send VLink host-ready handshake; shutting down.");
    launcher.stop();
    return 1;
  }

  const int result = launcher.wait();
  const int sig = exit_signal.load(std::memory_order_acquire);
  return result == 0 && sig != 0 ? 128 + sig : result;
}

bool try_run_launcher_host(int argc, char** argv, int& exit_code) {
  int host_idx = 1;

  if (argc >= 3 && std::string_view(argv[1]) == "--server") {
    host_idx = 2;
  }

  if (argc <= host_idx || std::string_view(argv[host_idx]) != "host") {
    return false;
  }

  if (argc > host_idx + 1) {
    const std::string_view arg(argv[host_idx + 1]);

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
