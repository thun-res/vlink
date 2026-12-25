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

#include <vlink/external/launcher/scheduler.h>
//
#include <vlink/base/cancellation.h>
#include <vlink/base/condition_variable.h>
#include <vlink/base/deadline_timer.h>
#include <vlink/base/elapsed_timer.h>
#include <vlink/base/graph_task.h>
#include <vlink/base/logger.h>
#include <vlink/base/memory_resource.h>
#include <vlink/base/multi_loop.h>
#include <vlink/base/timer.h>
#include <vlink/base/utils.h>
#include <vlink/base/wheel_timer.h>
//
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(__linux__) || defined(__APPLE__) || defined(__QNX__)
#include <sched.h>
#endif

#include "../launcher_common.h"

namespace vlink {

static bool apply_os_thread_policy(LauncherScheduler::OsPolicy policy, int priority) noexcept {
  if (policy == LauncherScheduler::OsPolicy::kDefault) {
    if (priority != 0) {
      return Utils::set_thread_priority(priority);
    }

    return true;
  }

#if defined(__linux__) || defined(__APPLE__) || defined(__QNX__)
  const int posix_policy = (policy == LauncherScheduler::OsPolicy::kFifo) ? SCHED_FIFO : SCHED_RR;
  const int min_p = sched_get_priority_min(posix_policy);
  const int max_p = sched_get_priority_max(posix_policy);

  if VUNLIKELY (min_p < 0 || max_p < 0) {
    return false;
  }

  const int requested = priority == 0 ? min_p : priority;
  return requested >= min_p && requested <= max_p && Utils::set_thread_priority(requested, posix_policy);
#else
  return false;
#endif
}

struct SchedulerTaskSamples final {
  static constexpr size_t kSampleLimit = 256U;
  static constexpr uint64_t kSampleWindowUs = launcher::kSampleWindowMs * 1000U;

  struct Sample final {
    uint64_t end_us{0U};
    uint64_t duration_us{0U};
  };

  std::mutex mtx;
  uint64_t start_us{0U};
  size_t count{0U};
  size_t next{0U};
  std::array<Sample, kSampleLimit> ring{};

  void record(uint64_t end_us, uint64_t duration_us) {
    std::lock_guard lock(mtx);

    if VUNLIKELY (end_us < start_us) {
      return;
    }

    if (count == kSampleLimit) {
      start_us = ring[next].end_us;
    } else {
      ++count;
    }

    ring[next] = {end_us, duration_us};
    next = (next + 1U) % kSampleLimit;
  }

  void collect(LauncherScheduler::TaskStats& out) {
    std::array<uint64_t, kSampleLimit> durations{};

    {
      std::lock_guard lock(mtx);
      const auto now_us = ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMicro, false);

      for (size_t i = 0U; i < count; ++i) {
        if (now_us - ring[i].end_us < kSampleWindowUs) {
          durations[out.sample_count++] = ring[i].duration_us;
        }
      }

      const auto elapsed_us = std::min(now_us - start_us, kSampleWindowUs);

      if (elapsed_us > 0U) {
        out.rate_hz = out.sample_count * 1.0e6 / elapsed_us;
      }
    }

    if (out.sample_count > 0U) {
      std::sort(durations.begin(), durations.begin() + out.sample_count);
      const auto percentile = [&durations, &out](uint32_t p) {
        return durations[(out.sample_count * p + 99U) / 100U - 1U];
      };
      out.p50_us = percentile(50U);
      out.p95_us = percentile(95U);
      out.p99_us = percentile(99U);
    }
  }
};

struct SchedulerTaskEntry final {
  std::string name;
  LauncherScheduler::TaskCallback callback;
#ifdef VLINK_ENABLE_COROUTINE
  LauncherScheduler::CoTaskFactory co_factory;
#endif
  std::vector<std::string> deps;
  uint16_t priority{MessageLoop::kNormalPriority};
  size_t order{0U};
  std::atomic<bool> enabled{true};
  std::atomic<uint64_t> runs{0U};
  std::atomic<uint64_t> failures{0U};
  std::atomic<uint64_t> last_us{0U};
  std::atomic<uint64_t> max_us{0U};
  std::atomic<uint64_t> sample_until_us{0U};
  std::shared_ptr<SchedulerTaskSamples> samples;

  uint64_t record_run(uint64_t start_us, bool failed) noexcept {
    const auto end_us = ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMicro, false);
    const auto dur_us = end_us >= start_us ? end_us - start_us : 0U;

    if VUNLIKELY (failed) {
      failures.fetch_add(1U, std::memory_order_relaxed);
    } else {
      runs.fetch_add(1U, std::memory_order_relaxed);
    }

    last_us.store(dur_us, std::memory_order_relaxed);
    uint64_t prev = max_us.load(std::memory_order_relaxed);

    while (dur_us > prev && !max_us.compare_exchange_weak(prev, dur_us, std::memory_order_relaxed)) {
    }

    if VUNLIKELY (end_us < sample_until_us.load(std::memory_order_acquire)) {
      samples->record(end_us, dur_us);
    }

    return end_us;
  }

  std::shared_ptr<SchedulerTaskSamples> request_samples(uint64_t now_us) {
    if (!samples) {
      samples = std::make_shared<SchedulerTaskSamples>();
    }

    const auto until = sample_until_us.load(std::memory_order_relaxed);
    bool reset = false;

    if (now_us >= until) {
      std::lock_guard lock(samples->mtx);
      const size_t last = (samples->next + samples->ring.size() - 1U) % samples->ring.size();
      reset = until == 0U || samples->count == 0U ||
              now_us - samples->ring[last].end_us >= SchedulerTaskSamples::kSampleWindowUs;

      if (reset) {
        samples->start_us = now_us;
        samples->count = 0U;
        samples->next = 0U;
      }
    }

    sample_until_us.store(now_us + SchedulerTaskSamples::kSampleWindowUs, std::memory_order_release);
    return reset ? nullptr : samples;
  }
};

static bool is_coroutine_entry(const SchedulerTaskEntry& entry) noexcept {
#ifdef VLINK_ENABLE_COROUTINE
  return static_cast<bool>(entry.co_factory);
#else
  (void)entry;
  return false;
#endif
}

struct TimerSlot final {
  LauncherScheduler::TimerId id{0};
  const LauncherInFlightTracker* owner{nullptr};
  LauncherScheduler::TimerBackend backend{LauncherScheduler::TimerBackend::kEvent};
  LauncherScheduler::TaskCallback callback;
  std::unique_ptr<Timer> event_timer;
  WheelTimer::Key wheel_key{-1};

  std::mutex cb_mtx;
  ConditionVariable cb_cv;
  bool cancelled{false};
  std::thread::id active_tid;

  struct CallbackGuard final {
    TimerSlot& slot;
    bool entered{false};

    explicit CallbackGuard(TimerSlot& s) : slot(s) {
      std::lock_guard lock(slot.cb_mtx);

      if VUNLIKELY (slot.cancelled || slot.active_tid != std::thread::id{}) {
        return;
      }

      slot.active_tid = std::this_thread::get_id();
      entered = true;
    }

    ~CallbackGuard() {
      if VUNLIKELY (!entered) {
        return;
      }

      std::unique_lock lock(slot.cb_mtx);

      if VUNLIKELY (slot.cancelled) {
        lock.unlock();
        slot.callback = nullptr;
        lock.lock();
        slot.cb_cv.notify_one();
      }

      slot.active_tid = std::thread::id{};
    }
  };

  void start_event_timer(bool repeat) const {
    if (repeat) {
      event_timer->start();
    } else {
      event_timer->start_once();
    }
  }

  [[nodiscard]] bool clear_callback_when_idle(uint32_t timeout_ms) {
    LauncherScheduler::TaskCallback dropped_cb;
    std::unique_lock lock(cb_mtx);

    const auto idle = [this]() { return active_tid == std::thread::id{}; };

    if (!idle() && (timeout_ms == 0U || !cb_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), idle))) {
      return false;
    }

    dropped_cb = std::move(callback);
    return true;
  }

  void mark_cancelled() {
    std::lock_guard lock(cb_mtx);
    cancelled = true;
  }

  [[nodiscard]] bool is_cancelled() {
    std::lock_guard lock(cb_mtx);
    return cancelled;
  }

  [[nodiscard]] bool is_idle() {
    std::lock_guard lock(cb_mtx);
    return active_tid == std::thread::id{};
  }

  [[nodiscard]] bool is_active_on_current_thread() {
    std::lock_guard lock(cb_mtx);
    return active_tid == std::this_thread::get_id();
  }
};

#ifdef VLINK_ENABLE_COROUTINE
// LauncherRoutine::Impl
struct LauncherRoutine::Impl final : Co::Continuation {
  LauncherScheduler::RoutineStats stats;
  uint64_t since_us{0U};
  std::thread::id last_thread;
  CancellationSource source;
  CancellationRegistration scheduler_cancel;
  CancellationRegistration module_cancel;
  LauncherInFlightToken module_token;
  Co::Task<void>::Handle initial{nullptr};
  std::mutex mtx;
  State state{State::kReady};
  bool notified{false};
  bool stopping{false};
  bool callback_failed{false};

