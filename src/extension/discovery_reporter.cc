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

#include "./extension/discovery_reporter.h"

#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "./base/cpu_profiler.h"
#include "./base/helpers.h"
#include "./base/logger.h"
#include "./base/utils.h"
#include "./extension/discovery_viewer.h"
#include "./impl/node_impl.h"
#include "./impl/types.h"
#include "./version.h"

#if __has_include(<unistd.h>)
#include <unistd.h>
#endif

#ifdef _WIN32
#include <Winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#define VLINK_DISCOVERY_MULTICAST 1
#define VLINK_DISCOVERY_OFFLINE 0

namespace vlink {

#ifdef _WIN32
using SocketHandle = SOCKET;
static constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
#else
using SocketHandle = int;
static constexpr SocketHandle kInvalidSocket = -1;
#endif

[[maybe_unused]] static constexpr int kReportFirstInterval = 200;
[[maybe_unused]] static constexpr int kReportInterval = 500;
[[maybe_unused]] static constexpr int kReportChangeDelay = 20;
[[maybe_unused]] static constexpr uint8_t kReportChangeCount = 2;
[[maybe_unused]] static constexpr size_t kMaxTaskSize = 10000U;
[[maybe_unused]] static constexpr uint32_t kMaxElapsedTime = 1000;
[[maybe_unused]] static constexpr int kInterfaceWarnInterval = 60000;
[[maybe_unused]] static constexpr int kSendTTL = 3;
[[maybe_unused]] static constexpr int kMaxMtuSize = 1450;

#if VLINK_DISCOVERY_MULTICAST
[[maybe_unused]] static constexpr const char* kBroadcastAddress = "239.255.0.100";
#else
[[maybe_unused]] static constexpr const char* kBroadcastAddress = "255.255.255.255";
#endif

template <typename T>
[[maybe_unused]] static std::string_view convert_type(const T& t) {
  switch (t) {
    case kServer:
      return "Ser";
    case kClient:
      return "Cli";
    case kPublisher:
      return "Pub";
    case kSubscriber:
      return "Sub";
    case kSetter:
      return "Set";
    case kGetter:
      return "Get";
    default:         // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return "Unk";  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }
}

static void send_message_list(SocketHandle sock, const sockaddr_in& address, const std::vector<std::string>& list) {
  if VUNLIKELY (sock == kInvalidSocket) {
    return;
  }

  for (const auto& message : list) {
    if VUNLIKELY (::sendto(sock, message.c_str(), message.length(), 0,
                           reinterpret_cast<const struct sockaddr*>(&address), sizeof(address)) < 0) {
      VLOG_W_EVERY_MS(kInterfaceWarnInterval, "DiscoveryReporter: Failed to send announcement.");
      Utils::yield_cpu();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      continue;            // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }
  }
}

static void close_socket(SocketHandle& sock) {
  if VLIKELY (sock != kInvalidSocket) {
#ifdef _WIN32
    ::closesocket(sock);
#else
    ::close(sock);
#endif

    sock = kInvalidSocket;
  }
}

static SocketHandle create_native_socket() {
  SocketHandle sock = ::socket(AF_INET, SOCK_DGRAM, 0);

  if VUNLIKELY (sock == kInvalidSocket) {
    VLOG_E("DiscoveryReporter: Failed to create native discovery socket.");
    return kInvalidSocket;
  }

  sockaddr_in source{};
  source.sin_family = AF_INET;
  source.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

#ifdef _WIN32
  const int ttl = 0;
  const int loop = 1;
#else
  const unsigned char ttl = 0;
  const unsigned char loop = 1;
#endif

  const bool configured =
      ::bind(sock, reinterpret_cast<const sockaddr*>(&source), sizeof(source)) == 0 &&
      ::setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&source.sin_addr),
                   sizeof(source.sin_addr)) == 0 &&
      ::setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl)) == 0 &&
      ::setsockopt(sock, IPPROTO_IP, IP_MULTICAST_LOOP, reinterpret_cast<const char*>(&loop), sizeof(loop)) == 0;

  if VUNLIKELY (!configured) {
    close_socket(sock);
    VLOG_E("DiscoveryReporter: Failed to configure loopback-only discovery; native announcements will not be sent.");
  }

  return sock;
}

