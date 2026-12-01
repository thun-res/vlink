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
  someip::transport::UdpTransportConfig udp_cfg;
  udp_cfg.reuse_port = true;
  udp_cfg.multicast_interface = config_.unicast_address;
  transport_ = std::make_unique<someip::transport::UdpTransport>(
      someip::transport::Endpoint("0.0.0.0", config_.multicast_port), udp_cfg);
  transport_->set_listener(this);
}

SomeipSd::~SomeipSd() {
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
        }
      }

      all_empty = clients_.empty();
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

  bool is_multicast = endpoint.get_protocol() == someip::transport::TransportProtocol::MULTICAST_UDP;

  if (!is_multicast && endpoint.is_ipv4()) {
    const auto& addr = endpoint.get_address();
    const char* begin = addr.data();
    const char* end = begin + addr.size();
    uint32_t first_octet = 0;
    const auto parsed = std::from_chars(begin, end, first_octet, 10);

    if (parsed.ec == std::errc() && parsed.ptr != end && *parsed.ptr == '.') {
      is_multicast = first_octet >= 224U && first_octet <= 239U;
    }
  }

  if VLIKELY (message.get_service_id() == 0xFFFF && message.get_method_id() == 0x8100 &&
              !message.get_payload().empty()) {
    std::lock_guard lock(session_mtx_);
    auto& counter = is_multicast
                        ? multicast_session_
                        : unicast_sessions_[std::string(endpoint.get_address().data(), endpoint.get_address().size()) +
                                            ":" + std::to_string(endpoint.get_port())];
    const bool reboot = counter.reboot_flag();
    const uint16_t session_id = counter.next();

    someip::Message stamped = message;
    stamped.set_session_id(session_id);

    auto payload = stamped.get_payload();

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

someip::Result SomeipSd::acquire_transport() {
  std::lock_guard lock(transport_mtx_);

  if (active_ports_ == 0) {
    transport_->set_listener(this);
    const auto result = transport_->start();

    if VUNLIKELY (result != someip::Result::SUCCESS) {
      return result;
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

  if (active_ports_ == 0 && transport_) {
    return transport_->stop();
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

  {
    std::lock_guard lock(registry_mtx_);
    const auto iter = clients_.find(instance.service_id);

    if (iter != clients_.end()) {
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
    target->on_sd_service_available(instance);
  }
}

void SomeipSd::on_message_received(someip::MessagePtr message, const someip::transport::Endpoint& sender) {
  on_message_received(message, sender, someip::transport::Endpoint("", 0));
}

void SomeipSd::on_message_received(const someip::MessagePtr& message, const someip::transport::Endpoint& sender,
                                   const someip::transport::Endpoint& destination) {
  std::shared_ptr<Port> sp;
  std::shared_ptr<Port> cp;
  bool has_servers = false;

  {
    std::lock_guard lock(registry_mtx_);
    sp = server_port_;
    cp = client_port_;
    has_servers = !servers_.empty();
  }

  if (sp) {
    sp->dispatch_message(message, sender, destination);
  }

  if (cp) {
    cp->dispatch_message(message, sender, destination);
  }

  if (!has_servers || !message || message->get_service_id() != 0xFFFF || message->get_method_id() != 0x8100) {
    return;
  }

  someip::sd::SdMessage sd_msg;

  if (!sd_msg.deserialize(message->get_payload())) {
    return;
  }

  const auto& options = sd_msg.get_options();
  std::map<std::tuple<uint16_t, uint16_t, uint16_t, someip::transport::Endpoint>, uint32_t> final_ttls;

  for (const auto& entry_variant : sd_msg.get_entries()) {
    const auto* eg = std::get_if<someip::sd::EventGroupEntry>(&entry_variant);

    if (!eg || eg->get_type() != someip::sd::EntryType::SUBSCRIBE_EVENTGROUP) {
      continue;
    }

    const uint32_t ttl_seconds = eg->get_ttl();

    auto collect_run = [&](uint8_t start_idx, uint8_t count) {
      for (size_t i = 0; i < count; ++i) {
        const size_t opt_idx = static_cast<size_t>(start_idx) + i;

        if VUNLIKELY (opt_idx >= options.size()) {
          break;
        }

        const auto* ep_opt = std::get_if<someip::sd::IPv4EndpointOption>(&options[opt_idx]);

        if (ep_opt && ep_opt->get_port() != 0) {
          const auto proto = ep_opt->get_protocol() == 0x06 ? someip::transport::TransportProtocol::TCP
                                                            : someip::transport::TransportProtocol::UDP;
          someip::transport::Endpoint subscriber(ep_opt->get_ipv4_address_string(), ep_opt->get_port(), proto);
          final_ttls[{eg->get_service_id(), eg->get_instance_id(), eg->get_eventgroup_id(), std::move(subscriber)}] =
              ttl_seconds;
        }
      }
    };

    collect_run(eg->get_index1(), eg->get_num_opts1());
    collect_run(eg->get_index2(), eg->get_num_opts2());
  }

  for (const auto& [key, ttl_seconds] : final_ttls) {
    const auto& [service_id, instance_id, eventgroup_id, subscriber] = key;
    std::shared_ptr<SomeipServer> target;

    {
      std::lock_guard lock(registry_mtx_);
      const auto iter = servers_.find({service_id, instance_id});

      if VLIKELY (iter != servers_.end()) {
        target = iter->second.second.lock();
      }
    }

    if (target) {
      if (ttl_seconds == 0) {
        target->on_sd_unsubscription(eventgroup_id, subscriber);
      } else {
        target->on_sd_subscription_ttl(eventgroup_id, subscriber, ttl_seconds);
      }
    }
  }
}

void SomeipSd::on_connection_lost(const someip::transport::Endpoint&) {}

void SomeipSd::on_connection_established(const someip::transport::Endpoint&) {}

void SomeipSd::on_error(someip::Result) {}

}  // namespace vlink
