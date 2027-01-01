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

#include "./zenoh_factory.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <limits>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include "./base/elapsed_timer.h"
#include "./base/helpers.h"
#include "./base/memory_resource.h"
#include "./base/utils.h"
#include "./base/uuid.h"
#include "./extension/qos_profile.h"
#include "./impl/server_impl.h"
#include "./impl/ssl_options.h"

namespace vlink {

[[maybe_unused]] static void encode_u64be(uint8_t* buf, uint64_t val) {
  buf[0] = static_cast<uint8_t>(val >> 56);
  buf[1] = static_cast<uint8_t>(val >> 48);
  buf[2] = static_cast<uint8_t>(val >> 40);
  buf[3] = static_cast<uint8_t>(val >> 32);
  buf[4] = static_cast<uint8_t>(val >> 24);
  buf[5] = static_cast<uint8_t>(val >> 16);
  buf[6] = static_cast<uint8_t>(val >> 8);
  buf[7] = static_cast<uint8_t>(val >> 0);
}

[[maybe_unused]] static uint64_t decode_u64be(const uint8_t* buf) {
  return (static_cast<uint64_t>(buf[0]) << 56) | (static_cast<uint64_t>(buf[1]) << 48) |
         (static_cast<uint64_t>(buf[2]) << 40) | (static_cast<uint64_t>(buf[3]) << 32) |
         (static_cast<uint64_t>(buf[4]) << 24) | (static_cast<uint64_t>(buf[5]) << 16) |
         (static_cast<uint64_t>(buf[6]) << 8) | (static_cast<uint64_t>(buf[7]) << 0);
}

[[maybe_unused]] static bool has_prefix(const std::string& value, const char* prefix) {
  // NOLINTNEXTLINE(modernize-use-starts-ends-with)
  return value.rfind(prefix, 0) == 0;
}

[[maybe_unused]] static bool is_udp_multicast_endpoint(const std::string& endpoint) {
  if (!has_prefix(endpoint, "udp/")) {
    return false;
  }

  const size_t host_begin = 4;

  if (host_begin >= endpoint.size()) {
    return false;
  }

  if (endpoint[host_begin] == '[') {
    return endpoint.size() > host_begin + 2 &&
           std::tolower(static_cast<unsigned char>(endpoint[host_begin + 1])) == 'f' &&
           std::tolower(static_cast<unsigned char>(endpoint[host_begin + 2])) == 'f';
  }

  const size_t dot = endpoint.find('.', host_begin);

  if (dot == std::string::npos) {
    return false;
  }

  int first_octet = 0;
  const auto* begin = endpoint.data() + host_begin;
  const auto* end = endpoint.data() + dot;
  const auto [ptr, error] = std::from_chars(begin, end, first_octet);
  return error == std::errc() && ptr == end && first_octet >= 224 && first_octet <= 239;
}

[[maybe_unused]] static std::string json_quote(const std::string& value) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string result;
  result.reserve(value.size() + 2);
  result.push_back('"');

  for (const unsigned char ch : value) {
    switch (ch) {
      case '"':
        result += "\\\"";
        break;
      case '\\':
        result += "\\\\";
        break;
      case '\b':
        result += "\\b";
        break;
      case '\f':
        result += "\\f";
        break;
      case '\n':
        result += "\\n";
        break;
      case '\r':
        result += "\\r";
        break;
      case '\t':
        result += "\\t";
        break;
      default:
        if (ch < 0x20U) {
          result += "\\u00";
          result.push_back(kHex[ch >> 4U]);
          result.push_back(kHex[ch & 0x0FU]);
        } else {
          result.push_back(static_cast<char>(ch));
        }

        break;
    }
  }

  result.push_back('"');
  return result;
}

[[maybe_unused]] static std::string lower_ascii(std::string value) {
  for (auto& ch : value) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }

  return value;
}

[[maybe_unused]] static bool parse_bool_value(const std::string& value, bool fallback) {
  if (value.empty()) {
    return fallback;
  }

  const auto normalized = lower_ascii(value);

  if (normalized == "1" || normalized == "true" || normalized == "yes" || normalized == "on") {
    return true;
  }

  if (normalized == "0" || normalized == "false" || normalized == "no" || normalized == "off") {
    return false;
  }

  return Helpers::to_int(value, fallback ? 1 : 0) != 0;
}

[[maybe_unused]] static std::optional<bool> parse_optional_bool(const std::string& value) {
  if (value.empty()) {
    return std::nullopt;
  }

  return parse_bool_value(value, false);
}

[[maybe_unused]] static bool parse_size_value(const std::string& value, size_t* out, bool allow_zero = false) {
  if (value.empty() || !out) {
    return false;
  }

  size_t number_end = value.size();
  uint64_t multiplier = 1;

  if (number_end > 0 && std::isalpha(static_cast<unsigned char>(value[number_end - 1]))) {
    --number_end;

    if (number_end > 0 && (value[value.size() - 1] == 'b' || value[value.size() - 1] == 'B') &&
        std::isalpha(static_cast<unsigned char>(value[number_end - 1]))) {
      --number_end;
    }

    const char unit = static_cast<char>(std::tolower(static_cast<unsigned char>(value[number_end])));

    if (unit == 'k') {
      multiplier = 1024ULL;
    } else if (unit == 'm') {
      multiplier = 1024ULL * 1024ULL;
    } else if (unit == 'g') {
      multiplier = 1024ULL * 1024ULL * 1024ULL;
    } else if (unit == 'b') {
      multiplier = 1;
    } else {
      return false;
    }
  }

  if (number_end == 0) {
    return false;
  }

  uint64_t parsed = 0;
  const auto* begin = value.data();
  const auto* end = value.data() + number_end;
  auto [ptr, err] = std::from_chars(begin, end, parsed);

  if (err != std::errc() || ptr != end || (!allow_zero && parsed == 0) ||
      parsed > static_cast<uint64_t>(std::numeric_limits<size_t>::max()) / multiplier) {
    return false;
  }

  *out = static_cast<size_t>(parsed * multiplier);
  return true;
}

[[maybe_unused]] static int32_t zenoh_depth_from_qos(int32_t depth, const Qos& qos) {
  if (depth > 0) {
    return depth;
  }

  if (qos.valid && qos.history.depth > 0) {
    return qos.history.depth;
  }

  return 0;
}

[[maybe_unused]] static std::optional<size_t> parse_zenoh_queue_depth(const std::string& value, const char* name) {
  size_t depth = 0;
  auto [ptr, err] = std::from_chars(value.data(), value.data() + value.size(), depth);

  if (err != std::errc() || ptr != value.data() + value.size() || depth == 0) {
    VLOG_W("ZenohFactory: Invalid ", name, "='", value, "', ignoring this override.");
    return std::nullopt;
  }

  if (depth > 16) {
    VLOG_W("ZenohFactory: ", name, "=", depth, " exceeds Zenoh queue limit 16, using 16.");
    return 16;
  }

  return depth;
}

[[maybe_unused]] static Transport::PropertiesMap zenoh_session_properties_from(
    const Transport::PropertiesMap& properties) {
  Transport::PropertiesMap session_properties;
  for (const auto& [key, value] : properties) {
    if (Helpers::has_startwith(key, "ssl.")) {
      session_properties[key] = value;
      continue;
    }

    if (!Helpers::has_startwith(key, "zenoh.") || key == "zenoh.shm_blocking" || key == "zenoh.shm_loan_threshold" ||
        key == "zenoh.deferred_timeout_ms" || key == "zenoh.allowed_locality") {
      continue;
    }
    session_properties[key] = value;
  }

  return session_properties;
}

[[maybe_unused]] static bool zenoh_shm_enabled_from(const std::string& fragment,
                                                    const Transport::PropertiesMap& properties) {
  static bool env_shm = parse_bool_value(Utils::get_env("VLINK_ZENOH_SHM", "0"), false);

  bool enabled = env_shm || fragment == "shm";

  auto iter = properties.find("zenoh.shm");

  if (iter != properties.end()) {
    enabled = parse_bool_value(iter->second, enabled);
  }

  return enabled;
}

[[maybe_unused]] static bool zenoh_shm_blocking_from(const Transport::PropertiesMap& properties) {
  static bool env_blocking = parse_bool_value(Utils::get_env("VLINK_ZENOH_SHM_BLOCKING", "0"), false);

  bool blocking = env_blocking;

  auto iter = properties.find("zenoh.shm_blocking");

  if (iter != properties.end()) {
    blocking = parse_bool_value(iter->second, blocking);
  }

  return blocking;
}

[[maybe_unused]] static size_t zenoh_shm_loan_threshold_from(const Transport::PropertiesMap& properties) {
  static std::string env_threshold =
      Utils::get_env("VLINK_ZENOH_SHM_LOAN_THRESHOLD", std::to_string(kZenohDefaultShmLoanThreshold));

  size_t threshold = kZenohDefaultShmLoanThreshold;
  size_t parsed = 0;

  if (parse_size_value(env_threshold, &parsed, true)) {
    threshold = parsed;
  }

  auto iter = properties.find("zenoh.shm_loan_threshold");

  if (iter != properties.end() && parse_size_value(iter->second, &parsed, true)) {
    threshold = parsed;
  }

  return threshold;
}

// ZenohReplyContext
struct ZenohReplyContext final {
  std::weak_ptr<ZenohClient> instance;
  uint64_t seq{0};
  std::atomic_bool handled{false};
};

// ZenohPayloadView
struct ZenohPayloadView final {
  ZenohPayloadView() = default;

  ~ZenohPayloadView() {
    if VUNLIKELY (slice_owned) {
      z_drop(z_move(slice));
    }

    if (bytes_owned) {
      z_drop(z_move(owner));
    }
  }

  ZenohPayloadView(const ZenohPayloadView&) = delete;
  ZenohPayloadView& operator=(const ZenohPayloadView&) = delete;

  bool load(const z_loaned_bytes_t* payload) {
    if VUNLIKELY (!payload) {
      return false;
    }

    source = payload;

#if defined(Z_FEATURE_UNSTABLE_API)

    if VLIKELY (z_bytes_get_contiguous_view(payload, &view) == Z_OK) {
      data = z_slice_data(z_view_slice_loan(&view));
      size = z_slice_len(z_view_slice_loan(&view));
      return true;
    }
#else
    auto iter = z_bytes_get_slice_iterator(payload);
    z_view_slice_t first;
    z_view_slice_t next;

    if VLIKELY (z_bytes_slice_iterator_next(&iter, &first) && !z_bytes_slice_iterator_next(&iter, &next)) {
      data = z_slice_data(z_view_slice_loan(&first));
      size = z_slice_len(z_view_slice_loan(&first));
      return true;
    }
#endif

    if VUNLIKELY (z_bytes_to_slice(payload, &slice) != Z_OK) {
      return false;
    }

    slice_owned = true;
    data = z_slice_data(z_loan(slice));
    size = z_slice_len(z_loan(slice));
    return true;
  }

  std::shared_ptr<ZenohPayloadView> retain() {
    auto retained = MemoryResource::make_shared<ZenohPayloadView>();
    retained->data = data;
    retained->size = size;

    if (slice_owned) {
      z_take(&retained->slice, z_move(slice));
      retained->slice_owned = true;
      slice_owned = false;
    } else {
      z_bytes_clone(&retained->owner, source);
      retained->bytes_owned = true;
    }

    return retained;
  }

  const uint8_t* data{nullptr};
  size_t size{0};
#if defined(Z_FEATURE_UNSTABLE_API)
  z_view_slice_t view;
#endif
  z_owned_slice_t slice;
  bool slice_owned{false};
  const z_loaned_bytes_t* source{nullptr};
  z_owned_bytes_t owner;
  bool bytes_owned{false};
};

// ActiveZenohQuery
struct ActiveZenohQuery final {
  ZenohServer* server{nullptr};
  uint64_t seq{0};
  z_loaned_query_t* query{nullptr};
  ActiveZenohQuery* prev{nullptr};
};

static thread_local ActiveZenohQuery* tl_active_zenoh_query = nullptr;

// ActiveZenohQueryGuard
struct ActiveZenohQueryGuard final {
  ActiveZenohQueryGuard(ZenohServer* server, uint64_t seq, z_loaned_query_t* query) noexcept
      : node{server, seq, query, tl_active_zenoh_query} {
    tl_active_zenoh_query = &node;
  }

  ~ActiveZenohQueryGuard() { tl_active_zenoh_query = node.prev; }

  ActiveZenohQuery node;

  VLINK_DISALLOW_COPY_AND_ASSIGN(ActiveZenohQueryGuard)
};

static z_loaned_query_t* find_active_zenoh_query(const ZenohServer* server, uint64_t req_id) noexcept {
  for (auto* node = tl_active_zenoh_query; node; node = node->prev) {
    if VLIKELY (node->server == server && node->seq == req_id) {
      return node->query;
    }
  }

  return nullptr;
}

static bool keep_query_for_deferred_reply(z_owned_query_t* dst, z_loaned_query_t* src) {
  if VUNLIKELY (!dst || !src) {
    return false;
  }

#ifdef VLINK_ENABLE_ZENOH_PICO
  return z_clone(dst, src) == Z_OK;
#else
  z_clone(dst, src);
  return z_internal_check(*dst);
#endif
}

#if VLINK_ZENOH_SHM_AVAILABLE
// ZenohShmSupport
ZenohShmSupport::ZenohShmSupport() { z_internal_null(&provider_); }

ZenohShmSupport::~ZenohShmSupport() {
  std::lock_guard lock(mtx_);
  clear_locked();
}

void ZenohShmSupport::configure(bool enabled, bool blocking, size_t loan_threshold) {
  std::lock_guard lock(mtx_);

  enabled_ = enabled;
  blocking_ = blocking;
  loan_threshold_ = loan_threshold;
  loan_map_.reserve(8);

  if (!enabled_) {
    clear_locked();
  }
}

bool ZenohShmSupport::is_support_loan(const ZenohSessionPtr& session) {
  std::lock_guard lock(mtx_);
  return enabled_ && session && z_internal_check(*session);
}

Bytes ZenohShmSupport::loan(const ZenohSessionPtr& session, int64_t size) {
  if VUNLIKELY (!enabled_ || size <= 0) {
    return Bytes();
  }

  const auto request_size = static_cast<size_t>(size);

  if (request_size < loan_threshold_) {
    return Bytes::create(request_size);
  }

  z_owned_shared_shm_provider_t provider;
  z_internal_null(&provider);
  bool blocking = false;

  {
    std::lock_guard lock(mtx_);

    const auto state = init_locked(session);

    if VUNLIKELY (state != Z_SHM_PROVIDER_STATE_READY) {
      return state == Z_SHM_PROVIDER_STATE_INITIALIZING ? Bytes::create(request_size) : Bytes();
    }

    z_shared_shm_provider_clone(&provider, z_shared_shm_provider_loan(&provider_));
    blocking = blocking_;
  }

  if VUNLIKELY (!z_internal_check(provider)) {
    return Bytes();
  }

  z_buf_layout_alloc_result_t result{};
  result.status = ZC_BUF_LAYOUT_ALLOC_STATUS_ALLOC_ERROR;
  z_internal_null(&result.buf);

  if (blocking) {
    z_shm_provider_alloc_gc_defrag_blocking(&result, z_shared_shm_provider_loan_as(z_loan(provider)), request_size);
  } else {
    z_shm_provider_alloc_gc_defrag(&result, z_shared_shm_provider_loan_as(z_loan(provider)), request_size);
  }

  z_drop(z_move(provider));

  if VUNLIKELY (result.status != ZC_BUF_LAYOUT_ALLOC_STATUS_OK || !z_internal_check(result.buf)) {
    if (z_internal_check(result.buf)) {
      z_drop(z_move(result.buf));
    }

    VLOG_E("ZenohFactory: Failed to loan SHM buffer, size=", request_size, ", status=", static_cast<int>(result.status),
           ".");
    return Bytes();
  }

  auto* data = z_shm_mut_data_mut(z_loan_mut(result.buf));
  const size_t actual_size = z_shm_mut_len(z_loan(result.buf));

  if VUNLIKELY (!data || actual_size < request_size) {
    z_drop(z_move(result.buf));
    VLOG_E("ZenohFactory: Invalid SHM loan buffer, requested=", request_size, ", actual=", actual_size, ".");
    return Bytes();
  }

  {
    std::lock_guard lock(mtx_);

    auto iter =
        std::find_if(loan_map_.begin(), loan_map_.end(), [data](const auto& item) { return item.first == data; });
    const bool inserted = iter == loan_map_.end();

    if (inserted) {
      loan_map_.emplace_back(data, z_owned_shm_mut_t{});
      iter = std::prev(loan_map_.end());
      z_internal_null(&iter->second);
    } else if (z_internal_check(iter->second)) {
      VLOG_W("ZenohFactory: Replacing an unfinished Zenoh SHM loan.");
      z_drop(z_move(iter->second));
      z_internal_null(&iter->second);
    }

    z_take(&iter->second, z_move(result.buf));
  }

  return Bytes::loan_internal(data, request_size);
}

