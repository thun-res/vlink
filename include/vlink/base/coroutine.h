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

/**
 * @file coroutine.h
 * @brief Stackless C++20 coroutine layer that resumes work onto @c MessageLoop threads.
 *
 * @details
 * Integrates @c MessageLoop, @c GraphTask and @c Schedule. The layer compiles in only when
 * @c VLINK_ENABLE_COROUTINE is defined (auto-enabled when @c VLINK_ENABLE_CXX_STD_20 is set and
 * the toolchain advertises @c __cpp_impl_coroutine and @c __cpp_lib_coroutine); otherwise the
 * file is empty.  The canonical namespace is @c vlink::Coroutine with @c vlink::Co as a short
 * alias.
 *
 * @par State machine of a coroutine resume
 *
 * @verbatim
 *   +----------+    co_spawn /    +-----------+   awaiter   +-------------+
 *   | created  | -- co_await ---> | suspended | -- ready -> | resumed on  |
 *   +----------+                  +-----------+             | target loop |
 *        |                             ^                    +-------------+
 *        |                             |                          |
 *        |    queue full               |                          | co_return
 *        |  +--------------------------+                          v
 *        |  |                                              +-------------+
 *        |  | helper thread retries every ~1ms             |  finished   |
 *        v  v                                              +-------------+
 *   +-----------+    loop closed or restarted
 *   |  failed   |  --> await_resume throws runtime_error / OperationCancelled
 *   +-----------+
 * @endverbatim
 *
 * @par Awaitable surface
 *
 * | Category      | Symbol                            | Purpose                              |
 * | ------------- | --------------------------------- | ------------------------------------ |
 * | Core type     | @c Task<TypeT>                    | Lazily started awaitable             |
 * | Awaiter       | @c schedule(loop, prio)           | Hop onto @p loop 's thread           |
 * | Awaiter       | @c yield(loop, prio)              | Re-post to the back of the queue     |
 * | Awaiter       | @c delay_ms(loop, ms, prio)       | Non-blocking sleep                   |
 * | Awaiter       | @c await_future(loop, fut)        | Wait on @c std::future               |
 * | Entry point   | @c co_spawn(loop, task)           | Fire-and-forget @c Task<void>        |
 * | Entry point   | @c co_spawn(loop, task, on_done)  | Spawn with completion callback       |
 * | Entry point   | @c co_spawn_with_priority(...)    | Same overloads with priority         |
 * | Bridge        | @c exec(loop, config, fn)         | Schedule a callback and await it     |
 * | Bridge        | @c await_graph(loop, graph)       | Wait on a @c GraphTask node          |
 * | Orchestration | @c when_all(loop, tasks)          | Join all, collect results            |
 * | Orchestration | @c when_any(loop, tasks)          | First success and its index          |
 * | Orchestration | @c sequence(loop, tasks)          | Run in order                         |
 *
 * @par Frame allocation
 * The shared promise allocator uses @c vlink::MemoryPool::global_instance() and throws
 * @c std::bad_alloc on pool exhaustion.
 *
 * @par Lock order
 * @c MessageLoop::AliveState::mtx precedes the queue mutex. Each awaiter atomically claims
 * its suspended handle once. Closing or restarting a target loop routes failure to the
 * @c FutureWaitLoop helper thread, so @c await_resume can run outside the target loop.
 *
 * @par Cancellation contract
 *  - @c await_future rethrows the promise's stored exception via @c future.get().  When the
 *    target loop closes before the ready future can be posted back, @c await_resume throws
 *    @c vlink::Exception::OperationCancelled.
 *  - @c await_graph normally returns @c void; on the late-closure path it throws
 *    @c vlink::Exception::OperationCancelled.
 *  - @c schedule / @c yield / @c delay_ms report a closed or restarted loop as
 *    @c vlink::Exception::OperationCancelled. A full queue is retried on the helper
 *    thread. Exhausting the 30,000 retries throws @c std::runtime_error.
 *
 * @par FutureWaitLoop
 * A process-wide helper waits for delay deadlines, cancellation and loop shutdown.
 * Pending futures and full-queue retries are polled at roughly one-millisecond intervals.
 *
 * @par Priority remap on full-queue loops
 * On @c kPriorityType loops the post helper remaps @c MessageLoop::kNoPriority to
 * @c MessageLoop::kNormalPriority so default-priority resumes do not sink to the queue tail.
 *
 * @par Queue admission
 * Resumes use @c TaskOverflowPolicy::kReject. The alive-state mutex is released before any retry.
 *
 * @par Example
 * @code
 *   vlink::MessageLoop loop;
 *   loop.async_run();
 *
 *   vlink::Co::Task<> my_routine(vlink::MessageLoop& loop, int* counter) {
 *     co_await vlink::Co::delay_ms(loop, 100);
 *     ++(*counter);
 *     co_await vlink::Co::yield(loop);
 *     ++(*counter);
 *   }
 *
 *   int counter = 0;
 *   vlink::Co::co_spawn(loop, my_routine(loop, &counter));
 * @endcode
 *
 * @warning Passing a coroutine lambda as a temporary, for example
 *          @code
 *          co_spawn(loop, []() -> Task<> { co_await ... ; }());
 *          @endcode
 *          destroys the lambda object at the end of the full-expression -- long before the
 *          coroutine body runs.  Any state captured by reference or by value becomes a
 *          dangling reference.  Always thread captures through function parameters so the
 *          compiler copies them into the coroutine frame.
 */

#pragma once

#include "../version.h"

#ifdef VLINK_ENABLE_CXX_STD_20
#if defined(__cpp_impl_coroutine) && __has_include(<coroutine>)
#include <coroutine>
#endif
#if defined(__cpp_lib_coroutine)
#ifndef VLINK_ENABLE_COROUTINE
#define VLINK_ENABLE_COROUTINE
#endif
#endif
#endif

#ifdef VLINK_ENABLE_COROUTINE

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#include "./cancellation.h"
#include "./clock.h"
#include "./exception.h"
#include "./functional.h"
#include "./graph_task.h"
#include "./macros.h"
#include "./memory_resource.h"
#include "./message_loop.h"
#include "./schedule.h"

