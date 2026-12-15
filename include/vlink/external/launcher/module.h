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
 * @file module.h
 * @brief Unified module SDK enabling seamless switching between plugins and hosted processes.
 *
 * @details
 * Author a node once by deriving from @c vlink::LauncherModule (or @c vlink::LauncherCoroutineModule
 * / @c vlink::LauncherComponent\<Msg0T, AuxMsgT...\>) and exporting it with
 * @c VLINK_LAUNCHER_MODULE(MyModule).  The compiled shared library runs unchanged as an in-process
 * plugin (@c mode = "plugin") or inside a managed child host process (@c mode = "process" or
 * @c [[group]] container).  To build a standalone executable, compile the same module implementation
 * with @c VLINK_LAUNCHER_MAIN(MyModule) as its entry point.
 *
 * @par Seamless Deployment Topology
 * @code
 *                     +--------------------------------------+
 *                     |  User Module (LauncherModule / Comp) |
 *                     +------------------+-------------------+
 *                                        |
 *            +---------------------------+---------------------------+
 *            | mode = "plugin"           | mode = "process"          | VLINK_LAUNCHER_MAIN
 *            v                           v                           v
 *  +-------------------+      +---------------------+      +-------------------+
 *  | In-Process Plugin |      | vlink-launcher host |      | Standalone Binary |
 *  | (vlink::Plugin)   |      | (group container)   |      | (run_launcher_*)  |
 *  +-------------------+      +---------------------+      +-------------------+
 * @endcode
 *
 * @par Module Lifecycle Hooks
 * | Hook             | Execution Thread   | Purpose                                           |
 * | ---------------- | ------------------ | ------------------------------------------------- |
 * | @c on_init(ctx)  | Assigned scheduler | Read params, resolve URLs, allocate resources     |
 * | @c on_start(ctx) | Assigned scheduler | Activate subscriptions, timers, or coroutines     |
 * | @c on_tick(ctx)  | Assigned scheduler | Periodic (@c period_ms) or deterministic frame    |
 * | @c on_stop(ctx)  | Assigned scheduler | Release loop-bound endpoints in reverse DAG order |
 *
 * @par Example
 * @code
 * class SensorModule final : public vlink::LauncherModule {
 *  public:
 *   bool on_init(vlink::LauncherContext& ctx) override {
 *     topic_ = ctx.resolve_url(ctx.get_string("topic", "shm://sensor/raw"));
 *     return true;
 *   }
 *
 *   void on_tick(vlink::LauncherContext& ctx) override {
 *     (void)ctx.heartbeat();
 *     publish_sample();
 *   }
 *
 *  private:
 *   std::string topic_;
 * };
 *
 * VLINK_LAUNCHER_MODULE(SensorModule)
 * @endcode
 *
 * @see component.h, scheduler.h, launcher.h, ../launcher_api.h
 */

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../../base/cancellation.h"
#include "../../base/functional.h"
#include "../../base/macros.h"
#include "../../base/plugin.h"
#include "./scheduler.h"

namespace vlink {

inline constexpr uint16_t kLauncherModuleAbiMajor = 1U;  ///< Launcher module plugin ABI major version.
inline constexpr uint16_t kLauncherModuleAbiMinor = 0U;  ///< Launcher module plugin ABI minor version.

class Launcher;
class LauncherModule;

/**
 * @class LauncherContext
 * @brief Runtime execution context passed to every @c LauncherModule lifecycle callback.
 *
 * @details
 * Exposes unit metadata, the owning @c LauncherScheduler and @c MessageLoop, typed parameter
 * accessors, explicit URL remapping, module-scoped timers (auto-cancelled on teardown), cooperative
 * cancellation, watchdog heartbeat/status reporting, and tracked C++20 coroutine spawning.
 */
class VLINK_LAUNCHER_API_EXPORT LauncherContext final {
 public:
  using TaskCallback = MoveFunction<void(), 32U>;  ///< Leaves room for the in-flight token in the scheduler task.

