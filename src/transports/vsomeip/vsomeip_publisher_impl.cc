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

#include "./vsomeip_publisher_impl.h"

#include <memory>
#include <utility>

#include "./extension/someip_serializer.h"

namespace vlink {

// VSomeipPublisherImpl
VSomeipPublisherImpl::VSomeipPublisherImpl(const VSomeipTransport& transport) : transport_(transport) {}

void VSomeipPublisherImpl::init() {
  if (init_impl_type == kSetter) {
    transport_.field = true;
  }

  static auto& factory = VSomeipFactory::get();

  auto object = factory.get_object<Object>({kImplType, transport_.service, transport_.instance});

  if VUNLIKELY (!object->acquire_event(transport_, true)) {
    return;
  }

  object_ = std::move(object);
  object_->add_impl(this);
  has_offered_.store(true, std::memory_order_release);

  object_->register_sub_connect_callback(this, [this](bool) { PublisherImpl::update_subscribers(); });
  object_->start();

  PublisherImpl::update_subscribers();
}

void VSomeipPublisherImpl::deinit() {
  if (object_) {
    object_->remove_impl(this);

    if (has_offered_.exchange(false, std::memory_order_acq_rel)) {
      object_->release_event(transport_.method, transport_.groups, true);
    }
  }
}

const Transport* VSomeipPublisherImpl::get_transport() const { return &transport_; }

const AbstractNode* VSomeipPublisherImpl::get_abstract_node() const { return object_.get(); }

bool VSomeipPublisherImpl::has_subscribers() const {
  if VUNLIKELY (!has_offered_.load(std::memory_order_acquire)) {
    return false;
  }

  std::lock_guard lock(object_->get_client_mtx());

  const auto& clients = object_->get_clients();

  for (auto g : transport_.groups) {
    auto iter = clients.find(g);

    if (iter != clients.end() && !iter->second.empty()) {
      return true;
    }
  }

  return false;
}

bool VSomeipPublisherImpl::write(const Bytes& msg_data) {
  if VUNLIKELY (msg_data.size() > SomeipSerializer::kMaxPayloadSize) {
    VLOG_E("VSomeipPublisherImpl: Payload exceeds the protocol limit.");
    return false;
  }

  if VUNLIKELY (!has_offered_.load(std::memory_order_acquire)) {
    return false;
  }

  auto payload = msg_data.empty()
                     ? someip::runtime::get()->create_payload()
                     : someip::runtime::get()->create_payload(msg_data.data(), static_cast<uint32_t>(msg_data.size()));

  object_->app()->notify(transport_.service, transport_.instance, transport_.method, payload);

  return true;
}

}  // namespace vlink
