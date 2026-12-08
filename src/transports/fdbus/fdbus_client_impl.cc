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

#include "./fdbus_client_impl.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "./base/elapsed_timer.h"
#include "./base/helpers.h"

namespace vlink {

// FdbusClientImpl
FdbusClientImpl::FdbusClientImpl(const FdbusTransport& transport) : transport_(transport) {}

void FdbusClientImpl::init() {
  static auto& factory = FdbusFactory::get();

  transport_.hash_code = Helpers::get_hash_code(transport_.event);

  object_ = factory.get_object<Object>({kImplType, transport_.mode, transport_.address});

  object_->add_impl(this);
  impl_token_.store(object_->get_impl_token(this), std::memory_order_release);

  object_->start_timer();

  object_->register_server_connect_callback(this, [this](bool) { ClientImpl::update_connected(); });

  ClientImpl::update_connected();
}

void FdbusClientImpl::deinit() {
  impl_token_.store(0U, std::memory_order_release);
  ack_manager_.clear();

  if (object_) {
    object_->remove_impl(this);
  }

  detach();
}

void FdbusClientImpl::interrupt() {
  ClientImpl::interrupt();

  ack_manager_.clear();
}

const Transport* FdbusClientImpl::get_transport() const { return &transport_; }

const AbstractNode* FdbusClientImpl::get_abstract_node() const { return object_.get(); }

bool FdbusClientImpl::is_connected() const { return object_->is_connected(); }

bool FdbusClientImpl::call(const Bytes& req_data, MsgCallback&& callback, std::chrono::milliseconds timeout) {
  if VUNLIKELY (!callback) {
    return object_->call(this, transport_.hash_code, req_data);
  }

  if (timeout.count() != 0) {
    ack_manager_.reset_interrupted();

    if VUNLIKELY (object_->worker()->isSelf()) {
      VLOG_W("FdbusClientImpl: Blocking call is not allowed on the fdbus worker thread.");
      return false;
    }

    int remaining_ms = -1;
    int32_t object_timeout = 0;

    if (timeout.count() < 0) {
      if VUNLIKELY (!wait_for_connected(timeout)) {
        return false;
      }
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
      object_timeout = static_cast<int32_t>(remaining_ms);
    }

    auto ack_request = ack_manager_.create_request();

    return ack_manager_.process(ack_request, remaining_ms,
                                [this, &req_data, &callback, object_timeout, &ack_request]() {
                                  return object_->call(this, transport_.hash_code, req_data, std::move(callback),
                                                       object_timeout, false, std::move(ack_request));
                                });
  }

  return object_->call(this, transport_.hash_code, req_data, std::move(callback), 0, true, nullptr,
                       impl_token_.load(std::memory_order_acquire));
}

}  // namespace vlink
