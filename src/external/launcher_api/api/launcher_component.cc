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

#include <vlink/external/launcher/component.h>
//
#include <vlink/base/condition_variable.h>
#include <vlink/base/logger.h>
#include <vlink/base/macros.h>
#include <vlink/base/memory_resource.h>
//
#include <atomic>
#include <chrono>
#include <exception>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

namespace vlink {

static constexpr size_t kComponentMaxDrainBatch = 8U;

struct LauncherComponentBase::StrandState final {
  LauncherComponentBase* owner{nullptr};
  LauncherContext* ctx{nullptr};
  uint16_t priority{MessageLoop::kNormalPriority};
  bool latest_only{false};
  size_t capacity{64U};

  std::atomic<bool> active{true};
  std::atomic<uint32_t> aux_ready_mask{0U};

  std::mutex aux_mtx;
  std::vector<std::shared_ptr<const void>> aux_latest;

  std::mutex mtx;
  ConditionVariable cv;
  bool armed{false};
  std::thread::id running_tid;
  size_t head{0U};
  size_t count{0U};
};

struct LauncherComponentBase::Impl final {
  std::vector<std::string> default_channels;
  std::vector<std::string> resolved_channels;
  size_t channel_count{1U};
  uint16_t dispatch_priority{MessageLoop::kNoPriority};
  bool latest_only{false};
  size_t max_queue_size{64U};
  LauncherContext* ctx{nullptr};
  bool component_started{false};
  std::atomic<uint64_t> processed_count{0};
  std::atomic<uint64_t> dropped_count{0};

  mutable std::mutex state_mtx;
  std::shared_ptr<StrandState> strand;
};

struct ComponentDrainRunner final {
  std::shared_ptr<LauncherComponentBase::StrandState> state;
  bool ran{false};

  explicit ComponentDrainRunner(std::shared_ptr<LauncherComponentBase::StrandState> st) noexcept
      : state(std::move(st)) {}

  ComponentDrainRunner(ComponentDrainRunner&& other) noexcept : state(std::move(other.state)), ran(other.ran) {
    other.ran = true;
  }

  ComponentDrainRunner& operator=(ComponentDrainRunner&& other) noexcept {
    if (this != &other) {
      release_unrun();
      state = std::move(other.state);
      ran = other.ran;
      other.ran = true;
    }

    return *this;
  }

  ComponentDrainRunner(const ComponentDrainRunner&) = delete;

  ComponentDrainRunner& operator=(const ComponentDrainRunner&) = delete;

  void release_unrun() noexcept {
    if (!ran && state) {
      auto st = std::move(state);
      LauncherComponentBase::drop_pending_in_strand(st);
    }
  }

  ~ComponentDrainRunner() { release_unrun(); }