  /**
   * @struct InitData
   * @brief Construction parameters used by the launcher runtime to initialize a context.
   */
  struct InitData final {
    std::string name;                                     ///< Unique unit name.
    std::string group;                                    ///< Optional process group name.
    std::string params_json{"{}"};                        ///< JSON object of module parameters.
    std::unordered_map<std::string, std::string> remaps;  ///< Explicit URL remap rules.
    uint32_t watchdog_ms{0U};                             ///< Watchdog interval in ms (@c 0 disables).
    uint16_t priority{MessageLoop::kNormalPriority};      ///< Configured unit priority.
    CancellationToken cancellation_token;                 ///< Cooperative cancellation token.
    MoveFunction<void()> stop_callback;                   ///< Non-blocking stop request callback.
    MoveFunction<void()> heartbeat_callback;              ///< Watchdog heartbeat callback.
    MoveFunction<void(std::string&&)> status_callback;    ///< Optional status text update callback.
  };

  /**
   * @brief Constructs a context from runtime initialization data.
   *
   * @param scheduler  Owning scheduler. Must outlive the context.
   * @param data       Initialization payload.
   */
  LauncherContext(LauncherScheduler& scheduler, InitData&& data);

  /**
   * @brief Destroys the context, cancelling any remaining module-scoped timers.
   */
  ~LauncherContext();

  /**
   * @brief Returns the configured unit name.
   *
   * @return Unit name string.
   */
  [[nodiscard]] const std::string& name() const noexcept;

  /**
   * @brief Returns the configured group name, or empty when ungrouped.
   *
   * @return Group name string.
   */
  [[nodiscard]] const std::string& group() const noexcept;

  /**
   * @brief Returns the @c MessageLoop executing this module's callbacks.
   *
   * @return Reference to the owning loop.
   */
  [[nodiscard]] MessageLoop& loop() noexcept;

  /**
   * @brief Returns the @c LauncherScheduler managing this module.
   *
   * @return Reference to the owning scheduler.
   */
  [[nodiscard]] LauncherScheduler& scheduler() noexcept;

  /**
   * @brief Returns the module's cooperative cancellation token.
   *
   * @return Cancellation token signalled when shutdown begins.
   */
  [[nodiscard]] CancellationToken cancellation_token() const noexcept;

  /**
   * @brief Reports whether a parameter key exists in this module's parameter table.
   *
   * @param key  Parameter name.
   * @return @c true when present.
   */
  [[nodiscard]] bool has_param(std::string_view key) const;

  /**
   * @brief Reads a boolean parameter, returning @p default_value if absent or mismatched.
   *
   * @param key            Parameter name.
   * @param default_value  Fallback value.
   * @return Parameter value or fallback.
   */
  [[nodiscard]] bool get_bool(std::string_view key, bool default_value = false) const;

  /**
   * @brief Reads an integer parameter, returning @p default_value if absent or mismatched.
   *
   * @param key            Parameter name.
   * @param default_value  Fallback value.
   * @return Parameter value or fallback.
   */
  [[nodiscard]] int64_t get_int(std::string_view key, int64_t default_value = 0) const;

  /**
   * @brief Reads a floating-point parameter, returning @p default_value if absent or mismatched.
   *
   * @param key            Parameter name.
   * @param default_value  Fallback value.
   * @return Parameter value or fallback.
   */
  [[nodiscard]] double get_double(std::string_view key, double default_value = 0.0) const;

  /**
   * @brief Reads a string parameter, returning @p default_value if absent or mismatched.
   *
   * @param key            Parameter name.
   * @param default_value  Fallback value.
   * @return Parameter value or fallback.
   */
  [[nodiscard]] std::string get_string(std::string_view key, std::string_view default_value = {}) const;

  /**
   * @brief Reads a string array parameter, returning empty if absent or mismatched.
   *
   * @param key  Parameter name.
   * @return Vector of strings from the JSON array parameter.
   */
  [[nodiscard]] std::vector<std::string> get_strings(std::string_view key) const;

  /**
   * @brief Returns the serialized JSON object of all module parameters.
   *
   * @return JSON object string (default @c "{}").
   */
  [[nodiscard]] const std::string& params_json() const noexcept;

