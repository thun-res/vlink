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

#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "./dds_factory.h"
#include "./dds_status_listener.h"
#include "./impl/ack_manager.h"
#include "./impl/client_impl.h"

namespace vlink {

// DdsClientImpl
class DdsClientImpl final : public ClientImpl, public AbstractNode {
 public:
  // WriterListener
  class WriterListener : public DdsWriterListener {
   public:
    explicit WriterListener(NodeImpl* impl);

    void on_publication_matched(dds::DataWriter* writer, const dds::PublicationMatchedStatus& status) override;
  };

  // ReaderListener
  class ReaderListener : public DdsReaderListener {
   public:
    explicit ReaderListener(NodeImpl* impl);

    void on_subscription_matched(dds::DataReader* reader, const dds::SubscriptionMatchedStatus& status) override;

    void on_data_available(dds::DataReader* reader) override;
  };

  explicit DdsClientImpl(const DdsTransport& transport);

  void process_message(dds::DataReader* reader);

 private:
  void init() override;

  void deinit() override;

  void interrupt() override;

  bool detach() override;

  const Transport* get_transport() const override;

  const AbstractNode* get_abstract_node() const override;

  Status::BasePtr get_status(Status::Type type) const override;

  std::any get_native_handle() const override;

  bool is_connected() const override;

  bool call(const Bytes& req_data, MsgCallback&& callback, std::chrono::milliseconds timeout) override;

  // PendingCall
  struct PendingCall final {
    MsgCallback cb;
    AckManager::RequestPtr ack;
  };

  static constexpr uint64_t kMultiPendingId = UINT64_MAX;

  void update_fast_pending_id() noexcept;

  friend WriterListener;
  friend ReaderListener;

  std::atomic<int> write_session_count_{0};
  std::atomic<int> read_session_count_{0};
  alignas(64) std::atomic<uint32_t> seq_{0};
  std::atomic_bool quit_flag_{false};
  std::atomic<uint64_t> fast_pending_id_{0U};
  uint64_t writer_guid_hash_{0U};

  DdsTransport transport_;
  std::shared_ptr<dds::DomainParticipant> participant_;
  std::shared_ptr<dds::Topic> topic_req_;
  std::shared_ptr<dds::Topic> topic_resp_;
  std::shared_ptr<dds::Publisher> publisher_;
  std::shared_ptr<dds::Subscriber> subscriber_;
  std::optional<WriterListener> writer_listener_;
  std::optional<ReaderListener> reader_listener_;
  std::shared_ptr<dds::DataWriter> writer_;
  std::shared_ptr<dds::DataReader> reader_;
  std::recursive_mutex param_mtx_;
  std::unordered_map<uint64_t, PendingCall> callbacks_;
  std::map<rtps::SampleIdentity, PendingCall> cdr_callbacks_;
  std::map<rtps::SampleIdentity, std::pair<Bytes, std::shared_ptr<Attachment>>> early_cdr_replies_;
  size_t cdr_writes_{0};
  AckManager ack_manager_;

  VLINK_DISALLOW_COPY_AND_ASSIGN(DdsClientImpl)
};

}  // namespace vlink
