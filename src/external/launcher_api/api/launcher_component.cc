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

#include <vlink/external/launcher/component.h>
//
#include <vlink/base/condition_variable.h>
#include <vlink/base/logger.h>
#include <vlink/base/macros.h>
#include <vlink/base/memory_resource.h>
#include <vlink/base/task_handle.h>
//
#include <atomic>
#include <chrono>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace vlink {

static constexpr size_t kComponentMaxDrainBatch = 8U;

// LauncherComponentBase::StrandState
struct LauncherComponentBase::StrandState final {
  LauncherComponentBase* owner{nullptr};
  LauncherContext* ctx{nullptr};
  CancellationToken token;
#ifdef VLINK_ENABLE_COROUTINE
  std::optional<LauncherRoutine> routine;
#endif
  std::shared_ptr<StrandState> successor;
  uint16_t priority{MessageLoop::kNormalPriority};
  bool latest_only{false};
  size_t capacity{64U};

  std::atomic<bool> active{true};
  std::atomic<uint64_t> processed_count{0U};
  std::atomic<uint64_t> dropped_count{0U};
  std::atomic<uint32_t> aux_ready_mask{0U};

  std::mutex aux_mtx;
  std::vector<std::shared_ptr<const void>> aux_latest;

  std::mutex mtx;
  ConditionVariable cv;
  bool armed{false};
  size_t reposting{0U};
  std::thread::id running_tid;
  size_t head{0U};
  size_t count{0U};

  [[nodiscard]] bool pending() const noexcept {
    return count > 0U && active.load(std::memory_order_acquire) && !token.is_cancellation_requested();
  }

  void process_batch() {
    std::unique_lock lock(mtx);

    for (size_t batch = 0; batch < kComponentMaxDrainBatch && pending(); ++batch) {
      const size_t slot = head;
      head = (head + 1U) % capacity;
      --count;

      try {
        owner->process_slot(*ctx, slot, lock);
        processed_count.fetch_add(1U, std::memory_order_relaxed);
      } catch (const std::exception& ex) {
        if (lock.owns_lock()) {
          lock.unlock();
        }

        VLOG_E("LauncherComponent[", ctx ? ctx->name() : "", "]: on_proc threw exception: ", ex.what());
      }

      lock.lock();
    }
  }
};

// LauncherComponentBase::Impl
struct LauncherComponentBase::Impl final {
  struct DrainRunner final {
    std::shared_ptr<StrandState> state;

    explicit DrainRunner(const std::shared_ptr<StrandState>& st) noexcept : state(st) {}

    DrainRunner(DrainRunner&&) noexcept = default;
    DrainRunner& operator=(DrainRunner&&) = delete;

    ~DrainRunner() {
      if VUNLIKELY (state) {
        drop_pending_in_strand(state);
      }
    }

    void operator()() {
      const auto st = std::move(state);
      drain_batch(st);
    }

    void post(LauncherContext& post_ctx) && {
#ifdef VLINK_ENABLE_COROUTINE
      if (state->routine) {
        if VLIKELY (state->routine->notify()) {
          state.reset();
        }

        return;
      }
#endif

      const auto priority = state->priority;

      if VUNLIKELY (post_ctx.loop().get_strategy() == MessageLoop::kBlockStrategy) {
        PostTaskOptions options;
        options.overflow_policy = TaskOverflowPolicy::kReject;
        (void)post_ctx.post_handle(std::move(*this), priority, options);
      } else {
        (void)post_ctx.post(std::move(*this), priority);
      }
    }
  };

  std::vector<std::string> default_channels;
  std::vector<std::string> resolved_channels;
  uint16_t dispatch_priority{MessageLoop::kNoPriority};
  bool latest_only{false};
  size_t max_queue_size{64U};
  LauncherContext* ctx{nullptr};
  bool component_started{false};

  mutable std::mutex state_mtx;
  std::shared_ptr<StrandState> strand;
};

// LauncherComponentBase
LauncherComponentBase::~LauncherComponentBase() = default;

bool LauncherComponentBase::on_init(LauncherContext& ctx) {
  impl_->ctx = &ctx;
  const size_t n = impl_->default_channels.size();

  if (ctx.has_param("channels")) {
    const auto cfg_channels = ctx.get_strings("channels");

    if VUNLIKELY (cfg_channels.size() != n) {
      CLOG_E("LauncherComponent[%s]: Expected %zu channels, got %zu", ctx.name().c_str(), n, cfg_channels.size());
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
      CLOG_E("LauncherComponent[%s]: Channel[%zu] URL is empty.", ctx.name().c_str(), i);
      return false;
    }
  }

  impl_->latest_only = ctx.get_bool("latest_only", impl_->latest_only);
  const int64_t q = ctx.get_int("max_queue", 0);

  if (q > 0 && static_cast<uint64_t>(q) <= static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
    impl_->max_queue_size = static_cast<size_t>(q);
  }

  on_channels_resolved(impl_->resolved_channels);
  return on_component_init(ctx);
}