  void operator()() {
    ran = true;

    if VUNLIKELY (!state) {
      return;
    }

    LauncherComponentBase::drain_batch(state);
  }
};

LauncherComponentBase::~LauncherComponentBase() = default;

bool LauncherComponentBase::on_init(LauncherContext& ctx) {
  impl_->ctx = &ctx;
  const size_t n = impl_->channel_count;
  const auto cfg_channels = ctx.get_strings("channels");

  if (!cfg_channels.empty()) {
    if VUNLIKELY (cfg_channels.size() != n) {
      VLOG_E("LauncherComponent[", ctx.name(), "]: Expected ", n, " channels, got ", cfg_channels.size());
      return false;
    }

    for (size_t i = 0; i < n; ++i) {
      impl_->resolved_channels[i] = ctx.resolve_url(cfg_channels[i]);
    }
  } else if (n == 1U) {
    const std::string single = ctx.get_string("channel", impl_->default_channels[0]);
    impl_->resolved_channels[0] = ctx.resolve_url(single);
  } else {
    for (size_t i = 0; i < n; ++i) {
      impl_->resolved_channels[i] = ctx.resolve_url(impl_->default_channels[i]);
    }
  }

  for (size_t i = 0; i < n; ++i) {
    if VUNLIKELY (impl_->resolved_channels[i].empty()) {
      VLOG_E("LauncherComponent[", ctx.name(), "]: Channel[", i, "] URL is empty.");
      return false;
    }
  }

  if (ctx.has_param("latest_only")) {
    impl_->latest_only = ctx.get_bool("latest_only", impl_->latest_only);
  }

  if (ctx.has_param("max_queue")) {
    const int64_t q = ctx.get_int("max_queue", static_cast<int64_t>(impl_->max_queue_size));

    if (q > 0 && static_cast<uint64_t>(q) <= static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
      impl_->max_queue_size = static_cast<size_t>(q);
    }
  }

  on_channels_resolved(impl_->resolved_channels);
  return on_component_init(ctx);
}

bool LauncherComponentBase::on_start(LauncherContext& ctx) {
  impl_->ctx = &ctx;
  impl_->processed_count.store(0U, std::memory_order_relaxed);
  impl_->dropped_count.store(0U, std::memory_order_relaxed);
  const uint16_t eff_prio =
      (impl_->dispatch_priority == MessageLoop::kNoPriority) ? ctx.priority() : impl_->dispatch_priority;

  auto st = MemoryResource::make_shared<StrandState>();
  st->owner = this;
  st->ctx = &ctx;
  st->priority = eff_prio;
  st->latest_only = impl_->latest_only;
  st->capacity = impl_->latest_only ? 1U : impl_->max_queue_size;
  st->aux_latest.resize((impl_->channel_count > 1U) ? (impl_->channel_count - 1U) : 0U);

  init_ring(st->capacity);

  {
    std::lock_guard lock(impl_->state_mtx);
    impl_->strand = st;
  }

  if (!on_component_start(ctx)) {
    (void)teardown_strand();
    return false;
  }

  impl_->component_started = true;
  bool sub_ok = false;

  try {
    sub_ok = setup_subscribers(st);
  } catch (const std::exception& ex) {
    VLOG_E("LauncherComponent[", ctx.name(), "]: setup_subscribers threw: ", ex.what());
    sub_ok = false;
  }

  if (!sub_ok) {
    (void)teardown_strand();
    impl_->component_started = false;

    try {
      on_component_stop(ctx);
    } catch (const std::exception& ex) {
      VLOG_E("LauncherComponent[", ctx.name(), "]: rollback on_component_stop threw: ", ex.what());
    }

    return false;
  }

  return true;
}

void LauncherComponentBase::on_stop(LauncherContext& ctx) {
  const bool drained = teardown_strand();

  if (impl_->component_started) {
    impl_->component_started = false;

    try {
      on_component_stop(ctx);
    } catch (const std::exception& ex) {
      VLOG_E("LauncherComponent[", ctx.name(), "]: on_component_stop threw: ", ex.what());
    }
  }

  if (drained) {
    impl_->ctx = nullptr;
  }
}

const std::string& LauncherComponentBase::channel_url(size_t index) const noexcept {
  return impl_->resolved_channels[index];
}

uint64_t LauncherComponentBase::processed_count() const noexcept {
  return impl_->processed_count.load(std::memory_order_relaxed);
}

uint64_t LauncherComponentBase::dropped_count() const noexcept {
  return impl_->dropped_count.load(std::memory_order_relaxed);
}

LauncherComponentBase::LauncherComponentBase(std::vector<std::string> default_channels, uint16_t dispatch_priority,
                                             bool latest_only, size_t max_queue_size)
    : impl_(std::make_unique<Impl>()) {
  impl_->channel_count = default_channels.empty() ? 1U : default_channels.size();
  impl_->default_channels = std::move(default_channels);
  impl_->resolved_channels.resize(impl_->channel_count);
  impl_->dispatch_priority = dispatch_priority;
  impl_->latest_only = latest_only;
  impl_->max_queue_size = (max_queue_size > 0U) ? max_queue_size : 1U;
}

bool LauncherComponentBase::on_component_init(LauncherContext& ctx) {
  (void)ctx;
  return true;
}

bool LauncherComponentBase::on_component_start(LauncherContext& ctx) {
  (void)ctx;
  return true;
}

void LauncherComponentBase::on_component_stop(LauncherContext& ctx) { (void)ctx; }

void LauncherComponentBase::on_channels_resolved(const std::vector<std::string>& channels) { (void)channels; }

LauncherContext* LauncherComponentBase::context_ptr() const noexcept { return impl_->ctx; }

void LauncherComponentBase::log_subscriber_error(std::string_view stage, std::string_view url) const {
  const std::string_view name = (impl_->ctx != nullptr) ? std::string_view(impl_->ctx->name()) : "unknown";
  VLOG_E("LauncherComponent[", name, "]: ", stage, " ", url);
}

bool LauncherComponentBase::is_strand_active(const std::shared_ptr<StrandState>& st) noexcept {
  return st != nullptr && st->active.load(std::memory_order_acquire);
}

void LauncherComponentBase::store_aux_sample(const std::shared_ptr<StrandState>& st, size_t aux_idx,
                                             std::shared_ptr<const void> sample) noexcept {
  if VUNLIKELY (!st || !st->active.load(std::memory_order_acquire)) {
    return;
  }

  std::shared_ptr<const void> old_snap;

  {
    std::lock_guard alock(st->aux_mtx);

    if VUNLIKELY (!st->active.load(std::memory_order_acquire) || aux_idx >= st->aux_latest.size()) {
      return;
    }

    old_snap = std::exchange(st->aux_latest[aux_idx], std::move(sample));
  }

  (void)st->aux_ready_mask.fetch_or(uint32_t{1} << aux_idx, std::memory_order_release);
}

bool LauncherComponentBase::capture_aux_samples(const std::shared_ptr<StrandState>& st, uint32_t required_mask,
                                                std::shared_ptr<const void>* out_slots, size_t aux_count) noexcept {
  if VUNLIKELY (!st || !st->active.load(std::memory_order_acquire)) {
    return false;
  }

  if (aux_count == 0U) {
    return true;
  }

  if VUNLIKELY (st->aux_ready_mask.load(std::memory_order_acquire) != required_mask) {
    return false;
  }

  std::lock_guard alock(st->aux_mtx);

  if VUNLIKELY (!st->active.load(std::memory_order_acquire) || st->aux_latest.size() < aux_count) {
    return false;
  }

  for (size_t i = 0; i < aux_count; ++i) {
    out_slots[i] = st->aux_latest[i];
  }

  return true;
}

void LauncherComponentBase::enqueue_primary(const std::shared_ptr<StrandState>& st, void* user_data,
                                            SlotWriteFn write_fn) {
  if VUNLIKELY (!st || write_fn == nullptr) {
    return;
  }

  bool should_post = false;
  LauncherContext* post_ctx = nullptr;
  uint16_t post_prio = MessageLoop::kNormalPriority;

  {
    std::lock_guard lock(st->mtx);

    if VUNLIKELY (!st->active.load(std::memory_order_acquire) || st->owner == nullptr || st->ctx == nullptr) {
      return;
    }

    size_t target_slot = 0U;
    bool overwrite = false;

    if (st->latest_only) {
      if (st->count > 0U) {
        overwrite = true;
        st->owner->impl_->dropped_count.fetch_add(1U, std::memory_order_relaxed);
      }

      target_slot = 0U;
      st->head = 0U;
      st->count = 1U;
    } else if VUNLIKELY (st->count >= st->capacity) {
      target_slot = st->head;
      overwrite = true;
      st->head = (st->head + 1U) % st->capacity;
      st->owner->impl_->dropped_count.fetch_add(1U, std::memory_order_relaxed);
    } else {
      target_slot = (st->head + st->count) % st->capacity;
      ++st->count;
    }

    write_fn(user_data, target_slot, overwrite);

    if (!st->armed) {
      st->armed = true;
      should_post = true;
      post_ctx = st->ctx;
      post_prio = st->priority;
    }
  }

  if (should_post) {
    (void)post_ctx->post(ComponentDrainRunner(st), post_prio);
  }
}

bool LauncherComponentBase::teardown_strand(bool wait_forever) {
  std::shared_ptr<StrandState> st;

  {
    std::lock_guard lock(impl_->state_mtx);
    st = impl_->strand;
  }

  if (st) {
    st->active.store(false, std::memory_order_release);
    std::shared_ptr<void> discarded;

    {
      std::lock_guard lock(st->mtx);

      if (st->count > 0U) {
        impl_->dropped_count.fetch_add(st->count, std::memory_order_relaxed);
        discarded = detach_ring_locked(st->head, st->count, st->capacity);
        st->head = 0U;
        st->count = 0U;
      }
    }
  }

  reset_subscribers();

  if (st) {
    std::vector<std::shared_ptr<const void>> old_aux;

    {
      std::lock_guard alock(st->aux_mtx);
      old_aux.swap(st->aux_latest);
    }
  }

  bool drained = true;

  if (st) {
    std::unique_lock lock(st->mtx);
    const bool single_thread_loop =
        (st->ctx != nullptr && st->ctx->scheduler().config().mode != LauncherScheduler::Mode::kMulti &&
         st->ctx->loop().is_in_same_thread());
    const bool same_running_thread = (st->running_tid == std::this_thread::get_id());

    if (st->armed && !single_thread_loop && !same_running_thread) {
      if (wait_forever) {
        st->cv.wait(lock, [&st]() { return !st->armed; });
        drained = true;
      } else {
        drained = st->cv.wait_for(lock, std::chrono::milliseconds(2000), [&st]() { return !st->armed; });

        if VUNLIKELY (!drained) {
          VLOG_W("LauncherComponent: Teardown drain timed out after 2000ms.");
        }
      }
    }

    if (drained && !same_running_thread && (!single_thread_loop || !st->armed)) {
      st->owner = nullptr;
      st->ctx = nullptr;
    }

    std::lock_guard slock(impl_->state_mtx);
    impl_->strand.reset();
  }

  return drained;
}

void LauncherComponentBase::drop_pending_in_strand(const std::shared_ptr<StrandState>& st) noexcept {
  if VUNLIKELY (!st) {
    return;
  }

  std::shared_ptr<void> discarded;

  {
    std::lock_guard lock(st->mtx);

    if (st->count > 0U && st->owner != nullptr) {
      st->owner->impl_->dropped_count.fetch_add(st->count, std::memory_order_relaxed);
      discarded = st->owner->detach_ring_locked(st->head, st->count, st->capacity);
      st->head = 0U;
      st->count = 0U;
    }

    st->armed = false;
    st->cv.notify_all();
  }
}

void LauncherComponentBase::drain_batch(const std::shared_ptr<StrandState>& st) {
  for (size_t batch = 0; batch < kComponentMaxDrainBatch; ++batch) {
    LauncherComponentBase* owner = nullptr;
    LauncherContext* ctx = nullptr;

    {
      std::lock_guard lock(st->mtx);

      if VUNLIKELY (!st->active.load(std::memory_order_acquire) || st->count == 0U || st->owner == nullptr ||
                    st->ctx == nullptr) {
        st->running_tid = std::thread::id{};
        st->armed = false;
        st->cv.notify_all();
        return;
      }

      const size_t slot = st->head;
      st->head = (st->head + 1U) % st->capacity;
      --st->count;
      owner = st->owner;
      ctx = st->ctx;
      st->running_tid = std::this_thread::get_id();
      owner->take_slot_locked(slot);
    }

    try {
      owner->invoke_active_slot(*ctx);
      owner->impl_->processed_count.fetch_add(1U, std::memory_order_relaxed);
    } catch (const std::exception& ex) {
      VLOG_E("LauncherComponent[", ctx->name(), "]: on_proc threw exception: ", ex.what());
    }

    owner->reset_active_slot();

    if (batch + 1U < kComponentMaxDrainBatch) {
      if VUNLIKELY (!st->active.load(std::memory_order_acquire) ||
                    ctx->cancellation_token().is_cancellation_requested()) {
        std::lock_guard lock(st->mtx);
        st->running_tid = std::thread::id{};
        st->armed = false;
        st->cv.notify_all();
        return;
      }
    }
  }

  bool repost = false;
  LauncherContext* post_ctx = nullptr;
  uint16_t post_prio = MessageLoop::kNormalPriority;

  {
    std::lock_guard lock(st->mtx);
    st->running_tid = std::thread::id{};

    if (st->active.load(std::memory_order_acquire) && st->count > 0U && st->ctx != nullptr &&
        !st->ctx->cancellation_token().is_cancellation_requested()) {
      repost = true;
      post_ctx = st->ctx;
      post_prio = st->priority;
    } else {
      st->armed = false;
      st->cv.notify_all();
    }
  }

  if (repost) {
    (void)post_ctx->post(ComponentDrainRunner(st), post_prio);
  }
}

}  // namespace vlink
