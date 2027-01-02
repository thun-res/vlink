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
 * @file scheduler.h
 * @brief In-process task scheduler, dual-backend timer manager, and DAG orchestrator.
 *
 * @details
 * @c vlink::LauncherScheduler wraps @c vlink::MessageLoop, @c vlink::MultiLoop, @c vlink::GraphTask,
 * @c vlink::Timer, and @c vlink::WheelTimer behind a concise execution facade.  It provides
 * reproducible deterministic DAG frames, parallel DAG dispatch, event-loop and timing-wheel timers,
 * OS real-time scheduling policies, and optional C++20 coroutine orchestration without inventing
 * duplicate runtime primitives.
 *
 * @par Architecture Diagram
 * @code
 *  +-------------------------------------------------------------------+
 *  |                        LauncherScheduler                          |
 *  |  +------------------------+      +-----------------------------+  |
 *  |  | DAG Graph & Kahn Sort  |      | Dual-Backend Timer Registry |  |
 *  |  | (sync + C++20 coros)   |      | kEvent: vlink::Timer        |  |
 *  |  +-----------+------------+      | kWheel: vlink::WheelTimer   |  |
 *  |              |                   +--------------+--------------+  |
 *  |              v                                  |                 |
 *  |  +----------------------------------------------+--------------+  |
 *  |  | MessageLoop (normal / lockfree MpmcQueue / priority)        |  |
 *  |  | or MultiLoop + GraphTask (parallel DAG workers)             |  |
 *  |  +-------------------------------------------------------------+  |
 *  |  OS policy (OTHER / FIFO / RR)  |  CPU affinity pinning           |
 *  +-------------------------------------------------------------------+
 * @endcode
 *
 * @par Execution Modes
 * | Mode              | Engine                      | Best Suited For                              |
 * | ----------------- | --------------------------- | -------------------------------------------- |
 * | @c kSingle        | Single @c MessageLoop       | General event/message loops and real-time RT |
 * | @c kMulti         | @c MultiLoop + @c GraphTask | Parallel CPU-bound DAG fan-out               |
 * | @c kDeterministic | Single @c MessageLoop + DAG | Reproducible frame-ordered control pipelines |
 *
 * @par Timer Backends
 * | Backend   | Primitive            | Dispatch Thread & Characteristics                    |
 * | --------- | -------------------- | ---------------------------------------------------- |
 * | @c kEvent | @c vlink::Timer      | Native loop thread, high precision, priority-aware   |
 * | @c kWheel | @c vlink::WheelTimer | O(1) hashed wheel, lazy thread, posts back onto loop |
 *
 * @par Example
 * @code
 * vlink::LauncherScheduler::Config cfg;
 * cfg.name = "control-loop";
 * cfg.mode = vlink::LauncherScheduler::Mode::kDeterministic;
 * cfg.queue = vlink::MessageLoop::kPriorityType;
 *
 * vlink::LauncherScheduler sched(cfg);
 * sched.add_task("sense", []() { read_sensors(); }, {}, 200);
 * sched.add_task("plan",  []() { compute_plan(); }, {"sense"}, 100);
 * if (sched.start()) {
 *   sched.step();
 *   sched.stop();
 * }
 * @endcode
 *
 * @see module.h, component.h, launcher.h, ../launcher_api.h
 */

#pragma once

#undef VLINK_LAUNCHER_API_EXPORT
#ifdef VLINK_LAUNCHER_API_LIBRARY_STATIC
#define VLINK_LAUNCHER_API_EXPORT
#elif defined(_WIN32) || defined(__CYGWIN__)
#ifdef VLINK_LAUNCHER_API_LIBRARY
#define VLINK_LAUNCHER_API_EXPORT __declspec(dllexport)
#else
#define VLINK_LAUNCHER_API_EXPORT __declspec(dllimport)
#endif
#else
#define VLINK_LAUNCHER_API_EXPORT __attribute__((visibility("default")))
#endif

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../../base/cancellation.h"
#include "../../base/coroutine.h"
#include "../../base/functional.h"
#include "../../base/macros.h"
#include "../../base/message_loop.h"
#include "../../base/schedule.h"
#include "../../base/task_handle.h"

