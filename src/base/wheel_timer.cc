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

#include "./base/wheel_timer.h"

#include <atomic>
#include <exception>
#include <limits>
#include <list>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "./base/clock.h"
#include "./base/condition_variable.h"
#include "./base/logger.h"
#include "./base/memory_pool.h"
#include "./base/memory_resource.h"
#include "./private/unordered_dense.h"

namespace vlink {

static bool stale_tick(uint64_t elapsed_ns, uint64_t interval_ns) noexcept {
  static constexpr uint64_t kMaxTimeoutNs = static_cast<uint64_t>(UINT32_MAX) * 1'000'000ULL;
  static constexpr uint64_t kStaleTickResetIntervals = 10U;
  return elapsed_ns > interval_ns * (kStaleTickResetIntervals + 1U) &&
         (elapsed_ns > kMaxTimeoutNs || !Clock::is_sim_active());
}

// WheelTimerHandler
struct WheelTimerHandler final {
  WheelTimer::Key key{-1};
  uint32_t remaining_rounds{0U};
  WheelTimer::Callback callback;
  uint32_t repeat_interval_ms{0U};

  WheelTimerHandler(WheelTimer::Key id, uint32_t rounds, WheelTimer::Callback&& cb, uint32_t repeat_ms)
      : key(id), remaining_rounds(rounds), callback(std::move(cb)), repeat_interval_ms(repeat_ms) {}
};

// WheelTimer::Impl
struct WheelTimer::Impl final {  // NOLINT(clang-analyzer-optin.performance.Padding)
  std::atomic_bool stop_flag{false};
  std::atomic_bool paused_flag{false};
  std::atomic_bool is_running{false};

  std::atomic<uint32_t> catchup_limit{0};
  std::atomic<WheelTimer::Key> next_key{1};

  uint32_t slots{0};
  uint32_t interval_ms{5};

#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
  using Slot = std::pmr::list<WheelTimerHandler>;
  std::optional<std::pmr::vector<Slot>> wheels;
#else
  using Slot = std::list<WheelTimerHandler>;
  std::optional<std::vector<Slot>> wheels;
#endif

  uint32_t current_slot{0};
  uint64_t tick_ns{0U};
  uint64_t clock_epoch{0U};

  std::thread worker_thread;
  static thread_local const Impl* current_worker_;

  std::mutex mtx;
  std::mutex lifecycle_mtx;
  ConditionVariableAny cv;

