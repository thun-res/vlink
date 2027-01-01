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

#include "./base/coroutine.h"

#ifdef VLINK_ENABLE_COROUTINE

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "./base/clock.h"
#include "./base/condition_variable.h"
#include "./base/graph_task.h"
#include "./base/logger.h"
#include "./base/memory_pool.h"
#include "./base/memory_resource.h"
#include "./base/message_loop.h"
#include "./base/multi_loop.h"
#include "./base/thread_pool.h"
#include "./base/utils.h"

namespace vlink {

// CoroutineTarget
CoroutineTarget::CoroutineTarget(MessageLoop& target) noexcept
    : loop_(&target),
      alive_(target.get_alive_state()),
      generation_(alive_->generation.load(std::memory_order_acquire)) {}

bool CoroutineTarget::current() const noexcept {
  return alive_->generation.load(std::memory_order_acquire) == generation_;
}

bool CoroutineTarget::open() const {
  std::shared_lock lock(alive_->mtx);
  return open_locked();
}

bool CoroutineTarget::is_sim_lock() const noexcept {
  std::shared_lock lock(alive_->mtx);
  return open_locked() && loop_->is_sim_lock();
}

void CoroutineTarget::register_delay_wakeup(MessageLoop::Callback&& wakeup) const {
  std::shared_lock lock(alive_->mtx);

  if VLIKELY (open_locked()) {
    loop_->register_delay_wakeup(std::move(wakeup));
  }
}

bool CoroutineTarget::submit(MessageLoop::Callback&& callback, uint16_t priority,
                             const CancellationToken& token) const {
  // Release evicted callbacks after unlocking the target's lifetime guard.
  std::vector<MessageLoop::Callback> dropped;
  std::shared_lock lock(alive_->mtx);
  const MessageLoop::Submission submission{nullptr, &token, generation_, &dropped};
  return open_locked() &&
         loop_->push_task(std::move(callback), priority, true, TaskOverflowPolicy::kUseDispatcherStrategy, &submission);
}

bool CoroutineTarget::try_post(MessageLoop::Callback&& callback, uint16_t priority, int worker) const {
  if (worker < 0) {
    return try_submit(callback, priority, worker);
  }

  auto task = MultiLoop::prepare_worker_task(std::move(callback));
  return try_submit(task, priority, worker);
}

void CoroutineTarget::post(MessageLoop::Callback&& callback, uint16_t priority,
                           const std::atomic<std::coroutine_handle<>>* handle) const {
  post(std::move(callback), priority, handle, -1, false);
}

void CoroutineTarget::post(MessageLoop::Callback&& callback, uint16_t priority,
                           const std::atomic<std::coroutine_handle<>>* handle, int worker, bool persistent) const {
  static constexpr uint32_t kMaxResumePostRetry = 30000U;

  const auto submit = [this, priority, handle, worker, persistent](auto& task) {
    if VUNLIKELY (!try_submit(task, priority, worker) && open()) {
      Coroutine::Continuation::register_future_wait(
          [target = *this, task = std::move(task), handle, priority, worker, persistent, retry_count = 0U]() mutable {
            return (handle && !handle->load(std::memory_order_acquire)) || target.try_submit(task, priority, worker) ||
                   !target.open() || (!persistent && ++retry_count >= kMaxResumePostRetry);
          });
    }
  };

  if (worker < 0) {
    submit(callback);
  } else {
    auto task = MultiLoop::prepare_worker_task(std::move(callback));
    submit(task);
  }
}

template <typename TaskT>
bool CoroutineTarget::try_submit(TaskT& task, uint16_t priority, int worker) const {
  std::shared_lock lock(alive_->mtx);

  if VUNLIKELY (!open_locked()) {
    return false;
  }

  if constexpr (std::is_same_v<TaskT, MessageLoop::Callback>) {
    const MessageLoop::Submission submission{nullptr, nullptr, generation_};
    return loop_->push_task(std::move(task), priority, false, TaskOverflowPolicy::kReject, &submission);
  } else {
    auto* multi = dynamic_cast<MultiLoop*>(loop_);
    return multi != nullptr && multi->try_post_worker(static_cast<size_t>(worker), task, priority);
  }
}

bool CoroutineTarget::open_locked() const {
  return alive_->alive.load(std::memory_order_acquire) && !loop_->is_ready_to_quit() && current();
}

namespace Coroutine {  // NOLINT(readability-identifier-naming)

// FutureWaitLoop
class FutureWaitLoop final {
 public:
  static FutureWaitLoop& instance() {
    static FutureWaitLoop holder;
    return holder;
  }

