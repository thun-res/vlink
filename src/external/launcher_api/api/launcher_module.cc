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
#include <vlink/base/elapsed_timer.h>
#include <vlink/base/helpers.h>
#include <vlink/base/logger.h>
#include <vlink/base/terminal_stream.h>
#include <vlink/base/utils.h>
//
#include <argparse/argparse.hpp>
#include <nlohmann/json.hpp>
//
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../launcher_common.h"

namespace vlink {

// TrackedCallbackRunner
template <typename CallbackT>
struct TrackedCallbackRunner final {
  LauncherInFlightToken token;
  CallbackT cb;

  TrackedCallbackRunner(LauncherInFlightToken tok, CallbackT&& fn) : token(std::move(tok)), cb(std::move(fn)) {}

  auto operator()() { return cb(); }
};

// LauncherContext::Impl
struct LauncherContext::Impl final {
  std::string name;
  std::string group;
  std::string params_json;
  nlohmann::ordered_json params_doc;
  std::unordered_map<std::string, std::string> remaps;
  LauncherScheduler& scheduler;
  uint16_t priority{MessageLoop::kNormalPriority};
  uint32_t watchdog_ms{0U};
  CancellationToken cancel_token;
  MoveFunction<void()> stop_callback;
  MoveFunction<void()> heartbeat_callback;
  MoveFunction<void(std::string&&)> status_callback;
  std::shared_ptr<LauncherInFlightTracker> task_tracker{std::make_shared<LauncherInFlightTracker>()};
  std::shared_ptr<LauncherInFlightTracker> coro_tracker{std::make_shared<LauncherInFlightTracker>()};
#ifdef VLINK_ENABLE_COROUTINE
  std::weak_ptr<LauncherInFlightTracker> standalone_owner;
  bool routines_valid{true};
#endif

  Impl(LauncherScheduler& owner, InitData&& data)
      : name(std::move(data.name)),
        group(std::move(data.group)),
        params_json(data.params_json.empty() ? std::string("{}") : std::move(data.params_json)),
        remaps(std::move(data.remaps)),
        scheduler(owner),
        priority(data.priority),
        watchdog_ms(data.watchdog_ms),
        cancel_token(std::move(data.cancellation_token)),
        stop_callback(std::move(data.stop_callback)),
        heartbeat_callback(std::move(data.heartbeat_callback)),
        status_callback(std::move(data.status_callback)) {
    auto parsed = nlohmann::ordered_json::parse(params_json, nullptr, false);

    if (parsed.is_object()) {
      params_doc = std::move(parsed);
#ifdef VLINK_ENABLE_COROUTINE
      routines_valid = launcher_valid_routines(params_doc, scheduler.config());
#endif
    } else {
      params_doc = nlohmann::ordered_json::object();
      params_json = "{}";
    }
  }

