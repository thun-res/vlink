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

#include "./transports/mqtt_transport.h"

#include <memory>
#include <string>
#include <string_view>

#include "./base/helpers.h"
#include "./base/logger.h"
#include "./impl/transport_plugin_interface.h"
#include "./impl/url.h"
#include "./mqtt_client_impl.h"
#include "./mqtt_getter_impl.h"
#include "./mqtt_publisher_impl.h"
#include "./mqtt_server_impl.h"
#include "./mqtt_setter_impl.h"
#include "./mqtt_subscriber_impl.h"

namespace vlink {

VLINK_DEFINE_GLOBAL_PROPERTY(MqttTransport)

// MqttTransport
void MqttTransport::global_init() { MqttFactory::get(); }

bool MqttTransport::parse_protocol(struct Protocol* protocol) {
  if VUNLIKELY (get_impl_type() == kUnknownImplType) {
    VLOG_F("MqttTransport: Unknown node type, cannot parse protocol.");
    return false;
  }

  if VUNLIKELY (protocol->host.empty()) {
    return false;
  }

  const int default_domain_id = MqttFactory::get_default_domain_id();
  const int default_qos = MqttFactory::get_default_qos();

  address = protocol->host + (protocol->path.empty() ? "" : "/" + protocol->path);
  event = protocol->dictionary["event"];
  domain = Helpers::to_int(protocol->dictionary["domain"], default_domain_id);
  qos = Helpers::to_int(protocol->dictionary["qos"], default_qos);
  fragment = protocol->fragment;

  return true;
}

std::unique_ptr<ServerImpl> MqttTransport::create_server() const { return std::make_unique<MqttServerImpl>(*this); }

std::unique_ptr<ClientImpl> MqttTransport::create_client() const { return std::make_unique<MqttClientImpl>(*this); }

std::unique_ptr<PublisherImpl> MqttTransport::create_publisher() const {
  return std::make_unique<MqttPublisherImpl>(*this);
}

std::unique_ptr<SubscriberImpl> MqttTransport::create_subscriber() const {
  return std::make_unique<MqttSubscriberImpl>(*this);
}

std::unique_ptr<SetterImpl> MqttTransport::create_setter() const { return std::make_unique<MqttSetterImpl>(*this); }

std::unique_ptr<GetterImpl> MqttTransport::create_getter() const { return std::make_unique<MqttGetterImpl>(*this); }

static bool equals_raw_token(std::string_view token) noexcept {
  return token.size() == 3U && (token[0] == 'r' || token[0] == 'R') && (token[1] == 'a' || token[1] == 'A') &&
         (token[2] == 'w' || token[2] == 'W');
}

bool MqttTransport::is_valid() const {
  if VUNLIKELY (domain < 0 || address.empty()) {
    return false;
  }

  if VUNLIKELY (qos < 0 || qos > 2) {
    return false;
  }

  const auto impl_type = get_impl_type();

  if VUNLIKELY ((impl_type == kPublisher || impl_type == kSetter || impl_type == kServer || impl_type == kClient) &&
                address.find_first_of("+#") != std::string::npos) {
    return false;
  }

  return true;
}

static void write_sanitized_token(std::ostream& ostream, std::string_view token) noexcept {
  const size_t scheme_end = token.find("://");
  const size_t authority_start = (scheme_end == std::string_view::npos) ? 0U : (scheme_end + 3U);
  const size_t path_start = token.find('/', authority_start);
  const std::string_view authority_and_rest = (path_start == std::string_view::npos)
                                                  ? token.substr(authority_start)
                                                  : token.substr(authority_start, path_start - authority_start);
  const size_t at_pos = authority_and_rest.rfind('@');
  const size_t host_start = (at_pos == std::string_view::npos) ? authority_start : (authority_start + at_pos + 1U);
  const size_t query_pos = token.find('?', host_start);
  const std::string_view suffix = (query_pos == std::string_view::npos)
                                      ? token.substr(host_start)
                                      : token.substr(host_start, query_pos - host_start);

  ostream << token.substr(0, authority_start) << suffix;
}

static void write_sanitized_uri(std::ostream& ostream, std::string_view uri) noexcept {
  size_t pos = 0U;

  while (pos <= uri.size()) {
    const size_t hash_pos = uri.find('#', pos);
    std::string_view segment = (hash_pos == std::string_view::npos) ? uri.substr(pos) : uri.substr(pos, hash_pos - pos);

    while (!segment.empty()) {
      const size_t first_comma = segment.find(',');

      if (first_comma != std::string_view::npos &&
          equals_raw_token(Helpers::trim_string_view(segment.substr(0, first_comma)))) {
        ostream << segment.substr(0, first_comma + 1U);
        segment = segment.substr(first_comma + 1U);
        continue;
      }

      break;
    }

    std::string_view trailing_raw;

    while (!segment.empty()) {
      const size_t last_comma = segment.rfind(',');

      if (last_comma != std::string_view::npos &&
          equals_raw_token(Helpers::trim_string_view(segment.substr(last_comma + 1U)))) {
        trailing_raw = std::string_view(segment.data() + last_comma, segment.size() - last_comma + trailing_raw.size());
        segment = segment.substr(0, last_comma);
        continue;
      }

      break;
    }

    write_sanitized_token(ostream, segment);
    ostream << trailing_raw;

    if (hash_pos == std::string_view::npos) {
      break;
    }

    ostream << '#';
    pos = hash_pos + 1U;
  }
}

std::ostream& operator<<(std::ostream& ostream, const MqttTransport& transport) noexcept {
  std::ios_base::fmtflags f = ostream.flags();

  ostream << "MqttTransport:"
          << "[type]" << +transport.get_impl_type() << "[address]" << transport.address << "[event]" << transport.event
          << "[domain]" << transport.domain << "[qos]" << transport.qos << "[fragment]";
  write_sanitized_uri(ostream, transport.fragment);

  ostream.flags(f);

  return ostream;
}

// TransportPluginMqtt
class TransportPluginMqtt : public TransportPluginInterface {
 protected:
  TransportType get_transport_type() const override { return TransportType::kMqtt; }

  std::unique_ptr<Transport> create() const override { return std::make_unique<MqttTransport>(); }
};

#ifdef VLINK_LIBRARY
VLINK_PLUGIN_DECLARE(TransportPluginMqtt, 1, 0)
#endif

}  // namespace vlink
