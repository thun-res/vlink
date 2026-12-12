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

#include "./base/message_loop.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "./base/condition_variable.h"
#include "./base/logger.h"
#include "./base/memory_pool.h"
#include "./base/memory_resource.h"
#include "./base/mpmc_queue.h"
#include "./base/utils.h"

#ifdef _WIN32
#include <Windows.h>
#undef min
#undef max
#endif

namespace vlink {

static constexpr size_t kMaxTaskSize = 10000U;
static constexpr size_t kMaxTimerSize = 100U;
static constexpr size_t kMaxPriorityBurst = 8U;
static constexpr uint32_t kEmptyRank = std::numeric_limits<uint16_t>::max();
static constexpr uint32_t kMaxElapsedTime = 0U;
static constexpr int kMaxLockfreePushRetry = 32;
static constexpr int kResetDrainTimeoutMs = 1000;
static constexpr uint32_t kIdleSpinCount = 128U;
static constexpr uint32_t kTimerCheckBatchStride = 64U;

template <typename TypeT, typename TimeT, typename ReturnT>
static ReturnT get_current_time() noexcept {
  const auto& duration = std::chrono::duration_cast<TimeT>(TypeT::now().time_since_epoch());

  return static_cast<ReturnT>(duration.count());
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
  std::atomic<uint8_t> consumer_state{0U};
  std::atomic_bool quit_flag{false};
  std::atomic_bool force_quit_flag{false};
  alignas(64) std::atomic_bool is_busy{false};
  alignas(64) std::atomic_bool wakeup_pending{false};
  alignas(64) std::atomic_bool lockfree_sleeping{false};
  alignas(64) std::atomic_bool normal_pending{false};
  std::atomic_bool manual_spin_waiting{false};
  std::atomic_bool lockfree_needs_reset{false};
  alignas(64) std::atomic_size_t lockfree_task_count{0U};
  alignas(64) std::atomic_size_t lockfree_producer_count{0U};
  std::atomic_size_t idle_waiter_atomic{0U};

  std::shared_ptr<MessageLoop::AliveState> alive_state{MemoryResource::make_shared<MessageLoop::AliveState>()};
  std::atomic<std::thread::id> thread_id{std::thread::id{}};

#ifdef _WIN32
  std::atomic<HANDLE> thread_handle{nullptr};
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

  std::thread thread;
  std::unordered_set<Timer*> timer_set;
  std::atomic_bool has_timers{false};
  std::optional<std::chrono::steady_clock::time_point> next_timer_deadline;
  std::mutex spin_once_mtx;
  std::mutex mtx;
  ConditionVariable cv;
  ConditionVariable state_cv;
  ConditionVariable capacity_cv;
  std::mutex* quit_mtx{nullptr};
  ConditionVariable* quit_cv{nullptr};
  bool normal_sleeping{false};
};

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

  do_quit(!impl_->is_running.load(std::memory_order_acquire), nullptr);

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

#ifdef _WIN32
  {
    std::lock_guard lock(impl_->thread_handle_mtx);
    HANDLE thread_handle = impl_->thread_handle.exchange(nullptr, std::memory_order_acq_rel);

    if (thread_handle != nullptr) {
      ::CloseHandle(thread_handle);
    }
  }
#endif

  std::vector<Timer*> timers_to_delete;

  {
    std::unique_lock lock(impl_->mtx);

    for (auto iter = impl_->timer_set.begin(); iter != impl_->timer_set.end();) {
      Timer* timer = *iter;
      timer->clear();

      if (timer->is_once_type()) {
        timers_to_delete.emplace_back(timer);
        iter = impl_->timer_set.erase(iter);
      } else {
        ++iter;
      }
    }

    impl_->has_timers.store(!impl_->timer_set.empty(), std::memory_order_release);
  }

