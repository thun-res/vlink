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

#include <vlink/base/condition_variable.h>
#include <vlink/base/helpers.h>
#include <vlink/base/macros.h>
#include <vlink/base/utils.h>
#include <vlink/external/launcher/scheduler.h>
//
#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vlink {

[[maybe_unused]] static constexpr size_t kLauncherMaxStatusLen = 191U;
[[maybe_unused]] static constexpr uint32_t kLauncherTimerDrainMs = 2000U;

inline std::string launcher_to_lower_ascii(std::string_view text) {
  std::string out(text);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return out;
}

inline std::optional<bool> launcher_parse_bool_str(std::string_view raw) {
  const std::string val = launcher_to_lower_ascii(Helpers::trim_string_view(raw));

  if (val.empty()) {
    return std::nullopt;
  }

  if (val == "1" || val == "true" || val == "yes" || val == "on") {
    return true;
  }

  if (val == "0" || val == "false" || val == "no" || val == "off") {
    return false;
  }

  return std::nullopt;
}

inline void launcher_set_error(std::string* error_msg, std::string_view msg) {
  if (error_msg != nullptr) {
    error_msg->assign(msg.data(), msg.size());
  }
}

template <typename StringT>
inline std::string launcher_join_strings(const std::vector<StringT>& items, std::string_view sep = ", ") {
  if (items.empty()) {
    return {};
  }

  size_t total = sep.size() * (items.size() - 1U);

  for (const auto& item : items) {
    total += item.size();
  }

  std::string out;
  out.reserve(total);

  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0U) {
      out.append(sep.data(), sep.size());
    }

    out.append(items[i]);
  }

  return out;
}

inline size_t launcher_utf8_safe_prefix_len(std::string_view text, size_t max_bytes) noexcept {
  if (text.size() <= max_bytes) {
    return text.size();
  }

  size_t len = max_bytes;

  while (len > 0U && (static_cast<unsigned char>(text[len]) & 0xC0U) == 0x80U) {
    --len;
  }

  if (len == 0U) {
    return 0U;
  }

  const auto lead = static_cast<unsigned char>(text[len - 1U]);
  size_t seq_len = 1U;

  if ((lead & 0x80U) == 0U) {
    seq_len = 1U;
  } else if ((lead & 0xE0U) == 0xC0U) {
    seq_len = 2U;
  } else if ((lead & 0xF0U) == 0xE0U) {
    seq_len = 3U;
  } else if ((lead & 0xF8U) == 0xF0U) {
    seq_len = 4U;
  }

  if (seq_len > 1U && len - 1U + seq_len > max_bytes) {
    return len - 1U;
  }

  return len;
}

inline std::string launcher_truncate_utf8(std::string_view text, size_t max_bytes) {
  if (text.size() <= max_bytes) {
    return std::string(text);
  }

  return std::string(text.substr(0U, launcher_utf8_safe_prefix_len(text, max_bytes)));
}

inline void launcher_sanitize_line(std::string& text) {
  for (char& ch : text) {
    const auto uch = static_cast<unsigned char>(ch);

    if VUNLIKELY (uch < 0x20U || uch == 0x7FU) {
      ch = ' ';
    }
  }
}

inline std::string launcher_sanitize_status_text(std::string_view text) {
  std::string clean(text.substr(0U, launcher_utf8_safe_prefix_len(text, kLauncherMaxStatusLen)));
  launcher_sanitize_line(clean);
  return clean;
}

inline std::string launcher_sanitize_token(std::string_view text) {
  std::string out;
  out.reserve(std::min<size_t>(text.size(), 96U));

  for (const char ch : text) {
    if (out.size() >= 96U) {
      break;
    }

    const auto uch = static_cast<unsigned char>(ch);
    out.push_back((std::isalnum(uch) != 0 || ch == '-' || ch == '_' || ch == '.') ? ch : '_');
  }

  return out.empty() ? std::string("launcher") : out;
}

