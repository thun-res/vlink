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

#include "./shm_factory.h"

#include <algorithm>
#include <charconv>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

#ifdef __QNX__
#include <filesystem>
#define SHM_QNX_LOCK_DIR "/var/lock"
#endif

#include "./base/functional.h"
#include "./base/utils.h"
#include "./impl/server_impl.h"

#define SHM_USE_RUNTIME_IMPL 1

#include <iceoryx_posh/internal/roudi/roudi.hpp>
#include <iceoryx_posh/internal/runtime/ipc_runtime_interface.hpp>
#include <iceoryx_posh/internal/runtime/posh_runtime_impl.hpp>

#ifdef _WIN32
#include <Windows.h>
#undef min
#undef max
#undef GetMessage
#endif

namespace vlink {

static constexpr uint32_t kMaxShmPayloadSize = std::numeric_limits<uint32_t>::max() - ShmFactory::get_loaned_offset();

// ShmGlobal
struct ShmGlobal final {
  std::atomic_bool has_roudi_inited{false};
  std::atomic_bool has_runtime_inited{false};
  std::atomic_bool has_factory_inited{false};
  std::mutex runtime_init_mtx;
  bool runtime_same_process{false};
  class ShmRuntime* runtime_instance{nullptr};
  std::unique_ptr<shm::runtime::PoshRuntime> shm_runtime;
  shm::RuntimeName_t shm_runtime_name;
#ifdef VLINK_SUPPORT_SHM_ROUDI
  shm::cxx::optional<shm::roudi::IceOryxRouDiComponents> roudi_components;
  shm::cxx::optional<shm::roudi::RouDi> roudi;
#endif

  static ShmGlobal& get() {
#ifdef _WIN32
    static ShmGlobal* instance = new ShmGlobal();
    return *instance;
#else
    static ShmGlobal instance;
    return instance;
#endif
  }

 private:
  ShmGlobal() = default;
};

#if SHM_USE_RUNTIME_IMPL
// ShmRuntime
class ShmRuntime final : public shm::runtime::PoshRuntimeImpl {
 public:
  explicit ShmRuntime(const shm::RuntimeName_t& name, bool same_process_from_roudi = false)
#if ICEORYX_VERSION_MAJOR == 2 && ICEORYX_VERSION_MINOR == 0
      : shm::runtime::PoshRuntimeImpl(shm::cxx::make_optional<const shm::RuntimeName_t*>(&name),
                                      same_process_from_roudi
                                          ? shm::runtime::RuntimeLocation::SAME_PROCESS_LIKE_ROUDI
                                          : shm::runtime::RuntimeLocation::SEPARATE_PROCESS_FROM_ROUDI)
#else
      : shm::runtime::PoshRuntimeImpl(shm::cxx::make_optional<const shm::RuntimeName_t*>(&name), shm::DEFAULT_DOMAIN_ID,
                                      same_process_from_roudi
                                          ? shm::runtime::RuntimeLocation::SAME_PROCESS_LIKE_ROUDI
                                          : shm::runtime::RuntimeLocation::SEPARATE_PROCESS_FROM_ROUDI)
#endif
  {
    ShmGlobal::get().runtime_instance = this;

    setRuntimeFactory(get_runtime_factory);
  }

  ~ShmRuntime() override { ShmGlobal::get().runtime_instance = nullptr; }