bool ZenohShmSupport::release(const Bytes& bytes) {
  if VUNLIKELY (!bytes.is_loaned()) {
    return false;
  }

  std::lock_guard lock(mtx_);
  auto iter = std::find_if(loan_map_.begin(), loan_map_.end(),
                           [&bytes](const auto& item) { return item.first == bytes.data(); });

  if VUNLIKELY (iter == loan_map_.end()) {
    return false;
  }

  z_drop(z_move(iter->second));

  if (iter != std::prev(loan_map_.end())) {
    *iter = std::move(loan_map_.back());
  }

  loan_map_.pop_back();
  return true;
}

bool ZenohShmSupport::build_payload(z_owned_bytes_t* payload, const Bytes& bytes) {
  if VUNLIKELY (!payload) {
    return false;
  }

  if (bytes.is_loaned()) {
    z_owned_shm_mut_t shm;
    z_internal_null(&shm);

    {
      std::lock_guard lock(mtx_);
      auto iter = std::find_if(loan_map_.begin(), loan_map_.end(),
                               [&bytes](const auto& item) { return item.first == bytes.data(); });

      if VLIKELY (iter != loan_map_.end()) {
        z_take(&shm, z_move(iter->second));

        if (iter != std::prev(loan_map_.end())) {
          *iter = std::move(loan_map_.back());
        }

        loan_map_.pop_back();
      }
    }

    if VLIKELY (z_internal_check(shm)) {
      if VLIKELY (z_shm_mut_len(z_loan(shm)) == bytes.size()) {
        const z_result_t ret = z_bytes_from_shm_mut(payload, z_move(shm));

        if VUNLIKELY (ret != Z_OK) {
          if (z_internal_check(shm)) {
            z_drop(z_move(shm));
          }

          VLOG_E("ZenohFactory: Failed to build payload from SHM loan, ret=", +ret, ".");
          return false;
        }

        return true;
      }

      const z_result_t ret = z_bytes_copy_from_buf(payload, bytes.data(), bytes.size());
      z_drop(z_move(shm));
      return ret == Z_OK;
    }

    static std::atomic_bool warned_foreign_loan{false};

    if (!warned_foreign_loan.exchange(true, std::memory_order_relaxed)) {
      VLOG_W("ZenohFactory: Copying a loaned Bytes buffer that was not created by this Zenoh endpoint.");
    }
  }

  return z_bytes_copy_from_buf(payload, bytes.data(), bytes.size()) == Z_OK;
}

z_shm_provider_state ZenohShmSupport::init_locked(const ZenohSessionPtr& session) {
  if (!enabled_) {
    return Z_SHM_PROVIDER_STATE_DISABLED;
  }

  if VLIKELY (ready_ && z_internal_check(provider_)) {
    return Z_SHM_PROVIDER_STATE_READY;
  }

  if VUNLIKELY (!session || !z_internal_check(*session)) {
    return Z_SHM_PROVIDER_STATE_ERROR;
  }

  z_owned_shared_shm_provider_t provider;
  z_internal_null(&provider);

  z_shm_provider_state state = Z_SHM_PROVIDER_STATE_DISABLED;
  z_result_t ret = z_obtain_shm_provider(z_loan(*session), &provider, &state);

  if (ret == Z_OK && z_internal_check(provider)) {
    if (z_internal_check(provider_)) {
      z_drop(z_move(provider_));
    }

    z_take(&provider_, z_move(provider));
    ready_ = true;
    return Z_SHM_PROVIDER_STATE_READY;
  }

  if (z_internal_check(provider)) {
    z_drop(z_move(provider));
  }

  ready_ = false;

  if (state == Z_SHM_PROVIDER_STATE_INITIALIZING) {
    return state;
  }

  VLOG_W("ZenohFactory: Zenoh SHM provider is not ready, state=", static_cast<int>(state), ", ret=", +ret, ".");
  return Z_SHM_PROVIDER_STATE_ERROR;
}

void ZenohShmSupport::clear_locked() {
  for (auto& [data, shm] : loan_map_) {
    (void)data;

    if (z_internal_check(shm)) {
      z_drop(z_move(shm));
    }
  }

  loan_map_.clear();

  if (z_internal_check(provider_)) {
    z_drop(z_move(provider_));
  }

  ready_ = false;
}
#endif

static std::atomic_flag& zenoh_defer_spinlock() noexcept {
  static std::atomic_flag flag = ATOMIC_FLAG_INIT;
  return flag;
}

static std::atomic_bool& zenoh_factory_loop_alive() noexcept {
  static std::atomic_bool alive{false};
  return alive;
}

// ZenohDeferLockGuard
struct ZenohDeferLockGuard final {
  std::atomic_flag& flag;

  explicit ZenohDeferLockGuard(std::atomic_flag& f) noexcept : flag(f) {
    while (flag.test_and_set(std::memory_order_acquire)) {
      Utils::yield_cpu();
    }
  }

  ZenohDeferLockGuard(const ZenohDeferLockGuard&) = delete;
  ZenohDeferLockGuard& operator=(const ZenohDeferLockGuard&) = delete;

  ~ZenohDeferLockGuard() noexcept { flag.clear(std::memory_order_release); }
};

// ZenohFactory
ZenohFactory::ZenohFactory() {
  Bytes::init_memory_pool();

  if VUNLIKELY (ZenohTransport::get_thread_count() != 1) {
    VLOG_W("ZenohFactory: Zenoh does not support setting thread count.");
  }

  {
    const auto& qos_profiles = QosProfile::get_available_qos_map();
    std::lock_guard lock(ZenohTransport::mtx_);

    for (const auto& [name, qos] : qos_profiles) {
      ZenohTransport::register_qos_internal(name, qos);
    }
  }

  init();
}

ZenohFactory::~ZenohFactory() {
#ifdef _WIN32
  if (Utils::is_terminating()) {
    return;
  }
#endif

  deinit();
}

void ZenohFactory::init() {
  bool expected = false;

  if VUNLIKELY (!has_inited_.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                     std::memory_order_relaxed)) {
    return;
  }

  std::string default_event_qos_str = Utils::get_env("VLINK_ZENOH_EVENT_QOS");
  std::string default_method_qos_str = Utils::get_env("VLINK_ZENOH_METHOD_QOS");
  std::string default_field_qos_str = Utils::get_env("VLINK_ZENOH_FIELD_QOS");

  if (default_event_qos_str.empty()) {
    default_event_qos_ = QosProfile::kEvent;
  } else {
    default_event_qos_ = ZenohTransport::find_qos(default_event_qos_str);
  }

  if (default_method_qos_str.empty()) {
    default_method_qos_ = QosProfile::kMethod;
  } else {
    default_method_qos_ = ZenohTransport::find_qos(default_method_qos_str);
  }

  if (default_field_qos_str.empty()) {
    default_field_qos_ = QosProfile::kField;
  } else {
    default_field_qos_ = ZenohTransport::find_qos(default_field_qos_str);
  }

  z_result_t ret = Z_EINVAL;

#ifdef VLINK_ENABLE_ZENOH_PICO
  ret = z_config_default(&global_config_);
#else
  std::string zenoh_debug_str = Utils::get_env("VLINK_ZENOH_DEBUG");

  ret = zc_init_log_from_env_or(zenoh_debug_str == "1" ? "debug" : "error");

  if VUNLIKELY (ret != Z_OK) {
    VLOG_F("ZenohFactory: Failed to invoke [zc_init_log_from_env_or].");
    return;
  }

  ret = z_config_default(&global_config_);
#endif

  if VUNLIKELY (ret != Z_OK) {
    VLOG_F("ZenohFactory: Failed to invoke [z_config_default].");
    return;
  }

  has_config_.store(true, std::memory_order_release);

#ifndef VLINK_ENABLE_ZENOH_PICO
  std::string zenoh_config_path = Utils::get_env("VLINK_ZENOH_CONFIG");

  if (!zenoh_config_path.empty()) {
    z_owned_config_t file_config;
    ret = zc_config_from_file(&file_config, zenoh_config_path.c_str());

    if VUNLIKELY (ret != Z_OK) {
      if (has_config_.exchange(false, std::memory_order_acq_rel)) {
        z_drop(z_move(global_config_));
      }

      VLOG_F("ZenohFactory: Failed to invoke [zc_config_from_file]. path=", zenoh_config_path, " error=", +ret, ".");
      return;
    }

    z_drop(z_move(global_config_));
    z_take(&global_config_, z_move(file_config));
  }
#endif

  message_loop_.set_name("ZENOH-FACTORY");
  message_loop_.async_run();
  zenoh_factory_loop_alive().store(true, std::memory_order_release);
}

void ZenohFactory::deinit() {
  bool expected = true;

  if VUNLIKELY (!has_inited_.compare_exchange_strong(expected, false, std::memory_order_acq_rel,
                                                     std::memory_order_relaxed)) {
    return;
  }

  const bool in_loop = message_loop_.is_in_same_thread();

  if (in_loop) {
    cleanup();
  } else if VLIKELY (message_loop_.post_task([this]() { cleanup(); })) {
    message_loop_.wait_for_idle();
  } else {
    cleanup();
  }

  {
    ZenohDeferLockGuard defer_lock(zenoh_defer_spinlock());
    zenoh_factory_loop_alive().store(false, std::memory_order_release);
  }

  message_loop_.quit();

  if VLIKELY (!in_loop) {
    message_loop_.wait_for_quit();
  }
}

void ZenohFactory::cleanup() {
  std::lock_guard lock(session_mtx_);

  session_map_.clear();

#ifdef VLINK_ENABLE_ZENOH_PICO
  {
    std::lock_guard local_lock(local_liveliness_mtx_);
    local_server_counts_.clear();
    local_clients_.clear();
    local_fields_.clear();
  }
#endif

  if (has_config_.exchange(false, std::memory_order_acq_rel)) {
    z_drop(z_move(global_config_));
  }
}

bool ZenohFactory::write_header(const ZenohHeader& header, z_owned_bytes_t* attachment) {
  if VUNLIKELY (!attachment) {
    return false;
  }

  uint8_t buf[sizeof(ZenohHeader)];

  encode_u64be(buf + 0, header.guid);
  encode_u64be(buf + 8, header.timestamp);
  encode_u64be(buf + 16, header.channel);
  encode_u64be(buf + 24, header.seq);

  return z_bytes_copy_from_buf(attachment, buf, sizeof(buf)) == Z_OK;
}

bool ZenohFactory::read_header(ZenohHeader& header, const z_loaned_bytes_t* attachment) {
  if VUNLIKELY (!attachment) {
    return false;
  }

  if VUNLIKELY (z_bytes_len(attachment) != sizeof(ZenohHeader)) {
    return false;
  }

  uint8_t buf[sizeof(ZenohHeader)];
  z_bytes_reader_t reader = z_bytes_get_reader(attachment);

  if VUNLIKELY (z_bytes_reader_read(&reader, buf, sizeof(buf)) != sizeof(buf)) {
    return false;
  }

  header.guid = decode_u64be(buf + 0);
  header.timestamp = decode_u64be(buf + 8);
  header.channel = decode_u64be(buf + 16);
  header.seq = decode_u64be(buf + 24);

  return true;
}

int ZenohFactory::get_default_domain_id() {
  const std::string& domain_str = Utils::get_env("VLINK_ZENOH_DOMAIN");
  return Helpers::to_int(domain_str, 0);
}

uint32_t ZenohFactory::get_channel(const std::string& event) noexcept {
  if (event.empty()) {
    return 0;
  }

  uint32_t numeric = 0;
  const auto* begin = event.data();
  const auto* end = begin + event.size();
  auto [ptr, error] = std::from_chars(begin, end, numeric);

  if (error == std::errc() && ptr == end) {
    return numeric;
  }

  uint32_t hash = 2166136261U;
  for (const unsigned char ch : event) {
    hash ^= ch;
    hash *= 16777619U;
  }
  return hash;
}

std::string ZenohFactory::get_topic(const std::string& address, const std::string& event, int32_t domain) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string event_hex;
  event_hex.reserve(std::max<size_t>(1, event.size() * 2));

  if (event.empty()) {
    event_hex.push_back('_');
  } else {
    for (const unsigned char ch : event) {
      event_hex.push_back(kHex[ch >> 4U]);
      event_hex.push_back(kHex[ch & 0x0FU]);
    }
  }

  std::string topic = address;

  if (topic.empty() || topic.back() != '/') {
    topic.push_back('/');
  }

  topic += "@vlink/v1/";
  topic += std::to_string(domain);
  topic.push_back('/');
  topic += event_hex;
  return topic;
}

Transport::PropertiesMap ZenohFactory::resolve_properties(ZenohTransport& transport,
                                                          const Transport::PropertiesMap& node_properties) {
  auto properties = ZenohTransport::get_global_all_properties();

  if (!transport.qos.empty()) {
    properties["qos"] = transport.qos;
  }

  if (transport.depth > 0) {
    properties["depth"] = std::to_string(transport.depth);
  }

  transport.append_properties(properties);
  for (const auto& [key, value] : node_properties) {
    properties[key] = value;
  }

  auto qos_iter = properties.find("qos");

  if (qos_iter != properties.end()) {
    transport.qos = qos_iter->second;
  }

  auto depth_iter = properties.find("depth");

  if (depth_iter != properties.end()) {
    int32_t parsed = 0;
    const auto* begin = depth_iter->second.data();
    const auto* end = begin + depth_iter->second.size();
    auto [ptr, error] = std::from_chars(begin, end, parsed);

    if (error == std::errc() && ptr == end && parsed >= 0) {
      transport.depth = parsed;
    } else {
      VLOG_W("ZenohFactory: Invalid depth property='", depth_iter->second,
             "', keeping configured depth=", transport.depth, ".");
    }
  }

  return properties;
}

static z_priority_t convert_network_priority(int32_t priority) {
  return static_cast<z_priority_t>(std::max(1, 7 - priority));
}

z_priority_t ZenohFactory::convert_priority(Qos::Additions::Priority priority) {
  switch (priority) {
    case Qos::Additions::kPriorityRealTime:
      return Z_PRIORITY_REAL_TIME;
    case Qos::Additions::kPriorityHigh:
      return Z_PRIORITY_INTERACTIVE_HIGH;
    case Qos::Additions::kPriorityNormal:
      return Z_PRIORITY_DATA;
    case Qos::Additions::kPriorityLow:
      return Z_PRIORITY_DATA_LOW;
    case Qos::Additions::kPriorityBackground:
      return Z_PRIORITY_BACKGROUND;
    default:
      return Z_PRIORITY_DATA;
  }
}

#if defined(Z_FEATURE_UNSTABLE_API)
z_reliability_t ZenohFactory::convert_reliability(Qos::Reliability::Kind reliability) {
  return reliability == Qos::Reliability::kBestEffort ? Z_RELIABILITY_BEST_EFFORT : Z_RELIABILITY_RELIABLE;
}
#endif

uint64_t ZenohFactory::ntp64_to_ns(uint64_t ntp64) {
  uint64_t sec = ntp64 >> 32;
  uint64_t frac = ntp64 & 0xFFFFFFFF;
  return sec * 1000000000ULL + ((frac * 1000000000ULL) >> 32);
}