namespace launcher {

enum NotifyKind : uint8_t {
  kNotifyAttach = 1,
  kNotifyReady = 2,
  kNotifyHeartbeat = 3,
  kNotifyStatus = 4,
  kNotifyStopping = 5,
  kNotifyHostOk = 6,
  kNotifyHostErr = 7,
  kNotifyUnitStopped = 8,
  kNotifyUnitFailed = 9,
  kNotifyHostSelfStop = 10,
  kNotifyDiagnostics = 11,
};

[[maybe_unused]] static constexpr std::string_view kEnvParentName = "VLINK_LAUNCHER_PARENT_NAME";
[[maybe_unused]] static constexpr std::string_view kEnvNotifyUrl = "VLINK_LAUNCHER_PARENT_NOTIFY_URL";
[[maybe_unused]] static constexpr std::string_view kEnvNotifyKey = "VLINK_LAUNCHER_NOTIFY_KEY";
[[maybe_unused]] static constexpr std::string_view kEnvNotifyGen = "VLINK_LAUNCHER_NOTIFY_GEN";
[[maybe_unused]] static constexpr std::string_view kEnvWatchdogMs = "VLINK_LAUNCHER_WATCHDOG_MS";
[[maybe_unused]] static constexpr std::string_view kEnvNotifyStartMs = "VLINK_LAUNCHER_NOTIFY_START_MS";
[[maybe_unused]] static constexpr std::string_view kEnvNotifyNative = "VLINK_LAUNCHER_NOTIFY_NATIVE";
[[maybe_unused]] static constexpr std::string_view kEnvNotifySecurity = "VLINK_LAUNCHER_NOTIFY_SECURITY";
[[maybe_unused]] static constexpr std::string_view kEnvNotifyAllowIp = "VLINK_LAUNCHER_NOTIFY_ALLOW_IP";
[[maybe_unused]] static constexpr std::string_view kEnvNotifyPeerIp = "VLINK_LAUNCHER_NOTIFY_PEER_IP";
[[maybe_unused]] static constexpr std::string_view kEnvNotifySecKey = "VLINK_LAUNCHER_NOTIFY_SEC_KEY";

[[maybe_unused]] static constexpr size_t kMaxShortSize = 64U;
[[maybe_unused]] static constexpr size_t kMaxNameSize = 256U;
[[maybe_unused]] static constexpr size_t kMaxTextSize = 512U;
[[maybe_unused]] static constexpr size_t kMaxDetailSize = 1024U;
[[maybe_unused]] static constexpr uint64_t kSampleWindowMs = 5000U;
[[maybe_unused]] static constexpr size_t kMaxDiagnosticsBytes = 2U * 1024U * 1024U;
[[maybe_unused]] static constexpr size_t kMaxPathSize = 2048U;
[[maybe_unused]] static constexpr size_t kMaxUnitListSize = 1024U;
[[maybe_unused]] static constexpr size_t kMaxChannelUrlLen = 120U;
[[maybe_unused]] static constexpr size_t kMaxShmNameSize = 80U;

[[maybe_unused]] static constexpr std::string_view kAnnounceUrlPath = "launcher/announce/v1";
[[maybe_unused]] static constexpr std::string_view kStatusUrlPrefix = "launcher/status/";
[[maybe_unused]] static constexpr std::string_view kControlUrlPrefix = "launcher/control/";
[[maybe_unused]] static constexpr std::string_view kNotifyUrlPrefix = "launcher/notify/";
[[maybe_unused]] static constexpr size_t kNotifySessionBytes = 8U;

inline bool is_dds_scheme(std::string_view scheme) noexcept {
  return scheme == "dds" || scheme == "ddsc" || scheme == "ddsr";
}

inline bool is_valid_transport_scheme(std::string_view scheme) noexcept {
  return is_dds_scheme(scheme) || scheme == "zenoh" || scheme == "shm" || scheme == "shm2" || scheme == "intra";
}

inline std::string extract_url_scheme(std::string_view url) {
  const size_t sep = url.find("://");

  if (sep == std::string_view::npos || sep == 0U) {
    return {};
  }

  return launcher_to_lower_ascii(url.substr(0U, sep));
}

inline std::string resolve_effective_scheme(std::string_view scheme) {
  std::string lower = launcher_to_lower_ascii(scheme);

  if (lower == "intra") {
    auto bound = Utils::get_env("VLINK_INTRA_BIND");

    if (bound == "ddsf") {
      return "dds";
    }

#ifdef __ANDROID__
    if (bound == "shm" || bound == "shm2") {
      return lower;
    }
#endif

    if (is_valid_transport_scheme(bound)) {
      return bound;
    }
  }

  return lower;
}

inline bool validate_full_channel_url(std::string_view raw, std::string_view field_name, std::string* error_msg) {
  const std::string_view trimmed = Helpers::trim_string_view(raw);

  if (trimmed.empty()) {
    return true;
  }

  if VUNLIKELY (trimmed.size() > kMaxChannelUrlLen) {
    launcher_set_error(error_msg, "Field '" + std::string(field_name) + "' URL exceeds maximum length (" +
                                      std::to_string(kMaxChannelUrlLen) + ").");
    return false;
  }

  const size_t sep = trimmed.find("://");

  if VUNLIKELY (sep == std::string_view::npos || sep == 0U || sep + 3U >= trimmed.size()) {
    launcher_set_error(error_msg, "Field '" + std::string(field_name) + "' must be a full VLink URL (scheme://path).");
    return false;
  }

  const std::string_view after_scheme = trimmed.substr(sep + 3U);
  const size_t qpos = after_scheme.find('?');
  std::string_view path_part = (qpos == std::string_view::npos) ? after_scheme : after_scheme.substr(0U, qpos);

  while (!path_part.empty() && path_part.front() == '/') {
    path_part.remove_prefix(1U);
  }

  if VUNLIKELY (path_part.empty()) {
    launcher_set_error(error_msg, "Field '" + std::string(field_name) + "' must contain a non-empty topic path.");
    return false;
  }

  const std::string scheme = resolve_effective_scheme(trimmed.substr(0U, sep));

  if VUNLIKELY (!is_valid_transport_scheme(scheme)) {
    launcher_set_error(error_msg,
                       "Field '" + std::string(field_name) + "' uses unsupported transport scheme '" + scheme + "'.");
    return false;
  }

  if VUNLIKELY (trimmed.find('#') != std::string_view::npos) {
    launcher_set_error(error_msg, "Field '" + std::string(field_name) + "' cannot contain URL fragment '#'.");
    return false;
  }

  for (const char ch : trimmed) {
    const auto uch = static_cast<unsigned char>(ch);

    if VUNLIKELY (uch <= 0x20U || uch == 0x7FU || ch == '\\') {
      launcher_set_error(error_msg, "Field '" + std::string(field_name) + "' contains invalid URL characters.");
      return false;
    }
  }

  if (scheme == "shm" || scheme == "shm2") {
    if VUNLIKELY (after_scheme.front() == '/') {
      launcher_set_error(error_msg, "Field '" + std::string(field_name) + "' requires a non-empty SHM host.");
      return false;
    }

    if (path_part.find('/') == path_part.size() - 1U) {
      path_part.remove_suffix(1U);
    }

    if VUNLIKELY (path_part.size() > kMaxShmNameSize) {
      launcher_set_error(error_msg, "Field '" + std::string(field_name) + "' exceeds the SHM address limit of " +
                                        std::to_string(kMaxShmNameSize) + " bytes.");
      return false;
    }

    if (qpos != std::string_view::npos && after_scheme.size() - qpos > kMaxShmNameSize) {
      static constexpr std::string_view kEvent = "event=";

      for (const auto param : Helpers::split_view(after_scheme.substr(qpos + 1U), '&')) {
        if VUNLIKELY (param.size() > kEvent.size() + kMaxShmNameSize && Helpers::has_startwith(param, kEvent)) {
          launcher_set_error(error_msg, "Field '" + std::string(field_name) + "' exceeds the SHM event limit of " +
                                            std::to_string(kMaxShmNameSize) + " bytes.");
          return false;
        }
      }
    }
  }

  return true;
}

inline bool scheme_supports_qos(std::string_view scheme) noexcept { return is_dds_scheme(scheme) || scheme == "zenoh"; }

inline bool scheme_supports_domain(std::string_view scheme) noexcept { return scheme != "intra"; }

inline constexpr std::string_view default_transport_scheme() noexcept {
#if defined(VLINK_SUPPORT_DDS)
  return "dds";
#elif defined(VLINK_SUPPORT_DDSC)
  return "ddsc";
#elif defined(VLINK_SUPPORT_DDSR)
  return "ddsr";
#elif defined(VLINK_SUPPORT_ZENOH)
  return "zenoh";
#elif defined(VLINK_SUPPORT_SHM2)
  return "shm2";
#elif defined(VLINK_SUPPORT_SHM)
  return "shm";
#else
  return "intra";
#endif
}

struct ParsedUrlPrefix final {
  std::string scheme;
  std::string path_prefix;
  bool valid{false};
};

inline ParsedUrlPrefix parse_url_prefix(std::string_view raw) {
  ParsedUrlPrefix parsed;
  const std::string_view trimmed = Helpers::trim_string_view(raw);

  if (trimmed.empty()) {
    parsed.scheme = std::string(default_transport_scheme());
    parsed.valid = true;
    return parsed;
  }

  if (trimmed.find('?') != std::string_view::npos || trimmed.find('#') != std::string_view::npos) {
    return parsed;
  }

  const size_t sep = trimmed.find("://");

  if (sep == std::string_view::npos) {
    parsed.scheme = launcher_to_lower_ascii(trimmed);
  } else {
    parsed.scheme = launcher_to_lower_ascii(trimmed.substr(0U, sep));
    std::string_view rest = trimmed.substr(sep + 3U);

    while (!rest.empty() && rest.front() == '/') {
      rest.remove_prefix(1U);
    }

    while (!rest.empty() && rest.back() == '/') {
      rest.remove_suffix(1U);
    }

    if (rest.find("//") != std::string_view::npos) {
      return parsed;
    }

    for (const char ch : rest) {
      const auto uch = static_cast<unsigned char>(ch);

      if (uch <= 0x20U || uch == 0x7FU || ch == '\\' || ch == ':') {
        return parsed;
      }
    }

    parsed.path_prefix.assign(rest.data(), rest.size());
  }

  parsed.valid = is_valid_transport_scheme(parsed.scheme);
  return parsed;
}

struct TransportOpts final {
  std::string url_prefix;
  std::string announce_url;
  std::string status_url;
  std::string control_url;
  std::string notify_url;
  std::string scheme;
  std::string path_prefix;
  int domain_id{0};
  bool native_mode{true};
  bool security{true};
  std::string security_key;
  std::string allow_ip;
  std::string peer_ip;
};

inline std::string resolve_channel_scheme(std::string_view url, const TransportOpts& opts) {
  if (!url.empty()) {
    return resolve_effective_scheme(extract_url_scheme(url));
  }

  return resolve_effective_scheme(opts.scheme.empty() ? default_transport_scheme() : std::string_view(opts.scheme));
}

inline TransportOpts normalize_transport_opts(const TransportOpts& explicit_opts) {
  TransportOpts opts = explicit_opts;
  const ParsedUrlPrefix parsed = parse_url_prefix(opts.url_prefix);

  if (parsed.valid) {
    opts.scheme = resolve_effective_scheme(parsed.scheme);
    opts.path_prefix = parsed.path_prefix;
  } else {
    opts.scheme = std::string(default_transport_scheme());
    opts.path_prefix.clear();
  }

  opts.url_prefix = opts.scheme + "://";

  if (!opts.path_prefix.empty()) {
    opts.url_prefix += opts.path_prefix + "/";
  }

  opts.announce_url = Helpers::trim_string(opts.announce_url);
  opts.status_url = Helpers::trim_string(opts.status_url);
  opts.control_url = Helpers::trim_string(opts.control_url);
  opts.notify_url = Helpers::trim_string(opts.notify_url);
  opts.allow_ip = Helpers::trim_string(opts.allow_ip);

  if (opts.allow_ip.size() > 2U && opts.allow_ip.front() == '[' && opts.allow_ip.back() == ']') {
    opts.allow_ip.pop_back();
    opts.allow_ip.erase(0U, 1U);
  }

  opts.peer_ip = Helpers::trim_string(opts.peer_ip);
  opts.domain_id = std::clamp(opts.domain_id, 0, 255);
  return opts;
}

[[nodiscard]] inline std::string build_channel_url(const TransportOpts& opts, std::string_view topic_path,
                                                   std::string_view dds_qos = {}) {
  const std::string_view scheme = opts.scheme.empty() ? default_transport_scheme() : std::string_view(opts.scheme);
  std::string out;
  out.reserve(scheme.size() + 3U + opts.path_prefix.size() + 1U + topic_path.size() + 32U);
  out.append(scheme).append("://");

  if (!opts.path_prefix.empty()) {
    out.append(opts.path_prefix).push_back('/');
  }

  if (!scheme_supports_domain(scheme) && opts.domain_id > 0) {
    out.append("d").append(std::to_string(opts.domain_id)).push_back('/');
  }

  out.append(topic_path);

  const bool add_qos = !dds_qos.empty() && scheme_supports_qos(scheme);
  const bool add_domain = scheme_supports_domain(scheme);

  if (add_qos || add_domain) {
    out.push_back('?');

    if (add_qos) {
      out.append("qos=").append(dds_qos);
    }

    if (add_domain) {
      if (add_qos) {
        out.push_back('&');
      }

      out.append("domain=").append(std::to_string(opts.domain_id));
    }
  }

  return out;
}

[[nodiscard]] inline std::string make_announce_url(const TransportOpts& opts) {
  if (!opts.announce_url.empty()) {
    return opts.announce_url;
  }

  return build_channel_url(opts, kAnnounceUrlPath, "poor");
}

[[nodiscard]] inline std::string instance_path(std::string_view prefix, std::string_view name) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string path;
  path.reserve(prefix.size() + name.size() + 3U);
  path.append(prefix);