  [[nodiscard]] const nlohmann::ordered_json* find_param(std::string_view key) const {
    const auto it = params_doc.find(key);
    return (it == params_doc.end()) ? nullptr : &(*it);
  }
};

// LauncherContext
LauncherContext::LauncherContext(LauncherScheduler& scheduler, InitData&& data)
    : impl_(std::make_unique<Impl>(scheduler, std::move(data))) {}

LauncherContext::~LauncherContext() { cancel_timers(); }

const std::string& LauncherContext::name() const noexcept { return impl_->name; }

const std::string& LauncherContext::group() const noexcept { return impl_->group; }

MessageLoop& LauncherContext::loop() noexcept { return impl_->scheduler.loop(); }

LauncherScheduler& LauncherContext::scheduler() noexcept { return impl_->scheduler; }

CancellationToken LauncherContext::cancellation_token() const noexcept { return impl_->cancel_token; }

bool LauncherContext::has_param(std::string_view key) const { return impl_->find_param(key) != nullptr; }

bool LauncherContext::get_bool(std::string_view key, bool default_value) const {
  const nlohmann::ordered_json* val = impl_->find_param(key);
  return (val != nullptr && val->is_boolean()) ? val->get<bool>() : default_value;
}

int64_t LauncherContext::get_int(std::string_view key, int64_t default_value) const {
  const nlohmann::ordered_json* val = impl_->find_param(key);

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
  const nlohmann::ordered_json* val = impl_->find_param(key);
  return (val != nullptr && val->is_number()) ? val->get<double>() : default_value;
}

std::string LauncherContext::get_string(std::string_view key, std::string_view default_value) const {
  const nlohmann::ordered_json* val = impl_->find_param(key);
  return (val != nullptr && val->is_string()) ? val->get<std::string>() : std::string(default_value);
}

std::vector<std::string> LauncherContext::get_strings(std::string_view key) const {
  std::vector<std::string> out;
  const nlohmann::ordered_json* val = impl_->find_param(key);

  if (val == nullptr || !val->is_array()) {
    return out;
  }

  out.reserve(val->size());

  for (const auto& item : *val) {
    if VUNLIKELY (!item.is_string()) {
      return {};
    }

    out.push_back(item.get<std::string>());
  }

  return out;
}

const std::string& LauncherContext::params_json() const noexcept { return impl_->params_json; }

// SplitUrlParts
struct SplitUrlParts final {
  std::string_view base;
  std::string_view query;
  std::string_view fragment;
  bool has_fragment{false};
};

static SplitUrlParts split_url_parts(std::string_view raw) noexcept {
  SplitUrlParts out;
  const size_t fpos = raw.find('#');
  const std::string_view no_frag = (fpos == std::string_view::npos) ? raw : raw.substr(0U, fpos);

  if (fpos != std::string_view::npos) {
    out.fragment = raw.substr(fpos + 1U);
    out.has_fragment = true;
  }

  const size_t qpos = no_frag.find('?');
  out.base = (qpos == std::string_view::npos) ? no_frag : no_frag.substr(0U, qpos);

  if (qpos != std::string_view::npos) {
    out.query = no_frag.substr(qpos + 1U);
  }

  return out;
}

static std::string merge_remapped_url(std::string_view target, std::string_view suffix) {
  if (suffix.empty()) {
    return std::string(target);
  }

  const SplitUrlParts target_parts = split_url_parts(target);
  const SplitUrlParts suffix_parts = split_url_parts(suffix);

  std::string out(target_parts.base);
  auto path = suffix_parts.base;

  if (!out.empty() && !path.empty()) {
    if (out.back() == '/' && path.front() == '/') {
      path.remove_prefix(1U);
    } else if (out.back() != '/' && path.front() != '/') {
      out.push_back('/');
    }
  }

  out.append(path);

  std::vector<std::string_view> target_keys;
  bool first_param = true;

  auto append_query = [&out, &target_keys, &first_param](std::string_view query_str, bool is_target) {
    size_t pos = 0U;

    while (pos < query_str.size()) {
      const size_t amp = query_str.find('&', pos);
      const std::string_view item =
          (amp == std::string_view::npos) ? query_str.substr(pos) : query_str.substr(pos, amp - pos);

      if (!item.empty()) {
        const size_t eq = item.find('=');
        const std::string_view key = (eq == std::string_view::npos) ? item : item.substr(0U, eq);

        if (is_target || std::find(target_keys.begin(), target_keys.end(), key) == target_keys.end()) {
          if (is_target) {
            target_keys.push_back(key);
          }

          out.push_back(first_param ? '?' : '&');
          out.append(item.data(), item.size());
          first_param = false;
        }
      }

      if (amp == std::string_view::npos) {
        break;
      }

      pos = amp + 1U;
    }
  };

  if (!target_parts.query.empty()) {
    append_query(target_parts.query, true);
  }

  if (!suffix_parts.query.empty()) {
    append_query(suffix_parts.query, false);
  }

  if (target_parts.has_fragment) {
    out.push_back('#');
    out.append(target_parts.fragment.data(), target_parts.fragment.size());
  } else if (suffix_parts.has_fragment) {
    out.push_back('#');
    out.append(suffix_parts.fragment.data(), suffix_parts.fragment.size());
  }

  return out;
}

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
    const std::string& prefix = kv.first;