  /**
   * @brief Applies explicit deployment-side URL remap rules to @p url.
   *
   * @details
   * Exact key matches take precedence; otherwise the longest matching prefix key is replaced.
   *
   * @param url  Original endpoint URL.
   * @return Remapped URL.
   */
  [[nodiscard]] std::string resolve_url(std::string_view url) const;

  /**
   * @brief Requests asynchronous shutdown of this module (or its hosting process).
   */
  void request_stop() noexcept;

  /**
   * @brief Returns the configured unit priority.
   *
   * @return Unit scheduling priority.
   */
  [[nodiscard]] uint16_t priority() const noexcept;

  /**
   * @brief Posts a task onto this module's scheduler loop using the module's default priority.
   *
   * @param task      Task callback to execute.
   * @param priority  Dispatch priority (@c kNoPriority inherits @c priority()).
   * @return @c true when accepted by the queue.
   */
  bool post(TaskCallback&& task, uint16_t priority = MessageLoop::kNoPriority);

  /**
   * @brief Posts a tracked task onto this module's scheduler loop.
   *
   * @details
   * Inherits @c priority() when @p priority is @c kNoPriority and attaches this module's
   * @c cancellation_token() when @p options.cancellation_token is empty.
   *
   * @param task      Task callback to execute.
   * @param priority  Dispatch priority (@c kNoPriority inherits @c priority()).
   * @param options   Cancellation, overflow, and drop policy.
   * @return Handle tracking the queued task state.
   */
  [[nodiscard]] TaskHandle post_handle(TaskCallback&& task, uint16_t priority = MessageLoop::kNoPriority,
                                       const PostTaskOptions& options = {});

  /**
   * @brief Schedules a @c void- or @c bool-returning task under a @c Schedule::Config timeout/delay envelope.
   *
   * @details
   * When @p config.priority is @c MessageLoop::kNoPriority, it inherits @c priority().
   * Cancellation before execution skips the entire chain, including timeout callbacks.
   * Dispatch or release named status handles before shutdown so that their tasks can drain.
   * Module shutdown releases cancelled delay timers before draining in-flight tasks.
   *
   * @tparam CallbackT  Callable returning @c void or @c bool.
   * @param config    Scheduling envelope.
   * @param callback  Callable to execute on this module's loop.
   * @return Chainable @c Schedule::Status (for @c void) or @c Schedule::RetStatus (for @c bool).
   */
  template <typename CallbackT>
  decltype(auto) exec(const Schedule::Config& config, CallbackT&& callback);

  /**
   * @brief Registers a module-scoped timer automatically cancelled before module teardown.
   *
   * @param interval_ms  Timer period or delay in milliseconds.
   * @param callback     Callback executed on this module's scheduler loop.
   * @param repeat       @c true for periodic, @c false for one-shot.
   * @param priority     Dispatch priority (@c kNoPriority inherits @c priority()).
   * @param backend      @c kEvent (@c vlink::Timer) or @c kWheel (@c vlink::WheelTimer).
   * @return Positive @c TimerId on success, or @c 0 on failure.
   */
  [[nodiscard]] LauncherScheduler::TimerId add_timer(
      uint32_t interval_ms, TaskCallback&& callback, bool repeat = true, uint16_t priority = MessageLoop::kNoPriority,
      LauncherScheduler::TimerBackend backend = LauncherScheduler::TimerBackend::kEvent);

  /**
   * @brief Schedules a module-scoped cancellable one-shot delayed task.
   *
   * @param delay_ms  Delay in milliseconds.
   * @param task      Task callback.
   * @param priority  Dispatch priority (@c kNoPriority inherits @c priority()).
   * @param backend   Timer backend (@c kEvent or @c kWheel).
   * @return Positive @c TimerId on success, or @c 0 on failure.
   */
  [[nodiscard]] LauncherScheduler::TimerId post_delayed(
      uint32_t delay_ms, TaskCallback&& task, uint16_t priority = MessageLoop::kNoPriority,
      LauncherScheduler::TimerBackend backend = LauncherScheduler::TimerBackend::kEvent);

