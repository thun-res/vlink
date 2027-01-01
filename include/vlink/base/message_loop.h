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
 * @file message_loop.h
 * @brief Single-threaded task dispatcher with three queue backends, timers and scheduling envelopes.
 *
 * @details
 * @c MessageLoop is VLink's serial task executor.  It owns a bounded task queue and the timer
 * registry attached to it; tasks posted from any thread execute in order on the loop's own
 * thread.  Three queue implementations are available; the choice is fixed at construction.
 *
 * @par Dispatch mode table
 *
 * | Queue type        | Backend                              | Capacity | Properties                  |
 * | ----------------- | ------------------------------------ | -------- | --------------------------- |
 * | @c kNormalType    | @c mutex @c + @c std::deque (or pmr) |   10000  | FIFO, lock-based (default)  |
 * | @c kLockfreeType  | @c MpmcQueue<Callback>               |   10000  | Lock-free MPMC              |
 * | @c kPriorityType  | Two pmr priority queues              |   10000  | Droppable / protected split |
 *
 * Back-pressure on a full queue is selected by @c Strategy: @c kOptimizationStrategy retries
 * up to ten times, waiting up to 1 ms for capacity each time, before dropping an eligible task, @c kPopStrategy drops
 * immediately, and @c kBlockStrategy waits for capacity on lock-based queues or retries indefinitely
 * on the lock-free queue.  Idle dispatch may briefly spin before sleeping on a condition
 * variable and is independent of @c Strategy.  A blocking post issued from the
 * @c run(), @c async_run() or @c spin_once() thread into its own full queue is rejected.
 *
 * @par Lifecycle diagram
 *
 * @verbatim
 *                          run() / async_run()
 *   +--------+                        |
 *   |  idle  | ----- async_run -----> | spawn thread
 *   +--------+                        |
 *      ^                              v
 *      |                          +--------+
 *      |   wait_for_quit          | active |  <-- post_task / exec_task
 *      |       (joined)           +--------+
 *      |                              |
 *      |                       quit() | quit(true)
 *      |                              v
 *      |                          +--------+
 *      +------- on_end() -------- | drain  | -- pending tasks --> dropped
 *                                 +--------+
 * @endverbatim
 *
 * @par Priority levels
 *
 * | Symbol                  | Value | Notes                          |
 * | ----------------------- | ----- | ------------------------------ |
 * | @c kNoPriority          | 0     | FIFO sentinel                  |
 * | @c kLowestPriority      | 1     | Lowest real priority           |
 * | @c kTimerPriority       | 50    | Reserved for timer callbacks   |
 * | @c kNormalPriority      | 100   | Default user-task priority     |
 * | @c kHighestPriority     | 65535 | Highest priority               |
 *
 * @par Example
 * @code
 *   vlink::MessageLoop loop(vlink::MessageLoop::kPriorityType);
 *   loop.async_run();
 *
 *   loop.post_task([] { do_work(); });
 *   loop.post_task_with_priority([] { urgent(); }, vlink::MessageLoop::kHighestPriority);
 *
 *   auto fut = loop.invoke_task([]() -> int { return compute(); });
 *   int result = fut.get();   // wait from a different thread
 *
 *   loop.quit();
 *   loop.wait_for_quit();
 * @endcode
 *
 * @note Maximum queue depth is @c 10000 (@c kMaxTaskSize) and maximum timer count is @c 256
 *       (@c kMaxTimerSize).  Blocking @c .get() on the future returned by @c invoke_task from
 *       inside the loop thread deadlocks; always call it from another thread.
 */

#pragma once

#include <atomic>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "./condition_variable.h"
#include "./functional.h"
#include "./schedule.h"
#include "./task_handle.h"
#include "./timer.h"