  Impl(MessageLoop& owner, std::string_view unit, std::string_view name, uint16_t priority, int worker)
      : Co::Continuation(owner) {
    stats.unit = unit;
    stats.name = name;
    stats.priority = priority;
    stats.worker = worker;

    if (!name.empty()) {
      since_us = ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMicro, false);
    }
  }

  [[nodiscard]] State current_state() const {
    if (state == State::kSleeping && ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMicro, false) >= since_us) {
      return State::kReady;
    }

    return state;
  }

  void transition(State next, uint32_t delay_ms = 0U) {
    if (!stats.name.empty()) {
      const auto now = ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMicro, false);

      if (next == State::kRunning) {
        const auto tid = std::this_thread::get_id();

        if (stats.resumes != 0U && last_thread != tid) {
          ++stats.migrations;
        }

        last_thread = tid;
        ++stats.resumes;
        stats.last_wait_us = now > since_us ? now - since_us : 0U;
        stats.max_wait_us = std::max(stats.max_wait_us, stats.last_wait_us);
      } else if (state == State::kRunning) {
        stats.last_run_us = now - since_us;
        stats.max_run_us = std::max(stats.max_run_us, stats.last_run_us);
      }

      since_us = now + delay_ms * 1000ULL;
    } else if (next == State::kSleeping) {
      since_us = ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMicro, false) + delay_ms * 1000ULL;
    }

    state = next;
  }

  static Co::Task<void> run(LauncherRoutine routine, Callback callback) {
    auto& self = *routine.impl_;

    {
      std::lock_guard lock(self.mtx);

      if VUNLIKELY (self.stopping) {
        co_return;
      }

      self.transition(State::kRunning);
    }

    const Context context(routine.impl_);

    try {
      co_await callback(context);
    } catch (const std::exception& ex) {
      self.callback_failed = true;
      VLOG_E("LauncherRoutine: Callback threw: ", ex.what());
    }
  }

  static bool signal(const std::shared_ptr<Impl>& self, bool cancel) {
    if VUNLIKELY (!self) {
      return false;
    }

    LauncherInFlightToken cancelling;
    Co::Task<void>::Handle initial{nullptr};
    bool wake = false;

    {
      std::lock_guard lock(self->mtx);

      if VUNLIKELY (self->stopping || self->state == State::kCompleted || self->state == State::kFailed) {
        return false;
      }

      if (cancel) {
        self->stopping = true;
        cancelling = std::move(self->module_token);
        initial = std::exchange(self->initial, {});
      }

      self->notified = true;
      wake = self->state == State::kWaiting;

      if (wake || (cancel && self->current_state() == State::kSleeping)) {
        self->transition(State::kReady);
      }
    }

    if (cancel) {
      self->source.request_cancel();

      if (initial) {
        initial.resume();
      }

      std::lock_guard lock(self->mtx);

      if (self->state != State::kCancelled) {
        self->module_token = std::move(cancelling);
      }
    }

    if (wake) {
      Co::Continuation::dispatch(self, self->stats.priority, self->stats.worker, true);
    }

    return true;
  }

  struct Start final {
    std::shared_ptr<Impl> state;

    explicit Start(const std::shared_ptr<Impl>& routine) noexcept : state(routine) {}

    Start(Start&&) noexcept = default;

    ~Start() {
      if VUNLIKELY (state) {
        signal(state, true);
      }
    }

    void operator()() {
      if VUNLIKELY (!state->target.current()) {
        return;
      }

      const auto self = std::move(state);
      Co::Task<void>::Handle task{nullptr};

      {
        std::lock_guard lock(self->mtx);
        task = std::exchange(self->initial, {});
      }

      if VLIKELY (task) {
        task.resume();
      }
    }
  };
};

// LauncherRoutine::Awaiter
void LauncherRoutine::Awaiter::await_suspend(std::coroutine_handle<> handle) {
  {
    std::lock_guard lock(impl_->mtx);

    if (!delay_) {
      impl_->handle.store(handle, std::memory_order_release);
    }

    if (state_ == State::kWaiting && !impl_->notified && !impl_->stopping) {
      impl_->transition(State::kWaiting);
      return;
    }

    const bool sleeping = delay_ && !impl_->stopping;
    impl_->transition(sleeping ? State::kSleeping : State::kReady, sleeping ? delay_ms_ : 0U);
  }

  if (delay_) {
    delay_->await_suspend(handle);
  } else {
    Co::Continuation::dispatch(impl_, impl_->stats.priority, impl_->stats.worker, true);
  }
}

bool LauncherRoutine::Awaiter::await_resume() const {
  if (delay_) {
    delay_->await_resume();
  } else if VUNLIKELY (impl_->failed) {
    throw Exception::OperationCancelled{};
  }

  std::lock_guard lock(impl_->mtx);

  if (state_ == State::kWaiting) {
    impl_->notified = false;
  }

  impl_->transition(State::kRunning);
  return !impl_->stopping;
}

LauncherRoutine::Awaiter::Awaiter(const std::shared_ptr<Impl>& impl, State state, uint32_t ms)
    : impl_(impl), state_(state), delay_ms_(ms) {
  if (ms != 0U) {
    delay_.emplace(impl->target, impl->stats.priority, ms, impl->source.token(), impl->stats.worker);
  }
}

// LauncherRoutine::Context
LauncherRoutine::Awaiter LauncherRoutine::Context::wait() const { return Awaiter(impl_, State::kWaiting); }

LauncherRoutine::Awaiter LauncherRoutine::Context::yield() const { return Awaiter(impl_, State::kReady); }

LauncherRoutine::Awaiter LauncherRoutine::Context::delay_ms(uint32_t ms) const {
  return Awaiter(impl_, State::kSleeping, ms);
}

CancellationToken LauncherRoutine::Context::cancellation_token() const noexcept { return impl_->source.token(); }

LauncherRoutine::Context::Context(const std::shared_ptr<Impl>& impl) noexcept : impl_(impl) {}

// LauncherRoutine
LauncherRoutine::State LauncherRoutine::state() const noexcept {
  if VUNLIKELY (!impl_) {
    return State::kInvalid;
  }

  std::lock_guard lock(impl_->mtx);
  return impl_->current_state();
}

uint16_t LauncherRoutine::priority() const noexcept { return impl_ ? impl_->stats.priority : 0U; }

int LauncherRoutine::worker() const noexcept { return impl_ ? impl_->stats.worker : -1; }

CancellationToken LauncherRoutine::cancellation_token() const noexcept {
  return impl_ ? impl_->source.token() : CancellationToken{};
}

bool LauncherRoutine::cancel() const {
  auto self = impl_;
  return Impl::signal(self, true);
}

bool LauncherRoutine::notify() const { return Impl::signal(impl_, false); }

struct CoroTaskHolder final {
  LauncherInFlightToken owner;
  LauncherInFlightToken token;
  Co::Task<void> inner;
  LauncherScheduler::CoDoneCallback on_done;

  CoroTaskHolder(Co::Task<void>&& task, const std::shared_ptr<LauncherInFlightTracker>& tracker)
      : owner(tracker), inner(std::move(task)) {}

  struct Pending final {
    CoroutineTarget target;
    Co::Task<void>::Handle handle{nullptr};

    Pending(const CoroutineTarget& loop, Co::Task<void>::Handle task) noexcept : target(loop), handle(task) {}

    Pending(Pending&& other) noexcept : target(std::move(other.target)), handle(std::exchange(other.handle, {})) {}

    ~Pending() {
      if VUNLIKELY (handle) {
        std::exchange(handle.promise().continuation, {}).resume();
      }
    }

    void operator()() {
      if VLIKELY (target.current()) {
        const auto task = std::exchange(handle, {});

        if VUNLIKELY (task.done()) {
          task.promise().continuation.resume();
        } else {
          task.resume();
        }
      }
    }
  };

  static Co::DetachedTask finish(CoroTaskHolder holder) {
    auto& promise = holder.inner.native_handle().promise();
    const bool dropped = !promise.continuation;
    auto exception = std::move(promise.exception);
    holder.inner = {};

    if (holder.on_done) {
      if VUNLIKELY (dropped) {
        exception =
            std::make_exception_ptr(std::runtime_error("LauncherScheduler: Coroutine dropped before completion."));
      }

      // Some libc++ versions copy exception_ptr on move. Release our reference before module drain.
      holder.on_done(std::exchange(exception, nullptr));
    } else if VUNLIKELY (exception) {
      std::rethrow_exception(exception);
    }

    co_return;
  }

  [[nodiscard]] Co::Task<void>::Handle prepare() && {
    const auto task = inner.native_handle();
    task.promise().continuation = finish(std::move(*this)).release();
    return task;
  }
};
#endif

struct StepSyncState final {
  std::string scheduler_name;
  CancellationToken cancellation;
  std::mutex mtx;
  ConditionVariable cv;
  std::atomic<size_t> pending{0U};
  bool finished{true};
  bool succeeded{true};
#ifdef VLINK_ENABLE_COROUTINE
  std::shared_ptr<Co::Continuation> continuation;
#endif

  void begin() {
    std::lock_guard lock(mtx);
    finished = false;
    succeeded = false;
    pending.store(1U, std::memory_order_release);
  }

  [[nodiscard]] bool enter_task() noexcept {
    size_t count = pending.load(std::memory_order_acquire);

    while (count != 0U) {
      if VLIKELY (pending.compare_exchange_weak(count, count + 1U, std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
        return true;
      }
    }

    return false;
  }

  void release(bool sink_completed = false) {
    if (pending.fetch_sub(1U, std::memory_order_acq_rel) != 1U) {
      return;
    }

    std::unique_lock lock(mtx);
    succeeded = sink_completed;
    finished = true;

#ifdef VLINK_ENABLE_COROUTINE
    if (continuation) {
      auto ready = std::move(continuation);
      lock.unlock();
      Co::Continuation::dispatch(std::move(ready));
      return;
    }
#endif

    cv.notify_one();
  }
};

#ifdef VLINK_ENABLE_COROUTINE
struct StepAwaiter final : std::suspend_always {
  StepAwaiter(StepSyncState& state, MessageLoop& loop)
      : sync(state), continuation(MemoryResource::make_shared<Co::Continuation>(loop)) {}

  ~StepAwaiter() { continuation->handle.store(nullptr, std::memory_order_release); }

  bool await_suspend(std::coroutine_handle<> handle) const {
    std::lock_guard lock(sync.mtx);

    if (sync.finished) {
      return false;
    }

    continuation->handle.store(handle, std::memory_order_release);
    sync.continuation = continuation;
    return true;
  }

  bool await_resume() const noexcept { return !continuation->failed && sync.succeeded; }

  StepSyncState& sync;
  std::shared_ptr<Co::Continuation> continuation;
};
#endif

// LauncherScheduler::Impl
struct LauncherScheduler::Impl final : std::enable_shared_from_this<LauncherScheduler::Impl> {
  enum class RunState : uint8_t {
    kStopped = 0,
    kStarting = 1,
    kRunning = 2,
    kStopping = 3,
  };