  /**
   * @brief Cancels a module-scoped timer created via @c add_timer() or @c post_delayed().
   *
   * @param id  Timer handle.
   * @return @c true if cancelled.
   */
  bool cancel_timer(LauncherScheduler::TimerId id);

  /**
   * @brief Returns the configured watchdog timeout in milliseconds (@c 0 when disabled).
   *
   * @return Watchdog interval in milliseconds.
   */
  [[nodiscard]] uint32_t watchdog_ms() const noexcept;

  /**
   * @brief Feeds the launcher watchdog heartbeat for this module.
   *
   * @return @c true when recorded.
   */
  bool heartbeat() noexcept;

  /**
   * @brief Reports a short human-readable status message visible in @c Launcher::status().
   *
   * @param text  Status text (control characters replaced and long strings truncated).
   * @return @c true when recorded.
   */
  bool set_status(std::string_view text) noexcept;

#ifdef VLINK_ENABLE_COROUTINE
  /**
   * @brief Spawns a tracked C++20 coroutine onto this module's @c LauncherScheduler.
   *
   * @details
   * Tracked by the launcher runtime so the coroutine frame is completely destroyed before
   * module teardown and plugin unload.
   *
   * @param task      Valid coroutine task; empty tasks return @c false.
   * @param priority  Resume priority (@c kNoPriority inherits @c priority()).
   * @return @c true if accepted for execution.
   */
  bool co_spawn(Co::Task<void> task, uint16_t priority = MessageLoop::kNoPriority);

  /**
   * @brief Starts a routine cancelled and drained with this module.
   *
   * @param callback  Coroutine body receiving its own routine context.
   * @param priority  Persistent priority (@c kNoPriority inherits the module priority).
   * @return Routine handle, or an empty handle on rejection.
   */
  [[nodiscard]] LauncherRoutine spawn_routine(LauncherRoutine::Callback&& callback,
                                              uint16_t priority = MessageLoop::kNoPriority);

  /**
   * @brief Starts a named routine using overrides from @c params.launcher_routines.
   *
   * @param name      Active name scoped to this module.
   * @param callback  Coroutine body.
   * @param priority  Default priority, inheriting the module priority if unspecified.
   * @param worker    Default worker index or -1 for shared dispatch.
   * @return Empty handle on invalid configuration, duplicate name or rejection.
   */
  [[nodiscard]] LauncherRoutine spawn_routine(std::string_view name, LauncherRoutine::Callback&& callback,
                                              uint16_t priority = MessageLoop::kNoPriority, int worker = -1);

  /**
   * @brief Returns whether the module declares a scheduling entry for this routine.
   */
  [[nodiscard]] bool has_routine_config(std::string_view name) const;

  /**
   * @brief Returns an awaiter hopping onto this module's @c MessageLoop.
   *
   * @param priority  Resume priority (@c kNoPriority inherits @c priority()).
   * @return Awaiter forwarding to @c vlink::Co::schedule().
   */
  [[nodiscard]] Co::LoopAwaiter schedule(uint16_t priority = MessageLoop::kNoPriority);

  /**
   * @brief Returns an awaiter yielding to the tail of this module's queue.
   *
   * @param priority  Resume priority (@c kNoPriority inherits @c priority()).
   * @return Awaiter forwarding to @c vlink::Co::yield().
   */
  [[nodiscard]] Co::LoopAwaiter yield(uint16_t priority = MessageLoop::kNoPriority);

  /**
   * @brief Returns a cancellation-aware awaiter that suspends for @p ms milliseconds on this module's loop.
   *
   * @param ms        Delay duration in milliseconds.
   * @param priority  Resume priority (@c kNoPriority inherits @c priority()).
   * @return Awaiter resuming after @p ms or immediately when @c cancellation_token() is signalled.
   */
  [[nodiscard]] Co::LoopAwaiter delay_ms(uint32_t ms, uint16_t priority = MessageLoop::kNoPriority);

