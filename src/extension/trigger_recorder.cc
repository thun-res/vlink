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

#include "./extension/trigger_recorder.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "./base/clock.h"
#include "./base/elapsed_timer.h"
#include "./base/helpers.h"
#include "./base/logger.h"
#include "./base/timer.h"
#include "./base/utils.h"
#include "./extension/bag_writer.h"
#include "./extension/trigger_plugin_interface.h"

namespace vlink {

static inline std::filesystem::path to_fs_path(const std::string& path) {
#ifdef _WIN32
  return std::filesystem::path(Helpers::string_to_wstring(path));
#else
  return std::filesystem::path(path);
#endif
}

// TriggerRecorder::UrlBuffer
struct TriggerRecorder::UrlBuffer final {
  struct Entry final {
    int64_t capture_ts_us{0};
    std::shared_ptr<const Bytes> payload;
  };

  std::mutex mtx;
  std::deque<Entry> ring;
  uint64_t clock_epoch{0U};
  std::atomic<int64_t> bytes{0};
  int64_t pre_us{0};
  int64_t post_us{0};
  int64_t window_begin_us{INT64_MAX};
  std::atomic<int64_t> retention_us{0};
  int64_t max_packet_size{0};
  int64_t max_size{0};

  std::string url;
  std::string ser_type;
  SampleLostInfo last_lost;
  SampleLostInfo final_lost;
  SchemaType schema_type{SchemaType::kUnknown};
  bool frozen{false};
  bool disabled{false};
  bool getter_semantics{false};

  std::shared_ptr<RawSub> sub;

  int64_t evict_expired(std::atomic<int64_t>& global_bytes);
};

int64_t TriggerRecorder::UrlBuffer::evict_expired(std::atomic<int64_t>& global_bytes) {
  uint64_t epoch = 0U;
  const auto now = static_cast<int64_t>(Clock::sample_now_ns(epoch) / 1000ULL);
  const int64_t horizon = std::min(now - retention_us.load(std::memory_order_relaxed), window_begin_us);
  int64_t expired_bytes = 0;

  if VUNLIKELY (clock_epoch != epoch) {
    clock_epoch = epoch;
    expired_bytes = bytes.load(std::memory_order_relaxed);
    ring.clear();
  } else {
    while (!ring.empty() && ring.front().capture_ts_us < horizon) {
      expired_bytes += static_cast<int64_t>(ring.front().payload->size());
      ring.pop_front();
    }
  }

  if (expired_bytes > 0) {
    bytes.fetch_sub(expired_bytes, std::memory_order_relaxed);
    global_bytes.fetch_sub(expired_bytes, std::memory_order_relaxed);
  }

  return now;
}

// TriggerRecorder::DumpJob
struct TriggerRecorder::DumpJob final {
  uint64_t clock_epoch{0U};
  int64_t trigger_ts{0};
  int64_t wall_trigger_us{0};
  TriggerParams params;
  std::string path;
  std::vector<std::shared_ptr<UrlBuffer>> frozen_buffers;
  CaptureCallback capture_callback;
};

// TriggerRecorder::Impl
struct TriggerRecorder::Impl final {  // NOLINT(clang-analyzer-optin.performance.Padding)
  Config config;
  RawSubFactory raw_sub_factory;

  std::atomic<int64_t> max_post_all_us{0};
  std::atomic<int64_t> global_bytes{0};
  std::atomic<uint64_t> sweep_epoch{0U};
  std::atomic_bool cache_overflow_warned{false};
  std::atomic_bool dumping{false};
  std::atomic_bool writing{false};
  std::atomic_bool running{false};

  std::mutex lifecycle_mtx;
  std::shared_mutex url_buffer_mtx;

  std::unordered_map<std::string, std::shared_ptr<UrlBuffer>> url_buffer_map;
  std::shared_ptr<DumpJob> active_dump_job;

  std::unique_ptr<DiscoveryViewer> viewer;
  Timer sweep_timer;

