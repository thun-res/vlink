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

#include <vlink/external/proxy_api.h>
//
#include <vlink/base/elapsed_timer.h>
#include <vlink/base/helpers.h>
#include <vlink/base/timer.h>
#include <vlink/base/utils.h>
#include <vlink/version.h>
#include <vlink/vlink.h>
#include <vlink/zerocopy/proxy_data.h>
//
#include <deque>
#include <memory>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <Windows.h>
#undef min
#undef max
#undef GetMessage
#endif

#if __has_include(<unistd.h>)
#include <unistd.h>
#endif

#include "../proxy_common.h"

namespace vlink {

[[maybe_unused]] static constexpr size_t kMaxTaskSize{5000U};
[[maybe_unused]] static constexpr uint32_t kMaxElapsedTime{5000U};

using DataSub = Subscriber<zerocopy::ProxyData>;
using DataPub = Publisher<zerocopy::ProxyData>;

using RawPub = Publisher<Bytes>;
using RawSub = Subscriber<Bytes>;

#ifdef VLINK_ENABLE_SECURITY
using TimeSub = SecuritySubscriber<proxy::TimePacket>;
using InfoSub = SecuritySubscriber<proxy::InfoListPacket>;
using ControlPub = SecurityPublisher<proxy::ControlPacket>;

#if VLINK_PROXY_ENABLE_HANDSHAKE
using HandshakeCli = SecurityClient<proxy::HandshakeReqPacket, proxy::HandshakeRespPacket>;
#endif
#else
using TimeSub = Subscriber<proxy::TimePacket>;
using InfoSub = Subscriber<proxy::InfoListPacket>;
using ControlPub = Publisher<proxy::ControlPacket>;

#if VLINK_PROXY_ENABLE_HANDSHAKE
using HandshakeCli = Client<proxy::HandshakeReqPacket, proxy::HandshakeRespPacket>;
#endif
#endif

// ProxyAPI::Impl
struct ProxyAPI::Impl final {  // NOLINT(clang-analyzer-optin.performance.Padding)
  struct PubEntry final {
    std::shared_ptr<RawPub> node;
    ImplType type{kPublisher};
  };

  struct SubGate final {
    static constexpr uint8_t kPending = 0U;
    static constexpr uint8_t kReplaying = 1U;
    static constexpr uint8_t kActive = 2U;
    static constexpr uint8_t kInactive = 3U;

    std::mutex pending_mtx;
    Bytes pending_bytes;
    int64_t pending_timestamp{-1};
    int64_t pending_seq{0};
    std::atomic<uint8_t> state{kPending};
    bool has_pending{false};
  };

  struct SubEntry final {
    std::shared_ptr<RawSub> node;
    std::shared_ptr<SubGate> gate;
  };

  std::atomic<uint32_t> control_error_count{0U};
  std::atomic<ProxyAPI::Mode> mode{ProxyAPI::kOffline};
  std::atomic<ProxyAPI::Error> error{ProxyAPI::kNoError};
  std::atomic<uint64_t> sys_time{0U};
  std::atomic<uint64_t> boot_time{0U};
  std::atomic<double> cpu_usage{0};
  std::atomic<double> memory_usage{0};
  std::atomic_bool is_connected{false};
  std::atomic_bool control_ret{false};
  std::atomic_bool resetting{false};

  ProxyAPI::Config config;
  std::string native_ip;
  uint32_t control_id{0U};
#if VLINK_PROXY_ENABLE_HANDSHAKE
  std::string token;
  std::shared_mutex token_mtx;
#endif
  ProxyAPI::Control last_control;
  Timer heartbeat_timer;

  ElapsedTimer record_elapsed_timer{ElapsedTimer::kMicro};
  ElapsedTimer sys_elapsed_timer{ElapsedTimer::kMicro};
  ElapsedTimer boot_elapsed_timer{ElapsedTimer::kMicro};
  ElapsedTimer main_elapsed_timer;
  ElapsedTimer connect_elapsed_timer;
  ElapsedTimer control_elapsed_timer;
  ElapsedTimer error_elapsed_timer;

  std::mutex control_send_mtx;
  std::shared_mutex control_mtx;
  std::shared_mutex connect_mtx;
  std::shared_mutex error_mtx;
  std::shared_mutex handle_mtx;
  std::shared_mutex time_state_mtx;
  std::shared_mutex time_mtx;
  std::shared_mutex info_mtx;
  std::shared_mutex data_mtx;
  std::shared_mutex version_mtx;
  std::shared_mutex direct_mtx;
  std::mutex direct_sync_mtx;
  bool direct_stopped{false};
  std::atomic<uint64_t> direct_sync_gen{0U};
  std::atomic<uint64_t> direct_synced_gen{0U};
  std::deque<ProxyAPI::Control> pending_async_controls;

  std::shared_ptr<ProxyAPI::ConnectCallback> connect_callback;
  std::shared_ptr<ProxyAPI::ErrorCallback> error_callback;
  std::shared_ptr<ProxyAPI::TimeCallback> time_callback;
  std::shared_ptr<ProxyAPI::InfoCallback> info_callback;
  std::shared_ptr<ProxyAPI::DataCallback> data_callback;

  std::shared_ptr<DataSub> data_sub;
  std::shared_ptr<DataPub> data_pub;
  std::shared_ptr<TimeSub> time_sub;
  std::shared_ptr<InfoSub> info_sub;
  std::shared_ptr<ControlPub> control_pub;
#if VLINK_PROXY_ENABLE_HANDSHAKE
  std::shared_ptr<HandshakeCli> handshake_cli;
#endif

  std::vector<ProxyAPI::Info> direct_info_list;

  std::unordered_map<std::string, PubEntry> pub_map;
  std::unordered_map<std::string, SubEntry> sub_map;
  std::unordered_set<std::string> getter_sub_urls;
  std::vector<std::shared_ptr<RawPub>> deferred_retired_pubs;
  std::vector<std::shared_ptr<RawSub>> deferred_retired_subs;
  std::atomic_bool direct_sync_dirty{false};

