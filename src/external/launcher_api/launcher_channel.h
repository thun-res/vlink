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
#include <vlink/base/macros.h>
#include <vlink/base/utils.h>
#include <vlink/client.h>
#include <vlink/publisher.h>
#include <vlink/server.h>
#include <vlink/subscriber.h>
//
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "./launcher_common.h"
#include "private/bitsery_bytes.h"

namespace vlink {

namespace launcher {

[[maybe_unused]] static constexpr std::string_view kSocketBufStr = "4194304";
[[maybe_unused]] static constexpr std::string_view kSocketMtuStr = "65500";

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
};

using bitsery_codec::bounded;

template <typename T>
inline bool encode_to_bytes(const T& src, Bytes& des, size_t initial_capacity = 0U) noexcept {
  return bitsery_codec::encode_to_bytes(src, des, "LauncherProtocol", initial_capacity);
}

template <typename T>
inline bool decode_from_bytes(const Bytes& src, T& des) noexcept {
  return bitsery_codec::decode_from_bytes(src, des, "LauncherProtocol");
}

struct NotifyReqPacket final {
  std::string runner_key;
  uint64_t generation{0};
  int32_t pid{0};
  NotifyKind kind{kNotifyAttach};
  std::string text;
  std::string unit_name;

  template <typename SerializerT>
  void serialize(SerializerT& s) {
    s.ext(*this, bitsery::ext::Growable{}, [](SerializerT& sub, NotifyReqPacket& obj) {
      sub(bounded(sub, obj.runner_key, kMaxNameSize), obj.generation, obj.pid, obj.kind,
          bounded(sub, obj.text, kMaxDetailSize), bounded(sub, obj.unit_name, kMaxNameSize));
    });
  }

  bool operator>>(Bytes& des) const noexcept { return encode_to_bytes(*this, des, 128U); }
  bool operator<<(const Bytes& src) noexcept { return decode_from_bytes(src, *this); }
};

struct NotifyRespPacket final {
  bool ok{false};
  uint32_t watchdog_ms{0};

  template <typename SerializerT>
  void serialize(SerializerT& s) {
    s.ext(*this, bitsery::ext::Growable{},
          [](SerializerT& sub, NotifyRespPacket& obj) { sub(obj.ok, obj.watchdog_ms); });
  }

  bool operator>>(Bytes& des) const noexcept { return encode_to_bytes(*this, des, 64U); }
  bool operator<<(const Bytes& src) noexcept { return decode_from_bytes(src, *this); }
};

inline std::string resolve_channel_scheme(std::string_view url, const TransportOpts& opts) {
  const std::string raw_scheme = extract_url_scheme(url);

  if (!raw_scheme.empty()) {
    return resolve_effective_scheme(raw_scheme);
  }

  if (!opts.scheme.empty()) {
    return resolve_effective_scheme(opts.scheme);
  }

  return std::string(default_transport_scheme());
}

template <typename NodeT>
inline void apply_channel_options(NodeT& node, std::string_view url, const TransportOpts& opts) {
  node.set_discovery_enabled(false);
  node.set_safety_quit(true);

  const std::string eff_scheme = resolve_channel_scheme(url, opts);
  const bool is_zenoh = (eff_scheme == "zenoh");
  const bool is_dds = (eff_scheme == "dds" || eff_scheme == "ddsc" || eff_scheme == "ddsr");

  if (is_zenoh) {
    if (!opts.allow_ip.empty()) {
      node.set_property("zenoh.ip", opts.allow_ip);
    } else if (opts.native_mode) {
      node.set_property("zenoh.ip", Utils::get_native_ip());
    }

    if (!opts.peer_ip.empty()) {
      node.set_property("zenoh.peer", opts.peer_ip);
    }

    return;
  }

  if (is_dds) {
    node.set_property("dds.buf", std::string(kSocketBufStr));
    node.set_property("dds.mtu", std::string(kSocketMtuStr));

    if (!opts.allow_ip.empty()) {
      node.set_property("dds.ip", opts.allow_ip);
    } else if (opts.native_mode) {
      node.set_property("dds.ip", Utils::get_native_ip());
    }

    if (!opts.peer_ip.empty()) {
      node.set_property("dds.peer", opts.peer_ip);
    }
  }
}

template <typename PlainT, typename SecureT>
class DualChannel final {
 public:
  DualChannel(const std::string& url, const TransportOpts& opts) {
    const std::string eff_scheme = resolve_channel_scheme(url, opts);
    const bool use_security = opts.security && (eff_scheme != "intra");
#ifdef VLINK_ENABLE_SECURITY
    if (use_security) {
      Security::Config sec_cfg;

      if (!opts.security_key.empty()) {
        sec_cfg.key = opts.security_key;
      }

      auto& node = node_.template emplace<SecureT>(url, sec_cfg, InitType::kWithoutInit);
      apply_channel_options(node, url, opts);
      return;
    }
#else
    if VUNLIKELY (use_security && (!opts.native_mode || !opts.security_key.empty())) {
      VLOG_E(
          "Launcher: Refusing cleartext fallback when remote mode or security_key is requested without "
          "VLINK_ENABLE_SECURITY.");
      return;
    }
#endif
    auto& node = node_.template emplace<PlainT>(url, InitType::kWithoutInit);
    apply_channel_options(node, url, opts);
  }

