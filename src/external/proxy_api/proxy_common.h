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

#include <vlink/base/bytes.h>
#include <vlink/base/logger.h>
#include <vlink/external/proxy_api.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "../common/bitsery_bytes.h"

#define VLINK_PROXY_ENABLE_FILTER 1
#define VLINK_PROXY_ENABLE_HANDSHAKE 1

namespace vlink {

namespace proxy {

[[maybe_unused]] static constexpr std::string_view kSocketBufStr = "8388608";
[[maybe_unused]] static constexpr std::string_view kSocketMtuStr = "65500";

[[maybe_unused]] static constexpr std::string_view kDataUrlCtx = "://proxy/proxy_data/v3?qos=better&domain=";
[[maybe_unused]] static constexpr std::string_view kViewerDataUrlCtx = "://proxy/viewer_data/v3?qos=better&domain=";

[[maybe_unused]] static constexpr std::string_view kDataReliableUrlCtx =
    "://proxy/proxy_data/reliable/v3?qos=stream&domain=";
[[maybe_unused]] static constexpr std::string_view kViewerDataReliableUrlCtx =
    "://proxy/viewer_data/reliable/v3?qos=stream&domain=";

[[maybe_unused]] static constexpr std::string_view kTimeUrlCtx = "://proxy/time/v3?qos=clock&domain=";
[[maybe_unused]] static constexpr std::string_view kInfoListUrlCtx = "://proxy/info_list/v3?qos=poor&domain=";
[[maybe_unused]] static constexpr std::string_view kControlUrlCtx = "://proxy/control/v3?qos=best&domain=";
[[maybe_unused]] static constexpr std::string_view kHandshakeUrlCtx = "://proxy/handshake/v3?qos=method&domain=";

[[maybe_unused]] static constexpr std::string_view kDataShmUrlCtx = "://proxy/proxy_data/v3?domain=";
[[maybe_unused]] static constexpr std::string_view kViewerDataShmUrlCtx = "://proxy/viewer_data/v3?domain=";

[[maybe_unused]] static constexpr uint32_t kHandshakeWaitMs = 800;
[[maybe_unused]] static constexpr uint32_t kHandshakeInvokeMs = 800;

[[maybe_unused]] static constexpr size_t kMaxStringSize = 256;
[[maybe_unused]] static constexpr size_t kMaxTokenSize = 1024;
[[maybe_unused]] static constexpr size_t kMaxUrlSize = 1024;
[[maybe_unused]] static constexpr size_t kMaxFilterSize = 4096;
[[maybe_unused]] static constexpr size_t kMaxTopicListSize = 4096;
[[maybe_unused]] static constexpr size_t kMaxProcessListSize = 256;
[[maybe_unused]] static constexpr size_t kMaxIpListSize = 256;

enum HandshakeResult : uint8_t {
  kHandshakeOk = 0,
  kHandshakeVersionMismatch = 1,
  kHandshakeInternalError = 2,
};

[[nodiscard]] inline std::string make_url(std::string_view scheme, std::string_view ctx, std::string_view domain) {
  std::string out;

  out.reserve(scheme.size() + ctx.size() + domain.size());

  out.append(scheme).append(ctx).append(domain);

  return out;
}

using bitsery_codec::bounded;

template <typename SerializerT>
inline void serialize_ip_list(SerializerT& s, std::vector<std::string>& ips) {
  bitsery_codec::serialize_str_list(s, ips, kMaxIpListSize, kMaxStringSize);
}

template <typename T>
inline bool encode_to_bytes(const T& src, Bytes& des) noexcept {
  return bitsery_codec::encode_to_bytes(src, des, "ProxyCommon");
}

template <typename T>
inline bool decode_from_bytes(const Bytes& src, T& des) noexcept {
  return bitsery_codec::decode_from_bytes(src, des, "ProxyCommon");
}

}  // namespace proxy

static_assert(sizeof(ProxyAPI::Mode) == 1, "wire format: ProxyAPI::Mode must remain 1 byte");
static_assert(sizeof(ProxyAPI::Status) == 1, "wire format: ProxyAPI::Status must remain 1 byte");
static_assert(sizeof(SchemaType) == 1, "wire format: SchemaType must remain 1 byte");
static_assert(sizeof(ImplType) == 1, "wire format: ImplType must remain 1 byte");
static_assert(sizeof(proxy::HandshakeResult) == 1, "wire format: HandshakeResult must remain 1 byte");

template <typename SerializerT>
inline void serialize(SerializerT& s, ProxyAPI::Process& msg) {
  s(msg.type, proxy::bounded(s, msg.host, proxy::kMaxStringSize), msg.pid,
    proxy::bounded(s, msg.name, proxy::kMaxStringSize));
  proxy::serialize_ip_list(s, msg.ip_list);
}

template <typename SerializerT>
inline void serialize(SerializerT& s, ProxyAPI::UrlMeta& msg) {
  s(proxy::bounded(s, msg.url, proxy::kMaxUrlSize), proxy::bounded(s, msg.ser, proxy::kMaxUrlSize), msg.schema,
    msg.type);
}

template <typename SerializerT>
inline void serialize(SerializerT& s, ProxyAPI::Info& msg) {
  s(msg.type, proxy::bounded(s, msg.url, proxy::kMaxUrlSize), proxy::bounded(s, msg.ser, proxy::kMaxUrlSize),
    msg.schema, msg.status, msg.freq, msg.rate, msg.loss, msg.latency,
    proxy::bounded(s, msg.process_list, proxy::kMaxProcessListSize));
}

template <typename SerializerT>
inline void serialize(SerializerT& s, ProxyAPI::Control& msg) {
  s(msg.mode, proxy::bounded(s, msg.url_meta_list, proxy::kMaxTopicListSize), msg.filter_by_process,
    proxy::bounded(s, msg.filter_str, proxy::kMaxFilterSize), msg.filter_type, msg.bridge);
}

namespace proxy {

struct ControlPacket final {
  uint32_t control_id{0};
  std::string token;
  ProxyAPI::Control body;