  /**
   * @brief Executes @p callback under a @c Schedule::Config timeout/delay envelope as a coroutine.
   *
   * @details
   * When @p config.priority is @c MessageLoop::kNoPriority, it inherits @c priority().
   *
   * @tparam CallbackT  Callable returning @c void.
   * @param config    Scheduling envelope.
   * @param callback  Callable to execute on this module's loop.
   * @return Coroutine forwarding to @c vlink::Co::exec().  Cancellation before execution skips the callback.
   */
  template <typename CallbackT>
  [[nodiscard]] auto co_exec(const Schedule::Config& config, CallbackT&& callback);

  /**
   * @brief Returns the number of currently active tracked coroutines owned by this module.
   *
   * @return In-flight coroutine count.
   */
  [[nodiscard]] size_t active_coroutines() const noexcept;
#endif

 private:
  friend class Launcher;
  VLINK_LAUNCHER_API_EXPORT friend int run_launcher_module(int argc, char** argv,
                                                           MoveFunction<std::unique_ptr<LauncherModule>()>&& creator,
                                                           std::string_view default_name);

  using ResultCallback = MoveFunction<bool(), TaskCallback::kSboSize>;

  Schedule::Status exec_void(const Schedule::Config& config, TaskCallback&& callback);

  Schedule::RetStatus exec_bool(const Schedule::Config& config, ResultCallback&& callback);

  bool drain_coroutines(uint32_t timeout_ms) noexcept;

  bool drain_tasks(uint32_t timeout_ms) noexcept;

  void cancel_timers() noexcept;

  struct Impl;
  std::unique_ptr<Impl> impl_;

  VLINK_DISALLOW_COPY_AND_ASSIGN(LauncherContext)
};

/**
 * @class LauncherNotify
 * @brief Lightweight systemd-style client readiness and watchdog heartbeat API.
 *
 * @details
 * Communicates with the supervising @c Launcher over VLink native RPC (default @c dds or compiled transport loopback,
 * discovery disabled).  External @c [[process]] binaries and hosted modules can signal readiness, refresh the watchdog
 * timestamp, and report status text directly.
 */
class VLINK_LAUNCHER_API_EXPORT LauncherNotify final {
 public:
  /**
   * @brief Reports whether this process is attached to an active launcher supervision channel.
   *
   * @return @c true when attached and connected to the supervising @c Launcher.
   * @note Initial connection and attachment may block with a shared 800 ms timeout.
   */
  [[nodiscard]] static bool is_active() noexcept;

  /**
   * @brief Checks whether the supervising launcher closed the standard input pipe.
   *
   * @return @c true on pipe hangup.  No input is consumed and no RPC is sent.
   * @note POSIX processes must also handle @c SIGTERM for graceful shutdown.
   */
  [[nodiscard]] static bool stop_requested() noexcept;

  /**
   * @brief Returns the configured watchdog timeout in milliseconds for this process.
   *
   * @return Watchdog interval in milliseconds, or @c 0 when disabled or unsupervised.
   */
  [[nodiscard]] static uint32_t watchdog_ms() noexcept;

  /**
   * @brief Signals readiness (@c READY=1) to unblock downstream @c depends_on units.
   *
   * @return @c true when acknowledged by the supervising @c Launcher.
   */
  static bool ready() noexcept;

  /**
   * @brief Sends a watchdog heartbeat (@c WATCHDOG=1).
   *
   * @return @c true when acknowledged by the supervising @c Launcher.
   */
  static bool heartbeat() noexcept;

  /**
   * @brief Publishes a short status string (@c STATUS=...) visible via @c Launcher::status().
   *
   * @param text  Status text.
   * @return @c true when acknowledged by the supervising @c Launcher.
   */
  static bool set_status(std::string_view text) noexcept;

  /**
   * @brief Signals that the supervised process has begun graceful shutdown (@c STOPPING=1).
   *
   * The first process-wide notification starts the stop timeout even when the heartbeat watchdog is disabled.
   *
   * @return @c true when acknowledged by the supervising @c Launcher.
   */
  static bool stopping() noexcept;

