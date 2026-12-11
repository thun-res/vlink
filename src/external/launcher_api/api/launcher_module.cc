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

#include <vlink/external/launcher/module.h>
//
#include <vlink/base/condition_variable.h>
#include <vlink/base/helpers.h>
#include <vlink/base/logger.h>
#include <vlink/base/terminal_stream.h>
#include <vlink/base/utils.h>
//
#include <nlohmann/json.hpp>
//
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../launcher_common.h"

namespace vlink {

static std::atomic<uint64_t> g_next_ctx_owner_id{1};

struct TrackedCallbackRunner final {
  LauncherInFlightToken token;
  LauncherScheduler::TaskCallback cb;

  TrackedCallbackRunner(LauncherInFlightToken tok, LauncherScheduler::TaskCallback&& fn)
      : token(std::move(tok)), cb(std::move(fn)) {}

  TrackedCallbackRunner(TrackedCallbackRunner&&) noexcept = default;
  TrackedCallbackRunner& operator=(TrackedCallbackRunner&&) noexcept = default;
  TrackedCallbackRunner(const TrackedCallbackRunner&) = delete;
  TrackedCallbackRunner& operator=(const TrackedCallbackRunner&) = delete;

  ~TrackedCallbackRunner() {
    cb = nullptr;
    token.release();
  }

  void operator()() {
    if (cb) {
      cb();
    }
  }
};

template <typename CallbackT>
struct TrackedExecRunner final {
  LauncherInFlightToken token;
  CancellationToken cancel_token;
  CallbackT cb;

  TrackedExecRunner(LauncherInFlightToken tok, CancellationToken cancel, CallbackT&& fn)
      : token(std::move(tok)), cancel_token(std::move(cancel)), cb(std::move(fn)) {}

  TrackedExecRunner(TrackedExecRunner&&) noexcept = default;
  TrackedExecRunner& operator=(TrackedExecRunner&&) noexcept = default;
  TrackedExecRunner(const TrackedExecRunner&) = delete;
  TrackedExecRunner& operator=(const TrackedExecRunner&) = delete;

  ~TrackedExecRunner() {
    cb = nullptr;
    token.release();
  }

  auto operator()() {
    using RetT = decltype(cb());

    if VUNLIKELY (!cb || (cancel_token.valid() && cancel_token.is_cancellation_requested())) {
      if constexpr (!std::is_void_v<RetT>) {
        return RetT{};
      } else {
        return;
      }
    }

    return cb();
  }
};

struct LauncherContext::Impl final {
  std::string name;
  std::string group;
  std::string params_json;
  nlohmann::json params_doc;
  std::unordered_map<std::string, std::string> remaps;
  LauncherScheduler* scheduler{nullptr};
  uint64_t timer_owner_id{0};
  uint16_t priority{MessageLoop::kNormalPriority};
  uint32_t watchdog_ms{0};
  bool forward_notify{false};
  std::atomic<int64_t> last_hb_forward_ms{0};
  CancellationToken cancel_token;
  MoveFunction<void()> stop_callback;
  MoveFunction<void()> heartbeat_callback;
  MoveFunction<void(std::string_view)> status_callback;
  std::shared_ptr<LauncherInFlightTracker> task_tracker{std::make_shared<LauncherInFlightTracker>()};
  std::shared_ptr<LauncherInFlightTracker> coro_tracker{std::make_shared<LauncherInFlightTracker>()};

  explicit Impl(InitData&& data)
      : name(std::move(data.name)),
        group(std::move(data.group)),
        params_json(data.params_json.empty() ? std::string("{}") : std::move(data.params_json)),
        remaps(std::move(data.remaps)),
        scheduler(data.scheduler),
        timer_owner_id(g_next_ctx_owner_id.fetch_add(1U, std::memory_order_relaxed)),
        priority(data.priority),
        watchdog_ms(data.watchdog_ms),
        forward_notify(data.forward_notify),
        cancel_token(std::move(data.cancellation_token)),
        stop_callback(std::move(data.stop_callback)),
        heartbeat_callback(std::move(data.heartbeat_callback)),
        status_callback(std::move(data.status_callback)) {
    auto parsed = nlohmann::json::parse(params_json, nullptr, false);

    if (parsed.is_object()) {
      params_doc = std::move(parsed);
    } else {
      params_doc = nlohmann::json::object();
      params_json = "{}";
    }
  }

