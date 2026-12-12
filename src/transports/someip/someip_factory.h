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

#include <e2e/e2e_config.h>
#include <e2e/e2e_protection.h>
#include <sd/sd_client.h>
#include <sd/sd_server.h>
#include <someip/message.h>
#include <transport/tcp_transport.h>
#include <transport/transport.h>
#include <transport/udp_transport.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "./impl/abstract_factory.h"
#include "./impl/ack_manager.h"
#include "./transports/someip_transport.h"

namespace vlink {

using SomeipID = std::tuple<uint8_t, uint16_t, uint16_t, Transport::PropertiesMap>;

struct SomeipSettings final {
  bool use_tcp{false};
  std::string local_ip{"127.0.0.1"};
  std::string remote_ip{"127.0.0.1"};
  uint16_t local_port{0};
  uint16_t remote_port{0};
  bool local_port_explicit{false};
  uint16_t client_id{0};
  uint8_t interface_version{0};
  size_t max_payload_size{1400 - someip::Message::get_header_size()};
  someip::transport::UdpTransportConfig udp;
  someip::transport::TcpTransportConfig tcp;
  bool sd_enabled{false};
  someip::sd::SdConfig sd;
  bool e2e_enabled{false};
  someip::e2e::E2EConfig e2e;
  std::chrono::milliseconds probe_interval{250};
  std::chrono::milliseconds connection_timeout{1000};
};

struct SomeipTopicMapping final {
  uint16_t service{0};
  uint16_t instance{0};
  uint16_t method{0};
  SomeipTransport::Groups groups;
  std::optional<bool> field;
  std::string protocol;
};

class SomeipClient;
class SomeipSd;
class SomeipServer;

class SomeipFactory final : public AbstractFactory<SomeipID> {
 private:
  SomeipFactory();

  ~SomeipFactory() override;

 public:
  struct CleanupPool;
  struct EndpointRegistry;
  struct MonitorHub;

  using LocalEndpointKey = std::pair<bool, uint16_t>;

  struct EndpointLease final {
    EndpointLease() = default;

    EndpointLease(std::shared_ptr<EndpointRegistry> registry, LocalEndpointKey key, uint64_t id);

    EndpointLease(EndpointLease&& other) noexcept;

    EndpointLease& operator=(EndpointLease&& other) noexcept;

    ~EndpointLease();

    void mark_deferred(uint64_t thread_id);

    void release();

   private:
    std::shared_ptr<EndpointRegistry> registry_;
    LocalEndpointKey key_;
    uint64_t id_{0};

    VLINK_DISALLOW_COPY_AND_ASSIGN(EndpointLease)
  };

  static bool load_global_config_file(const std::string& filepath);

  [[nodiscard]] static std::optional<SomeipTopicMapping> lookup_topic_mapping(std::string_view topic);

  [[nodiscard]] Transport::PropertiesMap resolve_properties(const SomeipTransport& transport,
                                                            const Transport::PropertiesMap& node_properties) const;

  [[nodiscard]] static SomeipSettings make_settings(uint16_t service, uint16_t instance, bool server,
                                                    const Transport::PropertiesMap& properties);

  [[nodiscard]] std::shared_ptr<SomeipSd> acquire_sd(const someip::sd::SdConfig& config);

  void wait_for_endpoint_release(bool use_tcp, const std::string& ip, uint16_t port);

  [[nodiscard]] EndpointLease acquire_endpoint_lease(bool use_tcp, const std::string& ip, uint16_t port,
                                                     std::weak_ptr<void> owner);

  [[nodiscard]] std::shared_ptr<MonitorHub> monitor_hub() const;

  [[nodiscard]] std::shared_ptr<CleanupPool> cleanup_pool() const;

 private:
  struct ServiceConfig final {
    std::string transport;
    std::string unicast;
    uint16_t unreliable_port{0};
    uint16_t reliable_port{0};
    bool magic_cookies{false};
    Transport::PropertiesMap properties;
  };

  struct ParsedConfig final {
    Transport::PropertiesMap properties;
    std::map<std::pair<uint16_t, uint16_t>, ServiceConfig> services;
    std::unordered_map<std::string, SomeipTopicMapping> mappings;
  };

  using SdDomainKey = std::tuple<std::string, uint16_t, std::string>;