  struct SyncGraph final {
    GraphTaskPtr root;
    GraphTaskPtr sink;
    std::vector<GraphTaskPtr> nodes;
    std::shared_ptr<StepSyncState> sync_state;
  };

  Config config;

  mutable std::mutex state_mtx;
  ConditionVariable state_cv;
  std::atomic<RunState> run_state{RunState::kStopped};
  std::atomic<uint64_t> run_epoch{0U};
  bool step_in_progress{false};
  bool self_stop_requested{false};
  std::thread::id transition_thread;
  uint64_t step_start_us{0U};
  uint64_t last_step_us{0U};
  uint64_t max_step_us{0U};
  uint64_t overruns{0U};

  CancellationSource cancel_source;
  std::atomic<bool> cancelled{false};
  std::atomic<bool> policy_ok{false};
  std::atomic<bool> affinity_ok{false};
  std::atomic<bool> auto_tick_armed{true};
  alignas(64) std::atomic<uint64_t> steps{0U};
  std::atomic<int64_t> next_timer_id{1};

  std::shared_ptr<LauncherInFlightTracker> coro_tracker{std::make_shared<LauncherInFlightTracker>()};

#ifdef VLINK_ENABLE_COROUTINE
  using RoutinePtr = std::shared_ptr<LauncherRoutine::Impl>;

  struct RoutineLess final {
    bool operator()(const RoutinePtr& lhs, const RoutinePtr& rhs) const noexcept {
      return std::tie(lhs->stats.unit, lhs->stats.name) < std::tie(rhs->stats.unit, rhs->stats.name);
    }
  };

  std::mutex routine_mtx;
  std::set<RoutinePtr, RoutineLess> routines;
#endif

  mutable std::mutex graph_mtx;
  std::vector<std::shared_ptr<SchedulerTaskEntry>> tasks;
  std::vector<size_t> cached_topo;
  size_t next_task_order{0U};
  bool graph_has_coro{false};
  bool graph_has_parallel_tasks{false};
  std::shared_ptr<SyncGraph> cached_sync_graph;

  struct RetiredTimer final {
    std::unique_ptr<Timer> timer;
    std::shared_ptr<TimerSlot> slot;
  };

  std::mutex timer_mtx;
  bool accepting_timers{false};
  std::unordered_map<TimerId, std::shared_ptr<TimerSlot>> timers;
  std::vector<RetiredTimer> retired_timers;
  std::atomic<bool> reap_scheduled{false};

  std::unique_ptr<Timer> auto_tick_timer;
  std::unique_ptr<WheelTimer> wheel_timer;
  std::unique_ptr<MessageLoop> loop;

  explicit Impl(const Config& cfg)
      : config(cfg),
        policy_ok(config.os_policy == OsPolicy::kDefault && config.os_priority == 0),
        affinity_ok(config.cpus.empty()) {
    if (config.name.empty()) {
      config.name = "launcher-sched";
    }

    if (config.mode == Mode::kMulti) {
      ThreadPool::WorkerInit worker_init;

      if (config.os_policy != OsPolicy::kDefault || config.os_priority != 0 || !config.cpus.empty()) {
        worker_init = [this](size_t index) noexcept { apply_thread_config(index); };
      }

      loop = std::make_unique<MultiLoop>(config.threads, config.queue, std::move(worker_init));
    } else {
      loop = std::make_unique<MessageLoop>(config.queue);
    }

    loop->set_name(config.name);
    loop->set_strategy(config.strategy);
  }

  ~Impl() {
    auto_tick_timer.reset();
    wheel_timer.reset();
    timers.clear();
    retired_timers.clear();
    cached_sync_graph.reset();
    loop.reset();
  }

  void apply_thread_config(std::optional<size_t> worker = std::nullopt) noexcept {
    const auto& cpus = config.cpus;

    if (config.pin_workers && worker) {
      if (*worker >= cpus.size() || !Utils::set_thread_affinity(&cpus[*worker], 1U)) {
        affinity_ok.store(false, std::memory_order_release);
      }
    } else if (!cpus.empty() && !Utils::set_thread_affinity(cpus.data(), cpus.size())) {
      affinity_ok.store(false, std::memory_order_release);
    }

    if (!apply_os_thread_policy(config.os_policy, config.os_priority)) {
      policy_ok.store(false, std::memory_order_release);
    }
  }

  [[nodiscard]] uint16_t normalize_priority(uint16_t priority) const noexcept {
    if (config.queue == MessageLoop::kPriorityType && priority == MessageLoop::kNoPriority) {
      return MessageLoop::kNormalPriority;
    }

    return priority;
  }

  [[nodiscard]] bool post_to_loop(TaskCallback&& cb, uint16_t priority) const {
    if (config.queue == MessageLoop::kPriorityType) {
      return loop->post_task_with_priority(std::move(cb), normalize_priority(priority));
    }

    return loop->post_task(std::move(cb));
  }

  [[nodiscard]] TaskHandle post_to_loop_handle(TaskCallback&& cb, uint16_t priority, const PostTaskOptions& eff) const {
    if (config.queue == MessageLoop::kPriorityType) {
      return loop->post_task_with_priority_handle(std::move(cb), normalize_priority(priority), eff);
    }

    return loop->post_task_handle(std::move(cb), eff);
  }

  [[nodiscard]] std::vector<LauncherDagNode> build_dag_nodes_locked() const {
    std::vector<LauncherDagNode> nodes;
    nodes.reserve(tasks.size());

    for (const auto& entry : tasks) {
      LauncherDagNode node;
      node.name = entry->name;
      node.priority = entry->priority;
      node.order = entry->order;
      node.deps = entry->deps;
      nodes.push_back(std::move(node));
    }

    return nodes;
  }

  void cancel_timer_locked(TimerSlot& slot) const {
    slot.mark_cancelled();

    if (slot.backend == TimerBackend::kWheel && slot.wheel_key >= 0) {
      (void)wheel_timer->remove(slot.wheel_key);
    }
  }

  void reap_retired_timers(bool force_all = false) {
    std::vector<RetiredTimer> to_destroy;

    {
      std::lock_guard lock(timer_mtx);

      if (retired_timers.empty()) {
        return;
      }

      if (force_all) {
        to_destroy.swap(retired_timers);
      } else {
        std::vector<RetiredTimer> remaining;
        remaining.reserve(retired_timers.size());

        for (auto& entry : retired_timers) {
          if (!entry.slot || entry.slot->is_idle()) {
            to_destroy.push_back(std::move(entry));
          } else {
            remaining.push_back(std::move(entry));
          }
        }

        retired_timers.swap(remaining);
      }
    }

    to_destroy.clear();
  }

  void schedule_retired_reap() {
    if (!loop || run_state.load(std::memory_order_acquire) != RunState::kRunning) {
      return;
    }

    if (reap_scheduled.exchange(true, std::memory_order_acq_rel)) {
      return;
    }

    std::weak_ptr<Impl> weak_self = weak_from_this();

    if (!post_to_loop(
            [weak_self]() {
              auto self = weak_self.lock();

              if (!self) {
                return;
              }

              self->reap_scheduled.store(false, std::memory_order_release);
              self->reap_retired_timers(false);
            },
            MessageLoop::kLowestPriority)) {
      reap_scheduled.store(false, std::memory_order_release);
    }
  }

  bool dispose_timer_slot(std::shared_ptr<TimerSlot> slot, uint32_t wait_ms) {
    const bool self_cancel = slot->is_active_on_current_thread();

    if (slot->backend == TimerBackend::kWheel) {
      return self_cancel || slot->clear_callback_when_idle(wait_ms);
    }

    std::unique_ptr<Timer> ev_timer = std::move(slot->event_timer);
    ev_timer->stop();
    (void)ev_timer->detach();

    const bool cleared = self_cancel || slot->clear_callback_when_idle(wait_ms);

    if VUNLIKELY (!cleared) {
      CLOG_W("LauncherScheduler[%s]: Event timer %jd callback exceeded %ums cancel wait; deferring cleanup.",
             config.name.c_str(), static_cast<intmax_t>(slot->id), wait_ms);
    }

    if (!cleared || self_cancel || loop->is_in_same_thread()) {
      {
        std::lock_guard lock(timer_mtx);
        retired_timers.push_back(RetiredTimer{std::move(ev_timer), std::move(slot)});
      }

      if (cleared) {
        schedule_retired_reap();
      }
    }

    return cleared;
  }

  void stop_all_timers() {
    std::vector<std::shared_ptr<TimerSlot>> drained;
    std::unique_ptr<WheelTimer> wt;

    {
      std::lock_guard lock(timer_mtx);
      accepting_timers = false;
      drained.reserve(timers.size());

      for (auto& kv : timers) {
        kv.second->mark_cancelled();
        drained.push_back(std::move(kv.second));
      }

      timers.clear();
      wt = std::move(wheel_timer);
    }

    if (wt) {
      wt->stop();
    }

    for (auto& slot : drained) {
      (void)dispose_timer_slot(std::move(slot), kLauncherTimerDrainMs);
    }
  }

  void stop_auto_tick_timer() {
    std::unique_ptr<Timer> timer;

    {
      std::lock_guard lock(timer_mtx);
      timer = std::move(auto_tick_timer);
    }

    if (timer) {
      timer->stop();
    }
  }

  std::unique_ptr<Timer> make_auto_tick_timer() {
    if (config.mode != Mode::kDeterministic || config.tick_ms == 0U) {
      return nullptr;
    }

    std::weak_ptr<Impl> weak_self = weak_from_this();
    return std::make_unique<Timer>(loop.get(), config.tick_ms, Timer::kInfinite, [weak_self]() {
      auto self = weak_self.lock();

      if VUNLIKELY (!self || !self->auto_tick_armed.load(std::memory_order_acquire)) {
        return;
      }

      if VUNLIKELY (self->cancelled.load(std::memory_order_acquire)) {
        return;
      }

      self->run_step_on_loop_thread();
    });
  }