  [[nodiscard]] const nlohmann::json* find_param(std::string_view key) const {
    if (!params_doc.is_object()) {
      return nullptr;
    }

    const auto it = params_doc.find(std::string(key));
    return (it == params_doc.end()) ? nullptr : &(*it);
  }
};

LauncherContext::LauncherContext(InitData&& data) : impl_(std::make_unique<Impl>(std::move(data))) {}

LauncherContext::~LauncherContext() {
  if (impl_) {
    impl_->task_tracker->stop_accepting();
    impl_->coro_tracker->stop_accepting();
    (void)cancel_timers();
  }
}

const std::string& LauncherContext::name() const noexcept { return impl_->name; }

const std::string& LauncherContext::group() const noexcept { return impl_->group; }

MessageLoop& LauncherContext::loop() noexcept { return impl_->scheduler->loop(); }

LauncherScheduler& LauncherContext::scheduler() noexcept { return *impl_->scheduler; }

CancellationToken LauncherContext::cancellation_token() const noexcept { return impl_->cancel_token; }

bool LauncherContext::has_param(std::string_view key) const { return impl_->find_param(key) != nullptr; }

bool LauncherContext::get_bool(std::string_view key, bool default_value) const {
  const nlohmann::json* val = impl_->find_param(key);
  return (val != nullptr && val->is_boolean()) ? val->get<bool>() : default_value;
}

int64_t LauncherContext::get_int(std::string_view key, int64_t default_value) const {
  const nlohmann::json* val = impl_->find_param(key);

  if (val == nullptr) {
    return default_value;
  }

  if (val->is_number_unsigned()) {
    const uint64_t uval = val->get<uint64_t>();
    return (uval <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) ? static_cast<int64_t>(uval)
                                                                                : default_value;
  }

  if (val->is_number_integer()) {
    return val->get<int64_t>();
  }

  return default_value;
}

double LauncherContext::get_double(std::string_view key, double default_value) const {
  const nlohmann::json* val = impl_->find_param(key);
  return (val != nullptr && val->is_number()) ? val->get<double>() : default_value;
}

std::string LauncherContext::get_string(std::string_view key, std::string_view default_value) const {
  const nlohmann::json* val = impl_->find_param(key);
  return (val != nullptr && val->is_string()) ? val->get<std::string>() : std::string(default_value);
}

std::vector<std::string> LauncherContext::get_strings(std::string_view key) const {
  std::vector<std::string> out;
  const nlohmann::json* val = impl_->find_param(key);

  if (val == nullptr || !val->is_array()) {
    return out;
  }

  out.reserve(val->size());

  for (const auto& item : *val) {
    if (item.is_string()) {
      out.push_back(item.get<std::string>());
    }
  }

  return out;
}

const std::string& LauncherContext::params_json() const noexcept { return impl_->params_json; }

std::string LauncherContext::resolve_url(std::string_view url) const {
  if (impl_->remaps.empty()) {
    return std::string(url);
  }

  std::string result(url);
  const auto exact = impl_->remaps.find(result);

  if (exact != impl_->remaps.end()) {
    return exact->second;
  }

  size_t best_len = 0U;
  const std::string* best_target = nullptr;

  for (const auto& kv : impl_->remaps) {
    if (!kv.first.empty() && kv.first.size() > best_len && Helpers::has_startwith(url, kv.first)) {
      best_len = kv.first.size();
      best_target = &kv.second;
    }
  }

  if (best_target != nullptr) {
    std::string remapped;
    remapped.reserve(best_target->size() + (url.size() - best_len));
    remapped.append(*best_target);
    remapped.append(url.data() + best_len, url.size() - best_len);
    return remapped;
  }

  return result;
}

void LauncherContext::request_stop() noexcept {
  if (impl_->stop_callback) {
    try {
      impl_->stop_callback();
    } catch (const std::exception& ex) {
      VLOG_W("LauncherContext[", impl_->name, "]: stop callback threw: ", ex.what());
    }
  }
}

uint16_t LauncherContext::priority() const noexcept { return impl_->priority; }

bool LauncherContext::post(LauncherScheduler::TaskCallback&& task, uint16_t priority) {
  if VUNLIKELY (!task || impl_->scheduler == nullptr || !impl_->task_tracker->acquire()) {
    return false;
  }

  const uint16_t prio = (priority == MessageLoop::kNoPriority) ? impl_->priority : priority;
  TrackedCallbackRunner runner(LauncherInFlightToken(impl_->task_tracker), std::move(task));
  return impl_->scheduler->post(std::move(runner), prio);
}

TaskHandle LauncherContext::post_handle(LauncherScheduler::TaskCallback&& task, uint16_t priority,
                                        const PostTaskOptions& options) {
  if VUNLIKELY (!task || impl_->scheduler == nullptr || !impl_->task_tracker->acquire()) {
    return {};
  }

  const uint16_t prio = (priority == MessageLoop::kNoPriority) ? impl_->priority : priority;
  PostTaskOptions eff = options;

  if (!eff.cancellation_token.valid()) {
    eff.cancellation_token = impl_->cancel_token;
  }

  TrackedCallbackRunner runner(LauncherInFlightToken(impl_->task_tracker), std::move(task));
  return impl_->scheduler->post_handle(std::move(runner), prio, eff);
}

LauncherScheduler::TimerId LauncherContext::add_timer(uint32_t interval_ms, LauncherScheduler::TaskCallback&& callback,
                                                      bool repeat, uint16_t priority,
                                                      LauncherScheduler::TimerBackend backend) {
  if VUNLIKELY (!callback || impl_->scheduler == nullptr || !impl_->task_tracker->acquire()) {
    return 0;
  }

  const uint16_t prio = (priority == MessageLoop::kNoPriority) ? impl_->priority : priority;
  TrackedCallbackRunner runner(LauncherInFlightToken(impl_->task_tracker), std::move(callback));
  return impl_->scheduler->add_timer_owned(impl_->timer_owner_id, interval_ms, std::move(runner), repeat, prio,
                                           backend);
}

LauncherScheduler::TimerId LauncherContext::post_delayed(uint32_t delay_ms, LauncherScheduler::TaskCallback&& task,
                                                         uint16_t priority, LauncherScheduler::TimerBackend backend) {
  return add_timer(delay_ms, std::move(task), false, priority, backend);
}

bool LauncherContext::cancel_timer(LauncherScheduler::TimerId id) {
  return (impl_->scheduler != nullptr) && impl_->scheduler->cancel_timer(id);
}

uint32_t LauncherContext::watchdog_ms() const noexcept { return impl_->watchdog_ms; }

bool LauncherContext::heartbeat() noexcept {
  bool ok = true;

  if (impl_->heartbeat_callback) {
    try {
      impl_->heartbeat_callback();
    } catch (const std::exception& ex) {
      VLOG_W("LauncherContext[", impl_->name, "]: heartbeat callback threw: ", ex.what());
      ok = false;
    }

    if (!impl_->forward_notify) {
      return ok;
    }
  }

  if (impl_->watchdog_ms == 0U) {
    return ok;
  }

  const int64_t now_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
          .count();
  const int64_t min_interval = static_cast<int64_t>(std::clamp<uint32_t>(impl_->watchdog_ms / 4U, 10U, 250U));
  int64_t prev_ms = impl_->last_hb_forward_ms.load(std::memory_order_acquire);

  if (prev_ms > 0 && now_ms - prev_ms < min_interval) {
    return ok;
  }

  if (!impl_->last_hb_forward_ms.compare_exchange_strong(prev_ms, now_ms, std::memory_order_acq_rel)) {
    return ok;
  }

  return LauncherNotify::heartbeat() && ok;
}

bool LauncherContext::set_status(std::string_view text) noexcept {
  bool ok = true;

  if (impl_->status_callback) {
    const std::string clean = launcher_sanitize_status_text(text);

    try {
      impl_->status_callback(clean);
    } catch (const std::exception& ex) {
      VLOG_W("LauncherContext[", impl_->name, "]: status callback threw: ", ex.what());
      ok = false;
    }

    if (!impl_->forward_notify) {
      return ok;
    }

    return launcher_notify_host_unit_status(impl_->name, clean) && ok;
  }

  return LauncherNotify::set_status(text) && ok;
}

#ifdef VLINK_ENABLE_COROUTINE
struct ContextCoroHolder final {
  Co::Task<void> inner;
  LauncherInFlightToken token;