namespace vlink {

class Launcher;
struct LauncherInFlightTracker;

#ifdef VLINK_ENABLE_COROUTINE
/**
 * @class LauncherRoutine
 * @brief Shared handle to one cooperative routine on a launcher scheduler.
 *
 * @details
 * The routine body awaits @c wait(), @c yield() and @c delay_ms() at its configured priority.
 * Other threads may notify or cancel it.  Dropping a handle does not cancel the routine.
 */
class VLINK_LAUNCHER_API_EXPORT LauncherRoutine final {
  struct Impl;

 public:
  /**
   * @enum State
   * @brief Routine state at its own suspension points.
   */
  enum class State : uint8_t {
    kInvalid = 0,    ///< Empty handle.
    kReady = 1,      ///< Scheduled for execution.
    kRunning = 2,    ///< In the body, including waits on unrelated awaiters.
    kWaiting = 3,    ///< Suspended until notified or cancelled.
    kSleeping = 4,   ///< Suspended for a delay.
    kCompleted = 5,  ///< Returned normally.
    kCancelled = 6,  ///< Stopped after cancellation.
    kFailed = 7,     ///< Failed to run or threw an exception.
  };

  class Context;

  /**
   * @class Awaiter
   * @brief Suspends a routine until its next scheduled resumption.
   *
   * @note Loop shutdown can throw @c OperationCancelled.
   */
  class VLINK_LAUNCHER_API_EXPORT Awaiter final : private std::suspend_always {
   public:
    using std::suspend_always::await_ready;

    /**
     * @brief Suspends the owning routine and arranges its next dispatch.
     */
    void await_suspend(std::coroutine_handle<> handle);

    /**
     * @brief Returns @c false on cooperative cancellation, or @c true to continue.
     */
    bool await_resume() const;

   private:
    friend class Context;

    Awaiter(const std::shared_ptr<Impl>& impl, State state, uint32_t ms = 0U);

    const std::shared_ptr<Impl>& impl_;
    State state_{State::kReady};
    uint32_t delay_ms_{0U};
    std::optional<Co::LoopAwaiter> delay_;
  };

  /**
   * @class Context
   * @brief Suspension operations for the owning coroutine only, valid until its body returns.
   */
  class VLINK_LAUNCHER_API_EXPORT Context final {
   public:
    /**
     * @brief Awaits a notification, including one received before the wait.
     */
    [[nodiscard]] Awaiter wait() const;

    /**
     * @brief Requeues the routine at its own priority.
     */
    [[nodiscard]] Awaiter yield() const;

    /**
     * @brief Suspends the routine for @p ms milliseconds or until cancelled.
     */
    [[nodiscard]] Awaiter delay_ms(uint32_t ms) const;

    /**
     * @brief Returns the routine's cancellation token.
     */
    [[nodiscard]] CancellationToken cancellation_token() const noexcept;

   private:
    friend struct Impl;

    explicit Context(const std::shared_ptr<Impl>& impl) noexcept;

    const std::shared_ptr<Impl>& impl_;

    VLINK_DISALLOW_COPY_AND_ASSIGN(Context)
  };

  /**
   * @brief Routine body signature: @c Co::Task\<void\>(const Context&).
   */
  using Callback = MoveFunction<Co::Task<void>(const Context&)>;

  /**
   * @brief Returns the last observed state, or @c kInvalid for an empty handle.
   */
  [[nodiscard]] State state() const noexcept;

  /**
   * @brief Returns the priority used for initial dispatch and subsequent resumptions.
   */
  [[nodiscard]] uint16_t priority() const noexcept;

  /**
   * @brief Assigned worker index, or -1 for shared dispatch.
   */
  [[nodiscard]] int worker() const noexcept;

  /**
   * @brief Returns the routine's cancellation token.
   */
  [[nodiscard]] CancellationToken cancellation_token() const noexcept;

  /**
   * @brief Requests cooperative cancellation and wakes a waiting or sleeping routine.
   *
   * @return @c true for the first cancellation request on an active routine.
   */
  bool cancel() const;

  /**
   * @brief Signals a wakeup, coalescing notifications until the next wait resumes.
   *
   * @return @c true if the routine accepted the notification.
   */
  bool notify() const;

 private:
  friend class LauncherScheduler;

  std::shared_ptr<Impl> impl_;
};
#endif

/**
 * @class LauncherScheduler
 * @brief In-process task scheduler, timer manager, and DAG orchestrator.
 *
 * @details
 * @c Mode::kDeterministic runs enabled tasks in topological order, breaking ties by descending
 * priority and then registration order.  A suspended coroutine may yield to other loop work.
 * @c Mode::kMulti uses a cached @c GraphTask for synchronous DAGs stepped from outside the loop.
 * A fully ordered synchronous DAG runs as one task unless the queue uses priorities.
 * A DAG containing coroutine tasks advances in topological order.
 */
class VLINK_LAUNCHER_API_EXPORT LauncherScheduler final {
 public:
  /**
   * @brief Task queue backend alias reusing @c vlink::MessageLoop::Type.
   */
  using QueueType = MessageLoop::Type;

