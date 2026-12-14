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

#include "./ddsc_client_impl.hpp"

#include <algorithm>
#include <limits>
#include <memory>
#include <utility>

#include "./base/elapsed_timer.h"
#include "./base/message_loop.h"

namespace vlink {

static void deliver_pending(NodeImpl::MsgCallback& cb, AckManager::RequestPtr& ack, const Bytes& data) {
  if VLIKELY (ack) {
    AckManager::notify(std::move(ack), [&cb, &data]() {
      if VLIKELY (cb) {
        cb(data);
      }
    });
  } else if VLIKELY (cb) {
    cb(data);
  }
}

// WriterListener
DdscClientImpl::WriterListener::WriterListener(NodeImpl* impl) : DdscWriterListener(impl) {}

void DdscClientImpl::WriterListener::on_publication_matched(NodeImpl* impl,
                                                            const dds_publication_matched_status_t& status) {
  auto* instance = static_cast<DdscClientImpl*>(impl);
  auto* message_loop = instance->get_message_loop();

  instance->write_session_count_.store(status.current_count, std::memory_order_release);

  if (message_loop) {
    instance->post_to_message_loop([instance]() {
      if VUNLIKELY (!instance->get_message_loop()) {
        return;
      }

      instance->update_connected();
    });
  } else {
    instance->update_connected();
  }

  DdscWriterListener::on_publication_matched(impl, status);
}

// ReaderListener
DdscClientImpl::ReaderListener::ReaderListener(NodeImpl* impl) : DdscReaderListener(impl) {}

void DdscClientImpl::ReaderListener::on_subscription_matched(NodeImpl* impl,
                                                             const dds_subscription_matched_status_t& status) {
  auto* instance = static_cast<DdscClientImpl*>(impl);
  auto* message_loop = instance->get_message_loop();

  instance->read_session_count_.store(status.current_count, std::memory_order_release);

  if (message_loop) {
    instance->post_to_message_loop([instance]() {
      if VUNLIKELY (!instance->get_message_loop()) {
        return;
      }

      instance->update_connected();
    });
  } else {
    instance->update_connected();
  }

  DdscReaderListener::on_subscription_matched(impl, status);
}

void DdscClientImpl::ReaderListener::on_data_available(NodeImpl* impl, dds_entity_t reader) {
  auto* instance = static_cast<DdscClientImpl*>(impl);
  auto* message_loop = instance->get_message_loop();

  if (message_loop) {
    instance->post_to_message_loop([instance, reader]() {
      if VUNLIKELY (!instance->get_message_loop()) {
        return;
      }

      instance->process_message(reader);
    });
  } else {
    instance->process_message(reader);
  }
}

// DdscClientImpl
DdscClientImpl::DdscClientImpl(const DdscTransport& transport) : transport_(transport) {}

void DdscClientImpl::process_message(dds_entity_t reader) {
  if VUNLIKELY (quit_flag_.load(std::memory_order_acquire)) {
    return;
  }

  DdscFactory::ReadMessage msg;

  while (DdscFactory::take_data(reader, msg)) {
    if VUNLIKELY (quit_flag_.load(std::memory_order_acquire)) {
      DdscFactory::release_data(reader, msg);
      break;
    }

    if VUNLIKELY (!msg.info.valid_data) {
      DdscFactory::release_data(reader, msg);
      continue;
    }

    const uint64_t fast_id = fast_pending_id_.load(std::memory_order_acquire);

    if (fast_id == 0U || (fast_id != kMultiPendingId && fast_id != msg.id)) {
      DdscFactory::release_data(reader, msg);
      continue;
    }

    PendingCall pending;
    {
      std::lock_guard param_lock(param_mtx_);
      auto iter = callbacks_.find(msg.id);

      if VUNLIKELY (iter == callbacks_.end()) {
        DdscFactory::release_data(reader, msg);
        continue;
      }

      pending = std::move(iter->second);
      callbacks_.erase(iter);
      update_fast_pending_id();
    }

    if VLIKELY (pending.cb || pending.ack) {
      deliver_pending(pending.cb, pending.ack, msg.bytes);
    }

    DdscFactory::release_data(reader, msg);
  }
}

void DdscClientImpl::init() {
  participant_ = DdscFactory::create_participant(kServer | kClient, transport_, get_all_properties());

  if VUNLIKELY (!participant_) {
    VLOG_F("Create participant failed.");
  }

  if (is_resp_type) {
    std::tie(topic_req_, topic_resp_) =
        DdscFactory::create_method_topic(kServer | kClient, transport_, participant_.get());

    if VUNLIKELY (!topic_req_ || !topic_resp_) {
      VLOG_F("Create method topic failed: ", transport_.topic, ".");
    }

    // Advertise the reply reader before the server discovers the request writer.
    subscriber_ = DdscFactory::create_subscriber(kClient, transport_, participant_.get());

    if VUNLIKELY (!subscriber_) {
      VLOG_F("Create subscriber failed.");
    }

    reader_listener_.emplace(this);

    reader_ = DdscFactory::create_datareader(kClient, transport_, subscriber_.get(), topic_resp_.get(),
                                             reader_listener_->get_ptr());

    if VUNLIKELY (!reader_) {
      VLOG_F("Create datareader failed.");
    }

    publisher_ = DdscFactory::create_publisher(kClient, transport_, participant_.get());

    if VUNLIKELY (!publisher_) {
      VLOG_F("Create publisher failed.");
    }

    writer_listener_.emplace(this);

    writer_ = DdscFactory::create_datawriter(kClient, transport_, publisher_.get(), topic_req_.get(),
                                             writer_listener_->get_ptr(), is_resp_type);

    if VUNLIKELY (!writer_) {
      VLOG_F("Create datawriter failed.");
    } else {
      dds_guid_t writer_guid{};
      dds_get_guid(writer_->entity, &writer_guid);
      writer_guid_hash_ = DdscFactory::get_guid_hash(&writer_guid);
      std::lock_guard lock(param_mtx_);
      callbacks_.reserve(16U);
    }
  } else {
    topic_req_ = DdscFactory::create_topic(kServer | kClient, transport_, participant_.get());

    if VUNLIKELY (!topic_req_) {
      VLOG_F("Create topic failed: ", transport_.topic, ".");
    }

    publisher_ = DdscFactory::create_publisher(kClient, transport_, participant_.get());

    if VUNLIKELY (!publisher_) {
      VLOG_F("Create publisher failed.");
    }

    writer_listener_.emplace(this);

    writer_ = DdscFactory::create_datawriter(kClient, transport_, publisher_.get(), topic_req_.get(),
                                             writer_listener_->get_ptr());

    if VUNLIKELY (!writer_) {
      VLOG_F("Create datawriter failed.");
    }
  }

  quit_flag_.store(false, std::memory_order_release);
}

void DdscClientImpl::deinit() {
  quit_flag_.store(true, std::memory_order_release);

  if (reader_) {
    dds_set_listener(reader_->entity, nullptr);
  }

  if (writer_) {
    dds_set_listener(writer_->entity, nullptr);
  }

  detach();

  reader_.reset();
  writer_.reset();

  reader_listener_.reset();
  writer_listener_.reset();
  subscriber_.reset();
  publisher_.reset();
  topic_resp_.reset();
  topic_req_.reset();
  participant_.reset();
  std::lock_guard lock(param_mtx_);
  callbacks_.clear();
  fast_pending_id_.store(0U, std::memory_order_release);
  write_session_count_.store(0, std::memory_order_release);
  read_session_count_.store(0, std::memory_order_release);
}

void DdscClientImpl::interrupt() {
  ClientImpl::interrupt();

  ack_manager_.clear();
}

const Transport* DdscClientImpl::get_transport() const { return &transport_; }

const AbstractNode* DdscClientImpl::get_abstract_node() const { return this; }

Status::BasePtr DdscClientImpl::get_status(Status::Type type) const {
  if (Status::is_for_writer(type)) {
    if VUNLIKELY (!writer_) {
      return std::make_shared<Status::Unknown>();
    }

    return WriterListener::get_status(writer_->entity, type);
  }

  if VUNLIKELY (!reader_) {
    return std::make_shared<Status::Unknown>();
  }

  return ReaderListener::get_status(reader_->entity, type);
}

std::any DdscClientImpl::get_native_handle() const { return publisher_; }

bool DdscClientImpl::is_connected() const {
  if (is_resp_type) {
    return write_session_count_.load(std::memory_order_acquire) > 0 &&
           read_session_count_.load(std::memory_order_acquire) > 0;
  } else {
    return write_session_count_.load(std::memory_order_acquire) > 0;
  }
}

bool DdscClientImpl::call(const Bytes& req_data, MsgCallback&& callback, std::chrono::milliseconds timeout) {
  if VUNLIKELY (!writer_ || (callback && !reader_)) {
    return false;
  }

  if (!callback) {
    return DdscFactory::write_data(writer_->entity, req_data, 0);
  }

  const uint64_t id = DdscFactory::get_guid(writer_guid_hash_, seq_.fetch_add(1, std::memory_order_relaxed) + 1);
  AckManager::RequestPtr ack_request;

  auto send = [this, id, &callback, &ack_request, &req_data]() {
    {
      std::lock_guard param_lock(param_mtx_);
      callbacks_[id] = PendingCall{std::move(callback), std::move(ack_request)};
      update_fast_pending_id();
    }

    return DdscFactory::write_data(writer_->entity, req_data, id);
  };

  auto cleanup_callback = [this, id]() {
    std::lock_guard param_lock(param_mtx_);
    callbacks_.erase(id);
    update_fast_pending_id();
  };

  bool result = false;

  try {
    if (timeout.count() == 0) {
      result = send();
    } else {
      ack_manager_.reset_interrupted();
      auto request = ack_manager_.create_request();
      int remaining_ms = -1;

      if (timeout.count() < 0) {
        if VUNLIKELY (!wait_for_connected(timeout)) {
          return false;
        }
      } else {
        ElapsedTimer timer;
        timer.start();

        if VUNLIKELY (!wait_for_connected(timeout)) {
          return false;
        }

        const auto elapsed = timer.get();

        if VUNLIKELY (elapsed >= timeout.count()) {
          return false;
        }

        remaining_ms = static_cast<int>(std::min<int64_t>(timeout.count() - elapsed, std::numeric_limits<int>::max()));
      }

      ack_request = request;

      result = ack_manager_.process(std::move(request), remaining_ms, send);
    }
  } catch (...) {
    cleanup_callback();
    throw;
  }

  if VUNLIKELY (!result) {
    cleanup_callback();
  }

  return result;
}

void DdscClientImpl::update_fast_pending_id() noexcept {
  const size_t count = callbacks_.size();

  if (count == 0U) {
    fast_pending_id_.store(0U, std::memory_order_release);
  } else if VLIKELY (count == 1U) {
    const uint64_t only_id = callbacks_.begin()->first;
    fast_pending_id_.store(only_id == 0U || only_id == kMultiPendingId ? kMultiPendingId : only_id,
                           std::memory_order_release);
  } else {
    fast_pending_id_.store(kMultiPendingId, std::memory_order_release);
  }
}

}  // namespace vlink