namespace vlink {

/**
 * @class MessageLoop
 * @brief Serial task dispatcher with selectable queue backend and bounded timer registry.
 *
 * @details
 * Owns a thread that pulls tasks from a bounded queue and fires timer callbacks.  Other threads
 * may post via @c post_task, @c post_task_with_priority, @c invoke_task or @c exec_task from
 * any context.  The class is the building block of @c MultiLoop and the engine target of
 * @c GraphTask::execute.
 */
class VLINK_EXPORT MessageLoop {
 public:
  /**
   * @brief Callback type for tasks and event handlers.
   *
   * @details
   * Move-only so move-only targets such as @c std::packaged_task or lambdas holding
   * @c std::unique_ptr can be posted directly without a shared trampoline.
   */
  using Callback = MoveFunction<void()>;

  /**
   * @brief Internal queue implementation type.
   */
  enum Type : uint8_t {
    kNormalType = 0,    ///< Mutex-protected FIFO queue (default).
    kLockfreeType = 1,  ///< Lock-free MPMC queue.
    kPriorityType = 2,  ///< Priority-ordered queue with droppable / protected split.
  };

  /**
   * @brief Back-pressure strategy applied when the bounded queue is at capacity.
   *
   * @details
   * Idle dispatch is independent of this enum and may briefly spin before sleeping on a
   * condition variable; this enum only affects the push side.
   */
  enum Strategy : uint8_t {
    kOptimizationStrategy = 0,  ///< Retry up to ten times, then drop one eligible task and push.
    kPopStrategy = 1,           ///< Drop one eligible task immediately and push.
    kBlockStrategy = 2,         ///< Wait for capacity on lock-based queues; retry on lock-free.
  };

  /**
   * @brief Built-in priority levels for @c kPriorityType loops; higher values dispatch first.
   */
  enum Priority : uint16_t {
    kNoPriority = 0,                                          ///< FIFO sentinel.
    kLowestPriority = 1,                                      ///< Lowest real priority.
    kTimerPriority = 50,                                      ///< Reserved for timer callbacks.
    kNormalPriority = 100,                                    ///< Default user-task priority.
    kHighestPriority = std::numeric_limits<uint16_t>::max(),  ///< Highest priority.
  };

  /**
   * @brief Lifetime gate shared with cross-thread observers.
   *
   * @details
   * Callers hold a shared lock on @c mtx while accessing the loop.  Destruction first
   * wakes blocked producers, then takes the exclusive lock and clears @c alive before
   * releasing resources.  During Windows process termination, when all other threads
   * have already stopped, the destructor performs only the atomic store.  Obtain via
   * @c get_alive_state.
   */
  struct AliveState final {
    std::shared_mutex mtx;
    std::atomic_bool alive{true};
    std::atomic<uint64_t> generation{0U};
  };

  /**
   * @brief Constructs a loop with the default @c kNormalType queue.
   */
  MessageLoop();

  /**
   * @brief Constructs a loop with the given queue type.
   *
   * @param type  Queue implementation.
   */
  explicit MessageLoop(Type type);

  /**
   * @brief Destructor; requests quit and joins the dispatcher thread if needed.
   *
   * @details During Windows process termination it skips cross-thread cleanup and releases its
   * private state without destroying it because the owning threads have already stopped.
   *
   * @warning The loop must not be destroyed from its own dispatcher thread -- that is, from
   *          inside a task, timer callback or event handler it is running.  A thread cannot
   *          join itself, so the destructor logs the situation and the join then terminates
   *          the process.  Destroy the loop from another thread, or post the deletion
   *          elsewhere.
   */
  virtual ~MessageLoop();

  /**
   * @brief Sets a human-readable name visible to profiling tools.
   *
   * @param name  Loop name.
   */
  void set_name(const std::string& name);

  /**
   * @brief Returns the loop name set via @c set_name.
   *
   * @return Reference to the stored name.
   */
  [[nodiscard]] const std::string& get_name() const;

  /**
   * @brief Returns the queue type this loop was constructed with.
   *
   * @return Queue type.
   */
  [[nodiscard]] Type get_type() const;

