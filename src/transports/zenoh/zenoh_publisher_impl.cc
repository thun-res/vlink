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

#include "./zenoh_publisher_impl.h"

#include <utility>

namespace vlink {

// ZenohPublisherImpl
ZenohPublisherImpl::ZenohPublisherImpl(const ZenohTransport& transport) : transport_(transport) {}

void ZenohPublisherImpl::init() {
  static auto& factory = ZenohFactory::get();

  transport_.hash_code = ZenohFactory::get_channel(transport_.event);

  auto properties = ZenohFactory::resolve_properties(transport_, get_all_properties());

  object_ =
      factory.get_object<Object>({kImplType, transport_.address, transport_.event, transport_.domain, transport_.depth,
                                  transport_.qos, transport_.fragment, std::move(properties), get_network_priority()});

  object_->add_impl(this);

  object_->start_matching();

  object_->register_sub_connect_callback(this, [this](bool) { PublisherImpl::update_subscribers(); });

  PublisherImpl::update_subscribers();
}

void ZenohPublisherImpl::deinit() {
  if (object_) {
    object_->remove_impl(this);
  }

  detach();
}

const Transport* ZenohPublisherImpl::get_transport() const { return &transport_; }

const AbstractNode* ZenohPublisherImpl::get_abstract_node() const { return object_.get(); }

bool ZenohPublisherImpl::has_subscribers() const { return object_->has_subscribers(); }

bool ZenohPublisherImpl::is_support_loan() const { return object_->is_support_loan(); }

Bytes ZenohPublisherImpl::loan(int64_t size) {
  return object_->loan(static_cast<uint64_t>(transport_.hash_code), size);
}

bool ZenohPublisherImpl::return_loan(const Bytes& bytes) { return object_->release(bytes); }

bool ZenohPublisherImpl::write(const Bytes& msg_data) {
  return object_->publish(static_cast<uint64_t>(transport_.hash_code), msg_data);
}

bool ZenohPublisherImpl::write(Bytes&& msg_data) {
  return object_->publish(static_cast<uint64_t>(transport_.hash_code), std::move(msg_data));
}

}  // namespace vlink