  /**
   * @brief Queue back-pressure strategy alias reusing @c vlink::MessageLoop::Strategy.
   */
  using QueueStrategy = MessageLoop::Strategy;

  /**
   * @brief Move-only task and timer callback signature: @c void().
   */
  using TaskCallback = MoveFunction<void()>;

  /**
   * @brief Opaque handle identifying a managed timer (@c <= @c 0 denotes invalid).
   */
  using TimerId = int64_t;

  /**
   * @enum TimerBackend
   * @brief Underlying timer implementation backing @c add_timer() and @c post_delayed().
   */
  enum class TimerBackend : uint8_t {
    kEvent = 0,  ///< Event-loop @c vlink::Timer (non-strict; coalesces missed ticks on sim jumps).
    kWheel = 1,  ///< O(1) hashed @c vlink::WheelTimer (catches up missed ticks on sim jumps).
  };

  /**
   * @enum OsPolicy
   * @brief OS-level thread scheduling policy applied to scheduler loop threads.
   */
  enum class OsPolicy : uint8_t {
    kDefault = 0,     ///< Inherit the thread policy.
    kFifo = 1,        ///< Real-time FIFO policy (@c SCHED_FIFO on POSIX; graceful fallback if unprivileged).
    kRoundRobin = 2,  ///< Real-time round-robin policy (@c SCHED_RR on POSIX; graceful fallback if unprivileged).
  };

  /**
   * @enum Mode
   * @brief Execution engine mode for a @c LauncherScheduler instance.
   */
  enum class Mode : uint8_t {
    kSingle = 0,         ///< Single @c MessageLoop thread.
    kMulti = 1,          ///< @c MultiLoop backed by an internal @c ThreadPool.
    kDeterministic = 2,  ///< Single @c MessageLoop executing registered DAG tasks in deterministic total order.
  };

  /**
   * @struct Config
   * @brief Configuration for constructing a @c LauncherScheduler.
   */
  struct Config final {
    std::string name{"launcher-sched"};                          ///< Thread and diagnostic name.
    Mode mode{Mode::kSingle};                                    ///< Execution engine mode.
    QueueType queue{MessageLoop::kNormalType};                   ///< Task queue backend.
    QueueStrategy strategy{MessageLoop::kOptimizationStrategy};  ///< Queue overflow strategy.
    uint32_t threads{2U};                                        ///< Worker count when @c mode == @c kMulti.
    OsPolicy os_policy{OsPolicy::kDefault};                      ///< OS thread scheduling policy.
    int os_priority{0};                                          ///< OS priority (0 selects the FIFO/RR minimum).
    std::vector<uint32_t> cpus;                                  ///< Allowed CPU IDs. Empty inherits OS affinity.
    bool pin_workers{false};                                     ///< Pin multi worker i to cpus[i].
    uint32_t tick_ms{0U};                                        ///< Auto-tick period in ms (non-strict; 0 = manual).
    uint32_t wheel_slots{64U};                                   ///< Timing wheel bucket count (lazy init).
    uint32_t wheel_tick_ms{10U};                                 ///< Timing wheel resolution in ms.
  };

  /**
   * @struct Stats
   * @brief Scheduler state, queue depths and frame timings.
   */
  struct Stats final {
    bool running{false};           ///< Result of @c is_running().
    bool policy_applied{false};    ///< Result of @c policy_applied().
    bool affinity_applied{false};  ///< Result of @c affinity_applied().
    bool dispatcher_busy{false};   ///< Dispatcher activity, independent of the worker pool.
    bool stepping{false};          ///< A frame is in progress.
    uint64_t queued{0U};           ///< Tasks waiting in the dispatcher queue.
    uint64_t worker_pending{0U};   ///< Unfinished @c kMulti worker tasks, including running callbacks.
    uint64_t steps{0U};            ///< Completed frames, as reported by @c step_count().
    uint64_t last_step_us{0U};     ///< Duration of the last completed frame in microseconds.
    uint64_t max_step_us{0U};      ///< Longest completed frame in microseconds.
    uint64_t current_step_us{0U};  ///< Elapsed microseconds in the current frame, zero between frames.
    uint64_t overruns{0U};         ///< Completed deterministic frames exceeding a positive @c tick_ms period.
  };