  std::string proxy_version;
  std::string hostname;
  std::unordered_set<std::string> hostname_set;
  std::string machine_id;
  std::vector<std::string> ip_list;
  std::unordered_set<std::string> machine_id_set;
};

static SchemaType normalize_direct_schema(const std::string& ser, SchemaType schema) {
  if VUNLIKELY (!SchemaData::is_valid_type(schema)) {
    schema = SchemaType::kUnknown;
  }

  if (schema == SchemaType::kUnknown) {
    schema = SchemaData::infer_ser_type(ser);
  }

  return schema;
}

static bool is_same_url_meta_list(const std::vector<ProxyAPI::UrlMeta>& lhs,
                                  const std::vector<ProxyAPI::UrlMeta>& rhs) {
  if (lhs.size() != rhs.size()) {
    return false;
  }

  for (size_t i = 0; i < lhs.size(); ++i) {
    if (lhs[i].url != rhs[i].url || lhs[i].ser != rhs[i].ser || lhs[i].schema != rhs[i].schema ||
        lhs[i].type != rhs[i].type) {
      return false;
    }
  }

  return true;
}

static bool is_same_direct_info_list(const std::vector<ProxyAPI::Info>& lhs, const std::vector<ProxyAPI::Info>& rhs) {
  if (lhs.size() != rhs.size()) {
    return false;
  }

  for (size_t i = 0; i < lhs.size(); ++i) {
    if (lhs[i].status != rhs[i].status || lhs[i].url != rhs[i].url || lhs[i].ser != rhs[i].ser ||
        lhs[i].schema != rhs[i].schema || lhs[i].type != rhs[i].type) {
      return false;
    }
  }

  return true;
}

// ProxyAPI
ProxyAPI::ProxyAPI(const Config& config) : impl_(std::make_unique<Impl>()) {
  set_name("ProxyAPI");

  impl_->config = config;

  if (impl_->config.native) {
    impl_->native_ip = Utils::get_native_ip();
  }

  static std::atomic<uint32_t> control_id_seq{static_cast<uint32_t>(ElapsedTimer::get_cpu_timestamp())};
  const uint32_t pid_mix = static_cast<uint32_t>(Utils::get_pid()) * 2654435761U;
  uint32_t next_id = (control_id_seq.fetch_add(1U, std::memory_order_relaxed) + 1U) ^ pid_mix;

  if VUNLIKELY (next_id == 0) {
    next_id = (control_id_seq.fetch_add(1U, std::memory_order_relaxed) + 1U) ^ pid_mix;
  }

  impl_->control_id = next_id;

  impl_->heartbeat_timer.attach(this);
  impl_->heartbeat_timer.set_loop_count(Timer::kInfinite);
  impl_->heartbeat_timer.set_interval(1000);
  impl_->heartbeat_timer.start([this]() {
    if VUNLIKELY (is_ready_to_quit()) {
      return;
    }

    if VUNLIKELY (impl_->main_elapsed_timer.is_active() && impl_->main_elapsed_timer.restart() > 5000) {
      VLOG_I("ProxyApi: Wakeup.");
      reset_handle();

      if (impl_->config.role == kController) {
        std::lock_guard send_lock(impl_->control_send_mtx);
        std::shared_lock lock(impl_->control_mtx);
        impl_->control_ret.store(send_control_sync(impl_->last_control), std::memory_order_release);
      }

      return;
    }

#if VLINK_PROXY_ENABLE_HANDSHAKE
    bool token_empty = false;

    {
      std::shared_lock token_lock(impl_->token_mtx);
      token_empty = impl_->token.empty();
    }

    if VUNLIKELY (token_empty) {
      Error handshake_err = kNoError;
      bool handshake_ok = false;

      if (do_handshake(handshake_err)) {
        handshake_ok = true;

        if (impl_->error.load(std::memory_order_relaxed) != kMultiProxyError) {
          process_error(kNoError);
        }

        if (impl_->config.role == kController) {
          std::lock_guard send_lock(impl_->control_send_mtx);
          std::shared_lock lock(impl_->control_mtx);
          impl_->control_ret.store(send_control_sync(impl_->last_control), std::memory_order_release);
        }
      } else if (handshake_err != kNoError && impl_->error.load(std::memory_order_relaxed) != handshake_err) {
        process_error(handshake_err);
      }

      if (!handshake_ok && impl_->connect_elapsed_timer.get() > 5000) {
        process_connected(false);
      }

      return;
    }
#endif

    if VUNLIKELY (impl_->is_connected.load(std::memory_order_relaxed) && impl_->connect_elapsed_timer.get() > 5000) {
      process_connected(false);
      return;
    }

    if VUNLIKELY (!impl_->is_connected.load(std::memory_order_relaxed) && impl_->config.role == kController &&
                  impl_->error.load(std::memory_order_relaxed) == kNoError &&
                  impl_->control_elapsed_timer.get() > 5000) {
      std::lock_guard send_lock(impl_->control_send_mtx);
      std::shared_lock lock(impl_->control_mtx);

      if VLIKELY (impl_->last_control.mode != kOffline) {
        impl_->control_ret.store(send_control_sync(impl_->last_control), std::memory_order_release);
      }
    }
  });

  impl_->main_elapsed_timer.start();

  if (impl_->config.role == kController) {
    Control control;
    control.mode = kAuto;
    send_control(control, true);
  }
}

ProxyAPI::~ProxyAPI() {
  this->quit(true);

  this->wait_for_quit();

  clear_handles();
}

void ProxyAPI::register_connect_callback(ConnectCallback&& callback) {
  bool fire_now = false;

  if (callback) {
    std::lock_guard lock(impl_->connect_mtx);
    fire_now = impl_->is_connected.load(std::memory_order_relaxed);
  }

  if (fire_now) {
    callback(true);
  }

  auto next = callback ? std::make_shared<ConnectCallback>(std::move(callback)) : nullptr;

  {
    std::lock_guard lock(impl_->connect_mtx);
    impl_->connect_callback.swap(next);
  }
}

void ProxyAPI::register_error_callback(ErrorCallback&& callback) {
  Error fire_error = kNoError;

  if (callback) {
    std::lock_guard lock(impl_->error_mtx);
    fire_error = impl_->error.load(std::memory_order_relaxed);
  }

  if (fire_error != kNoError) {
    callback(fire_error);
  }

  auto next = callback ? std::make_shared<ErrorCallback>(std::move(callback)) : nullptr;

  {
    std::lock_guard lock(impl_->error_mtx);
    impl_->error_callback.swap(next);
  }
}

void ProxyAPI::register_time_callback(TimeCallback&& callback) {
  bool fire_now = false;

  if (callback) {
    std::lock_guard lock(impl_->time_mtx);
    fire_now = impl_->sys_elapsed_timer.is_active() && impl_->boot_elapsed_timer.is_active();
  }

  if (fire_now) {
    callback(get_current_sys_time(), get_current_boot_time());
  }

  auto next = callback ? std::make_shared<TimeCallback>(std::move(callback)) : nullptr;

  {
    std::lock_guard lock(impl_->time_mtx);
    impl_->time_callback.swap(next);
  }
}

void ProxyAPI::register_info_callback(InfoCallback&& callback) {
  auto next = callback ? std::make_shared<InfoCallback>(std::move(callback)) : nullptr;

  {
    std::lock_guard lock(impl_->info_mtx);
    impl_->info_callback.swap(next);
  }
}

void ProxyAPI::register_data_callback(DataCallback&& callback) {
  auto next = callback ? std::make_shared<DataCallback>(std::move(callback)) : nullptr;

  {
    std::lock_guard lock(impl_->data_mtx);
    impl_->data_callback.swap(next);
  }
}

bool ProxyAPI::send_control(const Control& control, bool async) {
  if VUNLIKELY (impl_->config.role != kController) {
    VLOG_E("ProxyApi: Non-controller nodes cannot send control.");
    return false;
  }

  if (!async) {
    if VUNLIKELY (is_ready_to_quit() && !(is_in_same_thread() && control.mode == kOffline)) {
      return false;
    }

    {
      std::lock_guard send_lock(impl_->control_send_mtx);
      const bool quitting = is_ready_to_quit();
      const bool is_shutdown_offline = quitting && is_in_same_thread() && control.mode == kOffline;

      if VUNLIKELY (quitting && !is_shutdown_offline) {
        return false;
      }

      const auto prev_mode = impl_->mode.load(std::memory_order_relaxed);

      if (!impl_->config.direct) {
        impl_->mode.store(control.mode, std::memory_order_release);
      }

      const bool send_ok = send_control_sync(control);
      impl_->control_ret.store(send_ok, std::memory_order_release);

      if VUNLIKELY (!send_ok) {
        if VUNLIKELY (is_shutdown_offline) {
          impl_->pending_async_controls.clear();
          impl_->mode.store(control.mode, std::memory_order_release);

          std::lock_guard lock(impl_->control_mtx);
          const bool direct_changed = impl_->last_control.mode != control.mode ||
                                      !is_same_url_meta_list(impl_->last_control.url_meta_list, control.url_meta_list);
          impl_->last_control = control;

          if (direct_changed) {
            impl_->direct_sync_gen.fetch_add(1U, std::memory_order_acq_rel);
          }
        } else if (!impl_->config.direct) {
          impl_->mode.store(prev_mode, std::memory_order_release);
        }

        return false;
      }

      impl_->pending_async_controls.clear();

      {
        std::lock_guard lock(impl_->control_mtx);
        const bool direct_changed = impl_->last_control.mode != control.mode ||
                                    !is_same_url_meta_list(impl_->last_control.url_meta_list, control.url_meta_list);
        impl_->last_control = control;

        if (direct_changed) {
          impl_->direct_sync_gen.fetch_add(1U, std::memory_order_acq_rel);
        }
      }

      if (control.mode == kRecord) {
        impl_->record_elapsed_timer.restart();
      }

      if (impl_->config.direct) {
        impl_->mode.store(control.mode, std::memory_order_release);
      }
    }

    if (impl_->config.direct) {
      sync_direct_maps();
    }

    return true;
  }

  if VUNLIKELY (is_ready_to_quit()) {
    return false;
  }

  {
    std::lock_guard send_lock(impl_->control_send_mtx);

    if VUNLIKELY (is_ready_to_quit()) {
      return false;
    }

    impl_->pending_async_controls.push_back(control);

    {
      std::lock_guard lock(impl_->control_mtx);
      const bool direct_changed = impl_->last_control.mode != control.mode ||
                                  !is_same_url_meta_list(impl_->last_control.url_meta_list, control.url_meta_list);
      impl_->last_control = control;

      if (direct_changed) {
        impl_->direct_sync_gen.fetch_add(1U, std::memory_order_acq_rel);
      }
    }

    if (control.mode == kRecord) {
      impl_->record_elapsed_timer.restart();
    }

    impl_->mode.store(control.mode, std::memory_order_release);

    impl_->control_ret.store(false, std::memory_order_release);
  }

  bool send_ok = post_task([this]() {
    while (true) {
      std::lock_guard send_lock(impl_->control_send_mtx);

      if VUNLIKELY (is_ready_to_quit() || impl_->pending_async_controls.empty()) {
        return;
      }

      Control next_control = std::move(impl_->pending_async_controls.front());
      impl_->pending_async_controls.pop_front();

      impl_->control_ret.store(send_control_sync(next_control), std::memory_order_release);
    }
  });

  if (impl_->config.direct) {
    send_ok = post_task([this]() { sync_direct_maps(); }) && send_ok;
  }

  return send_ok;
}

bool ProxyAPI::send_data(const Data& data) {
  if VUNLIKELY (impl_->config.role != kController) {
    VLOG_E("ProxyApi: Non-controller nodes cannot send data.");
    return false;
  }

  const auto schema_type = normalize_direct_schema(data.ser, data.schema);

  if VUNLIKELY (schema_type == SchemaType::kUnknown) {
    VLOG_W("ProxyApi: send_data with unknown schema (url=", data.url, ").");
  }

  if VUNLIKELY (data.url.empty() || data.ser.empty()) {
    VLOG_E("ProxyApi: send_data requires url and ser.");
    return false;
  }

  if (impl_->config.direct) {
    std::shared_ptr<RawPub> pub;

    {
      std::shared_lock lock(impl_->direct_mtx);

      auto pub_iter = impl_->pub_map.find(data.url);

      if VUNLIKELY (pub_iter == impl_->pub_map.end()) {
        return false;
      }

      if VUNLIKELY (pub_iter->second.type != kSetter && !pub_iter->second.node->has_subscribers()) {
        return false;
      }

      const auto direct_schema_type = SchemaData::is_valid_type(pub_iter->second.node->get_schema_type())
                                          ? pub_iter->second.node->get_schema_type()
                                          : SchemaType::kUnknown;

      if VUNLIKELY (pub_iter->second.node->get_ser_type() != data.ser || direct_schema_type != schema_type) {
        VLOG_E("ProxyApi: send_data metadata does not match direct publisher.");
        return false;
      }

      pub = pub_iter->second.node;
    }

    pub->publish(data.raw, true);

    return true;
  }

  std::shared_lock handle_lock(impl_->handle_mtx);

  if VUNLIKELY (this->is_ready_to_quit() || !impl_->data_pub) {
    return false;
  }

  if VUNLIKELY (!impl_->data_pub->has_subscribers()) {
    return false;
  }

  zerocopy::ProxyData t_data;
  t_data.create(data.raw, data.url, data.ser, static_cast<uint32_t>(schema_type));

  t_data.set_control_id(impl_->control_id);
  t_data.set_mode(impl_->mode.load(std::memory_order_relaxed));
  t_data.set_timestamp(data.timestamp);
  t_data.set_seq(data.seq);

  return impl_->data_pub->publish(t_data, true);
}

const ProxyAPI::Config& ProxyAPI::get_current_config() const { return impl_->config; }

ProxyAPI::Mode ProxyAPI::get_current_mode() const { return impl_->mode.load(std::memory_order_relaxed); }

ProxyAPI::Error ProxyAPI::get_current_error() const { return impl_->error.load(std::memory_order_relaxed); }

std::string ProxyAPI::get_current_hostname() const {
  std::shared_lock lock(impl_->version_mtx);
  return impl_->hostname;
}

std::string ProxyAPI::get_current_machine_id() const {
  std::shared_lock lock(impl_->version_mtx);
  return impl_->machine_id;
}

uint64_t ProxyAPI::get_current_sys_time() const {
  std::shared_lock time_state_lock(impl_->time_state_mtx);

  if VUNLIKELY (!impl_->sys_elapsed_timer.is_active()) {
    return impl_->sys_time.load(std::memory_order_relaxed);
  }

  return impl_->sys_time.load(std::memory_order_relaxed) + impl_->sys_elapsed_timer.get();
}

uint64_t ProxyAPI::get_current_boot_time() const {
  std::shared_lock time_state_lock(impl_->time_state_mtx);

  if VUNLIKELY (!impl_->boot_elapsed_timer.is_active()) {
    return impl_->boot_time.load(std::memory_order_relaxed);
  }

  return impl_->boot_time.load(std::memory_order_relaxed) + impl_->boot_elapsed_timer.get();
}

double ProxyAPI::get_current_cpu_usage() const { return impl_->cpu_usage.load(std::memory_order_relaxed); }

double ProxyAPI::get_current_memory_usage() const { return impl_->memory_usage.load(std::memory_order_relaxed); }

int64_t ProxyAPI::get_latency() const {
  if (impl_->config.direct) {
    return 0;
  }

  std::shared_lock handle_lock(impl_->handle_mtx);

  if VUNLIKELY (!impl_->data_sub || !impl_->data_sub->has_inited()) {
    return 0;
  }

  return impl_->data_sub->get_latency();
}

SampleLostInfo ProxyAPI::get_lost() const {
  if (impl_->config.direct) {
    return SampleLostInfo();
  }

  std::shared_lock handle_lock(impl_->handle_mtx);

  if VUNLIKELY (!impl_->data_sub || !impl_->data_sub->has_inited()) {
    return SampleLostInfo();
  }

  return impl_->data_sub->get_lost();
}

bool ProxyAPI::is_connected() const { return impl_->is_connected.load(std::memory_order_relaxed); }

std::string ProxyAPI::get_proxy_version() const {
  std::shared_lock lock(impl_->version_mtx);
  return impl_->proxy_version;
}

std::unordered_set<std::string> ProxyAPI::get_proxy_hostnames() const {
  std::shared_lock lock(impl_->version_mtx);
  return impl_->hostname_set;
}

std::unordered_set<std::string> ProxyAPI::get_proxy_machine_ids() const {
  std::shared_lock lock(impl_->version_mtx);
  return impl_->machine_id_set;
}

bool ProxyAPI::is_support_shm() {
#ifdef VLINK_SUPPORT_SHM
  return true;
#else
  return false;
#endif
}

bool ProxyAPI::is_enable_filter() { return VLINK_PROXY_ENABLE_FILTER; }

std::string ProxyAPI::get_format_sys_time(uint64_t time, bool enable_utc) {
  auto seconds_part = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::microseconds(time));
  std::chrono::microseconds microseconds_part =
      std::chrono::microseconds(time) - std::chrono::duration_cast<std::chrono::microseconds>(seconds_part);