  static PoshRuntime& get_runtime_factory(shm::cxx::optional<const shm::RuntimeName_t*>) {
    return *ShmGlobal::get().runtime_instance;
  }
};
#endif

// ShmFactory
ShmFactory::ShmFactory() {
  static auto& global_instance = ShmGlobal::get();

  Bytes::init_memory_pool();

  if VUNLIKELY (ShmTransport::get_thread_count() != 1) {
    VLOG_W("ShmFactory: Shm does not support setting thread count.");
  }

  message_loop_.set_name("SHM-FACTORY");

  detect_timer_.attach(&message_loop_);
  detect_timer_.set_interval(10);
  detect_timer_.set_loop_count(Timer::kInfinite);
  detect_timer_.set_callback([this]() {
    if VUNLIKELY (!global_instance.has_runtime_inited.load(std::memory_order_acquire)) {
      return;
    }

    detect_timer_.set_interval(50);

    {
      std::lock_guard port_lock(port_sub_mtx_);

      if (port_sub_) {
        port_sub_->take().and_then(
            [this](const shm::popo::Sample<const shm::roudi::PortIntrospectionFieldTopic>& sample) {
              std::lock_guard lock(topic_mtx_);
              topic_list_ = *sample;
            });
      }
    }

    std::vector<DetectCallback> callbacks;

    {
      std::shared_lock lock(detect_mtx_);
      callbacks.reserve(detect_map_.size());

      for (const auto& [publisher, callback] : detect_map_) {
        (void)publisher;
        callbacks.emplace_back(callback);
      }
    }

    for (const auto& callback : callbacks) {
      callback();
    }
  });

  message_loop_.async_run();

  init_log_level(true);

  init_runtime();

  init_log_level(false);

  {
    std::string depth_env_str = Utils::get_env("VLINK_SHM_DEPTH");

    if (!depth_env_str.empty()) {
      auto [p, error] = std::from_chars(depth_env_str.data(), depth_env_str.data() + depth_env_str.size(), sub_depth_);

      if VUNLIKELY (error != std::errc() || sub_depth_ <= 0) {
        sub_depth_ = kDefaultSubDepth;
      }
    }
  }

  global_instance.has_factory_inited.store(true, std::memory_order_release);
}

ShmFactory::~ShmFactory() {
#ifdef _WIN32
  if (Utils::is_terminating()) {
    (void)::new (std::nothrow) auto(std::move(listener_map_));
    return;
  }
#endif

  detect_timer_.stop();
  detect_timer_.detach();

  message_loop_.quit();
  message_loop_.wait_for_quit();

  deinit_runtime();
  deinit_roudi();
}

bool ShmFactory::has_roudi_inited() { return ShmGlobal::get().has_roudi_inited.load(std::memory_order_acquire); }

bool ShmFactory::has_runtime_inited() { return ShmGlobal::get().has_runtime_inited.load(std::memory_order_acquire); }

bool ShmFactory::has_roudi_running() {
#if ICEORYX_VERSION_MAJOR == 2 && ICEORYX_VERSION_MINOR == 0
  shm::runtime::IpcInterfaceUser roudi_ipc(
      shm::RuntimeName_t(shm::cxx::TruncateToCapacity, shm::roudi::IPC_CHANNEL_ROUDI_NAME));

  return roudi_ipc.isInitialized();
#else
  shm::runtime::IpcInterfaceUser roudi_ipc(
      shm::RuntimeName_t(shm::TruncateToCapacity, shm::roudi::IPC_CHANNEL_ROUDI_NAME), shm::DEFAULT_DOMAIN_ID,
      shm::ResourceType::ICEORYX_DEFINED);

  return roudi_ipc.isInitialized();
#endif
}

bool ShmFactory::auto_init_roudi(bool same_process_from_roudi, int memory_strategy) {
  Bytes::init_memory_pool();

  struct RoudiManager final {
    RoudiManager(bool same_process_from_roudi, int memory_strategy) {
      bool roudi_running = ShmFactory::has_roudi_running();

      if (!roudi_running) {
#ifdef _WIN32
        (void)memory_strategy;

        if (same_process_from_roudi) {
          status_ = false;
          return;
        }
#else
        ShmFactory::init_roudi({}, memory_strategy);
#endif
      }

      ShmFactory::init_log_level(false);
      ShmFactory::init_runtime({}, !roudi_running && same_process_from_roudi);
    }

    ~RoudiManager() {
#ifdef _WIN32
      if (Utils::is_terminating()) {
        return;
      }
#endif

      if (status_) {
        ShmFactory::deinit_runtime();
        ShmFactory::deinit_roudi();
      }
    }

    bool status() const { return status_; }

   private:
    bool status_{true};
  };

  static RoudiManager manager(same_process_from_roudi, memory_strategy);

  return manager.status();
}

shm::capro::ServiceDescription ShmFactory::get_description(const std::string& service, const std::string& instance,
                                                           const std::string& event) {
#if ICEORYX_VERSION_MAJOR == 2 && ICEORYX_VERSION_MINOR == 0
  return {shm::capro::IdString_t(shm::cxx::TruncateToCapacity, service.c_str()),
          shm::capro::IdString_t(shm::cxx::TruncateToCapacity, instance.c_str()),
          shm::capro::IdString_t(shm::cxx::TruncateToCapacity, event.c_str())};
#else
  return {shm::capro::IdString_t(shm::TruncateToCapacity, service.c_str()),
          shm::capro::IdString_t(shm::TruncateToCapacity, instance.c_str()),
          shm::capro::IdString_t(shm::TruncateToCapacity, event.c_str())};
#endif
}

void ShmFactory::init_log_level(bool wait_roudi) {
#if ICEORYX_VERSION_MAJOR == 2 && ICEORYX_VERSION_MINOR == 0
  auto& log_manager = shm::log::LogManager::GetLogManager();

  if (wait_roudi) {
    log_manager.SetDefaultLogLevel(shm::log::LogLevel::kWarn, shm::log::LogLevelOutput::kHideLogLevel);
    return;
  }

  static std::string shm_debug_str = Utils::get_env("VLINK_SHM_DEBUG");

  if (shm_debug_str == "1") {
    log_manager.SetDefaultLogLevel(shm::log::LogLevel::kInfo, shm::log::LogLevelOutput::kHideLogLevel);
  } else {
    log_manager.SetDefaultLogLevel(shm::log::LogLevel::kFatal, shm::log::LogLevelOutput::kHideLogLevel);
  }
#else

  if (wait_roudi) {
    shm::log::Logger::setLogLevel(shm::log::LogLevel::Warn);
    return;
  }

  static std::string shm_debug_str = Utils::get_env("VLINK_SHM_DEBUG");

  if (shm_debug_str == "1") {
    shm::log::Logger::setLogLevel(shm::log::LogLevel::Info);
  } else {
    shm::log::Logger::setLogLevel(shm::log::LogLevel::Fatal);
  }
#endif
}

void ShmFactory::init_roudi(const std::string& config_path, int memory_strategy, bool monitoring_enable) {
  Bytes::init_memory_pool();

#ifdef VLINK_SUPPORT_SHM_ROUDI

#if __QNX__
  try {
    if (!std::filesystem::exists(SHM_QNX_LOCK_DIR)) {
      std::filesystem::create_directories(SHM_QNX_LOCK_DIR);
    }
  } catch (std::filesystem::filesystem_error&) {
  }
#endif

  bool expected = false;

  if VUNLIKELY (!ShmGlobal::get().has_roudi_inited.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                                           std::memory_order_relaxed)) {
    return;
  }

  init_log_level(false);

  VLOG_I("ShmFactory: Start shm roudi.");

  shm::RouDiConfig_t config;

  if (!config_path.empty()) {
    shm::config::CmdLineArgs_t cmd;

#if ICEORYX_VERSION_MAJOR == 2 && ICEORYX_VERSION_MINOR == 0
    cmd.configFilePath = shm::roudi::ConfigFilePathString_t(shm::cxx::TruncateToCapacity, config_path.c_str());
#else
    cmd.configFilePath = shm::roudi::ConfigFilePathString_t(shm::TruncateToCapacity, config_path.c_str());
#endif

    shm::config::TomlRouDiConfigFileProvider provider(cmd);
    auto parse_result = provider.parse();

    if VUNLIKELY (parse_result.has_error()) {
      VLOG_E("ShmFactory: Failed to parse RouDi config file: ", config_path, ".");
      ShmGlobal::get().has_roudi_inited.store(false, std::memory_order_release);
      return;
    }

    config = std::move(parse_result.value());
  } else {
    shm::mepoo::MePooConfig poo_config;

    if (memory_strategy == 1) {
      poo_config.addMemPool({1024, 1000});
      poo_config.addMemPool({16384, 500});
      poo_config.addMemPool({131072, 100});
      poo_config.addMemPool({1048576, 10});
    } else if (memory_strategy == 2) {
      poo_config.addMemPool({1024, 5000});
      poo_config.addMemPool({16384, 1000});
      poo_config.addMemPool({131072, 100});
      poo_config.addMemPool({1048576, 20});
      poo_config.addMemPool({4194304, 10});
      poo_config.addMemPool({8388608, 5});
    } else if (memory_strategy == 4) {
      poo_config.addMemPool({1024, 10000});
      poo_config.addMemPool({16384, 1000});
      poo_config.addMemPool({131072, 500});
      poo_config.addMemPool({1048576, 200});
      poo_config.addMemPool({3145728, 100});
      poo_config.addMemPool({6291456, 50});
      poo_config.addMemPool({13631488, 30});
      poo_config.addMemPool({25165824, 20});
    } else {  // default
      poo_config.addMemPool({1024, 10000});
      poo_config.addMemPool({16384, 1000});
      poo_config.addMemPool({131072, 500});
      poo_config.addMemPool({1048576, 100});
      poo_config.addMemPool({3145728, 50});
      poo_config.addMemPool({6291456, 30});
      poo_config.addMemPool({13631488, 20});
    }

#if ICEORYX_VERSION_MAJOR == 2 && ICEORYX_VERSION_MINOR == 0
    auto group_name = shm::posix::PosixGroup::getGroupOfCurrentProcess().getName();
#else
    auto group_name = shm::PosixGroup::getGroupOfCurrentProcess().getName();
#endif

    config.m_sharedMemorySegments.emplace_back(group_name, group_name, std::move(poo_config));
  }

#if ICEORYX_VERSION_MAJOR == 2 && ICEORYX_VERSION_MINOR == 0
  shm::roudi::RouDi::RoudiStartupParameters parameters{
      monitoring_enable ? shm::roudi::MonitoringMode::ON : shm::roudi::MonitoringMode::OFF, true,
      shm::roudi::RouDi::RuntimeMessagesThreadStart::IMMEDIATE, shm::version::CompatibilityCheckLevel::PATCH,
      shm::units::Duration::fromSeconds(10)};
#else
  shm::config::RouDiConfig parameters;
  parameters.sharesAddressSpaceWithApplications = true;
  parameters.monitoringMode = monitoring_enable ? shm::roudi::MonitoringMode::ON : shm::roudi::MonitoringMode::OFF;
#endif