  /**
   * @struct RoutineStats
   * @brief Live measurements at the suspension points of a named routine.
   */
  struct RoutineStats final {
    std::string unit;           ///< Owning module, empty for scheduler-owned routines.
    std::string name;           ///< Routine name within its module.
    std::string state;          ///< Current execution or suspension state.
    uint16_t priority{0U};      ///< Configured priority.
    int32_t worker{-1};         ///< Assigned worker, or -1 for shared dispatch.
    uint64_t resumes{0U};       ///< Entries including initial dispatch.
    uint64_t last_wait_us{0U};  ///< Most recent ready-to-run delay, excluding sleep.
    uint64_t max_wait_us{0U};   ///< Longest ready-to-run delay.
    uint64_t last_run_us{0U};   ///< Last interval between resume and suspension.
    uint64_t max_run_us{0U};    ///< Longest completed interval.
    uint64_t migrations{0U};    ///< Resumptions on a different thread.
  };

  /**
   * @struct TaskStats
   * @brief Execution metrics for one registered DAG task node.
   */
  struct TaskStats final {
    std::string name;           ///< Task node name.
    uint64_t runs{0U};          ///< Successful execution count.
    uint64_t failures{0U};      ///< Failed execution count.
    uint64_t last_us{0U};       ///< Duration of the most recent run in microseconds.
    uint64_t max_us{0U};        ///< Peak observed duration in microseconds.
    bool enabled{true};         ///< Current dynamic enable state.
    uint32_t sample_count{0U};  ///< Number of timed executions in the requested sample window.
    uint64_t p50_us{0U};        ///< Median sampled duration in microseconds.
    uint64_t p95_us{0U};        ///< 95th percentile sampled duration in microseconds.
    uint64_t p99_us{0U};        ///< 99th percentile sampled duration in microseconds.
    double rate_hz{0.0};        ///< Sampled completions per second, including failures.
  };

  /**
   * @brief Constructs a scheduler with default configuration.
   */
  LauncherScheduler();

  /**
   * @brief Constructs a scheduler with the supplied configuration.
   *
   * @param config  Scheduler configuration.
   */
  explicit LauncherScheduler(const Config& config);

  /**
   * @brief Destroys the scheduler, stopping timers and the underlying loop if still running.
   *
   * @warning Release the last owner outside the scheduler's loop and worker threads.  Callbacks
   *          may request shutdown with @c stop() but must leave destruction to an external owner.
   */
  ~LauncherScheduler();

  /**
   * @brief Starts the underlying execution loop and optional deterministic auto-tick timer.
   *
   * @return @c true on success, @c false if already running, the DAG is invalid, or loop or timer startup fails.
   */
  [[nodiscard]] bool start();

  /**
   * @brief Stops managed timers, drains coroutines, and stops the underlying execution loop.
   * @note On a loop or worker thread, requests shutdown and returns before cleanup completes.
   */
  void stop();

  /**
   * @brief Reports whether the scheduler is currently running.
   *
   * @return @c true while running and not stopping.
   */
  [[nodiscard]] bool is_running() const noexcept;

  /**
   * @brief Returns the active scheduler configuration.
   *
   * @return Immutable reference to the stored @c Config.
   */
  [[nodiscard]] const Config& config() const noexcept;

  /**
   * @brief Reports whether the loop and all workers applied the requested OS policy and priority.
   *
   * @return @c true when applied or when neither was requested.
   */
  [[nodiscard]] bool policy_applied() const noexcept;

  /**
   * @brief Reports whether the loop and all workers applied their requested CPU sets.
   *
   * @return @c true when applied or when @c cpus is empty.
   */
  [[nodiscard]] bool affinity_applied() const noexcept;

  /**
   * @brief Samples scheduler activity and frame statistics.
   *
   * @return Snapshot with independently sampled queue counts.  Completed frame statistics
   *         accumulate across stops and restarts of this scheduler.
   */
  [[nodiscard]] Stats stats() const;

  /**
   * @brief Returns the underlying @c MessageLoop for direct @c exec_task(), timer, or subscriber use.
   *
   * @return Reference to the owned @c MessageLoop (or @c MultiLoop base).
   */
  [[nodiscard]] MessageLoop& loop() noexcept;