  std::time_t time_t_part = seconds_part.count();

  std::tm tm_result{};
  std::tm* tm_ptr = nullptr;

#if defined(_WIN32) || defined(_WIN64)

  if (enable_utc) {
    if VLIKELY (gmtime_s(&tm_result, &time_t_part) == 0) {
      tm_ptr = &tm_result;
    }
  } else {
    if VLIKELY (localtime_s(&tm_result, &time_t_part) == 0) {
      tm_ptr = &tm_result;
    }
  }
#else

  if (enable_utc) {
    if VLIKELY (gmtime_r(&time_t_part, &tm_result) != nullptr) {
      tm_ptr = &tm_result;
    }
  } else {
    if VLIKELY (localtime_r(&time_t_part, &tm_result) != nullptr) {
      tm_ptr = &tm_result;
    }
  }
#endif

  if VUNLIKELY (!tm_ptr) {
    return {};
  }

  char buffer[100];
  std::strftime(buffer, sizeof(buffer), "%Y/%m/%d %H:%M:%S", tm_ptr);

  thread_local std::ostringstream oss;

  oss.clear();
  oss.str("");

  oss << buffer << ":" << std::setw(3) << std::setfill('0') << microseconds_part.count() / 1000;

  return oss.str();
}

std::string ProxyAPI::get_format_boot_time(uint64_t time) { return Helpers::format_milliseconds(time / 1000U, true); }

size_t ProxyAPI::get_max_task_count() const { return kMaxTaskSize; }

uint32_t ProxyAPI::get_max_elapsed_time() const { return kMaxElapsedTime; }

void ProxyAPI::on_begin() {
  std::vector<std::shared_ptr<RawSub>> deferred_retired_subs;
  std::vector<std::shared_ptr<RawPub>> deferred_retired_pubs;

  {
    std::lock_guard sync_lock(impl_->direct_sync_mtx);
    impl_->direct_stopped = false;
    deferred_retired_subs.swap(impl_->deferred_retired_subs);
    deferred_retired_pubs.swap(impl_->deferred_retired_pubs);
  }

  deferred_retired_subs.clear();
  deferred_retired_pubs.clear();

  reset_handle();

  MessageLoop::on_begin();
}

void ProxyAPI::on_end() {
  if (impl_->config.role == kController) {
    Control control;
    control.mode = kOffline;
    send_control(control, false);
  }

  clear_handles();
  impl_->is_connected.store(false, std::memory_order_release);
  clear_current_peer();

  decltype(impl_->sub_map) subscribers;
  decltype(impl_->pub_map) publishers;
  std::vector<std::shared_ptr<RawSub>> deferred_retired_subs;
  std::vector<std::shared_ptr<RawPub>> deferred_retired_pubs;

  {
    std::lock_guard sync_lock(impl_->direct_sync_mtx);
    impl_->direct_stopped = true;
    impl_->direct_synced_gen.store(impl_->direct_sync_gen.load(std::memory_order_acquire), std::memory_order_release);
    impl_->direct_sync_dirty.store(false, std::memory_order_release);
    deferred_retired_subs.swap(impl_->deferred_retired_subs);
    deferred_retired_pubs.swap(impl_->deferred_retired_pubs);

    if (impl_->config.role == kListener) {
      std::lock_guard control_lock(impl_->control_mtx);
      impl_->last_control = Control{};
    }

    std::lock_guard lock(impl_->direct_mtx);
    subscribers.swap(impl_->sub_map);
    publishers.swap(impl_->pub_map);
    impl_->getter_sub_urls.clear();
    impl_->direct_info_list.clear();
  }

  for (auto& [url, entry] : subscribers) {
    if (entry.gate) {
      entry.gate->state.store(Impl::SubGate::kInactive, std::memory_order_release);
    }
  }

  subscribers.clear();
  deferred_retired_subs.clear();
  publishers.clear();
  deferred_retired_pubs.clear();

  MessageLoop::on_end();
}

bool ProxyAPI::is_same_machine(const std::string& hostname, const std::string& machine_id,
                               const std::vector<std::string>& ip_list) const {
  std::shared_lock lock(impl_->version_mtx);
  return !hostname.empty() && !ip_list.empty() && impl_->hostname == hostname &&
         (machine_id.empty() || impl_->machine_id.empty() || impl_->machine_id == machine_id) &&
         std::is_permutation(impl_->ip_list.begin(), impl_->ip_list.end(), ip_list.begin(), ip_list.end());
}

bool ProxyAPI::send_control_sync(const Control& control) {
  impl_->control_elapsed_timer.restart();

  std::shared_lock handle_lock(impl_->handle_mtx);

  if VUNLIKELY (!impl_->control_pub) {
    return false;
  }

#if VLINK_PROXY_ENABLE_HANDSHAKE
  std::string token_copy;

  {
    std::shared_lock token_lock(impl_->token_mtx);
    token_copy = impl_->token;
  }

  if VUNLIKELY (token_copy.empty()) {
    return false;
  }
#endif

  if VUNLIKELY (!impl_->control_pub->has_subscribers()) {
    return false;
  }

  proxy::ControlPacket packet;
  packet.control_id = impl_->control_id;
#if VLINK_PROXY_ENABLE_HANDSHAKE
  packet.token = std::move(token_copy);
#endif
  packet.body = control;

  for (auto& url_meta : packet.body.url_meta_list) {
    if VUNLIKELY (!SchemaData::is_valid_type(url_meta.schema)) {
      url_meta.schema = SchemaType::kUnknown;
    }
  }

  impl_->connect_elapsed_timer.restart();

  return impl_->control_pub->publish(packet, true);
}