  static void invoke_sync_entry(const std::shared_ptr<SchedulerTaskEntry>& entry, std::string_view sched_name,
                                uint64_t* cursor_us = nullptr) noexcept {
    if VUNLIKELY (!entry->enabled.load(std::memory_order_acquire)) {
      return;
    }

    const auto start_us = (cursor_us != nullptr && *cursor_us != 0U)
                              ? *cursor_us
                              : ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMicro, false);
    bool failed = false;

    try {
      if VLIKELY (entry->callback) {
        entry->callback();
      }
    } catch (const std::exception& ex) {
      failed = true;
      VLOG_E("LauncherScheduler[", sched_name, "]: DAG task '", entry->name, "' threw exception: ", ex.what());
    }

    const uint64_t end_us = entry->record_run(start_us, failed);

    if (cursor_us != nullptr) {
      *cursor_us = end_us;
    }
  }

  bool begin_step_guard(uint64_t* out_epoch = nullptr, std::shared_ptr<SyncGraph>* out_graph = nullptr,
                        uint64_t* out_start_us = nullptr) {
    std::lock_guard lock(state_mtx);

    if VUNLIKELY (run_state.load(std::memory_order_acquire) != RunState::kRunning || step_in_progress) {
      return false;
    }

    if (config.mode == Mode::kMulti && !graph_has_coro && !tasks.empty()) {
      std::lock_guard glock(graph_mtx);
      bool succeeded = false;

      {
        auto& sync = *cached_sync_graph->sync_state;
        std::lock_guard sync_lock(sync.mtx);

        if VUNLIKELY (!sync.finished) {
          return false;
        }

        succeeded = sync.succeeded;
      }

      if VUNLIKELY (!succeeded) {
        cached_sync_graph = build_sync_graph_locked();
      }

      if (out_graph != nullptr) {
        *out_graph = cached_sync_graph;
      }
    }

    step_in_progress = true;
    step_start_us = ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMicro, false);

    if (out_epoch != nullptr) {
      *out_epoch = run_epoch.load(std::memory_order_acquire);
    }

    if (out_start_us != nullptr) {
      *out_start_us = step_start_us;
    }

    return true;
  }

  void end_step_guard(bool count_step, uint64_t end_us = 0U) {
    std::lock_guard lock(state_mtx);

    if VLIKELY (count_step) {
      const uint64_t finish_us = (end_us != 0U) ? end_us : ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMicro, false);
      last_step_us = finish_us >= step_start_us ? finish_us - step_start_us : 0U;
      max_step_us = std::max(max_step_us, last_step_us);

      if VUNLIKELY (config.mode == Mode::kDeterministic && config.tick_ms > 0U &&
                    last_step_us > static_cast<uint64_t>(config.tick_ms) * 1000U) {
        ++overruns;
      }

      steps.fetch_add(1U, std::memory_order_relaxed);
    }

    step_in_progress = false;

    if VUNLIKELY (run_state.load(std::memory_order_acquire) != RunState::kRunning) {
      state_cv.notify_all();
    }
  }

  uint64_t execute_sync_range(size_t begin_pos, size_t end_pos, uint64_t initial_us = 0U) {
    uint64_t cursor_us = initial_us;

    for (size_t pos = begin_pos; pos < end_pos; ++pos) {
      if VUNLIKELY (cancelled.load(std::memory_order_acquire)) {
        return cursor_us;
      }

      invoke_sync_entry(tasks[cached_topo[pos]], config.name, &cursor_us);
    }

    return cursor_us;
  }

  std::shared_ptr<SyncGraph> build_sync_graph_locked() {
    auto graph = std::make_shared<SyncGraph>();
    graph->sync_state = std::make_shared<StepSyncState>();
    const auto& sync_state = graph->sync_state;
    auto on_complete = [sync_state](const std::string&, GraphTask::Status status) {
      if (status == GraphTask::kStatusDone || status == GraphTask::kStatusInActive) {
        sync_state->release(status == GraphTask::kStatusDone);
      }
    };

    if (!graph_has_parallel_tasks && config.queue != MessageLoop::kPriorityType) {
      graph->root = GraphTask::create("step-chain", [weak_self = weak_from_this()]() {
        auto self = weak_self.lock();

        if (self) {
          self->execute_sync_range(0U, self->cached_topo.size());
        }
      });
      (void)graph->root->register_status_callback(std::move(on_complete));
      return graph;
    }

    graph->root = GraphTask::create("step-root", []() {});
    graph->root->set_max_recursion_depth(static_cast<uint32_t>(tasks.size() + 2U));
    graph->sink = GraphTask::create("step-sink", []() {});
    graph->sink->set_policy(GraphTask::kPolicyWaitAll);
    (void)graph->sink->register_status_callback(std::move(on_complete));

    if (config.queue == MessageLoop::kPriorityType) {
      graph->root->set_priority(normalize_priority(MessageLoop::kHighestPriority));
      graph->sink->set_priority(normalize_priority(MessageLoop::kHighestPriority));
    }

    sync_state->scheduler_name = config.name;
    sync_state->cancellation = cancel_source.token();

    std::unordered_map<std::string_view, GraphTaskPtr> node_map;
    node_map.reserve(tasks.size());
    graph->nodes.reserve(tasks.size());
    std::unordered_set<std::string_view> has_outgoing;
    has_outgoing.reserve(tasks.size());

    for (const size_t idx : cached_topo) {
      const auto& entry = tasks[idx];
      auto gnode = GraphTask::create(entry->name, [entry, sync_state]() {
        if VLIKELY (!sync_state->cancellation.is_cancellation_requested() && sync_state->enter_task()) {
          invoke_sync_entry(entry, sync_state->scheduler_name);
          sync_state->release();
        }
      });
      gnode->set_policy(GraphTask::kPolicyWaitAll);

      if (config.queue == MessageLoop::kPriorityType) {
        gnode->set_priority(normalize_priority(entry->priority));
      }

      graph->nodes.push_back(gnode);
      node_map.emplace(entry->name, std::move(gnode));
    }

    for (const size_t idx : cached_topo) {
      const auto& entry = tasks[idx];
      auto& cur = node_map[entry->name];

      if (entry->deps.empty()) {
        graph->root->precede(cur);
      } else {
        for (const auto& dep : entry->deps) {
          auto dit = node_map.find(dep);

          if (dit != node_map.end()) {
            dit->second->precede(cur);
            has_outgoing.insert(dep);
          }
        }
      }
    }

    for (const size_t idx : cached_topo) {
      const auto& entry = tasks[idx];

      if (has_outgoing.find(entry->name) == has_outgoing.end()) {
        node_map[entry->name]->precede(graph->sink);
      }
    }

    return graph;
  }

#ifdef VLINK_ENABLE_COROUTINE
  static Co::Task<bool> co_execute_sequential_step(std::weak_ptr<Impl> weak_impl, uint64_t expected_epoch) {
    bool ok = true;

    for (size_t pos = 0U;; ++pos) {
      auto self = weak_impl.lock();

      if VUNLIKELY (!self || self->cancelled.load(std::memory_order_acquire) ||
                    self->run_epoch.load(std::memory_order_acquire) != expected_epoch) {
        ok = false;
        break;
      }

      if (pos >= self->cached_topo.size()) {
        break;
      }

      const auto entry = self->tasks[self->cached_topo[pos]];

      if VUNLIKELY (!entry->enabled.load(std::memory_order_acquire)) {
        continue;
      }

      if (is_coroutine_entry(*entry)) {
        const auto start_us = ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMicro, false);
        bool failed = false;

        try {
          Co::Task<void> task = entry->co_factory();

          if VLIKELY (task.valid()) {
            co_await std::move(task);
          }
        } catch (const std::exception& ex) {
          failed = true;
          VLOG_E("LauncherScheduler[", self->config.name, "]: Coroutine DAG task '", entry->name,
                 "' threw: ", ex.what());
        }

        entry->record_run(start_us, failed);

        if VUNLIKELY (self->cancelled.load(std::memory_order_acquire) ||
                      self->run_epoch.load(std::memory_order_acquire) != expected_epoch) {
          ok = false;
          break;
        }

        if (self->loop && !self->loop->is_in_same_thread()) {
          try {
            // NOLINTNEXTLINE(readability-static-accessed-through-instance)
            co_await Co::schedule(*self->loop, MessageLoop::kHighestPriority);
          } catch (const std::exception&) {
            ok = false;
            break;
          }
        }
      } else {
        invoke_sync_entry(entry, self->config.name);
      }
    }

    co_return ok;
  }

  static Co::Task<bool> co_step_impl(std::shared_ptr<Impl> self) {
    uint64_t step_epoch = 0U;
    std::shared_ptr<SyncGraph> graph;

    if VUNLIKELY (!self || !self->begin_step_guard(&step_epoch, &graph)) {
      co_return false;
    }

    struct StepRelease final {
      Impl& impl;
      bool ok{false};

      ~StepRelease() { impl.end_step_guard(ok); }
    } release{*self};

    if VUNLIKELY (self->tasks.empty()) {
      release.ok = true;
      co_return true;
    }

    if (graph) {
      auto& sync_state = *graph->sync_state;
      sync_state.begin();
      graph->root->execute(self->loop.get());

      const bool graph_ok = co_await StepAwaiter(sync_state, *self->loop);
      release.ok = graph_ok && !self->cancelled.load(std::memory_order_acquire) &&
                   self->run_epoch.load(std::memory_order_acquire) == step_epoch;
      co_return release.ok;
    }

    LauncherInFlightToken cross_tok;

    if (!self->loop->is_in_same_thread()) {
      if VUNLIKELY (!self->coro_tracker->acquire()) {
        release.ok = false;
        co_return false;
      }

      cross_tok = LauncherInFlightToken(self->coro_tracker);

      try {
        // NOLINTNEXTLINE(readability-static-accessed-through-instance)
        co_await Co::schedule(*self->loop, MessageLoop::kHighestPriority);
      } catch (const std::exception&) {
        release.ok = false;
        co_return false;
      }
    }

    const bool ok = co_await co_execute_sequential_step(self, step_epoch);
    release.ok = ok;
    co_return ok;
  }
