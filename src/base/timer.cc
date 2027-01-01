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

#include "./base/timer.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <utility>

#include "./base/cancellation.h"
#include "./base/clock.h"
#include "./base/condition_variable.h"
#include "./base/logger.h"
#include "./base/memory_pool.h"
#include "./base/memory_resource.h"
#include "./base/message_loop.h"
#include "./base/utils.h"

namespace vlink {

// Timer::Impl
struct Timer::Impl final {  // NOLINT(clang-analyzer-optin.performance.Padding)
  std::atomic_bool is_busy{false};
  std::atomic_bool is_active{false};
  std::atomic<uint32_t> in_flight_count{0};
  std::atomic<uint64_t> start_time{0};
  std::atomic<uint64_t> clock_epoch{0U};
  std::atomic<uint64_t> generation{0};
  std::atomic<int32_t> remain_loop_count{Timer::kInfinite};
  std::atomic<uint64_t> invoke_count{0};

  std::atomic<int32_t> loop_count{Timer::kInfinite};
  std::atomic<uint32_t> interval{1000U};
  std::atomic<uint16_t> priority{MessageLoop::kTimerPriority};
  std::atomic<MessageLoop*> message_loop{nullptr};
  std::atomic_bool is_strict{false};
  std::atomic_bool has_callback{false};

  bool is_once_type{false};
  bool transfer_once{false};
  bool has_pending_callback{false};
  std::optional<uint64_t> expected_epoch;

  CancellationToken cancellation_token;
  Timer::Callback callback{nullptr};
  Timer::Callback pending_callback{nullptr};

  std::mutex mtx;
  std::recursive_mutex recursive_mtx;
  ConditionVariable cv;

