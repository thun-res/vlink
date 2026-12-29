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

#include "./someip_sd.h"

#include <sd/sd_message.h>

#include <algorithm>
#include <charconv>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "./base/utils.h"
#include "./someip_factory.h"

namespace vlink {

// Port
SomeipSd::Port::Port(SomeipSd& sd) : sd_(sd) {}

SomeipSd::Port::~Port() { static_cast<void>(stop()); }

someip::Result SomeipSd::Port::send_message(const someip::Message& message,
                                            const someip::transport::Endpoint& endpoint) {
  return sd_.send_sd_message(message, endpoint);
}

someip::MessagePtr SomeipSd::Port::receive_message() { return nullptr; }

someip::Result SomeipSd::Port::connect(const someip::transport::Endpoint&) { return someip::Result::NOT_IMPLEMENTED; }

someip::Result SomeipSd::Port::disconnect() { return someip::Result::SUCCESS; }

bool SomeipSd::Port::is_connected() const { return running_.load(std::memory_order_acquire); }

someip::transport::Endpoint SomeipSd::Port::get_local_endpoint() const { return sd_.get_local_endpoint(); }

void SomeipSd::Port::set_listener(someip::transport::ITransportListener* listener) {
  std::lock_guard lock(state_mtx_);
  listener_ = listener;
}

someip::Result SomeipSd::Port::start() {
  if (running_.load(std::memory_order_acquire)) {
    return someip::Result::SUCCESS;
  }

  const auto result = sd_.acquire_transport();

  if VLIKELY (result == someip::Result::SUCCESS) {
    std::lock_guard lock(state_mtx_);
    running_.store(true, std::memory_order_release);
  }

  return result;
}

someip::Result SomeipSd::Port::stop() {
  if (!running_.exchange(false, std::memory_order_acq_rel)) {
    return someip::Result::SUCCESS;
  }

  drain();

  return sd_.release_transport();
}

bool SomeipSd::Port::is_running() const { return running_.load(std::memory_order_acquire); }

someip::transport::IMulticastTransport* SomeipSd::Port::multicast_transport() noexcept { return this; }

someip::Result SomeipSd::Port::join_multicast_group(const someip::platform::String<>& multicast_address) {
  return sd_.join_multicast_group(multicast_address);
}

someip::Result SomeipSd::Port::leave_multicast_group(const someip::platform::String<>& multicast_address) {
  return sd_.leave_multicast_group(multicast_address);
}

void SomeipSd::Port::drain() {
  std::unique_lock lock(state_mtx_);
  listener_ = nullptr;

  if (dispatch_thread_id_.load(std::memory_order_acquire) != Utils::get_native_thread_id()) {
    idle_cv_.wait(lock, [this] { return in_flight_ == 0; });
  }
}

void SomeipSd::Port::dispatch_message(const someip::MessagePtr& message, const someip::transport::Endpoint& sender,
                                      const someip::transport::Endpoint& destination) {
  someip::transport::ITransportListener* listener = nullptr;

  {
    std::lock_guard lock(state_mtx_);

    if VUNLIKELY (!running_.load(std::memory_order_acquire) || listener_ == nullptr) {
      return;
    }

    listener = listener_;
    ++in_flight_;
  }

  dispatch_thread_id_.store(Utils::get_native_thread_id(), std::memory_order_release);
  listener->on_message_received(message, sender, destination);
  dispatch_thread_id_.store(0, std::memory_order_release);

  {
    std::lock_guard lock(state_mtx_);

    if (--in_flight_ == 0) {
      idle_cv_.notify_all();
    }
  }
}

// SomeipSd
SomeipSd::SomeipSd(const someip::sd::SdConfig& config) : config_(config) {
  if (!config_.unicast_address.empty()) {
    const char* cur = config_.unicast_address.data();
    const char* const end = cur + config_.unicast_address.size();
    std::array<uint8_t, 4> octets{};
    bool valid = true;

    for (size_t i = 0; i < 4; ++i) {
      uint32_t value = 0;
      const auto parsed = std::from_chars(cur, end, value, 10);

      if (parsed.ec != std::errc() || value > 255U ||
          (i < 3 ? (parsed.ptr == end || *parsed.ptr != '.') : parsed.ptr != end)) {
        valid = false;
        break;
      }

      octets[i] = static_cast<uint8_t>(value);
      cur = parsed.ptr + (i < 3 ? 1 : 0);
    }

    const bool is_zero = octets[0] == 0 && octets[1] == 0 && octets[2] == 0 && octets[3] == 0;
    const bool is_broadcast = octets[0] == 255 && octets[1] == 255 && octets[2] == 255 && octets[3] == 255;
    const bool is_multicast = octets[0] >= 224 && octets[0] <= 239;

    if (valid && !is_zero && !is_broadcast && !is_multicast) {
      unicast_ipv4_ = octets;
      has_unicast_ipv4_ = true;
    }
  }

  someip::transport::UdpTransportConfig udp_cfg;
  udp_cfg.reuse_port = true;
  udp_cfg.multicast_interface = config_.unicast_address;
  transport_ = std::make_unique<someip::transport::UdpTransport>(
      someip::transport::Endpoint("0.0.0.0", config_.multicast_port), udp_cfg);
  transport_->set_listener(this);
}

SomeipSd::~SomeipSd() {
  unicast_port_.store(0, std::memory_order_release);

  if (unicast_transport_) {
    unicast_transport_->set_listener(nullptr);
  }

  if (transport_) {
    transport_->set_listener(nullptr);
  }

  std::shared_ptr<Port> dead_client_port;
  std::shared_ptr<Port> dead_server_port;

  {
    std::lock_guard lock(registry_mtx_);
    dead_client_port = std::move(client_port_);
    dead_server_port = std::move(server_port_);
  }

  if (dead_client_port) {
    dead_client_port->drain();
  }

  if (sd_client_) {
    sd_client_->shutdown();
    sd_client_.reset();
  }

  if (dead_client_port) {
    static_cast<void>(dead_client_port->stop());
    dead_client_port.reset();
  }

  if (dead_server_port) {
    dead_server_port->drain();
  }

  if (sd_server_) {
    sd_server_->shutdown();
    sd_server_.reset();
  }

  if (dead_server_port) {
    static_cast<void>(dead_server_port->stop());
    dead_server_port.reset();
  }

  if (unicast_transport_) {
    static_cast<void>(unicast_transport_->stop());
    unicast_transport_.reset();
  }

  if (transport_) {
    static_cast<void>(transport_->stop());
    transport_.reset();
  }
}

bool SomeipSd::register_server(uint16_t service_id, uint16_t instance_id, const someip::sd::ServiceInstance& instance,
                               const std::string& endpoint, const someip::sd::SdConfig& server_config,
                               const SomeipServer* raw_server, std::weak_ptr<SomeipServer> server) {
  std::unique_ptr<someip::sd::SdServer> failed_server;
  std::shared_ptr<Port> failed_port;
  bool ok = false;

  {
    std::lock_guard lock(sd_mtx_);
    bool created_server = false;

    if (!sd_server_) {
      auto new_port = std::make_shared<Port>(*this);
      auto new_server = std::make_unique<someip::sd::SdServer>(server_config, *new_port);
      const auto weak = weak_from_this();

      new_server->set_subscription_accepted_callback([weak](uint16_t service, uint16_t inst, uint16_t group,
                                                            const someip::transport::Endpoint& subscriber,
                                                            someip::sd::InitialDataDelivery initial_data) {
        const auto self = weak.lock();

        if (!self) {
          return;
        }

        std::shared_ptr<SomeipServer> target;

        {
          std::lock_guard lock(self->registry_mtx_);
          const auto iter = self->servers_.find({service, inst});

          if (iter != self->servers_.end()) {
            target = iter->second.second.lock();
          }
        }

        if (target) {
          target->on_sd_subscription(group, subscriber, initial_data);
        }
      });

      {
        std::lock_guard reg_lock(registry_mtx_);
        server_port_ = new_port;
      }

      if (!new_server->initialize()) {
        {
          std::lock_guard reg_lock(registry_mtx_);
          server_port_.reset();
        }

        failed_server = std::move(new_server);
        failed_port = std::move(new_port);
      } else {
        sd_server_ = std::move(new_server);
        created_server = true;
      }
    }

    if VLIKELY (sd_server_) {
      std::pair<const SomeipServer*, std::weak_ptr<SomeipServer>> previous_entry{nullptr, {}};
      bool had_previous = false;

      {
        std::lock_guard reg_lock(registry_mtx_);
        const auto iter = servers_.find({service_id, instance_id});

        if (iter != servers_.end() && !iter->second.second.expired()) {
          previous_entry = iter->second;
          had_previous = true;
        }

        servers_[{service_id, instance_id}] = {raw_server, std::move(server)};
      }

      if VLIKELY (sd_server_->offer_service(instance, endpoint)) {
        ok = true;
      } else {
        {
          std::lock_guard reg_lock(registry_mtx_);
          const auto iter = servers_.find({service_id, instance_id});

          if (iter != servers_.end() && iter->second.first == raw_server) {
            if (had_previous) {
              iter->second = std::move(previous_entry);
            } else {
              servers_.erase(iter);
            }
          }

          if (created_server && servers_.empty()) {
            failed_port = std::move(server_port_);
          }
        }

        if (failed_port) {
          failed_server = std::move(sd_server_);
        }
      }
    }
  }

  if VUNLIKELY (failed_port) {
    failed_port->drain();
  }

  if VUNLIKELY (failed_server) {
    failed_server->shutdown();
    failed_server.reset();
  }

  if VUNLIKELY (failed_port) {
    static_cast<void>(failed_port->stop());
  }

  return ok;
}

void SomeipSd::unregister_server(uint16_t service_id, uint16_t instance_id, const SomeipServer* raw_server) {
  std::unique_ptr<someip::sd::SdServer> dead_server;
  std::shared_ptr<Port> dead_port;

  {
    std::lock_guard lock(sd_mtx_);
    bool should_stop = false;
    bool empty = false;

    {
      std::lock_guard reg_lock(registry_mtx_);
      const auto iter = servers_.find({service_id, instance_id});

      if (iter != servers_.end() && (iter->second.first == raw_server || iter->second.second.expired())) {
        servers_.erase(iter);
        should_stop = true;
      }

      empty = servers_.empty();
    }

    if (sd_server_ && should_stop) {
      static_cast<void>(sd_server_->stop_offer_service(service_id, instance_id));

      if (empty) {
        dead_server = std::move(sd_server_);

        std::lock_guard reg_lock(registry_mtx_);
        dead_port = std::move(server_port_);
      }
    }
  }

  if (dead_port) {
    dead_port->drain();
  }

  if (dead_server) {
    dead_server->shutdown();
    dead_server.reset();
  }

  if (dead_port) {
    static_cast<void>(dead_port->stop());
  }
}

bool SomeipSd::register_client(uint16_t service_id, const SomeipClient* raw_client,
                               std::weak_ptr<SomeipClient> client) {
  std::unique_ptr<someip::sd::SdClient> failed_client;
  std::shared_ptr<Port> failed_port;

  {
    std::lock_guard lock(sd_mtx_);

    if (!sd_client_) {
      auto new_port = std::make_shared<Port>(*this);
      auto new_client = std::make_unique<someip::sd::SdClient>(config_, *new_port);

      {
        std::lock_guard reg_lock(registry_mtx_);
        client_port_ = new_port;
      }

      if VUNLIKELY (!new_client->initialize()) {
        {
          std::lock_guard reg_lock(registry_mtx_);
          client_port_.reset();
        }

        failed_client = std::move(new_client);
        failed_port = std::move(new_port);
      } else {
        sd_client_ = std::move(new_client);
      }
    }

    if VLIKELY (sd_client_) {
      bool first_for_service = false;

      {
        std::lock_guard reg_lock(registry_mtx_);
        auto& list = clients_[service_id];
        first_for_service = list.empty();
        list.emplace_back(raw_client, std::move(client));
      }

      const auto weak = weak_from_this();

      if (first_for_service) {
        sd_client_->subscribe_service(
            service_id,
            [weak](const someip::sd::ServiceInstance& instance) {
              const auto self = weak.lock();

              if (self) {
                self->dispatch_service_available(instance);
              }
            },
            [weak](const someip::sd::ServiceInstance& instance) {
              const auto self = weak.lock();

              if (!self) {
                return;
              }

              std::vector<std::shared_ptr<SomeipClient>> targets;

              {
                std::lock_guard lock(self->registry_mtx_);
                self->service_sd_peers_.erase({instance.service_id, instance.instance_id});
                const auto iter = self->clients_.find(instance.service_id);

                if (iter != self->clients_.end()) {
                  targets.reserve(iter->second.size());

                  for (const auto& entry : iter->second) {
                    auto locked = entry.second.lock();

                    if (locked) {
                      targets.emplace_back(std::move(locked));
                    }
                  }
                }
              }

              for (const auto& target : targets) {
                target->on_sd_service_unavailable(instance.service_id, instance.instance_id);
              }
            });
      }

      sd_client_->find_service(service_id, [weak](const someip::platform::Vector<someip::sd::ServiceInstance>& list) {
        const auto self = weak.lock();

        if (!self) {
          return;
        }

        for (const auto& instance : list) {
          self->dispatch_service_available(instance);
        }
      });

      return true;
    }
  }

  if VUNLIKELY (failed_port) {
    failed_port->drain();
  }

  if VUNLIKELY (failed_client) {
    failed_client->shutdown();
    failed_client.reset();
  }

  if VUNLIKELY (failed_port) {
    static_cast<void>(failed_port->stop());
  }

  return false;
}

void SomeipSd::unregister_client(uint16_t service_id, const SomeipClient* raw_client) {
  std::unique_ptr<someip::sd::SdClient> dead_client;
  std::shared_ptr<Port> dead_port;

  {
    std::lock_guard lock(sd_mtx_);
    bool service_empty = false;
    bool all_empty = false;

    {
      std::lock_guard reg_lock(registry_mtx_);
      auto iter = clients_.find(service_id);

      if (iter != clients_.end()) {
        auto& list = iter->second;
        list.erase(std::remove_if(
                       list.begin(), list.end(),
                       [raw_client](const auto& entry) { return entry.first == raw_client || entry.second.expired(); }),
                   list.end());

        if (list.empty()) {
          clients_.erase(iter);
          service_empty = true;

          for (auto peer_it = service_sd_peers_.lower_bound({service_id, 0});
               peer_it != service_sd_peers_.end() && peer_it->first.first == service_id;) {
            peer_it = service_sd_peers_.erase(peer_it);
          }
        }
      }

      all_empty = clients_.empty();

      if (all_empty) {
        service_sd_peers_.clear();
      }
    }

    if (sd_client_) {
      if (service_empty) {
        sd_client_->unsubscribe_service(service_id);
      }

      if (all_empty) {
        dead_client = std::move(sd_client_);

        std::lock_guard reg_lock(registry_mtx_);
        dead_port = std::move(client_port_);
      }
    }
  }

  if (dead_port) {
    dead_port->drain();
  }

  if (dead_client) {
    dead_client->shutdown();
    dead_client.reset();
  }

  if (dead_port) {
    static_cast<void>(dead_port->stop());
  }
}

someip::Result SomeipSd::send_sd_message(const someip::Message& message, const someip::transport::Endpoint& endpoint) {
  if VUNLIKELY (!transport_) {
    return someip::Result::NOT_CONNECTED;
  }

  const bool is_multicast =
      endpoint.get_protocol() == someip::transport::TransportProtocol::MULTICAST_UDP || endpoint.is_multicast();

  if VLIKELY (message.get_service_id() == 0xFFFF && message.get_method_id() == 0x8100 &&
              !message.get_payload().empty()) {
    std::lock_guard lock(session_mtx_);
    auto& counter = is_multicast
                        ? multicast_session_
                        : unicast_sessions_[std::string(endpoint.get_address().data(), endpoint.get_address().size()) +
                                            ":" + std::to_string(endpoint.get_port())];
    const bool reboot = counter.reboot_flag();
    const uint16_t session_id = counter.next();

    someip::Message stamped(message.get_message_id(), {message.get_client_id(), session_id}, message.get_message_type(),
                            message.get_return_code());
    stamped.set_protocol_version(message.get_protocol_version());
    stamped.set_interface_version(message.get_interface_version());

    const auto& src_payload = message.get_payload();
    const uint16_t unicast_port = unicast_port_.load(std::memory_order_acquire);
    constexpr size_t kSdOptSize = 12U;
    size_t entries_len = 0;
    size_t options_len_offset = 0;
    size_t options_data_offset = 0;
    uint32_t options_len = 0;
    bool inject_sd_opt = false;

    if VLIKELY (has_unicast_ipv4_ && unicast_port != 0 && src_payload.size() >= 12U &&
                src_payload.size() + kSdOptSize + someip::Message::get_header_size() <=
                    someip::tp::DEFAULT_SINGLE_DATAGRAM_SIZE) {
      const uint32_t raw_entries_len =
          (static_cast<uint32_t>(src_payload[4]) << 24U) | (static_cast<uint32_t>(src_payload[5]) << 16U) |
          (static_cast<uint32_t>(src_payload[6]) << 8U) | static_cast<uint32_t>(src_payload[7]);

      if VLIKELY ((raw_entries_len % 16U) == 0 && static_cast<size_t>(raw_entries_len) <= src_payload.size() - 12U) {
        entries_len = static_cast<size_t>(raw_entries_len);
        options_len_offset = 8U + entries_len;
        options_len = (static_cast<uint32_t>(src_payload[options_len_offset]) << 24U) |
                      (static_cast<uint32_t>(src_payload[options_len_offset + 1]) << 16U) |
                      (static_cast<uint32_t>(src_payload[options_len_offset + 2]) << 8U) |
                      static_cast<uint32_t>(src_payload[options_len_offset + 3]);
        options_data_offset = options_len_offset + 4U;
        const bool already_has_sd_opt = options_len >= 3U && src_payload.size() - options_data_offset >= 3U &&
                                        src_payload[options_data_offset + 2] == 0x24U;

        if (!already_has_sd_opt && static_cast<size_t>(options_len) <= src_payload.size() - options_data_offset) {
          bool can_shift = true;

          for (size_t pos = 8U; pos < options_len_offset; pos += 16U) {
            const auto num_opts1 = static_cast<uint8_t>(src_payload[pos + 3] >> 4U);
            const auto num_opts2 = static_cast<uint8_t>(src_payload[pos + 3] & 0x0FU);

            if VUNLIKELY ((num_opts1 != 0 && src_payload[pos + 1] == 0xFFU) ||
                          (num_opts2 != 0 && src_payload[pos + 2] == 0xFFU)) {
              can_shift = false;
              break;
            }
          }

          inject_sd_opt = can_shift;
        }
      }
    }

    someip::platform::ByteBuffer payload;

    if VLIKELY (inject_sd_opt) {
      payload.reserve(src_payload.size() + kSdOptSize);
      payload.insert(payload.end(), src_payload.begin(),
                     src_payload.begin() + static_cast<std::ptrdiff_t>(options_data_offset));

      const std::array<uint8_t, kSdOptSize> sd_opt = {
          0x00,
          0x09,
          0x24,
          0x00,
          unicast_ipv4_[0],
          unicast_ipv4_[1],
          unicast_ipv4_[2],
          unicast_ipv4_[3],
          0x00,
          0x11,
          static_cast<uint8_t>((unicast_port >> 8U) & 0xFFU),
          static_cast<uint8_t>(unicast_port & 0xFFU),
      };
      payload.insert(payload.end(), sd_opt.begin(), sd_opt.end());
      payload.insert(payload.end(), src_payload.begin() + static_cast<std::ptrdiff_t>(options_data_offset),
                     src_payload.end());

      if VLIKELY (payload.size() == src_payload.size() + kSdOptSize) {
        for (size_t pos = 8U; pos < options_len_offset; pos += 16U) {
          const auto num_opts1 = static_cast<uint8_t>(payload[pos + 3] >> 4U);
          const auto num_opts2 = static_cast<uint8_t>(payload[pos + 3] & 0x0FU);

          if (num_opts1 != 0) {
            ++payload[pos + 1];
          }

          if (num_opts2 != 0) {
            ++payload[pos + 2];
          }
        }

        const uint32_t new_options_len = options_len + static_cast<uint32_t>(kSdOptSize);
        payload[options_len_offset] = static_cast<uint8_t>((new_options_len >> 24U) & 0xFFU);
        payload[options_len_offset + 1] = static_cast<uint8_t>((new_options_len >> 16U) & 0xFFU);
        payload[options_len_offset + 2] = static_cast<uint8_t>((new_options_len >> 8U) & 0xFFU);
        payload[options_len_offset + 3] = static_cast<uint8_t>(new_options_len & 0xFFU);
      } else {
        payload = src_payload;
      }
    } else {
      payload = src_payload;
    }

    if (reboot) {
      payload[0] = static_cast<uint8_t>(payload[0] | 0x80U);
    } else {
      payload[0] = static_cast<uint8_t>(payload[0] & ~0x80U);
    }

    stamped.set_payload(std::move(payload));
    return transport_->send_message(stamped, endpoint);
  }

  return transport_->send_message(message, endpoint);
}

someip::transport::Endpoint SomeipSd::get_local_endpoint() const {
  if VUNLIKELY (!transport_) {
    return someip::transport::Endpoint();
  }

  return transport_->get_local_endpoint();
}

bool SomeipSd::is_dispatch_thread() const {
  return dispatch_thread_id_.load(std::memory_order_acquire) == Utils::get_native_thread_id();
}

someip::Result SomeipSd::acquire_transport() {
  std::lock_guard lock(transport_mtx_);

  if (active_ports_ == 0) {
    transport_->set_listener(this);
    auto result = transport_->start();

    if VUNLIKELY (result != someip::Result::SUCCESS) {
      return result;
    }

    if (has_unicast_ipv4_) {
      someip::transport::UdpTransportConfig unicast_cfg;
      unicast_cfg.reuse_address = false;
      unicast_cfg.reuse_port = false;
      auto new_unicast =
          std::make_unique<someip::transport::UdpTransport>(someip::transport::Endpoint("0.0.0.0", 0), unicast_cfg);
      new_unicast->set_listener(this);
      result = new_unicast->start();

      if VUNLIKELY (result != someip::Result::SUCCESS) {
        unicast_port_.store(0, std::memory_order_release);
        static_cast<void>(transport_->stop());
        return result;
      }

      unicast_port_.store(new_unicast->get_local_endpoint().get_port(), std::memory_order_release);
      unicast_transport_ = std::move(new_unicast);
    }
  }

  ++active_ports_;
  return someip::Result::SUCCESS;
}

someip::Result SomeipSd::release_transport() {
  std::lock_guard lock(transport_mtx_);

  if VUNLIKELY (active_ports_ == 0) {
    return someip::Result::SUCCESS;
  }

  --active_ports_;

  if (active_ports_ == 0) {
    unicast_port_.store(0, std::memory_order_release);
    someip::Result result = someip::Result::SUCCESS;

    if (unicast_transport_) {
      unicast_transport_->set_listener(nullptr);
      result = unicast_transport_->stop();
      unicast_transport_.reset();
    }

    if (transport_) {
      const auto transport_result = transport_->stop();

      if (result == someip::Result::SUCCESS) {
        result = transport_result;
      }
    }

    return result;
  }

  return someip::Result::SUCCESS;
}

someip::Result SomeipSd::join_multicast_group(const someip::platform::String<>& multicast_address) {
  std::lock_guard lock(transport_mtx_);
  const std::string key(multicast_address.data(), multicast_address.size());
  const auto iter = multicast_refs_.find(key);

  if (iter != multicast_refs_.end()) {
    ++iter->second;
    return someip::Result::SUCCESS;
  }

  const auto result = transport_->join_multicast_group(multicast_address);

  if (result != someip::Result::SUCCESS) {
    return result;
  }

  multicast_refs_.emplace(key, 1);
  return someip::Result::SUCCESS;
}

someip::Result SomeipSd::leave_multicast_group(const someip::platform::String<>& multicast_address) {
  std::lock_guard lock(transport_mtx_);
  const std::string key(multicast_address.data(), multicast_address.size());
  const auto iter = multicast_refs_.find(key);

  if VUNLIKELY (iter == multicast_refs_.end()) {
    return someip::Result::SUCCESS;
  }

  if (--iter->second > 0) {
    return someip::Result::SUCCESS;
  }

  multicast_refs_.erase(iter);
  return transport_->leave_multicast_group(multicast_address);
}

void SomeipSd::dispatch_service_available(const someip::sd::ServiceInstance& instance) {
  std::vector<std::shared_ptr<SomeipClient>> targets;
  const bool has_active_peer = is_dispatch_thread() && active_sd_peer_.is_ipv4() && active_sd_peer_.get_port() != 0;
  someip::transport::Endpoint sd_peer = has_active_peer
                                            ? active_sd_peer_
                                            : someip::transport::Endpoint(instance.ip_address, config_.multicast_port,
                                                                          someip::transport::TransportProtocol::UDP);

  {
    std::lock_guard lock(registry_mtx_);
    const auto iter = clients_.find(instance.service_id);

    if (iter != clients_.end()) {
      if VLIKELY (has_active_peer) {
        service_sd_peers_[{instance.service_id, instance.instance_id}] = sd_peer;
      } else {
        const auto peer_iter = service_sd_peers_.find({instance.service_id, instance.instance_id});

        if VLIKELY (peer_iter != service_sd_peers_.end()) {
          sd_peer = peer_iter->second;
        }
      }

      targets.reserve(iter->second.size());

      for (const auto& entry : iter->second) {
        auto locked = entry.second.lock();

        if (locked) {
          targets.emplace_back(std::move(locked));
        }
      }
    }
  }

  for (const auto& target : targets) {
    target->on_sd_service_available(instance, sd_peer);
  }
}

void SomeipSd::on_message_received(someip::MessagePtr message, const someip::transport::Endpoint& sender) {
  on_message_received(message, sender, someip::transport::Endpoint("", 0));
}

void SomeipSd::on_message_received(const someip::MessagePtr& message, const someip::transport::Endpoint& sender,
                                   const someip::transport::Endpoint& destination) {
  std::lock_guard dispatch_lock(dispatch_mtx_);
  dispatch_thread_id_.store(Utils::get_native_thread_id(), std::memory_order_release);

  struct DispatchScope final {
    std::atomic<uint64_t>& thread_id;
    someip::transport::Endpoint& peer;

    ~DispatchScope() {
      peer = someip::transport::Endpoint();
      thread_id.store(0, std::memory_order_release);
    }
  };

  DispatchScope dispatch_scope{dispatch_thread_id_, active_sd_peer_};

  std::shared_ptr<Port> sp;
  std::shared_ptr<Port> cp;
  bool has_servers = false;

  {
    std::lock_guard lock(registry_mtx_);
    sp = server_port_;
    cp = client_port_;
    has_servers = !servers_.empty();
  }

  someip::sd::SdMessage sd_msg;
  bool parsed_sd = false;

  if VLIKELY ((has_servers || cp) && message && message->get_service_id() == 0xFFFF &&
              message->get_method_id() == 0x8100) {
    parsed_sd = sd_msg.deserialize(message->get_payload());
  }

  if (cp) {
    someip::platform::String<> sd_addr;
    uint16_t sd_port = 0;

    if (parsed_sd && sd_msg.ipv4_sd_endpoint(sd_addr, sd_port)) {
      active_sd_peer_ = someip::transport::Endpoint(sd_addr, sd_port, someip::transport::TransportProtocol::UDP);
    } else if VLIKELY (sender.is_ipv4() && sender.get_port() != 0) {
      active_sd_peer_ = someip::transport::Endpoint(sender.get_address(), sender.get_port(),
                                                    someip::transport::TransportProtocol::UDP);
    }
  }

  if (sp) {
    sp->dispatch_message(message, sender, destination);
  }

  if (cp) {
    cp->dispatch_message(message, sender, destination);
  }

  if (!has_servers || !parsed_sd || destination.get_protocol() == someip::transport::TransportProtocol::MULTICAST_UDP ||
      destination.is_multicast()) {
    return;
  }

  const auto& options = sd_msg.get_options();
  std::map<std::tuple<uint16_t, uint16_t, uint16_t, someip::transport::Endpoint>,
           std::pair<std::shared_ptr<SomeipServer>, uint32_t>>
      final_ttls;

  for (const auto& entry_variant : sd_msg.get_entries()) {
    const auto* eg = std::get_if<someip::sd::EventGroupEntry>(&entry_variant);

    if (!eg || eg->get_type() != someip::sd::EntryType::SUBSCRIBE_EVENTGROUP ||
        sd_msg.entry_references_ipv4_sd_endpoint(*eg)) {
      continue;
    }

    std::shared_ptr<SomeipServer> target;

    {
      std::lock_guard lock(registry_mtx_);
      const auto iter = servers_.find({eg->get_service_id(), eg->get_instance_id()});

      if VLIKELY (iter != servers_.end()) {
        target = iter->second.second.lock();
      }
    }

    if VUNLIKELY (!target || eg->get_major_version() != target->interface_version()) {
      continue;
    }

    const uint32_t ttl_seconds = eg->get_ttl();
    bool have_udp = false;
    bool have_tcp = false;
    bool has_conflict = false;
    std::optional<someip::transport::Endpoint> udp_ep;
    std::optional<someip::transport::Endpoint> tcp_ep;

    auto collect_run = [&options, &have_udp, &has_conflict, &udp_ep, &have_tcp, &tcp_ep](uint8_t start_idx,
                                                                                         uint8_t count) {
      for (size_t i = 0; i < count; ++i) {
        const size_t opt_idx = static_cast<size_t>(start_idx) + i;

        if VUNLIKELY (opt_idx >= options.size()) {
          break;
        }

        const auto* ep_opt = std::get_if<someip::sd::IPv4EndpointOption>(&options[opt_idx]);

        if (!ep_opt) {
          continue;
        }

        const uint8_t proto_byte = ep_opt->get_protocol();

        if (proto_byte == 0x11) {
          if VUNLIKELY (have_udp) {
            has_conflict = true;
            return;
          }

          have_udp = true;

          if (ep_opt->get_port() != 0) {
            udp_ep.emplace(ep_opt->get_ipv4_address_string(), ep_opt->get_port(),
                           someip::transport::TransportProtocol::UDP);
          }
        } else if (proto_byte == 0x06) {
          if VUNLIKELY (have_tcp) {
            has_conflict = true;
            return;
          }

          have_tcp = true;

          if (ep_opt->get_port() != 0) {
            tcp_ep.emplace(ep_opt->get_ipv4_address_string(), ep_opt->get_port(),
                           someip::transport::TransportProtocol::TCP);
          }
        } else {
          has_conflict = true;
          return;
        }
      }
    };

    collect_run(eg->get_index1(), eg->get_num_opts1());

    if (!has_conflict) {
      collect_run(eg->get_index2(), eg->get_num_opts2());
    }

    if VUNLIKELY (has_conflict) {
      continue;
    }

    if (udp_ep.has_value()) {
      final_ttls[{eg->get_service_id(), eg->get_instance_id(), eg->get_eventgroup_id(), std::move(*udp_ep)}] = {
          target, ttl_seconds};
    }

    if (tcp_ep.has_value()) {
      final_ttls[{eg->get_service_id(), eg->get_instance_id(), eg->get_eventgroup_id(), std::move(*tcp_ep)}] = {
          target, ttl_seconds};
    }
  }

  for (const auto& [key, entry_state] : final_ttls) {
    const auto& [service_id, instance_id, eventgroup_id, subscriber] = key;
    const auto& [target, ttl_seconds] = entry_state;

    if (ttl_seconds == 0) {
      target->on_sd_unsubscription(eventgroup_id, subscriber);
    } else {
      target->on_sd_subscription_ttl(eventgroup_id, subscriber, ttl_seconds);
    }
  }
}

void SomeipSd::on_connection_lost(const someip::transport::Endpoint&) {}

void SomeipSd::on_connection_established(const someip::transport::Endpoint&) {}

void SomeipSd::on_error(someip::Result) {}

}  // namespace vlink