  for (auto* timer : timers_to_delete) {
    timer->~Timer();
    MemoryPool::global_instance().deallocate(timer, sizeof(Timer), alignof(Timer));
  }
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

bool MessageLoop::run() {
#ifdef _WIN32
  std::unique_lock thread_handle_lock(impl_->thread_handle_mtx);
#endif

  uint8_t expected = 0U;

  if VUNLIKELY (!impl_->consumer_state.compare_exchange_strong(expected, 1U, std::memory_order_acq_rel,
                                                               std::memory_order_acquire)) {
#ifdef _WIN32
    thread_handle_lock.unlock();
#endif
    CLOG_W("MessageLoop has already run(%s).", impl_->name.c_str());  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return false;                                                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  impl_->is_running.store(true, std::memory_order_release);

#ifdef _WIN32
  HANDLE old_thread_handle = impl_->thread_handle.exchange(nullptr, std::memory_order_acq_rel);

  if (old_thread_handle != nullptr) {
    ::CloseHandle(old_thread_handle);
  }

  HANDLE thread_handle = nullptr;

  if (::DuplicateHandle(::GetCurrentProcess(), ::GetCurrentThread(), ::GetCurrentProcess(), &thread_handle, SYNCHRONIZE,
                        FALSE, 0) != FALSE) {
    impl_->thread_handle.store(thread_handle, std::memory_order_release);
  }

  thread_handle_lock.unlock();
#endif

  if (impl_->type == kLockfreeType && impl_->lockfree_needs_reset.exchange(false, std::memory_order_acq_rel)) {
    // LCOV_EXCL_START GCOVR_EXCL_START
    std::lock_guard lock(impl_->mtx);
    const auto max_task_count = get_max_task_count();
    impl_->lockfree_queue.emplace(max_task_count);
    impl_->lockfree_task_count.store(0U, std::memory_order_release);
  }
  // LCOV_EXCL_STOP GCOVR_EXCL_STOP

  impl_->quit_flag.store(false, std::memory_order_release);
  impl_->force_quit_flag.store(false, std::memory_order_release);

  do_consume();

  return true;
}

bool MessageLoop::async_run() {
#ifdef _WIN32
  std::unique_lock thread_handle_lock(impl_->thread_handle_mtx);
#endif

  uint8_t expected = 0U;

  if VUNLIKELY (!impl_->consumer_state.compare_exchange_strong(expected, 1U, std::memory_order_acq_rel,
                                                               std::memory_order_acquire)) {
#ifdef _WIN32
    thread_handle_lock.unlock();
#endif
    CLOG_W("MessageLoop has already run(%s).", impl_->name.c_str());
    return false;
  }

  impl_->is_running.store(true, std::memory_order_release);

  if (impl_->thread.joinable()) {
    impl_->thread.join();
  }

#ifdef _WIN32
  HANDLE old_thread_handle = impl_->thread_handle.exchange(nullptr, std::memory_order_acq_rel);

  if (old_thread_handle != nullptr) {
    ::CloseHandle(old_thread_handle);
  }
#endif

  if (impl_->type == kLockfreeType && impl_->lockfree_needs_reset.exchange(false, std::memory_order_acq_rel)) {
    std::lock_guard lock(impl_->mtx);
    const auto max_task_count = get_max_task_count();
    impl_->lockfree_queue.emplace(max_task_count);
    impl_->lockfree_task_count.store(0U, std::memory_order_release);
  }

  impl_->quit_flag.store(false, std::memory_order_release);
  impl_->force_quit_flag.store(false, std::memory_order_release);

  try {
    impl_->thread = std::thread([this]() { do_consume(); });
  } catch (...) {
    {
      std::lock_guard lock(impl_->mtx);
      impl_->quit_flag.store(true, std::memory_order_release);
      impl_->is_running.store(false, std::memory_order_release);
      impl_->consumer_state.store(0U, std::memory_order_release);
    }

    impl_->cv.notify_all();
    impl_->state_cv.notify_all();
    impl_->capacity_cv.notify_all();
    throw;
  }

#ifdef _WIN32
  HANDLE thread_handle = nullptr;

  if (::DuplicateHandle(::GetCurrentProcess(), reinterpret_cast<HANDLE>(impl_->thread.native_handle()),
                        ::GetCurrentProcess(), &thread_handle, SYNCHRONIZE, FALSE, 0) != FALSE) {
    HANDLE expected_thread_handle = nullptr;

    if (!impl_->thread_handle.compare_exchange_strong(expected_thread_handle, thread_handle, std::memory_order_acq_rel,
                                                      std::memory_order_acquire)) {
      ::CloseHandle(thread_handle);
    }
  }

  thread_handle_lock.unlock();
#endif

  if (!impl_->name.empty()) {
    Utils::set_thread_name(impl_->name, &impl_->thread);
  }

  return true;
}

bool MessageLoop::spin() { return run(); }

bool MessageLoop::spin_once(bool block) {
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
        std::lock_guard lock(owner->impl_->mtx);
        owner->finish_batch(false);
      }

      owner->impl_->consumer_state.store(0U, std::memory_order_release);
    }
  } guard;

  if (!MessageLoop::is_in_same_thread()) {
    uint8_t expected = 0U;

    if VUNLIKELY (!impl_->consumer_state.compare_exchange_strong(expected, 2U, std::memory_order_acq_rel,
                                                                 std::memory_order_acquire)) {
      CLOG_E("MessageLoop spin_once called from different thread than run/async_run (%s).", impl_->name.c_str());
      return false;
    }

    if VUNLIKELY (impl_->thread_id.load(std::memory_order_acquire) != std::thread::id()) {
      impl_->consumer_state.store(0U, std::memory_order_release);
      CLOG_E("MessageLoop spin_once called from different thread than run/async_run (%s).", impl_->name.c_str());
      return false;
    }

    guard.owner = this;
  }

  if (impl_->type == kNormalType) {
    return process_normal_task(block, false);
  } else if (impl_->type == kLockfreeType) {
    return process_lockfree_task(block, false);
  } else if (impl_->type == kPriorityType) {
    return process_priority_task(block, false);
  } else {
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }
}

bool MessageLoop::quit(bool force) { return do_quit(force, impl_->quit_cv); }

