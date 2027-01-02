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

#include "./extension/bag_writer.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "./base/clock.h"
#include "./base/helpers.h"
#include "./base/logger.h"
#include "./base/utils.h"
#include "./extension/bag_plugin_interface.h"
#include "./extension/schema_plugin_manager.h"
#include "./extension/vcap_writer.h"
#include "./extension/vdb_writer.h"

namespace vlink {

// GlobalWriter
struct GlobalWriter final {
  explicit GlobalWriter(const std::string& bag_path) {
    VLOG_I("BagWriter: Global recorder is enabled.");
    CLOG_I("BagWriter: Record path: %s.", bag_path.c_str());

    instance = BagWriter::create(bag_path);

    if VLIKELY (instance) {
      instance->async_run();
    } else {
      CLOG_E("BagWriter: Global recorder is disabled because VLINK_BAG_PATH has an unsupported suffix.");
    }
  }

  ~GlobalWriter() {
    if (instance) {
      instance.reset();
    }
  }

  std::shared_ptr<BagWriter> instance;

  VLINK_DISALLOW_COPY_AND_ASSIGN(GlobalWriter)
};

// BagWriter::Impl
struct BagWriter::Impl final {
  std::unordered_map<int, std::string> index_to_url_map;
  std::unordered_map<int, std::string> index_to_ser_map;
  std::unordered_map<std::string, int> url_to_index_map;
  std::unordered_map<std::string, int> ser_to_index_map;
  int current_url_index{0};
  int current_ser_index{0};
  mutable std::shared_mutex shared_mtx;

  MoveFunction<int64_t(Frame&&, int64_t)> record_owned;
  std::atomic_bool has_plugin{false};
  std::shared_ptr<BagPluginInterface> plugin_interface;
  BagPluginInterface::BindingPtr binding;
  std::shared_ptr<BagPluginInterface::Gate> gate;
  bool detaching{false};
  std::unordered_map<std::string, std::string> recorded_url_remap;
  std::unordered_map<std::string, std::vector<std::string>> recorded_urls_by_origin;
  std::unordered_map<std::string, std::string> recorded_url_origin;
  mutable std::shared_mutex record_state_mtx;

  std::mutex sample_mtx;
  std::unordered_map<std::string, double> url_loss_map;
  std::unordered_map<std::string, double> total_url_loss_map;

  std::mutex active_write_mtx;
  std::atomic<uint64_t> active_thread_id{0};
  std::string active_origin_url;
  int64_t active_record_result{0};

