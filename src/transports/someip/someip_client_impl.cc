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

#include "./someip_client_impl.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "./base/elapsed_timer.h"

namespace vlink {

// SomeipClientImpl
SomeipClientImpl::SomeipClientImpl(const SomeipTransport& transport) : transport_(transport) {}

void SomeipClientImpl::init() {
  static auto& factory = SomeipFactory::get();

  auto properties = factory.resolve_properties(transport_, get_all_properties());

  object_ = factory.get_object<Object>({kImplType, transport_.service, transport_.instance, std::move(properties)});

  object_->add_impl(this);
  impl_token_.store(object_->get_impl_token(this), std::memory_order_release);

  object_->register_server_connect_callback(this, [this](bool) { ClientImpl::update_connected(); });

  object_->start();

  ClientImpl::update_connected();
}

void SomeipClientImpl::deinit() {
  impl_token_.store(0U, std::memory_order_release);

  if (object_) {
    object_->cancel_response_callbacks(this);
  }

  ack_manager_.clear();

  if (object_) {
    object_->remove_impl(this);
  }

  detach();
}

void SomeipClientImpl::interrupt() {
  ClientImpl::interrupt();

  if (object_) {
    object_->cancel_response_callbacks(this);
  }

  ack_manager_.clear();
}

const Transport* SomeipClientImpl::get_transport() const { return &transport_; }

const AbstractNode* SomeipClientImpl::get_abstract_node() const { return object_.get(); }

bool SomeipClientImpl::is_connected() const { return object_->is_connected(); }

bool SomeipClientImpl::call(const Bytes& req_data, MsgCallback&& callback, std::chrono::milliseconds timeout) {
  if VUNLIKELY (!callback) {
    return object_->call(this, transport_.method, req_data);
  }

  if (timeout.count() != 0) {
    ack_manager_.reset_interrupted();

    if VUNLIKELY (object_->is_receive_thread()) {
      VLOG_W("SomeipClientImpl: Blocking call is not allowed on the OpenSOMEIP receive thread.");
      return false;
    }

    int remaining_ms = -1;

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
    }

    auto ack_request = ack_manager_.create_request();
    uint64_t seq = 0;
    bool has_seq = false;

    const bool result =
        ack_manager_.process(ack_request, remaining_ms, [this, &has_seq, &req_data, &callback, &seq, &ack_request]() {
          has_seq = object_->call(this, transport_.method, req_data, std::move(callback), &seq, false,
                                  std::move(ack_request));
          return has_seq;
        });

    if VUNLIKELY (!result && has_seq) {
      object_->remove_response_callback(seq);
    }

    return result;
  }

  return object_->call(this, transport_.method, req_data, std::move(callback), nullptr, true, nullptr,
                       impl_token_.load(std::memory_order_acquire));
}

}  // namespace vlink
