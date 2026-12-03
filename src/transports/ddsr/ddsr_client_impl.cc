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

#include "./ddsr_client_impl.hpp"

#include <ndds/dds_c/dds_c_infrastructure_impl.h>

#include <algorithm>
#include <limits>
#include <memory>
#include <utility>

#include "./base/elapsed_timer.h"
#include "./base/message_loop.h"

namespace vlink {

static void deliver_pending(NodeImpl::MsgCallback& cb, AckManager::RequestPtr& ack, const Bytes& data) {
  if VLIKELY (ack) {
    AckManager::notify(std::move(ack), [&]() {
      if VLIKELY (cb) {
        cb(data);
      }
    });
  } else if VLIKELY (cb) {
    cb(data);
  }
}

// WriterListener
DdsrClientImpl::WriterListener::WriterListener(NodeImpl* impl) : DdsrWriterListener(impl) {}

void DdsrClientImpl::WriterListener::on_publication_matched(NodeImpl* impl,
                                                            const DDS_PublicationMatchedStatus& status) {
  auto* instance = static_cast<DdsrClientImpl*>(impl);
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

  DdsrWriterListener::on_publication_matched(impl, status);
}

// ReaderListener
DdsrClientImpl::ReaderListener::ReaderListener(NodeImpl* impl) : DdsrReaderListener(impl) {}

void DdsrClientImpl::ReaderListener::on_subscription_matched(NodeImpl* impl,
                                                             const DDS_SubscriptionMatchedStatus& status) {
  auto* instance = static_cast<DdsrClientImpl*>(impl);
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

  DdsrReaderListener::on_subscription_matched(impl, status);
}

void DdsrClientImpl::ReaderListener::on_data_available(NodeImpl* impl, DDS_DataReader* reader) {
  auto* instance = static_cast<DdsrClientImpl*>(impl);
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

// DdsrClientImpl
DdsrClientImpl::DdsrClientImpl(const DdsrTransport& transport) : transport_(transport) {}

void DdsrClientImpl::process_message(DDS_DataReader* reader) {
  if VUNLIKELY (quit_flag_.load(std::memory_order_acquire)) {
    return;
  }

  DdsrFactory::ReadMessage msg;

  while (DdsrFactory::take_data(reader, msg)) {
    if VUNLIKELY (quit_flag_.load(std::memory_order_acquire)) {
      DdsrFactory::release_data(reader, msg);
      break;
    }

    if VUNLIKELY (!msg.info->valid_data) {
      DdsrFactory::release_data(reader, msg);
      continue;
    }

    const uint64_t fast_id = fast_pending_id_.load(std::memory_order_acquire);

    if (fast_id == 0U || (fast_id != kMultiPendingId && fast_id != msg.id)) {
      DdsrFactory::release_data(reader, msg);
      continue;
    }

    PendingCall pending;
    {
      std::lock_guard param_lock(param_mtx_);
      auto iter = callbacks_.find(msg.id);

      if VUNLIKELY (iter == callbacks_.end()) {
        DdsrFactory::release_data(reader, msg);
        continue;
      }

      pending = std::move(iter->second);
      callbacks_.erase(iter);
      update_fast_pending_id();
    }

    if VLIKELY (pending.cb || pending.ack) {
      deliver_pending(pending.cb, pending.ack, msg.bytes);
    }

    DdsrFactory::release_data(reader, msg);
  }
}

void DdsrClientImpl::init() {
  participant_ = DdsrFactory::create_participant(kServer | kClient, transport_, get_all_properties());

  if VUNLIKELY (!participant_) {
    VLOG_E("DdsrClientImpl::init(): participant creation failed; client left uninitialised.");

    return;
  }

  if (is_resp_type) {
    std::tie(topic_req_, topic_resp_) =
        DdsrFactory::create_method_topic(kServer | kClient, transport_, participant_.get());

    publisher_ = DdsrFactory::create_publisher(kClient, transport_, participant_.get());

    writer_listener_.emplace(this);

    writer_ = DdsrFactory::create_datawriter(kClient, transport_, publisher_.get(), topic_req_.get(),
                                             writer_listener_->get_ptr());

    if VLIKELY (writer_) {
      DDS_GUID_t writer_guid{};
      DDS_Entity_get_guid(DDS_DataWriter_as_entity(writer_->entity), &writer_guid);
      writer_guid_hash_ = DdsrFactory::get_guid_hash(&writer_guid);
      std::lock_guard lock(param_mtx_);
      callbacks_.reserve(16U);
    }

    subscriber_ = DdsrFactory::create_subscriber(kClient, transport_, participant_.get());

    reader_listener_.emplace(this);

    reader_ = DdsrFactory::create_datareader(kClient, transport_, subscriber_.get(), topic_resp_.get(),
                                             reader_listener_->get_ptr());
  } else {
    topic_req_ = DdsrFactory::create_topic(kServer | kClient, transport_, participant_.get());

    publisher_ = DdsrFactory::create_publisher(kClient, transport_, participant_.get());

    writer_listener_.emplace(this);

    writer_ = DdsrFactory::create_datawriter(kClient, transport_, publisher_.get(), topic_req_.get(),
                                             writer_listener_->get_ptr());
  }

  quit_flag_.store(false, std::memory_order_release);
}

void DdsrClientImpl::deinit() {
  quit_flag_.store(true, std::memory_order_release);

  if (reader_) {
    DDS_DataReader_set_listener(reader_->entity, nullptr, DDS_STATUS_MASK_NONE);
  }

  if (writer_) {
    DDS_DataWriter_set_listener(writer_->entity, nullptr, DDS_STATUS_MASK_NONE);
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

void DdsrClientImpl::interrupt() {
  ClientImpl::interrupt();

  ack_manager_.clear();
}

const Transport* DdsrClientImpl::get_transport() const { return &transport_; }

const AbstractNode* DdsrClientImpl::get_abstract_node() const { return this; }

Status::BasePtr DdsrClientImpl::get_status(Status::Type type) const {
  if (Status::is_for_writer(type)) {
    if VUNLIKELY (!writer_) {
      return std::make_shared<Status::Unknown>();
    }

    return WriterListener::get_status(writer_->entity, type);
  }

  if VUNLIKELY (!reader_) {
    return std::make_shared<Status::Unknown>();
  }

  if (reader_listener_) {
    return ReaderListener::get_status(reader_->entity, type);
  }

  return std::make_shared<Status::Unknown>();
}

std::any DdsrClientImpl::get_native_handle() const { return publisher_; }

bool DdsrClientImpl::is_connected() const {
  if (is_resp_type) {
    return write_session_count_.load(std::memory_order_acquire) > 0 &&
           read_session_count_.load(std::memory_order_acquire) > 0;
  } else {
    return write_session_count_.load(std::memory_order_acquire) > 0;
  }
}

void DdsrClientImpl::update_fast_pending_id() noexcept {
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

bool DdsrClientImpl::call(const Bytes& req_data, MsgCallback&& callback, std::chrono::milliseconds timeout) {
  if VUNLIKELY (!writer_ || (callback && !reader_)) {
    return false;
  }

  if (!callback) {
    return DdsrFactory::write_data(writer_->entity, req_data, 0);
  }

  const uint64_t id = DdsrFactory::get_guid(writer_guid_hash_, seq_.fetch_add(1, std::memory_order_relaxed) + 1);
  AckManager::RequestPtr ack_request;

  auto send = [&]() {
    {
      std::lock_guard param_lock(param_mtx_);
      callbacks_[id] = PendingCall{std::move(callback), std::move(ack_request)};
      update_fast_pending_id();
    }

    return DdsrFactory::write_data(writer_->entity, req_data, id);
  };

  auto cleanup_callback = [&]() {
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

}  // namespace vlink
