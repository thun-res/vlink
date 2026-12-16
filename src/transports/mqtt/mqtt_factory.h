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

#include <MQTTClient.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "./base/message_loop.h"
#include "./base/timer.h"
#include "./impl/abstract_factory.h"
#include "./impl/ack_manager.h"
#include "./impl/calculate_sample.h"
#include "./impl/ssl_options.h"
#include "./transports/mqtt_transport.h"

namespace vlink {

struct MqttReconnectConfig final {
  bool auto_reconnect{true};
  uint32_t initial_interval_ms{1000};
  uint32_t max_interval_ms{30000};
  uint32_t max_retries{0};

  bool operator<(const MqttReconnectConfig& other) const noexcept {
    return std::tie(auto_reconnect, initial_interval_ms, max_interval_ms, max_retries) <
           std::tie(other.auto_reconnect, other.initial_interval_ms, other.max_interval_ms, other.max_retries);
  }
};

struct MqttSessionConfig final {
  int32_t domain{0};
  std::string broker;
  std::string client_id;
  std::string username;
  std::string password;
  bool clean_session{true};
  int keepalive{60};
  int connect_timeout{5};
  MqttReconnectConfig reconnect;
  std::string will_topic;
  std::string will_payload;
  int will_qos{0};
  bool will_retained{false};
  SslOptions ssl;

  bool operator<(const MqttSessionConfig& other) const noexcept {
    return std::tie(domain, broker, client_id, username, password, clean_session, keepalive, connect_timeout, reconnect,
                    will_topic, will_payload, will_qos, will_retained, ssl.verify_peer, ssl.ca_file, ssl.cert_file,
                    ssl.key_file, ssl.key_password, ssl.ciphers) <
           std::tie(other.domain, other.broker, other.client_id, other.username, other.password, other.clean_session,
                    other.keepalive, other.connect_timeout, other.reconnect, other.will_topic, other.will_payload,
                    other.will_qos, other.will_retained, other.ssl.verify_peer, other.ssl.ca_file, other.ssl.cert_file,
                    other.ssl.key_file, other.ssl.key_password, other.ssl.ciphers);
  }
};

struct MqttEndpointConfig final {
  MqttSessionConfig session;
  int32_t qos{1};
  bool retained{false};
  bool raw{false};
};

using MqttID = std::tuple<uint8_t, std::string, int32_t, MqttSessionConfig, bool, bool>;
using MqttSubscriptionID = std::tuple<uint64_t, std::string>;

struct alignas(16) MqttHeader final {
  uint64_t guid{0};
  uint64_t timestamp{0};
  uint64_t channel{0};
  uint64_t seq{0};
};

static constexpr size_t kMqttHeaderSize = sizeof(MqttHeader);

struct MqttReceivedPacket;

// MqttFactory
class MqttFactory final : public AbstractFactory<MqttID> {
 private:
  MqttFactory();

  ~MqttFactory() override;

  void init();

  void deinit();

  void cleanup();

 public:
  struct SessionEntry;
  using SessionPtr = std::shared_ptr<SessionEntry>;

  static void encode_header(const MqttHeader& header, int32_t domain, uint8_t* buf);

  static bool decode_header(MqttHeader& header, int32_t domain, const Bytes& packet);

  static int get_default_domain_id();

  static int get_default_qos();

  static MqttEndpointConfig resolve_config(const MqttTransport& transport,
                                           const Transport::PropertiesMap& node_properties);

  SessionPtr get_or_create_session(const MqttSessionConfig& config);

  static bool is_session_connected(const SessionPtr& session);

  MessageLoop& get_message_loop();

  void subscribe_topic(void* owner, const SessionPtr& session, const std::string& topic, int qos,
                       Function<void(MqttReceivedPacket&)>&& callback);

  void unsubscribe_topic(void* owner, const SessionPtr& session, const std::string& topic);

  static bool publish_topic(const SessionPtr& session, const std::string& topic, const uint8_t* payload,
                            size_t payload_size, int qos, bool retained = false);

  void register_connection_callback(void* owner, const SessionPtr& session, Function<void(bool)>&& callback);

  void unregister_connection_callback(void* owner);

 private:
  struct ClientContext final {
    std::atomic<MqttFactory*> factory{nullptr};
    uint64_t session_id{0};
    std::weak_ptr<SessionEntry> session;
    int last_failed_rc{0};
  };

 public:
  struct SessionEntry final {
    std::mutex mtx;
    uint64_t id{0};
    bool closing{false};
    bool ssl_unsupported{false};
    MQTTClient client{nullptr};
    std::unique_ptr<ClientContext> context;
    MqttSessionConfig config;
    bool connected{false};
    uint32_t reconnect_attempts{0};
    uint64_t next_reconnect_ms{0};
    bool reconnect_exhausted{false};
    std::unordered_set<std::string> dirty_topics;
    std::unordered_set<std::string> pending_unsubscribes;
  };

 private:
  struct Subscription final {
    int qos{1};
    Function<void(MqttReceivedPacket&)> callback;
  };

  static uint32_t compute_reconnect_delay_ms(const MqttReconnectConfig& config, uint32_t attempts);

  static std::optional<uint64_t> arm_initial_reconnect_locked(SessionEntry& session, uint64_t now_ms);

  static std::optional<uint64_t> advance_reconnect_failure_locked(SessionEntry& session, uint64_t now_ms);

  int connect_session_locked(SessionEntry& session, bool retry_dirty = false);

  bool restore_subscriptions_locked(SessionEntry& session, bool only_dirty);