#endif

  bool register_task_entry(std::shared_ptr<SchedulerTaskEntry> entry, uint16_t priority) {
    auto& deps = entry->deps;

    if (deps.size() > 1U) {
      std::sort(deps.begin(), deps.end());
      deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
    }

    std::unique_lock slock(state_mtx);
    wait_self_stop_locked(slock);

    if VUNLIKELY (run_state.load(std::memory_order_acquire) != RunState::kStopped || step_in_progress) {
      return false;
    }

    std::lock_guard glock(graph_mtx);

    for (const auto& existing : tasks) {
      if (existing->name == entry->name) {
        return false;
      }
    }

    entry->priority = normalize_priority(priority);
    entry->order = next_task_order++;
    tasks.push_back(std::move(entry));
    return true;
  }

  void run_step_on_loop_thread() {
    uint64_t step_epoch = 0U;
    uint64_t start_us = 0U;

    if VUNLIKELY (!begin_step_guard(&step_epoch, nullptr, &start_us)) {
      return;
    }

    if VUNLIKELY (tasks.empty()) {
      end_step_guard(true);
      return;
    }

#ifdef VLINK_ENABLE_COROUTINE
    if (graph_has_coro) {
      struct AutoStepRelease final {
        std::weak_ptr<Impl> weak_impl;
        uint64_t epoch{0U};
        bool ok{false};

        AutoStepRelease(std::weak_ptr<Impl> w, uint64_t ep) noexcept : weak_impl(std::move(w)), epoch(ep) {}
        AutoStepRelease(const AutoStepRelease&) = delete;
        AutoStepRelease& operator=(const AutoStepRelease&) = delete;

        AutoStepRelease(AutoStepRelease&&) noexcept = default;

        AutoStepRelease& operator=(AutoStepRelease&&) = delete;

        ~AutoStepRelease() {
          auto self = weak_impl.lock();

          if (self) {
            self->end_step_guard(ok);
          }
        }
      };

      auto step_coro = [](AutoStepRelease guard) -> Co::Task<void> {
        guard.ok = co_await co_execute_sequential_step(guard.weak_impl, guard.epoch);
      };

      (void)spawn_tracked_coro(step_coro(AutoStepRelease(weak_from_this(), step_epoch)), {},
                               MessageLoop::kHighestPriority);
      return;
    }
#endif

    const uint64_t end_us = execute_sync_range(0U, cached_topo.size(), start_us);
    end_step_guard(!cancelled.load(std::memory_order_acquire), end_us);
  }

#ifdef VLINK_ENABLE_COROUTINE
  bool register_routine(const RoutinePtr& routine) {
    std::lock_guard lock(routine_mtx);
    return routines.insert(routine).second;
  }

  void unregister_routine(const RoutinePtr& routine) {
    std::lock_guard lock(routine_mtx);
    const auto it = routines.find(routine);

    if (it != routines.end() && *it == routine) {
      routines.erase(it);
    }
  }

  bool spawn_tracked_coro(Co::Task<void> task, LauncherScheduler::CoDoneCallback&& on_done, uint16_t priority,
                          const std::shared_ptr<LauncherInFlightTracker>& owner = {}, const RoutinePtr& routine = {}) {
    if VUNLIKELY (!task.valid() || (owner && !owner->acquire())) {
      return false;
    }

    CoroTaskHolder holder(std::move(task), owner);

    if VUNLIKELY (!coro_tracker->acquire()) {
      return false;
    }

    holder.token = LauncherInFlightToken(coro_tracker);
    const auto target = routine ? std::nullopt : std::make_optional<CoroutineTarget>(*loop);

    if VUNLIKELY (run_state.load(std::memory_order_acquire) != RunState::kRunning) {
      return false;
    }

    holder.on_done = std::move(on_done);
    const auto initial = std::move(holder).prepare();

    if (target) {
      target->post(CoroTaskHolder::Pending(*target, initial), priority);
      return true;
    }

    std::unique_lock lock(routine->mtx);

    if VUNLIKELY (routine->stopping) {
      lock.unlock();
      initial.resume();
      return false;
    }

    routine->initial = initial;
    lock.unlock();
    return routine->target.try_post(LauncherRoutine::Impl::Start(routine), priority, routine->stats.worker);
  }
#endif

  void wait_self_stop_locked(std::unique_lock<std::mutex>& lock) {
    if (run_state.load(std::memory_order_acquire) == RunState::kStopping && self_stop_requested && loop &&
        !loop->is_in_same_thread()) {
      state_cv.wait(lock, [this]() { return run_state.load(std::memory_order_acquire) != RunState::kStopping; });
    }
  }

  void begin_stop(std::unique_lock<std::mutex>& lock, bool on_loop_thread) {
    run_state.store(RunState::kStopping, std::memory_order_release);
    self_stop_requested = on_loop_thread;
    transition_thread = std::this_thread::get_id();
    cancelled.store(true, std::memory_order_release);
    const auto source = cancel_source;
    lock.unlock();

    source.request_cancel();
    coro_tracker->stop_accepting();
  }

  void finish_stop_on_end() {
    {
      std::lock_guard lock(state_mtx);

      if (!self_stop_requested) {
        return;
      }
    }

    stop_auto_tick_timer();
    stop_all_timers();
    finish_stop();
  }

  void finish_stop() {
    reap_retired_timers(true);
    (void)coro_tracker->drain(1500U);

    std::shared_ptr<SyncGraph> old_graph;

    {
      std::unique_lock lock(state_mtx);
      (void)state_cv.wait_for(lock, std::chrono::milliseconds(2000), [this]() { return !step_in_progress; });

      {
        std::lock_guard glock(graph_mtx);
        old_graph = std::move(cached_sync_graph);
      }
    }

    old_graph.reset();

    {
      std::lock_guard lock(state_mtx);
      self_stop_requested = false;
      transition_thread = std::thread::id{};
      run_state.store(RunState::kStopped, std::memory_order_release);
      state_cv.notify_all();
    }
  }
};

// LauncherScheduler
LauncherScheduler::LauncherScheduler() : impl_(std::make_shared<Impl>(Config{})) {}

LauncherScheduler::LauncherScheduler(const Config& config) : impl_(std::make_shared<Impl>(config)) {}

LauncherScheduler::~LauncherScheduler() {
  stop();

  if (impl_ && impl_->loop && !impl_->loop->is_in_same_thread()) {
    impl_->loop->wait_for_quit();
  }
}

bool LauncherScheduler::start() {
  std::string error;

  if VUNLIKELY (!launcher_validate_scheduler_config(impl_->config, &error)) {
    VLOG_E("LauncherScheduler[", impl_->config.name, "]: ", error);
    return false;
  }

  LauncherDagResult dag;
  bool has_coro = false;
  uint64_t epoch = 0U;

  {
    std::unique_lock lock(impl_->state_mtx);
    impl_->wait_self_stop_locked(lock);

    if VUNLIKELY (impl_->run_state.load(std::memory_order_acquire) != Impl::RunState::kStopped ||
                  impl_->step_in_progress) {
      return false;
    }

    {
      std::unique_lock glock(impl_->graph_mtx);

      if (!impl_->tasks.empty()) {
        dag = launcher_compute_topological_order(impl_->build_dag_nodes_locked(), "task");

        if VUNLIKELY (!dag.ok) {
          glock.unlock();
          lock.unlock();
          VLOG_E("LauncherScheduler[", impl_->config.name, "]: Invalid DAG: ", dag.error);
          return false;
        }

        for (const auto& entry : impl_->tasks) {
          if (is_coroutine_entry(*entry)) {
            has_coro = true;
            break;
          }
        }
      }
    }

    if (impl_->cancel_source.is_cancellation_requested()) {
      impl_->cancel_source = CancellationSource();
    }

    impl_->cancelled.store(false, std::memory_order_release);
    impl_->self_stop_requested = false;
    impl_->transition_thread = std::this_thread::get_id();
    epoch = impl_->run_epoch.fetch_add(1U, std::memory_order_acq_rel) + 1U;
    impl_->run_state.store(Impl::RunState::kStarting, std::memory_order_release);
  }

  struct StartRollbackGuard final {
    Impl* self{nullptr};
    uint64_t epoch{0U};
    bool loop_started{false};

    bool owns_start_locked() const {
      return self->run_epoch.load(std::memory_order_acquire) == epoch &&
             self->run_state.load(std::memory_order_acquire) == Impl::RunState::kStarting;
    }

    ~StartRollbackGuard() {
      if (self == nullptr) {
        return;
      }

      std::unique_lock lock(self->state_mtx);

      if (!owns_start_locked()) {
        return;
      }

      self->begin_stop(lock, false);

      if (loop_started) {
        self->loop->quit(true);
        self->loop->wait_for_quit();
      }

      self->stop_all_timers();
      self->policy_ok.store(self->config.os_policy == OsPolicy::kDefault && self->config.os_priority == 0,
                            std::memory_order_relaxed);
      self->affinity_ok.store(self->config.cpus.empty(), std::memory_order_relaxed);
      self->finish_stop();
    }
  } start_rollback{impl_.get(), epoch};

  {
    std::lock_guard glock(impl_->graph_mtx);
    impl_->cached_topo = std::move(dag.topo_indices);
    impl_->graph_has_coro = has_coro;
    impl_->graph_has_parallel_tasks = dag.has_parallel_tasks;

    for (const auto& entry : impl_->tasks) {
      entry->sample_until_us.store(0U, std::memory_order_relaxed);
    }

    if (impl_->config.mode == Mode::kMulti && !has_coro && !impl_->tasks.empty()) {
      impl_->cached_sync_graph = impl_->build_sync_graph_locked();
    } else {
      impl_->cached_sync_graph.reset();
    }
  }

  if (impl_->loop && !impl_->loop->is_in_same_thread()) {
    impl_->loop->wait_for_quit();
  }

  impl_->coro_tracker->reset_accepting();
  impl_->policy_ok.store(true, std::memory_order_relaxed);
  impl_->affinity_ok.store(true, std::memory_order_relaxed);

  {
    std::lock_guard tlock(impl_->timer_mtx);
    impl_->accepting_timers = true;
  }

  std::promise<bool> begin_promise;
  auto begin_future = begin_promise.get_future();
  std::weak_ptr<Impl> weak_impl = impl_;

  impl_->loop->register_begin_handler([weak_impl, ready = std::move(begin_promise)]() mutable {
    auto self = weak_impl.lock();

    if VUNLIKELY (!self || self->loop->is_ready_to_quit()) {
      ready.set_value(false);
      return;
    }

    self->apply_thread_config();

    if (!self->policy_ok.load(std::memory_order_acquire)) {
      VLOG_W("LauncherScheduler[", self->config.name, "]: OS policy or priority not fully applied.");
    }

    if (!self->affinity_ok.load(std::memory_order_acquire)) {
      VLOG_W("LauncherScheduler[", self->config.name, "]: CPU affinity not fully applied.");
    }

    ready.set_value(true);
  });

  impl_->loop->register_end_handler([weak_impl]() {
    auto self = weak_impl.lock();

    if (self) {
      self->finish_stop_on_end();
    }
  });

  try {
    start_rollback.loop_started = impl_->loop->async_run();
  } catch (const std::system_error& ex) {
    VLOG_E("LauncherScheduler[", impl_->config.name, "]: Failed to start loop: ", ex.what());
    return false;
  }

  if VUNLIKELY (!start_rollback.loop_started) {
    return false;
  }

  if VUNLIKELY (begin_future.wait_for(std::chrono::seconds(3)) != std::future_status::ready) {
    VLOG_E("LauncherScheduler[", impl_->config.name, "]: Thread initialization timed out.");
    return false;
  }

  if VUNLIKELY (!begin_future.get()) {
    return false;
  }

  auto timer = impl_->make_auto_tick_timer();
  std::lock_guard lock(impl_->state_mtx);

  if VUNLIKELY (!start_rollback.owns_start_locked() || impl_->cancelled.load(std::memory_order_acquire) ||
                (timer && !timer->get_message_loop())) {
    return false;
  }

  if (timer) {
    std::lock_guard timer_lock(impl_->timer_mtx);
    impl_->auto_tick_timer = std::move(timer);
    impl_->auto_tick_timer->start();
  }

  impl_->transition_thread = std::thread::id{};
  impl_->run_state.store(Impl::RunState::kRunning, std::memory_order_release);
  start_rollback.self = nullptr;
  impl_->state_cv.notify_all();
  return true;
}