  LauncherNotify() = delete;
};

/**
 * @class LauncherModule
 * @brief Base class for deployable VLink launcher modules.
 */
class VLINK_LAUNCHER_API_EXPORT LauncherModule {
 public:
  /**
   * @brief Virtual destructor.
   */
  virtual ~LauncherModule();

  /**
   * @brief One-time initialization hook executed before @c on_start().
   *
   * @param ctx  Module execution context.
   * @return @c true to continue startup, @c false to abort startup of this module.
   */
  virtual bool on_init(LauncherContext& ctx);

  /**
   * @brief Activation hook executed once initialization succeeds.
   *
   * @param ctx  Module execution context.
   * @return @c true when started successfully, @c false to fail startup.
   */
  virtual bool on_start(LauncherContext& ctx);

  /**
   * @brief Periodic (@c period_ms) or deterministic frame hook.
   *
   * @param ctx  Module execution context.
   */
  virtual void on_tick(LauncherContext& ctx);

  /**
   * @brief Graceful shutdown hook invoked in reverse dependency order before loops stop.
   *
   * @param ctx  Module execution context.
   */
  virtual void on_stop(LauncherContext& ctx);

 protected:
  LauncherModule() = default;

 private:
  VLINK_DISALLOW_COPY_AND_ASSIGN(LauncherModule)
};

#ifdef VLINK_ENABLE_COROUTINE
/**
 * @class LauncherCoroutineModule
 * @brief Declarative C++20 coroutine module base class inheriting @c LauncherModule.
 *
 * @details
 * Spawns @c on_run(ctx) onto @c ctx.scheduler() during @c on_start() using @c ctx.priority().
 * Respond to shutdown via @c ctx.cancellation_token(); @c on_coro_stop(ctx) runs once after
 * @c on_run() has drained cleanly.
 */
class VLINK_LAUNCHER_API_EXPORT LauncherCoroutineModule : public LauncherModule {
 public:
  /**
   * @brief Virtual destructor.
   */
  ~LauncherCoroutineModule() override;

  /**
   * @brief Runs @c on_coro_start() and spawns @c on_run() onto @c ctx.scheduler().
   *
   * @param ctx  Module execution context.
   * @return @c true if started successfully.
   */
  bool on_start(LauncherContext& ctx) final;

  /**
   * @brief Invokes @c on_coro_stop() once if @c on_coro_start() succeeded, including startup rollback.
   *
   * @param ctx  Module execution context.
   */
  void on_stop(LauncherContext& ctx) final;

 protected:
  LauncherCoroutineModule() = default;

  /**
   * @brief Optional synchronous setup hook invoked before spawning @c on_run().
   *
   * @param ctx  Module execution context.
   * @return @c true on success.
   */
  virtual bool on_coro_start(LauncherContext& ctx);

  /**
   * @brief Main coroutine body executed on this module's @c LauncherScheduler.
   *
   * @param ctx  Module execution context.
   * @return Coroutine task.
   */
  virtual Co::Task<void> on_run(LauncherContext& ctx) = 0;

  /**
   * @brief Optional cleanup hook invoked once during @c on_stop().
   *
   * @param ctx  Module execution context.
   */
  virtual void on_coro_stop(LauncherContext& ctx);

 private:
  bool started_{false};
};
#endif

/**
 * @class LauncherModuleFactory
 * @brief Abstract plugin factory registered through @c vlink::Plugin.
 */
class LauncherModuleFactory {
  VLINK_PLUGIN_REGISTER_BY_ID(LauncherModuleFactory, "vlink.launcher.module")

 protected:
  LauncherModuleFactory() = default;

  virtual ~LauncherModuleFactory() = default;

 public:
  /**
   * @brief Lists all module class names exported by this shared library.
   *
   * @return Vector of exported class names.
   */
  [[nodiscard]] virtual std::vector<std::string> module_names() const = 0;

  /**
   * @brief Instantiates a module by exported class name.
   *
   * @param class_name  Exported class name, or empty for single-class libraries.
   * @return Owning pointer to the new module, or @c nullptr if unknown.
   */
  [[nodiscard]] virtual std::unique_ptr<LauncherModule> create(std::string_view class_name) const = 0;

