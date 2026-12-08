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

#include "./vsomeip_subscriber_impl.h"

#include <utility>

namespace vlink {

// VSomeipSubscriberImpl
VSomeipSubscriberImpl::VSomeipSubscriberImpl(const VSomeipTransport& transport) : transport_(transport) {}

void VSomeipSubscriberImpl::init() {
  static auto& factory = VSomeipFactory::get();

  auto object = factory.get_object<Object>({kImplType, transport_.service, transport_.instance});

  if (init_impl_type != kGetter) {
    has_acquired_event_ = object->acquire_event(transport_);

    if VUNLIKELY (!has_acquired_event_) {
      return;
    }

    object_ = std::move(object);
    object_->add_impl(this);
    start_subscription();
    return;
  }

  object_ = std::move(object);
  object_->add_impl(this);
}

void VSomeipSubscriberImpl::deinit() {
  if (object_) {
    object_->remove_impl(this);

    if (has_acquired_event_) {
      has_acquired_event_ = false;
      object_->release_event(transport_.method, transport_.groups);
    }
  }
}

bool VSomeipSubscriberImpl::suspend() {
  has_suspend.store(true, std::memory_order_release);

  return true;
}

bool VSomeipSubscriberImpl::resume() {
  has_suspend.store(false, std::memory_order_release);

  return true;
}

bool VSomeipSubscriberImpl::is_suspend() const { return has_suspend.load(std::memory_order_acquire); }

const Transport* VSomeipSubscriberImpl::get_transport() const { return &transport_; }

const AbstractNode* VSomeipSubscriberImpl::get_abstract_node() const { return object_.get(); }

bool VSomeipSubscriberImpl::listen(MsgCallback&& callback) {
  if (init_impl_type == kGetter && !has_acquired_event_) {
    transport_.field = true;
    has_acquired_event_ = object_->acquire_event(transport_);
  }

  if VUNLIKELY (!has_acquired_event_) {
    return false;
  }

  object_->register_msg_callback(this, std::move(callback));

  if (init_impl_type == kGetter) {
    start_subscription();
  }

  return true;
}

void VSomeipSubscriberImpl::start_subscription() {
  auto app = object_->app();

  object_->invoke_callback(this, [this, &app]() {
    has_subscribed_ = false;

    if (object_->is_connected()) {
      for (auto g : transport_.groups) {
        app->subscribe(transport_.service, transport_.instance, g);
      }

      has_subscribed_ = true;
    }

    object_->register_server_connect_callback(this, [this](bool connected) {
      if (!has_subscribed_ && connected) {
        auto current_app = object_->app();

        if VLIKELY (current_app && object_->is_initialized()) {
          for (auto g : transport_.groups) {
            current_app->subscribe(transport_.service, transport_.instance, g);
          }
        }
      }

      has_subscribed_ = connected;
    });
  });

  object_->start();
}

}  // namespace vlink