void LauncherScheduler::stop() {
  const bool on_loop_thread = impl_->loop && impl_->loop->is_in_same_thread();

  {
    std::unique_lock lock(impl_->state_mtx);
    auto st = impl_->run_state.load(std::memory_order_acquire);

    if (st == Impl::RunState::kStarting && impl_->transition_thread == std::this_thread::get_id()) {
      impl_->cancelled.store(true, std::memory_order_release);
      return;
    }

    if (st == Impl::RunState::kStopping && (on_loop_thread || impl_->transition_thread == std::this_thread::get_id())) {
      return;
    }

    if (!on_loop_thread && (st == Impl::RunState::kStarting || st == Impl::RunState::kStopping)) {
      const uint64_t epoch = impl_->run_epoch.load(std::memory_order_acquire);
      impl_->state_cv.wait(lock, [this, epoch]() {
        const auto current = impl_->run_state.load(std::memory_order_acquire);
        return current == Impl::RunState::kStopped || current == Impl::RunState::kRunning ||
               impl_->run_epoch.load(std::memory_order_acquire) != epoch;
      });

      if (impl_->run_epoch.load(std::memory_order_acquire) != epoch) {
        return;
      }

      st = impl_->run_state.load(std::memory_order_acquire);
    }

    if (st == Impl::RunState::kStopped) {
      if (!on_loop_thread && impl_->loop && impl_->loop->is_running()) {
        impl_->loop->wait_for_quit();
      }

      return;
    }

    impl_->begin_stop(lock, on_loop_thread);
  }

  if (on_loop_thread) {
    impl_->loop->quit(true);
    return;
  }

  (void)impl_->coro_tracker->drain(500U);

  impl_->loop->quit(true);
  impl_->stop_auto_tick_timer();
  impl_->stop_all_timers();
  impl_->loop->wait_for_quit();
  impl_->finish_stop();
}

bool LauncherScheduler::is_running() const noexcept {
  return impl_->run_state.load(std::memory_order_acquire) == Impl::RunState::kRunning;
}

const LauncherScheduler::Config& LauncherScheduler::config() const noexcept { return impl_->config; }

bool LauncherScheduler::policy_applied() const noexcept { return impl_->policy_ok.load(std::memory_order_acquire); }

bool LauncherScheduler::affinity_applied() const noexcept { return impl_->affinity_ok.load(std::memory_order_acquire); }

LauncherScheduler::Stats LauncherScheduler::stats() const {
  Stats out;
  out.queued = pending_tasks();
  out.dispatcher_busy = is_busy();

  if (impl_->config.mode == Mode::kMulti) {
    out.worker_pending = static_cast<const MultiLoop&>(*impl_->loop).get_pending_worker_tasks();
  }

  std::lock_guard lock(impl_->state_mtx);
  out.running = is_running();
  out.policy_applied = policy_applied();
  out.affinity_applied = affinity_applied();
  out.stepping = impl_->step_in_progress;
  out.steps = step_count();
  out.last_step_us = impl_->last_step_us;
  out.max_step_us = impl_->max_step_us;
  out.overruns = impl_->overruns;

  if (out.stepping) {
    out.current_step_us = ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMicro, false) - impl_->step_start_us;
  }

  return out;
}

MessageLoop& LauncherScheduler::loop() noexcept { return *impl_->loop; }

CancellationToken LauncherScheduler::cancellation_token() const noexcept {
  std::lock_guard lock(impl_->state_mtx);
  return impl_->cancel_source.token();
}

size_t LauncherScheduler::pending_tasks() const noexcept { return impl_->loop->get_task_count(); }

bool LauncherScheduler::is_busy() const noexcept { return impl_->loop->is_busy(); }

bool LauncherScheduler::wait_for_idle(int timeout_ms) { return impl_->loop->wait_for_idle(timeout_ms); }

bool LauncherScheduler::post(TaskCallback&& task, uint16_t priority) {
  if VUNLIKELY (!task || !is_running()) {
    return false;
  }

  return impl_->post_to_loop(std::move(task), priority);
}

TaskHandle LauncherScheduler::post_handle(TaskCallback&& task, uint16_t priority, const PostTaskOptions& options) {
  if VUNLIKELY (!task || !is_running()) {
    return {};
  }

  PostTaskOptions eff = options;

  if (!eff.cancellation_token.valid()) {
    eff.cancellation_token = cancellation_token();
  }

  return impl_->post_to_loop_handle(std::move(task), priority, eff);
}

LauncherScheduler::TimerId LauncherScheduler::add_timer(uint32_t interval_ms, TaskCallback&& callback, bool repeat,
                                                        uint16_t priority, TimerBackend backend) {
  return add_timer_owned(nullptr, interval_ms, std::move(callback), repeat, priority, backend);
}

LauncherScheduler::TimerId LauncherScheduler::post_delayed(uint32_t delay_ms, TaskCallback&& task, uint16_t priority,
                                                           TimerBackend backend) {
  return add_timer_owned(nullptr, delay_ms, std::move(task), false, priority, backend);
}

bool LauncherScheduler::cancel_timer(TimerId id) { return cancel_timer_owned(nullptr, id); }

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
std::vector<LauncherScheduler::RoutineStats> LauncherScheduler::routine_stats([[maybe_unused]] size_t limit) const {
  std::vector<RoutineStats> result;

#ifdef VLINK_ENABLE_COROUTINE
  std::vector<Impl::RoutinePtr> routines;
  std::unique_lock lock(impl_->routine_mtx);
  const auto count = std::min(limit, impl_->routines.size());
  lock.unlock();
  routines.reserve(count);
  lock.lock();

  for (const auto& routine : impl_->routines) {
    if (routines.size() == count) {
      break;
    }

    routines.push_back(routine);
  }

  lock.unlock();
  result.reserve(routines.size());

  for (const auto& routine : routines) {
    using State = LauncherRoutine::State;
    const auto& stats = routine->stats;
    RoutineStats entry;
    State state;

    {
      std::lock_guard guard(routine->mtx);
      state = routine->current_state();

      if (state == State::kCompleted || state == State::kCancelled || state == State::kFailed) {
        continue;
      }

      entry.resumes = stats.resumes;
      entry.migrations = stats.migrations;
      entry.last_wait_us = stats.last_wait_us;
      entry.max_wait_us = stats.max_wait_us;
      entry.last_run_us = stats.last_run_us;
      entry.max_run_us = stats.max_run_us;
    }

    entry.unit = stats.unit;
    entry.name = stats.name;
    entry.priority = stats.priority;
    entry.worker = stats.worker;
    entry.state = launcher_to_string(state);
    result.push_back(std::move(entry));
  }
#endif

  return result;
}

#ifdef VLINK_ENABLE_COROUTINE
bool LauncherScheduler::co_spawn(Co::Task<void> task, uint16_t priority) {
  return impl_->spawn_tracked_coro(std::move(task), {}, priority);
}

bool LauncherScheduler::co_spawn(Co::Task<void> task, CoDoneCallback&& on_done, uint16_t priority) {
  return impl_->spawn_tracked_coro(std::move(task), std::move(on_done), priority);
}

LauncherRoutine LauncherScheduler::spawn_routine(LauncherRoutine::Callback&& callback, uint16_t priority) {
  return spawn_routine_owned({}, {}, {}, {}, std::move(callback), priority, -1);
}

LauncherRoutine LauncherScheduler::spawn_routine(std::string_view name, LauncherRoutine::Callback&& callback,
                                                 uint16_t priority, int worker) {
  return spawn_routine_owned({}, {}, {}, name, std::move(callback), priority, worker);
}