  using SteadyClock = std::chrono::steady_clock;

  struct Signal final {
    std::mutex mtx;
    ConditionVariableAny cv;
    bool changed{false};

    void notify() {
      std::lock_guard lock(mtx);

      if (!changed) {
        changed = true;
        cv.notify_one();
      }
    }
  };

  [[nodiscard]] const std::shared_ptr<Signal>& signal() const noexcept { return signal_; }

  void enqueue(MoveFunction<bool()>&& poll, SteadyClock::time_point deadline = {},
               const uint64_t* logical_deadline_ns = nullptr) {
    if VUNLIKELY (!poll) {
      return;
    }

    std::lock_guard lock(signal_->mtx);

    if VUNLIKELY (stopping_) {
      return;
    }

    const bool interruptible = logical_deadline_ns != nullptr || deadline != SteadyClock::time_point{};
    pending_.push_back({std::move(poll), deadline, logical_deadline_ns, interruptible});

    if (pending_.size() == 1U) {
      signal_->cv.notify_one();
    }
  }

 private:
  struct Wait final {
    MoveFunction<bool()> poll;
    SteadyClock::time_point physical_deadline;
    const uint64_t* logical_deadline_ns{nullptr};
    bool interruptible{false};
  };

  struct WakeSchedule final {
    SteadyClock::time_point physical{SteadyClock::time_point::max()};
    uint64_t logical_ns{0U};
    uint64_t clock_epoch{0U};
    bool has_logical{false};
  };

  FutureWaitLoop() : thread_([this]() { poll_loop(); }) {}

  ~FutureWaitLoop() {
#ifdef _WIN32
    if (Utils::is_terminating()) {
      if (thread_.joinable()) {
        thread_.detach();
      }

      (void)::new (std::nothrow) auto(std::move(pending_));
      return;
    }
#endif

    {
      std::lock_guard lock(signal_->mtx);
      stopping_ = true;
    }

    signal_->cv.notify_one();

    if (thread_.joinable()) {
      thread_.join();
    }
  }

  void poll_loop() {
    std::vector<Wait> active;
    WakeSchedule wake;

    for (;;) {
      size_t check_from = 0U;

      {
        std::unique_lock lock(signal_->mtx);
        auto ready = [this]() { return stopping_ || signal_->changed || !pending_.empty(); };

        if (active.empty()) {
          signal_->cv.wait(lock, [this]() { return stopping_ || !pending_.empty(); });
        } else if (!wake.has_logical) {
          signal_->cv.wait_until(lock, wake.physical, ready);
        } else if VUNLIKELY (wake.logical_ns == 0U) {
          vlink::Clock::wait_for_change(signal_->cv, lock, wake.clock_epoch, ready, wake.physical);
        } else {
          (void)vlink::Clock::wait_until_ns_capped(signal_->cv, lock, wake.logical_ns, &wake.clock_epoch, ready,
                                                   wake.physical);
        }

        if VUNLIKELY (stopping_) {
          return;
        }

        check_from = std::exchange(signal_->changed, false) ? 0U : active.size();

        if (active.empty()) {
          active.swap(pending_);
        } else {
          active.insert(active.end(), std::make_move_iterator(pending_.begin()),
                        std::make_move_iterator(pending_.end()));
          pending_.clear();
        }
      }

      wake = poll_active(active, check_from, wake);
    }
  }

