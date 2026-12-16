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

#include "./impl/calculate_sample.h"

#include <limits>
#include <mutex>

namespace vlink {

// CalculateSample::Tracking
void CalculateSample::Tracking::set_enabled(bool enable) {
  std::lock_guard lock(mtx_);

  if (enabled_.exchange(enable, std::memory_order_release) != enable && receiver_) {
    receiver_->update_users(enable);
  }
}

bool CalculateSample::Tracking::is_enabled() const noexcept { return enabled_.load(std::memory_order_acquire); }

void CalculateSample::Tracking::set_receiver(CalculateSample* receiver) {
  std::lock_guard lock(mtx_);

  if (is_enabled() && receiver_ != receiver) {
    if (receiver_) {
      receiver_->update_users(false);
    }

    if (receiver) {
      receiver->update_users(true);
    }
  }

  receiver_ = receiver;
}

// CalculateSample
CalculateSample::CalculateSample(bool enabled) noexcept : users_(enabled ? 1U : 0U), direct_enabled_(enabled) {}

CalculateSample::~CalculateSample() noexcept = default;

void CalculateSample::update(uint64_t seq, uint64_t guid) noexcept {
  static constexpr uint64_t kMaxLossDiff = std::numeric_limits<uint32_t>::max();

  std::lock_guard lock(mtx_);

  if VUNLIKELY (!is_enabled()) {
    return;
  }

  auto& number = number_map_[guid];

  if VUNLIKELY (number.expected == 0) {
    ++number.total;
  } else if VUNLIKELY (seq < number.expected || seq - number.expected > kMaxLossDiff) {
    number.total = 1;
    number.lost = 0;
  } else {
    const auto gap = seq - number.expected;
    number.total += gap + 1;
    number.lost += gap;
  }

  number.expected = seq + 1;
}

void CalculateSample::reset_sequence() noexcept {
  std::lock_guard lock(mtx_);
  reset_sequence_locked();
}

void CalculateSample::set_enabled(bool enable) noexcept {
  std::lock_guard lock(mtx_);

  if (direct_enabled_ != enable) {
    direct_enabled_ = enable;
    update_users_locked(enable);
  }
}

bool CalculateSample::is_enabled() const noexcept { return users_.load(std::memory_order_acquire) != 0U; }

SampleLostInfo CalculateSample::get_info() const noexcept {
  std::shared_lock lock(mtx_);
  SampleLostInfo info;

  for (const auto& [guid, number] : number_map_) {
    info.total += number.total;
    info.lost += number.lost;
  }

  return info;
}

void CalculateSample::update_users(bool enable) noexcept {
  std::lock_guard lock(mtx_);
  update_users_locked(enable);
}

void CalculateSample::update_users_locked(bool enable) noexcept {
  const auto users = users_.load(std::memory_order_relaxed);
  users_.store(enable ? users + 1U : users - 1U, std::memory_order_release);

  if (!enable && users == 1U) {
    reset_sequence_locked();
  }
}

void CalculateSample::reset_sequence_locked() noexcept {
  for (auto& [guid, number] : number_map_) {
    number.expected = 0;
  }
}

}  // namespace vlink
