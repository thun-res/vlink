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

#include "./extension/vcap_reader.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "./base/condition_variable.h"
#include "./base/helpers.h"
#include "./base/logger.h"
#include "./extension/bag_plugin_interface.h"
#include "./private/bag_timer.h"
#include "./private/unordered_dense.h"
#include "./version.h"

// json
#include <nlohmann/json.hpp>

// mcap
#include <mcap/crc32.hpp>

#include "./private/mcap_import.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace vlink {

void sort_bag_url_metas(std::vector<BagReader::Info::UrlMeta>& metas);

[[maybe_unused]] static constexpr size_t kMaxTaskSize = 50000U;

// MmapReadable
class MmapReadable final : public mcap::IReadable {
 public:
  MmapReadable() = default;

  ~MmapReadable() override { close(); }

  MmapReadable(const MmapReadable&) = delete;
  MmapReadable& operator=(const MmapReadable&) = delete;

  static std::unique_ptr<MmapReadable> open(const std::string& path) {
    if constexpr (sizeof(void*) < 8U) {
      (void)path;
      return nullptr;
    } else {
      auto readable = std::make_unique<MmapReadable>();

#ifdef _WIN32
      const std::wstring wide_path = Helpers::string_to_wstring(path);
      HANDLE file_handle = ::CreateFileW(wide_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);

      if (file_handle == INVALID_HANDLE_VALUE) {
        return nullptr;
      }

      LARGE_INTEGER file_size{};

      if (!::GetFileSizeEx(file_handle, &file_size) || file_size.QuadPart <= 0) {
        ::CloseHandle(file_handle);
        return nullptr;
      }

      HANDLE mapping_handle = ::CreateFileMappingW(file_handle, nullptr, PAGE_READONLY, 0, 0, nullptr);

      if (mapping_handle == nullptr) {
        ::CloseHandle(file_handle);
        return nullptr;
      }

      void* view = ::MapViewOfFile(mapping_handle, FILE_MAP_READ, 0, 0, 0);

      if (view == nullptr) {
        ::CloseHandle(mapping_handle);
        ::CloseHandle(file_handle);
        return nullptr;
      }

      readable->file_handle_ = file_handle;
      readable->mapping_handle_ = mapping_handle;
      readable->data_ = static_cast<const std::byte*>(view);
      readable->size_ = static_cast<uint64_t>(file_size.QuadPart);
#else
#ifdef O_CLOEXEC
      const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
#else
      const int fd = ::open(path.c_str(), O_RDONLY);
#endif

      if (fd < 0) {
        return nullptr;
      }

      struct stat st{};

      if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        ::close(fd);
        return nullptr;
      }

      const auto map_size = static_cast<size_t>(st.st_size);
      void* addr = ::mmap(nullptr, map_size, PROT_READ, MAP_PRIVATE, fd, 0);
      ::close(fd);

      if (addr == MAP_FAILED) {
        return nullptr;
      }

#ifdef MADV_SEQUENTIAL
      (void)::madvise(addr, map_size, MADV_SEQUENTIAL);
#endif

      readable->data_ = static_cast<const std::byte*>(addr);
      readable->size_ = static_cast<uint64_t>(map_size);
#endif

      return readable;
    }
  }

  uint64_t size() const override { return size_; }

  uint64_t read(std::byte** output, uint64_t offset, uint64_t size) override {
    if VUNLIKELY (!output || !data_ || offset >= size_) {
      return 0U;
    }

    const uint64_t available = size_ - offset;
    const uint64_t to_read = std::min(size, available);
    *output = const_cast<std::byte*>(data_ + offset);

    return to_read;
  }

 private:
  void close() noexcept {
#ifdef _WIN32
    if (data_ != nullptr) {
      ::UnmapViewOfFile(data_);
      data_ = nullptr;
    }

    if (mapping_handle_ != nullptr) {
      ::CloseHandle(mapping_handle_);
      mapping_handle_ = nullptr;
    }

    if (file_handle_ != INVALID_HANDLE_VALUE) {
      ::CloseHandle(file_handle_);
      file_handle_ = INVALID_HANDLE_VALUE;
    }
#else
    if (data_ != nullptr && size_ > 0U) {
      ::munmap(const_cast<std::byte*>(data_), static_cast<size_t>(size_));
      data_ = nullptr;
    }
#endif
    size_ = 0U;
  }

#ifdef _WIN32
  HANDLE file_handle_{INVALID_HANDLE_VALUE};
  HANDLE mapping_handle_{nullptr};
#endif
  const std::byte* data_{nullptr};
  uint64_t size_{0U};
};

static mcap::Timestamp get_read_start_time(int64_t start_timestamp_ms, int64_t begin_time_ms) {
  static constexpr int64_t kMaxStartMs = mcap::MaxTime / 1'000'000U;

  if (begin_time_ms <= 0) {
    return 0;
  }

  return begin_time_ms > kMaxStartMs - start_timestamp_ms ? mcap::MaxTime
                                                          : (start_timestamp_ms + begin_time_ms) * 1'000'000ULL;
}

static mcap::Timestamp get_read_end_time(int64_t start_timestamp_ms, int64_t end_time_ms) {
  static constexpr int64_t kMaxEndMs = (mcap::MaxTime - 1000U) / 1'000'000U;

  if (end_time_ms <= 0 || end_time_ms > kMaxEndMs - start_timestamp_ms) {
    return mcap::MaxTime;
  }

  return (start_timestamp_ms + end_time_ms) * 1'000'000ULL + 1000U;
}

// VCAPWrapperFile
struct VCAPWrapperFile final {
  std::string path;
#ifdef _WIN32
  std::unique_ptr<std::ifstream> input;
#endif
  std::unique_ptr<mcap::IReadable> mmap_input;
  std::unique_ptr<mcap::McapReader> reader;
  std::unique_ptr<mcap::LinearMessageView> msg_view;
  std::optional<mcap::LinearMessageView::Iterator> msg_view_begin;
  std::optional<mcap::LinearMessageView::Iterator> msg_view_end;
  int index{0};
  int64_t begin{0};
  int64_t end{0};
  struct ChannelSpec final {
    int id{0};
    std::string url;
    ActionType action_type{ActionType::kUnknownAction};
  };

  DenseMap<int, ActionType> channel_action_map;
  std::vector<ChannelSpec> channel_specs;
  bool has_idx_elapsed{false};
  bool has_idx_url{false};
  bool has_schema{false};
  bool has_completed{false};
  bool is_channel_broken{false};

  VCAPWrapperFile();
};

VCAPWrapperFile::VCAPWrapperFile() { channel_action_map.reserve(128); }

// VCAPReader::Impl
struct VCAPReader::Impl final {  // NOLINT(clang-analyzer-optin.performance.Padding)
  std::atomic<BagReader::Status> status{VCAPReader::kStopped};
  std::atomic_bool stop_flag{false};
  std::atomic_bool pause_flag{false};
  std::atomic_bool pause_next_flag{false};
  std::atomic_bool jump_flag{false};
  int64_t pause_elapsed{0};
  int64_t resume_us{0};
  double paused_offset_us{0.0};
  std::atomic<int64_t> real_elapsed{0};
  std::atomic<int64_t> begin_time{0};
  std::atomic<double> rate{1.0};
  int64_t pending_time{-1};
  std::atomic_bool no_delay_mode{false};
  bool drive_requested{false};
  bool drive_clock{false};
  std::atomic<int> split_index{0};

  bool read_only{false};
  bool try_to_fix{false};

  std::string path;
  BagReader::Info info;
  std::vector<BagReader::Info::UrlMeta> raw_url_metas;
  std::mutex mtx;
  ConditionVariableAny cv;

  BagReader::Config config;
  uint64_t play_id{0};
  uint64_t session_start_id{0};
  bool session_active{false};
  bool stop_pending{false};
  std::shared_mutex time_mtx;

  BagTimer elapsed_timer;
  BagTimer real_timer;

#ifdef __cpp_lib_atomic_shared_ptr
  std::atomic<std::shared_ptr<BagReader::StatusCallback>> status_callback;
  std::atomic<std::shared_ptr<BagReader::ReadyCallback>> ready_callback;
  std::atomic<std::shared_ptr<BagReader::FinishCallback>> finish_callback;
#else
  std::shared_ptr<BagReader::StatusCallback> status_callback;
  std::shared_ptr<BagReader::ReadyCallback> ready_callback;
  std::shared_ptr<BagReader::FinishCallback> finish_callback;
#endif

  int64_t total_start_timestamp_ms{-1};
  bool total_has_completed{false};

  // mcap
  std::vector<VCAPWrapperFile> file_list;

  std::unique_ptr<mcap::LinearMessageView> cursor_msg_view;
  std::optional<mcap::LinearMessageView::Iterator> cursor_iter;
  std::optional<mcap::LinearMessageView::Iterator> cursor_iter_end;
  int cursor_file_index{0};
  int64_t cursor_begin_us{0};
  int64_t cursor_end_us{0};
  bool cursor_need_advance{false};
  bool cursor_read_error{false};
  BagReader::Config cursor_config;
  uint64_t cursor_table_gen{0U};
  BagReader::PlaybackTable cursor_table;

  static std::vector<BagReader::PlaybackUrlSpec> collect_url_specs(const VCAPWrapperFile& wrapper_file) {
    std::vector<BagReader::PlaybackUrlSpec> specs;
    specs.reserve(wrapper_file.channel_specs.size());

    for (const auto& entry : wrapper_file.channel_specs) {
      specs.emplace_back(BagReader::PlaybackUrlSpec{entry.id, &entry.url, entry.action_type});
    }

    return specs;
  }
};

// VCAPReader
VCAPReader::VCAPReader(const std::string& path, bool read_only, bool try_to_fix)
    : BagReader(path, read_only, try_to_fix), impl_{std::make_unique<Impl>()} {
  set_name("VCAPReader");
  register_quit_condition(impl_->mtx, impl_->cv);

  impl_->read_only = read_only;
  impl_->try_to_fix = try_to_fix;

  if VUNLIKELY (!open(path)) {
    close();
    impl_->info = {};
    invalidate_start_timestamp(impl_->info);
    impl_->total_has_completed = false;
    impl_->total_start_timestamp_ms = 0;
    return;
  }

  sort_bag_url_metas(impl_->info.url_metas);
  impl_->raw_url_metas = impl_->info.url_metas;
  rebuild_url_meta_lookup(impl_->info.url_metas);
}

VCAPReader::~VCAPReader() {
  if (!impl_->stop_flag.load(std::memory_order_relaxed)) {
    do_stop();
  }

  quit(true);
  wait_for_quit();

  detach_plugin();

  close();
}