  static WakeSchedule poll_active(std::vector<Wait>& active, size_t check_from, const WakeSchedule& prev_wake) {
    const auto now_phys = SteadyClock::now();
    uint64_t cur_epoch = 0U;
    const uint64_t now_log = prev_wake.has_logical ? vlink::Clock::sample_now_ns(cur_epoch) : 0U;
    const auto logical_due = [now_log, epoch_changed = cur_epoch != prev_wake.clock_epoch](uint64_t deadline_ns) {
      return epoch_changed || (deadline_ns != 0U && now_log >= deadline_ns);
    };
    const bool clock_due =
        now_phys >= prev_wake.physical || (prev_wake.has_logical && logical_due(prev_wake.logical_ns));
    const size_t begin = clock_due ? 0U : check_from;

    auto next = begin == 0U ? WakeSchedule{} : prev_wake;
    next.clock_epoch = cur_epoch;

    size_t remaining = begin;

    for (size_t i = begin; i < active.size(); ++i) {
      auto& item = active[i];

      if (!next.has_logical && !prev_wake.has_logical && item.logical_deadline_ns != nullptr) {
        next.clock_epoch = vlink::Clock::get_epoch();
      }

      bool done = false;
      const bool due = item.logical_deadline_ns != nullptr ? logical_due(*item.logical_deadline_ns)
                                                           : item.physical_deadline <= now_phys;

      try {
        done = (due || (item.interruptible && i >= check_from)) && item.poll();
        // LCOV_EXCL_START GCOVR_EXCL_START
      } catch (const std::exception& e) {
        CLOG_E("FutureWaitLoop: poll closure threw an exception: %s.", e.what());
        done = true;
      } catch (...) {
        CLOG_E("FutureWaitLoop: poll closure threw a non-std exception.");
        done = true;
      }
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP

      if (!done) {
        if (item.logical_deadline_ns != nullptr) {
          next.has_logical = true;

          const auto deadline = *item.logical_deadline_ns;

          if (next.logical_ns == 0U || (deadline != 0U && deadline < next.logical_ns)) {
            next.logical_ns = deadline;
          }
        } else {
          if (item.physical_deadline <= now_phys) {
            item.physical_deadline = now_phys + std::chrono::milliseconds(1);
          }

          next.physical = std::min(next.physical, item.physical_deadline);
        }

        if (remaining != i) {
          active[remaining] = std::move(item);
        }

        ++remaining;
      }
    }

    active.resize(remaining);
    return next;
  }

  std::shared_ptr<Signal> signal_{std::make_shared<Signal>()};
  std::vector<Wait> pending_;
  bool stopping_{false};
  std::thread thread_;
};

// PendingResume
struct PendingResume final {
  explicit PendingResume(const std::shared_ptr<Continuation>& continuation) noexcept : state(continuation) {}

  PendingResume(PendingResume&&) noexcept = default;

  ~PendingResume() {
    if VUNLIKELY (state) {
      Continuation::register_future_wait([state = std::move(state)]() {
        state->resume(false);
        return true;
      });
    }
  }

  void operator()() {
    if VLIKELY (state->target.current()) {
      auto continuation = std::move(state);
      continuation->resume(true);
    }
  }

  std::shared_ptr<Continuation> state;

  VLINK_DISALLOW_COPY_AND_ASSIGN(PendingResume)
};

// GraphAwaiter::State
struct GraphAwaiter::State final : Continuation {
  using Continuation::Continuation;

  std::atomic_bool fired{false};
  std::atomic<uint32_t> id{0U};
};

// LoopAwaiter::State
struct LoopAwaiter::State final : Continuation {
  State(CoroutineTarget&& owner, uint16_t prio, CancellationToken&& cancel, int index) noexcept
      : Continuation(std::move(owner)), token(std::move(cancel)), priority(prio), worker(index) {}

