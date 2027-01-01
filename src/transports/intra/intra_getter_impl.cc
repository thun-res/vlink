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

#include "./intra_getter_impl.h"

#include <utility>

#include "./base/helpers.h"

namespace vlink {

// IntraGetterImpl
IntraGetterImpl::IntraGetterImpl(const IntraTransport& transport) : transport_(transport) {
  if (transport.type == "direct") {
    type_ = IntraType::kDirect;
  }
}

void IntraGetterImpl::init() {
  static auto& factory = IntraFactory::get();

  transport_.hash_code = Helpers::get_hash_code(transport_.event);

  object_ =
      factory.get_object<Object>({kImplType, transport_.address, transport_.pipeline, type_, transport_.hash_code});

  object_->add_impl(this);
  set_loop_counter(&object_->attached_receivers);
}

void IntraGetterImpl::deinit() {
  if (object_) {
    object_->remove_impl(this);
    set_loop_counter(nullptr);
    object_->update_subscriber_state();

    if (!object_->has_subscribers()) {
      object_->traverse_sub_connect_callback(IntraNode::notify_disconnect);
    }
  }
}

bool IntraGetterImpl::suspend() {
  has_suspend.store(true, std::memory_order_release);

  return true;
}

bool IntraGetterImpl::resume() {
  has_suspend.store(false, std::memory_order_release);

  return true;
}

bool IntraGetterImpl::is_suspend() const { return has_suspend.load(std::memory_order_acquire); }

const Transport* IntraGetterImpl::get_transport() const { return &transport_; }

const AbstractNode* IntraGetterImpl::get_abstract_node() const { return object_.get(); }

bool IntraGetterImpl::listen(MsgCallback&& callback) {
  object_->register_msg_callback(this, std::move(callback));
  object_->update_subscriber_state();

  object_->traverse_sub_connect_callback([](NodeImpl*, const auto& callback) { callback(true); });

  return true;
}

}  // namespace vlink
