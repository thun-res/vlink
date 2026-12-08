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

#include "./ddsr_publisher_impl.hpp"

#include "./base/message_loop.h"

namespace vlink {

// WriterListener
DdsrPublisherImpl::WriterListener::WriterListener(NodeImpl* impl) : DdsrWriterListener(impl) {}

void DdsrPublisherImpl::WriterListener::on_publication_matched(NodeImpl* impl,
                                                               const DDS_PublicationMatchedStatus& status) {
  auto* instance = static_cast<DdsrPublisherImpl*>(impl);
  auto* message_loop = instance->get_message_loop();

  instance->session_count_.store(status.current_count, std::memory_order_release);

  if (message_loop) {
    instance->post_to_message_loop([instance]() {
      if VUNLIKELY (!instance->get_message_loop()) {
        return;
      }

      instance->update_subscribers();
    });
  } else {
    instance->update_subscribers();
  }

  DdsrWriterListener::on_publication_matched(impl, status);
}

// DdsrPublisherImpl
DdsrPublisherImpl::DdsrPublisherImpl(const DdsrTransport& transport) : transport_(transport) {}

void DdsrPublisherImpl::init() {
  participant_ = DdsrFactory::create_participant(kPublisher | kSubscriber, transport_, get_all_properties());

  if VUNLIKELY (!participant_) {
    VLOG_E("DdsrPublisher: Create participant failed.");
    return;
  }

  topic_ = DdsrFactory::create_topic(kPublisher | kSubscriber, transport_, participant_.get());

  if VUNLIKELY (!topic_) {
    VLOG_E("DdsrPublisher: Create topic failed.");
    return;
  }

  publisher_ = DdsrFactory::create_publisher(kPublisher, transport_, participant_.get());

  if VUNLIKELY (!publisher_) {
    VLOG_E("DdsrPublisher: Create publisher failed.");
    return;
  }

  listener_.emplace(this);

  writer_ =
      DdsrFactory::create_datawriter(init_impl_type, transport_, publisher_.get(), topic_.get(), listener_->get_ptr());
}

void DdsrPublisherImpl::deinit() {
  if (writer_) {
    DDS_DataWriter_set_listener(writer_->entity, nullptr, DDS_STATUS_MASK_NONE);
  }

  detach();

  writer_.reset();

  listener_.reset();
  publisher_.reset();
  topic_.reset();
  participant_.reset();
  session_count_.store(0, std::memory_order_release);
}

const Transport* DdsrPublisherImpl::get_transport() const { return &transport_; }

const AbstractNode* DdsrPublisherImpl::get_abstract_node() const { return this; }

Status::BasePtr DdsrPublisherImpl::get_status(Status::Type type) const {
  if VUNLIKELY (!writer_) {
    return std::make_shared<Status::Unknown>();
  }

  return WriterListener::get_status(writer_->entity, type);
}

std::any DdsrPublisherImpl::get_native_handle() const { return publisher_; }

bool DdsrPublisherImpl::has_subscribers() const { return session_count_.load(std::memory_order_acquire) > 0; }

bool DdsrPublisherImpl::write(const Bytes& msg_data) {
  if VUNLIKELY (!writer_) {
    return false;
  }

  return DdsrFactory::write_data(writer_->entity, msg_data, seq_.fetch_add(1, std::memory_order_relaxed));
}

}  // namespace vlink