  ~DualChannel() = default;

  [[nodiscard]] bool valid() const noexcept { return !std::holds_alternative<std::monostate>(node_); }

  template <typename FnT>
  decltype(auto) visit(FnT&& fn) {
#ifdef VLINK_ENABLE_SECURITY
    auto* sec = std::get_if<SecureT>(&node_);

    if (sec != nullptr) {
      return fn(*sec);
    }
#endif
    return fn(std::get<PlainT>(node_));
  }

  template <typename FnT>
  decltype(auto) visit(FnT&& fn) const {
#ifdef VLINK_ENABLE_SECURITY
    const auto* sec = std::get_if<SecureT>(&node_);

    if (sec != nullptr) {
      return fn(*sec);
    }
#endif
    return fn(std::get<PlainT>(node_));
  }

  bool init() {
    return valid() && visit([](auto& n) { return n.init(); });
  }

  [[nodiscard]] bool has_inited() const {
    return valid() && visit([](const auto& n) { return n.has_inited(); });
  }

  [[nodiscard]] bool is_connected() const {
    return valid() && visit([](const auto& n) { return n.is_connected(); });
  }

  bool wait_for_connected(std::chrono::milliseconds timeout) {
    return valid() && visit([timeout](auto& n) { return n.wait_for_connected(timeout); });
  }

  template <typename ReqT, typename RespT>
  bool invoke(const ReqT& req, RespT& resp, std::chrono::milliseconds timeout) {
    return valid() && visit([&req, &resp, timeout](auto& n) { return n.invoke(req, resp, timeout); });
  }

  template <typename CbT>
  bool listen(CbT&& cb) {
    return valid() && visit([&cb](auto& n) { return n.listen(std::forward<CbT>(cb)); });
  }

  template <typename CbT>
  bool listen_for_reply(CbT&& cb) {
    return valid() && visit([&cb](auto& n) { return n.listen_for_reply(std::forward<CbT>(cb)); });
  }

  template <typename RespT>
  bool reply(uint64_t rpc_id, const RespT& resp) {
    return valid() && visit([rpc_id, &resp](auto& n) { return n.reply(rpc_id, resp); });
  }

  template <typename MsgT>
  bool publish(const MsgT& msg, bool cached = false) {
    return valid() && visit([&msg, cached](auto& n) { return n.publish(msg, cached); });
  }

 private:
#ifdef VLINK_ENABLE_SECURITY
  std::variant<std::monostate, PlainT, SecureT> node_;
#else
  std::variant<std::monostate, PlainT> node_;
#endif

  VLINK_DISALLOW_COPY_AND_ASSIGN(DualChannel)
};

template <typename ReqT, typename RespT>
using DualClient = DualChannel<Client<ReqT, RespT>, SecurityClient<ReqT, RespT>>;

template <typename ReqT, typename RespT>
using DualServer = DualChannel<Server<ReqT, RespT>, SecurityServer<ReqT, RespT>>;

template <typename MsgT>
using DualPublisher = DualChannel<Publisher<MsgT>, SecurityPublisher<MsgT>>;

template <typename MsgT>
using DualSubscriber = DualChannel<Subscriber<MsgT>, SecuritySubscriber<MsgT>>;

}  // namespace launcher

static_assert(sizeof(launcher::NotifyKind) == 1, "wire format: NotifyKind must remain 1 byte");

}  // namespace vlink