void ProxyAPI::sync_direct_maps() {
  struct PendingSub final {
    std::string url;
    UrlMeta meta;
    bool want_getter{false};
  };

  struct CreatedSub final {
    std::string url;
    std::string data_url;
    std::string ser;
    Impl::SubEntry entry;
    SchemaType schema{SchemaType::kUnknown};
    bool want_getter{false};
  };

  struct PendingReplay final {
    std::string url;
    std::string ser;
    std::shared_ptr<Impl::SubGate> gate;
    SchemaType schema{SchemaType::kUnknown};
  };

  struct DesiredMaps final {
    std::unordered_map<std::string, UrlMeta> pub_meta_map;
    std::unordered_map<std::string, UrlMeta> sub_meta_map;
    std::unordered_set<std::string> getter_url_set;
  };

  const size_t max_retries = is_in_same_thread() ? 3U : 16U;

  auto build_desired = [this](const Control& control) {
    DesiredMaps desired;

    if (impl_->config.role == kController) {
      desired.pub_meta_map.reserve(control.url_meta_list.size());

      for (const auto& meta : control.url_meta_list) {
        if ((meta.type == kPublisher || meta.type == kSetter) && !meta.url.empty() && !meta.ser.empty()) {
          desired.pub_meta_map[meta.url] = meta;
        }
      }
    }

    desired.sub_meta_map.reserve(impl_->direct_info_list.size() + control.url_meta_list.size());
    desired.getter_url_set.reserve(impl_->direct_info_list.size());

    if (control.mode == kObserveAll || control.mode == kAutoAndObserveAll) {
      for (const auto& info : impl_->direct_info_list) {
        if (info.status == kInvalid || info.url.empty() || info.ser.empty()) {
          continue;
        }

        desired.sub_meta_map[info.url] = UrlMeta{info.url, info.ser, info.schema, kSubscriber};

        if ((info.type & kSetter) != 0U) {
          desired.getter_url_set.emplace(info.url);
        }
      }
    } else if (control.mode == kObserveOne || control.mode == kRecord || control.mode == kAuto) {
      std::unordered_map<std::string, uint32_t> info_type_map;
      info_type_map.reserve(impl_->direct_info_list.size());

      for (const auto& info : impl_->direct_info_list) {
        if (info.status != kInvalid && !info.url.empty()) {
          info_type_map[info.url] = info.type;
        }
      }

      for (const auto& meta : control.url_meta_list) {
        if (meta.type != kSubscriber || meta.url.empty() || meta.ser.empty()) {
          continue;
        }

        desired.sub_meta_map[meta.url] = meta;

        auto type_iter = info_type_map.find(meta.url);

        if (type_iter != info_type_map.end() && (type_iter->second & kSetter) != 0U) {
          desired.getter_url_set.emplace(meta.url);
        }
      }
    }

    return desired;
  };

  auto schedule_deferred_cleanup = [this]() {
    if (is_ready_to_quit()) {
      return;
    }

    (void)post_task([this]() {
      std::vector<std::shared_ptr<RawSub>> subs_to_destroy;
      std::vector<std::shared_ptr<RawPub>> pubs_to_destroy;

      {
        std::lock_guard sync_lock(impl_->direct_sync_mtx);
        subs_to_destroy.swap(impl_->deferred_retired_subs);
        pubs_to_destroy.swap(impl_->deferred_retired_pubs);
      }

      subs_to_destroy.clear();
      pubs_to_destroy.clear();
    });
  };

  bool schedule_follow_up = false;

  for (size_t attempt = 0; attempt < max_retries; ++attempt) {
    if VUNLIKELY (is_ready_to_quit()) {
      break;
    }

    std::vector<UrlMeta> pubs_to_create;
    std::vector<PendingSub> subs_to_create;
    uint64_t snapshot_gen = 0;
    bool phase1_resync = false;
    bool need_deferred_cleanup = false;

    {
      std::lock_guard sync_lock(impl_->direct_sync_mtx);

      if VUNLIKELY (impl_->direct_stopped) {
        break;
      }

      snapshot_gen = impl_->direct_sync_gen.load(std::memory_order_acquire);

      Control control;

      {
        std::shared_lock control_lock(impl_->control_mtx);
        control = impl_->last_control;
      }

      std::unique_lock direct_lock(impl_->direct_mtx);

      auto desired = build_desired(control);

      if (impl_->config.role == kController) {
        for (auto pub_iter = impl_->pub_map.begin(); pub_iter != impl_->pub_map.end();) {
          if (desired.pub_meta_map.find(pub_iter->first) == desired.pub_meta_map.end()) {
            impl_->deferred_retired_pubs.emplace_back(std::move(pub_iter->second.node));
            pub_iter = impl_->pub_map.erase(pub_iter);
          } else {
            ++pub_iter;
          }
        }
      }

      for (auto sub_iter = impl_->sub_map.begin(); sub_iter != impl_->sub_map.end();) {
        if (desired.sub_meta_map.find(sub_iter->first) == desired.sub_meta_map.end()) {
          impl_->getter_sub_urls.erase(sub_iter->first);

          if (sub_iter->second.gate) {
            sub_iter->second.gate->state.store(Impl::SubGate::kInactive, std::memory_order_release);
          }

          impl_->deferred_retired_subs.emplace_back(std::move(sub_iter->second.node));
          sub_iter = impl_->sub_map.erase(sub_iter);
        } else {
          ++sub_iter;
        }
      }

      for (const auto& [url, meta] : desired.pub_meta_map) {
        auto pub_iter = impl_->pub_map.find(url);

        if (pub_iter != impl_->pub_map.end()) {
          auto* pub = pub_iter->second.node.get();
          const auto schema_type = normalize_direct_schema(meta.ser, meta.schema);

          if (pub && pub_iter->second.type == meta.type && pub->get_ser_type() == meta.ser &&
              pub->get_schema_type() == schema_type) {
            continue;
          }

          impl_->deferred_retired_pubs.emplace_back(std::move(pub_iter->second.node));
          impl_->pub_map.erase(pub_iter);
        }

        pubs_to_create.emplace_back(meta);
      }

      for (const auto& [url, meta] : desired.sub_meta_map) {
        const bool want_getter = desired.getter_url_set.count(url) != 0U;
        auto sub_iter = impl_->sub_map.find(url);

        if (sub_iter != impl_->sub_map.end()) {
          auto* sub = sub_iter->second.node.get();
          const bool is_getter = impl_->getter_sub_urls.count(url) != 0U;
          const auto schema_type = normalize_direct_schema(meta.ser, meta.schema);

          if (is_getter == want_getter && sub && sub->get_ser_type() == meta.ser &&
              sub->get_schema_type() == schema_type) {
            if (want_getter) {
              impl_->getter_sub_urls.emplace(url);
            }

            continue;
          }

          if (sub_iter->second.gate) {
            sub_iter->second.gate->state.store(Impl::SubGate::kInactive, std::memory_order_release);
          }

          impl_->deferred_retired_subs.emplace_back(std::move(sub_iter->second.node));
          impl_->sub_map.erase(sub_iter);
          impl_->getter_sub_urls.erase(url);
        }

        subs_to_create.emplace_back(PendingSub{url, meta, want_getter});
      }

      if (pubs_to_create.empty() && subs_to_create.empty()) {
        if VUNLIKELY (impl_->direct_sync_gen.load(std::memory_order_acquire) != snapshot_gen) {
          phase1_resync = true;

          if (attempt + 1U >= max_retries) {
            impl_->direct_sync_dirty.store(true, std::memory_order_release);
          }
        } else {
          impl_->direct_synced_gen.store(snapshot_gen, std::memory_order_release);
          impl_->direct_sync_dirty.store(false, std::memory_order_release);
        }

        need_deferred_cleanup = !impl_->deferred_retired_subs.empty() || !impl_->deferred_retired_pubs.empty();
      }
    }

    if (pubs_to_create.empty() && subs_to_create.empty()) {
      if (need_deferred_cleanup) {
        schedule_deferred_cleanup();
      }

      if (!phase1_resync) {
        break;
      }

      if (attempt + 1U >= max_retries) {
        schedule_follow_up = true;
      }

      continue;
    }

#ifdef _WIN32
    std::this_thread::sleep_for(std::chrono::milliseconds(20));  // DDS BUG?
#endif

    bool attempt_create_failure = false;
    std::vector<std::pair<std::string, Impl::PubEntry>> created_pubs;
    created_pubs.reserve(pubs_to_create.size());

    for (const auto& meta : pubs_to_create) {
      if VUNLIKELY (is_ready_to_quit()) {
        break;
      }

      try {
        auto pub = std::make_shared<RawPub>(meta.url, InitType::kWithoutInit);

        if (meta.type == kSetter) {
          pub->mark_as_setter();
        }

        if (impl_->config.native) {
          pub->set_property("dds.ip", impl_->native_ip);
          pub->set_property("discovery.native", "1");
        }

        pub->set_ser_type(meta.ser, meta.schema);
        pub->init();

        if VUNLIKELY (!pub->has_inited()) {
          VLOG_W("ProxyApi: Failed to initialize direct publisher (url=", meta.url, ").");
          attempt_create_failure = true;
          continue;
        }

        created_pubs.emplace_back(meta.url, Impl::PubEntry{std::move(pub), meta.type});
      } catch (const Exception::RuntimeError& e) {
        VLOG_W("ProxyApi: Failed to create direct publisher (url=", meta.url, "): ", e.what());
        attempt_create_failure = true;
      }
    }

    if (impl_->config.role == kListener && !subs_to_create.empty() && !impl_->record_elapsed_timer.is_active()) {
      impl_->record_elapsed_timer.start();
    }

    std::vector<CreatedSub> created_subs;
    created_subs.reserve(subs_to_create.size());

    for (const auto& req : subs_to_create) {
      if VUNLIKELY (is_ready_to_quit()) {
        break;
      }

      try {
        auto sub = std::make_shared<RawSub>(req.url, InitType::kWithoutInit);
        auto gate = std::make_shared<Impl::SubGate>();

        if (req.want_getter) {
          sub->mark_as_getter();
        }

        if (impl_->config.native) {
          sub->set_property("dds.ip", impl_->native_ip);
        }

        sub->set_discovery_enabled(false);
        sub->set_safety_quit(true);
        sub->set_ser_type(req.meta.ser, req.meta.schema);
        sub->init();

        if VUNLIKELY (!sub->has_inited()) {
          VLOG_W("ProxyApi: Failed to initialize direct subscriber (url=", req.url, ").");
          attempt_create_failure = true;
          continue;
        }

        std::string data_url = sub->get_url();
        const SchemaType data_schema = normalize_direct_schema(req.meta.ser, req.meta.schema);

        Data data;
        data.url = data_url;
        data.ser = req.meta.ser;
        data.schema = data_schema;

        auto on_direct_data = [this, sub_ptr = sub.get(), gate, want_getter = req.want_getter,
                               data = std::move(data)](const auto& bytes) mutable {
          uint8_t state = gate->state.load(std::memory_order_acquire);

          if VUNLIKELY (state != Impl::SubGate::kActive) {
            if (!want_getter || state == Impl::SubGate::kInactive) {
              return;
            }

            std::lock_guard pending_lock(gate->pending_mtx);
            state = gate->state.load(std::memory_order_acquire);

            if VUNLIKELY (state == Impl::SubGate::kInactive) {
              return;
            }

            if (state != Impl::SubGate::kActive) {
              gate->pending_bytes.deep_copy(bytes);
              gate->pending_timestamp = impl_->record_elapsed_timer.get();
              gate->pending_seq = sub_ptr->get_lost().total - 1;
              gate->has_pending = true;
              return;
            }
          }

          std::shared_ptr<DataCallback> callback;

          {
            std::shared_lock data_lock(impl_->data_mtx);
            callback = impl_->data_callback;
          }

          if VUNLIKELY (!callback) {
            return;
          }

          data.raw.shallow_copy(bytes);
          data.timestamp = impl_->record_elapsed_timer.get();
          data.seq = sub_ptr->get_lost().total - 1;

          (*callback)(data);
        };

        if VUNLIKELY (!sub->listen(std::move(on_direct_data))) {
          VLOG_W("ProxyApi: Failed to listen on direct subscriber (url=", req.url, ").");
          attempt_create_failure = true;
          continue;
        }

        created_subs.emplace_back(CreatedSub{req.url, std::move(data_url), req.meta.ser,
                                             Impl::SubEntry{std::move(sub), std::move(gate)}, data_schema,
                                             req.want_getter});
      } catch (const Exception::RuntimeError& e) {
        VLOG_W("ProxyApi: Failed to create direct subscriber (url=", req.url, "): ", e.what());
        attempt_create_failure = true;
      }
    }

    bool stopped = false;
    bool need_resync = false;
    std::vector<PendingReplay> getters_to_replay;

    {
      std::lock_guard sync_lock(impl_->direct_sync_mtx);

      if VUNLIKELY (impl_->direct_stopped || is_ready_to_quit()) {
        for (auto& item : created_subs) {
          if (item.entry.gate) {
            item.entry.gate->state.store(Impl::SubGate::kInactive, std::memory_order_release);
          }
        }

        stopped = true;
      } else {
        const bool gen_changed = impl_->direct_sync_gen.load(std::memory_order_acquire) != snapshot_gen;
        DesiredMaps latest;
        Control latest_control;

        if VUNLIKELY (gen_changed) {
          std::shared_lock control_lock(impl_->control_mtx);
          latest_control = impl_->last_control;
        }

        std::unique_lock direct_lock(impl_->direct_mtx);

        if VUNLIKELY (gen_changed) {
          latest = build_desired(latest_control);
          need_resync = true;
        }

        for (auto& [url, entry] : created_pubs) {
          bool keep = true;

          if VUNLIKELY (gen_changed) {
            auto meta_iter = latest.pub_meta_map.find(url);
            keep = meta_iter != latest.pub_meta_map.end() && entry.node && entry.type == meta_iter->second.type &&
                   entry.node->get_ser_type() == meta_iter->second.ser &&
                   entry.node->get_schema_type() ==
                       normalize_direct_schema(meta_iter->second.ser, meta_iter->second.schema);
          }

          if (!keep) {
            impl_->deferred_retired_pubs.emplace_back(std::move(entry.node));
            continue;
          }

          auto [iter, inserted] = impl_->pub_map.try_emplace(url, std::move(entry));
          (void)iter;

          if VUNLIKELY (!inserted) {
            impl_->deferred_retired_pubs.emplace_back(std::move(entry.node));
          }
        }

        for (auto& item : created_subs) {
          bool keep = true;

          if VUNLIKELY (gen_changed) {
            auto meta_iter = latest.sub_meta_map.find(item.url);
            const bool latest_getter = latest.getter_url_set.count(item.url) != 0U;
            keep = meta_iter != latest.sub_meta_map.end() && item.entry.node && item.want_getter == latest_getter &&
                   item.entry.node->get_ser_type() == meta_iter->second.ser &&
                   item.entry.node->get_schema_type() ==
                       normalize_direct_schema(meta_iter->second.ser, meta_iter->second.schema);
          }

          if (!keep) {
            if (item.entry.gate) {
              item.entry.gate->state.store(Impl::SubGate::kInactive, std::memory_order_release);
            }

            impl_->deferred_retired_subs.emplace_back(std::move(item.entry.node));
            continue;
          }

          auto [iter, inserted] = impl_->sub_map.try_emplace(item.url, std::move(item.entry));

          if VLIKELY (inserted) {
            if (iter->second.gate) {
              if (item.want_getter) {
                std::lock_guard pending_lock(iter->second.gate->pending_mtx);

                if (iter->second.gate->has_pending) {
                  iter->second.gate->state.store(Impl::SubGate::kReplaying, std::memory_order_release);
                  getters_to_replay.emplace_back(
                      PendingReplay{std::move(item.data_url), std::move(item.ser), iter->second.gate, item.schema});
                } else {
                  iter->second.gate->state.store(Impl::SubGate::kActive, std::memory_order_release);
                }
              } else {
                iter->second.gate->state.store(Impl::SubGate::kActive, std::memory_order_release);
              }
            }

            if (item.want_getter) {
              impl_->getter_sub_urls.emplace(item.url);
            }
          } else {
            if (item.entry.gate) {
              item.entry.gate->state.store(Impl::SubGate::kInactive, std::memory_order_release);
            }

            impl_->deferred_retired_subs.emplace_back(std::move(item.entry.node));
          }
        }

        if (!need_resync && impl_->direct_sync_gen.load(std::memory_order_acquire) != snapshot_gen) {
          need_resync = true;
        }

        if (attempt_create_failure || (need_resync && attempt + 1U >= max_retries)) {
          impl_->direct_sync_dirty.store(true, std::memory_order_release);
        } else if (!need_resync) {
          impl_->direct_synced_gen.store(snapshot_gen, std::memory_order_release);
          impl_->direct_sync_dirty.store(false, std::memory_order_release);
        }

        need_deferred_cleanup = !impl_->deferred_retired_subs.empty() || !impl_->deferred_retired_pubs.empty();
      }
    }

    if VUNLIKELY (stopped) {
      created_subs.clear();
      created_pubs.clear();
      break;
    }

    if (need_deferred_cleanup) {
      schedule_deferred_cleanup();
    }

    static constexpr size_t kMaxGetterReplay = 8U;

    for (auto& replay : getters_to_replay) {
      if VUNLIKELY (!replay.gate) {
        continue;
      }

      Data replay_data;
      replay_data.url = std::move(replay.url);
      replay_data.ser = std::move(replay.ser);
      replay_data.schema = replay.schema;

      for (size_t replay_step = 0; replay_step < kMaxGetterReplay; ++replay_step) {
        {
          std::lock_guard pending_lock(replay.gate->pending_mtx);

          if VUNLIKELY (is_ready_to_quit()) {
            replay.gate->state.store(Impl::SubGate::kInactive, std::memory_order_release);
            replay.gate->pending_bytes.clear();
            replay.gate->has_pending = false;
            break;
          }

          if VUNLIKELY (replay.gate->state.load(std::memory_order_acquire) != Impl::SubGate::kReplaying) {
            replay.gate->pending_bytes.clear();
            replay.gate->has_pending = false;
            break;
          }

          if (!replay.gate->has_pending) {
            uint8_t expected = Impl::SubGate::kReplaying;
            (void)replay.gate->state.compare_exchange_strong(expected, Impl::SubGate::kActive,
                                                             std::memory_order_acq_rel, std::memory_order_acquire);
            break;
          }

          replay_data.raw = std::move(replay.gate->pending_bytes);
          replay_data.timestamp = replay.gate->pending_timestamp;
          replay_data.seq = replay.gate->pending_seq;
          replay.gate->has_pending = false;
        }

        std::shared_ptr<DataCallback> callback;

        {
          std::shared_lock data_lock(impl_->data_mtx);
          callback = impl_->data_callback;
        }

        if VLIKELY (callback && !is_ready_to_quit() &&
                    replay.gate->state.load(std::memory_order_acquire) == Impl::SubGate::kReplaying) {
          (*callback)(replay_data);
        }
      }

      if VUNLIKELY (replay.gate->state.load(std::memory_order_acquire) == Impl::SubGate::kReplaying) {
        std::lock_guard pending_lock(replay.gate->pending_mtx);
        replay.gate->pending_bytes.clear();
        replay.gate->has_pending = false;

        if VUNLIKELY (is_ready_to_quit()) {
          replay.gate->state.store(Impl::SubGate::kInactive, std::memory_order_release);
        } else {
          uint8_t expected = Impl::SubGate::kReplaying;
          (void)replay.gate->state.compare_exchange_strong(expected, Impl::SubGate::kActive, std::memory_order_acq_rel,
                                                           std::memory_order_acquire);
        }
      }
    }

    if (!need_resync) {
      break;
    }

    if (attempt + 1U >= max_retries) {
      schedule_follow_up = true;
    }
  }

  if (schedule_follow_up && !is_ready_to_quit()) {
    (void)post_task([this]() { sync_direct_maps(); });
  }
}

