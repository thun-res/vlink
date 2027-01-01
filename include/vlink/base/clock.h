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
 * @file clock.h
 * @brief Pluggable process-wide logical clock with simulation pause, fast-forward and stepping.
 *
 * @details
 * @c MessageLoop uses physical steady time by default.  Call @c set_sim_lock(true) to drive
 * its timers, @c Schedule timeouts and coroutine delays from @c Clock.  @c WheelTimer, @c BagReader,
 * @c TriggerRecorder and @c LauncherScheduler also support simulation time.
 *
 * @par Clock modes and environment selection
 * Unless selected explicitly, the first clock read inspects @c VLINK_CLOCK_PLUGIN:
 *
 * | @c VLINK_CLOCK_PLUGIN | Selected @c Mode | Companion environment variables                          |
 * | --------------------- | ---------------- | -------------------------------------------------------- |
 * | unset / @c "system"   | @c kSystem       | None (lock-free native monotonic/wall-clock fast path)   |
 * | @c "sim"              | @c kSim          | @c VLINK_CLOCK_RATE, @c ..._PAUSED, @c ..._START_NS      |
 * | @c "<plugin_name>"    | @c kPlugin       | @c VLINK_CLOCK_CONFIG, @c VLINK_PLUGIN_DIR               |
 *
 * Specifically, @c kSim recognises @c VLINK_CLOCK_RATE (floating-point multiplier, @c 0 for manual
 * stepping), @c VLINK_CLOCK_PAUSED (@c "1", @c "true" or @c "TRUE") and @c VLINK_CLOCK_START_NS (initial
 * nanosecond timestamp, default @c 0).  Programmatic calls (@c use_sim_clock(),
 * @c use_system_clock(), @c load_plugin(), @c set_plugin()) override the initial environment at
 * any time and immediately wake all waiting timers.  Other threads can read system time while an
 * environment-selected provider is initialising.
 *
 * @par Simulation example
 * @code
 * vlink::Clock::use_sim_clock(0U, 1.0, true);  // start paused at t = 0 ns
 *
 * vlink::MessageLoop loop;
 * loop.set_sim_lock(true);
 * loop.async_run();
 * vlink::Timer timer(&loop, 100, vlink::Timer::kInfinite, [] { on_control_tick(); });
 * timer.start();
 *
 * vlink::Clock::advance_ns(100'000'000ULL);    // deterministically fires the 100 ms tick
 * vlink::Clock::set_rate(10.0);                // 10x fast-forward once resumed
 * vlink::Clock::resume();
 * @endcode
 *
 * @see ClockPluginInterface, Timer, WheelTimer
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "./clock_plugin_interface.h"
#include "./condition_variable.h"
#include "./macros.h"

namespace vlink {

namespace Coroutine {  // NOLINT(readability-identifier-naming)
class FutureWaitLoop;
}  // namespace Coroutine

class MessageLoop;

/**
 * @class Clock
 * @brief Static facade over the active system, built-in simulation or plugin-backed clock.
 */
class VLINK_EXPORT Clock final {
 public:
  /**
   * @brief Active clock backend category.
   */
  enum Mode : uint8_t {
    kSystem = 0,  ///< Native OS clock pass-through with zero-lock fast path.
    kSim = 1,     ///< Built-in controllable simulation clock.
    kPlugin = 2,  ///< External @c ClockPluginInterface provider.
  };

  Clock() = delete;

  /**
   * @brief Switches back to the native OS clock and wakes all waiting timers.
   */
  static void use_system_clock() noexcept;

  /**
   * @brief Activates the built-in controllable simulation clock.
   *
   * @param initial_ns  Starting logical timestamp in nanoseconds.  Default: @c 0.
   * @param rate        Progression multiplier relative to real time when unpaused; @c 0.0
   *                    selects manual-step-only progression.  Default: @c 1.0.
   * @param paused      Whether to start in the paused state.  Default: @c false.
   */
  static void use_sim_clock(uint64_t initial_ns = 0U, double rate = 1.0, bool paused = false) noexcept;

