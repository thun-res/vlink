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
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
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

struct SchedulerTaskEntry final {
  std::string name;
  LauncherScheduler::TaskCallback callback;
#ifdef VLINK_ENABLE_COROUTINE
  LauncherScheduler::CoTaskFactory co_factory;
#endif
  std::vector<std::string> deps;
  uint16_t priority{MessageLoop::kNormalPriority};
  size_t order{0};
  std::atomic<bool> enabled{true};
  std::atomic<uint64_t> runs{0};
  std::atomic<uint64_t> failures{0};
  std::atomic<uint64_t> last_us{0};
  std::atomic<uint64_t> max_us{0};

  void record_run(uint64_t dur_us, bool failed) noexcept {
    if VUNLIKELY (failed) {
      failures.fetch_add(1U, std::memory_order_relaxed);
    } else {
      runs.fetch_add(1U, std::memory_order_relaxed);
    }

    last_us.store(dur_us, std::memory_order_relaxed);
    uint64_t prev = max_us.load(std::memory_order_relaxed);

    while (dur_us > prev && !max_us.compare_exchange_weak(prev, dur_us, std::memory_order_relaxed)) {
    }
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
  uint32_t in_flight{0};
  uint32_t waiters{0};
  std::thread::id active_tid;

  struct CallbackGuard final {
    TimerSlot& slot;
    bool entered{false};

    explicit CallbackGuard(TimerSlot& s) : slot(s) {
      std::lock_guard lock(slot.cb_mtx);

      if VUNLIKELY (slot.cancelled || slot.in_flight > 0U) {
        return;
      }

      ++slot.in_flight;
      slot.active_tid = std::this_thread::get_id();
      entered = true;
    }

    ~CallbackGuard() {
      if (!entered) {
        return;
      }

      LauncherScheduler::TaskCallback dropped_cb;

      {
        std::lock_guard lock(slot.cb_mtx);

        if (slot.in_flight > 0U) {
          --slot.in_flight;
        }

        if (slot.in_flight == 0U) {
          slot.active_tid = std::thread::id{};

          if VUNLIKELY (slot.cancelled) {
            dropped_cb = std::move(slot.callback);
          }

          if VUNLIKELY (slot.waiters > 0U) {
            slot.cb_cv.notify_all();
          }
        }
      }
    }
  };

  void start_event_timer(bool repeat) const {
    if (repeat) {
      event_timer->start();
    } else {
      event_timer->start_once();
    }
  }

  void clear_callback_if_idle() {
    LauncherScheduler::TaskCallback dropped_cb;

    {
      std::lock_guard lock(cb_mtx);

      if (in_flight == 0U) {
        dropped_cb = std::move(callback);
      }
    }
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
    return in_flight == 0U;
  }

  [[nodiscard]] bool is_active_on_current_thread() {
    std::lock_guard lock(cb_mtx);
    return in_flight > 0U && active_tid == std::this_thread::get_id();
  }

  [[nodiscard]] bool wait_idle(uint32_t timeout_ms) {
    std::unique_lock lock(cb_mtx);

    if (in_flight == 0U || active_tid == std::this_thread::get_id()) {
      return true;
    }

    if (timeout_ms == 0U) {
      return false;
    }

    ++waiters;
    const bool ok = cb_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this]() { return in_flight == 0U; });
    --waiters;
    return ok;
  }
};

#ifdef VLINK_ENABLE_COROUTINE
struct CoroTaskHolder final {
  Co::Task<void> inner;
  LauncherInFlightToken token;
  LauncherScheduler::CoDoneCallback on_done;

  CoroTaskHolder(Co::Task<void> t, LauncherInFlightToken tok, LauncherScheduler::CoDoneCallback done)
      : inner(std::move(t)), token(std::move(tok)), on_done(std::move(done)) {}

  CoroTaskHolder(CoroTaskHolder&&) noexcept = default;

  CoroTaskHolder& operator=(CoroTaskHolder&&) noexcept = default;