  ShmGlobal::get().roudi_components.emplace(config);
  ShmGlobal::get().roudi.emplace(ShmGlobal::get().roudi_components.value().rouDiMemoryManager,
                                 ShmGlobal::get().roudi_components.value().portManager, parameters);
#else
  (void)config_path;
  (void)memory_strategy;
  (void)monitoring_enable;

  VLOG_F("ShmFactory: Shm roudi is not supported.");
#endif
}

void ShmFactory::init_runtime(std::string name, bool same_process_from_roudi) {
  Bytes::init_memory_pool();

  static auto& global_instance = ShmGlobal::get();

  if VLIKELY (global_instance.has_runtime_inited.load(std::memory_order_acquire)) {
    return;
  }

  std::lock_guard lock(global_instance.runtime_init_mtx);

  if (global_instance.has_runtime_inited.load(std::memory_order_acquire)) {
    return;
  }

  if (name.empty()) {
    name = Utils::get_app_name() + "_" + Utils::get_pid_str();
  }

#if ICEORYX_VERSION_MAJOR == 2 && ICEORYX_VERSION_MINOR == 0
  global_instance.shm_runtime_name = shm::RuntimeName_t(shm::cxx::TruncateToCapacity, name.c_str());
#else
  global_instance.shm_runtime_name = shm::RuntimeName_t(shm::TruncateToCapacity, name.c_str());
#endif

#if SHM_USE_RUNTIME_IMPL
  global_instance.runtime_same_process = same_process_from_roudi;
  global_instance.shm_runtime = std::make_unique<ShmRuntime>(global_instance.shm_runtime_name, same_process_from_roudi);
#else
  (void)same_process_from_roudi;
  shm::runtime::PoshRuntime::initRuntime(global_instance.shm_runtime_name);
#endif

  global_instance.has_runtime_inited.store(true, std::memory_order_release);
}

void ShmFactory::deinit_runtime() {
  static auto& global_instance = ShmGlobal::get();

  std::lock_guard runtime_lock(global_instance.runtime_init_mtx);

  bool expected = true;

  if VLIKELY (global_instance.has_runtime_inited.compare_exchange_strong(expected, false, std::memory_order_acq_rel,
                                                                         std::memory_order_relaxed)) {
    if (global_instance.has_factory_inited.load(std::memory_order_acquire)) {
      auto& factory = ShmFactory::get();

      factory.detect_timer_.stop();
      factory.message_loop_.wait_for_idle();

      {
        std::lock_guard lock(factory.listener_mtx_);
        factory.listener_map_.clear();
      }

      {
        std::lock_guard lock(factory.port_sub_mtx_);
        factory.port_sub_.reset();
      }

      {
        std::lock_guard lock(factory.topic_mtx_);
        factory.topic_list_.m_publisherList.clear();
        factory.topic_list_.m_subscriberList.clear();
      }
    }

#if SHM_USE_RUNTIME_IMPL

    if (global_instance.shm_runtime) {
      const bool should_unregister = !global_instance.runtime_same_process;
      global_instance.shm_runtime.reset();
      global_instance.runtime_same_process = false;

      if (should_unregister) {
#if ICEORYX_VERSION_MAJOR == 2 && ICEORYX_VERSION_MINOR == 0
        shm::rp::BaseRelativePointer::unregisterAll();
#elif __has_include(<iox/untyped_relative_pointer.hpp>)
        shm::UntypedRelativePointer::unregisterAll();
#endif
      }
    }
#endif
  }
}

void ShmFactory::deinit_roudi() {
#ifdef VLINK_SUPPORT_SHM_ROUDI
  static auto& global_instance = ShmGlobal::get();

  bool expected = true;

  if VLIKELY (global_instance.has_roudi_inited.compare_exchange_strong(expected, false, std::memory_order_acq_rel,
                                                                       std::memory_order_relaxed)) {
    global_instance.roudi.reset();
    global_instance.roudi_components.reset();
  }
#endif
}

std::shared_ptr<shm::popo::Listener> ShmFactory::get_listener(int32_t domain) {
  std::lock_guard lock(listener_mtx_);

  auto& entry = listener_map_[domain];
  auto listener = entry.lock();

  if (!listener) {
    listener = std::make_shared<shm::popo::Listener>();
    entry = listener;
  }

  return listener;
}

void ShmFactory::add_detect_callback(void* node, DetectCallback&& callback) {
  std::lock_guard lock(detect_mtx_);

  if (detect_map_.empty()) {
    detect_timer_.restart();
  }

  detect_map_[node] = callback;

  message_loop_.post_task([callback = std::move(callback)]() { callback(); });
}

void ShmFactory::remove_detect_callback(void* node) {
  std::lock_guard lock(detect_mtx_);

  detect_map_.erase(node);

  std::lock_guard port_lock(port_sub_mtx_);

  if (detect_map_.empty() && !port_sub_) {
    detect_timer_.stop();
  }
}

void ShmFactory::start_detect_node_count() {
  std::lock_guard lock(port_sub_mtx_);

  if (!port_sub_) {
    shm::popo::SubscriberOptions port_sub_opt;
    port_sub_opt.queueCapacity = 1U;
    port_sub_opt.historyRequest = 1U;
    port_sub_.emplace(shm::roudi::IntrospectionPortService, port_sub_opt);
  }

  detect_timer_.restart();
}