  for (const unsigned char ch : name) {
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_') {
      path.push_back(static_cast<char>(ch));
    } else {
      path.push_back('.');
      path.push_back(kHex[ch >> 4U]);
      path.push_back(kHex[ch & 0x0FU]);
    }
  }

  path.append("/v1");
  return path;
}

[[nodiscard]] inline std::string make_status_url(const TransportOpts& opts, std::string_view instance_name) {
  if (!opts.status_url.empty()) {
    return opts.status_url;
  }

  return build_channel_url(opts, instance_path(kStatusUrlPrefix, instance_name), "method");
}

[[nodiscard]] inline std::string make_control_url(const TransportOpts& opts, std::string_view instance_name) {
  if (!opts.control_url.empty()) {
    return opts.control_url;
  }

  return build_channel_url(opts, instance_path(kControlUrlPrefix, instance_name), "method");
}

[[nodiscard]] inline std::string make_stop_url(const TransportOpts& opts, std::string_view instance_name) {
  std::string url = make_control_url(opts, instance_name);
  const std::string scheme = resolve_effective_scheme(extract_url_scheme(url));

  if (scheme != "intra" && scheme != "shm" && scheme != "shm2") {
    return url;
  }

  const size_t query = url.find('?');
  size_t pos = query;

  while (pos != std::string::npos) {
    const size_t key = pos + 1U;
    pos = url.find('&', key);
    const auto param = std::string_view(url).substr(key, pos - key);

    if (param == "event" || param == "event=") {
      url.replace(key, param.size(), "event=stop");
      return url;
    }

    if (Helpers::has_startwith(param, "event=")) {
      url.insert(key + param.size(), ".stop");
      return url;
    }
  }

  if (query == std::string::npos) {
    url.push_back('?');
  } else if (url.back() != '?' && url.back() != '&') {
    url.push_back('&');
  }

  url.append("event=stop");
  return url;
}

