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

#include "./extension/bag_reader.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <limits>
#include <memory>
#include <numeric>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "./base/clock.h"
#include "./base/helpers.h"
#include "./base/logger.h"
#include "./base/utils.h"
#include "./extension/bag_plugin_interface.h"
#include "./extension/vcap_reader.h"
#include "./extension/vdb_reader.h"
#include "./impl/url.h"
#include "./private/unordered_dense.h"

namespace vlink {

// UrlMeta
bool BagReader::Info::UrlMeta::operator<(const BagReader::Info::UrlMeta& target) const noexcept {
  int lindex = Url::get_sort_index(url);
  int rindex = Url::get_sort_index(target.url);

  if (lindex < rindex) {
    return true;
  } else if (lindex > rindex) {
    return false;
  } else if (url < target.url) {
    return true;
  } else if (url > target.url) {
    return false;
  }

  return index < target.index;
}

static void convert_url_metas(BagPluginInterface& plugin_interface, std::vector<BagReader::Info::UrlMeta>& url_metas,
                              DenseMap<std::string, std::string>& playback_url_remap,
                              DenseSet<std::string>& excluded_playback_urls) {
  url_metas.erase(
      std::remove_if(url_metas.begin(), url_metas.end(),
                     [&plugin_interface, &playback_url_remap, &excluded_playback_urls](BagReader::Info::UrlMeta& meta) {
                       const std::string input_url = meta.url;

                       if VUNLIKELY (!plugin_interface.convert_url_meta(meta.url, meta.ser_type, meta.schema_type)) {
                         excluded_playback_urls.emplace(input_url);
                         return true;
                       }

                       if (meta.url != input_url) {
                         playback_url_remap[input_url] = meta.url;
                       }

                       return false;
                     }),
      url_metas.end());
}

// BagUrlMetaEntry
struct BagUrlMetaEntry final {
  std::string ser_type;
  SchemaType schema_type{SchemaType::kUnknown};
};

// BagReader::PlaybackRules
struct BagReader::PlaybackRules final {
  DenseMap<std::string, std::string> remap;
  DenseSet<std::string> excluded;
};

// BagReader::Impl
struct BagReader::Impl final {
  std::shared_ptr<BagReader::OutputCallback> output_callback;
  std::shared_ptr<BagPluginInterface> plugin_interface;
  BagPluginInterface::BindingPtr binding;
  std::shared_ptr<BagPluginInterface::Gate> gate;
  bool detaching{false};
  PlaybackRules playback_rules;
  DenseMap<std::string, BagUrlMetaEntry> url_meta_lookup;
  std::unordered_map<std::string, std::string> url_to_ser_map;
  std::unordered_map<std::string, SchemaType> url_to_schema_type_map;
  std::atomic_bool playback_url_rules_enabled{false};
  std::atomic<uint64_t> playback_state_gen{1U};
  mutable std::shared_mutex playback_state_mtx;