  /**
   * @brief Returns the active back-pressure strategy.
   *
   * @return Current strategy.
   */
  [[nodiscard]] Strategy get_strategy() const;

  /**
   * @brief Replaces the back-pressure strategy.
   *
   * @details
   * Wakes producers already waiting under the dispatcher-wide @c kBlockStrategy so they can
   * observe the new strategy.  A producer using an explicit @c TaskOverflowPolicy::kBlock
   * remains blocked until it is cancelled, queue capacity becomes available, or the loop quits.
   *
   * @param strategy  New dispatcher-wide strategy.
   */
  void set_strategy(Strategy strategy);

  /**
   * @brief Selects the time source for timers, @c Schedule timeouts and coroutine delays.
   *
   * @details Active timers, including @c exec_task() posting delays, restart only when the
   * underlying time source changes.
   * @c Schedule budgets keep the clock selected at dispatch.  Coroutine delays keep the clock
   * selected at suspension.  The queue watchdog (@c get_max_elapsed_time) always uses steady time.
   *
   * @param enable  @c true follows the process clock (including plugins).  @c false uses steady time by default.
   */
  void set_sim_lock(bool enable) noexcept;

  /**
   * @brief Reports whether this loop follows @c vlink::Clock.
   *
   * @return @c true when simulation timing is enabled.
   */
  [[nodiscard]] bool is_sim_lock() const noexcept;

  /**
   * @brief Registers a callback fired once at loop thread startup.
   *
   * @details
   * Must be registered before @c run / @c async_run; later calls are ignored.
   *
   * @param callback  Startup handler.
   */
  void register_begin_handler(Callback&& callback);

  /**
   * @brief Registers a callback fired once when the loop thread exits.
   *
   * @details
   * Must be registered before @c run / @c async_run; later calls are ignored.
   *
   * @param callback  Shutdown handler.
   */
  void register_end_handler(Callback&& callback);

  /**
   * @brief Registers a callback for @c on_idle(), which may run with new tasks pending.
   *
   * @details
   * Must be registered before @c run / @c async_run; later calls are ignored.
   *
   * @param callback  Idle handler.
   */
  void register_idle_handler(Callback&& callback);

  /**
   * @brief Runs the loop on the calling thread until @c quit is requested.
   *
   * @return @c true after a normal exit; @c false while another run, manual spin or shutdown is active.
   */
  bool run();

  /**
   * @brief Starts the loop on a new background thread.
   *
   * @details The default task dispatcher logs unhandled @c std::exception errors and continues processing tasks.
   *
   * @return @c true when the thread was started; @c false while another run, manual spin or shutdown is active.
   */
  bool async_run();

  /**
   * @brief Alias of @c run blocking the calling thread.
   *
   * @return Same return value as @c run.
   */
  bool spin();

  /**
   * @brief Processes one batch of pending tasks and timers on the calling thread.
   *
   * @param block  When @c true (default) blocks if the queue is empty; when @c false returns immediately.
   * @return @c false when quitting, when another consumer owns the loop, or when re-entering
   *         a manual spin, timer transfer or timer callback that must run serially again.
   */
  bool spin_once(bool block = true);

  /**
   * @brief Requests the loop to exit.
   *
   * @details
   * With @p force @c == @c false the current batch finishes and the loop exits afterwards.  With
   * @p force @c == @c true the in-flight batch is also aborted.  Tasks queued after the request
   * are rejected.  Returns @c false when @c quit had already been called (only meaningful when
   * @p force is @c false).
   *
   * @warning This is not a drain.  Tasks still sitting in the queue when @c quit is called are
   *          discarded, not executed, regardless of @p force; only the batch already claimed by
   *          the dispatcher runs to completion.  A successful @c post_task therefore guarantees
   *          admission, not delivery -- post through @c post_task_handle to observe the
   *          @c TaskExecutionState::kDropped outcome.
   *
   * @param force  When @c true, also discards the in-flight batch.  Default: @c false.
   * @return @c true when the quit signal was accepted.
   */
  bool quit(bool force = false);