  CancellationToken token;
  std::shared_ptr<FutureWaitLoop::Signal> signal;
  DelayCallback delay_callback;
  uint64_t deadline_ns{0U};
  uint64_t delay_ns{0U};
  uint64_t clock_epoch{0U};
  uint16_t priority{0U};
  int worker{-1};
  bool persistent{false};

  static void post(std::shared_ptr<State> state) {
    if (state->delay_callback) {
      state->delay_callback(false);
    }

    const auto& options = *state;
    Continuation::dispatch(std::move(state), options.priority, options.worker, options.persistent);
  }
};

// PromiseBase
void* PromiseBase::operator new(size_t size) {
  void* ptr = MemoryPool::global_instance().allocate(size);

  if VLIKELY (ptr != nullptr) {
    return ptr;
  }

  throw std::bad_alloc{};  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
}

void PromiseBase::operator delete(void* ptr, size_t size) noexcept {
  if VUNLIKELY (ptr == nullptr) {
    return;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  MemoryPool::global_instance().deallocate(ptr, size);
}

// DetachedTask::promise_type
DetachedTask DetachedTask::promise_type::get_return_object() noexcept {
  return DetachedTask{std::coroutine_handle<promise_type>::from_promise(*this)};
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
std::suspend_never DetachedTask::promise_type::final_suspend() noexcept { return {}; }

void DetachedTask::promise_type::return_void() noexcept {}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
void DetachedTask::promise_type::unhandled_exception() noexcept {
  try {
    throw;
  } catch (const std::exception& e) {
    CLOG_E("DetachedTask: coroutine threw an exception: %s.", e.what());
  } catch (...) {
    CLOG_E("DetachedTask: coroutine threw a non-std exception.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
}

// DetachedTask
DetachedTask::DetachedTask(Handle handle) noexcept : handle_(handle) {}

DetachedTask::DetachedTask(DetachedTask&& other) noexcept : handle_(std::exchange(other.handle_, {})) {}

DetachedTask::~DetachedTask() {
  if (handle_) {
    handle_.destroy();
  }
}

DetachedTask::Handle DetachedTask::release() noexcept { return std::exchange(handle_, {}); }

void DetachedTask::post(const CoroutineTarget& target, uint16_t priority) && {
  target.post(
      [target, owned = std::move(*this)]() mutable {
        if VLIKELY (target.current()) {
          owned.release().resume();
        }
      },
      priority);
}

DetachedTask DetachedTask::run(Task<void> task) { co_await std::move(task); }

// Continuation
Continuation::Continuation(MessageLoop& loop) noexcept : target(loop) {}

Continuation::Continuation(CoroutineTarget&& owner) noexcept : target(std::move(owner)) {}

void Continuation::resume(bool success) {
  const auto continuation = handle.exchange(nullptr, std::memory_order_acq_rel);

  if VLIKELY (continuation) {
    failed = !success;
    continuation.resume();
  }
}

void Continuation::dispatch(std::shared_ptr<Continuation> state, uint16_t priority) {
  dispatch(std::move(state), priority, -1, false);
}

void Continuation::dispatch(std::shared_ptr<Continuation> state, uint16_t priority, int worker, bool persistent) {
  if VLIKELY (state->handle.load(std::memory_order_acquire)) {
    state->target.post(PendingResume(state), priority, &state->handle, worker, persistent);
  }
}

void Continuation::register_future_wait(MoveFunction<bool()>&& poll) {
  FutureWaitLoop::instance().enqueue(std::move(poll));
}

bool Continuation::run_deferred_future(MoveFunction<void()>&& callback) {
  (void)FutureWaitLoop::instance();
  static ThreadPool pool;
  PostTaskOptions options;
  options.drop_policy = TaskDropPolicy::kProtected;
  options.overflow_policy = TaskOverflowPolicy::kReject;

  return pool.post_task_handle(std::move(callback), options).state() != TaskExecutionState::kRejected;
}

// LoopAwaiter
LoopAwaiter::LoopAwaiter(MessageLoop& loop, uint16_t priority, uint32_t ms, CancellationToken token) noexcept
    : state_(MemoryResource::make_shared<State>(CoroutineTarget(loop), priority, std::move(token), -1)), ms_(ms) {}

LoopAwaiter::LoopAwaiter(CoroutineTarget target, uint16_t priority, uint32_t ms, CancellationToken token,
                         int worker) noexcept
    : LoopAwaiter(std::move(target), priority, ms, std::move(token), worker, true) {}

LoopAwaiter::LoopAwaiter(CoroutineTarget target, uint16_t priority, uint32_t ms, CancellationToken token, int worker,
                         bool persistent) noexcept
    : state_(MemoryResource::make_shared<State>(std::move(target), priority, std::move(token), worker)), ms_(ms) {
  state_->persistent = persistent;
}

void LoopAwaiter::set_delay_callback(DelayCallback&& callback) noexcept {
  state_->delay_callback = std::move(callback);
}

LoopAwaiter::LoopAwaiter(LoopAwaiter&&) noexcept = default;

LoopAwaiter::~LoopAwaiter() {
  if VUNLIKELY (state_ && state_->handle.exchange(nullptr, std::memory_order_acq_rel) && state_->signal) {
    state_->signal->notify();
  }
}

void LoopAwaiter::await_suspend(std::coroutine_handle<> handle) {
  auto state = state_;
  state->handle.store(handle, std::memory_order_release);

  if (ms_ == 0U || state->token.is_cancellation_requested()) {
    State::post(std::move(state));
    return;
  }

  auto& worker = FutureWaitLoop::instance();
  state->signal = worker.signal();
  auto wake = [signal = state->signal]() { signal->notify(); };
  state->target.register_delay_wakeup(wake);
  auto cancelled = state->token.register_callback(std::move(wake));

  FutureWaitLoop::SteadyClock::time_point physical_deadline{};
  const uint64_t* logical_deadline = nullptr;

  if (state->target.is_sim_lock()) {
    const uint64_t start_ns = vlink::Clock::sample_now_ns(state->clock_epoch);
    const auto limit = std::numeric_limits<uint64_t>::max();
    state->delay_ns = static_cast<uint64_t>(ms_) * 1'000'000ULL;
    state->deadline_ns = start_ns > limit - state->delay_ns ? 0U : start_ns + state->delay_ns;
    logical_deadline = &state->deadline_ns;
  } else {
    physical_deadline = FutureWaitLoop::SteadyClock::now() + std::chrono::milliseconds(ms_);
  }

  if (state->delay_callback) {
    state->delay_callback(true);
  }

  worker.enqueue(
      [state = std::move(state), cancelled = std::move(cancelled), physical_deadline]() mutable {
        if VUNLIKELY (!state->handle.load(std::memory_order_acquire)) {
          return true;
        }

        bool waiting = false;

        if (state->delay_ns == 0U) {
          waiting = FutureWaitLoop::SteadyClock::now() < physical_deadline;
        } else {
          uint64_t epoch = 0U;
          uint64_t origin_ns = 0U;
          const uint64_t now_ns = vlink::Clock::sample_now_ns(epoch, &origin_ns);

          if VUNLIKELY (epoch != state->clock_epoch) {
            const auto limit = std::numeric_limits<uint64_t>::max();
            state->clock_epoch = epoch;
            state->deadline_ns = origin_ns > limit - state->delay_ns ? 0U : origin_ns + state->delay_ns;
          }

          waiting = state->deadline_ns == 0U || now_ns < state->deadline_ns;
        }

        if (waiting && !state->token.is_cancellation_requested()) {
          if VLIKELY (state->target.open()) {
            return false;
          }

          state->resume(false);
          return true;
        }

        State::post(std::move(state));
        return true;
      },
      physical_deadline, logical_deadline);
}

void LoopAwaiter::await_resume() const {
  if VUNLIKELY (state_->failed) {
    if (!state_->target.open()) {
      throw Exception::OperationCancelled{};
    }

    throw std::runtime_error("vlink::Coroutine: post_task to loop failed");
  }
}

// GraphAwaiter
GraphAwaiter::GraphAwaiter(MessageLoop& loop, GraphTaskPtr graph) noexcept
    : graph_(std::move(graph)), state_(MemoryResource::make_shared<State>(loop)) {}

GraphAwaiter::GraphAwaiter(GraphAwaiter&&) noexcept = default;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

GraphAwaiter& GraphAwaiter::operator=(GraphAwaiter&&) noexcept = default;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

GraphAwaiter::~GraphAwaiter() {
  if VUNLIKELY (!state_) {
    return;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  state_->handle.store(nullptr, std::memory_order_release);

  const uint32_t id = state_->id.load(std::memory_order_acquire);

  if VLIKELY (id != 0 && graph_) {
    (void)graph_->unregister_status_callback(id);
  }
}

bool GraphAwaiter::await_ready() const noexcept {
  if VUNLIKELY (!graph_) {
    return true;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  return graph_->get_status() == GraphTask::kStatusDone;
}

void GraphAwaiter::await_suspend(std::coroutine_handle<> handle) {
  auto graph = graph_;

  std::weak_ptr<GraphTask> weak_graph = graph;

  auto state = state_;

  state->handle.store(handle, std::memory_order_release);

  uint32_t id = graph->register_status_callback(
      [state, weak_graph = std::move(weak_graph)](const std::string& name, GraphTask::Status status) mutable {
        (void)name;

        if VLIKELY (status != GraphTask::kStatusDone) {
          return;
        }

        if VUNLIKELY (!state->handle.load(std::memory_order_acquire)) {
          return;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        bool expected = false;

        if VUNLIKELY (!state->fired.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                            std::memory_order_relaxed)) {
          return;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        uint32_t my_id = state->id.load(std::memory_order_acquire);

        if VLIKELY (my_id != 0) {
          auto locked = weak_graph.lock();

          if VLIKELY (locked) {
            (void)locked->unregister_status_callback(my_id);
          }
        }

        Continuation::dispatch(state);
      });

  state->id.store(id, std::memory_order_release);

  if VUNLIKELY (state->fired.load(std::memory_order_acquire)) {
    graph->unregister_status_callback(id);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

    return;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if VUNLIKELY (graph->get_status() == GraphTask::kStatusDone) {
    // LCOV_EXCL_START GCOVR_EXCL_START
    bool expected = false;

    if VLIKELY (state->fired.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                     std::memory_order_relaxed)) {
      graph->unregister_status_callback(id);

      Continuation::dispatch(std::move(state));
    }
    // LCOV_EXCL_STOP GCOVR_EXCL_STOP
  }
}

void GraphAwaiter::await_resume() const {
  if VUNLIKELY (state_ && state_->failed) {
    throw Exception::OperationCancelled{};
  }
}

LoopAwaiter schedule(MessageLoop& loop, uint16_t priority) noexcept { return {loop, priority}; }

LoopAwaiter yield(MessageLoop& loop, uint16_t priority) noexcept { return {loop, priority}; }

LoopAwaiter delay_ms(MessageLoop& loop, uint32_t ms, uint16_t priority, CancellationToken token) noexcept {
  return {loop, priority, ms, std::move(token)};
}

void co_spawn(MessageLoop& loop, Task<void>&& task) { co_spawn_with_priority(loop, std::move(task), 0); }

void co_spawn_with_priority(MessageLoop& loop, Task<void>&& task, uint16_t priority) {
  DetachedTask::run(std::move(task)).post(CoroutineTarget(loop), priority);
}

GraphAwaiter await_graph(MessageLoop& loop, GraphTaskPtr graph) {
  if VUNLIKELY (!graph) {
    throw std::invalid_argument("vlink::Coroutine::await_graph: graph must not be null");
  }

  return GraphAwaiter{loop, std::move(graph)};
}

// TaskGroup
TaskGroup::TaskGroup(MessageLoop& loop, size_t count, const char* abort_message) noexcept
    : Continuation(loop), remaining_(count + 1U), abort_message_(abort_message) {}

Task<void> when_all(MessageLoop& loop, std::vector<Task<void>> tasks) {
  if VUNLIKELY (tasks.empty()) {
    co_return;
  }

  auto group = MemoryResource::make_shared<TaskGroup>(loop, tasks.size(),
                                                      "vlink::Coroutine::when_all: sub-task aborted before completion");

  for (auto& task : tasks) {
    TaskGroup::start(std::move(task), 0U, group);
  }

  co_await TaskGroup::Join{group};

  if VUNLIKELY (group->error) {
    std::rethrow_exception(group->error);
  }
}

Task<size_t> when_any(MessageLoop& loop, std::vector<Task<void>> tasks) {
  if VUNLIKELY (tasks.empty()) {
    throw std::invalid_argument("vlink::Coroutine::when_any: tasks must not be empty");
  }

  struct State final : TaskGroup {
    using TaskGroup::TaskGroup;

    void complete(size_t index) {
      size_t expected = SIZE_MAX;
      winner.compare_exchange_strong(expected, index, std::memory_order_relaxed);
    }

    std::atomic<size_t> winner{SIZE_MAX};
  };

  auto group = MemoryResource::make_shared<State>(loop, tasks.size(),
                                                  "vlink::Coroutine::when_any: sub-task aborted before completion");

  for (size_t i = 0; i < tasks.size(); ++i) {
    TaskGroup::start(std::move(tasks[i]), i, group);
  }

  co_await TaskGroup::Join{group};

  const size_t winner = group->winner.load(std::memory_order_relaxed);

  if VUNLIKELY (winner == SIZE_MAX) {
    std::rethrow_exception(group->error);
  }

  co_return winner;
}

Task<void> sequence(MessageLoop& loop, std::vector<Task<void>> tasks) {
  std::optional<CoroutineTarget> target;
  std::shared_ptr<MessageLoop::AliveState> alive;
  std::thread::id loop_thread_id;
  std::exception_ptr error;

  for (auto& task : tasks) {
    if VUNLIKELY (!task.valid()) {
      continue;
    }

    if (!target.has_value()) {
      target.emplace(loop);
      alive = loop.get_alive_state();
      co_await schedule(loop);
      loop_thread_id = std::this_thread::get_id();
    } else if (std::this_thread::get_id() != loop_thread_id) {
      if VUNLIKELY (!target->open()) {
        throw Exception::OperationCancelled{};
      }

      co_await LoopAwaiter(*target, 0U, 0U, {}, -1, false);
      loop_thread_id = std::this_thread::get_id();
    } else if VUNLIKELY (!target->open()) {
      throw Exception::OperationCancelled{};
    }

    if VUNLIKELY (!alive->alive.load(std::memory_order_acquire) || !target->current()) {
      throw Exception::OperationCancelled{};
    }

    Task<void> current = std::move(task);

    try {
      co_await current;
    } catch (...) {
      error = std::current_exception();
      break;
    }
  }

  if (target.has_value() && std::this_thread::get_id() != loop_thread_id) {
    if VUNLIKELY (!target->open()) {
      throw Exception::OperationCancelled{};
    }

    co_await LoopAwaiter(*target, 0U, 0U, {}, -1, false);
    loop_thread_id = std::this_thread::get_id();
  }

  if VUNLIKELY (error) {
    std::rethrow_exception(error);
  }

  if VUNLIKELY (target.has_value() && !target->open()) {
    throw Exception::OperationCancelled{};
  }
}

}  // namespace Coroutine

}  // namespace vlink

#endif  // VLINK_ENABLE_COROUTINE
