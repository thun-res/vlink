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

#include "./someip_factory.h"

#include <e2e/e2e_header.h>
#include <e2e/e2e_layout.h>
#include <e2e/e2e_profiles/standard_profile.h>
#include <sd/sd_message.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cinttypes>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <limits>
#include <new>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#endif

#include "./base/condition_variable.h"
#include "./base/functional.h"
#include "./base/helpers.h"
#include "./base/memory_resource.h"
#include "./base/message_loop.h"
#include "./base/thread_pool.h"
#include "./base/timer.h"
#include "./base/utils.h"
#include "./impl/server_impl.h"
#include "./someip_sd.h"

namespace vlink {

static constexpr uint16_t kControlMethod = 0xFFFE;
static constexpr uint8_t kControlSubscribe = 1;
static constexpr uint8_t kControlUnsubscribe = 2;
static constexpr uint8_t kControlProbe = 3;
static constexpr uint8_t kControlDisconnect = 4;
static constexpr std::array<uint8_t, 4> kControlMagic{{'V', 'L', 'N', 'K'}};
static constexpr size_t kControlHeaderSize = kControlMagic.size() + 1;
static constexpr uint16_t kDefaultBasePort = 30491;
static constexpr uint16_t kDefaultPortSpan = 18000;
static constexpr size_t kMaxUdpPayload = 65507;

// SomeipCallbackScope
struct SomeipCallbackScope final {
  const void* target{nullptr};
  const SomeipCallbackScope* prev{nullptr};
  bool* subscriber_change{nullptr};

  static const SomeipCallbackScope*& head() noexcept {
    static thread_local const SomeipCallbackScope* top = nullptr;
    return top;
  }

  explicit SomeipCallbackScope(const void* obj, bool* changed = nullptr) noexcept
      : target(obj), prev(head()), subscriber_change(changed) {
    head() = this;
  }

  ~SomeipCallbackScope() { head() = prev; }

  static bool contains(const void* obj) noexcept {
    for (const auto* node = head(); node != nullptr; node = node->prev) {
      if (node->target == obj) {
        return true;
      }
    }

    return false;
  }

  VLINK_DISALLOW_COPY_AND_ASSIGN(SomeipCallbackScope)
};

static someip::platform::ByteBuffer encode_control(uint8_t operation, const SomeipTransport::Groups& groups) {
  someip::platform::ByteBuffer payload;

  payload.reserve(kControlHeaderSize + groups.size() * 2);
  payload.insert(payload.end(), kControlMagic.begin(), kControlMagic.end());
  payload.push_back(operation);

  for (const auto group : groups) {
    payload.push_back(static_cast<uint8_t>(group >> 8U));
    payload.push_back(static_cast<uint8_t>(group & 0xFFU));
  }

  return payload;
}

static bool is_control_message(const someip::Message& message) {
  const auto& payload = message.get_payload();
  return message.get_method_id() == kControlMethod && payload.size() >= kControlHeaderSize &&
         std::equal(kControlMagic.begin(), kControlMagic.end(), payload.begin());
}

static std::string to_lower_ascii(std::string_view value) {
  std::string lowered(value);

  for (auto& ch : lowered) {
    if (ch >= 'A' && ch <= 'Z') {
      ch = static_cast<char>(ch - 'A' + 'a');
    }
  }

  return lowered;
}

static bool parse_bool_value(std::string_view value, bool& out) {
  const auto lowered = to_lower_ascii(value);

  if (lowered == "1" || lowered == "true" || lowered == "yes" || lowered == "on") {
    out = true;
    return true;
  }

  if (lowered == "0" || lowered == "false" || lowered == "no" || lowered == "off") {
    out = false;
    return true;
  }

  return false;
}

static bool is_true_value(std::string_view value) {
  bool parsed = false;
  return parse_bool_value(value, parsed) && parsed;
}

static bool parse_e2e_crc_type(std::string_view value, uint8_t& out) {
  const auto lowered = to_lower_ascii(value);

  if (lowered == "0" || lowered == "crc8") {
    out = 0;
    return true;
  }

  if (lowered == "1" || lowered == "crc16") {
    out = 1;
    return true;
  }

  if (lowered == "2" || lowered == "crc32") {
    out = 2;
    return true;
  }

  return false;
}

static bool protect_e2e_message(someip::Message& message, someip::e2e::E2EProtection& e2e,
                                const someip::e2e::E2EConfig& config) {
  if (config.offset_bits > someip::e2e::E2EConfig::DEFAULT_OFFSET_BITS) {
    static constexpr std::array<uint8_t, someip::e2e::MAX_E2E_PREFIX_SIZE> kZeroPrefix{};
    const size_t prefix_bytes =
        static_cast<size_t>(config.offset_bits - someip::e2e::E2EConfig::DEFAULT_OFFSET_BITS) / 8U;

    if VUNLIKELY (message.set_e2e_unprotected_prefix(config.offset_bits, kZeroPrefix.data(), prefix_bytes) !=
                  someip::Result::SUCCESS) {
      return false;
    }
  }

  return e2e.protect(message, config) == someip::Result::SUCCESS;
}

static bool validate_e2e_message(someip::Message& message, someip::e2e::E2EProtection& e2e,
                                 const someip::e2e::E2EConfig& config) {
  static constexpr size_t kHeaderSize = someip::e2e::E2EHeader::get_header_size();
  const auto& payload = message.get_payload();
  size_t strip_size = kHeaderSize;

  if (config.offset_bits == someip::e2e::E2EConfig::DEFAULT_OFFSET_BITS) {
    someip::e2e::E2EHeader header;

    if VUNLIKELY (payload.size() < kHeaderSize || !header.deserialize(payload)) {
      return false;
    }

    message.set_e2e_header(header);
  } else {
    const size_t prefix_bytes =
        static_cast<size_t>(config.offset_bits - someip::e2e::E2EConfig::DEFAULT_OFFSET_BITS) / 8U;
    strip_size = prefix_bytes + kHeaderSize;

    if VUNLIKELY (payload.size() < strip_size ||
                  message.set_e2e_profile_bytes(config.offset_bits, payload.data() + prefix_bytes, kHeaderSize,
                                                payload.data(), prefix_bytes) != someip::Result::SUCCESS) {
      return false;
    }
  }

  someip::platform::ByteBuffer actual_payload(payload.begin() + static_cast<std::ptrdiff_t>(strip_size), payload.end());
  message.set_payload(std::move(actual_payload));
  return e2e.validate(message, config) == someip::Result::SUCCESS;
}

static bool parse_json_u16(const nlohmann::ordered_json& value, uint16_t& out) {
  if (value.is_number_unsigned()) {
    const auto v = value.get<uint64_t>();

    if VUNLIKELY (v > std::numeric_limits<uint16_t>::max()) {
      return false;
    }

    out = static_cast<uint16_t>(v);
    return true;
  }

  if (value.is_number_integer()) {
    const auto v = value.get<int64_t>();

    if VUNLIKELY (v < 0 || v > std::numeric_limits<uint16_t>::max()) {
      return false;
    }

    out = static_cast<uint16_t>(v);
    return true;
  }

  if VUNLIKELY (!value.is_string()) {
    return false;
  }

  const auto& text = value.get_ref<const std::string&>();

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

  uint32_t parsed = 0;
  const auto result = std::from_chars(begin, end, parsed, base);

  if VUNLIKELY (result.ec != std::errc() || result.ptr != end || parsed > std::numeric_limits<uint16_t>::max()) {
    return false;
  }

  out = static_cast<uint16_t>(parsed);
  return true;
}

// SomeipFactory::EndpointRegistry
struct SomeipFactory::EndpointRegistry final {
  struct Entry final {
    std::string ip;
    std::weak_ptr<void> owner;
    uint64_t id{0};
    uint64_t defer_thread_id{0};
  };

  std::mutex mtx;
  ConditionVariable cv;
  uint64_t next_id{1};
  std::map<LocalEndpointKey, std::vector<Entry>> entries;

  static bool addresses_conflict(const std::string& lhs, const std::string& rhs) {
    return lhs == rhs || lhs == "0.0.0.0" || rhs == "0.0.0.0";
  }

  uint64_t acquire(const LocalEndpointKey& key, const std::string& ip, std::weak_ptr<void> owner) {
    std::lock_guard lock(mtx);
    uint64_t id = next_id++;

    if VUNLIKELY (id == 0) {
      id = next_id++;
    }

    entries[key].push_back(Entry{ip, std::move(owner), id, 0});
    return id;
  }

  void mark_deferred(const LocalEndpointKey& key, uint64_t id, uint64_t thread_id) {
    bool updated = false;

    {
      std::lock_guard lock(mtx);
      const auto iter = entries.find(key);

      if (iter != entries.end()) {
        for (auto& entry : iter->second) {
          if (entry.id == id) {
            entry.defer_thread_id = thread_id;
            updated = true;
            break;
          }
        }
      }
    }

    if (updated) {
      cv.notify_all();
    }
  }

  void release(const LocalEndpointKey& key, uint64_t id) {
    bool removed = false;

    {
      std::lock_guard lock(mtx);
      const auto iter = entries.find(key);

      if (iter != entries.end()) {
        auto& list = iter->second;

        for (size_t idx = 0; idx < list.size(); ++idx) {
          if (list[idx].id == id) {
            list[idx] = std::move(list.back());
            list.pop_back();
            removed = true;
            break;
          }
        }

        if (list.empty()) {
          entries.erase(iter);
        }
      }
    }

    if (removed) {
      cv.notify_all();
    }
  }

  void wait_for_release(const LocalEndpointKey& key, const std::string& ip) {
    const auto current_thread = Utils::get_native_thread_id();
    std::unique_lock lock(mtx);
    cv.wait(lock, [this, &key, &ip, current_thread]() {
      const auto iter = entries.find(key);

      if (iter == entries.end()) {
        return true;
      }

      for (const auto& entry : iter->second) {
        if (entry.owner.expired() && entry.defer_thread_id != current_thread && addresses_conflict(entry.ip, ip)) {
          return false;
        }
      }

      return true;
    });
  }
};

// SomeipFactory::CleanupPool
struct SomeipFactory::CleanupPool final {
  static constexpr size_t kCleanupThreads = 2U;

  std::mutex mtx;
  std::shared_ptr<ThreadPool> pool;
  std::atomic_bool stopping{false};

  ~CleanupPool() { shutdown(); }

  void enqueue(MoveFunction<void()>&& task) {
#ifdef _WIN32
    if (Utils::is_terminating()) {
      (void)::new (std::nothrow) auto(std::move(task));
      return;
    }
#endif

    if (!stopping.load(std::memory_order_acquire)) {
      std::shared_ptr<ThreadPool> active_pool;

      {
        std::lock_guard lock(mtx);

        if (!stopping.load(std::memory_order_acquire) && !pool) {
          auto created = std::make_shared<ThreadPool>(kCleanupThreads);
          created->set_name("SOMEIP-CLEANUP");
          created->set_strategy(ThreadPool::kBlockStrategy);
          pool = std::move(created);
        }

        active_pool = pool;
      }

      if (active_pool && active_pool->post_task(std::move(task))) {
        return;
      }
    }

    std::thread(std::move(task)).detach();
  }

  void shutdown() {
#ifdef _WIN32
    if (Utils::is_terminating()) {
      stopping.store(true, std::memory_order_release);
      return;
    }
#endif

    std::shared_ptr<ThreadPool> old_pool;

    {
      std::lock_guard lock(mtx);
      stopping.store(true, std::memory_order_release);
      old_pool = std::move(pool);
    }

    if (old_pool) {
      old_pool->shutdown();
    }
  }
};

// SomeipFactory::MonitorHub
struct SomeipFactory::MonitorHub final : std::enable_shared_from_this<MonitorHub> {
  struct Task final {
    uint64_t id{0};
    std::weak_ptr<SomeipClient> client;
    std::chrono::steady_clock::duration interval{};
    std::chrono::steady_clock::time_point next_run;
  };

  static constexpr uint32_t kMaxTimerSliceMs = 60000U;
  static constexpr size_t kAsyncPoolThreads = 2U;

  std::shared_ptr<CleanupPool> cleanup_pool;

  std::mutex lifecycle_mtx;
  std::shared_ptr<MessageLoop> loop;
  std::unique_ptr<Timer> wakeup_timer;
  std::atomic_bool stopping{false};

  std::mutex tasks_mtx;
  uint64_t next_id{1};
  std::vector<Task> tasks;
  size_t scan_offset{0};
  bool reschedule_posted{false};

  std::mutex async_mtx;
  std::shared_ptr<ThreadPool> async_pool;

  explicit MonitorHub(std::shared_ptr<CleanupPool> pool) : cleanup_pool(std::move(pool)) {}

  ~MonitorHub() { shutdown(); }

  [[nodiscard]] uint64_t add(std::weak_ptr<SomeipClient> client, std::chrono::steady_clock::duration interval) {
#ifdef _WIN32
    if (Utils::is_terminating()) {
      return 0;
    }
#endif

    if (stopping.load(std::memory_order_acquire)) {
      return 0;
    }

    std::shared_ptr<MessageLoop> active_loop;

    {
      std::lock_guard lock(lifecycle_mtx);

      if (stopping.load(std::memory_order_acquire)) {
        return 0;
      }

      if (!loop) {
        auto created = std::make_shared<MessageLoop>();
        created->set_name("SOMEIP-MONITOR");
        created->set_strategy(MessageLoop::kBlockStrategy);
        std::weak_ptr<MessageLoop> weak_loop(created);
        auto timer =
            std::make_unique<Timer>(created.get(), kMaxTimerSliceMs, 1, [weak = weak_from_this(), weak_loop]() {
              auto self = weak.lock();
              auto target_loop = weak_loop.lock();

              if (self && target_loop) {
                self->process_due_on_loop(*target_loop, weak_loop);
              }
            });
        created->async_run();
        loop = std::move(created);
        wakeup_timer = std::move(timer);
      }

      active_loop = loop;
    }

    uint64_t id = 0;
    bool should_wake = false;

    {
      std::lock_guard lock(tasks_mtx);

      if (stopping.load(std::memory_order_acquire)) {
        return 0;
      }

      id = next_id++;

      if VUNLIKELY (id == 0) {
        id = next_id++;
      }

      tasks.push_back(Task{id, std::move(client), interval, std::chrono::steady_clock::now() + interval});
      should_wake = !reschedule_posted;

      if (should_wake) {
        reschedule_posted = true;
      }
    }

    if (should_wake) {
      std::weak_ptr<MessageLoop> weak_loop(active_loop);
      const bool posted = active_loop->post_task([weak = weak_from_this(), weak_loop]() {
        auto self = weak.lock();
        auto target_loop = weak_loop.lock();

        if (self && target_loop) {
          self->process_due_on_loop(*target_loop, weak_loop);
        }
      });

      if (!posted) {
        std::lock_guard lock(tasks_mtx);
        reschedule_posted = false;

        if (stopping.load(std::memory_order_acquire)) {
          for (size_t idx = 0; idx < tasks.size(); ++idx) {
            if (tasks[idx].id == id) {
              tasks[idx] = std::move(tasks.back());
              tasks.pop_back();
              break;
            }
          }

          return 0;
        }
      }
    }

    return id;
  }