  /**
   * @brief Waits until the loop has fully exited.
   *
   * @param ms     Maximum wait in milliseconds; @c Timer::kInfinite means no limit.
   * @param check  When @c true (default) rejects calls from the loop's own thread.
   * @return @c true if the loop exited before the timeout.
   */
  bool wait_for_quit(int ms = Timer::kInfinite, bool check = true);

  /**
   * @brief Posts a task for execution on the loop thread.
   *
   * @details
   * Thread-safe.  Returns @c false when the loop is quitting or the configured @c Strategy
   * cannot make room for the new task.  Re-entry during timer transfer or queue reset is
   * rejected.  A nested lock-free submission cannot wait on or evict from the same full queue.
   *
   * @param callback  Task to post.
   * @return @c true when the task was enqueued.
   */
  bool post_task(Callback&& callback);

  /**
   * @brief Tracked variant of @c post_task returning a @c TaskHandle.
   *
   * @param callback  Task to post.
   * @param options   Optional overflow / drop / cancellation policy.
   * @return Handle bound to the posted task; valid even when posting was rejected.
   */
  [[nodiscard]] TaskHandle post_task_handle(Callback&& callback, const PostTaskOptions& options = {});

  /**
   * @brief Posts a task with an explicit priority on a @c kPriorityType loop.
   *
   * @details
   * Higher values dispatch first, with FIFO ordering among ties.  During continuous execution,
   * a bounded number of higher-priority arrivals may overtake the current batch between callbacks.
   * @c spin_once keeps its initial snapshot.  Non-priority loops reject the call and return @c false.
   *
   * @param callback  Task to post.
   * @param priority  Dispatch priority in @c [kLowestPriority, @c kHighestPriority].
   * @return @c true when the task was enqueued.
   */
  bool post_task_with_priority(Callback&& callback, uint16_t priority);

  /**
   * @brief Tracked variant of @c post_task_with_priority returning a @c TaskHandle.
   *
   * @param callback  Task to post.
   * @param priority  Dispatch priority.
   * @param options   Optional overflow / drop / cancellation policy.
   * @return Handle bound to the posted task.
   */
  [[nodiscard]] TaskHandle post_task_with_priority_handle(Callback&& callback, uint16_t priority,
                                                          const PostTaskOptions& options = {});

  /**
   * @brief Schedules a @c void-returning callable and returns a chainable @c Schedule::Status.
   *
   * @details
   * @c Schedule::Config carries the delay, priority and timeout fields.  The returned status
   * supports @c on_catch / @c on_schedule_timeout / @c on_execution_timeout chaining.  Posting is
   * deferred until the handle is committed (when the temporary handle is destroyed at the end of
   * the fluent expression), so every continuation is registered before the task runs.  A caller
   * that stores the handle instead of consuming it inline must call @c Schedule::Status::dispatch()
   * to post the task and learn whether it was accepted.
   *
   * @tparam CallbackT  Callable returning @c void.
   * @param config    Scheduling envelope.
   * @param callback  Callable to schedule.
   * @param token     Cancellation before dispatch rejects the task.  Before execution it skips the entire chain.
   * @return Chainable status object.
   */
  // NOLINTNEXTLINE(modernize-use-constraints)
  template <typename CallbackT, typename = std::enable_if_t<!std::is_convertible_v<CallbackT, Schedule::RetCallback>>>
  Schedule::Status exec_task(const Schedule::Config& config, CallbackT&& callback, const CancellationToken& token = {});