  template <typename SerializerT>
  void serialize(SerializerT& s) {
    s.ext(*this, bitsery::ext::Growable{}, [](SerializerT& sub, ControlPacket& obj) {
      sub(obj.control_id, bounded(sub, obj.token, kMaxTokenSize), obj.body);
    });
  }

  bool operator>>(Bytes& des) const noexcept { return encode_to_bytes(*this, des); }
  bool operator<<(const Bytes& src) noexcept { return decode_from_bytes(src, *this); }
};

struct InfoListPacket final {
  uint32_t control_id{0};
  std::string hostname;
  std::vector<ProxyAPI::Info> info_list;

  template <typename SerializerT>
  void serialize(SerializerT& s) {
    s.ext(*this, bitsery::ext::Growable{}, [](SerializerT& sub, InfoListPacket& obj) {
      sub(obj.control_id, bounded(sub, obj.hostname, kMaxStringSize), bounded(sub, obj.info_list, kMaxTopicListSize));
    });
  }

  bool operator>>(Bytes& des) const noexcept { return encode_to_bytes(*this, des); }
  bool operator<<(const Bytes& src) noexcept { return decode_from_bytes(src, *this); }
};

struct TimePacket final {
  uint32_t control_id{0};
  ProxyAPI::Mode mode{ProxyAPI::kOffline};
  uint64_t sys_time{0};
  uint64_t boot_time{0};
  bool reliable_mode{false};
  bool tcp_mode{false};
  bool direct_mode{false};
  std::string version;
  std::string hostname;
  std::string machine_id;
  double cpu_usage{0.0};
  double memory_usage{0.0};
  std::string token;
  std::vector<ProxyAPI::UrlMeta> direct_sub_list;
  std::vector<std::string> ip_list;

  template <typename SerializerT>
  void serialize(SerializerT& s) {
    s.ext(*this, bitsery::ext::Growable{}, [](SerializerT& sub, TimePacket& obj) {
      sub(obj.control_id, obj.mode, obj.sys_time, obj.boot_time, obj.reliable_mode, obj.tcp_mode, obj.direct_mode,
          bounded(sub, obj.version, kMaxStringSize), bounded(sub, obj.hostname, kMaxStringSize),
          bounded(sub, obj.machine_id, kMaxStringSize), obj.cpu_usage, obj.memory_usage,
          bounded(sub, obj.token, kMaxTokenSize), bounded(sub, obj.direct_sub_list, kMaxTopicListSize));
      serialize_ip_list(sub, obj.ip_list);
    });
  }

  bool operator>>(Bytes& des) const noexcept { return encode_to_bytes(*this, des); }
  bool operator<<(const Bytes& src) noexcept { return decode_from_bytes(src, *this); }
};

struct HandshakeReqPacket final {
  uint32_t control_id{0};
  std::string version;
  std::string hostname;
  std::string role;

  template <typename SerializerT>
  void serialize(SerializerT& s) {
    s.ext(*this, bitsery::ext::Growable{}, [](SerializerT& sub, HandshakeReqPacket& obj) {
      sub(obj.control_id, bounded(sub, obj.version, kMaxStringSize), bounded(sub, obj.hostname, kMaxStringSize),
          bounded(sub, obj.role, kMaxStringSize));
    });
  }

  bool operator>>(Bytes& des) const noexcept { return encode_to_bytes(*this, des); }
  bool operator<<(const Bytes& src) noexcept { return decode_from_bytes(src, *this); }
};

struct HandshakeRespPacket final {
  HandshakeResult result{kHandshakeOk};
  std::string token;
  std::string version;
  std::string hostname;
  std::string machine_id;

  template <typename SerializerT>
  void serialize(SerializerT& s) {
    s.ext(*this, bitsery::ext::Growable{}, [](SerializerT& sub, HandshakeRespPacket& obj) {
      sub(obj.result, bounded(sub, obj.token, kMaxTokenSize), bounded(sub, obj.version, kMaxStringSize),
          bounded(sub, obj.hostname, kMaxStringSize), bounded(sub, obj.machine_id, kMaxStringSize));
    });
  }

  bool operator>>(Bytes& des) const noexcept { return encode_to_bytes(*this, des); }
  bool operator<<(const Bytes& src) noexcept { return decode_from_bytes(src, *this); }
};

}  // namespace proxy

}  // namespace vlink