bool ProxyAPI::do_handshake(Error& out_err) {
  out_err = kNoError;

#if VLINK_PROXY_ENABLE_HANDSHAKE
  if VUNLIKELY (!impl_->handshake_cli || !impl_->handshake_cli->has_inited()) {
    return false;
  }

  const auto wait_timeout = std::chrono::milliseconds(proxy::kHandshakeWaitMs);
  const auto invoke_timeout = std::chrono::milliseconds(proxy::kHandshakeInvokeMs);

  if VUNLIKELY (!impl_->handshake_cli->wait_for_connected(wait_timeout)) {
    return false;
  }

  proxy::HandshakeReqPacket req;
  req.control_id = impl_->control_id;

  if (impl_->config.match_version) {
    req.version = VLINK_VERSION;
  }

  req.hostname = Utils::get_host_name();
  req.role = impl_->config.role == kController ? "controller" : "listener";

  proxy::HandshakeRespPacket resp;

  if VUNLIKELY (!impl_->handshake_cli->invoke(req, resp, invoke_timeout)) {
    return false;
  }

  if VUNLIKELY (resp.result == proxy::kHandshakeVersionMismatch) {
    VLOG_E("ProxyApi: Handshake version mismatch (server=", resp.version, ", client=" VLINK_VERSION ").");
    out_err = kVersionCompError;
    return false;
  }

  if VUNLIKELY (resp.result != proxy::kHandshakeOk || resp.token.empty()) {
    VLOG_E("ProxyApi: Handshake refused by server (result=", static_cast<int>(resp.result), ").");
    out_err = kTokenError;
    return false;
  }

  {
    std::lock_guard version_lock(impl_->version_mtx);
    impl_->proxy_version = std::move(resp.version);

    if (!resp.hostname.empty()) {
      impl_->hostname_set.emplace(resp.hostname);
    }

    if (!resp.machine_id.empty()) {
      impl_->machine_id_set.emplace(resp.machine_id);
    }

    impl_->hostname = std::move(resp.hostname);
    impl_->machine_id = std::move(resp.machine_id);
  }

  {
    std::lock_guard token_lock(impl_->token_mtx);
    impl_->token = std::move(resp.token);
  }
#endif

  return true;
}