  /**
   * @brief Returns the cooperative cancellation token signalled when @c stop() begins.
   *
   * @return @c CancellationToken bound to the current run epoch (refreshed on each @c start()).
   */
  [[nodiscard]] CancellationToken cancellation_token() const noexcept;

  /**
   * @brief Returns the number of tasks currently queued in the underlying @c MessageLoop.
   *
   * @return Pending task count.
   */
  [[nodiscard]] size_t pending_tasks() const noexcept;

  /**
   * @brief Reports whether the dispatcher is busy.
   *
   * @return @c true while the dispatcher is processing a batch.  In @c Mode::kMulti, workers may
   *         still be running when this returns @c false.  Use @c wait_for_idle() to wait for both.
   */
  [[nodiscard]] bool is_busy() const noexcept;

  /**
   * @brief Waits until the underlying @c MessageLoop drains its queue and becomes idle.
   *
   * @param timeout_ms  Maximum wait in milliseconds; @c Timer::kInfinite waits indefinitely.
   * @return @c true if idle was reached before @p timeout_ms.
   */
  bool wait_for_idle(int timeout_ms = Timer::kInfinite);

  /**
   * @brief Posts a task to the scheduler loop.
   *
   * @param task      Task callback to execute.
   * @param priority  Task priority (honoured on @c kPriorityType loops).
   * @return @c true when accepted by the queue.
   */
  bool post(TaskCallback&& task, uint16_t priority = MessageLoop::kNormalPriority);

  /**
   * @brief Posts a tracked task with explicit cancellation and overflow options.
   *
   * @details
   * When @p options.cancellation_token is empty, the scheduler's own @c cancellation_token() is
   * attached automatically so queued tasks cascade-cancel when @c stop() is called.
   *
   * @param task      Task callback to execute.
   * @param priority  Task priority (honoured on @c kPriorityType loops).
   * @param options   Cancellation, overflow, and drop policy.
   * @return Handle tracking the queued task state.
   */
  [[nodiscard]] TaskHandle post_handle(TaskCallback&& task, uint16_t priority = MessageLoop::kNormalPriority,
                                       const PostTaskOptions& options = {});

  /**
   * @brief Schedules a task under a @c Schedule::Config timeout/delay envelope.
   *
   * @details
   * Uses the current run's cancellation token. Stopping skips callbacks that have not started.
   * As with @c MessageLoop::exec_task(), callers can chain @c on_schedule_timeout(),
   * @c on_execution_timeout(), @c on_catch(), and (for @c bool-returning callables) @c on_then() / @c on_else().
   *
   * @tparam CallbackT  Callable returning @c void or @c bool.
   * @param config    Scheduling envelope (delay, priority, schedule/execution timeouts).
   * @param callback  Callable to execute.
   * @return Chainable @c Schedule::Status (for @c void) or @c Schedule::RetStatus (for @c bool).
   */
  template <typename CallbackT>
  decltype(auto) exec(const Schedule::Config& config, CallbackT&& callback);

  /**
   * @brief Registers a managed event-loop (@c Timer) or timing-wheel (@c WheelTimer) timer.
   *
   * @details
   * Safe to cancel from inside its own callback (deferred teardown avoids self-deadlock).
   * One-shot timers reclaim their slot automatically after completion.  @p interval_ms @c == @c 0
   * clamps to @c 1ms under @c TimerBackend::kWheel and @c Timer::kMinInterval under @c kEvent.
   *
   * @param interval_ms  Timer period or delay in milliseconds.
   * @param callback     Move-capable callback invoked on the scheduler loop thread.
   * @param repeat       @c true for periodic timer, @c false for one-shot.
   * @param priority     Dispatch priority when posted onto the scheduler loop.
   * @param backend      @c TimerBackend::kEvent (@c vlink::Timer) or @c TimerBackend::kWheel (@c vlink::WheelTimer).
   * @return Positive @c TimerId on success, or @c 0 on failure.
   */
  [[nodiscard]] TimerId add_timer(uint32_t interval_ms, TaskCallback&& callback, bool repeat = true,
                                  uint16_t priority = MessageLoop::kNormalPriority,
                                  TimerBackend backend = TimerBackend::kEvent);

