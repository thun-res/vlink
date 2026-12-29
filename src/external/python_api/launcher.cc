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

#include <nanobind/stl/map.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/pair.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/string_view.h>
#include <nanobind/stl/tuple.h>
#include <nanobind/stl/unordered_map.h>
#include <nanobind/stl/vector.h>
#include <vlink/base/logger.h>
#include <vlink/base/timer.h>
#include <vlink/external/launcher_api.h>
#include <vlink/external/launcher_server.h>

#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "../launcher_api/launcher_server_common.h"
#include "callbacks.h"

namespace vlink::python {

using nb::literals::operator""_a;

// PythonLauncherScheduler
struct PythonLauncherScheduler final {
  explicit PythonLauncherScheduler(const LauncherScheduler::Config& cfg)
      : activity(std::make_shared<PythonCallbackActivity>()), scheduler(std::make_unique<LauncherScheduler>(cfg)) {}

  PythonLauncherScheduler(const PythonLauncherScheduler&) = delete;
  PythonLauncherScheduler& operator=(const PythonLauncherScheduler&) = delete;

  ~PythonLauncherScheduler() {
    if (scheduler && scheduler->loop().is_in_same_thread()) {
      activity->stopping.store(true, std::memory_order_release);
      LauncherScheduler* deferred = scheduler.release();
      auto state = activity;

      try {
        std::thread([deferred, state = std::move(state)]() {
          state->wait();
          deferred->stop();
          (void)deferred->clear_tasks();
          delete deferred;
        }).detach();
      } catch (const std::system_error&) {
        struct OnThreadExit final {
          LauncherScheduler* owner{nullptr};

          ~OnThreadExit() {
            const auto release = [](void* ptr) -> int {
              nb::gil_scoped_release unlock;
              delete static_cast<LauncherScheduler*>(ptr);
              return 0;
            };

            if (!is_python_runtime_available() || Py_AddPendingCall(release, owner) != 0) {
              VLOG_E("PythonLauncherScheduler: Cannot defer scheduler deletion.");
            }
          }
        };

        static thread_local const OnThreadExit kCleanup{deferred};
        deferred->stop();
      }

      return;
    }

    destroy_python_callback_owner(scheduler, activity);
  }

  LauncherScheduler::TaskCallback make_callback(nb::callable callback, const char* context,
                                                bool rethrow_on_error = false) const {
    struct Handler final : GilSafePyFunction {
      Handler(const std::shared_ptr<PythonCallbackActivity>& state, nb::callable cb)
          : GilSafePyFunction(std::move(cb)), activity(state) {}

      ~Handler() {
        PythonCallbackScope active(activity);
        GilSafePyFunction retired(std::move(fn));
      }

      std::shared_ptr<PythonCallbackActivity> activity;
    };

    auto handler = std::make_shared<Handler>(activity, std::move(callback));

    if (!rethrow_on_error) {
      return make_stateful_void_callback(activity, std::move(handler), context);
    }

    return [act = activity, cb = std::move(handler), context]() {
      if VUNLIKELY (!is_python_runtime_available()) {
        return;
      }

      PythonCallbackScope active(act);

      if VUNLIKELY (act->stopping.load(std::memory_order_acquire)) {
        return;
      }

      bool failed = false;

      {
        nb::gil_scoped_acquire gil;

        try {
          cb->fn();
        } catch (std::exception&) {
          report_current_exception(context);
          failed = true;
        }
      }

      if VUNLIKELY (failed) {
        throw std::runtime_error("Python task callback raised an exception");
      }
    };
  }

  void check_blocking_call(const char* method) const {
    if VUNLIKELY (is_in_python_callback(activity.get()) || scheduler->loop().is_in_same_thread()) {
      throw std::runtime_error(std::string("LauncherScheduler.") + method +
                               "() cannot be called from its own callback");
    }
  }

  void ensure_exit_hook() {
    ensure_python_finalizer(
        nb::find(this),
        [this]() {
          activity->stopping.store(true, std::memory_order_release);
          {
            nb::gil_scoped_release release;
            scheduler->stop();
          }
          (void)scheduler->clear_tasks();
        },
        true);
  }

  LauncherScheduler* operator->() const { return scheduler.get(); }

  std::shared_ptr<PythonCallbackActivity> activity;
  std::unique_ptr<LauncherScheduler> scheduler;
};

// PythonLauncher
struct PythonLauncher final {
  PythonLauncher() : launcher(std::make_unique<Launcher>()) {}

  PythonLauncher(const PythonLauncher&) = delete;
  PythonLauncher& operator=(const PythonLauncher&) = delete;

  ~PythonLauncher() {
    if (is_python_runtime_available() && PyGILState_Check()) {
      nb::gil_scoped_release release;
      launcher.reset();
    }
  }

  void ensure_exit_hook() {
    ensure_python_finalizer(
        nb::find(this),
        [this]() {
          nb::gil_scoped_release release;
          launcher->stop();
        },
        true);
  }

  void set_last_error(std::string err) {
    std::lock_guard lock(error_mtx);
    last_error_text = std::move(err);
  }

  [[nodiscard]] std::string last_error() const {
    std::lock_guard lock(error_mtx);
    return last_error_text;
  }

  template <typename FnT>
  auto run_with_error(FnT&& fn) {
    std::string err;
    auto result = [&fn, &err]() {
      nb::gil_scoped_release release;
      return fn(&err);
    }();
    set_last_error(std::move(err));
    return result;
  }

  Launcher* operator->() const { return launcher.get(); }

  mutable std::mutex error_mtx;
  std::string last_error_text;
  std::unique_ptr<Launcher> launcher;
};

// PythonLauncherClient
struct PythonLauncherClient final {
  explicit PythonLauncherClient(const std::string& target, const Launcher::TransportConfig& transport)
      : client(std::make_shared<LauncherClient>(target, transport)) {}

  PythonLauncherClient(const PythonLauncherClient&) = delete;
  PythonLauncherClient& operator=(const PythonLauncherClient&) = delete;

  ~PythonLauncherClient() { close(); }

  void close() {
    auto current = std::move(client);

    if (current && is_python_runtime_available() && PyGILState_Check()) {
      nb::gil_scoped_release release;
      current.reset();
    }
  }

  [[nodiscard]] std::shared_ptr<LauncherClient> acquire() const {
    if VUNLIKELY (!client) {
      throw std::runtime_error("LauncherClient is closed");
    }

    return client;
  }

