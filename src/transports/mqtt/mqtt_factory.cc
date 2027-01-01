/*
 * Copyright (C) 2027 by Thun Lu. All rights reserved.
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

#include "./mqtt_factory.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "./base/elapsed_timer.h"
#include "./base/helpers.h"
#include "./base/memory_resource.h"
#include "./base/timer.h"
#include "./base/utils.h"
#include "./base/uuid.h"
#include "./impl/server_impl.h"
#include "./impl/ssl_options.h"

namespace vlink {

static thread_local const MqttTransport::MessageInfo* g_current_mqtt_message_info = nullptr;

// ScopedMqttMessageInfo
class ScopedMqttMessageInfo final {
 public:
  explicit ScopedMqttMessageInfo(const MqttTransport::MessageInfo& info) noexcept : info_(info) {
    g_current_mqtt_message_info = &info_;
  }

  ~ScopedMqttMessageInfo() noexcept { g_current_mqtt_message_info = prev_; }

  ScopedMqttMessageInfo(const ScopedMqttMessageInfo&) = delete;
  ScopedMqttMessageInfo& operator=(const ScopedMqttMessageInfo&) = delete;
  ScopedMqttMessageInfo(ScopedMqttMessageInfo&&) = delete;
  ScopedMqttMessageInfo& operator=(ScopedMqttMessageInfo&&) = delete;

 private:
  MqttTransport::MessageInfo info_;
  const MqttTransport::MessageInfo* prev_{g_current_mqtt_message_info};
};

const MqttTransport::MessageInfo* MqttTransport::current_message_info() noexcept { return g_current_mqtt_message_info; }

// MqttRetainedPacket
struct MqttRetainedPacket final {
  MqttRetainedPacket(Bytes&& packet_bytes, std::string&& packet_topic, int32_t packet_qos, bool packet_retained,
                     bool packet_dup)
      : bytes(std::move(packet_bytes)),
        topic(std::move(packet_topic)),
        qos(packet_qos),
        retained(packet_retained),
        dup(packet_dup) {}

  Bytes bytes;
  std::string topic;
  int32_t qos{0};
  bool retained{false};
  bool dup{false};
};

// MqttReceivedPacket
struct MqttReceivedPacket final {
  Bytes& bytes;
  std::string& topic_storage;
  std::string_view topic;
  int32_t qos{0};
  bool retained{false};
  bool dup{false};
  std::shared_ptr<const MqttRetainedPacket> owner;

  const std::shared_ptr<const MqttRetainedPacket>& retain() {
    if VLIKELY (!owner) {
      owner = MemoryResource::make_shared<MqttRetainedPacket>(std::move(bytes), std::move(topic_storage), qos, retained,
                                                              dup);
      bytes.shallow_copy(owner->bytes);
      topic = owner->topic;
    }

    return owner;
  }
};

static Bytes mqtt_payload(const Bytes& packet) {
  return Bytes::shallow_copy(packet.data() + kMqttHeaderSize, packet.size() - kMqttHeaderSize);
}

static uint64_t monotonic_now_ms() noexcept { return ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMilli, false); }

static std::string to_lower_ascii(std::string_view value) {
  std::string lowered(value);

  for (auto& ch : lowered) {
    if (ch >= 'A' && ch <= 'Z') {
      ch = static_cast<char>(ch - 'A' + 'a');
    }
  }

  return lowered;
}

static bool parse_bool_value(std::string_view raw, bool& out) {
  const std::string lower = to_lower_ascii(Helpers::trim_string_view(raw));

  if (lower == "1" || lower == "true" || lower == "yes" || lower == "on") {
    out = true;
    return true;
  }

  if (lower == "0" || lower == "false" || lower == "no" || lower == "off") {
    out = false;
    return true;
  }

  return false;
}

static bool parse_int_value(std::string_view raw, int& out) noexcept {
  const std::string_view trimmed = Helpers::trim_string_view(raw);

  if (trimmed.empty()) {
    return false;
  }

  int parsed = 0;
  const char* begin = trimmed.data();
  const char* end = begin + trimmed.size();
  const auto [ptr, error] = std::from_chars(begin, end, parsed);

  if (error != std::errc() || ptr != end) {
    return false;
  }

  out = parsed;
  return true;
}

static bool parse_u32_value(std::string_view raw, uint32_t& out) noexcept {
  const std::string_view trimmed = Helpers::trim_string_view(raw);

  if (trimmed.empty()) {
    return false;
  }

  uint32_t parsed = 0;
  const char* begin = trimmed.data();
  const char* end = begin + trimmed.size();
  const auto [ptr, error] = std::from_chars(begin, end, parsed);

  if (error != std::errc() || ptr != end) {
    return false;
  }

  out = parsed;
  return true;
}

static bool is_ssl_uri(std::string_view uri) {
  const size_t scheme_end = uri.find("://");

  if (scheme_end == std::string_view::npos) {
    return false;
  }

  const std::string scheme = to_lower_ascii(uri.substr(0, scheme_end));
  return scheme == "ssl" || scheme == "tls" || scheme == "mqtts" || scheme == "wss";
}

static std::string promote_ssl_uri(std::string uri, bool ssl_cfg_valid) {
  if (!ssl_cfg_valid) {
    return uri;
  }

  const size_t scheme_end = uri.find("://");

  if (scheme_end == std::string::npos) {
    return uri.empty() ? uri : "ssl://" + uri;
  }

  const std::string scheme = to_lower_ascii(uri.substr(0, scheme_end));

  if (scheme == "tcp" || scheme == "mqtt") {
    return "ssl://" + uri.substr(scheme_end + 3U);
  }

  if (scheme == "ws") {
    return "wss://" + uri.substr(scheme_end + 3U);
  }

  return uri;
}

// HasMqttSslVerify
template <typename T, typename = void>
struct HasMqttSslVerify : std::false_type {};

// HasMqttSslVerify
template <typename T>
struct HasMqttSslVerify<T, std::void_t<decltype(std::declval<T&>().verify)>> : std::true_type {};

template <typename SslOptsT>
static void apply_mqtt_ssl_verify(SslOptsT& ssl_opts, bool verify_peer) {
  if constexpr (HasMqttSslVerify<SslOptsT>::value) {
    ssl_opts.verify = verify_peer ? 1 : 0;
  } else {
    (void)ssl_opts;
    (void)verify_peer;
  }
}

static std::string sanitize_broker_uri(std::string_view uri) {
  const size_t scheme_end = uri.find("://");
  const size_t authority_start = (scheme_end == std::string_view::npos) ? 0U : (scheme_end + 3U);
  const size_t authority_end = uri.find_first_of("/?#", authority_start);
  const std::string_view authority_and_rest = (authority_end == std::string_view::npos)
                                                  ? uri.substr(authority_start)
                                                  : uri.substr(authority_start, authority_end - authority_start);
  const size_t at_pos = authority_and_rest.rfind('@');
  const size_t host_start = (at_pos == std::string_view::npos) ? authority_start : (authority_start + at_pos + 1U);
  const size_t query_pos = uri.find_first_of("?#", host_start);
  const std::string_view suffix =
      (query_pos == std::string_view::npos) ? uri.substr(host_start) : uri.substr(host_start, query_pos - host_start);

  std::string sanitized;
  sanitized.reserve(authority_start + suffix.size());
  sanitized.append(uri.substr(0, authority_start));
  sanitized.append(suffix);
  return sanitized;
}

static void encode_u64be(uint8_t* buf, uint64_t val) {
  buf[0] = static_cast<uint8_t>(val >> 56);
  buf[1] = static_cast<uint8_t>(val >> 48);
  buf[2] = static_cast<uint8_t>(val >> 40);
  buf[3] = static_cast<uint8_t>(val >> 32);
  buf[4] = static_cast<uint8_t>(val >> 24);
  buf[5] = static_cast<uint8_t>(val >> 16);
  buf[6] = static_cast<uint8_t>(val >> 8);
  buf[7] = static_cast<uint8_t>(val >> 0);
}

static uint64_t decode_u64be(const uint8_t* buf) {
  return (static_cast<uint64_t>(buf[0]) << 56) | (static_cast<uint64_t>(buf[1]) << 48) |
         (static_cast<uint64_t>(buf[2]) << 40) | (static_cast<uint64_t>(buf[3]) << 32) |
         (static_cast<uint64_t>(buf[4]) << 24) | (static_cast<uint64_t>(buf[5]) << 16) |
         (static_cast<uint64_t>(buf[6]) << 8) | (static_cast<uint64_t>(buf[7]) << 0);
}

static bool post_connection_task(MessageLoop& loop, MessageLoop::Callback&& callback) {
  PostTaskOptions options;
  options.drop_policy = TaskDropPolicy::kProtected;

  return loop.post_task_handle(std::move(callback), options).state() != TaskExecutionState::kRejected;
}

static bool is_mqtt_wildcard(std::string_view topic) {
  return topic.find('+') != std::string_view::npos || topic.find('#') != std::string_view::npos;
}

static bool ends_with_mqtt_wildcard_level(std::string_view topic) noexcept {
  return topic == "+" || topic == "#" || Helpers::has_endwith(topic, "/+") || Helpers::has_endwith(topic, "/#");
}

static bool equals_raw_token(std::string_view token) noexcept {
  return token.size() == 3U && (token[0] == 'r' || token[0] == 'R') && (token[1] == 'a' || token[1] == 'A') &&
         (token[2] == 'w' || token[2] == 'W');
}

static bool mqtt_topic_matches(std::string_view filter, std::string_view topic) {
  if (filter == topic) {
    return true;
  }

  if (!is_mqtt_wildcard(filter)) {
    return false;
  }

  if (!topic.empty() && topic[0] == '$' && (filter.empty() || filter[0] != '$')) {
    return false;
  }

  size_t f_pos = 0;
  size_t t_pos = 0;

  while (f_pos <= filter.size() && t_pos <= topic.size()) {
    size_t f_end = filter.find('/', f_pos);
    std::string_view f_level =
        (f_end == std::string_view::npos) ? filter.substr(f_pos) : filter.substr(f_pos, f_end - f_pos);

    if (f_level == "#") {
      return f_end == std::string_view::npos;
    }

    size_t t_end = topic.find('/', t_pos);
    std::string_view t_level =
        (t_end == std::string_view::npos) ? topic.substr(t_pos) : topic.substr(t_pos, t_end - t_pos);

    if (f_level != "+" && f_level != t_level) {
      return false;
    }

    const bool f_done = (f_end == std::string_view::npos);
    const bool t_done = (t_end == std::string_view::npos);

    if (f_done && t_done) {
      return true;
    }

    if (f_done != t_done) {
      if (t_done && !f_done && filter.substr(f_end + 1) == "#") {
        return true;
      }

      return false;
    }

    f_pos = f_end + 1;
    t_pos = t_end + 1;
  }

  return false;
}

static bool publish_mqtt_payload(const MqttFactory::SessionPtr& session, const std::string& topic, int qos,
                                 const MqttHeader& header, const Bytes& bytes, bool retained = false) {
  auto payload = Bytes::create(kMqttHeaderSize + bytes.size());

  if VUNLIKELY (payload.empty()) {
    return false;
  }

  MqttFactory::encode_header(header, session->config.domain, payload.data());

  if (!bytes.empty()) {
    std::memcpy(payload.data() + kMqttHeaderSize, bytes.data(), bytes.size());
  }

  return MqttFactory::publish_topic(session, topic, payload.data(), payload.size(), qos, retained);
}

// MqttFactory
MqttFactory::MqttFactory() {
  Bytes::init_memory_pool();

  if VUNLIKELY (MqttTransport::get_thread_count() != 1) {
    VLOG_W("MqttFactory: Mqtt does not support setting thread count.");
  }

  init();
}

MqttFactory::~MqttFactory() {
#ifdef _WIN32
  if (Utils::is_terminating()) {
    return;
  }
#endif

  deinit();
}

void MqttFactory::init() {
  bool expected = false;

  if VUNLIKELY (!has_inited_.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                     std::memory_order_relaxed)) {
    return;
  }

  reconnect_timer_.attach(&reconnect_loop_);
  reconnect_timer_.set_loop_count(1);
  reconnect_timer_.set_callback([this]() { arm_reconnect_timer_on_loop(); });

  message_loop_.async_run();
  reconnect_loop_.async_run();
}

void MqttFactory::deinit() {
  bool expected = true;

  if VUNLIKELY (!has_inited_.compare_exchange_strong(expected, false, std::memory_order_acq_rel,
                                                     std::memory_order_relaxed)) {
    return;
  }

  const bool in_reconnect_loop = reconnect_loop_.is_in_same_thread();

  if VLIKELY (!in_reconnect_loop) {
    reconnect_timer_.detach();
  }

  reconnect_loop_.quit();

  if VLIKELY (!in_reconnect_loop) {
    reconnect_loop_.wait_for_quit();
  }

  const bool in_loop = message_loop_.is_in_same_thread();
  std::atomic_bool cleaned{false};

  if (in_loop) {
    cleanup();
    cleaned.store(true, std::memory_order_release);
  } else if VLIKELY (post_connection_task(message_loop_, [this, &cleaned]() {
                       cleanup();
                       cleaned.store(true, std::memory_order_release);
                     })) {
    message_loop_.wait_for_idle();
  }

  message_loop_.quit();

  if VLIKELY (!in_loop) {
    message_loop_.wait_for_quit();
  }

  if VUNLIKELY (!cleaned.load(std::memory_order_acquire)) {
    cleanup();
  }
}

void MqttFactory::cleanup() {
  {
    std::lock_guard lock(sub_mtx_);
    subscription_callbacks_.clear();
    wildcard_sub_count_ = 0;
  }

  {
    std::lock_guard lock(connection_mtx_);
    connection_callbacks_.clear();
  }

  {
    std::lock_guard lock(reconnect_mtx_);
    scheduled_reconnect_deadline_ms_.reset();
  }

  std::map<MqttSessionConfig, SessionPtr> sessions;
  {
    std::lock_guard lock(client_mtx_);
    sessions.swap(client_map_);
  }

  for (auto& [config, session] : sessions) {
    (void)config;

    if (!session) {
      continue;
    }

    std::lock_guard session_lock(session->mtx);
    session->closing = true;
    session->reconnect_exhausted = true;
    session->next_reconnect_ms = 0U;

    if (session->context) {
      session->context->factory.store(nullptr, std::memory_order_release);
    }

    if (session->client && MQTTClient_isConnected(session->client)) {
      MQTTClient_disconnect(session->client, 1000);
    }
  }

  for (auto& [config, session] : sessions) {
    (void)config;

    if (!session) {
      continue;
    }

    std::lock_guard session_lock(session->mtx);

    if (session->client) {
      MQTTClient_destroy(&session->client);
    }

    session->connected.store(false, std::memory_order_release);
    session->reconnect_attempts = 0U;
    session->dirty_topics.clear();
    session->pending_unsubscribes.clear();
  }
}

void MqttFactory::encode_header(const MqttHeader& header, int32_t domain, uint8_t* buf) {
  encode_u64be(buf + 0, header.guid);
  encode_u64be(buf + 8, header.timestamp);
  encode_u64be(buf + 16, (static_cast<uint64_t>(domain) << 32U) | static_cast<uint32_t>(header.channel));
  encode_u64be(buf + 24, header.seq);
}

bool MqttFactory::decode_header(MqttHeader& header, int32_t domain, const Bytes& packet) {
  if VUNLIKELY (packet.size() < kMqttHeaderSize) {
    VLOG_E("MqttFactory: Failed to decode message header.");
    return false;
  }

  const auto* data = packet.data();
  const auto channel = decode_u64be(data + 16);

  if VUNLIKELY ((channel >> 32U) != static_cast<uint32_t>(domain)) {
    return false;
  }

  header.guid = decode_u64be(data + 0);
  header.timestamp = decode_u64be(data + 8);
  header.channel = static_cast<uint32_t>(channel);
  header.seq = decode_u64be(data + 24);

  return true;
}

int MqttFactory::get_default_domain_id() {
  const std::string global_domain = MqttTransport::get_global_property("mqtt.domain");

  if (!global_domain.empty()) {
    int parsed = 0;

    if (parse_int_value(global_domain, parsed) && parsed >= 0) {
      return parsed;
    }

    VLOG_W("MqttFactory: Invalid global mqtt.domain='", global_domain, "', falling back to env/default.");
  }

  const std::string env_domain = Utils::get_env("VLINK_MQTT_DOMAIN");

  if (!env_domain.empty()) {
    int parsed = 0;

    if (parse_int_value(env_domain, parsed) && parsed >= 0) {
      return parsed;
    }

    VLOG_W("MqttFactory: Invalid VLINK_MQTT_DOMAIN='", env_domain, "', keeping default 0.");
  }

  return 0;
}

int MqttFactory::get_default_qos() {
  const std::string global_qos = MqttTransport::get_global_property("mqtt.qos");

  if (!global_qos.empty()) {
    int parsed = 1;

    if (parse_int_value(global_qos, parsed) && parsed >= 0 && parsed <= 2) {
      return parsed;
    }

    VLOG_W("MqttFactory: Invalid global mqtt.qos='", global_qos, "', falling back to env/default.");
  }

  const std::string env_qos = Utils::get_env("VLINK_MQTT_QOS");

  if (!env_qos.empty()) {
    int parsed = 1;

    if (parse_int_value(env_qos, parsed) && parsed >= 0 && parsed <= 2) {
      return parsed;
    }

    VLOG_W("MqttFactory: Invalid VLINK_MQTT_QOS='", env_qos, "', keeping default 1.");
  }

  return 1;
}

MqttEndpointConfig MqttFactory::resolve_config(const MqttTransport& transport,
                                               const Transport::PropertiesMap& node_properties) {
  static constexpr std::array<std::pair<const char*, const char*>, 11> kEnvironmentProperties{{
      {"VLINK_MQTT_BROKER", "mqtt.broker"},
      {"VLINK_MQTT_CLIENT_ID", "mqtt.client_id"},
      {"VLINK_MQTT_USERNAME", "mqtt.username"},
      {"VLINK_MQTT_PASSWORD", "mqtt.password"},
      {"VLINK_MQTT_CLEAN_SESSION", "mqtt.clean_session"},
      {"VLINK_MQTT_KEEPALIVE", "mqtt.keepalive"},
      {"VLINK_MQTT_CONNECT_TIMEOUT", "mqtt.connect_timeout"},
      {"VLINK_MQTT_AUTO_RECONNECT", "mqtt.auto_reconnect"},
      {"VLINK_MQTT_RECONNECT_INTERVAL_MS", "mqtt.reconnect_interval_ms"},
      {"VLINK_MQTT_RECONNECT_MAX_INTERVAL_MS", "mqtt.reconnect_max_interval_ms"},
      {"VLINK_MQTT_RECONNECT_MAX_RETRIES", "mqtt.reconnect_max_retries"},
  }};

  static constexpr std::array<const char*, 18> kKnownProperties{{
      "mqtt.broker",
      "mqtt.client_id",
      "mqtt.username",
      "mqtt.password",
      "mqtt.domain",
      "mqtt.qos",
      "mqtt.clean_session",
      "mqtt.keepalive",
      "mqtt.connect_timeout",
      "mqtt.auto_reconnect",
      "mqtt.reconnect_interval_ms",
      "mqtt.reconnect_max_interval_ms",
      "mqtt.reconnect_max_retries",
      "mqtt.retained",
      "mqtt.will.topic",
      "mqtt.will.payload",
      "mqtt.will.qos",
      "mqtt.will.retained",
  }};

  MqttEndpointConfig endpoint;
  auto& config = endpoint.session;
  config.domain = transport.domain;
  config.broker = "tcp://localhost:1883";
  endpoint.qos = transport.qos;

  Transport::PropertiesMap ssl_properties;

  auto apply_property = [&transport, &endpoint, &config, &ssl_properties](
                            const std::string& key, const std::string& value, bool is_node_layer) {
    if (!Helpers::has_startwith(key, "mqtt.")) {
      if (value.empty()) {
        if (is_node_layer) {
          ssl_properties.erase(key);
        }
      } else {
        ssl_properties[key] = value;
      }

      return;
    }

    if (std::none_of(kKnownProperties.begin(), kKnownProperties.end(),
                     [&key](const char* known) { return key == known; })) {
      VLOG_W("MqttFactory: Unknown property [", key, "], ignoring.");
      return;
    }

    if (value.empty()) {
      if (!is_node_layer) {
        return;
      }

      if (key == "mqtt.broker") {
        config.broker = "tcp://localhost:1883";
      } else if (key == "mqtt.client_id") {
        config.client_id.clear();
      } else if (key == "mqtt.username") {
        config.username.clear();
      } else if (key == "mqtt.password") {
        config.password.clear();
      } else if (key == "mqtt.domain") {
        config.domain = transport.domain;
      } else if (key == "mqtt.qos") {
        endpoint.qos = transport.qos;
      } else if (key == "mqtt.clean_session") {
        config.clean_session = true;
      } else if (key == "mqtt.keepalive") {
        config.keepalive = 60;
      } else if (key == "mqtt.connect_timeout") {
        config.connect_timeout = 5;
      } else if (key == "mqtt.auto_reconnect") {
        config.reconnect.auto_reconnect = true;
      } else if (key == "mqtt.reconnect_interval_ms") {
        config.reconnect.initial_interval_ms = 1000U;
      } else if (key == "mqtt.reconnect_max_interval_ms") {
        config.reconnect.max_interval_ms = 30000U;
      } else if (key == "mqtt.reconnect_max_retries") {
        config.reconnect.max_retries = 0U;
      } else if (key == "mqtt.retained") {
        endpoint.retained = false;
      } else if (key == "mqtt.will.topic") {
        config.will_topic.clear();
      } else if (key == "mqtt.will.payload") {
        config.will_payload.clear();
      } else if (key == "mqtt.will.qos") {
        config.will_qos = 0;
      } else if (key == "mqtt.will.retained") {
        config.will_retained = false;
      }

      return;
    }

    if (key == "mqtt.broker") {
      const std::string_view trimmed = Helpers::trim_string_view(value);

      if (!trimmed.empty()) {
        config.broker.assign(trimmed.data(), trimmed.size());
      } else if (is_node_layer) {
        config.broker = "tcp://localhost:1883";
      }
    } else if (key == "mqtt.client_id") {
      config.client_id = value;
    } else if (key == "mqtt.username") {
      config.username = value;
    } else if (key == "mqtt.password") {
      config.password = value;
    } else if (key == "mqtt.domain") {
      if (!is_node_layer) {
        return;
      }

      int parsed = 0;

      if (parse_int_value(value, parsed) && parsed >= 0) {
        config.domain = parsed;
      } else {
        VLOG_W("MqttFactory: Invalid mqtt.domain='", value, "', keeping domain=", config.domain, ".");
      }
    } else if (key == "mqtt.qos") {
      if (!is_node_layer) {
        return;
      }

      int parsed = 1;

      if (parse_int_value(value, parsed) && parsed >= 0 && parsed <= 2) {
        endpoint.qos = parsed;
      } else {
        VLOG_W("MqttFactory: Invalid mqtt.qos='", value, "', keeping qos=", endpoint.qos, ".");
      }
    } else if (key == "mqtt.clean_session") {
      bool parsed = true;

      if (parse_bool_value(value, parsed)) {
        config.clean_session = parsed;
      } else {
        VLOG_W("MqttFactory: Invalid mqtt.clean_session='", value, "', keeping ",
               config.clean_session ? "true" : "false", ".");
      }
    } else if (key == "mqtt.keepalive") {
      int parsed = 60;

      if (parse_int_value(value, parsed) && parsed >= 0 && parsed <= 65535) {
        config.keepalive = parsed;
      } else {
        VLOG_W("MqttFactory: Invalid mqtt.keepalive='", value, "', keeping ", config.keepalive, ".");
      }
    } else if (key == "mqtt.connect_timeout") {
      int parsed = 5;

      if (parse_int_value(value, parsed) && parsed > 0 && parsed <= std::numeric_limits<int>::max() / 1000) {
        config.connect_timeout = parsed;
      } else {
        VLOG_W("MqttFactory: Invalid mqtt.connect_timeout='", value, "', keeping ", config.connect_timeout, ".");
      }
    } else if (key == "mqtt.auto_reconnect") {
      bool parsed = true;

      if (parse_bool_value(value, parsed)) {
        config.reconnect.auto_reconnect = parsed;
      } else {
        VLOG_W("MqttFactory: Invalid mqtt.auto_reconnect='", value, "', keeping ",
               config.reconnect.auto_reconnect ? "true" : "false", ".");
      }
    } else if (key == "mqtt.reconnect_interval_ms") {
      uint32_t parsed = 1000U;

      if (parse_u32_value(value, parsed) && parsed >= 10U) {
        config.reconnect.initial_interval_ms = parsed;
      } else {
        VLOG_W("MqttFactory: Invalid mqtt.reconnect_interval_ms='", value, "', keeping ",
               config.reconnect.initial_interval_ms, ".");
      }
    } else if (key == "mqtt.reconnect_max_interval_ms") {
      uint32_t parsed = 30000U;

      if (parse_u32_value(value, parsed) && parsed >= 10U) {
        config.reconnect.max_interval_ms = parsed;
      } else {
        VLOG_W("MqttFactory: Invalid mqtt.reconnect_max_interval_ms='", value, "', keeping ",
               config.reconnect.max_interval_ms, ".");
      }
    } else if (key == "mqtt.reconnect_max_retries") {
      uint32_t parsed = 0U;

      if (parse_u32_value(value, parsed)) {
        config.reconnect.max_retries = parsed;
      } else {
        VLOG_W("MqttFactory: Invalid mqtt.reconnect_max_retries='", value, "', keeping ", config.reconnect.max_retries,
               ".");
      }
    } else if (key == "mqtt.retained") {
      bool parsed = false;

      if (parse_bool_value(value, parsed)) {
        endpoint.retained = parsed;
      } else {
        VLOG_W("MqttFactory: Invalid mqtt.retained='", value, "', keeping ", endpoint.retained ? "true" : "false", ".");
      }
    } else if (key == "mqtt.will.topic") {
      if VUNLIKELY (is_mqtt_wildcard(value)) {
        VLOG_W("MqttFactory: Invalid mqtt.will.topic='", value, "' (wildcards are not allowed), ignoring.");
      } else {
        config.will_topic = value;
      }
    } else if (key == "mqtt.will.payload") {
      if (value.size() <= 65535U) {
        config.will_payload = value;
      } else {
        VLOG_W("MqttFactory: mqtt.will.payload exceeds 65535 bytes, ignoring.");
      }
    } else if (key == "mqtt.will.qos") {
      int parsed = 0;

      if (parse_int_value(value, parsed) && parsed >= 0 && parsed <= 2) {
        config.will_qos = parsed;
      } else {
        VLOG_W("MqttFactory: Invalid mqtt.will.qos='", value, "', keeping ", config.will_qos, ".");
      }
    } else if (key == "mqtt.will.retained") {
      bool parsed = false;

      if (parse_bool_value(value, parsed)) {
        config.will_retained = parsed;
      } else {
        VLOG_W("MqttFactory: Invalid mqtt.will.retained='", value, "', keeping ",
               config.will_retained ? "true" : "false", ".");
      }
    }
  };

  for (const auto& [environment, property] : kEnvironmentProperties) {
    const std::string value = Utils::get_env(environment);

    if (!value.empty()) {
      apply_property(property, value, false);
    }
  }

  for (const auto& [key, value] : MqttTransport::get_global_all_properties()) {
    apply_property(key, value, false);
  }

  if (!transport.fragment.empty()) {
    size_t pos = 0U;

    while (pos <= transport.fragment.size()) {
      const size_t hash_pos = transport.fragment.find('#', pos);
      std::string_view segment = (hash_pos == std::string::npos)
                                     ? std::string_view(transport.fragment).substr(pos)
                                     : std::string_view(transport.fragment).substr(pos, hash_pos - pos);
      segment = Helpers::trim_string_view(segment);

      while (!segment.empty()) {
        const size_t first_comma = segment.find(',');

        if (first_comma != std::string_view::npos &&
            equals_raw_token(Helpers::trim_string_view(segment.substr(0, first_comma)))) {
          endpoint.raw = true;
          segment = Helpers::trim_string_view(segment.substr(first_comma + 1U));
          continue;
        }

        const size_t last_comma = segment.rfind(',');

        if (last_comma != std::string_view::npos &&
            equals_raw_token(Helpers::trim_string_view(segment.substr(last_comma + 1U)))) {
          endpoint.raw = true;
          segment = Helpers::trim_string_view(segment.substr(0, last_comma));
          continue;
        }

        break;
      }

      if (!segment.empty()) {
        if (equals_raw_token(segment)) {
          endpoint.raw = true;
        } else {
          config.broker.assign(segment.data(), segment.size());
        }
      }

      if (hash_pos == std::string::npos) {
        break;
      }

      pos = hash_pos + 1U;
    }
  }

  for (const auto& [key, value] : node_properties) {
    apply_property(key, value, true);
  }

  if (!config.reconnect.auto_reconnect) {
    config.reconnect.initial_interval_ms = 1000U;
    config.reconnect.max_interval_ms = 30000U;
    config.reconnect.max_retries = 0U;
  } else if (config.reconnect.max_interval_ms < config.reconnect.initial_interval_ms) {
    config.reconnect.max_interval_ms = config.reconnect.initial_interval_ms;
  }

  if (config.will_topic.empty()) {
    config.will_payload.clear();
    config.will_qos = 0;
    config.will_retained = false;
  }

  config.ssl = SslOptions::parse_from(ssl_properties);
  const bool ssl_cfg_valid = config.ssl.is_valid();
  config.broker = promote_ssl_uri(std::move(config.broker), ssl_cfg_valid);
  const bool use_ssl = ssl_cfg_valid || is_ssl_uri(config.broker);

  if (!use_ssl) {
    config.ssl = SslOptions{};
  } else if VUNLIKELY (!config.ssl.server_name.empty()) {
    VLOG_W("MqttFactory: ssl.server_name (SNI) is not supported by Paho MQTT C.");
  }

  config.ssl.server_name.clear();

  return endpoint;
}

MqttFactory::SessionPtr MqttFactory::get_or_create_session(const MqttSessionConfig& config) {
  SessionPtr session;

  {
    std::lock_guard lock(client_mtx_);
    auto [iter, inserted] = client_map_.try_emplace(config);

    if (inserted || !iter->second) {
      session = std::make_shared<SessionEntry>();
      session->id = next_session_id_++;
      session->config = config;
      session->context = std::make_unique<ClientContext>();
      session->context->session_id = session->id;
      session->context->session = session;
      iter->second = session;
    } else {
      session = iter->second;
    }
  }

  int rc = MQTTCLIENT_SUCCESS;
  std::optional<uint64_t> reconnect_deadline;

  {
    std::lock_guard session_lock(session->mtx);

    if (!session->closing && !session->ssl_unsupported &&
        (!session->client || !MQTTClient_isConnected(session->client)) && session->next_reconnect_ms == 0U) {
      session->reconnect_attempts = 0U;
      session->reconnect_exhausted = false;
      rc = connect_session_locked(*session);

      if (rc == MQTTCLIENT_SSL_NOT_SUPPORTED) {
        session->ssl_unsupported = true;
      } else if (rc != MQTTCLIENT_SUCCESS) {
        reconnect_deadline = arm_initial_reconnect_locked(*session, monotonic_now_ms());
      }
    }
  }

  if (reconnect_deadline.has_value()) {
    schedule_reconnect_at(*reconnect_deadline);
  }

  return session;
}

bool MqttFactory::is_session_connected(const SessionPtr& session) {
  if VUNLIKELY (!session || !session->connected.load(std::memory_order_acquire)) {
    return false;
  }

  std::lock_guard session_lock(session->mtx);

  return !session->closing && session->connected.load(std::memory_order_relaxed) && session->client != nullptr &&
         MQTTClient_isConnected(session->client) != 0;
}

MessageLoop& MqttFactory::get_message_loop() { return message_loop_; }

void MqttFactory::subscribe_topic(void* owner, const SessionPtr& session, const std::string& topic, int qos,
                                  Function<void(MqttReceivedPacket&)>&& callback) {
  if (!session) {
    return;
  }

  MqttSubscriptionID subscription_id = MqttSubscriptionID{session->id, topic};
  int target_qos = qos;
  bool should_subscribe = false;
  std::optional<uint64_t> reconnect_deadline;

  {
    std::lock_guard session_lock(session->mtx);

    if (session->closing || session->ssl_unsupported) {
      return;
    }

    if ((!session->client || !MQTTClient_isConnected(session->client)) && session->next_reconnect_ms == 0U &&
        !session->reconnect_exhausted) {
      const int rc = connect_session_locked(*session);

      if VUNLIKELY (rc == MQTTCLIENT_SSL_NOT_SUPPORTED) {
        session->ssl_unsupported = true;
        return;
      }
    }

    {
      std::lock_guard lock(sub_mtx_);

      auto& owner_map = subscription_callbacks_[std::move(subscription_id)];
      int old_target_qos = 0;

      for (const auto& owner_entry : owner_map) {
        old_target_qos = std::max(old_target_qos, owner_entry.second.qos);
      }

      bool had_subscription = !owner_map.empty();

      if (!had_subscription && is_mqtt_wildcard(topic)) {
        ++wildcard_sub_count_;
      }

      owner_map[owner] = Subscription{qos, std::move(callback)};

      for (const auto& owner_entry : owner_map) {
        target_qos = std::max(target_qos, owner_entry.second.qos);
      }

      should_subscribe = !had_subscription || target_qos != old_target_qos;
    }

    session->pending_unsubscribes.erase(topic);

    if (should_subscribe) {
      if (session->client && MQTTClient_isConnected(session->client)) {
        int rc = MQTTClient_subscribe(session->client, topic.c_str(), target_qos);

        if VUNLIKELY (rc != MQTTCLIENT_SUCCESS) {
          VLOG_E("MqttFactory: Failed to subscribe to topic '", topic, "', rc=", rc, ".");
          session->dirty_topics.emplace(topic);
        } else {
          session->dirty_topics.erase(topic);
        }
      } else {
        session->dirty_topics.emplace(topic);
      }
    }

    if (!session->client || !MQTTClient_isConnected(session->client) || !session->dirty_topics.empty() ||
        !session->pending_unsubscribes.empty()) {
      reconnect_deadline = arm_initial_reconnect_locked(*session, monotonic_now_ms());
    } else {
      session->reconnect_attempts = 0U;
      session->next_reconnect_ms = 0U;
      session->reconnect_exhausted = false;
    }
  }

  if (reconnect_deadline.has_value()) {
    schedule_reconnect_at(*reconnect_deadline);
  }
}

void MqttFactory::unsubscribe_topic(void* owner, const SessionPtr& session, const std::string& topic) {
  if (!session) {
    return;
  }

  MqttSubscriptionID subscription_id = MqttSubscriptionID{session->id, topic};
  bool should_unsubscribe = false;
  bool should_resubscribe = false;
  int old_target_qos = 0;
  int target_qos = 0;
  std::optional<uint64_t> reconnect_deadline;

  auto update_subscriptions = [this, &subscription_id, &old_target_qos, owner, &topic, &should_unsubscribe, &target_qos,
                               &should_resubscribe]() -> bool {
    std::lock_guard lock(sub_mtx_);

    auto iter = subscription_callbacks_.find(subscription_id);

    if (iter == subscription_callbacks_.end()) {
      return false;
    }

    for (const auto& owner_entry : iter->second) {
      old_target_qos = std::max(old_target_qos, owner_entry.second.qos);
    }

    if (iter->second.erase(owner) == 0U) {
      return false;
    }

    if (iter->second.empty()) {
      if (is_mqtt_wildcard(topic) && wildcard_sub_count_ > 0U) {
        --wildcard_sub_count_;
      }

      subscription_callbacks_.erase(iter);
      should_unsubscribe = true;
    } else {
      for (const auto& owner_entry : iter->second) {
        target_qos = std::max(target_qos, owner_entry.second.qos);
      }

      should_resubscribe = target_qos != old_target_qos;
    }

    return true;
  };

  {
    std::lock_guard session_lock(session->mtx);

    if (!update_subscriptions()) {
      return;
    }

    if (should_unsubscribe) {
      session->dirty_topics.erase(topic);
    }

    if (session->closing) {
      return;
    }

    if (!session->client || MQTTClient_isConnected(session->client) == 0) {
      if (should_unsubscribe && !session->config.clean_session) {
        session->pending_unsubscribes.emplace(topic);
      }

      return;
    }

    if (should_unsubscribe) {
      const int rc = MQTTClient_unsubscribe(session->client, topic.c_str());

      if VUNLIKELY (rc != MQTTCLIENT_SUCCESS) {
        VLOG_E("MqttFactory: Failed to unsubscribe from topic '", topic, "', rc=", rc, ".");

        if (!session->config.clean_session) {
          session->pending_unsubscribes.emplace(topic);
          reconnect_deadline = arm_initial_reconnect_locked(*session, monotonic_now_ms());
        }
      } else {
        session->pending_unsubscribes.erase(topic);
      }
    } else if (should_resubscribe) {
      const int rc = MQTTClient_subscribe(session->client, topic.c_str(), target_qos);

      if VUNLIKELY (rc != MQTTCLIENT_SUCCESS) {
        VLOG_E("MqttFactory: Failed to resubscribe to topic '", topic, "', rc=", rc, ".");
        session->dirty_topics.emplace(topic);
        reconnect_deadline = arm_initial_reconnect_locked(*session, monotonic_now_ms());
      } else {
        session->dirty_topics.erase(topic);
      }
    }

    if (session->dirty_topics.empty() && session->pending_unsubscribes.empty()) {
      session->reconnect_attempts = 0U;
      session->next_reconnect_ms = 0U;
      session->reconnect_exhausted = false;
    }
  }

  if (reconnect_deadline.has_value()) {
    schedule_reconnect_at(*reconnect_deadline);
  }
}

bool MqttFactory::publish_topic(const SessionPtr& session, const std::string& topic, const uint8_t* payload,
                                size_t payload_size, int qos, bool retained) {
  if VUNLIKELY (!session) {
    return false;
  }

  if VUNLIKELY (payload_size > static_cast<size_t>(std::numeric_limits<int>::max())) {
    VLOG_E("MqttFactory: Payload is too large for MQTTClient_publish, size=", payload_size, ".");
    return false;
  }

  std::lock_guard session_lock(session->mtx);

  if VUNLIKELY (session->closing || !session->client || !MQTTClient_isConnected(session->client)) {
    return false;
  }

  int rc = MQTTClient_publish(session->client, topic.c_str(), static_cast<int>(payload_size),
                              const_cast<uint8_t*>(payload), qos, retained ? 1 : 0, nullptr);

  return rc == MQTTCLIENT_SUCCESS;
}

void MqttFactory::register_connection_callback(void* owner, const SessionPtr& session,
                                               Function<void(bool)>&& callback) {
  if (!session) {
    return;
  }

  std::lock_guard lock(connection_mtx_);
  connection_callbacks_[owner] = {session->id, std::move(callback)};
}

void MqttFactory::unregister_connection_callback(void* owner) {
  std::lock_guard lock(connection_mtx_);
  connection_callbacks_.erase(owner);
}

uint32_t MqttFactory::compute_reconnect_delay_ms(const MqttReconnectConfig& config, uint32_t attempts) {
  uint64_t delay = config.initial_interval_ms;

  for (uint32_t i = 0U; i < attempts && delay < config.max_interval_ms; ++i) {
    if (delay > config.max_interval_ms / 2U) {
      delay = config.max_interval_ms;
      break;
    }

    delay *= 2U;
  }

  return static_cast<uint32_t>(delay);
}

std::optional<uint64_t> MqttFactory::arm_initial_reconnect_locked(SessionEntry& session, uint64_t now_ms) {
  const auto& policy = session.config.reconnect;

  if (session.closing || session.ssl_unsupported || !policy.auto_reconnect) {
    session.reconnect_exhausted = true;
    session.next_reconnect_ms = 0U;
    return std::nullopt;
  }

  if (session.reconnect_exhausted) {
    return std::nullopt;
  }

  if (session.next_reconnect_ms != 0U) {
    return session.next_reconnect_ms;
  }

  const uint32_t delay_ms = compute_reconnect_delay_ms(policy, session.reconnect_attempts);
  session.next_reconnect_ms = now_ms + delay_ms;
  return session.next_reconnect_ms;
}

std::optional<uint64_t> MqttFactory::advance_reconnect_failure_locked(SessionEntry& session, uint64_t now_ms) {
  const auto& policy = session.config.reconnect;

  if (session.closing || session.ssl_unsupported || !policy.auto_reconnect) {
    session.reconnect_exhausted = true;
    session.next_reconnect_ms = 0U;
    return std::nullopt;
  }

  ++session.reconnect_attempts;

  if (policy.max_retries > 0U && session.reconnect_attempts >= policy.max_retries) {
    if (!session.reconnect_exhausted) {
      VLOG_W("MqttFactory: Reached mqtt.reconnect_max_retries=", policy.max_retries,
             ", stopping reconnect for broker=", sanitize_broker_uri(session.config.broker), ".");
      session.reconnect_exhausted = true;
    }

    session.next_reconnect_ms = 0U;
    return std::nullopt;
  }

  const uint32_t delay_ms = compute_reconnect_delay_ms(policy, session.reconnect_attempts);
  session.next_reconnect_ms = now_ms + delay_ms;
  return session.next_reconnect_ms;
}

int MqttFactory::connect_session_locked(SessionEntry& session, bool retry_dirty) {
  if (session.closing) {
    return MQTTCLIENT_FAILURE;
  }

  const auto& config = session.config;

  if (session.client && MQTTClient_isConnected(session.client)) {
    if (!retry_dirty || (session.dirty_topics.empty() && session.pending_unsubscribes.empty())) {
      return MQTTCLIENT_SUCCESS;
    }

    if (restore_subscriptions_locked(session, true)) {
      session.reconnect_attempts = 0U;
      session.next_reconnect_ms = 0U;
      session.reconnect_exhausted = false;
      return MQTTCLIENT_SUCCESS;
    }

    return MQTTCLIENT_FAILURE;
  }

  const auto& ssl_cfg = config.ssl;
  const bool ssl_cfg_valid = ssl_cfg.is_valid();
  const std::string& broker = config.broker;
  const bool use_ssl = ssl_cfg_valid || is_ssl_uri(broker);

#ifndef VLINK_MQTT_HAS_SSL
  if VUNLIKELY (use_ssl) {
    VLOG_E("MqttFactory: TLS/SSL requested but linked without paho-mqtt3cs SSL support.");
    return MQTTCLIENT_SSL_NOT_SUPPORTED;
  }
#endif

  set_connection_state_locked(session, false);

  MQTTClient_connectOptions conn_opts = MQTTClient_connectOptions_initializer;
  conn_opts.keepAliveInterval = config.keepalive;
  conn_opts.connectTimeout = config.connect_timeout;
  conn_opts.cleansession = config.clean_session ? 1 : 0;

  if (!config.username.empty()) {
    conn_opts.username = config.username.c_str();
  }

  if (!config.password.empty()) {
    conn_opts.password = config.password.c_str();
  }

  MQTTClient_willOptions will_opts = MQTTClient_willOptions_initializer;

  if (!config.will_topic.empty()) {
    will_opts.topicName = config.will_topic.c_str();
    will_opts.message = nullptr;
    will_opts.payload.len = static_cast<int>(config.will_payload.size());
    will_opts.payload.data = config.will_payload.empty() ? nullptr : config.will_payload.data();
    will_opts.qos = config.will_qos;
    will_opts.retained = config.will_retained ? 1 : 0;
    conn_opts.will = &will_opts;
  }

  MQTTClient_SSLOptions ssl_opts = MQTTClient_SSLOptions_initializer;

  if (use_ssl) {
    if (!ssl_cfg.ca_file.empty()) {
      ssl_opts.trustStore = ssl_cfg.ca_file.c_str();
    }

    if (!ssl_cfg.cert_file.empty()) {
      ssl_opts.keyStore = ssl_cfg.cert_file.c_str();
    }

    if (!ssl_cfg.key_file.empty()) {
      ssl_opts.privateKey = ssl_cfg.key_file.c_str();
    }

    if (!ssl_cfg.key_password.empty()) {
      ssl_opts.privateKeyPassword = ssl_cfg.key_password.c_str();
    }

    if (!ssl_cfg.ciphers.empty()) {
      ssl_opts.enabledCipherSuites = ssl_cfg.ciphers.c_str();
    }

    ssl_opts.enableServerCertAuth = ssl_cfg.verify_peer ? 1 : 0;
    apply_mqtt_ssl_verify(ssl_opts, ssl_cfg.verify_peer);

    conn_opts.ssl = &ssl_opts;
  }

  if (!session.client) {
    session.context->factory.store(this, std::memory_order_release);
    session.context->session_id = session.id;

    std::string client_id = !config.client_id.empty() ? config.client_id
                                                      : ("vlink_mqtt_" + std::to_string(config.domain) + "_" +
                                                         Uuid::generate_random().to_compact_string().substr(0, 12));

    MQTTClient raw_client = nullptr;
    int rc = MQTTClient_create(&raw_client, broker.c_str(), client_id.c_str(), MQTTCLIENT_PERSISTENCE_NONE, nullptr);

    if VUNLIKELY (rc != MQTTCLIENT_SUCCESS) {
      VLOG_E("MqttFactory: Failed to invoke [MQTTClient_create], rc=", rc, ".");
      return MQTTCLIENT_FAILURE;
    }

    rc = MQTTClient_setCallbacks(raw_client, session.context.get(), on_connection_lost, on_message_arrived,
                                 on_delivered);

    if VUNLIKELY (rc != MQTTCLIENT_SUCCESS) {
      VLOG_E("MqttFactory: Failed to invoke [MQTTClient_setCallbacks], rc=", rc, ".");
      MQTTClient_destroy(&raw_client);
      return MQTTCLIENT_FAILURE;
    }

    session.client = raw_client;
  }

  ClientContext* ctx = session.context.get();
  int rc = MQTTClient_connect(session.client, &conn_opts);

  if VUNLIKELY (rc != MQTTCLIENT_SUCCESS) {
    if (ctx->last_failed_rc != rc) {
      VLOG_E("MqttFactory: Failed to invoke [MQTTClient_connect], broker=", sanitize_broker_uri(broker), " rc=", rc,
             ".");
      ctx->last_failed_rc = rc;
    }

    return MQTTCLIENT_FAILURE;
  }

  ctx->last_failed_rc = 0;

  set_connection_state_locked(session, true);

  if (!restore_subscriptions_locked(session, false)) {
    return MQTTCLIENT_FAILURE;
  }

  session.reconnect_attempts = 0U;
  session.next_reconnect_ms = 0U;
  session.reconnect_exhausted = false;
  return MQTTCLIENT_SUCCESS;
}

bool MqttFactory::restore_subscriptions_locked(SessionEntry& session, bool only_dirty) {
  if (!session.pending_unsubscribes.empty()) {
    std::unordered_set<std::string> failed_unsubscribes;

    for (const auto& topic : session.pending_unsubscribes) {
      const int rc = MQTTClient_unsubscribe(session.client, topic.c_str());

      if VUNLIKELY (rc != MQTTCLIENT_SUCCESS) {
        VLOG_E("MqttFactory: Failed to flush pending unsubscribe for topic '", topic, "', rc=", rc, ".");
        failed_unsubscribes.emplace(topic);
      }
    }

    session.pending_unsubscribes = std::move(failed_unsubscribes);
  }

  std::vector<std::pair<std::string, int>> subscriptions;

  {
    std::lock_guard lock(sub_mtx_);
    auto iter = subscription_callbacks_.lower_bound({session.id, {}});

    for (; iter != subscription_callbacks_.end() && std::get<0>(iter->first) == session.id; ++iter) {
      if (iter->second.empty()) {
        continue;
      }

      const auto& topic = std::get<1>(iter->first);

      if (only_dirty && session.dirty_topics.count(topic) == 0U) {
        continue;
      }

      int qos = 0;

      for (const auto& owner_entry : iter->second) {
        qos = std::max(qos, owner_entry.second.qos);
      }

      subscriptions.emplace_back(topic, qos);
    }
  }

  std::unordered_set<std::string> failed_topics;

  for (const auto& [topic, qos] : subscriptions) {
    const int rc = MQTTClient_subscribe(session.client, topic.c_str(), qos);

    if VUNLIKELY (rc != MQTTCLIENT_SUCCESS) {
      VLOG_E("MqttFactory: Failed to subscribe to topic '", topic, "', rc=", rc, ".");
      failed_topics.emplace(topic);
    }
  }

  session.dirty_topics = std::move(failed_topics);
  return session.dirty_topics.empty() && session.pending_unsubscribes.empty();
}

void MqttFactory::set_connection_state_locked(SessionEntry& session, bool connected) {
  if (session.connected.load(std::memory_order_relaxed) == connected) {
    return;
  }

  session.connected.store(connected, std::memory_order_release);
  const uint64_t session_id = session.id;
  post_connection_task(message_loop_,
                       [this, session_id, connected]() { notify_connection_change(session_id, connected); });
}

void MqttFactory::notify_connection_change(uint64_t session_id, bool connected) {
  std::vector<Function<void(bool)>> callbacks;

  {
    std::lock_guard lock(connection_mtx_);

    for (const auto& callback_entry : connection_callbacks_) {
      if (callback_entry.second.first == session_id && callback_entry.second.second) {
        callbacks.emplace_back(callback_entry.second.second);
      }
    }
  }

  for (const auto& callback : callbacks) {
    callback(connected);
  }
}

void MqttFactory::schedule_reconnect_at(uint64_t deadline_ms) {
  if (!has_inited_.load(std::memory_order_acquire)) {
    return;
  }

  {
    std::lock_guard lock(reconnect_mtx_);

    if (scheduled_reconnect_deadline_ms_.has_value() && deadline_ms >= *scheduled_reconnect_deadline_ms_) {
      return;
    }

    scheduled_reconnect_deadline_ms_ = deadline_ms;
  }

  if VUNLIKELY (!post_connection_task(reconnect_loop_, [this]() { arm_reconnect_timer_on_loop(); })) {
    std::lock_guard lock(reconnect_mtx_);

    if (scheduled_reconnect_deadline_ms_.has_value() && *scheduled_reconnect_deadline_ms_ == deadline_ms) {
      scheduled_reconnect_deadline_ms_.reset();
    }
  }
}

void MqttFactory::arm_reconnect_timer_on_loop() {
  if (!has_inited_.load(std::memory_order_acquire)) {
    reconnect_timer_.stop();
    return;
  }

  std::optional<uint64_t> target_ms;

  {
    std::lock_guard lock(reconnect_mtx_);
    target_ms = scheduled_reconnect_deadline_ms_;
  }

  if (!target_ms.has_value()) {
    reconnect_timer_.stop();
    return;
  }

  const uint64_t now_ms = monotonic_now_ms();

  if (*target_ms > now_ms) {
    const uint64_t remaining = *target_ms - now_ms;
    const uint32_t delay_ms =
        static_cast<uint32_t>(std::min<uint64_t>(remaining, std::numeric_limits<uint32_t>::max()));
    reconnect_timer_.stop();
    reconnect_timer_.set_interval(delay_ms);
    reconnect_timer_.restart();
    return;
  }

  {
    std::lock_guard lock(reconnect_mtx_);

    if (!scheduled_reconnect_deadline_ms_.has_value() || *scheduled_reconnect_deadline_ms_ > now_ms) {
      return;
    }

    scheduled_reconnect_deadline_ms_.reset();
  }

  reconnect_timer_.stop();

  const auto next_deadline = reconnect_all();

  if (next_deadline.has_value()) {
    schedule_reconnect_at(*next_deadline);
  }
}

void MqttFactory::handle_disconnect_event(const SessionPtr& session, const std::string& reason) {
  if (!session) {
    return;
  }

  VLOG_W("MqttFactory: Connection lost, cause: ", reason, ".");

  std::optional<uint64_t> reconnect_deadline;

  {
    std::lock_guard session_lock(session->mtx);

    if (session->closing) {
      return;
    }

    if (session->client && MQTTClient_isConnected(session->client)) {
      return;
    }

    const bool was_healthy = session->connected.load(std::memory_order_relaxed) && session->dirty_topics.empty() &&
                             session->pending_unsubscribes.empty();
    set_connection_state_locked(*session, false);

    if (session->config.reconnect.auto_reconnect && !session->ssl_unsupported) {
      if (was_healthy) {
        session->reconnect_attempts = 0U;
        session->reconnect_exhausted = false;
        session->next_reconnect_ms = monotonic_now_ms() + session->config.reconnect.initial_interval_ms;
        reconnect_deadline = session->next_reconnect_ms;
      } else {
        reconnect_deadline = arm_initial_reconnect_locked(*session, monotonic_now_ms());
      }
    }
  }

  if (reconnect_deadline.has_value()) {
    schedule_reconnect_at(*reconnect_deadline);
  }
}

int MqttFactory::on_message_arrived(void* context, char* topic_name, int topic_len, MQTTClient_message* message) {
  auto* client_context = static_cast<ClientContext*>(context);

  auto* factory = client_context ? client_context->factory.load(std::memory_order_acquire) : nullptr;

  if VUNLIKELY (!factory) {
    return 0;
  }

  if VUNLIKELY (!message || message->payloadlen < 0) {
    VLOG_E("MqttFactory: Received invalid MQTT message payload.");
    return 0;
  }

  MqttSubscriptionID subscription_id = MqttSubscriptionID{
      client_context->session_id,
      (topic_len > 0) ? std::string(topic_name, static_cast<size_t>(topic_len)) : std::string(topic_name)};

  const auto* payload = static_cast<const uint8_t*>(message->payload);
  const auto payload_len = static_cast<size_t>(message->payloadlen);
  const int32_t qos = message->qos;
  const bool retained = message->retained != 0;
  const bool dup = message->dup != 0;

  Bytes data_copy = Bytes::deep_copy(payload, payload_len);

  if VUNLIKELY (payload_len > 0U && data_copy.size() != payload_len) {
    VLOG_E("MqttFactory: Failed to allocate receive buffer, size=", payload_len, ".");
    return 0;
  }

  MQTTClient_freeMessage(&message);
  MQTTClient_free(topic_name);

  factory->message_loop_.post_task([factory, subscription_id = std::move(subscription_id), data = std::move(data_copy),
                                    qos, retained, dup]() mutable {
    std::vector<Function<void(MqttReceivedPacket&)>> callbacks;

    {
      std::lock_guard lock(factory->sub_mtx_);

      const auto& target_session = std::get<0>(subscription_id);
      const auto& target_topic = std::get<1>(subscription_id);

      auto iter = factory->subscription_callbacks_.find(subscription_id);

      if (iter != factory->subscription_callbacks_.end()) {
        callbacks.reserve(iter->second.size());

        for (const auto& owner_entry : iter->second) {
          if (owner_entry.second.callback) {
            callbacks.emplace_back(owner_entry.second.callback);
          }
        }
      }

      if VUNLIKELY (factory->wildcard_sub_count_ > 0) {
        auto scan_iter = factory->subscription_callbacks_.lower_bound({target_session, {}});

        for (; scan_iter != factory->subscription_callbacks_.end() && std::get<0>(scan_iter->first) == target_session;
             ++scan_iter) {
          const auto& filter_topic = std::get<1>(scan_iter->first);

          if (filter_topic == target_topic || !is_mqtt_wildcard(filter_topic)) {
            continue;
          }

          if (mqtt_topic_matches(filter_topic, target_topic)) {
            if (callbacks.empty()) {
              callbacks.reserve(scan_iter->second.size());
            }

            for (const auto& owner_entry : scan_iter->second) {
              if (owner_entry.second.callback) {
                callbacks.emplace_back(owner_entry.second.callback);
              }
            }
          }
        }
      }
    }

    auto& target_topic = std::get<1>(subscription_id);
    MqttReceivedPacket packet{data, target_topic, target_topic, qos, retained, dup, {}};

    for (const auto& callback : callbacks) {
      callback(packet);
    }
  });

  return 1;
}

// NOLINTNEXTLINE(readability-non-const-parameter)
void MqttFactory::on_connection_lost(void* context, char* cause) {
  auto* client_context = static_cast<ClientContext*>(context);

  auto* factory = client_context ? client_context->factory.load(std::memory_order_acquire) : nullptr;

  if VUNLIKELY (!factory) {
    return;
  }

  auto session = client_context->session.lock();

  if VUNLIKELY (!session) {
    return;
  }

  post_connection_task(factory->message_loop_,
                       [factory, session = std::move(session), reason = std::string(cause ? cause : "unknown")]() {
                         factory->handle_disconnect_event(session, reason);
                       });
}

void MqttFactory::on_delivered(void* context, MQTTClient_deliveryToken dt) {
  (void)context;
  (void)dt;
}

std::optional<uint64_t> MqttFactory::reconnect_all() {
  std::optional<uint64_t> earliest_deadline;
  std::vector<SessionPtr> sessions;

  {
    std::lock_guard client_lock(client_mtx_);
    sessions.reserve(client_map_.size());

    for (const auto& [config, session] : client_map_) {
      (void)config;

      if (session) {
        sessions.emplace_back(session);
      }
    }
  }

  auto track_deadline = [&earliest_deadline](uint64_t deadline_ms) {
    if (!earliest_deadline.has_value() || deadline_ms < *earliest_deadline) {
      earliest_deadline = deadline_ms;
    }
  };

  for (auto& session : sessions) {
    if (!has_inited_.load(std::memory_order_acquire)) {
      break;
    }

    std::lock_guard session_lock(session->mtx);

    if (session->closing || session->ssl_unsupported) {
      continue;
    }

    if (session->client && MQTTClient_isConnected(session->client) && session->dirty_topics.empty() &&
        session->pending_unsubscribes.empty()) {
      continue;
    }

    if (!session->config.reconnect.auto_reconnect || session->reconnect_exhausted) {
      continue;
    }

    if (session->next_reconnect_ms == 0U) {
      continue;
    }

    const uint64_t now_ms = monotonic_now_ms();

    if (session->next_reconnect_ms > now_ms) {
      track_deadline(session->next_reconnect_ms);
      continue;
    }

    const int rc = connect_session_locked(*session, true);

    if (rc == MQTTCLIENT_SSL_NOT_SUPPORTED) {
      session->ssl_unsupported = true;
    } else if (rc != MQTTCLIENT_SUCCESS) {
      const auto next_deadline = advance_reconnect_failure_locked(*session, monotonic_now_ms());

      if (next_deadline.has_value()) {
        track_deadline(*next_deadline);
      }
    }
  }

  return earliest_deadline;
}

// MqttPublisher
MqttPublisher::MqttPublisher(const MqttID& id) {
  const auto& [impl_type, address, qos, session_config, retained, raw] = id;

  topic_ = address;

  if (!raw && session_config.domain != 0) {
    topic_ += ("_" + std::to_string(session_config.domain));
  }

  guid_ = decode_u64be(Uuid::generate_random().bytes().data() + sizeof(guid_));

  qos_ = qos;
  retained_ = retained;
  raw_ = raw;
  session_ = MqttFactory::get().get_or_create_session(session_config);
}

MqttPublisher::~MqttPublisher() { MqttFactory::get().unregister_connection_callback(this); }

std::any MqttPublisher::get_native_handle() const { return this; }

bool MqttPublisher::has_subscribers() const { return MqttFactory::is_session_connected(session_); }

void MqttPublisher::enable_connection_notifications() {
  MqttFactory::get().register_connection_callback(this, session_, [weak_self = weak_from_this()](bool connected) {
    auto self = weak_self.lock();

    if VUNLIKELY (!self) {
      return;
    }

    self->traverse_sub_connect_callback([connected](NodeImpl*, const auto& callback) { callback(connected); });
  });
}

bool MqttPublisher::publish(uint64_t channel, const Bytes& bytes) {
  if (raw_) {
    return MqttFactory::publish_topic(session_, topic_, bytes.data(), bytes.size(), qos_, retained_);
  }

  if VUNLIKELY (bytes.size() > static_cast<size_t>(std::numeric_limits<int>::max()) - kMqttHeaderSize) {
    VLOG_E("MqttFactory: Publisher payload is too large, size=", bytes.size(), ".");
    return false;
  }

  MqttHeader header{guid_, ElapsedTimer::get_sys_timestamp(ElapsedTimer::kNano, false), channel,
                    seq_.fetch_add(1, std::memory_order_relaxed) + 1};

  return publish_mqtt_payload(session_, topic_, qos_, header, bytes, retained_);
}

// MqttSubscriber
MqttSubscriber::MqttSubscriber(const MqttID& id) {
  const auto& [impl_type, address, qos, session_config, retained, raw] = id;
  (void)retained;

  topic_ = address;

  if (!raw && session_config.domain != 0) {
    if VUNLIKELY (ends_with_mqtt_wildcard_level(topic_)) {
      VLOG_F("MqttFactory: Non-zero domain ", session_config.domain,
             " cannot be combined with trailing wildcard filter '", topic_, "' without #raw.");
    }

    topic_ += ("_" + std::to_string(session_config.domain));
  }

  guid_ = std::hash<std::string>{}(topic_) ^ (reinterpret_cast<uint64_t>(this) << 32);

  qos_ = qos;
  raw_ = raw;
  session_ = MqttFactory::get().get_or_create_session(session_config);
}

MqttSubscriber::~MqttSubscriber() { unsubscribe(); }

std::any MqttSubscriber::get_native_handle() const { return this; }

void MqttSubscriber::subscribe() {
  std::lock_guard lock(subscribe_mtx_);

  if VUNLIKELY (has_subscribe_) {
    return;
  }

  has_subscribe_ = true;

  MqttFactory::get().subscribe_topic(
      this, session_, topic_, qos_, [weak_self = weak_from_this()](MqttReceivedPacket& packet) {
        auto self = weak_self.lock();

        if VUNLIKELY (!self) {
          return;
        }

        if (self->raw_) {
          self->process_message(0U, 0U, 0U, 0U, packet);
          return;
        }

        MqttHeader header;

        if VUNLIKELY (!MqttFactory::decode_header(header, self->session_->config.domain, packet.bytes)) {
          return;
        }

        self->process_message(header.channel, header.seq, header.guid, header.timestamp, packet);
      });
}

void MqttSubscriber::unsubscribe() {
  std::lock_guard lock(subscribe_mtx_);

  if VUNLIKELY (!has_subscribe_ || has_impl()) {
    return;
  }

  has_subscribe_ = false;
  MqttFactory::get().unsubscribe_topic(this, session_, topic_);
}

int64_t MqttSubscriber::get_latency() const { return last_latency_.load(std::memory_order_relaxed); }

void MqttSubscriber::process_message(uint64_t channel, uint64_t seq, uint64_t guid, uint64_t timestamp,
                                     MqttReceivedPacket& packet) {
  if VUNLIKELY (!raw_ && calc_sample.is_enabled()) {
    calc_sample.update(seq, guid);
    last_latency_.store(ElapsedTimer::get_sys_timestamp(ElapsedTimer::kNano, false) - timestamp,
                        std::memory_order_relaxed);
  }

  LoopRoute first_route;
  std::vector<LoopRoute> other_routes;

  traverse_msg_callback([this, channel, &packet, &first_route, &other_routes](NodeImpl* impl, const auto& callback) {
    const auto* transport = impl->get_target_transport<MqttTransport>();

    if VUNLIKELY (impl->has_suspend.load(std::memory_order_acquire) ||
                  (!raw_ && static_cast<uint64_t>(transport->hash_code) != channel)) {
      return;
    }

    auto* loop = impl->get_message_loop();

    if (!loop) {
      ScopedMqttMessageInfo info_guard({packet.topic, packet.qos, packet.retained, packet.dup});

      if (raw_) {
        callback(packet.bytes);
      } else {
        callback(mqtt_payload(packet.bytes));
      }
    } else if (!first_route.loop) {
      first_route = {loop, impl->get_loop_gate()};
    } else if (loop != first_route.loop &&
               std::find(other_routes.begin(), other_routes.end(), loop) == other_routes.end()) {
      other_routes.push_back({loop, impl->get_loop_gate()});
    }
  });

  if (!first_route.loop) {
    return;
  }

  const auto& data = packet.retain();

  auto post = [this, channel, &data](const LoopRoute& route) {
    post_to_subscriber_loop(route, [weak = weak_from_this(), loop = route.loop, channel, data]() {
      auto self = weak.lock();

      if VUNLIKELY (!self) {
        return;
      }

      ScopedMqttMessageInfo info_guard({data->topic, data->qos, data->retained, data->dup});

      if (self->raw_) {
        self->deliver_message(loop, channel, data->bytes);
      } else {
        self->deliver_message(loop, channel, mqtt_payload(data->bytes));
      }
    });
  };

  post(first_route);

  for (const auto& route : other_routes) {
    post(route);
  }
}

void MqttSubscriber::deliver_message(MessageLoop* loop, uint64_t channel, const Bytes& bytes) {
  traverse_msg_callback([this, loop, channel, &bytes](NodeImpl* impl, const auto& callback) {
    const auto* transport = impl->get_target_transport<MqttTransport>();

    if (impl->get_message_loop() == loop && !impl->has_suspend.load(std::memory_order_acquire) &&
        (raw_ || static_cast<uint64_t>(transport->hash_code) == channel)) {
      callback(bytes);
    }
  });
}

// MqttServer
MqttServer::MqttServer(const MqttID& id) {
  const auto& [impl_type, address, qos, session_config, retained, raw] = id;
  (void)retained;
  (void)raw;

  topic_ = address;

  if (session_config.domain != 0) {
    topic_ += ("_" + std::to_string(session_config.domain));
  }

  guid_ = std::hash<std::string>{}(topic_) ^ (reinterpret_cast<uint64_t>(this) << 32);

  resp_topic_ = topic_ + MqttTransport::kRespSuffix;
  qos_ = qos;
  session_ = MqttFactory::get().get_or_create_session(session_config);
}

MqttServer::~MqttServer() { stop_listening(); }

std::any MqttServer::get_native_handle() const { return this; }

void MqttServer::start_listening() {
  std::lock_guard lock(subscribe_mtx_);

  if VUNLIKELY (has_listening_) {
    return;
  }

  has_listening_ = true;

  MqttFactory::get().subscribe_topic(
      this, session_, topic_, qos_, [weak_self = weak_from_this()](MqttReceivedPacket& packet) {
        auto self = weak_self.lock();

        if VUNLIKELY (!self) {
          return;
        }

        MqttHeader header;

        if VUNLIKELY (!MqttFactory::decode_header(header, self->session_->config.domain, packet.bytes)) {
          return;
        }

        self->process_message(header.channel, header.seq, packet);
      });
}

bool MqttServer::reply(uint64_t channel, uint64_t req_id, const Bytes& resp_data) {
  if VUNLIKELY (resp_data.size() > static_cast<size_t>(std::numeric_limits<int>::max()) - kMqttHeaderSize) {
    VLOG_E("MqttFactory: Server response payload is too large, size=", resp_data.size(), ".");
    return false;
  }

  MqttHeader header{guid_, 0, channel, req_id};

  return publish_mqtt_payload(session_, resp_topic_, qos_, header, resp_data);
}

void MqttServer::process_message(uint64_t channel, uint64_t seq, MqttReceivedPacket& packet) {
  NodeImpl* owner = nullptr;
  uint64_t owner_token = 0U;
  MessageLoop* message_loop = nullptr;
  NodeImpl::LoopGatePtr loop_gate;

  traverse_req_resp_callback([this, channel, &owner, &owner_token, &message_loop, &loop_gate, &packet, seq](
                                 NodeImpl* impl, const auto& callback) {
    const auto* transport = impl->get_target_transport<MqttTransport>();

    if VUNLIKELY (static_cast<uint64_t>(transport->hash_code) != channel ||
                  impl->has_suspend.load(std::memory_order_acquire)) {
      ignore_called();
      return;
    }

    if VUNLIKELY (has_called()) {
      VLOG_F(*transport, "Two identical service requests.");
      return;
    }

    owner = impl;
    message_loop = impl->get_message_loop();

    if (message_loop) {
      owner_token = get_impl_token(impl);
      loop_gate = impl->get_loop_gate();
    } else {
      Bytes resp_bytes;
      ScopedMqttMessageInfo info_guard({packet.topic, packet.qos, packet.retained, packet.dup});

      callback(seq, mqtt_payload(packet.bytes), static_cast<ServerImpl*>(impl)->is_resp_type ? &resp_bytes : nullptr);
    }
  });

  if (message_loop) {
    const auto& data = packet.retain();

    auto task = [weak = weak_from_this(), owner, owner_token, message_loop, seq, data]() {
      auto self = weak.lock();

      if VUNLIKELY (!self) {
        return;
      }

      self->invoke_req_resp_callback(
          owner, [&self, owner_token, message_loop, &data, seq](NodeImpl* impl, const auto& callback) {
            if VLIKELY (self->get_impl_token(impl) == owner_token && impl->get_message_loop() == message_loop &&
                        !impl->has_suspend.load(std::memory_order_acquire)) {
              Bytes resp_bytes;
              ScopedMqttMessageInfo info_guard({data->topic, data->qos, data->retained, data->dup});

              callback(seq, mqtt_payload(data->bytes),
                       static_cast<ServerImpl*>(impl)->is_resp_type ? &resp_bytes : nullptr);
            }
          });
    };
    NodeImpl::post_to_loop_gate(loop_gate, message_loop, std::move(task));
  }
}

void MqttServer::stop_listening() {
  std::lock_guard lock(subscribe_mtx_);

  if VUNLIKELY (!has_listening_ || has_impl()) {
    return;
  }

  has_listening_ = false;
  MqttFactory::get().unsubscribe_topic(this, session_, topic_);
}

// MqttClient
MqttClient::MqttClient(const MqttID& id) {
  callbacks_.reserve(16U);

  const auto& [impl_type, address, qos, session_config, retained, raw] = id;
  (void)retained;
  (void)raw;

  topic_ = address;

  if (session_config.domain != 0) {
    topic_ += ("_" + std::to_string(session_config.domain));
  }

  guid_ = decode_u64be(Uuid::generate_random().bytes().data() + sizeof(guid_));

  resp_topic_ = topic_ + MqttTransport::kRespSuffix;
  qos_ = qos;
  session_ = MqttFactory::get().get_or_create_session(session_config);
}

MqttClient::~MqttClient() {
  stop_listening();
  MqttFactory::get().unregister_connection_callback(this);
}

std::any MqttClient::get_native_handle() const { return this; }

void MqttClient::start_listening() {
  std::lock_guard lock(subscribe_mtx_);

  if VUNLIKELY (has_listening_) {
    return;
  }

  has_listening_ = true;

  MqttFactory::get().subscribe_topic(
      this, session_, resp_topic_, qos_, [weak_self = weak_from_this()](MqttReceivedPacket& packet) {
        auto self = weak_self.lock();

        if VUNLIKELY (!self) {
          return;
        }

        MqttHeader header;

        if VUNLIKELY (!MqttFactory::decode_header(header, self->session_->config.domain, packet.bytes)) {
          return;
        }

        ResponseCallback response;

        {
          std::lock_guard lock(self->mtx_);

          auto iter = self->callbacks_.find(header.seq);

          if (iter == self->callbacks_.end() || iter->second.channel != header.channel) {
            return;
          }

          response = std::move(iter->second);
          self->callbacks_.erase(iter);
        }

        if VUNLIKELY (!response.callback) {
          return;
        }

        if (!response.dispatch) {
          AckManager::notify(std::move(response.ack), [&packet, &response]() {
            ScopedMqttMessageInfo info_guard({packet.topic, packet.qos, packet.retained, packet.dup});
            response.callback(mqtt_payload(packet.bytes));
          });
          return;
        }

        MessageLoop* loop = nullptr;
        NodeImpl::LoopGatePtr loop_gate;

        self->invoke_callback(response.owner, response.token, [&response, &loop, &loop_gate, &packet]() {
          loop = response.owner->get_message_loop();

          if (loop) {
            loop_gate = response.owner->get_loop_gate();
          } else {
            ScopedMqttMessageInfo info_guard({packet.topic, packet.qos, packet.retained, packet.dup});
            response.callback(mqtt_payload(packet.bytes));
          }
        });

        if (loop) {
          const int32_t qos = packet.qos;
          const bool retained = packet.retained;
          const bool dup = packet.dup;

          auto post_response = [&loop_gate, loop, &weak_self, &response, qos, retained, dup](auto&& payload_holder) {
            NodeImpl::post_to_loop_gate(loop_gate, loop,
                                        [weak_self, owner = response.owner, token = response.token, loop,
                                         callback = std::move(response.callback), qos, retained, dup,
                                         payload = std::forward<decltype(payload_holder)>(payload_holder)]() {
                                          auto self = weak_self.lock();

                                          if VUNLIKELY (!self) {
                                            return;
                                          }

                                          bool attached = false;
                                          self->invoke_callback(owner, token, [&attached, owner, loop]() {
                                            attached = owner->get_message_loop() == loop;
                                          });

                                          if VLIKELY (attached) {
                                            if constexpr (std::is_same_v<std::decay_t<decltype(payload)>, Bytes>) {
                                              ScopedMqttMessageInfo info_guard({self->resp_topic_, qos, retained, dup});
                                              callback(payload);
                                            } else {
                                              ScopedMqttMessageInfo info_guard({payload->topic, qos, retained, dup});
                                              callback(mqtt_payload(payload->bytes));
                                            }
                                          }
                                        });
          };

          if (packet.bytes.size() - kMqttHeaderSize <= Bytes::stack_size()) {
            const Bytes resp_view = mqtt_payload(packet.bytes);
            post_response(resp_view);
          } else {
            post_response(packet.retain());
          }
        }
      });
}

void MqttClient::stop_listening() {
  std::lock_guard lock(subscribe_mtx_);

  if VUNLIKELY (!has_listening_ || has_impl()) {
    return;
  }

  has_listening_ = false;
  MqttFactory::get().unsubscribe_topic(this, session_, resp_topic_);
}

void MqttClient::enable_connection_notifications() {
  MqttFactory::get().register_connection_callback(this, session_, [weak_self = weak_from_this()](bool connected) {
    auto self = weak_self.lock();

    if VUNLIKELY (!self) {
      return;
    }

    std::vector<std::pair<LoopRoute, MoveFunction<void()>>> pending;
    self->traverse_server_connect_callback(
        [connected, &pending, &weak_self, &self](NodeImpl* owner, const auto& callback) {
          auto* loop = owner->get_message_loop();

          if (!loop) {
            callback(connected);
            return;
          }

          const auto token = self->get_impl_token(owner);
          pending.emplace_back(
              LoopRoute{loop, owner->get_loop_gate()}, [weak_self, owner, token, loop, callback, connected]() {
                auto object = weak_self.lock();

                if (object) {
                  bool attached = false;
                  object->invoke_callback(owner, token,
                                          [&attached, owner, loop]() { attached = owner->get_message_loop() == loop; });

                  if (attached) {
                    callback(connected);
                  }
                }
              });
        });

    for (auto& [route, task] : pending) {
      NodeImpl::post_to_loop_gate(route.gate, route.loop, std::move(task));
    }
  });
}

bool MqttClient::is_connected() const { return MqttFactory::is_session_connected(session_); }

bool MqttClient::call(NodeImpl* owner, uint64_t channel, const Bytes& req_data, NodeImpl::MsgCallback&& callback,
                      uint64_t* seq_out, bool dispatch, AckManager::RequestPtr ack_request, uint64_t impl_token) {
  if VUNLIKELY (req_data.size() > static_cast<size_t>(std::numeric_limits<int>::max()) - kMqttHeaderSize) {
    VLOG_E("MqttFactory: Client request payload is too large, size=", req_data.size(), ".");
    return false;
  }

  uint64_t seq_guid = Helpers::hash_combine(guid_, seq_.fetch_add(1, std::memory_order_relaxed) + 1);

  MqttHeader header{guid_, 0, channel, seq_guid};

  const bool has_callback = static_cast<bool>(callback);

  if VLIKELY (has_callback) {
    if VUNLIKELY (dispatch && impl_token == 0U) {
      return false;
    }

    std::lock_guard lock(mtx_);

    if (seq_out) {
      *seq_out = seq_guid;
    }

    callbacks_[seq_guid] =
        ResponseCallback{owner, impl_token, channel, dispatch, std::move(callback), std::move(ack_request)};
  }

  bool published = publish_mqtt_payload(session_, topic_, qos_, header, req_data);

  if VUNLIKELY (!published) {
    if VLIKELY (has_callback) {
      std::lock_guard lock(mtx_);
      callbacks_.erase(seq_guid);
    }

    return false;
  }

  return true;
}

void MqttClient::remove_response_callback(uint64_t seq) {
  std::lock_guard lock(mtx_);
  callbacks_.erase(seq);
}

void MqttClient::cancel_calls(NodeImpl* owner) {
  std::lock_guard lock(mtx_);

  for (auto iter = callbacks_.begin(); iter != callbacks_.end();) {
    if (iter->second.owner == owner) {
      iter = callbacks_.erase(iter);
    } else {
      ++iter;
    }
  }
}

}  // namespace vlink
