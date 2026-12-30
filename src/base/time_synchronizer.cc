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

#include "./base/time_synchronizer.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>

#include "./base/memory_pool.h"
#include "./base/spin_lock.h"

namespace vlink {

// TimeSyncRingEntry
struct TimeSyncRingEntry final {
  uint64_t timestamp{0U};
  void* slot{nullptr};
};

// TimeSyncChannelQueue
struct TimeSyncChannelQueue final {
  size_t head{0U};
  size_t count{0U};
};

// TimeSyncCandidate
struct TimeSyncCandidate final {
  size_t a_idx{0U};
  uint64_t a_ts{0U};
  uint64_t b_ts{0U};
  bool has_b{false};
};

template <typename ImplT>
[[nodiscard]] static TimeSyncRingEntry& ring_entry_at(ImplT& impl, size_t channel, size_t logical_index) noexcept {
  const auto& q = impl.queues[channel];
  const size_t offset = (q.head + logical_index) & impl.ring_mask;
  return impl.entries[(channel << impl.ring_shift) + offset];
}

template <typename ImplT>
static void pop_ring_front(ImplT& impl, size_t channel) noexcept {
  auto& q = impl.queues[channel];
  q.head = (q.head + 1U) & impl.ring_mask;
  --q.count;

  if (q.count == 0U) {
    --impl.non_empty_count;
  }
}

template <typename ImplT, typename PlanT>
static void evict_ring_prefix(ImplT& impl, size_t channel, size_t count, PlanT& plan) {
  if (count == 0U) {
    return;
  }

  plan.reserve_evicted(plan.evicted_count + count);
  auto& q = impl.queues[channel];

  for (size_t k = 0U; k < count; ++k) {
    plan.add_evicted(channel, ring_entry_at(impl, channel, k).slot);
  }

  q.head = (q.head + count) & impl.ring_mask;
  q.count -= count;

  if (q.count == 0U) {
    --impl.non_empty_count;
  }

  impl.stats.dropped += count;
}

template <typename ImplT>
static void insert_ring_ordered(ImplT& impl, size_t channel, uint64_t timestamp_ns, void* slot) noexcept {
  auto& q = impl.queues[channel];
  const bool was_empty = (q.count == 0U);

  if VLIKELY (was_empty || timestamp_ns >= ring_entry_at(impl, channel, q.count - 1U).timestamp) {
    ring_entry_at(impl, channel, q.count) = TimeSyncRingEntry{timestamp_ns, slot};
    ++q.count;

    if (was_empty) {
      ++impl.non_empty_count;
    }

    return;
  }

  size_t pos = q.count;

  while (pos > 0U && ring_entry_at(impl, channel, pos - 1U).timestamp > timestamp_ns) {
    ring_entry_at(impl, channel, pos) = ring_entry_at(impl, channel, pos - 1U);
    --pos;
  }

  ring_entry_at(impl, channel, pos) = TimeSyncRingEntry{timestamp_ns, slot};
  ++q.count;
}

template <typename ImplT, typename PlanT>
static void emit_selected_ring_tuple(ImplT& impl, const size_t* indices, PlanT& plan) {
  const size_t n = impl.channel_count;
  size_t extra_evicted = 0U;

  for (size_t ch = 0U; ch < n; ++ch) {
    extra_evicted += indices[ch];
  }

  if (extra_evicted > 0U) {
    plan.reserve_evicted(plan.evicted_count + extra_evicted);
  }

  const size_t tuple_index = plan.matched_tuples;
  plan.begin_tuple(n);

  for (size_t ch = 0U; ch < n; ++ch) {
    evict_ring_prefix(impl, ch, indices[ch], plan);
  }

  for (size_t ch = 0U; ch < n; ++ch) {
    void* matched_slot = ring_entry_at(impl, ch, 0U).slot;
    pop_ring_front(impl, ch);
    plan.set_tuple_slot(n, tuple_index, ch, matched_slot);
  }

  ++impl.stats.matched;
}

static bool candidate_precedes(const TimeSyncCandidate* candidates, size_t lhs, size_t rhs) noexcept {
  if (candidates[lhs].a_ts != candidates[rhs].a_ts) {
    return candidates[lhs].a_ts < candidates[rhs].a_ts;
  }

  if (candidates[lhs].has_b != candidates[rhs].has_b) {
    return !candidates[lhs].has_b;
  }

  return lhs < rhs;
}

template <typename ImplT, typename PlanT>
static void match_exact_impl(ImplT& impl, PlanT& plan) {
  const size_t n = impl.channel_count;
  size_t* cursors = impl.scratch_indices;

  while (impl.non_empty_count == n) {
    uint64_t min_head = ring_entry_at(impl, 0U, 0U).timestamp;
    uint64_t max_head = min_head;

    for (size_t ch = 1U; ch < n; ++ch) {
      const uint64_t ts = ring_entry_at(impl, ch, 0U).timestamp;

      if (ts < min_head) {
        min_head = ts;
      }

      if (ts > max_head) {
        max_head = ts;
      }
    }

    std::fill_n(cursors, n, 0U);

    if VLIKELY (min_head == max_head) {
      emit_selected_ring_tuple(impl, cursors, plan);
      continue;
    }

    uint64_t target = max_head;

    for (;;) {
      bool all_equal = true;

      for (size_t ch = 0U; ch < n; ++ch) {
        const size_t q_count = impl.queues[ch].count;

        while (cursors[ch] < q_count && ring_entry_at(impl, ch, cursors[ch]).timestamp < target) {
          ++cursors[ch];
        }

        if (cursors[ch] == q_count) {
          return;
        }

        const uint64_t cur_ts = ring_entry_at(impl, ch, cursors[ch]).timestamp;

        if (cur_ts > target) {
          target = cur_ts;
          all_equal = false;
        }
      }

      if (all_equal) {
        break;
      }
    }

    emit_selected_ring_tuple(impl, cursors, plan);
  }
}

template <typename ImplT, typename PlanT>
static bool match_approximate_once_impl(ImplT& impl, bool allow_incomplete, PlanT& plan, size_t full_channel = SIZE_MAX,
                                        uint64_t incoming_ts = 0U) {
  const size_t n = impl.channel_count;
  const uint64_t max_interval = impl.max_interval_ns.load(std::memory_order_acquire);
  TimeSyncCandidate* candidates = impl.scratch_candidates;
  size_t* order = impl.scratch_order;
  size_t* chosen = impl.scratch_indices;

  while (impl.non_empty_count == n) {
    size_t pivot_ch = 0U;
    uint64_t pivot_ts = ring_entry_at(impl, 0U, 0U).timestamp;

    for (size_t ch = 1U; ch < n; ++ch) {
      const uint64_t ts = ring_entry_at(impl, ch, 0U).timestamp;

      if (ts > pivot_ts) {
        pivot_ts = ts;
        pivot_ch = ch;
      }
    }

    if (max_interval > 0U && pivot_ts > max_interval) {
      const uint64_t min_valid_ts = pivot_ts - max_interval;
      bool pivot_advanced = false;

      for (size_t ch = 0U; ch < n; ++ch) {
        const size_t q_count = impl.queues[ch].count;
        size_t drop_count = 0U;

        while (drop_count < q_count && ring_entry_at(impl, ch, drop_count).timestamp < min_valid_ts) {
          ++drop_count;
        }

        if (drop_count > 0U) {
          evict_ring_prefix(impl, ch, drop_count, plan);

          if (drop_count < q_count && ring_entry_at(impl, ch, 0U).timestamp > pivot_ts) {
            pivot_advanced = true;
          }
        }
      }

      if (impl.non_empty_count != n) {
        return false;
      }

      if (pivot_advanced) {
        continue;
      }
    }

    for (size_t ch = 0U; ch < n; ++ch) {
      order[ch] = ch;

      if (ch == pivot_ch) {
        candidates[ch] = TimeSyncCandidate{0U, pivot_ts, 0U, false};
        continue;
      }

      const size_t q_count = impl.queues[ch].count;
      size_t a_idx = 0U;

      while (a_idx + 1U < q_count && ring_entry_at(impl, ch, a_idx + 1U).timestamp <= pivot_ts) {
        ++a_idx;
      }

      const uint64_t a_ts = ring_entry_at(impl, ch, a_idx).timestamp;

      if (a_idx + 1U < q_count) {
        candidates[ch] = TimeSyncCandidate{a_idx, a_ts, ring_entry_at(impl, ch, a_idx + 1U).timestamp, true};
      } else {
        candidates[ch] = TimeSyncCandidate{a_idx, a_ts, 0U, false};

        if (a_ts < pivot_ts && !allow_incomplete) {
          const uint64_t lower_bound = impl.lower_bounds[ch];
          const uint64_t gap = pivot_ts - a_ts;

          if (lower_bound == 0U || gap > (lower_bound >> 1U)) {
            return false;
          }
        }
      }
    }

    if VUNLIKELY (full_channel < n) {
      auto& candidate = candidates[full_channel];
      const auto head = ring_entry_at(impl, full_channel, 0U).timestamp;

      if (impl.queues[full_channel].count < impl.queue_size || candidate.a_ts != head || incoming_ts <= pivot_ts) {
        return false;
      }

      if (!candidate.has_b || incoming_ts < candidate.b_ts) {
        candidate.b_ts = incoming_ts;
        candidate.has_b = true;
      }
    }

    std::sort(order, order + n,
              [candidates](size_t lhs, size_t rhs) { return candidate_precedes(candidates, lhs, rhs); });

    uint64_t cur_max = pivot_ts;
    uint64_t best_span = std::numeric_limits<uint64_t>::max();
    size_t best_upgrades = 0U;

    for (size_t k = 0U; k < n; ++k) {
      const auto& cur = candidates[order[k]];
      const uint64_t span = cur_max - cur.a_ts;

      if (span < best_span) {
        best_span = span;
        best_upgrades = k;
      }

      if (!cur.has_b) {
        break;
      }

      if (cur.b_ts > cur_max) {
        cur_max = cur.b_ts;
      }
    }

    for (size_t k = 0U; k < n; ++k) {
      const size_t ch = order[k];

      if VUNLIKELY (ch == full_channel && k < best_upgrades) {
        return false;
      }

      size_t index = candidates[ch].a_idx + (k < best_upgrades ? 1U : 0U);

      while (index > 0U && ring_entry_at(impl, ch, index - 1U).timestamp == ring_entry_at(impl, ch, index).timestamp) {
        --index;
      }

      chosen[ch] = index;
    }

    emit_selected_ring_tuple(impl, chosen, plan);
    return true;
  }

  return false;
}

// TimeSynchronizerBase::Impl
struct TimeSynchronizerBase::Impl final {
  SpinLock mtx;
  Policy policy{kPolicyApproximate};
  size_t channel_count{0U};
  size_t queue_size{0U};
  size_t ring_shift{0U};
  size_t ring_mask{0U};
  size_t non_empty_count{0U};
  std::atomic<uint64_t> max_interval_ns{0U};
  Stats stats;
  TimeSyncChannelQueue* queues{nullptr};
  uint64_t* lower_bounds{nullptr};
  TimeSyncCandidate* scratch_candidates{nullptr};
  size_t* scratch_order{nullptr};
  size_t* scratch_indices{nullptr};
  TimeSyncChannelQueue inline_queues[kInlineChannels]{};
  uint64_t inline_lower_bounds[kInlineChannels]{};
  TimeSyncCandidate inline_candidates[kInlineChannels]{};
  size_t inline_order[kInlineChannels]{};
  size_t inline_indices[kInlineChannels]{};
  std::unique_ptr<TimeSyncRingEntry[]> entries;
  std::unique_ptr<TimeSyncChannelQueue[]> heap_queues;
  std::unique_ptr<uint64_t[]> heap_lower_bounds;
  std::unique_ptr<TimeSyncCandidate[]> heap_candidates;
  std::unique_ptr<size_t[]> heap_order;
  std::unique_ptr<size_t[]> heap_indices;
};

// TimeSynchronizerBase::Config
TimeSynchronizerBase::Config::Config() noexcept = default;

TimeSynchronizerBase::Config::Config(Policy _policy, size_t _queue_size, uint64_t _max_interval_ns) noexcept
    : policy(_policy), queue_size(_queue_size), max_interval_ns(_max_interval_ns) {}

template <typename T>
static void reserve_overflow(T*& storage, size_t& capacity, size_t needed, size_t live) {
  if (needed <= capacity) {
    return;
  }

  const size_t next_capacity = std::max(needed, capacity * 2U);
  auto& pool = MemoryPool::global_instance();
  auto* next = static_cast<T*>(pool.allocate(next_capacity * sizeof(T), alignof(T)));

  if VUNLIKELY (!next) {
    throw std::bad_alloc();
  }

  if (storage) {
    std::copy_n(storage, live, next);
    pool.deallocate(static_cast<void*>(storage), capacity * sizeof(T), alignof(T));
  }

  storage = next;
  capacity = next_capacity;
}

// TimeSynchronizerBase::DispatchPlan
void TimeSynchronizerBase::DispatchPlan::reserve_matched(size_t slot_capacity, size_t live_slots) {
  if (slot_capacity > kInlineMatchedSlots) {
    reserve_overflow(overflow_matched, matched_capacity, slot_capacity - kInlineMatchedSlots,
                     live_slots > kInlineMatchedSlots ? live_slots - kInlineMatchedSlots : 0U);
  }
}

void TimeSynchronizerBase::DispatchPlan::reserve_evicted(size_t slot_capacity) {
  if (slot_capacity > kInlineEvicted) {
    reserve_overflow(overflow_evicted, evicted_capacity, slot_capacity - kInlineEvicted,
                     evicted_count > kInlineEvicted ? evicted_count - kInlineEvicted : 0U);
  }
}

void TimeSynchronizerBase::DispatchPlan::begin_tuple(size_t channel_count) {
  const size_t live = matched_tuples * channel_count;
  reserve_matched(live + channel_count, live);
  ++matched_tuples;
}

void TimeSynchronizerBase::DispatchPlan::set_tuple_slot(size_t channel_count, size_t tuple_index, size_t channel,
                                                        void* slot) noexcept {
  const size_t idx = tuple_index * channel_count + channel;

  if VLIKELY (idx < kInlineMatchedSlots) {
    inline_matched[idx] = slot;
  } else {
    overflow_matched[idx - kInlineMatchedSlots] = slot;
  }
}

void TimeSynchronizerBase::DispatchPlan::add_evicted(size_t channel, void* slot) {
  if VLIKELY (evicted_count < kInlineEvicted) {
    inline_evicted[evicted_count] = EvictedSlot{channel, slot};
  } else {
    reserve_evicted(evicted_count + 1U);
    overflow_evicted[evicted_count - kInlineEvicted] = EvictedSlot{channel, slot};
  }

  ++evicted_count;
}

void TimeSynchronizerBase::DispatchPlan::release_overflow() const noexcept {
  if (overflow_matched != nullptr) {
    MemoryPool::global_instance().deallocate(static_cast<void*>(overflow_matched), matched_capacity * sizeof(void*),
                                             alignof(void*));
  }

  if (overflow_evicted != nullptr) {
    MemoryPool::global_instance().deallocate(overflow_evicted, evicted_capacity * sizeof(EvictedSlot),
                                             alignof(EvictedSlot));
  }
}

// TimeSynchronizerBase
TimeSynchronizerBase::Policy TimeSynchronizerBase::get_policy() const noexcept { return impl_->policy; }

size_t TimeSynchronizerBase::get_channel_count() const noexcept { return impl_->channel_count; }

size_t TimeSynchronizerBase::get_queue_size() const noexcept { return impl_->queue_size; }

uint64_t TimeSynchronizerBase::get_max_interval_ns() const noexcept {
  return impl_->max_interval_ns.load(std::memory_order_acquire);
}

void TimeSynchronizerBase::set_max_interval_ns(uint64_t max_interval_ns) noexcept {
  impl_->max_interval_ns.store(max_interval_ns, std::memory_order_release);
}

void TimeSynchronizerBase::set_inter_message_lower_bound(size_t channel, uint64_t lower_bound_ns) {
  if VUNLIKELY (channel >= impl_->channel_count) {
    throw_invalid_channel_range();
  }

  SpinLockGuard guard(impl_->mtx);
  impl_->lower_bounds[channel] = lower_bound_ns;
}

uint64_t TimeSynchronizerBase::get_inter_message_lower_bound(size_t channel) const {
  if VUNLIKELY (channel >= impl_->channel_count) {
    throw_invalid_channel_range();
  }

  SpinLockGuard guard(impl_->mtx);
  return impl_->lower_bounds[channel];
}

size_t TimeSynchronizerBase::size(size_t channel) const {
  if VUNLIKELY (channel >= impl_->channel_count) {
    throw_invalid_channel_range();
  }

  SpinLockGuard guard(impl_->mtx);
  return impl_->queues[channel].count;
}

bool TimeSynchronizerBase::empty() const noexcept {
  SpinLockGuard guard(impl_->mtx);
  return impl_->non_empty_count == 0U;
}

TimeSynchronizerBase::Stats TimeSynchronizerBase::get_stats() const noexcept {
  SpinLockGuard guard(impl_->mtx);
  return impl_->stats;
}

void TimeSynchronizerBase::reset_stats() noexcept {
  SpinLockGuard guard(impl_->mtx);
  impl_->stats = {};
}

TimeSynchronizerBase::TimeSynchronizerBase(size_t channel_count, const Config& config)
    : impl_(std::make_unique<Impl>()) {
  if VUNLIKELY (channel_count < 2U) {
    throw std::invalid_argument("TimeSynchronizer channel_count must be at least 2");
  }

  if VUNLIKELY (config.queue_size == 0U) {
    throw std::invalid_argument("TimeSynchronizer queue_size must be at least 1");
  }

  if VUNLIKELY (config.policy != kPolicyExact && config.policy != kPolicyApproximate) {
    throw std::invalid_argument("TimeSynchronizer policy is invalid");
  }

  size_t shift = 0U;
  size_t ring_stride = 1U;
  static constexpr size_t kHighBit = static_cast<size_t>(1U) << (sizeof(size_t) * 8U - 1U);

  while (ring_stride < config.queue_size) {
    if VUNLIKELY ((ring_stride & kHighBit) != 0U) {
      throw std::invalid_argument("TimeSynchronizer capacity overflow");
    }

    ring_stride <<= 1U;
    ++shift;
  }

  if VUNLIKELY (channel_count > std::numeric_limits<size_t>::max() / ring_stride) {
    throw std::invalid_argument("TimeSynchronizer capacity overflow");
  }

  (void)MemoryPool::global_instance();

  impl_->policy = config.policy;
  impl_->channel_count = channel_count;
  impl_->queue_size = config.queue_size;
  impl_->ring_shift = shift;
  impl_->ring_mask = ring_stride - 1U;
  impl_->max_interval_ns.store(config.max_interval_ns, std::memory_order_relaxed);
  impl_->entries = std::make_unique<TimeSyncRingEntry[]>(channel_count << shift);

  if VLIKELY (channel_count <= kInlineChannels) {
    impl_->queues = impl_->inline_queues;
    impl_->lower_bounds = impl_->inline_lower_bounds;
    impl_->scratch_candidates = impl_->inline_candidates;
    impl_->scratch_order = impl_->inline_order;
    impl_->scratch_indices = impl_->inline_indices;
  } else {
    impl_->heap_queues = std::make_unique<TimeSyncChannelQueue[]>(channel_count);
    impl_->heap_lower_bounds = std::make_unique<uint64_t[]>(channel_count);
    impl_->heap_indices = std::make_unique<size_t[]>(channel_count);
    impl_->queues = impl_->heap_queues.get();
    impl_->lower_bounds = impl_->heap_lower_bounds.get();
    impl_->scratch_indices = impl_->heap_indices.get();

    if (config.policy == kPolicyApproximate) {
      impl_->heap_candidates = std::make_unique<TimeSyncCandidate[]>(channel_count);
      impl_->heap_order = std::make_unique<size_t[]>(channel_count);
      impl_->scratch_candidates = impl_->heap_candidates.get();
      impl_->scratch_order = impl_->heap_order.get();
    }
  }
}

TimeSynchronizerBase::~TimeSynchronizerBase() noexcept = default;

void TimeSynchronizerBase::push_slot(size_t channel, uint64_t timestamp_ns, void* slot, DispatchPlan& plan) {
  bool slot_transferred = false;

  try {
    SpinLockGuard guard(impl_->mtx);
    auto& q = impl_->queues[channel];

    if VUNLIKELY (q.count == impl_->queue_size) {
      const auto head = ring_entry_at(*impl_, channel, 0U).timestamp;

      if VUNLIKELY (timestamp_ns < head) {
        plan.add_evicted(channel, slot);
        slot_transferred = true;
        ++impl_->stats.dropped;
        return;
      }

      if (impl_->policy == kPolicyApproximate && impl_->non_empty_count == impl_->channel_count) {
        (void)match_approximate_once_impl(*impl_, true, plan, channel, timestamp_ns);
      }

      if (q.count == impl_->queue_size) {
        evict_ring_prefix(*impl_, channel, 1U, plan);
      }
    }

    insert_ring_ordered(*impl_, channel, timestamp_ns, slot);
    slot_transferred = true;

    if (impl_->non_empty_count < impl_->channel_count) {
      return;
    }

    if (impl_->policy == kPolicyExact) {
      match_exact_impl(*impl_, plan);
    } else {
      while (match_approximate_once_impl(*impl_, false, plan)) {
      }
    }
  } catch (const std::exception&) {
    if (!slot_transferred && plan.evicted_count < kInlineEvicted) {
      plan.inline_evicted[plan.evicted_count] = EvictedSlot{channel, slot};
      ++plan.evicted_count;
    }

    throw;
  }
}

void TimeSynchronizerBase::flush_slots(DispatchPlan& plan) {
  const size_t total_cap = impl_->channel_count * impl_->queue_size;

  plan.reserve_matched(total_cap, 0U);
  plan.reserve_evicted(total_cap);

  SpinLockGuard guard(impl_->mtx);

  if (impl_->non_empty_count < impl_->channel_count) {
    return;
  }

  if (impl_->policy == kPolicyExact) {
    match_exact_impl(*impl_, plan);
  } else {
    while (match_approximate_once_impl(*impl_, true, plan)) {
    }
  }
}

void TimeSynchronizerBase::clear_slots(DispatchPlan& plan) noexcept {
  SpinLockGuard guard(impl_->mtx);

  for (size_t ch = 0U; ch < impl_->channel_count; ++ch) {
    auto& q = impl_->queues[ch];

    while (q.count > 0U && plan.evicted_count < kInlineEvicted) {
      void* evicted = ring_entry_at(*impl_, ch, 0U).slot;
      pop_ring_front(*impl_, ch);
      plan.add_evicted(ch, evicted);
    }

    if (q.count == 0U) {
      q.head = 0U;
    }

    if VUNLIKELY (plan.evicted_count >= kInlineEvicted) {
      break;
    }
  }
}

void TimeSynchronizerBase::throw_invalid_channel_range() {
  throw std::out_of_range("TimeSynchronizer channel index out of range");
}

}  // namespace vlink