[[nodiscard]] inline std::string make_notify_url(const TransportOpts& opts, std::string_view session_id) {
  return build_channel_url(opts, std::string(kNotifyUrlPrefix).append(session_id).append("/v1"), "method");
}

inline bool is_loopback_address(std::string_view address) noexcept {
  const auto slash = address.find('/');

  if (slash != std::string_view::npos) {
    address.remove_prefix(slash + 1U);
  }

  if (address == "127.0.0.1" || address == "::1" || address == "[::1]") {
    return true;
  }

  const auto port = address.rfind(':');
  const auto host = address.substr(0U, port);
  return (host == "127.0.0.1" || host == "[::1]") && port != std::string_view::npos &&
         address.find_first_not_of("0123456789", port + 1U) == std::string_view::npos;
}

inline std::string_view channel_security_error(const TransportOpts& opts, std::string_view scheme) {
  if (!opts.security || scheme == "intra") {
    return {};
  }

  if (opts.native_mode && opts.security_key.empty()) {
    if (scheme == "shm" || scheme == "shm2") {
      return {};
    }

    const auto peers = Helpers::split_any_view(opts.peer_ip);

    if ((opts.allow_ip.empty() ? is_loopback_address(Utils::get_native_ip()) : is_loopback_address(opts.allow_ip)) &&
        std::all_of(peers.begin(), peers.end(), is_loopback_address)) {
      return {};
    }
  }

#ifdef VLINK_ENABLE_SECURITY
  if (Helpers::trim_string_view(opts.security_key).empty()) {
    return "Encrypted remote control requires launcher.security_key or VLINK_LAUNCHER_KEY.";
  }

  return {};
#else
  return "Launcher security is required (remote mode or security_key set), "
         "but VLink was built without ENABLE_SECURITY (OpenSSL).";
#endif
}

inline bool validate_generated_url(std::string_view url, std::string_view field_name, std::string* error_msg) {
  return url.size() <= kMaxShmNameSize || validate_full_channel_url(url, field_name, error_msg);
}

