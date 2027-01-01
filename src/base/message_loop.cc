/*
 * Copyright (C) 2027 by Thun Lu. All rights reserved.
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

#include "./base/message_loop.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <exception>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "./base/clock.h"
#include "./base/condition_variable.h"
#include "./base/logger.h"
#include "./base/memory_pool.h"
#include "./base/memory_resource.h"
#include "./base/mpmc_queue.h"
#include "./base/spin_lock.h"
#include "./base/utils.h"
#include "./private/producer_guard.h"
#include "./private/unordered_dense.h"

#ifdef _WIN32
#include <Windows.h>
#undef min
#undef max
#elif defined(__linux__)
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#if defined(__linux__) && defined(SYS_prctl) && defined(PR_GET_TIMERSLACK) && defined(PR_SET_TIMERSLACK)
#define VLINK_HAS_LINUX_TIMER_SLACK 1
#endif

namespace vlink {

static constexpr size_t kMaxTaskSize = 10000U;
static constexpr size_t kMaxTimerSize = 256U;
static constexpr size_t kMaxPriorityBurst = 8U;
static constexpr uint32_t kEmptyRank = std::numeric_limits<uint16_t>::max();
static constexpr uint32_t kMaxElapsedTime = 0U;
static constexpr int kMaxLockfreePushRetry = 32;
static constexpr int kResetDrainTimeoutMs = 1000;
static constexpr uint32_t kIdleSpinCount = 128U;
static constexpr uint32_t kTimerCheckBatchStride = 64U;
static constexpr int64_t kIdleSpinTimerMarginNs = 100'000;
static constexpr int kTimerAndCallbackOwners = 2;

#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
static constexpr uint32_t kHighPrecisionTimerMs = 10U;

static int64_t linux_prctl(int option, uintptr_t arg2 = 0U) noexcept {
  return static_cast<int64_t>(::syscall(SYS_prctl, static_cast<uintptr_t>(option), arg2, static_cast<uintptr_t>(0U),
                                        static_cast<uintptr_t>(0U), static_cast<uintptr_t>(0U)));
}
#endif

template <typename TypeT, typename TimeT, typename ReturnT>
static ReturnT get_current_time() noexcept {
  const auto& duration = std::chrono::duration_cast<TimeT>(TypeT::now().time_since_epoch());

  return static_cast<ReturnT>(duration.count());
}

template <typename TaskT>
static uint64_t priority_key(const TaskT& task) {
  return (static_cast<uint64_t>(std::get<0>(task)) << 32) | std::get<1>(task);
}

static constexpr auto kPriorityCompare = [](const auto& lhs, const auto& rhs) {
  return priority_key(lhs) > priority_key(rhs);
};

template <typename QueueT>
static QueueT& next_queue(QueueT& droppable, QueueT& protected_queue) {
  if (droppable.empty() || (!protected_queue.empty() && kPriorityCompare(droppable.front(), protected_queue.front()))) {
    return protected_queue;
  }

  return droppable;
}

static uint32_t task_start_time(uint32_t max_elapsed_time) {
  if VUNLIKELY (max_elapsed_time > 0U) {
    return get_current_time<std::chrono::steady_clock, std::chrono::milliseconds, uint32_t>();
  }

  return 0U;
}

template <typename ImplT>
static bool notify_wakeup(ImplT& impl, bool invalidate_timer) {
  if VUNLIKELY (!impl.is_running.load(std::memory_order_acquire) &&
                !impl.manual_spin_waiting.load(std::memory_order_acquire)) {
    return false;
  }

  if (invalidate_timer) {
    impl.timer_deadline_epoch.fetch_add(1U, std::memory_order_release);
  }

  bool expected = false;

  if (!impl.wakeup_pending.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                   std::memory_order_acquire)) {
    return true;
  }

  {
    std::lock_guard lock(impl.mtx);
  }

  impl.cv.notify_one();
  return true;
}

// MessageLoopGlobal
struct MessageLoopGlobal final {
  std::atomic<int> instance_index{0};

  static MessageLoopGlobal& get() {
    static MessageLoopGlobal instance;

    return instance;
  }

 private:
  MessageLoopGlobal() = default;
};

// MessageLoop::Impl
struct MessageLoop::Impl final {  // NOLINT(clang-analyzer-optin.performance.Padding)
  using NormalTaskTuple = std::tuple<uint32_t, bool, MessageLoop::Callback>;
  using LockfreeTaskTuple = std::tuple<uint32_t, MessageLoop::Callback>;
  using PriorityTaskTuple = std::tuple<uint32_t, uint32_t, uint32_t, bool, MessageLoop::Callback>;

  using LockfreeQueue = MpmcQueue<LockfreeTaskTuple>;
#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
  using NormalQueue = std::pmr::deque<NormalTaskTuple>;
  using PriorityQueue = std::pmr::vector<PriorityTaskTuple>;
#else
  using NormalQueue = std::deque<NormalTaskTuple>;
  using PriorityQueue = std::vector<PriorityTaskTuple>;
#endif

  std::atomic_bool is_running{false};
  std::atomic_bool moving_timer_task{false};
  std::atomic_bool manual_spin_waiting{false};
  std::atomic_bool lockfree_needs_reset{false};
  std::atomic_bool sim_lock{false};
  std::atomic<ConsumerState> consumer_state{kIdle};
  std::atomic<QuitMode> quit_mode{kOpen};
  size_t pending_quits{0U};
  alignas(64) std::atomic_bool is_busy{false};
  alignas(64) std::atomic_bool wakeup_pending{false};
  alignas(64) std::atomic_bool lockfree_sleeping{false};
  alignas(64) std::atomic_bool normal_pending{false};
  alignas(64) std::atomic_size_t lockfree_task_count{0U};
  alignas(64) std::atomic_size_t lockfree_producer_count{0U};
  alignas(64) std::atomic_bool reset_waiting{false};
  std::atomic_size_t idle_waiter_atomic{0U};

  std::shared_ptr<MessageLoop::AliveState> alive_state{MemoryResource::make_shared<MessageLoop::AliveState>()};
  std::atomic<std::thread::id> thread_id{std::thread::id{}};

#ifdef _WIN32
  std::unique_ptr<void, decltype(&::CloseHandle)> thread_handle{nullptr, ::CloseHandle};
  std::mutex thread_handle_mtx;
#endif

  std::string name;
  MessageLoop::Type type{MessageLoop::kNormalType};
  std::atomic<MessageLoop::Strategy> strategy{MessageLoop::kOptimizationStrategy};

  uint32_t task_seq{0};
  std::atomic<uint32_t> pending_rank{kEmptyRank};
  size_t idle_waiter_count{0U};
  std::atomic_size_t block_waiter_count{0U};
  std::optional<NormalQueue> normal_queue;
  std::optional<NormalQueue> normal_staging_queue;
  std::optional<LockfreeQueue> lockfree_queue;
  std::optional<PriorityQueue> priority_droppable_queue;
  std::optional<PriorityQueue> priority_protected_queue;
  std::optional<PriorityQueue> priority_droppable_staging_queue;
  std::optional<PriorityQueue> priority_protected_staging_queue;

  MessageLoop::Callback begin_callback;
  MessageLoop::Callback end_callback;
  MessageLoop::Callback idle_callback;
  std::unique_ptr<Callback> delay_wakeup;

  std::thread thread;
  DenseSet<Timer*> timer_set;
  SpinLock spin_once_mtx;
  std::mutex mtx;
  ConditionVariableAny cv;
  ConditionVariable state_cv;
  ConditionVariable capacity_cv;
  Callback notify_quit;
  InFlightGuard* running_timer{nullptr};
  bool normal_sleeping{false};
  bool retry_timer{false};
  alignas(64) std::atomic_bool has_timers{false};
  std::atomic<uint64_t> timer_deadline_epoch{1U};
  uint64_t cached_timer_epoch{0U};
  TimerWaitPlan cached_wait;
#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
  enum TimerSlackState : uint8_t {
    kSlackDefault = 0,
    kSlackTightened = 1,
    kSlackUnsupported = 2,
  };

  uintptr_t saved_timer_slack{0U};
  TimerSlackState timer_slack_state{kSlackDefault};

  void restore_timer_slack() noexcept;
  void sync_timer_slack(bool want_tight) noexcept;
#endif

  [[nodiscard]] bool timer_is_distant() const noexcept;
};

#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
void MessageLoop::Impl::restore_timer_slack() noexcept {
  if VUNLIKELY (timer_slack_state == kSlackTightened) {
    (void)linux_prctl(PR_SET_TIMERSLACK, saved_timer_slack);
    timer_slack_state = kSlackDefault;
  }
}

void MessageLoop::Impl::sync_timer_slack(bool want_tight) noexcept {
  if (want_tight) {
    if VUNLIKELY (timer_slack_state == kSlackDefault && is_running.load(std::memory_order_relaxed)) {
      const int64_t current = linux_prctl(PR_GET_TIMERSLACK);

      if VLIKELY (current > 1 && linux_prctl(PR_SET_TIMERSLACK, static_cast<uintptr_t>(1U)) == 0) {
        saved_timer_slack = static_cast<uintptr_t>(current);
        timer_slack_state = kSlackTightened;
      } else {
        timer_slack_state = kSlackUnsupported;
      }
    }
  } else {
    restore_timer_slack();
  }
}
#endif

bool MessageLoop::Impl::timer_is_distant() const noexcept {
  if VUNLIKELY (cached_timer_epoch != timer_deadline_epoch.load(std::memory_order_acquire)) {
    return false;
  }

  if (cached_wait.kind == kTimerWaitNone) {
    return true;
  }

  const bool logical = sim_lock.load(std::memory_order_acquire);

  if (cached_wait.kind == kTimerWaitImmediate || (logical && cached_wait.clock_epoch != Clock::get_epoch())) {
    return false;
  }

  if VUNLIKELY (cached_wait.kind == kTimerWaitCeiling) {
    return true;
  }

  const auto margin_ns = static_cast<uint64_t>(kIdleSpinTimerMarginNs);

  if VUNLIKELY (cached_wait.deadline_ns <= margin_ns) {
    return false;
  }

  const uint64_t now_ns = logical ? Clock::now_ns() : Clock::steady_now_ns();
  return now_ns < cached_wait.deadline_ns - margin_ns;
}

// MessageLoop::InFlightGuard
struct MessageLoop::InFlightGuard final {
  Timer& timer;
  Impl* owner{nullptr};
  InFlightGuard* previous{nullptr};
  bool block_spin{false};

  explicit InFlightGuard(Timer& target, Impl* impl, bool block) noexcept;

  ~InFlightGuard() noexcept;
};

MessageLoop::InFlightGuard::InFlightGuard(Timer& target, Impl* impl, bool block) noexcept
    : timer(target), owner(impl), block_spin(block) {
  if (owner != nullptr) {
    previous = std::exchange(owner->running_timer, this);
  }
}

MessageLoop::InFlightGuard::~InFlightGuard() noexcept {
  if (owner != nullptr) {
    owner->running_timer = previous;
  }

  timer.end_in_flight();
}

// MessageLoop
MessageLoop::MessageLoop() : impl_(std::make_unique<Impl>()) {
  impl_->name =
      "MessageLoop_" + std::to_string(MessageLoopGlobal::get().instance_index.fetch_add(1, std::memory_order_relaxed));

  MemoryPool::global_instance();

#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
  impl_->normal_queue.emplace(&MemoryResource::global_instance());
#else
  impl_->normal_queue.emplace();
#endif
}

MessageLoop::MessageLoop(Type type) : impl_(std::make_unique<Impl>()) {
  impl_->name =
      "MessageLoop_" + std::to_string(MessageLoopGlobal::get().instance_index.fetch_add(1, std::memory_order_relaxed));
  impl_->type = type;

  MemoryPool::global_instance();

  if (impl_->type == kNormalType) {
#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
    impl_->normal_queue.emplace(&MemoryResource::global_instance());
#else
    impl_->normal_queue.emplace();
#endif
  } else if (impl_->type == kLockfreeType) {
    size_t max_task_size = get_max_task_count();  // NOLINT(clang-analyzer-optin.cplusplus.VirtualCall)
    impl_->lockfree_queue.emplace(max_task_size);
  } else if (impl_->type == kPriorityType) {
#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
    impl_->priority_droppable_queue.emplace(&MemoryResource::global_instance());
    impl_->priority_protected_queue.emplace(&MemoryResource::global_instance());
#else
    impl_->priority_droppable_queue.emplace();
    impl_->priority_protected_queue.emplace();
#endif
  }
}

MessageLoop::~MessageLoop() {
  // NOLINTBEGIN
#ifdef _WIN32
  if VUNLIKELY (Utils::is_terminating()) {
    impl_->alive_state->alive.store(false, std::memory_order_release);
    (void)impl_.release();
    return;
  }
#endif

  do_quit(!impl_->is_running.load(std::memory_order_acquire), false);

#ifdef _WIN32
  if VUNLIKELY (impl_->is_running.load(std::memory_order_acquire)) {
    (void)wait_for_quit(0, false);
  }
#endif

  const bool self_destruct = impl_->thread.joinable() && impl_->thread.get_id() == std::this_thread::get_id();

  if VUNLIKELY (self_destruct) {
    CLOG_E(
        "MessageLoop destroyed from its own loop thread(%s); destroying a loop from one of its own tasks is not "
        "supported.",
        impl_->name.c_str());
  }

  if VUNLIKELY (impl_->is_running.load(std::memory_order_acquire)) {
    CLOG_W("MessageLoop is still running(%s).", impl_->name.c_str());

    if VLIKELY (!self_destruct) {
      wait_for_quit(1000, false);
    }
  }

  if (impl_->thread.joinable()) {
    impl_->thread.join();
  }

  {
    std::lock_guard lock(impl_->alive_state->mtx);
    impl_->alive_state->alive.store(false, std::memory_order_release);
  }

  release_timers(true);
  // NOLINTEND
}

void MessageLoop::set_name(const std::string& name) { impl_->name = name; }

const std::string& MessageLoop::get_name() const { return impl_->name; }

MessageLoop::Type MessageLoop::get_type() const { return impl_->type; }

MessageLoop::Strategy MessageLoop::get_strategy() const { return impl_->strategy.load(std::memory_order_acquire); }

void MessageLoop::set_strategy(Strategy strategy) {
  {
    std::lock_guard lock(impl_->mtx);
    impl_->strategy.store(strategy, std::memory_order_release);
  }

  impl_->capacity_cv.notify_all();
}

void MessageLoop::set_sim_lock(bool enable) noexcept {
  std::unique_lock lock(impl_->mtx);

  if (impl_->sim_lock.exchange(enable, std::memory_order_acq_rel) == enable || impl_->timer_set.empty()) {
    return;
  }

  uint64_t epoch = 0U;
  const auto start_ns = enable ? Clock::sample_now_ns(epoch) : Clock::steady_now_ns();
  const bool simulated = Clock::is_sim_active();
  const auto current_epoch = Clock::get_epoch();

  for (Timer* timer : impl_->timer_set) {
    if (timer->is_active()) {
      const bool restart = simulated || (enable ? epoch : timer->get_clock_epoch()) != current_epoch;
      timer->reanchor_clock(start_ns, enable ? epoch : 0U, restart);
    }
  }

  invalidate_timer_deadline();
  lock.unlock();
  (void)notify_wakeup(*impl_, false);
}

bool MessageLoop::is_sim_lock() const noexcept { return impl_->sim_lock.load(std::memory_order_acquire); }

void MessageLoop::register_begin_handler(Callback&& callback) {
  if VUNLIKELY (impl_->is_running.load(std::memory_order_acquire)) {
    CLOG_E("MessageLoop is running and cannot be registered(%s).", impl_->name.c_str());
    return;
  }

  impl_->begin_callback = std::move(callback);
}

void MessageLoop::register_end_handler(Callback&& callback) {
  if VUNLIKELY (impl_->is_running.load(std::memory_order_acquire)) {
    CLOG_E("MessageLoop is running and cannot be registered(%s).", impl_->name.c_str());
    return;
  }

  impl_->end_callback = std::move(callback);
}

void MessageLoop::register_idle_handler(Callback&& callback) {
  if VUNLIKELY (impl_->is_running.load(std::memory_order_acquire)) {
    CLOG_E("MessageLoop is running and cannot be registered(%s).", impl_->name.c_str());
    return;
  }

  impl_->idle_callback = std::move(callback);
}

bool MessageLoop::run() { return do_run(false); }

bool MessageLoop::async_run() { return do_run(true); }

bool MessageLoop::spin() { return run(); }

bool MessageLoop::spin_once(bool block) {
  const bool same_thread = MessageLoop::is_in_same_thread();

  if VUNLIKELY (same_thread && (impl_->moving_timer_task.load(std::memory_order_relaxed) ||
                                (impl_->running_timer != nullptr && impl_->running_timer->block_spin))) {
    return false;
  }

  std::unique_lock spin_once_lock(impl_->spin_once_mtx, std::try_to_lock);

  if VUNLIKELY (!spin_once_lock.owns_lock()) {
    return false;
  }

  struct ManualSpinGuard final {
    MessageLoop* owner{nullptr};

    ~ManualSpinGuard() {
      if (owner == nullptr) {
        return;
      }

      if VUNLIKELY (owner->impl_->is_busy.load(std::memory_order_acquire)) {
        owner->impl_->normal_staging_queue.reset();
        std::lock_guard lock(owner->impl_->mtx);
        owner->finish_batch(false);
      }

      owner->impl_->thread_id.store({}, std::memory_order_release);
      owner->impl_->consumer_state.store(kIdle, std::memory_order_release);
    }
  };

  ManualSpinGuard manual_spin_guard;

  if (!same_thread) {
    auto expected = kIdle;

    if VUNLIKELY (!impl_->consumer_state.compare_exchange_strong(expected, kSpinning, std::memory_order_acq_rel,
                                                                 std::memory_order_acquire)) {
      CLOG_E("MessageLoop spin_once called from different thread than run/async_run (%s).", impl_->name.c_str());
      return false;
    }

    if VUNLIKELY (impl_->thread_id.load(std::memory_order_acquire) != std::thread::id()) {
      impl_->consumer_state.store(kIdle, std::memory_order_release);
      CLOG_E("MessageLoop spin_once called from different thread than run/async_run (%s).", impl_->name.c_str());
      return false;
    }

    manual_spin_guard.owner = this;
    impl_->thread_id.store(std::this_thread::get_id(), std::memory_order_release);
  }

  bool processed = false;

  if (impl_->type == kNormalType) {
    processed = process_normal_task(block, false);
  } else if (impl_->type == kLockfreeType) {
    processed = process_lockfree_task(block, false);
  } else if (impl_->type == kPriorityType) {
    processed = process_priority_task(block, false);
  }

  return processed && !is_quitting();
}

bool MessageLoop::quit(bool force) { return do_quit(force, true); }

bool MessageLoop::wait_for_quit(int ms, bool check) {
#ifdef _WIN32
  if (thread_exited()) {
    return true;
  }
#endif

  if VUNLIKELY (check && is_in_same_thread()) {
    CLOG_E("MessageLoop wait_for_quit in work thread(%s).", impl_->name.c_str());
    return false;
  }

  std::unique_lock lock(impl_->mtx);

  auto predicate = [this]() -> bool { return !impl_->is_running.load(std::memory_order_acquire); };

  if (ms == Timer::kInfinite) {
    impl_->state_cv.wait(lock, std::move(predicate));
    return true;
  }

  return impl_->state_cv.wait_for(lock, std::chrono::milliseconds(ms), std::move(predicate));
}

bool MessageLoop::post_task(Callback&& callback) { return push_task(std::move(callback), kNoPriority); }

TaskHandle MessageLoop::post_task_handle(Callback&& callback, const PostTaskOptions& options) {
  auto handle = TaskHandle::make_task_handle(options.cancellation_token);

  if VUNLIKELY (handle.state() == TaskExecutionState::kCancelled) {
    return handle;
  }

  if VUNLIKELY (impl_->type == kLockfreeType && options.drop_policy == TaskDropPolicy::kProtected) {
    CLOG_W("MessageLoop: TaskDropPolicy::kProtected is ignored by lock-free queues (%s).", impl_->name.c_str());
  }

  auto tracked = TaskHandle::make_tracked_task(handle, std::move(callback));
  const bool droppable = options.drop_policy == TaskDropPolicy::kDroppable;
  const Submission submission{&handle, &options.cancellation_token};

  if VUNLIKELY (!push_task(std::move(tracked), kNoPriority, droppable, options.overflow_policy, &submission) &&
                !handle.is_done()) {
    TaskHandle::mark_task_rejected(handle);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  return handle;
}

bool MessageLoop::post_task_with_priority(Callback&& callback, uint16_t priority) {
  if VUNLIKELY (priority == kNoPriority) {
    CLOG_E("MessageLoop: Task priority cannot be zero (%s).", impl_->name.c_str());
    return false;
  }

  if VUNLIKELY (impl_->type != kPriorityType) {
    CLOG_E("MessageLoop: Task priority is not supported (%s).", impl_->name.c_str());
    return false;
  }

  return push_task(std::move(callback), priority);
}

TaskHandle MessageLoop::post_task_with_priority_handle(Callback&& callback, uint16_t priority,
                                                       const PostTaskOptions& options) {
  auto handle = TaskHandle::make_task_handle(options.cancellation_token);

  if VUNLIKELY (handle.state() == TaskExecutionState::kCancelled) {
    return handle;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if VUNLIKELY (priority == kNoPriority) {
    CLOG_E("MessageLoop: Task priority cannot be zero (%s).", impl_->name.c_str());
    TaskHandle::mark_task_rejected(handle);
    return handle;
  }

  if VUNLIKELY (impl_->type != kPriorityType) {
    CLOG_E("MessageLoop: Task priority is not supported (%s).", impl_->name.c_str());
    TaskHandle::mark_task_rejected(handle);
    return handle;
  }

  auto tracked = TaskHandle::make_tracked_task(handle, std::move(callback));
  const bool droppable = options.drop_policy == TaskDropPolicy::kDroppable;
  const Submission submission{&handle, &options.cancellation_token};

  if VUNLIKELY (!push_task(std::move(tracked), priority, droppable, options.overflow_policy, &submission) &&
                !handle.is_done()) {
    TaskHandle::mark_task_rejected(handle);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  return handle;
}

void MessageLoop::release_cancelled_timers() { release_timers(false); }

bool MessageLoop::wakeup() { return notify_wakeup(*impl_, true); }

void MessageLoop::reset_lockfree_capacity() {
  if (impl_->type != kLockfreeType) {
    return;
  }

  std::vector<Callback> dropped_tasks;
  auto expected = kIdle;

  if VUNLIKELY (!impl_->consumer_state.compare_exchange_strong(expected, kResetting, std::memory_order_seq_cst,
                                                               std::memory_order_acquire)) {
    CLOG_E("MessageLoop: reset_lockfree_capacity requires an idle consumer (%s).", impl_->name.c_str());
    return;
  }

  struct ResetGuard final {
    Impl& impl;

    ~ResetGuard() noexcept { impl.consumer_state.store(kIdle, std::memory_order_release); }
  };

  ResetGuard reset_guard{*impl_};

  std::unique_lock lock(impl_->mtx);

  impl_->reset_waiting.store(true, std::memory_order_seq_cst);
  const bool drained = impl_->state_cv.wait_for(lock, std::chrono::milliseconds(kResetDrainTimeoutMs), [this]() {
    return impl_->lockfree_producer_count.load(std::memory_order_seq_cst) == 0U;
  });
  impl_->reset_waiting.store(false, std::memory_order_relaxed);

  if VUNLIKELY (!drained || impl_->pending_quits != 0U) {
    lock.unlock();
    CLOG_E("MessageLoop: reset_lockfree_capacity skipped, producer or shutdown active (%s).", impl_->name.c_str());
    return;
  }

  size_t max_task_size = get_max_task_count();
  dropped_tasks.reserve(impl_->lockfree_task_count.load(std::memory_order_acquire));
  Impl::LockfreeTaskTuple task;

  while (impl_->lockfree_queue->try_pop(task)) {
    dropped_tasks.emplace_back(std::move(std::get<1>(task)));
  }

  impl_->lockfree_queue.emplace(max_task_size);
  impl_->lockfree_task_count.store(0U, std::memory_order_release);
  impl_->lockfree_needs_reset.store(false, std::memory_order_release);
  impl_->retry_timer = false;

  if VUNLIKELY (impl_->idle_waiter_count != 0U) {
    impl_->state_cv.notify_all();
  }
}

bool MessageLoop::is_running() const { return impl_->is_running.load(std::memory_order_acquire); }

bool MessageLoop::is_ready_to_quit() const { return is_quitting(); }

bool MessageLoop::is_busy() const { return impl_->is_busy.load(std::memory_order_acquire); }

size_t MessageLoop::get_task_count() const {
  if (impl_->type == kLockfreeType) {
    return impl_->lockfree_task_count.load(std::memory_order_acquire);
  }

  std::lock_guard lock(impl_->mtx);

  if (impl_->type == kNormalType) {
    return impl_->normal_queue->size();
  } else if (impl_->type == kPriorityType) {
    return impl_->priority_droppable_queue->size() + impl_->priority_protected_queue->size();
  }

  return 0;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
}

bool MessageLoop::wait_for_idle(int ms, bool check) {
#ifdef _WIN32
  if (thread_exited()) {
    return true;
  }
#endif

  if VUNLIKELY (check && is_in_same_thread()) {
    CLOG_E("MessageLoop wait_for_idle in work thread(%s).", impl_->name.c_str());
    return false;
  }

  std::unique_lock lock(impl_->mtx);

  auto predicate = [this]() { return is_idle_locked(); };

  struct IdleWaiterGuard final {
    size_t& count;
    std::atomic_size_t& atomic_count;

    explicit IdleWaiterGuard(size_t& c, std::atomic_size_t& ac) noexcept : count(c), atomic_count(ac) {
      ++count;
      atomic_count.fetch_add(1U, std::memory_order_release);
    }

    ~IdleWaiterGuard() noexcept {
      --count;
      atomic_count.fetch_sub(1U, std::memory_order_relaxed);
    }
  };

  IdleWaiterGuard idle_waiter_guard{impl_->idle_waiter_count, impl_->idle_waiter_atomic};

  if (ms == Timer::kInfinite) {
    impl_->state_cv.wait(lock, std::move(predicate));
    return true;
  }

  return impl_->state_cv.wait_for(lock, std::chrono::milliseconds(ms), std::move(predicate));
}

size_t MessageLoop::get_max_task_count() const { return kMaxTaskSize; }

size_t MessageLoop::get_max_timer_count() const { return kMaxTimerSize; }

uint32_t MessageLoop::get_max_elapsed_time() const { return kMaxElapsedTime; }

bool MessageLoop::is_in_same_thread() const {
  return impl_->thread_id.load(std::memory_order_acquire) == std::this_thread::get_id();
}

std::shared_ptr<MessageLoop::AliveState> MessageLoop::get_alive_state() const { return impl_->alive_state; }

void MessageLoop::register_quit_condition(std::mutex& mtx, ConditionVariable& cv) {
  impl_->notify_quit = [&mtx, &cv]() {
    std::lock_guard lock(mtx);
    cv.notify_all();
  };
}

void MessageLoop::register_quit_condition(std::mutex& mtx, ConditionVariableAny& cv) {
  impl_->notify_quit = [&mtx, &cv]() {
    std::lock_guard lock(mtx);
    cv.notify_all();
  };
}

bool MessageLoop::post_untracked_task(Callback&& callback, TaskOverflowPolicy overflow_policy,
                                      TaskDropPolicy drop_policy) {
  if VUNLIKELY (impl_->type == kLockfreeType && drop_policy == TaskDropPolicy::kProtected) {
    CLOG_W("MessageLoop: TaskDropPolicy::kProtected is ignored by lock-free queues (%s).", impl_->name.c_str());
  }

  return push_task(std::move(callback), kNoPriority, drop_policy == TaskDropPolicy::kDroppable, overflow_policy);
}

void MessageLoop::on_begin() {
  if (impl_->begin_callback) {
    impl_->begin_callback();
  }
}

void MessageLoop::on_end() {
  if (impl_->end_callback) {
    impl_->end_callback();
  }
}

void MessageLoop::on_idle() {
  if (impl_->idle_callback) {
    impl_->idle_callback();
  }
}

void MessageLoop::on_task_changed(Callback&& callback, TaskInfo info) {
  try {
    const auto start_time = info.start_time;

    if VUNLIKELY (start_time > 0 && get_max_elapsed_time() > 0) {
      uint32_t elapsed_time =
          get_current_time<std::chrono::steady_clock, std::chrono::milliseconds, uint32_t>() - start_time;

      if VUNLIKELY (elapsed_time > get_max_elapsed_time()) {
        on_task_timeout(std::move(callback), elapsed_time);
        return;
      }
    }

    callback();
  } catch (const std::exception& ex) {
    if (impl_->consumer_state.load(std::memory_order_acquire) != kAsyncRunning) {
      throw;
    }

    CLOG_E("MessageLoop[%s]: task threw: %s.", impl_->name.c_str(), ex.what());
  }
}

// LCOV_EXCL_START GCOVR_EXCL_START
void MessageLoop::on_task_timeout(Callback&& callback, uint32_t elapsed_time) {
  (void)callback;
  CLOG_W("MessageLoop: Task timed out after %ums (%s).", elapsed_time, impl_->name.c_str());
}
// LCOV_EXCL_STOP GCOVR_EXCL_STOP

template <typename PredicateT>
bool MessageLoop::wait_for_work(std::unique_lock<std::mutex>& lock, const TimerWaitPlan& plan, PredicateT&& predicate) {
#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
  impl_->sync_timer_slack(plan.kind == kTimerWaitDeadline && plan.high_precision && !is_sim_lock());
#endif

  if (plan.kind == kTimerWaitNone) {
    impl_->cv.wait(lock, std::forward<PredicateT>(predicate));
    return false;
  }

  if (plan.kind == kTimerWaitDeadline) {
    if VLIKELY (!is_sim_lock()) {
      const auto deadline = std::chrono::steady_clock::time_point(
          std::chrono::ceil<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(plan.deadline_ns)));
      return !impl_->cv.wait_until(lock, deadline, std::forward<PredicateT>(predicate));
    }

    return !Clock::wait_until_ns_capped(impl_->cv, lock, plan.deadline_ns, &plan.clock_epoch,
                                        std::forward<PredicateT>(predicate));
  }

  if (plan.kind == kTimerWaitCeiling) {
    Clock::wait_for_change(impl_->cv, lock, plan.clock_epoch, std::forward<PredicateT>(predicate));
  }

  return false;
}

uint64_t MessageLoop::sample_loop_nano_time(uint64_t& out_epoch, uint64_t* epoch_start_ns) const noexcept {
  if VLIKELY (!is_sim_lock()) {
    out_epoch = 0U;
    return Clock::steady_now_ns();
  }

  return Clock::sample_now_ns(out_epoch, epoch_start_ns);
}

bool MessageLoop::is_quitting(std::memory_order order) const noexcept { return impl_->quit_mode.load(order) != kOpen; }

void MessageLoop::unlock_and_wake_delays(std::unique_lock<std::mutex>& lock) {
  auto wakeup = std::move(impl_->delay_wakeup);
  lock.unlock();

  if (wakeup) {
    (*wakeup)();
  }
}

#ifdef _WIN32
bool MessageLoop::thread_exited() {
  std::lock_guard lock(impl_->thread_handle_mtx);

  if (!impl_->thread_handle || ::WaitForSingleObject(impl_->thread_handle.get(), 0) != WAIT_OBJECT_0) {
    return false;
  }

  const auto state = impl_->consumer_state.load(std::memory_order_acquire);

  if (state != kRunning && state != kAsyncRunning) {
    return false;
  }

  impl_->is_running.store(false, std::memory_order_release);
  impl_->is_busy.store(false, std::memory_order_release);
  impl_->consumer_state.store(kIdle, std::memory_order_release);
  impl_->state_cv.notify_all();
  return true;
}
#endif

bool MessageLoop::do_run(bool asynchronous) {
#ifdef _WIN32
  std::unique_lock thread_handle_lock(impl_->thread_handle_mtx);
#endif

  auto expected = kIdle;
  const auto state = asynchronous ? kAsyncRunning : kRunning;

  if VUNLIKELY (!impl_->consumer_state.compare_exchange_strong(expected, state, std::memory_order_acq_rel,
                                                               std::memory_order_acquire)) {
#ifdef _WIN32
    thread_handle_lock.unlock();
#endif
    CLOG_W("MessageLoop has already run(%s).", impl_->name.c_str());
    return false;
  }

  if (asynchronous && impl_->thread.joinable()) {
    impl_->thread.join();
  }

  {
    std::lock_guard lock(impl_->mtx);

    if VUNLIKELY (impl_->pending_quits != 0U) {
      impl_->consumer_state.store(kIdle, std::memory_order_release);
      return false;
    }

    if (impl_->type == kLockfreeType && impl_->lockfree_needs_reset.exchange(false, std::memory_order_acq_rel)) {
      const auto max_task_count = get_max_task_count();
      impl_->lockfree_queue.emplace(max_task_count);
      impl_->lockfree_task_count.store(0U, std::memory_order_release);
      impl_->retry_timer = false;
    }

    if (is_quitting()) {
      impl_->alive_state->generation.fetch_add(1U, std::memory_order_release);
    }

    impl_->quit_mode.store(kOpen, std::memory_order_release);
    impl_->is_running.store(true, std::memory_order_release);
  }

  if (asynchronous) {
    try {
      impl_->thread = std::thread([this]() { do_consume(); });
    } catch (...) {
      {
        std::unique_lock lock(impl_->mtx);
        impl_->quit_mode.store(kQuit, std::memory_order_release);
        impl_->is_running.store(false, std::memory_order_release);
        impl_->consumer_state.store(kIdle, std::memory_order_release);
        unlock_and_wake_delays(lock);
      }

      impl_->cv.notify_all();
      impl_->state_cv.notify_all();
      impl_->capacity_cv.notify_all();
      throw;
    }
  }

#ifdef _WIN32
  HANDLE handle = nullptr;
  const auto source = Utils::windows_thread_handle(asynchronous ? &impl_->thread : nullptr);
  const BOOL ok =
      ::DuplicateHandle(::GetCurrentProcess(), source, ::GetCurrentProcess(), &handle, SYNCHRONIZE, FALSE, 0);
  impl_->thread_handle.reset(ok != FALSE ? handle : nullptr);
  thread_handle_lock.unlock();
#endif

  if (!asynchronous) {
    do_consume();
  } else if (!impl_->name.empty()) {
    Utils::set_thread_name(impl_->name, &impl_->thread);
  }

  return true;
}

bool MessageLoop::do_quit(bool force, bool notify_quit) {
  {
    std::unique_lock lock(impl_->mtx);

    if VUNLIKELY (!force && (!impl_->is_running.load(std::memory_order_acquire) || is_quitting())) {
      return false;
    }

    ++impl_->pending_quits;
    impl_->quit_mode.store(force ? kForceQuit : kQuit, std::memory_order_seq_cst);
    unlock_and_wake_delays(lock);
  }

  if (notify_quit && impl_->notify_quit) {
    impl_->notify_quit();
  }

  drop_pending_tasks();
  release_cancelled_timers();

  if (impl_->type == kLockfreeType) {
    impl_->lockfree_queue->notify_to_quit();
    impl_->lockfree_needs_reset.store(true, std::memory_order_release);
  }

  {
    std::lock_guard lock(impl_->mtx);
    --impl_->pending_quits;
  }

  impl_->cv.notify_all();
  impl_->state_cv.notify_all();
  impl_->capacity_cv.notify_all();

  return true;
}

void MessageLoop::release_timers(bool destroying) {
  std::vector<Timer*> timers_to_delete;

  {
    std::lock_guard lock(impl_->mtx);

    for (auto iter = impl_->timer_set.begin(); iter != impl_->timer_set.end();) {
      Timer* timer = *iter;

      if (destroying) {
        timer->clear();
      }

      if (timer->is_once_type() && (destroying || timer->is_cancelled())) {
        timers_to_delete.emplace_back(timer);
        iter = impl_->timer_set.erase(iter);
      } else {
        ++iter;
      }
    }

    invalidate_timer_deadline();
    impl_->has_timers.store(!impl_->timer_set.empty(), std::memory_order_release);
  }

  for (auto* timer : timers_to_delete) {
    timer->~Timer();
    MemoryPool::global_instance().deallocate(timer, sizeof(Timer), alignof(Timer));
  }
}

void MessageLoop::update_pending_rank() {
  const auto& queue = next_queue(*impl_->priority_droppable_queue, *impl_->priority_protected_queue);
  impl_->pending_rank.store(queue.empty() ? kEmptyRank : std::get<0>(queue.front()), std::memory_order_release);
}

bool MessageLoop::is_idle_locked() const {
  if (impl_->type == kNormalType) {
    return impl_->normal_queue->empty() && !impl_->is_busy.load(std::memory_order_acquire);
  } else if (impl_->type == kLockfreeType) {
    return impl_->lockfree_task_count.load(std::memory_order_acquire) == 0U &&
           !impl_->is_busy.load(std::memory_order_acquire);
  } else if (impl_->type == kPriorityType) {
    return impl_->priority_droppable_queue->empty() && impl_->priority_protected_queue->empty() &&
           !impl_->is_busy.load(std::memory_order_acquire);
  }

  return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
}

void MessageLoop::finish_batch(bool continuous) {
  if (!continuous && impl_->is_running.load(std::memory_order_acquire)) {
    return;
  }

  impl_->is_busy.store(false, std::memory_order_release);

  if VUNLIKELY (impl_->idle_waiter_count != 0U) {
    impl_->state_cv.notify_all();
  }
}

bool MessageLoop::is_idle_with_workers(const std::atomic_size_t& pending_tasks) const {
  std::lock_guard lock(impl_->mtx);
  return pending_tasks.load(std::memory_order_acquire) == 0U && is_idle_locked();
}

bool MessageLoop::add_timer(Timer* timer) {
  std::unique_lock lock(impl_->mtx);

  if VUNLIKELY (is_quitting() || timer->is_cancelled()) {
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if VUNLIKELY (impl_->timer_set.size() >= get_max_timer_count()) {
    lock.unlock();
    CLOG_W("MessageLoop: Timer is full (%s).", impl_->name.c_str());
    return false;
  }

  if (timer->is_active()) {
    uint64_t cur_epoch = 0U;
    const uint64_t now_ns = sample_loop_nano_time(cur_epoch);
    timer->reanchor_clock(now_ns, cur_epoch);
  }

  const bool inserted = impl_->timer_set.emplace(timer).second;
  invalidate_timer_deadline();
  impl_->has_timers.store(!impl_->timer_set.empty(), std::memory_order_release);
  return inserted;
}

bool MessageLoop::remove_timer(Timer* timer) {
  std::lock_guard lock(impl_->mtx);

  const bool erased = impl_->timer_set.erase(timer) != 0;
  invalidate_timer_deadline();
  impl_->has_timers.store(!impl_->timer_set.empty(), std::memory_order_release);
  return erased;
}

bool MessageLoop::push_task(Callback&& callback, uint16_t priority, bool droppable, TaskOverflowPolicy overflow_policy,
                            const Submission* submission) {
  std::vector<Callback> local_drops;
  auto& dropped_tasks = submission && submission->dropped ? *submission->dropped : local_drops;

  auto is_cancelled = [this, submission](bool report_detach = true) -> bool {
    if (submission == nullptr) {
      return false;
    }

    if (submission->handle != nullptr) {
      return submission->handle->state() == TaskExecutionState::kCancelled;
    }

    if (impl_->alive_state->generation.load(std::memory_order_acquire) != submission->generation ||
        (submission->token && submission->token->is_cancellation_requested())) {
      return true;
    }

    if (submission->attachment_state &&
        (submission->attachment_state->load(std::memory_order_acquire) & submission->detaching_bit) != 0U) {
      *submission->detached = report_detach;
      return true;
    }

    return false;
  };

  auto reject = [submission]() -> bool {
    if (submission && submission->handle && !submission->handle->is_done()) {
      TaskHandle::mark_task_rejected(*submission->handle);
    }

    return false;
  };

  auto blocks_loop_thread = [this, overflow_policy]() -> bool {
    return (overflow_policy == TaskOverflowPolicy::kBlock ||
            impl_->strategy.load(std::memory_order_acquire) == kBlockStrategy) &&
           MessageLoop::is_in_same_thread();
  };

  auto reject_blocking_post = [this, &reject]() {
    CLOG_E("MessageLoop: blocking post from the loop thread would deadlock (%s).", impl_->name.c_str());
    return reject();
  };

  auto wait_for_capacity = [this, &is_cancelled, overflow_policy, submission](auto&& has_capacity) {
    std::unique_lock lock(impl_->mtx);
    const auto strategy = impl_->strategy.load(std::memory_order_acquire);
    const bool block = overflow_policy == TaskOverflowPolicy::kBlock || strategy == kBlockStrategy;

    if (block && MessageLoop::is_in_same_thread()) {
      return;
    }

    auto capacity_available = [this, &is_cancelled, &has_capacity, overflow_policy, strategy]() {
      return is_quitting() || is_cancelled(false) || has_capacity() ||
             (overflow_policy != TaskOverflowPolicy::kBlock &&
              (strategy == kPopStrategy || impl_->strategy.load(std::memory_order_acquire) != strategy));
    };

    impl_->block_waiter_count.fetch_add(1U, std::memory_order_relaxed);

    const bool cancellable =
        submission && (submission->attachment_state || (submission->token && submission->token->valid()));

    if (block && !cancellable && impl_->type != kLockfreeType) {
      impl_->capacity_cv.wait(lock, capacity_available);
    } else {
      (void)impl_->capacity_cv.wait_for(lock, std::chrono::milliseconds(1), capacity_available);
    }

    impl_->block_waiter_count.fetch_sub(1U, std::memory_order_relaxed);
  };

  if VUNLIKELY (is_quitting() ||
                (impl_->moving_timer_task.load(std::memory_order_relaxed) && MessageLoop::is_in_same_thread())) {
    return reject();
  }

  bool is_full = false;
  bool should_notify = false;
  int retry_cnt = 0;

  if (impl_->type == kNormalType) {
    do {
      {
        std::lock_guard lock(impl_->mtx);

        if VUNLIKELY (is_quitting()) {
          return reject();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        if VUNLIKELY (is_cancelled()) {
          return false;
        }

        is_full = impl_->normal_queue->size() >= get_max_task_count();

        if VLIKELY (!is_full) {
          push_normal_task(std::move(callback), droppable);
        } else if (overflow_policy == TaskOverflowPolicy::kReject) {
          return reject();
        } else if (impl_->strategy.load(std::memory_order_acquire) == kPopStrategy &&
                   overflow_policy != TaskOverflowPolicy::kBlock) {
          if (!drop_one_normal_task(dropped_tasks)) {
            return reject();
          }

          push_normal_task(std::move(callback), droppable);

          is_full = false;
        }

        if (!is_full && impl_->normal_sleeping &&
            (impl_->is_running.load(std::memory_order_acquire) ||
             impl_->manual_spin_waiting.load(std::memory_order_acquire)) &&
            !impl_->wakeup_pending.load(std::memory_order_acquire)) {
          impl_->wakeup_pending.store(true, std::memory_order_release);
          should_notify = true;
        }
      }

      if VUNLIKELY (is_full) {
        if VUNLIKELY (blocks_loop_thread()) {
          return reject_blocking_post();
        }

        if (impl_->strategy.load(std::memory_order_acquire) == kOptimizationStrategy &&
            overflow_policy != TaskOverflowPolicy::kBlock && ++retry_cnt > 10) {
          {
            std::lock_guard lock(impl_->mtx);

            if VUNLIKELY (is_quitting()) {
              return reject();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
            }

            if VUNLIKELY (is_cancelled()) {
              return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
            }

            if VUNLIKELY (impl_->normal_queue->size() < get_max_task_count() ||
                          impl_->strategy.load(std::memory_order_acquire) != kOptimizationStrategy) {
              continue;
            }

            if (!drop_one_normal_task(dropped_tasks)) {
              return reject();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
            }

            push_normal_task(std::move(callback), droppable);

            is_full = false;

            if (impl_->normal_sleeping &&
                (impl_->is_running.load(std::memory_order_acquire) ||
                 impl_->manual_spin_waiting.load(std::memory_order_acquire)) &&
                !impl_->wakeup_pending.load(std::memory_order_acquire)) {
              impl_->wakeup_pending.store(true, std::memory_order_release);
              should_notify = true;
            }
          }

          CLOG_W("MessageLoop: Task is full, removed top data (%s).", impl_->name.c_str());
          break;
        }

        if VUNLIKELY (is_cancelled()) {
          return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        wait_for_capacity([this]() { return impl_->normal_queue->size() < get_max_task_count(); });
      }
    } while (is_full);

    if (should_notify) {
      impl_->cv.notify_one();
    }

    return !is_full;
  } else if (impl_->type == kLockfreeType) {
    auto finish_producer = [this, &impl_ref = *impl_](bool last, bool pushed) noexcept {
      if VUNLIKELY (last && (is_quitting(std::memory_order_seq_cst) ||
                             impl_ref.reset_waiting.load(std::memory_order_seq_cst))) {
        std::lock_guard lock(impl_ref.mtx);
        impl_ref.state_cv.notify_all();
      }

      if VUNLIKELY (pushed && impl_ref.lockfree_sleeping.load(std::memory_order_seq_cst)) {
        (void)notify_wakeup(impl_ref, false);
      }
    };

    std::optional<ProducerGuard<decltype(finish_producer)>> producer_guard(
        std::in_place, impl_->lockfree_producer_count, std::move(finish_producer));

    if VUNLIKELY (impl_->consumer_state.load(std::memory_order_seq_cst) == kResetting) {
      return reject();
    }

    auto rollback_lockfree_task = [this]() {
      const size_t prev = impl_->lockfree_task_count.fetch_sub(1U, std::memory_order_acq_rel);

      if VUNLIKELY (impl_->block_waiter_count.load(std::memory_order_relaxed) != 0U) {
        impl_->capacity_cv.notify_one();
      }

      if VUNLIKELY (prev == 1U) {
        std::lock_guard lock(impl_->mtx);

        if (impl_->idle_waiter_count != 0U) {
          impl_->state_cv.notify_all();
        }
      }
    };

    auto push_reserved_lockfree_task = [this, &is_cancelled, &reject, &callback, &rollback_lockfree_task,
                                        &producer_guard, &wait_for_capacity, overflow_policy]() {
      for (;;) {
        if VUNLIKELY (is_quitting(std::memory_order_seq_cst)) {
          rollback_lockfree_task();
          return reject();
        }

        if VUNLIKELY (is_cancelled()) {
          rollback_lockfree_task();
          return false;
        }

        if VLIKELY (push_lockfree_task(std::move(callback))) {
          producer_guard->pushed = true;
          return true;
        }

        if VUNLIKELY (producer_guard->reentered()) {
          rollback_lockfree_task();
          return reject();
        }

        if (overflow_policy == TaskOverflowPolicy::kReject ||
            (overflow_policy != TaskOverflowPolicy::kBlock && get_strategy() != kBlockStrategy) ||
            MessageLoop::is_in_same_thread()) {
          rollback_lockfree_task();
          producer_guard.reset();
          CLOG_E("MessageLoop: Failed to push lockfree task after %d retries (%s).", kMaxLockfreePushRetry,
                 impl_->name.c_str());
          return reject();
        }

        const auto count = impl_->lockfree_task_count.load(std::memory_order_acquire);
        wait_for_capacity(
            [this, count]() { return impl_->lockfree_task_count.load(std::memory_order_acquire) != count; });
      }
    };

    for (;;) {
      if VUNLIKELY (is_quitting(std::memory_order_seq_cst)) {
        return reject();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if VUNLIKELY (is_cancelled()) {
        return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if VLIKELY (reserve_lockfree_task()) {
        return push_reserved_lockfree_task();
      }

      if (overflow_policy == TaskOverflowPolicy::kReject || producer_guard->reentered()) {
        return reject();
      }

      if VUNLIKELY (blocks_loop_thread()) {
        producer_guard.reset();
        return reject_blocking_post();
      }

      const auto strategy = get_strategy();

      if (overflow_policy != TaskOverflowPolicy::kBlock &&
          (strategy == kPopStrategy || (strategy == kOptimizationStrategy && ++retry_cnt > 10))) {
        const auto limit = std::min(get_max_task_count(), impl_->lockfree_queue->capacity());
        const auto start_time = task_start_time(get_max_elapsed_time());

        if VUNLIKELY (is_quitting(std::memory_order_seq_cst)) {
          return reject();
        }

        if VUNLIKELY (is_cancelled()) {
          return false;
        }

        if (!replace_lockfree_task(std::move(callback), dropped_tasks, start_time, limit)) {
          return reserve_lockfree_task() ? push_reserved_lockfree_task() : reject();
        }

        producer_guard->pushed = true;

        if VUNLIKELY (strategy == kOptimizationStrategy) {
          producer_guard.reset();
          CLOG_W("MessageLoop: Task is full, removed top data (%s).", impl_->name.c_str());
        }

        return true;
      }

      wait_for_capacity([this]() {
        const auto max_count = std::min(get_max_task_count(), impl_->lockfree_queue->capacity());
        return impl_->lockfree_task_count.load(std::memory_order_acquire) < max_count;
      });
    }
  } else if (impl_->type == kPriorityType) {
    do {
      {
        std::lock_guard lock(impl_->mtx);

        if VUNLIKELY (is_quitting()) {
          return reject();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        if VUNLIKELY (is_cancelled()) {
          return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        is_full =
            impl_->priority_droppable_queue->size() + impl_->priority_protected_queue->size() >= get_max_task_count();

        if VLIKELY (!is_full) {
          push_priority_task(std::move(callback), priority, droppable);
        } else if (overflow_policy == TaskOverflowPolicy::kReject) {
          return reject();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        } else if (impl_->strategy.load(std::memory_order_acquire) == kPopStrategy &&
                   overflow_policy != TaskOverflowPolicy::kBlock) {
          if (!drop_one_priority_task(dropped_tasks)) {
            return reject();
          }

          push_priority_task(std::move(callback), priority, droppable);

          is_full = false;
        }

        if (!is_full && impl_->normal_sleeping &&
            (impl_->is_running.load(std::memory_order_acquire) ||
             impl_->manual_spin_waiting.load(std::memory_order_acquire)) &&
            !impl_->wakeup_pending.load(std::memory_order_acquire)) {
          impl_->wakeup_pending.store(true, std::memory_order_release);
          should_notify = true;
        }
      }

      if VUNLIKELY (is_full) {
        if VUNLIKELY (blocks_loop_thread()) {
          return reject_blocking_post();
        }

        if (impl_->strategy.load(std::memory_order_acquire) == kOptimizationStrategy &&
            overflow_policy != TaskOverflowPolicy::kBlock && ++retry_cnt > 10) {
          {
            std::lock_guard lock(impl_->mtx);

            if VUNLIKELY (is_quitting()) {
              return reject();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
            }

            if VUNLIKELY (is_cancelled()) {
              return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
            }

            if VUNLIKELY (impl_->priority_droppable_queue->size() + impl_->priority_protected_queue->size() <
                              get_max_task_count() ||
                          impl_->strategy.load(std::memory_order_acquire) != kOptimizationStrategy) {
              continue;
            }

            if (!drop_one_priority_task(dropped_tasks)) {
              return reject();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
            }

            push_priority_task(std::move(callback), priority, droppable);
            is_full = false;

            if (impl_->normal_sleeping &&
                (impl_->is_running.load(std::memory_order_acquire) ||
                 impl_->manual_spin_waiting.load(std::memory_order_acquire)) &&
                !impl_->wakeup_pending.load(std::memory_order_acquire)) {
              impl_->wakeup_pending.store(true, std::memory_order_release);
              should_notify = true;
            }
          }

          CLOG_W("MessageLoop: Task is full, removed top data (%s).", impl_->name.c_str());
          break;
        }

        if VUNLIKELY (is_cancelled()) {
          return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        wait_for_capacity([this]() {
          return impl_->priority_droppable_queue->size() + impl_->priority_protected_queue->size() <
                 get_max_task_count();
        });
      }
    } while (is_full);

    if (should_notify) {
      impl_->cv.notify_one();
    }

    return !is_full;
  }

  return reject();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
}

bool MessageLoop::drop_one_normal_task(std::vector<Callback>& dropped) {
  for (auto iter = impl_->normal_queue->begin(); iter != impl_->normal_queue->end(); ++iter) {
    if (std::get<1>(*iter)) {
      dropped.emplace_back(std::move(std::get<2>(*iter)));
      impl_->normal_queue->erase(iter);

      return true;
    }
  }

  return false;
}

bool MessageLoop::replace_lockfree_task(Callback&& callback, std::vector<Callback>& dropped, uint32_t start_time,
                                        size_t limit) {
  Impl::LockfreeTaskTuple task;

  if (!impl_->lockfree_queue->try_replace(task, std::forward_as_tuple(start_time, std::move(callback)),
                                          impl_->lockfree_task_count, limit)) {
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  dropped.emplace_back(std::move(std::get<1>(task)));

  return true;
}

bool MessageLoop::drop_one_priority_task(std::vector<Callback>& dropped) {
  auto& container = *impl_->priority_droppable_queue;

  if (container.empty()) {
    return false;
  }

  auto victim = container.begin();

  for (auto iter = std::next(container.begin()); iter != container.end(); ++iter) {
    const uint32_t victim_rank = std::get<0>(*victim);
    const uint32_t iter_rank = std::get<0>(*iter);

    if (iter_rank > victim_rank || (iter_rank == victim_rank && std::get<1>(*iter) < std::get<1>(*victim))) {
      victim = iter;
    }
  }

  dropped.emplace_back(std::move(std::get<4>(*victim)));
  container.erase(victim);

  std::make_heap(container.begin(), container.end(), kPriorityCompare);
  update_pending_rank();

  return true;
}

bool MessageLoop::reserve_lockfree_task() {
  const auto max_count = std::min(get_max_task_count(), impl_->lockfree_queue->capacity());
  auto count = impl_->lockfree_task_count.load(std::memory_order_acquire);

  while (count < max_count) {
    if VLIKELY (impl_->lockfree_task_count.compare_exchange_weak(count, count + 1U, std::memory_order_seq_cst,
                                                                 std::memory_order_acquire)) {
      return true;
    }
  }

  return false;
}

void MessageLoop::release_lockfree_task() {
  impl_->lockfree_task_count.fetch_sub(1U, std::memory_order_acq_rel);

  if VUNLIKELY (impl_->block_waiter_count.load(std::memory_order_relaxed) != 0U) {
    impl_->capacity_cv.notify_one();
  }
}

void MessageLoop::push_normal_task(Callback&& callback, bool droppable) {
  const auto start_time = task_start_time(get_max_elapsed_time());

  impl_->normal_queue->emplace_back(start_time, droppable, std::move(callback));
  impl_->normal_pending.store(true, std::memory_order_release);
}

bool MessageLoop::push_lockfree_task(Callback&& callback) {
  const auto start_time = task_start_time(get_max_elapsed_time());

  for (int retry = 0; retry < kMaxLockfreePushRetry; ++retry) {
    if VLIKELY (impl_->lockfree_queue->try_push<Impl::LockfreeQueue::kNoBehavior>(
                    std::forward_as_tuple(start_time, std::move(callback)))) {
      return true;
    }

    Utils::yield_cpu();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  return false;
}

void MessageLoop::push_priority_task(Callback&& callback, uint16_t priority, bool droppable) {
  const auto start_time = task_start_time(get_max_elapsed_time());

  auto& queue = droppable ? *impl_->priority_droppable_queue : *impl_->priority_protected_queue;
  const uint16_t effective_priority = priority == kNoPriority ? static_cast<uint16_t>(kNormalPriority) : priority;
  const uint32_t rank = kEmptyRank - effective_priority;
  queue.emplace_back(rank, impl_->task_seq, start_time, droppable, std::move(callback));
  ++impl_->task_seq;

  const bool update_rank = rank < impl_->pending_rank.load(std::memory_order_relaxed);

  if (queue.size() > 1U && (update_rank || kPriorityCompare(queue[(queue.size() - 2U) / 2U], queue.back()))) {
    std::push_heap(queue.begin(), queue.end(), kPriorityCompare);
  }

  if (update_rank) {
    impl_->pending_rank.store(rank, std::memory_order_release);
  }
}

void MessageLoop::do_consume() {
  std::unique_lock lock(impl_->mtx);

  impl_->is_running.store(true, std::memory_order_release);
  impl_->is_busy.store(true, std::memory_order_release);
  impl_->thread_id.store(std::this_thread::get_id(), std::memory_order_release);
  invalidate_timer_deadline();

  lock.unlock();

  struct RunGuard final {
    MessageLoop& loop;
    bool batches_drained{false};

    ~RunGuard() {
      auto& impl = *loop.impl_;

#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
      impl.restore_timer_slack();
      impl.timer_slack_state = MessageLoop::Impl::kSlackDefault;
#endif

      if VUNLIKELY (!batches_drained) {
        auto expected = kOpen;
        impl.quit_mode.compare_exchange_strong(expected, kUnwinding, std::memory_order_seq_cst);
        impl.alive_state->generation.fetch_add(1U, std::memory_order_release);
        impl.normal_staging_queue.reset();
        impl.priority_droppable_staging_queue.reset();
        impl.priority_protected_staging_queue.reset();
        loop.drop_pending_tasks();
      }

      std::unique_lock state_lock(impl.mtx);
      if VUNLIKELY (!batches_drained) {
        auto expected = kUnwinding;
        impl.quit_mode.compare_exchange_strong(expected, kOpen, std::memory_order_release, std::memory_order_relaxed);
        impl.capacity_cv.notify_all();
      }

      impl.thread_id.store(std::thread::id(), std::memory_order_release);
      impl.is_running.store(false, std::memory_order_release);
      impl.is_busy.store(false, std::memory_order_release);
      impl.consumer_state.store(kIdle, std::memory_order_release);
      impl.state_cv.notify_all();

      if VUNLIKELY (!batches_drained) {
        loop.unlock_and_wake_delays(state_lock);
      }
    }
  };

  RunGuard run_guard{*this};

  on_begin();

  if (impl_->type == kNormalType) {
    while (process_normal_task(true, true)) {
    }
  } else if (impl_->type == kLockfreeType) {
    while (process_lockfree_task(true, true)) {
    }
  } else if (impl_->type == kPriorityType) {
    if (!impl_->priority_droppable_staging_queue.has_value()) {
#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
      impl_->priority_droppable_staging_queue.emplace(&MemoryResource::global_instance());
      impl_->priority_protected_staging_queue.emplace(&MemoryResource::global_instance());
#else
      impl_->priority_droppable_staging_queue.emplace();
      impl_->priority_protected_staging_queue.emplace();
#endif
    }

    while (process_priority_task(true, true)) {
    }
  }

  run_guard.batches_drained = true;
  on_end();
}

bool MessageLoop::process_normal_task(bool block, bool reuse_queue) {
  std::vector<Callback> dropped_tasks;

  std::optional<Impl::NormalQueue> local_queue;
  const bool nested = !reuse_queue && impl_->is_running.load(std::memory_order_acquire);
  auto& staging = nested ? local_queue : impl_->normal_staging_queue;

  if (!staging) {
#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
    staging.emplace(&MemoryResource::global_instance());
#else
    staging.emplace();
#endif
  }

  auto& temp_queue = *staging;

  std::unique_lock lock(impl_->mtx);
  uint32_t burst_batches = 0U;

  while (!is_quitting()) {
    impl_->is_busy.store(true, std::memory_order_release);
    impl_->task_seq = 0;
    temp_queue.swap(impl_->normal_queue.value());
    impl_->normal_pending.store(false, std::memory_order_relaxed);
    const bool had_work = !temp_queue.empty();
    const bool notify_producers = impl_->block_waiter_count.load(std::memory_order_relaxed) != 0U;

    lock.unlock();

    if VUNLIKELY (!dropped_tasks.empty()) {
      dropped_tasks.clear();
    }

    if VUNLIKELY (notify_producers) {
      impl_->capacity_cv.notify_all();
    }

    while (!temp_queue.empty() && impl_->quit_mode.load(std::memory_order_acquire) != kForceQuit) {
      auto& [start_time, droppable, task] = temp_queue.front();
      on_task_changed(std::move(task), {start_time, kNoPriority, droppable});
      temp_queue.pop_front();
    }

    on_idle();

    if (block && reuse_queue && had_work && !impl_->normal_pending.load(std::memory_order_acquire) && !is_quitting() &&
        impl_->idle_waiter_atomic.load(std::memory_order_acquire) == 0U) {
      const bool has_timers = impl_->has_timers.load(std::memory_order_acquire);

      if (!has_timers || (!impl_->wakeup_pending.load(std::memory_order_acquire) && impl_->timer_is_distant())) {
        for (uint32_t spin = 0U; spin < kIdleSpinCount; ++spin) {
          Utils::yield_cpu();

          if (impl_->normal_pending.load(std::memory_order_acquire) ||
              (has_timers && impl_->wakeup_pending.load(std::memory_order_acquire)) || is_quitting() ||
              impl_->idle_waiter_atomic.load(std::memory_order_acquire) != 0U) {
            break;
          }
        }
      }
    }

    lock.lock();

    if VUNLIKELY (is_quitting()) {
      break;
    }

    if (block && reuse_queue && !impl_->normal_queue->empty() && ++burst_batches < kTimerCheckBatchStride &&
        (impl_->timer_set.empty() ||
         (!impl_->wakeup_pending.load(std::memory_order_acquire) && impl_->timer_is_distant()))) {
#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
      if (impl_->timer_set.empty()) {
        impl_->restore_timer_slack();
      }
#endif
      continue;
    }

    burst_batches = 0U;

    if (block) {
      impl_->manual_spin_waiting.store(!impl_->is_running.load(std::memory_order_acquire), std::memory_order_release);
    }

    const uint64_t timer_epoch = impl_->timer_deadline_epoch.load(std::memory_order_acquire);
    const TimerWaitPlan wait_plan =
        impl_->timer_set.empty() ? TimerWaitPlan{} : process_timer_task(lock, dropped_tasks);
    impl_->cached_wait = wait_plan;
    impl_->cached_timer_epoch = impl_->wakeup_pending.load(std::memory_order_acquire) ? 0U : timer_epoch;
#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
    if (impl_->timer_set.empty()) {
      impl_->restore_timer_slack();
    }
#endif

    finish_batch(reuse_queue);

    if (block && (reuse_queue || !had_work)) {
      auto predicate = [this]() -> bool {
        return is_quitting() || !impl_->normal_queue->empty() || impl_->wakeup_pending.load(std::memory_order_acquire);
      };

      bool timed_out = false;

      if (!predicate()) {
        impl_->normal_sleeping = true;
        timed_out = wait_for_work(lock, wait_plan, std::move(predicate));
        impl_->normal_sleeping = false;
      }

      impl_->wakeup_pending.store(false, std::memory_order_release);
      impl_->manual_spin_waiting.store(false, std::memory_order_release);

      if (timed_out && reuse_queue && !is_quitting() && impl_->normal_queue->empty() && !impl_->timer_set.empty()) {
        const uint64_t wake_timer_epoch = impl_->timer_deadline_epoch.load(std::memory_order_acquire);
        impl_->cached_wait = process_timer_task(lock, dropped_tasks);
        impl_->cached_timer_epoch = impl_->wakeup_pending.load(std::memory_order_acquire) ? 0U : wake_timer_epoch;
      }
    } else if (block) {
      impl_->manual_spin_waiting.store(false, std::memory_order_release);
    }

    if (!block || !reuse_queue) {
      return true;
    }
  }

  lock.unlock();
  drop_pending_tasks();
  temp_queue.clear();
  return false;
}

bool MessageLoop::process_lockfree_task(bool block, bool allow_burst) {
  impl_->is_busy.store(true, std::memory_order_release);

  std::vector<Callback> dropped_tasks;
  const bool retry_timer = std::exchange(impl_->retry_timer, false);
  bool had_work = false;
  uint32_t busy_spins = 0U;
  static constexpr uint32_t kMaxLockfreePopYields = 64U;

  while (!is_quitting()) {
    bool end_batch = false;
    uint32_t dispatched = 0U;

    for (;;) {
      Impl::LockfreeTaskTuple temp_task;

      if (!impl_->lockfree_queue->try_pop<Impl::LockfreeQueue::kNoBehavior>(temp_task)) {
        if (block && impl_->lockfree_task_count.load(std::memory_order_acquire) != 0U && !is_quitting()) {
          if (++busy_spins <= kIdleSpinCount) {
            Utils::yield_cpu();
            continue;
          }

          if (busy_spins <= kIdleSpinCount + kMaxLockfreePopYields) {
            std::this_thread::yield();
            continue;
          }

          end_batch = true;
        }

        break;
      }

      busy_spins = 0U;
      had_work = true;
      release_lockfree_task();

      if VUNLIKELY (is_quitting()) {
        end_batch = true;
        break;
      }

      auto&& [start_time, task] = std::move(temp_task);

      on_task_changed(std::move(task), {start_time});

      if VUNLIKELY (++dispatched % kTimerCheckBatchStride == 0U) {
        if (impl_->has_timers.load(std::memory_order_acquire)) {
          if (!allow_burst || retry_timer || impl_->wakeup_pending.load(std::memory_order_acquire) ||
              !impl_->timer_is_distant()) {
            end_batch = impl_->lockfree_task_count.load(std::memory_order_acquire) != 0U;
            break;
          }
#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
        } else {
          impl_->restore_timer_slack();
#endif
        }
      }
    }

    if VUNLIKELY (end_batch || (retry_timer && had_work)) {
      break;
    }

    on_idle();

    if (block && allow_burst && had_work && !is_quitting() &&
        impl_->idle_waiter_atomic.load(std::memory_order_acquire) == 0U) {
      const bool has_timers = impl_->has_timers.load(std::memory_order_acquire);

      if (!has_timers || (!impl_->wakeup_pending.load(std::memory_order_acquire) && impl_->timer_is_distant())) {
        bool woke_by_spin = false;

        for (uint32_t spin = 0U; spin < kIdleSpinCount; ++spin) {
          Utils::yield_cpu();

          if (impl_->lockfree_task_count.load(std::memory_order_acquire) != 0U ||
              (has_timers && impl_->wakeup_pending.load(std::memory_order_acquire)) || is_quitting() ||
              impl_->idle_waiter_atomic.load(std::memory_order_acquire) != 0U) {
            woke_by_spin = impl_->lockfree_task_count.load(std::memory_order_acquire) != 0U && !is_quitting();
            break;
          }
        }

        if (woke_by_spin && (!impl_->has_timers.load(std::memory_order_acquire) ||
                             (!impl_->wakeup_pending.load(std::memory_order_acquire) && impl_->timer_is_distant()))) {
#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
          if (!impl_->has_timers.load(std::memory_order_acquire)) {
            impl_->restore_timer_slack();
          }
#endif
          busy_spins = 0U;
          continue;
        }
      }
    }

    break;
  }

  std::unique_lock lock(impl_->mtx);

  if VUNLIKELY (is_quitting()) {
    lock.unlock();
    drop_pending_tasks();
    return false;
  }

  if (block) {
    impl_->manual_spin_waiting.store(!impl_->is_running.load(std::memory_order_acquire), std::memory_order_release);
  }

  const uint64_t timer_epoch = impl_->timer_deadline_epoch.load(std::memory_order_acquire);
  const TimerWaitPlan wait_plan = impl_->timer_set.empty() ? TimerWaitPlan{} : process_timer_task(lock, dropped_tasks);
  impl_->cached_wait = wait_plan;
  impl_->cached_timer_epoch =
      (impl_->retry_timer || impl_->wakeup_pending.load(std::memory_order_acquire)) ? 0U : timer_epoch;
#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
  if (impl_->timer_set.empty()) {
    impl_->restore_timer_slack();
  }
#endif

  finish_batch(allow_burst);

  if (block && !impl_->retry_timer && (!had_work || (allow_burst && !retry_timer))) {
    auto predicate = [this]() -> bool {
      return is_quitting() || impl_->lockfree_task_count.load(std::memory_order_seq_cst) != 0U ||
             impl_->wakeup_pending.load(std::memory_order_acquire);
    };

    bool timed_out = false;

    if (!predicate()) {
      impl_->lockfree_sleeping.store(true, std::memory_order_seq_cst);

      if (!predicate()) {
        timed_out = wait_for_work(lock, wait_plan, std::move(predicate));
      }

      impl_->lockfree_sleeping.store(false, std::memory_order_release);
    }

    impl_->wakeup_pending.store(false, std::memory_order_release);
    impl_->manual_spin_waiting.store(false, std::memory_order_release);

    if (timed_out && allow_burst && !is_quitting() &&
        impl_->lockfree_task_count.load(std::memory_order_acquire) == 0U && !impl_->timer_set.empty()) {
      const uint64_t wake_timer_epoch = impl_->timer_deadline_epoch.load(std::memory_order_acquire);
      impl_->cached_wait = process_timer_task(lock, dropped_tasks);
      impl_->cached_timer_epoch =
          (impl_->retry_timer || impl_->wakeup_pending.load(std::memory_order_acquire)) ? 0U : wake_timer_epoch;
    }
  } else if (block) {
    impl_->manual_spin_waiting.store(false, std::memory_order_release);
  }

  return true;
}

bool MessageLoop::process_priority_task(bool block, bool reuse_queue) {
  std::vector<Callback> dropped_tasks;

  std::optional<Impl::PriorityQueue> local_queue;
  std::optional<Impl::PriorityQueue> local_protected_queue;

  if (!reuse_queue) {
#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
    static auto& resource = MemoryResource::global_instance();
    local_queue.emplace(&resource);
    local_protected_queue.emplace(&resource);
#else
    local_queue.emplace();
    local_protected_queue.emplace();
#endif
  }

  auto& temp_queue = reuse_queue ? impl_->priority_droppable_staging_queue.value() : local_queue.value();
  auto& temp_protected_queue =
      reuse_queue ? impl_->priority_protected_staging_queue.value() : local_protected_queue.value();

  std::unique_lock lock(impl_->mtx);

  while (!is_quitting()) {
    impl_->is_busy.store(true, std::memory_order_release);
    impl_->task_seq = 0;
    temp_queue.swap(impl_->priority_droppable_queue.value());
    temp_protected_queue.swap(impl_->priority_protected_queue.value());
    impl_->pending_rank.store(kEmptyRank, std::memory_order_release);
    const bool notify_producers = impl_->block_waiter_count.load(std::memory_order_relaxed) != 0U;

    lock.unlock();

    if VUNLIKELY (!dropped_tasks.empty()) {
      dropped_tasks.clear();
    }

    if VUNLIKELY (notify_producers) {
      impl_->capacity_cv.notify_all();
    }

    const auto dispatch = [this](Impl::PriorityTaskTuple& entry) {
      auto& [rank, seq, start_time, droppable, task] = entry;
      on_task_changed(std::move(task), {start_time, static_cast<uint16_t>(kEmptyRank - rank), droppable});
    };

    const size_t batch_size = temp_queue.size() + temp_protected_queue.size();
    const bool had_work = batch_size != 0U;

    size_t budget = reuse_queue ? std::min(batch_size, kMaxPriorityBurst) : 0U;

    while ((!temp_queue.empty() || !temp_protected_queue.empty()) &&
           impl_->quit_mode.load(std::memory_order_acquire) != kForceQuit) {
      auto& selected = next_queue(temp_queue, temp_protected_queue);
      const auto rank = std::get<0>(selected.front());

      if VUNLIKELY (budget != 0U && impl_->pending_rank.load(std::memory_order_acquire) < rank) {
        lock.lock();

        if (!is_quitting() && impl_->pending_rank.load(std::memory_order_relaxed) < rank) {
          auto& incoming = next_queue(*impl_->priority_droppable_queue, *impl_->priority_protected_queue);
          auto entry = std::move(incoming.front());
          std::pop_heap(incoming.begin(), incoming.end(), kPriorityCompare);
          incoming.pop_back();
          update_pending_rank();
          lock.unlock();

          if VUNLIKELY (impl_->block_waiter_count.load(std::memory_order_relaxed) != 0U) {
            impl_->capacity_cv.notify_all();
          }

          --budget;
          dispatch(entry);
          continue;
        }

        lock.unlock();

        if (impl_->quit_mode.load(std::memory_order_acquire) == kForceQuit) {
          break;
        }
      }

      dispatch(selected.front());
      std::pop_heap(selected.begin(), selected.end(), kPriorityCompare);
      selected.pop_back();
    }

    on_idle();

    lock.lock();

    if VUNLIKELY (is_quitting()) {
      break;
    }

    if (block) {
      impl_->manual_spin_waiting.store(!impl_->is_running.load(std::memory_order_acquire), std::memory_order_release);
    }

    const TimerWaitPlan wait_plan =
        impl_->timer_set.empty() ? TimerWaitPlan{} : process_timer_task(lock, dropped_tasks);
#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
    if (impl_->timer_set.empty()) {
      impl_->restore_timer_slack();
    }
#endif

    finish_batch(reuse_queue);

    if (block && (reuse_queue || !had_work)) {
      auto predicate = [this]() -> bool {
        return is_quitting() || !impl_->priority_droppable_queue->empty() ||
               !impl_->priority_protected_queue->empty() || impl_->wakeup_pending.load(std::memory_order_acquire);
      };

      bool timed_out = false;

      if (!predicate()) {
        impl_->normal_sleeping = true;
        timed_out = wait_for_work(lock, wait_plan, std::move(predicate));
        impl_->normal_sleeping = false;
      }

      impl_->wakeup_pending.store(false, std::memory_order_release);
      impl_->manual_spin_waiting.store(false, std::memory_order_release);

      if (timed_out && reuse_queue && !is_quitting() && impl_->priority_droppable_queue->empty() &&
          impl_->priority_protected_queue->empty() && !impl_->timer_set.empty()) {
        (void)process_timer_task(lock, dropped_tasks);
      }
    } else if (block) {
      impl_->manual_spin_waiting.store(false, std::memory_order_release);
    }

    if (!block || !reuse_queue) {
      return true;
    }
  }

  lock.unlock();
  drop_pending_tasks();
  temp_queue.clear();
  temp_protected_queue.clear();
  return false;
}

MessageLoop::TimerWaitPlan MessageLoop::process_timer_task(std::unique_lock<std::mutex>& lock,
                                                           std::vector<Callback>& dropped_tasks) {
  bool dropped = false;
  bool blocked = false;
  bool push_failed = false;
  bool timer_queued = false;
  bool has_current_time = false;
  uint32_t interval = 0U;
  uint64_t start_time = 0U;
  uint64_t processed_invoke_count = 0U;
  uint64_t current_time = 0U;
  uint64_t epoch_start_ns = 0U;
  TimerWaitPlan plan;

  static constexpr uint64_t kMaxU64 = std::numeric_limits<uint64_t>::max();
#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
  const bool track_high_precision = !is_sim_lock();
  bool has_active_high_precision = false;
#endif

  auto record_deadline = [&plan](uint64_t deadline_ns, bool overflowed, bool high_precision = false) {
    if (plan.kind == kTimerWaitImmediate) {
      return;
    }

    if VUNLIKELY (overflowed) {
      if (plan.kind == kTimerWaitNone) {
        plan.kind = kTimerWaitCeiling;
      }

      return;
    }

    if (plan.kind != kTimerWaitDeadline || deadline_ns < plan.deadline_ns) {
      plan.kind = kTimerWaitDeadline;
      plan.deadline_ns = deadline_ns;
#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
      plan.high_precision = high_precision;
    } else if (deadline_ns == plan.deadline_ns && high_precision) {
      plan.high_precision = true;
    }
#else
      (void)high_precision;
    }
#endif
  };

  for (auto iter = impl_->timer_set.begin(); iter != impl_->timer_set.end();) {
    Timer* timer = *iter;

    if (!timer->is_active()) {
      ++iter;
      continue;
    }

    if VUNLIKELY (!timer->has_callback()) {
      timer->stop(true);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      ++iter;             // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      continue;           // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if (!has_current_time) {
      current_time = sample_loop_nano_time(plan.clock_epoch, &epoch_start_ns);
      has_current_time = true;
    }

    if VUNLIKELY (plan.clock_epoch != 0U && timer->get_clock_epoch() != plan.clock_epoch) {
      timer->reanchor_clock(epoch_start_ns, plan.clock_epoch);
    }

    timer->get_timing(interval, start_time, processed_invoke_count);
    const uint64_t interval_u64 = interval == 0 ? Timer::kMinInterval : static_cast<uint64_t>(interval) * 1000'000U;

    if (current_time < start_time ||
        (interval != 0U && processed_invoke_count == 0U && current_time - start_time < interval_u64)) {
      const bool overflowed = start_time > kMaxU64 - interval_u64;
      const uint64_t deadline_ns = overflowed ? kMaxU64 : (start_time + interval_u64);
#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
      const bool high_precision = track_high_precision && (interval <= kHighPrecisionTimerMs || timer->is_strict());
      has_active_high_precision |= high_precision;
      record_deadline(deadline_ns, overflowed, high_precision);
#else
      record_deadline(deadline_ns, overflowed);
#endif

      ++iter;
      continue;
    }

    const uint64_t total_ticks = (current_time - start_time) / interval_u64 + (interval == 0 ? 1U : 0U);
    const uint64_t pending_ticks = total_ticks > processed_invoke_count ? (total_ticks - processed_invoke_count) : 0U;

    if (pending_ticks > 0U) {
      has_current_time = false;
      plan.kind = kTimerWaitImmediate;

      if VUNLIKELY (impl_->running_timer != nullptr && &impl_->running_timer->timer == timer) {
#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
        if (track_high_precision && (interval <= kHighPrecisionTimerMs || timer->is_strict())) {
          has_active_high_precision = true;
        }
#endif
        ++iter;
        continue;
      }

      bool has_erase = false;
      bool capacity_blocked = false;

      const uint64_t timer_generation = timer->get_generation();
      const bool transfer = timer->transfers_callback();
      const bool strict = timer->is_strict();
      const auto make_timer_task = [this, timer, timer_generation, transfer, strict]() -> Callback {
        if (transfer) {
          return timer->take_callback();
        }

        const auto loop_count = timer->get_loop_count();
        const bool skip_overlap = loop_count == Timer::kInfinite && !strict;
        const bool serial_repeat = !skip_overlap && loop_count != 1;

        return [this, timer, alive_flag = timer->get_alive_flag(), timer_generation, skip_overlap, serial_repeat]() {
          if VUNLIKELY (!alive_flag->load(std::memory_order_acquire)) {
            return;
          }

          {
            std::lock_guard timer_lock(impl_->mtx);

            if VUNLIKELY (!alive_flag->load(std::memory_order_acquire) || impl_->timer_set.count(timer) == 0 ||
                          timer->get_generation() != timer_generation) {
              return;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
            }

            if VUNLIKELY (!timer->try_begin_in_flight(skip_overlap)) {
              return;
            }
          }

          const bool block_spin = serial_repeat || (skip_overlap && alive_flag.use_count() > kTimerAndCallbackOwners);
          InFlightGuard in_flight_guard{*timer, MessageLoop::is_in_same_thread() ? impl_.get() : nullptr, block_spin};

          timer->run_callback();
        };
      };

      struct TransferGuard final {
        std::atomic_bool& moving;

        explicit TransferGuard(std::atomic_bool& target) noexcept : moving(target) {
          moving.store(true, std::memory_order_relaxed);
        }

        ~TransferGuard() noexcept { moving.store(false, std::memory_order_relaxed); }
      };

      TransferGuard transfer_guard{impl_->moving_timer_task};

      const bool catch_up =
          strict && is_sim_lock() && (Clock::is_sim_active() || plan.clock_epoch != Clock::get_epoch());
      const uint64_t batch = catch_up ? std::min<uint64_t>(pending_ticks, kTimerCheckBatchStride) : pending_ticks;

      for (uint64_t i = 0U; timer->get_remain_loop_count() != 0 && i < batch; ++i) {
        if VUNLIKELY (transfer && timer->is_cancelled()) {
          dropped_tasks.emplace_back(timer->take_callback());
        } else if (impl_->type == kNormalType) {
          if VUNLIKELY (impl_->normal_queue->size() >= get_max_task_count()) {
            // LCOV_EXCL_START GCOVR_EXCL_START
            if (catch_up) {
              capacity_blocked = true;
              break;
            }

            if (!drop_one_normal_task(dropped_tasks)) {
              blocked = true;
              capacity_blocked = true;
              break;
            }

            dropped = true;
            // LCOV_EXCL_STOP GCOVR_EXCL_STOP
          }

          push_normal_task(make_timer_task());

          ++processed_invoke_count;
        } else if (impl_->type == kLockfreeType) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          bool reserved = reserve_lockfree_task();
          const auto limit = reserved ? 0U : get_max_task_count();

          if VUNLIKELY (!reserved && limit > impl_->lockfree_queue->capacity()) {
            reserved = reserve_lockfree_task();

            if (!reserved) {
              if (!timer_queued) {
                impl_->retry_timer = true;
              }

              capacity_blocked = true;
              break;
            }
          }

          if VUNLIKELY (!reserved && catch_up) {
            capacity_blocked = true;
            break;
          }

          auto task = make_timer_task();

          if VUNLIKELY (!reserved && replace_lockfree_task(std::move(task), dropped_tasks,
                                                           task_start_time(get_max_elapsed_time()), limit)) {
            dropped = true;
          } else if VUNLIKELY (!reserved && !reserve_lockfree_task()) {
            blocked = true;
            capacity_blocked = true;
          } else if VUNLIKELY (!push_lockfree_task(std::move(task))) {
            release_lockfree_task();
            push_failed = true;
            capacity_blocked = true;
          }

          if VUNLIKELY (capacity_blocked) {
            if (transfer) {
              timer->set_callback(std::move(task));
            }

            break;
          }

          timer_queued = true;
          ++processed_invoke_count;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        } else if (impl_->type == kPriorityType) {
          if VUNLIKELY (impl_->priority_droppable_queue->size() + impl_->priority_protected_queue->size() >=
                        get_max_task_count()) {
            // LCOV_EXCL_START GCOVR_EXCL_START
            if (catch_up) {
              capacity_blocked = true;
              break;
            }

            if (!drop_one_priority_task(dropped_tasks)) {
              blocked = true;
              capacity_blocked = true;
              break;
            }

            dropped = true;
            // LCOV_EXCL_STOP GCOVR_EXCL_STOP
          }

          push_priority_task(make_timer_task(), timer->get_priority());

          ++processed_invoke_count;
        }

        if (transfer && timer->is_once_type()) {
          iter = impl_->timer_set.erase(iter);
          impl_->has_timers.store(!impl_->timer_set.empty(), std::memory_order_release);
          timer->~Timer();
          MemoryPool::global_instance().deallocate(timer, sizeof(Timer), alignof(Timer));
          has_erase = true;
          break;
        }

        timer->sub_remain_loop_count();

        if (!strict) {
          break;
        }
      }

      if VUNLIKELY (has_erase) {
        continue;
      }

      if (timer->get_remain_loop_count() == 0) {
        timer->set_invoke_count(processed_invoke_count);
        timer->stop(false);
      } else {
        timer->set_invoke_count(capacity_blocked || strict ? processed_invoke_count : total_ticks);
#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
        if (track_high_precision && (interval <= kHighPrecisionTimerMs || strict)) {
          has_active_high_precision = true;
        }
#endif
      }
    } else {
      const uint64_t next_tick = interval == 0 ? processed_invoke_count : (processed_invoke_count + 1U);
      const bool overflowed = next_tick > (kMaxU64 - start_time) / interval_u64;
      const uint64_t deadline_ns = overflowed ? kMaxU64 : (start_time + next_tick * interval_u64);
#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
      const bool high_precision = track_high_precision && (interval <= kHighPrecisionTimerMs || timer->is_strict());
      has_active_high_precision |= high_precision;
      record_deadline(deadline_ns, overflowed, high_precision);
#else
      record_deadline(deadline_ns, overflowed);
#endif
    }

    ++iter;
  }

  if VUNLIKELY (dropped || blocked || push_failed) {
    lock.unlock();

    if (dropped) {
      CLOG_W("MessageLoop: Timer task is full, removed top data (%s).", impl_->name.c_str());
    }

    if (blocked) {
      CLOG_W("MessageLoop: Timer task is full and no task can be dropped (%s).", impl_->name.c_str());
    }

    if (push_failed) {
      CLOG_E("MessageLoop: Failed to push lockfree task after %d retries (%s).", kMaxLockfreePushRetry,
             impl_->name.c_str());
    }

    lock.lock();
  }

#if defined(VLINK_HAS_LINUX_TIMER_SLACK)
  if (!has_active_high_precision) {
    impl_->restore_timer_slack();
  }
#endif

  return plan;
}

void MessageLoop::drop_pending_tasks() {
#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
  Impl::NormalQueue normal_queue(&MemoryResource::global_instance());
  Impl::PriorityQueue priority_droppable_queue(&MemoryResource::global_instance());
  Impl::PriorityQueue priority_protected_queue(&MemoryResource::global_instance());
#else
  Impl::NormalQueue normal_queue;
  Impl::PriorityQueue priority_droppable_queue;
  Impl::PriorityQueue priority_protected_queue;
#endif

  std::vector<Impl::LockfreeTaskTuple> lockfree_tasks;

  {
    std::unique_lock lock(impl_->mtx);

    if (impl_->type == kNormalType) {
      normal_queue.swap(impl_->normal_queue.value());
      impl_->normal_pending.store(false, std::memory_order_relaxed);
    } else if (impl_->type == kLockfreeType) {
      impl_->state_cv.wait(lock,
                           [this]() { return impl_->lockfree_producer_count.load(std::memory_order_seq_cst) == 0U; });
      lockfree_tasks.reserve(impl_->lockfree_task_count.load(std::memory_order_acquire));
      Impl::LockfreeTaskTuple task;

      while (impl_->lockfree_queue->try_pop<Impl::LockfreeQueue::kNoBehavior>(task)) {
        release_lockfree_task();
        lockfree_tasks.emplace_back(std::move(task));
      }
    } else if (impl_->type == kPriorityType) {
      priority_droppable_queue.swap(impl_->priority_droppable_queue.value());
      priority_protected_queue.swap(impl_->priority_protected_queue.value());
      impl_->pending_rank.store(kEmptyRank, std::memory_order_release);
    }
  }
}

std::unique_lock<std::mutex> MessageLoop::lock_timers() { return std::unique_lock(impl_->mtx); }

void MessageLoop::invalidate_timer_deadline() noexcept {
  impl_->timer_deadline_epoch.fetch_add(1U, std::memory_order_release);
}

void MessageLoop::register_delay_wakeup(Callback&& wakeup) {
  std::lock_guard lock(impl_->mtx);

  if (!impl_->delay_wakeup) {
    impl_->delay_wakeup = std::make_unique<Callback>(std::move(wakeup));
  }
}

}  // namespace vlink
