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

#include "./mqtt_setter_impl.h"

#include <utility>

#include "./base/helpers.h"

namespace vlink {

// MqttSetterImpl
MqttSetterImpl::MqttSetterImpl(const MqttTransport& transport) : transport_(transport) {}

void MqttSetterImpl::init() {
  static auto& factory = MqttFactory::get();

  transport_.hash_code = Helpers::get_hash_code(transport_.event);

  auto config = MqttFactory::resolve_config(transport_, get_all_properties());

  if VUNLIKELY (config.raw && !transport_.event.empty()) {
    VLOG_W("MqttFactory: ?event= filter is ignored in #raw mode.");
  }

  object_ = factory.get_object<Object>(
      {kImplType, transport_.address, config.qos, std::move(config.session), config.retained, config.raw});

  object_->add_impl(this);
  object_->enable_connection_notifications();
}

void MqttSetterImpl::deinit() {
  if (object_) {
    object_->remove_impl(this);
  }

  detach();
}

const Transport* MqttSetterImpl::get_transport() const { return &transport_; }

const AbstractNode* MqttSetterImpl::get_abstract_node() const { return object_.get(); }

void MqttSetterImpl::write(const Bytes& msg_data) {
  if VUNLIKELY (!object_->has_subscribers()) {
    return;
  }

  object_->publish(static_cast<uint64_t>(transport_.hash_code), msg_data);
}

void MqttSetterImpl::sync(SyncCallback&& callback) {
  object_->register_sub_connect_callback(this, [callback = std::move(callback)](bool connected) mutable {
    if (connected) {
      callback();
    }
  });
}

}  // namespace vlink