void ProxyAPI::clear_handles() {
  std::unique_lock handle_lock(impl_->handle_mtx);
  auto old_data_sub = std::move(impl_->data_sub);
  auto old_data_pub = std::move(impl_->data_pub);
  auto old_time_sub = std::move(impl_->time_sub);
  auto old_info_sub = std::move(impl_->info_sub);
  auto old_control_pub = std::move(impl_->control_pub);
#if VLINK_PROXY_ENABLE_HANDSHAKE
  auto old_handshake_cli = std::move(impl_->handshake_cli);
#endif
  handle_lock.unlock();
}

void ProxyAPI::reset_handle() {
  impl_->resetting.store(true, std::memory_order_relaxed);
  clear_handles();

  std::unique_lock handle_lock(impl_->handle_mtx);

  impl_->control_ret.store(false, std::memory_order_release);

  std::string domain_id_str = std::to_string(impl_->config.domain_id);

  if (impl_->config.direct) {
    impl_->data_sub =
        std::make_shared<DataSub>(proxy::make_url("shm", proxy::kDataShmUrlCtx, domain_id_str), InitType::kWithoutInit);
    impl_->data_pub = std::make_shared<DataPub>(proxy::make_url("shm", proxy::kViewerDataShmUrlCtx, domain_id_str),
                                                InitType::kWithoutInit);
  } else {
    if (impl_->config.reliable) {
      impl_->data_sub = std::make_shared<DataSub>(
          proxy::make_url(impl_->config.dds_impl, proxy::kDataReliableUrlCtx, domain_id_str), InitType::kWithoutInit);
      impl_->data_pub = std::make_shared<DataPub>(
          proxy::make_url(impl_->config.dds_impl, proxy::kViewerDataReliableUrlCtx, domain_id_str),
          InitType::kWithoutInit);
    } else {
      impl_->data_sub = std::make_shared<DataSub>(
          proxy::make_url(impl_->config.dds_impl, proxy::kDataUrlCtx, domain_id_str), InitType::kWithoutInit);
      impl_->data_pub = std::make_shared<DataPub>(
          proxy::make_url(impl_->config.dds_impl, proxy::kViewerDataUrlCtx, domain_id_str), InitType::kWithoutInit);
    }
  }

  impl_->data_sub->set_latency_and_lost_enabled(true);

#ifdef VLINK_ENABLE_SECURITY
  Security::Config sec_cfg;

  if (!impl_->config.security_key.empty()) {
    sec_cfg.key = impl_->config.security_key;
  }

  impl_->time_sub = std::make_shared<TimeSub>(
      proxy::make_url(impl_->config.dds_impl, proxy::kTimeUrlCtx, domain_id_str), sec_cfg, InitType::kWithoutInit);
  impl_->info_sub = std::make_shared<InfoSub>(
      proxy::make_url(impl_->config.dds_impl, proxy::kInfoListUrlCtx, domain_id_str), sec_cfg, InitType::kWithoutInit);
  impl_->control_pub = std::make_shared<ControlPub>(
      proxy::make_url(impl_->config.dds_impl, proxy::kControlUrlCtx, domain_id_str), sec_cfg, InitType::kWithoutInit);

  impl_->data_sub->set_safety_quit(true);
  impl_->time_sub->set_safety_quit(true);
  impl_->info_sub->set_safety_quit(true);

#if VLINK_PROXY_ENABLE_HANDSHAKE
  impl_->handshake_cli = std::make_shared<HandshakeCli>(
      proxy::make_url(impl_->config.dds_impl, proxy::kHandshakeUrlCtx, domain_id_str), sec_cfg, InitType::kWithoutInit);
#endif
#else
  if (!impl_->config.security_key.empty()) {
    VLOG_W("ProxyApi: Security key ignored because VLINK_ENABLE_SECURITY is disabled.");
  }

  impl_->time_sub = std::make_shared<TimeSub>(
      proxy::make_url(impl_->config.dds_impl, proxy::kTimeUrlCtx, domain_id_str), InitType::kWithoutInit);
  impl_->info_sub = std::make_shared<InfoSub>(
      proxy::make_url(impl_->config.dds_impl, proxy::kInfoListUrlCtx, domain_id_str), InitType::kWithoutInit);
  impl_->control_pub = std::make_shared<ControlPub>(
      proxy::make_url(impl_->config.dds_impl, proxy::kControlUrlCtx, domain_id_str), InitType::kWithoutInit);

  impl_->data_sub->set_safety_quit(true);
  impl_->time_sub->set_safety_quit(true);
  impl_->info_sub->set_safety_quit(true);

#if VLINK_PROXY_ENABLE_HANDSHAKE
  impl_->handshake_cli = std::make_shared<HandshakeCli>(
      proxy::make_url(impl_->config.dds_impl, proxy::kHandshakeUrlCtx, domain_id_str), InitType::kWithoutInit);
#endif
#endif

  impl_->data_sub->set_discovery_enabled(false);
  impl_->data_pub->set_discovery_enabled(false);
  impl_->time_sub->set_discovery_enabled(false);
  impl_->info_sub->set_discovery_enabled(false);
  impl_->control_pub->set_discovery_enabled(false);
#if VLINK_PROXY_ENABLE_HANDSHAKE
  impl_->handshake_cli->set_discovery_enabled(false);
#endif

  if (impl_->config.native) {
    impl_->data_sub->set_property("dds.ip", impl_->native_ip);
    impl_->data_pub->set_property("dds.ip", impl_->native_ip);
    impl_->time_sub->set_property("dds.ip", impl_->native_ip);
    impl_->info_sub->set_property("dds.ip", impl_->native_ip);
    impl_->control_pub->set_property("dds.ip", impl_->native_ip);
#if VLINK_PROXY_ENABLE_HANDSHAKE
    impl_->handshake_cli->set_property("dds.ip", impl_->native_ip);
#endif
  } else {
    if (!impl_->config.allow_ip.empty()) {
      impl_->data_sub->set_property("dds.ip", impl_->config.allow_ip);
      impl_->data_pub->set_property("dds.ip", impl_->config.allow_ip);
      impl_->time_sub->set_property("dds.ip", impl_->config.allow_ip);
      impl_->info_sub->set_property("dds.ip", impl_->config.allow_ip);
      impl_->control_pub->set_property("dds.ip", impl_->config.allow_ip);
#if VLINK_PROXY_ENABLE_HANDSHAKE
      impl_->handshake_cli->set_property("dds.ip", impl_->config.allow_ip);
#endif
    }

    if (!impl_->config.peer_ip.empty()) {
      impl_->data_sub->set_property("dds.peer", impl_->config.peer_ip);
      impl_->data_pub->set_property("dds.peer", impl_->config.peer_ip);
      impl_->time_sub->set_property("dds.peer", impl_->config.peer_ip);
      impl_->info_sub->set_property("dds.peer", impl_->config.peer_ip);
      impl_->control_pub->set_property("dds.peer", impl_->config.peer_ip);
#if VLINK_PROXY_ENABLE_HANDSHAKE
      impl_->handshake_cli->set_property("dds.peer", impl_->config.peer_ip);
#endif
    }
  }

  if (impl_->config.buf_size > 0) {
    std::string buf_str = std::to_string(impl_->config.buf_size);
    impl_->data_sub->set_property("dds.buf", buf_str);
    impl_->data_pub->set_property("dds.buf", buf_str);
    impl_->time_sub->set_property("dds.buf", buf_str);
    impl_->info_sub->set_property("dds.buf", buf_str);
    impl_->control_pub->set_property("dds.buf", buf_str);
#if VLINK_PROXY_ENABLE_HANDSHAKE
    impl_->handshake_cli->set_property("dds.buf", buf_str);
#endif
  } else {
    impl_->data_sub->set_property("dds.buf", std::string(proxy::kSocketBufStr));
    impl_->data_pub->set_property("dds.buf", std::string(proxy::kSocketBufStr));
    impl_->time_sub->set_property("dds.buf", std::string(proxy::kSocketBufStr));
    impl_->info_sub->set_property("dds.buf", std::string(proxy::kSocketBufStr));
    impl_->control_pub->set_property("dds.buf", std::string(proxy::kSocketBufStr));
#if VLINK_PROXY_ENABLE_HANDSHAKE
    impl_->handshake_cli->set_property("dds.buf", std::string(proxy::kSocketBufStr));
#endif
  }

  if (impl_->config.mtu_size > 0) {
    std::string mtu_str = std::to_string(impl_->config.mtu_size);
    impl_->data_sub->set_property("dds.mtu", mtu_str);
    impl_->data_pub->set_property("dds.mtu", mtu_str);
    impl_->time_sub->set_property("dds.mtu", mtu_str);
    impl_->info_sub->set_property("dds.mtu", mtu_str);
    impl_->control_pub->set_property("dds.mtu", mtu_str);
#if VLINK_PROXY_ENABLE_HANDSHAKE
    impl_->handshake_cli->set_property("dds.mtu", mtu_str);
#endif
  } else {
    impl_->data_sub->set_property("dds.mtu", std::string(proxy::kSocketMtuStr));
    impl_->data_pub->set_property("dds.mtu", std::string(proxy::kSocketMtuStr));
    impl_->time_sub->set_property("dds.mtu", std::string(proxy::kSocketMtuStr));
    impl_->info_sub->set_property("dds.mtu", std::string(proxy::kSocketMtuStr));
    impl_->control_pub->set_property("dds.mtu", std::string(proxy::kSocketMtuStr));
#if VLINK_PROXY_ENABLE_HANDSHAKE
    impl_->handshake_cli->set_property("dds.mtu", std::string(proxy::kSocketMtuStr));
#endif
  }

  if (impl_->config.enable_tcp) {
    impl_->data_sub->set_property("dds.tcp", "1");
    impl_->data_pub->set_property("dds.tcp", "1");
  } else {
    impl_->data_sub->set_property("dds.tcp", "0");
    impl_->data_pub->set_property("dds.tcp", "0");
  }

  {
    std::lock_guard version_lock(impl_->version_mtx);
    impl_->hostname.clear();
    impl_->hostname_set.clear();

    impl_->machine_id.clear();
    impl_->ip_list.clear();
    impl_->machine_id_set.clear();

    impl_->proxy_version.clear();
  }

#if VLINK_PROXY_ENABLE_HANDSHAKE
  {
    std::lock_guard token_lock(impl_->token_mtx);
    impl_->token.clear();
  }

  impl_->handshake_cli->init();

  Error handshake_err = kNoError;

  if VUNLIKELY (!do_handshake(handshake_err)) {
    if (handshake_err != kNoError) {
      VLOG_E("ProxyApi: Handshake failed during reset_handle (err=", static_cast<int>(handshake_err), ").");

      const Error prev_err = impl_->error.exchange(handshake_err, std::memory_order_acq_rel);

      if (prev_err != handshake_err) {
        post_task([this, handshake_err]() {
          std::shared_ptr<ErrorCallback> callback;

          {
            std::shared_lock lock(impl_->error_mtx);
            callback = impl_->error_callback;
          }

          if VLIKELY (callback) {
            (*callback)(handshake_err);
          }
        });
      }
    }
  }
#endif

  if (!impl_->config.direct) {
    impl_->data_sub->init();
    impl_->data_pub->init();
  }

  impl_->time_sub->init();
  impl_->info_sub->init();
  impl_->control_pub->init();

  if (impl_->data_sub->has_inited()) {
    impl_->data_sub->listen([this](const zerocopy::ProxyData& t_data) {
      if VUNLIKELY (this->is_ready_to_quit()) {
        return;
      }

      if VUNLIKELY (t_data.control_id() == 0) {
        return;
      }

      if VUNLIKELY (!t_data.hostname().empty()) {
        std::shared_lock version_lock(impl_->version_mtx);

        if VUNLIKELY (t_data.hostname() != impl_->hostname) {
          return;
        }
      }

      if (impl_->config.role == kController) {
        if VUNLIKELY (t_data.control_id() != impl_->control_id) {
          return;
        }

        if VUNLIKELY (t_data.mode() != static_cast<uint32_t>(impl_->mode.load(std::memory_order_acquire))) {
          return;
        }
      }

      std::shared_ptr<DataCallback> callback;

      {
        std::shared_lock lock(impl_->data_mtx);
        callback = impl_->data_callback;
      }

      if VLIKELY (callback) {
        Data data;
        data.url = t_data.url();
        data.ser = t_data.ser();
        data.schema = SchemaData::is_valid_type(static_cast<SchemaType>(t_data.schema()))
                          ? static_cast<SchemaType>(t_data.schema())
                          : SchemaType::kUnknown;

        if VUNLIKELY (data.ser.empty()) {
          return;
        }

        data.raw.shallow_copy(t_data.raw());
        data.timestamp = t_data.timestamp();
        data.seq = t_data.seq();

        (*callback)(data);
      }
    });
  }

  impl_->time_sub->listen([this](const proxy::TimePacket& time) {
    if VUNLIKELY (this->is_ready_to_quit()) {
      return;
    }

#if VLINK_PROXY_ENABLE_HANDSHAKE
    bool token_mismatch = false;
    bool token_present = false;
    std::string expected_token;

    {
      std::shared_lock token_lock(impl_->token_mtx);
      expected_token = impl_->token;
      token_present = !expected_token.empty();
      token_mismatch = token_present && (time.token != expected_token);
    }

    if VUNLIKELY (!token_present) {
      return;
    }

    const auto clear_expected_token = [this, &expected_token]() {
      std::lock_guard token_lock(impl_->token_mtx);

      if (impl_->token != expected_token) {
        return false;
      }

      impl_->token.clear();
      return true;
    };
#endif

    {
      std::unique_lock lock(impl_->version_mtx);

      if VLIKELY (!time.hostname.empty()) {
        impl_->hostname_set.emplace(time.hostname);
      }

      if (impl_->hostname.empty()) {
        impl_->hostname = time.hostname;
      } else if (impl_->hostname != time.hostname) {
        lock.unlock();

#if VLINK_PROXY_ENABLE_HANDSHAKE
        if (token_mismatch) {
          if (clear_expected_token()) {
            process_error(kMultiProxyError);
          }

          return;
        }
#endif

        if VUNLIKELY (impl_->control_error_count.fetch_add(1, std::memory_order_relaxed) + 1 >= 2 &&
                      impl_->error_elapsed_timer.restart() >= 200) {
          process_error(kMultiProxyError);
        }

        return;
      }

      if VLIKELY (!time.machine_id.empty()) {
        impl_->machine_id_set.emplace(time.machine_id);
      }

      if (impl_->machine_id.empty()) {
        impl_->machine_id = time.machine_id;
      } else if (impl_->machine_id != time.machine_id) {
        lock.unlock();

#if VLINK_PROXY_ENABLE_HANDSHAKE
        if (token_mismatch) {
          if (clear_expected_token()) {
            process_error(kMultiProxyError);
          }

          return;
        }
#endif

        if VUNLIKELY (impl_->control_error_count.fetch_add(1, std::memory_order_relaxed) + 1 >= 2 &&
                      impl_->error_elapsed_timer.restart() >= 200) {
          process_error(kMultiProxyError);
        }

        return;
      }
    }

#if VLINK_PROXY_ENABLE_HANDSHAKE
    if VUNLIKELY (token_mismatch) {
      if (clear_expected_token()) {
        process_error(kTokenError);
      }

      return;
    }
#endif

    if VUNLIKELY (time.control_id == 0 && !(impl_->config.direct && impl_->config.role == kListener)) {
      return;
    }

    if (impl_->config.role == kController) {
      if VUNLIKELY (time.control_id != impl_->control_id) {
        if VUNLIKELY (impl_->control_error_count.fetch_add(1, std::memory_order_relaxed) + 1 >= 2 &&
                      impl_->error_elapsed_timer.restart() >= 200) {
          process_error(kControlError);
        }

        return;
      }

      if VUNLIKELY (time.mode != impl_->mode.load(std::memory_order_relaxed)) {
        return;
      }
    }

    {
      std::lock_guard lock(impl_->version_mtx);
      impl_->proxy_version = time.version;
      impl_->ip_list = time.ip_list;
    }

    if (impl_->config.match_version) {
      if VUNLIKELY (time.version != VLINK_VERSION) {
        if VUNLIKELY (impl_->control_error_count.fetch_add(1, std::memory_order_relaxed) + 1 >= 2 &&
                      impl_->error_elapsed_timer.restart() >= 200) {
          process_error(kVersionCompError);
        }
        return;
      }
    }

    if VUNLIKELY (time.reliable_mode != impl_->config.reliable) {
      if VUNLIKELY (impl_->control_error_count.fetch_add(1, std::memory_order_relaxed) + 1 >= 2 &&
                    impl_->error_elapsed_timer.restart() >= 200) {
        process_error(kReliableCompError);
      }
      return;
    }

    if VUNLIKELY (time.tcp_mode != impl_->config.enable_tcp) {
      if VUNLIKELY (impl_->control_error_count.fetch_add(1, std::memory_order_relaxed) + 1 >= 2 &&
                    impl_->error_elapsed_timer.restart() >= 200) {
        process_error(kTcpCompError);
      }
      return;
    }

    if VUNLIKELY (time.direct_mode != impl_->config.direct) {
      if VUNLIKELY (impl_->control_error_count.fetch_add(1, std::memory_order_relaxed) + 1 >= 2 &&
                    impl_->error_elapsed_timer.restart() >= 200) {
        process_error(kDirectCompError);
      }
      return;
    }

    if (impl_->config.direct) {
      bool changed = false;

      if (impl_->config.role == kListener) {
        Control control;
        control.mode = time.mode;
        control.url_meta_list = time.direct_sub_list;

        {
          std::lock_guard control_lock(impl_->control_mtx);

          if (impl_->last_control.mode != control.mode ||
              !is_same_url_meta_list(impl_->last_control.url_meta_list, control.url_meta_list)) {
            impl_->last_control = std::move(control);
            impl_->direct_sync_gen.fetch_add(1U, std::memory_order_acq_rel);
            changed = true;
          }
        }
      }

      if (changed || impl_->direct_sync_dirty.load(std::memory_order_acquire) ||
          impl_->direct_synced_gen.load(std::memory_order_acquire) !=
              impl_->direct_sync_gen.load(std::memory_order_acquire)) {
        post_task([this] { sync_direct_maps(); });
      }
    }

    if VUNLIKELY (time.control_id == 0) {
      return;
    }

    impl_->cpu_usage.store(time.cpu_usage, std::memory_order_relaxed);
    impl_->memory_usage.store(time.memory_usage, std::memory_order_relaxed);

    impl_->connect_elapsed_timer.restart();

    process_error(kNoError);
    process_time(time.sys_time, time.boot_time);
    process_connected(true);
  });

  impl_->info_sub->listen([this](const proxy::InfoListPacket& packet) {
    if VUNLIKELY (this->is_ready_to_quit()) {
      return;
    }

    if VUNLIKELY (packet.control_id == 0) {
      return;
    }

#if VLINK_PROXY_ENABLE_HANDSHAKE
    {
      std::shared_lock token_lock(impl_->token_mtx);

      if VUNLIKELY (impl_->token.empty()) {
        return;
      }
    }
#endif

    if VUNLIKELY (!packet.hostname.empty()) {
      std::shared_lock version_lock(impl_->version_mtx);

      if VUNLIKELY (packet.hostname != impl_->hostname) {
        return;
      }
    }

    Mode entry_mode = kOffline;

    if (impl_->config.role == kController) {
      if VUNLIKELY (packet.control_id != impl_->control_id) {
        return;
      }

      entry_mode = impl_->mode.load(std::memory_order_relaxed);

      if (entry_mode != kObserveOne && entry_mode != kObserveAll && entry_mode != kAuto &&
          entry_mode != kAutoAndObserveAll && !(impl_->config.direct && entry_mode == kRecord)) {
        return;
      }
    }

    if VUNLIKELY (impl_->error.load(std::memory_order_relaxed) != kNoError) {
      return;
    }

    impl_->connect_elapsed_timer.restart();

    std::vector<Info> info_list = packet.info_list;

    for (auto& info : info_list) {
      if VUNLIKELY (!SchemaData::is_valid_type(info.schema)) {
        info.schema = SchemaType::kUnknown;
      }
    }

    if (impl_->config.direct) {
      bool changed = false;

      {
        std::unique_lock direct_lock(impl_->direct_mtx);

        if (!is_same_direct_info_list(impl_->direct_info_list, info_list)) {
          impl_->direct_info_list = info_list;
          impl_->direct_sync_gen.fetch_add(1U, std::memory_order_acq_rel);
          changed = true;
        }
      }

      if (changed || impl_->direct_sync_dirty.load(std::memory_order_acquire) ||
          impl_->direct_synced_gen.load(std::memory_order_acquire) !=
              impl_->direct_sync_gen.load(std::memory_order_acquire)) {
        post_task([this] { sync_direct_maps(); });
      }
    }

    if (impl_->config.role == kController) {
      const auto latest_mode = impl_->mode.load(std::memory_order_relaxed);

      if (entry_mode == kRecord || (latest_mode != kObserveOne && latest_mode != kObserveAll && latest_mode != kAuto &&
                                    latest_mode != kAutoAndObserveAll)) {
        return;
      }
    }

    std::shared_ptr<InfoCallback> callback;

    {
      std::shared_lock lock(impl_->info_mtx);
      callback = impl_->info_callback;
    }

    if VLIKELY (callback) {
      (*callback)(info_list);
    }
  });

  impl_->control_pub->detect_subscribers([this](bool connected) {
    // VLOG_I("Proxy Connected: ", connected);

    if (!is_ready_to_quit() && connected && impl_->config.role == kController) {
      post_task([this]() {
        if VUNLIKELY (is_ready_to_quit()) {
          return;
        }

        std::lock_guard send_lock(impl_->control_send_mtx);

        if VUNLIKELY (is_ready_to_quit() || impl_->control_ret.load(std::memory_order_acquire)) {
          return;
        }

        std::shared_lock lock(impl_->control_mtx);

        if VLIKELY (impl_->last_control.mode != kOffline) {
          impl_->control_ret.store(send_control_sync(impl_->last_control), std::memory_order_release);
        }
      });
    }

    if VUNLIKELY (!connected) {
      process_connected(false);
    }
  });

  impl_->resetting.store(false, std::memory_order_relaxed);
}