  DenseMap<WheelTimer::Key, std::pair<uint32_t, Slot::iterator>> timer_index;
};

thread_local const WheelTimer::Impl* WheelTimer::Impl::current_worker_ = nullptr;

// WheelTimer
WheelTimer::WheelTimer(uint32_t slots, uint32_t interval_ms) : impl_(MemoryResource::make_shared<Impl>()) {
  if VUNLIKELY (slots == 0 || interval_ms == 0) {
    VLOG_F("WheelTimer: Slots and interval_ms must be greater than 0.");
  }

  MemoryPool::global_instance();

#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
  impl_->wheels.emplace(&MemoryResource::global_instance());
#else
  impl_->wheels.emplace();
#endif

  impl_->slots = (slots == 0) ? 1U : slots;
  impl_->interval_ms = (interval_ms == 0) ? 1U : interval_ms;
  impl_->wheels->resize(impl_->slots);
}

WheelTimer::~WheelTimer() {
  stop();
  impl_->wheels.reset();
}

void WheelTimer::start() {
  std::unique_lock lifecycle_lock(impl_->lifecycle_mtx, std::defer_lock);

  if (Impl::current_worker_ != impl_.get()) {
    lifecycle_lock.lock();
  }

  if VUNLIKELY (is_running()) {
    VLOG_W("WheelTimer: Timer is already running.");
    return;
  }

  if (impl_->worker_thread.joinable()) {
    impl_->worker_thread.join();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  {
    std::lock_guard lock(impl_->mtx);
    impl_->tick_ns = Clock::sample_now_ns(impl_->clock_epoch);
    impl_->stop_flag.store(false, std::memory_order_release);
    impl_->is_running.store(true, std::memory_order_release);
  }

  try {
    impl_->worker_thread = std::thread([impl_copy = impl_]() { run(*impl_copy); });
  } catch (std::exception&) {
    // LCOV_EXCL_START GCOVR_EXCL_START
    {
      std::lock_guard lock(impl_->mtx);
      impl_->is_running.store(false, std::memory_order_release);
    }

    throw;
    // LCOV_EXCL_STOP GCOVR_EXCL_STOP
  }
}

void WheelTimer::stop() {
  const bool on_worker = Impl::current_worker_ == impl_.get();
  std::unique_lock lifecycle_lock(impl_->lifecycle_mtx, std::defer_lock);

  if (!on_worker) {
    lifecycle_lock.lock();
  }

  {
    std::lock_guard lock(impl_->mtx);
    impl_->stop_flag.store(true, std::memory_order_release);
  }

  wakeup();

  if (on_worker) {
    if (lifecycle_lock.try_lock() && impl_->worker_thread.joinable()) {
      impl_->worker_thread.detach();
    }

    return;
  }

  if (impl_->worker_thread.joinable()) {
    impl_->worker_thread.join();
  } else {
    std::unique_lock lock(impl_->mtx);
    impl_->cv.wait(lock, [this]() { return !impl_->is_running.load(std::memory_order_acquire); });
  }
}

void WheelTimer::pause() {
  std::lock_guard lock(impl_->mtx);
  impl_->paused_flag.store(true, std::memory_order_release);
}

void WheelTimer::resume() {
  std::unique_lock lock(impl_->mtx);

  if (impl_->paused_flag.exchange(false, std::memory_order_acq_rel)) {
    impl_->tick_ns = Clock::sample_now_ns(impl_->clock_epoch);
  }

  lock.unlock();

  wakeup();
}

void WheelTimer::wakeup() { impl_->cv.notify_all(); }

bool WheelTimer::is_running() const { return impl_->is_running.load(std::memory_order_acquire); }

WheelTimer::Key WheelTimer::add(uint32_t timeout_ms, Callback&& callback, uint32_t repeat_ms) {
  if VUNLIKELY (timeout_ms == 0) {
    VLOG_E("WheelTimer: Timeout must be greater than 0.");
    return -1;
  }

  if VUNLIKELY (!callback) {
    VLOG_E("WheelTimer: Callback must be non-empty.");
    return -1;
  }

  std::lock_guard lock(impl_->mtx);

  const uint32_t slots = impl_->slots;
  const uint64_t interval_ns = static_cast<uint64_t>(impl_->interval_ms) * 1'000'000ULL;
  uint64_t delay_ns = static_cast<uint64_t>(timeout_ms) * 1'000'000ULL;

  if (is_running() && !impl_->paused_flag.load(std::memory_order_relaxed)) {
    uint64_t epoch = 0U;
    uint64_t epoch_start_ns = 0U;
    const uint64_t now_ns = Clock::sample_now_ns(epoch, &epoch_start_ns);

    if VUNLIKELY (epoch != impl_->clock_epoch) {
      impl_->clock_epoch = epoch;
      impl_->tick_ns = epoch_start_ns;
    }

    if (now_ns > impl_->tick_ns) {
      uint64_t elapsed_ns = now_ns - impl_->tick_ns;

      if VUNLIKELY (stale_tick(elapsed_ns, interval_ns)) {
        elapsed_ns = 0U;
        impl_->tick_ns = now_ns;
      } else if (impl_->timer_index.empty()) {
        elapsed_ns %= interval_ns;
        impl_->tick_ns = now_ns - elapsed_ns;
      }

      delay_ns += elapsed_ns;
    }
  }

  const uint64_t ticks = (delay_ns - 1U) / interval_ns;
  uint64_t max_rounds = std::numeric_limits<uint32_t>::max();
  uint64_t rounds64 = ticks / slots;

  if VUNLIKELY (rounds64 > max_rounds) {
    VLOG_E("WheelTimer: Timeout too large (rounds overflow).");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return -1;                                                   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  auto ticks_mod = static_cast<uint32_t>(ticks % slots);
  auto rounds = static_cast<uint32_t>(rounds64);
  uint32_t slot = (impl_->current_slot + ticks_mod) % slots;

  WheelTimer::Key key = impl_->next_key.fetch_add(1, std::memory_order_relaxed);

  if VUNLIKELY (key <= 0) {
    impl_->next_key.store(1, std::memory_order_relaxed);            // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    key = impl_->next_key.fetch_add(1, std::memory_order_relaxed);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  int probe = 0;

  while (impl_->timer_index.find(key) != impl_->timer_index.end()) {
    // LCOV_EXCL_START GCOVR_EXCL_START
    if (probe == 8) {
      VLOG_E("WheelTimer: Failed to allocate a unique key.");
      return -1;
    }

    key = impl_->next_key.fetch_add(1, std::memory_order_relaxed);

    if (key <= 0) {
      impl_->next_key.store(1, std::memory_order_relaxed);
      key = impl_->next_key.fetch_add(1, std::memory_order_relaxed);
    }

    ++probe;
    // LCOV_EXCL_STOP GCOVR_EXCL_STOP
  }

  auto& slot_list = (*impl_->wheels)[slot];
  slot_list.emplace_back(key, rounds, std::move(callback), repeat_ms);

  auto it = std::prev(slot_list.end());
  impl_->timer_index.try_emplace(key, slot, it);

  return key;
}

bool WheelTimer::remove(WheelTimer::Key key) {
  Callback removed_callback;

  {
    std::lock_guard lock(impl_->mtx);

    auto entry = impl_->timer_index.extract(key);

    if VUNLIKELY (!entry.has_value()) {
      return false;
    }

    auto& slot_list = (*impl_->wheels)[entry->second.first];
    removed_callback = std::move(entry->second.second->callback);
    slot_list.erase(entry->second.second);
  }

  return true;
}

uint32_t WheelTimer::get_remaining_time(Key key) const {
  std::lock_guard lock(impl_->mtx);

  auto it = impl_->timer_index.find(key);

  if (it == impl_->timer_index.end()) {
    return 0;
  }

  uint32_t slot = it->second.first;
  uint32_t current_slot = impl_->current_slot;
  uint32_t delta_slot = (slot + impl_->slots - current_slot) % impl_->slots;
  uint32_t rounds = it->second.second->remaining_rounds;

  uint64_t total_ticks = static_cast<uint64_t>(rounds) * impl_->slots + delta_slot + 1U;
  uint64_t total_ms = total_ticks * impl_->interval_ms;

  return (total_ms > std::numeric_limits<uint32_t>::max()) ? std::numeric_limits<uint32_t>::max()
                                                           : static_cast<uint32_t>(total_ms);
}

void WheelTimer::set_catchup_limit(uint32_t max_slots_to_catch_up) {
  impl_->catchup_limit.store(max_slots_to_catch_up, std::memory_order_relaxed);
}

void WheelTimer::run(Impl& impl) {
  Impl::current_worker_ = &impl;

#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
  std::pmr::vector<std::pair<WheelTimer::Key, WheelTimer::Callback>> callbacks_to_execute(
      &MemoryResource::global_instance());
#else
  std::vector<std::pair<WheelTimer::Key, WheelTimer::Callback>> callbacks_to_execute;
#endif

  static constexpr uint64_t kMaxU64 = std::numeric_limits<uint64_t>::max();
  const uint64_t interval_ns = static_cast<uint64_t>(impl.interval_ms) * 1'000'000ULL;

  for (;;) {
    std::unique_lock lock(impl.mtx);

    while (impl.paused_flag.load(std::memory_order_acquire) && !impl.stop_flag.load(std::memory_order_acquire)) {
      impl.cv.wait(lock);
    }

    if VUNLIKELY (impl.stop_flag.load(std::memory_order_acquire)) {
      break;
    }

    uint64_t epoch = 0U;
    uint64_t epoch_start_ns = 0U;
    const uint64_t now_ns = Clock::sample_now_ns(epoch, &epoch_start_ns);

    if VUNLIKELY (epoch != impl.clock_epoch) {
      impl.clock_epoch = epoch;
      impl.tick_ns = epoch_start_ns;
    }

    auto interrupted = [&impl]() {
      return impl.stop_flag.load(std::memory_order_acquire) || impl.paused_flag.load(std::memory_order_acquire);
    };

    if VUNLIKELY (impl.tick_ns > kMaxU64 - interval_ns) {
      Clock::wait_for_change(impl.cv, lock, epoch, interrupted);
      continue;
    }

    const uint64_t next_tick_ns = impl.tick_ns + interval_ns;

    if (now_ns < next_tick_ns) {
      (void)Clock::wait_until_ns_capped(impl.cv, lock, next_tick_ns, &epoch, interrupted);
      continue;
    }

    if VUNLIKELY (stale_tick(now_ns - impl.tick_ns, interval_ns)) {
      impl.tick_ns = now_ns;
      continue;
    }

    const uint64_t due = (now_ns - impl.tick_ns) / interval_ns;

    if (impl.timer_index.empty()) {
      impl.tick_ns += due * interval_ns;
      continue;
    }

    static constexpr uint32_t kDefaultCatchupBatch = 256U;
    const auto limit = impl.catchup_limit.load(std::memory_order_relaxed);
    const auto batch = limit == 0U ? kDefaultCatchupBatch : limit;

    for (uint64_t i = 0U; i < due && i < batch; ++i) {
      auto& timers = (*impl.wheels)[impl.current_slot];

      for (auto it = timers.begin(); it != timers.end();) {
        if VLIKELY (it->remaining_rounds > 0) {
          --it->remaining_rounds;
          ++it;
        } else {
          if (it->repeat_interval_ms > 0) {
            callbacks_to_execute.emplace_back(it->key, Callback{});

            uint64_t repeat_ticks =
                (static_cast<uint64_t>(it->repeat_interval_ms) + impl.interval_ms - 1) / impl.interval_ms;

            auto repeat_ticks_mod = static_cast<uint32_t>(repeat_ticks % impl.slots);
            auto new_rounds = static_cast<uint32_t>((repeat_ticks - 1U) / impl.slots);
            auto new_slot = (impl.current_slot + repeat_ticks_mod) % impl.slots;

            it->remaining_rounds = new_rounds;
            impl.timer_index[it->key].first = new_slot;
            auto current = it++;

            if (new_slot != impl.current_slot) {
              auto& new_list = (*impl.wheels)[new_slot];
              new_list.splice(new_list.end(), timers, current);
            }
          } else {
            callbacks_to_execute.emplace_back(it->key, std::move(it->callback));
            impl.timer_index.erase(it->key);
            it = timers.erase(it);
          }
        }
      }

      impl.current_slot = (impl.current_slot + 1) % impl.slots;

      impl.tick_ns += interval_ns;
    }

    lock.unlock();

    for (auto& [key, callback] : callbacks_to_execute) {
      const bool repeating = !callback;

      if (repeating) {
        std::lock_guard callback_lock(impl.mtx);
        auto entry = impl.timer_index.find(key);

        if (entry == impl.timer_index.end()) {
          continue;
        }

        callback = std::move(entry->second.second->callback);
      }

      try {
        callback(key);
      } catch (const std::exception& e) {
        CLOG_E("WheelTimer: callback threw an exception: %s.", e.what());
      } catch (...) {
        CLOG_E("WheelTimer: callback threw a non-std exception.");
      }

      if VUNLIKELY (impl.stop_flag.load(std::memory_order_acquire)) {
        break;
      }

      if (repeating) {
        std::lock_guard callback_lock(impl.mtx);
        auto entry = impl.timer_index.find(key);

        if (entry != impl.timer_index.end()) {
          entry->second.second->callback = std::move(callback);
        }
      }
    }

    callbacks_to_execute.clear();
  }

  decltype(impl.wheels) removed_wheels;

  {
    std::lock_guard lock(impl.mtx);
    removed_wheels = std::move(impl.wheels);
    impl.paused_flag.store(false, std::memory_order_release);
    impl.current_slot = 0;

#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
    impl.wheels.emplace(&MemoryResource::global_instance());
#else
    impl.wheels.emplace();
#endif

    impl.wheels->resize(impl.slots);

    impl.timer_index.clear();
  }

  removed_wheels.reset();
  Impl::current_worker_ = nullptr;

  {
    std::lock_guard lock(impl.mtx);
    impl.is_running.store(false, std::memory_order_release);
  }

  impl.cv.notify_all();
}

}  // namespace vlink