  /**
   * @brief Schedules a @c bool-returning callable and returns a chainable @c Schedule::RetStatus.
   *
   * @details
   * @c on_then fires when the callable returns @c true; @c on_else fires when it returns @c false.
   * Posting is deferred until the handle is committed (destroyed at the end of the fluent
   * expression), guaranteeing every continuation is registered first; a stored handle must call
   * @c Schedule::Status::dispatch() to post it.
   *
   * @tparam CallbackT  Callable returning @c bool.
   * @param config    Scheduling envelope.
   * @param callback  Callable to schedule.
   * @param token     Cancellation before dispatch rejects the task.  Before execution it skips the entire chain.
   * @return Chainable status object.
   */
  // NOLINTNEXTLINE(modernize-use-constraints)
  template <typename CallbackT, typename = std::enable_if_t<std::is_convertible_v<CallbackT, Schedule::RetCallback>>>
  Schedule::RetStatus exec_task(const Schedule::Config& config, CallbackT&& callback,
                                const CancellationToken& token = {});

  /**
   * @brief Releases cancelled @c exec_task() callbacks still waiting on their delay timers.
   */
  void release_cancelled_timers();

  /**
   * @brief Wakes the loop thread if it is suspended in its idle wait.
   *
   * @details
   * Concurrent calls coalesce; only the first one after the previous wakeup actually signals.
   *
   * @return @c true when a wakeup is pending (newly issued or already in flight).
   */
  bool wakeup();

  /**
   * @brief Recreates the lock-free queue, clearing all queued tasks and counters.
   *
   * @details
   * Applies only to @c kLockfreeType loops; on other types the call is a no-op.  Must be invoked
   * while the loop is stopped.  An active run, manual spin or reset excludes another reset.
   *
   * @note The caller must also ensure no other thread is posting concurrently.  Producers that
   *       are already inside the queue are waited for, but the reset is logged and skipped if
   *       they do not leave within one second rather than replacing a ring still in use.
   */
  void reset_lockfree_capacity();

  /**
   * @brief Reports whether the loop is currently running.
   *
   * @return @c true between a successful start and the corresponding @c quit.
   */
  [[nodiscard]] bool is_running() const;

  /**
   * @brief Reports whether @c quit has been requested and the loop is winding down.
   *
   * @return @c true once @c quit has been observed.
   */
  [[nodiscard]] bool is_ready_to_quit() const;

  /**
   * @brief Reports whether the loop is currently executing a task.
   *
   * @return @c true while a callback is on the call stack inside the loop.
   */
  [[nodiscard]] bool is_busy() const;

  /**
   * @brief Returns the current pending task count.
   *
   * @return Pending task count.  The lock-free count includes reserved slots until release.
   */
  [[nodiscard]] size_t get_task_count() const;

  /**
   * @brief Waits until the loop has drained its queue and is not executing a task.
   *
   * @param ms     Maximum wait in milliseconds; @c Timer::kInfinite means no limit.
   * @param check  When @c true (default) rejects calls from the loop's own thread.
   * @return @c true when the idle condition was reached within @p ms.
   */
  virtual bool wait_for_idle(int ms = Timer::kInfinite, bool check = true);

  /**
   * @brief Returns the maximum queue depth.
   *
   * @return @c kMaxTaskSize (@c 10000) by default.
   */
  [[nodiscard]] virtual size_t get_max_task_count() const;

  /**
   * @brief Returns the maximum number of timers that can be attached.
   *
   * @return @c kMaxTimerSize (@c 256) by default.
   */
  [[nodiscard]] virtual size_t get_max_timer_count() const;

  /**
   * @brief Returns the maximum allowed task execution time in milliseconds.
   *
   * @details
   * Tasks exceeding this duration trigger @c on_task_timeout.  Zero disables the check.
   *
   * @return Maximum execution time in milliseconds.
   */
  [[nodiscard]] virtual uint32_t get_max_elapsed_time() const;

  /**
   * @brief Reports whether the calling thread is owned by this loop.
   *
   * @details
   * Detects callbacks that re-enter the loop synchronously.  For @c MultiLoop this also covers
   * worker threads of the underlying pool.
   *
   * @return @c true when called from a thread belonging to this loop.
   */
  [[nodiscard]] virtual bool is_in_same_thread() const;