bool LauncherComponentBase::on_start(LauncherContext& ctx) {
  impl_->ctx = &ctx;
  const uint16_t eff_prio =
      (impl_->dispatch_priority == MessageLoop::kNoPriority) ? ctx.priority() : impl_->dispatch_priority;

  auto st = MemoryResource::make_shared<StrandState>();
  st->owner = this;
  st->ctx = &ctx;
  st->token = ctx.cancellation_token();
  st->priority = eff_prio;
  st->latest_only = impl_->latest_only;
  st->capacity = impl_->latest_only ? 1U : impl_->max_queue_size;
  st->aux_latest.resize(impl_->default_channels.size() - 1U);

  init_ring(st->capacity);
  std::shared_ptr<StrandState> previous;

  {
    std::lock_guard lock(impl_->state_mtx);
    previous = std::exchange(impl_->strand, st);
  }

  if (previous && !previous->active.load(std::memory_order_acquire)) {
    std::lock_guard lock(previous->mtx);

    if (previous->running_tid == std::this_thread::get_id() && previous->ctx == &ctx) {
      st->armed = true;
      st->running_tid = previous->running_tid;
      previous->successor = st;
#ifdef VLINK_ENABLE_COROUTINE
      st->routine = previous->routine;
#endif
    }
  }

  if (!on_component_start(ctx)) {
    teardown_strand(&ctx);
    return false;
  }

  impl_->component_started = true;

#ifdef VLINK_ENABLE_COROUTINE
  if (st->routine && st->routine->cancellation_token().is_cancellation_requested()) {
    teardown_strand(&ctx);
    return false;
  }

  if (!st->routine && ctx.has_routine_config("on_proc")) {
    st->routine = ctx.spawn_routine(
        "on_proc",
        [runner = Impl::DrainRunner(st)](const LauncherRoutine::Context& self) mutable -> Co::Task<void> {
          while (co_await self.wait()) {
            drain_batch(runner.state);

            while (!runner.state->active.load(std::memory_order_acquire)) {
              auto next = std::move(runner.state->successor);

              if (!next) {
                co_return;
              }

              runner.state = std::move(next);
            }
          }
        },
        eff_prio);

    if VUNLIKELY (st->routine->state() == LauncherRoutine::State::kInvalid) {
      teardown_strand(&ctx);
      return false;
    }
  }
#endif

  try {
    if (setup_subscribers(st)) {
      return true;
    }
  } catch (const std::exception& ex) {
    VLOG_E("LauncherComponent[", ctx.name(), "]: setup_subscribers threw: ", ex.what());
  }

  teardown_strand(&ctx);
  return false;
}

void LauncherComponentBase::on_stop(LauncherContext& ctx) {
  teardown_strand(&ctx);

  if (impl_->component_started) {
    impl_->component_started = false;

    try {
      on_component_stop(ctx);
    } catch (const std::exception&) {
      impl_->ctx = nullptr;
      throw;
    }
  }

  impl_->ctx = nullptr;
}

const std::string& LauncherComponentBase::channel_url(size_t index) const noexcept {
  static const std::string kEmpty;
  return (index < impl_->resolved_channels.size()) ? impl_->resolved_channels[index] : kEmpty;
}

uint64_t LauncherComponentBase::processed_count() const noexcept {
  std::lock_guard lock(impl_->state_mtx);
  return impl_->strand ? impl_->strand->processed_count.load(std::memory_order_relaxed) : 0U;
}

uint64_t LauncherComponentBase::dropped_count() const noexcept {
  std::lock_guard lock(impl_->state_mtx);
  return impl_->strand ? impl_->strand->dropped_count.load(std::memory_order_relaxed) : 0U;
}