uint64_t ShmFactory::get_publisher_count(const shm::capro::ServiceDescription& description) {
  std::shared_lock lock(topic_mtx_);

  uint64_t count = 0;

  for (const auto& info : topic_list_.m_publisherList) {
    if (info.m_caproServiceID == description.getServiceIDString() &&
        info.m_caproInstanceID == description.getInstanceIDString() &&
        info.m_caproEventMethodID == description.getEventIDString()) {
      ++count;
    }
  }

  return count;
}

uint64_t ShmFactory::get_subscriber_count(const shm::capro::ServiceDescription& description) {
  std::shared_lock lock(topic_mtx_);

  uint64_t count = 0;

  for (const auto& info : topic_list_.m_subscriberList) {
    if (info.m_caproServiceID == description.getServiceIDString() &&
        info.m_caproInstanceID == description.getInstanceIDString() &&
        info.m_caproEventMethodID == description.getEventIDString()) {
      ++count;
    }
  }

  return count;
}

int ShmFactory::get_sub_depth() const { return sub_depth_; }

// ShmServer
ShmServer::ShmServer(const ShmID& id) {
  static auto& factory = ShmFactory::get();

  const auto& [impl_type, address, domain, depth, history, wait, method, owner] = id;

  domain_ = domain;

  shm::popo::ServerOptions options;
  options.offerOnCreate = false;

  if (depth > 0) {
    options.requestQueueCapacity = depth;
  } else {
    options.requestQueueCapacity = kDefaultReqDepth;
  }

  server_.emplace(ShmFactory::get_description("vlink.method." + std::to_string(domain), address, method), options);

  listener_ = factory.get_listener(domain_);

  if VUNLIKELY (listener_
                    ->attachEvent(server_.value(), shm::popo::ServerEvent::REQUEST_RECEIVED,
                                  shm::popo::createNotificationCallback(ShmServer::on_request_received, *this))
                    .has_error()) {
    VLOG_F("ShmFactory: Failed to attach REQUEST_RECEIVED event to listener.");
  }
}

ShmServer::~ShmServer() {
  quit_flag_.store(true, std::memory_order_release);

  server_->stopOffer();

  listener_->detachEvent(server_.value(), shm::popo::ServerEvent::REQUEST_RECEIVED);

  {
    std::lock_guard lock(callback_mtx_);
  }

  server_->releaseQueuedRequests();
}

std::any ShmServer::get_native_handle() const { return this; }

bool ShmServer::suspend() {
  is_suspend_.store(true, std::memory_order_relaxed);

  return true;
}

bool ShmServer::resume() {
  is_suspend_.store(false, std::memory_order_relaxed);

  return true;
}

bool ShmServer::is_suspend() const { return is_suspend_.load(std::memory_order_relaxed); }

void ShmServer::process_message() {
  while (!quit_flag_.load(std::memory_order_acquire)) {
    const uint8_t* read_req = nullptr;

    {
      std::lock_guard server_lock(mtx_);

      if (!server_->hasRequests()) {
        break;
      }

      server_->take()
          .and_then([&read_req](const void* buffer) { read_req = static_cast<const uint8_t*>(buffer); })
          .or_else([](auto& e) { VLOG_E("ShmFactory: Failed to take request, error: ", e, "."); });
    }

    if VUNLIKELY (!read_req) {
      continue;
    }

    const auto* read_header = shm::popo::RequestHeader::fromPayload(read_req);

    uint64_t channel = 0;
    uint64_t seq = 0;
    Bytes req_bytes;
    ShmFactory::read_data(read_req, read_header->getChunkHeader()->userPayloadSize(), channel, seq, req_bytes);

    (void)seq;

    traverse_req_resp_callback([this, channel, &req_bytes, read_header](NodeImpl* impl, const auto& callback) {
      const auto* transport_ptr = impl->get_target_transport<ShmTransport>();

      if (static_cast<uint64_t>(transport_ptr->hash_code) != channel) {
        ignore_called();
        return;
      }

      if VUNLIKELY (has_called()) {
        VLOG_F(*transport_ptr, "Two identical service requests.");
        return;
      }

      try {
        if (static_cast<ServerImpl*>(impl)->is_resp_type) {
          {
            std::lock_guard server_lock(mtx_);
            last_req_header_ = read_header;
          }

          Bytes resp_bytes;
          const auto seq = static_cast<uint64_t>(read_header->getSequenceId());
          callback(seq, req_bytes, &resp_bytes);
        } else {
          callback(0, req_bytes, nullptr);
        }
      } catch (const std::exception& e) {
        VLOG_E("ShmFactory: Server request callback failed: ", e.what(), ".");
      } catch (...) {
        VLOG_E("ShmFactory: Server request callback failed.");
      }

      {
        std::lock_guard server_lock(mtx_);
        last_req_header_ = nullptr;
      }
    });

    {
      std::lock_guard server_lock(mtx_);
      server_->releaseRequest(read_req);
    }
  }
}

void ShmServer::start() { server_->offer(); }

void ShmServer::stop() { server_->stopOffer(); }

bool ShmServer::has_clients() const { return server_->hasClients(); }

Bytes ShmServer::loan(uint64_t channel, int64_t size) {
  if VUNLIKELY (size <= 0 || size > kMaxShmPayloadSize) {
    return Bytes();
  }

  std::lock_guard lock(mtx_);

  if VUNLIKELY (!last_req_header_) {
    return Bytes();
  }

  auto write_req_result =
      server_->loan(last_req_header_, size + ShmFactory::get_loaned_offset(), ShmFactory::get_loaned_alignment());

  if VUNLIKELY (write_req_result.has_error()) {
    VLOG_E("ShmFactory: Failed to loan buffer, size: ", size + ShmFactory::get_loaned_offset(),
           ", error: ", write_req_result.get_error(), ".");
    return Bytes();
  }

  auto* write_req = static_cast<uint8_t*>(write_req_result.value());
  const uint64_t seq = seq_.fetch_add(1, std::memory_order_relaxed) + 1;

  ShmFactory::write_header(write_req, channel, seq);

  return Bytes::loan_internal(write_req + ShmFactory::get_loaned_offset(), size);
}

bool ShmServer::release(const Bytes& bytes) {
  if VUNLIKELY (!bytes.is_loaned()) {
    return false;
  }

  std::lock_guard lock(mtx_);

  server_->releaseResponse(const_cast<uint8_t*>(bytes.data()) - ShmFactory::get_loaned_offset());

  return true;
}