bool LauncherScheduler::add_co_task(std::string name, CoTaskFactory&& factory, std::vector<std::string> deps,
                                    uint16_t priority) {
  if VUNLIKELY (name.empty() || !factory) {
    return false;
  }

  auto entry = std::make_shared<SchedulerTaskEntry>();
  entry->name = std::move(name);
  entry->co_factory = std::move(factory);
  entry->deps = std::move(deps);
  return impl_->register_task_entry(std::move(entry), priority);
}

Co::Task<bool> LauncherScheduler::co_step() { return Impl::co_step_impl(impl_); }

Co::Task<void> LauncherScheduler::co_sequence(std::vector<Co::Task<void>> tasks) {
  return Co::sequence(loop(), std::move(tasks));
}

size_t LauncherScheduler::active_coroutines() const noexcept { return impl_->coro_tracker->count(); }
#endif

bool LauncherScheduler::add_task(std::string name, TaskCallback&& callback, std::vector<std::string> deps,
                                 uint16_t priority) {
  if VUNLIKELY (name.empty() || !callback) {
    return false;
  }

  auto entry = std::make_shared<SchedulerTaskEntry>();
  entry->name = std::move(name);
  entry->callback = std::move(callback);
  entry->deps = std::move(deps);
  return impl_->register_task_entry(std::move(entry), priority);
}

bool LauncherScheduler::add_edge(std::string_view from, std::string_view to) {
  if VUNLIKELY (from.empty() || to.empty() || from == to) {
    return false;
  }

  std::unique_lock slock(impl_->state_mtx);
  impl_->wait_self_stop_locked(slock);

  if VUNLIKELY (impl_->run_state.load(std::memory_order_acquire) != Impl::RunState::kStopped ||
                impl_->step_in_progress) {
    return false;
  }

  std::lock_guard glock(impl_->graph_mtx);
  bool found_from = false;
  std::shared_ptr<SchedulerTaskEntry> target;

  for (const auto& entry : impl_->tasks) {
    if (entry->name == from) {
      found_from = true;
    } else if (entry->name == to) {
      target = entry;
    }
  }

  if VUNLIKELY (!found_from || !target) {
    return false;
  }

  if (std::find(target->deps.begin(), target->deps.end(), from) == target->deps.end()) {
    target->deps.emplace_back(from);
  }

  return true;
}

bool LauncherScheduler::remove_task(std::string_view name) {
  if VUNLIKELY (name.empty()) {
    return false;
  }

  std::shared_ptr<SchedulerTaskEntry> removed;

  {
    std::unique_lock slock(impl_->state_mtx);
    impl_->wait_self_stop_locked(slock);

    if VUNLIKELY (impl_->run_state.load(std::memory_order_acquire) != Impl::RunState::kStopped ||
                  impl_->step_in_progress) {
      return false;
    }

    std::lock_guard glock(impl_->graph_mtx);
    auto it = std::find_if(impl_->tasks.begin(), impl_->tasks.end(),
                           [name](const std::shared_ptr<SchedulerTaskEntry>& e) { return e->name == name; });

    if (it == impl_->tasks.end()) {
      return false;
    }

    removed = std::move(*it);
    impl_->tasks.erase(it);

    for (auto& entry : impl_->tasks) {
      entry->deps.erase(std::remove(entry->deps.begin(), entry->deps.end(), name), entry->deps.end());
    }
  }

  removed.reset();
  return true;
}

bool LauncherScheduler::set_task_enabled(std::string_view name, bool enabled) {
  std::lock_guard glock(impl_->graph_mtx);

  for (const auto& entry : impl_->tasks) {
    if (entry->name == name) {
      entry->enabled.store(enabled, std::memory_order_release);

      if (!enabled) {
        entry->sample_until_us.store(0U, std::memory_order_relaxed);
      }

      return true;
    }
  }

  return false;
}

std::vector<LauncherScheduler::TaskStats> LauncherScheduler::task_stats(bool perf) const {
  std::unique_lock glock(impl_->graph_mtx);
  const bool sampling = perf && is_running();
  const auto now_us = sampling ? ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMicro, false) : 0U;
  std::vector<std::shared_ptr<SchedulerTaskSamples>> windows;

  if (sampling) {
    windows.resize(impl_->tasks.size());
  }

  std::vector<TaskStats> out;
  out.reserve(impl_->tasks.size());

  for (const auto& entry : impl_->tasks) {
    auto& st = out.emplace_back();
    st.name = entry->name;
    st.runs = entry->runs.load(std::memory_order_relaxed);
    st.failures = entry->failures.load(std::memory_order_relaxed);
    st.last_us = entry->last_us.load(std::memory_order_relaxed);
    st.max_us = entry->max_us.load(std::memory_order_relaxed);
    st.enabled = entry->enabled.load(std::memory_order_acquire);

    if (sampling && st.enabled) {
      windows[out.size() - 1U] = entry->request_samples(now_us);
    }
  }

  glock.unlock();

  for (size_t i = 0U; i < windows.size(); ++i) {
    if (windows[i]) {
      windows[i]->collect(out[i]);
    }
  }

  return out;
}

bool LauncherScheduler::clear_tasks() {
  std::vector<std::shared_ptr<SchedulerTaskEntry>> cleared;

  {
    std::unique_lock slock(impl_->state_mtx);
    impl_->wait_self_stop_locked(slock);

    if VUNLIKELY (impl_->run_state.load(std::memory_order_acquire) != Impl::RunState::kStopped ||
                  impl_->step_in_progress) {
      return false;
    }

    std::lock_guard glock(impl_->graph_mtx);
    cleared = std::move(impl_->tasks);
    impl_->cached_topo.clear();
    impl_->graph_has_coro = false;
    impl_->graph_has_parallel_tasks = false;
    impl_->cached_sync_graph.reset();
  }

  cleared.clear();
  return true;
}

bool LauncherScheduler::validate_graph(std::string* error_msg) const {
  std::lock_guard glock(impl_->graph_mtx);
  const auto res = launcher_compute_topological_order(impl_->build_dag_nodes_locked(), "task");

  if (!res.ok) {
    launcher_set_error(error_msg, res.error);
    return false;
  }

  return true;
}

bool LauncherScheduler::has_cycle() const {
  std::lock_guard glock(impl_->graph_mtx);
  const auto res = launcher_compute_topological_order(impl_->build_dag_nodes_locked(), "task");
  return res.has_cycle;
}

std::vector<std::string> LauncherScheduler::task_order() const {
  std::lock_guard glock(impl_->graph_mtx);
  const auto res = launcher_compute_topological_order(impl_->build_dag_nodes_locked(), "task");

  if (!res.ok) {
    return {};
  }

  std::vector<std::string> out;
  out.reserve(res.topo_indices.size());

  for (const size_t idx : res.topo_indices) {
    out.push_back(impl_->tasks[idx]->name);
  }

  return out;
}

std::string LauncherScheduler::export_dot() const {
  std::lock_guard glock(impl_->graph_mtx);
  return launcher_format_dot_graph(impl_->config.name, impl_->build_dag_nodes_locked());
}

bool LauncherScheduler::step() {
  std::shared_ptr<Impl::SyncGraph> graph;

  uint64_t step_epoch = 0U;
  uint64_t start_us = 0U;

  if VUNLIKELY (!impl_->begin_step_guard(&step_epoch, &graph, &start_us)) {
    return false;
  }

  struct StepScopeGuard final {
    Impl& impl;
    bool count_step{false};
    uint64_t end_us{0U};

    ~StepScopeGuard() { impl.end_step_guard(count_step, end_us); }
  } step_guard{*impl_};

  if VUNLIKELY (impl_->tasks.empty()) {
    step_guard.count_step = true;
    return true;
  }

  if (impl_->loop->is_in_same_thread()) {
    if VUNLIKELY (impl_->graph_has_coro) {
      VLOG_E("LauncherScheduler[", impl_->config.name,
             "]: Synchronous step() on loop thread cannot execute coroutine DAG tasks; use co_step().");
      return false;
    }

    step_guard.end_us = impl_->execute_sync_range(0U, impl_->cached_topo.size(), start_us);
    const bool ok = !impl_->cancelled.load(std::memory_order_acquire);
    step_guard.count_step = ok;
    return ok;
  }

  if (graph) {
    auto& sync_state = *graph->sync_state;

    sync_state.begin();
    graph->root->execute(impl_->loop.get());
    bool ok = false;

    {
      std::unique_lock lock(sync_state.mtx);
      DeadlineTimer cancel_wait;

      while (!sync_state.finished) {
        if VUNLIKELY (impl_->cancelled.load(std::memory_order_acquire)) {
          if (!cancel_wait.is_valid()) {
            cancel_wait.set_deadline(2000);
          }

          if (cancel_wait.has_expired() || !impl_->loop || !impl_->loop->is_running()) {
            break;
          }
        }

        (void)sync_state.cv.wait_for(lock, std::chrono::milliseconds(50),
                                     [&sync_state]() { return sync_state.finished; });
      }

      ok = sync_state.finished && sync_state.succeeded && !impl_->cancelled.load(std::memory_order_acquire);
    }

    step_guard.count_step = ok;
    return ok;
  }

  std::future<bool> result;

#ifdef VLINK_ENABLE_COROUTINE
  if (impl_->graph_has_coro) {
    auto run = [](std::weak_ptr<Impl> impl, uint64_t epoch, std::promise<bool> done) -> Co::Task<void> {
      done.set_value(co_await Impl::co_execute_sequential_step(std::move(impl), epoch));
    };

    std::promise<bool> done;
    result = done.get_future();

    if (!impl_->spawn_tracked_coro(run(impl_, step_epoch, std::move(done)), {}, MessageLoop::kHighestPriority)) {
      return false;
    }

    while (result.wait_for(std::chrono::milliseconds(20)) != std::future_status::ready) {
      if (impl_->cancelled.load(std::memory_order_acquire)) {
        return false;
      }
    }
  } else
#endif
  {
    auto run_sync = [this]() {
      impl_->execute_sync_range(0U, impl_->cached_topo.size());
      return !impl_->cancelled.load(std::memory_order_acquire);
    };

    if (impl_->config.queue == MessageLoop::kPriorityType) {
      result = impl_->loop->invoke_task_with_priority(std::move(run_sync), MessageLoop::kHighestPriority);
    } else {
      result = impl_->loop->invoke_task(std::move(run_sync));
    }
  }

  if VUNLIKELY (!result.valid()) {
    return false;
  }

  try {
    step_guard.count_step = result.get();
  } catch (const std::future_error&) {
    return false;
  }

  return step_guard.count_step;
}

