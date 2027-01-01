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

/**
 * @file thread_pool.h
 * @brief Fixed-size worker pool for parallel task execution.
 *
 * @details
 * @c vlink::ThreadPool launches a configurable number of worker threads at construction
 * and dispatches submitted tasks to whichever worker is idle.  Unlike @c MessageLoop, the
 * pool has no built-in timer mechanism or loop lifecycle; it is started immediately and
 * torn down with @c shutdown().  A pool created with zero workers is left in the
 * shutdown state and rejects every submission.
 *
 * Architecture:
 *
 * @verbatim
 *     post_task() ----->  +---------------------------+
 *                         | shared dispatcher queue   |
 *                         +-----+----------+----------+
 *                               |          |          |
 *                               v          v          v
 *                            worker 1   worker 2 ... worker N
 *                               |          |          |
 *                               v          v          v
 *                            user task  user task  user task
 * @endverbatim
 *
 * Queue implementations:
 *
 * | Type              | Backing queue                                    | Notes                           |
 * | ----------------- | ------------------------------------------------ | ------------------------------- |
 * | @c kNormalType    | Mutex-protected @c std::deque (or @c std::pmr)   | Default; honours drop policy    |
 * | @c kLockfreeType  | @c MpmcQueue (lock-free multi-producer/consumer) | Lower contention overhead       |
 *
 * Push-side back-pressure strategies are identical to @c MessageLoop::Strategy.  They
 * only affect submission when the queue is full; idle workers may briefly spin before
 * waiting on a condition variable.
 *
 * @note
 * - Tasks may run concurrently; protect shared state externally.
 * - @c invoke_task() returns a @c std::future; blocking on it from a pool worker can
 *   deadlock if every worker is busy.
 * - @c is_in_work_thread() can detect re-entrant submissions.
 *
 * @par Example
 * @code
 * vlink::ThreadPool pool(8);
 * pool.post_task([] { heavy_work(); });
 *
 * auto fut = pool.invoke_task([]() -> int { return compute(); });
 * int result = fut.get();
 *
 * pool.shutdown();
 * @endcode
 */

#pragma once

#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "./functional.h"
#include "./macros.h"
#include "./task_handle.h"

namespace vlink {

/**
 * @class ThreadPool
 * @brief Fixed worker pool that consumes a shared task queue.
 *
 * @details
 * Worker threads are created during construction and joined during @c shutdown() or
 * destruction.  A shutdown initiated by a worker detaches that worker instead of
 * joining itself.  The pool object itself is non-copyable.
 */
class VLINK_EXPORT ThreadPool {
 public:
  /**
   * @brief Callback signature used for submitted tasks.
   *
   * @details
   * Move-only (@c MoveFunction<void()>); see @c MessageLoop::Callback for rationale.
   */
  using Callback = MoveFunction<void()>;

  /**
   * @brief Initializes each worker with its zero-based index.
   *
   * @details
   * Invocations may overlap and must not throw.
   */
  using WorkerInit = Function<void(size_t)>;

  /**
   * @enum Type
   * @brief Queue implementation backing the pool.
   */
  enum Type : uint8_t {
    kNormalType = 0,    ///< Default mutex-protected FIFO queue.
    kLockfreeType = 1,  ///< Lock-free MPMC queue.
  };

  /**
   * @enum Strategy
   * @brief Submission-side strategy applied when the bounded queue is full.
   *
   * @details
   * Worker wake-up is independent of this enum.  It controls only how @c post_task and
   * @c invoke_task react when capacity is reached.
   */
  enum Strategy : uint8_t {
    kOptimizationStrategy = 0,  ///< Wait for capacity up to ten times, then drop one eligible task and push.
    kPopStrategy = 1,           ///< Immediately drop one eligible task and push the new one.
    kBlockStrategy = 2,         ///< Wait for capacity unless the caller is the pool's only worker.
  };

  /**
   * @brief Constructs a pool with a fixed number of workers.
   *
   * @param thread_count  Worker thread count.  Zero leaves the pool in the shutdown state.
   * @param type          Queue implementation type.
   * @param worker_init   Optional callback run once per worker before construction returns.
   */
  explicit ThreadPool(size_t thread_count = 4U, Type type = kNormalType, const WorkerInit& worker_init = {});

  /**
   * @brief Destructor.  Calls @c shutdown(); a current worker is detached instead of self-joined.
   */
  virtual ~ThreadPool();

  /**
   * @brief Assigns a human-readable name to the pool and its workers (used by debuggers).
   *
   * @param name  Display name.
   */
  void set_name(const std::string& name);

  /**
   * @brief Returns the display name assigned via @c set_name().
   *
   * @return Reference to the stored name string.
   */
  [[nodiscard]] const std::string& get_name() const;

  /**
   * @brief Returns the queue implementation used by this pool.
   *
   * @return Queue type.
   */
  [[nodiscard]] Type get_type() const;

  /**
   * @brief Returns the current submission-side back-pressure strategy.
   *
   * @return Current strategy.
   */
  [[nodiscard]] Strategy get_strategy() const;

  /**
   * @brief Updates the submission-side back-pressure strategy.
   *
   * @param strategy  New strategy.
   */
  void set_strategy(Strategy strategy);

  /**
   * @brief Marks the pool as quitting, drains in-flight tasks, and joins workers.
   *
   * @details
   * After @c shutdown() returns, further submissions are rejected.  Workers complete the
   * task they are currently running plus any already-queued tasks before exiting.  When
   * called from a worker thread the calling worker's handle is detached instead of
   * joined because a thread cannot join itself; the @c Impl block is kept alive via
   * @c std::shared_ptr so the detached worker continues to see a valid pool state until
   * it returns.
   *
   * @return @c true on the first successful shutdown; @c false on subsequent calls.
   */
  bool shutdown();