  std::atomic_bool stream_fail{false};
};

// BagWriter
std::shared_ptr<BagWriter> BagWriter::create(const std::string& path, const Config& config) {
  std::string suffix_check = path;

  std::transform(suffix_check.begin(), suffix_check.end(), suffix_check.begin(),
                 [](unsigned char c) { return std::tolower(c); });

  if (Helpers::has_endwith(suffix_check, ".vdb") || Helpers::has_endwith(suffix_check, ".vdbx")) {
    return std::make_shared<VDBWriter>(path, config);
  } else if (Helpers::has_endwith(suffix_check, ".vcap") || Helpers::has_endwith(suffix_check, ".vcapx")) {
    return std::make_shared<VCAPWriter>(path, config);
  } else {
    CLOG_E("BagWriter: Unknown bag suffix, path=%s", path.c_str());
    return nullptr;
  }
}

std::shared_ptr<BagWriter> BagWriter::filter_get(const std::string& path) {
  static std::mutex mtx;
  static std::unordered_map<std::string, std::weak_ptr<BagWriter>> writer_map;
  std::string suffix_check = path;

  std::transform(suffix_check.begin(), suffix_check.end(), suffix_check.begin(),
                 [](unsigned char c) { return std::tolower(c); });

  const bool is_database = Helpers::has_endwith(suffix_check, ".vdb") || Helpers::has_endwith(suffix_check, ".vdbx");
  const bool is_mcap = Helpers::has_endwith(suffix_check, ".vcap") || Helpers::has_endwith(suffix_check, ".vcapx");

  if VUNLIKELY (!is_database && !is_mcap) {
    CLOG_E("BagWriter: Unknown bag suffix, path=%s", path.c_str());
    return nullptr;
  }

  Clock::ensure_initialized();

  std::shared_ptr<BagWriter> target;
  std::unique_lock lock(mtx);

  auto iter = writer_map.find(path);

  if (iter != writer_map.end()) {
    auto existing = iter->second.lock();

    if (existing) {
      return existing;
    }

    writer_map.erase(iter);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  auto deleter = [path = path](BagWriter* ptr) {
    {
      std::lock_guard lock(mtx);
      auto iter = writer_map.find(path);

      if (iter != writer_map.end() && iter->second.expired()) {
        writer_map.erase(iter);
      }
    }

    delete ptr;
  };

  std::unique_ptr<BagWriter, decltype(deleter)> writer(nullptr, std::move(deleter));

  if (is_mcap) {
    writer.reset(new VCAPWriter(path));
  } else {
    writer.reset(new VDBWriter(path));
  }

  try {
    target = std::move(writer);
  } catch (...) {
    lock.unlock();
    throw;
  }

  target->async_run();
  writer_map.emplace(path, target);
  return target;
}

BagWriter* BagWriter::global_get() {
  static const std::string kBagPath = Utils::get_env("VLINK_BAG_PATH");

  if (kBagPath.empty()) {
    return nullptr;
  }

  Clock::ensure_initialized();
  static GlobalWriter global_writer(kBagPath);
  return global_writer.instance.get();
}

BagWriter::BagWriter(const std::string& path, const Config& config) : impl_(std::make_unique<Impl>()) {
  (void)path;

  if (!config.sync_mode) {
    impl_->index_to_url_map.reserve(128);
    impl_->index_to_ser_map.reserve(128);
    impl_->url_to_index_map.reserve(128);
    impl_->ser_to_index_map.reserve(128);
  }

  Bytes::init_memory_pool();
}

BagWriter::~BagWriter() {
#ifdef _WIN32
  if (Utils::is_terminating()) {
    (void)impl_.release();
    return;
  }
#endif

  do_detach_plugin(false);
}

void BagWriter::bind_bag_interface(const std::shared_ptr<BagPluginInterface>& bag_interface) {
  auto next_plugin = bag_interface;
  std::shared_ptr<BagPluginInterface::Gate> gate;
  std::unique_lock<std::recursive_mutex> binding_lock;
  std::shared_ptr<BagPluginInterface> old_plugin;
  BagPluginInterface::BindingPtr old_binding;
  BagPluginInterface::BindingPtr next_binding;
  uint64_t generation;

  {
    std::unique_lock state_lock(impl_->record_state_mtx);

    if (impl_->detaching) {
      return;
    }

    if (!impl_->gate) {
      impl_->gate = std::make_shared<BagPluginInterface::Gate>();
    }

    gate = impl_->gate;
    binding_lock = gate->lock_binding(impl_->binding.get());

    if (next_plugin) {
      next_binding = next_plugin->prepare_binding(gate);
    }

    generation = ++gate->generation;
    old_plugin = impl_->plugin_interface;
    old_binding = impl_->binding;
  }

  const bool rebind = old_plugin == next_plugin;

  if (old_plugin && !rebind) {
    try {
      old_plugin->flush_binding(old_binding);
    } catch (...) {
      old_plugin->retire_callback(old_binding);
      std::lock_guard gate_lock(gate->mtx);

      if (!gate->closed && generation == gate->generation) {
        std::unique_lock state_lock(impl_->record_state_mtx);

        if (impl_->gate == gate) {
          impl_->plugin_interface.reset();
          impl_->binding.reset();
          impl_->has_plugin.store(false, std::memory_order_release);
        }
      }

      throw;
    }

    old_plugin->retire_callback(old_binding);
  }

  {
    std::lock_guard gate_lock(gate->mtx);

    if (gate->closed || generation != gate->generation) {
      return;
    }

    std::unique_lock state_lock(impl_->record_state_mtx);

    if (impl_->gate != gate) {
      return;
    }

    if (!next_plugin) {
      impl_->binding.reset();
      impl_->plugin_interface.reset();
      impl_->has_plugin.store(false, std::memory_order_release);
      return;
    }

    impl_->binding = next_plugin->replace_callback(
        [this](const Frame& frame) {
          const bool active = impl_->active_thread_id.load(std::memory_order_acquire) == Utils::get_native_thread_id();

          if VUNLIKELY (frame.url.empty()) {
            if (active) {
              impl_->active_record_result = -1;
            } else {
              set_fail();
            }

            return;
          }

          if (active && impl_->active_origin_url != frame.url) {
            learn_recorded_url(impl_->active_origin_url, frame.url);
          }

          const int64_t record_result = record(frame, frame.timestamp);

          if VUNLIKELY (active && record_result < 0) {
            impl_->active_record_result = record_result;
          } else if VUNLIKELY (record_result < 0) {
            set_fail();
          }
        },
        next_binding, BagPluginInterface::Direction::kWrite);
    impl_->plugin_interface = std::move(next_plugin);
    impl_->has_plugin.store(true, std::memory_order_release);
  }

  if (rebind) {
    old_plugin->retire_callback(old_binding);
  }
}

void BagWriter::clear_bag_interface() { bind_bag_interface(nullptr); }

int64_t BagWriter::push(const Frame& frame) { return push_impl(frame); }

int64_t BagWriter::push(Frame&& frame) { return push_impl(std::move(frame)); }

BagWriter& BagWriter::operator<<(const Frame& frame) {
  if VUNLIKELY (push(frame) < 0) {
    set_fail();
  }

  return *this;
}

BagWriter& BagWriter::operator<<(Frame&& frame) {
  if VUNLIKELY (push(std::move(frame)) < 0) {
    set_fail();
  }

  return *this;
}

BagWriter& BagWriter::operator<<(const SchemaData& schema_data) {
  if VUNLIKELY (!push_schema(schema_data)) {
    set_fail();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  return *this;
}

bool BagWriter::fail() const noexcept { return impl_->stream_fail.load(std::memory_order_acquire); }

BagWriter::operator bool() const noexcept { return !impl_->stream_fail.load(std::memory_order_acquire); }

void BagWriter::clear() noexcept { impl_->stream_fail.store(false, std::memory_order_release); }

void BagWriter::set_url_loss(const std::string& url, double loss) {
  if (loss > 1) {
    loss = -1;
  }

  std::lock_guard lock(impl_->sample_mtx);

  impl_->url_loss_map[url] = loss;
  impl_->total_url_loss_map[url] = loss;
}

void BagWriter::close() {}

std::string BagWriter::get_format_date(SystemClock* current, bool file_format) {
  SystemClock time_point;

  if (current) {
    time_point = *current;
  } else {
    time_point = std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
  }

  const int64_t total_ms = time_point.time_since_epoch().count();
  int64_t seconds = total_ms / 1000;
  int64_t milliseconds = total_ms % 1000;

  if (milliseconds < 0) {
    milliseconds += 1000;
    --seconds;
  }

  auto now_time_t = static_cast<std::time_t>(seconds);

  std::tm now_tm{};

#ifdef _WIN32
  if VUNLIKELY (localtime_s(&now_tm, &now_time_t) != 0) {
    now_time_t = 0;
    milliseconds = 0;
    localtime_s(&now_tm, &now_time_t);
  }
#else
  if VUNLIKELY (localtime_r(&now_time_t, &now_tm) == nullptr) {
    now_time_t = 0;
    milliseconds = 0;
    localtime_r(&now_time_t, &now_tm);
  }
#endif

  char buffer[32];
  char full_buffer[64];

  if (file_format) {
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d_%H-%M-%S", &now_tm);
    std::snprintf(full_buffer, sizeof(full_buffer), "%s-%03lld", buffer,
                  static_cast<long long>(milliseconds));  // NOLINT(runtime/int, google-runtime-int)
  } else {
    std::strftime(buffer, sizeof(buffer), "%Y/%m/%d %H:%M:%S", &now_tm);
    std::snprintf(full_buffer, sizeof(full_buffer), "%s:%03lld", buffer,
                  static_cast<long long>(milliseconds));  // NOLINT(runtime/int, google-runtime-int)
  }

  return full_buffer;
}

std::string BagWriter::convert_recorded_url(const std::string& url) const {
  std::shared_lock state_lock(impl_->record_state_mtx);

  auto iter = impl_->recorded_url_remap.find(url);

  return iter == impl_->recorded_url_remap.end() ? url : iter->second;
}

std::vector<std::string> BagWriter::recorded_urls_for_origin(const std::string& url) const {
  std::shared_lock state_lock(impl_->record_state_mtx);
  std::vector<std::string> urls;
  urls.emplace_back(url);

  auto iter = impl_->recorded_urls_by_origin.find(url);

  if (iter != impl_->recorded_urls_by_origin.end()) {
    for (const auto& recorded_url : iter->second) {
      if (recorded_url != url) {
        urls.emplace_back(recorded_url);
      }
    }
  }

  return urls;
}

std::string BagWriter::recover_recorded_url(const std::string& url) const {
  std::shared_lock state_lock(impl_->record_state_mtx);

  auto iter = impl_->recorded_url_origin.find(url);

  return iter == impl_->recorded_url_origin.end() ? url : iter->second;
}

void BagWriter::get_url_meta(const std::string& url, const std::string& ser, int& url_index, int& ser_index) const {
  const auto meta = intern_url_meta(url, ser);
  url_index = meta.url.second;
  ser_index = meta.ser.second;
}

void BagWriter::get_url_meta(int url_index, int ser_index, std::string& url, std::string& ser) const {
  std::shared_lock read_lock(impl_->shared_mtx);

  auto url_iter = impl_->index_to_url_map.find(url_index);

  if VLIKELY (url_iter != impl_->index_to_url_map.end()) {
    url = url_iter->second;
  }

  auto ser_iter = impl_->index_to_ser_map.find(ser_index);

  if VLIKELY (ser_iter != impl_->index_to_ser_map.end()) {
    ser = ser_iter->second;
  }
}

std::mutex& BagWriter::sample_mutex() { return impl_->sample_mtx; }

std::unordered_map<std::string, double>& BagWriter::url_loss_map_ref() { return impl_->url_loss_map; }

std::unordered_map<std::string, double>& BagWriter::total_url_loss_map_ref() { return impl_->total_url_loss_map; }

int64_t BagWriter::resolve_start_timestamp(int64_t timestamp) {
  if (timestamp == Config::kEpochStart) {
    return 0;
  }

  return timestamp > 0 ? timestamp : static_cast<int64_t>(Clock::system_now_ns() / 1'000'000ULL);
}

const std::string& BagWriter::get_default_tag_name() {
  static std::string tag_name_env_str = Utils::get_env("VLINK_BAG_TAG", "Empty");
  return tag_name_env_str;
}

const std::string& BagWriter::get_default_app_name() {
  static std::string app_name = Utils::get_app_name();
  return app_name;
}

SchemaPluginInterface* BagWriter::get_schema_interface() { return SchemaPluginManager::get().get_interface().get(); }

int32_t BagWriter::get_default_timezone_diff() { return Utils::get_timezone_diff(); }

std::string_view BagWriter::convert_action(ActionType type) {
  switch (type) {
    case ActionType::kClientRequest:
      return "C/Req";
    case ActionType::kClientResponse:
      return "C/Resp";
    case ActionType::kServerRequest:
      return "S/Req";
    case ActionType::kServerResponse:
      return "S/Resp";
    case ActionType::kPublish:
      return "Pub";
    case ActionType::kSubscribe:
      return "Sub";
    case ActionType::kSet:
      return "Set";
    case ActionType::kGet:
      return "Get";
    default:
      return "Unknown";
  }
}

void BagWriter::flush_plugin() {
  std::shared_ptr<BagPluginInterface> plugin_interface;
  BagPluginInterface::BindingPtr binding;

  {
    std::shared_lock state_lock(impl_->record_state_mtx);
    plugin_interface = impl_->plugin_interface;
    binding = impl_->binding;
  }

  if (plugin_interface && binding) {
    plugin_interface->flush_binding(binding);
  }
}

void BagWriter::detach_plugin() { do_detach_plugin(true); }

bool BagWriter::post_persistent_task(Callback&& callback) {
  return post_untracked_task(std::move(callback), TaskOverflowPolicy::kReject, TaskDropPolicy::kProtected);
}

void BagWriter::set_fail() noexcept { impl_->stream_fail.store(true, std::memory_order_release); }

void BagWriter::do_detach_plugin(bool flush) {
  std::shared_ptr<BagPluginInterface> plugin;
  BagPluginInterface::BindingPtr old_binding;
  std::shared_ptr<BagPluginInterface::Gate> old_gate;

  {
    std::unique_lock state_lock(impl_->record_state_mtx);
    impl_->detaching = true;
    impl_->has_plugin.store(false, std::memory_order_release);
    plugin = std::move(impl_->plugin_interface);
    old_binding = std::move(impl_->binding);
    old_gate = std::move(impl_->gate);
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
    std::unique_lock state_lock(impl_->record_state_mtx);
    impl_->detaching = false;
  }
}

void BagWriter::clear_schema_misses(std::unordered_map<std::string, SchemaData>& schemas) {
  for (auto iter = schemas.begin(); iter != schemas.end();) {
    const auto& schema = iter->second;

    if (schema.data.empty() && schema.encoding.empty() &&
        (schema.schema_type == SchemaType::kProtobuf || schema.schema_type == SchemaType::kFlatbuffers)) {
      iter = schemas.erase(iter);
    } else {
      ++iter;
    }
  }
}

BagWriter::UrlMeta BagWriter::intern_url_meta(const std::string& url, const std::string& ser) const {
  {
    std::shared_lock read_lock(impl_->shared_mtx);

    auto url_iter = impl_->url_to_index_map.find(url);
    auto ser_iter = impl_->ser_to_index_map.find(ser);

    if VLIKELY (url_iter != impl_->url_to_index_map.end() && ser_iter != impl_->ser_to_index_map.end()) {
      return {*url_iter, *ser_iter};
    }
  }

  std::unique_lock write_lock(impl_->shared_mtx);

  auto& url_entry = *impl_->url_to_index_map.try_emplace(url, -1).first;

  if (url_entry.second < 0) {
    url_entry.second = ++impl_->current_url_index;
    impl_->index_to_url_map[url_entry.second] = url;
  }

  auto& ser_entry = *impl_->ser_to_index_map.try_emplace(ser, -1).first;

  if (ser_entry.second < 0) {
    ser_entry.second = ++impl_->current_ser_index;
    impl_->index_to_ser_map[ser_entry.second] = ser;
  }

  return {url_entry, ser_entry};
}

// BagWriter::BagWriteData
BagWriter::BagWriteData::BagWriteData() = default;

BagWriter::BagWriteData::BagWriteData(BagWriteData&& other) noexcept
    : data(std::move(other.data)), counter_(std::exchange(other.counter_, nullptr)), size_(other.size_) {}

BagWriter::BagWriteData::~BagWriteData() {
  if (counter_) {
    data.clear();
    counter_->fetch_sub(size_, std::memory_order_relaxed);
  }
}

template <typename BytesT>
bool BagWriter::BagWriteData::assign(std::atomic<int64_t>& memory_size, int64_t limit, BytesT&& source) {
  const auto payload_size = source.size();
  const auto storage_size =
      std::is_rvalue_reference_v<BytesT&&> ? source.capacity() + source.offset() : source.real_size();
  auto used = memory_size.load(std::memory_order_relaxed);

  while (used <= limit) {
    const auto available = static_cast<uint64_t>(limit - used);

    if VUNLIKELY (payload_size > available) {
      break;
    }

    const bool compact = storage_size > available;
    size_ = static_cast<int64_t>(compact ? payload_size : storage_size);

    if (memory_size.compare_exchange_weak(used, used + size_, std::memory_order_relaxed)) {
      counter_ = &memory_size;

      if (compact) {
        data = Bytes::deep_copy(source.data(), payload_size);
      } else {
        data = std::forward<BytesT>(source);
      }

      return data.size() == payload_size;
    }
  }

  return false;
}

template bool BagWriter::BagWriteData::assign(std::atomic<int64_t>&, int64_t, const Bytes&);
template bool BagWriter::BagWriteData::assign(std::atomic<int64_t>&, int64_t, Bytes&&);

BagWriter::BagWriter(const std::string& path, const Config& config,
                     MoveFunction<int64_t(Frame&&, int64_t)>&& record_owned)
    : BagWriter(path, config) {
  impl_->record_owned = std::move(record_owned);
}

template <typename FrameT>
int64_t BagWriter::push_impl(FrameT&& frame) {
  if VUNLIKELY (frame.url.empty()) {
    return -1;
  }

  const int64_t target_timestamp = frame.timestamp < 0 ? get_record_timestamp() : frame.timestamp;

  std::shared_ptr<BagPluginInterface> plugin_interface;

  if VUNLIKELY (impl_->has_plugin.load(std::memory_order_acquire)) {
    std::shared_lock state_lock(impl_->record_state_mtx);
    plugin_interface = impl_->plugin_interface;
  }

  if VLIKELY (!plugin_interface) {
    if constexpr (std::is_rvalue_reference_v<FrameT&&>) {
      if (frame.data.is_owner() && impl_->record_owned) {
        return impl_->record_owned(std::forward<FrameT>(frame), target_timestamp);
      }
    }

    return record(frame, target_timestamp);
  }

  Frame stamped;
  const Frame* effective = &frame;

  if (frame.timestamp != target_timestamp) {
    stamped.timestamp = target_timestamp;
    stamped.url = frame.url;
    stamped.ser_type = frame.ser_type;
    stamped.schema_type = frame.schema_type;
    stamped.action_type = frame.action_type;
    stamped.data = Bytes::shallow_copy(frame.data.data(), frame.data.size());
    effective = &stamped;
  }

  std::lock_guard active_lock(impl_->active_write_mtx);

  struct ActiveWriteGuard final {
    Impl& impl;

    ~ActiveWriteGuard() {
      impl.active_thread_id.store(0, std::memory_order_release);
      impl.active_origin_url.clear();
      impl.active_record_result = 0;
    }
  };

  ActiveWriteGuard guard{*impl_};
  impl_->active_origin_url = effective->url;
  impl_->active_record_result = target_timestamp;
  impl_->active_thread_id.store(Utils::get_native_thread_id(), std::memory_order_release);
  plugin_interface->on_write(*effective);

  return impl_->active_record_result < 0 ? impl_->active_record_result : target_timestamp;
}

void BagWriter::learn_recorded_url(const std::string& origin_url, const std::string& recorded_url) {
  {
    std::shared_lock state_lock(impl_->record_state_mtx);

    auto iter = impl_->recorded_url_remap.find(origin_url);

    if (iter != impl_->recorded_url_remap.end() && iter->second == recorded_url) {
      return;
    }
  }

  std::unique_lock state_lock(impl_->record_state_mtx);

  impl_->recorded_url_remap.try_emplace(origin_url, recorded_url);
  auto& recorded_urls = impl_->recorded_urls_by_origin[origin_url];

  if (std::find(recorded_urls.begin(), recorded_urls.end(), recorded_url) == recorded_urls.end()) {
    recorded_urls.emplace_back(recorded_url);
  }

  impl_->recorded_url_origin[recorded_url] = origin_url;
}

}  // namespace vlink