LauncherComponentBase::LauncherComponentBase(std::vector<std::string> default_channels, uint16_t dispatch_priority,
                                             bool latest_only, size_t max_queue_size)
    : impl_(std::make_unique<Impl>()) {
  if (default_channels.empty()) {
    default_channels.emplace_back();
  }

  impl_->default_channels = std::move(default_channels);
  impl_->resolved_channels.resize(impl_->default_channels.size());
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

    if VUNLIKELY (!old_snap) {
      (void)st->aux_ready_mask.fetch_or(uint32_t{1} << aux_idx, std::memory_order_release);
    }
  }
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

  LauncherContext* post_ctx = nullptr;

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
        st->dropped_count.fetch_add(1U, std::memory_order_relaxed);
      }

      target_slot = 0U;
      st->head = 0U;
      st->count = 1U;
    } else if VUNLIKELY (st->count >= st->capacity) {
      target_slot = st->head;
      overwrite = true;
      st->head = (st->head + 1U) % st->capacity;
      st->dropped_count.fetch_add(1U, std::memory_order_relaxed);
    } else {
      target_slot = (st->head + st->count) % st->capacity;
      ++st->count;
    }

    write_fn(user_data, target_slot, overwrite);

    if (!st->armed) {
      st->armed = true;
      post_ctx = st->ctx;
    }
  }

  if (post_ctx) {
    Impl::DrainRunner(st).post(*post_ctx);
  }
}

void LauncherComponentBase::teardown_strand() { teardown_strand(nullptr); }

std::pair<uint64_t, uint64_t> LauncherComponentBase::sample_counts() const noexcept {
  std::lock_guard lock(impl_->state_mtx);

  if VUNLIKELY (!impl_->strand) {
    return {};
  }

  return {impl_->strand->processed_count.load(std::memory_order_relaxed),
          impl_->strand->dropped_count.load(std::memory_order_relaxed)};
}

void LauncherComponentBase::teardown_strand([[maybe_unused]] LauncherContext* ctx) {
  std::shared_ptr<StrandState> st;

  {
    std::lock_guard lock(impl_->state_mtx);
    st = impl_->strand;
  }

  if (!st || !st->active.exchange(false, std::memory_order_acq_rel)) {
    return;
  }

  drop_pending_in_strand(st);
  reset_subscribers();

  std::vector<std::shared_ptr<const void>> old_aux;

  {
    std::lock_guard alock(st->aux_mtx);
    old_aux.swap(st->aux_latest);
  }

  std::unique_lock lock(st->mtx);
  st->cv.wait(lock, [&st]() {
    return st->reposting == 0U &&
           (st->running_tid == std::thread::id() || st->running_tid == std::this_thread::get_id());
  });

  st->owner = nullptr;

  if (st->running_tid == std::this_thread::get_id()) {
    return;
  }

  st->ctx = nullptr;
  lock.unlock();

#ifdef VLINK_ENABLE_COROUTINE
  if (st->routine) {
    if (ctx) {
      ctx->scheduler().stop_component_routine(*st->routine);
    } else {
      (void)st->routine->cancel();
    }
  }
#endif
}

void LauncherComponentBase::drop_pending_in_strand(const std::shared_ptr<StrandState>& st) noexcept {
  std::unique_lock lock(st->mtx);
  st->armed = false;

  if (st->count > 0U) {
    const size_t count = std::exchange(st->count, 0U);
    const size_t head = std::exchange(st->head, 0U);
    st->dropped_count.fetch_add(count, std::memory_order_relaxed);

    if (st->active.load(std::memory_order_acquire)) {
      st->owner->discard_slots(head, count, lock);
    }
  }
}

void LauncherComponentBase::drain_batch(const std::shared_ptr<StrandState>& st) {
  std::unique_lock lock(st->mtx);

  if VUNLIKELY (!st->active.load(std::memory_order_acquire)) {
    return;
  }

  struct DrainGuard final {
    const std::shared_ptr<StrandState>* current{nullptr};
    std::unique_lock<std::mutex>& lock;
    bool reposting{false};

    ~DrainGuard() {
      if VUNLIKELY (!lock.owns_lock()) {
        lock.lock();
      }

      auto& state = **current;

      if (reposting) {
        --state.reposting;
      } else {
        state.running_tid = {};
        state.armed = false;
      }

      if VUNLIKELY (!state.active.load(std::memory_order_acquire)) {
        state.cv.notify_all();
      }
    }
  };

  DrainGuard guard{&st, lock};

  st->running_tid = std::this_thread::get_id();
  lock.unlock();

  const bool completed = TaskHandle::invoke_task_callback([&st]() { st->process_batch(); });

  if VUNLIKELY (!completed) {
    VLOG_E("LauncherComponent[", st->ctx ? st->ctx->name() : "", "]: on_proc threw a non-std exception.");
  }

  lock.lock();

  while ((*guard.current)->successor) {
    auto& previous = **guard.current;
    previous.running_tid = {};
    previous.cv.notify_all();
    guard.current = &previous.successor;
    lock.unlock();
    lock = std::unique_lock(previous.successor->mtx);
  }

  const auto& current = *guard.current;

  if (current->pending()) {
    current->running_tid = {};
    ++current->reposting;
    guard.reposting = true;
    lock.unlock();
    Impl::DrainRunner(current).post(*current->ctx);
  }
}

}  // namespace vlink
