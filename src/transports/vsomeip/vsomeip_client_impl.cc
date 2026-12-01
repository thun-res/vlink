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

#include "./vsomeip_client_impl.h"

#include <algorithm>
#include <limits>
#include <memory>
#include <string>
#include <utility>

#include "./base/elapsed_timer.h"

namespace vlink {

// VSomeipClientImpl
VSomeipClientImpl::VSomeipClientImpl(const VSomeipTransport& transport) : transport_(transport) {}

void VSomeipClientImpl::init() {
  static auto& factory = VSomeipFactory::get();

  object_ = factory.get_object<Object>({kImplType, transport_.service, transport_.instance});

  object_->add_impl(this);

  object_->register_server_connect_callback(this, [this](bool) { ClientImpl::update_connected(); });

  object_->start();

  ClientImpl::update_connected();
}

void VSomeipClientImpl::deinit() {
  detach();
  object_->cancel_calls(this);
  object_->remove_impl(this);
}

void VSomeipClientImpl::interrupt() {
  ClientImpl::interrupt();

  if (object_) {
    object_->cancel_calls(this);
  }

  ack_manager_.clear();
}

const Transport* VSomeipClientImpl::get_transport() const { return &transport_; }

const AbstractNode* VSomeipClientImpl::get_abstract_node() const { return object_.get(); }

bool VSomeipClientImpl::is_connected() const { return object_->is_connected(); }

bool VSomeipClientImpl::call(const Bytes& req_data, MsgCallback&& callback, std::chrono::milliseconds timeout) {
  if VUNLIKELY (!object_->is_initialized()) {
    return false;
  }

  if VUNLIKELY (!callback) {
    return object_->call(this, transport_.method, req_data);
  }

  if (timeout.count() != 0) {
    ack_manager_.reset_interrupted();

    ElapsedTimer timer;
    timer.start();

    if VUNLIKELY (!wait_for_connected(timeout)) {
      return false;
    }

    auto elapsed = timer.get();

    if (timeout.count() > 0 && elapsed >= timeout.count()) {
      return false;
    }

    auto ack_request = ack_manager_.create_request();
    uint64_t seq = 0;
    bool has_seq = false;

    auto ack_function = [ack_request, callback = std::move(callback)](const Bytes& resp_data) mutable {
      AckManager::notify(ack_request, [&callback, &resp_data]() { callback(resp_data); });
    };

    auto error_function = [ack_request]() { AckManager::cancel(ack_request); };

    const int remaining_ms =
        timeout.count() < 0 ? -1
                            : static_cast<int>(std::min<int64_t>(
                                  timeout.count() - elapsed, static_cast<int64_t>(std::numeric_limits<int>::max())));

    bool ret = ack_manager_.process(std::move(ack_request), remaining_ms,
                                    [this, &req_data, &seq, &has_seq, ack_function = std::move(ack_function),
                                     error_function = std::move(error_function)]() mutable {
                                      has_seq =
                                          object_->call(this, transport_.method, req_data, std::move(ack_function),
                                                        &seq, false, std::move(error_function));
                                      return has_seq;
                                    });

    if VUNLIKELY (!ret && has_seq) {
      object_->remove_response_callback(seq);
    }

    return ret;
  }

  return object_->call(this, transport_.method, req_data, std::move(callback));
}

}  // namespace vlink