ZenohSessionPtr ZenohFactory::get_session(int32_t domain, int32_t depth, const std::string& fragment,
                                          const Transport::PropertiesMap& properties) {
#ifdef VLINK_ENABLE_ZENOH_PICO
  depth = 0;
#endif
  SessionID session_id = SessionID{domain, depth, fragment, zenoh_session_properties_from(properties)};

  std::lock_guard lock(session_mtx_);

  auto iter = session_map_.find(session_id);

  if (iter != session_map_.end()) {
    auto existing = iter->second.lock();

    if (existing) {
      return existing;
    }

    session_map_.erase(iter);
  }

  auto session = ZenohSessionPtr(new z_owned_session_t(), [](z_owned_session_t* ptr) {
    if (ptr) {
      if (z_internal_check(*ptr)) {
#ifdef VLINK_ENABLE_ZENOH_PICO
        zp_stop_read_task(z_loan_mut(*ptr));
        zp_stop_lease_task(z_loan_mut(*ptr));
#endif
        z_drop(z_move(*ptr));
      }

      delete ptr;
    }
  });
  z_internal_null(session.get());

  static std::string env_mode = Utils::get_env("VLINK_ZENOH_MODE");
  static std::string env_ip = Utils::get_env("VLINK_ZENOH_IP", "");
  static std::string env_peer = Utils::get_env("VLINK_ZENOH_PEER", "");
  static std::string env_listen = Utils::get_env("VLINK_ZENOH_LISTEN", "");
  static std::string env_multicast = Utils::get_env("VLINK_ZENOH_MULTICAST");
  static std::string env_mcast_if = Utils::get_env("VLINK_ZENOH_MULTICAST_IF", "");
  static auto env_gossip = parse_optional_bool(Utils::get_env("VLINK_ZENOH_GOSSIP"));
  static std::string env_rx_buf_str = Utils::get_env("VLINK_ZENOH_RX_BUF", "");
  static std::string env_max_msg_str = Utils::get_env("VLINK_ZENOH_MAX_MSG", "");
  static std::string env_mcast_ttl_str = Utils::get_env("VLINK_ZENOH_MULTICAST_TTL", "");
  static std::string env_tx_queue_data_str = Utils::get_env("VLINK_ZENOH_TX_QUEUE_DATA", "");
  static std::string env_tx_queue_rt_str = Utils::get_env("VLINK_ZENOH_TX_QUEUE_RT", "");
  static std::string env_shm_mode = Utils::get_env("VLINK_ZENOH_SHM_MODE", "init");
  static std::string env_shm_size_str = Utils::get_env("VLINK_ZENOH_SHM_SIZE", "");
  static std::string env_shm_threshold_str = Utils::get_env("VLINK_ZENOH_SHM_THRESHOLD", "");
  static auto env_lowlatency = parse_optional_bool(Utils::get_env("VLINK_ZENOH_LOWLATENCY"));
  static auto env_qos = parse_optional_bool(Utils::get_env("VLINK_ZENOH_QOS"));
  static auto env_compression = parse_optional_bool(Utils::get_env("VLINK_ZENOH_COMPRESSION"));
  static auto env_timestamps = parse_optional_bool(Utils::get_env("VLINK_ZENOH_TIMESTAMPS"));
  static std::string env_batch_time = Utils::get_env("VLINK_ZENOH_BATCH_TIME_LIMIT_MS");
  static auto env_batch_enabled = parse_optional_bool(Utils::get_env("VLINK_ZENOH_BATCH_ENABLED"));

  [[maybe_unused]] std::string prop_mode = env_mode;
  [[maybe_unused]] std::string prop_ip = env_ip;
  [[maybe_unused]] std::string prop_peer = env_peer;
  [[maybe_unused]] std::string prop_listen = env_listen;
  [[maybe_unused]] std::string prop_multicast = env_multicast;
  [[maybe_unused]] std::string prop_mcast_if = env_mcast_if;
  [[maybe_unused]] std::string prop_rx_buf_str = env_rx_buf_str;
  [[maybe_unused]] std::string prop_max_msg_str = env_max_msg_str;
  [[maybe_unused]] std::string prop_mcast_ttl_str = env_mcast_ttl_str;
  [[maybe_unused]] std::string prop_tx_queue_data_str = env_tx_queue_data_str;
  [[maybe_unused]] std::string prop_tx_queue_rt_str = env_tx_queue_rt_str;

  if (depth > 0) {
    const std::string depth_str = std::to_string(depth);

    if (prop_tx_queue_data_str.empty()) {
      prop_tx_queue_data_str = depth_str;
    }

    if (prop_tx_queue_rt_str.empty()) {
      prop_tx_queue_rt_str = depth_str;
    }
  }

  [[maybe_unused]] bool prop_shm = zenoh_shm_enabled_from(fragment, {});
  [[maybe_unused]] std::string prop_shm_mode = env_shm_mode;
  [[maybe_unused]] std::string prop_shm_size_str = env_shm_size_str;
  [[maybe_unused]] std::string prop_shm_threshold_str = env_shm_threshold_str;
  [[maybe_unused]] auto prop_lowlatency = env_lowlatency;
  [[maybe_unused]] auto prop_qos = env_qos;
  [[maybe_unused]] auto prop_compression = env_compression;
  [[maybe_unused]] auto prop_timestamps = env_timestamps;
  [[maybe_unused]] auto prop_gossip = env_gossip;
  [[maybe_unused]] std::string prop_batch_time = env_batch_time;
  [[maybe_unused]] auto prop_batch_enabled = env_batch_enabled;

  for (const auto& [prop, value] : properties) {
    if (!Helpers::has_startwith(prop, "zenoh.")) {
      continue;
    }

    if (prop == "zenoh.mode") {
      prop_mode = value;
    } else if (prop == "zenoh.ip") {
      prop_ip = value;
    } else if (prop == "zenoh.peer") {
      prop_peer = value;
    } else if (prop == "zenoh.listen") {
      prop_listen = value;
    } else if (prop == "zenoh.multicast") {
      prop_multicast = value;
    } else if (prop == "zenoh.multicast_if") {
      prop_mcast_if = value;
    } else if (prop == "zenoh.rx_buf") {
      prop_rx_buf_str = value;
    } else if (prop == "zenoh.max_msg") {
      prop_max_msg_str = value;
    } else if (prop == "zenoh.multicast_ttl") {
      prop_mcast_ttl_str = value;
    } else if (prop == "zenoh.tx_queue_data") {
      prop_tx_queue_data_str = value;
    } else if (prop == "zenoh.tx_queue_rt") {
      prop_tx_queue_rt_str = value;
    } else if (prop == "zenoh.shm") {
      prop_shm = parse_bool_value(value, prop_shm);
    } else if (prop == "zenoh.shm_mode") {
      prop_shm_mode = value;
    } else if (prop == "zenoh.shm_size") {
      prop_shm_size_str = value;
    } else if (prop == "zenoh.shm_threshold") {
      prop_shm_threshold_str = value;
    } else if (prop == "zenoh.lowlatency") {
      prop_lowlatency = parse_bool_value(value, prop_lowlatency.value_or(false));
    } else if (prop == "zenoh.qos") {
      prop_qos = parse_bool_value(value, prop_qos.value_or(true));
    } else if (prop == "zenoh.compression") {
      prop_compression = parse_bool_value(value, prop_compression.value_or(false));
    } else if (prop == "zenoh.timestamps") {
      prop_timestamps = parse_bool_value(value, prop_timestamps.value_or(false));
    } else if (prop == "zenoh.gossip") {
      prop_gossip = parse_bool_value(value, prop_gossip.value_or(false));
    } else if (prop == "zenoh.batch_time_limit_ms") {
      prop_batch_time = value;
    } else if (prop == "zenoh.batch_enabled") {
      prop_batch_enabled = parse_bool_value(value, prop_batch_enabled.value_or(true));
    }
  }

  auto ssl_cfg = SslOptions::parse_from(properties);

  bool ssl_cfg_valid = ssl_cfg.is_valid();
  const bool fragment_is_tls = (fragment == "tls" || has_prefix(fragment, "tls/"));
  const bool fragment_is_tcp = (fragment == "tcp" || has_prefix(fragment, "tcp/") || fragment_is_tls);
  const bool fragment_is_udp = (fragment == "udp" || has_prefix(fragment, "udp/"));
  const bool fragment_is_unix = (fragment == "unix" || has_prefix(fragment, "unixsock-stream/"));
#if defined(VLINK_ENABLE_ZENOH_PICO) && Z_FEATURE_LINK_TLS != 1
  const bool use_tls = fragment_is_tls;
#else
  const bool use_tls = fragment_is_tls || ssl_cfg_valid;
#endif

  const auto local_ip = properties.find("zenoh.local_ip");

  if (local_ip != properties.end()) {
#ifdef VLINK_ENABLE_ZENOH_PICO
    prop_ip = local_ip->second;
#else
    const auto& ip = local_ip->second;
    const bool ipv6 = ip.find(':') != std::string::npos;
    prop_ip.clear();
    prop_mcast_if = ip;
    prop_listen = use_tls ? "tls/" : "tcp/";
    prop_listen.append(ipv6 ? "[" : "").append(ip).append(ipv6 ? "]:0" : ":0");
#endif
  }

  if (!fragment.empty() && fragment != "tcp" && fragment != "tls" && fragment != "udp" && fragment != "unix" &&
      fragment != "shm") {
    if (fragment_is_tcp || fragment_is_udp) {
      prop_peer = prop_peer.empty() ? fragment : prop_peer;
    } else if (fragment_is_unix) {
      prop_peer = prop_peer.empty() ? fragment : prop_peer;
    }
  }

  if (fragment == "udp") {
    prop_peer = prop_peer.empty() ? "udp/239.255.0.100:7447" : prop_peer;
  } else if (fragment == "tcp" || fragment == "tls") {
#ifndef VLINK_ENABLE_ZENOH_PICO
    if (prop_listen.empty()) {
      prop_listen = use_tls ? "tls/0.0.0.0:0" : "tcp/0.0.0.0:0";
    }
#endif
  } else if (fragment == "unix" && prop_listen.empty()) {
    const std::string& base = ("/tmp/vlink_" + std::to_string(domain) + ".sock");
    prop_listen = "unixsock-stream/" + base;
  }

  if VUNLIKELY (!has_config_.load(std::memory_order_acquire)) {
    return nullptr;
  }

  z_owned_config_t config;
  z_config_clone(&config, z_loan(global_config_));

#ifdef VLINK_ENABLE_ZENOH_PICO

#if Z_FEATURE_LINK_TLS == 1
  if (ssl_cfg_valid) {
    auto insert_tls = [&config](uint8_t key, const std::string& value, const char* name) {
      if (!value.empty()) {
        const z_result_t rc = zp_config_insert(z_loan_mut(config), key, value.c_str());

        if VUNLIKELY (rc != Z_OK) {
          VLOG_W("ZenohFactory: Failed to set pico TLS '", name, "', rc=", +rc, ".");
        }
      }
    };

    insert_tls(Z_CONFIG_TLS_ROOT_CA_CERTIFICATE_KEY, ssl_cfg.ca_file, "root_ca_certificate");
    insert_tls(Z_CONFIG_TLS_CONNECT_CERTIFICATE_KEY, ssl_cfg.cert_file, "connect_certificate");
    insert_tls(Z_CONFIG_TLS_LISTEN_CERTIFICATE_KEY, ssl_cfg.cert_file, "listen_certificate");
    insert_tls(Z_CONFIG_TLS_CONNECT_PRIVATE_KEY_KEY, ssl_cfg.key_file, "connect_private_key");
    insert_tls(Z_CONFIG_TLS_LISTEN_PRIVATE_KEY_KEY, ssl_cfg.key_file, "listen_private_key");
    zp_config_insert(z_loan_mut(config), Z_CONFIG_TLS_VERIFY_NAME_ON_CONNECT_KEY,
                     ssl_cfg.verify_peer ? "true" : "false");

    if (!ssl_cfg.ca_file.empty() && !ssl_cfg.cert_file.empty() && !ssl_cfg.key_file.empty()) {
      zp_config_insert(z_loan_mut(config), Z_CONFIG_TLS_ENABLE_MTLS_KEY, "true");
    }

    if (!ssl_cfg.server_name.empty() || !ssl_cfg.key_password.empty() || !ssl_cfg.ciphers.empty()) {
      VLOG_W("ZenohFactory: zenoh-pico TLS does not expose ssl.server_name, ssl.key_password or ssl.ciphers.");
    }
  }
#else
  if (ssl_cfg_valid) {
    VLOG_W("ZenohFactory: zenoh-pico was built without TLS; ssl.* properties will be ignored.");
  }
#endif

  if (prop_shm) {
    VLOG_W("ZenohFactory: Zenoh SHM requested but zenoh-pico does not support Zenoh SHM APIs.");
  }

  if (!prop_mcast_ttl_str.empty()) {
    VLOG_W("ZenohFactory: zenoh-pico does not expose multicast TTL configuration.");
  }

  if (!prop_rx_buf_str.empty() || !prop_max_msg_str.empty() || prop_lowlatency.has_value() || prop_qos.has_value() ||
      prop_compression.has_value() || prop_gossip.has_value() || !prop_batch_time.empty() ||
      prop_batch_enabled.has_value()) {
    VLOG_W("ZenohFactory: Some zenoh-c transport tuning properties are not supported by zenoh-pico.");
  }

  if (!prop_mode.empty()) {
    zp_config_insert(z_loan_mut(config), Z_CONFIG_MODE_KEY, prop_mode.c_str());
  }

  if (prop_timestamps.has_value()) {
    zp_config_insert(z_loan_mut(config), Z_CONFIG_ADD_TIMESTAMP_KEY, *prop_timestamps ? "true" : "false");
  }

  if (prop_mode == "peer" && !fragment_is_tcp && prop_ip.empty() && prop_peer.empty() && prop_listen.empty()) {
    if (!prop_mcast_if.empty()) {
      const std::string multicast = prop_multicast.empty() ? "224.0.0.224" : prop_multicast;
      prop_listen = "udp/" + multicast + ":7446#iface=" + prop_mcast_if;
    } else {
      VLOG_W(
          "ZenohFactory: zenoh-pico peer mode needs zenoh.listen or zenoh.multicast_if; without one it can only "
          "discover an already-running peer.");
    }
  }

  if (!prop_ip.empty()) {
    auto ips = Helpers::split_any(prop_ip);

    for (const auto& ip : ips) {
      const char* proto = "udp";

      if (use_tls) {
        proto = "tls";
      } else if (fragment_is_tcp) {
        proto = "tcp";
      }

      const bool is_ipv6 = ip.find(':') != std::string::npos && ip.front() != '[';
      std::string endpoint;
      endpoint.reserve(std::strlen(proto) + 1 + ip.size() + (is_ipv6 ? 7 : 5));

      endpoint += proto;
      endpoint += '/';

      if (is_ipv6) {
        endpoint += '[';
        endpoint += ip;
        endpoint += ']';
      } else {
        endpoint += ip;
      }

      endpoint += ":7447";

      zp_config_insert(z_loan_mut(config), Z_CONFIG_CONNECT_KEY, endpoint.c_str());
    }
  }

  if (!prop_peer.empty()) {
    auto peers = Helpers::split_any(prop_peer);

    for (const auto& peer : peers) {
      zp_config_insert(z_loan_mut(config), Z_CONFIG_CONNECT_KEY, peer.c_str());
    }
  }

  if (!prop_listen.empty()) {
    auto listens = Helpers::split_any(prop_listen);

    if (!listens.empty()) {
      if (listens.size() > 1) {
        VLOG_W(
            "ZenohFactory: zenoh-pico only supports one listen endpoint, extra zenoh.listen entries will be ignored.");
      }

      zp_config_insert(z_loan_mut(config), Z_CONFIG_LISTEN_KEY, listens.front().c_str());
    }
  }

  const bool has_transport_hint = fragment_is_udp || fragment_is_tcp || fragment_is_unix;
  const bool enable_multicast = !has_transport_hint;

  if (has_transport_hint) {
    zp_config_insert(z_loan_mut(config), Z_CONFIG_MULTICAST_SCOUTING_KEY, "false");
  }

  if (enable_multicast && !prop_multicast.empty()) {
    zp_config_insert(z_loan_mut(config), Z_CONFIG_MULTICAST_SCOUTING_KEY, "true");
    std::string mcast_key = "udp/" + prop_multicast + ":7446";
    zp_config_insert(z_loan_mut(config), Z_CONFIG_MULTICAST_LOCATOR_KEY, mcast_key.c_str());
  }

#else
  if (!prop_mode.empty()) {
    std::string mode_json = json_quote(prop_mode);
    zc_config_insert_json5(z_loan_mut(config), "mode", mode_json.c_str());
  }

  if (prop_shm) {
#if VLINK_ZENOH_SHM_AVAILABLE
    auto log_failure = [](const char* key, z_result_t rc) {
      if VUNLIKELY (rc != Z_OK) {
        VLOG_W("ZenohFactory: Failed to set '", key, "', rc=", +rc, ".");
      }
    };

    log_failure("transport/shared_memory/enabled",
                zc_config_insert_json5(z_loan_mut(config), "transport/shared_memory/enabled", "true"));

    if (prop_shm_mode != "lazy" && prop_shm_mode != "init") {
      VLOG_W("ZenohFactory: Invalid zenoh.shm_mode='", prop_shm_mode, "', fallback to 'init'.");
      prop_shm_mode = "init";
    }

    {
      std::string mode_json = json_quote(prop_shm_mode);
      log_failure("transport/shared_memory/mode",
                  zc_config_insert_json5(z_loan_mut(config), "transport/shared_memory/mode", mode_json.c_str()));
    }

    log_failure(
        "transport/shared_memory/transport_optimization/enabled",
        zc_config_insert_json5(z_loan_mut(config), "transport/shared_memory/transport_optimization/enabled", "true"));

    if (!prop_shm_size_str.empty()) {
      size_t shm_size = 0;

      if (parse_size_value(prop_shm_size_str, &shm_size)) {
        log_failure(
            "transport/shared_memory/transport_optimization/pool_size",
            zc_config_insert_json5(z_loan_mut(config), "transport/shared_memory/transport_optimization/pool_size",
                                   std::to_string(shm_size).c_str()));
      } else {
        VLOG_W("ZenohFactory: Invalid zenoh.shm_size='", prop_shm_size_str, "', using Zenoh default.");
      }
    }

    if (!prop_shm_threshold_str.empty()) {
      size_t threshold = 0;

      if (parse_size_value(prop_shm_threshold_str, &threshold, true)) {
        log_failure("transport/shared_memory/transport_optimization/message_size_threshold",
                    zc_config_insert_json5(z_loan_mut(config),
                                           "transport/shared_memory/transport_optimization/message_size_threshold",
                                           std::to_string(threshold).c_str()));
      } else {
        VLOG_W("ZenohFactory: Invalid zenoh.shm_threshold='", prop_shm_threshold_str, "', using Zenoh default.");
      }
    }
#else
    VLOG_W("ZenohFactory: Zenoh SHM requested but zenoh-c was not built with shared-memory unstable APIs.");
#endif
  }

  if (prop_lowlatency.has_value()) {
    zc_config_insert_json5(z_loan_mut(config), "transport/unicast/lowlatency", *prop_lowlatency ? "true" : "false");

    if (*prop_lowlatency) {
      zc_config_insert_json5(z_loan_mut(config), "transport/unicast/qos/enabled", "false");
    }
  }

  if ((!prop_lowlatency.has_value() || !*prop_lowlatency) && prop_qos.has_value()) {
    zc_config_insert_json5(z_loan_mut(config), "transport/unicast/qos/enabled", *prop_qos ? "true" : "false");
  }

  if (prop_compression.has_value()) {
    zc_config_insert_json5(z_loan_mut(config), "transport/unicast/compression/enabled",
                           *prop_compression ? "true" : "false");
  }

  if (prop_timestamps.has_value()) {
    zc_config_insert_json5(
        z_loan_mut(config), "timestamping/enabled",
        *prop_timestamps ? "{router:true,peer:true,client:true}" : "{router:false,peer:false,client:false}");
  }

  if (!prop_rx_buf_str.empty()) {
    size_t buf_val = 0;
    const auto* end = prop_rx_buf_str.data() + prop_rx_buf_str.size();
    auto [ptr, ec] = std::from_chars(prop_rx_buf_str.data(), end, buf_val);

    if (ec == std::errc() && ptr == end && buf_val > 0) {
      std::string buf_json = std::to_string(buf_val);
      zc_config_insert_json5(z_loan_mut(config), "transport/link/rx/buffer_size", buf_json.c_str());
    }
  }

  if (!prop_max_msg_str.empty()) {
    size_t max_msg_val = 0;
    const auto* end = prop_max_msg_str.data() + prop_max_msg_str.size();
    auto [ptr, ec] = std::from_chars(prop_max_msg_str.data(), end, max_msg_val);

    if (ec == std::errc() && ptr == end && max_msg_val > 0) {
      std::string max_msg_json = std::to_string(max_msg_val);
      zc_config_insert_json5(z_loan_mut(config), "transport/link/rx/max_message_size", max_msg_json.c_str());
    }
  }

  if (!prop_tx_queue_data_str.empty()) {
    const auto val = parse_zenoh_queue_depth(prop_tx_queue_data_str, "zenoh.tx_queue_data");

    if (val) {
      zc_config_insert_json5(z_loan_mut(config), "transport/link/tx/queue/size/data", std::to_string(*val).c_str());
    }
  }

  if (!prop_tx_queue_rt_str.empty()) {
    const auto val = parse_zenoh_queue_depth(prop_tx_queue_rt_str, "zenoh.tx_queue_rt");

    if (val) {
      zc_config_insert_json5(z_loan_mut(config), "transport/link/tx/queue/size/real_time",
                             std::to_string(*val).c_str());
    }
  }

  const bool has_transport_hint = fragment_is_udp || fragment_is_tcp || fragment_is_unix;
  const bool enable_multicast = !has_transport_hint;

  if (has_transport_hint) {
    zc_config_insert_json5(z_loan_mut(config), "scouting/multicast/enabled", "false");
  }

  if (enable_multicast) {
    if (!prop_multicast.empty()) {
      zc_config_insert_json5(z_loan_mut(config), "scouting/multicast/enabled", "true");
      std::string mcast_addr = json_quote(prop_multicast + ":7446");
      zc_config_insert_json5(z_loan_mut(config), "scouting/multicast/address", mcast_addr.c_str());
    }

    if (!prop_mcast_ttl_str.empty()) {
      size_t ttl_val = 0;
      const auto* end = prop_mcast_ttl_str.data() + prop_mcast_ttl_str.size();
      auto [ptr, ec] = std::from_chars(prop_mcast_ttl_str.data(), end, ttl_val);

      if (ec == std::errc() && ptr == end) {
        zc_config_insert_json5(z_loan_mut(config), "scouting/multicast/ttl", std::to_string(ttl_val).c_str());
      }
    }

    std::string mcast_if = prop_mcast_if;

    if (mcast_if.empty() && !prop_ip.empty()) {
      auto ips = Helpers::split_any(prop_ip);

      if (!ips.empty()) {
        const auto& first_ip = ips[0];

        if (first_ip.find(':') != std::string::npos) {
          mcast_if = Utils::get_interface_name_by_ipv6(first_ip);
        } else {
          mcast_if = Utils::get_interface_name_by_ipv4(first_ip);
        }
      }
    }

    if (!mcast_if.empty()) {
      std::string mcast_if_json = json_quote(mcast_if);
      zc_config_insert_json5(z_loan_mut(config), "scouting/multicast/interface", mcast_if_json.c_str());
    }
  }

  if (prop_gossip.has_value()) {
    zc_config_insert_json5(z_loan_mut(config), "scouting/gossip/enabled", *prop_gossip ? "true" : "false");
  }

  if (!prop_peer.empty()) {
    auto peers = Helpers::split_any(prop_peer);
    std::string peers_json = "[";

    for (size_t i = 0; i < peers.size(); ++i) {
      if (i > 0) {
        peers_json += ',';
      }

      peers_json += json_quote(peers[i]);
    }

    peers_json += ']';
    zc_config_insert_json5(z_loan_mut(config), "connect/endpoints", peers_json.c_str());
  } else if (!prop_ip.empty()) {
    auto ips = Helpers::split_any(prop_ip);
    std::string peers_json = "[";

    for (size_t i = 0; i < ips.size(); ++i) {
      if (i > 0) {
        peers_json += ',';
      }

      // NOLINTNEXTLINE(readability-avoid-nested-conditional-operator)
      std::string proto = use_tls ? "tls" : (fragment_is_tcp ? "tcp" : "udp");
      const bool is_ipv6 = ips[i].find(':') != std::string::npos && ips[i].front() != '[';
      std::string peer;
      peer.reserve(proto.size() + 1 + ips[i].size() + (is_ipv6 ? 7 : 5));
      peer += proto;
      peer += '/';

      if (is_ipv6) {
        peer += '[';
        peer += ips[i];
        peer += ']';
      } else {
        peer += ips[i];
      }

      peer += ":7447";
      peers_json += json_quote(peer);
    }

    peers_json += ']';
    zc_config_insert_json5(z_loan_mut(config), "connect/endpoints", peers_json.c_str());
  }

  if (!prop_listen.empty()) {
    auto listens = Helpers::split_any(prop_listen);
    std::string listen_json = "[";

    for (size_t i = 0; i < listens.size(); ++i) {
      if (i > 0) {
        listen_json += ',';
      }

      listen_json += json_quote(listens[i]);
    }

    listen_json += ']';
    zc_config_insert_json5(z_loan_mut(config), "listen/endpoints", listen_json.c_str());
  }

  if (!prop_batch_time.empty() || prop_batch_enabled.has_value()) {
    auto log_failure = [](const char* key, z_result_t rc) {
      if VUNLIKELY (rc != Z_OK) {
        VLOG_W("ZenohFactory: Failed to set '", key, "', rc=", +rc, ".");
      }
    };

    if (!prop_batch_time.empty()) {
      uint64_t batch_time_val = 0;
      const auto* end = prop_batch_time.data() + prop_batch_time.size();
      auto [ptr, ec] = std::from_chars(prop_batch_time.data(), end, batch_time_val);

      if (ec == std::errc() && ptr == end) {
        log_failure("transport/link/tx/queue/batching/time_limit",
                    zc_config_insert_json5(z_loan_mut(config), "transport/link/tx/queue/batching/time_limit",
                                           std::to_string(batch_time_val).c_str()));
      } else {
        VLOG_W("ZenohFactory: Invalid zenoh.batch_time_limit_ms: ", prop_batch_time, ".");
      }
    }

    if (prop_batch_enabled.has_value()) {
      log_failure("transport/link/tx/queue/batching/enabled",
                  zc_config_insert_json5(z_loan_mut(config), "transport/link/tx/queue/batching/enabled",
                                         *prop_batch_enabled ? "true" : "false"));
    }
  }

  if (fragment_is_unix) {
    zc_config_insert_json5(z_loan_mut(config), "scouting/gossip/enabled", "false");
  }

  if (ssl_cfg_valid) {
    auto log_failure = [](const char* key, z_result_t rc) {
      if VUNLIKELY (rc != Z_OK) {
        VLOG_W("ZenohFactory: Failed to set '", key, "', rc=", +rc, ".");
      }
    };

    if (!ssl_cfg.ca_file.empty()) {
      std::string ca_json = json_quote(ssl_cfg.ca_file);
      log_failure(
          "transport/link/tls/root_ca_certificate",
          zc_config_insert_json5(z_loan_mut(config), "transport/link/tls/root_ca_certificate", ca_json.c_str()));
    }

    if (!ssl_cfg.cert_file.empty()) {
      std::string cert_json = json_quote(ssl_cfg.cert_file);
      log_failure(
          "transport/link/tls/connect_certificate",
          zc_config_insert_json5(z_loan_mut(config), "transport/link/tls/connect_certificate", cert_json.c_str()));
      log_failure(
          "transport/link/tls/listen_certificate",
          zc_config_insert_json5(z_loan_mut(config), "transport/link/tls/listen_certificate", cert_json.c_str()));
    }

    if (!ssl_cfg.key_file.empty()) {
      std::string key_json = json_quote(ssl_cfg.key_file);
      log_failure(
          "transport/link/tls/connect_private_key",
          zc_config_insert_json5(z_loan_mut(config), "transport/link/tls/connect_private_key", key_json.c_str()));
      log_failure(
          "transport/link/tls/listen_private_key",
          zc_config_insert_json5(z_loan_mut(config), "transport/link/tls/listen_private_key", key_json.c_str()));
    }

    log_failure("transport/link/tls/verify_name_on_connect",
                zc_config_insert_json5(z_loan_mut(config), "transport/link/tls/verify_name_on_connect",
                                       ssl_cfg.verify_peer ? "true" : "false"));

    if (!ssl_cfg.cert_file.empty() && !ssl_cfg.key_file.empty() && !ssl_cfg.ca_file.empty()) {
      log_failure("transport/link/tls/enable_mtls",
                  zc_config_insert_json5(z_loan_mut(config), "transport/link/tls/enable_mtls", "true"));
    }

    if (!ssl_cfg.server_name.empty()) {
      VLOG_W(
          "ZenohFactory: ssl.server_name is not supported by the Zenoh 1.x config schema; use a TLS endpoint "
          "hostname instead.");
    }

    if (!ssl_cfg.key_password.empty()) {
      VLOG_W("ZenohFactory: ssl.key_password is not supported by the Zenoh 1.x config schema.");
    }

    if (!ssl_cfg.ciphers.empty()) {
      VLOG_W("ZenohFactory: ssl.ciphers is not supported by the Zenoh 1.x config schema.");
    }
  }

#endif

  z_result_t ret = Z_EINVAL;
#ifdef VLINK_ENABLE_ZENOH_PICO
  if VUNLIKELY (fragment_is_tcp && prop_ip.empty() && prop_peer.empty() && prop_listen.empty()) {
    z_drop(z_move(config));
    VLOG_E(
        "ZenohFactory: zenoh-pico TCP/TLS needs zenoh.peer, zenoh.ip or zenoh.listen; "
        "listen requires an explicit nonzero port.");
    return nullptr;
  }

  z_open_options_t open_options;
  z_open_options_default(&open_options);
  open_options.auto_start_read_task = false;
  open_options.auto_start_lease_task = false;
  ret = z_open(session.get(), z_move(config), &open_options);
#else
  ret = z_open(session.get(), z_move(config), nullptr);
#endif

  if VUNLIKELY (ret != Z_OK) {
    VLOG_E(
        "ZenohFactory: Failed to invoke [z_open] session,"
        " domain=",
        domain, " fragment=", fragment, " error=", +ret, ".");

    return nullptr;
  }

#ifdef VLINK_ENABLE_ZENOH_PICO
  ret = zp_start_read_task(z_loan_mut(*session), nullptr);

  if VUNLIKELY (ret != Z_OK) {
    VLOG_E("ZenohFactory: Failed to start zenoh-pico read task, error=", +ret, ".");
    return nullptr;
  }

  ret = zp_start_lease_task(z_loan_mut(*session), nullptr);

  if VUNLIKELY (ret != Z_OK) {
    VLOG_E("ZenohFactory: Failed to start zenoh-pico lease task, error=", +ret, ".");
    return nullptr;
  }

  for (const auto& endpoint : Helpers::split_any(prop_listen)) {
    if (is_udp_multicast_endpoint(endpoint)) {
      ret = zp_send_join(z_loan(*session), nullptr);

      if VUNLIKELY (ret != Z_OK) {
        VLOG_W("ZenohFactory: Failed to announce zenoh-pico multicast session, error=", +ret, ".");
      }

      break;
    }
  }
#endif

  session_map_[std::move(session_id)] = session;

  return session;
}

