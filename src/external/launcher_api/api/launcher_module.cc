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
  std::atomic<uint64_t> last_hb_forward_ms{0};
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
  out.append(suffix_parts.base.data(), suffix_parts.base.size());

  std::vector<std::string_view> seen_keys;
  bool first_param = true;

  auto append_query = [&out, &seen_keys, &first_param](std::string_view query_str) {
    size_t pos = 0U;

    while (pos < query_str.size()) {
      const size_t amp = query_str.find('&', pos);
      const std::string_view item =
          (amp == std::string_view::npos) ? query_str.substr(pos) : query_str.substr(pos, amp - pos);

      if (!item.empty()) {
        const size_t eq = item.find('=');
        const std::string_view key = (eq == std::string_view::npos) ? item : item.substr(0U, eq);

        if (std::find(seen_keys.begin(), seen_keys.end(), key) == seen_keys.end()) {
          seen_keys.push_back(key);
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
    append_query(target_parts.query);
  }

  if (!suffix_parts.query.empty()) {
    append_query(suffix_parts.query);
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
  if (impl_->heartbeat_callback) {
    try {
      impl_->heartbeat_callback();
      return true;
    } catch (const std::exception& ex) {
      VLOG_W("LauncherContext[", impl_->name, "]: heartbeat callback threw: ", ex.what());
      return false;
    }
  }

  if (impl_->watchdog_ms == 0U) {
    return true;
  }

  const uint64_t now_ms = ElapsedTimer::get_cpu_timestamp();
  const uint64_t min_interval = std::clamp<uint32_t>(impl_->watchdog_ms / 4U, 10U, 250U);
  uint64_t prev_ms = impl_->last_hb_forward_ms.load(std::memory_order_acquire);

  if (prev_ms > 0U && now_ms >= prev_ms && (now_ms - prev_ms) < min_interval) {
    return true;
  }

  if (!impl_->last_hb_forward_ms.compare_exchange_strong(prev_ms, now_ms, std::memory_order_acq_rel)) {
    return true;
  }

  return LauncherNotify::heartbeat();
}

bool LauncherContext::set_status(std::string_view text) noexcept {
  if (impl_->status_callback) {
    const std::string clean = launcher_sanitize_status_text(text);

    try {
      impl_->status_callback(clean);
      return true;
    } catch (const std::exception& ex) {
      VLOG_W("LauncherContext[", impl_->name, "]: status callback threw: ", ex.what());
      return false;
    }
  }

  return LauncherNotify::set_status(text);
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

static Co::Task<void> make_noop_delay_task() { co_return; }

Co::Task<void> LauncherContext::delay_ms(uint32_t ms, uint16_t priority) {
  if VUNLIKELY (impl_->scheduler == nullptr) {
    return make_noop_delay_task();
  }

  const uint16_t prio = (priority == MessageLoop::kNoPriority) ? impl_->priority : priority;
  return impl_->scheduler->delay_ms_with_token(ms, prio, impl_->cancel_token);
}

size_t LauncherContext::active_coroutines() const noexcept { return impl_->coro_tracker->count(); }
#endif

Schedule::Status LauncherContext::exec_void(const Schedule::Config& config, Schedule::Callback&& callback) {
  if VUNLIKELY (!callback || impl_->scheduler == nullptr || !impl_->task_tracker->acquire()) {
    return {};
  }

  Schedule::Config eff = config;

  if (eff.priority == MessageLoop::kNoPriority) {
    eff.priority = impl_->priority;
  }

  TrackedExecRunner<Schedule::Callback> runner(LauncherInFlightToken(impl_->task_tracker), impl_->cancel_token,
                                               std::move(callback));
  return loop().exec_task(eff, std::move(runner));
}

Schedule::RetStatus LauncherContext::exec_bool(const Schedule::Config& config, Schedule::RetCallback&& callback) {
  if VUNLIKELY (!callback || impl_->scheduler == nullptr || !impl_->task_tracker->acquire()) {
    return {};
  }

  Schedule::Config eff = config;

  if (eff.priority == MessageLoop::kNoPriority) {
    eff.priority = impl_->priority;
  }

  TrackedExecRunner<Schedule::RetCallback> runner(LauncherInFlightToken(impl_->task_tracker), impl_->cancel_token,
                                                  std::move(callback));
  return loop().exec_task(eff, std::move(runner));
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
  std::string params_raw = "{}";
  std::string remaps_raw = "{}";
  std::string mode_str = "single";
  std::string queue_str = "normal";
  std::string os_policy_str = "default";
  uint32_t period_ms = 0U;
  uint32_t stop_timeout_ms = 3000U;
  uint32_t threads = 2U;
  uint32_t prio_raw = MessageLoop::kNormalPriority;
  int os_priority = 0;
  uint32_t cpu_mask = 0U;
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
  parser.add_argument("--cpu-mask").scan<'u', uint32_t>().store_into(cpu_mask);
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
                   << " [--name NAME] [--params JSON] [--remaps JSON] [--period-ms MS] [--mode "
                      "single|multi|deterministic] [--threads N] [--queue normal|lockfree|priority] [--priority N] "
                      "[--os-policy default|fifo|rr] [--os-priority N] [--cpu-mask MASK] [--tick-ms MS] "
                      "[--stop-timeout-ms MS]\n"
                   << TerminalStream::flush_manip;
    return 0;
  }

  LauncherScheduler::Config sched_cfg;
  sched_cfg.name = unit_name + "-sched";
  sched_cfg.threads = threads;
  sched_cfg.os_priority = os_priority;
  sched_cfg.cpu_mask = cpu_mask;
  sched_cfg.tick_ms = tick_ms;

  if VUNLIKELY (threads == 0U || prio_raw == 0U || prio_raw > 65535U ||
                !launcher_parse_scheduler_mode(mode_str, sched_cfg.mode) ||
                !launcher_parse_queue_type(queue_str, sched_cfg.queue) ||
                !launcher_parse_os_policy(os_policy_str, sched_cfg.os_policy)) {
    VLOG_E("Launcher: Invalid standalone scheduler option.");
    return 1;
  }

  if (sched_cfg.mode == LauncherScheduler::Mode::kDeterministic && sched_cfg.tick_ms == 0U && period_ms > 0U) {
    sched_cfg.tick_ms = period_ms;
  }

  const auto parsed_params = nlohmann::json::parse(params_raw, nullptr, false);

  if VUNLIKELY (!parsed_params.is_object()) {
    VLOG_E("Launcher: --params must be a valid JSON object.");
    return 1;
  }

  std::string params_json = parsed_params.dump();
  const auto parsed_remaps = nlohmann::json::parse(remaps_raw, nullptr, false);

  if VUNLIKELY (!parsed_remaps.is_object()) {
    VLOG_E("Launcher: --remaps must be a valid JSON object.");
    return 1;
  }

  std::unordered_map<std::string, std::string> remaps;

  for (const auto& item : parsed_remaps.items()) {
    if VUNLIKELY (!item.value().is_string()) {
      VLOG_E("Launcher: --remaps values must be strings.");
      return 1;
    }

    remaps[item.key()] = item.value().get<std::string>();
  }

  const auto priority = static_cast<uint16_t>(prio_raw);

  LauncherScheduler scheduler(sched_cfg);
  std::mutex wait_mtx;
  ConditionVariable wait_cv;
  std::atomic<bool> stop_requested{false};
  std::atomic<bool> hb_dirty{false};
  bool status_dirty = false;
  uint64_t status_seq = 0U;
  std::string pending_status;
  CancellationSource module_cancel;

  auto trigger_stop = [&wait_mtx, &wait_cv, &stop_requested]() {
    if (!stop_requested.exchange(true, std::memory_order_acq_rel)) {
      std::lock_guard lock(wait_mtx);
      wait_cv.notify_all();
    }
  };

  const uint32_t supervised_wd_ms = LauncherNotify::watchdog_ms();
  const std::string env_notify_gen = Utils::get_env(std::string(launcher::kEnvNotifyGen));
  const bool notify_supervised = !Utils::get_env(std::string(launcher::kEnvNotifyUrl)).empty() &&
                                 !Utils::get_env(std::string(launcher::kEnvNotifyKey)).empty() &&
                                 !env_notify_gen.empty() && Helpers::to_long(env_notify_gen, -1) >= 0;

  LauncherContext::InitData ctx_init;
  ctx_init.name = unit_name;
  ctx_init.params_json = std::move(params_json);
  ctx_init.remaps = std::move(remaps);
  ctx_init.scheduler = &scheduler;
  ctx_init.priority = priority;
  ctx_init.watchdog_ms = supervised_wd_ms;
  ctx_init.cancellation_token = module_cancel.token();
  ctx_init.stop_callback = trigger_stop;
  ctx_init.heartbeat_callback = [notify_supervised, supervised_wd_ms, &hb_dirty, &wait_mtx, &wait_cv]() {
    if (notify_supervised && supervised_wd_ms > 0U && !hb_dirty.exchange(true, std::memory_order_acq_rel)) {
      std::lock_guard lock(wait_mtx);
      wait_cv.notify_all();
    }
  };
  ctx_init.status_callback = [notify_supervised, &wait_mtx, &wait_cv, &status_dirty, &status_seq,
                              &pending_status](std::string_view text) {
    if (!notify_supervised) {
      return;
    }

    {
      std::lock_guard lock(wait_mtx);
      pending_status.assign(text.data(), text.size());
      status_dirty = true;
      ++status_seq;
    }

    wait_cv.notify_all();
  };
  LauncherContext ctx(std::move(ctx_init));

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

  auto wait_startup_future = [&stop_requested, &module_cancel](std::future<bool>& fut) -> bool {
    if VUNLIKELY (!fut.valid()) {
      return false;
    }

    bool cancel_sent = false;

    while (fut.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
      if (!cancel_sent &&
          (stop_requested.load(std::memory_order_acquire) || g_standalone_stop_flag.load(std::memory_order_acquire))) {
        module_cancel.request_cancel();
        cancel_sent = true;
      }
    }

    if (stop_requested.load(std::memory_order_acquire) || g_standalone_stop_flag.load(std::memory_order_acquire)) {
      module_cancel.request_cancel();
      return false;
    }

    try {
      return fut.get();
    } catch (const std::future_error&) {
      return false;
    }
  };

  auto init_fut = scheduler.loop().invoke_task([&module, &ctx]() -> bool {
    if VUNLIKELY (ctx.cancellation_token().is_cancellation_requested()) {
      return false;
    }

    try {
      return module->on_init(ctx);
    } catch (const std::exception& ex) {
      VLOG_E("Launcher: Module '", ctx.name(), "' on_init threw: ", ex.what());
      return false;
    }
  });

  if (!wait_startup_future(init_fut)) {
    module_cancel.request_cancel();
    (void)ctx.cancel_timers();
    (void)ctx.drain_coroutines(stop_timeout_ms);
    (void)ctx.drain_tasks(stop_timeout_ms);
    scheduler.stop();
    return 1;
  }

  auto start_fut = scheduler.loop().invoke_task([&module, &ctx]() -> bool {
    if VUNLIKELY (ctx.cancellation_token().is_cancellation_requested()) {
      return false;
    }

    try {
      return module->on_start(ctx);
    } catch (const std::exception& ex) {
      VLOG_E("Launcher: Module '", ctx.name(), "' on_start threw: ", ex.what());
      return false;
    }
  });

  auto shutdown_started = [&module, &ctx, &module_cancel, &scheduler, &unit_name, stop_timeout_ms]() {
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
  };

  if (!wait_startup_future(start_fut)) {
    shutdown_started();
    return 1;
  }

  module_ready.store(true, std::memory_order_release);

  if (sched_cfg.mode != LauncherScheduler::Mode::kDeterministic && period_ms > 0U) {
    const auto tick_id = ctx.add_timer(period_ms, [&module, &ctx]() {
      try {
        module->on_tick(ctx);
        (void)ctx.heartbeat();
      } catch (const std::exception& ex) {
        VLOG_E("Launcher: Module '", ctx.name(), "' on_tick threw: ", ex.what());
      }
    });

    if VUNLIKELY (tick_id <= 0) {
      VLOG_E("Launcher: Failed to register periodic timer for '", unit_name, "'.");
      module_ready.store(false, std::memory_order_release);
      shutdown_started();
      return 1;
    }
  }

  (void)LauncherNotify::ready();

  uint64_t last_hb_sent_ms = 0U;
  const uint64_t hb_min_interval =
      (supervised_wd_ms > 0U) ? std::clamp<uint32_t>(supervised_wd_ms / 4U, 10U, 250U) : 0U;

  while (!stop_requested.load(std::memory_order_acquire) && !g_standalone_stop_flag.load(std::memory_order_acquire)) {
    std::string status_to_send;
    uint64_t obs_status_seq = 0U;
    bool send_status = false;

    {
      std::unique_lock lock(wait_mtx);
      const bool dirty_before = hb_dirty.load(std::memory_order_acquire);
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
      } else if (status_dirty) {
        wait_slice_ms = 0;
      }

      if (wait_slice_ms > 0) {
        (void)wait_cv.wait_for(lock, std::chrono::milliseconds(wait_slice_ms),
                               [&stop_requested, &hb_dirty, &status_dirty, throttling_hb]() {
                                 return stop_requested.load(std::memory_order_acquire) ||
                                        g_standalone_stop_flag.load(std::memory_order_acquire) || status_dirty ||
                                        (!throttling_hb && hb_dirty.load(std::memory_order_acquire));
                               });
      }

      if (status_dirty) {
        status_to_send = pending_status;
        obs_status_seq = status_seq;
        send_status = true;
      }
    }

    if (hb_min_interval > 0U && hb_dirty.load(std::memory_order_acquire)) {
      const uint64_t now_ms = ElapsedTimer::get_cpu_timestamp();

      if (last_hb_sent_ms == 0U || now_ms < last_hb_sent_ms || (now_ms - last_hb_sent_ms) >= hb_min_interval) {
        hb_dirty.store(false, std::memory_order_release);
        last_hb_sent_ms = now_ms;
        (void)LauncherNotify::heartbeat();
      }
    }

    if (send_status) {
      uint32_t status_budget_ms = 1000U;

      if (supervised_wd_ms > 0U) {
        const uint64_t now_ms = ElapsedTimer::get_cpu_timestamp();
        const uint64_t since_hb = (last_hb_sent_ms > 0U && now_ms >= last_hb_sent_ms) ? (now_ms - last_hb_sent_ms) : 0U;
        const uint64_t safe_cap = (supervised_wd_ms > 40U) ? (supervised_wd_ms / 2U) : 20U;
        const uint64_t rem_wd = (safe_cap > since_hb) ? (safe_cap - since_hb) : 20U;
        status_budget_ms = static_cast<uint32_t>(std::clamp<uint64_t>(rem_wd, 20U, 1000U));
      }

      if (launcher_notify_set_status_timed(status_to_send, status_budget_ms)) {
        std::lock_guard lock(wait_mtx);

        if (status_seq == obs_status_seq) {
          status_dirty = false;
          pending_status.clear();
        }
      }
    }
  }

  (void)LauncherNotify::stopping();
  module_ready.store(false, std::memory_order_release);
  shutdown_started();
  module.reset();
  return 0;
}

}  // namespace vlink