inline bool validate_instance_urls(const TransportOpts& opts, std::string_view instance_name, std::string* error_msg) {
  if (!instance_name.empty() && opts.status_url.empty() &&
      !validate_generated_url(make_status_url(opts, instance_name), "launcher.status_url", error_msg)) {
    return false;
  }

  return (instance_name.empty() && opts.control_url.empty()) ||
         validate_generated_url(make_stop_url(opts, instance_name), "launcher.control_url", error_msg);
}

[[nodiscard]] inline bool validate_transport_opts(const TransportOpts& opts, std::string_view instance_name,
                                                  std::string* error_msg) {
  if (!opts.url_prefix.empty() && !parse_url_prefix(opts.url_prefix).valid) {
    launcher_set_error(error_msg, "Invalid launcher url_prefix. Expected a supported scheme and optional topic path.");
    return false;
  }

  if (opts.domain_id < 0 || opts.domain_id > 255) {
    launcher_set_error(error_msg, "Launcher domain_id must be in [0, 255].");
    return false;
  }

  if (!validate_full_channel_url(opts.announce_url, "launcher.announce_url", error_msg) ||
      !validate_full_channel_url(opts.status_url, "launcher.status_url", error_msg) ||
      !validate_full_channel_url(opts.control_url, "launcher.control_url", error_msg) ||
      !validate_full_channel_url(opts.notify_url, "launcher.notify_url", error_msg)) {
    return false;
  }

  const TransportOpts norm = normalize_transport_opts(opts);

  for (const auto* url : {&norm.announce_url, &norm.status_url, &norm.control_url, &norm.notify_url}) {
    const auto scheme = resolve_channel_scheme(*url, norm);
    const auto error = channel_security_error(norm, scheme);

    if VUNLIKELY (!error.empty()) {
      launcher_set_error(error_msg, error);
      return false;
    }
  }

  if (norm.announce_url.empty() &&
      !validate_generated_url(make_announce_url(norm), "launcher.announce_url", error_msg)) {
    return false;
  }

  if (norm.notify_url.empty() &&
      !validate_generated_url(make_notify_url(norm, std::string(kNotifySessionBytes * 2U, '0')), "launcher.notify_url",
                              error_msg)) {
    return false;
  }

  return validate_instance_urls(norm, instance_name, error_msg);
}

}  // namespace launcher

[[nodiscard]] inline uint32_t launcher_heartbeat_interval_ms(uint32_t watchdog_ms) noexcept {
  return watchdog_ms > 0U ? std::clamp<uint32_t>(watchdog_ms / 3U, 1U, 200U) : 0U;
}

VLINK_LAUNCHER_API_EXPORT bool launcher_notify_startup_stop(std::string_view unit_name = {}) noexcept;

VLINK_LAUNCHER_API_EXPORT bool launcher_notify_host_handshake(bool ok, std::string_view err_msg,
                                                              uint32_t timeout_ms = 0U) noexcept;

VLINK_LAUNCHER_API_EXPORT bool launcher_notify_host_unit(std::string_view unit_name, launcher::NotifyKind kind,
                                                         std::string_view text = {},
                                                         uint32_t timeout_ms = 1500U) noexcept;

VLINK_LAUNCHER_API_EXPORT bool launcher_notify_heartbeat_timed(uint32_t timeout_ms) noexcept;

VLINK_LAUNCHER_API_EXPORT bool launcher_forward_status(std::string_view unit_name, std::string_view text,
                                                       uint32_t watchdog_ms, uint64_t last_heartbeat_ms) noexcept;

VLINK_LAUNCHER_API_EXPORT void launcher_notify_shutdown() noexcept;

struct LauncherInFlightTracker final {
  static constexpr uint64_t kClosedBit = uint64_t{1} << 63U;
  static constexpr uint64_t kCountMask = kClosedBit - 1U;

  std::atomic<uint64_t> state{0U};
  std::mutex mtx;
  ConditionVariable cv;

  [[nodiscard]] bool acquire() noexcept {
    uint64_t cur = state.load(std::memory_order_acquire);

    while (true) {
      if VUNLIKELY ((cur & kClosedBit) != 0U) {
        return false;
      }

      if VLIKELY (state.compare_exchange_weak(cur, cur + 1U, std::memory_order_acq_rel, std::memory_order_acquire)) {
        return true;
      }
    }
  }

  void release() noexcept {
    const uint64_t prev = state.fetch_sub(1U, std::memory_order_acq_rel);

    if VUNLIKELY (prev == (kClosedBit | 1U)) {
      std::lock_guard lock(mtx);
      cv.notify_all();
    }
  }

  [[nodiscard]] bool is_closed() const noexcept { return (state.load(std::memory_order_acquire) & kClosedBit) != 0U; }

  void stop_accepting() noexcept { (void)state.fetch_or(kClosedBit, std::memory_order_acq_rel); }

  void reset_accepting() noexcept { (void)state.fetch_and(~kClosedBit, std::memory_order_acq_rel); }

  [[nodiscard]] size_t count() const noexcept {
    return static_cast<size_t>(state.load(std::memory_order_acquire) & kCountMask);
  }

  [[nodiscard]] bool drain(uint32_t timeout_ms) {
    const uint64_t prev = state.fetch_or(kClosedBit, std::memory_order_acq_rel);

    if VLIKELY ((prev & kCountMask) == 0U) {
      return true;
    }

    if (timeout_ms == 0U) {
      return (state.load(std::memory_order_acquire) & kCountMask) == 0U;
    }

    std::unique_lock lock(mtx);
    return cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                       [this]() { return (state.load(std::memory_order_acquire) & kCountMask) == 0U; });
  }
};