 private:
  VLINK_DISALLOW_COPY_AND_ASSIGN(LauncherModuleFactory)
};

/**
 * @brief Runs a statically linked @c LauncherModule implementation as a standalone executable.
 *
 * @param argc          Argument count from @c main().
 * @param argv          Argument vector from @c main().
 * @param creator       Factory callback constructing the module instance.
 * @param default_name  Default unit name when @c --name is omitted.
 * @return Process exit code (@c 0 on clean shutdown, non-zero on failure).
 */
VLINK_LAUNCHER_API_EXPORT int run_launcher_module(int argc, char** argv,
                                                  MoveFunction<std::unique_ptr<LauncherModule>()>&& creator,
                                                  std::string_view default_name);

/**
 * @brief Convenience template helper for running a @c LauncherModule type from @c main().
 *
 * @tparam ModuleT  Concrete default-constructible subclass of @c LauncherModule.
 * @param argc      Argument count from @c main().
 * @param argv      Argument vector from @c main().
 * @return Process exit code.
 */
template <typename ModuleT>
int run_launcher_main(int argc, char** argv);

////////////////////////////////////////////////////////////////
/// Details
////////////////////////////////////////////////////////////////

template <typename CallbackT>
inline decltype(auto) LauncherContext::exec(const Schedule::Config& config, CallbackT&& callback) {
  if constexpr (std::is_convertible_v<CallbackT, ResultCallback>) {
    return exec_bool(config, std::forward<CallbackT>(callback));
  } else {
    return exec_void(config, std::forward<CallbackT>(callback));
  }
}

#ifdef VLINK_ENABLE_COROUTINE
inline Co::LoopAwaiter LauncherContext::schedule(uint16_t priority) {
  return Co::schedule(loop(), (priority == MessageLoop::kNoPriority) ? this->priority() : priority);
}

inline Co::LoopAwaiter LauncherContext::yield(uint16_t priority) {
  return Co::yield(loop(), (priority == MessageLoop::kNoPriority) ? this->priority() : priority);
}

inline Co::LoopAwaiter LauncherContext::delay_ms(uint32_t ms, uint16_t priority) {
  return Co::delay_ms(loop(), ms, (priority == MessageLoop::kNoPriority) ? this->priority() : priority,
                      cancellation_token());
}

template <typename CallbackT>
inline auto LauncherContext::co_exec(const Schedule::Config& config, CallbackT&& callback) {
  Schedule::Config eff = config;

  if (eff.priority == MessageLoop::kNoPriority) {
    eff.priority = priority();
  }

  return Co::exec(loop(), eff, std::forward<CallbackT>(callback), cancellation_token());
}
#endif

template <typename ModuleT>
inline int run_launcher_main(int argc, char** argv) {
  static_assert(std::is_base_of_v<LauncherModule, ModuleT>, "ModuleT must inherit from vlink::LauncherModule.");
  static_assert(std::is_default_constructible_v<ModuleT>, "ModuleT must be default constructible.");

  return run_launcher_module(
      argc, argv, []() -> std::unique_ptr<LauncherModule> { return std::make_unique<ModuleT>(); },
      NameDetector::get<ModuleT>());
}

}  // namespace vlink

////////////////////////////////////////////////////////////////
/// Module Export & Standalone Entry Macros
////////////////////////////////////////////////////////////////

/**
 * @def VLINK_LAUNCHER_MODULE_BEGIN()
 * @brief Starts a multi-module plugin factory definition.
 */