  CoroTaskHolder(const CoroTaskHolder&) = delete;

  CoroTaskHolder& operator=(const CoroTaskHolder&) = delete;

  ~CoroTaskHolder() {
    inner = {};
    auto cb = std::move(on_done);

    if (cb) {
      try {
        cb(std::make_exception_ptr(std::runtime_error("LauncherScheduler: Coroutine dropped before completion.")));
      } catch (const std::exception&) {
      }
    }
  }
};

struct CoroDoneState final {
  std::mutex mtx;
  ConditionVariable cv;
  bool finished{false};
  bool failed{false};
};

static Co::Task<void> run_held_coroutine(CoroTaskHolder holder) {
  std::exception_ptr ep;

  try {
    if (holder.inner.valid()) {
      co_await std::move(holder.inner);
    }
  } catch (const std::exception& ex) {
    ep = std::current_exception();
    VLOG_E("LauncherScheduler: Unhandled coroutine exception: ", ex.what());
  }

  holder.inner = {};

  if (holder.on_done) {
    auto cb = std::move(holder.on_done);
    cb(ep);
  }
}
#endif

struct StepSyncState final {
  std::string scheduler_name;
  std::mutex mtx;
  ConditionVariable cv;
  std::atomic<size_t> pending{0U};
  bool finished{true};
  bool succeeded{true};
  std::shared_ptr<std::promise<bool>> coro_promise;

  void begin(std::shared_ptr<std::promise<bool>> promise = {}) {
    std::lock_guard lock(mtx);
    finished = false;
    succeeded = false;
    coro_promise = std::move(promise);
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

    std::shared_ptr<std::promise<bool>> prom;

    {
      std::lock_guard lock(mtx);
      succeeded = sink_completed;
      finished = true;
      prom = std::move(coro_promise);
      cv.notify_all();
    }

    if (prom) {
      prom->set_value(sink_completed);
    }
  }
};

// LauncherScheduler::Impl
struct LauncherScheduler::Impl final : std::enable_shared_from_this<LauncherScheduler::Impl> {
  enum class RunState : uint8_t { kStopped = 0, kStarting = 1, kRunning = 2, kStopping = 3 };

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
  std::thread::id stopping_thread;
  uint64_t step_start_us{0};
  uint64_t last_step_us{0};
  uint64_t max_step_us{0};
  uint64_t overruns{0};

  CancellationSource cancel_source;
  std::atomic<bool> cancelled{false};
  std::atomic<bool> policy_ok{false};
  std::atomic<bool> affinity_ok{false};
  std::atomic<bool> auto_tick_armed{true};
  alignas(64) std::atomic<uint64_t> steps{0};
  std::atomic<int64_t> next_timer_id{1};

  std::shared_ptr<LauncherInFlightTracker> coro_tracker{std::make_shared<LauncherInFlightTracker>()};

  mutable std::mutex graph_mtx;
  std::vector<std::shared_ptr<SchedulerTaskEntry>> tasks;
  std::vector<size_t> cached_topo;
  size_t next_task_order{0};
  bool graph_has_coro{false};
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

    if (config.threads == 0U) {
      config.threads = 1U;
    }

    if (config.wheel_slots < 8U) {
      config.wheel_slots = 64U;
    }