  std::shared_ptr<std::atomic_bool> alive_flag{MemoryResource::make_shared<std::atomic_bool>(true)};
};

// Timer
Timer::Timer() : impl_(std::make_unique<Impl>()) { MemoryPool::global_instance(); }

Timer::Timer(MessageLoop* message_loop) : impl_(std::make_unique<Impl>()) {
  MemoryPool::global_instance();
  attach(message_loop);
}

Timer::Timer(MessageLoop* message_loop, uint32_t interval_ms, int32_t loop_count, Callback&& callback)
    : impl_(std::make_unique<Impl>()) {
  impl_->interval.store(interval_ms, std::memory_order_relaxed);
  impl_->loop_count.store(loop_count, std::memory_order_relaxed);
  impl_->remain_loop_count.store(loop_count, std::memory_order_relaxed);
  impl_->callback = std::move(callback);
  impl_->has_callback.store(impl_->callback != nullptr, std::memory_order_release);

  MemoryPool::global_instance();

  attach(message_loop);
}

Timer::Timer(uint32_t interval_ms, int32_t loop_count, Callback&& callback) : impl_(std::make_unique<Impl>()) {
  impl_->interval.store(interval_ms, std::memory_order_relaxed);
  impl_->loop_count.store(loop_count, std::memory_order_relaxed);
  impl_->remain_loop_count.store(loop_count, std::memory_order_relaxed);
  impl_->callback = std::move(callback);
  impl_->has_callback.store(impl_->callback != nullptr, std::memory_order_release);

  MemoryPool::global_instance();
}

Timer::~Timer() {
  impl_->alive_flag->store(false, std::memory_order_release);

#ifdef _WIN32
  if (Utils::is_terminating()) {
    (void)impl_.release();
    return;
  }
#endif

  if (!impl_->is_once_type) {
    detach();
    wait_for_idle();
  }
}

bool Timer::call_once(MessageLoop* message_loop, uint32_t interval_ms, Callback&& callback, uint16_t priority) {
  return post_once(message_loop, interval_ms, std::move(callback), priority, {});
}

bool Timer::is_active() const { return impl_->is_active.load(std::memory_order_acquire); }

bool Timer::is_strict() const { return impl_->is_strict.load(std::memory_order_relaxed); }

uint32_t Timer::get_interval() const { return impl_->interval.load(std::memory_order_relaxed); }

int32_t Timer::get_loop_count() const { return impl_->loop_count.load(std::memory_order_relaxed); }

int32_t Timer::get_remain_loop_count() const { return impl_->remain_loop_count.load(std::memory_order_relaxed); }

uint64_t Timer::get_invoke_count() const { return impl_->invoke_count.load(std::memory_order_relaxed); }

uint16_t Timer::get_priority() const { return impl_->priority.load(std::memory_order_relaxed); }

MessageLoop* Timer::get_message_loop() const { return impl_->message_loop.load(std::memory_order_acquire); }

bool Timer::attach(MessageLoop* message_loop) {
  if VUNLIKELY (!message_loop) {
    VLOG_F("Timer: MessageLoop is null.");
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  MessageLoop* old_message_loop = impl_->message_loop.load(std::memory_order_acquire);

  if (old_message_loop == message_loop) {
    return true;
  }

  if (old_message_loop) {
    stop();
    clear();
    old_message_loop->remove_timer(this);
  }

  impl_->message_loop.store(message_loop, std::memory_order_release);

  if VUNLIKELY (!message_loop->add_timer(this)) {
    impl_->message_loop.store(nullptr, std::memory_order_release);
    return false;
  }

  if (impl_->is_active.load(std::memory_order_acquire)) {
    message_loop->wakeup();
  }

  return true;
}

bool Timer::detach() {
  if VUNLIKELY (impl_->is_once_type) {
    return true;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  MessageLoop* message_loop = impl_->message_loop.load(std::memory_order_acquire);

  if (message_loop) {
    stop();
    clear();

    return message_loop->remove_timer(this);
  }

  return false;
}

void Timer::start(Callback&& callback) {
  if (callback) {
    set_callback(std::move(callback));
  }

  if (!is_active() && impl_->remain_loop_count.load(std::memory_order_relaxed) != 0) {
    force_to_start();
  }
}

void Timer::restart() { force_to_start(true); }

void Timer::stop() {
  MessageLoop* message_loop = impl_->message_loop.load(std::memory_order_acquire);
  std::unique_lock<std::mutex> lock;

  if VLIKELY (message_loop) {
    lock = message_loop->lock_timers();
  }

  stop(true);

  if VLIKELY (message_loop) {
    message_loop->invalidate_timer_deadline();
  }
}

void Timer::set_strict(bool strict) { impl_->is_strict.store(strict, std::memory_order_relaxed); }

void Timer::set_interval(uint32_t interval_ms) {
  MessageLoop* message_loop = get_message_loop();
  std::unique_lock<std::mutex> lock;

  if (message_loop) {
    lock = message_loop->lock_timers();
  }

  if (impl_->interval.exchange(interval_ms, std::memory_order_acq_rel) == interval_ms || !is_active()) {
    return;
  }

  uint64_t epoch = 0U;
  uint64_t origin_ns = 0U;
  const uint64_t now_ns =
      message_loop ? message_loop->sample_loop_nano_time(epoch, &origin_ns) : Clock::steady_now_ns();

  if VUNLIKELY (get_clock_epoch() != epoch) {
    reanchor_clock(message_loop ? origin_ns : now_ns, epoch);
  }

  const uint64_t start_ns = get_start_time();

  if VLIKELY (now_ns >= start_ns) {
    const uint64_t interval_ns = interval_ms == 0 ? kMinInterval : static_cast<uint64_t>(interval_ms) * 1'000'000U;
    set_invoke_count((now_ns - start_ns) / interval_ns);
  }

  if (message_loop) {
    lock.unlock();
    message_loop->wakeup();
  }
}

void Timer::set_loop_count(int32_t loop_count) {
  MessageLoop* message_loop = get_message_loop();

  {
    std::unique_lock<std::mutex> lock;

    if (message_loop) {
      lock = message_loop->lock_timers();
    }

    if (impl_->loop_count.exchange(loop_count, std::memory_order_relaxed) == loop_count) {
      return;
    }

    set_remain_loop_count(loop_count);
  }

  if (message_loop && is_active()) {
    message_loop->wakeup();
  }
}

void Timer::set_callback(Callback&& callback) {
  Callback previous;
  std::lock_guard lock(impl_->recursive_mtx);

  if VUNLIKELY (impl_->is_busy.load(std::memory_order_acquire)) {
    previous = std::move(impl_->pending_callback);
    impl_->pending_callback = std::move(callback);
    impl_->has_pending_callback = true;
    return;
  }

  previous = std::move(impl_->callback);
  impl_->callback = std::move(callback);
  const bool has_cb = impl_->callback != nullptr;
  impl_->has_callback.store(has_cb, std::memory_order_release);

  if VUNLIKELY (!has_cb && is_active()) {
    MessageLoop* loop = impl_->message_loop.load(std::memory_order_acquire);

    if VLIKELY (loop) {
      loop->invalidate_timer_deadline();
    }
  }
}

void Timer::set_priority(uint16_t priority) { impl_->priority.store(priority, std::memory_order_relaxed); }

bool Timer::post_once(MessageLoop* message_loop, uint32_t interval_ms, Callback&& callback, uint16_t priority,
                      const CancellationToken& token) {
  return post_once(message_loop, interval_ms, std::move(callback), priority, token, nullptr, 0U);
}

bool Timer::post_once(MessageLoop* message_loop, uint32_t interval_ms, Callback&& callback, uint16_t priority,
                      const CancellationToken& token, const uint64_t* start_ns, uint64_t epoch) {
  if VUNLIKELY (!callback) {
    VLOG_E("Timer: Callback is null for call_once.");
    return false;
  }

  if VUNLIKELY (!message_loop) {
    VLOG_F("Timer: MessageLoop is null.");
    return false;
  }

  auto& pool = MemoryPool::global_instance();
  void* mem = pool.allocate(sizeof(Timer), alignof(Timer));

  if VUNLIKELY (!mem) {
    VLOG_E("Timer: MemoryPool allocate failed for call_once.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return false;                                                // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  auto* timer = new (mem) Timer(interval_ms, 1, std::move(callback));
  timer->impl_->is_once_type = true;
  timer->impl_->cancellation_token = token;

  if (start_ns) {
    timer->reanchor_clock(*start_ns, epoch);
    timer->impl_->expected_epoch = epoch;
  }

  if (priority > 0) {
    timer->set_priority(priority);
  }

  timer->impl_->is_active.store(true, std::memory_order_release);

  if (message_loop->add_timer(timer)) {
    message_loop->wakeup();
    return true;
  }

  callback = timer->take_callback();
  timer->~Timer();
  pool.deallocate(mem, sizeof(Timer), alignof(Timer));
  return false;
}

void Timer::run_callback() {
  Callback previous;
  std::lock_guard lock(impl_->mtx);

  {
    std::lock_guard callback_lock(impl_->recursive_mtx);
    impl_->is_busy.store(true, std::memory_order_release);
  }

  struct CallbackGuard final {
    Impl& impl;
    Callback& previous;

    ~CallbackGuard() {
      std::lock_guard callback_lock(impl.recursive_mtx);

      if VUNLIKELY (impl.has_pending_callback) {
        previous = std::move(impl.callback);
        impl.callback = std::move(impl.pending_callback);
        impl.has_pending_callback = false;
        const bool has_cb = impl.callback != nullptr;
        impl.has_callback.store(has_cb, std::memory_order_release);

        if VUNLIKELY (!has_cb && impl.is_active.load(std::memory_order_acquire)) {
          MessageLoop* loop = impl.message_loop.load(std::memory_order_acquire);

          if VLIKELY (loop) {
            loop->invalidate_timer_deadline();
          }
        }
      }

      impl.is_busy.store(false, std::memory_order_release);
    }
  };

  CallbackGuard guard{*impl_, previous};

  if VLIKELY (impl_->callback) {
    impl_->callback();
  }
}

bool Timer::try_begin_in_flight(bool skip_overlap) {
  if (skip_overlap) {
    uint32_t expected = 0U;
    return impl_->in_flight_count.compare_exchange_strong(expected, 1U, std::memory_order_acq_rel);
  }

  impl_->in_flight_count.fetch_add(1U, std::memory_order_acq_rel);
  return true;
}

void Timer::end_in_flight() {
  std::lock_guard lock(impl_->mtx);

  if (impl_->in_flight_count.fetch_sub(1, std::memory_order_acq_rel) == 1U) {
    impl_->cv.notify_all();
  }
}

void Timer::wait_for_idle() {
  std::unique_lock lock(impl_->mtx);
  impl_->cv.wait(lock, [this]() -> bool {
    return !impl_->is_busy.load(std::memory_order_acquire) &&
           impl_->in_flight_count.load(std::memory_order_acquire) == 0;
  });
}

void Timer::stop(bool invalidate_pending) {
  impl_->is_active.store(false, std::memory_order_release);

  if (invalidate_pending) {
    impl_->invoke_count.store(0, std::memory_order_relaxed);
    impl_->generation.fetch_add(1, std::memory_order_acq_rel);
  }
}

void Timer::clear() {
  std::lock_guard lock(impl_->recursive_mtx);
  impl_->message_loop.store(nullptr, std::memory_order_release);
}

void Timer::start_once() {
  impl_->transfer_once = true;
  start();
}

void Timer::force_to_start(bool reset_loop_count) {
  if VUNLIKELY (!has_callback()) {
    if (reset_loop_count) {
      impl_->remain_loop_count.store(impl_->loop_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }

    VLOG_E("Timer: Callback is not set.");
    return;
  }

  MessageLoop* message_loop = impl_->message_loop.load(std::memory_order_acquire);

  {
    std::unique_lock<std::mutex> lock;

    if VLIKELY (message_loop) {
      lock = message_loop->lock_timers();
    }

    if (reset_loop_count) {
      impl_->remain_loop_count.store(impl_->loop_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }

    uint64_t cur_epoch = 0U;
    const uint64_t now_ns = message_loop ? message_loop->sample_loop_nano_time(cur_epoch) : Clock::steady_now_ns();
    reanchor_clock(now_ns, cur_epoch);
    impl_->is_active.store(true, std::memory_order_release);
    impl_->generation.fetch_add(1, std::memory_order_acq_rel);
  }

  if VLIKELY (message_loop) {
    message_loop->wakeup();
  } else {
    VLOG_E("Timer: MessageLoop is not attached.");
  }
}

void Timer::set_remain_loop_count(int32_t loop_count) const {
  impl_->remain_loop_count.store(loop_count, std::memory_order_relaxed);
}

void Timer::sub_remain_loop_count() const {
  int32_t current = impl_->remain_loop_count.load(std::memory_order_relaxed);

  while (current > 0) {
    if (impl_->remain_loop_count.compare_exchange_weak(current, current - 1, std::memory_order_acq_rel,
                                                       std::memory_order_relaxed)) {
      return;
    }
  }
}

void Timer::set_invoke_count(uint64_t invoke_count) const {
  impl_->invoke_count.store(invoke_count, std::memory_order_relaxed);
}

uint64_t Timer::get_start_time() const { return impl_->start_time.load(std::memory_order_acquire); }

void Timer::get_timing(uint32_t& interval, uint64_t& start_time, uint64_t& invoke_count) const {
  interval = get_interval();
  start_time = get_start_time();
  invoke_count = get_invoke_count();
}

uint64_t Timer::get_clock_epoch() const { return impl_->clock_epoch.load(std::memory_order_acquire); }

void Timer::reanchor_clock(uint64_t start_time, uint64_t clock_epoch, bool restart) {
  if VUNLIKELY (impl_->expected_epoch) {
    if (*impl_->expected_epoch != Clock::get_epoch()) {
      impl_->interval.store(0U, std::memory_order_relaxed);
    } else if (get_clock_epoch() == clock_epoch) {
      return;
    }
  }

  if (restart) {
    impl_->start_time.store(start_time, std::memory_order_release);
    set_invoke_count(0U);
  }

  impl_->clock_epoch.store(clock_epoch, std::memory_order_release);
}

uint64_t Timer::get_generation() const { return impl_->generation.load(std::memory_order_acquire); }

bool Timer::is_once_type() const { return impl_->is_once_type; }

bool Timer::is_cancelled() const { return impl_->cancellation_token.is_cancellation_requested(); }

bool Timer::transfers_callback() const { return impl_->is_once_type || impl_->transfer_once; }

bool Timer::has_callback() const { return impl_->has_callback.load(std::memory_order_acquire); }

Timer::Callback Timer::take_callback() {
  std::lock_guard lock(impl_->recursive_mtx);
  impl_->has_callback.store(false, std::memory_order_release);
  return std::exchange(impl_->callback, nullptr);
}

std::shared_ptr<std::atomic_bool> Timer::get_alive_flag() const { return impl_->alive_flag; }

}  // namespace vlink
