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
 * @file producer_guard.h
 * @brief Internal producer tracking for @c MessageLoop and @c ThreadPool.
 *
 * @details
 * This private, non-installed header tracks producers during lock-free submissions.
 * Each dispatcher supplies its own shutdown and wake-up logic.
 *
 * @par Producer lifetime
 *
 * @verbatim
 *   +------------------+     +----------------------+     +--------------------+
 *   | Enter            |     | Submit               |     | Leave              |
 *   | Link guard       | --> | Retry as needed      | --> | Restore previous_  |
 *   | Increment count_ |     | Mark successful push |     | Decrement count_   |
 *   +------------------+     +----------------------+     +---------+----------+
 *                                                                   |
 *                                                                   v
 *                                                         finish_(last, pushed)
 * @endverbatim
 *
 * @par Nested submissions on one thread
 *
 * @verbatim
 *   Call order      A (outer)  -->  B  -->  A (inner)
 *
 *   Guard stack     current_ --> [ A ] --> [ B ] --> [ A ] --> nullptr
 *                                  |                   |
 *                                  +-- same counter ---+
 * @endverbatim
 *
 * The inner submission to A finds the outer guard through @c previous_ even though B
 * intervenes.  The dispatcher checks @c reentered() before waiting for a slot that
 * the outer submission may still hold.
 */

#pragma once

#include <atomic>
#include <utility>

#include "./base/macros.h"

namespace vlink {

/**
 * @class ProducerGuard
 * @brief Registers one active producer for the duration of a lock-free submission.
 *
 * @details
 * A guard stays active across retries.  Each specialization maintains a thread-local stack
 * of guards and identifies a queue by the address of its producer counter.  All submissions
 * to a given queue must use the same specialization.
 *
 * The counter updates use @c std::memory_order_seq_cst so the last producer and a dispatcher
 * waiting for producers to drain cannot both miss each other's state change.
 *
 * @tparam FinishT Callback invoked with @c last and @c pushed.  The first argument is @c true
 *                 when this producer decrements the count to zero.  Moving and invoking the
 *                 callback must not throw.
 *
 * @note Destroy guards in reverse construction order on the creating thread.  Release the
 *       guard before invoking log handlers that may wait for producers during shutdown.
 */
template <typename FinishT>
class ProducerGuard final {
 public:
  /**
   * @brief Pushes this guard onto the calling thread's stack and increments the producer count.
   *
   * @param count  Dispatcher's active producer counter.  Must outlive the guard.
   * @param finish Completion callback moved into the guard.
   */
  ProducerGuard(std::atomic_size_t& count, FinishT&& finish) noexcept;

  /**
   * @brief Restores the previous guard, decrements the counter, then invokes the completion callback.
   */
  ~ProducerGuard();

  /**
   * @brief Checks whether waiting for a slot could block an enclosing submission to the same queue.
   *
   * @return @c true if any earlier guard on this thread refers to the same producer counter.
   */
  [[nodiscard]] bool reentered() const noexcept;

  bool pushed{false};  ///< Set to @c true only after the task has been published to the queue.

 private:
  inline static thread_local const ProducerGuard* current_{nullptr};

  std::atomic_size_t& count_;
  const ProducerGuard* previous_{current_};
  FinishT finish_;

  VLINK_DISALLOW_COPY_AND_ASSIGN(ProducerGuard)
};

////////////////////////////////////////////////////////////////
/// Details
////////////////////////////////////////////////////////////////

template <typename FinishT>
inline ProducerGuard<FinishT>::ProducerGuard(std::atomic_size_t& count, FinishT&& finish) noexcept
    : count_(count), finish_(std::move(finish)) {
  current_ = this;
  count_.fetch_add(1U, std::memory_order_seq_cst);
}

template <typename FinishT>
inline ProducerGuard<FinishT>::~ProducerGuard() {
  current_ = previous_;
  const auto prev = count_.fetch_sub(1U, std::memory_order_seq_cst);
  finish_(prev == 1U, pushed);
}

template <typename FinishT>
inline bool ProducerGuard<FinishT>::reentered() const noexcept {
  for (auto* guard = previous_; guard != nullptr; guard = guard->previous_) {
    if (&guard->count_ == &count_) {
      return true;
    }
  }

  return false;
}

}  // namespace vlink