[[maybe_unused]] static void send_multicast_list(SocketHandle sock, const sockaddr_in& address,
                                                 const std::vector<std::string>& ip_list,
                                                 const std::vector<std::string>& message_list) {
  if (message_list.empty()) {
    return;
  }

  for (const auto& ip : ip_list) {
    in_addr interface_addr;
    interface_addr.s_addr = inet_addr(ip.c_str());

    if VUNLIKELY (::setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&interface_addr),
                               sizeof(interface_addr)) < 0) {
      VLOG_W_EVERY_MS(kInterfaceWarnInterval, "DiscoveryReporter: Failed to set multicast interface [", ip, "].");
      continue;
    }

    send_message_list(sock, address, message_list);
  }
}

// DiscoveryNodeInfo
struct DiscoveryNodeInfo final {
  bool native{false};
  uint8_t remaining{kReportChangeCount};
};

// DiscoveryReporterSockets
struct DiscoveryReporterSockets final {
  SocketHandle sock{kInvalidSocket};
  SocketHandle native_sock{kInvalidSocket};
#ifdef _WIN32
  bool winsock_initialized{false};
#endif

  ~DiscoveryReporterSockets();
};

DiscoveryReporterSockets::~DiscoveryReporterSockets() {
  close_socket(native_sock);
  close_socket(sock);

#ifdef _WIN32
  if VLIKELY (winsock_initialized) {
    ::WSACleanup();
  }
#endif
}

// DiscoveryReporter::Impl
struct DiscoveryReporter::Impl final {
  std::unordered_map<NodeImpl*, DiscoveryNodeInfo> info_set;
  std::mutex mtx;
  std::vector<std::string> message_list;
  std::vector<std::string> native_message_list;
  Timer report_timer;
  Timer change_timer;
  std::string runtime_version;
  std::string local_message;
  bool is_profiler_enabled{false};
  bool message_dirty{false};
  int64_t seq{0};

  sockaddr_in address;
  std::vector<std::string> ip_list;
  DiscoveryReporterSockets sockets;
};

