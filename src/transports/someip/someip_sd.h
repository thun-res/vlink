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

#include <sd/sd_client.h>
#include <sd/sd_server.h>
#include <someip/message.h>
#include <transport/multicast_transport.h>
#include <transport/transport.h>
#include <transport/udp_transport.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "./base/condition_variable.h"

namespace vlink {

class SomeipClient;
class SomeipServer;

class SomeipSd final : public someip::transport::ITransportListener, public std::enable_shared_from_this<SomeipSd> {
 private:
  class Port final : public someip::transport::ITransport, public someip::transport::IMulticastTransport {
   public:
    explicit Port(SomeipSd& sd);

    ~Port() override;

    someip::Result send_message(const someip::Message& message, const someip::transport::Endpoint& endpoint) override;

    someip::MessagePtr receive_message() override;

    someip::Result connect(const someip::transport::Endpoint& endpoint) override;

    someip::Result disconnect() override;

    bool is_connected() const override;

    someip::transport::Endpoint get_local_endpoint() const override;

    void set_listener(someip::transport::ITransportListener* listener) override;

    someip::Result start() override;

    someip::Result stop() override;

    bool is_running() const override;

    someip::transport::IMulticastTransport* multicast_transport() noexcept override;

    someip::Result join_multicast_group(const someip::platform::String<>& multicast_address) override;

    someip::Result leave_multicast_group(const someip::platform::String<>& multicast_address) override;

    void drain();

    void dispatch_message(const someip::MessagePtr& message, const someip::transport::Endpoint& sender,
                          const someip::transport::Endpoint& destination);

   private:
    SomeipSd& sd_;
    std::atomic_bool running_{false};
    std::atomic<uint64_t> dispatch_thread_id_{0};
    std::mutex state_mtx_;
    ConditionVariable idle_cv_;
    size_t in_flight_{0};
    someip::transport::ITransportListener* listener_{nullptr};
  };

 public:
  explicit SomeipSd(const someip::sd::SdConfig& config);

  ~SomeipSd() override;

  bool register_server(uint16_t service_id, uint16_t instance_id, const someip::sd::ServiceInstance& instance,
                       const std::string& endpoint, const someip::sd::SdConfig& server_config,
                       const SomeipServer* raw_server, std::weak_ptr<SomeipServer> server);

  void unregister_server(uint16_t service_id, uint16_t instance_id, const SomeipServer* raw_server);

  bool register_client(uint16_t service_id, const SomeipClient* raw_client, std::weak_ptr<SomeipClient> client);

  void unregister_client(uint16_t service_id, const SomeipClient* raw_client);

  someip::Result send_sd_message(const someip::Message& message, const someip::transport::Endpoint& endpoint);

  [[nodiscard]] someip::transport::Endpoint get_local_endpoint() const;

  [[nodiscard]] bool is_dispatch_thread() const;

 private:
  someip::Result acquire_transport();

  someip::Result release_transport();

  someip::Result join_multicast_group(const someip::platform::String<>& multicast_address);

  someip::Result leave_multicast_group(const someip::platform::String<>& multicast_address);

  void dispatch_service_available(const someip::sd::ServiceInstance& instance);

  void on_message_received(someip::MessagePtr message, const someip::transport::Endpoint& sender) override;

  void on_message_received(const someip::MessagePtr& message, const someip::transport::Endpoint& sender,
                           const someip::transport::Endpoint& destination) override;

  void on_connection_lost(const someip::transport::Endpoint& endpoint) override;

  void on_connection_established(const someip::transport::Endpoint& endpoint) override;

  void on_error(someip::Result error) override;

  someip::sd::SdConfig config_;
  std::array<uint8_t, 4> unicast_ipv4_{};
  bool has_unicast_ipv4_{false};
  std::unique_ptr<someip::transport::UdpTransport> transport_;
  std::unique_ptr<someip::transport::UdpTransport> unicast_transport_;
  std::atomic<uint16_t> unicast_port_{0};
  std::shared_ptr<Port> server_port_;
  std::shared_ptr<Port> client_port_;
  std::mutex transport_mtx_;
  size_t active_ports_{0};
  std::map<std::string, size_t> multicast_refs_;
  std::mutex sd_mtx_;
  std::unique_ptr<someip::sd::SdServer> sd_server_;
  std::unique_ptr<someip::sd::SdClient> sd_client_;
  std::mutex dispatch_mtx_;
  std::atomic<uint64_t> dispatch_thread_id_{0};
  someip::transport::Endpoint active_sd_peer_;
  std::mutex registry_mtx_;
  std::map<std::pair<uint16_t, uint16_t>, std::pair<const SomeipServer*, std::weak_ptr<SomeipServer>>> servers_;
  std::map<uint16_t, std::vector<std::pair<const SomeipClient*, std::weak_ptr<SomeipClient>>>> clients_;
  std::map<std::pair<uint16_t, uint16_t>, someip::transport::Endpoint> service_sd_peers_;
  std::mutex session_mtx_;
  someip::sd::SdSessionIdCounter multicast_session_;
  std::map<std::string, someip::sd::SdSessionIdCounter> unicast_sessions_;
};

}  // namespace vlink