bool ShmServer::reply(uint64_t channel, const Bytes& resp_data) {
  std::lock_guard lock(mtx_);

  if (resp_data.is_loaned()) {
    auto send_result = server_->send(const_cast<uint8_t*>(resp_data.data() - ShmFactory::get_loaned_offset()));

    if VUNLIKELY (send_result.has_error()) {
      VLOG_E("ShmFactory: Failed to send, error: ", send_result.get_error(), ".");
      return false;
    }
  } else {
    if VUNLIKELY (!last_req_header_ || resp_data.size() > kMaxShmPayloadSize) {
      return false;
    }

    auto write_resp_result = server_->loan(last_req_header_, resp_data.size() + ShmFactory::get_loaned_offset(),
                                           ShmFactory::get_loaned_alignment());

    if VUNLIKELY (write_resp_result.has_error()) {
      VLOG_E("ShmFactory: Failed to loan buffer, size: ", resp_data.size() + ShmFactory::get_loaned_offset(),
             ", error: ", write_resp_result.get_error(), ".");
      return false;
    }

    auto* write_resp = static_cast<uint8_t*>(write_resp_result.value());
    const uint64_t seq = seq_.fetch_add(1, std::memory_order_relaxed) + 1;

    ShmFactory::write_data(write_resp, channel, seq, resp_data);

    auto send_result = server_->send(write_resp);

    if VUNLIKELY (send_result.has_error()) {
      VLOG_E("ShmFactory: Failed to send, error: ", send_result.get_error(), ".");
      return false;
    }
  }

  return true;
}

void ShmServer::on_request_received(shm::popo::UntypedServer*, ShmServer* target) {
  std::lock_guard callback_lock(target->callback_mtx_);

  if VUNLIKELY (target->quit_flag_.load(std::memory_order_acquire)) {
    return;
  }

  if VUNLIKELY (target->is_suspend_.load(std::memory_order_relaxed)) {
    std::lock_guard server_lock(target->mtx_);
    target->server_->releaseQueuedRequests();

    return;
  }

  auto* impl = target->get_first_impl();

  if VUNLIKELY (!impl) {
    return;
  }

  MessageLoop* message_loop = nullptr;
  NodeImpl::LoopGatePtr loop_gate;

  target->invoke_callback(impl, [&] {
    message_loop = impl->get_message_loop();

    if (message_loop) {
      loop_gate = impl->get_loop_gate();
    }
  });

  if (message_loop) {
    const bool posted =
        NodeImpl::post_to_loop_gate(loop_gate, message_loop, [weak_target = target->weak_from_this(), message_loop]() {
          auto target = weak_target.lock();

          if VUNLIKELY (!target) {
            return;
          }

          auto* impl = target->get_first_impl();

          bool attached = false;
          target->invoke_callback(impl, [&] { attached = impl->get_message_loop() == message_loop; });

          if VUNLIKELY (!attached) {
            return;
          }

          target->process_message();
        });

    if VUNLIKELY (!posted) {
      bool detached_sync = false;
      target->invoke_callback(impl, [&] { detached_sync = impl->get_message_loop() == nullptr; });

      if (detached_sync) {
        target->process_message();
      }
    }
  } else {
    target->process_message();
  }
}

// ShmClient
ShmClient::ShmClient(const ShmID& id) {
  callbacks_.reserve(16U);

  static auto& factory = ShmFactory::get();

  const auto& [impl_type, address, domain, depth, history, wait, method, owner] = id;

  domain_ = domain;

  shm::popo::ClientOptions options;
  options.connectOnCreate = true;

  if (depth > 0) {
    options.responseQueueCapacity = depth;
  } else {
    options.responseQueueCapacity = kDefaultRespDepth;
  }

  client_.emplace(ShmFactory::get_description("vlink.method." + std::to_string(domain), address, method), options);

  listener_ = factory.get_listener(domain_);

  if VUNLIKELY (listener_
                    ->attachEvent(client_.value(), shm::popo::ClientEvent::RESPONSE_RECEIVED,
                                  shm::popo::createNotificationCallback(ShmClient::on_response_received, *this))
                    .has_error()) {
    VLOG_F("ShmFactory: Failed to attach RESPONSE_RECEIVED event to listener.");
  }
}

ShmClient::~ShmClient() {
  quit_flag_.store(true, std::memory_order_release);

  client_->disconnect();

  disable_detect_timer();

  listener_->detachEvent(client_.value(), shm::popo::ClientEvent::RESPONSE_RECEIVED);

  {
    std::lock_guard lock(callback_mtx_);
  }

  client_->releaseQueuedResponses();
}

std::any ShmClient::get_native_handle() const { return this; }

void ShmClient::process_message() {
  while (client_->hasResponses() && !quit_flag_.load(std::memory_order_acquire)) {
    std::unique_lock lock(mtx_);

    auto received = client_->take();

    if VUNLIKELY (received.has_error()) {
      VLOG_E("ShmFactory: Failed to take response, error: ", received.get_error(), ".");
      break;
    }

    const auto* read_resp = static_cast<const uint8_t*>(received.value());
    const auto* read_header = shm::popo::ResponseHeader::fromPayload(read_resp);
    auto iter = callbacks_.find(read_header->getSequenceId());

    if VUNLIKELY (iter == callbacks_.end()) {
      client_->releaseResponse(read_resp);
      continue;
    }

    auto callback = std::move(iter->second);
    callbacks_.erase(iter);
    lock.unlock();

    uint64_t channel = 0;
    uint64_t seq = 0;
    Bytes resp_bytes;
    ShmFactory::read_data(read_resp, read_header->getChunkHeader()->userPayloadSize(), channel, seq, resp_bytes);

    MessageLoop* message_loop = nullptr;
    NodeImpl::LoopGatePtr loop_gate;

    if (!callback.dispatch) {
      AckManager::notify(std::move(callback.ack), [&]() { callback.callback(resp_bytes); });
    } else {
      invoke_callback(callback.owner, [&]() {
        message_loop = callback.owner->get_message_loop();

        if (!message_loop) {
          callback.callback(resp_bytes);
          return;
        }

        loop_gate = callback.owner->get_loop_gate();
      });
    }

    if (message_loop) {
      auto release_response = [self = shared_from_this()](const uint8_t* data) {
        std::lock_guard lock(self->mtx_);

        self->client_->releaseResponse(data);
      };
      std::unique_ptr<const uint8_t, decltype(release_response)> response(read_resp, std::move(release_response));

      NodeImpl::post_to_loop_gate(
          loop_gate, message_loop,
          [this, message_loop, response = std::move(response), resp_bytes = std::move(resp_bytes),
           callback = std::move(callback)]() {
            bool attached = false;
            invoke_callback(callback.owner, [&]() { attached = callback.owner->get_message_loop() == message_loop; });

            if VLIKELY (attached) {
              callback.callback(resp_bytes);
            }
          });
    } else {
      lock.lock();

      client_->releaseResponse(read_resp);
    }
  }
}