  ContextCoroHolder(Co::Task<void> t, LauncherInFlightToken tok) : inner(std::move(t)), token(std::move(tok)) {}
  ContextCoroHolder(ContextCoroHolder&&) noexcept = default;
  ContextCoroHolder& operator=(ContextCoroHolder&&) noexcept = default;
  ContextCoroHolder(const ContextCoroHolder&) = delete;
  ContextCoroHolder& operator=(const ContextCoroHolder&) = delete;

  ~ContextCoroHolder() {
    inner = {};
    token.release();
  }
};

static Co::Task<void> run_context_coroutine(ContextCoroHolder holder) {
  if (holder.inner.valid()) {
    co_await std::move(holder.inner);
  }

  holder.inner = {};
}

bool LauncherContext::co_spawn(Co::Task<void> task, uint16_t priority) {
  if VUNLIKELY (!task.valid() || impl_->scheduler == nullptr || !impl_->coro_tracker->acquire()) {
    return false;
  }

  const uint16_t prio = (priority == MessageLoop::kNoPriority) ? impl_->priority : priority;
  ContextCoroHolder holder(std::move(task), LauncherInFlightToken(impl_->coro_tracker));
  return impl_->scheduler->co_spawn(run_context_coroutine(std::move(holder)), {}, prio);
}

Co::Task<void> LauncherContext::co_sequence(std::vector<Co::Task<void>> tasks) {
  return Co::sequence(loop(), std::move(tasks));
}

size_t LauncherContext::active_coroutines() const noexcept { return impl_->coro_tracker->count(); }
#endif

Schedule::Status LauncherContext::exec_void(Schedule::Config config, Schedule::Callback&& callback) {
  if VUNLIKELY (!callback || impl_->scheduler == nullptr || !impl_->task_tracker->acquire()) {
    return {};
  }

  if (config.priority == MessageLoop::kNoPriority) {
    config.priority = impl_->priority;
  }

  TrackedExecRunner<Schedule::Callback> runner(LauncherInFlightToken(impl_->task_tracker), impl_->cancel_token,
                                               std::move(callback));
  return loop().exec_task(config, std::move(runner));
}

Schedule::RetStatus LauncherContext::exec_bool(Schedule::Config config, Schedule::RetCallback&& callback) {
  if VUNLIKELY (!callback || impl_->scheduler == nullptr || !impl_->task_tracker->acquire()) {
    return {};
  }

  if (config.priority == MessageLoop::kNoPriority) {
    config.priority = impl_->priority;
  }

  TrackedExecRunner<Schedule::RetCallback> runner(LauncherInFlightToken(impl_->task_tracker), impl_->cancel_token,
                                                  std::move(callback));
  return loop().exec_task(config, std::move(runner));
}

bool LauncherContext::drain_coroutines(uint32_t timeout_ms) noexcept { return impl_->coro_tracker->drain(timeout_ms); }

bool LauncherContext::drain_tasks(uint32_t timeout_ms) noexcept { return impl_->task_tracker->drain(timeout_ms); }

bool LauncherContext::cancel_timers() noexcept {
  impl_->task_tracker->stop_accepting();
  return (impl_->scheduler == nullptr) || impl_->scheduler->cancel_timers_by_owner(impl_->timer_owner_id);
}

LauncherModule::~LauncherModule() = default;

bool LauncherModule::on_init(LauncherContext& ctx) {
  (void)ctx;
  return true;
}

bool LauncherModule::on_start(LauncherContext& ctx) {
  (void)ctx;
  return true;
}

void LauncherModule::on_tick(LauncherContext& ctx) { (void)ctx; }

void LauncherModule::on_stop(LauncherContext& ctx) { (void)ctx; }

#ifdef VLINK_ENABLE_COROUTINE
LauncherCoroutineModule::~LauncherCoroutineModule() = default;

bool LauncherCoroutineModule::on_start(LauncherContext& ctx) {
  if (!on_coro_start(ctx)) {
    return false;
  }

  started_ = true;

  if VUNLIKELY (!ctx.co_spawn(on_run(ctx))) {
    return false;
  }

  return true;
}

void LauncherCoroutineModule::on_stop(LauncherContext& ctx) {
  if (started_) {
    started_ = false;
    on_coro_stop(ctx);
  }
}

bool LauncherCoroutineModule::on_coro_start(LauncherContext& ctx) {
  (void)ctx;
  return true;
}

void LauncherCoroutineModule::on_coro_stop(LauncherContext& ctx) { (void)ctx; }
#endif

static std::atomic<bool> g_standalone_stop_flag{false};

int run_launcher_module(int argc, char** argv, MoveFunction<std::unique_ptr<LauncherModule>()>&& creator,
                        std::string_view default_name) {
  if VUNLIKELY (!creator) {
    VLOG_E("Launcher: Standalone module creator is empty.");
    return 1;
  }

  std::string unit_name = default_name.empty() ? std::string("module") : std::string(default_name);
  std::string params_json = "{}";
  std::unordered_map<std::string, std::string> remaps;
  uint32_t period_ms = 0U;
  uint32_t stop_timeout_ms = 3000U;
  LauncherScheduler::Config sched_cfg;
  sched_cfg.name = unit_name + "-sched";
  sched_cfg.mode = LauncherScheduler::Mode::kSingle;
  uint16_t priority = MessageLoop::kNormalPriority;

  auto parse_u32_arg = [](std::string_view raw, uint32_t& out) -> bool {
    if (raw.empty()) {
      return false;
    }

    uint64_t val = 0U;

    for (const char ch : raw) {
      if (ch < '0' || ch > '9') {
        return false;
      }

      val = val * 10U + static_cast<uint64_t>(ch - '0');

      if (val > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
        return false;
      }
    }

    out = static_cast<uint32_t>(val);
    return true;
  };

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];

