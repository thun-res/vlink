/*
 * Copyright (C) 2027 by Thun Lu. All rights reserved.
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

#include "./intra_subscriber_impl.h"

#include <utility>

#include "./base/helpers.h"

namespace vlink {

// IntraSubscriberImpl
IntraSubscriberImpl::IntraSubscriberImpl(const IntraTransport& transport) : transport_(transport) {
  if (transport.type == "direct") {
    type_ = IntraType::kDirect;
  }
}

void IntraSubscriberImpl::init() {
  static auto& factory = IntraFactory::get();

  transport_.hash_code = Helpers::get_hash_code(transport_.event);

  object_ =
      factory.get_object<Object>({kImplType, transport_.address, transport_.pipeline, type_, transport_.hash_code});
  object_->add_impl(this);
  set_loop_counter(&object_->attached_receivers);
}

void IntraSubscriberImpl::deinit() {
  const bool was_listened = is_listened.load(std::memory_order_acquire);

  if (object_) {
    object_->remove_impl(this);
    set_loop_counter(nullptr);
    object_->update_subscriber_state();

    if (was_listened && !object_->has_subscribers()) {
      object_->traverse_sub_connect_callback(IntraNode::notify_disconnect);
    }
  }
}

bool IntraSubscriberImpl::suspend() {
  has_suspend.store(true, std::memory_order_release);

  return true;
}

bool IntraSubscriberImpl::resume() {
  has_suspend.store(false, std::memory_order_release);

  return true;
}

bool IntraSubscriberImpl::is_suspend() const { return has_suspend.load(std::memory_order_acquire); }

const Transport* IntraSubscriberImpl::get_transport() const { return &transport_; }

const AbstractNode* IntraSubscriberImpl::get_abstract_node() const { return object_.get(); }

bool IntraSubscriberImpl::listen(MsgCallback&& callback) {
  object_->register_msg_callback(this, std::move(callback));

  const bool became_active = object_->update_subscriber_state();

  if (became_active || init_impl_type == kGetter) {
    object_->traverse_sub_connect_callback([](NodeImpl*, const auto& target_callback) { target_callback(true); });
  }

  return true;
}

bool IntraSubscriberImpl::listen(IntraMsgCallback&& callback) {
  object_->register_intra_msg_callback(this, std::move(callback));

  const bool became_active = object_->update_subscriber_state();

  if (became_active || init_impl_type == kGetter) {
    object_->traverse_sub_connect_callback([](NodeImpl*, const auto& target_callback) { target_callback(true); });
  }

  return true;
}

}  // namespace vlink
