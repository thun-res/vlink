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

#include "./fdbus_subscriber_impl.h"

#include <utility>

#include "./base/helpers.h"

namespace vlink {

// FdbusSubscriberImpl
FdbusSubscriberImpl::FdbusSubscriberImpl(const FdbusTransport& transport) : transport_(transport) {}

void FdbusSubscriberImpl::init() {
  static auto& factory = FdbusFactory::get();

  transport_.hash_code = Helpers::get_hash_code(transport_.event);

  object_ = factory.get_object<Object>({kImplType, transport_.mode, transport_.address});

  object_->add_impl(this);

  object_->start_timer();

  if (init_impl_type != kGetter) {
    start_subscription();
  }
}

void FdbusSubscriberImpl::deinit() {
  if (object_) {
    object_->remove_subscriber(this);
  }
}

bool FdbusSubscriberImpl::suspend() {
  has_suspend.store(true, std::memory_order_release);

  return true;
}

bool FdbusSubscriberImpl::resume() {
  has_suspend.store(false, std::memory_order_release);

  return true;
}

bool FdbusSubscriberImpl::is_suspend() const { return has_suspend.load(std::memory_order_acquire); }

const Transport* FdbusSubscriberImpl::get_transport() const { return &transport_; }

const AbstractNode* FdbusSubscriberImpl::get_abstract_node() const { return object_.get(); }

bool FdbusSubscriberImpl::listen(MsgCallback&& callback) {
  object_->register_msg_callback(this, std::move(callback));

  if (init_impl_type == kGetter) {
    start_subscription();
  }

  return true;
}

void FdbusSubscriberImpl::subscribe() {
  fdbus::CFdbMsgSubscribeList subscribe_list;

  subscribe_list.addNotifyItem(static_cast<int32_t>(transport_.hash_code), transport_.event.data());

  object_->subscribe(subscribe_list, 0, FDB_QOS_RELIABLE);
}

void FdbusSubscriberImpl::start_subscription() {
  object_->invoke_callback(this, [this]() {
    has_subscribed_ = object_->is_connected();

    if (has_subscribed_) {
      subscribe();
    }

    object_->register_server_connect_callback(this, [this](bool connected) {
      if (!has_subscribed_ && connected) {
        subscribe();
      }

      has_subscribed_ = connected;
    });
  });
}

}  // namespace vlink