  /**
   * @brief Schedules a cancellable one-shot delayed task via @c add_timer(..., false).
   *
   * @param delay_ms  Delay before execution in milliseconds.
   * @param task      Task callback to execute on the scheduler loop.
   * @param priority  Dispatch priority (honoured on @c kPriorityType loops).
   * @param backend   Timer backend (@c kEvent or @c kWheel).
   * @return Positive @c TimerId on success, or @c 0 on failure.
   */
  [[nodiscard]] TimerId post_delayed(uint32_t delay_ms, TaskCallback&& task,
                                     uint16_t priority = MessageLoop::kNormalPriority,
                                     TimerBackend backend = TimerBackend::kEvent);

  /**
   * @brief Cancels a timer previously registered via @c add_timer() or @c post_delayed().
   *
   * @details
   * Safe to invoke from inside the timer's own callback or from external threads (cross-thread
   * cancellation waits up to 2 seconds for any currently executing callback to finish).
   *
   * @param id  Timer handle returned by @c add_timer() or @c post_delayed().
   * @return @c true if found, cancelled, and any in-flight callback drained; @c false if not found
   *         or if waiting for an in-flight callback timed out.
   */
  bool cancel_timer(TimerId id);

  /**
   * @brief Returns live named routines, empty when coroutine support is disabled.
   *
   * @param limit  Maximum number of routines to collect.
   */
  [[nodiscard]] std::vector<RoutineStats> routine_stats(size_t limit = SIZE_MAX) const;

#ifdef VLINK_ENABLE_COROUTINE
  /**
   * @brief Factory callback signature producing a C++20 coroutine task for one DAG step: @c Co::Task\<void\>().
   */
  using CoTaskFactory = Function<Co::Task<void>()>;

  /**
   * @brief Completion callback signature invoked when a spawned coroutine finishes: @c void(std::exception_ptr).
   */
  using CoDoneCallback = MoveFunction<void(std::exception_ptr)>;

  /**
   * @brief Spawns a tracked C++20 coroutine onto the scheduler's loop.
   *
   * @param task      Valid coroutine task; empty tasks are rejected and return @c false.
   * @param priority  Resume priority (honoured on @c kPriorityType loops).
   * @return @c true if accepted for execution.
   */
  bool co_spawn(Co::Task<void> task, uint16_t priority = MessageLoop::kNormalPriority);

  /**
   * @brief Spawns a tracked C++20 coroutine with an explicit completion/exception callback.
   *
   * @param task      Valid coroutine task.
   * @param on_done   Invoked after frame destruction on the completing or dropping thread.
   * @param priority  Resume priority (honoured on @c kPriorityType loops).
   * @return @c true if accepted for execution.
   */
  bool co_spawn(Co::Task<void> task, CoDoneCallback&& on_done, uint16_t priority = MessageLoop::kNormalPriority);

  /**
   * @brief Starts a cooperative routine on a FIFO or priority queue.
   *
   * A full queue rejects the initial dispatch. Once started, routine wakeups retry until accepted or closed.
   *
   * @param callback  Body retained until its coroutine frame is destroyed.
   * @param priority  Dispatch and resume priority on priority queues.
   * @return Handle for notification, cancellation and state queries, or an empty handle on rejection.
   */
  [[nodiscard]] LauncherRoutine spawn_routine(LauncherRoutine::Callback&& callback,
                                              uint16_t priority = MessageLoop::kNormalPriority);

  /**
   * @brief Starts a routine on a FIFO or priority queue with optional worker placement.
   *
   * @param name      Unique active name within the scheduler, or empty to omit diagnostics.
   * @param callback  Coroutine body.
   * @param priority  Priority for initial dispatch and routine suspension points.
   * @param worker    Zero-based multi worker for FIFO or priority queues, or -1 for shared dispatch.
   * @return Empty handle on invalid placement, duplicate active name or a rejected initial dispatch.
   */
  [[nodiscard]] LauncherRoutine spawn_routine(std::string_view name, LauncherRoutine::Callback&& callback,
                                              uint16_t priority = MessageLoop::kNormalPriority, int worker = -1);

  /**
   * @brief Registers a coroutine task node in the scheduler's DAG.
   *
   * @param name      Unique task name.
   * @param factory   Coroutine factory invoked once per @c step() pass.
   * @param deps      Predecessor task names.
   * @param priority  Deterministic tie-break priority.
   * @return @c true if registered successfully.
   */
  bool add_co_task(std::string name, CoTaskFactory&& factory, std::vector<std::string> deps = {},
                   uint16_t priority = MessageLoop::kNormalPriority);