bool ShmClient::is_connected() const { return client_->getConnectionState() == shm::ConnectionState::CONNECTED; }

void ShmClient::enable_detect_timer() {
  if (!has_detect_timer_.load(std::memory_order_relaxed)) {
    has_detect_timer_.store(true, std::memory_order_relaxed);

    ShmFactory::get().add_detect_callback(this, [weak = weak_from_this()]() {
      auto self = weak.lock();

      if VLIKELY (self) {
        self->detect_server();
      }
    });
  }
}

void ShmClient::disable_detect_timer() {
  if (has_detect_timer_.load(std::memory_order_relaxed)) {
    has_detect_timer_.store(false, std::memory_order_relaxed);

    ShmFactory::get().remove_detect_callback(this);
  }
}

Bytes ShmClient::loan(uint64_t channel, int64_t size) {
  if VUNLIKELY (size <= 0 || size > kMaxShmPayloadSize) {
    return Bytes();
  }

  std::lock_guard lock(mtx_);

  auto write_req_result = client_->loan(size + ShmFactory::get_loaned_offset(), ShmFactory::get_loaned_alignment());

  if VUNLIKELY (write_req_result.has_error()) {
    VLOG_E("ShmFactory: Failed to loan buffer, size: ", size + ShmFactory::get_loaned_offset(),
           ", error: ", write_req_result.get_error(), ".");
    return Bytes();
  }

  auto* write_req = static_cast<uint8_t*>(write_req_result.value());

  ShmFactory::write_header(write_req, channel, seq_.load(std::memory_order_relaxed));

  return Bytes::loan_internal(write_req + ShmFactory::get_loaned_offset(), size);
}

bool ShmClient::release(const Bytes& bytes) {
  if VUNLIKELY (!bytes.is_loaned()) {
    return false;
  }

  std::lock_guard lock(mtx_);

  client_->releaseRequest(const_cast<uint8_t*>(bytes.data()) - ShmFactory::get_loaned_offset());

  return true;
}

bool ShmClient::call(NodeImpl* owner, uint64_t channel, const Bytes& req_data, NodeImpl::MsgCallback&& callback,
                     uint64_t* seq_out, bool dispatch, AckManager::RequestPtr ack_request) {
  if VUNLIKELY (!is_connected()) {
    release(req_data);
    return false;
  }

  std::lock_guard lock(mtx_);
  uint64_t response_seq = 0;
  bool has_response_callback = false;

  if (req_data.is_loaned()) {
    auto* write_header =
        shm::popo::RequestHeader::fromPayload(const_cast<uint8_t*>(req_data.data()) - ShmFactory::get_loaned_offset());

    if VLIKELY (callback) {
      response_seq = seq_.load(std::memory_order_relaxed);
      has_response_callback = true;
      callbacks_[response_seq] = ResponseCallback{owner, dispatch, std::move(callback), std::move(ack_request)};
      write_header->setSequenceId(response_seq);

      if (seq_out) {
        *seq_out = response_seq;
      }

      seq_.fetch_add(1, std::memory_order_relaxed);
    }

    auto send_result = client_->send(const_cast<uint8_t*>(req_data.data()) - ShmFactory::get_loaned_offset());

    if VUNLIKELY (send_result.has_error()) {
      VLOG_E("ShmFactory: Failed to send, error: ", send_result.get_error(), ".");

      if (has_response_callback) {
        callbacks_.erase(response_seq);
      }

      return false;
    }
  } else {
    if VUNLIKELY (req_data.size() > kMaxShmPayloadSize) {
      return false;
    }

    auto write_req_result =
        client_->loan(req_data.size() + ShmFactory::get_loaned_offset(), ShmFactory::get_loaned_alignment());

    if VUNLIKELY (write_req_result.has_error()) {
      VLOG_E("ShmFactory: Failed to loan buffer, size: ", req_data.size() + ShmFactory::get_loaned_offset(),
             ", error: ", write_req_result.get_error(), ".");
      return false;
    }

    auto* write_req = static_cast<uint8_t*>(write_req_result.value());

    auto* write_header = shm::popo::RequestHeader::fromPayload(write_req);

    uint64_t req_seq = 0;

    if VLIKELY (callback) {
      response_seq = seq_.fetch_add(1, std::memory_order_relaxed);
      req_seq = response_seq + 1;
      has_response_callback = true;
      callbacks_[response_seq] = ResponseCallback{owner, dispatch, std::move(callback), std::move(ack_request)};
      write_header->setSequenceId(response_seq);

      if (seq_out) {
        *seq_out = response_seq;
      }
    } else {
      req_seq = seq_.load(std::memory_order_relaxed);
    }

    ShmFactory::write_data(write_req, channel, req_seq, req_data);

    auto send_result = client_->send(write_req);

    if VUNLIKELY (send_result.has_error()) {
      VLOG_E("ShmFactory: Failed to send, error: ", send_result.get_error(), ".");

      if (has_response_callback) {
        callbacks_.erase(response_seq);
      }

      return false;
    }
  }

  return true;
}

void ShmClient::remove_response_callback(uint64_t seq) {
  std::lock_guard lock(mtx_);
  callbacks_.erase(seq);
}

void ShmClient::cancel_calls(NodeImpl* owner) {
  std::lock_guard lock(mtx_);

  for (auto iter = callbacks_.begin(); iter != callbacks_.end();) {
    if (iter->second.owner == owner) {
      iter = callbacks_.erase(iter);
    } else {
      ++iter;
    }
  }
}

void ShmClient::detect_server() {
  if VUNLIKELY (quit_flag_.load(std::memory_order_acquire)) {
    return;
  }

  if VUNLIKELY (!ShmFactory::has_runtime_inited()) {
    return;
  }

  discovery_server(is_connected());
}

void ShmClient::discovery_server(bool connect) {
  if VLIKELY (last_connected_.load(std::memory_order_relaxed) == connect) {
    return;
  }

  traverse_server_connect_callback([connect](NodeImpl*, const auto& callback) { callback(connect); });
  last_connected_.store(connect, std::memory_order_relaxed);
}

void ShmClient::on_response_received(shm::popo::UntypedClient*, ShmClient* target) {
  std::lock_guard callback_lock(target->callback_mtx_);

  if VUNLIKELY (target->quit_flag_.load(std::memory_order_acquire)) {
    return;
  }

  target->process_message();
}