  std::shared_ptr<TriggerPluginInterface> trigger_plugin;
  std::shared_ptr<BagPluginInterface> bag_plugin;
};

// TriggerRecorder
TriggerRecorder::TriggerRecorder(const Config& config, RawSubFactory&& factory) : impl_(std::make_unique<Impl>()) {
  set_name("TriggerRecorder");
  set_sim_lock(true);

  impl_->config = config;
  impl_->raw_sub_factory = std::move(factory);

  if VUNLIKELY (!impl_->raw_sub_factory) {
    VLOG_F("TriggerRecorder: raw subscriber factory is not set");
  }

  if (impl_->config.dump_dir.empty()) {
    impl_->config.dump_dir = Utils::get_tmp_dir() + "/vlink-trigger";
  }

  impl_->config.default_pre_ms = std::max<int64_t>(0, impl_->config.default_pre_ms);
  impl_->config.default_post_ms = std::max<int64_t>(0, impl_->config.default_post_ms);
  impl_->config.retention_guard_ms = std::max<int64_t>(0, impl_->config.retention_guard_ms);

  if VUNLIKELY (impl_->config.default_pre_ms > kMaxWindowMs || impl_->config.default_post_ms > kMaxWindowMs ||
                impl_->config.retention_guard_ms > kMaxWindowMs) {
    VLOG_F("TriggerRecorder: pre/post/retention_guard exceeds the supported range");
  }

  if VUNLIKELY (impl_->config.default_post_ms + impl_->config.retention_guard_ms >
                std::numeric_limits<uint32_t>::max()) {
    VLOG_F("TriggerRecorder: default post window plus retention guard exceeds the timer range");
  }

  if VUNLIKELY (impl_->config.default_max_packet_size < 0 || impl_->config.default_max_size < 0 ||
                impl_->config.max_cache_size < 0 || impl_->config.sleep_interval < 0 ||
                impl_->config.sleep_time_ms < 0) {
    VLOG_F("TriggerRecorder: byte limits and sleep values must be non-negative");
  }

  if VUNLIKELY (impl_->config.file_type != kVdb && impl_->config.file_type != kVcap) {
    VLOG_F("TriggerRecorder: unsupported file type");
  }

  if VUNLIKELY (impl_->config.overflow != kCoverOldest && impl_->config.overflow != kDropNewest) {
    VLOG_F("TriggerRecorder: unsupported overflow policy");
  }

  for (const auto& [url, value] : impl_->config.url_overrides) {
    if VUNLIKELY (value.pre_ms > kMaxWindowMs || value.post_ms > kMaxWindowMs ||
                  (value.post_ms >= 0 &&
                   value.post_ms + impl_->config.retention_guard_ms > std::numeric_limits<uint32_t>::max())) {
      VLOG_F("TriggerRecorder: URL window exceeds the supported range: ", url);
    }
  }

  std::error_code ec;
  const auto dump_dir_path = to_fs_path(impl_->config.dump_dir);
  std::filesystem::create_directories(dump_dir_path, ec);

  std::error_code query_ec;

  if VUNLIKELY (ec && !std::filesystem::is_directory(dump_dir_path, query_ec)) {
    VLOG_F("TriggerRecorder: cannot create dump_dir '",   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
           impl_->config.dump_dir, "': ", ec.message());  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  impl_->viewer = std::make_unique<DiscoveryViewer>(impl_->config.discovery_filter);
}

TriggerRecorder::~TriggerRecorder() {
  quit(true);
  wait_for_quit();
}

bool TriggerRecorder::dump(const TriggerParams& params) {
  std::string out_file;

  return dump(params, out_file);
}

bool TriggerRecorder::dump(const TriggerParams& params, std::string& out_file) { return dump(params, out_file, {}); }

bool TriggerRecorder::dump(const TriggerParams& params, std::string& out_file, CaptureCallback&& callback) {
  if VUNLIKELY (params.pre_ms > kMaxWindowMs || params.post_ms > kMaxWindowMs) {
    out_file.clear();
    VLOG_E("TriggerRecorder: trigger window exceeds the supported range");
    return false;
  }

  std::shared_ptr<DumpJob> job;
  std::lock_guard lifecycle_lock(impl_->lifecycle_mtx);

  if VUNLIKELY (!impl_->running.load(std::memory_order_acquire) || impl_->dumping.load(std::memory_order_acquire)) {
    out_file.clear();
    return false;
  }

  job = std::make_shared<DumpJob>();
  job->params = params;
  job->capture_callback = std::move(callback);
  const auto& request = job->params;
  out_file.clear();

  if (!request.out_file.empty()) {
    job->path = request.out_file;
  } else {
    const char* file_suffix = impl_->config.file_type == kVcap ? ".vcap" : ".vdb";
    std::string base = request.name_hint.empty() ? BagWriter::get_format_date(nullptr, true) : request.name_hint;
    std::replace(base.begin(), base.end(), '/', '_');
    std::replace(base.begin(), base.end(), '\\', '_');
    job->path = impl_->config.dump_dir + "/" + base + file_suffix;
    uint64_t suffix = 1;
    std::error_code ec;

    while (std::filesystem::exists(std::filesystem::symlink_status(to_fs_path(job->path), ec))) {
      job->path = impl_->config.dump_dir + "/" + base + "_" + std::to_string(suffix++) + file_suffix;
    }
  }

  out_file = job->path;

  int64_t max_post = 0;
  uint64_t trigger_ns = 0U;
  const auto filter_list = Helpers::split_filters(request.filter_str);

  {
    std::shared_lock map_lock(impl_->url_buffer_mtx);
    job->frozen_buffers.reserve(impl_->url_buffer_map.size());
    trigger_ns = Clock::sample_now_ns(job->clock_epoch);
    job->trigger_ts = static_cast<int64_t>(trigger_ns / 1000ULL);
    job->wall_trigger_us = static_cast<int64_t>(ElapsedTimer::get_sys_timestamp(ElapsedTimer::kMicro));

    for (const auto& entry : impl_->url_buffer_map) {
      if (entry.second->disabled) {
        continue;
      }

      if ((!request.whitelist.empty() && request.whitelist.count(entry.second->url) == 0) ||
          request.blacklist.count(entry.second->url) != 0) {
        continue;
      }

      if (!filter_list.empty() && Helpers::matches_filter(entry.second->url, filter_list) == request.black_mode) {
        continue;
      }

      const int64_t pre =
          request.pre_ms >= 0 ? std::min(request.pre_ms * 1000, entry.second->pre_us) : entry.second->pre_us;
      const int64_t post =
          request.post_ms >= 0 ? std::min(request.post_ms * 1000, entry.second->post_us) : entry.second->post_us;
      max_post = std::max(max_post, post);

      std::lock_guard ring_lock(entry.second->mtx);
      entry.second->frozen = true;
      entry.second->window_begin_us = job->trigger_ts - pre;
      job->frozen_buffers.push_back(entry.second);
    }

    impl_->active_dump_job = job;
    impl_->dumping.store(true, std::memory_order_release);
  }

  const int64_t delay_ms = max_post > 0 ? max_post / 1000 + impl_->config.retention_guard_ms : 0;

  auto task = [this, weak_job = std::weak_ptr<DumpJob>(job)]() {
    auto locked_job = weak_job.lock();

    if (locked_job) {
      do_dump(*locked_job);
    }
  };

  VLOG_I("TriggerRecorder: dump scheduling -> ", job->path, " wait_ms=", delay_ms,
         " urls=", job->frozen_buffers.size());

  const bool ok = delay_ms > 0 ? Timer::post_once(this, static_cast<uint32_t>(delay_ms), std::move(task), 0U, {},
                                                  &trigger_ns, job->clock_epoch)
                               : post_task(std::move(task));

  if VUNLIKELY (!ok) {
    // LCOV_EXCL_START GCOVR_EXCL_START
    out_file.clear();
    finish_dump_locked(*job);

    return false;
    // LCOV_EXCL_STOP GCOVR_EXCL_STOP
  }

  return true;
}

bool TriggerRecorder::is_dumping() const noexcept { return impl_->dumping.load(std::memory_order_acquire); }

void TriggerRecorder::bind_trigger_interface(const std::shared_ptr<TriggerPluginInterface>& trigger_interface) {
  std::lock_guard lifecycle_lock(impl_->lifecycle_mtx);

  if VUNLIKELY (impl_->running.load(std::memory_order_acquire) || is_running()) {
    VLOG_E("TriggerRecorder: trigger plugin must be bound while the recorder is stopped");
    return;
  }

  impl_->trigger_plugin = trigger_interface;
}

void TriggerRecorder::clear_trigger_interface() { bind_trigger_interface(nullptr); }

void TriggerRecorder::bind_bag_interface(const std::shared_ptr<BagPluginInterface>& bag_interface) {
  std::lock_guard lock(impl_->lifecycle_mtx);

  if VUNLIKELY (impl_->running.load(std::memory_order_acquire) || is_running()) {
    VLOG_E("TriggerRecorder: bag plugin must be bound while the recorder is stopped");
    return;
  }

  impl_->bag_plugin = bag_interface;
}

void TriggerRecorder::clear_bag_interface() { bind_bag_interface(nullptr); }

void TriggerRecorder::on_begin() {
  MessageLoop::on_begin();

  std::shared_ptr<TriggerPluginInterface> trigger_plugin;

  {
    std::lock_guard lifecycle_lock(impl_->lifecycle_mtx);

    if (!impl_->viewer) {
      try {
        impl_->viewer = std::make_unique<DiscoveryViewer>(impl_->config.discovery_filter);
      } catch (const std::exception& e) {
        VLOG_E("TriggerRecorder: discovery viewer setup failed: ", e.what());
        return;
      }
    }

    impl_->cache_overflow_warned.store(false, std::memory_order_relaxed);

    if VUNLIKELY (!impl_->sweep_timer.attach(this)) {
      VLOG_E("TriggerRecorder: sweep timer failed to attach");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return;                                                   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if VUNLIKELY (!impl_->viewer->async_run()) {
      VLOG_E("TriggerRecorder: discovery viewer failed to start");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return;                                                       // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    impl_->sweep_timer.start([this]() { sweep_evict(); });

    impl_->running.store(true, std::memory_order_release);
    impl_->viewer->register_callback(
        [this](const std::vector<DiscoveryViewer::Info>& list) { handle_discovery(list); });
    trigger_plugin = impl_->trigger_plugin;
  }

  if (trigger_plugin) {
    trigger_plugin->on_start();
  }
}

void TriggerRecorder::on_end() {
  bool recorder_started = false;
  std::unique_ptr<DiscoveryViewer> viewer;
  std::shared_ptr<DumpJob> abandoned_job;
  std::vector<std::shared_ptr<RawSub>> retired_subscribers;
  std::shared_ptr<TriggerPluginInterface> trigger_plugin;

  {
    std::lock_guard lifecycle_lock(impl_->lifecycle_mtx);

    recorder_started = impl_->running.exchange(false, std::memory_order_acq_rel);
    impl_->sweep_timer.stop();
    viewer = std::move(impl_->viewer);
    trigger_plugin = impl_->trigger_plugin;
  }

  if (viewer) {
    viewer->quit(true);
    viewer->wait_for_quit();
    viewer.reset();
  }

  {
    std::lock_guard lifecycle_lock(impl_->lifecycle_mtx);

    impl_->dumping.store(false, std::memory_order_release);
    abandoned_job = std::move(impl_->active_dump_job);

    std::unique_lock lock(impl_->url_buffer_mtx);
    retired_subscribers.reserve(impl_->url_buffer_map.size());

    for (auto& entry : impl_->url_buffer_map) {
      retired_subscribers.push_back(deactivate_url_buffer(*entry.second));
    }

    impl_->url_buffer_map.clear();
    impl_->global_bytes.store(0, std::memory_order_relaxed);
    impl_->max_post_all_us.store(0, std::memory_order_relaxed);
  }

  retired_subscribers.clear();

  if (recorder_started) {
    if VUNLIKELY (abandoned_job) {
      VLOG_E("TriggerRecorder: dump failed -> ", abandoned_job->path, " error=dump abandoned at shutdown");

      if (trigger_plugin) {
        TriggerPluginInterface::DumpResult result;
        result.reason = abandoned_job->params.reason;
        result.path = abandoned_job->path;
        result.error = "dump abandoned at shutdown";
        trigger_plugin->on_dump_failed(result);
      }
    }

    if (trigger_plugin) {
      trigger_plugin->flush();
      trigger_plugin->on_stop();
    }
  }

  MessageLoop::on_end();
}

// LCOV_EXCL_START GCOVR_EXCL_START
void TriggerRecorder::handle_data(UrlBuffer& url_buffer, const Bytes& data) {
  if VUNLIKELY (!impl_->running.load(std::memory_order_relaxed) || url_buffer.disabled) {
    return;
  }

  if VUNLIKELY (impl_->config.busy_skip_data && impl_->writing.load(std::memory_order_relaxed)) {
    return;
  }

  const size_t data_size = data.size();

  if VUNLIKELY (data_size > static_cast<size_t>(std::numeric_limits<int64_t>::max())) {
    return;
  }

  const auto incoming = static_cast<int64_t>(data_size);

  if VUNLIKELY (url_buffer.max_packet_size > 0 && incoming > url_buffer.max_packet_size) {
    return;
  }

  if VUNLIKELY (url_buffer.max_size > 0 && incoming > url_buffer.max_size) {
    return;
  }

  if VUNLIKELY (impl_->config.max_cache_size > 0 && incoming > impl_->config.max_cache_size) {
    if (!impl_->cache_overflow_warned.exchange(true, std::memory_order_relaxed)) {
      VLOG_W("TriggerRecorder: max_cache_size exceeded, current=", impl_->global_bytes.load(std::memory_order_relaxed),
             " incoming=", incoming, " limit=", impl_->config.max_cache_size, " action=drop");
    }

    return;
  }

  const int64_t max_size = url_buffer.max_size;
  const int64_t max_cache_size = impl_->config.max_cache_size;
  const bool drop_newest = impl_->config.overflow == kDropNewest;

  bool maybe_full =
      drop_newest && max_size > 0 && url_buffer.bytes.load(std::memory_order_relaxed) > max_size - incoming;

  if (max_cache_size > 0) {
    const int64_t global = impl_->global_bytes.load(std::memory_order_relaxed);
    const int64_t limit = max_cache_size - incoming;

    if (global > limit) {
      if VUNLIKELY (impl_->sweep_epoch.load(std::memory_order_acquire) != Clock::get_epoch()) {
        sweep_evict();
      }

      maybe_full = drop_newest || global - url_buffer.bytes.load(std::memory_order_relaxed) > limit;
    }
  }

  if VUNLIKELY (maybe_full) {
    bool drop = false;
    bool warn_overflow = false;
    int64_t warn_global = 0;

    {
      std::lock_guard lock(url_buffer.mtx);

      if VUNLIKELY (!url_buffer.sub) {
        return;
      }

      url_buffer.evict_expired(impl_->global_bytes);
      const int64_t url_bytes = url_buffer.bytes.load(std::memory_order_relaxed);

      if (drop_newest && max_size > 0 && url_bytes > max_size - incoming) {
        return;
      }

      if (max_cache_size > 0) {
        const int64_t global = impl_->global_bytes.load(std::memory_order_relaxed);
        const int64_t global_limit = max_cache_size - incoming;

        if ((drop_newest && global > global_limit) || (!drop_newest && global - url_bytes > global_limit)) {
          drop = true;

          if (!impl_->cache_overflow_warned.exchange(true, std::memory_order_relaxed)) {
            warn_overflow = true;
            warn_global = global;
          }
        }
      }
    }

    if (warn_overflow) {
      VLOG_W("TriggerRecorder: max_cache_size exceeded, current=", warn_global, " incoming=", incoming,
             " limit=", max_cache_size, " policy=", drop_newest ? "drop" : "cover");
    }

    if (drop) {
      return;
    }
  }

  auto payload = std::make_shared<const Bytes>(Bytes::deep_copy(data.data(), data_size));

  if VUNLIKELY (payload->size() != data_size) {
    return;
  }

  bool warn_overflow = false;
  int64_t warn_global = 0;

  {
    std::lock_guard lock(url_buffer.mtx);

    if VUNLIKELY (!url_buffer.sub) {
      return;
    }

    const int64_t capture_ts = url_buffer.evict_expired(impl_->global_bytes);
    const int64_t url_bytes = url_buffer.bytes.load(std::memory_order_relaxed);

    const size_t evictable_count = url_buffer.ring.size();
    size_t evict_count = 0;
    int64_t evict_bytes = 0;
    int64_t local_need = 0;

    if (max_size > 0 && url_bytes > max_size - incoming) {
      local_need = url_bytes - (max_size - incoming);
    }

    if (local_need > 0 && drop_newest) {
      return;
    }

    url_buffer.ring.push_back(UrlBuffer::Entry{capture_ts, std::move(payload)});

    int64_t global = impl_->global_bytes.load(std::memory_order_relaxed);
    bool committed = false;

    while (true) {
      int64_t global_need = 0;

      if (max_cache_size > 0 && global > max_cache_size - incoming) {
        global_need = global - (max_cache_size - incoming);

        if (!impl_->cache_overflow_warned.exchange(true, std::memory_order_relaxed)) {
          warn_overflow = true;
          warn_global = global;
        }

        if (drop_newest) {
          payload = std::move(url_buffer.ring.back().payload);
          url_buffer.ring.pop_back();
          break;
        }
      }

      const int64_t need = std::max(local_need, global_need);

      while (evict_count < evictable_count && evict_bytes < need) {
        evict_bytes += static_cast<int64_t>(url_buffer.ring[evict_count].payload->size());
        ++evict_count;
      }

      while (evict_count > 0 &&
             evict_bytes - static_cast<int64_t>(url_buffer.ring[evict_count - 1].payload->size()) >= need) {
        evict_bytes -= static_cast<int64_t>(url_buffer.ring[evict_count - 1].payload->size());
        --evict_count;
      }

      if (evict_bytes < need || evict_bytes > global) {
        payload = std::move(url_buffer.ring.back().payload);
        url_buffer.ring.pop_back();
        break;
      }

      if VUNLIKELY (global - evict_bytes > std::numeric_limits<int64_t>::max() - incoming) {
        payload = std::move(url_buffer.ring.back().payload);
        url_buffer.ring.pop_back();
        break;
      }

      const int64_t desired = global - evict_bytes + incoming;

      if (impl_->global_bytes.compare_exchange_weak(global, desired, std::memory_order_relaxed,
                                                    std::memory_order_relaxed)) {
        committed = true;
        break;
      }
    }

    if (committed) {
      for (size_t index = 0; index < evict_count; ++index) {
        url_buffer.ring.pop_front();
      }

      url_buffer.bytes.store(url_bytes - evict_bytes + incoming, std::memory_order_relaxed);
    }
  }

  if VUNLIKELY (warn_overflow) {
    VLOG_W("TriggerRecorder: max_cache_size exceeded, current=", warn_global, " incoming=", incoming,
           " limit=", max_cache_size, " policy=", drop_newest ? "drop" : "cover");
  }
}

std::shared_ptr<TriggerRecorder::UrlBuffer> TriggerRecorder::build_url_buffer(const DiscoveryViewer::Info& info) {
  auto url_buffer = std::make_shared<UrlBuffer>();
  url_buffer->url = info.url;
  url_buffer->ser_type = info.ser_type;
  url_buffer->schema_type = info.schema_type;

  UrlConfig url_config;

  auto override_iter = impl_->config.url_overrides.find(info.url);

  if (override_iter != impl_->config.url_overrides.end()) {
    url_config = override_iter->second;
  }

  const int64_t pre_ms = url_config.pre_ms >= 0 ? url_config.pre_ms : impl_->config.default_pre_ms;
  const int64_t post_ms = url_config.post_ms >= 0 ? url_config.post_ms : impl_->config.default_post_ms;

  url_buffer->pre_us = url_config.only_back ? 0 : pre_ms * 1000;
  url_buffer->post_us = url_config.only_front ? 0 : post_ms * 1000;
  url_buffer->disabled = url_config.only_front && url_config.only_back;
  url_buffer->getter_semantics = (info.type & kSetter) != 0;
  url_buffer->max_packet_size =
      url_config.max_packet_size >= 0 ? url_config.max_packet_size : impl_->config.default_max_packet_size;
  url_buffer->max_size = url_config.max_size >= 0 ? url_config.max_size : impl_->config.default_max_size;

  const int64_t guard = impl_->config.retention_guard_ms * 1000;
  const int64_t initial_max_post =
      std::max(impl_->max_post_all_us.load(std::memory_order_relaxed), url_buffer->post_us);
  url_buffer->retention_us.store(url_buffer->pre_us + initial_max_post + 2 * guard, std::memory_order_relaxed);

  if (url_buffer->disabled) {
    VLOG_W("TriggerRecorder: URL has both only_front and only_back, window is empty: ", info.url);
  }

  try {
    auto sub = impl_->raw_sub_factory(info.url, InitType::kWithoutInit);

    if VUNLIKELY (!sub) {
      VLOG_W("TriggerRecorder: raw subscriber factory returned null, URL skipped: ", info.url);
      return nullptr;
    }

    if (url_buffer->getter_semantics) {
      sub->mark_as_getter();
    }

    sub->set_latency_and_lost_enabled(true);
    sub->set_ser_type(info.ser_type, info.schema_type);
    sub->set_discovery_enabled(false);
    sub->set_safety_quit(true);

    if VUNLIKELY (!sub->init()) {
      VLOG_W("TriggerRecorder: subscriber init failed, URL skipped: ", info.url);
      return nullptr;
    }

    url_buffer->last_lost = sub->get_lost();
    url_buffer->sub = std::move(sub);

    if VUNLIKELY (!url_buffer->sub->listen(
                      [this, weak_buffer = std::weak_ptr<UrlBuffer>(url_buffer)](const Bytes& data) {
                        auto locked = weak_buffer.lock();

                        if VLIKELY (locked) {
                          handle_data(*locked, data);
                        }
                      })) {
      deactivate_url_buffer(*url_buffer);
      VLOG_W("TriggerRecorder: subscriber listen failed, URL skipped: ", info.url);
      return nullptr;
    }
  } catch (const std::exception& e) {
    if (url_buffer->sub) {
      deactivate_url_buffer(*url_buffer);
    }

    VLOG_W("TriggerRecorder: subscriber setup failed, URL skipped: ", info.url, " (", e.what(), ")");
    return nullptr;
  }

  return url_buffer;
}

std::shared_ptr<TriggerRecorder::RawSub> TriggerRecorder::deactivate_url_buffer(UrlBuffer& url_buffer) {
  std::lock_guard ring_lock(url_buffer.mtx);
  const int64_t url_bytes = url_buffer.bytes.load(std::memory_order_relaxed);

  if (url_buffer.frozen) {
    url_buffer.final_lost = url_buffer.sub->get_lost();
  } else if (url_bytes > 0) {
    impl_->global_bytes.fetch_sub(url_bytes, std::memory_order_relaxed);
  }

  return std::move(url_buffer.sub);
}

void TriggerRecorder::recompute_retention() {
  int64_t max_post = 0;

  for (const auto& entry : impl_->url_buffer_map) {
    max_post = std::max(max_post, entry.second->post_us);
  }

  impl_->max_post_all_us.store(max_post, std::memory_order_relaxed);

  const int64_t guard = impl_->config.retention_guard_ms * 1000;

  for (const auto& entry : impl_->url_buffer_map) {
    UrlBuffer* url_buffer = entry.second.get();
    const int64_t updated = url_buffer->pre_us + max_post + 2 * guard;

    if (url_buffer->frozen && updated < url_buffer->retention_us.load(std::memory_order_relaxed)) {
      continue;
    }

    url_buffer->retention_us.store(updated, std::memory_order_relaxed);
  }
}

void TriggerRecorder::handle_discovery(const std::vector<DiscoveryViewer::Info>& list) {
  if VUNLIKELY (!impl_->running.load(std::memory_order_acquire)) {
    return;
  }

  std::vector<std::shared_ptr<UrlBuffer>> new_buffers;
  std::unordered_set<std::string_view> current;

  if (impl_->config.destroy_on_offline) {
    current.reserve(list.size());
  }

  for (const auto& info : list) {
    if ((info.type & (kPublisher | kSetter)) == 0) {
      continue;
    }

    if (impl_->config.destroy_on_offline) {
      current.insert(info.url);
    }

    if ((std::find(impl_->config.blacklist.begin(), impl_->config.blacklist.end(), info.url) !=
         impl_->config.blacklist.end()) ||
        (!impl_->config.whitelist.empty() && std::find(impl_->config.whitelist.begin(), impl_->config.whitelist.end(),
                                                       info.url) == impl_->config.whitelist.end())) {
      continue;
    }

    auto existing = impl_->url_buffer_map.find(info.url);

    if VLIKELY (existing != impl_->url_buffer_map.end()) {
      if VLIKELY (existing->second->ser_type == info.ser_type && existing->second->schema_type == info.schema_type &&
                  existing->second->getter_semantics == ((info.type & kSetter) != 0)) {
        continue;
      }
    }

    auto url_buffer = build_url_buffer(info);

    if (url_buffer) {
      new_buffers.push_back(std::move(url_buffer));
    }
  }

  if (new_buffers.empty() && !impl_->config.destroy_on_offline) {
    return;
  }

  std::vector<std::shared_ptr<RawSub>> retired_subscribers;

  {
    std::unique_lock lock(impl_->url_buffer_mtx);
    bool retention_changed = false;

    for (auto& url_buffer : new_buffers) {
      std::string url = url_buffer->url;
      auto existing = impl_->url_buffer_map.find(url);

      if (existing == impl_->url_buffer_map.end()) {
        impl_->url_buffer_map.emplace(std::move(url), std::move(url_buffer));
        retention_changed = true;
        continue;
      }

      retired_subscribers.push_back(deactivate_url_buffer(*existing->second));
      existing->second = std::move(url_buffer);
    }

    if (impl_->config.destroy_on_offline) {
      for (auto iter = impl_->url_buffer_map.begin(); iter != impl_->url_buffer_map.end();) {
        if VUNLIKELY (current.count(std::string_view(iter->first)) == 0) {
          retired_subscribers.push_back(deactivate_url_buffer(*iter->second));
          iter = impl_->url_buffer_map.erase(iter);
          retention_changed = true;
        } else {
          ++iter;
        }
      }
    }

    if (retention_changed) {
      recompute_retention();
    }
  }
}

void TriggerRecorder::sweep_evict() {
  const auto epoch = Clock::get_epoch();
  std::shared_lock lock(impl_->url_buffer_mtx);

  for (const auto& entry : impl_->url_buffer_map) {
    std::lock_guard ring_lock(entry.second->mtx);
    entry.second->evict_expired(impl_->global_bytes);
  }

  impl_->sweep_epoch.store(epoch, std::memory_order_release);
}
// LCOV_EXCL_STOP GCOVR_EXCL_STOP

void TriggerRecorder::finish_dump(DumpJob& job) {
  std::lock_guard lifecycle_lock(impl_->lifecycle_mtx);
  finish_dump_locked(job);
}

void TriggerRecorder::finish_dump_locked(DumpJob& job) {
  if VUNLIKELY (impl_->active_dump_job.get() != &job) {
    return;
  }

  std::shared_lock map_lock(impl_->url_buffer_mtx);

  for (const auto& url_buffer : job.frozen_buffers) {
    std::lock_guard ring_lock(url_buffer->mtx);
    url_buffer->frozen = false;
    url_buffer->window_begin_us = INT64_MAX;

    const int64_t url_bytes = url_buffer->bytes.load(std::memory_order_relaxed);

    if (!url_buffer->sub && url_bytes > 0) {
      impl_->global_bytes.fetch_sub(url_bytes, std::memory_order_relaxed);
    }
  }

  impl_->writing.store(false, std::memory_order_release);
  recompute_retention();
  impl_->dumping.store(false, std::memory_order_release);
  impl_->active_dump_job.reset();
}

// LCOV_EXCL_START GCOVR_EXCL_START
void TriggerRecorder::notify_dump_failed(const DumpJob& job, std::string_view error) {
  VLOG_E("TriggerRecorder: dump failed -> ", job.path, " error=", error);

  std::shared_ptr<TriggerPluginInterface> trigger_plugin;

  {
    std::lock_guard lifecycle_lock(impl_->lifecycle_mtx);
    trigger_plugin = impl_->trigger_plugin;
  }

  if (!trigger_plugin) {
    return;
  }

  TriggerPluginInterface::DumpResult result;
  result.reason = job.params.reason;
  result.path = job.path;
  result.error = error;
  trigger_plugin->on_dump_failed(result);
}
// LCOV_EXCL_STOP GCOVR_EXCL_STOP

void TriggerRecorder::do_dump(DumpJob& job) {
  struct FinishGuard final {
    TriggerRecorder& recorder;
    DumpJob& job;

    ~FinishGuard() { recorder.finish_dump(job); }
  };

  struct StreamSlice final {
    const UrlBuffer* source{nullptr};
    std::vector<UrlBuffer::Entry> entries;
    size_t cursor{0U};
  };

  struct LossInfo final {
    const UrlBuffer* source{nullptr};
    double loss{0.0};
  };

  FinishGuard guard{*this, job};

  if VUNLIKELY (job.clock_epoch != Clock::get_epoch()) {
    notify_dump_failed(job, "clock changed during capture");
    return;
  }

  const auto& params = job.params;
  const auto& path = job.path;
  auto* trigger_plugin = impl_->trigger_plugin.get();
  const int64_t trigger_ts = job.trigger_ts;
  const uint64_t dump_steady_start_ns = Clock::steady_now_ns();

  const int64_t trigger_post_us = params.post_ms >= 0 ? params.post_ms * 1000 : -1;

  std::vector<StreamSlice> streams;
  streams.reserve(job.frozen_buffers.size());
  std::vector<LossInfo> losses;
  losses.reserve(job.frozen_buffers.size());
  std::vector<CaptureInfo> captures(job.capture_callback ? job.frozen_buffers.size() : 0U);
  size_t snapshot_frame_count = 0U;
  int64_t min_capture = trigger_ts;

  // LCOV_EXCL_START GCOVR_EXCL_START
  for (size_t i = 0U; i < job.frozen_buffers.size(); ++i) {
    const auto& url_buffer = job.frozen_buffers[i];
    std::lock_guard ring_lock(url_buffer->mtx);
    SampleLostInfo current_lost = url_buffer->sub ? url_buffer->sub->get_lost() : url_buffer->final_lost;
    const auto& previous = url_buffer->last_lost;
    double loss = -1.0;

    if (current_lost.total > previous.total && current_lost.lost >= previous.lost) {
      const auto total = current_lost.total - previous.total;
      const auto lost = current_lost.lost - previous.lost;

      if (lost <= total) {
        loss = static_cast<double>(lost) / total;
      }
    }

    url_buffer->last_lost = current_lost;

    const int64_t post = trigger_post_us >= 0 ? std::min(trigger_post_us, url_buffer->post_us) : url_buffer->post_us;

    const int64_t window_begin = std::exchange(url_buffer->window_begin_us, INT64_MAX);
    const int64_t window_end = trigger_ts + post;

    auto first = url_buffer->ring.end();

    if (url_buffer->clock_epoch == job.clock_epoch) {
      first = std::lower_bound(
          url_buffer->ring.begin(), url_buffer->ring.end(), window_begin,
          [](const UrlBuffer::Entry& entry, int64_t timestamp) { return entry.capture_ts_us < timestamp; });
    }

    auto last = std::upper_bound(
        first, url_buffer->ring.end(), window_end,
        [](int64_t timestamp, const UrlBuffer::Entry& entry) { return timestamp < entry.capture_ts_us; });

    const auto count = static_cast<size_t>(last - first);
    CaptureInfo* capture = captures.empty() ? nullptr : &captures[i];
    losses.push_back(LossInfo{url_buffer.get(), loss});

    if (capture) {
      capture->pre_ms = (trigger_ts - window_begin) / 1000;
      capture->post_ms = post / 1000;
      capture->frame_count = static_cast<int64_t>(count);
    }

    if (count == 0U) {
      continue;
    }

    min_capture = std::min(min_capture, first->capture_ts_us);
    snapshot_frame_count += count;

    auto& slice = streams.emplace_back();
    slice.source = url_buffer.get();

    if (!capture) {
      slice.entries.assign(first, last);
      continue;
    }

    auto previous_ts = first->capture_ts_us;
    capture->first_us = previous_ts - trigger_ts;
    slice.entries.reserve(count);

    for (; first != last; ++first) {
      capture->max_gap_us = std::max(capture->max_gap_us, first->capture_ts_us - previous_ts);
      previous_ts = first->capture_ts_us;
      slice.entries.push_back(*first);
    }

    capture->last_us = previous_ts - trigger_ts;
  }
  // LCOV_EXCL_STOP GCOVR_EXCL_STOP

  const bool simulated = Clock::get_mode() != Clock::kSystem;

  if VUNLIKELY (job.clock_epoch != Clock::get_epoch()) {
    notify_dump_failed(job, "clock changed during capture");
    return;
  }

  if (trigger_plugin) {
    TriggerPluginInterface::TriggerContext context;
    context.reason = params.reason;
    context.name_hint = params.name_hint;
    context.out_file = params.out_file;
    context.pre_ms = params.pre_ms;
    context.post_ms = params.post_ms;
    context.trigger_timestamp = job.wall_trigger_us;

    trigger_plugin->on_trigger(context);
  }

  BagWriter::Config writer_config;
  writer_config.compress = impl_->config.enable_compress ? BagWriter::kCompressAuto : BagWriter::kCompressNone;
  writer_config.enable_chunk_crc = impl_->config.enable_chunk_crc;
  writer_config.tag_name = params.reason;
  writer_config.sync_mode = true;
  writer_config.optimize_on_exit = true;

  const int64_t start_timestamp = (simulated ? min_capture : job.wall_trigger_us - (trigger_ts - min_capture)) / 1000;
  writer_config.start_timestamp = start_timestamp == 0 ? BagWriter::Config::kEpochStart : start_timestamp;

  const bool auto_named = params.out_file.empty();
  const auto output_path = auto_named ? to_fs_path(path) : std::filesystem::path{};

  if (auto_named) {
    std::error_code ec;

    if VUNLIKELY (std::filesystem::symlink_status(output_path, ec).type() != std::filesystem::file_type::not_found) {
      notify_dump_failed(job, "generated dump path is no longer available");
      return;
    }
  }

  std::shared_ptr<BagWriter> writer;
  auto fail_write = [this, &job, &writer, auto_named, &output_path](std::string_view error) {
    const bool remove_output = writer && auto_named;
    writer.reset();

    if (remove_output) {
      std::error_code ec;
      std::filesystem::remove(output_path, ec);

      if (ec) {
        VLOG_W("TriggerRecorder: failed to remove incomplete dump ", job.path, ": ", ec.message());
      }
    }

    notify_dump_failed(job, error);
  };

  try {
    writer = BagWriter::create(path, writer_config);

    if (writer && impl_->bag_plugin) {
      writer->bind_bag_interface(impl_->bag_plugin);
    }
  } catch (const std::exception& e) {
    // LCOV_EXCL_START GCOVR_EXCL_START
    fail_write(e.what());
    return;
    // LCOV_EXCL_STOP GCOVR_EXCL_STOP
  }

  if VUNLIKELY (!writer) {
    // LCOV_EXCL_START GCOVR_EXCL_START
    notify_dump_failed(job, "unsupported bag suffix");
    return;
    // LCOV_EXCL_STOP GCOVR_EXCL_STOP
  }

  for (const auto& info : losses) {
    writer->set_url_loss(info.source->url, info.loss);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  TriggerPluginInterface::DumpContext dump_context;

  impl_->writing.store(true, std::memory_order_release);
  VLOG_I("TriggerRecorder: dump writing -> ", path, " frames=", snapshot_frame_count, " urls=", losses.size());

  if (trigger_plugin) {
    dump_context.reason = params.reason;
    dump_context.path = path;
    dump_context.start_timestamp = start_timestamp;
    dump_context.url_count = static_cast<int64_t>(losses.size());
    trigger_plugin->on_dump_started(dump_context);
  }

  int64_t throttle_bytes = 0;
  int64_t byte_count = 0;
  bool persistence_failed = false;
  Frame frame;

  std::vector<size_t> heap(streams.size());
  std::iota(heap.begin(), heap.end(), static_cast<size_t>(0U));

  const auto heap_cmp = [&streams](size_t lhs, size_t rhs) noexcept {
    const int64_t lhs_ts = streams[lhs].entries[streams[lhs].cursor].capture_ts_us;
    const int64_t rhs_ts = streams[rhs].entries[streams[rhs].cursor].capture_ts_us;

    if (lhs_ts != rhs_ts) {
      return lhs_ts > rhs_ts;
    }

    return lhs > rhs;
  };

  if (heap.size() > 1U) {
    std::make_heap(heap.begin(), heap.end(), heap_cmp);
  }

  while (!heap.empty()) {
    // LCOV_EXCL_START GCOVR_EXCL_START
    if (heap.size() > 1U) {
      std::pop_heap(heap.begin(), heap.end(), heap_cmp);
    }

    const size_t stream_index = heap.back();
    heap.pop_back();

    auto& stream = streams[stream_index];
    auto& item = stream.entries[stream.cursor++];
    const UrlBuffer* const source = stream.source;

    const auto item_size = static_cast<int64_t>(item.payload->size());
    frame.timestamp = item.capture_ts_us - min_capture;
    frame.url = source->url;

    if VUNLIKELY (source->ser_type.empty() &&
                  (source->schema_type == SchemaType::kUnknown || source->schema_type == SchemaType::kRaw)) {
      frame.ser_type = "raw";
      frame.schema_type = SchemaType::kRaw;
    } else {
      frame.ser_type = source->ser_type;
      frame.schema_type = source->schema_type;
    }

    frame.action_type = source->getter_semantics ? ActionType::kGet : ActionType::kSubscribe;
    frame.data = Bytes::shallow_copy(item.payload->data(), item.payload->size());

    try {
      persistence_failed = writer->push(frame) < 0;
    } catch (const std::exception& e) {
      VLOG_E("TriggerRecorder: failed to write frame: ", e.what());
      persistence_failed = true;
    }

    if VUNLIKELY (persistence_failed) {
      break;
    }

    byte_count += item_size;

    if (trigger_plugin) {
      trigger_plugin->on_frame(frame, dump_context);
    }

    frame.data.clear();
    item.payload.reset();

    if (stream.cursor < stream.entries.size()) {
      heap.push_back(stream_index);

      if (heap.size() > 1U) {
        std::push_heap(heap.begin(), heap.end(), heap_cmp);
      }
    }

    if (impl_->config.sleep_time_ms > 0 && impl_->config.sleep_interval > 0) {
      throttle_bytes += item_size;

      if (throttle_bytes >= impl_->config.sleep_interval) {
        std::this_thread::sleep_for(std::chrono::milliseconds(impl_->config.sleep_time_ms));
        throttle_bytes = 0;
      }
    }
    // LCOV_EXCL_STOP GCOVR_EXCL_STOP
  }

  frame.data.clear();

  std::vector<StreamSlice>().swap(streams);

  if (impl_->bag_plugin) {
    try {
      writer->clear_bag_interface();
    } catch (const std::exception& e) {
      VLOG_E("TriggerRecorder: failed to flush bag plugin: ", e.what());
      persistence_failed = true;
    }
  }

  writer->close();
  impl_->writing.store(false, std::memory_order_release);

  if VUNLIKELY (persistence_failed || writer->fail()) {
    fail_write("writer persistence failure");
    return;
  }

  writer.reset();

  if (auto_named && impl_->config.max_dump_file_count > 0) {
    const auto file_extension = output_path.extension();
    const auto file_name = output_path.filename();
    const auto dump_dir_path = to_fs_path(impl_->config.dump_dir);
    std::vector<std::string> removed;
    std::error_code ec;
    std::vector<std::pair<std::filesystem::path, std::filesystem::file_time_type>> files;
    std::filesystem::directory_iterator iter(dump_dir_path, ec);

    if (!ec) {
      for (const std::filesystem::directory_iterator end; iter != end; iter.increment(ec)) {
        std::error_code type_ec;

        if (iter->path().filename() != file_name && iter->path().extension() == file_extension &&
            iter->is_regular_file(type_ec)) {
          std::error_code time_ec;
          files.emplace_back(iter->path(), std::filesystem::last_write_time(*iter, time_ec));
        }
      }

      std::vector<size_t> order(files.size());
      std::iota(order.begin(), order.end(), static_cast<size_t>(0U));

      if (order.size() > 1U) {
        std::sort(order.begin(), order.end(), [&files](size_t left, size_t right) {
          if (files[left].second != files[right].second) {
            return files[left].second < files[right].second;
          }

          return files[left].first < files[right].first;
        });
      }

      const auto max_count = static_cast<size_t>(impl_->config.max_dump_file_count);
      const size_t remove_count = files.size() >= max_count ? files.size() - max_count + 1 : 0;

      if (trigger_plugin && remove_count > 0U) {
        removed.reserve(remove_count);
      }

      for (size_t index = 0; index < remove_count; ++index) {
        std::error_code remove_error;
        const auto& target_path = files[order[index]].first;

        if (std::filesystem::remove(target_path, remove_error) && trigger_plugin) {
          removed.push_back(Helpers::path_to_string(target_path));
        }
      }
    }

    if (trigger_plugin) {
      for (const auto& removed_path : removed) {
        trigger_plugin->on_file_rotated(removed_path);
      }
    }
  }

  if (trigger_plugin) {
    TriggerPluginInterface::DumpResult result;
    result.reason = params.reason;
    result.path = path;
    result.frame_count = static_cast<int64_t>(snapshot_frame_count);
    result.byte_count = byte_count;
    result.url_count = static_cast<int64_t>(losses.size());
    result.start_timestamp = start_timestamp;
    result.duration_us = static_cast<int64_t>((Clock::steady_now_ns() - dump_steady_start_ns) / 1000ULL);
    result.success = true;

    trigger_plugin->on_dump_finished(result);
  }

  for (size_t i = 0U; i < captures.size(); ++i) {
    job.capture_callback(job.frozen_buffers[i]->url, captures[i]);
  }

  VLOG_I("TriggerRecorder: dump finished -> ", path, " frames=", snapshot_frame_count, " bytes=", byte_count);
}

}  // namespace vlink