  /**
   * @brief Asynchronously executes one DAG pass from inside a C++20 coroutine.
   *
   * @return Coroutine yielding @c true when the pass succeeded.
   */
  [[nodiscard]] Co::Task<bool> co_step();

  /**
   * @brief Returns an awaiter that hops execution onto this scheduler's loop.
   *
   * @param priority  Resume priority.
   * @return Awaiter forwarding to @c vlink::Co::schedule().
   */
  [[nodiscard]] Co::LoopAwaiter schedule(uint16_t priority = MessageLoop::kNormalPriority);

  /**
   * @brief Returns an awaiter that yields to the tail of this scheduler's queue.
   *
   * @param priority  Resume priority.
   * @return Awaiter forwarding to @c vlink::Co::yield().
   */
  [[nodiscard]] Co::LoopAwaiter yield(uint16_t priority = MessageLoop::kNormalPriority);

  /**
   * @brief Returns a cancellation-aware awaiter that suspends for @p ms milliseconds on this scheduler.
   *
   * @param ms        Delay duration in milliseconds.
   * @param priority  Resume priority.
   * @return Awaiter resuming after @p ms or early upon @c stop() cancellation.
   */
  [[nodiscard]] Co::LoopAwaiter delay_ms(uint32_t ms, uint16_t priority = MessageLoop::kNormalPriority);

  /**
   * @brief Executes @p callback under a @c Schedule::Config timeout/delay envelope as a coroutine.
   *
   * @tparam CallbackT  Callable returning @c void.
   * @param config    Scheduling envelope (delay, priority, schedule/execution timeouts).
   * @param callback  Callable to execute on this scheduler's loop.
   * @return Coroutine forwarding to @c vlink::Co::exec().  Cancellation before execution skips the callback.
   */
  template <typename CallbackT>
  [[nodiscard]] auto co_exec(const Schedule::Config& config, CallbackT&& callback);

  /**
   * @brief Concurrently awaits all tasks on this scheduler's loop.
   *
   * @tparam TypeT  Value type of each task.
   * @param tasks   Vector of tasks to run concurrently.
   * @return Combined coroutine forwarding to @c vlink::Co::when_all().
   */
  template <typename TypeT>
  [[nodiscard]] auto co_when_all(std::vector<Co::Task<TypeT>> tasks);

  /**
   * @brief Sequentially awaits all tasks in order on this scheduler's loop.
   *
   * @param tasks  Ordered vector of void tasks.
   * @return Combined coroutine forwarding to @c vlink::Co::sequence().
   */
  [[nodiscard]] Co::Task<void> co_sequence(std::vector<Co::Task<void>> tasks);

  /**
   * @brief Returns the number of currently active tracked coroutines on this scheduler.
   *
   * @return In-flight coroutine count.
   */
  [[nodiscard]] size_t active_coroutines() const noexcept;
#endif

  /**
   * @brief Registers a named task node in the scheduler's DAG.
   *
   * @param name      Unique task name.
   * @param callback  Work callback invoked on each @c step() pass.
   * @param deps      Names of predecessor tasks that must complete before this task runs.
   * @param priority  Deterministic tie-break priority (higher runs earlier among ready nodes).
   * @return @c true if registered successfully.
   */
  bool add_task(std::string name, TaskCallback&& callback, std::vector<std::string> deps = {},
                uint16_t priority = MessageLoop::kNormalPriority);

  /**
   * @brief Adds an explicit dependency edge @p from @c -> @p to between two registered tasks.
   *
   * @param from  Upstream task name.
   * @param to    Downstream task name.
   * @return @c true when both tasks exist and the scheduler is stopped.
   */
  bool add_edge(std::string_view from, std::string_view to);

  /**
   * @brief Removes a registered task node and incoming/outgoing edges while stopped.
   *
   * @param name  Task name to remove.
   * @return @c true if found and removed.
   */
  bool remove_task(std::string_view name);

  /**
   * @brief Dynamically enables or disables a registered DAG task node.
   *
   * @param name     Task name.
   * @param enabled  @c true to execute normally, @c false to bypass.
   * @return @c true when the task exists.
   */
  bool set_task_enabled(std::string_view name, bool enabled);

  /**
   * @brief Returns per-task execution statistics for all registered DAG nodes.
   *
   * @details
   * Sampling begins with the first performance query on a running scheduler.  Each such query renews
   * sampling for five seconds.  Disabling a task or restarting the scheduler resets its window.
   * Percentiles use nearest ranks over the latest 256 completions within five seconds.  The rate
   * uses the same interval, starting after the last evicted sample when the buffer wraps.
   *
   * @param perf  Request window metrics.  Otherwise sample fields remain zero.
   * @return Snapshot of @c TaskStats in registration order.
   */
  [[nodiscard]] std::vector<TaskStats> task_stats(bool perf = false) const;