  /**
   * @brief Returns the shared lifetime flag used by cross-thread bridges.
   *
   * @details
   * The returned @c AliveState outlives this loop.  Adapters that need to post continuations
   * back to this loop should shared-lock @c mtx, re-check @c alive, and only call back while still
   * holding the lock.
   *
   * @return Shared handle; never null while the loop object is alive.
   */
  [[nodiscard]] std::shared_ptr<AliveState> get_alive_state() const;

  /**
   * @brief Dispatches a callable to the loop thread and returns a @c std::future for the result.
   *
   * @details
   * Thread-safe.  When posting fails the returned future becomes ready with
   * @c std::future_error / @c broken_promise.
   *
   * @warning Do not call @c .get() on the future from the loop's own thread; doing so deadlocks.
   *
   * @tparam FunctionT  Callable type.
   * @tparam ArgsT      Argument types.
   * @param function  Callable to dispatch.
   * @param args      Arguments copied or moved into owned storage and then moved into the call.
   *                  Use @c std::ref to borrow an argument explicitly.
   * @return Future that becomes ready after the callable completes.
   */
  template <class FunctionT, class... ArgsT>
  [[nodiscard]] auto invoke_task(FunctionT&& function, ArgsT&&... args);

  /**
   * @brief Priority variant of @c invoke_task; requires a @c kPriorityType loop.
   *
   * @tparam FunctionT  Callable type.
   * @tparam ArgsT      Argument types.
   * @param function  Callable to dispatch.
   * @param priority  Dispatch priority.
   * @param args      Arguments copied or moved into owned storage and then moved into the call.
   *                  Use @c std::ref to borrow an argument explicitly.
   * @return Future that becomes ready after the callable completes.
   */
  template <class FunctionT, class... ArgsT>
  [[nodiscard]] auto invoke_task_with_priority(FunctionT&& function, uint16_t priority, ArgsT&&... args);

 protected:
  /**
   * @brief Registers a subclass wait condition to wake when @c quit() is requested.
   *
   * @details Call during construction.  Both objects must remain valid until the last @c quit() call returns,
   *          including forced quit after the loop stops.  The thread calling @c quit() must not hold @p mtx.
   *
   * @param mtx Mutex used by the subclass wait.
   * @param cv  Condition to notify on quit.
   */
  void register_quit_condition(std::mutex& mtx, ConditionVariable& cv);

  /** @brief Registers a wait condition that accepts a custom lock. */
  void register_quit_condition(std::mutex& mtx, ConditionVariableAny& cv);

  /**
   * @brief Posts an untracked task with explicit overflow and drop policies.
   *
   * @details
   * Intended for internal data-plane users that need admission control but never observe a
   * @c TaskHandle after submission.  Avoids allocating and synchronising tracked-task state.
   */
  bool post_untracked_task(Callback&& callback, TaskOverflowPolicy overflow_policy, TaskDropPolicy drop_policy);

  /**
   * @brief Hook invoked once on the loop thread before the first task runs.
   *
   * @details
   * Subclasses override to perform per-thread initialisation.
   */
  virtual void on_begin();

  /**
   * @brief Hook invoked once on the loop thread after the last task runs.
   *
   * @details
   * Subclasses override to perform per-thread cleanup.
   */
  virtual void on_end();

  /**
   * @brief Hook invoked on the loop thread between dispatch batches.
   *
   * @details
   * A lock-free loop may check timers between callbacks without invoking this hook.
   */
  virtual void on_idle();

  /**
   * @brief Scheduling metadata carried with a ready task.
   */
  struct TaskInfo final {
    uint32_t start_time{0U};         ///< Enqueue time in steady-clock milliseconds, or zero if tracking is disabled.
    uint16_t priority{kNoPriority};  ///< Effective queue priority, or @c kNoPriority for FIFO dispatch.
    bool droppable{true};            ///< Whether the worker queue may evict the task.
  };