    if (arg == "-h" || arg == "--help") {
      VLINK_TERM_OUT << "Usage: " << argv[0]
                     << " [--name NAME] [--params JSON] [--remaps JSON] [--period-ms MS] [--mode "
                        "single|multi|deterministic] [--threads N] [--queue normal|lockfree|priority] [--priority N] "
                        "[--os-policy default|fifo|rr] [--os-priority N] [--cpu-mask MASK] [--tick-ms MS] "
                        "[--stop-timeout-ms MS]\n"
                     << TerminalStream::flush_manip;
      return 0;
    }

    auto require_value = [argc, argv, &i, arg](std::string_view& out) -> bool {
      if (i + 1 >= argc) {
        VLOG_E("Launcher: Missing value for option '", arg, "'.");
        return false;
      }

      out = argv[++i];
      return true;
    };

    std::string_view val;

    if (arg == "--name") {
      if (!require_value(val)) {
        return 1;
      }

      unit_name.assign(val);
      sched_cfg.name = unit_name + "-sched";
    } else if (arg == "--params") {
      if (!require_value(val)) {
        return 1;
      }

      const auto parsed = nlohmann::json::parse(val, nullptr, false);

      if (!parsed.is_object()) {
        VLOG_E("Launcher: --params must be a valid JSON object.");
        return 1;
      }

      params_json = parsed.dump();
    } else if (arg == "--remaps") {
      if (!require_value(val)) {
        return 1;
      }

      const auto parsed = nlohmann::json::parse(val, nullptr, false);

      if (!parsed.is_object()) {
        VLOG_E("Launcher: --remaps must be a valid JSON object.");
        return 1;
      }

      remaps.clear();

      for (const auto& item : parsed.items()) {
        if (!item.value().is_string()) {
          VLOG_E("Launcher: --remaps values must be strings.");
          return 1;
        }

        remaps[item.key()] = item.value().get<std::string>();
      }
    } else if (arg == "--period-ms") {
      if (!require_value(val) || !parse_u32_arg(val, period_ms)) {
        return 1;
      }
    } else if (arg == "--mode") {
      if (!require_value(val) || !launcher_parse_scheduler_mode(val, sched_cfg.mode)) {
        VLOG_E("Launcher: Invalid --mode '", val, "'.");
        return 1;
      }
    } else if (arg == "--threads") {
      uint32_t th = 0U;

      if (!require_value(val) || !parse_u32_arg(val, th) || th == 0U) {
        VLOG_E("Launcher: Invalid --threads '", val, "'.");
        return 1;
      }

      sched_cfg.threads = th;
    } else if (arg == "--queue") {
      if (!require_value(val) || !launcher_parse_queue_type(val, sched_cfg.queue)) {
        VLOG_E("Launcher: Invalid --queue '", val, "'.");
        return 1;
      }
    } else if (arg == "--priority") {
      uint32_t prio = 0U;

      if (!require_value(val) || !parse_u32_arg(val, prio) || prio > 65535U) {
        return 1;
      }

      priority = static_cast<uint16_t>(prio);
    } else if (arg == "--os-policy") {
      if (!require_value(val) || !launcher_parse_os_policy(val, sched_cfg.os_policy)) {
        VLOG_E("Launcher: Invalid --os-policy '", val, "'.");
        return 1;
      }
    } else if (arg == "--os-priority") {
      if (!require_value(val)) {
        return 1;
      }

      sched_cfg.os_priority = Helpers::to_int(std::string(val), 0);
    } else if (arg == "--cpu-mask") {
      if (!require_value(val) || !parse_u32_arg(val, sched_cfg.cpu_mask)) {
        return 1;
      }
    } else if (arg == "--tick-ms") {
      if (!require_value(val) || !parse_u32_arg(val, sched_cfg.tick_ms)) {
        return 1;
      }
    } else if (arg == "--stop-timeout-ms") {
      if (!require_value(val) || !parse_u32_arg(val, stop_timeout_ms)) {
        return 1;
      }
    } else {
      VLOG_E("Launcher: Unknown standalone option '", arg, "'.");
      return 1;
    }
  }

  LauncherScheduler scheduler(sched_cfg);
  std::mutex wait_mtx;
  ConditionVariable wait_cv;
  std::atomic<bool> stop_requested{false};
  CancellationSource module_cancel;

  auto trigger_stop = [&wait_mtx, &wait_cv, &stop_requested]() {
    if (!stop_requested.exchange(true, std::memory_order_acq_rel)) {
      std::lock_guard lock(wait_mtx);
      wait_cv.notify_all();
    }
  };

  LauncherContext::InitData ctx_init;
  ctx_init.name = unit_name;
  ctx_init.params_json = std::move(params_json);
  ctx_init.remaps = std::move(remaps);
  ctx_init.scheduler = &scheduler;
  ctx_init.priority = priority;
  ctx_init.watchdog_ms = LauncherNotify::watchdog_ms();
  ctx_init.cancellation_token = module_cancel.token();
  ctx_init.stop_callback = trigger_stop;
  LauncherContext ctx(std::move(ctx_init));

  std::unique_ptr<LauncherModule> module;

  try {
    module = creator();
  } catch (const std::exception& ex) {
    VLOG_E("Launcher: Module constructor threw exception: ", ex.what());
    return 1;
  }

  if VUNLIKELY (!module) {
    VLOG_E("Launcher: Failed to instantiate module '", unit_name, "'.");
    return 1;
  }

  struct NotifyShutdownGuard final {
    ~NotifyShutdownGuard() { launcher_notify_shutdown(); }
  } notify_guard;

  std::atomic<bool> module_ready{false};

  if (sched_cfg.mode == LauncherScheduler::Mode::kDeterministic) {
    (void)scheduler.add_task(
        unit_name,
        [&module, &ctx, &module_ready]() {
          if VUNLIKELY (!module_ready.load(std::memory_order_acquire)) {
            return;
          }

          module->on_tick(ctx);
          (void)ctx.heartbeat();
        },
        {}, priority);
  }

  if VUNLIKELY (!scheduler.start()) {
    VLOG_E("Launcher: Failed to start standalone scheduler for '", unit_name, "'.");
    return 1;
  }

  auto init_fut = scheduler.loop().invoke_task([&module, &ctx]() -> bool {
    try {
      return module->on_init(ctx);
    } catch (const std::exception& ex) {
      VLOG_E("Launcher: Module '", ctx.name(), "' on_init threw: ", ex.what());
      return false;
    }
  });

  bool init_ok = false;

  if (init_fut.valid()) {
    try {
      init_ok = init_fut.get();
    } catch (const std::future_error&) {
      init_ok = false;
    }
  }

  if (!init_ok) {
    scheduler.stop();
    return 1;
  }

  auto start_fut = scheduler.loop().invoke_task([&module, &ctx]() -> bool {
    try {
      return module->on_start(ctx);
    } catch (const std::exception& ex) {
      VLOG_E("Launcher: Module '", ctx.name(), "' on_start threw: ", ex.what());
      return false;
    }
  });

  bool start_ok = false;

  if (start_fut.valid()) {
    try {
      start_ok = start_fut.get();
    } catch (const std::future_error&) {
      start_ok = false;
    }
  }

  if (!start_ok) {
    module_cancel.request_cancel();
    (void)ctx.cancel_timers();
    (void)ctx.drain_coroutines(stop_timeout_ms);
    (void)ctx.drain_tasks(stop_timeout_ms);
    auto rb_fut = scheduler.loop().invoke_task([&module, &ctx]() {
      try {
        module->on_stop(ctx);
      } catch (const std::exception& ex) {
        VLOG_E("Launcher: Module '", ctx.name(), "' rollback on_stop threw: ", ex.what());
      }
    });

    if (rb_fut.valid()) {
      (void)rb_fut.wait_for(std::chrono::milliseconds(stop_timeout_ms));
    }

    scheduler.stop();
    return 1;
  }

  module_ready.store(true, std::memory_order_release);

  if (sched_cfg.mode != LauncherScheduler::Mode::kDeterministic && period_ms > 0U) {
    (void)ctx.add_timer(period_ms, [&module, &ctx]() {
      try {
        module->on_tick(ctx);
      } catch (const std::exception& ex) {
        VLOG_E("Launcher: Module '", ctx.name(), "' on_tick threw: ", ex.what());
      }

      (void)ctx.heartbeat();
    });
  }

  g_standalone_stop_flag.store(false, std::memory_order_release);
  Utils::register_terminate_signal(
      [](int sig) {
        (void)sig;
        g_standalone_stop_flag.store(true, std::memory_order_release);
      },
      false, false);

  struct SignalCleanupGuard final {
    ~SignalCleanupGuard() { Utils::register_terminate_signal(nullptr, false, false); }
  } signal_guard;

  (void)LauncherNotify::ready();

  {
    std::unique_lock lock(wait_mtx);

    while (!stop_requested.load(std::memory_order_acquire) && !g_standalone_stop_flag.load(std::memory_order_acquire)) {
      (void)wait_cv.wait_for(lock, std::chrono::milliseconds(50), [&stop_requested]() {
        return stop_requested.load(std::memory_order_acquire) || g_standalone_stop_flag.load(std::memory_order_acquire);
      });
    }
  }

  (void)LauncherNotify::stopping();
  module_ready.store(false, std::memory_order_release);
  module_cancel.request_cancel();
  const bool timers_drained = ctx.cancel_timers();
  const bool coros_drained = ctx.drain_coroutines(stop_timeout_ms);
  const bool tasks_drained = ctx.drain_tasks(stop_timeout_ms);

  if VLIKELY (timers_drained && coros_drained && tasks_drained) {
    auto stop_fut = scheduler.loop().invoke_task([&module, &ctx]() {
      try {
        module->on_stop(ctx);
      } catch (const std::exception& ex) {
        VLOG_E("Launcher: Module '", ctx.name(), "' on_stop threw: ", ex.what());
      }
    });

    if (stop_fut.valid() &&
        stop_fut.wait_for(std::chrono::milliseconds(stop_timeout_ms)) != std::future_status::ready) {
      VLOG_W("Launcher: Standalone module '", unit_name, "' on_stop timed out after ", stop_timeout_ms, "ms.");
    }
  } else {
    VLOG_E("Launcher: Standalone module '", unit_name, "' failed to drain in-flight work within ", stop_timeout_ms,
           "ms; skipping blocking on_stop.");
  }

  scheduler.stop();
  module.reset();
  return 0;
}

}  // namespace vlink