  std::shared_ptr<LauncherClient> client;
};

template <typename QueryT>
static Launcher::InstanceInfo query_launcher(QueryT&& callback) {
  nb::gil_scoped_release release;
  auto query = std::forward<QueryT>(callback);
  std::string error;
  Launcher::InstanceInfo out;

  if VUNLIKELY (!query(out, &error)) {
    throw std::runtime_error(error);
  }

  return out;
}

// PythonLauncherNotify
struct PythonLauncherNotify final {};

void bind_launcher(nb::module_& m) {
  nb::class_<PythonLauncherNotify>(m, "LauncherNotify",
                                   "VLink RPC systemd-style readiness and watchdog heartbeat client API")
      .def_static(
          "is_active",
          []() {
            nb::gil_scoped_release release;
            return LauncherNotify::is_active();
          },
          "Check the supervision channel. Initial connection and attachment share an 800 ms timeout.")
      .def_static(
          "stop_requested",
          []() {
            nb::gil_scoped_release release;
            return LauncherNotify::stop_requested();
          },
          "Check for supervisor stdin closure without reading data or sending an RPC.")
      .def_static("watchdog_ms",
                  []() {
                    nb::gil_scoped_release release;
                    return LauncherNotify::watchdog_ms();
                  })
      .def_static("ready",
                  []() {
                    nb::gil_scoped_release release;
                    return LauncherNotify::ready();
                  })
      .def_static("heartbeat",
                  []() {
                    nb::gil_scoped_release release;
                    return LauncherNotify::heartbeat();
                  })
      .def_static("stopping",
                  []() {
                    nb::gil_scoped_release release;
                    return LauncherNotify::stopping();
                  })
      .def_static(
          "set_status",
          [](const std::string& text) {
            nb::gil_scoped_release release;
            return LauncherNotify::set_status(text);
          },
          "text"_a);

  nb::class_<PythonLauncherScheduler> sched(m, "LauncherScheduler",
                                            "In-process task scheduler, timer manager, and DAG orchestrator",
                                            nb::is_weak_referenceable());

  nb::enum_<LauncherScheduler::Mode>(sched, "Mode")
      .value("Single", LauncherScheduler::Mode::kSingle)
      .value("Multi", LauncherScheduler::Mode::kMulti)
      .value("Deterministic", LauncherScheduler::Mode::kDeterministic);
  nb::enum_<LauncherScheduler::OsPolicy>(sched, "OsPolicy")
      .value("Default", LauncherScheduler::OsPolicy::kDefault)
      .value("Fifo", LauncherScheduler::OsPolicy::kFifo)
      .value("RoundRobin", LauncherScheduler::OsPolicy::kRoundRobin);
  nb::enum_<LauncherScheduler::TimerBackend>(sched, "TimerBackend")
      .value("Event", LauncherScheduler::TimerBackend::kEvent)
      .value("Wheel", LauncherScheduler::TimerBackend::kWheel);

  nb::class_<LauncherScheduler::Config>(sched, "Config")
      .def(nb::init<>())
      .def_rw("name", &LauncherScheduler::Config::name)
      .def_rw("mode", &LauncherScheduler::Config::mode)
      .def_rw("queue", &LauncherScheduler::Config::queue)
      .def_rw("strategy", &LauncherScheduler::Config::strategy)
      .def_rw("threads", &LauncherScheduler::Config::threads)
      .def_rw("tick_ms", &LauncherScheduler::Config::tick_ms)
      .def_rw("os_policy", &LauncherScheduler::Config::os_policy)
      .def_rw("os_priority", &LauncherScheduler::Config::os_priority)
      .def_rw("cpus", &LauncherScheduler::Config::cpus)
      .def_rw("pin_workers", &LauncherScheduler::Config::pin_workers)
      .def_rw("wheel_slots", &LauncherScheduler::Config::wheel_slots)
      .def_rw("wheel_tick_ms", &LauncherScheduler::Config::wheel_tick_ms);

  nb::class_<LauncherScheduler::Stats>(sched, "Stats")
      .def(nb::init<>())
      .def_ro("running", &LauncherScheduler::Stats::running)
      .def_ro("policy_applied", &LauncherScheduler::Stats::policy_applied)
      .def_ro("affinity_applied", &LauncherScheduler::Stats::affinity_applied)
      .def_ro("dispatcher_busy", &LauncherScheduler::Stats::dispatcher_busy)
      .def_ro("stepping", &LauncherScheduler::Stats::stepping)
      .def_ro("queued", &LauncherScheduler::Stats::queued)
      .def_ro("worker_pending", &LauncherScheduler::Stats::worker_pending)
      .def_ro("steps", &LauncherScheduler::Stats::steps)
      .def_ro("last_step_us", &LauncherScheduler::Stats::last_step_us)
      .def_ro("max_step_us", &LauncherScheduler::Stats::max_step_us)
      .def_ro("current_step_us", &LauncherScheduler::Stats::current_step_us)
      .def_ro("overruns", &LauncherScheduler::Stats::overruns);

  nb::class_<LauncherScheduler::TaskStats>(sched, "TaskStats")
      .def(nb::init<>())
      .def_ro("name", &LauncherScheduler::TaskStats::name)
      .def_ro("runs", &LauncherScheduler::TaskStats::runs)
      .def_ro("failures", &LauncherScheduler::TaskStats::failures)
      .def_ro("last_us", &LauncherScheduler::TaskStats::last_us)
      .def_ro("max_us", &LauncherScheduler::TaskStats::max_us)
      .def_ro("enabled", &LauncherScheduler::TaskStats::enabled)
      .def_ro("sample_count", &LauncherScheduler::TaskStats::sample_count)
      .def_ro("p50_us", &LauncherScheduler::TaskStats::p50_us)
      .def_ro("p95_us", &LauncherScheduler::TaskStats::p95_us)
      .def_ro("p99_us", &LauncherScheduler::TaskStats::p99_us)
      .def_ro("rate_hz", &LauncherScheduler::TaskStats::rate_hz);

  sched.def(nb::init<const LauncherScheduler::Config&>(), "config"_a = LauncherScheduler::Config{})
      .def("start",
           [](PythonLauncherScheduler& self) {
             self.ensure_exit_hook();
             PythonCallbackScope call(self.activity);
             nb::gil_scoped_release release;
             return self->start();
           })
      .def("stop",
           [](PythonLauncherScheduler& self) {
             self.check_blocking_call("stop");
             PythonCallbackScope call(self.activity);
             nb::gil_scoped_release release;
             self->stop();
           })
      .def("is_running", [](const PythonLauncherScheduler& self) { return self->is_running(); })
      .def("config", [](const PythonLauncherScheduler& self) { return self->config(); })
      .def("policy_applied", [](const PythonLauncherScheduler& self) { return self->policy_applied(); })
      .def("affinity_applied", [](const PythonLauncherScheduler& self) { return self->affinity_applied(); })
      .def("stats",
           [](const PythonLauncherScheduler& self) {
             nb::gil_scoped_release release;
             return self->stats();
           })
      .def("pending_tasks", [](const PythonLauncherScheduler& self) { return self->pending_tasks(); })
      .def("is_busy", [](const PythonLauncherScheduler& self) { return self->is_busy(); })
      .def(
          "wait_for_idle",
          [](PythonLauncherScheduler& self, int timeout_ms) {
            self.check_blocking_call("wait_for_idle");
            PythonCallbackScope call(self.activity);
            nb::gil_scoped_release release;
            return self->wait_for_idle(timeout_ms);
          },
          "timeout_ms"_a = Timer::kInfinite)
      .def(
          "post",
          [](PythonLauncherScheduler& self, nb::callable callback, uint16_t priority) {
            self.ensure_exit_hook();
            auto wrapped = self.make_callback(std::move(callback), "vlink::LauncherScheduler.post");
            nb::gil_scoped_release release;
            return self->post(std::move(wrapped), priority);
          },
          "callback"_a, "priority"_a = static_cast<uint16_t>(MessageLoop::kNormalPriority))
      .def(
          "add_timer",
          [](PythonLauncherScheduler& self, uint32_t interval_ms, nb::callable callback, bool repeat, uint16_t priority,
             LauncherScheduler::TimerBackend backend) {
            self.ensure_exit_hook();
            auto wrapped = self.make_callback(std::move(callback), "vlink::LauncherScheduler.add_timer");
            nb::gil_scoped_release release;
            return self->add_timer(interval_ms, std::move(wrapped), repeat, priority, backend);
          },
          "interval_ms"_a, "callback"_a, "repeat"_a = true,
          "priority"_a = static_cast<uint16_t>(MessageLoop::kNormalPriority),
          "backend"_a = LauncherScheduler::TimerBackend::kEvent)
      .def(
          "post_delayed",
          [](PythonLauncherScheduler& self, uint32_t delay_ms, nb::callable callback, uint16_t priority,
             LauncherScheduler::TimerBackend backend) {
            self.ensure_exit_hook();
            auto wrapped = self.make_callback(std::move(callback), "vlink::LauncherScheduler.post_delayed");
            nb::gil_scoped_release release;
            return self->post_delayed(delay_ms, std::move(wrapped), priority, backend);
          },
          "delay_ms"_a, "callback"_a, "priority"_a = static_cast<uint16_t>(MessageLoop::kNormalPriority),
          "backend"_a = LauncherScheduler::TimerBackend::kEvent)
      .def(
          "cancel_timer",
          [](PythonLauncherScheduler& self, LauncherScheduler::TimerId timer_id) {
            nb::gil_scoped_release release;
            return self->cancel_timer(timer_id);
          },
          "timer_id"_a)
      .def(
          "add_task",
          [](PythonLauncherScheduler& self, std::string name, nb::callable callback, std::vector<std::string> deps,
             uint16_t priority) {
            self.ensure_exit_hook();
            auto wrapped = self.make_callback(std::move(callback), "vlink::LauncherScheduler.add_task", true);
            return self->add_task(std::move(name), std::move(wrapped), std::move(deps), priority);
          },
          "name"_a, "callback"_a, "deps"_a = std::vector<std::string>{},
          "priority"_a = static_cast<uint16_t>(MessageLoop::kNormalPriority))
      .def(
          "add_edge",
          [](PythonLauncherScheduler& self, const std::string& from_name, const std::string& to_name) {
            return self->add_edge(from_name, to_name);
          },
          "from_name"_a, "to_name"_a)
      .def(
          "remove_task", [](PythonLauncherScheduler& self, const std::string& name) { return self->remove_task(name); },
          "name"_a)
      .def(
          "set_task_enabled",
          [](PythonLauncherScheduler& self, const std::string& name, bool enabled) {
            return self->set_task_enabled(name, enabled);
          },
          "name"_a, "enabled"_a)
      .def("clear_tasks", [](PythonLauncherScheduler& self) { return self->clear_tasks(); })
      .def(
          "task_stats",
          [](const PythonLauncherScheduler& self, bool perf) {
            nb::gil_scoped_release release;
            return self->task_stats(perf);
          },
          "perf"_a = false, "Request perf to sample up to 256 completions per task for five seconds after each query.")
      .def("validate_graph",
           [](const PythonLauncherScheduler& self) {
             std::string err;
             const bool ok = self->validate_graph(&err);
             return std::make_pair(ok, std::move(err));
           })
      .def("has_cycle", [](const PythonLauncherScheduler& self) { return self->has_cycle(); })
      .def("task_order", [](const PythonLauncherScheduler& self) { return self->task_order(); })
      .def("export_dot", [](const PythonLauncherScheduler& self) { return self->export_dot(); })
      .def("step",
           [](PythonLauncherScheduler& self) {
             PythonCallbackScope call(self.activity);
             nb::gil_scoped_release release;
             return self->step();
           })
      .def("step_count", [](const PythonLauncherScheduler& self) { return self->step_count(); })
      .def(
          "__enter__", [](PythonLauncherScheduler& self) -> PythonLauncherScheduler& { return self; },
          nb::rv_policy::reference)
      .def(
          "__exit__",
          [](PythonLauncherScheduler& self, nb::handle, nb::handle, nb::handle) {
            self.check_blocking_call("__exit__");
            PythonCallbackScope call(self.activity);
            nb::gil_scoped_release release;
            self->stop();
          },
          "exc_type"_a.none(), "exc_value"_a.none(), "traceback"_a.none());

  nb::class_<PythonLauncher> launcher(m, "Launcher", "Plugin and process orchestrator configured with TOML or Config",
                                      nb::is_weak_referenceable());

  nb::enum_<Launcher::UnitMode>(launcher, "UnitMode")
      .value("Plugin", Launcher::UnitMode::kPlugin)
      .value("Process", Launcher::UnitMode::kProcess);
  nb::enum_<Launcher::RestartPolicy>(launcher, "RestartPolicy")
      .value("No", Launcher::RestartPolicy::kNo)
      .value("OnFailure", Launcher::RestartPolicy::kOnFailure)
      .value("Always", Launcher::RestartPolicy::kAlways);
  nb::enum_<Launcher::UnitState>(launcher, "UnitState")
      .value("Pending", Launcher::UnitState::kPending)
      .value("Starting", Launcher::UnitState::kStarting)
      .value("Running", Launcher::UnitState::kRunning)
      .value("Stopping", Launcher::UnitState::kStopping)
      .value("Stopped", Launcher::UnitState::kStopped)
      .value("Failed", Launcher::UnitState::kFailed)
      .value("Standby", Launcher::UnitState::kStandby);

  nb::enum_<Launcher::ControlOp>(launcher, "ControlOp")
      .value("StartUnit", Launcher::ControlOp::kStartUnit)
      .value("StopUnit", Launcher::ControlOp::kStopUnit)
      .value("RestartUnit", Launcher::ControlOp::kRestartUnit)
      .value("StartGroup", Launcher::ControlOp::kStartGroup)
      .value("StopGroup", Launcher::ControlOp::kStopGroup)
      .value("RestartGroup", Launcher::ControlOp::kRestartGroup)
      .value("StopInstance", Launcher::ControlOp::kStopInstance);

  nb::class_<Launcher::Filter>(launcher, "Filter")
      .def(nb::init<>())
      .def_rw("only", &Launcher::Filter::only)
      .def_rw("skip", &Launcher::Filter::skip)
      .def_rw("groups", &Launcher::Filter::groups)
      .def_rw("mode", &Launcher::Filter::mode);

  nb::class_<Launcher::ResourceLimit>(launcher, "ResourceLimit")
      .def(nb::init<>())
      .def_rw("cpu_quota_pct", &Launcher::ResourceLimit::cpu_quota_pct)
      .def_rw("memory_mb", &Launcher::ResourceLimit::memory_mb)
      .def_rw("max_pids", &Launcher::ResourceLimit::max_pids)
      .def_rw("cpus", &Launcher::ResourceLimit::cpus)
      .def("enabled", &Launcher::ResourceLimit::enabled);

  nb::class_<Launcher::ProcessPolicy>(launcher, "ProcessPolicy")
      .def(nb::init<>())
      .def_rw("restart", &Launcher::ProcessPolicy::restart)
      .def_rw("restart_delay_ms", &Launcher::ProcessPolicy::restart_delay_ms)
      .def_rw("max_restarts", &Launcher::ProcessPolicy::max_restarts)
      .def_rw("stop_timeout_ms", &Launcher::ProcessPolicy::stop_timeout_ms)
      .def_rw("start_timeout_ms", &Launcher::ProcessPolicy::start_timeout_ms)
      .def_rw("watchdog_ms", &Launcher::ProcessPolicy::watchdog_ms)
      .def_rw("limits", &Launcher::ProcessPolicy::limits);

  nb::class_<Launcher::SchedulerOverride>(launcher, "SchedulerOverride")
      .def(nb::init<>())
      .def_rw("dedicated", &Launcher::SchedulerOverride::dedicated)
      .def_rw("mode", &Launcher::SchedulerOverride::mode)
      .def_rw("queue", &Launcher::SchedulerOverride::queue)
      .def_rw("strategy", &Launcher::SchedulerOverride::strategy)
      .def_rw("threads", &Launcher::SchedulerOverride::threads)
      .def_rw("os_policy", &Launcher::SchedulerOverride::os_policy)
      .def_rw("os_priority", &Launcher::SchedulerOverride::os_priority)
      .def_rw("cpus", &Launcher::SchedulerOverride::cpus)
      .def_rw("pin_workers", &Launcher::SchedulerOverride::pin_workers)
      .def_rw("tick_ms", &Launcher::SchedulerOverride::tick_ms)
      .def_rw("wheel_slots", &Launcher::SchedulerOverride::wheel_slots)
      .def_rw("wheel_tick_ms", &Launcher::SchedulerOverride::wheel_tick_ms);

  nb::class_<Launcher::GroupSpec>(launcher, "GroupSpec")
      .def(nb::init<>())
      .def_rw("name", &Launcher::GroupSpec::name)
      .def_rw("enabled", &Launcher::GroupSpec::enabled)
      .def_rw("autostart", &Launcher::GroupSpec::autostart)
      .def_rw("required", &Launcher::GroupSpec::required)
      .def_rw("colocate", &Launcher::GroupSpec::colocate)
      .def_rw("delay_ms", &Launcher::GroupSpec::delay_ms)
      .def_rw("depends_on", &Launcher::GroupSpec::depends_on)
      .def_rw("after", &Launcher::GroupSpec::after)
      .def_rw("scheduler", &Launcher::GroupSpec::scheduler, nb::rv_policy::copy)
      .def_rw("policy", &Launcher::GroupSpec::policy);

  nb::class_<Launcher::ModuleSpec>(launcher, "ModuleSpec")
      .def(nb::init<>())
      .def_rw("name", &Launcher::ModuleSpec::name)
      .def_rw("lib", &Launcher::ModuleSpec::lib)
      .def_rw("class_name", &Launcher::ModuleSpec::class_name)
      .def_rw("mode", &Launcher::ModuleSpec::mode)
      .def_rw("process_name", &Launcher::ModuleSpec::process_name)
      .def_rw("group", &Launcher::ModuleSpec::group)
      .def_rw("enabled", &Launcher::ModuleSpec::enabled)
      .def_rw("required", &Launcher::ModuleSpec::required)
      .def_rw("priority", &Launcher::ModuleSpec::priority)
      .def_rw("period_ms", &Launcher::ModuleSpec::period_ms)
      .def_rw("delay_ms", &Launcher::ModuleSpec::delay_ms)
      .def_rw("depends_on", &Launcher::ModuleSpec::depends_on)
      .def_rw("after", &Launcher::ModuleSpec::after)
      .def_rw("policy", &Launcher::ModuleSpec::policy)
      .def_rw("scheduler_group", &Launcher::ModuleSpec::scheduler_group)
      .def_rw("scheduler", &Launcher::ModuleSpec::scheduler, nb::rv_policy::copy)
      .def_rw("params_json", &Launcher::ModuleSpec::params_json)
      .def_rw("remaps", &Launcher::ModuleSpec::remaps);

  nb::class_<Launcher::ProcessSpec>(launcher, "ProcessSpec")
      .def(nb::init<>())
      .def_rw("name", &Launcher::ProcessSpec::name)
      .def_rw("cmd", &Launcher::ProcessSpec::cmd)
      .def_rw("args", &Launcher::ProcessSpec::args)
      .def_rw("cwd", &Launcher::ProcessSpec::cwd)
      .def_rw("group", &Launcher::ProcessSpec::group)
      .def_rw("env", &Launcher::ProcessSpec::env)
      .def_rw("enabled", &Launcher::ProcessSpec::enabled)
      .def_rw("required", &Launcher::ProcessSpec::required)
      .def_rw("notify_ready", &Launcher::ProcessSpec::notify_ready)
      .def_rw("delay_ms", &Launcher::ProcessSpec::delay_ms)
      .def_rw("depends_on", &Launcher::ProcessSpec::depends_on)
      .def_rw("after", &Launcher::ProcessSpec::after)
      .def_rw("policy", &Launcher::ProcessSpec::policy);

  nb::class_<Launcher::TransportConfig>(launcher, "TransportConfig")
      .def(nb::init<>())
      .def_rw("url_prefix", &Launcher::TransportConfig::url_prefix)
      .def_rw("announce_url", &Launcher::TransportConfig::announce_url)
      .def_rw("status_url", &Launcher::TransportConfig::status_url)
      .def_rw("control_url", &Launcher::TransportConfig::control_url)
      .def_rw("notify_url", &Launcher::TransportConfig::notify_url)
      .def_rw("domain_id", &Launcher::TransportConfig::domain_id)
      .def_rw("native_mode", &Launcher::TransportConfig::native_mode)
      .def_rw("security", &Launcher::TransportConfig::security)
      .def_rw("security_key", &Launcher::TransportConfig::security_key)
      .def_rw("allow_ip", &Launcher::TransportConfig::allow_ip)
      .def_rw("peer_ip", &Launcher::TransportConfig::peer_ip);

  nb::class_<Launcher::ProxyConfig> proxy_cfg(launcher, "ProxyConfig");
  nb::class_<Launcher::ProxyConfig::BridgeConfig>(proxy_cfg, "BridgeConfig")
      .def(nb::init<>())
      .def_rw("domain_id", &Launcher::ProxyConfig::BridgeConfig::domain_id)
      .def_rw("dds_impl", &Launcher::ProxyConfig::BridgeConfig::dds_impl)
      .def_rw("security_key", &Launcher::ProxyConfig::BridgeConfig::security_key)
      .def_rw("native_mode", &Launcher::ProxyConfig::BridgeConfig::native_mode)
      .def_rw("reliable", &Launcher::ProxyConfig::BridgeConfig::reliable)
      .def_rw("enable_tcp", &Launcher::ProxyConfig::BridgeConfig::enable_tcp)
      .def_rw("match_version", &Launcher::ProxyConfig::BridgeConfig::match_version)
      .def_rw("allow_ip", &Launcher::ProxyConfig::BridgeConfig::allow_ip)
      .def_rw("peer_ip", &Launcher::ProxyConfig::BridgeConfig::peer_ip)
      .def_rw("buf_size", &Launcher::ProxyConfig::BridgeConfig::buf_size)
      .def_rw("mtu_size", &Launcher::ProxyConfig::BridgeConfig::mtu_size);

  proxy_cfg.def(nb::init<>())
      .def_rw("enabled", &Launcher::ProxyConfig::enabled)
      .def_rw("async_", &Launcher::ProxyConfig::async)
      .def_rw("reliable", &Launcher::ProxyConfig::reliable)
      .def_rw("enable_tcp", &Launcher::ProxyConfig::enable_tcp)
      .def_rw("direct", &Launcher::ProxyConfig::direct)
      .def_rw("native_mode", &Launcher::ProxyConfig::native_mode)
      .def_rw("domain_id", &Launcher::ProxyConfig::domain_id)
      .def_rw("buf_size", &Launcher::ProxyConfig::buf_size)
      .def_rw("mtu_size", &Launcher::ProxyConfig::mtu_size)
      .def_rw("max_packet_size", &Launcher::ProxyConfig::max_packet_size)
      .def_rw("security_key", &Launcher::ProxyConfig::security_key)
      .def_rw("allow_ip", &Launcher::ProxyConfig::allow_ip)
      .def_rw("peer_ip", &Launcher::ProxyConfig::peer_ip)
      .def_rw("dds_impl", &Launcher::ProxyConfig::dds_impl)
      .def_rw("use_iox", &Launcher::ProxyConfig::use_iox)
      .def_rw("iox_monitoring", &Launcher::ProxyConfig::iox_monitoring)
      .def_rw("iox_strategy", &Launcher::ProxyConfig::iox_strategy)
      .def_rw("iox_config", &Launcher::ProxyConfig::iox_config)
      .def_rw("runnable_version_major", &Launcher::ProxyConfig::runnable_version_major)
      .def_rw("runnable_version_minor", &Launcher::ProxyConfig::runnable_version_minor)
      .def_rw("runnable_prefix", &Launcher::ProxyConfig::runnable_prefix)
      .def_rw("runnable_list", &Launcher::ProxyConfig::runnable_list)
      .def_rw("bridge", &Launcher::ProxyConfig::bridge, nb::rv_policy::copy)
      .def_rw("bridge_filter", &Launcher::ProxyConfig::bridge_filter)
      .def_rw("bridge_subscribe", &Launcher::ProxyConfig::bridge_subscribe)
      .def_rw("callback_mode", &Launcher::ProxyConfig::callback_mode);

  nb::class_<Launcher::Config>(launcher, "Config", "Launch configuration. Assign lists and dictionaries as a whole.")
      .def(nb::init<>())
      .def_rw("name", &Launcher::Config::name)
      .def_rw("plugin_dirs", &Launcher::Config::plugin_dirs)
      .def_rw("host_bin", &Launcher::Config::host_bin)
      .def_rw("log_center_url", &Launcher::Config::log_center_url)
      .def_rw("stop_timeout_ms", &Launcher::Config::stop_timeout_ms)
      .def_rw("start_timeout_ms", &Launcher::Config::start_timeout_ms)
      .def_rw("transport", &Launcher::Config::transport)
      .def_rw("proxy", &Launcher::Config::proxy)
      .def_rw("scheduler", &Launcher::Config::scheduler)
      .def_rw("scheduler_groups", &Launcher::Config::scheduler_groups, nb::rv_policy::copy)
      .def_rw("groups", &Launcher::Config::groups, nb::rv_policy::copy)
      .def_rw("start_groups", &Launcher::Config::start_groups, nb::rv_policy::copy)
      .def_rw("modules", &Launcher::Config::modules, nb::rv_policy::copy)
      .def_rw("processes", &Launcher::Config::processes, nb::rv_policy::copy);

  nb::class_<Launcher::UnitStatus>(launcher, "UnitStatus")
      .def(nb::init<>())
      .def_ro("name", &Launcher::UnitStatus::name)
      .def_ro("group", &Launcher::UnitStatus::group)
      .def_ro("is_module", &Launcher::UnitStatus::is_module)
      .def_ro("required", &Launcher::UnitStatus::required)
      .def_ro("ready", &Launcher::UnitStatus::ready)
      .def_ro("notify_ready", &Launcher::UnitStatus::notify_ready)
      .def_ro("manually_stopped", &Launcher::UnitStatus::manually_stopped)
      .def_ro("mode", &Launcher::UnitStatus::mode)
      .def_ro("state", &Launcher::UnitStatus::state)
      .def_ro("pid", &Launcher::UnitStatus::pid)
      .def_ro("exit_code", &Launcher::UnitStatus::exit_code)
      .def_ro("restart_count", &Launcher::UnitStatus::restart_count)
      .def_ro("max_restarts", &Launcher::UnitStatus::max_restarts)
      .def_ro("watchdog_ms", &Launcher::UnitStatus::watchdog_ms)
      .def_ro("ready_age_ms", &Launcher::UnitStatus::ready_age_ms)
      .def_ro("heartbeat_age_ms", &Launcher::UnitStatus::heartbeat_age_ms)
      .def_ro("next_restart_ms", &Launcher::UnitStatus::next_restart_ms)
      .def_ro("host_key", &Launcher::UnitStatus::host_key)
      .def_prop_ro("colocated_count", &Launcher::UnitStatus::colocated_count)
      .def_prop_ro("colocated_units", &Launcher::UnitStatus::colocated_units)
      .def_ro("status_text", &Launcher::UnitStatus::status_text)
      .def_ro("last_error", &Launcher::UnitStatus::last_error)
      .def_ro("limit_status", &Launcher::UnitStatus::limit_status)
      .def_ro("cgroup_path", &Launcher::UnitStatus::cgroup_path);

  nb::class_<Launcher::LifecycleEvent>(launcher, "LifecycleEvent")
      .def(nb::init<>())
      .def_ro("seq", &Launcher::LifecycleEvent::seq)
      .def_ro("timestamp_ns", &Launcher::LifecycleEvent::timestamp_ns)
      .def_ro("unit", &Launcher::LifecycleEvent::unit)
      .def_ro("group", &Launcher::LifecycleEvent::group)
      .def_ro("event", &Launcher::LifecycleEvent::event)
      .def_ro("detail", &Launcher::LifecycleEvent::detail);

  nb::class_<Launcher::ControlResult>(launcher, "ControlResult")
      .def(nb::init<>())
      .def_ro("ok", &Launcher::ControlResult::ok)
      .def_ro("request_id", &Launcher::ControlResult::request_id)
      .def_ro("code", &Launcher::ControlResult::code)
      .def_ro("message", &Launcher::ControlResult::message)
      .def_ro("affected_units", &Launcher::ControlResult::affected_units)
      .def_ro("dry_run", &Launcher::ControlResult::dry_run)
      .def_ro("stop_order", &Launcher::ControlResult::stop_order)
      .def_ro("start_order", &Launcher::ControlResult::start_order)
      .def_ro("hint", &Launcher::ControlResult::hint);

  nb::class_<Launcher::ReadyResult>(launcher, "ReadyResult")
      .def_ro("ready", &Launcher::ReadyResult::ready)
      .def_ro("timed_out", &Launcher::ReadyResult::timed_out)
      .def_ro("detail", &Launcher::ReadyResult::detail);

  nb::class_<Launcher::SchedulerDiag>(launcher, "SchedulerDiag")
      .def(nb::init<>())
      .def_ro("config", &Launcher::SchedulerDiag::config)
      .def_ro("stats", &Launcher::SchedulerDiag::stats)
      .def_ro("unit_indices", &Launcher::SchedulerDiag::unit_indices);

  nb::class_<Launcher::DagTaskDiag>(launcher, "DagTaskDiag")
      .def(nb::init<>())
      .def_ro("scheduler", &Launcher::DagTaskDiag::scheduler)
      .def_ro("scheduler_index", &Launcher::DagTaskDiag::scheduler_index)
      .def_ro("budget_ms", &Launcher::DagTaskDiag::budget_ms)
      .def_ro("name", &Launcher::DagTaskDiag::name)
      .def_ro("runs", &Launcher::DagTaskDiag::runs)
      .def_ro("failures", &Launcher::DagTaskDiag::failures)
      .def_ro("last_us", &Launcher::DagTaskDiag::last_us)
      .def_ro("max_us", &Launcher::DagTaskDiag::max_us)
      .def_ro("enabled", &Launcher::DagTaskDiag::enabled)
      .def_ro("sample_count", &Launcher::DagTaskDiag::sample_count)
      .def_ro("p50_us", &Launcher::DagTaskDiag::p50_us)
      .def_ro("p95_us", &Launcher::DagTaskDiag::p95_us)
      .def_ro("p99_us", &Launcher::DagTaskDiag::p99_us)
      .def_ro("rate_hz", &Launcher::DagTaskDiag::rate_hz);

  nb::class_<Launcher::ProcessDiag>(launcher, "ProcessDiag")
      .def(nb::init<>())
      .def_ro("pid", &Launcher::ProcessDiag::pid)
      .def_ro("cpu_percent", &Launcher::ProcessDiag::cpu_percent)
      .def_ro("rss_bytes", &Launcher::ProcessDiag::rss_bytes)
      .def_ro("threads", &Launcher::ProcessDiag::threads)
      .def_ro("uptime_ms", &Launcher::ProcessDiag::uptime_ms)
      .def_ro("memory_limit_bytes", &Launcher::ProcessDiag::memory_limit_bytes)
      .def_ro("cpu_quota_pct", &Launcher::ProcessDiag::cpu_quota_pct);

  nb::class_<Launcher::DeploymentCheckItem>(launcher, "DeploymentCheckItem")
      .def(nb::init<>())
      .def_ro("unit", &Launcher::DeploymentCheckItem::unit)
      .def_ro("kind", &Launcher::DeploymentCheckItem::kind)
      .def_ro("target", &Launcher::DeploymentCheckItem::target)
      .def_ro("ok", &Launcher::DeploymentCheckItem::ok)
      .def_ro("resolved_path", &Launcher::DeploymentCheckItem::resolved_path)
      .def_ro("detail", &Launcher::DeploymentCheckItem::detail);

  nb::class_<Launcher::InstanceInfo>(launcher, "InstanceInfo")
      .def(nb::init<>())
      .def_ro("name", &Launcher::InstanceInfo::name)
      .def_ro("hostname", &Launcher::InstanceInfo::hostname)
      .def_ro("pid", &Launcher::InstanceInfo::pid)
      .def_ro("start_time", &Launcher::InstanceInfo::start_time)
      .def_ro("uptime_ms", &Launcher::InstanceInfo::uptime_ms)
      .def_ro("config_path", &Launcher::InstanceInfo::config_path)
      .def_ro("running", &Launcher::InstanceInfo::running)
      .def_ro("proxy_enabled", &Launcher::InstanceInfo::proxy_enabled)
      .def_ro("proxy_use_iox", &Launcher::InstanceInfo::proxy_use_iox)
      .def_ro("unit_count", &Launcher::InstanceInfo::unit_count)
      .def_ro("running_count", &Launcher::InstanceInfo::running_count)
      .def_ro("failed_count", &Launcher::InstanceInfo::failed_count)
      .def_ro("phase", &Launcher::InstanceInfo::phase)
      .def_ro("units", &Launcher::InstanceInfo::units)
      .def_ro("oldest_event_seq", &Launcher::InstanceInfo::oldest_event_seq)
      .def_ro("pending_hosts", &Launcher::InstanceInfo::pending_hosts)
      .def_ro("processes", &Launcher::InstanceInfo::processes)
      .def_ro("events", &Launcher::InstanceInfo::events)
      .def_ro("schedulers", &Launcher::InstanceInfo::schedulers)
      .def_ro("dag_tasks", &Launcher::InstanceInfo::dag_tasks);

  launcher.def(nb::init<>())
      .def(
          "load_file",
          [](PythonLauncher& self, const std::string& path, const std::vector<std::string>& overlays) {
            return self.run_with_error(
                [&self, &path, &overlays](std::string* err) { return self->load_file(path, err, overlays); });
          },
          "path"_a, "overlays"_a = std::vector<std::string>{})
      .def(
          "load_toml",
          [](PythonLauncher& self, const std::string& toml_content, const std::string& base_dir,
             const std::vector<std::string>& overlays) {
            return self.run_with_error([&self, &toml_content, &base_dir, &overlays](std::string* err) {
              return self->load_toml(toml_content, base_dir, err, overlays);
            });
          },
          "toml_content"_a, "base_dir"_a = "", "overlays"_a = std::vector<std::string>{})
      .def(
          "set_config",
          [](PythonLauncher& self, Launcher::Config config) {
            return self.run_with_error(
                [&self, &config](std::string* err) { return self->set_config(std::move(config), err); });
          },
          "config"_a,
          "Validate and install a configuration while stopped. Member settings are used as supplied. "
          "On failure, see last_error().")
      .def(
          "config", [](const PythonLauncher& self) { return self->config_snapshot(); },
          nb::call_guard<nb::gil_scoped_release>(), "Return an independent snapshot of the loaded configuration.")
      .def(
          "validate",
          [](const PythonLauncher& self, Launcher::Filter filter) {
            std::string err;
            bool ok = false;

            {
              nb::gil_scoped_release release;
              ok = self->validate(filter, &err);
            }

            return std::make_pair(ok, std::move(err));
          },
          "filter"_a = Launcher::Filter{})
      .def(
          "validate_deployment",
          [](const PythonLauncher& self, Launcher::Filter filter) {
            std::vector<Launcher::DeploymentCheckItem> items;
            std::string err;
            bool ok = false;

            {
              nb::gil_scoped_release release;
              ok = self->validate_deployment(filter, items, &err);
            }

            return std::make_tuple(ok, std::move(items), std::move(err));
          },
          "filter"_a = Launcher::Filter{})
      .def(
          "start",
          [](PythonLauncher& self, Launcher::Filter filter) {
            self.ensure_exit_hook();
            return self.run_with_error([&self, &filter](std::string* err) { return self->start(filter, err); });
          },
          "filter"_a = Launcher::Filter{})
      .def("request_stop", [](PythonLauncher& self) { self->request_stop(); })
      .def("wait",
           [](PythonLauncher& self) {
             nb::gil_scoped_release release;
             return self->wait();
           })
      .def(
          "serve",
          [](PythonLauncher& self, Launcher::Filter filter, bool register_state) {
            self.ensure_exit_hook();
            return self.run_with_error([&self, &filter, register_state](std::string* err) {
              return self->serve(filter, register_state, err);
            });
          },
          "filter"_a = Launcher::Filter{}, "register_state"_a = true)
      .def("stop",
           [](PythonLauncher& self) {
             nb::gil_scoped_release release;
             self->stop();
           })
      .def("is_running", [](const PythonLauncher& self) { return self->is_running(); })
      .def(
          "step",
          [](PythonLauncher& self, const std::string& scheduler_group) {
            nb::gil_scoped_release release;
            return self->step(scheduler_group);
          },
          "scheduler_group"_a = "")
      .def(
          "start_unit",
          [](PythonLauncher& self, const std::string& name) {
            return self.run_with_error([&self, &name](std::string* err) { return self->start_unit(name, err); });
          },
          "name"_a)
      .def(
          "stop_unit",
          [](PythonLauncher& self, const std::string& name) {
            return self.run_with_error([&self, &name](std::string* err) { return self->stop_unit(name, err); });
          },
          "name"_a)
      .def(
          "restart_unit",
          [](PythonLauncher& self, const std::string& name) {
            return self.run_with_error([&self, &name](std::string* err) { return self->restart_unit(name, err); });
          },
          "name"_a)
      .def(
          "start_group",
          [](PythonLauncher& self, const std::string& group) {
            return self.run_with_error([&self, &group](std::string* err) { return self->start_group(group, err); });
          },
          "group"_a)
      .def(
          "stop_group",
          [](PythonLauncher& self, const std::string& group) {
            return self.run_with_error([&self, &group](std::string* err) { return self->stop_group(group, err); });
          },
          "group"_a)
      .def(
          "restart_group",
          [](PythonLauncher& self, const std::string& group) {
            return self.run_with_error([&self, &group](std::string* err) { return self->restart_group(group, err); });
          },
          "group"_a)
      .def("status",
           [](const PythonLauncher& self) {
             nb::gil_scoped_release release;
             return self->status();
           })
      .def(
          "events",
          [](const PythonLauncher& self, size_t max_count) {
            nb::gil_scoped_release release;
            return self->events(max_count);
          },
          "max_count"_a = 0U)
      .def("scheduler_diagnostics",
           [](const PythonLauncher& self) {
             nb::gil_scoped_release release;
             return self->scheduler_diagnostics();
           })
      .def("dag_diagnostics",
           [](const PythonLauncher& self) {
             nb::gil_scoped_release release;
             return self->dag_diagnostics();
           })
      .def(
          "unit_status",
          [](const PythonLauncher& self, std::string_view name) {
            nb::gil_scoped_release release;
            return self->unit_status(name);
          },
          "name"_a)
      .def(
          "startup_order",
          [](const PythonLauncher& self, Launcher::Filter filter) {
            nb::gil_scoped_release release;
            return self->startup_order(filter);
          },
          "filter"_a = Launcher::Filter{})
      .def(
          "export_dot",
          [](const PythonLauncher& self, Launcher::Filter filter, bool schedulers) {
            nb::gil_scoped_release release;
            return self->export_dot(filter, schedulers);
          },
          "filter"_a = Launcher::Filter{}, "schedulers"_a = false)
      .def("proxy_config",
           [](const PythonLauncher& self) {
             nb::gil_scoped_release release;
             return launcher_get_proxy_config(*self.launcher);
           })
      .def(
          "set_proxy_config",
          [](PythonLauncher& self, Launcher::ProxyConfig proxy) {
            return self.run_with_error([&self, &proxy](std::string* err) {
              return launcher_mutate_config(
                  *self.launcher, [&proxy](Launcher::Config& cfg) { cfg.proxy = std::move(proxy); }, err);
            });
          },
          "proxy"_a)
      .def("transport_config",
           [](const PythonLauncher& self) {
             nb::gil_scoped_release release;
             return launcher_get_transport_config(*self.launcher);
           })
      .def(
          "set_transport_config",
          [](PythonLauncher& self, Launcher::TransportConfig transport) {
            return self.run_with_error([&self, &transport](std::string* err) {
              return launcher_mutate_config(
                  *self.launcher, [&transport](Launcher::Config& cfg) { cfg.transport = std::move(transport); }, err);
            });
          },
          "transport"_a)
      .def("last_error", [](const PythonLauncher& self) { return self.last_error(); })
      .def_static(
          "list_modules",
          [](const std::string& lib_name, const std::vector<std::string>& plugin_dirs) {
            nb::gil_scoped_release release;
            std::string error;
            auto modules = Launcher::list_modules(lib_name, plugin_dirs, &error);

            if VUNLIKELY (!error.empty()) {
              throw std::runtime_error(error);
            }

            return modules;
          },
          "lib_name"_a, "plugin_dirs"_a = std::vector<std::string>{},
          "List exported modules. Raise RuntimeError if the plugin cannot be loaded.")
      .def_static(
          "list_instances",
          [](std::optional<Launcher::TransportConfig> transport, uint32_t discover_ms) {
            const Launcher::TransportConfig effective =
                transport.has_value() ? std::move(*transport) : Launcher::TransportConfig{};
            nb::gil_scoped_release release;
            std::string error;
            auto instances = Launcher::list_instances(effective, discover_ms, &error);

            if VUNLIKELY (!error.empty()) {
              throw std::runtime_error(error);
            }

            return instances;
          },
          "transport"_a = nb::none(), "discover_ms"_a = 550U)
      .def_static(
          "query_instance",
          [](const std::string& name_or_pid, std::optional<Launcher::TransportConfig> transport) {
            const Launcher::TransportConfig effective =
                transport.has_value() ? std::move(*transport) : Launcher::TransportConfig{};
            return query_launcher([&name_or_pid, &effective](Launcher::InstanceInfo& out, std::string* error) {
              return Launcher::query_instance(name_or_pid, out, error, effective);
            });
          },
          "name_or_pid"_a, "transport"_a = nb::none(), "Return an instance snapshot or raise RuntimeError on failure.")
      .def_static(
          "control_instance",
          [](const std::string& name_or_pid, Launcher::ControlOp op, const std::string& target, uint32_t timeout_ms,
             std::optional<Launcher::TransportConfig> transport, bool dry_run) {
            const Launcher::TransportConfig effective =
                transport.has_value() ? std::move(*transport) : Launcher::TransportConfig{};
            Launcher::ControlResult out;

            {
              nb::gil_scoped_release release;
              (void)Launcher::control_instance(name_or_pid, op, target, out, timeout_ms, nullptr, effective, dry_run);
            }

            return out;
          },
          "name_or_pid"_a, "op"_a, "target"_a = "", "timeout_ms"_a = 15000U, "transport"_a = nb::none(),
          "dry_run"_a = false)
      .def_static(
          "wait_instance_ready",
          [](const std::string& name_or_pid, const std::string& unit_filter, uint32_t timeout_ms,
             std::optional<Launcher::TransportConfig> transport, const std::string& group_filter, uint32_t stable_ms) {
            const Launcher::TransportConfig effective =
                transport.has_value() ? std::move(*transport) : Launcher::TransportConfig{};
            nb::gil_scoped_release release;
            return Launcher::wait_instance_ready(name_or_pid, unit_filter, timeout_ms, effective, group_filter,
                                                 stable_ms);
          },
          "name_or_pid"_a, "unit_filter"_a = "", "timeout_ms"_a = 10000U, "transport"_a = nb::none(),
          "group_filter"_a = "", "stable_ms"_a = 0U)
      .def_static(
          "stop_instance",
          [](const std::string& name_or_pid, uint32_t timeout_ms, std::optional<Launcher::TransportConfig> transport) {
            const Launcher::TransportConfig effective =
                transport.has_value() ? std::move(*transport) : Launcher::TransportConfig{};
            nb::gil_scoped_release release;
            std::string error;

            if VUNLIKELY (!Launcher::stop_instance(name_or_pid, timeout_ms, &error, effective)) {
              throw std::runtime_error(error);
            }
          },
          "name_or_pid"_a, "timeout_ms"_a = 5000U, "transport"_a = nb::none(),
          "Wait for the instance to stop. Raise RuntimeError on failure.")
      .def(
          "__enter__", [](PythonLauncher& self) -> PythonLauncher& { return self; }, nb::rv_policy::reference)
      .def(
          "__exit__",
          [](PythonLauncher& self, nb::handle, nb::handle, nb::handle) {
            nb::gil_scoped_release release;
            self->stop();
          },
          "exc_type"_a.none(), "exc_value"_a.none(), "traceback"_a.none());

  nb::class_<PythonLauncherClient>(m, "LauncherClient",
                                   "Persistent client bound to one Launcher run. Recreate it after a restart.")
      .def(
          "__init__",
          [](PythonLauncherClient* self, const std::string& target,
             std::optional<Launcher::TransportConfig> transport) {
            const Launcher::TransportConfig effective =
                transport.has_value() ? std::move(*transport) : Launcher::TransportConfig{};
            new (self) PythonLauncherClient(target, effective);
          },
          "target"_a, "transport"_a = nb::none())
      .def("close", &PythonLauncherClient::close, "Release the client after any in-flight calls finish.")
      .def(
          "query",
          [](PythonLauncherClient& self, uint32_t timeout_ms, std::optional<uint32_t> max_events, bool include_dag,
             bool processes, bool perf, bool include_hosts, bool events_only, uint64_t since_seq) {
            LauncherClient::QueryOptions opts;
            opts.max_events = max_events.value_or(kLauncherMaxLifecycleEvents);
            opts.include_dag = include_dag;
            opts.processes = processes;
            opts.perf = perf;
            opts.include_hosts = include_hosts;
            opts.events_only = events_only;
            opts.since_seq = since_seq;
            return query_launcher(
                [client = self.acquire(), timeout_ms, &opts](Launcher::InstanceInfo& out, std::string* error) {
                  return client->query(out, opts, timeout_ms, error);
                });
          },
          "timeout_ms"_a = 2000U, "max_events"_a = nb::none(), "include_dag"_a = true, "processes"_a = false,
          "perf"_a = false, "include_hosts"_a = false, "events_only"_a = false, "since_seq"_a = 0U,
          "Return an instance snapshot or raise RuntimeError on failure.")
      .def(
          "control",
          [](PythonLauncherClient& self, Launcher::ControlOp op, const std::string& target, uint32_t timeout_ms,
             bool dry_run) {
            auto current = self.acquire();
            Launcher::ControlResult out;
            nb::gil_scoped_release release;
            const auto client = std::move(current);
            (void)client->control(op, target, out, timeout_ms, nullptr, dry_run);
            return out;
          },
          "op"_a, "target"_a = "", "timeout_ms"_a = 15000U, "dry_run"_a = false)
      .def(
          "__enter__", [](PythonLauncherClient& self) -> PythonLauncherClient& { return self; },
          nb::rv_policy::reference)
      .def(
          "__exit__", [](PythonLauncherClient& self, nb::handle, nb::handle, nb::handle) { self.close(); },
          "exc_type"_a.none(), "exc_value"_a.none(), "traceback"_a.none());
}

}  // namespace vlink::python