  void remove(uint64_t id) {
    if (id == 0) {
      return;
    }

    std::lock_guard lock(tasks_mtx);

    for (size_t idx = 0; idx < tasks.size(); ++idx) {
      if (tasks[idx].id == id) {
        tasks[idx] = std::move(tasks.back());
        tasks.pop_back();
        return;
      }
    }
  }

  [[nodiscard]] bool dispatch_async(MoveFunction<void()>&& task) {
#ifdef _WIN32
    if (Utils::is_terminating()) {
      return false;
    }
#endif

    if (stopping.load(std::memory_order_acquire)) {
      return false;
    }

    std::shared_ptr<ThreadPool> pool;

    {
      std::lock_guard lock(async_mtx);

      if (stopping.load(std::memory_order_acquire)) {
        return false;
      }

      if (!async_pool) {
        auto created = std::make_shared<ThreadPool>(kAsyncPoolThreads);
        created->set_name("SOMEIP-ASYNC");
        created->set_strategy(ThreadPool::kBlockStrategy);
        async_pool = std::move(created);
      }

      pool = async_pool;
    }

    return pool->post_task([weak = weak_from_this(), task = std::move(task)]() mutable {
      auto self = weak.lock();

      if (!self || self->stopping.load(std::memory_order_acquire)) {
        return;
      }

      task();
    });
  }

  void process_due_on_loop(MessageLoop& active_loop, const std::weak_ptr<MessageLoop>& weak_loop) {
    if (stopping.load(std::memory_order_acquire)) {
      return;
    }

    const auto now = std::chrono::steady_clock::now();
    auto earliest = std::chrono::steady_clock::time_point::max();
    std::vector<std::weak_ptr<SomeipClient>> due;

    {
      std::lock_guard lock(tasks_mtx);
      reschedule_posted = false;

      for (size_t idx = 0; idx < tasks.size();) {
        if (tasks[idx].client.expired()) {
          tasks[idx] = std::move(tasks.back());
          tasks.pop_back();
          continue;
        }

        ++idx;
      }

      if (tasks.empty()) {
        scan_offset = 0;
      } else {
        const size_t count = tasks.size();
        const size_t start = scan_offset % count;
        scan_offset = (start + 1U) % count;

        for (size_t step = 0; step < count; ++step) {
          const size_t idx = (start + step) % count;

          if (tasks[idx].next_run <= now) {
            tasks[idx].next_run = now + tasks[idx].interval;

            if (tasks[idx].next_run < earliest) {
              earliest = tasks[idx].next_run;
            }

            due.push_back(tasks[idx].client);
          } else if (tasks[idx].next_run < earliest) {
            earliest = tasks[idx].next_run;
          }
        }
      }
    }

    for (const auto& weak_client : due) {
      auto client = weak_client.lock();

      if (!client) {
        continue;
      }

      client->on_monitor_tick(*this);

      if (client.use_count() == 1 && cleanup_pool) {
        cleanup_pool->enqueue([dead = std::move(client)]() mutable { dead.reset(); });
      } else {
        client.reset();
      }

      if (stopping.load(std::memory_order_acquire)) {
        return;
      }
    }

    if (stopping.load(std::memory_order_acquire) || !wakeup_timer) {
      return;
    }

    if (earliest == std::chrono::steady_clock::time_point::max()) {
      wakeup_timer->stop();
      return;
    }

    const auto after = std::chrono::steady_clock::now();

    if (earliest <= after) {
      wakeup_timer->stop();

      if (!active_loop.post_task([weak = weak_from_this(), weak_loop]() {
            auto self = weak.lock();
            auto target_loop = weak_loop.lock();

            if (self && target_loop) {
              self->process_due_on_loop(*target_loop, weak_loop);
            }
          })) {
        wakeup_timer->set_interval(1U);
        wakeup_timer->restart();
      }

      return;
    }

    const auto remain_ms = std::chrono::duration_cast<std::chrono::milliseconds>(earliest - after).count();
    const uint32_t delay_ms = static_cast<uint32_t>(std::clamp<int64_t>(remain_ms + 1, 1, kMaxTimerSliceMs));
    wakeup_timer->stop();
    wakeup_timer->set_interval(delay_ms);
    wakeup_timer->restart();
  }

