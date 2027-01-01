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
 * @file clock_plugin_interface.h
 * @brief Abstract contract for custom or simulation clock backends loaded via @c vlink::Plugin.
 *
 * @details
 * A clock plugin supplies @c vlink::Clock so loops using @c set_sim_lock(true), @c WheelTimer,
 * @c LauncherScheduler and @c BagReader / @c BagWriter can follow an
 * external time source such as a robotics simulator, deterministic replay bus, or hardware
 * synchronisation master.
 *
 * Set @c VLINK_CLOCK_PLUGIN to a shared-library stem (searched via @c VLINK_PLUGIN_DIR and
 * @c Plugin::default_search_path()) together with an optional @c VLINK_CLOCK_CONFIG string, or
 * install an implementation programmatically via @c Clock::load_plugin() / @c Clock::set_plugin().
 *
 * @par Plugin contract
 *
 * | Hook                     | Direction        | Contract                                         |
 * | ------------------------ | ---------------- | ------------------------------------------------ |
 * | @c VLINK_PLUGIN_REGISTER | inside the class | Injects @c get_plugin_id() (ID = demangled name) |
 * | @c VLINK_PLUGIN_DECLARE  | translation unit | Exposes ABI v1.0 create/destroy entry points     |
 * | @c init                  | host -> plugin   | Called on each installation with config text     |
 * | @c set_notify_callback   | host -> plugin   | Installs wakeup hook for discontinuous updates   |
 * | @c now_ns                | host -> plugin   | Returns logical timestamp in nanoseconds         |
 * | @c is_paused             | host -> plugin   | Reports whether automatic progression is halted  |
 * | @c get_rate              | host -> plugin   | Reports wall-clock rate multiplier (@c <=0 step) |
 *
 * @par Implementation example
 * @code
 * class CustomSimClock final : public vlink::ClockPluginInterface {
 *   VLINK_PLUGIN_REGISTER(vlink::ClockPluginInterface)
 *
 *  public:
 *   bool init(std::string_view) noexcept override { return true; }
 *   void set_notify_callback(NotifyCallback&& cb) noexcept override {
 *     std::lock_guard lock(mtx_);
 *     notify_ = std::move(cb);
 *   }
 *   uint64_t now_ns() const noexcept override {
 *     std::lock_guard lock(mtx_);
 *     return current_ns_;
 *   }
 *   void step_to(uint64_t ns) {
 *     std::lock_guard lock(mtx_);
 *     const bool backward = ns < current_ns_;
 *     current_ns_ = ns;
 *     if (notify_) {
 *       notify_(ns, backward);
 *     }
 *   }
 *   bool is_paused() const noexcept override { return paused_.load(std::memory_order_acquire); }
 *   double get_rate() const noexcept override { return 0.0; }
 *
 *  private:
 *   uint64_t current_ns_{0U};
 *   std::atomic_bool paused_{false};
 *   mutable std::mutex mtx_;
 *   NotifyCallback notify_;
 * };
 * VLINK_PLUGIN_DECLARE(CustomSimClock, 1, 0)
 * @endcode
 *
 * @see Clock, Plugin
 */

#pragma once

#include <cstdint>
#include <string_view>

#include "./functional.h"
#include "./plugin.h"

namespace vlink {

/**
 * @class ClockPluginInterface
 * @brief Pure-virtual interface implemented by loadable @c vlink::Clock providers.
 *
 * @details
 * All virtual hooks are @c noexcept across the plugin boundary.  @c now_ns(), @c is_paused() and
 * @c get_rate() may be called concurrently from arbitrary threads and must not wait for external I/O.
 * Whenever the plugin steps time, jumps backward, toggles pause state, or alters its progression
 * rate, it must invoke the @c NotifyCallback in update order after publishing the new time.
 * Serialize backward updates and their notification with @c now_ns() so readers cannot observe
 * the new time under the previous epoch. The host notification never reads the plugin clock.
 */
class ClockPluginInterface {
  VLINK_PLUGIN_REGISTER(ClockPluginInterface)

 protected:
  ClockPluginInterface() = default;

  virtual ~ClockPluginInterface() = default;

 public:
  /**
   * @brief Wakes host timers after a change to the external clock.
   *
   * @param now_ns        Logical timestamp after the change.
   * @param jumped_back   Whether the logical time moved backward.
   */
  using NotifyCallback = Function<void(uint64_t now_ns, bool jumped_back)>;

  /**
   * @brief Initialises the provider before installation. Reject unsupported repeated initialisation.
   *
   * @param config  Configuration string from @c VLINK_CLOCK_CONFIG or @c Clock::load_plugin().
   * @return @c true on success; @c false rejects the plugin and preserves the previous clock.
   */
  virtual bool init(std::string_view config) noexcept = 0;

  /**
   * @brief Installs or clears the host notification hook for discontinuous clock updates.
   *
   * @param callback  Host wakeup callback; an empty callable is passed before plugin teardown.
   * @note Do not wait for another thread to switch clocks while updating the hook.
   */
  virtual void set_notify_callback(NotifyCallback&& callback) noexcept;

  /**
   * @brief Returns the current logical time in nanoseconds.
   *
   * @return Logical timestamp in nanoseconds.
   */
  [[nodiscard]] virtual uint64_t now_ns() const noexcept = 0;

  /**
   * @brief Reports whether automatic time progression is currently paused.
   *
   * @return @c true when time is frozen until resumed or manually stepped.
   */
  [[nodiscard]] virtual bool is_paused() const noexcept;

  /**
   * @brief Returns the progression rate relative to real wall-clock time when not paused.
   *
   * @details
   * Return @c 1.0 for real-time rate, @c > @c 1.0 for fast-forward, @c (0.0, @c 1.0) for
   * slow-motion, or @c <= @c 0.0 when time advances exclusively via discrete external updates
   * followed by the @c NotifyCallback.
   *
   * @return Wall-clock rate multiplier; default implementation returns @c 1.0.
   */
  [[nodiscard]] virtual double get_rate() const noexcept;

 private:
  VLINK_DISALLOW_COPY_AND_ASSIGN(ClockPluginInterface)
};

////////////////////////////////////////////////////////////////
/// Details
////////////////////////////////////////////////////////////////

inline void ClockPluginInterface::set_notify_callback(NotifyCallback&& callback) noexcept { (void)callback; }

inline bool ClockPluginInterface::is_paused() const noexcept { return false; }

inline double ClockPluginInterface::get_rate() const noexcept { return 1.0; }

}  // namespace vlink
