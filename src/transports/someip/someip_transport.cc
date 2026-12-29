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

#include "./transports/someip_transport.h"

#include <charconv>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "./base/exception.h"
#include "./base/helpers.h"
#include "./base/logger.h"
#include "./base/utils.h"
#include "./impl/transport_plugin_interface.h"
#include "./impl/url.h"
#include "./impl/url_parser.h"
#include "./someip_client_impl.h"
#include "./someip_getter_impl.h"
#include "./someip_publisher_impl.h"
#include "./someip_server_impl.h"
#include "./someip_setter_impl.h"
#include "./someip_subscriber_impl.h"

namespace vlink {

VLINK_DEFINE_GLOBAL_PROPERTY(SomeipTransport)

// SomeipTransport
bool SomeipTransport::load_global_config_file(const std::string& filepath) {
  return SomeipFactory::load_global_config_file(filepath);
}

void SomeipTransport::global_init() { SomeipFactory::get(); }

static bool parse_someip_id(std::string_view text, uint16_t& out) noexcept {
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

static bool parse_someip_groups(std::string_view text, SomeipTransport::Groups& groups) {
  size_t pos = 0;

  while (pos < text.size()) {
    const size_t next = text.find('|', pos);
    const std::string_view token = next == std::string_view::npos ? text.substr(pos) : text.substr(pos, next - pos);

    if VLIKELY (!token.empty()) {
      uint16_t group_id = 0;

      if VUNLIKELY (!parse_someip_id(token, group_id)) {
        return false;
      }

      groups.emplace(group_id);
    }

    if (next == std::string_view::npos) {
      break;
    }

    pos = next + 1;
  }

  return true;
}

static std::string_view extract_someip_topic_key(const std::string& url) noexcept {
  const auto scheme_end = url.find(':');

  if VUNLIKELY (scheme_end == std::string::npos || url.compare(scheme_end, 3, "://") != 0) {
    return {};
  }

  std::string_view topic(url);
  topic.remove_prefix(scheme_end + 3);
  return topic.substr(0, topic.find_first_of("?#"));
}

static bool remap_someip_env_topic(const Protocol& input, std::string_view topic_key, std::string& host,
                                   std::string& path, std::map<std::string, std::string>& dictionary,
                                   std::string& fragment) {
  static const auto kTopics = [] {
    const auto path = Utils::get_env("VLINK_SOMEIP_REMAP");

    if (path.empty()) {
      return nlohmann::ordered_json{};
    }

    try {
#ifdef _WIN32
      std::ifstream stream(std::filesystem::path(Helpers::string_to_wstring(path)));
#else
      std::ifstream stream(path);
#endif
      auto table = nlohmann::ordered_json::parse(stream, nullptr, false);

      if (table.is_object()) {
        return table;
      }

      VLOG_E("SomeipTransport: Invalid SOME/IP topic map: ", path, ".");
    } catch (const std::system_error& e) {
      VLOG_E("SomeipTransport: Failed to read SOME/IP topic map: ", path, ": ", e.what(), ".");
    }

    return nlohmann::ordered_json{};
  }();

  if (kTopics.empty() || topic_key.empty()) {
    return false;
  }

  const auto iter = kTopics.find(topic_key);

  if (iter == kTopics.end() || !iter->is_string()) {
    return false;
  }

  const auto& mapped = iter->get_ref<const std::string&>();

  if VUNLIKELY (mapped.empty()) {
    return false;
  }

  std::string_view endpoint_view(mapped);

  if (Helpers::has_startwith(mapped, "someip://")) {
    endpoint_view.remove_prefix(9);
  } else if (Helpers::has_startwith(mapped, "osomeip://")) {
    endpoint_view.remove_prefix(10);
  } else if (Helpers::has_startwith(mapped, "vsomeip://")) {
    endpoint_view.remove_prefix(10);
  }

  if VUNLIKELY (endpoint_view.empty() || endpoint_view.find("://") != std::string_view::npos) {
    VLOG_E("SomeipTransport: Invalid SOME/IP topic mapping for ", input.str, ": ", mapped, ".");
    return false;
  }

  try {
    const UrlParser endpoint("someip://" + std::string(endpoint_view));
    auto merged_dictionary = endpoint.get_query_dictionary();

    for (const auto& [key, value] : input.dictionary) {
      if (key == "groups" && value.empty()) {
        continue;
      }

      merged_dictionary[key] = value;
    }

    host = endpoint.get_host();
    path = endpoint.get_path();
    dictionary = std::move(merged_dictionary);
    fragment = input.fragment.empty() ? endpoint.get_fragment() : input.fragment;
  } catch (const Exception::RuntimeError& e) {
    VLOG_E("SomeipTransport: Invalid SOME/IP topic mapping for ", input.str, ": ", e.what(), ".");
    return false;
  }

  return !host.empty() && !path.empty();
}

bool SomeipTransport::parse_protocol(struct Protocol* protocol) {
  const auto impl_type = get_impl_type();

  if VUNLIKELY (impl_type == kUnknownImplType) {
    VLOG_F("SomeipTransport: Unknown node type, cannot parse protocol.");

    return false;
  }

  service = 0;
  instance = 0;
  method = 0;
  groups.clear();
  field = false;
  type.clear();

  const std::string_view topic_key = extract_someip_topic_key(protocol->str);
  std::string remapped_host;
  std::string remapped_path;
  std::map<std::string, std::string> remapped_dictionary;
  std::string remapped_fragment;
  std::string_view active_host(protocol->host);
  std::string_view active_path(protocol->path);
  const auto* active_dictionary = &protocol->dictionary;
  std::string_view active_fragment(protocol->fragment);
  const bool env_remapped = remap_someip_env_topic(*protocol, topic_key, remapped_host, remapped_path,
                                                   remapped_dictionary, remapped_fragment);

  if (env_remapped) {
    active_host = remapped_host;
    active_path = remapped_path;
    active_dictionary = &remapped_dictionary;
    active_fragment = remapped_fragment;
  } else if (!topic_key.empty()) {
    auto mapping = SomeipFactory::lookup_topic_mapping(topic_key);

    if (mapping) {
      service = mapping->service;
      instance = mapping->instance;
      method = mapping->method;

      if (impl_type == kServer || impl_type == kClient) {
        const auto method_iter = protocol->dictionary.find("method");

        if (method_iter != protocol->dictionary.end()) {
          if VUNLIKELY (!parse_someip_id(method_iter->second, method)) {
            return false;
          }
        }
      } else {
        const auto event_iter = protocol->dictionary.find("event");

        if (event_iter != protocol->dictionary.end()) {
          if VUNLIKELY (!parse_someip_id(event_iter->second, method)) {
            return false;
          }
        }

        const auto groups_iter = protocol->dictionary.find("groups");

        if (groups_iter != protocol->dictionary.end() && !groups_iter->second.empty()) {
          if VUNLIKELY (!parse_someip_groups(groups_iter->second, groups)) {
            return false;
          }
        } else if (!mapping->groups.empty()) {
          groups = std::move(mapping->groups);
        }

        if (groups.empty() && method != 0) {
          groups.emplace(method == std::numeric_limits<uint16_t>::max() ? static_cast<uint16_t>(1) : method);
        }

        const auto field_iter = protocol->dictionary.find("field");

        if (field_iter != protocol->dictionary.end()) {
          field = Helpers::to_int(field_iter->second, 0) != 0;
        } else if (mapping->field.has_value()) {
          field = *mapping->field;
        } else if (impl_type == kSetter || impl_type == kGetter) {
          field = true;
        }
      }

      if (!protocol->fragment.empty()) {
        type = protocol->fragment;
      } else if (!mapping->protocol.empty()) {
        type = std::move(mapping->protocol);
      }

      return true;
    }
  }

  if VUNLIKELY (!parse_someip_id(active_host, service)) {
    return false;
  }

  bool has_path_id = false;
  uint16_t path_id = 0;
  std::string_view instance_text = active_path;
  const size_t slash_pos = instance_text.find('/');

  if (slash_pos != std::string_view::npos) {
    if VUNLIKELY (instance_text.find('/', slash_pos + 1) != std::string_view::npos) {
      return false;
    }

    const std::string_view id_text = instance_text.substr(slash_pos + 1);
    instance_text = instance_text.substr(0, slash_pos);

    if VUNLIKELY (!parse_someip_id(id_text, path_id)) {
      return false;
    }

    has_path_id = true;
  }

  if VUNLIKELY (!parse_someip_id(instance_text, instance)) {
    return false;
  }

  if (impl_type == kServer || impl_type == kClient) {
    const auto method_iter = active_dictionary->find("method");

    if (method_iter != active_dictionary->end()) {
      uint16_t query_method = 0;

      if VUNLIKELY (!parse_someip_id(method_iter->second, query_method)) {
        return false;
      }

      const bool caller_override = env_remapped && protocol->dictionary.find("method") != protocol->dictionary.end();

      if VUNLIKELY (!caller_override && has_path_id && query_method != path_id) {
        return false;
      }

      method = query_method;
    } else if (has_path_id) {
      method = path_id;
    } else {
      return false;
    }
  } else {
    const auto groups_iter = active_dictionary->find("groups");

    if (groups_iter != active_dictionary->end() && !groups_iter->second.empty()) {
      if VUNLIKELY (!parse_someip_groups(groups_iter->second, groups)) {
        return false;
      }
    }

    const auto event_iter = active_dictionary->find("event");

    if (event_iter != active_dictionary->end()) {
      uint16_t query_event = 0;

      if VUNLIKELY (!parse_someip_id(event_iter->second, query_event)) {
        return false;
      }

      const bool caller_override = env_remapped && protocol->dictionary.find("event") != protocol->dictionary.end();

      if VUNLIKELY (!caller_override && has_path_id && query_event != path_id) {
        return false;
      }

      method = query_event;
    } else if (has_path_id) {
      method = path_id;
    } else {
      return false;
    }

    if (groups.empty() && method != 0) {
      groups.emplace(method == std::numeric_limits<uint16_t>::max() ? static_cast<uint16_t>(1) : method);
    }

    const auto field_iter = active_dictionary->find("field");

    if (field_iter != active_dictionary->end()) {
      field = Helpers::to_int(field_iter->second, 0) != 0;
    } else if (impl_type == kSetter || impl_type == kGetter) {
      field = true;
    }
  }

  if (!active_fragment.empty()) {
    type.assign(active_fragment.data(), active_fragment.size());
  }

  return true;
}

std::unique_ptr<ServerImpl> SomeipTransport::create_server() const { return std::make_unique<SomeipServerImpl>(*this); }

std::unique_ptr<ClientImpl> SomeipTransport::create_client() const { return std::make_unique<SomeipClientImpl>(*this); }

std::unique_ptr<PublisherImpl> SomeipTransport::create_publisher() const {
  return std::make_unique<SomeipPublisherImpl>(*this);
}

std::unique_ptr<SubscriberImpl> SomeipTransport::create_subscriber() const {
  return std::make_unique<SomeipSubscriberImpl>(*this);
}

std::unique_ptr<SetterImpl> SomeipTransport::create_setter() const { return std::make_unique<SomeipSetterImpl>(*this); }

std::unique_ptr<GetterImpl> SomeipTransport::create_getter() const { return std::make_unique<SomeipGetterImpl>(*this); }

bool SomeipTransport::is_valid() const {
  if VUNLIKELY (service == 0 || instance == 0 || (!type.empty() && type != "tcp" && type != "udp")) {
    return false;
  }

  if VUNLIKELY ((groups.empty() || method == 0) && (get_impl_type() == kPublisher || get_impl_type() == kSubscriber ||
                                                    get_impl_type() == kSetter || get_impl_type() == kGetter)) {
    return false;
  }

  if VUNLIKELY (!field && (get_impl_type() == kSetter || get_impl_type() == kGetter)) {
    return false;
  }

  return true;
}

static void write_groups(std::ostream& ostream, const SomeipTransport::Groups& groups) noexcept {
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

std::ostream& operator<<(std::ostream& ostream, const SomeipTransport& transport) noexcept {
  std::ios_base::fmtflags f = ostream.flags();

  ostream << "SomeipTransport:"
          << "[type]" << +transport.get_impl_type() << std::hex << "[service]0x" << transport.service << "[instance]0x"
          << transport.instance << "[method]0x" << transport.method << "[groups]";
  write_groups(ostream, transport.groups);
  ostream << std::dec << "[field]" << transport.field;

  if (!transport.type.empty()) {
    ostream << "[protocol]" << transport.type;
  }

  ostream.flags(f);

  return ostream;
}

// TransportPluginSomeip
class TransportPluginSomeip : public TransportPluginInterface {
 protected:
  TransportType get_transport_type() const override { return TransportType::kSomeip; }

  std::unique_ptr<Transport> create() const override { return std::make_unique<SomeipTransport>(); }
};

#ifdef VLINK_LIBRARY
VLINK_PLUGIN_DECLARE(TransportPluginSomeip, 1, 0)
#endif

}  // namespace vlink
