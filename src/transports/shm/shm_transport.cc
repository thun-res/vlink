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

#include "./transports/shm_transport.h"

#include <memory>
#include <string>
#include <thread>

#include "./base/helpers.h"
#include "./base/logger.h"
#include "./impl/transport_plugin_interface.h"
#include "./impl/url.h"
#include "./shm_client_impl.h"
#include "./shm_getter_impl.h"
#include "./shm_publisher_impl.h"
#include "./shm_server_impl.h"
#include "./shm_setter_impl.h"
#include "./shm_subscriber_impl.h"

namespace vlink {

VLINK_DEFINE_GLOBAL_PROPERTY(ShmTransport)

static constexpr size_t kMaxStringSize = 80U;

// ShmTransport
bool ShmTransport::has_roudi_inited() { return ShmFactory::has_roudi_inited(); }

bool ShmTransport::has_runtime_inited() { return ShmFactory::has_runtime_inited(); }

bool ShmTransport::has_roudi_running() { return ShmFactory::has_roudi_running(); }

bool ShmTransport::auto_init_roudi(bool same_process_from_roudi, int memory_strategy) {
  return ShmFactory::auto_init_roudi(same_process_from_roudi, memory_strategy);
}

void ShmTransport::init_roudi(const std::string& config_path, int memory_strategy, bool monitoring_enable) {
  Bytes::init_memory_pool();

  ShmFactory::init_roudi(config_path, memory_strategy, monitoring_enable);
}

void ShmTransport::init_runtime(const std::string& name, bool same_process_from_roudi) {
  if VUNLIKELY (name.size() > kMaxStringSize) {
    VLOG_F("ShmTransport: Input string length is too long.");

    return;
  }

  Bytes::init_memory_pool();

  ShmFactory::init_runtime(name, same_process_from_roudi);
}

void ShmTransport::deinit_runtime() { ShmFactory::deinit_runtime(); }

void ShmTransport::global_init() {
  Bytes::init_memory_pool();

  ShmFactory::get();
}

bool ShmTransport::parse_protocol(struct Protocol* protocol) {
  if VUNLIKELY (get_impl_type() == kUnknownImplType) {
    VLOG_F("ShmTransport: Unknown node type, cannot parse protocol.");

    return false;
  }

  if VUNLIKELY (protocol->host.empty()) {
    return false;
  }

  address = protocol->host + (protocol->path.empty() ? "" : "/" + protocol->path);
  event = protocol->dictionary["event"];
  domain = Helpers::to_int(protocol->dictionary["domain"], 0);
  depth = Helpers::to_int(protocol->dictionary["depth"], 0);

  const auto& history_str = protocol->dictionary["history"];

  if (history_str.empty()) {
    if (get_impl_type() == kSetter || get_impl_type() == kGetter) {
      history = 1;
    } else {
      history = 0;
    }
  } else {
    history = Helpers::to_int(history_str, 0);
  }

  wait = Helpers::to_int(protocol->dictionary["wait"], 0);

  if (wait > 0 && (get_impl_type() == kClient || get_impl_type() == kServer || get_impl_type() == kSetter ||
                   get_impl_type() == kGetter)) {
    VLOG_W("ShmTransport: Wait mode must be Event(Pub/Sub).");

    return false;
  }

  return true;
}

std::unique_ptr<ServerImpl> ShmTransport::create_server() const { return std::make_unique<ShmServerImpl>(*this); }

std::unique_ptr<ClientImpl> ShmTransport::create_client() const { return std::make_unique<ShmClientImpl>(*this); }

std::unique_ptr<PublisherImpl> ShmTransport::create_publisher() const {
  return std::make_unique<ShmPublisherImpl>(*this);
}

std::unique_ptr<SubscriberImpl> ShmTransport::create_subscriber() const {
  return std::make_unique<ShmSubscriberImpl>(*this);
}

std::unique_ptr<SetterImpl> ShmTransport::create_setter() const { return std::make_unique<ShmSetterImpl>(*this); }

std::unique_ptr<GetterImpl> ShmTransport::create_getter() const { return std::make_unique<ShmGetterImpl>(*this); }

bool ShmTransport::is_valid() const {
  if VUNLIKELY (address.empty()) {
    return false;
  }

  if VUNLIKELY (address.size() > kMaxStringSize || event.size() > kMaxStringSize) {
    return false;
  }

  if VUNLIKELY (domain < 0 || depth < 0 || history < 0) {
    return false;
  }

  return true;
}

std::ostream& operator<<(std::ostream& ostream, const ShmTransport& transport) noexcept {
  std::ios_base::fmtflags f = ostream.flags();

  ostream << "ShmTransport:"
          << "[type]" << +transport.get_impl_type() << "[address]" << transport.address << "[event]" << transport.event
          << "[domain]" << transport.domain << "[depth]" << transport.depth << "[history]" << transport.history
          << "[wait]" << transport.wait;

  ostream.flags(f);

  return ostream;
}

// TransportPluginShm
class TransportPluginShm : public TransportPluginInterface {
 protected:
  TransportType get_transport_type() const override { return TransportType::kShm; }

  std::unique_ptr<Transport> create() const override { return std::make_unique<ShmTransport>(); }
};

#ifdef VLINK_LIBRARY
VLINK_PLUGIN_DECLARE(TransportPluginShm, 1, 0)
#endif

}  // namespace vlink