struct LauncherInFlightToken final {
  std::shared_ptr<LauncherInFlightTracker> tracker;

  LauncherInFlightToken() = default;

  explicit LauncherInFlightToken(std::shared_ptr<LauncherInFlightTracker> t) : tracker(std::move(t)) {}

  LauncherInFlightToken(const LauncherInFlightToken&) = delete;

  LauncherInFlightToken& operator=(const LauncherInFlightToken&) = delete;

  LauncherInFlightToken(LauncherInFlightToken&& other) noexcept : tracker(std::move(other.tracker)) {}

  LauncherInFlightToken& operator=(LauncherInFlightToken&& other) noexcept {
    if (this != &other) {
      release();
      tracker = std::move(other.tracker);
    }

    return *this;
  }

  void release() noexcept {
    if (tracker) {
      auto t = std::move(tracker);
      t->release();
    }
  }

  ~LauncherInFlightToken() { release(); }
};

struct LauncherDagNode final {
  std::string name;
  std::string group;
  uint16_t priority{MessageLoop::kNormalPriority};
  size_t order{0U};
  std::vector<std::string> deps;
  std::vector<std::string> soft_deps;
  std::string scheduler;
  bool autostart{true};
};

struct LauncherDagResult final {
  bool ok{false};
  bool has_cycle{false};
  bool has_parallel_tasks{false};
  std::vector<size_t> topo_indices;
  std::string error;
};

inline LauncherDagResult launcher_compute_topological_order(const std::vector<LauncherDagNode>& nodes,
                                                            std::string_view item_kind) {
  LauncherDagResult res;
  const size_t n = nodes.size();

  if (n == 0U) {
    res.ok = true;
    return res;
  }

  std::unordered_map<std::string_view, size_t> name_to_idx;
  name_to_idx.reserve(n);

  for (size_t i = 0; i < n; ++i) {
    if (nodes[i].name.empty()) {
      res.error = "Empty " + std::string(item_kind) + " name.";
      return res;
    }

    if (!name_to_idx.emplace(nodes[i].name, i).second) {
      res.error = "Duplicate " + std::string(item_kind) + " name '" + nodes[i].name + "'.";
      return res;
    }
  }

  std::vector<std::vector<size_t>> adj(n);
  std::vector<size_t> indegree(n, 0U);
  std::vector<size_t> seen_mark(n, n);

  for (size_t i = 0; i < n; ++i) {
    auto add_dep_edge = [&nodes, i, item_kind, &res, &name_to_idx, &seen_mark, &adj, &indegree](
                            const std::string& dep, bool required_dep) -> bool {
      if (dep == nodes[i].name) {
        res.has_cycle = true;
        res.error = "Self-dependency detected on " + std::string(item_kind) + " '" + dep + "'.";
        return false;
      }

      auto it = name_to_idx.find(dep);

      if (it == name_to_idx.end()) {
        if (required_dep && res.error.empty()) {
          res.error =
              "Unknown dependency '" + dep + "' referenced by " + std::string(item_kind) + " '" + nodes[i].name + "'.";
        }

        return true;
      }

      if (seen_mark[it->second] == i) {
        return true;
      }

      seen_mark[it->second] = i;
      adj[it->second].push_back(i);
      ++indegree[i];
      return true;
    };

    for (const auto& dep : nodes[i].deps) {
      if (!add_dep_edge(dep, true)) {
        return res;
      }
    }

    for (const auto& dep : nodes[i].soft_deps) {
      if (!add_dep_edge(dep, false)) {
        return res;
      }
    }
  }

  struct ReadyEntry final {
    uint16_t priority{0U};
    size_t order{0U};
    size_t index{0U};

    bool operator<(const ReadyEntry& rhs) const noexcept {
      if (priority != rhs.priority) {
        return priority < rhs.priority;
      }

      return order > rhs.order;
    }
  };

  std::priority_queue<ReadyEntry> ready;

  for (size_t i = 0; i < n; ++i) {
    if (indegree[i] == 0U) {
      ready.push(ReadyEntry{nodes[i].priority, nodes[i].order, i});
    }
  }

  res.topo_indices.reserve(n);

  while (!ready.empty()) {
    res.has_parallel_tasks = res.has_parallel_tasks || ready.size() > 1U;
    const ReadyEntry cur = ready.top();
    ready.pop();
    res.topo_indices.push_back(cur.index);

    for (const size_t nxt : adj[cur.index]) {
      --indegree[nxt];

      if (indegree[nxt] == 0U) {
        ready.push(ReadyEntry{nodes[nxt].priority, nodes[nxt].order, nxt});
      }
    }
  }

  if (res.topo_indices.size() != n) {
    std::vector<std::string> cycle_nodes;

    for (size_t i = 0; i < n; ++i) {
      if (indegree[i] > 0U) {
        cycle_nodes.push_back(nodes[i].name);
      }
    }

    res.has_cycle = true;
    res.error = "Dependency cycle detected. Cyclic or blocked " + std::string(item_kind) +
                "s: " + launcher_join_strings(cycle_nodes);
    res.topo_indices.clear();
    return res;
  }

  res.ok = res.error.empty();

  if (!res.ok) {
    res.topo_indices.clear();
  }

  return res;
}

inline std::string launcher_escape_dot_label(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 4U);

  for (const char ch : text) {
    if (ch == '\n' || ch == '\r') {
      out.append(ch == '\n' ? "\\n" : "\\r");
      continue;
    }

    if (ch == '"' || ch == '\\') {
      out.push_back('\\');
    }

    out.push_back(ch);
  }

  return out;
}

