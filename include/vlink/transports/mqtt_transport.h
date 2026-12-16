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

/**
 * @file mqtt_transport.h
 * @brief Transport configuration for the @c mqtt:// MQTT broker bridge.
 *
 * @details
 * @c MqttTransport binds the @c mqtt:// URL scheme to the Eclipse Paho MQTT C client.
 * MQTT is a lightweight publish/subscribe protocol designed for constrained
 * devices, intermittent links, and low-bandwidth wide-area networks; it always
 * routes through a broker (no peer-to-peer mode).  Use this transport to bridge
 * VLink topics to a cloud / fleet MQTT broker, or to interoperate with existing
 * MQTT-based telemetry pipelines.
 *
 * @par Supported Node Types
 *
 * | Publisher | Subscriber | Server | Client | Getter | Setter |
 * | :-------: | :--------: | :----: | :----: | :----: | :----: |
 * | yes       | yes        | yes    | yes    | yes    | yes    |
 *
 * @par URL Format
 * @code
 *   mqtt://<address>[?event=<name>&domain=<N>&qos=<0|1|2>][#<broker_uri>][#raw]
 * @endcode
 *
 * | Component  | Description                                                                |
 * | ---------- | -------------------------------------------------------------------------- |
 * | @c address | MQTT topic path (URL host concatenated with path; multi-level @c # requires direct @c MqttTransport) |
 * | @c event   | Optional secondary event filter (@c ?event=)                               |
 * | @c domain  | Domain / namespace identifier (@c ?domain=); factory default applied       |
 * | @c qos     | MQTT QoS level @c 0, @c 1 or @c 2 (@c ?qos=); factory default applied      |
 * | @c fragment| Optional broker URI override and/or @c raw payload flag (comma or @c #)    |
 *
 * @par Broker, Session and Reconnect Configuration
 * Precedence (lowest to highest): built-in defaults, @c VLINK_MQTT_* env vars, @c MqttTransport::set_global_property(),
 * URL @c #fragment / @c ?domain= / @c ?qos=, and node @c set_property() (requires @c InitType::kWithoutInit).
 *
 * | Property key                      | Environment variable                    | Default / Description              |
 * | --------------------------------- | --------------------------------------- | ---------------------------------- |
 * | @c mqtt.broker                    | @c VLINK_MQTT_BROKER                    | @c tcp://localhost:1883            |
 * | @c mqtt.client_id                 | @c VLINK_MQTT_CLIENT_ID                 | Exact client ID (auto when unset)  |
 * | @c mqtt.username                  | @c VLINK_MQTT_USERNAME                  | Broker auth username               |
 * | @c mqtt.password                  | @c VLINK_MQTT_PASSWORD                  | Broker auth password               |
 * | @c mqtt.domain                    | @c VLINK_MQTT_DOMAIN                    | @c 0                               |
 * | @c mqtt.qos                       | @c VLINK_MQTT_QOS                       | @c 1 (@c 0, @c 1 or @c 2)          |
 * | @c mqtt.clean_session             | @c VLINK_MQTT_CLEAN_SESSION             | @c true                            |
 * | @c mqtt.keepalive                 | @c VLINK_MQTT_KEEPALIVE                 | @c 60 seconds (@c 0..65535)        |
 * | @c mqtt.connect_timeout           | @c VLINK_MQTT_CONNECT_TIMEOUT           | @c 5 seconds                       |
 * | @c mqtt.auto_reconnect            | @c VLINK_MQTT_AUTO_RECONNECT            | @c true                            |
 * | @c mqtt.reconnect_interval_ms     | @c VLINK_MQTT_RECONNECT_INTERVAL_MS     | @c 1000 ms (backoff base)          |
 * | @c mqtt.reconnect_max_interval_ms | @c VLINK_MQTT_RECONNECT_MAX_INTERVAL_MS | @c 30000 ms (backoff cap)          |
 * | @c mqtt.reconnect_max_retries     | @c VLINK_MQTT_RECONNECT_MAX_RETRIES     | @c 0 (unlimited)                   |
 * | @c mqtt.retained                  | (property only)                         | @c false (Publisher / Setter)      |
 * | @c mqtt.will.topic                | (property only)                         | LWT topic (non-empty enables LWT)  |
 * | @c mqtt.will.payload              | (property only)                         | LWT payload (supports binary)      |
 * | @c mqtt.will.qos                  | (property only)                         | @c 0 (@c 0, @c 1 or @c 2)          |
 * | @c mqtt.will.retained             | (property only)                         | @c false                           |
 *
 * @par TLS Configuration
 * TLS requires the SSL-enabled Paho library (@c paho-mqtt3cs).
 *
 * | Property              | Description                                                |
 * | --------------------- | ---------------------------------------------------------- |
 * | @c ssl:// URI scheme  | Selects TLS transport instead of plain TCP                 |
 * | CA certificate file   | Configured through @c set_property("ssl.ca", path)         |
 * | Client certificate    | Configured through @c set_property("ssl.cert", path)       |
 * | Client private key    | Configured through @c set_property("ssl.key", path)        |
 *
 * @par Example
 * @code
 *   // Defaults inherit broker URI and QoS from environment variables:
 *   auto pub = vlink::Publisher<MyMsg>::create_unique("mqtt://telemetry/state?qos=1");
 *
 *   // Override broker URI via URL fragment:
 *   auto sub = vlink::Subscriber<MyMsg>::create_unique("mqtt://telemetry/state#tcp://10.0.0.5:1883");
 *
 *   // Raw payload mode without 32-byte MqttHeader (interoperable with standard MQTT clients):
 *   auto raw_pub = vlink::Publisher<std::string>::create_unique("mqtt://telemetry/json#raw");
 *   auto raw_sub = vlink::Subscriber<std::string>::create_unique("mqtt://telemetry/+#raw");
 *   raw_sub->listen([](const std::string& payload) {
 *     if (const auto* info = vlink::MqttTransport::current_message_info()) {
 *       // info->topic, info->qos, info->retained, info->dup
 *     }
 *   });
 * @endcode
 *
 * @note Compiled only when @c VLINK_SUPPORT_MQTT is defined.
 * @note URL parsing uses @c MqttFactory::get_default_domain_id() and
 *       @c MqttFactory::get_default_qos() when @c domain or @c qos are omitted;
 *       direct construction defaults remain @c domain=0 and @c qos=1.
 * @note Framed messages carry the effective domain in the upper 32 bits of the channel.
 *       Upgrade all peers using non-zero domains together. Raw payloads do not carry a domain.
 * @note @c is_valid() returns @c false when @c address is empty, @c domain is
 *       negative, @c qos is outside @c [0, 2], or a @c Publisher/@c Setter/
 *       @c Server/@c Client address contains MQTT wildcards (@c + / @c #).
 */