  void shutdown() {
#ifdef _WIN32
    if (Utils::is_terminating()) {
      stopping.store(true, std::memory_order_release);
      return;
    }
#endif

    std::shared_ptr<MessageLoop> old_loop;

    {
      std::lock_guard lock(lifecycle_mtx);
      stopping.store(true, std::memory_order_release);
      old_loop = std::move(loop);
    }

    if (old_loop) {
      old_loop->quit();
      old_loop->wait_for_quit();
    }

    std::unique_ptr<Timer> old_timer;

    {
      std::lock_guard lock(lifecycle_mtx);
      old_timer = std::move(wakeup_timer);
    }

    old_timer.reset();
    old_loop.reset();

    {
      std::lock_guard lock(tasks_mtx);
      tasks.clear();
      reschedule_posted = false;
    }

    std::shared_ptr<ThreadPool> old_pool;

    {
      std::lock_guard lock(async_mtx);
      old_pool = std::move(async_pool);
    }

    if (old_pool) {
      old_pool->shutdown();
    }
  }
};

// SomeipFactory
SomeipFactory::SomeipFactory()
    : endpoint_registry_(std::make_shared<EndpointRegistry>()),
      cleanup_pool_(std::make_shared<CleanupPool>()),
      monitor_hub_(std::make_shared<MonitorHub>(cleanup_pool_)) {
  Bytes::init_memory_pool();
#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
  static_cast<void>(MemoryResource::global_instance());
#endif

  if (SomeipTransport::get_thread_count() != 1) {
    VLOG_W("SomeipFactory: OpenSOMEIP does not support setting thread count.");
  }

#ifdef _WIN32
  WSADATA wsa_data{};
  static_cast<void>(WSAStartup(MAKEWORD(2, 2), &wsa_data));
#endif

  const std::string config = Utils::get_env("VLINK_SOMEIP_CFG");

  if (!config.empty()) {
    if VUNLIKELY (!load_config_file(config)) {
      CLOG_E("SomeipFactory: Failed to load VLINK_SOMEIP_CFG [%s].", config.c_str());
    }
  }
}

SomeipFactory::~SomeipFactory() {
#ifdef _WIN32
  if (Utils::is_terminating()) {
    return;
  }
#endif

  if (monitor_hub_) {
    monitor_hub_->shutdown();
  }

  if (!SomeipCallbackScope::head()) {
    std::unique_lock lock(endpoint_registry_->mtx);
    endpoint_registry_->cv.wait_for(lock, Timeout::kDefaultInterval,
                                    [this] { return endpoint_registry_->entries.empty(); });
  }

  if (cleanup_pool_) {
    cleanup_pool_->shutdown();
  }

#ifdef _WIN32
  WSACleanup();
#endif
}

// SomeipFactory::EndpointLease
SomeipFactory::EndpointLease::EndpointLease(std::shared_ptr<EndpointRegistry> registry, LocalEndpointKey key,
                                            uint64_t id)
    : registry_(std::move(registry)), key_(std::move(key)), id_(id) {}

SomeipFactory::EndpointLease::EndpointLease(EndpointLease&& other) noexcept
    : registry_(std::move(other.registry_)), key_(std::move(other.key_)), id_(std::exchange(other.id_, 0)) {}

SomeipFactory::EndpointLease& SomeipFactory::EndpointLease::operator=(EndpointLease&& other) noexcept {
  if (this != &other) {
    release();
    registry_ = std::move(other.registry_);
    key_ = std::move(other.key_);
    id_ = std::exchange(other.id_, 0);
  }

  return *this;
}

SomeipFactory::EndpointLease::~EndpointLease() { release(); }

void SomeipFactory::EndpointLease::mark_deferred(uint64_t thread_id) {
  if (registry_ && id_ != 0) {
    registry_->mark_deferred(key_, id_, thread_id);
  }
}

void SomeipFactory::EndpointLease::release() {
  if (registry_ && id_ != 0) {
    registry_->release(key_, id_);
    registry_.reset();
    id_ = 0;
  }
}

bool SomeipFactory::load_global_config_file(const std::string& filepath) { return get().load_config_file(filepath); }

std::optional<SomeipTopicMapping> SomeipFactory::lookup_topic_mapping(std::string_view topic) {
  auto& factory = get();
  std::lock_guard lock(factory.config_mtx_);

  if (factory.topic_mappings_.empty()) {
    return std::nullopt;
  }

  const auto iter = factory.topic_mappings_.find(std::string(topic));

  if (iter == factory.topic_mappings_.end()) {
    return std::nullopt;
  }

  return iter->second;
}

Transport::PropertiesMap SomeipFactory::resolve_properties(const SomeipTransport& transport,
                                                           const Transport::PropertiesMap& node_properties) const {
  static constexpr std::array<std::pair<const char*, const char*>, 15> kEnvironmentProperties{{
      {"VLINK_SOMEIP_TRANSPORT", "someip.transport"},
      {"VLINK_SOMEIP_LOCAL_IP", "someip.local_ip"},
      {"VLINK_SOMEIP_LOCAL_PORT", "someip.local_port"},
      {"VLINK_SOMEIP_REMOTE_IP", "someip.remote_ip"},
      {"VLINK_SOMEIP_REMOTE_PORT", "someip.remote_port"},
      {"VLINK_SOMEIP_CLIENT_ID", "someip.client_id"},
      {"VLINK_SOMEIP_INTERFACE_VERSION", "someip.interface_version"},
      {"VLINK_SOMEIP_SD", "someip.sd.enabled"},
      {"VLINK_SOMEIP_SD_MULTICAST_IP", "someip.sd.multicast_ip"},
      {"VLINK_SOMEIP_SD_MULTICAST_PORT", "someip.sd.multicast_port"},
      {"VLINK_SOMEIP_E2E", "someip.e2e.enabled"},
      {"VLINK_SOMEIP_E2E_DATA_ID", "someip.e2e.data_id"},
      {"VLINK_SOMEIP_E2E_CRC", "someip.e2e.crc"},
      {"VLINK_SOMEIP_E2E_CRC_TYPE", "someip.e2e.crc_type"},
      {"VLINK_SOMEIP_E2E_OFFSET_BITS", "someip.e2e.offset_bits"},
  }};

  const auto impl_type = transport.get_impl_type();
  const bool server = impl_type == kServer || impl_type == kPublisher || impl_type == kSetter;
  const std::string* node_cfg = nullptr;
  auto cfg_iter = node_properties.find("someip.cfg");

  if (cfg_iter != node_properties.end() && !cfg_iter->second.empty()) {
    node_cfg = &cfg_iter->second;
  } else {
    cfg_iter = node_properties.find("osomeip.cfg");

    if (cfg_iter != node_properties.end() && !cfg_iter->second.empty()) {
      node_cfg = &cfg_iter->second;
    }
  }

  const bool has_node_cfg = node_cfg != nullptr;

  Transport::PropertiesMap properties;
  ServiceConfig active_service_config;
  bool has_active_service_config = false;

  if (has_node_cfg) {
    ParsedConfig parsed;

    if VLIKELY (parse_config_file(*node_cfg, parsed)) {
      properties = std::move(parsed.properties);
      const auto service_iter = parsed.services.find({transport.service, transport.instance});

      if (service_iter != parsed.services.end()) {
        auto& svc = service_iter->second;

        if (!svc.transport.empty()) {
          properties["someip.transport"] = std::move(svc.transport);
        }

        if (!svc.unicast.empty()) {
          properties[server ? "someip.local_ip" : "someip.remote_ip"] = std::move(svc.unicast);
        }

        for (auto& [key, value] : svc.properties) {
          properties[key] = std::move(value);
        }

        active_service_config.unreliable_port = svc.unreliable_port;
        active_service_config.reliable_port = svc.reliable_port;
        active_service_config.magic_cookies = svc.magic_cookies;
        has_active_service_config = true;
      }
    }
  } else {
    {
      std::lock_guard lock(config_mtx_);
      properties = config_properties_;
      const auto service_iter = service_configs_.find({transport.service, transport.instance});

      if (service_iter != service_configs_.end()) {
        const auto& svc = service_iter->second;

        if (!svc.transport.empty()) {
          properties["someip.transport"] = svc.transport;
        }

        if (!svc.unicast.empty()) {
          properties[server ? "someip.local_ip" : "someip.remote_ip"] = svc.unicast;
        }

        for (const auto& [key, value] : svc.properties) {
          properties[key] = value;
        }

        active_service_config.unreliable_port = svc.unreliable_port;
        active_service_config.reliable_port = svc.reliable_port;
        active_service_config.magic_cookies = svc.magic_cookies;
        has_active_service_config = true;
      }
    }

    for (const auto& [environment, property] : kEnvironmentProperties) {
      const auto value = Utils::get_env(environment);

      if (!value.empty()) {
        properties[property] = value;
      }
    }
  }

  static constexpr std::array<const char*, 21> kKnownProperties{{
      "someip.transport",
      "someip.local_ip",
      "someip.local_port",
      "someip.remote_ip",
      "someip.remote_port",
      "someip.client_id",
      "someip.interface_version",
      "someip.tcp.magic_cookies",
      "someip.sd.enabled",
      "someip.sd.multicast_ip",
      "someip.sd.multicast_port",
      "someip.sd.ttl",
      "someip.sd.cyclic_offer_delay",
      "someip.sd.initial_delay_min",
      "someip.sd.initial_delay_max",
      "someip.sd.repetitions_base_delay",
      "someip.e2e.enabled",
      "someip.e2e.data_id",
      "someip.e2e.crc",
      "someip.e2e.crc_type",
      "someip.e2e.offset_bits",
  }};

  auto apply_property = [&properties](const std::string& key, const std::string& value) {
    std::string normalized = key;

    if (Helpers::has_startwith(key, "osomeip.")) {
      normalized = "someip." + key.substr(8);
    }

    if (Helpers::has_startwith(normalized, "someip.") &&
        std::none_of(kKnownProperties.begin(), kKnownProperties.end(),
                     [&normalized](const char* known) { return normalized == known; })) {
      CLOG_W("SomeipFactory: Unknown property [%s], ignoring.", key.c_str());
      return;
    }

    properties[normalized] = value;
  };

  if (!has_node_cfg) {
    for (const auto& entry : SomeipTransport::get_global_all_properties()) {
      apply_property(entry.first, entry.second);
    }
  }

  if (!transport.type.empty()) {
    properties["someip.transport"] = transport.type;
  }

  for (const auto& entry : node_properties) {
    if (entry.first == "someip.cfg" || entry.first == "osomeip.cfg") {
      continue;
    }

    apply_property(entry.first, entry.second);
  }

  const auto settings = make_settings(transport.service, transport.instance, server, properties,
                                      has_active_service_config ? &active_service_config : nullptr);

  Transport::PropertiesMap resolved{
      {"someip.transport", settings.use_tcp ? "tcp" : "udp"},
      {"someip.local_ip", settings.local_ip},
      {"someip.interface_version", std::to_string(settings.interface_version)},
      {"someip.sd.enabled", settings.sd_enabled ? "true" : "false"},
      {"someip.sd.multicast_ip",
       std::string(settings.sd.multicast_address.data(), settings.sd.multicast_address.size())},
      {"someip.sd.multicast_port", std::to_string(settings.sd.multicast_port)},
      {"someip.sd.ttl", std::to_string(settings.sd.ttl.count() / 1000)},
      {"someip.e2e.enabled", settings.e2e_enabled ? "true" : "false"},
  };

  if (settings.e2e_enabled) {
    resolved["someip.e2e.data_id"] = std::to_string(settings.e2e.data_id);
    resolved["someip.e2e.crc"] = settings.e2e.enable_crc ? "true" : "false";

    if (settings.e2e.enable_crc) {
      resolved["someip.e2e.crc_type"] = std::to_string(settings.e2e.crc_type);
    }

    resolved["someip.e2e.offset_bits"] = std::to_string(settings.e2e.offset_bits);
  }

  if (settings.use_tcp && settings.tcp.magic_cookie_enabled) {
    resolved["someip.tcp.magic_cookies"] = "true";
  }

  if (settings.local_port_explicit) {
    resolved["someip.local_port"] = std::to_string(settings.local_port);
  }

  if (server) {
    resolved["someip.sd.cyclic_offer_delay"] = std::to_string(settings.sd.cyclic_offer.count());
    resolved["someip.sd.initial_delay_min"] = std::to_string(settings.sd.initial_delay_min.count());
    resolved["someip.sd.initial_delay_max"] = std::to_string(settings.sd.initial_delay_max.count());
    resolved["someip.sd.repetitions_base_delay"] = std::to_string(settings.sd.repetition_base.count());
  } else {
    resolved["someip.remote_ip"] = settings.remote_ip;
    resolved["someip.remote_port"] = std::to_string(settings.remote_port);
    resolved["someip.client_id"] = std::to_string(settings.client_id);
  }

  return resolved;
}

SomeipSettings SomeipFactory::make_settings(uint16_t service, uint16_t instance, bool server,
                                            const Transport::PropertiesMap& properties) {
  return make_settings(service, instance, server, properties, nullptr);
}

std::shared_ptr<SomeipSd> SomeipFactory::acquire_sd(const someip::sd::SdConfig& config) {
  const SdDomainKey key{std::string(config.multicast_address.data(), config.multicast_address.size()),
                        config.multicast_port,
                        std::string(config.unicast_address.data(), config.unicast_address.size())};

  std::lock_guard lock(sd_mtx_);
  auto& slot = sds_[key];
  auto sd = slot.lock();

  if (!sd) {
    sd = std::make_shared<SomeipSd>(config);
    slot = sd;
  }

  return sd;
}

void SomeipFactory::wait_for_endpoint_release(bool use_tcp, const std::string& ip, uint16_t port) {
  if (port == 0 || !endpoint_registry_) {
    return;
  }

  endpoint_registry_->wait_for_release(LocalEndpointKey{use_tcp, port}, ip);
}

SomeipFactory::EndpointLease SomeipFactory::acquire_endpoint_lease(bool use_tcp, const std::string& ip, uint16_t port,
                                                                   std::weak_ptr<void> owner) {
  const LocalEndpointKey key{use_tcp, port};
  const uint64_t id = endpoint_registry_->acquire(key, ip, std::move(owner));
  return EndpointLease(endpoint_registry_, key, id);
}

std::shared_ptr<SomeipFactory::MonitorHub> SomeipFactory::monitor_hub() const { return monitor_hub_; }

std::shared_ptr<SomeipFactory::CleanupPool> SomeipFactory::cleanup_pool() const { return cleanup_pool_; }

bool SomeipFactory::parse_config_file(const std::string& filepath, ParsedConfig& out) {
  std::error_code ec;
#ifdef _WIN32
  const std::filesystem::path path(Helpers::string_to_wstring(filepath));
#else
  const std::filesystem::path path(filepath);
#endif
  const auto status = std::filesystem::status(path, ec);

  if VUNLIKELY (ec || !std::filesystem::is_regular_file(status)) {
    CLOG_E("SomeipFactory: Config file does not exist or is not a regular file [%s].", filepath.c_str());
    return false;
  }

  std::ifstream stream(path);

  if VUNLIKELY (!stream.is_open()) {
    CLOG_E("SomeipFactory: Cannot open config file [%s].", filepath.c_str());
    return false;
  }

  try {
    const auto root = nlohmann::ordered_json::parse(stream, nullptr, false);

    if VUNLIKELY (root.is_discarded() || !root.is_object()) {
      CLOG_E("SomeipFactory: Invalid JSON config [%s].", filepath.c_str());
      return false;
    }

    ParsedConfig parsed;

    const auto scalar = [](const nlohmann::ordered_json& value) {
      if (value.is_string()) {
        return value.get<std::string>();
      }

      if (value.is_boolean()) {
        return value.get<bool>() ? std::string("true") : std::string("false");
      }

      if (value.is_number_unsigned()) {
        return std::to_string(value.get<uint64_t>());
      }

      if (value.is_number_integer()) {
        return std::to_string(value.get<int64_t>());
      }

      return std::string();
    };

    const auto id = [](const nlohmann::ordered_json& value) {
      uint16_t parsed_id = 0;
      return parse_json_u16(value, parsed_id) ? parsed_id : uint16_t{0};
    };

    const auto port_value = [&id](const nlohmann::ordered_json& value) {
      if (value.is_object() && value.contains("port")) {
        return id(value["port"]);
      }

      return id(value);
    };

    if (root.contains("unicast")) {
      parsed.properties["someip.local_ip"] = scalar(root["unicast"]);
    }

    if (root.contains("applications") && root["applications"].is_array()) {
      const std::string app_name = Utils::get_app_name();

      for (const auto& app : root["applications"]) {
        if VUNLIKELY (!app.is_object() || !app.contains("id")) {
          continue;
        }

        const auto cid = scalar(app["id"]);

        if (cid.empty()) {
          continue;
        }

        if (app.contains("name") && scalar(app["name"]) == app_name) {
          parsed.properties["someip.client_id"] = cid;
          break;
        }
      }
    }

    if (root.contains("service-discovery") && root["service-discovery"].is_object()) {
      const auto& sd = root["service-discovery"];

      if (sd.contains("enable")) {
        parsed.properties["someip.sd.enabled"] = scalar(sd["enable"]);
      }

      if (sd.contains("multicast")) {
        parsed.properties["someip.sd.multicast_ip"] = scalar(sd["multicast"]);
      }

      if (sd.contains("port")) {
        parsed.properties["someip.sd.multicast_port"] = scalar(sd["port"]);
      }

      if (sd.contains("ttl")) {
        parsed.properties["someip.sd.ttl"] = scalar(sd["ttl"]);
      }

      if (sd.contains("cyclic_offer_delay")) {
        parsed.properties["someip.sd.cyclic_offer_delay"] = scalar(sd["cyclic_offer_delay"]);
      }

      if (sd.contains("initial_delay_min")) {
        parsed.properties["someip.sd.initial_delay_min"] = scalar(sd["initial_delay_min"]);
      }

      if (sd.contains("initial_delay_max")) {
        parsed.properties["someip.sd.initial_delay_max"] = scalar(sd["initial_delay_max"]);
      }

      if (sd.contains("repetitions_base_delay")) {
        parsed.properties["someip.sd.repetitions_base_delay"] = scalar(sd["repetitions_base_delay"]);
      }
    }

    if (root.contains("e2e") && root["e2e"].is_object() && root["e2e"].contains("e2e_enabled")) {
      parsed.properties["someip.e2e.enabled"] = scalar(root["e2e"]["e2e_enabled"]);
    }

    const auto apply_simple_config = [&scalar](const nlohmann::ordered_json& config, Transport::PropertiesMap& target) {
      if (config.contains("transport")) {
        target["someip.transport"] = scalar(config["transport"]);
      }

      if (config.contains("local_ip")) {
        target["someip.local_ip"] = scalar(config["local_ip"]);
      }

      if (config.contains("local_port")) {
        target["someip.local_port"] = scalar(config["local_port"]);
      }

      if (config.contains("remote_ip")) {
        target["someip.remote_ip"] = scalar(config["remote_ip"]);
      }

      if (config.contains("remote_port")) {
        target["someip.remote_port"] = scalar(config["remote_port"]);
      }

      if (config.contains("client_id")) {
        target["someip.client_id"] = scalar(config["client_id"]);
      }

      if (config.contains("interface_version")) {
        target["someip.interface_version"] = scalar(config["interface_version"]);
      }

      if (config.contains("sd") && config["sd"].is_object()) {
        const auto& sd = config["sd"];

        if (sd.contains("enabled")) {
          target["someip.sd.enabled"] = scalar(sd["enabled"]);
        }

        if (sd.contains("multicast_ip")) {
          target["someip.sd.multicast_ip"] = scalar(sd["multicast_ip"]);
        }

        if (sd.contains("multicast_port")) {
          target["someip.sd.multicast_port"] = scalar(sd["multicast_port"]);
        }

        if (sd.contains("ttl")) {
          target["someip.sd.ttl"] = scalar(sd["ttl"]);
        }

        if (sd.contains("cyclic_offer_delay")) {
          target["someip.sd.cyclic_offer_delay"] = scalar(sd["cyclic_offer_delay"]);
        }

        if (sd.contains("initial_delay_min")) {
          target["someip.sd.initial_delay_min"] = scalar(sd["initial_delay_min"]);
        }

        if (sd.contains("initial_delay_max")) {
          target["someip.sd.initial_delay_max"] = scalar(sd["initial_delay_max"]);
        }

        if (sd.contains("repetitions_base_delay")) {
          target["someip.sd.repetitions_base_delay"] = scalar(sd["repetitions_base_delay"]);
        }
      }

      if (config.contains("e2e") && config["e2e"].is_object()) {
        const auto& e2e = config["e2e"];

        if (e2e.contains("enabled")) {
          target["someip.e2e.enabled"] = scalar(e2e["enabled"]);
        }

        if (e2e.contains("data_id")) {
          target["someip.e2e.data_id"] = scalar(e2e["data_id"]);
        }

        if (e2e.contains("crc")) {
          target["someip.e2e.crc"] = scalar(e2e["crc"]);
        }

        if (e2e.contains("crc_type")) {
          target["someip.e2e.crc_type"] = scalar(e2e["crc_type"]);
        }

        if (e2e.contains("offset_bits")) {
          target["someip.e2e.offset_bits"] = scalar(e2e["offset_bits"]);
        }
      }
    };

    std::vector<std::pair<const std::string*, Transport::PropertiesMap>> mapping_entries;

    const auto parse_mappings = [&parsed, &mapping_entries, &apply_simple_config,
                                 &filepath](const nlohmann::ordered_json& config) {
      if (!config.contains("mappings")) {
        return;
      }

      const auto& mappings = config["mappings"];

      if VUNLIKELY (!mappings.is_array()) {
        CLOG_W("SomeipFactory: Ignoring non-array 'mappings' field in [%s].", filepath.c_str());
        return;
      }

      for (const auto& entry : mappings) {
        if VUNLIKELY (!entry.is_object() || !entry.contains("url") || !entry["url"].is_string() ||
                      !entry.contains("service") || !entry.contains("instance") || !entry.contains("method")) {
          CLOG_W("SomeipFactory: Ignoring incomplete mapping entry in [%s].", filepath.c_str());
          continue;
        }

        const auto& raw_url = entry["url"].get_ref<const std::string&>();
        std::string_view topic_view(raw_url);

        if (Helpers::has_startwith(raw_url, "someip://")) {
          topic_view.remove_prefix(9);
        } else if (Helpers::has_startwith(raw_url, "osomeip://")) {
          topic_view.remove_prefix(10);
        } else if (Helpers::has_startwith(raw_url, "vsomeip://")) {
          topic_view.remove_prefix(10);
        }

        if VUNLIKELY (topic_view.empty() || topic_view.find("://") != std::string_view::npos ||
                      topic_view.find_first_of("?#") != std::string_view::npos) {
          CLOG_W("SomeipFactory: Ignoring invalid mapping url [%s] in [%s].", raw_url.c_str(), filepath.c_str());
          continue;
        }

        SomeipTopicMapping mapping;

        if VUNLIKELY (!parse_json_u16(entry["service"], mapping.service) ||
                      !parse_json_u16(entry["instance"], mapping.instance) ||
                      !parse_json_u16(entry["method"], mapping.method) || mapping.service == 0 ||
                      mapping.instance == 0) {
          CLOG_W("SomeipFactory: Ignoring mapping [%s] with invalid SOME/IP IDs in [%s].", raw_url.c_str(),
                 filepath.c_str());
          continue;
        }

        bool entry_valid = true;

        if (entry.contains("groups")) {
          const auto& groups_json = entry["groups"];

          if VUNLIKELY (!groups_json.is_array()) {
            entry_valid = false;
          } else {
            for (const auto& group_elem : groups_json) {
              uint16_t group_id = 0;

              if VUNLIKELY (!parse_json_u16(group_elem, group_id)) {
                entry_valid = false;
                break;
              }

              mapping.groups.emplace(group_id);
            }
          }
        }

        if (entry_valid && entry.contains("field")) {
          if VUNLIKELY (!entry["field"].is_boolean()) {
            entry_valid = false;
          } else {
            mapping.field = entry["field"].get<bool>();
          }
        }

        if (entry_valid && entry.contains("protocol")) {
          if VUNLIKELY (!entry["protocol"].is_string()) {
            entry_valid = false;
          } else {
            const auto proto = to_lower_ascii(entry["protocol"].get_ref<const std::string&>());

            if (proto == "tcp" || proto == "udp") {
              mapping.protocol = proto;
            } else {
              entry_valid = false;
            }
          }
        }

        if VUNLIKELY (!entry_valid) {
          CLOG_W("SomeipFactory: Ignoring mapping [%s] with invalid optional fields in [%s].", raw_url.c_str(),
                 filepath.c_str());
          continue;
        }

        Transport::PropertiesMap entry_props;
        apply_simple_config(entry, entry_props);

        auto [map_iter, inserted] = parsed.mappings.insert_or_assign(std::string(topic_view), std::move(mapping));
        static_cast<void>(inserted);
        mapping_entries.emplace_back(&map_iter->first, std::move(entry_props));
      }
    };

    apply_simple_config(root, parsed.properties);

    if (root.contains("opensomeip") && root["opensomeip"].is_object()) {
      apply_simple_config(root["opensomeip"], parsed.properties);
    }

    if (root.contains("services") && root["services"].is_array()) {
      for (const auto& service : root["services"]) {
        if VUNLIKELY (!service.is_object() || !service.contains("service") || !service.contains("instance")) {
          continue;
        }

        ServiceConfig config;

        if (service.contains("unicast")) {
          config.unicast = scalar(service["unicast"]);
        }

        if (service.contains("protocol")) {
          const auto proto = to_lower_ascii(scalar(service["protocol"]));

          if (proto == "udp" || proto == "tcp" || proto == "unreliable" || proto == "reliable") {
            config.transport = proto;
          }
        }

        if (service.contains("unreliable")) {
          if (config.transport.empty()) {
            config.transport = "udp";
          }

          config.unreliable_port = port_value(service["unreliable"]);
        }

        if (service.contains("reliable")) {
          if (config.transport.empty()) {
            config.transport = "tcp";
          }

          config.reliable_port = port_value(service["reliable"]);

          if (service["reliable"].is_object() && service["reliable"].contains("enable-magic-cookies")) {
            config.magic_cookies = is_true_value(scalar(service["reliable"]["enable-magic-cookies"]));
          }
        }

        if (!config.transport.empty() && (config.unreliable_port != 0 || config.reliable_port != 0)) {
          parsed.services[{id(service["service"]), id(service["instance"])}] = std::move(config);
        }
      }
    }

    parse_mappings(root);

    if (root.contains("opensomeip") && root["opensomeip"].is_object()) {
      parse_mappings(root["opensomeip"]);
    }

    if (!mapping_entries.empty()) {
      std::unordered_set<const std::string*> seen_topics;
      seen_topics.reserve(mapping_entries.size());

      for (size_t idx = mapping_entries.size(); idx > 0; --idx) {
        auto& entry = mapping_entries[idx - 1];

        if (!seen_topics.emplace(entry.first).second || entry.second.empty()) {
          continue;
        }

        const auto& mapping = parsed.mappings.at(*entry.first);
        parsed.services[{mapping.service, mapping.instance}].properties.merge(entry.second);
      }
    }

    out = std::move(parsed);
  } catch (const nlohmann::ordered_json::exception& error) {
    CLOG_E("SomeipFactory: Invalid JSON config [%s]: %s.", filepath.c_str(), error.what());
    return false;
  }

  return true;
}

bool SomeipFactory::load_config_file(const std::string& filepath) {
  ParsedConfig parsed;

  if VUNLIKELY (!parse_config_file(filepath, parsed)) {
    return false;
  }

  std::lock_guard lock(config_mtx_);
  config_properties_ = std::move(parsed.properties);
  service_configs_ = std::move(parsed.services);
  topic_mappings_ = std::move(parsed.mappings);
  return true;
}

SomeipSettings SomeipFactory::make_settings(uint16_t service, uint16_t instance, bool server,
                                            const Transport::PropertiesMap& properties,
                                            const ServiceConfig* service_config_override) {
  SomeipSettings settings;
  const auto number = [&properties](const char* key, uint64_t fallback, uint64_t maximum) {
    const auto iter = properties.find(key);

    if (iter == properties.end() || iter->second.empty()) {
      return fallback;
    }

    const auto& value = iter->second;
    const char* begin = value.data();
    const char* end = begin + value.size();
    int base = 10;

    if (value.size() > 2 && value[0] == '0' && (value[1] == 'x' || value[1] == 'X')) {
      begin += 2;
      base = 16;
    }

    uint64_t parsed = 0;
    const auto result = std::from_chars(begin, end, parsed, base);

    if (result.ec != std::errc() || result.ptr != end || parsed > maximum) {
      CLOG_W("SomeipFactory: Invalid value [%s] for property [%s], using fallback [%" PRIu64 "].", value.c_str(), key,
             fallback);
      return fallback;
    }

    return parsed;
  };

  auto iter = properties.find("someip.transport");

  if (iter != properties.end() && !iter->second.empty()) {
    const auto transport_value = to_lower_ascii(iter->second);

    if (transport_value == "tcp" || transport_value == "reliable") {
      settings.use_tcp = true;
    } else if (transport_value == "udp" || transport_value == "unreliable") {
      settings.use_tcp = false;
    } else {
      CLOG_W("SomeipFactory: Invalid value [%s] for property [someip.transport], using fallback [udp].",
             iter->second.c_str());
    }
  }

  iter = properties.find("someip.local_ip");

  if (iter != properties.end()) {
    settings.local_ip = iter->second;
  }

  iter = properties.find("someip.remote_ip");

  if (iter != properties.end()) {
    settings.remote_ip = iter->second;
  }

  const auto available = static_cast<uint32_t>(std::numeric_limits<uint16_t>::max()) - kDefaultBasePort + 1U;
  const auto span = std::min<uint32_t>(available, kDefaultPortSpan);
  const auto offset = (static_cast<uint32_t>(service) * 31U + instance) % span;
  auto service_port = static_cast<uint16_t>(kDefaultBasePort + offset);
  bool magic_cookies = false;
  bool local_port_explicit = false;

  if (service_config_override != nullptr) {
    const auto configured_port =
        settings.use_tcp ? service_config_override->reliable_port : service_config_override->unreliable_port;

    if (configured_port != 0) {
      service_port = configured_port;
      local_port_explicit = server;
    }

    magic_cookies = service_config_override->magic_cookies;
  }

  const auto mc_iter = properties.find("someip.tcp.magic_cookies");

  if (mc_iter != properties.end()) {
    magic_cookies = is_true_value(mc_iter->second);
  }

  const auto configured_local_port =
      static_cast<uint16_t>(number("someip.local_port", 0, std::numeric_limits<uint16_t>::max()));

  if (configured_local_port != 0) {
    settings.local_port = configured_local_port;
    local_port_explicit = true;
  } else {
    settings.local_port = server ? service_port : 0;
  }

  settings.local_port_explicit = local_port_explicit;
  settings.remote_port =
      static_cast<uint16_t>(number("someip.remote_port", service_port, std::numeric_limits<uint16_t>::max()));

  if (settings.remote_port == 0) {
    settings.remote_port = service_port;
  }

  const auto process_client_id = static_cast<uint16_t>(static_cast<uint16_t>(Utils::get_pid()) | 1U);
  settings.client_id =
      static_cast<uint16_t>(number("someip.client_id", process_client_id, std::numeric_limits<uint16_t>::max()));

  if (settings.client_id == 0) {
    settings.client_id = process_client_id;
  }

  settings.interface_version = static_cast<uint8_t>(number("someip.interface_version", 0, 0xFF));

  iter = properties.find("someip.sd.enabled");

  if (iter != properties.end()) {
    settings.sd_enabled = is_true_value(iter->second);
  }

  settings.sd.multicast_address = "224.224.224.245";
  iter = properties.find("someip.sd.multicast_ip");

  if (iter != properties.end()) {
    settings.sd.multicast_address = iter->second;
  }

  settings.sd.multicast_port = static_cast<uint16_t>(
      number("someip.sd.multicast_port", settings.sd.multicast_port, std::numeric_limits<uint16_t>::max()));
  settings.sd.unicast_address = settings.local_ip;

  const auto sd_ttl_seconds = number("someip.sd.ttl", static_cast<uint64_t>(settings.sd.ttl.count() / 1000), 0xFFFFFFU);

  if (sd_ttl_seconds > 0) {
    settings.sd.ttl = std::chrono::milliseconds(sd_ttl_seconds * 1000U);
  }

  const auto sd_cyclic_ms =
      number("someip.sd.cyclic_offer_delay", static_cast<uint64_t>(settings.sd.cyclic_offer.count()), 3600000U);
  settings.sd.cyclic_offer = std::chrono::milliseconds(sd_cyclic_ms);

  const auto sd_init_min_ms =
      number("someip.sd.initial_delay_min", static_cast<uint64_t>(settings.sd.initial_delay_min.count()), 60000U);
  const auto sd_init_max_ms =
      number("someip.sd.initial_delay_max", static_cast<uint64_t>(settings.sd.initial_delay_max.count()), 60000U);
  settings.sd.initial_delay_min = std::chrono::milliseconds(sd_init_min_ms);
  settings.sd.initial_delay_max = std::chrono::milliseconds(std::max(sd_init_min_ms, sd_init_max_ms));
  settings.sd.initial_delay = settings.sd.initial_delay_max;

  const auto sd_rep_base_ms =
      number("someip.sd.repetitions_base_delay", static_cast<uint64_t>(settings.sd.repetition_base.count()), 60000U);
  settings.sd.repetition_base = std::chrono::milliseconds(sd_rep_base_ms);

  const someip::transport::Endpoint sd_endpoint(settings.sd.multicast_address, settings.sd.multicast_port,
                                                someip::transport::TransportProtocol::UDP);

  if VUNLIKELY (settings.sd_enabled && (!sd_endpoint.is_ipv4() || !sd_endpoint.is_multicast())) {
    VLOG_E("SomeipFactory: OpenSOMEIP SD requires a valid IPv4 multicast endpoint.");
    settings.sd_enabled = false;
  }

  iter = properties.find("someip.e2e.enabled");

  if (iter != properties.end()) {
    settings.e2e_enabled = is_true_value(iter->second);
  }

  settings.e2e.data_id =
      static_cast<uint16_t>(number("someip.e2e.data_id", service, std::numeric_limits<uint16_t>::max()));

  iter = properties.find("someip.e2e.crc");

  if (iter != properties.end() && !iter->second.empty()) {
    if (!parse_bool_value(iter->second, settings.e2e.enable_crc)) {
      CLOG_W("SomeipFactory: Invalid value [%s] for property [someip.e2e.crc], using fallback [%s].",
             iter->second.c_str(), settings.e2e.enable_crc ? "true" : "false");
    }
  }

  iter = properties.find("someip.e2e.crc_type");

  if (iter != properties.end() && !iter->second.empty()) {
    if (!parse_e2e_crc_type(iter->second, settings.e2e.crc_type)) {
      CLOG_W("SomeipFactory: Invalid value [%s] for property [someip.e2e.crc_type], using fallback [%u].",
             iter->second.c_str(), static_cast<unsigned>(settings.e2e.crc_type));
    }
  }

  settings.e2e.enable_counter = false;
  settings.e2e.enable_freshness = false;

  const uint64_t max_offset_bits =
      static_cast<uint64_t>(someip::e2e::E2EConfig::DEFAULT_OFFSET_BITS) + someip::e2e::MAX_E2E_PREFIX_SIZE * 8U;
  const auto offset_bits =
      number("someip.e2e.offset_bits", someip::e2e::E2EConfig::DEFAULT_OFFSET_BITS, max_offset_bits);

  if (offset_bits >= someip::e2e::E2EConfig::DEFAULT_OFFSET_BITS && (offset_bits % 8U) == 0U) {
    settings.e2e.offset_bits = static_cast<uint32_t>(offset_bits);
  } else {
    CLOG_W("SomeipFactory: Invalid value [%" PRIu64 "] for property [someip.e2e.offset_bits], using fallback [%u].",
           offset_bits, someip::e2e::E2EConfig::DEFAULT_OFFSET_BITS);
  }

  size_t e2e_overhead = 0;

  if (settings.e2e_enabled) {
    static std::once_flag e2e_profile_flag;
    std::call_once(e2e_profile_flag, someip::e2e::initialize_basic_profile);
    const size_t e2e_prefix_size =
        static_cast<size_t>(settings.e2e.offset_bits - someip::e2e::E2EConfig::DEFAULT_OFFSET_BITS) / 8U;
    e2e_overhead = e2e_prefix_size + someip::e2e::E2EHeader::get_header_size();
  }

  if (settings.use_tcp) {
#ifndef _WIN32
    static std::once_flag sigpipe_flag;
    std::call_once(sigpipe_flag, [] { std::signal(SIGPIPE, SIG_IGN); });
#endif
  }

  constexpr size_t kTcpWireHeaderOverhead = 8;
  const size_t tcp_wire_payload_cap = someip::transport::TcpTransport::MAX_MESSAGE_SIZE > kTcpWireHeaderOverhead
                                          ? someip::transport::TcpTransport::MAX_MESSAGE_SIZE - kTcpWireHeaderOverhead
                                          : 0;
  const size_t header_size = someip::Message::get_header_size() + e2e_overhead;
  size_t message_limit = kMaxUdpPayload;

  if (settings.use_tcp) {
    message_limit = std::min(settings.tcp.max_receive_buffer,
                             someip::transport::TcpTransport::MAX_MESSAGE_SIZE + kTcpWireHeaderOverhead);
  } else if (settings.e2e_enabled) {
    message_limit = settings.udp.max_message_size;
  } else if (settings.udp.enable_tp) {
    message_limit = header_size + std::min<size_t>(settings.udp.tp_config.max_message_size, tcp_wire_payload_cap);
  }

  settings.max_payload_size = message_limit > header_size ? message_limit - header_size : 0;
  settings.tcp.magic_cookie_enabled = magic_cookies;

  return settings;
}

// SomeipServer
SomeipServer::SomeipServer(const SomeipID& id) : cleanup_pool_(SomeipFactory::get().cleanup_pool()) {
  service_id_ = std::get<1>(id);
  instance_id_ = std::get<2>(id);
  settings_ = SomeipFactory::make_settings(service_id_, instance_id_, true, std::get<3>(id));
  static_cast<void>(create_transport(settings_.local_port));
}

SomeipServer::~SomeipServer() {
  if (transport_) {
    transport_->set_listener(nullptr);
  }

  const auto current_thread = Utils::get_native_thread_id();
  const bool defer_sd =
      sd_ && (sd_->is_dispatch_thread() || sd_thread_id_.load(std::memory_order_acquire) == current_thread);
  const bool defer_transport = transport_ && (SomeipCallbackScope::contains(this) ||
                                              receive_thread_id_.load(std::memory_order_acquire) == current_thread);

  if (!defer_sd && sd_) {
    sd_->unregister_server(service_id_, instance_id_, this);
    sd_.reset();
  }

  if (!defer_transport && transport_) {
    static_cast<void>(transport_->stop());
    transport_.reset();
  }

  if (defer_sd || defer_transport) {
    endpoint_lease_.mark_deferred(current_thread);

    cleanup_pool_->enqueue([service = service_id_, instance = instance_id_, raw = this,
                            lease = std::move(endpoint_lease_), sd = std::move(sd_),
                            transport = std::move(transport_)]() mutable {
      if (sd) {
        sd->unregister_server(service, instance, raw);
        sd.reset();
      }

      if (transport) {
        static_cast<void>(transport->stop());
        transport.reset();
      }

      lease.release();
    });
  } else {
    endpoint_lease_.release();
  }
}

std::any SomeipServer::get_native_handle() const { return transport_.get(); }

void SomeipServer::start() {
  if (has_started_.load(std::memory_order_acquire)) {
    return;
  }

  std::lock_guard start_lock(start_mtx_);

  if (has_started_.load(std::memory_order_relaxed)) {
    return;
  }

  if (settings_.local_port != 0) {
    SomeipFactory::get().wait_for_endpoint_release(settings_.use_tcp, settings_.local_ip, settings_.local_port);
  }

  bool started = start_transport(settings_.local_port);

  if VUNLIKELY (!started && settings_.sd_enabled && !settings_.local_port_explicit && settings_.local_port != 0) {
    CLOG_W("SomeipServer: Failed to bind default port [%u] for service [0x%04x/0x%04x], using ephemeral port.",
           static_cast<unsigned>(settings_.local_port), static_cast<unsigned>(service_id_),
           static_cast<unsigned>(instance_id_));

    if (create_transport(0)) {
      started = start_transport(0);
    }
  }

  if VUNLIKELY (!started) {
    CLOG_E("SomeipServer: Failed to start service [0x%04x/0x%04x].", static_cast<unsigned>(service_id_),
           static_cast<unsigned>(instance_id_));
    return;
  }

  settings_.local_port = transport_->get_local_endpoint().get_port();

  if (settings_.local_port != 0) {
    endpoint_lease_ = SomeipFactory::get().acquire_endpoint_lease(settings_.use_tcp, settings_.local_ip,
                                                                  settings_.local_port, weak_from_this());
  }

  if (settings_.sd_enabled) {
    sd_ = SomeipFactory::get().acquire_sd(settings_.sd);

    someip::sd::ServiceInstance instance(service_id_, instance_id_, settings_.interface_version, 0);
    instance.protocol = settings_.use_tcp ? 0x06 : 0x11;
    instance.ttl_seconds = static_cast<uint32_t>(settings_.sd.ttl.count() / 1000);

    const auto local_endpoint = transport_->get_local_endpoint();
    const std::string address(local_endpoint.get_address().data(), local_endpoint.get_address().size());
    const auto endpoint = address + ":" + std::to_string(local_endpoint.get_port());

    if VUNLIKELY (!sd_ || !sd_->register_server(service_id_, instance_id_, instance, endpoint, settings_.sd, this,
                                                weak_from_this())) {
      VLOG_E("SomeipServer: Failed to offer service through OpenSOMEIP SD.");
      sd_.reset();
    }
  }

  has_started_.store(true, std::memory_order_release);
}

void SomeipServer::offer_event(uint16_t event, const SomeipTransport::Groups& groups, bool field) {
  std::lock_guard lock(mtx_);

  auto& info = events_[event];

  for (const auto group : groups) {
    ++info.group_ref_counts[group];
  }

  if (field && ++info.field_references == 1) {
    info.field_send_mtx = std::make_shared<std::mutex>();
  }

  ++info.references;
}

void SomeipServer::stop_offer_event(uint16_t event, const SomeipTransport::Groups& groups, bool field) {
  std::lock_guard lock(mtx_);
  const auto iter = events_.find(event);

  if (iter == events_.end()) {
    return;
  }

  auto& info = iter->second;

  for (const auto group : groups) {
    const auto group_iter = info.group_ref_counts.find(group);

    if (group_iter != info.group_ref_counts.end() && --group_iter->second == 0) {
      info.group_ref_counts.erase(group_iter);
    }
  }

  if (field && info.field_references != 0) {
    --info.field_references;

    if (info.field_references == 0) {
      info.cached_payload.clear();
      info.has_cached_payload = false;
      info.field_send_mtx.reset();
    }
  }

  if (info.references <= 1) {
    events_.erase(iter);
  } else {
    --info.references;
  }
}

bool SomeipServer::publish(uint16_t event, const Bytes& msg_data, bool field) {
  if (!field) {
    return publish_event(event, msg_data, nullptr);
  }

  std::shared_ptr<std::mutex> field_mtx;

  {
    std::lock_guard lock(mtx_);
    const auto iter = events_.find(event);

    if VUNLIKELY (iter == events_.end() || !iter->second.field_send_mtx) {
      return false;
    }

    field_mtx = iter->second.field_send_mtx;
  }

  return send_field(*field_mtx,
                    [this, event, &msg_data, &field_mtx]() { return publish_event(event, msg_data, field_mtx.get()); });
}

bool SomeipServer::has_subscribers(const SomeipTransport::Groups& groups) {
  const bool check_ttl = settings_.sd_enabled && !settings_.use_tcp && settings_.sd.ttl.count() > 0;
  const auto now = check_ttl ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  bool active = false;

  std::lock_guard lock(mtx_);

  for (const auto group : groups) {
    const auto iter = subscribers_.find(group);

    if (iter == subscribers_.end() || iter->second.empty()) {
      continue;
    }

    if (!check_ttl) {
      return true;
    }

    for (auto sub_iter = iter->second.begin(); sub_iter != iter->second.end();) {
      if VUNLIKELY (sub_iter->second <= now) {
        sub_iter = iter->second.erase(sub_iter);
      } else {
        active = true;
        ++sub_iter;
      }
    }

    if VUNLIKELY (iter->second.empty()) {
      subscribers_.erase(iter);
    }
  }

  return active;
}

void SomeipServer::on_sd_subscription(uint16_t group, const someip::transport::Endpoint& subscriber,
                                      someip::sd::InitialDataDelivery initial_data) {
  sd_thread_id_.store(Utils::get_native_thread_id(), std::memory_order_release);

  if VUNLIKELY (!subscriber.is_ipv4() || subscriber.get_port() == 0 ||
                subscriber.get_port() == settings_.sd.multicast_port) {
    return;
  }

  const auto expected_proto =
      settings_.use_tcp ? someip::transport::TransportProtocol::TCP : someip::transport::TransportProtocol::UDP;
  const someip::transport::Endpoint target_endpoint(subscriber.get_address(), subscriber.get_port(), expected_proto);
  const bool send_initial = initial_data != someip::sd::InitialDataDelivery::SUPPRESSED;
  const bool force_initial = initial_data == someip::sd::InitialDataDelivery::REQUESTED;
  update_subscriber(target_endpoint, SomeipTransport::Groups{group}, true, send_initial, force_initial);
}

void SomeipServer::on_sd_subscription_ttl(uint16_t group, const someip::transport::Endpoint& subscriber,
                                          uint32_t ttl_seconds) {
  sd_thread_id_.store(Utils::get_native_thread_id(), std::memory_order_release);

  if (!settings_.sd_enabled || ttl_seconds == 0) {
    return;
  }

  if VUNLIKELY (!subscriber.is_ipv4() || subscriber.get_port() == 0 ||
                subscriber.get_port() == settings_.sd.multicast_port) {
    return;
  }

  const auto proto =
      settings_.use_tcp ? someip::transport::TransportProtocol::TCP : someip::transport::TransportProtocol::UDP;

  if VUNLIKELY (subscriber.get_protocol() != proto) {
    return;
  }

  const auto expiry = ttl_seconds == 0xFFFFFFU ? std::chrono::steady_clock::time_point::max()
                                               : (std::chrono::steady_clock::now() + std::chrono::seconds(ttl_seconds));

  std::lock_guard lock(mtx_);

  if (settings_.use_tcp) {
    const auto pending = pending_tcp_groups_.find({subscriber, group});

    if VUNLIKELY (pending != pending_tcp_groups_.end()) {
      pending->second.expiry = expiry;
    }

    return;
  }

  const auto group_iter = subscribers_.find(group);

  if VUNLIKELY (group_iter == subscribers_.end()) {
    return;
  }

  const auto ep_iter = group_iter->second.find(subscriber);

  if VLIKELY (ep_iter != group_iter->second.end()) {
    ep_iter->second = expiry;
  }
}

void SomeipServer::on_sd_unsubscription(uint16_t group, const someip::transport::Endpoint& subscriber) {
  sd_thread_id_.store(Utils::get_native_thread_id(), std::memory_order_release);

  if VUNLIKELY (!subscriber.is_ipv4() || subscriber.get_port() == 0 ||
                subscriber.get_port() == settings_.sd.multicast_port) {
    return;
  }

  const auto expected_proto =
      settings_.use_tcp ? someip::transport::TransportProtocol::TCP : someip::transport::TransportProtocol::UDP;

  if VUNLIKELY (subscriber.get_protocol() != expected_proto) {
    return;
  }

  update_subscriber(subscriber, SomeipTransport::Groups{group}, false, false);
}

bool SomeipServer::create_transport(uint16_t port) {
  const auto protocol =
      settings_.use_tcp ? someip::transport::TransportProtocol::TCP : someip::transport::TransportProtocol::UDP;
  const someip::transport::Endpoint local_endpoint(settings_.local_ip, port, protocol);

  if VUNLIKELY (!local_endpoint.is_ipv4()) {
    VLOG_E("SomeipServer: OpenSOMEIP transport requires an IPv4 local endpoint.");
    return false;
  }

  if (transport_) {
    transport_->set_listener(nullptr);
    static_cast<void>(transport_->stop());
    transport_.reset();
  }

  if (settings_.use_tcp) {
    transport_ = std::make_unique<someip::transport::TcpTransport>(settings_.tcp);
  } else {
    transport_ = std::make_unique<someip::transport::UdpTransport>(local_endpoint, settings_.udp);
  }

  transport_->set_listener(this);
  return true;
}

bool SomeipServer::start_transport(uint16_t port) {
  if VUNLIKELY (!transport_) {
    return false;
  }

  if (settings_.use_tcp) {
    const someip::transport::Endpoint local_endpoint(settings_.local_ip, port,
                                                     someip::transport::TransportProtocol::TCP);
    auto* transport = static_cast<someip::transport::TcpTransport*>(transport_.get());

    if VUNLIKELY (transport->initialize(local_endpoint) != someip::Result::SUCCESS ||
                  transport->enable_server_mode(static_cast<int>(settings_.tcp.max_connections)) !=
                      someip::Result::SUCCESS) {
      return false;
    }
  }

  return transport_->start() == someip::Result::SUCCESS;
}

std::optional<someip::Message> SomeipServer::process_request(NodeImpl* impl, const someip::Message& received,
                                                             const NodeImpl::ReqRespCallback& callback) const {
  const auto& payload = received.get_payload();
  const Bytes request = Bytes::shallow_copy(payload.data(), payload.size());

  if (static_cast<ServerImpl*>(impl)->is_resp_type && received.get_message_type() == someip::MessageType::REQUEST) {
    Bytes response_data;
    callback(0, request, &response_data);

    if VUNLIKELY (response_data.size() > settings_.max_payload_size) {
      VLOG_E(*impl->get_target_transport<SomeipTransport>(),
             "SOME/IP response payload exceeds the configured OpenSOMEIP transport limit.");

      someip::Message error_resp(received.get_message_id(), received.get_request_id(), someip::MessageType::ERROR,
                                 someip::ReturnCode::E_NOT_OK);
      error_resp.set_interface_version(settings_.interface_version);
      return error_resp;
    }

    someip::Message response(received.get_message_id(), received.get_request_id(), someip::MessageType::RESPONSE,
                             someip::ReturnCode::E_OK);
    response.set_interface_version(settings_.interface_version);
    response.set_payload(response_data.data(), response_data.size());
    return response;
  }

  callback(0, request, nullptr);
  return std::nullopt;
}

template <typename F>
bool SomeipServer::send_field(std::mutex& field_mtx, F&& send) {
  bool changed = false;
  bool success;

  {
    std::lock_guard lock(field_mtx);
    SomeipCallbackScope scope(this, &changed);
    success = send();
  }

  if (changed) {
    notify_subscriber_change();
  }

  return success;
}

bool SomeipServer::publish_event(uint16_t event, const Bytes& msg_data, const std::mutex* field_mtx) {
  if VUNLIKELY (msg_data.size() > settings_.max_payload_size) {
    VLOG_E("SomeipServer: Payload exceeds the configured OpenSOMEIP transport limit.");
    return false;
  }

  if VUNLIKELY (!transport_) {
    return false;
  }

  std::vector<someip::transport::Endpoint> targets;
  bool single_group = false;
  bool expired = false;
  const bool check_ttl = settings_.sd_enabled && !settings_.use_tcp && settings_.sd.ttl.count() > 0;
  const auto now = check_ttl ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

  {
    std::lock_guard lock(mtx_);
    auto event_iter = events_.find(event);

    if VUNLIKELY (event_iter == events_.end() || (field_mtx && event_iter->second.field_send_mtx.get() != field_mtx)) {
      return false;
    }

    if (field_mtx) {
      if (msg_data.empty()) {
        event_iter->second.cached_payload.clear();
      } else {
        event_iter->second.cached_payload.assign(msg_data.data(), msg_data.data() + msg_data.size());
      }

      event_iter->second.has_cached_payload = true;
    }

    single_group = event_iter->second.group_ref_counts.size() == 1;

    for (const auto& entry : event_iter->second.group_ref_counts) {
      const auto subscribers = subscribers_.find(entry.first);

      if VLIKELY (subscribers != subscribers_.end()) {
        if (targets.empty()) {
          targets.reserve(subscribers->second.size());
        }

        for (auto sub_iter = subscribers->second.begin(); sub_iter != subscribers->second.end();) {
          if VUNLIKELY (check_ttl && sub_iter->second <= now) {
            sub_iter = subscribers->second.erase(sub_iter);
            expired = true;
          } else {
            targets.emplace_back(sub_iter->first);
            ++sub_iter;
          }
        }

        if VUNLIKELY (subscribers->second.empty()) {
          subscribers_.erase(subscribers);
        }
      }
    }
  }

  if VUNLIKELY (expired) {
    notify_subscriber_change();
  }

  if VUNLIKELY (targets.empty()) {
    return true;
  }

  if (!single_group && targets.size() > 1) {
    std::sort(targets.begin(), targets.end());
    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
  }

  uint16_t session = next_session_id_.fetch_add(1, std::memory_order_relaxed);

  if VUNLIKELY (session == 0) {
    session = next_session_id_.fetch_add(1, std::memory_order_relaxed);
  }

  someip::Message message({service_id_, event}, {0, session}, someip::MessageType::NOTIFICATION,
                          someip::ReturnCode::E_OK);
  message.set_interface_version(settings_.interface_version);
  message.set_payload(msg_data.data(), msg_data.size());

  if VUNLIKELY (settings_.e2e_enabled && !protect_e2e_message(message, e2e_, settings_.e2e)) {
    VLOG_E("SomeipServer: OpenSOMEIP E2E protection failed.");
    return false;
  }

  std::unique_lock send_lock(send_mtx_, std::defer_lock);

  if (!settings_.use_tcp && settings_.udp.enable_tp) {
    const size_t tp_limit = settings_.udp.max_message_size > 0 ? settings_.udp.max_message_size
                                                               : settings_.udp.tp_config.max_single_datagram_size;

    if (message.get_total_size() > tp_limit) {
      send_lock.lock();
    }
  }

  bool success = true;

  for (const auto& endpoint : targets) {
    success = (transport_->send_message(message, endpoint) == someip::Result::SUCCESS) && success;
  }

  return success;
}

bool SomeipServer::send_message(someip::Message& message, const someip::transport::Endpoint& endpoint) {
  if VUNLIKELY (!transport_) {
    return false;
  }

  if VUNLIKELY (settings_.e2e_enabled && !protect_e2e_message(message, e2e_, settings_.e2e)) {
    VLOG_E("SomeipServer: OpenSOMEIP E2E protection failed.");
    return false;
  }

  bool success = false;

  {
    std::unique_lock send_lock(send_mtx_, std::defer_lock);

    if (!settings_.use_tcp && settings_.udp.enable_tp) {
      const size_t tp_limit = settings_.udp.max_message_size > 0 ? settings_.udp.max_message_size
                                                                 : settings_.udp.tp_config.max_single_datagram_size;

      if (message.get_total_size() > tp_limit) {
        send_lock.lock();
      }
    }

    success = transport_->send_message(message, endpoint) == someip::Result::SUCCESS;
  }

  if (settings_.e2e_enabled) {
    message.clear_e2e_header();
  }

  return success;
}

void SomeipServer::handle_control(const someip::Message& message, const someip::transport::Endpoint& sender) {
  const auto& payload = message.get_payload();
  const auto operation = payload[kControlMagic.size()];

  SomeipTransport::Groups groups;

  for (size_t offset = kControlHeaderSize; offset + 1 < payload.size(); offset += 2) {
    groups.emplace(static_cast<uint16_t>((static_cast<uint16_t>(payload[offset]) << 8U) | payload[offset + 1]));
  }

  if (operation == kControlSubscribe || operation == kControlUnsubscribe) {
    const bool subscribed = operation == kControlSubscribe;
    update_subscriber(sender, groups, subscribed, subscribed, subscribed);
  } else if (operation == kControlDisconnect) {
    on_connection_lost(sender);
  } else if (operation != kControlProbe) {
    return;
  }

  if (message.get_message_type() == someip::MessageType::REQUEST) {
    someip::Message response(message.get_message_id(), message.get_request_id(), someip::MessageType::RESPONSE,
                             someip::ReturnCode::E_OK);
    response.set_interface_version(settings_.interface_version);
    response.set_payload(encode_control(operation, {}));
    static_cast<void>(send_message(response, sender));
  }
}

void SomeipServer::update_subscriber(const someip::transport::Endpoint& endpoint, const SomeipTransport::Groups& groups,
                                     bool subscribed, bool send_initial_data, bool force_initial_data) {
  std::vector<std::pair<uint16_t, std::shared_ptr<std::mutex>>> cached_fields;
  SomeipTransport::Groups initial_groups;
  const bool track_ttl = subscribed && settings_.sd_enabled && !settings_.use_tcp && settings_.sd.ttl.count() > 0;
  const auto now = track_ttl ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  const auto expiry = track_ttl ? (now + settings_.sd.ttl) : std::chrono::steady_clock::time_point::max();
  bool changed = false;

  {
    std::lock_guard lock(mtx_);

    const auto subscribe = [this, &endpoint, expiry, track_ttl, now, &changed, &initial_groups](
                               uint16_t group, bool initial, bool force) {
      auto& endpoints = subscribers_[group];
      const auto [iter, inserted] = endpoints.emplace(endpoint, expiry);
      const bool added = inserted || (track_ttl && iter->second <= now);
      iter->second = expiry;
      changed = changed || added;

      if (initial && (added || force)) {
        initial_groups.emplace(group);
      }
    };

    if (settings_.use_tcp && settings_.sd_enabled) {
      if (subscribed) {
        const auto tcp_now = std::chrono::steady_clock::now();
        const bool connected =
            static_cast<someip::transport::TcpTransport*>(transport_.get())->is_peer_connected(endpoint);

        for (auto iter = pending_tcp_groups_.begin(); iter != pending_tcp_groups_.end();) {
          if (iter->second.expiry <= tcp_now) {
            iter = pending_tcp_groups_.erase(iter);
          } else if (connected && iter->first.first == endpoint) {
            subscribe(iter->first.second, iter->second.initial, false);
            iter = pending_tcp_groups_.erase(iter);
          } else {
            ++iter;
          }
        }

        if VUNLIKELY (!connected) {
          for (auto group : groups) {
            const PendingSubscription pending{tcp_now + settings_.sd.ttl, send_initial_data};
            const auto iter = pending_tcp_groups_.try_emplace({endpoint, group}, pending).first;

            if (force_initial_data) {
              iter->second.initial = true;
            }
          }

          return;
        }
      } else {
        for (auto group : groups) {
          pending_tcp_groups_.erase({endpoint, group});
        }
      }
    }

    for (auto group : groups) {
      if (subscribed) {
        subscribe(group, send_initial_data, force_initial_data);
      } else {
        const auto iter = subscribers_.find(group);

        if (iter != subscribers_.end()) {
          changed = iter->second.erase(endpoint) != 0 || changed;

          if (iter->second.empty()) {
            subscribers_.erase(iter);
          }
        }
      }
    }

    if (!initial_groups.empty()) {
      for (const auto& [event, info] : events_) {
        const bool shares_group =
            std::any_of(info.group_ref_counts.begin(), info.group_ref_counts.end(),
                        [&initial_groups](const auto& entry) { return initial_groups.count(entry.first) != 0; });

        if (info.has_cached_payload && shares_group) {
          cached_fields.emplace_back(event, info.field_send_mtx);
        }
      }
    }
  }

  for (const auto& cached : cached_fields) {
    send_field(*cached.second, [this, &cached, &endpoint]() {
      const auto& [event, field_mtx] = cached;
      someip::platform::ByteBuffer payload;

      {
        std::lock_guard lock(mtx_);
        const auto iter = events_.find(event);

        if VUNLIKELY (iter == events_.end() || iter->second.field_send_mtx != field_mtx) {
          return true;
        }

        const auto delivery_time = std::chrono::steady_clock::now();
        const auto active = std::any_of(iter->second.group_ref_counts.begin(), iter->second.group_ref_counts.end(),
                                        [this, &endpoint, delivery_time](const auto& entry) {
                                          const auto group = subscribers_.find(entry.first);

                                          if (group == subscribers_.end()) {
                                            return false;
                                          }

                                          const auto peer = group->second.find(endpoint);
                                          return peer != group->second.end() && peer->second > delivery_time;
                                        });

        if (!active) {
          return true;
        }

        payload = iter->second.cached_payload;
      }

      uint16_t session = next_session_id_.fetch_add(1, std::memory_order_relaxed);

      if VUNLIKELY (session == 0) {
        session = next_session_id_.fetch_add(1, std::memory_order_relaxed);
      }

      someip::Message notification({service_id_, event}, {0, session}, someip::MessageType::NOTIFICATION,
                                   someip::ReturnCode::E_OK);
      notification.set_interface_version(settings_.interface_version);
      notification.set_payload(std::move(payload));
      return send_message(notification, endpoint);
    });
  }

  if (changed) {
    notify_subscriber_change();
  }
}

void SomeipServer::notify_subscriber_change() {
  for (const auto* scope = SomeipCallbackScope::head(); scope != nullptr; scope = scope->prev) {
    if (scope->target == this && scope->subscriber_change) {
      *scope->subscriber_change = true;
      return;
    }
  }

  auto keep_alive = shared_from_this();

  traverse_sub_connect_callback([this](NodeImpl* impl, const auto& callback) {
    const auto* conf = impl->get_target_transport<SomeipTransport>();
    callback(has_subscribers(conf->groups));
  });
}

void SomeipServer::on_message_received(someip::MessagePtr message, const someip::transport::Endpoint& sender) {
  SomeipCallbackScope callback_scope(this);
  auto keep_alive = weak_from_this().lock();

  if VUNLIKELY (!keep_alive) {
    return;
  }

  static thread_local const uint64_t kThreadId = Utils::get_native_thread_id();

  if VUNLIKELY (receive_thread_id_.load(std::memory_order_relaxed) != kThreadId) {
    receive_thread_id_.store(kThreadId, std::memory_order_release);
  }

  if VUNLIKELY (!message) {
    return;
  }

  const auto* received = message.get();

  auto send_error = [this, received, &sender](someip::ReturnCode code, uint8_t iface_version) {
    if VUNLIKELY (received->get_message_type() != someip::MessageType::REQUEST ||
                  received->get_return_code() != someip::ReturnCode::E_OK || is_control_message(*received)) {
      return;
    }

    someip::Message error_resp(received->get_message_id(), received->get_request_id(), someip::MessageType::ERROR,
                               code);
    error_resp.set_interface_version(iface_version);
    static_cast<void>(send_message(error_resp, sender));
  };

  if VUNLIKELY (received->get_service_id() != service_id_) {
    if (!settings_.e2e_enabled) {
      send_error(someip::ReturnCode::E_UNKNOWN_SERVICE, received->get_interface_version());
    }

    return;
  }

  if VUNLIKELY (received->get_interface_version() != settings_.interface_version) {
    if (!settings_.e2e_enabled) {
      send_error(someip::ReturnCode::E_WRONG_INTERFACE_VERSION, received->get_interface_version());
    }

    return;
  }

  if VUNLIKELY (!received->is_request() || received->get_return_code() != someip::ReturnCode::E_OK) {
    return;
  }

  if (settings_.e2e_enabled) {
    if VUNLIKELY (!validate_e2e_message(*message, e2e_, settings_.e2e)) {
      VLOG_E("SomeipServer: Rejected a message that failed OpenSOMEIP E2E validation.");
      return;
    }
  }

  if VUNLIKELY (is_control_message(*received)) {
    handle_control(*received, sender);
    return;
  }

  std::optional<someip::Message> pending_response;
  NodeImpl* owner = nullptr;
  uint64_t owner_token = 0U;
  NodeImpl::LoopGatePtr loop_gate;
  MessageLoop* message_loop = nullptr;
  bool matched_method = false;
  bool suspended_method = false;

  traverse_req_resp_callback([this, received, &pending_response, &owner, &owner_token, &loop_gate, &message_loop,
                              &matched_method, &suspended_method](NodeImpl* impl, const auto& callback) {
    const auto* conf = impl->get_target_transport<SomeipTransport>();

    if (conf->method != received->get_method_id()) {
      ignore_called();
      return;
    }

    if VUNLIKELY (impl->has_suspend.load(std::memory_order_acquire)) {
      suspended_method = true;
      ignore_called();
      return;
    }

    if VUNLIKELY (has_called()) {
      VLOG_F(*conf, "Two identical service requests.");
      return;
    }

    matched_method = true;
    message_loop = impl->get_message_loop();

    if (message_loop) {
      owner = impl;
      owner_token = get_impl_token(impl);
      loop_gate = impl->get_loop_gate();
      return;
    }

    pending_response = process_request(impl, *received, callback);
  });

  if (message_loop) {
    const bool posted = NodeImpl::post_to_loop_gate(
        loop_gate, message_loop, [weak = weak_from_this(), message, sender, owner, owner_token, message_loop]() {
          auto self = weak.lock();

          if VUNLIKELY (!self) {
            return;
          }

          bool handled = false;
          std::optional<someip::Message> loop_response;

          self->invoke_req_resp_callback(owner, [&self, &message, owner_token, message_loop, &handled, &loop_response](
                                                    NodeImpl* target, const auto& target_callback) {
            if VLIKELY (self->get_impl_token(target) == owner_token && target->get_message_loop() == message_loop &&
                        !target->has_suspend.load(std::memory_order_acquire)) {
              handled = true;
              loop_response = self->process_request(target, *message, target_callback);
            }
          });

          if (loop_response.has_value()) {
            static_cast<void>(self->send_message(*loop_response, sender));
          } else if VUNLIKELY (!handled && message->get_message_type() == someip::MessageType::REQUEST) {
            someip::Message error_resp(message->get_message_id(), message->get_request_id(), someip::MessageType::ERROR,
                                       someip::ReturnCode::E_NOT_READY);
            error_resp.set_interface_version(self->settings_.interface_version);
            static_cast<void>(self->send_message(error_resp, sender));
          }
        });

    if VUNLIKELY (!posted) {
      send_error(someip::ReturnCode::E_NOT_READY, settings_.interface_version);
    }

    return;
  }

  if (pending_response.has_value()) {
    static_cast<void>(send_message(*pending_response, sender));
  } else if VUNLIKELY (!matched_method) {
    send_error(suspended_method ? someip::ReturnCode::E_NOT_READY : someip::ReturnCode::E_UNKNOWN_METHOD,
               settings_.interface_version);
  }
}

void SomeipServer::on_connection_lost(const someip::transport::Endpoint& endpoint) {
  SomeipCallbackScope callback_scope(this);
  auto keep_alive = weak_from_this().lock();

  if VUNLIKELY (!keep_alive) {
    return;
  }

  bool changed = false;

  {
    std::lock_guard lock(mtx_);

    for (auto iter = subscribers_.begin(); iter != subscribers_.end();) {
      changed = iter->second.erase(endpoint) != 0 || changed;

      if (iter->second.empty()) {
        iter = subscribers_.erase(iter);
      } else {
        ++iter;
      }
    }
  }

  if (changed) {
    notify_subscriber_change();
  }
}

void SomeipServer::on_connection_established(const someip::transport::Endpoint& endpoint) {
  SomeipCallbackScope callback_scope(this);
  auto keep_alive = weak_from_this().lock();

  if VUNLIKELY (!keep_alive) {
    return;
  }

  if (settings_.use_tcp && settings_.sd_enabled) {
    update_subscriber(endpoint, {}, true);
  }
}

void SomeipServer::on_error(someip::Result error) {
  SomeipCallbackScope callback_scope(this);
  auto keep_alive = weak_from_this().lock();

  if VUNLIKELY (!keep_alive) {
    return;
  }

  CLOG_E("SomeipServer: OpenSOMEIP transport error [%s].", someip::to_string(error).c_str());
}

// SomeipClient
SomeipClient::SomeipClient(const SomeipID& id)
    : monitor_hub_(SomeipFactory::get().monitor_hub()), cleanup_pool_(SomeipFactory::get().cleanup_pool()) {
  service_id_ = std::get<1>(id);
  instance_id_ = std::get<2>(id);
  settings_ = SomeipFactory::make_settings(service_id_, instance_id_, false, std::get<3>(id));

  const auto protocol =
      settings_.use_tcp ? someip::transport::TransportProtocol::TCP : someip::transport::TransportProtocol::UDP;
  const someip::transport::Endpoint local_endpoint(settings_.local_ip, settings_.local_port, protocol);
  remote_endpoint_ = someip::transport::Endpoint(settings_.remote_ip, settings_.remote_port, protocol);

  if VUNLIKELY (!local_endpoint.is_ipv4() || !remote_endpoint_.is_ipv4()) {
    VLOG_E("SomeipClient: OpenSOMEIP transport requires IPv4 local and remote endpoints.");
    return;
  }

  resp_callbacks_.reserve(16U);

  if (settings_.use_tcp) {
    transport_ = std::make_unique<someip::transport::TcpTransport>(settings_.tcp);
  } else {
    transport_ = std::make_unique<someip::transport::UdpTransport>(local_endpoint, settings_.udp);
  }

  transport_->set_listener(this);
}

SomeipClient::~SomeipClient() {
  if (monitor_hub_ && monitor_id_ != 0) {
    monitor_hub_->remove(monitor_id_);
    monitor_id_ = 0;
  }

  if (transport_) {
    transport_->set_listener(nullptr);
  }

  SomeipTransport::Groups groups;

  {
    std::lock_guard lock(mtx_);

    for (const auto& entry : group_ref_counts_) {
      groups.emplace(entry.first);
    }
  }

  if (!groups.empty()) {
    if (settings_.sd_enabled) {
      static_cast<void>(send_sd_eventgroup(groups, false));
    } else {
      static_cast<void>(send_control(kControlUnsubscribe, groups));
    }
  }

  if (!settings_.sd_enabled && has_started_.load(std::memory_order_acquire)) {
    static_cast<void>(send_control(kControlDisconnect, {}));
  }

  const auto current_thread = Utils::get_native_thread_id();
  const bool defer_sd =
      sd_ && (sd_->is_dispatch_thread() || sd_thread_id_.load(std::memory_order_acquire) == current_thread);
  const bool defer_transport = transport_ && (SomeipCallbackScope::contains(this) ||
                                              receive_thread_id_.load(std::memory_order_acquire) == current_thread);

  if (!defer_sd && sd_) {
    sd_->unregister_client(service_id_, this);
    sd_.reset();
  }

  if (!defer_transport && transport_) {
    static_cast<void>(transport_->disconnect());
    static_cast<void>(transport_->stop());
    transport_.reset();
  }

  if (defer_sd || defer_transport) {
    endpoint_lease_.mark_deferred(current_thread);

    cleanup_pool_->enqueue([service = service_id_, raw = this, lease = std::move(endpoint_lease_), sd = std::move(sd_),
                            transport = std::move(transport_)]() mutable {
      if (sd) {
        sd->unregister_client(service, raw);
        sd.reset();
      }

      if (transport) {
        static_cast<void>(transport->disconnect());
        static_cast<void>(transport->stop());
        transport.reset();
      }

      lease.release();
    });
  } else {
    endpoint_lease_.release();
  }
}

std::any SomeipClient::get_native_handle() const { return transport_.get(); }

void SomeipClient::start() {
  if (has_started_.load(std::memory_order_acquire)) {
    return;
  }

  std::lock_guard start_lock(start_mtx_);

  if (has_started_.load(std::memory_order_relaxed)) {
    return;
  }

  if (settings_.local_port != 0) {
    SomeipFactory::get().wait_for_endpoint_release(settings_.use_tcp, settings_.local_ip, settings_.local_port);
  }

  if (settings_.use_tcp && !settings_.sd_enabled && transport_) {
    const someip::transport::Endpoint local_endpoint(settings_.local_ip, settings_.local_port,
                                                     someip::transport::TransportProtocol::TCP);
    auto* transport = static_cast<someip::transport::TcpTransport*>(transport_.get());

    if (transport->initialize(local_endpoint) != someip::Result::SUCCESS) {
      CLOG_E("SomeipClient: Failed to initialize TCP endpoint [%s].", local_endpoint.to_string().c_str());
      return;
    }
  }

  if VUNLIKELY (!transport_ || transport_->start() != someip::Result::SUCCESS) {
    VLOG_E("SomeipClient: Failed to start OpenSOMEIP transport.");
    return;
  }

  if (settings_.sd_enabled) {
    std::lock_guard lock(remote_mtx_);
    local_endpoint_ = transport_->get_local_endpoint();
  }

  endpoint_lease_ = SomeipFactory::get().acquire_endpoint_lease(settings_.use_tcp, settings_.local_ip,
                                                                settings_.local_port, weak_from_this());

  if (settings_.use_tcp) {
    if (!settings_.sd_enabled && transport_->connect(remote_endpoint_) != someip::Result::SUCCESS) {
      CLOG_W("SomeipClient: TCP service is not available at [%s].", remote_endpoint_.to_string().c_str());
    }
  } else if (!settings_.sd_enabled) {
    static_cast<void>(send_control(kControlProbe, {}));
  }

  if (settings_.sd_enabled) {
    auto sd = SomeipFactory::get().acquire_sd(settings_.sd);

    {
      std::lock_guard lock(remote_mtx_);
      sd_ = sd;
    }

    if (!sd || !sd->register_client(service_id_, this, weak_from_this())) {
      VLOG_E("SomeipClient: Failed to initialize OpenSOMEIP SD.");

      std::lock_guard lock(remote_mtx_);
      sd_.reset();
    }
  }

  has_started_.store(true, std::memory_order_release);

  const bool need_monitor = (settings_.sd_enabled && settings_.sd.ttl.count() > 0) ||
                            (!settings_.sd_enabled && settings_.probe_interval.count() > 0);

  if (need_monitor && monitor_hub_) {
    const auto interval = settings_.sd_enabled ? std::max(settings_.sd.ttl / 2, std::chrono::milliseconds(500))
                                               : settings_.probe_interval;
    monitor_id_ = monitor_hub_->add(weak_from_this(), interval);
  }
}

bool SomeipClient::subscribe(const SomeipTransport::Groups& groups) {
  SomeipTransport::Groups new_groups;

  {
    std::lock_guard lock(mtx_);

    for (const auto group : groups) {
      auto& count = group_ref_counts_[group];

      if (count++ == 0) {
        new_groups.emplace(group);
      }
    }
  }

  if (new_groups.empty() || !has_started_.load(std::memory_order_acquire)) {
    return true;
  }

  if (settings_.sd_enabled) {
    return send_sd_eventgroup(new_groups, true);
  }

  return send_control(kControlSubscribe, new_groups);
}

void SomeipClient::unsubscribe(const SomeipTransport::Groups& groups) {
  SomeipTransport::Groups removed_groups;

  {
    std::lock_guard dispatch_lock(object_mutex());
    std::lock_guard lock(mtx_);

    for (const auto group : groups) {
      const auto iter = group_ref_counts_.find(group);

      if (iter != group_ref_counts_.end() && --iter->second == 0) {
        removed_groups.emplace(group);
        group_ref_counts_.erase(iter);
      }
    }

    if (group_ref_counts_.empty()) {
      field_cache_.clear();
    } else if (!removed_groups.empty()) {
      for (auto cache_iter = field_cache_.begin(); cache_iter != field_cache_.end();) {
        for (const auto group : removed_groups) {
          cache_iter->second.groups.erase(group);
        }

        if (cache_iter->second.groups.empty()) {
          cache_iter = field_cache_.erase(cache_iter);
        } else {
          ++cache_iter;
        }
      }
    }
  }

  if (!removed_groups.empty() && has_started_.load(std::memory_order_acquire)) {
    if (settings_.sd_enabled) {
      static_cast<void>(send_sd_eventgroup(removed_groups, false));
    } else {
      static_cast<void>(send_control(kControlUnsubscribe, removed_groups));
    }
  }
}

bool SomeipClient::call(NodeImpl* owner, uint16_t method, const Bytes& req_data, NodeImpl::MsgCallback&& callback,
                        uint64_t* seq_out, bool dispatch, AckManager::RequestPtr ack_request, uint64_t impl_token) {
  if VUNLIKELY (req_data.size() > settings_.max_payload_size) {
    VLOG_E("SomeipClient: Request payload exceeds the configured OpenSOMEIP transport limit.");
    return false;
  }

  uint16_t session = next_session_id_.fetch_add(1, std::memory_order_relaxed);

  if VUNLIKELY (session == 0) {
    session = next_session_id_.fetch_add(1, std::memory_order_relaxed);
  }

  const someip::RequestId request_id(settings_.client_id, session);
  const uint64_t sequence = request_id.to_uint32();
  someip::Message request({service_id_, method}, request_id,
                          callback ? someip::MessageType::REQUEST : someip::MessageType::REQUEST_NO_RETURN,
                          someip::ReturnCode::E_OK);
  request.set_interface_version(settings_.interface_version);
  request.set_payload(req_data.data(), req_data.size());

  const bool has_callback = static_cast<bool>(callback);

  if VLIKELY (has_callback) {
    if VUNLIKELY (dispatch && impl_token == 0U) {
      return false;
    }

    std::lock_guard lock(mtx_);
    ResponseCallback entry{owner, impl_token, method, dispatch, std::move(callback), std::move(ack_request)};

    if VUNLIKELY (!resp_callbacks_.try_emplace(sequence, std::move(entry)).second) {
      return false;
    }
  }

  if VUNLIKELY (!send_message(request)) {
    if (has_callback) {
      std::lock_guard lock(mtx_);
      resp_callbacks_.erase(sequence);
    }

    return false;
  }

  if (seq_out) {
    *seq_out = sequence;
  }

  return true;
}

void SomeipClient::replay_field(NodeImpl* owner, uint16_t event) {
  std::unique_lock dispatch_lock(object_mutex());
  const auto* conf = owner->get_target_transport<SomeipTransport>();
  const auto iter = field_cache_.find(event);
  bool group_matched = false;

  if (iter != field_cache_.end() && conf != nullptr) {
    for (const auto group : conf->groups) {
      if (iter->second.groups.find(group) != iter->second.groups.end()) {
        group_matched = true;
        break;
      }
    }
  }

  if (iter == field_cache_.end() || !group_matched) {
    dispatch_lock.unlock();
    SomeipTransport::Groups existing_groups;

    if (has_started_.load(std::memory_order_acquire) && connected_.load(std::memory_order_acquire) && conf != nullptr) {
      std::lock_guard lock(mtx_);

      for (const auto group : conf->groups) {
        const auto group_iter = group_ref_counts_.find(group);

        if (group_iter != group_ref_counts_.end() && group_iter->second > 1) {
          existing_groups.emplace(group);
        }
      }
    }

    if (!existing_groups.empty()) {
      if (settings_.sd_enabled) {
        static_cast<void>(send_sd_eventgroup(existing_groups, true, true));
      } else {
        static_cast<void>(send_control(kControlSubscribe, existing_groups));
      }
    }

    return;
  }

  Bytes cached = Bytes::deep_copy(iter->second.payload.data(), iter->second.payload.size());
  bool should_invoke = false;
  MessageLoop* message_loop = nullptr;
  NodeImpl::LoopGatePtr loop_gate;

  invoke_callback(owner, [owner, &message_loop, &loop_gate, &should_invoke]() {
    if VUNLIKELY (owner->has_suspend.load(std::memory_order_acquire)) {
      return;
    }

    message_loop = owner->get_message_loop();

    if (message_loop) {
      loop_gate = owner->get_loop_gate();
    } else {
      should_invoke = true;
    }
  });

  if (should_invoke) {
    invoke_msg_callback(owner, cached);
    return;
  }

  if (message_loop) {
    const auto owner_token = get_impl_token(owner);
    dispatch_lock.unlock();
    static_cast<void>(NodeImpl::post_to_loop_gate(
        loop_gate, message_loop,
        [weak = weak_from_this(), owner, owner_token, message_loop, event, data = std::move(cached)]() {
          auto self = weak.lock();

          if VUNLIKELY (!self) {
            return;
          }

          self->invoke_callback(owner, owner_token, [&self, owner, message_loop, event, &data]() {
            const auto current = self->field_cache_.find(event);
            if (owner->get_message_loop() == message_loop && !owner->has_suspend.load(std::memory_order_acquire) &&
                current != self->field_cache_.end() && current->second.payload == data) {
              self->invoke_msg_callback(owner, data);
            }
          });
        }));
  }
}

void SomeipClient::remove_response_callback(uint64_t seq) {
  std::lock_guard lock(mtx_);
  resp_callbacks_.erase(seq);
}

void SomeipClient::cancel_response_callbacks(const NodeImpl* owner) {
  std::vector<AckManager::RequestPtr> acks;

  {
    std::lock_guard lock(mtx_);

    for (auto iter = resp_callbacks_.begin(); iter != resp_callbacks_.end();) {
      if (owner == nullptr || iter->second.owner == owner) {
        if (iter->second.ack) {
          acks.emplace_back(std::move(iter->second.ack));
        }

        iter = resp_callbacks_.erase(iter);
      } else {
        ++iter;
      }
    }
  }

  for (auto& ack : acks) {
    AckManager::cancel(ack);
  }
}

bool SomeipClient::is_connected() const { return connected_.load(std::memory_order_acquire); }

bool SomeipClient::is_receive_thread() const {
  static thread_local const uint64_t kThreadId = Utils::get_native_thread_id();
  return receive_thread_id_.load(std::memory_order_acquire) == kThreadId;
}

void SomeipClient::on_sd_service_available(const someip::sd::ServiceInstance& instance,
                                           const someip::transport::Endpoint& sd_peer) {
  sd_thread_id_.store(Utils::get_native_thread_id(), std::memory_order_release);

  const uint8_t expected_protocol = settings_.use_tcp ? 0x06 : 0x11;

  if (instance.service_id != service_id_ || instance.instance_id != instance_id_ || instance.ip_address.empty() ||
      instance.port == 0 || instance.protocol != expected_protocol ||
      instance.major_version != settings_.interface_version) {
    return;
  }

  const auto protocol =
      settings_.use_tcp ? someip::transport::TransportProtocol::TCP : someip::transport::TransportProtocol::UDP;
  const someip::transport::Endpoint target_endpoint(instance.ip_address, instance.port, protocol);

  if VUNLIKELY (!target_endpoint.is_ipv4()) {
    return;
  }

  const bool has_sd_peer = sd_peer.is_ipv4() && sd_peer.get_port() != 0;
  const someip::transport::Endpoint sd_endpoint(has_sd_peer ? sd_peer.get_address() : instance.ip_address,
                                                has_sd_peer ? sd_peer.get_port() : settings_.sd.multicast_port,
                                                someip::transport::TransportProtocol::UDP);

  bool endpoint_changed = false;
  bool sd_endpoint_changed = false;

  {
    std::lock_guard lock(remote_mtx_);
    endpoint_changed = remote_endpoint_ != target_endpoint;
    sd_endpoint_changed = sd_remote_endpoint_ != sd_endpoint;
    remote_endpoint_ = target_endpoint;
    sd_remote_endpoint_ = sd_endpoint;
  }

  const bool was_connected = connected_.load(std::memory_order_acquire);

  if (settings_.use_tcp) {
    if (!endpoint_changed && was_connected) {
      if (!sd_endpoint_changed) {
        return;
      }
    } else if (transport_) {
      if (!endpoint_changed && transport_->is_connected()) {
        update_connected(true);
        return;
      }

      if (was_connected || transport_->is_connected()) {
        static_cast<void>(transport_->disconnect());
      }

      if (settings_.local_port != 0) {
        SomeipFactory::get().wait_for_endpoint_release(true, settings_.local_ip, settings_.local_port);
      }

      const someip::transport::Endpoint local_endpoint(settings_.local_ip, settings_.local_port,
                                                       someip::transport::TransportProtocol::TCP);
      auto* tcp_transport = static_cast<someip::transport::TcpTransport*>(transport_.get());
      someip::Result init_result = someip::Result::SUCCESS;

      {
        std::lock_guard lock(send_mtx_);
        init_result = tcp_transport->initialize(local_endpoint);
      }

      if (init_result != someip::Result::SUCCESS) {
        CLOG_E("SomeipClient: Failed to initialize TCP endpoint [%s].", local_endpoint.to_string().c_str());
        update_connected(false);
        return;
      }

      {
        std::lock_guard lock(remote_mtx_);
        local_endpoint_ = transport_->get_local_endpoint();
      }

      if (transport_->connect(target_endpoint) != someip::Result::SUCCESS) {
        update_connected(false);
        return;
      }
    }
  }

  update_connected(true);

  if ((!endpoint_changed && !sd_endpoint_changed) || !was_connected) {
    return;
  }

  SomeipTransport::Groups groups;

  {
    std::lock_guard lock(mtx_);

    for (const auto& entry : group_ref_counts_) {
      groups.emplace(entry.first);
    }
  }

  if (!groups.empty()) {
    if (settings_.sd_enabled) {
      static_cast<void>(send_sd_eventgroup(groups, true));
    } else {
      static_cast<void>(send_control(kControlSubscribe, groups));
    }
  }
}

void SomeipClient::on_sd_service_unavailable(uint16_t service, uint16_t instance) {
  sd_thread_id_.store(Utils::get_native_thread_id(), std::memory_order_release);

  if VUNLIKELY (service != service_id_ || instance != instance_id_) {
    return;
  }

  update_connected(false);
}

void SomeipClient::on_monitor_tick(SomeipFactory::MonitorHub& hub) {
  struct BusyGuard final {
    std::atomic_bool& busy;

    explicit BusyGuard(std::atomic_bool& flag) noexcept : busy(flag) {}

    ~BusyGuard() { busy.store(false, std::memory_order_release); }

    VLINK_DISALLOW_COPY_AND_ASSIGN(BusyGuard)
  };

  if (!has_started_.load(std::memory_order_acquire) || !has_impl()) {
    return;
  }

  if (settings_.sd_enabled) {
    if (!connected_.load(std::memory_order_acquire)) {
      return;
    }

    SomeipTransport::Groups groups;

    {
      std::lock_guard lock(mtx_);

      for (const auto& entry : group_ref_counts_) {
        groups.emplace(entry.first);
      }
    }

    if (!groups.empty()) {
      static_cast<void>(send_sd_eventgroup(groups, true, false));
    }

    return;
  }

  if (settings_.use_tcp) {
    if (connected_.load(std::memory_order_acquire) || !transport_) {
      return;
    }

    if (monitor_async_busy_.exchange(true, std::memory_order_acq_rel)) {
      return;
    }

    const bool dispatched = hub.dispatch_async([weak = weak_from_this()]() {
      auto self = weak.lock();

      if (!self) {
        return;
      }

      BusyGuard guard(self->monitor_async_busy_);

      if (!self->has_impl() || self->connected_.load(std::memory_order_acquire) || !self->transport_) {
        return;
      }

      if (self->settings_.local_port != 0) {
        SomeipFactory::get().wait_for_endpoint_release(true, self->settings_.local_ip, self->settings_.local_port);
      }

      const someip::transport::Endpoint local_endpoint(self->settings_.local_ip, self->settings_.local_port,
                                                       someip::transport::TransportProtocol::TCP);
      auto* tcp_transport = static_cast<someip::transport::TcpTransport*>(self->transport_.get());
      someip::Result init_result = someip::Result::SUCCESS;

      {
        std::lock_guard lock(self->send_mtx_);
        init_result = tcp_transport->initialize(local_endpoint);
      }

      if (init_result != someip::Result::SUCCESS) {
        CLOG_E("SomeipClient: Failed to initialize TCP endpoint [%s].", local_endpoint.to_string().c_str());
        return;
      }

      static_cast<void>(self->transport_->connect(self->remote_endpoint_));
    });

    if (!dispatched) {
      monitor_async_busy_.store(false, std::memory_order_release);
    }

    return;
  }

  if (connected_.load(std::memory_order_acquire) && settings_.connection_timeout.count() > 0) {
    const auto last_message = std::chrono::steady_clock::time_point(
        std::chrono::steady_clock::duration(last_message_time_.load(std::memory_order_relaxed)));

    if (std::chrono::steady_clock::now() - last_message > settings_.connection_timeout &&
        !monitor_async_busy_.exchange(true, std::memory_order_acq_rel)) {
      const bool dispatched = hub.dispatch_async([weak = weak_from_this()]() {
        auto self = weak.lock();

        if (!self) {
          return;
        }

        BusyGuard guard(self->monitor_async_busy_);
        const auto refreshed = std::chrono::steady_clock::time_point(
            std::chrono::steady_clock::duration(self->last_message_time_.load(std::memory_order_relaxed)));

        if (self->has_impl() && std::chrono::steady_clock::now() - refreshed > self->settings_.connection_timeout) {
          self->update_connected(false);
        }
      });

      if (!dispatched) {
        monitor_async_busy_.store(false, std::memory_order_release);
      }
    }
  }

  static_cast<void>(send_control(kControlProbe, {}));
}

bool SomeipClient::send_message(someip::Message& message) {
  if VUNLIKELY (!transport_) {
    return false;
  }

  someip::transport::Endpoint sd_target;
  const someip::transport::Endpoint* target = &remote_endpoint_;

  if (settings_.sd_enabled) {
    std::lock_guard lock(remote_mtx_);
    sd_target = remote_endpoint_;
    target = &sd_target;
  }

  if VUNLIKELY (settings_.e2e_enabled && !protect_e2e_message(message, e2e_, settings_.e2e)) {
    VLOG_E("SomeipClient: OpenSOMEIP E2E protection failed.");
    return false;
  }

  bool success = false;

  {
    std::unique_lock send_lock(send_mtx_, std::defer_lock);

    if (!settings_.use_tcp && settings_.udp.enable_tp) {
      const size_t tp_limit = settings_.udp.max_message_size > 0 ? settings_.udp.max_message_size
                                                                 : settings_.udp.tp_config.max_single_datagram_size;

      if (message.get_total_size() > tp_limit) {
        send_lock.lock();
      }
    }

    success = transport_->send_message(message, *target) == someip::Result::SUCCESS;
  }

  if (settings_.e2e_enabled) {
    message.clear_e2e_header();
  }

  return success;
}

bool SomeipClient::send_control(uint8_t operation, const SomeipTransport::Groups& groups) {
  uint16_t session = next_session_id_.fetch_add(1, std::memory_order_relaxed);

  if VUNLIKELY (session == 0) {
    session = next_session_id_.fetch_add(1, std::memory_order_relaxed);
  }

  const auto message_type =
      operation == kControlDisconnect ? someip::MessageType::REQUEST_NO_RETURN : someip::MessageType::REQUEST;
  someip::Message message({service_id_, kControlMethod}, {settings_.client_id, session}, message_type,
                          someip::ReturnCode::E_OK);
  message.set_interface_version(settings_.interface_version);
  message.set_payload(encode_control(operation, groups));

  return send_message(message);
}

bool SomeipClient::send_sd_eventgroup(const SomeipTransport::Groups& groups, bool subscribe, bool request_initial) {
  if VUNLIKELY (groups.empty() || !transport_) {
    return false;
  }

  someip::transport::Endpoint sd_target;
  someip::transport::Endpoint local_endpoint;
  std::shared_ptr<SomeipSd> sd;

  {
    std::lock_guard lock(remote_mtx_);
    sd = sd_;

    if VUNLIKELY (!sd || !sd_remote_endpoint_.is_ipv4() || sd_remote_endpoint_.get_port() == 0) {
      return false;
    }

    sd_target = sd_remote_endpoint_;
    local_endpoint = local_endpoint_;
  }

  if VUNLIKELY (!local_endpoint.is_ipv4() || local_endpoint.get_port() == 0) {
    return false;
  }

  static constexpr size_t kMaxGroupsPerDatagram = 80;
  const uint32_t ttl_seconds = subscribe ? static_cast<uint32_t>(settings_.sd.ttl.count() / 1000) : 0U;
  auto group_it = groups.begin();

  while (group_it != groups.end()) {
    someip::sd::SdMessage sd_msg;
    sd_msg.set_unicast(true);
    sd_msg.set_explicit_initial_data_control(true);

    for (size_t count = 0; count < kMaxGroupsPerDatagram && group_it != groups.end(); ++count, ++group_it) {
      someip::sd::EventGroupEntry entry(subscribe ? someip::sd::EntryType::SUBSCRIBE_EVENTGROUP
                                                  : someip::sd::EntryType::STOP_SUBSCRIBE_EVENTGROUP);
      entry.set_service_id(service_id_);
      entry.set_instance_id(instance_id_);
      entry.set_eventgroup_id(*group_it);
      entry.set_major_version(settings_.interface_version);
      entry.set_ttl(ttl_seconds);
      entry.set_initial_data_requested(subscribe && request_initial);
      entry.set_index1(0);
      entry.set_num_opts1(1);

      if VUNLIKELY (!sd_msg.add_entry(std::move(entry))) {
        return false;
      }
    }

    someip::sd::IPv4EndpointOption endpoint_opt;
    endpoint_opt.set_ipv4_address_from_string(local_endpoint.get_address());
    endpoint_opt.set_port(local_endpoint.get_port());
    endpoint_opt.set_protocol(settings_.use_tcp ? 0x06 : 0x11);

    if VUNLIKELY (!sd_msg.add_option(std::move(endpoint_opt))) {
      return false;
    }

    auto serialized = sd_msg.serialize();

    if VUNLIKELY (serialized.empty()) {
      return false;
    }

    someip::Message sd_packet({0xFFFF, 0x8100}, {0x0000, 0x0001}, someip::MessageType::NOTIFICATION,
                              someip::ReturnCode::E_OK);
    sd_packet.set_interface_version(0x01);
    sd_packet.set_payload(std::move(serialized));

    if VUNLIKELY (sd->send_sd_message(sd_packet, sd_target) != someip::Result::SUCCESS) {
      return false;
    }
  }

  return true;
}

void SomeipClient::update_connected(bool connected) {
  if (connected && !settings_.sd_enabled && !settings_.use_tcp) {
    last_message_time_.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
  }

  if VLIKELY (connected_.load(std::memory_order_acquire) == connected) {
    return;
  }

  if (connected_.exchange(connected, std::memory_order_acq_rel) == connected) {
    return;
  }

  if (connected) {
    SomeipTransport::Groups groups;

    {
      std::lock_guard lock(mtx_);

      for (const auto& entry : group_ref_counts_) {
        groups.emplace(entry.first);
      }
    }

    if (!groups.empty()) {
      if (settings_.sd_enabled) {
        static_cast<void>(send_sd_eventgroup(groups, true));
      } else {
        static_cast<void>(send_control(kControlSubscribe, groups));
      }
    }
  }

  traverse_server_connect_callback([connected](NodeImpl*, const auto& callback) { callback(connected); });
}

void SomeipClient::on_message_received(someip::MessagePtr message, const someip::transport::Endpoint& sender) {
  SomeipCallbackScope callback_scope(this);
  auto keep_alive = weak_from_this().lock();

  if VUNLIKELY (!keep_alive) {
    return;
  }

  static thread_local const uint64_t kThreadId = Utils::get_native_thread_id();

  if VUNLIKELY (receive_thread_id_.load(std::memory_order_relaxed) != kThreadId) {
    receive_thread_id_.store(kThreadId, std::memory_order_release);
  }

  if VUNLIKELY (!message) {
    return;
  }

  const auto* received = message.get();

  if VUNLIKELY (received->get_service_id() != service_id_ ||
                received->get_interface_version() != settings_.interface_version) {
    return;
  }

  if (settings_.sd_enabled) {
    std::lock_guard lock(remote_mtx_);

    if VUNLIKELY (sender != remote_endpoint_) {
      return;
    }
  } else if VUNLIKELY (sender != remote_endpoint_) {
    return;
  }

  if (settings_.e2e_enabled) {
    if VUNLIKELY (!validate_e2e_message(*message, e2e_, settings_.e2e)) {
      VLOG_E("SomeipClient: Rejected a message that failed OpenSOMEIP E2E validation.");
      return;
    }
  }

  update_connected(true);

  if (received->get_message_type() == someip::MessageType::NOTIFICATION) {
    const auto& payload = received->get_payload();
    const Bytes data = Bytes::shallow_copy(payload.data(), payload.size());
    LoopRoute first_route;
    std::vector<LoopRoute> other_routes;

    std::unique_lock dispatch_lock(object_mutex());
    const auto iter = field_cache_.find(received->get_method_id());

    if (iter != field_cache_.end()) {
      iter->second.payload.deep_copy(data);
    }

    traverse_msg_callback([this, received, &data, &first_route, &other_routes](NodeImpl* impl, const auto& callback) {
      const auto* conf = impl->get_target_transport<SomeipTransport>();

      if (conf->method != received->get_method_id() || impl->has_suspend.load(std::memory_order_acquire)) {
        return;
      }

      if (conf->field) {
        auto [cache_iter, inserted] = field_cache_.try_emplace(conf->method);

        if (inserted) {
          cache_iter->second.payload.deep_copy(data);
        }

        cache_iter->second.groups.insert(conf->groups.begin(), conf->groups.end());
      }

      auto* loop = impl->get_message_loop();

      if (!loop) {
        callback(data);
      } else if (!first_route.loop) {
        first_route = {loop, impl->get_loop_gate()};
      } else if (loop != first_route.loop &&
                 std::find(other_routes.begin(), other_routes.end(), loop) == other_routes.end()) {
        other_routes.push_back({loop, impl->get_loop_gate()});
      }
    });

    dispatch_lock.unlock();

    auto post = [this, &message](const LoopRoute& target) {
      post_to_subscriber_loop(target, [weak = weak_from_this(), message, loop = target.loop]() {
        auto self = weak.lock();

        if VUNLIKELY (!self) {
          return;
        }

        const auto& msg_payload = message->get_payload();
        const Bytes loop_data = Bytes::shallow_copy(msg_payload.data(), msg_payload.size());

        self->traverse_msg_callback([loop, &message, &loop_data](NodeImpl* impl, const auto& callback) {
          const auto* conf = impl->get_target_transport<SomeipTransport>();

          if (impl->get_message_loop() == loop && !impl->has_suspend.load(std::memory_order_acquire) &&
              conf->method == message->get_method_id()) {
            callback(loop_data);
          }
        });
      });
    };

    if (first_route.loop) {
      post(first_route);
    }

    for (const auto& route : other_routes) {
      post(route);
    }

    return;
  }

  const auto msg_type = received->get_message_type();

  if VUNLIKELY (msg_type != someip::MessageType::RESPONSE && msg_type != someip::MessageType::ERROR) {
    return;
  }

  if VUNLIKELY (is_control_message(*received)) {
    return;
  }

  const bool is_error_response =
      msg_type == someip::MessageType::ERROR || received->get_return_code() != someip::ReturnCode::E_OK;

  ResponseCallback response;

  {
    std::lock_guard lock(mtx_);
    const auto sequence = received->get_request_id().to_uint32();
    const auto iter = resp_callbacks_.find(sequence);

    if VUNLIKELY (iter == resp_callbacks_.end()) {
      return;
    }

    if VUNLIKELY (iter->second.method != received->get_method_id()) {
      return;
    }

    response = std::move(iter->second);
    resp_callbacks_.erase(iter);
  }

  if VUNLIKELY (is_error_response) {
    if (response.ack) {
      AckManager::cancel(response.ack);
    }

    return;
  }

  const auto& payload = received->get_payload();
  const Bytes resp_data = Bytes::shallow_copy(payload.data(), payload.size());

  if (!response.dispatch) {
    AckManager::notify(std::move(response.ack), [&response, &resp_data]() { response.callback(resp_data); });
    return;
  }

  MessageLoop* message_loop = nullptr;
  NodeImpl::LoopGatePtr loop_gate;

  invoke_callback(response.owner, response.token, [&response, &message_loop, &loop_gate, &resp_data]() {
    message_loop = response.owner->get_message_loop();

    if (message_loop) {
      loop_gate = response.owner->get_loop_gate();
    } else {
      response.callback(resp_data);
    }
  });

  if (message_loop) {
    static_cast<void>(NodeImpl::post_to_loop_gate(
        loop_gate, message_loop,
        [weak_self = weak_from_this(), owner = response.owner, token = response.token, message_loop,
         message = std::move(message), callback = std::move(response.callback)]() mutable {
          auto self = weak_self.lock();

          if VUNLIKELY (!self) {
            return;
          }

          bool attached = false;
          self->invoke_callback(owner, token, [&attached, owner, message_loop]() {
            attached = owner->get_message_loop() == message_loop;
          });

          if VLIKELY (attached) {
            const auto& msg_payload = message->get_payload();
            callback(Bytes::shallow_copy(msg_payload.data(), msg_payload.size()));
          }
        }));
  }
}

void SomeipClient::on_connection_lost(const someip::transport::Endpoint&) {
  SomeipCallbackScope callback_scope(this);
  auto keep_alive = weak_from_this().lock();

  if VUNLIKELY (!keep_alive) {
    return;
  }

  cancel_response_callbacks();
  update_connected(false);
}

void SomeipClient::on_connection_established(const someip::transport::Endpoint&) {
  SomeipCallbackScope callback_scope(this);
  auto keep_alive = weak_from_this().lock();

  if VUNLIKELY (!keep_alive) {
    return;
  }

  update_connected(true);
}

void SomeipClient::on_error(someip::Result error) {
  SomeipCallbackScope callback_scope(this);
  auto keep_alive = weak_from_this().lock();

  if VUNLIKELY (!keep_alive) {
    return;
  }

  CLOG_E("SomeipClient: OpenSOMEIP transport error [%s].", someip::to_string(error).c_str());
}

}  // namespace vlink