inline auto launcher_group_dag_nodes(const std::vector<LauncherDagNode>& nodes) {
  std::map<std::pair<std::string_view, std::string_view>, std::vector<const LauncherDagNode*>> grouped;

  for (const auto& node : nodes) {
    grouped[{node.group, node.scheduler}].push_back(&node);
  }

  return grouped;
}

inline std::string launcher_format_dot_graph(const std::string& graph_name, const std::vector<LauncherDagNode>& nodes) {
  std::string out =
      "digraph \"" + launcher_escape_dot_label(graph_name) +
      "\" {\n"
      "  rankdir=LR;\n"
      "  graph [fontname=\"sans-serif\", fontcolor=\"#334155\", color=\"#94a3b8\", labeljust=l, pad=0.15];\n"
      "  node [shape=box, style=\"rounded,filled\", fontname=\"sans-serif\", color=\"#4682a9\", "
      "fillcolor=\"#edf6fc\"];\n"
      "  edge [color=\"#486581\", arrowsize=0.75];\n";

  for (const auto& [key, members] : launcher_group_dag_nodes(nodes)) {
    const auto& [group, scheduler] = key;

    if (!group.empty()) {
      const auto label = launcher_escape_dot_label(group);
      out.append("  subgraph \"cluster_")
          .append(scheduler.empty() ? label : launcher_escape_dot_label(members.front()->name))
          .append("\" {\n    label=\"");

      if (scheduler.empty()) {
        out.append("group: ").append(label);
      } else {
        out.append(label).append(" / ").append(launcher_escape_dot_label(scheduler));
      }

      out.append("\";\n");
    }

    for (const auto* node : members) {
      out.append(group.empty() ? "  \"" : "    \"").append(launcher_escape_dot_label(node->name)).append("\";\n");
    }

    if (!group.empty()) {
      out += "  }\n";
    }
  }

  for (const auto& node : nodes) {
    const auto name = launcher_escape_dot_label(node.name);

    for (const auto& dep : node.deps) {
      out.append("  \"").append(launcher_escape_dot_label(dep)).append("\" -> \"").append(name).append("\";\n");
    }

    for (const auto& dep : node.soft_deps) {
      out.append("  \"")
          .append(launcher_escape_dot_label(dep))
          .append("\" -> \"")
          .append(name)
          .append("\" [style=dashed];\n");
    }
  }

  out += "}\n";
  return out;
}

inline bool launcher_parse_cpus(std::string_view text, std::vector<uint32_t>& out) {
  std::vector<uint32_t> cpus;

  while (!text.empty()) {
    uint32_t cpu = 0U;
    const auto* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, cpu);

    if (result.ec != std::errc{}) {
      return false;
    }

    cpus.push_back(cpu);

    if (result.ptr == end) {
      out = std::move(cpus);
      return true;
    }

    if (*result.ptr != ',') {
      return false;
    }

    text.remove_prefix(static_cast<size_t>(result.ptr - text.data()) + 1U);
  }

  return false;
}

inline std::string launcher_format_cpus(const std::vector<uint32_t>& cpus) {
  std::string text;

  for (const auto cpu : cpus) {
    if (!text.empty()) {
      text += ',';
    }

    text += std::to_string(cpu);
  }

  return text;
}

inline bool launcher_validate_cpus(const std::vector<uint32_t>& cpus, std::string* error_msg) {
  if (cpus.size() > 1U && std::unordered_set<uint32_t>(cpus.begin(), cpus.end()).size() != cpus.size()) {
    launcher_set_error(error_msg, "Field 'cpus' must contain distinct CPU IDs.");
    return false;
  }

  return true;
}

inline bool launcher_valid_scheduler_enums(const LauncherScheduler::Config& cfg) noexcept {
  return cfg.mode <= LauncherScheduler::Mode::kDeterministic && cfg.queue <= MessageLoop::kPriorityType &&
         cfg.strategy <= MessageLoop::kBlockStrategy && cfg.os_policy <= LauncherScheduler::OsPolicy::kRoundRobin;
}

inline bool launcher_valid_routine_worker(const LauncherScheduler::Config& cfg, int worker) noexcept {
  return cfg.queue != MessageLoop::kLockfreeType &&
         (worker == -1 ||
          (worker >= 0 && cfg.mode == LauncherScheduler::Mode::kMulti && static_cast<uint32_t>(worker) < cfg.threads));
}

template <typename JsonT>
inline bool launcher_valid_routines(const JsonT& params, const LauncherScheduler::Config& cfg) {
  const auto routines = params.find("launcher_routines");

  if (routines == params.end()) {
    return true;
  }

  if (!routines->is_object() || (!routines->empty() && cfg.queue == MessageLoop::kLockfreeType)) {
    return false;
  }

#ifndef VLINK_ENABLE_COROUTINE
  if (!routines->empty()) {
    return false;
  }
#endif

  for (const auto& entry : routines->items()) {
    if (entry.key().empty() || entry.key().size() > launcher::kMaxNameSize || !entry.value().is_object()) {
      return false;
    }

    for (const auto& field : entry.value().items()) {
      const auto& value = field.value();

      if (!value.is_number_integer()) {
        return false;
      }

      if (field.key() == "priority") {
        if (value < 1 || value > 65535) {
          return false;
        }
      } else if (field.key() == "worker") {
        if (value < 0 || value >= cfg.threads || !launcher_valid_routine_worker(cfg, value.template get<int>())) {
          return false;
        }
      } else {
        return false;
      }
    }
  }

  return true;
}

