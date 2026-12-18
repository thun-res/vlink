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

#include "./zenoh_subscriber_impl.h"

#include <utility>

namespace vlink {

// ZenohSubscriberImpl
ZenohSubscriberImpl::ZenohSubscriberImpl(const ZenohTransport& transport) : transport_(transport) {
  z_internal_null(&getter_token_);
}

void ZenohSubscriberImpl::init() {
  static auto& factory = ZenohFactory::get();

  transport_.hash_code = ZenohFactory::get_channel(transport_.event);

  auto properties = ZenohFactory::resolve_properties(transport_, get_all_properties());

  object_ = factory.get_object<Object>({init_impl_type, transport_.address, transport_.event, transport_.domain,
                                        transport_.depth, transport_.qos, transport_.fragment, std::move(properties),
                                        get_network_priority()});

  if (object_->add_impl(this)) {
    tracking_.set_receiver(&object_->calc_sample);
  }
}

void ZenohSubscriberImpl::deinit() {
  if (object_) {
    object_->undeclare_getter(&getter_token_);
    tracking_.set_receiver(nullptr);
    object_->remove_impl(this);
  }

  detach();
}

bool ZenohSubscriberImpl::suspend() {
  has_suspend.store(true, std::memory_order_release);

  return true;
}

bool ZenohSubscriberImpl::resume() {
  has_suspend.store(false, std::memory_order_release);

  return true;
}

bool ZenohSubscriberImpl::is_suspend() const { return has_suspend.load(std::memory_order_acquire); }

const Transport* ZenohSubscriberImpl::get_transport() const { return &transport_; }

const AbstractNode* ZenohSubscriberImpl::get_abstract_node() const { return object_.get(); }

bool ZenohSubscriberImpl::listen(MsgCallback&& callback) {
  object_->register_msg_callback(this, std::move(callback));
  object_->subscribe();

  if (init_impl_type == kGetter) {
    return object_->declare_getter(&getter_token_);
  }

  return true;
}

void ZenohSubscriberImpl::set_latency_and_lost_enabled(bool enable) { tracking_.set_enabled(enable); }

bool ZenohSubscriberImpl::is_latency_and_lost_enabled() const { return tracking_.is_enabled(); }

int64_t ZenohSubscriberImpl::get_latency() const {
  return init_state.load(std::memory_order_acquire) == InitState::kReady && is_latency_and_lost_enabled()
             ? object_->get_latency()
             : 0;
}

SampleLostInfo ZenohSubscriberImpl::get_lost() const {
  return init_state.load(std::memory_order_acquire) == InitState::kReady && is_latency_and_lost_enabled()
             ? object_->calc_sample.get_info()
             : SampleLostInfo{};
}

}  // namespace vlink