#pragma once

#ifdef VLINK_SUPPORT_MQTT

#include <cstdint>
#include <map>
#include <shared_mutex>
#include <string>
#include <string_view>

#include "../impl/transport.h"

namespace vlink {

/**
 * @struct MqttTransport
 * @brief Concrete @c Transport describing an MQTT endpoint addressed by an @c mqtt:// URL.
 *
 * @details
 * Stores the MQTT topic path, optional secondary event filter, domain identifier,
 * MQTT QoS level, and an optional broker URI override carried in the URL fragment.
 */
struct VLINK_EXPORT MqttTransport final : public Transport {
  std::string address;   ///< MQTT topic path (URL host concatenated with path).
  std::string event;     ///< Optional secondary event filter string.
  int32_t domain{0};     ///< Domain / namespace identifier (non-negative).
  int32_t qos{1};        ///< MQTT QoS level; @c 0, @c 1 or @c 2.
  std::string fragment;  ///< Optional broker URI override and/or @c raw flag carried in the URL fragment.

  /**
   * @brief Builds an @c MqttTransport from its five logical fields.
   *
   * @param _address   MQTT topic path.
   * @param _event     Optional event filter; empty by default.
   * @param _domain    Domain identifier; defaults to @c 0.
   * @param _qos       MQTT QoS level; defaults to @c 1.
   * @param _fragment  Optional broker URI override and/or @c raw flag; empty by default.
   */
  explicit MqttTransport(const std::string& _address, const std::string& _event = "", int32_t _domain = 0,
                         int32_t _qos = 1, const std::string& _fragment = "");

