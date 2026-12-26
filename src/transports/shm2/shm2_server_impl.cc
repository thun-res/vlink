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

#include "./shm2_server_impl.h"

#include <utility>

#include "./base/helpers.h"

namespace vlink {

// Shm2ServerImpl
Shm2ServerImpl::Shm2ServerImpl(const Shm2Transport& transport) : transport_(transport) {}

void Shm2ServerImpl::init() {
  static auto& factory = Shm2Factory::get();

  transport_.hash_code = Helpers::get_hash_code(transport_.event);

  object_ =
      factory.get_object<Object>({kImplType, transport_.address, transport_.domain, transport_.depth,
                                  transport_.history, transport_.wait, transport_.size, transport_.event, nullptr});

  if VUNLIKELY (!object_->ready) {
    object_.reset();
    init_state.store(InitState::kFailed, std::memory_order_release);
    return;
  }

  object_->add_impl(this);
}

void Shm2ServerImpl::deinit() {
  if (object_) {
    object_->remove_server(this);
  }

  detach();
}

bool Shm2ServerImpl::suspend() {
  has_suspend.store(true, std::memory_order_release);

  return true;
}

bool Shm2ServerImpl::resume() {
  has_suspend.store(false, std::memory_order_release);

  return true;
}

bool Shm2ServerImpl::is_suspend() const { return has_suspend.load(std::memory_order_acquire); }

bool Shm2ServerImpl::is_support_loan() const { return true; }

Bytes Shm2ServerImpl::loan(int64_t size) {
  if VUNLIKELY (is_resp_type && !is_sync_type.load(std::memory_order_acquire)) {
    return Bytes();
  }

  return object_->loan(size);
}

bool Shm2ServerImpl::return_loan(const Bytes& bytes) { return object_->release(bytes); }

const Transport* Shm2ServerImpl::get_transport() const { return &transport_; }

const AbstractNode* Shm2ServerImpl::get_abstract_node() const { return object_.get(); }

bool Shm2ServerImpl::has_clients() const { return object_->has_clients(); }

bool Shm2ServerImpl::listen(ReqRespCallback&& callback) { return object_->start(this, std::move(callback)); }

bool Shm2ServerImpl::reply(uint64_t req_id, const Bytes& resp_data, bool is_sync) {
  (void)req_id;

  if VUNLIKELY (!is_sync) {
    VLOG_W("Function [reply] is not supported.");
    return false;
  }

  return object_->reply(static_cast<uint64_t>(transport_.hash_code), resp_data);
}

}  // namespace vlink
