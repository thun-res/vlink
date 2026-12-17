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

#include "./zenoh_client_impl.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "./base/elapsed_timer.h"

namespace vlink {

// ZenohClientImpl
ZenohClientImpl::ZenohClientImpl(const ZenohTransport& transport) : transport_(transport) {}

void ZenohClientImpl::init() {
  static auto& factory = ZenohFactory::get();

  transport_.hash_code = ZenohFactory::get_channel(transport_.event);

  auto properties = ZenohFactory::resolve_properties(transport_, get_all_properties());

  object_ =
      factory.get_object<Object>({kImplType, transport_.address, transport_.event, transport_.domain, transport_.depth,
                                  transport_.qos, transport_.fragment, std::move(properties), get_network_priority()});

  impl_token_.store(object_->add_impl(this), std::memory_order_release);
  object_->start_liveliness();

  object_->register_server_connect_callback(this, [this](bool) { ClientImpl::update_connected(); });

  ClientImpl::update_connected();
}

void ZenohClientImpl::deinit() {
  impl_token_.store(0U, std::memory_order_release);

  if (object_) {
    object_->cancel_calls(this);
  }

  ack_manager_.clear();

  if (object_) {
    object_->remove_impl(this);
  }

  detach();
}

void ZenohClientImpl::interrupt() {
  ClientImpl::interrupt();

  if (object_) {
    object_->cancel_calls(this);
  }

  ack_manager_.clear();
}

const Transport* ZenohClientImpl::get_transport() const { return &transport_; }

const AbstractNode* ZenohClientImpl::get_abstract_node() const { return object_.get(); }

bool ZenohClientImpl::is_connected() const { return object_->is_connected(); }

bool ZenohClientImpl::is_support_loan() const { return object_->is_support_loan(); }

Bytes ZenohClientImpl::loan(int64_t size) { return object_->loan(static_cast<uint64_t>(transport_.hash_code), size); }

bool ZenohClientImpl::return_loan(const Bytes& bytes) { return object_->release(bytes); }

bool ZenohClientImpl::call(const Bytes& req_data, MsgCallback&& callback, std::chrono::milliseconds timeout) {
  if VUNLIKELY (!callback) {
    return object_->call(this, static_cast<uint64_t>(transport_.hash_code), req_data);
  }

  if (timeout.count() != 0) {
    ack_manager_.reset_interrupted();

    int remaining_ms = -1;

    if (timeout.count() < 0) {
      if VUNLIKELY (!wait_for_connected(timeout)) {
        object_->release(req_data);
        return false;
      }
    } else {
      ElapsedTimer timer;
      timer.start();

      if VUNLIKELY (!wait_for_connected(timeout)) {
        object_->release(req_data);
        return false;
      }

      const auto elapsed = timer.get();

      if VUNLIKELY (elapsed >= timeout.count()) {
        object_->release(req_data);
        return false;
      }

      remaining_ms = static_cast<int>(std::min<int64_t>(timeout.count() - elapsed, std::numeric_limits<int>::max()));
    }

    auto ack_request = ack_manager_.create_request();

    bool submitted = false;
    const bool result = ack_manager_.process(
        ack_request, remaining_ms, [this, &submitted, &req_data, &callback, remaining_ms, &ack_request]() {
          submitted = true;

          return object_->call(this, static_cast<uint64_t>(transport_.hash_code), req_data, std::move(callback),
                               remaining_ms, false, std::move(ack_request));
        });

    if VUNLIKELY (!submitted) {
      object_->release(req_data);
    }

    return result;
  }

  return object_->call(this, static_cast<uint64_t>(transport_.hash_code), req_data, std::move(callback),
                       timeout.count(), true, nullptr, impl_token_.load(std::memory_order_acquire));
}

}  // namespace vlink
