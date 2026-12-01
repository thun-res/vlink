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

#include "./transports/vsomeip_transport.h"

#include <charconv>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>

#include "./base/helpers.h"
#include "./base/logger.h"
#include "./impl/transport_plugin_interface.h"
#include "./impl/url.h"
#include "./vsomeip_client_impl.h"
#include "./vsomeip_getter_impl.h"
#include "./vsomeip_publisher_impl.h"
#include "./vsomeip_server_impl.h"
#include "./vsomeip_setter_impl.h"
#include "./vsomeip_subscriber_impl.h"

namespace vlink {

VLINK_DEFINE_GLOBAL_PROPERTY(VSomeipTransport)

// VSomeipTransport
bool VSomeipTransport::load_global_config_file(const std::string& filepath) {
  return VSomeipFactory::load_global_config_file(filepath);
}

void VSomeipTransport::global_init() { VSomeipFactory::get(); }

static bool parse_vsomeip_id(std::string_view text, uint16_t& out) noexcept {
  if VUNLIKELY (text.empty()) {
    return false;
  }

  const char* begin = text.data();
  const char* end = begin + text.size();
  int base = 10;

  if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
    begin += 2;
    base = 16;
  }

  uint32_t value = 0;
  const auto result = std::from_chars(begin, end, value, base);

  if VUNLIKELY (result.ec != std::errc() || result.ptr != end || value > std::numeric_limits<uint16_t>::max()) {
    return false;
  }

  out = static_cast<uint16_t>(value);
  return true;
}

bool VSomeipTransport::parse_protocol(struct Protocol* protocol) {
  const auto impl_type = get_impl_type();

  if VUNLIKELY (impl_type == kUnknownImplType) {
    VLOG_F("VSomeipTransport: Unknown node type, cannot parse protocol.");

    return false;
  }

  if VUNLIKELY (protocol->host.empty() || protocol->path.empty() || protocol->dictionary.empty()) {
    return false;
  }

  if VUNLIKELY (!parse_vsomeip_id(protocol->host, service) || !parse_vsomeip_id(protocol->path, instance)) {
    return false;
  }

  const auto method_iter = protocol->dictionary.find("method");

  if (method_iter != protocol->dictionary.end()) {
    if VUNLIKELY (!parse_vsomeip_id(method_iter->second, method)) {
      return false;
    }
  } else if (impl_type == kServer || impl_type == kClient) {
    return false;
  }

  const auto groups_iter = protocol->dictionary.find("groups");

  if (groups_iter != protocol->dictionary.end() && !groups_iter->second.empty()) {
    std::stringstream ss(groups_iter->second);
    std::string substr;

    while (std::getline(ss, substr, '|')) {
      if VLIKELY (!substr.empty()) {
        uint16_t group_id = 0;

        if VUNLIKELY (!parse_vsomeip_id(substr, group_id)) {
          return false;
        }

        groups.emplace(group_id);
      }
    }

    const auto event_iter = protocol->dictionary.find("event");

    if (event_iter != protocol->dictionary.end()) {
      if VUNLIKELY (!parse_vsomeip_id(event_iter->second, event)) {
        return false;
      }
    }

    const auto field_iter = protocol->dictionary.find("field");

    if (field_iter != protocol->dictionary.end()) {
      field = Helpers::to_int(field_iter->second, 0) != 0;
    }
  }

  return true;
}

std::unique_ptr<ServerImpl> VSomeipTransport::create_server() const {
  return std::make_unique<VSomeipServerImpl>(*this);
}

std::unique_ptr<ClientImpl> VSomeipTransport::create_client() const {
  return std::make_unique<VSomeipClientImpl>(*this);
}

std::unique_ptr<PublisherImpl> VSomeipTransport::create_publisher() const {
  return std::make_unique<VSomeipPublisherImpl>(*this);
}

std::unique_ptr<SubscriberImpl> VSomeipTransport::create_subscriber() const {
  return std::make_unique<VSomeipSubscriberImpl>(*this);
}

std::unique_ptr<SetterImpl> VSomeipTransport::create_setter() const {
  return std::make_unique<VSomeipSetterImpl>(*this);
}

std::unique_ptr<GetterImpl> VSomeipTransport::create_getter() const {
  return std::make_unique<VSomeipGetterImpl>(*this);
}

bool VSomeipTransport::is_valid() const {
  if VUNLIKELY (service == 0 || instance == 0) {
    return false;
  }

  if VUNLIKELY ((groups.empty() || event == 0) && (get_impl_type() == kPublisher || get_impl_type() == kSubscriber ||
                                                   get_impl_type() == kSetter || get_impl_type() == kGetter)) {
    return false;
  }

  if VUNLIKELY (!field && (get_impl_type() == kSetter || get_impl_type() == kGetter)) {
    return false;
  }

  return true;
}

static void write_groups(std::ostream& ostream, const VSomeipTransport::Groups& groups) noexcept {
  std::ios_base::fmtflags f = ostream.flags();

  int i = 0;

  for (auto group : groups) {
    if VUNLIKELY (i != 0) {
      ostream << "|";
    }

    ostream << "0x" << VLINK_LOG_HEXSS(4) << group;
    ++i;
  }

  ostream.flags(f);
}

std::ostream& operator<<(std::ostream& ostream, const VSomeipTransport& transport) noexcept {
  std::ios_base::fmtflags f = ostream.flags();

  ostream << "VSomeipTransport:"
          << "[type]" << +transport.get_impl_type() << std::hex << "[service]0x" << transport.service << "[instance]0x"
          << transport.instance << "[method]0x" << transport.method << "[groups]";
  write_groups(ostream, transport.groups);
  ostream << "[event]0x" << transport.event << std::dec << "[field]" << transport.field;

  ostream.flags(f);

  return ostream;
}

class TransportPluginVSomeip : public TransportPluginInterface {
 protected:
  TransportType get_transport_type() const override { return TransportType::kVSomeip; }

  std::unique_ptr<Transport> create() const override { return std::make_unique<VSomeipTransport>(); }
};

#ifdef VLINK_LIBRARY
VLINK_PLUGIN_DECLARE(TransportPluginVSomeip, 1, 0)
#endif

}  // namespace vlink
