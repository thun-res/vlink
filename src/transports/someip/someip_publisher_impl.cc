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

#include "./someip_publisher_impl.h"

#include <utility>

namespace vlink {

// SomeipPublisherImpl
SomeipPublisherImpl::SomeipPublisherImpl(const SomeipTransport& transport) : transport_(transport) {}

void SomeipPublisherImpl::init() {
  if (init_impl_type == kSetter) {
    transport_.field = true;
  }

  static auto& factory = SomeipFactory::get();

  auto properties = factory.resolve_properties(transport_, get_all_properties());

  object_ = factory.get_object<Object>({kImplType, transport_.service, transport_.instance, std::move(properties)});

  object_->add_impl(this);
  object_->offer_event(transport_.method, transport_.groups, transport_.field);
  object_->register_sub_connect_callback(this, [this](bool connected) {
    last_has_subscribers_.store(connected, std::memory_order_release);
    PublisherImpl::update_subscribers();
  });
  object_->start();

  PublisherImpl::update_subscribers();
}

void SomeipPublisherImpl::deinit() {
  last_has_subscribers_.store(false, std::memory_order_release);

  if (object_) {
    object_->stop_offer_event(transport_.method, transport_.groups, transport_.field);
    object_->remove_impl(this);
  }
}

const Transport* SomeipPublisherImpl::get_transport() const { return &transport_; }

const AbstractNode* SomeipPublisherImpl::get_abstract_node() const { return object_.get(); }

bool SomeipPublisherImpl::has_subscribers() const {
  const bool active = object_->has_subscribers(transport_.groups);

  if VUNLIKELY (last_has_subscribers_.exchange(active, std::memory_order_acq_rel) && !active) {
    const_cast<SomeipPublisherImpl*>(this)->PublisherImpl::update_subscribers();
  }

  return active;
}

bool SomeipPublisherImpl::write(const Bytes& msg_data) {
  return object_->publish(transport_.method, msg_data, transport_.field);
}

}  // namespace vlink