  /**
   * @brief Submits a task to the queue for execution by a worker thread.
   *
   * @details
   * Thread-safe.  Returns @c false when the pool is already shut down or when overflow
   * handling cannot make room for the new task.  Overflow behaviour depends on the
   * configured @c Strategy:
   *
   *  - @c kOptimizationStrategy: wait up to 1 ms for capacity per retry, up to ten times, then drop one
   *    eligible task and push the new one.
   *  - @c kPopStrategy: drop one eligible task immediately and push the new one.
   *  - @c kBlockStrategy: wait for space.  A full queue rejects a blocking post from its only worker.
   *    With multiple workers, blocking all of them on a full queue can deadlock the pool.
   *
   * @note Drop-policy semantics:
   *  - @c kNormalType respects @c TaskDropPolicy::kProtected; protected tasks are never
   *    selected as eviction victims, and if every queued task is protected the post
   *    fails and returns @c false.
   *  - @c kLockfreeType does not track per-task drop policy.  A nested post during submission
   *    or removal cannot wait on or evict from the same full queue.
   *
   * @param callback  Task to execute.
   * @return @c true when the task was eventually enqueued.
   */
  bool post_task(Callback&& callback);

  /**
   * @brief Submits a task that produces an observable @c TaskHandle.
   *
   * @details
   * Tracked counterpart of @c post_task().  The returned handle allows callers to wait
   * for completion, request cooperative cancellation, and observe whether the task was
   * rejected or dropped before execution.  An explicit @c TaskOverflowPolicy::kBlock also
   * yields @c TaskExecutionState::kRejected on a full queue when called by the pool's only worker.
   *
   * @param callback  Task to execute.
   * @param options   Optional overflow, drop, and cancellation policy.
   * @return Handle observing the posted task; the handle remains valid even when the
   *         post is rejected so callers can inspect @c state().
   */
  [[nodiscard]] TaskHandle post_task_handle(Callback&& callback, const PostTaskOptions& options = {});

  /**
   * @brief Returns the current number of tasks waiting in the queue.
   *
   * @return Pending task count.  The lock-free count includes reserved slots until release.
   */
  [[nodiscard]] size_t get_task_count() const;

  /**
   * @brief Reports whether the calling thread is one of this pool's workers.
   *
   * @return @c true when called from a worker.
   */
  [[nodiscard]] bool is_in_work_thread() const;

  /**
   * @brief Returns the maximum queue capacity.
   *
   * @return Maximum number of tasks that may be queued at the same time.
   */
  [[nodiscard]] virtual size_t get_max_task_count() const;

  /**
   * @brief Submits a callable to a worker thread and returns a @c std::future for the result.
   *
   * @details
   * Thread-safe.  The future is satisfied once the callable returns.  When posting fails
   * the future becomes ready with a @c broken_promise / @c future_error result.
   *
   * @warning Do not block on the returned future from a pool worker thread while all
   *          workers are busy; doing so deadlocks the pool.
   *
   * @tparam FunctionT  Callable type.
   * @tparam ArgsT      Argument types.
   * @param function  Callable to dispatch.
   * @param args      Arguments copied or moved into owned storage and then moved into the call.
   *                  Use @c std::ref to borrow an argument explicitly.
   * @return Future resolved with the callable's result.
   */
  template <class FunctionT, class... ArgsT>
  [[nodiscard]] auto invoke_task(FunctionT&& function, ArgsT&&... args);

 private:
  friend class MultiLoop;

  struct Impl;

  [[nodiscard]] size_t queued() const noexcept;

  [[nodiscard]] static bool ready(const Impl& impl, size_t worker) noexcept;

  static void wait_for_task(Impl& impl, std::unique_lock<std::mutex>& lock, size_t index);

  void init(const WorkerInit& worker_init);

  bool push_task(Callback&& callback, bool droppable,
                 TaskOverflowPolicy overflow_policy = TaskOverflowPolicy::kUseDispatcherStrategy,
                 const TaskHandle* submit_handle = nullptr, Callback* dropped_out = nullptr, uint16_t priority = 0U);

  bool try_push_worker(size_t worker, MoveFunction<Callback()>&& make_task, uint16_t priority);

  void push_normal_task(Callback&& callback, bool droppable, uint16_t priority);

  static void pop_normal_task(Impl& impl, size_t worker, Callback& task);

  bool drop_one_normal_task(Callback& dropped);

  bool replace_lockfree_task(Callback&& callback, Callback& dropped, size_t limit);

  bool reserve_lockfree_task();

  void release_lockfree_task();

  bool push_lockfree_task(Callback&& callback);

  std::shared_ptr<Impl> impl_;

  VLINK_DISALLOW_COPY_AND_ASSIGN(ThreadPool)
};

////////////////////////////////////////////////////////////////
/// Details
////////////////////////////////////////////////////////////////

template <class FunctionT, class... ArgsT>
inline auto ThreadPool::invoke_task(FunctionT&& function, ArgsT&&... args) {
  auto bound = [function = std::forward<FunctionT>(function),
                args = std::make_tuple(std::forward<ArgsT>(args)...)]() mutable -> decltype(auto) {
    return std::apply(
        [&function](auto&&... unpacked_args) -> decltype(auto) {
          return std::invoke(function, std::forward<decltype(unpacked_args)>(unpacked_args)...);
        },
        std::move(args));
  };

  using ResultT = std::invoke_result_t<decltype(bound)&>;

  std::packaged_task<ResultT()> task(std::move(bound));
  auto res = task.get_future();

  static_cast<void>(post_task([task = std::move(task)]() mutable { task(); }));
  return res;
}

}  // namespace vlink
