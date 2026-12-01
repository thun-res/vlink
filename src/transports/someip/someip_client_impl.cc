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

#include <limits>
#include <memory>
#include <utility>

#include "./base/elapsed_timer.h"
#include "./base/utils.h"

namespace vlink {

// SomeipClientImpl
SomeipClientImpl::SomeipClientImpl(const SomeipTransport& transport) : transport_(transport) {}

void SomeipClientImpl::init() {
  static auto& factory = SomeipFactory::get();

  auto properties = factory.resolve_properties(transport_, get_all_properties());

  callback_state_ = std::make_shared<CallbackState>();

  object_ = factory.get_object<Object>({kImplType, transport_.service, transport_.instance, std::move(properties)});

  object_->add_impl(this);

  object_->register_server_connect_callback(this, [this](bool) { ClientImpl::update_connected(); });

  object_->start();

  ClientImpl::update_connected();
}

void SomeipClientImpl::deinit() {
  {
    std::unique_lock lock(callback_state_->mtx);
    callback_state_->active = false;
    const auto current_thread = Utils::get_native_thread_id();
    callback_state_->cv.wait(lock, [this, current_thread] {
      size_t own_in_flight = 0;

      for (const auto& entry : callback_state_->thread_in_flight) {
        if (entry.first == current_thread) {
          own_in_flight = entry.second;
          break;
        }
      }

      return callback_state_->in_flight <= own_in_flight;
    });
  }

  object_->cancel_response_callbacks(this);
  object_->remove_impl(this);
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

  auto make_guarded_callback = [callback_state = callback_state_](auto&& invoke) mutable {
    return [callback_state = std::move(callback_state),
            invoke = std::forward<decltype(invoke)>(invoke)](const Bytes& resp_data) mutable {
      static thread_local const uint64_t kThreadId = Utils::get_native_thread_id();

      {
        std::lock_guard lock(callback_state->mtx);

        if VUNLIKELY (!callback_state->active) {
          return;
        }

        bool found = false;

        for (auto& entry : callback_state->thread_in_flight) {
          if (entry.first == kThreadId) {
            ++entry.second;
            found = true;
            break;
          }
        }

        if (!found) {
          callback_state->thread_in_flight.emplace_back(kThreadId, 1);
        }

        ++callback_state->in_flight;
      }

      struct FlightGuard final {
        CallbackState& state;
        uint64_t thread_id{0};

        ~FlightGuard() {
          std::lock_guard lock(state.mtx);

          for (size_t idx = 0; idx < state.thread_in_flight.size(); ++idx) {
            if (state.thread_in_flight[idx].first == thread_id) {
              if VLIKELY (--state.thread_in_flight[idx].second == 0) {
                state.thread_in_flight[idx] = state.thread_in_flight.back();
                state.thread_in_flight.pop_back();
              }

              break;
            }
          }

          --state.in_flight;

          if VUNLIKELY (!state.active) {
            state.cv.notify_all();
          }
        }
      } guard{*callback_state, kThreadId};

      invoke(resp_data);
    };
  };

  if (timeout.count() != 0) {
    ack_manager_.reset_interrupted();

    if VUNLIKELY (object_->is_receive_thread()) {
      VLOG_W("SomeipClientImpl: Blocking call is not allowed on the OpenSOMEIP receive thread.");

      return false;
    }

    ElapsedTimer timer;
    timer.start();

    if VUNLIKELY (!wait_for_connected(timeout)) {
      return false;
    }

    auto elapsed = timer.get();

    if VUNLIKELY (timeout.count() > 0 && elapsed >= timeout.count()) {
      return false;
    }

    int remaining_timeout = -1;

    if (timeout.count() > 0) {
      const auto remaining = timeout.count() - elapsed;
      remaining_timeout =
          remaining > std::numeric_limits<int>::max() ? std::numeric_limits<int>::max() : static_cast<int>(remaining);
    }

    auto ack_request = ack_manager_.create_request();
    uint64_t seq = 0;
    bool has_seq = false;

    auto ack_function =
        make_guarded_callback([ack_request, callback = std::move(callback)](const Bytes& resp_data) mutable {
          AckManager::notify(ack_request, [&callback, &resp_data]() { callback(resp_data); });
        });

    auto error_function = [ack_request]() { AckManager::cancel(ack_request); };

    bool ret = ack_manager_.process(std::move(ack_request), remaining_timeout,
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

  auto response_callback = make_guarded_callback(std::move(callback));

  return object_->call(this, transport_.method, req_data, std::move(response_callback), nullptr, true);
}

}  // namespace vlink