  void set_connection_state_locked(SessionEntry& session, bool connected);

  void notify_connection_change(uint64_t session_id, bool connected);

  void schedule_reconnect_at(uint64_t deadline_ms);

  void arm_reconnect_timer_on_loop();

  void handle_disconnect_event(const SessionPtr& session, const std::string& reason);

  static int on_message_arrived(void* context, char* topic_name, int topic_len, MQTTClient_message* message);

  static void on_connection_lost(void* context, char* cause);

  static void on_delivered(void* context, MQTTClient_deliveryToken dt);

  std::optional<uint64_t> reconnect_all();

  std::atomic_bool has_inited_{false};

  MessageLoop message_loop_{MessageLoop::kNormalType};
  MessageLoop reconnect_loop_{MessageLoop::kNormalType};
  Timer reconnect_timer_;
  std::map<MqttSessionConfig, SessionPtr> client_map_;
  uint64_t next_session_id_{1};
  std::mutex client_mtx_;

  std::map<MqttSubscriptionID, std::map<void*, Subscription>> subscription_callbacks_;
  size_t wildcard_sub_count_{0};
  std::mutex sub_mtx_;

  std::unordered_map<void*, std::pair<uint64_t, Function<void(bool)>>> connection_callbacks_;
  std::mutex connection_mtx_;
  std::mutex reconnect_mtx_;
  std::optional<uint64_t> scheduled_reconnect_deadline_ms_;

  VLINK_SINGLETON_DECLARE(MqttFactory)
};

// MqttPublisher
class MqttPublisher final : public AbstractObject<MqttID>, public std::enable_shared_from_this<MqttPublisher> {
 public:
  explicit MqttPublisher(const MqttID& id);

  ~MqttPublisher() override;

  std::any get_native_handle() const override;

  bool has_subscribers() const;

  void enable_connection_notifications();

  bool publish(uint64_t channel, const Bytes& bytes);

 private:
  alignas(64) std::atomic<uint64_t> seq_{0};

  uint64_t guid_{0};
  std::string topic_;
  int32_t qos_{1};
  bool retained_{false};
  bool raw_{false};
  MqttFactory::SessionPtr session_;
};

// MqttSubscriber
class MqttSubscriber final : public AbstractObject<MqttID>, public std::enable_shared_from_this<MqttSubscriber> {
 public:
  explicit MqttSubscriber(const MqttID& id);

  ~MqttSubscriber() override;

  std::any get_native_handle() const override;

  void subscribe();

  void unsubscribe();

  void set_latency_and_lost_enabled(bool enable);

  bool is_latency_and_lost_enabled() const;

  int64_t get_latency() const;

  const CalculateSample& get_calculate_sample() const;

  void process_message(uint64_t channel, uint64_t seq, uint64_t guid, uint64_t timestamp, MqttReceivedPacket& packet);

 private:
  void deliver_message(MessageLoop* loop, uint64_t channel, const Bytes& bytes);

  std::atomic<int64_t> last_latency_{0};
  std::mutex subscribe_mtx_;
  bool has_subscribe_{false};

  uint64_t guid_{0};
  std::string topic_;
  int32_t qos_{1};
  bool raw_{false};
  MqttFactory::SessionPtr session_;
  CalculateSample calc_sample_;
  std::atomic_bool is_latency_and_lost_enabled_{false};
};

// MqttServer
class MqttServer final : public AbstractObject<MqttID>, public std::enable_shared_from_this<MqttServer> {
 public:
  explicit MqttServer(const MqttID& id);

  ~MqttServer() override;

  std::any get_native_handle() const override;

  void start_listening();

  bool reply(uint64_t channel, uint64_t req_id, const Bytes& resp_data);

  void process_message(uint64_t channel, uint64_t seq, MqttReceivedPacket& packet);

  void stop_listening();

 private:
  std::mutex subscribe_mtx_;
  bool has_listening_{false};

  uint64_t guid_{0};
  std::string topic_;
  std::string resp_topic_;
  int32_t qos_{1};
  MqttFactory::SessionPtr session_;
};

// MqttClient
class MqttClient final : public AbstractObject<MqttID>, public std::enable_shared_from_this<MqttClient> {
 public:
  explicit MqttClient(const MqttID& id);

  ~MqttClient() override;

  std::any get_native_handle() const override;

  void start_listening();

  void stop_listening();

  void enable_connection_notifications();

  bool is_connected() const;

  bool call(NodeImpl* owner, uint64_t channel, const Bytes& req_data, NodeImpl::MsgCallback&& callback = nullptr,
            uint64_t* seq_out = nullptr, bool dispatch = true, AckManager::RequestPtr ack_request = nullptr,
            uint64_t impl_token = 0U);

  void remove_response_callback(uint64_t seq);

  void cancel_calls(NodeImpl* owner);

 private:
  struct ResponseCallback final {
    NodeImpl* owner{nullptr};
    uint64_t token{0U};
    uint64_t channel{0};
    bool dispatch{true};
    NodeImpl::MsgCallback callback;
    AckManager::RequestPtr ack;
  };

  std::mutex subscribe_mtx_;
  bool has_listening_{false};
  alignas(64) std::atomic<uint64_t> seq_{0};

  uint64_t guid_{0};
  std::string topic_;
  std::string resp_topic_;
  int32_t qos_{1};
  MqttFactory::SessionPtr session_;
  std::mutex mtx_;
  std::unordered_map<uint64_t, ResponseCallback> callbacks_;
};

}  // namespace vlink
