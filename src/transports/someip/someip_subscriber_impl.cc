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

#include "./someip_subscriber_impl.h"

#include <utility>

namespace vlink {

// SomeipSubscriberImpl
SomeipSubscriberImpl::SomeipSubscriberImpl(const SomeipTransport& transport) : transport_(transport) {}

void SomeipSubscriberImpl::init() {
  if (init_impl_type == kGetter) {
    transport_.field = true;
  }

  static auto& factory = SomeipFactory::get();

  auto properties = factory.resolve_properties(transport_, get_all_properties());

  object_ = factory.get_object<Object>({kImplType, transport_.service, transport_.instance, std::move(properties)});

  object_->add_impl(this);

  if (init_impl_type != kGetter) {
    object_->subscribe(transport_.groups);
    has_subscribed_ = true;
    object_->start();
  }
}

void SomeipSubscriberImpl::deinit() {
  if (object_) {
    object_->remove_impl(this);

    if (has_subscribed_) {
      object_->unsubscribe(transport_.groups);
      has_subscribed_ = false;
    }
  }
}

bool SomeipSubscriberImpl::suspend() {
  has_suspend.store(true, std::memory_order_release);

  return true;
}

bool SomeipSubscriberImpl::resume() {
  has_suspend.store(false, std::memory_order_release);

  return true;
}

bool SomeipSubscriberImpl::is_suspend() const { return has_suspend.load(std::memory_order_acquire); }

const Transport* SomeipSubscriberImpl::get_transport() const { return &transport_; }

const AbstractNode* SomeipSubscriberImpl::get_abstract_node() const { return object_.get(); }

bool SomeipSubscriberImpl::listen(MsgCallback&& callback) {
  if (init_impl_type == kGetter && !has_subscribed_) {
    object_->subscribe(transport_.groups);
    has_subscribed_ = true;
  }

  object_->register_msg_callback(this, std::move(callback));

  if (init_impl_type == kGetter) {
    object_->start();
    object_->replay_field(this, transport_.method);
  }

  return true;
}

}  // namespace vlink