    if (prefix.empty() || prefix.size() <= best_len || prefix.find('?') != std::string::npos ||
        prefix.find('#') != std::string::npos || !Helpers::has_startwith(url, prefix)) {
      continue;
    }

    const bool at_boundary = (url.size() == prefix.size()) || (prefix.back() == '/') || (url[prefix.size()] == '/') ||
                             (url[prefix.size()] == '?') || (url[prefix.size()] == '#');

    if (at_boundary) {
      best_len = prefix.size();
      best_target = &kv.second;
    }
  }

  if (best_target != nullptr) {
    return merge_remapped_url(*best_target, url.substr(best_len));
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

bool LauncherContext::post(TaskCallback&& task, uint16_t priority) {
  if VUNLIKELY (!task || !impl_->task_tracker->acquire()) {
    return false;
  }

  const uint16_t prio = (priority == MessageLoop::kNoPriority) ? impl_->priority : priority;
  TrackedCallbackRunner runner(LauncherInFlightToken(impl_->task_tracker), std::move(task));
  return impl_->scheduler.post(std::move(runner), prio);
}

TaskHandle LauncherContext::post_handle(TaskCallback&& task, uint16_t priority, const PostTaskOptions& options) {
  if VUNLIKELY (!task || !impl_->task_tracker->acquire()) {
    return {};
  }

  const uint16_t prio = (priority == MessageLoop::kNoPriority) ? impl_->priority : priority;
  PostTaskOptions eff = options;

  if (!eff.cancellation_token.valid()) {
    eff.cancellation_token = impl_->cancel_token;
  }

  TrackedCallbackRunner runner(LauncherInFlightToken(impl_->task_tracker), std::move(task));
  return impl_->scheduler.post_handle(std::move(runner), prio, eff);
}

LauncherScheduler::TimerId LauncherContext::add_timer(uint32_t interval_ms, TaskCallback&& callback, bool repeat,
                                                      uint16_t priority, LauncherScheduler::TimerBackend backend) {
  if VUNLIKELY (!callback || !impl_->task_tracker->acquire()) {
    return 0;
  }

  const uint16_t prio = (priority == MessageLoop::kNoPriority) ? impl_->priority : priority;
  TrackedCallbackRunner runner(LauncherInFlightToken(impl_->task_tracker), std::move(callback));
  return impl_->scheduler.add_timer_owned(impl_->task_tracker.get(), interval_ms, std::move(runner), repeat, prio,
                                          backend);
}

LauncherScheduler::TimerId LauncherContext::post_delayed(uint32_t delay_ms, TaskCallback&& task, uint16_t priority,
                                                         LauncherScheduler::TimerBackend backend) {
  return add_timer(delay_ms, std::move(task), false, priority, backend);
}

bool LauncherContext::cancel_timer(LauncherScheduler::TimerId id) {
  return impl_->scheduler.cancel_timer_owned(impl_->task_tracker.get(), id);
}

uint32_t LauncherContext::watchdog_ms() const noexcept { return impl_->watchdog_ms; }

bool LauncherContext::heartbeat() noexcept {
  if VLIKELY (impl_->heartbeat_callback) {
    try {
      impl_->heartbeat_callback();
      return true;
    } catch (const std::exception& ex) {
      VLOG_W("LauncherContext[", impl_->name, "]: heartbeat callback threw: ", ex.what());
      return false;
    }
  }

  return impl_->watchdog_ms == 0U || LauncherNotify::heartbeat();
}

bool LauncherContext::set_status(std::string_view text) noexcept {
  if (impl_->status_callback) {
    try {
      impl_->status_callback(launcher_sanitize_status_text(text));
      return true;
    } catch (const std::exception& ex) {
      VLOG_W("LauncherContext[", impl_->name, "]: status callback threw: ", ex.what());
      return false;
    }
  }

  return LauncherNotify::set_status(text);
}

#ifdef VLINK_ENABLE_COROUTINE
bool LauncherContext::co_spawn(Co::Task<void> task, uint16_t priority) {
  const uint16_t prio = (priority == MessageLoop::kNoPriority) ? impl_->priority : priority;
  const auto owner = impl_->standalone_owner.lock();
  return impl_->scheduler.co_spawn_owned(owner ? owner : impl_->coro_tracker, std::move(task), prio);
}

LauncherRoutine LauncherContext::spawn_routine(LauncherRoutine::Callback&& callback, uint16_t priority) {
  return spawn_routine({}, std::move(callback), priority);
}

LauncherRoutine LauncherContext::spawn_routine(std::string_view name, LauncherRoutine::Callback&& callback,
                                               uint16_t priority, int worker) {
  if VUNLIKELY (!impl_->routines_valid) {
    return {};
  }

  if (has_routine_config(name)) {
    const auto& entry = impl_->params_doc.at("launcher_routines").at(name);
    priority = entry.value("priority", priority);
    worker = entry.value("worker", worker);
  }

  const uint16_t prio = (priority == MessageLoop::kNoPriority) ? impl_->priority : priority;
  const auto owner = impl_->standalone_owner.lock();
  return impl_->scheduler.spawn_routine_owned(owner ? owner : impl_->coro_tracker, impl_->cancel_token, impl_->name,
                                              name, std::move(callback), prio, worker);
}

bool LauncherContext::has_routine_config(std::string_view name) const {
  const auto* routines = impl_->find_param("launcher_routines");
  return routines != nullptr && routines->contains(name);
}

size_t LauncherContext::active_coroutines() const noexcept { return impl_->coro_tracker->count(); }
#endif

Schedule::Status LauncherContext::exec_void(const Schedule::Config& config, TaskCallback&& callback) {
  if VUNLIKELY (!callback || !impl_->task_tracker->acquire()) {
    Schedule::Status status;
    status.set_valid(false);
    return status;
  }

  Schedule::Config eff = config;

  if (eff.priority == MessageLoop::kNoPriority) {
    eff.priority = impl_->priority;
  }

  TrackedCallbackRunner runner(LauncherInFlightToken(impl_->task_tracker), std::move(callback));
  return loop().exec_task(eff, std::move(runner), impl_->cancel_token);
}

Schedule::RetStatus LauncherContext::exec_bool(const Schedule::Config& config, ResultCallback&& callback) {
  if VUNLIKELY (!callback || !impl_->task_tracker->acquire()) {
    Schedule::RetStatus status;
    status.set_valid(false);
    return status;
  }

  Schedule::Config eff = config;

  if (eff.priority == MessageLoop::kNoPriority) {
    eff.priority = impl_->priority;
  }

  TrackedCallbackRunner runner(LauncherInFlightToken(impl_->task_tracker), std::move(callback));
  return loop().exec_task(eff, std::move(runner), impl_->cancel_token);
}

bool LauncherContext::drain_coroutines(uint32_t timeout_ms) noexcept { return impl_->coro_tracker->drain(timeout_ms); }

bool LauncherContext::drain_tasks(uint32_t timeout_ms) noexcept { return impl_->task_tracker->drain(timeout_ms); }

void LauncherContext::cancel_timers() noexcept {
  impl_->task_tracker->stop_accepting();
  impl_->coro_tracker->stop_accepting();

  impl_->scheduler.cancel_timers_by_owner(*impl_->task_tracker);

  if (impl_->task_tracker->count() != 0U) {
    loop().release_cancelled_timers();
  }
}

// LauncherModule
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
// LauncherCoroutineModule
LauncherCoroutineModule::~LauncherCoroutineModule() = default;

bool LauncherCoroutineModule::on_start(LauncherContext& ctx) {
  if (!on_coro_start(ctx)) {
    return false;
  }

  started_ = true;

  return ctx.co_spawn(on_run(ctx));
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
  std::string params_raw = "{}";
  std::string remaps_raw = "{}";
  std::string mode_str = "single";
  std::string queue_str = "normal";
  std::string os_policy_str = "default";
  std::string cpus_str;
  uint32_t period_ms = 0U;
  uint32_t stop_timeout_ms = 3000U;
  uint32_t threads = 2U;
  uint32_t prio_raw = MessageLoop::kNormalPriority;
  int os_priority = 0;
  uint32_t tick_ms = 0U;

  argparse::ArgumentParser parser(unit_name, "1.0", argparse::default_arguments::none);
  parser.add_argument("-h", "--help").flag();
  parser.add_argument("--name").store_into(unit_name);
  parser.add_argument("--params").store_into(params_raw);
  parser.add_argument("--remaps").store_into(remaps_raw);
  parser.add_argument("--period-ms").scan<'u', uint32_t>().store_into(period_ms);
  parser.add_argument("--mode").store_into(mode_str);
  parser.add_argument("--threads").scan<'u', uint32_t>().store_into(threads);
  parser.add_argument("--queue").store_into(queue_str);
  parser.add_argument("--priority").scan<'u', uint32_t>().store_into(prio_raw);
  parser.add_argument("--os-policy").store_into(os_policy_str);
  parser.add_argument("--os-priority").scan<'i', int>().store_into(os_priority);
  parser.add_argument("--cpus").store_into(cpus_str);
  parser.add_argument("--pin-workers").flag();
  parser.add_argument("--tick-ms").scan<'u', uint32_t>().store_into(tick_ms);
  parser.add_argument("--stop-timeout-ms").scan<'u', uint32_t>().store_into(stop_timeout_ms);

  try {
    parser.parse_args(argc, argv);
  } catch (const std::exception& ex) {
    VLOG_E("Launcher: ", ex.what());
    return 1;
  }

  if (parser.get<bool>("--help")) {
    VLINK_TERM_OUT << "Usage: " << ((argc > 0 && argv != nullptr && argv[0] != nullptr) ? argv[0] : unit_name.c_str())
                   << "\n  [--name NAME] [--params JSON] [--remaps JSON] [--period-ms MS]"
                      "\n  [--mode single|multi|deterministic] [--threads N]"
                      "\n  [--queue normal|fifo|lockfree|priority] [--priority N]"
                      "\n  [--os-policy default|fifo|rr] [--os-priority N] [--cpus ID,...]"
                      "\n  [--pin-workers] [--tick-ms MS] [--stop-timeout-ms MS]\n"
                   << TerminalStream::flush_manip;
    return 0;
  }

  if VUNLIKELY (unit_name.empty()) {
    VLOG_E("Launcher: --name must not be empty.");
    return 1;
  }

  LauncherScheduler::Config sched_cfg;
  sched_cfg.name = unit_name + "-sched";
  sched_cfg.threads = threads;
  sched_cfg.os_priority = os_priority;
  sched_cfg.pin_workers = parser.get<bool>("--pin-workers");
  sched_cfg.tick_ms = tick_ms;

  if VUNLIKELY (prio_raw == 0U || prio_raw > 65535U || !launcher_parse_scheduler_mode(mode_str, sched_cfg.mode) ||
                !launcher_parse_queue_type(queue_str, sched_cfg.queue) ||
                !launcher_parse_os_policy(os_policy_str, sched_cfg.os_policy) ||
                (parser.is_used("--cpus") && !launcher_parse_cpus(cpus_str, sched_cfg.cpus)) ||
                !launcher_validate_scheduler_config(sched_cfg, nullptr)) {
    VLOG_E("Launcher: Invalid standalone scheduler option.");
    return 1;
  }

  if VUNLIKELY (sched_cfg.mode == LauncherScheduler::Mode::kDeterministic && period_ms > 0U) {
    VLOG_E("Launcher: Deterministic mode requires --period-ms 0. Use --tick-ms for periodic steps.");
    return 1;
  }

  {
    const auto params = nlohmann::ordered_json::parse(params_raw, nullptr, false);

    if VUNLIKELY (!params.is_object() || !launcher_valid_routines(params, sched_cfg)) {
      VLOG_E("Launcher: Invalid --params JSON object or launcher_routines configuration.");
      return 1;
    }
  }

  std::unordered_map<std::string, std::string> remaps;

  {
    const auto parsed_remaps = nlohmann::ordered_json::parse(remaps_raw, nullptr, false);

    if VUNLIKELY (!parsed_remaps.is_object()) {
      VLOG_E("Launcher: --remaps must be a valid JSON object.");
      return 1;
    }

    for (const auto& item : parsed_remaps.items()) {
      if VUNLIKELY (!item.value().is_string()) {
        VLOG_E("Launcher: --remaps values must be strings.");
        return 1;
      }

      remaps.emplace(item.key(), item.value().get<std::string>());
    }
  }

  const auto priority = static_cast<uint16_t>(prio_raw);

  struct StandaloneRun final {
    std::mutex mtx;
    ConditionVariable cv;
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> hb_dirty{false};
    std::atomic<bool> module_ready{false};
    std::optional<std::string> pending_status;
    LauncherScheduler scheduler;
    std::optional<LauncherContext> context;
    std::unique_ptr<LauncherModule> module;

    explicit StandaloneRun(const LauncherScheduler::Config& config) : scheduler(config) {}
  };

  struct NotifyShutdownGuard final {
    ~NotifyShutdownGuard() { launcher_notify_shutdown(); }
  };

  NotifyShutdownGuard notify_guard;

  const uint32_t supervised_wd_ms = LauncherNotify::watchdog_ms();
  const std::string env_notify_gen = Utils::get_env(std::string(launcher::kEnvNotifyGen));
  const bool notify_supervised = !Utils::get_env(std::string(launcher::kEnvNotifyUrl)).empty() &&
                                 !Utils::get_env(std::string(launcher::kEnvNotifyKey)).empty() &&
                                 !env_notify_gen.empty() && Helpers::to_long(env_notify_gen, -1) >= 0;

  auto run = std::make_shared<StandaloneRun>(sched_cfg);
  auto& state = *run;
  auto& scheduler = state.scheduler;
  auto& module = state.module;
  CancellationSource module_cancel;
  LauncherContext::InitData ctx_init;
  ctx_init.name = unit_name;
  ctx_init.params_json = std::move(params_raw);
  ctx_init.remaps = std::move(remaps);
  ctx_init.priority = priority;
  ctx_init.watchdog_ms = supervised_wd_ms;
  ctx_init.cancellation_token = module_cancel.token();
  ctx_init.stop_callback = [&state]() {
    if (!state.stop_requested.exchange(true, std::memory_order_acq_rel)) {
      std::lock_guard lock(state.mtx);
      state.cv.notify_all();
    }
  };
  ctx_init.heartbeat_callback = [notify_supervised, supervised_wd_ms, &state]() {
    if (notify_supervised && supervised_wd_ms > 0U && !state.hb_dirty.exchange(true, std::memory_order_acq_rel)) {
      std::lock_guard lock(state.mtx);
      state.cv.notify_all();
    }
  };

  if (notify_supervised) {
    ctx_init.status_callback = [&state](std::string&& text) {
      {
        std::lock_guard lock(state.mtx);
        state.pending_status.emplace(std::move(text));
      }

      state.cv.notify_all();
    };
  }

  auto& ctx = state.context.emplace(scheduler, std::move(ctx_init));
#ifdef VLINK_ENABLE_COROUTINE
  ctx.impl_->standalone_owner = std::shared_ptr<LauncherInFlightTracker>(run, ctx.impl_->coro_tracker.get());
#endif

  g_standalone_stop_flag.store(false, std::memory_order_release);
  Utils::register_terminate_signal(
      [](int sig) {
        (void)sig;
        g_standalone_stop_flag.store(true, std::memory_order_release);
      },
      false, false);

  struct SignalCleanupGuard final {
    ~SignalCleanupGuard() { Utils::register_terminate_signal(nullptr, false, false); }
  };

  SignalCleanupGuard signal_guard;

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

  if (sched_cfg.mode == LauncherScheduler::Mode::kDeterministic) {
    (void)scheduler.add_task(
        unit_name,
        [&module, &ctx, &state]() {
          if VUNLIKELY (!state.module_ready.load(std::memory_order_acquire) || !ctx.impl_->task_tracker->acquire()) {
            return;
          }

          LauncherInFlightToken guard(ctx.impl_->task_tracker);
          module->on_tick(ctx);
        },
        {}, priority);
  }

  if VUNLIKELY (!scheduler.start()) {
    VLOG_E("Launcher: Failed to start standalone scheduler for '", unit_name, "'.");
    return 1;
  }

  const auto external_stop = [notify_supervised]() {
    return g_standalone_stop_flag.load(std::memory_order_acquire) ||
           (notify_supervised && LauncherNotify::stop_requested());
  };

  bool startup_cancelled = false;

  const auto run_startup_hook = [&scheduler, &module, &ctx, &startup_cancelled, &external_stop, &module_cancel](
                                    auto hook, const char* phase) {
    auto fut = scheduler.loop().invoke_task([&module, &ctx, hook]() {
      return !ctx.cancellation_token().is_cancellation_requested() && ((*module).*hook)(ctx);
    });

    while (fut.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
      if (!startup_cancelled && external_stop()) {
        module_cancel.request_cancel();
        startup_cancelled = true;
      }
    }

    try {
      const bool ok = fut.get();
      startup_cancelled = startup_cancelled || (ok && external_stop());
      return ok && !startup_cancelled;
    } catch (const std::exception& ex) {
      VLOG_E("Launcher: Module '", ctx.name(), "' ", phase, " threw: ", ex.what());
      startup_cancelled = false;
      return false;
    }
  };

  if (!run_startup_hook(&LauncherModule::on_init, "on_init")) {
    module_cancel.request_cancel();
    ctx.cancel_timers();
    const bool coros_drained = ctx.drain_coroutines(stop_timeout_ms);
    const bool tasks_drained = ctx.drain_tasks(stop_timeout_ms);
    scheduler.stop();
    return startup_cancelled && coros_drained && tasks_drained ? 0 : 1;
  }

  auto shutdown_started = [&module, &ctx, &module_cancel, &scheduler, &unit_name, stop_timeout_ms]() {
    module_cancel.request_cancel();
    ctx.cancel_timers();
    const bool coros_drained = ctx.drain_coroutines(stop_timeout_ms);
    const bool tasks_drained = ctx.drain_tasks(stop_timeout_ms);

    bool clean = false;

    if VLIKELY (coros_drained && tasks_drained) {
      auto stop_fut = scheduler.loop().invoke_task([&module, &ctx]() { module->on_stop(ctx); });

      if VUNLIKELY (stop_fut.wait_for(std::chrono::milliseconds(stop_timeout_ms)) != std::future_status::ready) {
        CLOG_W("Launcher: Standalone module '%s' on_stop timed out after %ums.", unit_name.c_str(), stop_timeout_ms);
      } else {
        try {
          stop_fut.get();
          clean = true;
        } catch (const std::exception& ex) {
          VLOG_E("Launcher: Module '", ctx.name(), "' on_stop failed: ", ex.what());
        }
      }
    } else {
      CLOG_E("Launcher: Standalone module '%s' failed to drain in-flight work within %ums; skipping blocking on_stop.",
             unit_name.c_str(), stop_timeout_ms);
    }

    scheduler.stop();
    return clean;
  };

  if (!run_startup_hook(&LauncherModule::on_start, "on_start")) {
    return shutdown_started() && startup_cancelled ? 0 : 1;
  }

  if (state.stop_requested.load(std::memory_order_acquire)) {
    if (notify_supervised && !launcher_notify_startup_stop()) {
      VLOG_W("Launcher: Failed to report startup stop for module '", unit_name, "'.");
    }

    return shutdown_started() ? 0 : 1;
  }

  state.module_ready.store(true, std::memory_order_release);

  if (sched_cfg.mode != LauncherScheduler::Mode::kDeterministic && period_ms > 0U) {
    const auto tick_id = ctx.add_timer(period_ms, [&module, &ctx]() {
      try {
        module->on_tick(ctx);
      } catch (const std::exception& ex) {
        VLOG_E("Launcher: Module '", ctx.name(), "' on_tick threw: ", ex.what());
      }
    });

    if VUNLIKELY (tick_id <= 0) {
      VLOG_E("Launcher: Failed to register periodic timer for '", unit_name, "'.");
      state.module_ready.store(false, std::memory_order_release);
      shutdown_started();
      return 1;
    }
  }

  const auto ready_ms = ElapsedTimer::get_cpu_timestamp();
  uint64_t last_hb_ack_ms = LauncherNotify::ready() ? ready_ms : 0U;
  uint64_t last_hb_sent_ms = 0U;
  bool retry_heartbeat = false;
  const uint32_t hb_min_interval = launcher_heartbeat_interval_ms(supervised_wd_ms);

  while (!state.stop_requested.load(std::memory_order_acquire) && !external_stop()) {
    std::optional<std::string> status_to_send;

    {
      std::unique_lock lock(state.mtx);
      const bool dirty_before = retry_heartbeat || state.hb_dirty.load(std::memory_order_acquire);
      int64_t wait_slice_ms = 50;
      bool throttling_hb = false;

      if (hb_min_interval > 0U && dirty_before) {
        const uint64_t now_wait_ms = ElapsedTimer::get_cpu_timestamp();

        if (last_hb_sent_ms > 0U && now_wait_ms >= last_hb_sent_ms &&
            (now_wait_ms - last_hb_sent_ms) < hb_min_interval) {
          const uint64_t rem_ms = hb_min_interval - (now_wait_ms - last_hb_sent_ms);
          wait_slice_ms = std::clamp<int64_t>(static_cast<int64_t>(rem_ms), 1, 50);
          throttling_hb = true;
        } else {
          wait_slice_ms = 0;
        }
      } else if (state.pending_status) {
        wait_slice_ms = 0;
      }

      if (wait_slice_ms > 0) {
        (void)state.cv.wait_for(lock, std::chrono::milliseconds(wait_slice_ms), [&state, throttling_hb]() {
          return state.stop_requested.load(std::memory_order_acquire) ||
                 g_standalone_stop_flag.load(std::memory_order_acquire) || state.pending_status ||
                 (!throttling_hb && state.hb_dirty.load(std::memory_order_acquire));
        });
      }

      status_to_send.swap(state.pending_status);
    }

    if (hb_min_interval > 0U && (retry_heartbeat || state.hb_dirty.load(std::memory_order_acquire))) {
      const uint64_t now_ms = ElapsedTimer::get_cpu_timestamp();

      if (last_hb_sent_ms == 0U || now_ms < last_hb_sent_ms || (now_ms - last_hb_sent_ms) >= hb_min_interval) {
        const bool fresh = state.hb_dirty.exchange(false, std::memory_order_acq_rel);
        last_hb_sent_ms = now_ms;
        const bool sent = launcher_notify_heartbeat_timed(hb_min_interval);
        retry_heartbeat = fresh && !sent;

        if (sent) {
          last_hb_ack_ms = now_ms;
        }
      }
    }

    if (status_to_send && !launcher_forward_status({}, *status_to_send, supervised_wd_ms, last_hb_ack_ms)) {
      std::lock_guard lock(state.mtx);

      if (!state.pending_status) {
        state.pending_status.swap(status_to_send);
      }
    }
  }

  (void)LauncherNotify::stopping();
  state.module_ready.store(false, std::memory_order_release);
  return shutdown_started() ? 0 : 1;
}

}  // namespace vlink