bool MessageLoop::wait_for_quit(int ms, bool check) {
#ifdef _WIN32
  {
    std::lock_guard lock(impl_->thread_handle_mtx);
    HANDLE thread_handle = impl_->thread_handle.load(std::memory_order_acquire);

    if (thread_handle != nullptr && ::WaitForSingleObject(thread_handle, 0) == WAIT_OBJECT_0) {
      impl_->is_running.store(false, std::memory_order_release);
      uint8_t expected_state = 1U;
      impl_->consumer_state.compare_exchange_strong(expected_state, 0U, std::memory_order_acq_rel,
                                                    std::memory_order_acquire);
      impl_->is_busy.store(false, std::memory_order_release);
      impl_->state_cv.notify_all();
      return true;
    }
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

  if (handle.state() == TaskExecutionState::kCancelled) {
    return handle;
  }

  if VUNLIKELY (impl_->type == kLockfreeType && options.drop_policy == TaskDropPolicy::kProtected) {
    CLOG_W("MessageLoop: TaskDropPolicy::kProtected is ignored by lock-free queues (%s).", impl_->name.c_str());
  }

  auto tracked = TaskHandle::make_tracked_task(handle, std::move(callback));
  const bool droppable = options.drop_policy == TaskDropPolicy::kDroppable;

  if VUNLIKELY (!push_task(std::move(tracked), kNoPriority, droppable, options.overflow_policy, &handle,
                           options.cancellation_token.valid()) &&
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

  if (handle.state() == TaskExecutionState::kCancelled) {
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

  if VUNLIKELY (!push_task(std::move(tracked), priority, droppable, options.overflow_policy, &handle,
                           options.cancellation_token.valid()) &&
                !handle.is_done()) {
    TaskHandle::mark_task_rejected(handle);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  return handle;
}

bool MessageLoop::wakeup() {
  if VUNLIKELY (!impl_->is_running.load(std::memory_order_acquire) &&
                !impl_->manual_spin_waiting.load(std::memory_order_acquire)) {
    return false;
  }

  bool expected = false;

  if (!impl_->wakeup_pending.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                     std::memory_order_acquire)) {
    return true;
  }

  {
    std::lock_guard lock(impl_->mtx);
  }

  impl_->cv.notify_one();

  return true;
}

void MessageLoop::reset_lockfree_capacity() {
  if (impl_->type != kLockfreeType) {
    return;
  }

  std::vector<Callback> dropped_tasks;
  std::unique_lock lock(impl_->mtx);

  if VUNLIKELY (impl_->is_running.load(std::memory_order_acquire)) {
    CLOG_E("MessageLoop: reset_lockfree_capacity called while running (%s).", impl_->name.c_str());
    return;
  }

  const bool drained = impl_->state_cv.wait_for(lock, std::chrono::milliseconds(kResetDrainTimeoutMs), [this] {
    return impl_->lockfree_producer_count.load(std::memory_order_seq_cst) == 0U;
  });

  if VUNLIKELY (!drained) {
    CLOG_E("MessageLoop: reset_lockfree_capacity skipped, producers still in flight (%s).", impl_->name.c_str());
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
}

bool MessageLoop::is_running() const { return impl_->is_running.load(std::memory_order_acquire); }

bool MessageLoop::is_ready_to_quit() const { return impl_->quit_flag.load(std::memory_order_acquire); }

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
  {
    std::lock_guard lock(impl_->thread_handle_mtx);
    HANDLE thread_handle = impl_->thread_handle.load(std::memory_order_acquire);

    if (thread_handle != nullptr && ::WaitForSingleObject(thread_handle, 0) == WAIT_OBJECT_0) {
      impl_->is_running.store(false, std::memory_order_release);
      uint8_t expected_state = 1U;
      impl_->consumer_state.compare_exchange_strong(expected_state, 0U, std::memory_order_acq_rel,
                                                    std::memory_order_acquire);
      impl_->is_busy.store(false, std::memory_order_release);
      impl_->state_cv.notify_all();
      return true;
    }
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
  } idle_waiter_guard{impl_->idle_waiter_count, impl_->idle_waiter_atomic};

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
  impl_->quit_mtx = &mtx;
  impl_->quit_cv = &cv;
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
  const auto start_time = info.start_time;

  if (start_time > 0 && get_max_elapsed_time() > 0) {
    uint32_t elapsed_time =
        get_current_time<std::chrono::steady_clock, std::chrono::milliseconds, uint32_t>() - start_time;

    if VUNLIKELY (elapsed_time > get_max_elapsed_time()) {
      on_task_timeout(std::move(callback), elapsed_time);
    } else {
      callback();
    }
  } else {
    callback();
  }
}

// LCOV_EXCL_START GCOVR_EXCL_START
void MessageLoop::on_task_timeout(Callback&& callback, uint32_t elapsed_time) {
  (void)callback;
  CLOG_W("MessageLoop: Task timed out after %ums (%s).", elapsed_time, impl_->name.c_str());
}
// LCOV_EXCL_STOP GCOVR_EXCL_STOP

uint64_t MessageLoop::get_current_nano_time() {
  return get_current_time<std::chrono::steady_clock, std::chrono::nanoseconds, uint64_t>();
}

bool MessageLoop::do_quit(bool force, ConditionVariable* quit_cv) {
  if VUNLIKELY (!force && (!impl_->is_running.load(std::memory_order_acquire) ||
                           impl_->quit_flag.load(std::memory_order_acquire))) {
    return false;
  }

  {
    std::lock_guard lock(impl_->mtx);
    impl_->quit_flag.store(true, std::memory_order_seq_cst);
    impl_->force_quit_flag.store(force, std::memory_order_release);
  }

  if (quit_cv) {
    std::lock_guard lock(*impl_->quit_mtx);
    quit_cv->notify_all();
  }

  if (impl_->type == kLockfreeType) {
    std::unique_lock lock(impl_->mtx);
    impl_->state_cv.wait(lock, [this] { return impl_->lockfree_producer_count.load(std::memory_order_seq_cst) == 0U; });
  }

  drop_pending_tasks();

  if (impl_->type == kLockfreeType) {
    impl_->lockfree_queue->notify_to_quit();
    impl_->lockfree_needs_reset.store(true, std::memory_order_release);
  }

  impl_->cv.notify_all();
  impl_->state_cv.notify_all();
  impl_->capacity_cv.notify_all();

  return true;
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
  std::lock_guard lock(impl_->mtx);

  if VUNLIKELY (impl_->quit_flag.load(std::memory_order_acquire)) {
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if VUNLIKELY (impl_->timer_set.size() >= get_max_timer_count()) {
    CLOG_W("MessageLoop: Timer is full (%s).", impl_->name.c_str());
    return false;
  }

  const bool inserted = impl_->timer_set.emplace(timer).second;
  impl_->has_timers.store(!impl_->timer_set.empty(), std::memory_order_release);
  return inserted;
}

bool MessageLoop::remove_timer(Timer* timer) {
  std::lock_guard lock(impl_->mtx);

  const bool erased = impl_->timer_set.erase(timer) != 0;
  impl_->has_timers.store(!impl_->timer_set.empty(), std::memory_order_release);
  return erased;
}

bool MessageLoop::push_task(Callback&& callback, uint16_t priority, bool droppable, TaskOverflowPolicy overflow_policy,
                            const TaskHandle* submit_handle, bool poll_cancellation) {
  std::vector<Callback> dropped_tasks;

  auto is_cancelled = [submit_handle]() -> bool {
    return submit_handle != nullptr && submit_handle->state() == TaskExecutionState::kCancelled;
  };

  auto reject = [submit_handle]() -> bool {
    if (submit_handle != nullptr && !submit_handle->is_done()) {
      TaskHandle::mark_task_rejected(*submit_handle);
    }

    return false;
  };

  auto blocks_loop_thread = [this, overflow_policy]() -> bool {
    if ((overflow_policy == TaskOverflowPolicy::kBlock ||
         impl_->strategy.load(std::memory_order_acquire) == kBlockStrategy) &&
        MessageLoop::is_in_same_thread()) {
      CLOG_E("MessageLoop: blocking post from the loop thread would deadlock (%s).", impl_->name.c_str());
      return true;
    }

    return false;
  };

  auto wait_for_capacity = [this, &is_cancelled, overflow_policy, poll_cancellation](auto&& has_capacity) {
    std::unique_lock lock(impl_->mtx);
    const auto strategy = impl_->strategy.load(std::memory_order_acquire);
    const bool block = overflow_policy == TaskOverflowPolicy::kBlock || strategy == kBlockStrategy;

    if (block && MessageLoop::is_in_same_thread()) {
      return;
    }

    auto capacity_available = [this, &is_cancelled, &has_capacity, overflow_policy, strategy]() {
      return impl_->quit_flag.load(std::memory_order_acquire) || is_cancelled() || has_capacity() ||
             (overflow_policy != TaskOverflowPolicy::kBlock &&
              (strategy == kPopStrategy || impl_->strategy.load(std::memory_order_acquire) != strategy));
    };

    impl_->block_waiter_count.fetch_add(1U, std::memory_order_relaxed);

    if (block && !poll_cancellation && impl_->type != kLockfreeType) {
      impl_->capacity_cv.wait(lock, capacity_available);
    } else {
      (void)impl_->capacity_cv.wait_for(lock, std::chrono::milliseconds(1), capacity_available);
    }

    impl_->block_waiter_count.fetch_sub(1U, std::memory_order_relaxed);
  };

  if VUNLIKELY (impl_->quit_flag.load(std::memory_order_acquire)) {
    return reject();
  }

  bool is_full = false;
  bool should_notify = false;
  int retry_cnt = 0;

  if (impl_->type == kNormalType) {
    do {
      {
        std::lock_guard lock(impl_->mtx);

        if VUNLIKELY (impl_->quit_flag.load(std::memory_order_acquire)) {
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
          return reject();
        }

        if (impl_->strategy.load(std::memory_order_acquire) == kOptimizationStrategy &&
            overflow_policy != TaskOverflowPolicy::kBlock && ++retry_cnt > 10) {
          {
            std::lock_guard lock(impl_->mtx);

            if VUNLIKELY (impl_->quit_flag.load(std::memory_order_acquire)) {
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

        wait_for_capacity([this] { return impl_->normal_queue->size() < get_max_task_count(); });
      }
    } while (is_full);

    if (should_notify) {
      impl_->cv.notify_one();
    }

    return !is_full;
  } else if (impl_->type == kLockfreeType) {
    struct ProducerGuard final {
      explicit ProducerGuard(MessageLoop& owner_loop) noexcept : loop(owner_loop), impl_ref(*owner_loop.impl_) {
        impl_ref.lockfree_producer_count.fetch_add(1U, std::memory_order_seq_cst);
      }

      ~ProducerGuard() {
        const auto prev = impl_ref.lockfree_producer_count.fetch_sub(1U, std::memory_order_seq_cst);

        if VUNLIKELY (prev == 1U && (impl_ref.quit_flag.load(std::memory_order_seq_cst) ||
                                     !impl_ref.is_running.load(std::memory_order_seq_cst))) {
          std::lock_guard lock(impl_ref.mtx);
          impl_ref.state_cv.notify_all();
        }

        if (pushed && impl_ref.lockfree_sleeping.load(std::memory_order_seq_cst)) {
          loop.wakeup();
        }
      }

      MessageLoop& loop;
      Impl& impl_ref;
      bool pushed{false};
    } producer_guard(*this);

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
                                        &producer_guard]() -> bool {
      if VUNLIKELY (impl_->quit_flag.load(std::memory_order_seq_cst)) {
        rollback_lockfree_task();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        return reject();           // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if VUNLIKELY (is_cancelled()) {
        rollback_lockfree_task();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        return false;              // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if VUNLIKELY (!push_lockfree_task(std::move(callback))) {
        rollback_lockfree_task();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        return reject();           // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      producer_guard.pushed = true;
      return true;
    };

    do {
      if VUNLIKELY (impl_->quit_flag.load(std::memory_order_seq_cst)) {
        return reject();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if VUNLIKELY (is_cancelled()) {
        return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      is_full = !reserve_lockfree_task();

      if VLIKELY (!is_full) {
        if VUNLIKELY (!push_reserved_lockfree_task()) {
          return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        break;
      }

      if (overflow_policy == TaskOverflowPolicy::kReject) {
        return reject();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if (impl_->strategy.load(std::memory_order_acquire) == kPopStrategy &&
          overflow_policy != TaskOverflowPolicy::kBlock) {
        if (!drop_one_lockfree_task(dropped_tasks, true)) {
          return reject();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        if VUNLIKELY (!push_reserved_lockfree_task()) {
          return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        is_full = false;

        break;
      }

      if VUNLIKELY (is_full) {
        if VUNLIKELY (blocks_loop_thread()) {
          return reject();
        }

        if (impl_->strategy.load(std::memory_order_acquire) == kOptimizationStrategy &&
            overflow_policy != TaskOverflowPolicy::kBlock && ++retry_cnt > 10) {
          if VUNLIKELY (impl_->quit_flag.load(std::memory_order_seq_cst)) {
            return reject();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          if VUNLIKELY (is_cancelled()) {
            return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          if (!drop_one_lockfree_task(dropped_tasks, true)) {
            return reject();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          if VUNLIKELY (!push_reserved_lockfree_task()) {
            return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          is_full = false;
          CLOG_W("MessageLoop: Task is full, removed top data (%s).", impl_->name.c_str());
          break;
        }

        if VUNLIKELY (is_cancelled()) {
          return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        wait_for_capacity(
            [this] { return impl_->lockfree_task_count.load(std::memory_order_acquire) < get_max_task_count(); });
      }
    } while (is_full);

    return !is_full;
  } else if (impl_->type == kPriorityType) {
    do {
      {
        std::lock_guard lock(impl_->mtx);

        if VUNLIKELY (impl_->quit_flag.load(std::memory_order_acquire)) {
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
          return reject();
        }

        if (impl_->strategy.load(std::memory_order_acquire) == kOptimizationStrategy &&
            overflow_policy != TaskOverflowPolicy::kBlock && ++retry_cnt > 10) {
          {
            std::lock_guard lock(impl_->mtx);

            if VUNLIKELY (impl_->quit_flag.load(std::memory_order_acquire)) {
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

        wait_for_capacity([this] {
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

bool MessageLoop::drop_one_lockfree_task(std::vector<Callback>& dropped, bool keep_reserved) {
  Impl::LockfreeTaskTuple task;

  if (!impl_->lockfree_queue->try_pop<Impl::LockfreeQueue::kNoBehavior>(task)) {
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  dropped.emplace_back(std::move(std::get<1>(task)));

  if (!keep_reserved) {
    release_lockfree_task();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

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
  auto count = impl_->lockfree_task_count.load(std::memory_order_acquire);
  const auto max_count = get_max_task_count();

  while (count < max_count) {
    if (impl_->lockfree_task_count.compare_exchange_weak(count, count + 1U, std::memory_order_seq_cst,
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
  uint32_t start_time = 0;

  if (get_max_elapsed_time() > 0) {
    start_time = get_current_time<std::chrono::steady_clock, std::chrono::milliseconds, uint32_t>();
  }

  impl_->normal_queue->emplace_back(start_time, droppable, std::move(callback));
  impl_->normal_pending.store(true, std::memory_order_release);
}

bool MessageLoop::push_lockfree_task(Callback&& callback) {
  uint32_t start_time = 0;

  if (get_max_elapsed_time() > 0) {
    start_time =
        get_current_time<std::chrono::steady_clock, std::chrono::milliseconds,  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
                         uint32_t>();                                           // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  for (int retry = 0; retry < kMaxLockfreePushRetry; ++retry) {
    if VLIKELY (impl_->lockfree_queue->try_push<Impl::LockfreeQueue::kNoBehavior>(
                    std::forward_as_tuple(start_time, std::move(callback)))) {
      return true;
    }

    Utils::yield_cpu();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  // LCOV_EXCL_START GCOVR_EXCL_START
  CLOG_E("MessageLoop: Failed to push lockfree task after %d retries (%s).", kMaxLockfreePushRetry,
         impl_->name.c_str());
  return false;
  // LCOV_EXCL_STOP GCOVR_EXCL_STOP
}

void MessageLoop::push_priority_task(Callback&& callback, uint16_t priority, bool droppable) {
  uint32_t start_time = 0;

  if (get_max_elapsed_time() > 0) {
    start_time =
        get_current_time<std::chrono::steady_clock, std::chrono::milliseconds,  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
                         uint32_t>();                                           // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  auto& queue = droppable ? impl_->priority_droppable_queue : impl_->priority_protected_queue;
  const uint16_t effective_priority = priority == kNoPriority ? static_cast<uint16_t>(kNormalPriority) : priority;
  const uint32_t rank = kEmptyRank - effective_priority;
  queue->emplace_back(rank, impl_->task_seq, start_time, droppable, std::move(callback));
  std::push_heap(queue->begin(), queue->end(), kPriorityCompare);
  ++impl_->task_seq;

  if (rank < impl_->pending_rank.load(std::memory_order_relaxed)) {
    impl_->pending_rank.store(rank, std::memory_order_release);
  }
}

void MessageLoop::do_consume() {
  std::unique_lock lock(impl_->mtx);

  impl_->is_running.store(true, std::memory_order_release);
  impl_->is_busy.store(true, std::memory_order_release);
  impl_->thread_id.store(std::this_thread::get_id(), std::memory_order_release);

#ifdef _WIN32
  HANDLE thread_handle = ::OpenThread(SYNCHRONIZE, FALSE, ::GetCurrentThreadId());
  HANDLE expected_thread_handle = nullptr;

  if (thread_handle != nullptr &&
      !impl_->thread_handle.compare_exchange_strong(expected_thread_handle, thread_handle, std::memory_order_acq_rel,
                                                    std::memory_order_acquire)) {
    ::CloseHandle(thread_handle);
  }
#endif

  lock.unlock();

  struct RunGuard final {
    Impl& impl;
    bool batches_drained{false};

    ~RunGuard() {
      if VUNLIKELY (!batches_drained) {
        impl.normal_staging_queue.reset();
        impl.priority_droppable_staging_queue.reset();
        impl.priority_protected_staging_queue.reset();
      }

      std::lock_guard state_lock(impl.mtx);
      impl.thread_id.store(std::thread::id(), std::memory_order_release);
      impl.is_running.store(false, std::memory_order_release);
      impl.consumer_state.store(0U, std::memory_order_release);
      impl.is_busy.store(false, std::memory_order_release);
      impl.state_cv.notify_all();
    }
  } run_guard{*impl_};

  on_begin();

  if (impl_->type == kNormalType) {
    if (!impl_->normal_staging_queue.has_value()) {
#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
      impl_->normal_staging_queue.emplace(&MemoryResource::global_instance());
#else
      impl_->normal_staging_queue.emplace();
#endif
    }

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
  [[maybe_unused]] bool is_timeout = true;

  std::vector<Callback> dropped_tasks;

  std::optional<Impl::NormalQueue> local_queue;

  if (!reuse_queue) {
#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
    local_queue.emplace(&MemoryResource::global_instance());
#else
    local_queue.emplace();
#endif
  }

  auto& temp_queue = reuse_queue ? impl_->normal_staging_queue.value() : local_queue.value();

  std::unique_lock lock(impl_->mtx);
  uint32_t burst_batches = 0U;

  for (;;) {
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

    while (!temp_queue.empty() && !impl_->force_quit_flag.load(std::memory_order_acquire)) {
      auto& [start_time, droppable, task] = temp_queue.front();
      on_task_changed(std::move(task), {start_time, kNoPriority, droppable});
      temp_queue.pop_front();
    }

    on_idle();

    if (block && reuse_queue && had_work && !impl_->has_timers.load(std::memory_order_acquire) &&
        !impl_->normal_pending.load(std::memory_order_acquire) && !impl_->quit_flag.load(std::memory_order_acquire) &&
        impl_->idle_waiter_atomic.load(std::memory_order_acquire) == 0U) {
      for (uint32_t spin = 0U; spin < kIdleSpinCount; ++spin) {
        Utils::yield_cpu();

        if (impl_->normal_pending.load(std::memory_order_acquire) || impl_->quit_flag.load(std::memory_order_acquire) ||
            impl_->idle_waiter_atomic.load(std::memory_order_acquire) != 0U) {
          break;
        }
      }
    }

    lock.lock();

    if VUNLIKELY (impl_->quit_flag.load(std::memory_order_acquire)) {
      lock.unlock();
      drop_pending_tasks();
      temp_queue.clear();
      return false;
    }

    if (block && reuse_queue && impl_->timer_set.empty() && !impl_->normal_queue->empty() &&
        ++burst_batches < kTimerCheckBatchStride) {
      continue;
    }

    burst_batches = 0U;

    if (block) {
      impl_->manual_spin_waiting.store(!impl_->is_running.load(std::memory_order_acquire), std::memory_order_release);
    }

    int64_t sleep_time = -1;
    impl_->next_timer_deadline.reset();

    if (!impl_->timer_set.empty()) {
      process_timer_task(sleep_time, dropped_tasks);
    }

    finish_batch(reuse_queue);

    if (block && (reuse_queue || !had_work)) {
      auto predicate = [this]() -> bool {
        return impl_->quit_flag.load(std::memory_order_acquire) || !impl_->normal_queue->empty() ||
               impl_->wakeup_pending.load(std::memory_order_acquire);
      };

      if (!predicate()) {
        impl_->normal_sleeping = true;

        if (sleep_time < 0) {
          impl_->cv.wait(lock, std::move(predicate));
          is_timeout = false;
        } else if (impl_->next_timer_deadline.has_value()) {
          is_timeout = !impl_->cv.wait_until(lock, *impl_->next_timer_deadline, std::move(predicate));
        }

        impl_->normal_sleeping = false;
      }

      impl_->wakeup_pending.store(false, std::memory_order_release);
      impl_->manual_spin_waiting.store(false, std::memory_order_release);
    } else if (block) {
      impl_->manual_spin_waiting.store(false, std::memory_order_release);
    }

    if (!block || !reuse_queue) {
      return true;
    }
  }
}

bool MessageLoop::process_lockfree_task(bool block, bool allow_burst) {
  impl_->is_busy.store(true, std::memory_order_release);

  [[maybe_unused]] bool is_timeout = true;

  std::vector<Callback> dropped_tasks;
  bool had_work = false;
  uint32_t busy_spins = 0U;
  static constexpr uint32_t kMaxLockfreePopYields = 64U;

  for (;;) {
    bool end_batch = false;
    uint32_t dispatched = 0U;

    while (!impl_->force_quit_flag.load(std::memory_order_acquire)) {
      Impl::LockfreeTaskTuple temp_task;

      if (!impl_->lockfree_queue->try_pop<Impl::LockfreeQueue::kNoBehavior>(temp_task)) {
        if (block && impl_->lockfree_task_count.load(std::memory_order_acquire) != 0U &&
            !impl_->quit_flag.load(std::memory_order_acquire)) {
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

      auto&& [start_time, task] = std::move(temp_task);

      on_task_changed(std::move(task), {start_time});

      if VUNLIKELY (++dispatched % kTimerCheckBatchStride == 0U && impl_->has_timers.load(std::memory_order_acquire)) {
        end_batch = impl_->lockfree_task_count.load(std::memory_order_acquire) != 0U;
        break;
      }
    }

    if VUNLIKELY (end_batch) {
      break;
    }

    on_idle();

    if (block && allow_burst && had_work && !impl_->has_timers.load(std::memory_order_acquire) &&
        !impl_->quit_flag.load(std::memory_order_acquire) &&
        impl_->idle_waiter_atomic.load(std::memory_order_acquire) == 0U) {
      bool woke_by_spin = false;

      for (uint32_t spin = 0U; spin < kIdleSpinCount; ++spin) {
        Utils::yield_cpu();

        if (impl_->lockfree_task_count.load(std::memory_order_acquire) != 0U ||
            impl_->quit_flag.load(std::memory_order_acquire) ||
            impl_->idle_waiter_atomic.load(std::memory_order_acquire) != 0U) {
          woke_by_spin = impl_->lockfree_task_count.load(std::memory_order_acquire) != 0U &&
                         !impl_->quit_flag.load(std::memory_order_acquire);
          break;
        }
      }

      if (woke_by_spin) {
        busy_spins = 0U;
        continue;
      }
    }

    break;
  }

  std::unique_lock lock(impl_->mtx);

  int64_t sleep_time = -1;
  impl_->next_timer_deadline.reset();

  if VUNLIKELY (impl_->quit_flag.load(std::memory_order_acquire)) {
    if (!impl_->force_quit_flag.load(std::memory_order_acquire) &&
        impl_->lockfree_task_count.load(std::memory_order_acquire) != 0U) {
      return true;
    }

    lock.unlock();
    drop_pending_tasks();
    return false;
  }

  if (block) {
    impl_->manual_spin_waiting.store(!impl_->is_running.load(std::memory_order_acquire), std::memory_order_release);
  }

  if (!impl_->timer_set.empty()) {
    process_timer_task(sleep_time, dropped_tasks);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  finish_batch(allow_burst);

  if (block && (allow_burst || !had_work)) {
    auto predicate = [this]() -> bool {
      return impl_->quit_flag.load(std::memory_order_acquire) ||
             impl_->lockfree_task_count.load(std::memory_order_seq_cst) != 0U ||
             impl_->wakeup_pending.load(std::memory_order_acquire);
    };

    impl_->lockfree_sleeping.store(true, std::memory_order_seq_cst);

    if (!predicate()) {
      if (sleep_time < 0) {
        impl_->cv.wait(lock, std::move(predicate));
        is_timeout = false;
      } else if (impl_->next_timer_deadline.has_value()) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        is_timeout = !impl_->cv.wait_until(lock, *impl_->next_timer_deadline,
                                           std::move(predicate));  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }
    }

    impl_->lockfree_sleeping.store(false, std::memory_order_release);
    impl_->wakeup_pending.store(false, std::memory_order_release);
    impl_->manual_spin_waiting.store(false, std::memory_order_release);
  } else if (block) {
    impl_->manual_spin_waiting.store(false, std::memory_order_release);
  }

  return true;
}

bool MessageLoop::process_priority_task(bool block, bool reuse_queue) {
  [[maybe_unused]] bool is_timeout = true;

  std::vector<Callback> dropped_tasks;

  std::optional<Impl::PriorityQueue> local_queue;
  std::optional<Impl::PriorityQueue> local_protected_queue;

  if (!reuse_queue) {
#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
    local_queue.emplace(&MemoryResource::global_instance());
    local_protected_queue.emplace(&MemoryResource::global_instance());
#else
    local_queue.emplace();
    local_protected_queue.emplace();
#endif
  }

  auto& temp_queue = reuse_queue ? impl_->priority_droppable_staging_queue.value() : local_queue.value();
  auto& temp_protected_queue =
      reuse_queue ? impl_->priority_protected_staging_queue.value() : local_protected_queue.value();

  std::unique_lock lock(impl_->mtx);

  for (;;) {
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
           !impl_->force_quit_flag.load(std::memory_order_acquire)) {
      auto& selected = next_queue(temp_queue, temp_protected_queue);
      const auto rank = std::get<0>(selected.front());

      if VUNLIKELY (budget != 0U && impl_->pending_rank.load(std::memory_order_acquire) < rank) {
        lock.lock();

        if (!impl_->quit_flag.load(std::memory_order_acquire) &&
            impl_->pending_rank.load(std::memory_order_relaxed) < rank) {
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

        if (impl_->force_quit_flag.load(std::memory_order_acquire)) {
          break;
        }
      }

      dispatch(selected.front());
      std::pop_heap(selected.begin(), selected.end(), kPriorityCompare);
      selected.pop_back();
    }

    on_idle();

    lock.lock();

    if VUNLIKELY (impl_->quit_flag.load(std::memory_order_acquire)) {
      lock.unlock();
      drop_pending_tasks();
      temp_queue.clear();
      temp_protected_queue.clear();
      return false;
    }

    if (block) {
      impl_->manual_spin_waiting.store(!impl_->is_running.load(std::memory_order_acquire), std::memory_order_release);
    }

    int64_t sleep_time = -1;
    impl_->next_timer_deadline.reset();

    if (!impl_->timer_set.empty()) {
      process_timer_task(sleep_time, dropped_tasks);
    }

    finish_batch(reuse_queue);

    if (block && (reuse_queue || !had_work)) {
      auto predicate = [this]() -> bool {
        return impl_->quit_flag.load(std::memory_order_acquire) || !impl_->priority_droppable_queue->empty() ||
               !impl_->priority_protected_queue->empty() || impl_->wakeup_pending.load(std::memory_order_acquire);
      };

      if (!predicate()) {
        impl_->normal_sleeping = true;

        if (sleep_time < 0) {
          impl_->cv.wait(lock, std::move(predicate));
          is_timeout = false;
        } else if (impl_->next_timer_deadline.has_value()) {
          is_timeout = !impl_->cv.wait_until(lock, *impl_->next_timer_deadline, std::move(predicate));
        }

        impl_->normal_sleeping = false;
      }

      impl_->wakeup_pending.store(false, std::memory_order_release);
      impl_->manual_spin_waiting.store(false, std::memory_order_release);
    } else if (block) {
      impl_->manual_spin_waiting.store(false, std::memory_order_release);
    }

    if (!block || !reuse_queue) {
      return true;
    }
  }
}

bool MessageLoop::process_timer_task(int64_t& next_sleep_time, std::vector<Callback>& dropped_tasks) {
  int64_t invoke_count = 0;
  int64_t remain_loop_count = 0;
  int64_t interval_time = 0;
  uint64_t processed_invoke_count = 0;
  bool has_erase = false;
  bool has_processed = false;

  next_sleep_time = -1;
  impl_->next_timer_deadline.reset();

  bool has_earliest_deadline = false;
  uint64_t earliest_deadline_ns = 0U;

  const auto max_tp_ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                   std::chrono::steady_clock::time_point::max().time_since_epoch())
                                                   .count());

  auto record_deadline = [max_tp_ns, &has_earliest_deadline, &earliest_deadline_ns, &next_sleep_time](
                             uint64_t deadline_ns, uint64_t now_ns) {
    const uint64_t clamped_deadline = std::min(deadline_ns, max_tp_ns);

    if (!has_earliest_deadline || clamped_deadline < earliest_deadline_ns) {
      has_earliest_deadline = true;
      earliest_deadline_ns = clamped_deadline;
    }

    const uint64_t diff_ns = clamped_deadline > now_ns ? (clamped_deadline - now_ns) : 0U;
    const int64_t clamped_remain = diff_ns > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())
                                       ? std::numeric_limits<int64_t>::max()
                                       : static_cast<int64_t>(diff_ns);

    if (next_sleep_time < 0 || next_sleep_time > clamped_remain) {
      next_sleep_time = clamped_remain;
    }
  };

  for (auto iter = impl_->timer_set.begin(); iter != impl_->timer_set.end();) {
    Timer* timer = *iter;

    const uint64_t timer_generation = timer->get_generation();
    const uint64_t start_time = timer->get_start_time();

    if (start_time == 0) {
      ++iter;
      continue;
    }

    if VUNLIKELY (!timer->has_callback()) {
      timer->stop(true);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      ++iter;             // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      continue;           // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    const uint32_t interval = timer->get_interval();
    interval_time = interval == 0 ? Timer::kMinInterval : static_cast<uint64_t>(interval) * 1000'000U;

    const uint64_t current_time = get_current_nano_time();

    if VUNLIKELY (current_time < start_time) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      const auto interval_u64 = static_cast<uint64_t>(interval_time);
      const uint64_t deadline_ns = start_time > max_tp_ns - interval_u64 ? max_tp_ns : (start_time + interval_u64);
      record_deadline(deadline_ns, current_time);

      ++iter;
      continue;
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    }

    processed_invoke_count = timer->get_invoke_count();
    invoke_count = static_cast<int64_t>((current_time - start_time) / static_cast<uint64_t>(interval_time)) +
                   (interval == 0 ? 1 : 0);

    remain_loop_count = invoke_count - processed_invoke_count;

    if (remain_loop_count > 0) {
      has_erase = false;
      bool capacity_blocked = false;

      const bool transfer = timer->transfers_callback();
      const auto make_timer_task = [this, timer, timer_generation, transfer]() -> Callback {
        if (transfer) {
          return timer->take_callback();
        }

        return [this, timer, alive_flag = timer->get_alive_flag(), timer_generation]() {
          if VUNLIKELY (!alive_flag->load(std::memory_order_acquire)) {
            return;
          }

          {
            std::lock_guard timer_lock(impl_->mtx);

            if VUNLIKELY (!alive_flag->load(std::memory_order_acquire) || impl_->timer_set.count(timer) == 0 ||
                          timer->get_generation() != timer_generation) {
              return;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
            }

            timer->begin_in_flight();
          }

          struct InFlightGuard final {
            Timer& timer;

            ~InFlightGuard() { timer.end_in_flight(); }
          } guard{*timer};

          timer->run_callback();
        };
      };

      for (int64_t i = 0; timer->get_remain_loop_count() != 0 && i < remain_loop_count; ++i) {
        if (impl_->type == kNormalType) {
          if VUNLIKELY (impl_->normal_queue->size() >= get_max_task_count()) {
            // LCOV_EXCL_START GCOVR_EXCL_START
            if (!drop_one_normal_task(dropped_tasks)) {
              CLOG_W("MessageLoop: Timer task is full and no task can be dropped (%s).", impl_->name.c_str());
              capacity_blocked = true;
              break;
            }

            CLOG_W("MessageLoop: Timer task is full, removed top data (%s).", impl_->name.c_str());
            // LCOV_EXCL_STOP GCOVR_EXCL_STOP
          }

          push_normal_task(make_timer_task());

          ++processed_invoke_count;
          has_processed = true;
        } else if (impl_->type == kLockfreeType) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          if VUNLIKELY (!reserve_lockfree_task()) {
            if (!drop_one_lockfree_task(dropped_tasks, true)) {
              CLOG_W("MessageLoop: Timer task is full and no task can be dropped (%s).", impl_->name.c_str());
              capacity_blocked = true;
              break;
            }

            CLOG_W("MessageLoop: Timer task is full, removed top data (%s).", impl_->name.c_str());
          }

          auto task = make_timer_task();

          if VUNLIKELY (!push_lockfree_task(std::move(task))) {
            release_lockfree_task();

            if (transfer) {
              timer->set_callback(std::move(task));
            }

            capacity_blocked = true;
            break;
          }

          ++processed_invoke_count;
          has_processed = true;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        } else if (impl_->type == kPriorityType) {
          if VUNLIKELY (impl_->priority_droppable_queue->size() + impl_->priority_protected_queue->size() >=
                        get_max_task_count()) {
            // LCOV_EXCL_START GCOVR_EXCL_START
            if (!drop_one_priority_task(dropped_tasks)) {
              CLOG_W("MessageLoop: Timer task is full and no droppable task exists (%s).", impl_->name.c_str());
              capacity_blocked = true;
              break;
            }

            CLOG_W("MessageLoop: Timer task is full, removed top data (%s).", impl_->name.c_str());
            // LCOV_EXCL_STOP GCOVR_EXCL_STOP
          }

          push_priority_task(make_timer_task(), timer->get_priority());

          ++processed_invoke_count;
          has_processed = true;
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

        if (!timer->is_strict()) {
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
        timer->set_invoke_count(capacity_blocked
                                    ? processed_invoke_count
                                    : static_cast<uint64_t>(invoke_count));  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      next_sleep_time = 0;
    } else {
      const auto interval_u64 = static_cast<uint64_t>(interval_time);
      const uint64_t next_tick = interval == 0 ? processed_invoke_count : (processed_invoke_count + 1U);
      uint64_t deadline_ns = max_tp_ns;

      if VLIKELY (start_time <= max_tp_ns && next_tick <= (max_tp_ns - start_time) / interval_u64) {
        deadline_ns = start_time + next_tick * interval_u64;
      }

      record_deadline(deadline_ns, current_time);
    }

    ++iter;
  }

  if (next_sleep_time > 0 && has_earliest_deadline) {
    impl_->next_timer_deadline = std::chrono::steady_clock::time_point(
        std::chrono::ceil<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(earliest_deadline_ns)));
  }

  return has_processed;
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
    std::lock_guard lock(impl_->mtx);

    if (impl_->type == kNormalType) {
      normal_queue.swap(impl_->normal_queue.value());
    } else if (impl_->type == kLockfreeType) {
      Impl::LockfreeTaskTuple task;
      while (impl_->lockfree_queue->try_pop<Impl::LockfreeQueue::kNoBehavior>(task)) {
        release_lockfree_task();                       // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        lockfree_tasks.emplace_back(std::move(task));  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }
    } else if (impl_->type == kPriorityType) {
      priority_droppable_queue.swap(impl_->priority_droppable_queue.value());
      priority_protected_queue.swap(impl_->priority_protected_queue.value());
      impl_->pending_rank.store(kEmptyRank, std::memory_order_release);
    }
  }
}

std::unique_lock<std::mutex> MessageLoop::lock_timers() { return std::unique_lock(impl_->mtx); }

}  // namespace vlink