  /**
   * @brief Dispatches a ready task on the loop thread.
   *
   * @details
   * The default implementation invokes @p callback inline. Subclasses that redirect the task
   * to a worker pool must forward @p info along with the callback.
   *
   * @param callback  Task to dispatch.
   * @param info      Scheduling metadata for this task.
   */
  virtual void on_task_changed(Callback&& callback, TaskInfo info);

  /**
   * @brief Hook invoked when a task exceeds @c get_max_elapsed_time().
   *
   * @param callback      Task that timed out.
   * @param elapsed_time  Actual execution time in milliseconds.
   */
  virtual void on_task_timeout(Callback&& callback, uint32_t elapsed_time);

 private:
  enum TimerWaitKind : uint8_t {
    kTimerWaitNone = 0,
    kTimerWaitImmediate = 1,
    kTimerWaitDeadline = 2,
    kTimerWaitCeiling = 3,
  };

  struct TimerWaitPlan final {
    uint64_t deadline_ns{0U};
    uint64_t clock_epoch{0U};
    TimerWaitKind kind{kTimerWaitNone};
#if defined(__linux__)
    bool high_precision{false};
#endif
  };

  template <typename PredicateT>
  bool wait_for_work(std::unique_lock<std::mutex>& lock, const TimerWaitPlan& plan, PredicateT&& predicate);

  [[nodiscard]] uint64_t sample_loop_nano_time(uint64_t& out_epoch, uint64_t* epoch_start_ns = nullptr) const noexcept;

  enum ConsumerState : uint8_t {
    kIdle = 0,
    kRunning,
    kAsyncRunning,
    kSpinning,
    kResetting,
  };

  enum QuitMode : uint8_t {
    kOpen = 0,
    kQuit,
    kForceQuit,
    kUnwinding,
  };

  struct InFlightGuard;

  [[nodiscard]] bool is_quitting(std::memory_order order = std::memory_order_acquire) const noexcept;

  void unlock_and_wake_delays(std::unique_lock<std::mutex>& lock);

#ifdef _WIN32
  bool thread_exited();
#endif

  bool do_run(bool asynchronous);

  bool do_quit(bool force, bool notify_quit);

  void release_timers(bool destroying);

  void update_pending_rank();

  bool is_idle_locked() const;

  void finish_batch(bool continuous);

  bool is_idle_with_workers(const std::atomic_size_t& pending_tasks) const;

  Schedule::Callback make_launcher(const Schedule::Config& config, Schedule::RetCallback&& callback,
                                   std::shared_ptr<Schedule::Status::Impl> impl);

  bool add_timer(Timer* timer);

  bool remove_timer(Timer* timer);

  struct Submission final {
    const TaskHandle* handle{nullptr};
    const CancellationToken* token{nullptr};
    uint64_t generation{0U};
    std::vector<Callback>* dropped{nullptr};
    const std::atomic<uint32_t>* attachment_state{nullptr};
    uint32_t detaching_bit{0U};
    bool* detached{nullptr};
  };

  bool push_task(Callback&& callback, uint16_t priority, bool droppable = true,
                 TaskOverflowPolicy overflow_policy = TaskOverflowPolicy::kUseDispatcherStrategy,
                 const Submission* submission = nullptr);

  bool drop_one_normal_task(std::vector<Callback>& dropped);

  bool replace_lockfree_task(Callback&& callback, std::vector<Callback>& dropped, uint32_t start_time, size_t limit);

  bool drop_one_priority_task(std::vector<Callback>& dropped);

  bool reserve_lockfree_task();

  void release_lockfree_task();

  void push_normal_task(Callback&& callback, bool droppable = true);

  bool push_lockfree_task(Callback&& callback);

  void push_priority_task(Callback&& callback, uint16_t priority, bool droppable = true);

  void do_consume();

  bool process_normal_task(bool block, bool reuse_queue);

  bool process_lockfree_task(bool block, bool allow_burst);