namespace vlink {

/// @cond INTERNAL
/**
 * @brief A resume target bound to one run of a message loop.
 */
struct VLINK_EXPORT CoroutineTarget final {
  explicit CoroutineTarget(MessageLoop& target) noexcept;

  [[nodiscard]] bool current() const noexcept;

  [[nodiscard]] bool open() const;

  [[nodiscard]] bool is_sim_lock() const noexcept;

  void register_delay_wakeup(MessageLoop::Callback&& wakeup) const;

  [[nodiscard]] bool submit(MessageLoop::Callback&& callback, uint16_t priority, const CancellationToken& token) const;

  [[nodiscard]] bool try_post(MessageLoop::Callback&& callback, uint16_t priority, int worker) const;

  /// The callback owns the optional handle state throughout queue retries.
  void post(MessageLoop::Callback&& callback, uint16_t priority,
            const std::atomic<std::coroutine_handle<>>* handle = nullptr) const;

  /// Persistent wakeups, including cancellation, stay pending until accepted or the target closes.
  void post(MessageLoop::Callback&& callback, uint16_t priority, const std::atomic<std::coroutine_handle<>>* handle,
            int worker, bool persistent) const;

 private:
  template <typename TaskT>
  [[nodiscard]] bool try_submit(TaskT& task, uint16_t priority, int worker) const;

  [[nodiscard]] bool open_locked() const;

  MessageLoop* loop_{nullptr};
  std::shared_ptr<MessageLoop::AliveState> alive_;
  uint64_t generation_{0U};
};
/// @endcond

/**
 * @namespace vlink::Coroutine
 * @brief Container namespace for the VLink coroutine integration layer.
 *
 * @details
 * Holds the @c Task template, every awaiter, the @c co_spawn entry points and the orchestrators
 * (@c when_all / @c when_any / @c sequence).  Aliased as @c vlink::Co.
 */
namespace Coroutine {  // NOLINT(readability-identifier-naming)

template <typename TypeT = void>
class Task;

/// @cond INTERNAL
struct VLINK_EXPORT PromiseBase {
  static void* operator new(size_t size);

  static void operator delete(void* ptr, size_t size) noexcept;

  std::suspend_always initial_suspend() noexcept;
};

struct TaskPromiseBase : PromiseBase {
  struct FinalAwaiter final : std::suspend_always {
    std::coroutine_handle<> await_suspend(std::coroutine_handle<>) const noexcept;

    std::coroutine_handle<> continuation{nullptr};
  };

  FinalAwaiter final_suspend() noexcept;

  void unhandled_exception() noexcept;

  std::coroutine_handle<> continuation{nullptr};
  std::exception_ptr exception;
};

template <typename TypeT>
struct TaskPromise final : TaskPromiseBase {
  Task<TypeT> get_return_object() noexcept;

  template <typename UpT>
  void return_value(UpT&& value) noexcept(std::is_nothrow_constructible_v<TypeT, UpT&&>);

  std::optional<TypeT> result;
};

template <>
struct TaskPromise<void> final : TaskPromiseBase {
  Task<void> get_return_object() noexcept;

  void return_void() noexcept;
};

struct VLINK_EXPORT DetachedTask final {
  struct VLINK_EXPORT promise_type final : PromiseBase {  // NOLINT(readability-identifier-naming)
    DetachedTask get_return_object() noexcept;

    std::suspend_never final_suspend() noexcept;

    void return_void() noexcept;

    void unhandled_exception() noexcept;
  };

  using Handle = std::coroutine_handle<promise_type>;

  explicit DetachedTask(Handle handle) noexcept;

  DetachedTask(DetachedTask&& other) noexcept;

  ~DetachedTask();

  [[nodiscard]] Handle release() noexcept;

  void post(const CoroutineTarget& target, uint16_t priority) &&;

  static DetachedTask run(Task<void> task);

  template <typename TypeT, typename CallbackT>
  static DetachedTask run(Task<TypeT> task, CallbackT on_complete);

 private:
  Handle handle_{nullptr};

  VLINK_DISALLOW_COPY_AND_ASSIGN(DetachedTask)
};

struct VLINK_EXPORT Continuation {
  explicit Continuation(MessageLoop& loop) noexcept;

  explicit Continuation(CoroutineTarget&& owner) noexcept;

  void resume(bool success);

  static void dispatch(std::shared_ptr<Continuation> state, uint16_t priority = 0U);

  static void dispatch(std::shared_ptr<Continuation> state, uint16_t priority, int worker, bool persistent);

  static void register_future_wait(MoveFunction<bool()>&& poll);

  [[nodiscard]] static bool run_deferred_future(MoveFunction<void()>&& callback);

  CoroutineTarget target;
  std::atomic<std::coroutine_handle<>> handle{nullptr};
  bool failed{false};
};
/// @endcond

/**
 * @class Task
 * @brief Coroutine return type; lazily started, awaitable from another coroutine.
 *
 * @details
 * The coroutine body does not run until the @c Task is either awaited from
 * another coroutine or passed to @c co_spawn().  Moving the @c Task transfers
 * ownership; destroying a still-suspended @c Task destroys its coroutine frame.
 *
 * @tparam TypeT  Result type produced by @c co_return.  Use @c void for tasks
 *                that produce no value.
 */
template <typename TypeT>
class Task final {
 public:
  using promise_type = TaskPromise<TypeT>;
  using Handle = std::coroutine_handle<promise_type>;

  /**
   * @brief Constructs an empty @c Task that does not own a coroutine frame.
   */
  Task() noexcept = default;

  /**
   * @brief Constructs a @c Task that takes ownership of @p handle.
   *
   * @param handle  Coroutine handle produced by @c TaskPromise::get_return_object.
   */
  explicit Task(Handle handle) noexcept;

  /**
   * @brief Move-constructs a @c Task, transferring frame ownership.
   *
   * @param other  Source task; left empty after the move.
   */
  Task(Task&& other) noexcept;

  /**
   * @brief Move-assigns a @c Task, destroying any previously owned frame.
   *
   * @param other  Source task; left empty after the move.
   * @return Reference to @c *this.
   */
  Task& operator=(Task&& other) noexcept;

  /**
   * @brief Destroys the owned coroutine frame, if any.
   */
  ~Task();

