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

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "./base/message_loop.h"
#include "./impl/abstract_factory.h"
#include "./impl/ack_manager.h"
#include "./transports/intra_transport.h"

namespace vlink {

enum class IntraType : uint8_t {
  kQueue = 0,
  kDirect = 1,
};

using IntraID = std::tuple<uint8_t, std::string, int32_t, IntraType, uint32_t>;

// IntraPipeline
class IntraPipeline final : public MessageLoop {
 public:
  using MessageLoop::MessageLoop;

 protected:
  size_t get_max_task_count() const override;
};

// IntraFactory
class IntraFactory final : public AbstractFactory<IntraID> {
 public:
  IntraPipeline& get_pipeline(int32_t pipeline);

 private:
  IntraFactory();

  ~IntraFactory() override;

  std::mutex pipeline_mtx_;
  std::unordered_map<int32_t, IntraPipeline> pipeline_map_;

  VLINK_SINGLETON_DECLARE(IntraFactory)
};

// IntraNode
class IntraNode final : public AbstractObject<IntraID>, public std::enable_shared_from_this<IntraNode> {
 public:
  using AbstractObject<IntraID>::extract_req_resp_callback;

  explicit IntraNode(const IntraID&);

  ~IntraNode() override;

  std::any get_native_handle() const override;

  bool publish(IntraType type, const Bytes& msg_data);

  bool publish(IntraType type, Bytes&& msg_data);

  bool publish(IntraType type, const IntraData& intra_data);

  enum class DirectCallStatus : uint8_t { kHandled = 0, kFailed, kFallback };

  bool call(NodeImpl* requester, IntraType type, uint64_t token, const Bytes& req_data,
            NodeImpl::MsgCallback&& callback = nullptr, bool inline_if_same_thread = false,
            AckManager::RequestPtr ack_request = nullptr);

  [[nodiscard]] DirectCallStatus try_call_direct(NodeImpl* requester, uint64_t token, const Bytes& req_data,
                                                 const NodeImpl::MsgCallback& callback,
                                                 std::chrono::steady_clock::time_point deadline,
                                                 const AckManager& ack_manager, int64_t ack_generation);

  [[nodiscard]] bool has_subscribers() const noexcept { return has_subscribers_.load(std::memory_order_acquire); }

  [[nodiscard]] bool has_servers() const noexcept { return has_servers_.load(std::memory_order_acquire); }

  static void notify_disconnect(NodeImpl*, const NodeImpl::ConnectCallback& callback);

  std::atomic_size_t attached_receivers{0U};

  bool update_subscriber_state() noexcept {
    std::lock_guard lock(object_mutex());
    const bool active = !msg_map_is_empty() || !intra_msg_map_is_empty();
    const bool previous = has_subscribers_.exchange(active, std::memory_order_acq_rel);

    return !previous && active;
  }

  void update_server_state() noexcept {
    std::lock_guard lock(object_mutex());
    has_servers_.store(!req_resp_map_is_empty(), std::memory_order_release);
  }

 private:
  template <typename DataT>
  bool publish_data(IntraType type, DataT&& data);

  template <typename DataT>
  void deliver_data(MessageLoop* target_loop, const DataT& data);

  bool deliver_request(NodeImpl* server, uint64_t server_token, NodeImpl* requester, uint64_t token,
                       MessageLoop* target_loop, const Bytes& request, NodeImpl::MsgCallback&& callback,
                       AckManager::RequestPtr&& ack_request);

  IntraPipeline* pipeline_{nullptr};
  std::atomic_bool has_subscribers_{false};
  std::atomic_bool has_servers_{false};
};

}  // namespace vlink