  /**
   * @brief Installs an in-memory @c ClockPluginInterface provider and calls @c init(config).
   *
   * @param plugin  Non-null provider instance; pass @c nullptr to revert to @c kSystem.
   * @param config  Configuration string forwarded to @c plugin->init(config).
   * @return @c true when installed (or reverted via @c nullptr); @c false if @c init() failed.
   */
  static bool set_plugin(const std::shared_ptr<ClockPluginInterface>& plugin, std::string_view config = "") noexcept;

  /**
   * @brief Dynamically loads a @c ClockPluginInterface shared library via @c vlink::Plugin.
   *
   * @param lib_name  Shared-library stem or file path.
   * @param config    Configuration string forwarded to @c init(); empty leaves @p config empty.
   * @return @c true when the plugin was loaded and initialised; @c false preserves the prior clock.
   */
  static bool load_plugin(const std::string& lib_name, std::string_view config = "");

  /**
   * @brief Returns the currently active clock mode.
   *
   * @return @c kSystem, @c kSim, or @c kPlugin.
   */
  [[nodiscard]] static Mode get_mode() noexcept;

  /**
   * @brief Fast-path check reporting whether a simulation or plugin clock is active.
   *
   * @return @c true when @c get_mode() @c != @c kSystem.
   */
  [[nodiscard]] static bool is_sim_active() noexcept;

  /**
   * @brief Returns the current logical timestamp in nanoseconds.
   *
   * @details
   * Returns OS monotonic nanoseconds in @c kSystem mode, the scaled/stepped simulation timestamp
   * in @c kSim mode, and @c ClockPluginInterface::now_ns() in @c kPlugin mode.
   *
   * @return Logical timestamp in nanoseconds.
   */
  [[nodiscard]] static uint64_t now_ns() noexcept;

  /**
   * @brief Returns wall-clock epoch nanoseconds in @c kSystem mode, or @c now_ns() otherwise.
   *
   * @return Nanosecond timestamp suitable for recorded frame headers and wall-aligned logs.
   */
  [[nodiscard]] static uint64_t system_now_ns() noexcept;

  /**
   * @brief Always returns the physical OS monotonic timestamp in nanoseconds.
   *
   * @return Unscaled physical monotonic nanoseconds, unaffected by simulation pause or rate.
   */
  [[nodiscard]] static uint64_t steady_now_ns() noexcept;

  /**
   * @brief Reports whether the active clock is currently paused.
   *
   * @return @c false in @c kSystem mode; current pause state in @c kSim or @c kPlugin mode.
   */
  [[nodiscard]] static bool is_paused() noexcept;

  /**
   * @brief Returns the current progression rate multiplier.
   *
   * @return @c 1.0 in @c kSystem mode; configured rate in @c kSim or @c kPlugin mode.
   */
  [[nodiscard]] static double get_rate() noexcept;

  /**
   * @brief Returns the monotonic discontinuity epoch counter.
   *
   * @details
   * Increments whenever the clock mode changes or time jumps backward, allowing periodic timers to
   * re-anchor their start reference without stalling across simulation resets.
   *
   * @return Current clock epoch (@c >= @c 1 when custom modes have been entered, @c 0 initially).
   */
  [[nodiscard]] static uint64_t get_epoch() noexcept;

  /**
   * @brief Atomically samples @c now_ns() together with its matching discontinuity @p out_epoch.
   *
   * @param out_epoch       Receives the clock epoch corresponding to the returned timestamp.
   * @param epoch_start_ns  Optional timestamp of the most recent time discontinuity.
   * @return Current logical timestamp in nanoseconds.
   */
  [[nodiscard]] static uint64_t sample_now_ns(uint64_t& out_epoch, uint64_t* epoch_start_ns = nullptr) noexcept;

  /**
   * @brief Pauses automatic progression of the built-in @c kSim clock.
   *
   * @return @c true in @c kSim mode; @c false when another mode is active.
   */
  static bool pause() noexcept;

  /**
   * @brief Resumes progression of the built-in @c kSim clock.
   *
   * @return @c true in @c kSim mode; @c false when another mode is active.
   */
  static bool resume() noexcept;

  /**
   * @brief Updates the progression rate multiplier of the built-in @c kSim clock.
   *
   * @param rate  Finite multiplier (@c > @c 0.0 scales wall time; @c == @c 0.0 manual step only).
   * @return @c true when applied in @c kSim mode; @c false on invalid @p rate or non-@c kSim mode.
   */
  static bool set_rate(double rate) noexcept;