  /**
   * @brief Tests whether this task owns a coroutine frame.
   *
   * @return @c true if the task is non-empty.
   */
  [[nodiscard]] bool valid() const noexcept;

  /**
   * @brief Tests whether the owned frame has finished executing.
   *
   * @return @c true if the task is valid and the coroutine has run to completion.
   */
  [[nodiscard]] bool done() const noexcept;

  /**
   * @brief Coroutine awaiter readiness hook.
   *
   * @return @c true if the task is empty or already done; otherwise @c false.
   */
  bool await_ready() const noexcept;

  /**
   * @brief Coroutine awaiter suspension hook; performs symmetric transfer.
   *
   * @param awaiter  Coroutine handle awaiting this task's completion.
   * @return The handle of the inner coroutine to resume.
   */
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> awaiter) noexcept;

  /**
   * @brief Coroutine awaiter resume hook; extracts the result or rethrows.
   *
   * @details
   * Throws @c std::logic_error when called on an invalid task.  If the inner
   * coroutine captured an unhandled exception, it is rethrown here.
   *
   * @return The value stored by @c co_return for non-void tasks.
   */
  TypeT await_resume();

  /**
   * @brief Releases ownership of the underlying coroutine handle.
   *
   * @return Handle owned by this task; the task is empty after the call.
   */
  Handle release() noexcept;

  /**
   * @brief Returns the underlying coroutine handle without releasing ownership.
   *
   * @return Current coroutine handle (may be @c {} for an empty task).
   */
  [[nodiscard]] Handle native_handle() const noexcept;

 private:
  Handle handle_{nullptr};

  VLINK_DISALLOW_COPY_AND_ASSIGN(Task)
};

/**
 * @class LoopAwaiter
 * @brief Resumes a coroutine on a message loop, optionally after a cancellable delay.
 *
 * @details
 * @c schedule(), @c yield() and @c delay_ms() all post a continuation, even when
 * the delay is zero or already cancelled. A full queue is retried up to
 * 30,000 times. Failure resumes on the shared helper thread.
 */
class VLINK_EXPORT LoopAwaiter final : private std::suspend_always {
 public:
  /**
   * @brief Captures the target loop's lifetime and the delay settings.
   *
   * @param loop      Loop on which to resume.
   * @param priority  Resume priority on priority queues.
   * @param ms        Delay from suspension in milliseconds.
   * @param token     Optional token for ending the delay early.
   */
  LoopAwaiter(MessageLoop& loop, uint16_t priority, uint32_t ms = 0U, CancellationToken token = {}) noexcept;

  /// @cond INTERNAL
  LoopAwaiter(CoroutineTarget target, uint16_t priority, uint32_t ms, CancellationToken token, int worker) noexcept;

  LoopAwaiter(CoroutineTarget target, uint16_t priority, uint32_t ms, CancellationToken token, int worker,
              bool persistent) noexcept;

  using DelayCallback = MoveFunction<void(bool sleeping), sizeof(std::shared_ptr<void>)>;

  void set_delay_callback(DelayCallback&& callback) noexcept;
  /// @endcond

  /**
   * @brief Move-constructs the awaiter.
   */
  LoopAwaiter(LoopAwaiter&&) noexcept;

  /**
   * @brief Abandons the pending continuation if the suspended frame is destroyed.
   */
  ~LoopAwaiter();

  using std::suspend_always::await_ready;

  /**
   * @brief Schedules the continuation.
   *
   * @param handle  Suspended coroutine handle.
   */
  void await_suspend(std::coroutine_handle<> handle);

  /**
   * @brief Verifies that the continuation reached its target.
   *
   * @throws OperationCancelled if the target loop closed or restarted.
   * @throws std::runtime_error when a full queue exhausted the retry budget.
   */
  void await_resume() const;

 private:
  struct State;

  std::shared_ptr<State> state_;
  uint32_t ms_{0U};

  VLINK_DISALLOW_COPY_AND_ASSIGN(LoopAwaiter)
};

/**
 * @class FutureAwaiter
 * @brief Awaiter that suspends until a @c std::future becomes ready.
 *
 * @details
 * The process-wide @c FutureWaitLoop thread polls each registered future at a
 * ~1 ms cadence using a non-blocking @c wait_for(0) and posts the resume back
 * to @p loop as soon as the future is ready.  The future is held in shared
 * waiter state so a destroyed awaiter can retire the pending poll without
 * leaving a dangling frame pointer in the helper thread.
 *
 * Deferred futures execute on a shared worker pool before their completion is
 * posted back to the target loop.
 *
 * @note All pending futures share one helper thread.
 *
 * @warning If @p loop is closed before the ready future can be posted back,
 *          the coroutine resumes on the helper thread and @c await_resume()
 *          throws @c OperationCancelled.  On the normal path, exceptions
 *          stored in the future propagate via @c future.get().
 *
 * @tparam TypeT  Result type produced by the awaited future.
 */
template <typename TypeT>
class FutureAwaiter final {
 public:
  /**
   * @brief Constructs an awaiter that bridges @p fut into the coroutine layer.
   *
   * @param loop  Target loop on which to resume once @p fut is ready.
   * @param fut   Future to await; ownership is transferred into the awaiter.
   */
  FutureAwaiter(MessageLoop& loop, std::future<TypeT> fut) noexcept;

  /**
   * @brief Move-constructs the awaiter.
   */
  FutureAwaiter(FutureAwaiter&&) noexcept = default;

  /**
   * @brief Move-assigns the awaiter.
   */
  FutureAwaiter& operator=(FutureAwaiter&&) noexcept = default;

  /**
   * @brief Destructor; abandons the pending helper poll.
   */
  ~FutureAwaiter();

  /**
   * @brief Short-circuits when the future is already in a ready state.
   *
   * @return @c true if the future is ready or invalid; otherwise @c false.
   */
  bool await_ready() const noexcept;

  /**
   * @brief Registers a poll closure on the shared @c FutureWaitLoop helper.
   *
   * @param handle  Coroutine handle to resume once the future is ready.
   * @throws std::runtime_error if deferred execution cannot be submitted to the worker pool.
   */
  void await_suspend(std::coroutine_handle<> handle);