// DiscoveryReporter
DiscoveryReporter::DiscoveryReporter() : impl_(std::make_unique<Impl>()) {
  set_name("DiscoveryReporter");

  reload();

  impl_->runtime_version = Version{VLINK_VERSION_MAJOR, VLINK_VERSION_MINOR, VLINK_VERSION_PATCH}.to_string();

#ifdef _WIN32
  ::WSADATA wsa_data;

  if VUNLIKELY (::WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) {
    VLOG_F("DiscoveryReporter: Failed to initialize winsock.");
    return;
  }

  impl_->sockets.winsock_initialized = true;
#endif

  impl_->local_message =
      Helpers::escape_field(get_host_name()) + ":" + Utils::get_pid_str() + ":" + Helpers::escape_field(get_app_name());

  impl_->is_profiler_enabled = CpuProfiler::is_global_enabled();

  impl_->sockets.sock = ::socket(AF_INET, SOCK_DGRAM, 0);

  if VUNLIKELY (impl_->sockets.sock == kInvalidSocket) {
    VLOG_F("DiscoveryReporter: Failed to create socket.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return;                                                 // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  impl_->sockets.native_sock = create_native_socket();

#if VLINK_DISCOVERY_MULTICAST
#ifdef IP_MULTICAST_TTL
#ifdef _WIN32
  const auto multicast_ttl = static_cast<DWORD>(kSendTTL);
#else
  const auto multicast_ttl = static_cast<unsigned char>(kSendTTL);
#endif

  if VUNLIKELY (::setsockopt(impl_->sockets.sock, IPPROTO_IP, IP_MULTICAST_TTL,
                             reinterpret_cast<const char*>(&multicast_ttl), sizeof(multicast_ttl)) < 0) {
    VLOG_F("DiscoveryReporter: Failed to set multicast TTL option.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return;                                                            // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }
#endif
#else
#ifdef IP_TTL
  if VUNLIKELY (::setsockopt(impl_->sockets.sock, IPPROTO_IP, IP_TTL, reinterpret_cast<const char*>(&kSendTTL),
                             sizeof(kSendTTL)) < 0) {
    VLOG_F("DiscoveryReporter: Failed to set TTL option.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return;                                                  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }
#endif
#endif

#if !VLINK_DISCOVERY_MULTICAST
  int enable_broadcast = 1;

  if VUNLIKELY (::setsockopt(impl_->sockets.sock, SOL_SOCKET, SO_BROADCAST,
                             reinterpret_cast<const char*>(&enable_broadcast), sizeof(enable_broadcast)) < 0) {
    VLOG_F("DiscoveryReporter: Failed to enable broadcast.");
    return;
  }
#endif

  DiscoveryViewer::warn_listen_domain();

  std::memset(&impl_->address, 0, sizeof(impl_->address));

  impl_->address.sin_family = AF_INET;
  impl_->address.sin_addr.s_addr = inet_addr(kBroadcastAddress);
  impl_->address.sin_port = htons(DiscoveryViewer::get_listen_port());

  impl_->report_timer.set_interval(kReportFirstInterval);
  impl_->report_timer.set_loop_count(Timer::kInfinite);
  impl_->report_timer.attach(this);
  impl_->report_timer.start([this]() {
    send_report();

    impl_->report_timer.set_interval(kReportInterval);
  });

  impl_->change_timer.set_interval(kReportChangeDelay);
  impl_->change_timer.set_loop_count(Timer::kInfinite);
  impl_->change_timer.attach(this);
  impl_->change_timer.set_callback([this]() { send_report(true); });

  post_task([this]() { send_report(); });
}

DiscoveryReporter::~DiscoveryReporter() {
#ifdef _WIN32
  if (Utils::is_terminating()) {
    (void)impl_.release();
    return;
  }
#endif

  impl_->report_timer.stop();
  impl_->change_timer.stop();

  quit(true);

  wait_for_quit();

#if VLINK_DISCOVERY_OFFLINE
  send_offline();
#endif
}

void DiscoveryReporter::reload() {
  std::lock_guard lock(impl_->mtx);

  if (Utils::get_env("VLINK_DISCOVERY_NATIVE") == "1") {
    impl_->ip_list = {"127.0.0.1"};
  } else {
    impl_->ip_list = Helpers::split_any(Utils::get_env("VLINK_DISCOVERY_IP"));
  }

#if VLINK_DISCOVERY_MULTICAST
  if (impl_->ip_list.empty() && impl_->sockets.sock != kInvalidSocket) {
    in_addr interface_addr{};

    if VUNLIKELY (::setsockopt(impl_->sockets.sock, IPPROTO_IP, IP_MULTICAST_IF,
                               reinterpret_cast<const char*>(&interface_addr), sizeof(interface_addr)) < 0) {
      VLOG_W("DiscoveryReporter: Failed to reset multicast interface.");
    }
  }
#endif
}

void DiscoveryReporter::add(NodeImpl* node) {
  std::lock_guard lock(impl_->mtx);

  const bool native = node->get_property("discovery.native") == "1";

  if VLIKELY (impl_->info_set.emplace(node, DiscoveryNodeInfo{native}).second) {
    impl_->message_dirty = true;
    impl_->change_timer.start();
  }
}

void DiscoveryReporter::remove(NodeImpl* node) {
  std::lock_guard lock(impl_->mtx);

  if VLIKELY (impl_->info_set.erase(node) != 0) {
    impl_->message_dirty = true;
  }
}

size_t DiscoveryReporter::get_max_task_count() const { return kMaxTaskSize; }

uint32_t DiscoveryReporter::get_max_elapsed_time() const { return kMaxElapsedTime; }

void DiscoveryReporter::on_begin() { MessageLoop::on_begin(); }

void DiscoveryReporter::on_end() { MessageLoop::on_end(); }

void DiscoveryReporter::rebuild_message(bool changes_only) {
  impl_->message_list.clear();
  impl_->native_message_list.clear();

  const auto make_key = [](const NodeImpl* node, bool native) {
    const bool bridge = node->impl_type == kPublisher && node->get_property("proxy.bridge") == "1";
    return std::make_tuple(node->impl_type, Helpers::trim_string_view(node->url),
                           Helpers::trim_string_view(node->ser_type), node->schema_type, bridge, native);
  };

  std::map<std::tuple<ImplType, std::string_view, std::string_view, SchemaType, bool, bool>, double> profiler_value_map;

  bool pending = false;
  const auto mark_reported = [&pending](DiscoveryNodeInfo& info) {
    --info.remaining;
    pending = pending || info.remaining != 0;
  };

  for (auto& [node, info] : impl_->info_set) {
    if (changes_only && info.remaining == 0) {
      continue;
    }

    auto& value = profiler_value_map[make_key(node, info.native)];

    if (changes_only && !impl_->is_profiler_enabled) {
      mark_reported(info);
    } else if (impl_->is_profiler_enabled && node->profiler) {
      value += changes_only ? node->profiler->get() : node->profiler->restart();
    }
  }

  if (changes_only && impl_->is_profiler_enabled && !profiler_value_map.empty()) {
    for (auto& [node, info] : impl_->info_set) {
      if (info.remaining != 0) {
        mark_reported(info);
      } else if (node->profiler) {
        if (profiler_value_map.size() == 1 &&
            Helpers::trim_string_view(node->url) != std::get<1>(profiler_value_map.begin()->first)) {
          continue;
        }

        auto iter = profiler_value_map.find(make_key(node, info.native));

        if VUNLIKELY (iter != profiler_value_map.end()) {
          iter->second += node->profiler->get();
        }
      }
    }
  }

  if (changes_only && !pending) {
    impl_->change_timer.stop();
  }

  for (const auto& [key, value] : profiler_value_map) {
    const auto& [type, trim_url, trim_ser_type, schema_type, bridge, native] = key;

    if VUNLIKELY (trim_url.empty()) {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if VUNLIKELY (trim_url.size() > 300) {
      VLOG_W("DiscoveryReporter: Url is too long [", trim_url, "].");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      continue;                                                        // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if VUNLIKELY (trim_ser_type.size() > 300) {
      VLOG_W("DiscoveryReporter: Ser type is too long [", trim_ser_type, "].");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      continue;                                                                  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    const auto type_sv = convert_type(type);
    const std::string escaped_url = Helpers::escape_field(trim_url);
    const std::string escaped_ser_type = trim_ser_type.empty() ? "{}" : Helpers::escape_field(trim_ser_type);

    std::string message;
    message.reserve(type_sv.size() + escaped_url.size() + escaped_ser_type.size() + impl_->local_message.size() + 48U);
    message.append(type_sv).append(" ");
    message.append(escaped_url).append(" ");
    message.append(escaped_ser_type).append(" ");
    message.append(std::to_string(static_cast<uint32_t>(schema_type))).append(" ");
    message.append(impl_->local_message);

    if (impl_->is_profiler_enabled) {
      if (value == 0.0) {
        message.append(":0.0000");
      } else {
        message.append(":").append(Helpers::double_to_string(value, 4));
      }
    }

    if (bridge) {
      message.append(" bridge=1");
    }

    if (native) {
      message.append(" native=1");
    }

    message.append("\n");

    if VUNLIKELY (message.size() > kMaxMtuSize) {
      VLOG_W("DiscoveryReporter: Discovery message is too long [", trim_url, "].");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      continue;                                                                      // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    auto& list = native ? impl_->native_message_list : impl_->message_list;

    if (list.empty() || list.back().size() + message.size() > kMaxMtuSize) {
      list.emplace_back(std::move(message));
    } else {
      auto& pack = list.back();

      if (pack.capacity() < kMaxMtuSize) {
        pack.reserve(kMaxMtuSize);
      }

      pack.append(message);
    }
  }
}

void DiscoveryReporter::send_report(bool changes_only) {
  std::lock_guard lock(impl_->mtx);

  if (impl_->message_dirty || changes_only) {
    rebuild_message(changes_only);
    impl_->message_dirty = changes_only || impl_->is_profiler_enabled;
  }

  send_message_list(impl_->sockets.native_sock, impl_->address, impl_->native_message_list);

#if VLINK_DISCOVERY_MULTICAST
  if (impl_->ip_list.empty()) {
    send_message_list(impl_->sockets.sock, impl_->address, impl_->message_list);
  } else {
    send_multicast_list(impl_->sockets.sock, impl_->address, impl_->ip_list, impl_->message_list);
  }
#else
  send_message_list(impl_->sockets.sock, impl_->address, impl_->message_list);
#endif

  ++impl_->seq;
}

// LCOV_EXCL_START GCOVR_EXCL_START
void DiscoveryReporter::send_offline() {
  std::lock_guard lock(impl_->mtx);

  const std::vector<std::string> offline_list{"offline\n" + impl_->local_message};

  send_message_list(impl_->sockets.native_sock, impl_->address, offline_list);

#if VLINK_DISCOVERY_MULTICAST
  if (impl_->ip_list.empty()) {
    send_message_list(impl_->sockets.sock, impl_->address, offline_list);
  } else {
    send_multicast_list(impl_->sockets.sock, impl_->address, impl_->ip_list, offline_list);
  }
#else
  send_message_list(impl_->sockets.sock, impl_->address, offline_list);
#endif
}
// LCOV_EXCL_STOP GCOVR_EXCL_STOP

const std::string& DiscoveryReporter::get_host_name() {
  static std::string host_name = [] {
    std::string name = Utils::get_host_name();

    if (name.size() > 50) {
      name.resize(50);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    return name;
  }();

  return host_name;
}

const std::string& DiscoveryReporter::get_app_name() {
  static std::string app_name = [] {
    std::string name = Utils::get_app_name();

    if (name.size() > 50) {
      name.resize(50);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    return name;
  }();

  return app_name;
}

}  // namespace vlink
