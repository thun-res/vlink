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

#include "./someip_setter_impl.h"

#include <utility>

namespace vlink {

// SomeipSetterImpl
SomeipSetterImpl::SomeipSetterImpl(const SomeipTransport& transport) : transport_(transport) {}

void SomeipSetterImpl::init() {
  static auto& factory = SomeipFactory::get();

  auto properties = factory.resolve_properties(transport_, get_all_properties());

  object_ = factory.get_object<Object>({kImplType, transport_.service, transport_.instance, std::move(properties)});

  object_->add_impl(this);

  object_->offer_event(transport_.method, transport_.groups, true);
  object_->start();
}

void SomeipSetterImpl::deinit() {
  if (object_) {
    object_->stop_offer_event(transport_.method, transport_.groups, true);
    object_->remove_impl(this);
  }
}

const Transport* SomeipSetterImpl::get_transport() const { return &transport_; }

const AbstractNode* SomeipSetterImpl::get_abstract_node() const { return object_.get(); }

void SomeipSetterImpl::write(const Bytes& msg_data) {
  static_cast<void>(object_->publish(transport_.method, msg_data, true));
}

void SomeipSetterImpl::sync(SyncCallback&& callback) {
  if VLIKELY (callback) {
    callback();
  }
}

}  // namespace vlink