// ShmPublisher
ShmPublisher::ShmPublisher(const ShmID& id) {
  static auto& factory = ShmFactory::get();

  const auto& [impl_type, address, domain, depth, history, wait, field, owner] = id;

  domain_ = domain;
  wait_ = wait;

  shm::popo::PublisherOptions options;
  options.offerOnCreate = true;
  options.historyCapacity = history;

  std::string event = "event";

  if (domain != 0) {
    event += ("_" + std::to_string(domain));
  }

  pub_.emplace(impl_type == kSetter
                   ? ShmFactory::get_description("vlink.field." + std::to_string(domain), address, field)
                   : ShmFactory::get_description("vlink", address, event),
               options);

  if (wait > 0) {
    factory.start_detect_node_count();

    sem_.emplace();

    std::string sem_address = std::to_string(domain) + "@" + address;
    std::replace(sem_address.begin(), sem_address.end(), '/', '@');

#ifdef __FreeBSD__
    sem_->attach("/vlink@shm@" + sem_address);
#else
    sem_->attach("vlink@shm@" + sem_address);
#endif
  }
}

ShmPublisher::~ShmPublisher() {
  quit_flag_.store(true, std::memory_order_release);

  pub_->stopOffer();

  disable_detect_timer();

  if (sem_) {
    sem_->detach(true);
  }
}

std::any ShmPublisher::get_native_handle() const { return this; }

bool ShmPublisher::has_subscribers() const { return pub_->hasSubscribers(); }

Bytes ShmPublisher::loan(uint64_t channel, int64_t size) {
  if VUNLIKELY (size <= 0 || size > kMaxShmPayloadSize) {
    return Bytes();
  }

  std::lock_guard lock(mtx_);

  auto write_msg_result = pub_->loan(size + ShmFactory::get_loaned_offset(), ShmFactory::get_loaned_alignment());

  if VUNLIKELY (write_msg_result.has_error()) {
    VLOG_E("ShmFactory: Failed to loan buffer, size: ", size + ShmFactory::get_loaned_offset(),
           ", error: ", write_msg_result.get_error(), ".");
    return Bytes();
  }

  auto* write_msg = static_cast<uint8_t*>(write_msg_result.value());
  const uint64_t seq = seq_.fetch_add(1, std::memory_order_relaxed) + 1;

  ShmFactory::write_header(write_msg, channel, seq);

  return Bytes::loan_internal(write_msg + ShmFactory::get_loaned_offset(), size);
}

bool ShmPublisher::release(const Bytes& bytes) {
  if VUNLIKELY (!bytes.is_loaned()) {
    return false;
  }

  std::lock_guard lock(mtx_);

  pub_->release(const_cast<uint8_t*>(bytes.data()) - ShmFactory::get_loaned_offset());

  return true;
}

bool ShmPublisher::publish(uint64_t channel, const Bytes& bytes) {
  if VUNLIKELY (wait_ > 0) {
    uint64_t sem_count = sem_->get_count();

    if (sem_count > 0) {
      sem_->acquire(sem_count, wait_);
    }
  }

  {
    std::lock_guard lock(mtx_);

    if (bytes.is_loaned()) {
      pub_->publish(const_cast<uint8_t*>(bytes.data()) - ShmFactory::get_loaned_offset());
    } else {
      if VUNLIKELY (bytes.size() > kMaxShmPayloadSize) {
        return false;
      }

      auto write_msg_result =
          pub_->loan(bytes.size() + ShmFactory::get_loaned_offset(), ShmFactory::get_loaned_alignment());

      if VUNLIKELY (write_msg_result.has_error()) {
        VLOG_E("ShmFactory: Failed to loan buffer, size: ", bytes.size() + ShmFactory::get_loaned_offset(),
               ", error: ", write_msg_result.get_error(), ".");
        return false;
      }

      auto* write_msg = static_cast<uint8_t*>(write_msg_result.value());
      const uint64_t seq = seq_.fetch_add(1, std::memory_order_relaxed) + 1;

      ShmFactory::write_data(write_msg, channel, seq, bytes);

      pub_->publish(write_msg);
    }
  }

  if VUNLIKELY (wait_ > 0) {
    uint64_t sub_count = ShmFactory::get().get_subscriber_count(pub_->getServiceDescription());
    sem_->acquire(sub_count, wait_);
  }

  return true;
}

void ShmPublisher::enable_detect_timer() {
  if (!has_detect_timer_.load(std::memory_order_relaxed)) {
    has_detect_timer_.store(true, std::memory_order_relaxed);
    ShmFactory::get().add_detect_callback(this, [weak = weak_from_this()]() {
      auto self = weak.lock();

      if VLIKELY (self) {
        self->detect_subscribers();
      }
    });
  }
}

void ShmPublisher::disable_detect_timer() {
  if (has_detect_timer_.load(std::memory_order_relaxed)) {
    has_detect_timer_.store(false, std::memory_order_relaxed);
    ShmFactory::get().remove_detect_callback(this);
  }
}

void ShmPublisher::detect_subscribers() {
  if VUNLIKELY (quit_flag_.load(std::memory_order_acquire)) {
    return;
  }

  if VUNLIKELY (!ShmFactory::has_runtime_inited()) {
    return;
  }

  discovery_subscribers(has_subscribers());
}

void ShmPublisher::discovery_subscribers(bool has_subscribers) {
  if VLIKELY (last_has_subscribers_.load(std::memory_order_relaxed) == has_subscribers) {
    return;
  }

  traverse_sub_connect_callback([has_subscribers](NodeImpl*, const auto& callback) { callback(has_subscribers); });
  last_has_subscribers_.store(has_subscribers, std::memory_order_relaxed);
}

// ShmSubscriber
ShmSubscriber::ShmSubscriber(const ShmID& id) {
  static auto& factory = ShmFactory::get();

  const auto& [impl_type, address, domain, depth, history, wait, field, owner] = id;

  domain_ = domain;
  wait_ = wait;

  shm::popo::SubscriberOptions options;
  options.subscribeOnCreate = false;
  options.historyRequest = history;
  // options.requiresPublisherHistorySupport = history > 0;

  if (depth > 0) {
    options.queueCapacity = depth;
  } else {
    options.queueCapacity = factory.get_sub_depth();
  }

  std::string event = "event";

  if (domain != 0) {
    event += ("_" + std::to_string(domain));
  }

  sub_.emplace(impl_type == kGetter
                   ? ShmFactory::get_description("vlink.field." + std::to_string(domain), address, field)
                   : ShmFactory::get_description("vlink", address, event),
               options);

  listener_ = factory.get_listener(domain_);

  if VUNLIKELY (listener_
                    ->attachEvent(sub_.value(), shm::popo::SubscriberEvent::DATA_RECEIVED,
                                  shm::popo::createNotificationCallback(ShmSubscriber::on_msg_received, *this))
                    .has_error()) {
    VLOG_F("ShmFactory: Failed to attach DATA_RECEIVED event to listener.");
  }

  if (wait_ > 0) {
    sem_.emplace();

    std::string sem_address = std::to_string(domain) + "@" + address;
    std::replace(sem_address.begin(), sem_address.end(), '/', '@');

#ifdef __FreeBSD__
    sem_->attach("/vlink@shm@" + sem_address);
#else
    sem_->attach("vlink@shm@" + sem_address);
#endif
  }
}

