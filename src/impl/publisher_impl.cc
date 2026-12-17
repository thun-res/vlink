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

#include "./impl/publisher_impl.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <utility>

#include "./base/condition_variable.h"
#include "./base/utils.h"

namespace vlink {

// PublisherImplHelper
struct PublisherImplHelper final {
  std::atomic_bool has_subscribers{false};
  std::shared_ptr<NodeImpl::ConnectionHandler> connected_callback;
  ConditionVariable connected_cv;
  std::mutex mtx;
  std::recursive_mutex update_mtx;
};

// PublisherImpl
PublisherImpl::~PublisherImpl() = default;

void PublisherImpl::interrupt() {
  {
    std::lock_guard sync_lock(helper_->mtx);
    NodeImpl::interrupt();
  }

  helper_->connected_cv.notify_all();
}

void PublisherImpl::detect_subscribers(ConnectCallback&& callback) {
  auto next = callback ? std::make_shared<ConnectionHandler>(std::move(callback)) : nullptr;
  std::unique_lock lock(helper_->mtx);
  helper_->connected_callback.swap(next);

  if (next) {
    next->active.store(false, std::memory_order_release);
  }

  if (!helper_->connected_callback || init_state.load(std::memory_order_acquire) != InitState::kReady) {
    return;
  }

  enable_detect_timer();

  if (helper_->has_subscribers.load(std::memory_order_acquire)) {
    auto handler = helper_->connected_callback;
    lock.unlock();
    auto callback_copy = handler->callback;
    callback_copy(true);
  }
}

bool PublisherImpl::wait_for_subscribers(std::chrono::milliseconds timeout) {
  const auto generation = get_interrupt_generation();
  auto interrupted = [this, generation]() { return get_interrupt_generation() != generation; };

  if VLIKELY (has_subscribers()) {
    return !interrupted();
  }

  Utils::yield_cpu();

  using Clock = std::chrono::steady_clock;
  const auto start = Clock::now();
  const auto max_wait = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - start);
  const auto deadline = timeout.count() < 0 || timeout >= max_wait ? Clock::time_point::max() : start + timeout;

  std::unique_lock lock(helper_->mtx);

  if VUNLIKELY (is_interrupted() && !interrupted()) {
    reset_interrupted();
  }

  auto ready = [this, &interrupted]() {
    return helper_->has_subscribers.load(std::memory_order_acquire) || interrupted();
  };

  for (;;) {
    if (deadline == Clock::time_point::max()) {
      helper_->connected_cv.wait(lock, ready);
    } else if (!helper_->connected_cv.wait_until(lock, deadline, ready)) {
      return false;
    }

    if VUNLIKELY (interrupted()) {
      return false;
    }

    lock.unlock();

    if (has_subscribers()) {
      return !interrupted();
    }

    lock.lock();

    const auto now = Clock::now();

    if (now >= deadline) {
      return false;
    }

    helper_->connected_cv.wait_until(
        lock, std::min(deadline, now + std::chrono::milliseconds(50)),
        [this, &interrupted]() { return !helper_->has_subscribers.load(std::memory_order_acquire) || interrupted(); });
  }
}

bool PublisherImpl::write(const IntraData& intra_data) {
  (void)intra_data;

  VLOG_W("Function [write(const IntraData&)] is not supported.");

  return false;
}

bool PublisherImpl::write(Bytes&& msg_data) { return write(msg_data); }

bool PublisherImpl::write_at(const Function<bool(Bytes&)>& serialize, uint64_t timestamp_ns) {
  (void)serialize;
  (void)timestamp_ns;

  VLOG_W("Function [write_at] is not supported.");

  return false;
}

void PublisherImpl::update_subscribers(bool initial) {
  const auto attachment = get_dds_attachment();
  Utils::yield_cpu();

  std::unique_lock lock(helper_->update_mtx);

  if (defer_connection_update()) {
    return;
  }

  const bool has_subscribers_now = has_subscribers();
  std::shared_ptr<ConnectionHandler> handler;

  {
    std::lock_guard sync_lock(helper_->mtx);

    if (initial && helper_->connected_callback) {
      enable_detect_timer();
    }

    if (helper_->has_subscribers.exchange(has_subscribers_now, std::memory_order_acq_rel) == has_subscribers_now) {
      return;
    }

    handler = helper_->connected_callback;
  }

  helper_->connected_cv.notify_all();

  if (handler && init_state.load(std::memory_order_acquire) == InitState::kReady) {
    if (attachment) {
      post_connection(attachment, handler, has_subscribers_now);
    } else {
      lock.unlock();
      auto callback_copy = handler->callback;
      callback_copy(has_subscribers_now);
    }
  }
}

void PublisherImpl::reset_subscribers() {
  std::lock_guard lock(helper_->update_mtx);
  helper_->has_subscribers.store(false, std::memory_order_release);
}

PublisherImpl::PublisherImpl() : NodeImpl(kPublisher), helper_(std::make_unique<PublisherImplHelper>()) {}

void PublisherImpl::enable_detect_timer() {}

}  // namespace vlink