  /**
   * @brief Removes all registered DAG tasks when the scheduler is stopped and idle.
   *
   * @return @c true if cleared, @c false if the scheduler is running or stepping.
   */
  bool clear_tasks();

  /**
   * @brief Validates the registered DAG for missing dependencies and cycles.
   *
   * @param error_msg  Optional output receiving a diagnostic description on failure.
   * @return @c true when the DAG is acyclic and every dependency exists.
   */
  [[nodiscard]] bool validate_graph(std::string* error_msg = nullptr) const;

  /**
   * @brief Reports whether the registered DAG contains a cycle.
   *
   * @return @c true when a cycle exists.
   */
  [[nodiscard]] bool has_cycle() const;

  /**
   * @brief Computes the deterministic topological execution order of registered DAG tasks.
   *
   * @return Ordered task names, or empty if the DAG is empty or invalid.
   */
  [[nodiscard]] std::vector<std::string> task_order() const;

  /**
   * @brief Exports the registered DAG in Graphviz DOT format.
   *
   * @return DOT graph description.
   */
  [[nodiscard]] std::string export_dot() const;

  /**
   * @brief Executes one complete pass of all registered DAG tasks.
   *
   * @details
   * Exceptions derived from @c std::exception are isolated and recorded in @c TaskStats::failures.
   *
   * @return @c true when the pass ran to completion without cancellation.
   */
  [[nodiscard]] bool step();

  /**
   * @brief Returns the total number of completed @c step() passes.
   *
   * @return Monotonic pass counter.
   */
  [[nodiscard]] uint64_t step_count() const noexcept;

 private:
  friend class Launcher;
  friend class LauncherComponentBase;
  friend class LauncherContext;

  void set_auto_tick_armed(bool armed) noexcept;

  [[nodiscard]] TimerId add_timer_owned(const LauncherInFlightTracker* owner, uint32_t interval_ms,
                                        TaskCallback&& callback, bool repeat, uint16_t priority, TimerBackend backend);

  bool cancel_timer_owned(const LauncherInFlightTracker* owner, TimerId id);

  void cancel_timers_by_owner(const LauncherInFlightTracker& owner);

#ifdef VLINK_ENABLE_COROUTINE
  bool co_spawn_owned(const std::shared_ptr<LauncherInFlightTracker>& owner, Co::Task<void> task, uint16_t priority);

  LauncherRoutine spawn_routine_owned(const std::shared_ptr<LauncherInFlightTracker>& owner,
                                      const CancellationToken& token, std::string_view unit, std::string_view name,
                                      LauncherRoutine::Callback&& callback, uint16_t priority, int worker);

  void stop_component_routine(const LauncherRoutine& routine);
#endif

  struct Impl;
  std::shared_ptr<Impl> impl_;

  VLINK_DISALLOW_COPY_AND_ASSIGN(LauncherScheduler)
};

////////////////////////////////////////////////////////////////
/// Details
////////////////////////////////////////////////////////////////

template <typename CallbackT>
inline decltype(auto) LauncherScheduler::exec(const Schedule::Config& config, CallbackT&& callback) {
  return loop().exec_task(config, std::forward<CallbackT>(callback), cancellation_token());
}

#ifdef VLINK_ENABLE_COROUTINE
inline Co::LoopAwaiter LauncherScheduler::schedule(uint16_t priority) { return Co::schedule(loop(), priority); }

inline Co::LoopAwaiter LauncherScheduler::yield(uint16_t priority) { return Co::yield(loop(), priority); }

inline Co::LoopAwaiter LauncherScheduler::delay_ms(uint32_t ms, uint16_t priority) {
  return Co::delay_ms(loop(), ms, priority, cancellation_token());
}

template <typename CallbackT>
inline auto LauncherScheduler::co_exec(const Schedule::Config& config, CallbackT&& callback) {
  return Co::exec(loop(), config, std::forward<CallbackT>(callback), cancellation_token());
}

template <typename TypeT>
inline auto LauncherScheduler::co_when_all(std::vector<Co::Task<TypeT>> tasks) {
  return Co::when_all(loop(), std::move(tasks));
}
#endif

}  // namespace vlink