  /**
   * @brief Advances the built-in @c kSim clock by @p delta_ns and wakes waiting timers.
   *
   * @param delta_ns  Nanoseconds to add to the current simulation timestamp.
   * @return @c true in @c kSim mode; @c false otherwise.
   */
  static bool advance_ns(uint64_t delta_ns) noexcept;

  /**
   * @brief Sets the built-in @c kSim clock to @p timestamp_ns and wakes waiting timers.
   *
   * @details
   * Moving backward (@p timestamp_ns @c < @c now_ns()) increments @c get_epoch() so active timers
   * re-anchor cleanly.
   *
   * @param timestamp_ns  New logical timestamp in nanoseconds.
   * @return @c true in @c kSim mode; @c false otherwise.
   */
  static bool set_now_ns(uint64_t timestamp_ns) noexcept;

  /**
   * @brief Broadcasts a wakeup to every thread blocked inside @c wait_until_ns() / @c wait_for_ns().
   */
  static void notify_all() noexcept;

  /**
   * @brief Blocks on @p cv under @p lock until @p predicate() is true or logical time reaches @p target_ns.
   *
   * @details
   * Registers the caller as a clock waiter so live transitions into or within @c kSim and
   * @c kPlugin modes wake sleeping threads immediately.  Scales wall-clock sleep by @c get_rate()
   * and suspends without polling while paused or externally stepped.
   *
   * @tparam PredicateT  Callable returning @c bool while @p lock is held.
   * @param cv           Condition variable associated with @p lock.
   * @param lock         Held mutex lock guarding @p predicate.
   * @param target_ns    Target logical timestamp in nanoseconds from @c Clock::now_ns().
   * @param predicate    Stop/work predicate checked before and after each wait.
   * @return @c true when @p predicate() evaluated to @c true; @c false when @p target_ns was reached.
   */
  template <typename PredicateT>
  static bool wait_until_ns(ConditionVariableAny& cv, std::unique_lock<std::mutex>& lock, uint64_t target_ns,
                            PredicateT&& predicate);

  /**
   * @brief Blocks on @p cv under @p lock until @p predicate() is true or @p duration_ns logical time elapses.
   *
   * @tparam PredicateT  Callable returning @c bool while @p lock is held.
   * @param cv           Condition variable associated with @p lock.
   * @param lock         Held mutex lock guarding @p predicate.
   * @param duration_ns  Logical wait duration in nanoseconds.
   * @param predicate    Stop/work predicate checked before and after each wait.
   * @return @c true when @p predicate() evaluated to @c true; @c false when @p duration_ns elapsed.
   */
  template <typename PredicateT>
  static bool wait_for_ns(ConditionVariableAny& cv, std::unique_lock<std::mutex>& lock, uint64_t duration_ns,
                          PredicateT&& predicate);

 private:
  // NOLINTNEXTLINE(readability-redundant-parentheses)
  static constexpr auto kNoDeadline = (std::chrono::steady_clock::time_point::max)();

  struct WaitStep final {
    uint64_t real_wait_ns{0U};
    bool expired{false};
    bool indefinite{false};
  };

  static bool set_sim_time(uint64_t timestamp_ns, uint64_t expected_epoch) noexcept;

  static bool set_paused(bool paused, uint64_t expected_epoch = 0U) noexcept;

  static void ensure_initialized() noexcept;

  static void wait_once(ConditionVariableAny& cv, std::unique_lock<std::mutex>& lock, uint64_t wake_seq,
                        std::chrono::steady_clock::time_point deadline);

  [[nodiscard]] static WaitStep compute_wait_step(uint64_t target_ns, const uint64_t* anchor_epoch) noexcept;

  [[nodiscard]] static uint64_t current_wake_seq() noexcept;

  template <typename PredicateT>
  static bool wait_until_ns_capped(ConditionVariableAny& cv, std::unique_lock<std::mutex>& lock, uint64_t target_ns,
                                   const uint64_t* expected_epoch, PredicateT&& predicate,
                                   std::chrono::steady_clock::time_point physical_cap = kNoDeadline);

