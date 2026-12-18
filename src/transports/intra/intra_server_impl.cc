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

#include "./intra_server_impl.h"

#include <exception>
#include <utility>

#include "./base/helpers.h"
#include "./base/logger.h"

namespace vlink {

static void notify_server_removed(IntraNode& node) {
  node.update_server_state();

  if (!node.has_servers()) {
    node.traverse_server_connect_callback([](NodeImpl*, const auto& callback) {
      try {
        callback(false);
      } catch (const std::exception& e) {
        VLOG_E("IntraServerImpl: Disconnect callback failed: ", e.what());
      }
    });
  }
}

// IntraServerImpl
IntraServerImpl::IntraServerImpl(const IntraTransport& transport) : transport_(transport) {
  if (transport.type == "direct") {
    type_ = IntraType::kDirect;
  }
}

void IntraServerImpl::init() {
  static auto& factory = IntraFactory::get();

  transport_.hash_code = Helpers::get_hash_code(transport_.event);

  object_ =
      factory.get_object<Object>({kImplType, transport_.address, transport_.pipeline, type_, transport_.hash_code});
  object_->add_impl(this);
}

void IntraServerImpl::deinit() {
  if (object_) {
    object_->remove_impl(this);
    notify_server_removed(*object_);
  }
}

bool IntraServerImpl::suspend() {
  has_suspend.store(true, std::memory_order_release);

  return true;
}

bool IntraServerImpl::resume() {
  has_suspend.store(false, std::memory_order_release);

  return true;
}

bool IntraServerImpl::is_suspend() const { return has_suspend.load(std::memory_order_acquire); }

const Transport* IntraServerImpl::get_transport() const { return &transport_; }

const AbstractNode* IntraServerImpl::get_abstract_node() const { return object_.get(); }

bool IntraServerImpl::has_clients() const { return !object_->server_connect_map_is_empty(); }

bool IntraServerImpl::listen(ReqRespCallback&& callback) {
  if VUNLIKELY (!object_->register_req_resp_callback(this, std::move(callback))) {
    return false;
  }

  object_->update_server_state();

  try {
    object_->traverse_server_connect_callback([](NodeImpl*, const auto& target_callback) { target_callback(true); });
  } catch (const std::exception&) {
    if (const auto removed = object_->extract_req_resp_callback(this)) {
      notify_server_removed(*object_);
    }

    throw;
  }

  return true;
}

}  // namespace vlink