  /**
   * @brief Component-wise equality on all configuration fields.
   *
   * @param transport  Configuration to compare with.
   * @return           @c true when every field of @c *this matches @p transport.
   */
  [[nodiscard]] bool operator==(const MqttTransport& transport) const noexcept;

  /**
   * @brief Logical negation of @c operator==.
   *
   * @param transport  Configuration to compare with.
   * @return           @c true when any field differs from @p transport.
   */
  [[nodiscard]] bool operator!=(const MqttTransport& transport) const noexcept;

  /**
   * @brief Reports this object's transport tag.
   *
   * @return @c TransportType::kMqtt.
   */
  [[nodiscard]] TransportType get_transport_type() const override;

  /**
   * @struct MessageInfo
   * @brief Native MQTT delivery metadata exposed during receive callbacks.
   *
   * @details
   * Populated per received MQTT packet and readable via @c MqttTransport::current_message_info()
   * inside @c Subscriber, @c Getter, @c Server, and @c Client callbacks (including attached
   * @c MessageLoop dispatch). Outside callbacks (including after synchronous @c Client::invoke()
   * or @c Getter::get() returns), @c current_message_info() returns @c nullptr. The @c topic
   * view is only valid until the callback returns; copy it into a @c std::string if needed.
   */
  struct MessageInfo final {
    std::string_view topic;  ///< Actual matched MQTT topic (concrete topic for wildcard subscriptions).
    int32_t qos{0};          ///< MQTT delivery QoS level (@c 0, @c 1 or @c 2).
    bool retained{false};    ///< Broker retained delivery flag.
    bool dup{false};         ///< MQTT DUP redelivery flag.
  };

  /**
   * @brief Returns native MQTT metadata for the message currently being dispatched on this thread.
   *
   * @return Pointer to the active @c MessageInfo inside an MQTT receive callback, or @c nullptr outside.
   */
  [[nodiscard]] static const MessageInfo* current_message_info() noexcept;

  static constexpr const char* kRespSuffix{"___resp"};  ///< Suffix appended to RPC reply topic names.

#ifndef VLINK_ENABLE_C_INTERFACE
  VLINK_DECLARE_GLOBAL_PROPERTY()
#endif
  VLINK_ALLOW_IMPL_TYPE(kServer | kClient | kPublisher | kSubscriber | kSetter | kGetter)
  VLINK_TRANSPORT_IMPL(MqttTransport)
};

////////////////////////////////////////////////////////////////
/// Details
////////////////////////////////////////////////////////////////

inline MqttTransport::MqttTransport(const std::string& _address, const std::string& _event, int32_t _domain,
                                    int32_t _qos, const std::string& _fragment)
    : address(_address), event(_event), domain(_domain), qos(_qos), fragment(_fragment) {}

inline bool MqttTransport::operator==(const MqttTransport& transport) const noexcept {
  return address == transport.address && event == transport.event && domain == transport.domain &&
         qos == transport.qos && fragment == transport.fragment;
}

inline bool MqttTransport::operator!=(const MqttTransport& transport) const noexcept { return !(*this == transport); }

inline TransportType MqttTransport::get_transport_type() const { return TransportType::kMqtt; }

}  // namespace vlink

#endif