const Qos& ZenohFactory::find_qos(uint8_t impl_type, const std::string& name) {
  if (name.empty()) {
    if ((impl_type & kPublisher) || (impl_type & kSubscriber)) {
      return default_event_qos_;
    } else if ((impl_type & kServer) || (impl_type & kClient)) {
      return default_method_qos_;
    } else if ((impl_type & kSetter) || (impl_type & kGetter)) {
      return default_field_qos_;
    } else {
      VLOG_E("ZenohFactory: Found invalid qos.");
      static Qos invalid_qos;
      return invalid_qos;
    }
  } else {
    return ZenohTransport::find_qos(name);
  }
}

MessageLoop& ZenohFactory::get_message_loop() { return message_loop_; }

#ifdef VLINK_ENABLE_ZENOH_PICO
void ZenohFactory::register_local_server(const ZenohSessionPtr& session, const std::string& topic) {
  const LocalEndpoint endpoint{reinterpret_cast<uintptr_t>(session.get()), topic};
  std::vector<std::shared_ptr<ZenohClient>> clients;
  uint32_t count = 0;
  {
    std::lock_guard lock(local_liveliness_mtx_);

    count = ++local_server_counts_[endpoint];
    auto& entries = local_clients_[endpoint];

    for (auto iter = entries.begin(); iter != entries.end();) {
      auto client = iter->lock();

      if (client) {
        clients.push_back(std::move(client));
        ++iter;
      } else {
        iter = entries.erase(iter);
      }
    }
  }
  for (const auto& client : clients) {
    client->update_local_server_count(count);
  }
}

void ZenohFactory::unregister_local_server(const ZenohSessionPtr& session, const std::string& topic) {
  const LocalEndpoint endpoint{reinterpret_cast<uintptr_t>(session.get()), topic};
  std::vector<std::shared_ptr<ZenohClient>> clients;
  uint32_t count = 0;
  {
    std::lock_guard lock(local_liveliness_mtx_);

    auto server_iter = local_server_counts_.find(endpoint);

    if (server_iter != local_server_counts_.end()) {
      if (server_iter->second > 1) {
        count = --server_iter->second;
      } else {
        local_server_counts_.erase(server_iter);
      }
    }

    auto clients_iter = local_clients_.find(endpoint);

    if (clients_iter != local_clients_.end()) {
      for (auto iter = clients_iter->second.begin(); iter != clients_iter->second.end();) {
        auto client = iter->lock();

        if (client) {
          clients.push_back(std::move(client));
          ++iter;
        } else {
          iter = clients_iter->second.erase(iter);
        }
      }

      if (clients_iter->second.empty()) {
        local_clients_.erase(clients_iter);
      }
    }
  }
  for (const auto& client : clients) {
    client->update_local_server_count(count);
  }
}

void ZenohFactory::register_local_client(const ZenohSessionPtr& session, const std::string& topic,
                                         const std::shared_ptr<ZenohClient>& client) {
  const LocalEndpoint endpoint{reinterpret_cast<uintptr_t>(session.get()), topic};
  uint32_t count = 0;
  {
    std::lock_guard lock(local_liveliness_mtx_);

    auto& entries = local_clients_[endpoint];

    for (auto iter = entries.begin(); iter != entries.end();) {
      if (iter->expired()) {
        iter = entries.erase(iter);
      } else {
        ++iter;
      }
    }
    entries.emplace_back(client);
    auto server_iter = local_server_counts_.find(endpoint);

    if (server_iter != local_server_counts_.end()) {
      count = server_iter->second;
    }
  }
  client->update_local_server_count(count);
}

void ZenohFactory::unregister_local_client(const ZenohSessionPtr& session, const std::string& topic,
                                           const ZenohClient* client) {
  const LocalEndpoint endpoint{reinterpret_cast<uintptr_t>(session.get()), topic};
  std::lock_guard lock(local_liveliness_mtx_);

  auto clients_iter = local_clients_.find(endpoint);

  if (clients_iter == local_clients_.end()) {
    return;
  }

  auto& entries = clients_iter->second;
  for (auto iter = entries.begin(); iter != entries.end();) {
    auto target = iter->lock();

    if (!target || target.get() == client) {
      iter = entries.erase(iter);
    } else {
      ++iter;
    }
  }

  if (entries.empty()) {
    local_clients_.erase(clients_iter);
  }
}