void VCAPReader::bind_bag_interface(const std::shared_ptr<BagPluginInterface>& bag_interface) {
  bind_plugin(bag_interface, impl_->raw_url_metas, &impl_->info.url_metas);
}

void VCAPReader::register_status_callback(StatusCallback&& status_callback) {
  auto callback = status_callback ? std::make_shared<StatusCallback>(std::move(status_callback)) : nullptr;
#ifdef __cpp_lib_atomic_shared_ptr
  impl_->status_callback.store(std::move(callback), std::memory_order_release);
#else
  std::atomic_store_explicit(&impl_->status_callback, std::move(callback), std::memory_order_release);
#endif
}

void VCAPReader::register_ready_callback(ReadyCallback&& ready_callback) {
  auto callback = ready_callback ? std::make_shared<ReadyCallback>(std::move(ready_callback)) : nullptr;
#ifdef __cpp_lib_atomic_shared_ptr
  impl_->ready_callback.store(std::move(callback), std::memory_order_release);
#else
  std::atomic_store_explicit(&impl_->ready_callback, std::move(callback), std::memory_order_release);
#endif
}

void VCAPReader::register_finish_callback(FinishCallback&& finish_callback) {
  auto callback = finish_callback ? std::make_shared<FinishCallback>(std::move(finish_callback)) : nullptr;
#ifdef __cpp_lib_atomic_shared_ptr
  impl_->finish_callback.store(std::move(callback), std::memory_order_release);
#else
  std::atomic_store_explicit(&impl_->finish_callback, std::move(callback), std::memory_order_release);
#endif
}

void VCAPReader::register_output_callback(OutputCallback&& output_callback) {
  BagReader::register_output_callback(std::move(output_callback));
}

void VCAPReader::play(const Config& config) {
  const auto begin_time = std::max<int64_t>(config.begin_time, config.skip_blank ? impl_->info.blank_duration : 0);
  uint64_t play_id = 0;

  {
    std::lock_guard lock(impl_->mtx);
    impl_->config = config;
    impl_->config.begin_time = begin_time;
    impl_->drive_requested = drive_clock_enabled();
    play_id = ++impl_->play_id;
    impl_->session_start_id = play_id;
    impl_->session_active = false;
    impl_->stop_flag.store(false, std::memory_order_relaxed);
    impl_->pause_flag.store(config.auto_pause, std::memory_order_relaxed);
    impl_->pause_next_flag.store(false, std::memory_order_relaxed);

    std::lock_guard time_lock(impl_->time_mtx);
    impl_->pending_time = begin_time;
    impl_->jump_flag.store(true, std::memory_order_relaxed);
  }

  impl_->cv.notify_one();
  post_task([this, play_id, begin_time, rate = config.rate]() { read(play_id, begin_time, rate); });
}

void VCAPReader::stop() { do_stop(); }

void VCAPReader::pause() {
  {
    std::unique_lock lock(impl_->mtx);
    impl_->pause_flag.store(true, std::memory_order_relaxed);
  }

  impl_->cv.notify_one();
}

void VCAPReader::resume() {
  {
    std::unique_lock lock(impl_->mtx);
    impl_->pause_next_flag.store(false, std::memory_order_relaxed);

    if (impl_->pause_flag.exchange(false, std::memory_order_relaxed) && impl_->session_active &&
        !impl_->jump_flag.load(std::memory_order_relaxed) && get_status() != kStopped) {
      std::lock_guard time_lock(impl_->time_mtx);

      if (impl_->pending_time < 0 && (impl_->resume_us < 0 || get_status() == kPlaying)) {
        if (impl_->resume_us < 0) {
          impl_->real_timer.restart(impl_->drive_clock);
        }

        impl_->resume_us = impl_->elapsed_timer.get();

        if (impl_->drive_clock) {
          sync_driven_clock_status(kPlaying);
        }
      }
    }
  }

  impl_->cv.notify_one();
}

void VCAPReader::pause_to_next() {
  {
    std::unique_lock lock(impl_->mtx);

    if (!impl_->pause_flag.load(std::memory_order_relaxed)) {
      return;
    }

    impl_->pause_next_flag.store(true, std::memory_order_relaxed);
  }

  impl_->cv.notify_one();
}

void VCAPReader::jump(int64_t begin_time, double rate, int times, bool force_to_play) {
  if (begin_time < 0) {
    begin_time = 0;
  } else if (begin_time > impl_->info.total_duration) {
    begin_time = std::max<int64_t>(0, impl_->info.total_duration - 100);
  }

  uint64_t play_id = 0;

  {
    std::lock_guard lock(impl_->mtx);
    play_id = ++impl_->play_id;
    impl_->config.times = times;
    impl_->stop_flag.store(false, std::memory_order_relaxed);

    if (force_to_play) {
      impl_->pause_flag.store(false, std::memory_order_relaxed);
    }

    impl_->pause_next_flag.store(false, std::memory_order_relaxed);

    std::lock_guard time_lock(impl_->time_mtx);
    impl_->pending_time = begin_time;
    impl_->jump_flag.store(true, std::memory_order_relaxed);
  }

  impl_->cv.notify_one();

  post_task([this, play_id, begin_time, rate]() { read(play_id, begin_time, rate); });
}

static bool verify_vcap_chunk_crcs(mcap::McapReader& reader) {
  auto* source = reader.dataSource();

  if VUNLIKELY (!source || source->size() <= sizeof(mcap::Magic)) {
    return false;
  }

  mcap::RecordReader record_reader(*source, sizeof(mcap::Magic), source->size());
  mcap::ByteArray decompressed;
  std::optional<mcap::Record> record;

  while ((record = record_reader.next()).has_value()) {
    if (record->opcode == mcap::OpCode::DataEnd) {
      break;
    }

    if (record->opcode != mcap::OpCode::Chunk) {
      continue;
    }

    mcap::Chunk chunk;
    const auto parse_status = mcap::McapReader::ParseChunk(*record, &chunk);

    if VUNLIKELY (!parse_status.ok()) {
      CLOG_W("VCAPReader: Failed to parse chunk during CRC check: %s.", parse_status.message.c_str());
      return false;
    }

    const auto compression = mcap::McapReader::ParseCompression(chunk.compression);

    if VUNLIKELY (!compression.has_value()) {
      CLOG_W("VCAPReader: Unrecognized chunk compression: %s.", chunk.compression.c_str());
      return false;
    }

    if (*compression == mcap::Compression::None && chunk.compressedSize != chunk.uncompressedSize) {
      CLOG_W("VCAPReader: Uncompressed chunk size mismatch.");
      return false;
    }

    if (chunk.uncompressedCrc == 0U) {
      continue;
    }

    const std::byte* raw_ptr = nullptr;
    size_t raw_size = 0;

    if (*compression == mcap::Compression::None) {
      raw_ptr = chunk.records;
      raw_size = static_cast<size_t>(chunk.uncompressedSize);
    } else if (*compression == mcap::Compression::Zstd) {
#ifndef MCAP_COMPRESSION_NO_ZSTD
      decompressed.clear();
      const auto zstd_status =
          mcap::ZStdReader::DecompressAll(chunk.records, chunk.compressedSize, chunk.uncompressedSize, &decompressed);

      if VUNLIKELY (!zstd_status.ok()) {
        CLOG_W("VCAPReader: Failed to decompress zstd chunk: %s.", zstd_status.message.c_str());
        return false;
      }

      raw_ptr = decompressed.data();
      raw_size = decompressed.size();
#else
      CLOG_W("VCAPReader: Zstd compression is not enabled in this build.");
      return false;
#endif
    } else {
      CLOG_W("VCAPReader: Unsupported chunk compression: %s.", chunk.compression.c_str());
      return false;
    }

    const uint32_t actual_crc =
        mcap::internal::crc32Final(mcap::internal::crc32Update(mcap::internal::CRC32_INIT, raw_ptr, raw_size));

    if VUNLIKELY (actual_crc != chunk.uncompressedCrc) {
      CLOG_W("VCAPReader: Chunk CRC mismatch (expected=0x%08x, actual=0x%08x).", chunk.uncompressedCrc, actual_crc);
      return false;
    }
  }

  return record_reader.status().ok();
}

