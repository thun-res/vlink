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
 * @file calculate_sample.h
 * @brief Per-publisher gap detection used to expose sample loss statistics to subscribers.
 *
 * @details
 * This is an internal implementation header used by the public subscriber / getter
 * templates and their backend @c NodeImpl classes; it is not part of the user API.
 * @c CalculateSample inspects the monotonic sequence numbers attached to incoming
 * frames and accumulates how many samples have been expected and how many have
 * been skipped, on a per-sender basis.
 *
 * @par Role
 * | Caller                                   | What it does with @c CalculateSample           |
 * | ---------------------------------------- | ---------------------------------------------- |
 * | @c SubscriberImpl / @c GetterImpl        | Reads counters from the receiving endpoint.    |
 * | Transport backend receive thread         | Calls @c update(seq, guid) for every frame.    |
 * | @c get_lost() / proxy / discovery layer  | Reads cumulative counters for reporting.       |
 *
 * @par Sizing summary
 * Counters are stored per GUID in a hash map, so memory grows linearly with the
 * number of observed senders.  Each entry contains three @c uint64_t values, and
 * the table is guarded by a @c std::shared_mutex so reads from multiple reader
 * threads do not contend with each other.
 *
 * @par Algorithm
 * - The first call for a GUID sets @c expected to @c seq + 1 and counts one sample.
 * - Subsequent in-order frames increment @c expected by one.
 * - When @c seq is ahead of @c expected by at most @c UINT32_MAX, the gap is
 *   added to @c lost and @c expected jumps to @c seq + 1.
 * - A gap strictly greater than @c UINT32_MAX is treated as a sender restart
 *   and the state is re-seeded with no extra loss recorded.
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

#include "../base/macros.h"
#include "./types.h"

namespace vlink {

/**
 * @class CalculateSample
 * @brief Tracks expected and lost sample counts grouped by sender GUID.
 *
 * @details
 * Nodes sharing a receiver share its counters.  The @c guid parameter of
 * @c update() keeps each sender's sequence numbers separate.
 */
class VLINK_EXPORT CalculateSample final {
 public:
  /**
   * @class Tracking
   * @brief Stores one node's tracking preference on a shared receiver.
   */
  class VLINK_EXPORT Tracking final {
   public:
    /**
     * @brief Changes this node's contribution to shared tracking.
     *
     * @param enable  @c true to request tracking, @c false to withdraw the request.
     */
    void set_enabled(bool enable);

    /**
     * @brief Returns whether this node requested tracking, even while detached.
     */
    [[nodiscard]] bool is_enabled() const noexcept;

    /**
     * @brief Transfers this node's tracking request to another receiver.
     *
     * @param receiver  Non-owning counter pointer.  Pass @c nullptr before releasing the receiver.
     */
    void set_receiver(CalculateSample* receiver);

   private:
    std::mutex mtx_;
    std::atomic_bool enabled_{false};
    CalculateSample* receiver_{nullptr};
  };

  /**
   * @brief Constructs an empty counter.
   *
   * @param enabled  Initial direct tracking state.  Shared receivers start with @c false.
   */
  explicit CalculateSample(bool enabled = true) noexcept;

  /**
   * @brief Releases all per-sender state.
   */
  ~CalculateSample() noexcept;

  /**
   * @brief Records a sequence number received from @p guid.
   *
   * @details
   * Updates the per-sender counters according to the algorithm described at file
   * scope.  Acquires the exclusive side of the shared mutex.
   *
   * @param seq   Sequence number reported by the transport.
   * @param guid  Sender identifier; pass @c 0 when there is exactly one source.
   */
  void update(uint64_t seq, uint64_t guid = 0) noexcept;

  /**
   * @brief Starts a new sequence for each sender without clearing cumulative counts.
   */
  void reset_sequence() noexcept;

  /**
   * @brief Changes direct tracking independently of shared tracking requests.
   *
   * @param enable  @c true to count samples even when no node requests tracking.
   */
  void set_enabled(bool enable) noexcept;

  /**
   * @brief Returns whether direct tracking or any shared tracking request is active.
   */
  [[nodiscard]] bool is_enabled() const noexcept;

  /**
   * @brief Returns a consistent snapshot of expected and lost samples across all senders.
   */
  [[nodiscard]] SampleLostInfo get_info() const noexcept;

 private:
  struct Number final {
    uint64_t total{0};
    uint64_t expected{0};
    uint64_t lost{0};
  };

  void update_users(bool enable) noexcept;

  void update_users_locked(bool enable) noexcept;

  void reset_sequence_locked() noexcept;

  std::unordered_map<uint64_t, Number> number_map_;
  mutable std::shared_mutex mtx_;
  std::atomic_size_t users_{0U};
  bool direct_enabled_{false};

  VLINK_DISALLOW_COPY_AND_ASSIGN(CalculateSample)
};

}  // namespace vlink