    if (config.wheel_tick_ms == 0U) {
      config.wheel_tick_ms = 10U;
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

  void ensure_wheel_timer_locked() {
    if (wheel_timer) {
      return;
    }

    wheel_timer = std::make_unique<WheelTimer>(config.wheel_slots, config.wheel_tick_ms);
    wheel_timer->start();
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
    if (!slot) {
      return true;
    }

    slot->mark_cancelled();
    const bool self_cancel = slot->is_active_on_current_thread();

    if (slot->backend == TimerBackend::kWheel) {
      {
        std::lock_guard lock(timer_mtx);

        if (wheel_timer && slot->wheel_key >= 0) {
          (void)wheel_timer->remove(slot->wheel_key);
          slot->wheel_key = -1;
        }
      }

      if (self_cancel) {
        slot->clear_callback_if_idle();
        return true;
      }

      const bool idle = slot->wait_idle(wait_ms);

      if (idle) {
        slot->clear_callback_if_idle();
      }

      return idle;
    }

    std::unique_ptr<Timer> ev_timer = std::move(slot->event_timer);

    if (!ev_timer) {
      slot->clear_callback_if_idle();
      return true;
    }

    ev_timer->stop();
    (void)ev_timer->detach();

    if (self_cancel) {
      {
        std::lock_guard lock(timer_mtx);
        retired_timers.push_back(RetiredTimer{std::move(ev_timer), std::move(slot)});
      }

      schedule_retired_reap();
      return true;
    }

    const bool idle = slot->wait_idle(wait_ms);

    if VUNLIKELY (!idle) {
      VLOG_W("LauncherScheduler[", config.name, "]: Event timer ", slot->id, " callback exceeded ", wait_ms,
             "ms cancel wait; deferring cleanup.");
      std::lock_guard lock(timer_mtx);
      retired_timers.push_back(RetiredTimer{std::move(ev_timer), std::move(slot)});
      return false;
    }

    slot->clear_callback_if_idle();

    if (loop != nullptr && loop->is_in_same_thread()) {
      {
        std::lock_guard lock(timer_mtx);
        retired_timers.push_back(RetiredTimer{std::move(ev_timer), std::move(slot)});
      }

      schedule_retired_reap();
      return true;
    }

    ev_timer.reset();
    return true;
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

  bool start_auto_tick_timer() {
    if (config.mode != Mode::kDeterministic || config.tick_ms == 0U) {
      return true;
    }

    std::weak_ptr<Impl> weak_self = weak_from_this();
    auto timer = std::make_unique<Timer>(loop.get(), config.tick_ms, Timer::kInfinite, [weak_self]() {
      auto self = weak_self.lock();

      if VUNLIKELY (!self || !self->auto_tick_armed.load(std::memory_order_acquire)) {
        return;
      }

      if VUNLIKELY (self->cancelled.load(std::memory_order_acquire)) {
        return;
      }

      self->run_step_on_loop_thread();
    });

    if VUNLIKELY (timer->get_message_loop() == nullptr) {
      return false;
    }

    std::lock_guard lock(timer_mtx);
    auto_tick_timer = std::move(timer);
    auto_tick_timer->start();
    return true;
  }

  static void invoke_sync_entry(const std::shared_ptr<SchedulerTaskEntry>& entry,
                                std::string_view sched_name) noexcept {
    if VUNLIKELY (!entry->enabled.load(std::memory_order_acquire)) {
      return;
    }

    ElapsedTimer clock(ElapsedTimer::kMicro);
    clock.start();
    bool failed = false;

    try {
      if VLIKELY (entry->callback) {
        entry->callback();
      }
    } catch (const std::exception& ex) {
      failed = true;
      VLOG_E("LauncherScheduler[", sched_name, "]: DAG task '", entry->name, "' threw exception: ", ex.what());
    }

    entry->record_run(static_cast<uint64_t>(std::max<int64_t>(0, clock.get())), failed);
  }

  bool begin_step_guard(uint64_t* out_epoch = nullptr, std::shared_ptr<SyncGraph>* out_graph = nullptr) {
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

    return true;
  }

  void end_step_guard(bool count_step) {
    std::lock_guard lock(state_mtx);

    if VLIKELY (count_step) {
      last_step_us = ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMicro, false) - step_start_us;
      max_step_us = std::max(max_step_us, last_step_us);

      if VUNLIKELY (config.mode == Mode::kDeterministic && config.tick_ms > 0U &&
                    last_step_us > static_cast<uint64_t>(config.tick_ms) * 1000U) {
        ++overruns;
      }

      steps.fetch_add(1U, std::memory_order_relaxed);
    }

    step_in_progress = false;
    state_cv.notify_all();
  }

  void execute_sync_range(size_t begin_pos, size_t end_pos) {
    for (size_t pos = begin_pos; pos < end_pos; ++pos) {
      if VUNLIKELY (cancelled.load(std::memory_order_acquire)) {
        return;
      }

      invoke_sync_entry(tasks[cached_topo[pos]], config.name);
    }
  }

#ifdef VLINK_ENABLE_COROUTINE
  void execute_coro_entry_blocking(const std::shared_ptr<SchedulerTaskEntry>& entry) {
    if VUNLIKELY (!entry->enabled.load(std::memory_order_acquire)) {
      return;
    }

    ElapsedTimer clock(ElapsedTimer::kMicro);
    clock.start();
    auto done = MemoryResource::make_shared<CoroDoneState>();
    bool failed = false;

    try {
      Co::Task<void> task = entry->co_factory();

      if (!task.valid()) {
        entry->record_run(0U, false);
        return;
      }

      if (!spawn_tracked_coro(
              std::move(task),
              [done](std::exception_ptr ep) {
                std::lock_guard lock(done->mtx);

                if (ep) {
                  done->failed = true;
                }

                done->finished = true;
                done->cv.notify_all();
              },
              entry->priority)) {
        failed = true;
      } else {
        std::unique_lock lock(done->mtx);

        while (!done->finished) {
          if (cancelled.load(std::memory_order_acquire)) {
            failed = true;
            break;
          }

          (void)done->cv.wait_for(lock, std::chrono::milliseconds(20), [&done]() { return done->finished; });
        }

        if (done->failed) {
          failed = true;
        }
      }
    } catch (const std::exception& ex) {
      failed = true;
      VLOG_E("LauncherScheduler[", config.name, "]: Coroutine DAG task '", entry->name, "' threw: ", ex.what());
    }

    entry->record_run(static_cast<uint64_t>(std::max<int64_t>(0, clock.get())), failed);
  }
#endif

  std::shared_ptr<SyncGraph> build_sync_graph_locked() {
    auto graph = std::make_shared<SyncGraph>();
    graph->root = GraphTask::create("step-root", []() {});
    graph->sink = GraphTask::create("step-sink", []() {});
    graph->sink->set_policy(GraphTask::kPolicyWaitAll);
    graph->sync_state = std::make_shared<StepSyncState>();

    if (config.queue == MessageLoop::kPriorityType) {
      graph->root->set_priority(normalize_priority(MessageLoop::kHighestPriority));
      graph->sink->set_priority(normalize_priority(MessageLoop::kHighestPriority));
    }

    const auto& sync_state = graph->sync_state;
    sync_state->scheduler_name = config.name;

    (void)graph->sink->register_status_callback([sync_state](const std::string&, GraphTask::Status status) {
      if (status == GraphTask::kStatusDone || status == GraphTask::kStatusInActive) {
        sync_state->release(status == GraphTask::kStatusDone);
      }
    });

    std::unordered_map<std::string_view, GraphTaskPtr> node_map;
    node_map.reserve(tasks.size());
    graph->nodes.reserve(tasks.size());
    std::unordered_set<std::string_view> has_outgoing;
    has_outgoing.reserve(tasks.size());

    for (const size_t idx : cached_topo) {
      const auto& entry = tasks[idx];
      auto gnode = GraphTask::create(entry->name, [entry, sync_state]() {
        if VLIKELY (sync_state->enter_task()) {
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
        std::unordered_set<std::string_view> added_deps;
        added_deps.reserve(entry->deps.size());

        for (const auto& dep : entry->deps) {
          if (!added_deps.insert(dep).second) {
            continue;
          }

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
        ElapsedTimer clock(ElapsedTimer::kMicro);
        clock.start();
        bool failed = false;

        try {
          Co::Task<void> task = entry->co_factory();

          if (task.valid()) {
            co_await std::move(task);
          }
        } catch (const std::exception& ex) {
          failed = true;
          VLOG_E("LauncherScheduler[", self->config.name, "]: Coroutine DAG task '", entry->name,
                 "' threw: ", ex.what());
        }

        entry->record_run(static_cast<uint64_t>(std::max<int64_t>(0, clock.get())), failed);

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

    if (!self || !self->begin_step_guard(&step_epoch, &graph)) {
      co_return false;
    }

    struct StepRelease final {
      std::weak_ptr<Impl> weak_impl;
      bool ok{false};
      ~StepRelease() {
        auto locked = weak_impl.lock();

        if (locked) {
          locked->end_step_guard(ok);
        }
      }
    } release{self, false};

    if (self->tasks.empty()) {
      release.ok = true;
      co_return true;
    }

    if (graph) {
      auto& sync_state = *graph->sync_state;
      auto prom = std::make_shared<std::promise<bool>>();
      auto fut = prom->get_future();

      sync_state.begin(std::move(prom));
      graph->root->execute(self->loop.get());

      try {
        const bool graph_ok = co_await Co::await_future(*self->loop, std::move(fut));
        release.ok = graph_ok && !self->cancelled.load(std::memory_order_acquire) &&
                     self->run_epoch.load(std::memory_order_acquire) == step_epoch;
      } catch (const std::exception&) {
        release.ok = false;
      }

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

    if (!begin_step_guard(&step_epoch)) {
      return;
    }

    if (tasks.empty()) {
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

    execute_sync_range(0U, cached_topo.size());
    end_step_guard(!cancelled.load(std::memory_order_acquire));
  }

#ifdef VLINK_ENABLE_COROUTINE
  bool spawn_tracked_coro(Co::Task<void> task, LauncherScheduler::CoDoneCallback on_done, uint16_t priority) {
    if VUNLIKELY (!task.valid() || !coro_tracker->acquire()) {
      return false;
    }

    if VUNLIKELY (run_state.load(std::memory_order_acquire) != RunState::kRunning) {
      coro_tracker->release();
      return false;
    }

    LauncherInFlightToken token(coro_tracker);
    CoroTaskHolder holder(std::move(task), std::move(token), std::move(on_done));

    if (config.queue == MessageLoop::kPriorityType) {
      Co::co_spawn_with_priority(*loop, run_held_coroutine(std::move(holder)), normalize_priority(priority));
    } else {
      Co::co_spawn(*loop, run_held_coroutine(std::move(holder)));
    }

    return true;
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
    stopping_thread = std::this_thread::get_id();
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
      self_stop_requested = false;
      stopping_thread = std::thread::id{};

      {
        std::lock_guard glock(graph_mtx);
        old_graph = std::move(cached_sync_graph);
      }

      run_state.store(RunState::kStopped, std::memory_order_release);
      state_cv.notify_all();
    }

    old_graph.reset();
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

  if VUNLIKELY (!launcher_validate_scheduler_cpus(impl_->config, &error)) {
    VLOG_E("LauncherScheduler[", impl_->config.name, "]: ", error);
    return false;
  }

  std::vector<size_t> computed_topo;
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
      std::lock_guard glock(impl_->graph_mtx);

      if (!impl_->tasks.empty()) {
        auto dag = launcher_compute_topological_order(impl_->build_dag_nodes_locked(), "task");

        if VUNLIKELY (!dag.ok) {
          VLOG_E("LauncherScheduler[", impl_->config.name, "]: Invalid DAG: ", dag.error);
          return false;
        }

        computed_topo = std::move(dag.topo_indices);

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
    impl_->cached_topo = std::move(computed_topo);
    impl_->graph_has_coro = has_coro;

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

  std::lock_guard lock(impl_->state_mtx);

  if VUNLIKELY (!begin_future.get() || !start_rollback.owns_start_locked() || !impl_->start_auto_tick_timer()) {
    return false;
  }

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

    if (st == Impl::RunState::kStopping && (on_loop_thread || impl_->stopping_thread == std::this_thread::get_id())) {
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

bool LauncherScheduler::cancel_timer(TimerId id) {
  if (id <= 0) {
    return false;
  }

  std::shared_ptr<TimerSlot> slot;

  {
    std::lock_guard lock(impl_->timer_mtx);
    auto it = impl_->timers.find(id);

    if (it == impl_->timers.end()) {
      return false;
    }

    slot = std::move(it->second);
    impl_->timers.erase(it);
  }

  impl_->reap_retired_timers();
  return impl_->dispose_timer_slot(std::move(slot), kLauncherTimerDrainMs);
}

#ifdef VLINK_ENABLE_COROUTINE
bool LauncherScheduler::co_spawn(Co::Task<void> task, uint16_t priority) {
  return impl_->spawn_tracked_coro(std::move(task), {}, priority);
}

bool LauncherScheduler::co_spawn(Co::Task<void> task, CoDoneCallback&& on_done, uint16_t priority) {
  return impl_->spawn_tracked_coro(std::move(task), std::move(on_done), priority);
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

Co::Task<void> LauncherScheduler::delay_ms(uint32_t ms, uint16_t priority) {
  return delay_ms_with_token(ms, priority, cancellation_token());
}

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
      return true;
    }
  }

  return false;
}

std::vector<LauncherScheduler::TaskStats> LauncherScheduler::task_stats() const {
  std::lock_guard glock(impl_->graph_mtx);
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

  if (!impl_->begin_step_guard(nullptr, &graph)) {
    return false;
  }

  struct StepScopeGuard final {
    Impl& impl;
    bool count_step{false};

    ~StepScopeGuard() { impl.end_step_guard(count_step); }
  } step_guard{*impl_};

  if (impl_->tasks.empty()) {
    step_guard.count_step = true;
    return true;
  }

  if (impl_->loop->is_in_same_thread()) {
    if VUNLIKELY (impl_->graph_has_coro) {
      VLOG_E("LauncherScheduler[", impl_->config.name,
             "]: Synchronous step() on loop thread cannot execute coroutine DAG tasks; use co_step().");
      return false;
    }

    impl_->execute_sync_range(0U, impl_->cached_topo.size());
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

  bool ok = true;
  const size_t total = impl_->cached_topo.size();
  size_t pos = 0U;

  while (pos < total) {
    if VUNLIKELY (impl_->cancelled.load(std::memory_order_acquire)) {
      ok = false;
      break;
    }

#ifdef VLINK_ENABLE_COROUTINE
    const auto& entry = impl_->tasks[impl_->cached_topo[pos]];

    if (is_coroutine_entry(*entry)) {
      impl_->execute_coro_entry_blocking(entry);

      if VUNLIKELY (impl_->cancelled.load(std::memory_order_acquire)) {
        ok = false;
        break;
      }

      ++pos;
      continue;
    }
#endif
    const size_t seg_begin = pos;

    while (pos < total && !is_coroutine_entry(*impl_->tasks[impl_->cached_topo[pos]])) {
      ++pos;
    }

    const size_t seg_end = pos;
    auto fut = impl_->loop->invoke_task([this, seg_begin, seg_end]() -> bool {
      impl_->execute_sync_range(seg_begin, seg_end);
      return !impl_->cancelled.load(std::memory_order_acquire);
    });

    if VUNLIKELY (!fut.valid()) {
      ok = false;
      break;
    }

    bool seg_ok = false;

    try {
      seg_ok = fut.get();
    } catch (const std::future_error&) {
      seg_ok = false;
    }

    if VUNLIKELY (!seg_ok) {
      ok = false;
      break;
    }
  }

  step_guard.count_step = ok;
  return ok;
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

      slot->clear_callback_if_idle();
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
    std::lock_guard lock(impl_->timer_mtx);

    if VUNLIKELY (!impl_->accepting_timers || !is_running() || (owner != nullptr && owner->is_closed())) {
      return 0;
    }

    impl_->ensure_wheel_timer_locked();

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

void LauncherScheduler::cancel_timers_by_owner(const LauncherInFlightTracker& owner) {
  std::vector<std::shared_ptr<TimerSlot>> owned;

  {
    std::lock_guard lock(impl_->timer_mtx);

    for (auto it = impl_->timers.begin(); it != impl_->timers.end();) {
      if (it->second->owner == &owner) {
        it->second->mark_cancelled();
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
struct CancellableDelayResumeState final {
  void set_handle(std::coroutine_handle<> h) {
    std::lock_guard lock(mtx);

    if VLIKELY (!abandoned.load(std::memory_order_acquire)) {
      handle = h;
    }
  }

  std::coroutine_handle<> take_handle() {
    std::lock_guard lock(mtx);
    return std::exchange(handle, {});
  }

  void clear_handle() {
    std::lock_guard lock(mtx);
    handle = {};
  }

  void resume_ready() {
    auto h = take_handle();

    if VLIKELY (h) {
      h.resume();
    }
  }

  void fail_and_resume() {
    failed.store(true, std::memory_order_release);
    auto h = take_handle();

    if VLIKELY (h) {
      h.resume();
    }
  }

  std::mutex mtx;
  std::coroutine_handle<> handle;
  std::atomic<bool> abandoned{false};
  std::atomic<bool> failed{false};
};

static void resume_delay_failed_later(std::shared_ptr<CancellableDelayResumeState> state) {
  Co::detail::register_future_wait(MoveFunction<bool()>([state = std::move(state)]() {
    if VLIKELY (!state->abandoned.load(std::memory_order_acquire)) {
      state->fail_and_resume();
    }

    return true;
  }));
}

static Co::detail::ResumePostResult post_delay_resume(MessageLoop* loop,
                                                      const std::shared_ptr<MessageLoop::AliveState>& alive_state,
                                                      const std::shared_ptr<CancellableDelayResumeState>& state,
                                                      uint16_t priority) {
  return Co::detail::post_callback_if_alive(
      loop, alive_state, MoveFunction<void()>([state]() { state->resume_ready(); }),
      MoveFunction<void()>([state]() mutable { resume_delay_failed_later(std::move(state)); }), priority);
}

struct CancellableDelayAwaiter final {
  MessageLoop* loop{nullptr};
  std::shared_ptr<MessageLoop::AliveState> alive_state;
  std::shared_ptr<CancellableDelayResumeState> state;
  uint32_t ms{0U};
  uint16_t priority{MessageLoop::kNormalPriority};
  CancellationToken token;

  CancellableDelayAwaiter(MessageLoop* l, std::shared_ptr<MessageLoop::AliveState> alive, uint32_t delay_ms,
                          uint16_t prio, CancellationToken tok)
      : loop(l),
        alive_state(std::move(alive)),
        state(MemoryResource::make_shared<CancellableDelayResumeState>()),
        ms(delay_ms),
        priority(prio),
        token(std::move(tok)) {}

  CancellableDelayAwaiter(CancellableDelayAwaiter&&) noexcept = default;
  CancellableDelayAwaiter& operator=(CancellableDelayAwaiter&&) noexcept = default;

  ~CancellableDelayAwaiter() {
    if VLIKELY (state) {
      state->abandoned.store(true, std::memory_order_release);
      state->clear_handle();
    }
  }

  // NOLINTNEXTLINE(readability-convert-member-functions-to-static)
  bool await_ready() const noexcept { return false; }

  void await_suspend(std::coroutine_handle<> handle) {
    if VUNLIKELY (!state) {
      state = MemoryResource::make_shared<CancellableDelayResumeState>();
    }

    state->set_handle(handle);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    MessageLoop* loop_ptr = loop;
    auto loop_alive = alive_state;
    auto resume_state = state;
    const uint16_t resume_priority = priority;
    CancellationToken tok = std::move(token);

    if (ms == 0U || tok.is_cancellation_requested()) {
      const auto immediate = post_delay_resume(loop_ptr, loop_alive, resume_state, resume_priority);

      if VLIKELY (immediate != Co::detail::ResumePostResult::kRetry) {
        return;
      }
    }

    Co::detail::register_future_wait(
        MoveFunction<bool()>([loop_ptr, loop_alive = std::move(loop_alive), resume_state = std::move(resume_state),
                              resume_priority, tok = std::move(tok), deadline, retry_count = 0U]() mutable -> bool {
          if VUNLIKELY (resume_state->abandoned.load(std::memory_order_acquire)) {
            return true;
          }

          if VUNLIKELY (loop_ptr == nullptr || !loop_alive) {
            resume_delay_failed_later(std::move(resume_state));
            return true;
          }

          {
            std::shared_lock lock(loop_alive->mtx);

            if VUNLIKELY (!loop_alive->alive.load(std::memory_order_acquire) || loop_ptr->is_ready_to_quit()) {
              lock.unlock();
              resume_delay_failed_later(std::move(resume_state));
              return true;
            }
          }

          const bool cancelled = tok.is_cancellation_requested();

          if VLIKELY (!cancelled && std::chrono::steady_clock::now() < deadline) {
            return false;
          }

          const auto result = post_delay_resume(loop_ptr, loop_alive, resume_state, resume_priority);

          if VLIKELY (result != Co::detail::ResumePostResult::kRetry) {
            return true;
          }

          if VUNLIKELY (++retry_count >= Co::detail::kMaxResumePostRetry) {
            resume_delay_failed_later(std::move(resume_state));
            return true;
          }

          return false;
        }));
  }

  void await_resume() const {
    if VUNLIKELY (state->failed.load(std::memory_order_acquire)) {
      throw std::runtime_error("vlink::LauncherScheduler::delay_ms: post_task to loop failed");
    }
  }

  VLINK_DISALLOW_COPY_AND_ASSIGN(CancellableDelayAwaiter)
};

static Co::Task<void> make_cancellable_delay_task(MessageLoop* loop, std::shared_ptr<MessageLoop::AliveState> alive,
                                                  uint32_t ms, uint16_t prio, CancellationToken token) {
  co_await CancellableDelayAwaiter{loop, std::move(alive), ms, prio, std::move(token)};
}

Co::Task<void> LauncherScheduler::delay_ms_with_token(uint32_t ms, uint16_t priority, CancellationToken token) {
  MessageLoop* loop_ptr = impl_->loop.get();
  auto alive = (loop_ptr != nullptr) ? loop_ptr->get_alive_state() : nullptr;
  return make_cancellable_delay_task(loop_ptr, std::move(alive), ms, impl_->normalize_priority(priority),
                                     std::move(token));
}

Co::Task<void> LauncherScheduler::exec_delayed(MessageLoop& loop, Schedule::Config config, TaskCallback callback,
                                               CancellationToken token) {
  const uint16_t priority = (config.priority == MessageLoop::kNoPriority)
                                ? static_cast<uint16_t>(MessageLoop::kNormalPriority)
                                : config.priority;
  const int64_t timeout_ms =
      config.schedule_timeout_ms > 0U ? static_cast<int64_t>(config.delay_ms) + config.schedule_timeout_ms : 0;
  const auto submitted = timeout_ms > 0 ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

  co_await CancellableDelayAwaiter{&loop, loop.get_alive_state(), config.delay_ms, priority, token};

  if VUNLIKELY (token.is_cancellation_requested()) {
    co_return;
  }

  auto invoke = [submitted, timeout_ms, token = std::move(token), callback = std::move(callback)]() mutable {
    if VUNLIKELY (token.is_cancellation_requested()) {
      return;
    }

    if (timeout_ms > 0) {
      const auto elapsed = std::chrono::steady_clock::now() - submitted;

      if VUNLIKELY (std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() > timeout_ms) {
        throw std::runtime_error("Coroutine::exec: schedule timeout");
      }
    }

    callback();
  };

  config.delay_ms = 0U;
  config.schedule_timeout_ms = 0U;
  co_await Co::exec(loop, config, std::move(invoke));
}
#endif

}  // namespace vlink