  static bool parse_config_file(const std::string& filepath, ParsedConfig& out);

  bool load_config_file(const std::string& filepath);

  [[nodiscard]] static SomeipSettings make_settings(uint16_t service, uint16_t instance, bool server,
                                                    const Transport::PropertiesMap& properties,
                                                    const ServiceConfig* service_config_override);

  mutable std::mutex config_mtx_;
  Transport::PropertiesMap config_properties_;
  std::map<std::pair<uint16_t, uint16_t>, ServiceConfig> service_configs_;
  std::unordered_map<std::string, SomeipTopicMapping> topic_mappings_;
  std::mutex sd_mtx_;
  std::map<SdDomainKey, std::weak_ptr<SomeipSd>> sds_;
  std::shared_ptr<EndpointRegistry> endpoint_registry_;
  std::shared_ptr<CleanupPool> cleanup_pool_;
  std::shared_ptr<MonitorHub> monitor_hub_;

  VLINK_SINGLETON_DECLARE(SomeipFactory)
};

class SomeipServer final : public AbstractObject<SomeipID>,
                           public someip::transport::ITransportListener,
                           public std::enable_shared_from_this<SomeipServer> {
 public:
  explicit SomeipServer(const SomeipID& id);

  ~SomeipServer() override;

  std::any get_native_handle() const override;

  void start();

  void offer_event(uint16_t event, const SomeipTransport::Groups& groups, bool field);

  void stop_offer_event(uint16_t event, const SomeipTransport::Groups& groups, bool field);

  bool publish(uint16_t event, const Bytes& msg_data, bool field);

  [[nodiscard]] bool has_subscribers(const SomeipTransport::Groups& groups);

  [[nodiscard]] uint8_t interface_version() const noexcept { return settings_.interface_version; }

  void on_sd_subscription(uint16_t group, const someip::transport::Endpoint& subscriber,
                          someip::sd::InitialDataDelivery initial_data);

  void on_sd_subscription_ttl(uint16_t group, const someip::transport::Endpoint& subscriber, uint32_t ttl_seconds);

  void on_sd_unsubscription(uint16_t group, const someip::transport::Endpoint& subscriber);

 private:
  struct EventInfo final {
    std::map<uint16_t, size_t> group_ref_counts;
    size_t field_references{0};
    someip::platform::ByteBuffer cached_payload;
    bool has_cached_payload{false};
    std::shared_ptr<std::mutex> field_send_mtx;
    size_t references{0};
  };

  struct PendingSubscription final {
    std::chrono::steady_clock::time_point expiry;
    bool initial{false};
  };

  bool create_transport(uint16_t port);

  bool start_transport(uint16_t port);

  std::optional<someip::Message> process_request(NodeImpl* impl, const someip::Message& received,
                                                 const NodeImpl::ReqRespCallback& callback) const;

  template <typename F>
  bool send_field(std::mutex& field_mtx, F&& send);

  bool publish_event(uint16_t event, const Bytes& msg_data, const std::mutex* field_mtx);

  bool send_message(someip::Message& message, const someip::transport::Endpoint& endpoint);

  void handle_control(const someip::Message& message, const someip::transport::Endpoint& sender);

  void update_subscriber(const someip::transport::Endpoint& endpoint, const SomeipTransport::Groups& groups,
                         bool subscribed, bool send_initial_data = true, bool force_initial_data = false);

  void notify_subscriber_change();

  void on_message_received(someip::MessagePtr message, const someip::transport::Endpoint& sender) override;

  void on_connection_lost(const someip::transport::Endpoint& endpoint) override;

  void on_connection_established(const someip::transport::Endpoint& endpoint) override;

  void on_error(someip::Result error) override;

  std::atomic_bool has_started_{false};
  std::atomic<uint16_t> next_session_id_{1};
  std::atomic<uint64_t> receive_thread_id_{0};
  std::atomic<uint64_t> sd_thread_id_{0};
  uint16_t service_id_{0};
  uint16_t instance_id_{0};
  SomeipSettings settings_;
  SomeipFactory::EndpointLease endpoint_lease_;
  std::shared_ptr<SomeipFactory::CleanupPool> cleanup_pool_;
  std::unique_ptr<someip::transport::ITransport> transport_;
  std::shared_ptr<SomeipSd> sd_;
  someip::e2e::E2EProtection e2e_;
  std::mutex start_mtx_;
  std::mutex send_mtx_;
  std::map<uint16_t, EventInfo> events_;
  std::unordered_map<uint16_t, std::unordered_map<someip::transport::Endpoint, std::chrono::steady_clock::time_point,
                                                  someip::transport::Endpoint::Hash>>
      subscribers_;
  std::map<std::pair<someip::transport::Endpoint, uint16_t>, PendingSubscription> pending_tcp_groups_;
  mutable std::mutex mtx_;
};

class SomeipClient final : public AbstractObject<SomeipID>,
                           public someip::transport::ITransportListener,
                           public std::enable_shared_from_this<SomeipClient> {
 public:
  explicit SomeipClient(const SomeipID& id);

  ~SomeipClient() override;

  std::any get_native_handle() const override;

  void start();

  bool subscribe(const SomeipTransport::Groups& groups);

  void unsubscribe(const SomeipTransport::Groups& groups);

  bool call(NodeImpl* owner, uint16_t method, const Bytes& req_data, NodeImpl::MsgCallback&& callback = nullptr,
            uint64_t* seq_out = nullptr, bool dispatch = true, AckManager::RequestPtr ack_request = nullptr,
            uint64_t impl_token = 0U);

  void replay_field(NodeImpl* owner, uint16_t event);

  void remove_response_callback(uint64_t seq);

  void cancel_response_callbacks(const NodeImpl* owner = nullptr);

  [[nodiscard]] bool is_connected() const;

  [[nodiscard]] bool is_receive_thread() const;

  void on_sd_service_available(const someip::sd::ServiceInstance& instance, const someip::transport::Endpoint& sd_peer);

  void on_sd_service_unavailable(uint16_t service, uint16_t instance);

  void on_monitor_tick(SomeipFactory::MonitorHub& hub);

 private:
  struct ResponseCallback final {
    NodeImpl* owner{nullptr};
    uint64_t token{0};
    uint16_t method{0};
    bool dispatch{true};
    NodeImpl::MsgCallback callback;
    AckManager::RequestPtr ack;
  };

  bool send_message(someip::Message& message);

  bool send_control(uint8_t operation, const SomeipTransport::Groups& groups);

  bool send_sd_eventgroup(const SomeipTransport::Groups& groups, bool subscribe, bool request_initial = true);

  void update_connected(bool connected);

  void on_message_received(someip::MessagePtr message, const someip::transport::Endpoint& sender) override;

  void on_connection_lost(const someip::transport::Endpoint& endpoint) override;

  void on_connection_established(const someip::transport::Endpoint& endpoint) override;

  void on_error(someip::Result error) override;

  std::atomic_bool has_started_{false};
  std::atomic_bool connected_{false};
  std::atomic_bool monitor_async_busy_{false};
  std::atomic<uint16_t> next_session_id_{1};
  std::atomic<uint64_t> receive_thread_id_{0};
  std::atomic<uint64_t> sd_thread_id_{0};
  std::atomic<int64_t> last_message_time_{std::chrono::steady_clock::now().time_since_epoch().count()};
  uint16_t service_id_{0};
  uint16_t instance_id_{0};
  SomeipSettings settings_;
  someip::transport::Endpoint local_endpoint_;
  someip::transport::Endpoint remote_endpoint_;
  someip::transport::Endpoint sd_remote_endpoint_;
  SomeipFactory::EndpointLease endpoint_lease_;
  std::shared_ptr<SomeipFactory::MonitorHub> monitor_hub_;
  uint64_t monitor_id_{0};
  std::shared_ptr<SomeipFactory::CleanupPool> cleanup_pool_;
  std::unique_ptr<someip::transport::ITransport> transport_;
  std::shared_ptr<SomeipSd> sd_;
  someip::e2e::E2EProtection e2e_;
  std::mutex start_mtx_;
  std::mutex remote_mtx_;
  std::mutex send_mtx_;

  struct FieldCacheEntry final {
    Bytes payload;
    SomeipTransport::Groups groups;
  };

  std::map<uint16_t, size_t> group_ref_counts_;
  std::unordered_map<uint64_t, ResponseCallback> resp_callbacks_;
  std::unordered_map<uint16_t, FieldCacheEntry> field_cache_;
  mutable std::mutex mtx_;
};

}  // namespace vlink