inline bool launcher_validate_scheduler_config(const LauncherScheduler::Config& cfg, std::string* error_msg) {
  if VUNLIKELY (!launcher_valid_scheduler_enums(cfg)) {
    launcher_set_error(error_msg, "Scheduler '" + cfg.name + "' has an invalid mode, queue, strategy or OS policy.");
    return false;
  }

  if VUNLIKELY (cfg.threads < 1U || cfg.threads > 64U) {
    launcher_set_error(error_msg, "Scheduler '" + cfg.name + "' threads must be in [1, 64].");
    return false;
  }

  if VUNLIKELY (cfg.wheel_slots < 8U || cfg.wheel_slots > 4096U) {
    launcher_set_error(error_msg, "Scheduler '" + cfg.name + "' wheel_slots must be in [8, 4096].");
    return false;
  }

  if VUNLIKELY (cfg.wheel_tick_ms < 1U || cfg.wheel_tick_ms > 1000U) {
    launcher_set_error(error_msg, "Scheduler '" + cfg.name + "' wheel_tick_ms must be in [1, 1000].");
    return false;
  }

  if (cfg.pin_workers &&
      (cfg.mode != LauncherScheduler::Mode::kMulti || cfg.cpus.empty() || cfg.cpus.size() != cfg.threads)) {
    launcher_set_error(error_msg, "Field 'pin_workers' requires multi mode and one CPU ID per worker.");
    return false;
  }

  return launcher_validate_cpus(cfg.cpus, error_msg);
}

inline bool launcher_parse_scheduler_mode(std::string_view text, LauncherScheduler::Mode& out) noexcept {
  if (text == "single") {
    out = LauncherScheduler::Mode::kSingle;
    return true;
  }

  if (text == "multi") {
    out = LauncherScheduler::Mode::kMulti;
    return true;
  }

  if (text == "deterministic") {
    out = LauncherScheduler::Mode::kDeterministic;
    return true;
  }

  return false;
}

inline bool launcher_parse_queue_type(std::string_view text, LauncherScheduler::QueueType& out) noexcept {
  if (text == "normal" || text == "fifo") {
    out = MessageLoop::kNormalType;
    return true;
  }

  if (text == "lockfree") {
    out = MessageLoop::kLockfreeType;
    return true;
  }

  if (text == "priority") {
    out = MessageLoop::kPriorityType;
    return true;
  }

  return false;
}

inline bool launcher_parse_queue_strategy(std::string_view text, LauncherScheduler::QueueStrategy& out) noexcept {
  if (text == "optimization") {
    out = MessageLoop::kOptimizationStrategy;
    return true;
  }

  if (text == "pop") {
    out = MessageLoop::kPopStrategy;
    return true;
  }

  if (text == "block") {
    out = MessageLoop::kBlockStrategy;
    return true;
  }

  return false;
}

inline bool launcher_parse_os_policy(std::string_view text, LauncherScheduler::OsPolicy& out) noexcept {
  if (text == "default" || text == "other") {
    out = LauncherScheduler::OsPolicy::kDefault;
    return true;
  }

  if (text == "fifo") {
    out = LauncherScheduler::OsPolicy::kFifo;
    return true;
  }

  if (text == "rr" || text == "round_robin") {
    out = LauncherScheduler::OsPolicy::kRoundRobin;
    return true;
  }

  return false;
}

#ifdef VLINK_ENABLE_COROUTINE
inline std::string_view launcher_to_string(LauncherRoutine::State state) noexcept {
  switch (state) {
    case LauncherRoutine::State::kInvalid:
      return "invalid";
    case LauncherRoutine::State::kReady:
      return "ready";
    case LauncherRoutine::State::kRunning:
      return "running";
    case LauncherRoutine::State::kWaiting:
      return "waiting";
    case LauncherRoutine::State::kSleeping:
      return "sleeping";
    case LauncherRoutine::State::kCompleted:
      return "completed";
    case LauncherRoutine::State::kCancelled:
      return "cancelled";
    case LauncherRoutine::State::kFailed:
      return "failed";
  }

  return "invalid";
}
#endif

inline std::string_view launcher_to_string(LauncherScheduler::Mode mode) noexcept {
  switch (mode) {
    case LauncherScheduler::Mode::kSingle:
      return "single";
    case LauncherScheduler::Mode::kMulti:
      return "multi";
    case LauncherScheduler::Mode::kDeterministic:
      return "deterministic";
  }

  return "single";
}

inline std::string_view launcher_to_string(LauncherScheduler::QueueType queue) noexcept {
  switch (queue) {
    case MessageLoop::kNormalType:
      return "normal";
    case MessageLoop::kLockfreeType:
      return "lockfree";
    case MessageLoop::kPriorityType:
      return "priority";
  }

  return "normal";
}

inline std::string_view launcher_to_string(LauncherScheduler::QueueStrategy strategy) noexcept {
  switch (strategy) {
    case MessageLoop::kOptimizationStrategy:
      return "optimization";
    case MessageLoop::kPopStrategy:
      return "pop";
    case MessageLoop::kBlockStrategy:
      return "block";
  }

  return "optimization";
}

inline std::string_view launcher_to_string(LauncherScheduler::OsPolicy policy) noexcept {
  switch (policy) {
    case LauncherScheduler::OsPolicy::kDefault:
      return "default";
    case LauncherScheduler::OsPolicy::kFifo:
      return "fifo";
    case LauncherScheduler::OsPolicy::kRoundRobin:
      return "rr";
  }

  return "default";
}

}  // namespace vlink
