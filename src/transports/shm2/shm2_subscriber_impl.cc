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

#include "./shm2_subscriber_impl.h"

#include <utility>

#include "./base/helpers.h"

namespace vlink {

// Shm2SubscriberImpl
Shm2SubscriberImpl::Shm2SubscriberImpl(const Shm2Transport& transport) : transport_(transport) {}

void Shm2SubscriberImpl::init() {
  static auto& factory = Shm2Factory::get();

  transport_.hash_code = Helpers::get_hash_code(transport_.event);

  if (init_impl_type == kGetter) {
    if (transport_.history == 0) {
      transport_.history = 1;
    }

    object_ =
        factory.get_object<Object>({kGetter, transport_.address, transport_.domain, transport_.depth,
                                    transport_.history, transport_.wait, transport_.size, transport_.event, this});
  } else {
    object_ =
        factory.get_object<Object>({kImplType, transport_.address, transport_.domain, transport_.depth,
                                    transport_.history, transport_.wait, transport_.size, std::string{}, nullptr});
  }

  if (object_->add_impl(this)) {
    tracking_.set_receiver(&object_->calc_sample);
  }
}

void Shm2SubscriberImpl::deinit() {
  if (object_) {
    tracking_.set_receiver(nullptr);
    object_->remove_impl(this);
  }

  detach();
}

bool Shm2SubscriberImpl::suspend() {
  has_suspend.store(true, std::memory_order_release);

  return true;
}

bool Shm2SubscriberImpl::resume() {
  has_suspend.store(false, std::memory_order_release);

  return true;
}

bool Shm2SubscriberImpl::is_suspend() const { return has_suspend.load(std::memory_order_acquire); }

bool Shm2SubscriberImpl::is_support_loan() const { return true; }

const Transport* Shm2SubscriberImpl::get_transport() const { return &transport_; }

const AbstractNode* Shm2SubscriberImpl::get_abstract_node() const { return object_.get(); }

bool Shm2SubscriberImpl::listen(MsgCallback&& callback) {
  object_->register_msg_callback(this, std::move(callback));
  object_->subscribe();

  return true;
}

void Shm2SubscriberImpl::set_latency_and_lost_enabled(bool enable) { tracking_.set_enabled(enable); }

bool Shm2SubscriberImpl::is_latency_and_lost_enabled() const { return tracking_.is_enabled(); }

SampleLostInfo Shm2SubscriberImpl::get_lost() const {
  return init_state.load(std::memory_order_acquire) == InitState::kReady && is_latency_and_lost_enabled()
             ? object_->calc_sample.get_info()
             : SampleLostInfo{};
}

}  // namespace vlink