void ProxyAPI::clear_current_peer() {
  impl_->cpu_usage.store(0, std::memory_order_relaxed);
  impl_->memory_usage.store(0, std::memory_order_relaxed);

  std::lock_guard version_lock(impl_->version_mtx);
  impl_->hostname.clear();
  impl_->machine_id.clear();
  impl_->ip_list.clear();
}

void ProxyAPI::process_connected(bool connected) {
  if VUNLIKELY (impl_->is_connected.load(std::memory_order_relaxed) != connected &&
                impl_->is_connected.exchange(connected, std::memory_order_acq_rel) != connected) {
    if (!connected) {
      clear_current_peer();
    }

    {
      std::shared_ptr<ConnectCallback> callback;

      {
        std::shared_lock lock(impl_->connect_mtx);
        callback = impl_->connect_callback;
      }

      if VLIKELY (callback) {
        (*callback)(connected);
      }
    }

    if (!impl_->is_connected.load(std::memory_order_acquire) && impl_->config.role == kController &&
        !impl_->resetting.load(std::memory_order_relaxed) &&
        (impl_->error.load(std::memory_order_relaxed) == kNoError ||
         impl_->error.load(std::memory_order_relaxed) == kTokenError ||
         impl_->error.load(std::memory_order_relaxed) == kVersionCompError)) {
      post_task([this]() { reset_handle(); });
    }
  }
}

void ProxyAPI::process_time(uint64_t sys_time, uint64_t boot_time) {
  {
    std::unique_lock time_state_lock(impl_->time_state_mtx);
    impl_->sys_time.store(sys_time, std::memory_order_relaxed);
    impl_->boot_time.store(boot_time, std::memory_order_relaxed);
    impl_->sys_elapsed_timer.restart();
    impl_->boot_elapsed_timer.restart();
  }

  std::shared_ptr<TimeCallback> callback;

  {
    std::shared_lock lock(impl_->time_mtx);
    callback = impl_->time_callback;
  }

  if VLIKELY (callback) {
    (*callback)(sys_time, boot_time);
  }
}

void ProxyAPI::process_error(Error error) {
  const Error prev_error = impl_->error.exchange(error, std::memory_order_acq_rel);

  if (prev_error != error) {
    if (error == kNoError) {
      impl_->control_error_count.store(0, std::memory_order_relaxed);
      impl_->error_elapsed_timer.stop();
    }

    std::shared_ptr<ErrorCallback> callback;

    {
      std::shared_lock lock(impl_->error_mtx);
      callback = impl_->error_callback;
    }

    if VLIKELY (callback) {
      (*callback)(error);
    }
  }
}

}  // namespace vlink
