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

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <mutex>

#include "./base/clock.h"
#include "./base/spin_lock.h"

namespace vlink {

class BagTimer final {
 public:
  [[nodiscard]] static int64_t to_microseconds(int64_t ms) noexcept;

  [[nodiscard]] static int64_t clamp_time(double value) noexcept;

  void restart(bool physical = false) noexcept;

  [[nodiscard]] int64_t get() const noexcept;

  template <typename PredicateT>
  int64_t wait(ConditionVariableAny& cv, std::unique_lock<std::mutex>& lock, int64_t start_us, int64_t delay_us,
               const std::atomic_bool& paused, PredicateT&& interrupted) const;

 private:
  mutable SpinLock mtx_;
  mutable uint64_t epoch_{0U};
  mutable uint64_t last_ns_{0U};
  mutable uint64_t elapsed_ns_{0U};
  bool physical_{false};
};

////////////////////////////////////////////////////////////////
/// Details
////////////////////////////////////////////////////////////////

inline int64_t BagTimer::to_microseconds(int64_t ms) noexcept {
  if (ms <= 0) {
    return 0;
  }

  return ms > INT64_MAX / 1000 ? INT64_MAX : ms * 1000;
}

inline int64_t BagTimer::clamp_time(double value) noexcept {
  if VUNLIKELY (value >= static_cast<double>(INT64_MAX)) {
    return INT64_MAX;
  }

  return static_cast<int64_t>(value);
}

inline void BagTimer::restart(bool physical) noexcept {
  uint64_t epoch = 0U;
  const auto now_ns = physical ? Clock::steady_now_ns() : Clock::sample_now_ns(epoch);
  SpinLockGuard guard(mtx_);
  physical_ = physical;
  epoch_ = epoch;
  last_ns_ = now_ns;
  elapsed_ns_ = 0U;
}

inline int64_t BagTimer::get() const noexcept {
  if (physical_) {
    return static_cast<int64_t>((Clock::steady_now_ns() - last_ns_) / 1000ULL);
  }

  uint64_t epoch = 0U;
  uint64_t origin_ns = 0U;
  const uint64_t now_ns = Clock::sample_now_ns(epoch, &origin_ns);

  SpinLockGuard guard(mtx_);

  if VUNLIKELY (epoch < epoch_) {
    return static_cast<int64_t>(elapsed_ns_ / 1000ULL);
  }

  if VUNLIKELY (epoch != epoch_) {
    epoch_ = epoch;
    last_ns_ = origin_ns;
  }

  if (now_ns > last_ns_) {
    const auto delta = now_ns - last_ns_;
    const auto limit = std::numeric_limits<uint64_t>::max();
    elapsed_ns_ = elapsed_ns_ > limit - delta ? limit : elapsed_ns_ + delta;
    last_ns_ = now_ns;
  }

  return static_cast<int64_t>(elapsed_ns_ / 1000ULL);
}

template <typename PredicateT>
inline int64_t BagTimer::wait(ConditionVariableAny& cv, std::unique_lock<std::mutex>& lock, int64_t start_us,
                              int64_t delay_us, const std::atomic_bool& paused, PredicateT&& interrupted) const {
  auto ready = [&paused, &interrupted]() { return paused.load(std::memory_order_relaxed) || interrupted(); };

  while (!ready()) {
    const auto epoch = physical_ ? 0U : Clock::get_epoch();
    const auto remaining = delay_us - (get() - start_us);

    if (remaining <= 0) {
      break;
    }

    if (physical_) {
      static constexpr int64_t kMaxWaitUs = 3'600'000'000LL;
      (void)cv.wait_for(lock, std::chrono::microseconds(std::min(remaining, kMaxWaitUs)), ready);
    } else {
      const uint64_t wait_ns = std::min<uint64_t>(remaining, UINT64_MAX / 1000U) * 1000U;
      const bool changed = Clock::wait_for_ns(cv, lock, wait_ns, [this, start_us, delay_us, epoch, &ready]() {
        return get() - start_us >= delay_us || ready() || Clock::get_epoch() != epoch;
      });

      if VLIKELY (!changed || Clock::get_epoch() == epoch) {
        break;
      }
    }
  }

  if VLIKELY (!paused.load(std::memory_order_relaxed)) {
    return 0;
  }

  return std::max<int64_t>(0, delay_us - (get() - start_us));
}

}  // namespace vlink