  std::atomic_bool drive_clock{false};
  std::atomic<uint64_t> driven_epoch{0U};
  bool has_start_timestamp{true};
  bool cursor_opened{false};
  bool cursor_eof{false};
  std::atomic_bool cursor_fail{false};
  std::atomic_bool read_fail{false};
};

// BagReader
std::shared_ptr<BagReader> BagReader::create(const std::string& path, bool read_only, bool try_to_fix) {
  std::string suffix_check = path;

  std::transform(suffix_check.begin(), suffix_check.end(), suffix_check.begin(),
                 [](unsigned char c) { return std::tolower(c); });

  if (Helpers::has_endwith(suffix_check, ".vdb") || Helpers::has_endwith(suffix_check, ".vdbx")) {
    return std::make_shared<VDBReader>(path, read_only, try_to_fix);
  } else if (Helpers::has_endwith(suffix_check, ".vcap") || Helpers::has_endwith(suffix_check, ".vcapx")) {
    return std::make_shared<VCAPReader>(path, read_only, try_to_fix);
  } else {
    CLOG_E("BagReader: Unknown bag suffix, path=%s", path.c_str());
    return nullptr;
  }
}

BagReader::BagReader(const std::string& path, bool read_only, bool try_to_fix) : impl_(std::make_unique<Impl>()) {
  (void)path;
  (void)read_only;
  (void)try_to_fix;

  const std::string env = Utils::get_env("VLINK_BAG_DRIVE_CLOCK");
  set_drive_clock(env == "1" || env == "true" || env == "TRUE");
  Bytes::init_memory_pool();
}

BagReader::~BagReader() { do_detach_plugin(false); }

void BagReader::bind_bag_interface(const std::shared_ptr<BagPluginInterface>& bag_interface) {
  bind_plugin(bag_interface, {}, nullptr);
}

void BagReader::clear_bag_interface() { bind_bag_interface(nullptr); }

void BagReader::register_status_callback(StatusCallback&& status_callback) { (void)status_callback; }

void BagReader::register_ready_callback(ReadyCallback&& ready_callback) { (void)ready_callback; }

void BagReader::register_finish_callback(FinishCallback&& finish_callback) { (void)finish_callback; }

void BagReader::register_output_callback(OutputCallback&& output_callback) {
  auto next = output_callback ? std::make_shared<OutputCallback>(std::move(output_callback)) : nullptr;

  std::unique_lock state_lock(impl_->playback_state_mtx);
  impl_->output_callback.swap(next);
  impl_->playback_state_gen.fetch_add(1U, std::memory_order_release);
}

bool BagReader::open_cursor(const Config& config) {
  impl_->cursor_opened = false;
  impl_->cursor_eof = false;
  impl_->cursor_fail.store(false, std::memory_order_release);
  impl_->read_fail.store(false, std::memory_order_release);

  if VUNLIKELY (!do_open_cursor(config)) {
    impl_->cursor_fail.store(true, std::memory_order_release);
    return false;
  }

  impl_->cursor_opened = true;
  return true;
}

bool BagReader::open_cursor() { return open_cursor(Config{}); }

bool BagReader::read_next(Frame& out) {
  if VUNLIKELY (impl_->cursor_fail.load(std::memory_order_acquire)) {
    return false;
  }

  if VUNLIKELY (impl_->cursor_eof) {
    return false;
  }

  if (!impl_->cursor_opened && !open_cursor(Config{})) {
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  bool is_error = false;

  if VLIKELY (do_read_next(out, is_error)) {
    return true;
  }

  if (is_error) {
    impl_->cursor_fail.store(true, std::memory_order_release);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  } else {
    impl_->cursor_eof = true;
  }

  return false;
}

BagReader& BagReader::operator>>(Frame& out) {
  read_next(out);

  return *this;
}

bool BagReader::eof() const noexcept { return impl_->cursor_eof; }

bool BagReader::fail() const noexcept {
  return impl_->cursor_fail.load(std::memory_order_acquire) || impl_->read_fail.load(std::memory_order_acquire);
}

BagReader::operator bool() const noexcept {
  return !impl_->cursor_eof && !impl_->cursor_fail.load(std::memory_order_acquire);
}

void BagReader::set_drive_clock(bool enable) noexcept { impl_->drive_clock.store(enable, std::memory_order_relaxed); }

bool BagReader::has_start_timestamp() const noexcept { return impl_->has_start_timestamp; }

std::string BagReader::get_ser_type(const std::string& url) const {
  std::shared_lock state_lock(impl_->playback_state_mtx);

  auto iter = impl_->url_to_ser_map.find(url);

  if VLIKELY (iter != impl_->url_to_ser_map.end()) {
    return iter->second;
  }

  return {};
}

SchemaType BagReader::get_schema_type(const std::string& url) const {
  std::shared_lock state_lock(impl_->playback_state_mtx);

  auto iter = impl_->url_to_schema_type_map.find(url);

  if VLIKELY (iter != impl_->url_to_schema_type_map.end()) {
    return iter->second;
  }

  return SchemaType::kUnknown;
}

bool BagReader::do_open_cursor(const Config& config) {
  (void)config;

  return false;
}

bool BagReader::do_read_next(Frame& out, bool& is_error) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  (void)out;

  is_error = false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

  return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
}

void BagReader::rebuild_url_meta_maps(const std::vector<Info::UrlMeta>& url_metas,
                                      std::unordered_map<std::string, std::string>& ser_map,
                                      std::unordered_map<std::string, SchemaType>& schema_type_map) {
  ser_map.clear();
  schema_type_map.clear();
  ser_map.reserve(url_metas.size());
  schema_type_map.reserve(url_metas.size());

  std::unordered_set<std::string> ser_conflict_urls;
  std::unordered_set<std::string> schema_conflict_urls;

  ser_conflict_urls.reserve(url_metas.size());
  schema_conflict_urls.reserve(url_metas.size());

  for (const auto& meta : url_metas) {
    auto& merged_ser_type = ser_map[meta.url];
    auto& merged_schema_type = schema_type_map[meta.url];

    if (ser_conflict_urls.count(meta.url) == 0U && !meta.ser_type.empty()) {
      if (merged_ser_type.empty() || merged_ser_type == "Bytes") {
        merged_ser_type = meta.ser_type;
      } else if (meta.ser_type != "Bytes" && meta.ser_type != merged_ser_type) {
        CLOG_E("BagReader: URL remap collision on %s, keeping ser_type unknown. ser [%s] vs [%s].", meta.url.c_str(),
               merged_ser_type.c_str(), meta.ser_type.c_str());
        merged_ser_type.clear();
        ser_conflict_urls.emplace(meta.url);
      }
    }

    if (schema_conflict_urls.count(meta.url) == 0U && meta.schema_type != SchemaType::kUnknown) {
      if (merged_schema_type == SchemaType::kUnknown) {
        merged_schema_type = meta.schema_type;
      } else if (merged_schema_type != meta.schema_type) {
        const auto current_label = SchemaData::convert_type(merged_schema_type);
        const auto new_label = SchemaData::convert_type(meta.schema_type);
        CLOG_E("BagReader: URL remap collision on %s, keeping schema_type unknown. schema [%.*s] vs [%.*s].",
               meta.url.c_str(), static_cast<int>(current_label.size()), current_label.data(),
               static_cast<int>(new_label.size()), new_label.data());
        merged_schema_type = SchemaType::kUnknown;
        schema_conflict_urls.emplace(meta.url);
      }
    }
  }
}

void BagReader::process_output(Frame& frame) {
  std::shared_ptr<BagPluginInterface> plugin_interface;
  std::shared_ptr<OutputCallback> output_callback;

  {
    std::shared_lock state_lock(impl_->playback_state_mtx);

    plugin_interface = impl_->plugin_interface;

    const std::string* meta_url = &frame.url;

    if (plugin_interface) {
      meta_url = find_playback_url_locked(frame.url);

      if VUNLIKELY (!meta_url) {
        return;
      }
    } else {
      output_callback = impl_->output_callback;
    }

    if (frame.ser_type.empty() || frame.schema_type == SchemaType::kUnknown) {
      auto meta_iter = impl_->url_meta_lookup.find(*meta_url);

      if VLIKELY (meta_iter != impl_->url_meta_lookup.end()) {
        if (frame.ser_type.empty()) {
          frame.ser_type = meta_iter->second.ser_type;
        }

        if (frame.schema_type == SchemaType::kUnknown) {
          frame.schema_type = meta_iter->second.schema_type;
        }
      }
    }
  }

  if (plugin_interface) {
    plugin_interface->on_read(frame);
  } else if VLIKELY (output_callback) {
    (*output_callback)(frame);
  }
}

void BagReader::fill_frame_meta(Frame& frame) const {
  if VUNLIKELY (!frame.ser_type.empty() && frame.schema_type != SchemaType::kUnknown) {
    return;
  }

  std::shared_lock state_lock(impl_->playback_state_mtx);

  auto iter = impl_->url_meta_lookup.find(frame.url);

  if VLIKELY (iter != impl_->url_meta_lookup.end()) {
    if (frame.ser_type.empty()) {
      frame.ser_type = iter->second.ser_type;
    }

    if (frame.schema_type == SchemaType::kUnknown) {
      frame.schema_type = iter->second.schema_type;
    }
  }
}

void BagReader::reset_plugin() {
  std::shared_ptr<BagPluginInterface> plugin_interface;

  {
    std::shared_lock state_lock(impl_->playback_state_mtx);
    plugin_interface = impl_->plugin_interface;
  }

  if (plugin_interface) {
    plugin_interface->on_reset();
  }
}

void BagReader::flush_plugin() {
  std::shared_ptr<BagPluginInterface> plugin_interface;
  BagPluginInterface::BindingPtr binding;

  {
    std::shared_lock state_lock(impl_->playback_state_mtx);
    plugin_interface = impl_->plugin_interface;
    binding = impl_->binding;
  }

  if (plugin_interface && binding) {
    try {
      plugin_interface->flush_binding(binding);
    } catch (const std::exception& e) {
      set_read_fail(true);
      VLOG_E("BagReader: Failed to flush bag plugin: ", e.what());
    }
  }
}

void BagReader::bind_plugin(std::shared_ptr<BagPluginInterface> bag_interface,
                            const std::vector<Info::UrlMeta>& raw_url_metas, std::vector<Info::UrlMeta>* url_metas) {
  std::shared_ptr<BagPluginInterface::Gate> gate;
  std::unique_lock<std::recursive_mutex> binding_lock;
  std::shared_ptr<BagPluginInterface> old_plugin;
  BagPluginInterface::BindingPtr old_binding;
  BagPluginInterface::BindingPtr next_binding;
  uint64_t generation;

  {
    std::unique_lock state_lock(impl_->playback_state_mtx);

    if (impl_->detaching) {
      return;
    }

    if (!impl_->gate) {
      impl_->gate = std::make_shared<BagPluginInterface::Gate>();
    }

    gate = impl_->gate;
    binding_lock = gate->lock_binding(impl_->binding.get());

    if (bag_interface) {
      next_binding = bag_interface->prepare_binding(gate);
    }

    generation = ++gate->generation;
    old_plugin = impl_->plugin_interface;
    old_binding = impl_->binding;
  }

  if (old_plugin && old_plugin != bag_interface) {
    old_plugin->flush_binding(old_binding);
    old_plugin->retire_callback(old_binding);
  }

  std::vector<Info::UrlMeta> metas;

  {
    std::lock_guard gate_lock(gate->mtx);

    if (gate->closed || generation != gate->generation) {
      return;
    }

    std::unique_lock state_lock(impl_->playback_state_mtx);

    if (impl_->gate != gate) {
      return;
    }

    if (!bag_interface || !url_metas) {
      impl_->playback_rules.remap.clear();
      impl_->playback_rules.excluded.clear();
      impl_->playback_url_rules_enabled.store(false, std::memory_order_release);
    }

    if (!bag_interface) {
      impl_->binding.reset();
      impl_->plugin_interface.reset();

      if (url_metas) {
        *url_metas = raw_url_metas;
        rebuild_url_meta_maps(*url_metas, impl_->url_to_ser_map, impl_->url_to_schema_type_map);
        sync_url_meta_lookup_locked();
      }

      impl_->playback_state_gen.fetch_add(1U, std::memory_order_release);
      return;
    }

    if (url_metas) {
      metas = raw_url_metas;
    }

    impl_->binding = bag_interface->replace_callback(
        [this](const Frame& frame) {
          Frame out;
          std::shared_ptr<OutputCallback> output_callback;

          {
            std::shared_lock state_lock(impl_->playback_state_mtx);
            const auto* url = find_playback_url_locked(frame.url);

            if VUNLIKELY (!url || !impl_->output_callback) {
              return;
            }

            out.url = *url;
            output_callback = impl_->output_callback;
          }

          out.timestamp = frame.timestamp;
          out.ser_type = frame.ser_type;
          out.schema_type = frame.schema_type;
          out.action_type = frame.action_type;
          out.data = Bytes::shallow_copy(frame.data.data(), frame.data.size());

          if (out.ser_type.empty() || out.schema_type == SchemaType::kUnknown) {
            fill_frame_meta(out);
          }

          BagPluginInterface::Gate::Call::enter_output_callback();
          (*output_callback)(out);
        },
        next_binding, BagPluginInterface::Direction::kRead);
    impl_->plugin_interface = bag_interface;
    impl_->playback_state_gen.fetch_add(1U, std::memory_order_release);
  }

  if (old_plugin == bag_interface) {
    old_plugin->retire_callback(old_binding);
  }

  if (url_metas) {
    PlaybackRules rules;
    convert_url_metas(*bag_interface, metas, rules.remap, rules.excluded);

    std::lock_guard gate_lock(gate->mtx);

    if (gate->closed || generation != gate->generation) {
      return;
    }

    std::unique_lock state_lock(impl_->playback_state_mtx);

    if (impl_->gate == gate) {
      *url_metas = std::move(metas);
      rebuild_url_meta_maps(*url_metas, impl_->url_to_ser_map, impl_->url_to_schema_type_map);
      sync_url_meta_lookup_locked();
      set_playback_url_rules(std::move(rules));
    }
  }
}

void BagReader::process_url_metas(std::vector<Info::UrlMeta>& url_metas) {
  std::shared_ptr<BagPluginInterface> plugin_interface;

  {
    std::shared_lock state_lock(impl_->playback_state_mtx);
    plugin_interface = impl_->plugin_interface;
  }

  PlaybackRules rules;

  if (plugin_interface) {
    convert_url_metas(*plugin_interface, url_metas, rules.remap, rules.excluded);
  }

  {
    std::unique_lock state_lock(impl_->playback_state_mtx);

    if (impl_->plugin_interface == plugin_interface) {
      set_playback_url_rules(std::move(rules));
    }
  }
}

void sort_bag_url_metas(std::vector<BagReader::Info::UrlMeta>& metas) {
  if (metas.size() <= 1U) {
    return;
  }

  std::vector<size_t> order(metas.size());
  std::iota(order.begin(), order.end(), static_cast<size_t>(0U));
  std::sort(order.begin(), order.end(), [&metas](size_t lhs, size_t rhs) noexcept { return metas[lhs] < metas[rhs]; });

  std::vector<BagReader::Info::UrlMeta> sorted;
  sorted.reserve(metas.size());

  for (const size_t idx : order) {
    sorted.emplace_back(std::move(metas[idx]));
  }

  metas = std::move(sorted);
}

void BagReader::rebuild_url_meta_lookup(const std::vector<Info::UrlMeta>& url_metas) {
  std::unique_lock state_lock(impl_->playback_state_mtx);

  rebuild_url_meta_maps(url_metas, impl_->url_to_ser_map, impl_->url_to_schema_type_map);
  sync_url_meta_lookup_locked();
  impl_->playback_state_gen.fetch_add(1U, std::memory_order_release);
}

std::unordered_map<std::string, std::string>& BagReader::url_ser_map() { return impl_->url_to_ser_map; }

std::unordered_map<std::string, SchemaType>& BagReader::url_schema_type_map() { return impl_->url_to_schema_type_map; }

bool BagReader::convert_playback_url(const std::string& input_url, std::string& output_url) const {
  if VLIKELY (!has_playback_url_rules()) {
    output_url = input_url;
    return true;
  }

  std::shared_lock state_lock(impl_->playback_state_mtx);

  const auto* url = find_playback_url_locked(input_url);

  if VUNLIKELY (!url) {
    return false;
  }

  output_url = *url;
  return true;
}

bool BagReader::match_playback_url_filter(std::string_view input_url,
                                          const std::unordered_set<std::string>& filter_urls) const {
  if VUNLIKELY (!input_url.data()) {
    return false;
  }

  if (filter_urls.empty() && !has_playback_url_rules()) {
    return true;
  }

  std::string output_url;

  if VUNLIKELY (!convert_playback_url(std::string(input_url), output_url)) {
    return false;
  }

  return filter_urls.empty() || filter_urls.count(output_url) != 0U;
}

bool BagReader::has_playback_url_rules() const noexcept {
  return impl_->playback_url_rules_enabled.load(std::memory_order_acquire);
}

ActionType BagReader::convert_action(std::string_view str) {
  if (str == "Pub") {
    return ActionType::kPublish;
  } else if (str == "Sub") {
    return ActionType::kSubscribe;
  } else if (str == "Set") {
    return ActionType::kSet;
  } else if (str == "Get") {
    return ActionType::kGet;
  } else if (str == "C/Req") {
    return ActionType::kClientRequest;
  } else if (str == "C/Resp") {
    return ActionType::kClientResponse;
  } else if (str == "S/Req") {
    return ActionType::kServerRequest;
  } else if (str == "S/Resp") {
    return ActionType::kServerResponse;
  } else {
    return ActionType::kUnknownAction;
  }
}

void BagReader::detach_plugin() { do_detach_plugin(true); }

void BagReader::set_read_fail(bool failed) noexcept { impl_->read_fail.store(failed, std::memory_order_release); }

bool BagReader::read_failed() const noexcept { return impl_->read_fail.load(std::memory_order_acquire); }

void BagReader::invalidate_start_timestamp(Info& info) noexcept {
  info.start_timestamp = 0;
  impl_->has_start_timestamp = false;
}

bool BagReader::drive_clock_enabled() const noexcept { return impl_->drive_clock.load(std::memory_order_relaxed); }

static uint64_t driven_time_ns(int64_t base_ms, int64_t offset, uint64_t scale) noexcept {
  const auto limit = std::numeric_limits<uint64_t>::max();

  if VUNLIKELY (static_cast<uint64_t>(base_ms) > limit / 1'000'000U) {
    return limit;
  }

  const auto start = static_cast<uint64_t>(base_ms) * 1'000'000U;
  const auto delta = static_cast<uint64_t>(std::max<int64_t>(offset, 0));
  return delta > (limit - start) / scale ? limit : start + delta * scale;
}

void BagReader::sync_driven_clock_start(int64_t base_start_ms, int64_t begin_ms, double rate, bool no_delay) noexcept {
  const auto sim_ns = driven_time_ns(base_start_ms, begin_ms, 1'000'000ULL);
  Clock::use_sim_clock(sim_ns, no_delay ? 0.0 : rate, true);
  impl_->driven_epoch.store(Clock::get_epoch(), std::memory_order_relaxed);
}

void BagReader::sync_driven_clock_frame(int64_t base_start_ms, int64_t frame_elapsed_us) noexcept {
  const auto sim_ns = driven_time_ns(base_start_ms, frame_elapsed_us, 1000ULL);
  (void)Clock::set_sim_time(sim_ns, impl_->driven_epoch.load(std::memory_order_relaxed));
}

void BagReader::sync_driven_clock_status(Status status) noexcept {
  const auto epoch = status == kStopped ? impl_->driven_epoch.exchange(0U, std::memory_order_relaxed)
                                        : impl_->driven_epoch.load(std::memory_order_relaxed);

  if (epoch != 0U) {
    (void)Clock::set_paused(status != kPlaying, epoch);
  }
}

// BagReader::PlaybackTable
void BagReader::PlaybackTable::clear() noexcept {
  flat.clear();
  overflow.clear();
}

void BagReader::PlaybackTable::emplace(int id, PlaybackMeta&& meta) {
  if VLIKELY (id >= 0 && static_cast<size_t>(id) < flat.size()) {
    flat[static_cast<size_t>(id)] = std::move(meta);
    return;
  }

  overflow.insert_or_assign(id, std::move(meta));
}

const BagReader::PlaybackMeta* BagReader::PlaybackTable::find(int id) const noexcept {
  if VLIKELY (id >= 0 && static_cast<size_t>(id) < flat.size()) {
    const auto& entry = flat[static_cast<size_t>(id)];
    return entry.valid ? &entry : nullptr;
  }

  const auto iter = overflow.find(id);
  return iter != overflow.end() && iter->second.valid ? &iter->second : nullptr;
}

uint64_t BagReader::playback_state_generation() const noexcept {
  return impl_->playback_state_gen.load(std::memory_order_acquire);
}

bool BagReader::refresh_playback_callbacks(PlaybackSnapshot& snapshot) const {
  std::shared_lock state_lock(impl_->playback_state_mtx);

  if VUNLIKELY (impl_->playback_state_gen.load(std::memory_order_acquire) != snapshot.generation) {
    return false;
  }

  snapshot.plugin_interface = impl_->plugin_interface;
  snapshot.output_callback = impl_->plugin_interface ? nullptr : impl_->output_callback;
  snapshot.callbacks_loaded = true;

  return true;
}

void BagReader::build_playback_table(const std::vector<PlaybackUrlSpec>& specs,
                                     const std::unordered_set<std::string>& filter_urls, PlaybackTable& table,
                                     PlaybackSnapshot* snapshot) const {
  table.clear();

  const size_t scaled_flat_limit = specs.size() * 4U + 64U;
  const int max_allowed_flat = scaled_flat_limit >= static_cast<size_t>(PlaybackTable::kMaxFlatIndex)
                                   ? PlaybackTable::kMaxFlatIndex - 1
                                   : static_cast<int>(scaled_flat_limit);
  int max_flat_id = -1;

  for (const auto& spec : specs) {
    if (spec.id >= 0 && spec.id <= max_allowed_flat && spec.id > max_flat_id) {
      max_flat_id = spec.id;
    }
  }

  if (max_flat_id >= 0) {
    table.flat.resize(static_cast<size_t>(max_flat_id) + 1U);
  }

  std::shared_ptr<BagPluginInterface> old_plugin;
  std::shared_ptr<OutputCallback> old_callback;

  {
    std::shared_lock state_lock(impl_->playback_state_mtx);

    if (snapshot != nullptr) {
      snapshot->generation = impl_->playback_state_gen.load(std::memory_order_acquire);
      old_plugin = std::exchange(snapshot->plugin_interface, impl_->plugin_interface);
      old_callback =
          std::exchange(snapshot->output_callback, impl_->plugin_interface ? nullptr : impl_->output_callback);
      snapshot->callbacks_loaded = true;
    }

    const bool rules_enabled = impl_->playback_url_rules_enabled.load(std::memory_order_acquire);

    for (const auto& spec : specs) {
      if VUNLIKELY (spec.url == nullptr || spec.url->empty()) {
        continue;
      }

      PlaybackMeta meta;
      meta.raw_url = *spec.url;
      meta.action_type = spec.action_type;
      meta.valid = true;

      const std::string* resolved_url = &meta.raw_url;

      if VUNLIKELY (rules_enabled) {
        resolved_url = find_playback_url_locked(meta.raw_url);
      }

      if VUNLIKELY (resolved_url == nullptr) {
        meta.passes_filter = false;
      } else {
        if VUNLIKELY (resolved_url != &meta.raw_url) {
          meta.playback_url = *resolved_url;
          meta.remapped = true;
        }

        const std::string& effective_url = meta.resolved_url();
        meta.passes_filter = filter_urls.empty() || filter_urls.count(effective_url) != 0U;

        const auto meta_iter = impl_->url_meta_lookup.find(effective_url);

        if VLIKELY (meta_iter != impl_->url_meta_lookup.end()) {
          meta.ser_type = meta_iter->second.ser_type;
          meta.schema_type = meta_iter->second.schema_type;
        }
      }

      table.emplace(spec.id, std::move(meta));
    }
  }
}

void BagReader::do_detach_plugin(bool flush) {
  std::shared_ptr<BagPluginInterface> plugin;
  BagPluginInterface::BindingPtr old_binding;
  std::shared_ptr<BagPluginInterface::Gate> old_gate;

  {
    std::unique_lock state_lock(impl_->playback_state_mtx);
    impl_->detaching = true;
    plugin = std::move(impl_->plugin_interface);
    old_binding = std::move(impl_->binding);
    old_gate = std::move(impl_->gate);
    impl_->playback_state_gen.fetch_add(1U, std::memory_order_release);
  }

  if (plugin) {
    if (flush) {
      plugin->flush_before_destroy(old_binding);
    }

    plugin->retire_callback(old_binding);
  }

  if (old_gate) {
    old_gate->close();
  }

  if (flush) {
    std::unique_lock state_lock(impl_->playback_state_mtx);
    impl_->detaching = false;
  }
}

void BagReader::set_playback_url_rules(PlaybackRules&& rules) {
  const bool enabled = !rules.remap.empty() || !rules.excluded.empty();
  impl_->playback_rules = std::move(rules);
  impl_->playback_url_rules_enabled.store(enabled, std::memory_order_release);
  impl_->playback_state_gen.fetch_add(1U, std::memory_order_release);
}

void BagReader::sync_url_meta_lookup_locked() {
  impl_->url_meta_lookup.clear();
  impl_->url_meta_lookup.reserve(impl_->url_to_ser_map.size());

  for (const auto& [url, ser] : impl_->url_to_ser_map) {
    auto schema_iter = impl_->url_to_schema_type_map.find(url);
    const SchemaType schema_type =
        schema_iter == impl_->url_to_schema_type_map.end() ? SchemaType::kUnknown : schema_iter->second;
    impl_->url_meta_lookup.try_emplace(url, BagUrlMetaEntry{ser, schema_type});
  }
}

const std::string* BagReader::find_playback_url_locked(const std::string& url) const {
  if VUNLIKELY (impl_->playback_rules.excluded.count(url) != 0U) {
    return nullptr;
  }

  auto iter = impl_->playback_rules.remap.find(url);
  return iter == impl_->playback_rules.remap.end() ? &url : &iter->second;
}

}  // namespace vlink
