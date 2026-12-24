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

#include "./intra_client_impl.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "./base/elapsed_timer.h"
#include "./base/helpers.h"

namespace vlink {

// IntraClientImpl
IntraClientImpl::IntraClientImpl(const IntraTransport& transport) : transport_(transport) {
  if (transport.type == "direct") {
    type_ = IntraType::kDirect;
  }
}

void IntraClientImpl::init() {
  static auto& factory = IntraFactory::get();

  transport_.hash_code = Helpers::get_hash_code(transport_.event);

  object_ =
      factory.get_object<Object>({kImplType, transport_.address, transport_.pipeline, type_, transport_.hash_code});

  impl_token_.store(object_->add_impl(this), std::memory_order_release);

  object_->register_server_connect_callback(this, [this](bool) { ClientImpl::update_connected(); });

  ClientImpl::update_connected();
}

void IntraClientImpl::deinit() {
  impl_token_.store(0U, std::memory_order_release);
  ack_manager_.clear();

  if (object_) {
    object_->remove_impl(this);
  }

  detach();
}

void IntraClientImpl::interrupt() {
  ClientImpl::interrupt();

  ack_manager_.clear();
}

const Transport* IntraClientImpl::get_transport() const { return &transport_; }

const AbstractNode* IntraClientImpl::get_abstract_node() const { return object_.get(); }

bool IntraClientImpl::is_connected() const { return object_->has_servers(); }

bool IntraClientImpl::call(const Bytes& req_data, MsgCallback&& callback, std::chrono::milliseconds timeout) {
  const auto token = impl_token_.load(std::memory_order_acquire);

  if VUNLIKELY (token == 0U) {
    return false;
  }

  if VUNLIKELY (!callback) {
    return object_->call(this, type_, token, req_data);
  }

  if (timeout.count() != 0) {
    ack_manager_.reset_interrupted();

    if VLIKELY (type_ == IntraType::kDirect && is_connected()) {
      const int64_t generation = ack_manager_.generation();
      const auto clamped_ms = std::min<int64_t>(timeout.count(), std::numeric_limits<int>::max());
      const auto deadline = timeout.count() > 0
                                ? std::chrono::steady_clock::now() + std::chrono::milliseconds(clamped_ms)
                                : std::chrono::steady_clock::time_point::max();
      const auto status = object_->try_call_direct(this, token, req_data, callback, deadline, ack_manager_, generation);

      if VLIKELY (status != IntraNode::DirectCallStatus::kFallback) {
        return status == IntraNode::DirectCallStatus::kHandled;
      }
    }

    int remaining_ms = -1;

    if (timeout.count() < 0) {
      if VUNLIKELY (!wait_for_connected(timeout)) {
        return false;
      }
    } else if VLIKELY (is_connected()) {
      remaining_ms = static_cast<int>(std::min<int64_t>(timeout.count(), std::numeric_limits<int>::max()));
    } else {
      ElapsedTimer timer;
      timer.start();

      if VUNLIKELY (!wait_for_connected(timeout)) {
        return false;
      }

      const auto elapsed = timer.get();

      if VUNLIKELY (elapsed >= timeout.count()) {
        return false;
      }

      remaining_ms = static_cast<int>(std::min<int64_t>(timeout.count() - elapsed, std::numeric_limits<int>::max()));
    }

    auto ack_request = ack_manager_.create_request();

    return ack_manager_.process(ack_request, remaining_ms, [this, token, &req_data, &callback, &ack_request]() {
      return object_->call(this, type_, token, req_data, std::move(callback), true, std::move(ack_request));
    });
  }

  return object_->call(this, type_, token, req_data, std::move(callback));
}

}  // namespace vlink