ShmSubscriber::~ShmSubscriber() {
  quit_flag_.store(true, std::memory_order_release);

  sub_->unsubscribe();

  listener_->detachEvent(sub_.value(), shm::popo::SubscriberEvent::DATA_RECEIVED);

  {
    std::lock_guard lock(callback_mtx_);
  }

  sub_->releaseQueuedData();

  if (sem_) {
    sem_->detach(false);
  }
}

std::any ShmSubscriber::get_native_handle() const { return this; }

bool ShmSubscriber::suspend() {
  is_suspend_.store(true, std::memory_order_relaxed);

  return true;
}

bool ShmSubscriber::resume() {
  is_suspend_.store(false, std::memory_order_relaxed);

  return true;
}

bool ShmSubscriber::is_suspend() const { return is_suspend_.load(std::memory_order_relaxed); }

void ShmSubscriber::process_message(MessageLoop* dispatched_loop) {
  std::vector<LoopRoute> routes;

  while (!quit_flag_.load(std::memory_order_acquire)) {
    std::unique_lock lock(receive_mtx_);

    if (!sub_->hasData()) {
      break;
    }

    auto received = sub_->take();

    if VUNLIKELY (received.has_error()) {
      VLOG_E("ShmFactory: Failed to take sample, error: ", received.get_error(), ".");
      break;
    }

    const auto* read_msg = static_cast<const uint8_t*>(received.value());
    const auto* read_header = shm::mepoo::ChunkHeader::fromUserPayload(read_msg);
    uint64_t channel = 0;
    uint64_t seq = 0;
    Bytes msg_bytes;
    ShmFactory::read_data(read_msg, read_header->userPayloadSize(), channel, seq, msg_bytes);

    if VUNLIKELY (is_latency_and_lost_enabled_.load(std::memory_order_acquire)) {
      calc_sample_.update(seq > 0 ? seq : read_header->sequenceNumber(),
                          static_cast<uint64_t>(read_header->originId()));
    }

    lock.unlock();

    routes.clear();

    traverse_msg_callback([channel, &msg_bytes, dispatched_loop, &routes](NodeImpl* impl, const auto& callback) {
      const auto* transport = impl->get_target_transport<ShmTransport>();

      if VUNLIKELY (static_cast<uint64_t>(transport->hash_code) != channel ||
                    impl->has_suspend.load(std::memory_order_acquire)) {
        return;
      }

      auto* loop = impl->get_message_loop();

      if VLIKELY (!loop || loop == dispatched_loop) {
        callback(msg_bytes);
      } else if (std::find(routes.begin(), routes.end(), loop) == routes.end()) {
        routes.push_back({loop, impl->get_loop_gate()});
      }
    });

    if VLIKELY (routes.empty()) {
      lock.lock();

      sub_->release(read_msg);
      lock.unlock();

      if (sem_) {
        sem_->release();
      }

      continue;
    }

    std::shared_ptr<const uint8_t> retained(read_msg, [self = shared_from_this()](const uint8_t* data) {
      {
        std::lock_guard lock(self->receive_mtx_);

        self->sub_->release(data);
      }

      if (self->sem_) {
        self->sem_->release();
      }
    });

    for (const auto& route : routes) {
      post_to_subscriber_loop(route, [this, loop = route.loop, channel, retained, size = msg_bytes.size()]() {
        auto bytes = Bytes::shallow_copy(retained.get() + ShmFactory::get_loaned_offset(), size);

        traverse_msg_callback([loop, channel, &bytes](NodeImpl* impl, const auto& callback) {
          const auto* transport = impl->get_target_transport<ShmTransport>();

          if (impl->get_message_loop() == loop && !impl->has_suspend.load(std::memory_order_acquire) &&
              static_cast<uint64_t>(transport->hash_code) == channel) {
            callback(bytes);
          }
        });
      });
    }
  }
}

void ShmSubscriber::subscribe() {
  std::lock_guard lock(receive_mtx_);
  sub_->subscribe();
}

void ShmSubscriber::unsubscribe() {
  std::lock_guard lock(receive_mtx_);
  sub_->unsubscribe();
}

void ShmSubscriber::set_latency_and_lost_enabled(bool enable) {
  is_latency_and_lost_enabled_.store(enable, std::memory_order_release);
}

bool ShmSubscriber::is_latency_and_lost_enabled() const {
  return is_latency_and_lost_enabled_.load(std::memory_order_acquire);
}

const CalculateSample& ShmSubscriber::get_calculate_sample() const { return calc_sample_; }

void ShmSubscriber::on_msg_received(shm::popo::UntypedSubscriber*, ShmSubscriber* target) {
  std::lock_guard callback_lock(target->callback_mtx_);

  if VUNLIKELY (target->quit_flag_.load(std::memory_order_acquire)) {
    return;
  }

  if VUNLIKELY (target->is_suspend_.load(std::memory_order_relaxed)) {
    std::lock_guard lock(target->receive_mtx_);
    target->sub_->releaseQueuedData();
    return;
  }

  if VLIKELY (!NodeImpl::has_any_attached_loop()) {
    target->process_message();
    return;
  }

  MessageLoop* message_loop = nullptr;
  NodeImpl::LoopGatePtr first_gate;
  bool first = true;
  bool common_loop = true;

  target->traverse_msg_callback([&](NodeImpl* impl, const auto&) {
    if (first) {
      message_loop = impl->get_message_loop();

      if (message_loop) {
        first_gate = impl->get_loop_gate();
      }

      first = false;
    } else if (message_loop != impl->get_message_loop()) {
      common_loop = false;
    }
  });

  if (common_loop && message_loop) {
    MoveFunction<void()> task([weak_target = target->weak_from_this(), message_loop]() {
      auto target = weak_target.lock();

      if VUNLIKELY (!target) {
        return;
      }

      target->process_message(message_loop);
    });

    if VLIKELY (target->post_to_subscriber_loop({message_loop, first_gate}, std::move(task))) {
      return;
    }

    target->process_message();
  } else {
    target->process_message();
  }
}

}  // namespace vlink