  /**
   * @brief Extracts the value from the future or rethrows its exception.
   *
   * @return Future result for non-void instantiations.
   * @throws OperationCancelled if the target loop closed before the resume could be posted.
   * @note Exceptions stored in the future are rethrown by @c future.get().
   */
  TypeT await_resume();

 private:
  struct State;

  std::shared_ptr<State> state_;

  VLINK_DISALLOW_COPY_AND_ASSIGN(FutureAwaiter)
};

/**
 * @class GraphAwaiter
 * @brief Awaiter that suspends until a @c GraphTask reaches @c kStatusDone.
 *
 * @details
 * Installs a single-shot status callback on the graph; on @c kStatusDone the
 * coroutine resume is posted back onto @p loop.  If the graph is already done
 * at the await point, @c await_ready returns @c true and no callback is
 * registered.  Cancelled or never-started graphs leave the coroutine suspended
 * indefinitely; the caller must ensure the graph eventually runs.  The status
 * subscription is unregistered automatically once the awaiter resumes, so
 * multiple coroutines awaiting the same graph are safe.
 *
 * @warning If @p loop closes after the graph becomes done but before the resume
 *          can be posted, @c await_resume() throws @c OperationCancelled.  The
 *          failure resume is delivered on the @c FutureWaitLoop helper thread,
 *          not on the target loop thread.
 */
class VLINK_EXPORT GraphAwaiter final {
 public:
  /**
   * @brief Constructs an awaiter that monitors @p graph for completion.
   *
   * @param loop   Loop on which to resume the coroutine.
   * @param graph  Graph task to monitor.
   */
  GraphAwaiter(MessageLoop& loop, GraphTaskPtr graph) noexcept;

  /**
   * @brief Move-constructs the awaiter.
   */
  GraphAwaiter(GraphAwaiter&&) noexcept;

  /**
   * @brief Move-assigns the awaiter.
   */
  GraphAwaiter& operator=(GraphAwaiter&&) noexcept;

  /**
   * @brief Destructor; unregisters the status callback and abandons any pending resume.
   */
  ~GraphAwaiter();

  /**
   * @brief Short-circuits when the graph is empty or already complete.
   *
   * @return @c true if @c graph_ is null or already @c kStatusDone.
   */
  [[nodiscard]] bool await_ready() const noexcept;

  /**
   * @brief Registers a single-shot status callback waiting for @c kStatusDone.
   *
   * @param handle  Coroutine handle to resume on completion.
   */
  void await_suspend(std::coroutine_handle<> handle);

  /**
   * @brief Verifies that the resume reached the target loop.
   *
   * @throws OperationCancelled if the target loop closed before the resume could be posted.
   */
  void await_resume() const;

 private:
  struct State;

  GraphTaskPtr graph_;
  std::shared_ptr<State> state_;