  bool process_priority_task(bool block, bool reuse_queue);

  TimerWaitPlan process_timer_task(std::unique_lock<std::mutex>& lock, std::vector<Callback>& dropped_tasks);

  void drop_pending_tasks();

  std::unique_lock<std::mutex> lock_timers();

  void invalidate_timer_deadline() noexcept;

  void register_delay_wakeup(Callback&& wakeup);

  friend struct CoroutineTarget;
  friend Timer;
  friend class MultiLoop;
  friend class NodeImpl;
  struct Impl;
  std::unique_ptr<Impl> impl_;

  VLINK_DISALLOW_COPY_AND_ASSIGN(MessageLoop)
};

////////////////////////////////////////////////////////////////
/// Details
////////////////////////////////////////////////////////////////

template <typename CallbackT, typename>
Schedule::Status MessageLoop::exec_task(const Schedule::Config& config, CallbackT&& callback,
                                        const CancellationToken& token) {
  using DecayedCallback = std::decay_t<CallbackT>;

  if constexpr (std::is_constructible_v<bool, const DecayedCallback&> ||
                !std::is_nothrow_move_constructible_v<DecayedCallback> || !std::is_invocable_v<DecayedCallback&>) {
    // NOLINTNEXTLINE(bugprone-move-forwarding-reference)
    return exec_task(config, Schedule::adapt(std::move(callback)), token);
  } else {
    // NOLINTNEXTLINE(bugprone-move-forwarding-reference)
    auto task = [callback = std::move(callback)]() mutable {
      (void)callback();
      return true;
    };

    return exec_task(config, std::move(task), token);
  }
}

template <typename CallbackT, typename>
Schedule::RetStatus MessageLoop::exec_task(const Schedule::Config& config, CallbackT&& callback,
                                           const CancellationToken& token) {
  Schedule::RetStatus status;
  status.impl_->cancellation_token = token;

  // NOLINTNEXTLINE(bugprone-move-forwarding-reference)
  status.launcher_ = make_launcher(config, std::move(callback), status.impl_);

  return status;
}

template <class FunctionT, class... ArgsT>
inline auto MessageLoop::invoke_task(FunctionT&& function, ArgsT&&... args) {
  // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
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

template <class FunctionT, class... ArgsT>
inline auto MessageLoop::invoke_task_with_priority(FunctionT&& function, uint16_t priority, ArgsT&&... args) {
  // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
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

  static_cast<void>(post_task_with_priority([task = std::move(task)]() mutable { task(); }, priority));
  return res;
}

inline Schedule::Callback MessageLoop::make_launcher(const Schedule::Config& config, Schedule::RetCallback&& callback,
                                                     std::shared_ptr<Schedule::Status::Impl> impl) {
  auto alive_state = get_alive_state();

  return [this, alive_state = std::move(alive_state), config, impl = std::move(impl),
          callback = std::move(callback)]() mutable {
    std::shared_lock alive_lock(alive_state->mtx);

    if VUNLIKELY (!alive_state->alive.load(std::memory_order_acquire) ||
                  impl->cancellation_token.is_cancellation_requested()) {
      impl->is_valid.store(false, std::memory_order_relaxed);
      return;
    }

    auto wrapper = Schedule::make_wrapper(config, std::move(callback), impl, !is_sim_lock());
    std::vector<Callback> dropped;
    bool post_ret = false;

    if (config.delay_ms > 0) {
      post_ret = Timer::post_once(this, config.delay_ms, std::move(wrapper), config.priority, impl->cancellation_token);
    } else {
      const Submission submission{nullptr, nullptr, alive_state->generation.load(std::memory_order_acquire), &dropped};
      post_ret =
          push_task(std::move(wrapper), config.priority, true, TaskOverflowPolicy::kUseDispatcherStrategy, &submission);
    }

    alive_lock.unlock();
    impl->is_valid.store(post_ret, std::memory_order_relaxed);
  };
}

}  // namespace vlink