uint64_t LauncherScheduler::step_count() const noexcept { return impl_->steps.load(std::memory_order_relaxed); }

void LauncherScheduler::set_auto_tick_armed(bool armed) noexcept {
  impl_->auto_tick_armed.store(armed, std::memory_order_release);
}

LauncherScheduler::TimerId LauncherScheduler::add_timer_owned(const LauncherInFlightTracker* owner,
                                                              uint32_t interval_ms, TaskCallback&& callback,
                                                              bool repeat, uint16_t priority, TimerBackend backend) {
  if VUNLIKELY (!callback || !is_running()) {
    return 0;
  }

  impl_->reap_retired_timers();
  const TimerId tid = impl_->next_timer_id.fetch_add(1, std::memory_order_relaxed);
  auto slot = MemoryResource::make_shared<TimerSlot>();
  slot->id = tid;
  slot->owner = owner;
  slot->backend = backend;
  slot->callback = std::move(callback);

  const uint16_t prio = impl_->normalize_priority(priority);
  std::weak_ptr<Impl> weak_impl = impl_;

  struct TimerFireRunner final {
    std::weak_ptr<Impl> weak_owner;
    std::weak_ptr<TimerSlot> weak_slot;
    bool is_repeat{false};

    TimerFireRunner(const std::weak_ptr<Impl>& w, const std::shared_ptr<TimerSlot>& s, bool rep) noexcept
        : weak_owner(w), weak_slot(s), is_repeat(rep) {}

    TimerFireRunner(TimerFireRunner&&) noexcept = default;
    TimerFireRunner& operator=(TimerFireRunner&&) = delete;

    ~TimerFireRunner() {
      if (is_repeat) {
        return;
      }

      auto slot = weak_slot.lock();

      if (!slot) {
        return;
      }

      auto self = weak_owner.lock();

      if (self) {
        std::lock_guard lock(self->timer_mtx);
        self->timers.erase(slot->id);
      }

      (void)slot->clear_callback_when_idle(0U);
    }

    void operator()() const {
      auto self = weak_owner.lock();
      auto slot = weak_slot.lock();

      if VUNLIKELY (!self || !slot || self->cancelled.load(std::memory_order_acquire)) {
        return;
      }

      TimerSlot::CallbackGuard guard(*slot);

      if VUNLIKELY (!guard.entered) {
        return;
      }

      try {
        if VLIKELY (slot->callback) {
          slot->callback();
        }
      } catch (const std::exception& ex) {
        const char* tag = slot->backend == TimerBackend::kWheel ? "Wheel" : "Event";
        VLOG_E("LauncherScheduler[", self->config.name, "]: ", tag, " timer callback threw: ", ex.what());
      }
    }
  };

  if (backend == TimerBackend::kWheel) {
    const uint32_t wheel_interval = (interval_ms == 0U) ? 1U : interval_ms;
    std::unique_lock lock(impl_->timer_mtx);

    if VUNLIKELY (!impl_->accepting_timers || !is_running() || (owner != nullptr && owner->is_closed())) {
      return 0;
    }

    if (!impl_->wheel_timer) {
      auto wheel = std::make_unique<WheelTimer>(impl_->config.wheel_slots, impl_->config.wheel_tick_ms);

      try {
        wheel->start();
      } catch (const std::system_error& ex) {
        lock.unlock();
        VLOG_E("LauncherScheduler[", impl_->config.name, "]: Failed to start wheel timer: ", ex.what());
        return 0;
      }

      impl_->wheel_timer = std::move(wheel);
    }

    auto fire_cb = [weak_impl, slot, prio, repeat](WheelTimer::Key) {
      TimerFireRunner runner(weak_impl, slot, repeat);

      if VUNLIKELY (slot->is_cancelled()) {
        return;
      }

      auto self = weak_impl.lock();

      if VUNLIKELY (!self || !self->loop || self->cancelled.load(std::memory_order_acquire)) {
        return;
      }

      (void)self->post_to_loop(std::move(runner), prio);
    };

    const WheelTimer::Key wkey =
        impl_->wheel_timer->add(wheel_interval, std::move(fire_cb), repeat ? wheel_interval : 0U);

    if VUNLIKELY (wkey < 0) {
      return 0;
    }

    slot->wheel_key = wkey;
    impl_->timers.emplace(tid, std::move(slot));
    return tid;
  }

  slot->event_timer = std::make_unique<Timer>(impl_->loop.get(), interval_ms, repeat ? Timer::kInfinite : 1,
                                              TimerFireRunner(weak_impl, slot, repeat));

  if VUNLIKELY (slot->event_timer->get_message_loop() == nullptr) {
    return 0;
  }

  if (impl_->config.queue == MessageLoop::kPriorityType) {
    slot->event_timer->set_priority(prio);
  }

  {
    std::lock_guard lock(impl_->timer_mtx);

    if VUNLIKELY (!impl_->accepting_timers || !is_running() || (owner != nullptr && owner->is_closed())) {
      return 0;
    }

    slot->start_event_timer(repeat);
    impl_->timers.emplace(tid, std::move(slot));
  }

  return tid;
}

bool LauncherScheduler::cancel_timer_owned(const LauncherInFlightTracker* owner, TimerId id) {
  if (id <= 0) {
    return false;
  }

  std::shared_ptr<TimerSlot> slot;

  {
    std::lock_guard lock(impl_->timer_mtx);
    auto it = impl_->timers.find(id);

    if (it == impl_->timers.end() || (owner != nullptr && it->second->owner != owner)) {
      return false;
    }

    impl_->cancel_timer_locked(*it->second);
    slot = std::move(it->second);
    impl_->timers.erase(it);
  }

  impl_->reap_retired_timers();
  return impl_->dispose_timer_slot(std::move(slot), kLauncherTimerDrainMs);
}

void LauncherScheduler::cancel_timers_by_owner(const LauncherInFlightTracker& owner) {
  std::vector<std::shared_ptr<TimerSlot>> owned;

  if (owner.count() != 0U) {
    std::lock_guard lock(impl_->timer_mtx);

    for (auto it = impl_->timers.begin(); it != impl_->timers.end();) {
      if (it->second->owner == &owner) {
        impl_->cancel_timer_locked(*it->second);
        owned.push_back(std::move(it->second));
        it = impl_->timers.erase(it);
      } else {
        ++it;
      }
    }
  }

  DeadlineTimer deadline(kLauncherTimerDrainMs);

  for (auto& slot : owned) {
    (void)impl_->dispose_timer_slot(std::move(slot), static_cast<uint32_t>(deadline.remaining_time()));
  }

  impl_->reap_retired_timers();
}

#ifdef VLINK_ENABLE_COROUTINE
bool LauncherScheduler::co_spawn_owned(const std::shared_ptr<LauncherInFlightTracker>& owner, Co::Task<void> task,
                                       uint16_t priority) {
  return impl_->spawn_tracked_coro(std::move(task), {}, priority, owner);
}

LauncherRoutine LauncherScheduler::spawn_routine_owned(const std::shared_ptr<LauncherInFlightTracker>& owner,
                                                       const CancellationToken& token, std::string_view unit,
                                                       std::string_view name, LauncherRoutine::Callback&& callback,
                                                       uint16_t priority, int worker) {
  if VUNLIKELY (!callback || !is_running() || name.size() > launcher::kMaxNameSize ||
                !launcher_valid_routine_worker(config(), worker)) {
    return {};
  }

  using Routine = LauncherRoutine::Impl;
  using State = LauncherRoutine::State;
  const auto scheduler_token = cancellation_token();
  LauncherRoutine routine;
  auto& state = routine.impl_;
  state = MemoryResource::make_shared<Routine>(loop(), unit, name, impl_->normalize_priority(priority), worker);

  if (owner) {
    if VUNLIKELY (!owner->acquire()) {
      return {};
    }

    state->module_token = LauncherInFlightToken(owner);
  }

  const auto cancel = [weak = std::weak_ptr<Routine>(state)]() { Routine::signal(weak.lock(), true); };
  state->scheduler_cancel = scheduler_token.register_callback(cancel);
  state->module_cancel = token.register_callback(cancel);

  auto task = Routine::run(routine, std::move(callback));

  if VUNLIKELY (!name.empty() && !impl_->register_routine(state)) {
    return {};
  }

  auto done = [state, weak = impl_->weak_from_this()](std::exception_ptr&& error) {
    const bool failed = state->callback_failed || error != nullptr;

    if VUNLIKELY (error) {
      VLOG_E("LauncherRoutine[", state->stats.unit, "/", state->stats.name, "]: Callback failed.");
      error = nullptr;
    }

    if (!state->stats.name.empty()) {
      const auto scheduler = weak.lock();

      if (scheduler) {
        scheduler->unregister_routine(state);
      }
    }

    LauncherInFlightToken completed;

    {
      std::lock_guard lock(state->mtx);

      if (state->stopping) {
        state->state = State::kCancelled;
      } else {
        state->state = failed ? State::kFailed : State::kCompleted;
      }

      completed = std::move(state->module_token);
    }

    state->scheduler_cancel.reset();
    state->module_cancel.reset();
  };

  if VUNLIKELY (!impl_->spawn_tracked_coro(std::move(task), std::move(done), state->stats.priority, {}, state)) {
    if (!name.empty()) {
      impl_->unregister_routine(state);
    }

    return {};
  }

  return routine;
}

void LauncherScheduler::stop_component_routine(const LauncherRoutine& routine) {
  if (routine.impl_) {
    (void)routine.cancel();
    impl_->unregister_routine(routine.impl_);
  }
}
#endif

}  // namespace vlink