void ZenohFactory::register_local_getter(const ZenohSessionPtr& session, const std::string& topic) {
  const LocalEndpoint endpoint{reinterpret_cast<uintptr_t>(session.get()), topic};
  std::vector<std::shared_ptr<ZenohPublisher>> setters;
  {
    std::lock_guard lock(local_liveliness_mtx_);

    auto& field = local_fields_[endpoint];
    ++field.getters;

    for (const auto& [ptr, entry] : field.setters) {
      auto setter = entry.lock();

      if (setter) {
        setters.push_back(std::move(setter));
      }
    }
  }

  for (const auto& setter : setters) {
    setter->traverse_sub_connect_callback([](NodeImpl*, const auto& callback) { callback(true); });
  }
}

void ZenohFactory::unregister_local_getter(const ZenohSessionPtr& session, const std::string& topic) {
  const LocalEndpoint endpoint{reinterpret_cast<uintptr_t>(session.get()), topic};
  std::lock_guard lock(local_liveliness_mtx_);

  auto iter = local_fields_.find(endpoint);

  if (iter != local_fields_.end()) {
    --iter->second.getters;

    if (iter->second.getters == 0 && iter->second.setters.empty()) {
      local_fields_.erase(iter);
    }
  }
}

void ZenohFactory::register_local_setter(const ZenohSessionPtr& session, const std::string& topic,
                                         const std::shared_ptr<ZenohPublisher>& setter) {
  const LocalEndpoint endpoint{reinterpret_cast<uintptr_t>(session.get()), topic};
  bool has_getters = false;
  {
    std::lock_guard lock(local_liveliness_mtx_);

    auto& field = local_fields_[endpoint];
    field.setters.emplace(setter.get(), setter);
    has_getters = field.getters != 0;
  }

  if (has_getters) {
    setter->traverse_sub_connect_callback([](NodeImpl*, const auto& callback) { callback(true); });
  }
}

void ZenohFactory::unregister_local_setter(const ZenohSessionPtr& session, const std::string& topic,
                                           const ZenohPublisher* setter) {
  const LocalEndpoint endpoint{reinterpret_cast<uintptr_t>(session.get()), topic};
  std::lock_guard lock(local_liveliness_mtx_);

  auto iter = local_fields_.find(endpoint);

  if (iter != local_fields_.end()) {
    iter->second.setters.erase(setter);

    if (iter->second.getters == 0 && iter->second.setters.empty()) {
      local_fields_.erase(iter);
    }
  }
}
#endif

static uint32_t& tls_zenoh_callback_depth() noexcept {
  thread_local uint32_t depth = 0U;
  return depth;
}

// ZenohCallbackScopeGuard
struct ZenohCallbackScopeGuard final {
  uint32_t& depth;

  explicit ZenohCallbackScopeGuard(uint32_t& d) noexcept : depth(d) { ++depth; }
  ZenohCallbackScopeGuard(const ZenohCallbackScopeGuard&) = delete;
  ZenohCallbackScopeGuard& operator=(const ZenohCallbackScopeGuard&) = delete;
  ~ZenohCallbackScopeGuard() noexcept { --depth; }
};

// ZenohDeferredDropTask
template <typename DropT>
struct ZenohDeferredDropTask final {
  DropT* ptr{nullptr};

  explicit ZenohDeferredDropTask(DropT* p) noexcept : ptr(p) {}
  ZenohDeferredDropTask(const ZenohDeferredDropTask&) = delete;
  ZenohDeferredDropTask& operator=(const ZenohDeferredDropTask&) = delete;
  ZenohDeferredDropTask(ZenohDeferredDropTask&& other) noexcept : ptr(std::exchange(other.ptr, nullptr)) {}

  ZenohDeferredDropTask& operator=(ZenohDeferredDropTask&& other) noexcept {
    if (this != &other) {
      release();
      ptr = std::exchange(other.ptr, nullptr);
    }

    return *this;
  }

  ~ZenohDeferredDropTask() { release(); }

  void operator()() noexcept { release(); }

  void release() noexcept {
    DropT* target = std::exchange(ptr, nullptr);

    if (!target) {
      return;
    }

    if VUNLIKELY (tls_zenoh_callback_depth() > 0U) {
      if VUNLIKELY (Utils::is_terminating()) {
        return;
      }

      try {
        std::thread([target]() { delete target; }).detach();
      } catch (const std::exception&) {
        VLOG_W("ZenohFactory: Failed to defer Zenoh drop off callback thread.");
      }

      return;
    }

    delete target;
  }
};

template <typename DropT>
static void defer_zenoh_drop(DropT* raw) {
  ZenohDeferredDropTask<DropT> task(raw);

  ZenohDeferLockGuard defer_lock(zenoh_defer_spinlock());

  if VLIKELY (zenoh_factory_loop_alive().load(std::memory_order_acquire)) {
    (void)ZenohFactory::get().get_message_loop().post_task(std::move(task));
  }
}

#ifdef VLINK_ENABLE_ZENOH_PICO
// ZenohPicoWeakContext
template <typename ObjectT>
struct ZenohPicoWeakContext final {
  std::weak_ptr<ObjectT> object;
  std::shared_ptr<std::atomic_bool> dropped;
};
#endif

// ZenohDeferredServerDrop
struct ZenohDeferredServerDrop final {
  std::shared_ptr<z_owned_session_t> session;
  z_owned_liveliness_token_t liveliness_token{};
  z_owned_queryable_t server{};

  ZenohDeferredServerDrop() {
    z_internal_null(&liveliness_token);
    z_internal_null(&server);
  }
  ZenohDeferredServerDrop(const ZenohDeferredServerDrop&) = delete;
  ZenohDeferredServerDrop& operator=(const ZenohDeferredServerDrop&) = delete;
  ZenohDeferredServerDrop(ZenohDeferredServerDrop&&) = delete;
  ZenohDeferredServerDrop& operator=(ZenohDeferredServerDrop&&) = delete;

  ~ZenohDeferredServerDrop() {
    z_drop(z_move(liveliness_token));
    z_drop(z_move(server));
  }
};

// ZenohDeferredClientDrop
struct ZenohDeferredClientDrop final {
  std::shared_ptr<z_owned_session_t> session;
  z_owned_subscriber_t liveliness_sub{};

  ZenohDeferredClientDrop() { z_internal_null(&liveliness_sub); }
  ZenohDeferredClientDrop(const ZenohDeferredClientDrop&) = delete;
  ZenohDeferredClientDrop& operator=(const ZenohDeferredClientDrop&) = delete;
  ZenohDeferredClientDrop(ZenohDeferredClientDrop&&) = delete;
  ZenohDeferredClientDrop& operator=(ZenohDeferredClientDrop&&) = delete;

  ~ZenohDeferredClientDrop() { z_drop(z_move(liveliness_sub)); }
};

// ZenohServer
ZenohServer::ZenohServer(const ZenohID& id) {
  z_internal_null(&liveliness_token_);
  z_internal_null(&server_);
  query_map_.reserve(16U);
  query_deadlines_.reserve(16U);

  static auto& factory = ZenohFactory::get();

  const auto& [impl_type, address, event, domain, depth, qos, fragment, properties, priority] = id;

  auto timeout_iter = properties.find("zenoh.deferred_timeout_ms");

  if (timeout_iter != properties.end()) {
    uint32_t parsed = 0;
    const auto* begin = timeout_iter->second.data();
    const auto* end = begin + timeout_iter->second.size();
    auto [ptr, error] = std::from_chars(begin, end, parsed);

    if (error == std::errc() && ptr == end && parsed > 0) {
      deferred_timeout_ms_ = parsed;
    } else {
      VLOG_W("ZenohFactory: Invalid zenoh.deferred_timeout_ms='", timeout_iter->second, "', using 60000 milliseconds.");
    }
  }

#if VLINK_ZENOH_SHM_AVAILABLE
  shm_.configure(zenoh_shm_enabled_from(fragment, properties), zenoh_shm_blocking_from(properties),
                 zenoh_shm_loan_threshold_from(properties));
#endif

  topic_ = ZenohFactory::get_topic(address, event, domain);

  guid_ = std::hash<std::string>{}(topic_) ^ (reinterpret_cast<uint64_t>(this) << 32);

  z_queryable_options_default(&options_);

  const auto& target_qos = factory.find_qos(impl_type, qos);

  options_.complete = true;

  if (target_qos.valid) {
    congestion_control_ = target_qos.reliability.kind == Qos::Reliability::kReliable ? Z_CONGESTION_CONTROL_BLOCK
                                                                                     : Z_CONGESTION_CONTROL_DROP;
    priority_ = ZenohFactory::convert_priority(target_qos.additions.priority);
    is_express_ = target_qos.additions.is_express;
  }

  session_ = factory.get_session(domain, zenoh_depth_from_qos(depth, target_qos), fragment, properties);

  if VUNLIKELY (!session_ || !z_internal_check(*session_)) {
    VLOG_F("ZenohFactory: Server session is invalid.");
    return;
  }

  const uint32_t cleanup_interval = std::max<uint32_t>(100, std::min<uint32_t>(1000, deferred_timeout_ms_ / 4));
  query_cleanup_timer_.emplace(&factory.get_message_loop(), cleanup_interval, Timer::kInfinite,
                               [this]() { cleanup_expired_queries(); });
  query_cleanup_timer_->start();

  z_result_t ret = Z_EINVAL;

  ret = z_view_keyexpr_from_str(&keyexpr_, topic_.c_str());

  if VUNLIKELY (ret != Z_OK) {
    VLOG_F("ZenohFactory: Failed to invoke server [z_view_keyexpr_from_str].");
    return;
  }

  liveliness_key_ = topic_ + "/@server";
  ret = z_view_keyexpr_from_str(&liveliness_keyexpr_, liveliness_key_.c_str());

  if VUNLIKELY (ret != Z_OK) {
    VLOG_F("ZenohFactory: Failed to invoke server liveliness [z_view_keyexpr_from_str].");
    return;
  }

  keyexpr_ready_ = true;
}

ZenohServer::~ZenohServer() {
  query_cleanup_timer_.reset();
#ifdef VLINK_ENABLE_ZENOH_PICO
  if (local_server_registered_) {
    ZenohFactory::get().unregister_local_server(session_, topic_);
    local_server_registered_ = false;
  }
#endif

  if VUNLIKELY (tls_zenoh_callback_depth() > 0U && (z_internal_check(liveliness_token_) || z_internal_check(server_))) {
    if (!Utils::is_terminating()) {
      auto* raw = new (std::nothrow) ZenohDeferredServerDrop();

      if VLIKELY (raw != nullptr) {
        raw->session = session_;
        z_take(&raw->liveliness_token, z_move(liveliness_token_));
        z_take(&raw->server, z_move(server_));
        defer_zenoh_drop(raw);
      } else {
        VLOG_W("ZenohFactory: Failed to allocate deferred server drop.");
      }
    }
  } else {
    z_drop(z_move(liveliness_token_));
    z_drop(z_move(server_));
  }

  {
    std::lock_guard lock(query_mtx_);

    for (auto& [req_id, query] : query_map_) {
      z_drop(z_move(query));
    }

    query_map_.clear();
    query_deadlines_.clear();
  }
}

std::any ZenohServer::get_native_handle() const { return this; }