  template <typename PredicateT>
  static void wait_for_change(ConditionVariableAny& cv, std::unique_lock<std::mutex>& lock, uint64_t epoch,
                              PredicateT&& predicate, std::chrono::steady_clock::time_point physical_cap = kNoDeadline);

  static std::atomic_bool initialized_;
  static std::atomic_bool loading_env_;
  static std::atomic_bool custom_active_;
  static std::atomic<uint64_t> epoch_;
  static std::atomic<uint64_t> epoch_start_ns_;

  friend struct ClockRuntimeState;
  friend class BagReader;
  friend class BagWriter;
  friend class MessageLoop;
  friend class WheelTimer;
  friend class Coroutine::FutureWaitLoop;
};

////////////////////////////////////////////////////////////////
/// Details
////////////////////////////////////////////////////////////////

inline bool Clock::is_sim_active() noexcept {
  if VUNLIKELY (!initialized_.load(std::memory_order_acquire)) {
    ensure_initialized();
  }

  return custom_active_.load(std::memory_order_acquire);
}

inline uint64_t Clock::get_epoch() noexcept {
  if VUNLIKELY (!initialized_.load(std::memory_order_acquire)) {
    ensure_initialized();
  }

  return epoch_.load(std::memory_order_acquire);
}

template <typename PredicateT>
inline bool Clock::wait_until_ns(ConditionVariableAny& cv, std::unique_lock<std::mutex>& lock, uint64_t target_ns,
                                 PredicateT&& predicate) {
  return wait_until_ns_capped(cv, lock, target_ns, nullptr, std::forward<PredicateT>(predicate));
}

template <typename PredicateT>
inline bool Clock::wait_for_ns(ConditionVariableAny& cv, std::unique_lock<std::mutex>& lock, uint64_t duration_ns,
                               PredicateT&& predicate) {
  if (duration_ns == 0U) {
    return predicate();
  }

  const uint64_t max_u64 = ~static_cast<uint64_t>(0U);
  uint64_t epoch = 0U;
  uint64_t start_ns = sample_now_ns(epoch);

  for (;;) {
    if VUNLIKELY (start_ns > max_u64 - duration_ns) {
      while (get_epoch() == epoch) {
        const auto seq = current_wake_seq();

        if (predicate()) {
          return true;
        }

        if (get_epoch() == epoch) {
          wait_once(cv, lock, seq, kNoDeadline);
        }
      }
    } else if (wait_until_ns_capped(cv, lock, start_ns + duration_ns, &epoch, predicate)) {
      return true;
    } else if (get_epoch() == epoch) {
      return false;
    }

    (void)sample_now_ns(epoch, &start_ns);
  }
}

template <typename PredicateT>
inline bool Clock::wait_until_ns_capped(ConditionVariableAny& cv, std::unique_lock<std::mutex>& lock,
                                        uint64_t target_ns, const uint64_t* expected_epoch, PredicateT&& predicate,
                                        std::chrono::steady_clock::time_point physical_cap) {
  using SteadyClock = std::chrono::steady_clock;

  for (;;) {
    const uint64_t seq = current_wake_seq();

    if (predicate()) {
      return true;
    }

    const auto now = SteadyClock::now();

    if (now >= physical_cap) {
      break;
    }

    const WaitStep step = compute_wait_step(target_ns, expected_epoch);

    if (step.expired) {
      break;
    }

    auto deadline = physical_cap;

    if (!step.indefinite) {
      const auto duration = std::chrono::ceil<SteadyClock::duration>(std::chrono::nanoseconds(step.real_wait_ns));

      if (duration < deadline - now) {
        deadline = now + duration;
      }
    }

    wait_once(cv, lock, seq, deadline);
  }

  return predicate();
}

template <typename PredicateT>
inline void Clock::wait_for_change(ConditionVariableAny& cv, std::unique_lock<std::mutex>& lock, uint64_t epoch,
                                   PredicateT&& predicate, std::chrono::steady_clock::time_point physical_cap) {
  const uint64_t seq = current_wake_seq();

  if (!predicate() && get_epoch() == epoch) {
    wait_once(cv, lock, seq, physical_cap);
  }
}

}  // namespace vlink