#define VLINK_LAUNCHER_MODULE_BEGIN()                                                                          \
  class VlinkLauncherModuleFactoryImpl final : public vlink::LauncherModuleFactory {                           \
    VLINK_PLUGIN_REGISTER_BY_ID(vlink::LauncherModuleFactory, "vlink.launcher.module")                         \
                                                                                                               \
   public:                                                                                                     \
    std::vector<std::string> module_names() const override {                                                   \
      std::vector<std::string> names;                                                                          \
      collect_entries(&names, std::string_view{}, nullptr);                                                    \
      return names;                                                                                            \
    }                                                                                                          \
                                                                                                               \
    std::unique_ptr<vlink::LauncherModule> create(std::string_view class_name) const override {                \
      std::unique_ptr<vlink::LauncherModule> instance;                                                         \
      collect_entries(nullptr, class_name, &instance);                                                         \
      return instance;                                                                                         \
    }                                                                                                          \
                                                                                                               \
   private:                                                                                                    \
    static void collect_entries(std::vector<std::string>* names, std::string_view target,                      \
                                std::unique_ptr<vlink::LauncherModule>* out) {                                 \
      size_t total_count = 0;                                                                                  \
      std::unique_ptr<vlink::LauncherModule> (*first_maker)() = nullptr;                                       \
      auto register_entry = [&total_count, &first_maker, names, target, out](                                  \
                                const char* entry_name, std::unique_ptr<vlink::LauncherModule> (*make_fn)()) { \
        ++total_count;                                                                                         \
        if (total_count == 1U) {                                                                               \
          first_maker = make_fn;                                                                               \
        }                                                                                                      \
        if (names != nullptr) {                                                                                \
          names->emplace_back(entry_name);                                                                     \
        }                                                                                                      \
        if (out != nullptr && *out == nullptr && !target.empty() && target == entry_name) {                    \
          *out = make_fn();                                                                                    \
        }                                                                                                      \
      };

/**
 * @def VLINK_LAUNCHER_MODULE_CLASS(ModuleClass)
 * @brief Registers a concrete @c LauncherModule subclass inside a @c VLINK_LAUNCHER_MODULE_BEGIN block.
 *
 * @param ModuleClass  Concrete subclass of @c vlink::LauncherModule.
 */
#define VLINK_LAUNCHER_MODULE_CLASS(ModuleClass)                                                                       \
  static_assert(std::is_base_of_v<vlink::LauncherModule, ModuleClass>,                                                 \
                "Exported class must inherit from vlink::LauncherModule.");                                            \
  static_assert(std::is_default_constructible_v<ModuleClass>, "Exported module class must be default constructible."); \
  register_entry(                                                                                                      \
      #ModuleClass, +[]() -> std::unique_ptr<vlink::LauncherModule> { return std::make_unique<ModuleClass>(); });

/**
 * @def VLINK_LAUNCHER_MODULE_END()
 * @brief Closes a multi-module factory block and emits the @c VLINK_PLUGIN_DECLARE entry points.
 */
#define VLINK_LAUNCHER_MODULE_END()                                                                         \
  if (out != nullptr && *out == nullptr && target.empty() && total_count == 1U && first_maker != nullptr) { \
    *out = first_maker();                                                                                   \
  }                                                                                                         \
  }                                                                                                         \
  }                                                                                                         \
  ;                                                                                                         \
  VLINK_PLUGIN_DECLARE(VlinkLauncherModuleFactoryImpl, vlink::kLauncherModuleAbiMajor, vlink::kLauncherModuleAbiMinor)

/**
 * @def VLINK_LAUNCHER_MODULE(ModuleClass)
 * @brief Exports a single @c LauncherModule subclass from a shared library plugin.
 *
 * @param ModuleClass  Concrete subclass of @c vlink::LauncherModule.
 */
#define VLINK_LAUNCHER_MODULE(ModuleClass) \
  VLINK_LAUNCHER_MODULE_BEGIN()            \
  VLINK_LAUNCHER_MODULE_CLASS(ModuleClass) \
  VLINK_LAUNCHER_MODULE_END()

/**
 * @def VLINK_LAUNCHER_MAIN(ModuleClass)
 * @brief Emits a standalone @c main() running @p ModuleClass with the unified module loader.
 *
 * @param ModuleClass  Concrete subclass of @c vlink::LauncherModule.
 */
#define VLINK_LAUNCHER_MAIN(ModuleClass) \
  int main(int argc, char** argv) { return vlink::run_launcher_main<ModuleClass>(argc, argv); }