  VLINK_DISALLOW_COPY_AND_ASSIGN(GraphAwaiter)
};

/**
 * @brief Returns an awaiter that hops the coroutine onto @p loop's thread.
 *
 * @details
 * Use @c co_await @c schedule(loop) to migrate the remainder of a coroutine to
 * @p loop's thread.  On @c kPriorityType loops the @c MessageLoop::kNoPriority
 * sentinel is internally remapped to @c MessageLoop::kNormalPriority so default
 * coroutines do not sink to the bottom of the queue.
 *
 * @param loop      Target loop to resume on.
 * @param priority  Schedule priority.  Values come from @c MessageLoop::Priority
 *                  (@c kNoPriority is FIFO, @c kNormalPriority is 100, etc.).
 *                  Honoured only on @c kPriorityType loops.
 * @return @c LoopAwaiter ready to be @c co_await-ed.
 */
[[nodiscard]] VLINK_EXPORT LoopAwaiter schedule(MessageLoop& loop,
                                                uint16_t priority = MessageLoop::kNoPriority) noexcept;

/**
 * @brief Returns an awaiter that yields once back to @p loop's queue.
 *
 * @param loop      Loop owning the coroutine.
 * @param priority  Re-post priority from @c MessageLoop::Priority; honoured only
 *                  on @c kPriorityType loops.
 * @return @c LoopAwaiter ready to be @c co_await-ed.
 */
[[nodiscard]] VLINK_EXPORT LoopAwaiter yield(MessageLoop& loop, uint16_t priority = MessageLoop::kNoPriority) noexcept;

/**
 * @brief Returns an awaiter that suspends for @p ms milliseconds.
 *
 * @param loop      Loop on which the coroutine resumes after the delay.
 * @param ms        Delay in milliseconds. Zero still posts to the target loop.
 * @param priority  Resume priority from @c MessageLoop::Priority; honoured only
 *                  on @c kPriorityType loops.
 * @param token     Ends the delay early on cancellation. Check the token after resuming.
 * @return @c LoopAwaiter ready to be @c co_await-ed.
 */
[[nodiscard]] VLINK_EXPORT LoopAwaiter delay_ms(MessageLoop& loop, uint32_t ms,
                                                uint16_t priority = MessageLoop::kNoPriority,
                                                CancellationToken token = {}) noexcept;

/**
 * @brief Returns an awaiter that suspends until @p fut is ready, resuming on @p loop.
 *
 * @tparam TypeT  Result type stored in the future.
 * @param loop  Loop on which the coroutine resumes once @p fut is ready.
 * @param fut   Future to await; ownership is transferred into the awaiter.
 * @return @c FutureAwaiter ready to be @c co_await-ed.
 */
template <typename TypeT>
[[nodiscard]] FutureAwaiter<TypeT> await_future(MessageLoop& loop, std::future<TypeT> fut) noexcept;

/**
 * @brief Schedules a top-level @c Task<void> on @p loop (fire-and-forget).
 *
 * @details
 * The coroutine begins executing on @p loop's thread.  Ownership of the task
 * frame is transferred to an internal detached coroutine, which destroys itself
 * and the task frame once the body completes.  Exceptions thrown from the task are caught by
 * @c DetachedTask::unhandled_exception, logged at error level and swallowed:
 * the loop continues running.
 *
 * @par Joining from synchronous code
 * Use the three-argument @c co_spawn overload with a callback to bridge to a
 * @c std::promise / @c std::future pair, then wait on the future:
 * @code
 *   std::promise<void> p;
 *   auto fut = p.get_future();
 *   Co::co_spawn(loop, my_void_task(), [&p]() { p.set_value(); });
 *   fut.wait();
 * @endcode
 *
 * @note If @c my_void_task throws, the callback is not invoked and @c fut
 *       never becomes ready.  Either catch inside @c my_void_task or use a
 *       value-returning task that converts errors into a sentinel result.
 *
 * @param loop  Loop on which the coroutine starts running.
 * @param task  Task to spawn; ownership is transferred into the call.
 */
VLINK_EXPORT void co_spawn(MessageLoop& loop, Task<void>&& task);

/**
 * @brief Same as @c co_spawn, with an explicit dispatch priority.
 *
 * @param loop      Loop on which the coroutine starts running.
 * @param task      Task to spawn; ownership is transferred into the call.
 * @param priority  Schedule priority; honoured only on @c kPriorityType loops.
 */
VLINK_EXPORT void co_spawn_with_priority(MessageLoop& loop, Task<void>&& task, uint16_t priority);

/**
 * @brief Schedules a top-level @c Task<TypeT> with a completion callback.
 *
 * @details
 * The task starts on @p loop. The callback runs on the thread that completes
 * the task, which can differ if the task switches loops.
 *
 * @warning An uncaught exception is logged and skips @p on_complete. To observe
 *          failures, await the task directly or use @c when_all, @c when_any
 *          or @c sequence.
 *
 * @tparam TypeT      Result type produced by the task.
 * @tparam CallbackT  Callable invoked with the task's result on success.
 * @param loop         Loop on which the coroutine starts running.
 * @param task         Task to spawn; ownership is transferred into the call.
 * @param on_complete  Completion callback invoked on the completing thread on success.
 */
template <typename TypeT, typename CallbackT,
          // NOLINTNEXTLINE(modernize-use-constraints)
          typename = std::enable_if_t<!std::is_integral_v<std::remove_reference_t<CallbackT>>>>
void co_spawn(MessageLoop& loop, Task<TypeT>&& task, CallbackT&& on_complete);

/**
 * @brief Same as the value-returning @c co_spawn, with an explicit dispatch priority.
 *
 * @tparam TypeT      Result type produced by the task.
 * @tparam CallbackT  Callable invoked with the task's result on success.
 * @param loop         Loop on which the coroutine starts running.
 * @param task         Task to spawn; ownership is transferred into the call.
 * @param on_complete  Completion callback invoked on the completing thread on success.
 * @param priority     Schedule priority; honoured only on @c kPriorityType loops.
 */
template <typename TypeT, typename CallbackT,
          // NOLINTNEXTLINE(modernize-use-constraints)
          typename = std::enable_if_t<!std::is_integral_v<std::remove_reference_t<CallbackT>>>>
void co_spawn_with_priority(MessageLoop& loop, Task<TypeT>&& task, CallbackT&& on_complete, uint16_t priority);

/**
 * @brief Returns an awaiter that suspends until @p graph reaches @c kStatusDone.
 *
 * @param loop   Loop on which to resume the coroutine.
 * @param graph  Graph task to monitor; must be non-null.
 * @return @c GraphAwaiter ready to be @c co_await-ed.
 * @throws std::invalid_argument if @p graph is null.
 */
[[nodiscard]] VLINK_EXPORT GraphAwaiter await_graph(MessageLoop& loop, GraphTaskPtr graph);

/**
 * @brief Schedules a callback on a message loop using @c Schedule::Config timing and priority.
 *
 * @details
 * The delay belongs to the current run of @p loop. The callback is posted at the
 * requested priority unless cancelled. Cancellation before execution skips the callback.
 * Scheduling and execution timeouts and a rejected post throw @c std::runtime_error.
 * Callback exceptions propagate to the awaiting coroutine. Discarding an accepted
 * callback breaks its promise. Closing the loop before resumption reports
 * @c vlink::Exception::OperationCancelled.
 *
 * @tparam CallbackT  Callable returning @c void.
 * @param loop      Loop on which the callback is scheduled.
 * @param config    Schedule envelope copied into the coroutine frame.
 * @param callback  Callable owned by the coroutine frame until dispatch.
 * @param token     Optional cancellation token.
 * @return @c Task<void> that completes after @p callback returns.
 */
template <typename CallbackT>
[[nodiscard]] Task<void> exec(MessageLoop& loop, Schedule::Config config, CallbackT callback,
                              CancellationToken token = {});

/**
 * @brief Awaits every @c Task<TypeT> in @p tasks and returns their results.
 *
 * @details
 * Each task is dispatched on @p loop. Results are stored in
 * the order of the input vector.  @c when_all waits for every sub-task to
 * finish (success or failure) before completing.  If any sub-task throws, the
 * first exception observed is rethrown from the awaiting @c co_await with its
 * original type preserved; subsequent exceptions from sibling tasks are
 * dropped.  An invalid (moved-from or default-constructed) task fails with
 * @c std::logic_error like a throwing sub-task.
 *
 * @note @p TypeT must be default-constructible; the results vector is
 *       pre-sized via @c std::vector<TypeT>(count).
 *
 * @tparam TypeT  Result type produced by every sub-task.
 * @param loop   Loop on which sub-tasks are spawned and the caller resumes.
 * @param tasks  Sub-tasks to await; ownership is transferred into the call.
 * @return @c Task that resolves to a vector of results in input order.
 */
template <typename TypeT>
[[nodiscard]] Task<std::vector<TypeT>> when_all(MessageLoop& loop, std::vector<Task<TypeT>> tasks);

/**
 * @brief Awaits every @c Task<void> in @p tasks to complete.
 *
 * @details
 * Waits for every sub-task to finish.  If any sub-task throws, the first
 * exception observed is rethrown from the awaiting @c co_await with its
 * original type preserved; subsequent exceptions are dropped.  An invalid
 * task fails with @c std::logic_error like a throwing sub-task.
 *
 * @param loop   Loop on which sub-tasks are spawned and the caller resumes.
 * @param tasks  Sub-tasks to await; ownership is transferred into the call.
 * @return @c Task<void> that completes once every sub-task has finished.
 */
[[nodiscard]] VLINK_EXPORT Task<void> when_all(MessageLoop& loop, std::vector<Task<void>> tasks);

/**
 * @brief Records the index and result of the first @c Task<TypeT> to complete successfully.
 *
 * @details
 * The first successful completion wins. Losing tasks continue running and
 * their results are discarded. @c when_any waits until every sub-task has
 * finished -- this is required to avoid leaking orphaned sub-task frames, since
 * this layer offers no cross-coroutine cancellation.  If "abandon losers"
 * semantics with bounded latency are required, each sub-task itself must
 * respect a deadline.  If every sub-task throws, the first exception observed
 * is rethrown from the awaiting @c co_await; an invalid task counts as one
 * throwing @c std::logic_error.
 *
 * @tparam TypeT  Result type produced by every sub-task.
 * @param loop   Loop on which sub-tasks are spawned and the caller resumes.
 * @param tasks  Sub-tasks to race; ownership is transferred into the call.
 * @return @c Task resolving to @c {winning_index, winning_result}.
 * @throws std::invalid_argument if @p tasks is empty; observed at the awaiting
 *         @c co_await site (since @c when_any is itself a coroutine).
 */
template <typename TypeT>
[[nodiscard]] Task<std::pair<size_t, TypeT>> when_any(MessageLoop& loop, std::vector<Task<TypeT>> tasks);

/**
 * @brief Records the index of the first @c Task<void> to complete successfully.
 *
 * @details
 * The winner (first successful completion) is selected by an atomic
 * compare-exchange; losing tasks continue running until completion.  @c when_any
 * does not return until every sub-task has finished -- this is required to
 * avoid leaking orphaned sub-task frames (no cross-coroutine cancellation is
 * provided).  If every sub-task throws, the first exception observed is
 * rethrown from the awaiting @c co_await; an invalid task counts as one
 * throwing @c std::logic_error.
 *
 * @param loop   Loop on which sub-tasks are spawned and the caller resumes.
 * @param tasks  Sub-tasks to race; ownership is transferred into the call.
 * @return @c Task resolving to the winning sub-task's index.
 * @throws std::invalid_argument if @p tasks is empty; observed at the awaiting
 *         @c co_await site (since @c when_any is itself a coroutine).
 */
[[nodiscard]] VLINK_EXPORT Task<size_t> when_any(MessageLoop& loop, std::vector<Task<void>> tasks);

/**
 * @brief Runs @p tasks sequentially, awaiting each one before starting the next.
 *
 * @details
 * Each valid task starts on @p loop after its predecessor finishes. If a task
 * throws, the caller receives its original exception and no further tasks run.
 * Invalid (moved-from or default-constructed) tasks are skipped.
 *
 * @param loop   Loop on which sub-tasks are spawned and the caller resumes.
 * @param tasks  Sub-tasks to run in order; ownership is transferred into the call.
 * @return @c Task<void> that completes once every sub-task has finished or one threw.
 */
VLINK_EXPORT Task<void> sequence(MessageLoop& loop, std::vector<Task<void>> tasks);

////////////////////////////////////////////////////////////////
/// Details
////////////////////////////////////////////////////////////////

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
inline std::suspend_always PromiseBase::initial_suspend() noexcept { return {}; }

inline std::coroutine_handle<> TaskPromiseBase::FinalAwaiter::await_suspend(std::coroutine_handle<>) const noexcept {
  return continuation ? continuation : std::noop_coroutine();
}

inline TaskPromiseBase::FinalAwaiter TaskPromiseBase::final_suspend() noexcept { return {{}, continuation}; }

inline void TaskPromiseBase::unhandled_exception() noexcept { exception = std::current_exception(); }

template <typename TypeT>
inline Task<TypeT> TaskPromise<TypeT>::get_return_object() noexcept {
  return Task<TypeT>{std::coroutine_handle<TaskPromise<TypeT>>::from_promise(*this)};
}

template <typename TypeT>
template <typename UpT>
inline void TaskPromise<TypeT>::return_value(UpT&& value) noexcept(std::is_nothrow_constructible_v<TypeT, UpT&&>) {
  result.emplace(std::forward<UpT>(value));
}

inline Task<void> TaskPromise<void>::get_return_object() noexcept {
  return Task<void>{std::coroutine_handle<TaskPromise<void>>::from_promise(*this)};
}

inline void TaskPromise<void>::return_void() noexcept {}

template <typename TypeT, typename CallbackT>
inline DetachedTask DetachedTask::run(Task<TypeT> task, CallbackT on_complete) {
  if constexpr (std::is_void_v<TypeT>) {
    co_await std::move(task);
    on_complete();
  } else {
    on_complete(co_await std::move(task));
  }
}

template <typename TypeT>
inline Task<TypeT>::Task(Handle handle) noexcept : handle_(handle) {}

template <typename TypeT>
inline Task<TypeT>::Task(Task&& other) noexcept : handle_(std::exchange(other.handle_, {})) {}

template <typename TypeT>
inline Task<TypeT>& Task<TypeT>::operator=(Task&& other) noexcept {
  if VLIKELY (this != &other) {
    if (handle_) {
      handle_.destroy();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    handle_ = std::exchange(other.handle_, {});
  }

  return *this;
}

template <typename TypeT>
inline Task<TypeT>::~Task() {
  if (handle_) {
    handle_.destroy();
  }
}

template <typename TypeT>
inline bool Task<TypeT>::valid() const noexcept {
  return handle_ != nullptr;
}

template <typename TypeT>
inline bool Task<TypeT>::done() const noexcept {
  return handle_ && handle_.done();
}

template <typename TypeT>
inline bool Task<TypeT>::await_ready() const noexcept {
  if VUNLIKELY (!handle_) {
    return true;
  }

  return handle_.done();
}

template <typename TypeT>
inline std::coroutine_handle<> Task<TypeT>::await_suspend(std::coroutine_handle<> awaiter) noexcept {
  handle_.promise().continuation = awaiter;
  return handle_;
}

template <typename TypeT>
inline TypeT Task<TypeT>::await_resume() {
  if VUNLIKELY (!handle_) {
    throw std::logic_error("vlink::Coroutine::Task::await_resume on invalid Task (moved-from or default-constructed)");
  }

  if VUNLIKELY (handle_.promise().exception) {
    std::rethrow_exception(handle_.promise().exception);
  }

  if constexpr (!std::is_void_v<TypeT>) {
    return std::move(*handle_.promise().result);
  }
}

template <typename TypeT>
inline typename Task<TypeT>::Handle Task<TypeT>::release() noexcept {
  return std::exchange(handle_, {});
}

template <typename TypeT>
inline typename Task<TypeT>::Handle Task<TypeT>::native_handle() const noexcept {
  return handle_;
}

template <typename TypeT>
struct FutureAwaiter<TypeT>::State final : Continuation {
  State(MessageLoop& loop, std::future<TypeT>&& future) noexcept : Continuation(loop), fut(std::move(future)) {}

  std::future<TypeT> fut;
};

template <typename TypeT>
inline FutureAwaiter<TypeT>::FutureAwaiter(MessageLoop& loop, std::future<TypeT> fut) noexcept
    : state_(MemoryResource::make_shared<State>(loop, std::move(fut))) {}

template <typename TypeT>
inline FutureAwaiter<TypeT>::~FutureAwaiter() {
  if (state_) {
    state_->handle.store(nullptr, std::memory_order_release);
  }
}

template <typename TypeT>
inline bool FutureAwaiter<TypeT>::await_ready() const noexcept {
  return !state_ || !state_->fut.valid() ||
         state_->fut.wait_for(std::chrono::nanoseconds::zero()) == std::future_status::ready;
}

template <typename TypeT>
inline void FutureAwaiter<TypeT>::await_suspend(std::coroutine_handle<> handle) {
  state_->handle.store(handle, std::memory_order_release);

  if (state_->fut.wait_for(std::chrono::nanoseconds::zero()) == std::future_status::deferred) {
    if VUNLIKELY (!Continuation::run_deferred_future([state = state_]() mutable {
                    state->fut.wait();
                    Continuation::dispatch(std::move(state));
                  })) {
      throw std::runtime_error("Coroutine::await_future: deferred task post failed");
    }

    return;
  }

  Continuation::register_future_wait([state = state_]() mutable {
    if VUNLIKELY (!state->handle.load(std::memory_order_acquire)) {
      return true;
    }

    if (state->fut.wait_for(std::chrono::nanoseconds::zero()) != std::future_status::ready) {
      return false;
    }

    Continuation::dispatch(std::move(state));
    return true;
  });
}

template <typename TypeT>
inline TypeT FutureAwaiter<TypeT>::await_resume() {
  if VUNLIKELY (!state_) {
    throw Exception::InvalidArgument{"await_future: the awaiter has been moved from"};
  }

  if VUNLIKELY (state_->failed) {
    throw Exception::OperationCancelled{};
  }

  if VUNLIKELY (!state_->fut.valid()) {
    throw Exception::InvalidArgument{"await_future: the future has no shared state"};
  }

  if constexpr (std::is_void_v<TypeT>) {
    state_->fut.get();
  } else {
    return state_->fut.get();
  }
}

template <typename TypeT>
inline FutureAwaiter<TypeT> await_future(MessageLoop& loop, std::future<TypeT> fut) noexcept {
  return FutureAwaiter<TypeT>{loop, std::move(fut)};
}

template <typename TypeT, typename CallbackT, typename>
inline void co_spawn(MessageLoop& loop, Task<TypeT>&& task, CallbackT&& on_complete) {
  co_spawn_with_priority<TypeT, CallbackT>(loop, std::move(task), std::forward<CallbackT>(on_complete), 0);
}

template <typename TypeT, typename CallbackT, typename>
inline void co_spawn_with_priority(MessageLoop& loop, Task<TypeT>&& task, CallbackT&& on_complete, uint16_t priority) {
  DetachedTask::run(std::move(task), std::forward<CallbackT>(on_complete)).post(CoroutineTarget(loop), priority);
}

template <typename CallbackT>
inline Task<void> exec(MessageLoop& loop, Schedule::Config config, CallbackT callback, CancellationToken token) {
  const auto now = [steady = !loop.is_sim_lock()](uint64_t& epoch) {
    return steady ? vlink::Clock::steady_now_ns() : vlink::Clock::sample_now_ns(epoch);
  };

  uint64_t submit_epoch = 0U;
  const uint64_t submitted_ns = config.schedule_timeout_ms > 0U ? now(submit_epoch) : 0U;

  if (config.delay_ms > 0U) {
    co_await delay_ms(loop, config.delay_ms, config.priority, token);
  }

  if VUNLIKELY (token.is_cancellation_requested()) {
    co_return;
  }

  const CoroutineTarget target(loop);
  std::packaged_task<void()> task(
      [cb = std::move(callback), token, config, now, submit_epoch, submitted_ns, target]() mutable {
        if VUNLIKELY (!target.current()) {
          throw Exception::OperationCancelled{};
        }

        if VUNLIKELY (token.is_cancellation_requested()) {
          return;
        }

        const bool need_time = config.schedule_timeout_ms > 0U || config.execution_timeout_ms > 0U;
        uint64_t start_epoch = 0U;
        const uint64_t start_ns = need_time ? now(start_epoch) : 0U;

        if (config.schedule_timeout_ms > 0U) {
          const uint64_t timeout_ms = static_cast<uint64_t>(config.delay_ms) + config.schedule_timeout_ms;

          if VUNLIKELY (start_epoch == submit_epoch && start_ns >= submitted_ns &&
                        (start_ns - submitted_ns) / 1'000'000ULL > timeout_ms) {
            throw std::runtime_error("Coroutine::exec: schedule timeout");
          }
        }

        cb();

        if (config.execution_timeout_ms > 0U) {
          uint64_t end_epoch = 0U;
          const uint64_t end_ns = now(end_epoch);

          if VUNLIKELY (end_epoch == start_epoch && end_ns >= start_ns &&
                        (end_ns - start_ns) / 1'000'000ULL > config.execution_timeout_ms) {
            throw std::runtime_error("Coroutine::exec: execution timeout");
          }
        }
      });

  auto result = await_future(loop, task.get_future());

  if VUNLIKELY (!target.submit(std::move(task), config.priority, token)) {
    if (token.is_cancellation_requested()) {
      co_return;
    }

    if (!target.current()) {
      throw Exception::OperationCancelled{};
    }

    throw std::runtime_error("Coroutine::exec: post_task failed");
  }

  co_await result;
}

/// @cond INTERNAL
class VLINK_EXPORT TaskGroup : public Continuation {
 public:
  TaskGroup(MessageLoop& loop, size_t count, const char* abort_message) noexcept;

  template <typename StateT>
  struct Join final : std::suspend_always {
    explicit Join(const std::shared_ptr<StateT>& owner) noexcept : group(owner) {}

    ~Join() { group->handle.store(nullptr, std::memory_order_release); }

    void await_suspend(std::coroutine_handle<> handle) const {
      group->handle.store(handle, std::memory_order_release);

      if (group->arrive()) {
        Continuation::dispatch(group);
      }
    }

    void await_resume() const {
      if VUNLIKELY (group->failed) {
        throw Exception::OperationCancelled{};
      }
    }

    const std::shared_ptr<StateT>& group;
  };

  template <typename TypeT, typename StateT>
  static void start(Task<TypeT>&& task, size_t index, const std::shared_ptr<StateT>& state) {
    run(index, Member<TypeT, StateT>{std::move(task), state}).post(state->target, 0U);
  }

  std::exception_ptr error;

 private:
  bool arrive() noexcept { return remaining_.fetch_sub(1U, std::memory_order_acq_rel) == 1U; }

  template <typename TypeT, typename StateT>
  struct Member final {
    Member(Task<TypeT>&& inner, const std::shared_ptr<StateT>& group) noexcept : task(std::move(inner)), state(group) {}

    Member(Member&&) noexcept = default;

    ~Member() {
      if VUNLIKELY (state) {
        finish(std::make_exception_ptr(std::runtime_error(state->abort_message_)));
      }
    }

    void finish(std::exception_ptr exception = {}) {
      if VUNLIKELY (exception && !state->error_set_.test_and_set(std::memory_order_relaxed)) {
        state->error = std::move(exception);
      }

      task = {};
      auto group = std::move(state);

      if (group->arrive()) {
        Continuation::dispatch(std::move(group));
      }
    }

    Task<TypeT> task;
    std::shared_ptr<StateT> state;
  };

  template <typename TypeT, typename StateT>
  static DetachedTask run(size_t index, Member<TypeT, StateT> member) {
    std::exception_ptr exception;

    try {
      if constexpr (std::is_void_v<TypeT>) {
        co_await member.task;

        if constexpr (!std::is_same_v<StateT, TaskGroup>) {
          member.state->complete(index);
        }
      } else {
        member.state->complete(index, co_await member.task);
      }
    } catch (...) {
      exception = std::current_exception();
    }

    member.finish(std::move(exception));
  }

  std::atomic<size_t> remaining_{0U};  ///< One arrival per child plus the joining coroutine.
  const char* abort_message_{nullptr};
  std::atomic_flag error_set_;
};
/// @endcond

template <typename TypeT>
inline Task<std::vector<TypeT>> when_all(MessageLoop& loop, std::vector<Task<TypeT>> tasks) {
  static_assert(std::is_default_constructible_v<TypeT>,
                "Co::when_all<T>: T must be default-constructible (results vector pre-sized).");

  if VUNLIKELY (tasks.empty()) {
    co_return std::vector<TypeT>{};
  }

  struct State final : TaskGroup {
    using TaskGroup::TaskGroup;

    void complete(size_t index, TypeT&& value) {
      if constexpr (std::is_same_v<TypeT, bool>) {
        std::lock_guard lock(mtx);
        results[index] = value;
      } else {
        results[index] = std::move(value);
      }
    }

    std::mutex mtx;
    std::vector<TypeT> results;
  };

  auto group = MemoryResource::make_shared<State>(loop, tasks.size(),
                                                  "vlink::Coroutine::when_all: sub-task aborted before completion");
  group->results.resize(tasks.size());

  for (size_t i = 0; i < tasks.size(); ++i) {
    TaskGroup::start(std::move(tasks[i]), i, group);
  }

  co_await TaskGroup::Join{group};

  if VUNLIKELY (group->error) {
    std::rethrow_exception(group->error);
  }

  co_return std::move(group->results);
}

template <typename TypeT>
inline Task<std::pair<size_t, TypeT>> when_any(MessageLoop& loop, std::vector<Task<TypeT>> tasks) {
  if VUNLIKELY (tasks.empty()) {
    throw std::invalid_argument("vlink::Coroutine::when_any: tasks must not be empty");
  }

  struct State final : TaskGroup {
    using TaskGroup::TaskGroup;

    using Winner = std::pair<size_t, TypeT>;

    void complete(size_t index, TypeT&& value) {
      if constexpr (std::is_nothrow_move_constructible_v<TypeT>) {
        if (!claimed.test_and_set(std::memory_order_relaxed)) {
          winner.emplace(index, std::move(value));
        }
      } else if (!claimed.test(std::memory_order_relaxed)) {
        auto candidate = std::make_unique<Winner>(index, std::move(value));

        if (!claimed.test_and_set(std::memory_order_relaxed)) {
          winner = std::move(candidate);
        }
      }
    }

    std::atomic_flag claimed;
    std::conditional_t<std::is_nothrow_move_constructible_v<TypeT>, std::optional<Winner>, std::unique_ptr<Winner>>
        winner;
  };

  auto group = MemoryResource::make_shared<State>(loop, tasks.size(),
                                                  "vlink::Coroutine::when_any: sub-task aborted before completion");

  for (size_t i = 0; i < tasks.size(); ++i) {
    TaskGroup::start(std::move(tasks[i]), i, group);
  }

  co_await TaskGroup::Join{group};

  if VUNLIKELY (!group->winner) {
    std::rethrow_exception(group->error);
  }

  co_return std::move(*group->winner);
}

}  // namespace Coroutine

/**
 * @namespace vlink::Co
 * @brief Short alias for @c vlink::Coroutine.
 *
 * @details
 * Lets user code write @c vlink::Co::Task / @c vlink::Co::yield(loop) etc.
 * @c vlink::Co and @c vlink::Coroutine refer to the same namespace.
 */
namespace Co = Coroutine;  // NOLINT(readability-identifier-naming)

}  // namespace vlink

#endif  // VLINK_ENABLE_COROUTINE