std::future<bool> VCAPReader::check() {
  if VUNLIKELY (is_busy()) {
    VLOG_W("VCAPReader: Is busy.");
  }

  return invoke_task([this]() {
    if (!impl_->total_has_completed) {
      VLOG_W("VCAPReader: Incomplete data detected.");
      return false;
    }

    mcap::Status status;

    // LCOV_EXCL_START GCOVR_EXCL_START
    auto status_function = [](const mcap::Status& status) {
      if (!status.ok()) {
        CLOG_W("VCAPReader: Failed to check summary, error = %s.", status.message.c_str());
      }
    };
    // LCOV_EXCL_STOP GCOVR_EXCL_STOP

    for (auto& wrapper_file : impl_->file_list) {
      if VUNLIKELY (!wrapper_file.reader) {
        continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if VUNLIKELY (!verify_vcap_chunk_crcs(*wrapper_file.reader)) {
        return false;
      }

      status = wrapper_file.reader->readSummary(mcap::ReadSummaryMethod::ForceScan, status_function);

      if VUNLIKELY (!status.ok()) {
        CLOG_W("VCAPReader: Failed to check whole summary, error = %s.",  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
               status.message.c_str());                                   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        return false;                                                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }
    }

    bool is_ok = true;

    if VUNLIKELY (impl_->info.total_duration < impl_->info.blank_duration) {
      CLOG_W("VCAPReader: Invalid duration, blank=%" PRId64 " total=%" PRId64 ".",
             static_cast<int64_t>(impl_->info.blank_duration), static_cast<int64_t>(impl_->info.total_duration));
      is_ok = false;
    }

    if VUNLIKELY (impl_->info.message_count > 0 && impl_->info.url_metas.empty()) {
      CLOG_W("VCAPReader: Message count is %" PRId64 " but url meta list is empty.",
             static_cast<int64_t>(impl_->info.message_count));
      is_ok = false;
    }

    size_t total_count = 0;
    size_t total_raw_size = 0;

    for (const auto& url_meta : impl_->info.url_metas) {
      total_count += url_meta.count;
      total_raw_size += url_meta.size;

      if VUNLIKELY (!url_meta.valid) {
        CLOG_W("VCAPReader: Invalid url meta detected at index=%d.", url_meta.index);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        is_ok = false;                                                                 // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if VUNLIKELY (url_meta.url.empty()) {
        CLOG_W("VCAPReader: Empty url detected at index=%d.", url_meta.index);
        is_ok = false;
      }

      if VUNLIKELY (url_meta.url_type.empty()) {
        CLOG_W("VCAPReader: Empty url_type detected for url=%s.", url_meta.url.c_str());
        is_ok = false;
      }

      if VUNLIKELY (url_meta.count > 0 && url_meta.ser_type.empty()) {
        CLOG_W("VCAPReader: Empty ser_type detected for url=%s.", url_meta.url.c_str());
        is_ok = false;
      }

      if VUNLIKELY (!SchemaData::is_valid_type(url_meta.schema_type)) {
        CLOG_W("VCAPReader: Invalid schema_type=%d detected for url=%s.",  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
               static_cast<int>(url_meta.schema_type),                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
               url_meta.url.c_str());
        is_ok = false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      auto inferred_schema_type = SchemaData::infer_ser_type(url_meta.ser_type);

      if VUNLIKELY (url_meta.schema_type == SchemaType::kUnknown && inferred_schema_type != SchemaType::kUnknown) {
        const auto schema_label = SchemaData::convert_type(inferred_schema_type);
        CLOG_W("VCAPReader: Missing schema_type for url=%s, inferred=%.*s.", url_meta.url.c_str(),
               static_cast<int>(schema_label.size()), schema_label.data());
        is_ok = false;
      }

      if VUNLIKELY (!std::isfinite(url_meta.loss) ||
                    (url_meta.loss != -1.0 && (url_meta.loss < 0.0 || url_meta.loss > 1.0))) {
        CLOG_W("VCAPReader: Invalid loss=%f detected for url=%s.", url_meta.loss, url_meta.url.c_str());
        is_ok = false;
      }

      if VUNLIKELY (url_meta.freq < 0.0) {
        CLOG_W("VCAPReader: Invalid freq=%f detected for url=%s.", url_meta.freq, url_meta.url.c_str());
        is_ok = false;
      }
    }

    if ((!impl_->info.url_metas.empty() || impl_->info.message_count != 0) &&
        total_count != static_cast<size_t>(impl_->info.message_count)) {
      CLOG_W("VCAPReader: Message count mismatch, header=%" PRId64 " metas=%zu.",
             static_cast<int64_t>(impl_->info.message_count), total_count);
      is_ok = false;
    }

    if ((!impl_->info.url_metas.empty() || impl_->info.total_raw_size != 0) &&
        total_raw_size != static_cast<size_t>(impl_->info.total_raw_size)) {
      CLOG_W("VCAPReader: Raw size mismatch, header=%" PRId64 " metas=%zu.",  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
             static_cast<int64_t>(impl_->info.total_raw_size), total_raw_size);
      is_ok = false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    for (const auto& schema_data : detect_schema()) {
      if VUNLIKELY (schema_data.name.empty()) {
        CLOG_W("VCAPReader: Empty schema name detected.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        is_ok = false;                                      // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if VUNLIKELY (schema_data.encoding.empty()) {
        CLOG_W("VCAPReader: Empty schema encoding detected for name=%s.",  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
               schema_data.name.c_str());                                  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        is_ok = false;                                                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if VUNLIKELY (!SchemaData::is_valid_type(schema_data.schema_type) ||
                    schema_data.schema_type == SchemaType::kUnknown) {
        CLOG_W("VCAPReader: Invalid schema_type=%d detected for schema=%s.", static_cast<int>(schema_data.schema_type),
               schema_data.name.c_str());
        is_ok = false;
      }
    }

    return is_ok;
  });
}

std::future<bool> VCAPReader::reindex() {
  if VUNLIKELY (is_busy()) {
    VLOG_W("VCAPReader: Is busy.");
  }

  return invoke_task([]() {
    VLOG_W("VCAPReader: Reindex is not supported for vcap.");

    return false;
  });
}

std::future<bool> VCAPReader::fix(bool rebuild) {
  if VUNLIKELY (is_busy()) {
    VLOG_W("VCAPReader: Is busy.");
  }

  return invoke_task([rebuild]() {
    (void)rebuild;

    VLOG_W("VCAPReader: Fix is not supported for vcap.");

    return false;
  });
}

void VCAPReader::tag(const std::string& tag_name) {
  if VUNLIKELY (impl_->read_only) {
    VLOG_W("VCAPReader: Read-only mode, cannot set tag.");
    return;
  }

  if VUNLIKELY (is_busy()) {
    VLOG_W("VCAPReader: Is busy.");
  }

  post_task([this, tag_name = tag_name]() {
    try {
#ifdef _WIN32
      std::filesystem::path file_path(Helpers::string_to_wstring(impl_->path));
      std::string suffix = Helpers::path_to_string(file_path.extension());
#else
      std::filesystem::path file_path(impl_->path);
      std::string suffix = file_path.extension().string();
#endif

      std::transform(suffix.begin(), suffix.end(), suffix.begin(), [](unsigned char c) { return std::tolower(c); });

      if (suffix == ".vcapx") {
        try {
          nlohmann::ordered_json root_json;

          {
            std::ifstream file(file_path);

            if VUNLIKELY (!file.is_open()) {
              CLOG_W("VCAPReader: Failed to open [%s] for reading tag.", impl_->path.c_str());
              return;
            }

            file >> root_json;

            file.close();
          }

          root_json["VLinkHeader"]["tag"] = tag_name;
          const std::string dumped_json = root_json.dump(4);

          {
            std::ofstream filex(file_path, std::ios::out | std::ios::trunc);

            if VUNLIKELY (!filex.is_open()) {
              CLOG_W("VCAPReader: Failed to open [%s] for writing tag.", impl_->path.c_str());
              return;
            }

            filex << dumped_json;
            filex.close();

            if VUNLIKELY (!filex) {
              CLOG_W("VCAPReader: Failed to write tag to [%s].", impl_->path.c_str());
              return;
            }
          }
        } catch (nlohmann::ordered_json::exception& e) {
          VLOG_W("VCAPReader: JSON parse error, ", e.what(), ".");
          return;
        }
      } else {
        VLOG_W("VCAPReader: Tag is not supported for single vcap.");
      }
    } catch (std::filesystem::filesystem_error& e) {
      VLOG_E("VCAPReader: Filesystem error, ", e.what(), ".");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return;                                                   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  });
}

int64_t VCAPReader::get_timestamp() const {
  std::shared_lock time_lock(impl_->time_mtx);
  const auto status = impl_->status.load(std::memory_order_relaxed);

  if (status == kStopped) {
    return 0;
  }

  if (impl_->pending_time >= 0) {
    return impl_->pending_time;
  }

  if (impl_->no_delay_mode.load(std::memory_order_relaxed)) {
    return impl_->real_elapsed.load(std::memory_order_relaxed) / 1000U;
  }

  const auto offset_us =
      impl_->paused_offset_us + (status == kPlaying && impl_->resume_us >= 0 ? impl_->real_timer.get() : 0);
  const auto elapsed_us = impl_->real_elapsed.load(std::memory_order_relaxed);
  return BagTimer::clamp_time((elapsed_us + offset_us * impl_->rate.load(std::memory_order_relaxed)) / 1000U);
}

int64_t VCAPReader::get_real_timestamp() const {
  if (impl_->status.load(std::memory_order_relaxed) == kPlaying ||
      impl_->status.load(std::memory_order_relaxed) == kPaused) {
    return impl_->real_elapsed.load(std::memory_order_relaxed) / 1000U;
  } else {
    return 0;
  }
}

BagReader::Status VCAPReader::get_status() const { return impl_->status.load(std::memory_order_relaxed); }

const BagReader::Info& VCAPReader::get_info() const { return impl_->info; }

std::vector<SchemaData> VCAPReader::detect_schema() {
  std::vector<SchemaData> schema_list;
  std::unordered_map<std::string, size_t> schema_index_map;

  if (!impl_->info.has_schema) {
    return schema_list;
  }

  schema_index_map.reserve(impl_->info.url_metas.size());

  for (auto& wrapper_file : impl_->file_list) {
    for (const auto& [schema_id, schema_ptr] : wrapper_file.reader->schemas()) {
      (void)schema_id;

      SchemaData schema;
      schema.name = schema_ptr->name;
      schema.encoding = schema_ptr->encoding;
      schema.schema_type = SchemaData::resolve_type(SchemaType::kUnknown, schema.name, schema.encoding);

      if (!schema.name.empty() && !schema_ptr->data.empty()) {
        std::string schema_key = schema.name;
        schema_key.push_back('\x1F');
        schema_key.append(SchemaData::convert_type(schema.schema_type));
        auto schema_index_iter = schema_index_map.find(schema_key);

        if (schema_index_iter == schema_index_map.end()) {
          schema.data =
              Bytes::deep_copy(reinterpret_cast<const uint8_t*>(schema_ptr->data.data()), schema_ptr->data.size());
          schema_index_map.emplace(schema_key, schema_list.size());
          schema_list.emplace_back(std::move(schema));
        } else {
          auto& current_schema = schema_list[schema_index_iter->second];

          if (current_schema.encoding.empty() && !schema.encoding.empty()) {
            current_schema.encoding = schema.encoding;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          if (current_schema.data.empty()) {
            current_schema.data = Bytes::deep_copy(
                reinterpret_cast<const uint8_t*>(schema_ptr->data.data()),  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
                schema_ptr->data.size());                                   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }
        }
      }
    }
  }

  return schema_list;
}

bool VCAPReader::is_split_mode() const { return impl_->info.split_count > 0; }

int VCAPReader::get_split_index() const { return impl_->split_index.load(std::memory_order_relaxed); }

bool VCAPReader::is_jumping() const {
  std::lock_guard lock(impl_->mtx);
  return impl_->jump_flag.load(std::memory_order_relaxed) && impl_->play_id != impl_->session_start_id;
}

size_t VCAPReader::get_max_task_count() const { return kMaxTaskSize; }

void VCAPReader::on_begin() { MessageLoop::on_begin(); }

void VCAPReader::on_end() {
  std::unique_lock lock(impl_->mtx);
  const bool stopped = std::exchange(impl_->stop_pending, false);
  const bool jumping = impl_->jump_flag.exchange(false, std::memory_order_relaxed);
  impl_->session_active = false;
  lock.unlock();

  if (stopped || jumping) {
    MessageLoop::on_task_changed([this]() { notify_finish(true); }, {});
  }

  MessageLoop::on_end();
}

bool VCAPReader::do_open_cursor(const Config& config) {
  impl_->cursor_config = config;
  impl_->cursor_begin_us = BagTimer::to_microseconds(config.begin_time);
  impl_->cursor_end_us = BagTimer::to_microseconds(config.end_time);
  impl_->cursor_file_index = 0;
  impl_->cursor_read_error = false;

  if VUNLIKELY (impl_->file_list.empty()) {
    VLOG_W("VCAPReader: Cursor cannot find any data.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return false;                                        // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  return prepare_cursor_view(0);
}

bool VCAPReader::do_read_next(Frame& out, bool& is_error) {
  is_error = false;

  while (true) {
    if VUNLIKELY (!impl_->cursor_iter.has_value() || !impl_->cursor_iter_end.has_value()) {
      return false;
    }

    auto& iter = impl_->cursor_iter.value();
    auto& iter_end = impl_->cursor_iter_end.value();

    if VLIKELY (impl_->cursor_need_advance) {
      ++iter;
    }

    if VUNLIKELY (iter == iter_end) {
      impl_->cursor_need_advance = false;

      if VUNLIKELY (impl_->cursor_read_error) {
        is_error = true;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        return false;     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if (impl_->cursor_file_index + 1 < static_cast<int>(impl_->file_list.size())) {
        if VUNLIKELY (!prepare_cursor_view(impl_->cursor_file_index + 1)) {
          is_error = true;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          return false;     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        continue;
      }

      return false;
    }

    impl_->cursor_need_advance = true;

    const auto& message = iter->message;
    const auto timestamp = static_cast<int64_t>(message.logTime / 1000U) - impl_->total_start_timestamp_ms * 1000;

    if VUNLIKELY ((impl_->cursor_begin_us > 0 && timestamp < impl_->cursor_begin_us) ||
                  (impl_->cursor_end_us > 0 && timestamp > impl_->cursor_end_us)) {
      continue;
    }

    if VUNLIKELY (message.dataSize > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      CLOG_W("VCAPReader: Cursor message data size is too large to address, size = %" PRIu64 ".",
             static_cast<uint64_t>(message.dataSize));
      continue;
    }
    // LCOV_EXCL_STOP GCOVR_EXCL_STOP

    const uint64_t state_gen = playback_state_generation();

    if VUNLIKELY (impl_->cursor_table_gen != state_gen) {
      const auto& wrapper_file = impl_->file_list.at(impl_->cursor_file_index);
      build_playback_table(Impl::collect_url_specs(wrapper_file), impl_->cursor_config.filter_urls,
                           impl_->cursor_table);
      impl_->cursor_table_gen = state_gen;
    }

    const auto* meta = impl_->cursor_table.find(static_cast<int>(message.channelId));

    if VLIKELY (meta != nullptr) {
      if VUNLIKELY (!meta->passes_filter) {
        continue;
      }

      out.url = meta->resolved_url();
      out.ser_type = meta->ser_type;
      out.schema_type = meta->schema_type;
      out.action_type = meta->action_type;
    } else {
      // LCOV_EXCL_START GCOVR_EXCL_START
      const auto& filter_urls = impl_->cursor_config.filter_urls;

      if VUNLIKELY (!convert_playback_url(iter->channel->topic, out.url) ||
                    (!filter_urls.empty() && filter_urls.count(out.url) == 0U)) {
        continue;
      }

      ActionType action_type = ActionType::kUnknownAction;
      const auto& wrapper_file = impl_->file_list.at(impl_->cursor_file_index);
      auto action_iter = wrapper_file.channel_action_map.find(message.channelId);

      if (action_iter != wrapper_file.channel_action_map.end()) {
        action_type = action_iter->second;
      }

      out.ser_type.clear();
      out.schema_type = SchemaType::kUnknown;
      out.action_type = action_type;

      fill_frame_meta(out);
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    }

    out.timestamp = timestamp;
    out.data =
        Bytes::shallow_copy(reinterpret_cast<const uint8_t*>(message.data), static_cast<size_t>(message.dataSize));

    return true;
  }
}

bool VCAPReader::prepare_cursor_view(int file_index) {
  impl_->cursor_iter.reset();
  impl_->cursor_iter_end.reset();
  impl_->cursor_msg_view.reset();
  impl_->cursor_need_advance = false;
  impl_->cursor_table.clear();
  impl_->cursor_table_gen = 0U;

  if VUNLIKELY (file_index < 0 || file_index >= static_cast<int>(impl_->file_list.size())) {
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  auto& wrapper_file = impl_->file_list.at(file_index);

  if VUNLIKELY (!wrapper_file.reader) {
    VLOG_W("VCAPReader: Cursor target vcap reader is empty.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return false;                                               // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  auto status_function = [this](const mcap::Status& status) {
    // LCOV_EXCL_START GCOVR_EXCL_START
    if (!status.ok()) {
      CLOG_W("VCAPReader: Failed to read cursor message, error = %s.", status.message.c_str());
      impl_->cursor_read_error = true;
    }
  };
  // LCOV_EXCL_STOP GCOVR_EXCL_STOP

  auto filter_function = [this](std::string_view url) -> bool {
    return match_playback_url_filter(url, impl_->cursor_config.filter_urls);
  };

  const auto start_time = get_read_start_time(impl_->total_start_timestamp_ms, impl_->cursor_config.begin_time);
  mcap::ReadMessageOptions read_options;
  read_options.startingAt(start_time).endingBefore(mcap::MaxTime);

  if (!impl_->cursor_config.filter_urls.empty() || has_playback_url_rules()) {
    read_options.topicFilter = filter_function;
  }

  read_options.readOrder = mcap::ReadMessageOptions::ReadOrder::FileOrder;

  const auto end_time = get_read_end_time(impl_->total_start_timestamp_ms, impl_->cursor_config.end_time);
  const auto [start_offset, end_offset] = wrapper_file.reader->byteRange(start_time, end_time);

  // NOLINTNEXTLINE(readability-redundant-smartptr-get)
  impl_->cursor_msg_view = std::make_unique<mcap::LinearMessageView>(*wrapper_file.reader.get(), read_options,
                                                                     start_offset, end_offset, status_function);

  if (start_offset == end_offset) {
    impl_->cursor_iter.emplace(impl_->cursor_msg_view->end());
  } else {
    impl_->cursor_iter.emplace(impl_->cursor_msg_view->begin());
  }

  impl_->cursor_iter_end.emplace(impl_->cursor_msg_view->end());
  impl_->cursor_file_index = file_index;

  return true;
}

void VCAPReader::update_status(Status status) {
  if (impl_->drive_clock &&
      (status == kStopped || (status == kPlaying && !impl_->pause_next_flag.load(std::memory_order_relaxed)))) {
    std::lock_guard lock(impl_->mtx);
    sync_driven_clock_status(status);
  }

  if (impl_->status.load(std::memory_order_relaxed) == status) {
    return;
  }

  impl_->status.store(status, std::memory_order_relaxed);

  auto callback = std::atomic_load_explicit(&impl_->status_callback, std::memory_order_acquire);

  if (callback) {
    (*callback)(status);
  }
}

void VCAPReader::notify_finish(bool is_interrupted) {
  update_status(kStopped);
  auto callback = std::atomic_load_explicit(&impl_->finish_callback, std::memory_order_acquire);

  if (callback) {
    (*callback)(is_interrupted);
  }
}

void VCAPReader::do_stop() {
  {
    std::unique_lock lock(impl_->mtx);

    if (impl_->session_active) {
      impl_->session_active = false;
      impl_->stop_pending = true;
      impl_->jump_flag.store(false, std::memory_order_relaxed);
    }

    impl_->stop_flag.store(true, std::memory_order_relaxed);
    impl_->pause_flag.store(false, std::memory_order_relaxed);
    impl_->pause_next_flag.store(false, std::memory_order_relaxed);
  }

  impl_->cv.notify_one();
}

void VCAPReader::do_pause(std::unique_lock<std::mutex>& lock, int64_t remain_us) {
  const bool drive_clock = impl_->drive_clock;
  const auto interrupted = [this]() {
    return impl_->stop_flag.load(std::memory_order_relaxed) || impl_->jump_flag.load(std::memory_order_relaxed) ||
           is_ready_to_quit();
  };

  while (impl_->pause_flag.load(std::memory_order_relaxed) && !interrupted()) {
    if (drive_clock) {
      sync_driven_clock_status(kPaused);
    }

    if (impl_->pause_next_flag.load(std::memory_order_relaxed) &&
        impl_->status.load(std::memory_order_relaxed) == kPlaying) {
      break;
    }

    const auto pause_us = impl_->elapsed_timer.get();

    {
      std::lock_guard time_lock(impl_->time_mtx);
      impl_->resume_us = -1;
      impl_->paused_offset_us += impl_->real_timer.get();
    }

    lock.unlock();
    update_status(kPaused);
    lock.lock();

    impl_->cv.wait(lock, [this, &interrupted]() {
      return interrupted() || impl_->resume_us >= 0 || !impl_->pause_flag.load(std::memory_order_relaxed) ||
             impl_->pause_next_flag.load(std::memory_order_relaxed);
    });

    if (interrupted()) {
      return;
    }

    const bool repaused = impl_->resume_us >= 0 && impl_->pause_flag.load(std::memory_order_relaxed);
    const auto resume_us = impl_->resume_us < 0 ? impl_->elapsed_timer.get() : impl_->resume_us;
    impl_->pause_elapsed += resume_us - pause_us;

    if (impl_->resume_us < 0) {
      std::lock_guard time_lock(impl_->time_mtx);
      impl_->resume_us = resume_us;
      impl_->real_timer.restart(drive_clock);
    }

    if (!repaused) {
      lock.unlock();
      update_status(kPlaying);
      lock.lock();
    }

    if (remain_us > 0 && (repaused || !impl_->pause_next_flag.load(std::memory_order_relaxed))) {
      remain_us = impl_->elapsed_timer.wait(impl_->cv, lock, resume_us, remain_us, impl_->pause_flag, interrupted);
    }
  }
}

bool VCAPReader::prepare_file(void* file) {
  auto* wrapper_file = static_cast<VCAPWrapperFile*>(file);

  wrapper_file->has_completed = true;

  auto& reader = wrapper_file->reader;

  if VUNLIKELY (!reader) {
    wrapper_file->has_completed = false;                                             // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    CLOG_F("VCAPReader: Mcap [%s] reader is nullptr.", wrapper_file->path.c_str());  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return false;                                                                    // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if VUNLIKELY (!reader->header()) {
    // LCOV_EXCL_START GCOVR_EXCL_START
    wrapper_file->has_completed = false;
    CLOG_F("VCAPReader: Mcap [%s] reader header is nullptr.", wrapper_file->path.c_str());
    return false;
    // LCOV_EXCL_STOP GCOVR_EXCL_STOP
  }

  if VUNLIKELY (reader->header()->profile != "vlink") {
    // LCOV_EXCL_START GCOVR_EXCL_START
    wrapper_file->has_completed = false;
    CLOG_F("VCAPReader: Mcap [%s] profile is %s, not valid.", wrapper_file->path.c_str(),
           reader->header()->profile.c_str());
    return false;
    // LCOV_EXCL_STOP GCOVR_EXCL_STOP
  }

  mcap::Status status;

  status = reader->readSummary(mcap::ReadSummaryMethod::NoFallbackScan);

  if VUNLIKELY (!status.ok()) {
    // LCOV_EXCL_START GCOVR_EXCL_START
    wrapper_file->has_completed = false;

    if (impl_->try_to_fix) {
      CLOG_E("VCAPReader: Failed to read summary, error = %s. Trying to fix.", status.message.c_str());
      status = reader->readSummary(mcap::ReadSummaryMethod::AllowFallbackScan);

      if VUNLIKELY (!status.ok()) {
        CLOG_F("VCAPReader: Failed to read summary, error = %s.", status.message.c_str());
        return false;
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      }
    } else {
      CLOG_F("VCAPReader: Failed to read summary, error = %s.",  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
             status.message.c_str());                            // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return false;                                              // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }
  }

  const auto& meta_index = reader->metadataIndexes();
  const auto& statistics = reader->statistics();

  if (!statistics.has_value()) {
    // LCOV_EXCL_START GCOVR_EXCL_START
    wrapper_file->has_completed = false;
    CLOG_F("VCAPReader: Mcap [%s] cannot find statistics.", wrapper_file->path.c_str());
    return false;
    // LCOV_EXCL_STOP GCOVR_EXCL_STOP
  }

  for (const auto& [schema_id, schema_ptr] : reader->schemas()) {
    (void)schema_id;

    if (schema_ptr && !schema_ptr->data.empty()) {
      wrapper_file->has_schema = true;
      impl_->info.has_schema = true;
      break;
    }
  }

  // read header
  {
    auto header_iter = meta_index.find("VLinkHeader");

    if VUNLIKELY (header_iter == meta_index.end()) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      wrapper_file->has_completed = false;
      CLOG_F("VCAPReader: Mcap [%s] cannot find header.", wrapper_file->path.c_str());
      return false;
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    }

    const auto& header_index = header_iter->second;

    mcap::Record header_record;

    status = mcap::McapReader::ReadRecord(*reader->dataSource(), header_index.offset, &header_record);

    if VUNLIKELY (!status.ok()) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      wrapper_file->has_completed = false;
      CLOG_F("VCAPReader: Failed to read header record for index, error = %s.", status.message.c_str());
      return false;
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    }

    mcap::Metadata header_meta_data;

    status = mcap::McapReader::ParseMetadata(header_record, &header_meta_data);

    if VUNLIKELY (!status.ok()) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      wrapper_file->has_completed = false;
      CLOG_F("VCAPReader: Failed to parse header meta data, error = %s.", status.message.c_str());
      return false;
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    }

    auto& tag_str = header_meta_data.metadata["tag"];
    auto& version_str = header_meta_data.metadata["version"];
    auto& compress_str = header_meta_data.metadata["compress"];
    auto& process_str = header_meta_data.metadata["process"];
    auto& date_str = header_meta_data.metadata["date"];
    auto& start_timestamp_str = header_meta_data.metadata["start_timestamp"];
    auto& timezone_str = header_meta_data.metadata["timezone"];

    if VUNLIKELY (version_str.empty()) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      wrapper_file->has_completed = false;

      if (impl_->read_only) {
        CLOG_E("VCAPReader: Mcap [%s] cannot find version in header.", wrapper_file->path.c_str());
      }

      version_str = "0.0.0";
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    } else {
      auto version = Version::from_string(version_str);

      if VUNLIKELY (!version.is_valid()) {
        wrapper_file->has_completed = false;

        if (impl_->read_only) {
          CLOG_E("VCAPReader: Mcap [%s] header version is invalid.",  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
                 wrapper_file->path.c_str());                         // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }
      } else {
        if VUNLIKELY (version.major != VLINK_VERSION_MAJOR) {
          wrapper_file->has_completed = false;
          VLOG_F("VCAPReader: Mcap version is incompatible.");
          return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }
      }
    }

    if VUNLIKELY (compress_str.empty()) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      wrapper_file->has_completed = false;

      if (impl_->read_only) {
        CLOG_E("VCAPReader: Mcap [%s] cannot find compress in header.", wrapper_file->path.c_str());
      }

      compress_str = "Unknown";
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    }

    if VUNLIKELY (process_str.empty()) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      wrapper_file->has_completed = false;

      if (impl_->read_only) {
        CLOG_E("VCAPReader: Mcap [%s] cannot find process in header.", wrapper_file->path.c_str());
      }

      process_str = "Unknown";
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    }

    if VUNLIKELY (date_str.empty()) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      wrapper_file->has_completed = false;

      if (impl_->read_only) {
        CLOG_E("VCAPReader: Mcap [%s] cannot find date in header.", wrapper_file->path.c_str());
      }

      date_str = "Unknown";
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    }

    if VUNLIKELY (timezone_str.empty()) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      wrapper_file->has_completed = false;

      if (impl_->read_only) {
        CLOG_E("VCAPReader: Mcap [%s] cannot find timezone in header.", wrapper_file->path.c_str());
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      }
    }

    if (tag_str.empty()) {
      tag_str = "Empty";  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    impl_->info.tag_name = tag_str;
    impl_->info.version = version_str;
    impl_->info.storage_type = "vcap";
    impl_->info.message_count = statistics->messageCount;
    impl_->info.time_accuracy = "MicroSecond";
    impl_->info.compression_type = compress_str;
    impl_->info.process_name = process_str;
    impl_->info.date_time = date_str;

    try {
      impl_->info.start_timestamp = std::stoll(start_timestamp_str);
    } catch (std::exception&) {
      const auto timestamp_ns = Helpers::convert_date_to_timestamp(impl_->info.date_time);
      impl_->info.start_timestamp = timestamp_ns < 0 ? -1 : timestamp_ns / 1'000'000;
    }

    const auto first_ms = static_cast<int64_t>(statistics->messageStartTime / 1'000'000U);
    const auto last_ms = static_cast<int64_t>(statistics->messageEndTime / 1'000'000U);
    auto start_ms = impl_->info.start_timestamp;

    if (impl_->total_start_timestamp_ms >= 0) {
      start_ms = impl_->total_start_timestamp_ms;
    } else if VUNLIKELY (static_cast<uint64_t>(start_ms) > mcap::MaxTime / 1'000'000U) {
      invalidate_start_timestamp(impl_->info);
      start_ms = first_ms;

      if (impl_->read_only) {
        VLOG_E("VCAPReader: Invalid start_timestamp.");
      }
    } else if (statistics->messageCount > 0U) {
      start_ms = std::min(start_ms, first_ms);
      impl_->info.start_timestamp = start_ms;
    }

    impl_->total_start_timestamp_ms = start_ms;
    impl_->info.blank_duration = std::max<int64_t>(0, first_ms - start_ms);
    impl_->info.total_duration = std::max<int64_t>(0, last_ms - start_ms);

    try {
      impl_->info.timezone = std::stoi(timezone_str);
    } catch (std::exception&) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      impl_->info.timezone = 0;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  // read channel
  const auto channels = reader->channels();

  {
    int channel = 0;
    std::string channel_str;
    mcap::Record channel_record;

    impl_->info.url_metas.clear();

    impl_->info.total_raw_size = 0;

    for (const auto& [name, index] : meta_index) {
      if (!Helpers::has_startwith(name, "VLinkChannel_")) {
        continue;
      }

      channel_str = name;
      Helpers::replace_string(channel_str, "VLinkChannel_", "");

      try {
        channel = std::stoi(channel_str);
      } catch (std::exception&) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        continue;                  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

      auto channel_count_iter = statistics->channelMessageCounts.find(channel);

      if VUNLIKELY (channel_count_iter == statistics->channelMessageCounts.end()) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        wrapper_file->has_completed = false;

        if (impl_->read_only) {
          CLOG_E("VCAPReader: Mcap [%s] cannot read statistics in channel.", wrapper_file->path.c_str());
        }

        continue;
      }
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP

      auto channel_msg_count = channel_count_iter->second;

      const auto& channel_ptr = reader->channel(channel);

      if VUNLIKELY (!channel_ptr) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        wrapper_file->has_completed = false;

        if (impl_->read_only) {
          CLOG_E("VCAPReader: Mcap [%s] cannot find ptr in channel.", wrapper_file->path.c_str());
        }

        continue;
      }
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP

      status = mcap::McapReader::ReadRecord(*reader->dataSource(), index.offset, &channel_record);

      if VUNLIKELY (!status.ok()) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        wrapper_file->has_completed = false;

        if (impl_->read_only) {
          CLOG_E("VCAPReader: Failed to read channel record for index, error = %s.", status.message.c_str());
        }

        continue;
      }
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP

      mcap::Metadata channel_meta_data;

      status = mcap::McapReader::ParseMetadata(channel_record, &channel_meta_data);

      if VUNLIKELY (!status.ok()) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        wrapper_file->has_completed = false;

        if (impl_->read_only) {
          CLOG_E("VCAPReader: Failed to parse channel meta data, error = %s.", status.message.c_str());
        }

        continue;
      }
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP

      Info::UrlMeta url_meta;

      auto& index_str = channel_meta_data.metadata["index"];
      auto& type_str = channel_meta_data.metadata["type"];
      auto& count_str = channel_meta_data.metadata["count"];
      auto& size_str = channel_meta_data.metadata["size"];
      auto& loss_str = channel_meta_data.metadata["loss"];
      auto& freq_str = channel_meta_data.metadata["freq"];
      auto ser_iter = channel_meta_data.metadata.find("ser");
      auto encoding_iter = channel_meta_data.metadata.find("encoding");
      auto action_iter = channel_meta_data.metadata.find("action");
      const auto& schema_ptr = reader->schema(channel_ptr->schemaId);

      int pindex = -1;

      try {
        pindex = std::stoi(index_str);
      } catch (std::exception&) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        pindex = -1;               // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

      if VUNLIKELY (pindex != channel - 1) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        wrapper_file->has_completed = false;

        if (impl_->read_only) {
          CLOG_E("VCAPReader: Mcap [%s] channel index error.", wrapper_file->path.c_str());
        }

        continue;
      }
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP

      url_meta.valid = true;
      url_meta.index = pindex;
      url_meta.url = channel_ptr->topic;
      url_meta.url_type = type_str;
      url_meta.schema_type = SchemaType::kUnknown;

      if (ser_iter != channel_meta_data.metadata.end()) {
        url_meta.ser_type = ser_iter->second;
      } else if (schema_ptr) {                 // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        url_meta.ser_type = schema_ptr->name;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if (encoding_iter != channel_meta_data.metadata.end()) {
        url_meta.schema_type =
            SchemaData::resolve_type(SchemaData::convert_encoding(encoding_iter->second), url_meta.ser_type,
                                     schema_ptr ? std::string_view(schema_ptr->encoding) : std::string_view{});
        // LCOV_EXCL_START GCOVR_EXCL_START
      } else if (schema_ptr) {
        url_meta.schema_type =
            SchemaData::resolve_type(SchemaData::convert_encoding(schema_ptr->encoding), url_meta.ser_type);
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      }

      if (schema_ptr && !schema_ptr->data.empty()) {
        wrapper_file->has_schema = true;
        impl_->info.has_schema = true;
      }

      try {
        url_meta.count = static_cast<size_t>(std::stoull(count_str));
      } catch (std::exception&) {            // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        url_meta.count = channel_msg_count;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

      try {
        url_meta.loss = std::stod(loss_str);
      } catch (std::exception&) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        url_meta.loss = 0;         // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

      try {
        url_meta.size = static_cast<size_t>(std::stoull(size_str));
      } catch (std::exception&) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        url_meta.size = 0;         // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

      try {
        url_meta.freq = std::stod(freq_str);
      } catch (std::exception&) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        url_meta.freq = 0;         // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

      impl_->info.total_raw_size += url_meta.size;

      if (action_iter != channel_meta_data.metadata.end()) {
        url_meta.action_type = convert_action(action_iter->second);
        wrapper_file->channel_action_map.emplace(channel, url_meta.action_type);
        // LCOV_EXCL_START GCOVR_EXCL_START
      } else {
        auto channel_action_iter = channel_ptr->metadata.find("action");

        if (channel_action_iter != channel_ptr->metadata.end()) {
          url_meta.action_type = convert_action(channel_action_iter->second);
          wrapper_file->channel_action_map.emplace(channel, url_meta.action_type);
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        } else {
          wrapper_file->channel_action_map.emplace(channel,                      // LCOV_EXCL_LINE GCOVR_EXCL_LINE
                                                   ActionType::kUnknownAction);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }
      }

      impl_->info.url_metas.emplace_back(std::move(url_meta));
    }

    wrapper_file->is_channel_broken = false;

    if (impl_->info.url_metas.empty()) {
      for (const auto& [id, pchannel] : channels) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        wrapper_file->is_channel_broken = true;

        auto pschema_ptr = reader->schema(pchannel->schemaId);
        auto channel_count_iter = statistics->channelMessageCounts.find(id);

        Info::UrlMeta url_meta;

        url_meta.valid = true;
        url_meta.index = id - 1;
        url_meta.url = pchannel->topic;
        url_meta.url_type = "Event";

        if (pschema_ptr) {
          url_meta.ser_type = pschema_ptr->name;
          url_meta.schema_type =
              SchemaData::resolve_type(SchemaData::convert_encoding(pschema_ptr->encoding), url_meta.ser_type);

          if (!pschema_ptr->data.empty()) {
            wrapper_file->has_schema = true;
            impl_->info.has_schema = true;
          }
        }

        if (channel_count_iter != statistics->channelMessageCounts.end()) {
          url_meta.count = channel_count_iter->second;
        }

        auto action_iter = pchannel->metadata.find("action");

        if (action_iter != pchannel->metadata.end()) {
          url_meta.action_type = convert_action(action_iter->second);
          wrapper_file->channel_action_map.emplace(id, url_meta.action_type);
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        } else {
          wrapper_file->channel_action_map.emplace(id, ActionType::kUnknownAction);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        impl_->info.url_metas.emplace_back(std::move(url_meta));  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }
    }
  }

  wrapper_file->channel_specs.clear();
  wrapper_file->channel_specs.reserve(channels.size());

  for (const auto& [channel_id, channel_ptr] : channels) {
    if VUNLIKELY (!channel_ptr) {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    ActionType action_type = ActionType::kUnknownAction;
    const auto action_iter = wrapper_file->channel_action_map.find(static_cast<int>(channel_id));

    if (action_iter != wrapper_file->channel_action_map.end()) {
      action_type = action_iter->second;
    }

    wrapper_file->channel_specs.emplace_back(
        VCAPWrapperFile::ChannelSpec{static_cast<int>(channel_id), channel_ptr->topic, action_type});
  }

  impl_->info.has_idx_elapsed = false;
  impl_->info.has_idx_url = false;

  impl_->info.has_completed = wrapper_file->has_completed;

  return true;
}

bool VCAPReader::open(const std::string& path) {
  auto to_open = [this](VCAPWrapperFile& wrapper_file) -> bool {
    mcap::Status status;

    wrapper_file.reader = std::make_unique<mcap::McapReader>();

    if (impl_->read_only) {
      auto mmap = MmapReadable::open(wrapper_file.path);

      if (mmap) {
        wrapper_file.mmap_input = std::move(mmap);
        status = wrapper_file.reader->open(*wrapper_file.mmap_input);
      }
    }

    if (!wrapper_file.mmap_input) {
#ifdef _WIN32
      const std::filesystem::path file_path(Helpers::string_to_wstring(wrapper_file.path));
      wrapper_file.input = std::make_unique<std::ifstream>(file_path, std::ios::binary);
      status = wrapper_file.input->is_open() ? wrapper_file.reader->open(*wrapper_file.input)
                                             : mcap::Status{mcap::StatusCode::OpenFailed, wrapper_file.path};
#else
      status = wrapper_file.reader->open(wrapper_file.path);
#endif
    }

    if VUNLIKELY (!status.ok()) {
      CLOG_F("VCAPReader: Failed to open vcap, error = %s.", status.message.c_str());
      wrapper_file.reader.reset();      // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      wrapper_file.mmap_input.reset();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return false;                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if VUNLIKELY (!prepare_file(&wrapper_file)) {
      wrapper_file.reader->close();     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      wrapper_file.reader.reset();      // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      wrapper_file.mmap_input.reset();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return false;                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    return true;
  };

  impl_->path = path;

  impl_->total_has_completed = true;

  try {
#ifdef _WIN32
    std::filesystem::path file_path(Helpers::string_to_wstring(path));

    impl_->info.file_name = Helpers::path_to_string(file_path.filename());

    impl_->info.file_size = 0;

    std::string suffix = Helpers::path_to_string(file_path.extension());
#else
    std::filesystem::path file_path(path);

    impl_->info.file_name = file_path.filename().string();

    impl_->info.file_size = 0;

    std::string suffix = file_path.extension().string();
#endif

    std::error_code exists_ec;

    if VUNLIKELY (!std::filesystem::exists(file_path, exists_ec)) {
      CLOG_F("VCAPReader: Mcap [%s] does not exist.", path.c_str());
      return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    std::filesystem::path parent_path;

    try {
      parent_path = file_path.parent_path();
    } catch (std::filesystem::filesystem_error&) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

    std::transform(suffix.begin(), suffix.end(), suffix.begin(), [](unsigned char c) { return std::tolower(c); });

    if (suffix == ".vcapx") {
      try {
        int64_t blank_duration = -1;

        nlohmann::ordered_json root_json;

        {
          std::ifstream filex(file_path);

          filex >> root_json;

          filex.close();
        }

        static const nlohmann::ordered_json kNullJson;
        const auto urls_iter = root_json.find("VLinkUrls");
        const auto files_iter = root_json.find("VLinkFiles");
        const auto& urls_json = urls_iter != root_json.end() ? *urls_iter : kNullJson;
        const auto& files_json = files_iter != root_json.end() ? *files_iter : kNullJson;
        auto& header_json = root_json.at("VLinkHeader");

        if (header_json.contains("start_timestamp")) {
          impl_->total_start_timestamp_ms = header_json["start_timestamp"];

          if VUNLIKELY (static_cast<uint64_t>(impl_->total_start_timestamp_ms) > mcap::MaxTime / 1'000'000U) {
            impl_->total_start_timestamp_ms = -1;
            invalidate_start_timestamp(impl_->info);

            if (impl_->read_only) {
              VLOG_E("VCAPReader: Invalid start_timestamp.");
            }
          }
        }

        impl_->info.file_size = 0;

        int file_index = 0;

        if (!files_json.empty()) {
          impl_->file_list.reserve(files_json.size());

          impl_->info.has_idx_elapsed = true;
          impl_->info.has_idx_url = true;
          impl_->info.has_schema = false;
        } else {
          impl_->info.has_idx_elapsed = false;
          impl_->info.has_idx_url = false;
          impl_->info.has_schema = false;
        }

        std::filesystem::path file_db;
        std::string file_db_str;

        for (const auto& file_info : files_json) {
          if VUNLIKELY (!file_info.is_string()) {
            VLOG_F("VCAPReader: Invalid file entry in vcapx.");
            return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          const std::string file_name = file_info.get<std::string>();
#ifdef _WIN32
          const std::filesystem::path entry_path(Helpers::string_to_wstring(file_name));
#else
          const std::filesystem::path entry_path(file_name);
#endif

          if VUNLIKELY (entry_path.empty() || entry_path != entry_path.filename() || entry_path == "." ||
                        entry_path == "..") {
            CLOG_F("VCAPReader: Unsafe vcap segment path [%s].", file_name.c_str());
            return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          if (parent_path.empty()) {
            file_db = entry_path;
          } else {
            file_db = parent_path / entry_path;
          }

          file_db_str = Helpers::path_to_string(file_db);

          std::error_code db_exists_ec;

          if VUNLIKELY (!std::filesystem::exists(file_db, db_exists_ec)) {
            CLOG_F("VCAPReader: Mcap [%s] does not exist.", file_db_str.c_str());
            return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          VCAPWrapperFile wrapper_file;
          wrapper_file.path = file_db_str;
          wrapper_file.index = file_index;

          if VUNLIKELY (!to_open(wrapper_file)) {
            CLOG_W("VCAPReader: Skipping invalid vcap [%s].", file_db_str.c_str());  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
            continue;                                                                // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

          if (!wrapper_file.has_idx_elapsed) {
            impl_->info.has_idx_elapsed = false;
          }

          if (!wrapper_file.has_idx_url) {
            impl_->info.has_idx_url = false;
          }

          if (wrapper_file.has_schema) {
            impl_->info.has_schema = true;
          }

          std::error_code db_size_ec;
          std::uintmax_t file_size = std::filesystem::file_size(file_db, db_size_ec);

          if VUNLIKELY (db_size_ec) {
            CLOG_W("VCAPReader: file_size failed for [%s]: %s.", file_db_str.c_str(),  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
                   db_size_ec.message().c_str());                                      // LCOV_EXCL_LINE GCOVR_EXCL_LINE
            file_size = 0;                                                             // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          impl_->info.file_size += file_size;

          wrapper_file.begin = impl_->info.blank_duration;
          wrapper_file.end = impl_->info.total_duration;

          if (!wrapper_file.has_completed) {
            impl_->total_has_completed = false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          if (blank_duration < 0 || impl_->info.blank_duration < blank_duration) {
            blank_duration = impl_->info.blank_duration;
          }

          impl_->file_list.emplace_back(std::move(wrapper_file));
          ++file_index;
        }

        impl_->info.split_count = impl_->file_list.size();

        if VUNLIKELY (impl_->file_list.empty()) {
          VLOG_F("VCAPReader: DB list is empty.");
          return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        int version_major = header_json["major"];
        int version_minor = header_json["minor"];
        int version_patch = header_json["patch"];

        impl_->info.version =
            std::to_string(version_major) + "." + std::to_string(version_minor) + "." + std::to_string(version_patch);
        impl_->info.storage_type = "vcap";
        impl_->info.message_count = header_json["count"];
        impl_->info.total_duration = header_json["duration"];
        impl_->info.total_duration /= 1000U;

        if VUNLIKELY (!has_start_timestamp()) {
          impl_->info.total_duration = 0;

          for (const auto& segment : impl_->file_list) {
            impl_->info.total_duration = std::max(impl_->info.total_duration, segment.end);
          }
        }

        impl_->info.time_accuracy = header_json["accuracy"];
        impl_->info.compression_type = header_json["compress"];
        impl_->info.process_name = header_json["process"];
        impl_->info.date_time = header_json["date"];
        impl_->info.start_timestamp = has_start_timestamp() ? impl_->total_start_timestamp_ms : 0;

        if (header_json.contains("tag")) {
          impl_->info.tag_name = header_json["tag"];
        } else {
          impl_->info.tag_name = "Empty";
        }

        if (header_json.contains("complete")) {
          impl_->info.has_completed = header_json["complete"];
        } else {
          impl_->info.has_completed = true;
        }

        if (!impl_->info.has_completed) {
          impl_->total_has_completed = false;
        } else if (!impl_->total_has_completed) {
          impl_->info.has_completed = false;
        }

        if (header_json.contains("timezone")) {
          impl_->info.timezone = header_json["timezone"];
        } else {
          impl_->info.timezone = 480;
        }

        if (header_json.contains("split_by_size")) {
          impl_->info.split_by_size = header_json["split_by_size"];
        }

        if (header_json.contains("split_by_time")) {
          impl_->info.split_by_time = header_json["split_by_time"];
        }

        impl_->info.blank_duration = blank_duration;

        if VUNLIKELY (impl_->info.time_accuracy != "MicroSecond") {
          VLOG_F("VCAPReader: MCAP accuracy is not supported.");
          return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        impl_->info.url_metas.clear();
        impl_->info.url_metas.reserve(urls_json.size());

        impl_->info.total_raw_size = 0;

        for (const auto& url_info : urls_json) {
          Info::UrlMeta url_meta;

          url_meta.valid = true;
          url_meta.index = url_info["index"];
          url_meta.url = url_info["url"];
          url_meta.url_type = url_info["type"];

          if (url_info.contains("action")) {
            url_meta.action_type = convert_action(url_info["action"].get<std::string>());
          }

          url_meta.ser_type = url_info["ser"];

          if (url_info.contains("encoding")) {
            url_meta.schema_type = SchemaData::resolve_type(
                SchemaData::convert_encoding(url_info["encoding"].get<std::string>()), url_meta.ser_type);
          } else {
            url_meta.schema_type = SchemaType::kUnknown;
          }

          url_meta.count = url_info["count"];
          url_meta.loss = url_info["loss"];

          if (url_info.contains("size")) {
            url_meta.size = url_info["size"];
          }

          if (url_info.contains("freq")) {
            url_meta.freq = url_info["freq"];
          }

          impl_->info.total_raw_size += url_meta.size;

          impl_->info.url_metas.emplace_back(std::move(url_meta));
        }
      } catch (nlohmann::ordered_json::exception& e) {
        VLOG_F("VCAPReader: JSON parse error, ", e.what(), ".");
        return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }
    } else {
      VCAPWrapperFile wrapper_file;
      wrapper_file.path = impl_->path;

      if VUNLIKELY (!to_open(wrapper_file)) {
        CLOG_F("VCAPReader: Failed to prepare vcap [%s].", path.c_str());  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        return false;                                                      // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      impl_->info.file_size = 0;

      std::error_code single_size_ec;
      std::uintmax_t file_size = std::filesystem::file_size(file_path, single_size_ec);

      if VUNLIKELY (single_size_ec) {
        CLOG_W("VCAPReader: file_size failed for [%s]: %s.", path.c_str(),  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
               single_size_ec.message().c_str());                           // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        file_size = 0;                                                      // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      impl_->info.file_size += file_size;

      wrapper_file.begin = impl_->info.blank_duration;
      wrapper_file.end = impl_->info.total_duration;

      if (!wrapper_file.has_completed) {
        impl_->total_has_completed = false;
      }

      impl_->file_list.emplace_back(std::move(wrapper_file));
    }
  } catch (std::filesystem::filesystem_error& e) {
    VLOG_F("VCAPReader: Filesystem error, ", e.what(), ".");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return false;                                             // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

  return true;
}

void VCAPReader::close() {
  impl_->cursor_iter.reset();
  impl_->cursor_iter_end.reset();
  impl_->cursor_msg_view.reset();
  impl_->cursor_table.clear();
  impl_->cursor_table_gen = 0U;

  for (auto& wrapper_file : impl_->file_list) {
    wrapper_file.msg_view_begin.reset();
    wrapper_file.msg_view_end.reset();
    wrapper_file.msg_view.reset();

    if (wrapper_file.reader) {
      wrapper_file.reader->close();
      wrapper_file.reader.reset();
    }

    wrapper_file.mmap_input.reset();
  }

  impl_->file_list.clear();
}

int VCAPReader::get_reset_index(const Config& config) {
  // LCOV_EXCL_START GCOVR_EXCL_START
  auto status_function = [this](const mcap::Status& status) {
    if (!status.ok()) {
      CLOG_W("VCAPReader: Failed to read message, error = %s.", status.message.c_str());
      set_read_fail(true);
    }
  };
  // LCOV_EXCL_STOP GCOVR_EXCL_STOP

  auto filter_function = [this, &config](std::string_view url) -> bool {
    return match_playback_url_filter(url, config.filter_urls);
  };

  int start_index = -1;

  const auto begin_ms = impl_->begin_time.load(std::memory_order_relaxed);

  mcap::ReadMessageOptions read_options;
  const auto end_time = get_read_end_time(impl_->total_start_timestamp_ms, config.end_time);

  if (!config.filter_urls.empty() || has_playback_url_rules()) {
    read_options.topicFilter = filter_function;
  }

  read_options.readOrder = mcap::ReadMessageOptions::ReadOrder::FileOrder;

  for (auto& wrapper_file : impl_->file_list) {
    mcap::Timestamp start_time = 0;

    if (start_index < 0 && begin_ms <= wrapper_file.end) {
      start_time = get_read_start_time(impl_->total_start_timestamp_ms, begin_ms);
      start_index = wrapper_file.index;
    } else if (start_index < 0 || (config.end_time > 0 && wrapper_file.begin > config.end_time)) {
      wrapper_file.msg_view_begin.reset();
      wrapper_file.msg_view_end.reset();
      wrapper_file.msg_view.reset();
      continue;
    }

    read_options.startingAt(start_time).endingBefore(end_time);
    const auto [start_offset, end_offset] = wrapper_file.reader->byteRange(start_time, end_time);

    wrapper_file.msg_view_begin.reset();
    wrapper_file.msg_view_end.reset();

    // NOLINTNEXTLINE(readability-redundant-smartptr-get)
    wrapper_file.msg_view = std::make_unique<mcap::LinearMessageView>(*wrapper_file.reader.get(), read_options,
                                                                      start_offset, end_offset, status_function);

    if (start_offset == end_offset) {
      wrapper_file.msg_view_begin.emplace(wrapper_file.msg_view->end());  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      wrapper_file.msg_view_end.emplace(wrapper_file.msg_view->end());    // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    } else {
      wrapper_file.msg_view_begin.emplace(wrapper_file.msg_view->begin());
      wrapper_file.msg_view_end.emplace(wrapper_file.msg_view->end());
    }
  }

  return start_index;
}

void VCAPReader::read(uint64_t play_id, int64_t begin_time, double rate) {
  Config config;
  bool is_interrupted = false;
  bool should_finish = false;

  {
    std::unique_lock lock(impl_->mtx);

    if (std::exchange(impl_->stop_pending, false)) {
      lock.unlock();
      notify_finish(true);
      lock.lock();
    }

    if VUNLIKELY (play_id != impl_->play_id) {
      return;
    }

    config = impl_->config;
    is_interrupted = impl_->stop_flag.load(std::memory_order_relaxed);
    impl_->session_active = !is_interrupted;

    std::lock_guard time_lock(impl_->time_mtx);
    impl_->pending_time = is_interrupted ? -1 : begin_time;
    impl_->begin_time.store(begin_time, std::memory_order_relaxed);
    impl_->rate.store(std::isfinite(rate) && rate > 0.0 ? rate : 1.0, std::memory_order_relaxed);
    impl_->real_elapsed.store(BagTimer::to_microseconds(begin_time), std::memory_order_relaxed);
    impl_->no_delay_mode.store(config.force_delay == 0, std::memory_order_relaxed);
    impl_->drive_clock = impl_->drive_requested;
    should_finish = impl_->jump_flag.exchange(false, std::memory_order_relaxed);
  }

  const bool drive_clock = impl_->drive_clock;
  const auto end_us = BagTimer::to_microseconds(config.end_time);

  set_read_fail(false);

  if (!is_interrupted) {
    reset_plugin();
  }

  int loop_times = 0;

  while (!is_interrupted) {
    // prepare
    const auto begin_ms = impl_->begin_time.load(std::memory_order_relaxed);
    const auto begin_us = BagTimer::to_microseconds(begin_ms);
    const auto rate_value = impl_->rate.load(std::memory_order_relaxed);
    const int start_index = get_reset_index(config);
    const bool valid_start = start_index >= 0 && static_cast<size_t>(start_index) < impl_->file_list.size();

    if (drive_clock && valid_start && !read_failed() && !impl_->stop_flag.load(std::memory_order_relaxed) &&
        !impl_->jump_flag.load(std::memory_order_relaxed) && !is_ready_to_quit()) {
      sync_driven_clock_start(impl_->total_start_timestamp_ms, begin_ms, rate_value, config.force_delay >= 0);
    }

    {
      auto callback = std::atomic_load_explicit(&impl_->ready_callback, std::memory_order_acquire);

      if (callback) {
        (*callback)();
      }
    }

    is_interrupted = read_failed();

    if VUNLIKELY (is_interrupted || !valid_start) {
      break;
    }

    {
      std::lock_guard time_lock(impl_->time_mtx);
      impl_->pause_elapsed = 0;
      impl_->resume_us = 0;
      impl_->paused_offset_us = 0.0;
      impl_->real_elapsed.store(begin_us, std::memory_order_relaxed);

      impl_->elapsed_timer.restart(drive_clock);
      impl_->real_timer.restart(drive_clock);

      if (!impl_->jump_flag.load(std::memory_order_relaxed)) {
        impl_->pending_time = -1;
      }
    }

    if (impl_->stop_flag.load(std::memory_order_relaxed) || impl_->jump_flag.load(std::memory_order_relaxed) ||
        is_ready_to_quit()) {
      is_interrupted = true;
      break;
    } else if (impl_->pause_flag.load(std::memory_order_relaxed)) {
      std::unique_lock lock(impl_->mtx);
      do_pause(lock);
      lock.unlock();

      if (!impl_->pause_flag.load(std::memory_order_relaxed) && !impl_->stop_flag.load(std::memory_order_relaxed) &&
          !impl_->jump_flag.load(std::memory_order_relaxed) && !is_ready_to_quit()) {
        update_status(kPlaying);
      }
    } else {
      update_status(kPlaying);
    }

    auto anchor_us = begin_us;
    int64_t timestamp = 0;
    int64_t last_timestamp = 0;
    int64_t max_timestamp = -1;

    // process files
    for (int index = start_index; index < static_cast<int>(impl_->file_list.size()); ++index) {
      impl_->split_index.store(index, std::memory_order_relaxed);

      auto& wrapper_file = impl_->file_list.at(impl_->split_index.load(std::memory_order_relaxed));

      if VUNLIKELY (!wrapper_file.reader) {
        VLOG_W("VCAPReader: Target vcap reader is empty.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        is_interrupted = true;
        break;
      }

      if (!wrapper_file.msg_view_begin.has_value() || !wrapper_file.msg_view_end.has_value()) {
        continue;
      }

      // process datas
      const bool has_delay = config.force_delay != 0;
      PlaybackSnapshot playback_snapshot;
      PlaybackTable playback_table;
      build_playback_table(Impl::collect_url_specs(wrapper_file), config.filter_urls, playback_table,
                           &playback_snapshot);
      const PlaybackMeta* last_meta = nullptr;

      Frame frame;
      auto iter = std::move(wrapper_file.msg_view_begin).value();    // NOLINT(bugprone-unchecked-optional-access)
      auto iter_end = std::move(wrapper_file.msg_view_end).value();  // NOLINT(bugprone-unchecked-optional-access)

      for (; iter != iter_end; ++iter) {
        if VUNLIKELY (read_failed()) {
          is_interrupted = true;
          break;
        }

        const auto& message = iter->message;
        timestamp = static_cast<int64_t>(message.logTime / 1000U) - impl_->total_start_timestamp_ms * 1000;

        if VUNLIKELY (last_timestamp > timestamp + 10'000U) {
          VLOG_W("VCAPReader: The vcap timestamp is incorrect.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        last_timestamp = timestamp;

        if VUNLIKELY (timestamp < begin_us) {
          continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        if VUNLIKELY (end_us > 0 && timestamp > end_us) {
          if (impl_->stop_flag.load(std::memory_order_relaxed) || impl_->jump_flag.load(std::memory_order_relaxed) ||
              is_ready_to_quit()) {
            is_interrupted = true;
            break;
          }

          continue;
        }

        if VUNLIKELY (message.dataSize > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          CLOG_W("VCAPReader: Message data size is too large to address, size = %" PRIu64 ".",
                 static_cast<uint64_t>(message.dataSize));
          continue;
        }
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP

        const auto* data = reinterpret_cast<const uint8_t*>(message.data);
        const auto size = static_cast<size_t>(message.dataSize);

        if VUNLIKELY (playback_state_generation() != playback_snapshot.generation) {
          build_playback_table(Impl::collect_url_specs(wrapper_file), config.filter_urls, playback_table,
                               &playback_snapshot);
          last_meta = nullptr;
        }

        const int channel_id = static_cast<int>(message.channelId);
        const auto* meta = playback_table.find(channel_id);
        const auto passes_filter = [this, &meta, &iter, &config]() {
          return meta ? meta->passes_filter : match_playback_url_filter(iter->channel->topic, config.filter_urls);
        };

        if VUNLIKELY (!passes_filter()) {
          continue;
        }

        int64_t played_us = 0;
        int64_t target_us = 0;
        int64_t delay_us = 0;

        if (has_delay) {
          played_us = impl_->elapsed_timer.get();

          if (config.force_delay > 0) {
            delay_us = BagTimer::to_microseconds(config.force_delay);
          } else {
            target_us = BagTimer::clamp_time(std::max<int64_t>(timestamp - anchor_us, 0) / rate_value);
            delay_us = target_us - (played_us - impl_->pause_elapsed);
          }
        }

        if (delay_us > 0 || impl_->pause_flag.load(std::memory_order_relaxed)) {
          playback_snapshot.release_callbacks();
          std::unique_lock lock(impl_->mtx);
          int64_t remain_us = 0;

          if VLIKELY (delay_us > 0) {
            remain_us = impl_->elapsed_timer.wait(impl_->cv, lock, played_us, delay_us, impl_->pause_flag, [this]() {
              return impl_->stop_flag.load(std::memory_order_relaxed) ||
                     impl_->jump_flag.load(std::memory_order_relaxed) || is_ready_to_quit();
            });
          }

          if VUNLIKELY (impl_->pause_flag.load(std::memory_order_relaxed)) {
            do_pause(lock, remain_us);

            if (impl_->pause_next_flag.load(std::memory_order_relaxed) &&
                !impl_->jump_flag.load(std::memory_order_relaxed)) {
              const auto now_us = impl_->elapsed_timer.get();

              if (target_us > now_us - impl_->pause_elapsed) {
                anchor_us = timestamp;
                impl_->pause_elapsed = now_us;
              }

              impl_->pause_next_flag.store(false, std::memory_order_relaxed);
            }
          }
        }

        if VUNLIKELY (impl_->stop_flag.load(std::memory_order_relaxed) ||
                      impl_->jump_flag.load(std::memory_order_relaxed) || is_ready_to_quit()) {
          is_interrupted = true;
          break;
        }

        if VUNLIKELY (!playback_snapshot.callbacks_loaded && !refresh_playback_callbacks(playback_snapshot)) {
          build_playback_table(Impl::collect_url_specs(wrapper_file), config.filter_urls, playback_table,
                               &playback_snapshot);
          last_meta = nullptr;
          meta = playback_table.find(channel_id);

          if VUNLIKELY (!passes_filter()) {
            continue;
          }
        }

        if (has_delay) {
          std::lock_guard time_lock(impl_->time_mtx);
          impl_->paused_offset_us = 0.0;
          impl_->real_timer.restart(drive_clock);
          impl_->real_elapsed.store(timestamp, std::memory_order_relaxed);
        } else {
          impl_->real_elapsed.store(timestamp, std::memory_order_relaxed);
        }

        if VUNLIKELY (drive_clock) {
          sync_driven_clock_frame(impl_->total_start_timestamp_ms, timestamp);
        }

        max_timestamp = std::max(max_timestamp, timestamp);

        if VLIKELY (meta != nullptr) {
          if VUNLIKELY (!playback_snapshot.output_callback && !playback_snapshot.plugin_interface) {
            continue;
          }

          if (meta != last_meta) {
            frame.url = meta->raw_url;
            frame.ser_type = meta->ser_type;
            frame.schema_type = meta->schema_type;
            last_meta = meta;
          }

          frame.timestamp = timestamp;
          frame.action_type = meta->action_type;
          frame.data = Bytes::shallow_copy(data, size);

          if VLIKELY (playback_snapshot.output_callback) {
            (*playback_snapshot.output_callback)(frame);
          } else {
            playback_snapshot.plugin_interface->on_read(frame);
          }
        } else {
          // LCOV_EXCL_START GCOVR_EXCL_START
          ActionType action_type = ActionType::kUnknownAction;
          auto action_iter = wrapper_file.channel_action_map.find(channel_id);

          if (action_iter != wrapper_file.channel_action_map.end()) {
            action_type = action_iter->second;
          }

          frame.timestamp = timestamp;
          frame.url = iter->channel->topic;
          frame.ser_type.clear();
          frame.schema_type = SchemaType::kUnknown;
          frame.action_type = action_type;
          frame.data = Bytes::shallow_copy(data, size);
          last_meta = nullptr;
          BagReader::process_output(frame);
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        }
      }

      playback_snapshot = {};

      if VUNLIKELY (read_failed()) {
        is_interrupted = true;
      }

      if (is_interrupted) {
        break;
      }
    }

    if (is_interrupted || impl_->stop_flag.load(std::memory_order_relaxed) ||
        impl_->jump_flag.load(std::memory_order_relaxed) || is_ready_to_quit()) {
      is_interrupted = true;
      break;
    }

    flush_plugin();

    if VUNLIKELY (read_failed()) {
      is_interrupted = true;
      break;
    }

    update_status(kStopped);

    impl_->begin_time.store(config.begin_time, std::memory_order_relaxed);

    if (config.times > 0 ? ++loop_times >= config.times
                         : max_timestamp < 0 || (config.force_delay < 0 && max_timestamp / 1000 <= config.begin_time)) {
      break;
    }

    is_interrupted = impl_->stop_flag.load(std::memory_order_relaxed) ||
                     impl_->jump_flag.load(std::memory_order_relaxed) || is_ready_to_quit();
  }

  {
    std::lock_guard lock(impl_->mtx);
    const bool stopped = std::exchange(impl_->stop_pending, false);
    is_interrupted = is_interrupted || stopped || is_ready_to_quit();
    should_finish = should_finish && (stopped || !impl_->jump_flag.load(std::memory_order_relaxed) ||
                                      (play_id < impl_->session_start_id && !is_interrupted));
    config.auto_quit = config.auto_quit && play_id == impl_->play_id;

    if (should_finish) {
      impl_->session_active = false;
    } else if (drive_clock) {
      sync_driven_clock_status(kStopped);
    }
  }

  if (should_finish) {
    notify_finish(is_interrupted);
  }

  if (!impl_->jump_flag.load(std::memory_order_relaxed) && config.auto_quit) {
    quit();
  }

  // clean msg_view
  for (auto& wrapper_file : impl_->file_list) {
    wrapper_file.msg_view_begin.reset();
    wrapper_file.msg_view_end.reset();
    wrapper_file.msg_view.reset();
  }
}

}  // namespace vlink