void ZenohServer::start() {
  if VUNLIKELY (!keyexpr_ready_ || !session_ || !z_internal_check(*session_) ||
                started_.load(std::memory_order_acquire)) {
    return;
  }

  std::unique_lock start_lock(start_mtx_);

  if (started_.load(std::memory_order_acquire)) {
    return;
  }

#ifdef VLINK_ENABLE_ZENOH_PICO
  std::shared_ptr<std::atomic_bool> drop_flag;
  ZenohPicoWeakContext<ZenohServer>* callback_ctx = nullptr;

  try {
    drop_flag = std::make_shared<std::atomic_bool>(false);
    callback_ctx = new (std::nothrow) ZenohPicoWeakContext<ZenohServer>{weak_from_this(), drop_flag};
  } catch (const std::exception&) {
    callback_ctx = nullptr;
  }
#else
  auto* callback_ctx = new (std::nothrow) std::weak_ptr<ZenohServer>(weak_from_this());
#endif

  if VUNLIKELY (!callback_ctx) {
    VLOG_F("ZenohFactory: Failed to allocate server callback context.");
    return;
  }

  z_owned_closure_query_t closure;
  z_closure_query(&closure, ZenohServer::on_data_callback, ZenohServer::on_callback_drop, callback_ctx);

  z_result_t ret = z_declare_queryable(z_loan(*session_), &server_, z_loan(keyexpr_), z_move(closure), &options_);

  if VUNLIKELY (ret != Z_OK) {
#ifdef VLINK_ENABLE_ZENOH_PICO
    if (!drop_flag->load(std::memory_order_acquire)) {
      delete callback_ctx;
    }
#endif
    VLOG_F("ZenohFactory: Failed to invoke [z_declare_queryable].");
    return;
  }

  z_liveliness_token_options_t liveliness_opts;
  z_liveliness_token_options_default(&liveliness_opts);

  ret =
      z_liveliness_declare_token(z_loan(*session_), &liveliness_token_, z_loan(liveliness_keyexpr_), &liveliness_opts);

  if VUNLIKELY (ret != Z_OK) {
    z_drop(z_move(server_));
    VLOG_F("ZenohFactory: Failed to invoke [z_liveliness_declare_token].");
    return;
  }

#ifdef VLINK_ENABLE_ZENOH_PICO
  auto self = shared_from_this();
#endif
  started_.store(true, std::memory_order_release);
  start_lock.unlock();

#ifdef VLINK_ENABLE_ZENOH_PICO
  ZenohFactory::get().register_local_server(session_, topic_);
  local_server_registered_ = true;
#endif
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
bool ZenohServer::is_support_loan() const {
#if VLINK_ZENOH_SHM_AVAILABLE
  return shm_.is_support_loan(session_);
#else
  return false;
#endif
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
Bytes ZenohServer::loan(uint64_t channel, int64_t size) {
  (void)channel;

#if VLINK_ZENOH_SHM_AVAILABLE
  return shm_.loan(session_, size);
#else
  (void)size;
  return Bytes();
#endif
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
bool ZenohServer::release(const Bytes& bytes) {
#if VLINK_ZENOH_SHM_AVAILABLE
  return shm_.release(bytes);
#else
  (void)bytes;
  return false;
#endif
}

bool ZenohServer::reply(uint64_t channel, uint64_t req_id, const Bytes& resp_data) {
  z_loaned_query_t* inline_query = find_active_zenoh_query(this, req_id);

  ZenohHeader header{guid_, 0, channel, req_id};
  z_owned_bytes_t attachment;

  if VUNLIKELY (!ZenohFactory::write_header(header, &attachment)) {
    VLOG_E("ZenohFactory: Failed to build reply attachment header.");
    release(resp_data);

    if (!inline_query) {
      drop_query(req_id);
    }

    return false;
  }

  z_owned_bytes_t payload;

  if VUNLIKELY (!build_payload(&payload, resp_data)) {
    VLOG_E("ZenohFactory: Failed to build reply payload.");
    z_drop(z_move(attachment));

    if (!inline_query) {
      drop_query(req_id);
    }

    return false;
  }

  z_query_reply_options_t reply_options;
  z_query_reply_options_default(&reply_options);
  reply_options.congestion_control = congestion_control_;
  reply_options.priority = priority_;
  reply_options.is_express = is_express_;
  reply_options.attachment = z_move(attachment);

  if VLIKELY (inline_query) {
    return z_query_reply(inline_query, z_loan(keyexpr_), z_move(payload), &reply_options) == Z_OK;
  }

  z_owned_query_t query;
  z_internal_null(&query);

  {
    std::lock_guard lock(query_mtx_);
    auto iter = query_map_.find(req_id);

    if VUNLIKELY (iter == query_map_.end()) {
      VLOG_E("ZenohFactory: Cannot find query.");
      z_drop(z_move(attachment));
      z_drop(z_move(payload));
      return false;
    }

    z_take(&query, z_move(iter->second));
    query_map_.erase(iter);
    query_deadlines_.erase(req_id);
  }

  z_result_t ret = z_query_reply(z_loan(query), z_loan(keyexpr_), z_move(payload), &reply_options);
  z_drop(z_move(query));

  return ret == Z_OK;
}

void ZenohServer::process_message(uint64_t channel, uint64_t seq, uint64_t requested_timeout, ZenohPayloadView& payload,
                                  z_loaned_query_t* query) {
  struct RequestVisitContext final {
    uint64_t channel{0U};
    uint64_t seq{0U};
    uint64_t requested_timeout{0U};
    ZenohPayloadView* payload{nullptr};
    z_loaned_query_t* query{nullptr};
    NodeImpl* owner{nullptr};
    uint64_t owner_token{0U};
    MessageLoop* target_loop{nullptr};
    NodeImpl::LoopGatePtr loop_gate;
    std::shared_ptr<ZenohPayloadView> retained;
    bool loop_needs_query{false};
  };

  RequestVisitContext ctx{channel, seq, requested_timeout, &payload, query, nullptr, 0U, nullptr, {}, {}, false};

  traverse_req_resp_callback([this, &ctx](NodeImpl* impl, const auto& callback) {
    const auto* transport_ptr = impl->get_target_transport<ZenohTransport>();

    if VUNLIKELY (static_cast<uint64_t>(transport_ptr->hash_code) != ctx.channel ||
                  impl->has_suspend.load(std::memory_order_acquire)) {
      ignore_called();
      return;
    }

    if VUNLIKELY (has_called()) {
      VLOG_F(*transport_ptr, "Two identical service requests.");
      return;
    }

    auto* server = static_cast<ServerImpl*>(impl);
    auto* message_loop = impl->get_message_loop();

    if (message_loop) {
      ctx.owner = impl;
      ctx.owner_token = get_impl_token(impl);
      ctx.target_loop = message_loop;
      ctx.loop_gate = impl->get_loop_gate();
      ctx.retained = ctx.payload->retain();
      ctx.loop_needs_query = server->is_resp_type;
      return;
    }

    const auto req_bytes = Bytes::shallow_copy(ctx.payload->data, ctx.payload->size);

    if (server->is_resp_type) {
      Bytes resp_bytes;

      if VLIKELY (server->is_sync_type.load(std::memory_order_acquire)) {
        ActiveZenohQueryGuard active_guard(this, ctx.seq, ctx.query);
        callback(ctx.seq, req_bytes, &resp_bytes);
      } else {
        if VUNLIKELY (!store_query(ctx.seq, ctx.requested_timeout, ctx.query)) {
          return;
        }

        callback(ctx.seq, req_bytes, &resp_bytes);
      }
    } else {
      callback(ctx.seq, req_bytes, nullptr);
    }
  });

  if (ctx.target_loop) {
    if (ctx.loop_needs_query) {
      if VUNLIKELY (!store_query(seq, requested_timeout, query)) {
        return;
      }
    }

    const bool posted = NodeImpl::post_to_loop_gate(
        ctx.loop_gate, ctx.target_loop,
        [weak_self = weak_from_this(), owner = ctx.owner, owner_token = ctx.owner_token, target_loop = ctx.target_loop,
         seq, payload = std::move(ctx.retained)]() {
          auto self = weak_self.lock();

          if VUNLIKELY (!self) {
            return;
          }

          bool is_deferred = false;

          self->invoke_req_resp_callback(owner, [&self, owner_token, target_loop, &payload, seq, &is_deferred](
                                                    NodeImpl* target, const auto& target_callback) {
            if VUNLIKELY (self->get_impl_token(target) != owner_token || target->get_message_loop() != target_loop ||
                          target->has_suspend.load(std::memory_order_acquire)) {
              return;
            }

            const auto bytes = Bytes::shallow_copy(payload->data, payload->size);
            auto* server = static_cast<ServerImpl*>(target);
            const bool is_resp = server->is_resp_type;
            is_deferred = is_resp && !server->is_sync_type.load(std::memory_order_acquire);
            Bytes response;

            target_callback(seq, bytes, is_resp ? &response : nullptr);
          });

          if (!is_deferred) {
            self->drop_query(seq);
          }
        });

    if (!posted && ctx.loop_needs_query) {
      drop_query(seq);
    }
  }
}

void ZenohServer::on_data_callback(z_loaned_query_t* query, void* context) {
  ZenohCallbackScopeGuard scope_guard(tls_zenoh_callback_depth());

#ifdef VLINK_ENABLE_ZENOH_PICO
  auto instance = static_cast<ZenohPicoWeakContext<ZenohServer>*>(context)->object.lock();
#else
  auto instance = static_cast<std::weak_ptr<ZenohServer>*>(context)->lock();
#endif

  if VUNLIKELY (!instance) {
    return;
  }

  ZenohHeader header;

  if VUNLIKELY (!ZenohFactory::read_header(header, z_query_attachment(query))) {
    VLOG_E("ZenohFactory: Failed to read server header.");
    return;
  }

  ZenohPayloadView payload;

  if VUNLIKELY (!payload.load(z_query_payload(query))) {
    VLOG_E("ZenohFactory: Failed to read server payload.");
    return;
  }

  instance->process_message(header.channel, header.seq, header.timestamp, payload, query);
}

void ZenohServer::on_callback_drop(void* context) {
#ifdef VLINK_ENABLE_ZENOH_PICO
  auto* ctx = static_cast<ZenohPicoWeakContext<ZenohServer>*>(context);

  if (ctx != nullptr) {
    if (ctx->dropped) {
      ctx->dropped->store(true, std::memory_order_release);
    }

    delete ctx;
  }
#else
  delete static_cast<std::weak_ptr<ZenohServer>*>(context);
#endif
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
bool ZenohServer::build_payload(z_owned_bytes_t* payload, const Bytes& bytes) {
#if VLINK_ZENOH_SHM_AVAILABLE
  return shm_.build_payload(payload, bytes);
#else
  return z_bytes_copy_from_buf(payload, bytes.data(), bytes.size()) == Z_OK;
#endif
}

bool ZenohServer::store_query(uint64_t req_id, uint64_t requested_timeout, z_loaned_query_t* query) {
  z_owned_query_t kept_query;
  z_internal_null(&kept_query);

  if VUNLIKELY (!keep_query_for_deferred_reply(&kept_query, query)) {
    VLOG_E("ZenohFactory: Failed to keep query for deferred reply.");
    return false;
  }

  std::lock_guard lock(query_mtx_);
  auto [iter, inserted] = query_map_.emplace(req_id, z_owned_query_t());

  if VUNLIKELY (!inserted) {
    VLOG_W("ZenohFactory: Duplicate query sequence received, replacing old query. seq=", req_id, ".");
    z_drop(z_move(iter->second));
  }

  z_take(&iter->second, z_move(kept_query));
  query_deadlines_.erase(req_id);

  if (requested_timeout != std::numeric_limits<uint64_t>::max()) {
    const uint64_t retention_ms =
        requested_timeout > 0 ? std::min<uint64_t>(requested_timeout, deferred_timeout_ms_) : deferred_timeout_ms_;
    query_deadlines_[req_id] = std::chrono::steady_clock::now() + std::chrono::milliseconds(retention_ms);
  }

  return true;
}

void ZenohServer::drop_query(uint64_t req_id) {
  std::lock_guard lock(query_mtx_);

  if VLIKELY (query_map_.empty()) {
    return;
  }

  auto iter = query_map_.find(req_id);

  if (iter != query_map_.end()) {
    z_drop(z_move(iter->second));
    query_map_.erase(iter);
  }

  query_deadlines_.erase(req_id);
}

void ZenohServer::cleanup_expired_queries() {
  std::lock_guard lock(query_mtx_);

  if VLIKELY (query_deadlines_.empty()) {
    return;
  }

  const auto now = std::chrono::steady_clock::now();

  for (auto iter = query_deadlines_.begin(); iter != query_deadlines_.end();) {
    if (iter->second > now) {
      ++iter;
      continue;
    }

    auto query_iter = query_map_.find(iter->first);

    if (query_iter != query_map_.end()) {
      z_drop(z_move(query_iter->second));
      query_map_.erase(query_iter);
    }

    iter = query_deadlines_.erase(iter);
  }
}

// ZenohClient
ZenohClient::ZenohClient(const ZenohID& id) {
  z_internal_null(&liveliness_sub_);
  callbacks_.reserve(16U);

  static auto& factory = ZenohFactory::get();

  const auto& [impl_type, address, event, domain, depth, qos, fragment, properties, priority] = id;

#if VLINK_ZENOH_SHM_AVAILABLE
  shm_.configure(zenoh_shm_enabled_from(fragment, properties), zenoh_shm_blocking_from(properties),
                 zenoh_shm_loan_threshold_from(properties));
#endif

  topic_ = ZenohFactory::get_topic(address, event, domain);

  guid_ = decode_u64be(Uuid::generate_random().bytes().data() + sizeof(guid_));

  const auto& target_qos = factory.find_qos(impl_type, qos);

  session_ = factory.get_session(domain, zenoh_depth_from_qos(depth, target_qos), fragment, properties);

  target_ = Z_QUERY_TARGET_DEFAULT;

  if (target_qos.valid) {
    congestion_control_ = target_qos.reliability.kind == Qos::Reliability::kReliable ? Z_CONGESTION_CONTROL_BLOCK
                                                                                     : Z_CONGESTION_CONTROL_DROP;
    priority_ = ZenohFactory::convert_priority(target_qos.additions.priority);
    is_express_ = target_qos.additions.is_express;
  }

  if (priority >= 0) {
    priority_ = convert_network_priority(priority);
  }

  z_result_t ret = Z_EINVAL;

  ret = z_view_keyexpr_from_str(&keyexpr_, topic_.c_str());

  if VUNLIKELY (ret != Z_OK) {
    VLOG_F("ZenohFactory: Failed to invoke client [z_view_keyexpr_from_str].");
    return;
  }

  if VUNLIKELY (!session_ || !z_internal_check(*session_)) {
    VLOG_F("ZenohFactory: Client session is invalid.");
    return;
  }

  liveliness_key_ = topic_ + "/@server";

  ret = z_view_keyexpr_from_str(&liveliness_keyexpr_, liveliness_key_.c_str());

  if VUNLIKELY (ret != Z_OK) {
    VLOG_F("ZenohFactory: Failed to invoke client liveliness [z_view_keyexpr_from_str].");
    return;
  }

  keyexpr_ready_ = true;
}

ZenohClient::~ZenohClient() {
#ifdef VLINK_ENABLE_ZENOH_PICO
  if (local_client_registered_.exchange(false, std::memory_order_acq_rel)) {
    ZenohFactory::get().unregister_local_client(session_, topic_, this);
  }
#endif

  if VUNLIKELY (tls_zenoh_callback_depth() > 0U && z_internal_check(liveliness_sub_)) {
    if (!Utils::is_terminating()) {
      auto* raw = new (std::nothrow) ZenohDeferredClientDrop();

      if VLIKELY (raw != nullptr) {
        raw->session = session_;
        z_take(&raw->liveliness_sub, z_move(liveliness_sub_));
        defer_zenoh_drop(raw);
      } else {
        VLOG_W("ZenohFactory: Failed to allocate deferred client drop.");
      }
    }

    return;
  }

  z_drop(z_move(liveliness_sub_));
}

std::any ZenohClient::get_native_handle() const { return this; }

bool ZenohClient::is_connected() const { return has_connected_.load(std::memory_order_acquire); }

void ZenohClient::start_liveliness() {
  if VUNLIKELY (!keyexpr_ready_ || !session_ || !z_internal_check(*session_)) {
    return;
  }

  bool expected = false;

  if (!liveliness_started_.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                   std::memory_order_relaxed)) {
    return;
  }

#ifdef VLINK_ENABLE_ZENOH_PICO
  std::shared_ptr<std::atomic_bool> drop_flag;
  ZenohPicoWeakContext<ZenohClient>* callback_ctx = nullptr;

  try {
    drop_flag = std::make_shared<std::atomic_bool>(false);
    callback_ctx = new (std::nothrow) ZenohPicoWeakContext<ZenohClient>{weak_from_this(), drop_flag};
  } catch (const std::exception&) {
    callback_ctx = nullptr;
  }
#else
  auto* callback_ctx = new (std::nothrow) std::weak_ptr<ZenohClient>(weak_from_this());
#endif

  if VUNLIKELY (!callback_ctx) {
    liveliness_started_.store(false, std::memory_order_release);
    VLOG_F("ZenohFactory: Failed to allocate client liveliness callback context.");
    return;
  }

  z_owned_closure_sample_t liveliness_closure;
  z_closure(&liveliness_closure, ZenohClient::on_liveliness_change, ZenohClient::on_liveliness_drop, callback_ctx);

  z_liveliness_subscriber_options_t liveliness_options;
  z_liveliness_subscriber_options_default(&liveliness_options);
  liveliness_options.history = true;

  const z_result_t ret =
      z_liveliness_declare_subscriber(z_loan(*session_), &liveliness_sub_, z_loan(liveliness_keyexpr_),
                                      z_move(liveliness_closure), &liveliness_options);

  if VUNLIKELY (ret != Z_OK) {
#ifdef VLINK_ENABLE_ZENOH_PICO
    if (!drop_flag->load(std::memory_order_acquire)) {
      delete callback_ctx;
    }
#endif
    liveliness_started_.store(false, std::memory_order_release);
    VLOG_F("ZenohFactory: Failed to invoke [z_liveliness_declare_subscriber].");
    return;
  }

#ifdef VLINK_ENABLE_ZENOH_PICO
  if (!local_client_registered_.exchange(true, std::memory_order_acq_rel)) {
    ZenohFactory::get().register_local_client(session_, topic_, shared_from_this());
  }
#endif
}

#ifdef VLINK_ENABLE_ZENOH_PICO
void ZenohClient::update_local_server_count(uint32_t count) {
  local_server_count_.store(count, std::memory_order_release);
  update_connection_state();
}
#endif

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
bool ZenohClient::is_support_loan() const {
#if VLINK_ZENOH_SHM_AVAILABLE
  return shm_.is_support_loan(session_);
#else
  return false;
#endif
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
Bytes ZenohClient::loan(uint64_t channel, int64_t size) {
  (void)channel;

#if VLINK_ZENOH_SHM_AVAILABLE
  return shm_.loan(session_, size);
#else
  (void)size;
  return Bytes();
#endif
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
bool ZenohClient::release(const Bytes& bytes) {
#if VLINK_ZENOH_SHM_AVAILABLE
  return shm_.release(bytes);
#else
  (void)bytes;
  return false;
#endif
}

bool ZenohClient::call(NodeImpl* owner, uint64_t channel, const Bytes& req_data, NodeImpl::MsgCallback&& callback,
                       int timeout_ms, bool dispatch, AckManager::RequestPtr ack_request, uint64_t impl_token) {
  if VUNLIKELY (!is_connected() || (callback && dispatch && impl_token == 0U)) {
    release(req_data);
    return false;
  }

  z_owned_bytes_t payload;

  uint64_t seq_guid = Helpers::hash_combine(guid_, seq_.fetch_add(1, std::memory_order_relaxed) + 1);

  const uint64_t requested_timeout =
      timeout_ms < 0 ? std::numeric_limits<uint64_t>::max() : static_cast<uint64_t>(timeout_ms);
  ZenohHeader header{guid_, requested_timeout, channel, seq_guid};

  z_owned_bytes_t attachment;

  if VUNLIKELY (!ZenohFactory::write_header(header, &attachment)) {
    VLOG_E("ZenohFactory: Failed to build client attachment header.");
    release(req_data);
    return false;
  }

  if VUNLIKELY (!build_payload(&payload, req_data)) {
    VLOG_E("ZenohFactory: Failed to build client payload.");
    z_drop(z_move(attachment));
    return false;
  }

  z_get_options_t opts;
  z_get_options_default(&opts);
  opts.target = target_;
  opts.congestion_control = congestion_control_;
  opts.priority = priority_;
  opts.is_express = is_express_;
  opts.attachment = z_move(attachment);
  opts.payload = z_move(payload);
#if defined(VLINK_ENABLE_ZENOH_PICO) && Z_FEATURE_LOCAL_QUERYABLE == 1
  if (local_server_count_.load(std::memory_order_acquire) > 0) {
    opts.allowed_destination = Z_LOCALITY_SESSION_LOCAL;
  }
#endif

  opts.timeout_ms = requested_timeout;

  z_owned_closure_reply_t reply_closure;
  const bool has_callback = static_cast<bool>(callback);

  if VLIKELY (has_callback) {
    z_closure_reply(&reply_closure, ZenohClient::on_data_callback, ZenohClient::on_reply_drop,
                    new ZenohReplyContext{weak_from_this(), seq_guid});

    std::lock_guard lock(mtx_);
    callbacks_[seq_guid] =
        PendingCall{owner, impl_token, channel, std::move(callback), std::move(ack_request), dispatch};
  } else {
    z_closure_reply(&reply_closure, nullptr, nullptr, nullptr);
  }

  z_result_t ret = z_get(z_loan(*session_), z_loan(keyexpr_), "", z_move(reply_closure), &opts);

  if VUNLIKELY (ret != Z_OK) {
    if VLIKELY (has_callback) {
      std::lock_guard lock(mtx_);
      callbacks_.erase(seq_guid);
    }

    if (z_internal_closure_reply_check(&reply_closure)) {
      z_drop(z_move(reply_closure));
    }

    return false;
  }

  return true;
}

void ZenohClient::cancel_calls(NodeImpl* owner) {
  std::lock_guard lock(mtx_);

  for (auto iter = callbacks_.begin(); iter != callbacks_.end();) {
    if (iter->second.owner == owner) {
      iter = callbacks_.erase(iter);
    } else {
      ++iter;
    }
  }
}

void ZenohClient::on_data_callback(z_loaned_reply_t* reply, void* context) {
  ZenohCallbackScopeGuard scope_guard(tls_zenoh_callback_depth());

  auto* reply_context = static_cast<ZenohReplyContext*>(context);
  auto instance = reply_context->instance.lock();

  if VUNLIKELY (!instance) {
    return;
  }

  if VUNLIKELY (!z_reply_is_ok(reply)) {
    VLOG_E("ZenohFactory: Client received an error reply.");
    return;
  }

  const z_loaned_sample_t* sample = z_reply_ok(reply);

  ZenohHeader header;

  if VUNLIKELY (!ZenohFactory::read_header(header, z_sample_attachment(sample))) {
    VLOG_E("ZenohFactory: Failed to read client header.");
    return;
  }

  if VUNLIKELY (header.seq != reply_context->seq) {
    return;
  }

  ZenohPayloadView payload;

  if VUNLIKELY (!payload.load(z_sample_payload(sample))) {
    VLOG_E("ZenohFactory: Failed to read client payload.");
    return;
  }

  Bytes resp_bytes = Bytes::shallow_copy(payload.data, payload.size);

  PendingCall pending;

  {
    std::lock_guard lock(instance->mtx_);

    auto iter = instance->callbacks_.find(header.seq);

    if VLIKELY (iter != instance->callbacks_.end() && iter->second.channel == header.channel) {
      pending = std::move(iter->second);
      instance->callbacks_.erase(iter);
      reply_context->handled.store(true, std::memory_order_release);
    }
  }

  if VLIKELY (pending.callback) {
    if (!pending.dispatch) {
      AckManager::notify(std::move(pending.ack), [&pending, &resp_bytes]() { pending.callback(resp_bytes); });
      return;
    }

    MessageLoop* target_loop = nullptr;
    NodeImpl::LoopGatePtr loop_gate{};
    std::shared_ptr<ZenohPayloadView> retained{};

    instance->invoke_callback(pending.owner, pending.token,
                              [&pending, &target_loop, &loop_gate, &retained, &payload, &resp_bytes]() {
                                auto* message_loop = pending.owner->get_message_loop();

                                if (message_loop) {
                                  target_loop = message_loop;
                                  loop_gate = pending.owner->get_loop_gate();
                                  retained = payload.retain();
                                } else {
                                  pending.callback(resp_bytes);
                                }
                              });

    if (target_loop) {
      NodeImpl::post_to_loop_gate(
          loop_gate, target_loop,
          [weak_self = instance->weak_from_this(), owner = pending.owner, token = pending.token, target_loop,
           callback = std::move(pending.callback), payload = std::move(retained)]() {
            auto self = weak_self.lock();

            if VUNLIKELY (!self) {
              return;
            }

            bool attached = false;

            self->invoke_callback(owner, token, [&attached, owner, target_loop]() {
              attached = owner->get_message_loop() == target_loop;
            });

            if VLIKELY (attached) {
              callback(Bytes::shallow_copy(payload->data, payload->size));
            }
          });
    }
  }
}

void ZenohClient::on_reply_drop(void* context) {
  ZenohCallbackScopeGuard scope_guard(tls_zenoh_callback_depth());
  std::unique_ptr<ZenohReplyContext> reply_context(static_cast<ZenohReplyContext*>(context));

  if VLIKELY (reply_context->handled.load(std::memory_order_acquire)) {
    return;
  }

  auto instance = reply_context->instance.lock();

  if (instance) {
    AckManager::RequestPtr ack;
    {
      std::lock_guard lock(instance->mtx_);
      auto iter = instance->callbacks_.find(reply_context->seq);

      if (iter != instance->callbacks_.end()) {
        ack = std::move(iter->second.ack);
        instance->callbacks_.erase(iter);
      }
    }

    if (ack) {
      AckManager::cancel(ack);
    }
  }
}

void ZenohClient::on_liveliness_change(z_loaned_sample_t* sample, void* context) {
  ZenohCallbackScopeGuard scope_guard(tls_zenoh_callback_depth());

#ifdef VLINK_ENABLE_ZENOH_PICO
  auto instance = static_cast<ZenohPicoWeakContext<ZenohClient>*>(context)->object.lock();
#else
  auto instance = static_cast<std::weak_ptr<ZenohClient>*>(context)->lock();
#endif

  if VUNLIKELY (!instance) {
    return;
  }

  if (z_sample_kind(sample) == Z_SAMPLE_KIND_PUT) {
    instance->server_count_.fetch_add(1, std::memory_order_acq_rel);
  } else {
    uint32_t count = instance->server_count_.load(std::memory_order_acquire);
    while (count > 0 && !instance->server_count_.compare_exchange_weak(count, count - 1, std::memory_order_acq_rel,
                                                                       std::memory_order_acquire)) {
    }
  }

  instance->update_connection_state();
}

void ZenohClient::on_liveliness_drop(void* context) {
#ifdef VLINK_ENABLE_ZENOH_PICO
  auto* ctx = static_cast<ZenohPicoWeakContext<ZenohClient>*>(context);

  if (ctx != nullptr) {
    if (ctx->dropped) {
      ctx->dropped->store(true, std::memory_order_release);
    }

    delete ctx;
  }
#else
  delete static_cast<std::weak_ptr<ZenohClient>*>(context);
#endif
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
bool ZenohClient::build_payload(z_owned_bytes_t* payload, const Bytes& bytes) {
#if VLINK_ZENOH_SHM_AVAILABLE
  return shm_.build_payload(payload, bytes);
#else
  return z_bytes_copy_from_buf(payload, bytes.data(), bytes.size()) == Z_OK;
#endif
}

void ZenohClient::update_connection_state() {
  bool connected = server_count_.load(std::memory_order_acquire) > 0;
#ifdef VLINK_ENABLE_ZENOH_PICO
  connected = connected || local_server_count_.load(std::memory_order_acquire) > 0;
#endif

  const bool previous = has_connected_.exchange(connected, std::memory_order_acq_rel);

  if (previous != connected) {
    traverse_server_connect_callback([connected](NodeImpl*, const auto& callback) { callback(connected); });
  }
}

// ZenohPublisher
ZenohPublisher::ZenohPublisher(const ZenohID& id) {
  z_internal_null(&pub_);
  z_internal_null(&matching_listener_);
  z_internal_null(&getter_sub_);
#ifdef VLINK_ENABLE_ZENOH_PICO
  z_internal_null(&matching_sub_);
#endif

  static auto& factory = ZenohFactory::get();

  const auto& [impl_type, address, event, domain, depth, qos, fragment, properties, priority] = id;

#if VLINK_ZENOH_SHM_AVAILABLE
  shm_.configure(zenoh_shm_enabled_from(fragment, properties), zenoh_shm_blocking_from(properties),
                 zenoh_shm_loan_threshold_from(properties));
#endif

  topic_ = ZenohFactory::get_topic(address, event, domain);
#ifdef VLINK_ENABLE_ZENOH_PICO
  matching_key_ = topic_ + "/@subscriber";
#endif

  guid_ = decode_u64be(Uuid::generate_random().bytes().data() + sizeof(guid_));

  z_publisher_options_default(&options_);

  const auto& target_qos = factory.find_qos(impl_type, qos);

  if (target_qos.valid) {
    if (target_qos.reliability.kind == Qos::Reliability::kReliable) {
      options_.congestion_control = Z_CONGESTION_CONTROL_BLOCK;
    } else {
      options_.congestion_control = Z_CONGESTION_CONTROL_DROP;
    }

    options_.priority = ZenohFactory::convert_priority(target_qos.additions.priority);
    options_.is_express = target_qos.additions.is_express;
#if defined(Z_FEATURE_UNSTABLE_API)
    options_.reliability = ZenohFactory::convert_reliability(target_qos.reliability.kind);
#endif
  }

  if (priority >= 0) {
    options_.priority = convert_network_priority(priority);
  }

  session_ = factory.get_session(domain, zenoh_depth_from_qos(depth, target_qos), fragment, properties);

  if VUNLIKELY (!session_ || !z_internal_check(*session_)) {
    VLOG_F("ZenohFactory: Publisher session is invalid.");
    return;
  }

  z_result_t ret = Z_EINVAL;

  ret = z_view_keyexpr_from_str(&keyexpr_, topic_.c_str());

  if VUNLIKELY (ret != Z_OK) {
    VLOG_F("ZenohFactory: Failed to invoke publisher [z_view_keyexpr_from_str].");
    return;
  }

  ret = z_declare_publisher(z_loan(*session_), &pub_, z_loan(keyexpr_), &options_);

  if VUNLIKELY (ret != Z_OK) {
    VLOG_F("ZenohFactory: Failed to invoke [z_declare_publisher].");
    return;
  }

#ifdef VLINK_ENABLE_ZENOH_PICO
  ret = z_view_keyexpr_from_str(&matching_keyexpr_, matching_key_.c_str());

  if VUNLIKELY (ret != Z_OK) {
    VLOG_F("ZenohFactory: Failed to build publisher matching key expression.");
    return;
  }
#endif
}

ZenohPublisher::~ZenohPublisher() {
  z_drop(z_move(getter_sub_));

#ifdef VLINK_ENABLE_ZENOH_PICO
  if (field_sync_started_.load(std::memory_order_acquire)) {
    ZenohFactory::get().unregister_local_setter(session_, topic_, this);
  }

  matching_timer_.reset();
  z_drop(z_move(matching_sub_));
#endif
  z_drop(z_move(matching_listener_));
  z_drop(z_move(pub_));
}

std::any ZenohPublisher::get_native_handle() const { return this; }

void ZenohPublisher::check_matching() {
  if VUNLIKELY (!z_internal_check(pub_)) {
    return;
  }

  z_matching_status_t status;

  if (z_publisher_get_matching_status(z_loan(pub_), &status) != Z_OK) {
    return;
  }

  bool connected = status.matching;
#ifdef VLINK_ENABLE_ZENOH_PICO
  connected = connected || remote_subscriber_count_.load(std::memory_order_acquire) > 0;
#endif
  const bool previous = has_subscribers_.exchange(connected, std::memory_order_acq_rel);

  if (previous != connected) {
    traverse_sub_connect_callback([connected](NodeImpl*, const auto& callback) { callback(connected); });
  }
}

void ZenohPublisher::start_matching() {
  if VUNLIKELY (!session_ || !z_internal_check(*session_) || !z_internal_check(pub_)) {
    return;
  }

  bool expected = false;

  if (!matching_started_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }

#ifdef VLINK_ENABLE_ZENOH_PICO
  z_owned_closure_sample_t closure;
  z_closure(&closure, on_subscriber_liveliness, on_callback_drop, new std::weak_ptr<ZenohPublisher>(weak_from_this()));
  z_liveliness_subscriber_options_t options;
  z_liveliness_subscriber_options_default(&options);
  options.history = true;

  const z_result_t ret = z_liveliness_declare_subscriber(z_loan(*session_), &matching_sub_, z_loan(matching_keyexpr_),
                                                         z_move(closure), &options);

  if VUNLIKELY (ret != Z_OK) {
    matching_started_.store(false, std::memory_order_release);
    VLOG_F("ZenohFactory: Failed to declare publisher liveliness subscriber, error=", +ret, ".");
    return;
  }

  matching_timer_.emplace(&ZenohFactory::get().get_message_loop(), 20, Timer::kInfinite,
                          [this]() { check_matching(); });
  matching_timer_->start();
#else
  z_owned_closure_matching_status_t closure;
  z_closure(&closure, on_matching_status, on_callback_drop, new std::weak_ptr<ZenohPublisher>(weak_from_this()));

  const auto ret = z_publisher_declare_matching_listener(z_loan(pub_), &matching_listener_, z_move(closure));

  if VUNLIKELY (ret != Z_OK) {
    matching_started_.store(false, std::memory_order_release);
    VLOG_F("ZenohFactory: Failed to declare publisher matching listener, error=", +ret, ".");
    return;
  }
#endif
  check_matching();
}

void ZenohPublisher::start_field_sync() {
  if VUNLIKELY (!session_ || !z_internal_check(*session_)) {
    return;
  }

  if (field_sync_started_.exchange(true, std::memory_order_acq_rel)) {
    traverse_sub_connect_callback([](NodeImpl*, const auto& callback) { callback(true); });
    return;
  }

  const std::string key = topic_ + "/@getter/*";
  z_view_keyexpr_t keyexpr;

  if VUNLIKELY (z_view_keyexpr_from_str(&keyexpr, key.c_str()) != Z_OK) {
    field_sync_started_.store(false, std::memory_order_release);
    VLOG_E("ZenohFactory: Failed to parse getter sync keyexpr.");
    return;
  }

  z_owned_closure_sample_t closure;
  z_closure(&closure, on_getter_joined, on_callback_drop, new std::weak_ptr<ZenohPublisher>(weak_from_this()));
  z_liveliness_subscriber_options_t options;
  z_liveliness_subscriber_options_default(&options);
  options.history = true;

  const auto ret =
      z_liveliness_declare_subscriber(z_loan(*session_), &getter_sub_, z_loan(keyexpr), z_move(closure), &options);

  if VUNLIKELY (ret != Z_OK) {
    VLOG_F("ZenohFactory: Failed to subscribe to getter joins, error=", +ret, ".");
  }

#ifdef VLINK_ENABLE_ZENOH_PICO
  ZenohFactory::get().register_local_setter(session_, topic_, shared_from_this());
#endif
}

bool ZenohPublisher::has_subscribers() const {
#ifdef VLINK_ENABLE_ZENOH_PICO
  const_cast<ZenohPublisher*>(this)->check_matching();
#endif
  return has_subscribers_.load(std::memory_order_acquire);
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
bool ZenohPublisher::is_support_loan() const {
#if VLINK_ZENOH_SHM_AVAILABLE
  return shm_.is_support_loan(session_);
#else
  return false;
#endif
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
Bytes ZenohPublisher::loan(uint64_t channel, int64_t size) {
  (void)channel;

#if VLINK_ZENOH_SHM_AVAILABLE
  return shm_.loan(session_, size);
#else
  (void)size;
  return Bytes();
#endif
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
bool ZenohPublisher::release(const Bytes& bytes) {
#if VLINK_ZENOH_SHM_AVAILABLE
  return shm_.release(bytes);
#else
  (void)bytes;
  return false;
#endif
}

bool ZenohPublisher::publish(uint64_t channel, const Bytes& bytes) {
  if VUNLIKELY (!z_internal_check(pub_)) {
    release(bytes);
    return false;
  }

  z_result_t ret = Z_EINVAL;

  z_publisher_put_options_t options;
  z_publisher_put_options_default(&options);

  ZenohHeader header{guid_, ElapsedTimer::get_sys_timestamp(ElapsedTimer::kNano, false), channel,
                     seq_.fetch_add(1, std::memory_order_relaxed) + 1};

  z_owned_bytes_t attachment;

  if VUNLIKELY (!ZenohFactory::write_header(header, &attachment)) {
    VLOG_E("ZenohFactory: Failed to build publisher attachment header.");
    release(bytes);
    return false;
  }

  z_owned_bytes_t payload;

  if VUNLIKELY (!build_payload(&payload, bytes)) {
    VLOG_E("ZenohFactory: Failed to build publisher payload.");
    z_drop(z_move(attachment));
    return false;
  }

  options.attachment = z_move(attachment);

  ret = z_publisher_put(z_loan(pub_), z_move(payload), &options);

  return ret == Z_OK;
}

static constexpr size_t kZenohZeroCopyThreshold{4096U};

static void destroy_zenoh_bytes_holder(Bytes* holder) noexcept {
  holder->~Bytes();
  Bytes::bytes_free(reinterpret_cast<uint8_t*>(holder), sizeof(Bytes));
}

static void zenoh_owned_bytes_deleter(void* data, void* context) {
  (void)data;
  destroy_zenoh_bytes_holder(static_cast<Bytes*>(context));
}

bool ZenohPublisher::publish(uint64_t channel, Bytes&& bytes) {
  if VUNLIKELY (!z_internal_check(pub_)) {
    release(bytes);
    return false;
  }

  if (!bytes.is_owner() || bytes.is_loaned() || bytes.size() < kZenohZeroCopyThreshold) {
    return publish(channel, static_cast<const Bytes&>(bytes));
  }

  z_publisher_put_options_t options;
  z_publisher_put_options_default(&options);

  ZenohHeader header{guid_, ElapsedTimer::get_sys_timestamp(ElapsedTimer::kNano, false), channel,
                     seq_.fetch_add(1, std::memory_order_relaxed) + 1};

  z_owned_bytes_t attachment;

  if VUNLIKELY (!ZenohFactory::write_header(header, &attachment)) {
    VLOG_E("ZenohFactory: Failed to build publisher attachment header.");
    return false;
  }

  static_assert(alignof(Bytes) <= alignof(std::max_align_t), "Bytes alignment exceeds memory pool alignment");
  auto* holder_raw = Bytes::bytes_malloc(sizeof(Bytes));

  if VUNLIKELY (!holder_raw) {
    z_drop(z_move(attachment));
    return false;
  }

  auto* holder = new (holder_raw) Bytes(std::move(bytes));

  z_owned_bytes_t payload;

  if VUNLIKELY (z_bytes_from_buf(&payload, holder->data(), holder->size(), zenoh_owned_bytes_deleter, holder) != Z_OK) {
#ifndef VLINK_ENABLE_ZENOH_PICO
    destroy_zenoh_bytes_holder(holder);
#endif
    z_drop(z_move(attachment));
    VLOG_E("ZenohFactory: Failed to build zero-copy publisher payload.");
    return false;
  }

  options.attachment = z_move(attachment);

  const z_result_t ret = z_publisher_put(z_loan(pub_), z_move(payload), &options);

  return ret == Z_OK;
}

void ZenohPublisher::on_matching_status(const z_matching_status_t* status, void* context) {
  ZenohFactory::get().get_message_loop().post_task(
      [weak = *static_cast<std::weak_ptr<ZenohPublisher>*>(context), connected = status->matching]() {
        auto instance = weak.lock();

        if VUNLIKELY (!instance) {
          return;
        }

        instance->has_subscribers_.store(connected, std::memory_order_release);
        instance->traverse_sub_connect_callback([connected](NodeImpl*, const auto& callback) { callback(connected); });
      });
}

void ZenohPublisher::on_getter_joined(z_loaned_sample_t* sample, void* context) {
  if (z_sample_kind(sample) != Z_SAMPLE_KIND_PUT) {
    return;
  }

  ZenohFactory::get().get_message_loop().post_task([weak = *static_cast<std::weak_ptr<ZenohPublisher>*>(context)]() {
    auto instance = weak.lock();

    if VUNLIKELY (!instance) {
      return;
    }

#ifdef VLINK_ENABLE_ZENOH_PICO
    (void)zp_send_join(z_loan(*instance->session_), nullptr);
#endif
    instance->traverse_sub_connect_callback([](NodeImpl*, const auto& callback) { callback(true); });
  });
}

void ZenohPublisher::on_callback_drop(void* context) { delete static_cast<std::weak_ptr<ZenohPublisher>*>(context); }

#ifdef VLINK_ENABLE_ZENOH_PICO
void ZenohPublisher::on_subscriber_liveliness(z_loaned_sample_t* sample, void* context) {
  ZenohFactory::get().get_message_loop().post_task([weak = *static_cast<std::weak_ptr<ZenohPublisher>*>(context),
                                                    joined = z_sample_kind(sample) == Z_SAMPLE_KIND_PUT]() {
    auto instance = weak.lock();

    if VUNLIKELY (!instance) {
      return;
    }

    if (joined) {
      instance->remote_subscriber_count_.fetch_add(1, std::memory_order_acq_rel);
    } else {
      uint32_t count = instance->remote_subscriber_count_.load(std::memory_order_acquire);
      while (count > 0 && !instance->remote_subscriber_count_.compare_exchange_weak(
                              count, count - 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
      }
    }

    instance->check_matching();
  });
}
#endif

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
bool ZenohPublisher::build_payload(z_owned_bytes_t* payload, const Bytes& bytes) {
#if VLINK_ZENOH_SHM_AVAILABLE
  return shm_.build_payload(payload, bytes);
#else
  return z_bytes_copy_from_buf(payload, bytes.data(), bytes.size()) == Z_OK;
#endif
}

// ZenohSubscriber
ZenohSubscriber::ZenohSubscriber(const ZenohID& id) {
  z_internal_null(&sub_);
#ifdef VLINK_ENABLE_ZENOH_PICO
  z_internal_null(&matching_token_);
#endif

  static auto& factory = ZenohFactory::get();

  const auto& [impl_type, address, event, domain, depth, qos, fragment, properties, priority] = id;

  topic_ = ZenohFactory::get_topic(address, event, domain);
#ifdef VLINK_ENABLE_ZENOH_PICO
  matching_key_ = topic_ + "/@subscriber";
#endif

  guid_ = std::hash<std::string>{}(topic_) ^ (reinterpret_cast<uint64_t>(this) << 32);

  z_subscriber_options_default(&options_);

#if defined(Z_FEATURE_UNSTABLE_API) && !defined(VLINK_ENABLE_ZENOH_PICO)
  static auto locality_env = Utils::get_env("VLINK_ZENOH_ALLOWED_LOCALITY", "any");
  auto locality = locality_env;

  auto locality_iter = properties.find("zenoh.allowed_locality");

  if (locality_iter != properties.end()) {
    locality = locality_iter->second;
  }

  if (locality == "local") {
    options_.allowed_origin = Z_LOCALITY_SESSION_LOCAL;
  } else if (locality == "remote") {
    options_.allowed_origin = Z_LOCALITY_REMOTE;
  } else {
    options_.allowed_origin = Z_LOCALITY_ANY;
  }
#endif

  const auto& target_qos = factory.find_qos(impl_type, qos);

  session_ = factory.get_session(domain, zenoh_depth_from_qos(depth, target_qos), fragment, properties);

  if VUNLIKELY (!session_ || !z_internal_check(*session_)) {
    VLOG_F("ZenohFactory: Subscriber session is invalid.");
    return;
  }

  z_result_t ret = Z_EINVAL;

  ret = z_view_keyexpr_from_str(&keyexpr_, topic_.c_str());

  if VUNLIKELY (ret != Z_OK) {
    VLOG_F("ZenohFactory: Failed to invoke subscriber [z_view_keyexpr_from_str].");
    return;
  }

#ifdef VLINK_ENABLE_ZENOH_PICO
  ret = z_view_keyexpr_from_str(&matching_keyexpr_, matching_key_.c_str());

  if VUNLIKELY (ret != Z_OK) {
    VLOG_F("ZenohFactory: Failed to build subscriber matching key expression.");
    return;
  }
#endif
}

ZenohSubscriber::~ZenohSubscriber() { unsubscribe(); }

std::any ZenohSubscriber::get_native_handle() const { return this; }

// ZenohDeferredSubDrop
struct ZenohDeferredSubDrop final {
  std::shared_ptr<z_owned_session_t> session;
  z_owned_subscriber_t sub{};
#ifdef VLINK_ENABLE_ZENOH_PICO
  z_owned_liveliness_token_t matching_token{};
#endif

  ZenohDeferredSubDrop() {
    z_internal_null(&sub);
#ifdef VLINK_ENABLE_ZENOH_PICO
    z_internal_null(&matching_token);
#endif
  }
  ZenohDeferredSubDrop(const ZenohDeferredSubDrop&) = delete;
  ZenohDeferredSubDrop& operator=(const ZenohDeferredSubDrop&) = delete;
  ZenohDeferredSubDrop(ZenohDeferredSubDrop&&) = delete;
  ZenohDeferredSubDrop& operator=(ZenohDeferredSubDrop&&) = delete;

  ~ZenohDeferredSubDrop() {
#ifdef VLINK_ENABLE_ZENOH_PICO
    z_drop(z_move(matching_token));
#endif
    z_drop(z_move(sub));
  }
};

void ZenohSubscriber::subscribe() {
  if VUNLIKELY (!session_ || !z_internal_check(*session_) || has_subscribe_.load(std::memory_order_acquire)) {
    return;
  }

#ifdef VLINK_ENABLE_ZENOH_PICO
  std::shared_ptr<std::atomic_bool> drop_flag;
  ZenohPicoWeakContext<ZenohSubscriber>* callback_ctx = nullptr;

  try {
    drop_flag = std::make_shared<std::atomic_bool>(false);
    callback_ctx = new (std::nothrow) ZenohPicoWeakContext<ZenohSubscriber>{weak_from_this(), drop_flag};
  } catch (const std::exception&) {
    callback_ctx = nullptr;
  }
#else
  auto* callback_ctx = new (std::nothrow) std::weak_ptr<ZenohSubscriber>(weak_from_this());
#endif

  if VUNLIKELY (!callback_ctx) {
    VLOG_F("ZenohFactory: Failed to allocate subscriber callback context.");
    return;
  }

  bool expected = false;

  if VUNLIKELY (!has_subscribe_.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                        std::memory_order_relaxed)) {
    delete callback_ctx;
    return;
  }

  const auto* keyexpr = z_loan(keyexpr_);

#if defined(VLINK_ENABLE_ZENOH_PICO) && ZENOH_PICO_MAJOR == 1 && ZENOH_PICO_MINOR == 7
  z_owned_keyexpr_t key;
  const bool declare_key = _Z_RC_IN_VAL(z_loan(*session_))->_tp._type == _z_transport_t::_Z_TRANSPORT_UNICAST_TYPE &&
                           topic_.find_first_of("*$") == std::string::npos;

  if (declare_key) {
    if VUNLIKELY (z_declare_keyexpr(z_loan(*session_), &key, keyexpr) != Z_OK) {
      delete callback_ctx;
      has_subscribe_.store(false, std::memory_order_release);
      VLOG_F("ZenohFactory: Failed to invoke [z_declare_keyexpr].");
      return;
    }

    keyexpr = z_loan(key);
  }
#endif

  z_owned_closure_sample_t closure;
  z_closure_sample(&closure, ZenohSubscriber::on_data_callback, ZenohSubscriber::on_callback_drop, callback_ctx);
  z_result_t ret = z_declare_subscriber(z_loan(*session_), &sub_, keyexpr, z_move(closure), &options_);

#if defined(VLINK_ENABLE_ZENOH_PICO) && ZENOH_PICO_MAJOR == 1 && ZENOH_PICO_MINOR == 7
  if (declare_key) {
    if VLIKELY (ret == Z_OK) {
      z_drop(z_move(key));
    } else {
      z_undeclare_keyexpr(z_loan(*session_), z_move(key));
    }
  }
#endif

  if VUNLIKELY (ret != Z_OK) {
#ifdef VLINK_ENABLE_ZENOH_PICO
    if (!drop_flag->load(std::memory_order_acquire)) {
      delete callback_ctx;
    }
#endif

    has_subscribe_.store(false, std::memory_order_release);
    VLOG_F("ZenohFactory: Failed to invoke [z_declare_subscriber].");
    return;
  }

#ifdef VLINK_ENABLE_ZENOH_PICO
  z_liveliness_token_options_t token_options;
  z_liveliness_token_options_default(&token_options);
  ret = z_liveliness_declare_token(z_loan(*session_), &matching_token_, z_loan(matching_keyexpr_), &token_options);

  if VUNLIKELY (ret != Z_OK) {
    z_drop(z_move(sub_));
    has_subscribe_.store(false, std::memory_order_release);
    VLOG_F("ZenohFactory: Failed to declare subscriber liveliness token, error=", +ret, ".");
  }
#endif
}

bool ZenohSubscriber::declare_getter(z_owned_liveliness_token_t* token) {
  if VUNLIKELY (!token || !session_ || !z_internal_check(*session_)) {
    return false;
  }

  const std::string key = topic_ + "/@getter/" + Uuid::generate_random().to_compact_string();
  z_view_keyexpr_t keyexpr;

  if VUNLIKELY (z_view_keyexpr_from_str(&keyexpr, key.c_str()) != Z_OK) {
    return false;
  }

  z_liveliness_token_options_t options;
  z_liveliness_token_options_default(&options);

  if VUNLIKELY (z_liveliness_declare_token(z_loan(*session_), token, z_loan(keyexpr), &options) != Z_OK) {
    return false;
  }

#ifdef VLINK_ENABLE_ZENOH_PICO
  ZenohFactory::get().register_local_getter(session_, topic_);
#endif
  return true;
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
void ZenohSubscriber::undeclare_getter(z_owned_liveliness_token_t* token) {
#ifdef VLINK_ENABLE_ZENOH_PICO
  if (z_internal_check(*token)) {
    ZenohFactory::get().unregister_local_getter(session_, topic_);
  }
#endif
  z_drop(z_move(*token));
}

void ZenohSubscriber::unsubscribe() {
  bool expected = true;

  if VUNLIKELY (!has_subscribe_.compare_exchange_strong(expected, false, std::memory_order_acq_rel,
                                                        std::memory_order_relaxed)) {
    return;
  }

  if VUNLIKELY (tls_zenoh_callback_depth() > 0U) {
    if VUNLIKELY (Utils::is_terminating()) {
      return;
    }

    auto* raw = new (std::nothrow) ZenohDeferredSubDrop();

    if VUNLIKELY (!raw) {
      VLOG_W("ZenohFactory: Failed to allocate deferred subscriber drop.");
      return;
    }

    raw->session = session_;
    z_take(&raw->sub, z_move(sub_));
#ifdef VLINK_ENABLE_ZENOH_PICO
    z_take(&raw->matching_token, z_move(matching_token_));
#endif
    defer_zenoh_drop(raw);

    return;
  }

#ifdef VLINK_ENABLE_ZENOH_PICO
  z_drop(z_move(matching_token_));
#endif
  z_drop(z_move(sub_));
}

int64_t ZenohSubscriber::get_latency() const { return last_latency_.load(std::memory_order_relaxed); }

void ZenohSubscriber::process_message(uint64_t channel, uint64_t seq, uint64_t guid, uint64_t timestamp,
                                      ZenohPayloadView& payload) {
  if VUNLIKELY (calc_sample.is_enabled()) {
    calc_sample.update(seq, guid);
    last_latency_.store(ElapsedTimer::get_sys_timestamp(ElapsedTimer::kNano, false) - timestamp,
                        std::memory_order_relaxed);
  }

  const auto bytes = Bytes::shallow_copy(payload.data, payload.size);
  std::shared_ptr<ZenohPayloadView> retained;
  LoopRoute first_route;
  std::vector<LoopRoute> other_routes;

  traverse_msg_callback(
      [channel, &bytes, &first_route, &other_routes, &retained, &payload](NodeImpl* impl, const auto& callback) {
        const auto* transport_ptr = impl->get_target_transport<ZenohTransport>();

        if VUNLIKELY (static_cast<uint64_t>(transport_ptr->hash_code) != channel ||
                      impl->has_suspend.load(std::memory_order_acquire)) {
          return;
        }

        auto* message_loop = impl->get_message_loop();

        if (!message_loop) {
          callback(bytes);
          return;
        }

        if (message_loop == first_route.loop ||
            std::find(other_routes.begin(), other_routes.end(), message_loop) != other_routes.end()) {
          return;
        }

        if (!first_route.loop) {
          retained = payload.retain();
          first_route = {message_loop, impl->get_loop_gate()};
        } else {
          other_routes.push_back({message_loop, impl->get_loop_gate()});
        }
      });

  auto post = [this, channel, &retained](const LoopRoute& route) {
    post_to_subscriber_loop(route, [weak_self = weak_from_this(), channel, message_loop = route.loop, retained]() {
      auto self = weak_self.lock();

      if VUNLIKELY (!self) {
        return;
      }

      const auto message = Bytes::shallow_copy(retained->data, retained->size);

      self->traverse_msg_callback([message_loop, channel, &message](NodeImpl* target, const auto& target_callback) {
        if (target->get_message_loop() == message_loop && !target->has_suspend.load(std::memory_order_acquire) &&
            static_cast<uint64_t>(target->get_target_transport<ZenohTransport>()->hash_code) == channel) {
          target_callback(message);
        }
      });
    });
  };

  if (first_route.loop) {
    post(first_route);

    for (const auto& route : other_routes) {
      post(route);
    }
  }
}

void ZenohSubscriber::on_data_callback(z_loaned_sample_t* sample, void* context) {
  ZenohCallbackScopeGuard scope_guard(tls_zenoh_callback_depth());

#ifdef VLINK_ENABLE_ZENOH_PICO
  auto instance = static_cast<ZenohPicoWeakContext<ZenohSubscriber>*>(context)->object.lock();
#else
  auto instance = static_cast<std::weak_ptr<ZenohSubscriber>*>(context)->lock();
#endif

  if VUNLIKELY (!instance || !instance->has_subscribe_.load(std::memory_order_acquire)) {
    return;
  }

  ZenohHeader header;

  if VUNLIKELY (!ZenohFactory::read_header(header, z_sample_attachment(sample))) {
    VLOG_E("ZenohFactory: Failed to read subscriber header.");
    return;
  }

  ZenohPayloadView payload;

  if VUNLIKELY (!payload.load(z_sample_payload(sample))) {
    VLOG_E("ZenohFactory: Failed to read subscriber payload.");
    return;
  }

  instance->process_message(header.channel, header.seq, header.guid, header.timestamp, payload);
}

void ZenohSubscriber::on_callback_drop(void* context) {
#ifdef VLINK_ENABLE_ZENOH_PICO
  auto* ctx = static_cast<ZenohPicoWeakContext<ZenohSubscriber>*>(context);

  if (ctx != nullptr) {
    if (ctx->dropped) {
      ctx->dropped->store(true, std::memory_order_release);
    }

    delete ctx;
  }
#else
  delete static_cast<std::weak_ptr<ZenohSubscriber>*>(context);
#endif
}

}  // namespace vlink
