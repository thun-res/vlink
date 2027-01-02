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

#include "./extension/vdb_reader.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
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

#ifdef VLINK_ENABLE_SQLITE
#include <sqlite3.h>
#endif

namespace vlink {

void sort_bag_url_metas(std::vector<BagReader::Info::UrlMeta>& metas);

[[maybe_unused]] static constexpr int get_column(int column) noexcept { return column; }

[[maybe_unused]] static constexpr size_t kMaxTaskSize = 50000U;

#ifdef VLINK_ENABLE_SQLITE
static constexpr const char* kOrderByElapsed = " ORDER BY elapsed;";

// SqliteStmtFinalizer
struct SqliteStmtFinalizer final {
  void operator()(::sqlite3_stmt* stmt) const noexcept {
    if (stmt) {
      ::sqlite3_finalize(stmt);
    }
  }
};

using SqliteStmtPtr = std::unique_ptr<::sqlite3_stmt, SqliteStmtFinalizer>;

static std::string sqlite_column_text_or_empty(::sqlite3_stmt* stmt, int column) {
  const auto* text = ::sqlite3_column_text(stmt, column);

  if (!text) {
    return {};  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  return {reinterpret_cast<const char*>(text), static_cast<size_t>(::sqlite3_column_bytes(stmt, column))};
}

static bool exec_repair_sql(::sqlite3* db, const char* sql, const char* what) {
  char* err_msg = nullptr;
  const int ret = ::sqlite3_exec(db, sql, nullptr, nullptr, &err_msg);

  if VUNLIKELY (ret != SQLITE_OK) {
    CLOG_W("VDBReader: Failed to %s: %s.", what, err_msg ? err_msg : ::sqlite3_errmsg(db));

    if (err_msg) {
      ::sqlite3_free(err_msg);
    }

    return false;
  }

  return true;
}

static bool repair_bag_metadata(::sqlite3* db, bool* header_completed) {
  static constexpr const char* kCollectStats =
      "CREATE TEMP TABLE _vlink_fix_stats AS SELECT url AS uid, COUNT(*) AS n, MIN(elapsed) AS mn, "
      "MAX(elapsed) AS mx FROM VLinkDatas NOT INDEXED GROUP BY url;";
  static constexpr const char* kRepairUrls =
      "UPDATE VLinkUrls SET count = IFNULL((SELECT n FROM _vlink_fix_stats WHERE uid = VLinkUrls.id), 0), "
      "freq = IFNULL((SELECT CASE WHEN mx > mn THEN n / ((mx - mn) / 1000000.0) ELSE 0 END FROM "
      "_vlink_fix_stats WHERE uid = VLinkUrls.id), 0);";
  static constexpr const char* kRepairHeader =
      "UPDATE VLinkHeader SET count = IFNULL((SELECT SUM(n) FROM _vlink_fix_stats), 0), "
      "duration = IFNULL((SELECT MAX(mx) FROM _vlink_fix_stats), 0), "
      "complete = CASE WHEN (SELECT COUNT(*) FROM _vlink_fix_stats) > 0 THEN 1 ELSE complete END;";
  static constexpr const char* kDropStats = "DROP TABLE IF EXISTS temp._vlink_fix_stats;";

  if (header_completed) {
    *header_completed = false;
  }

  if VUNLIKELY (!exec_repair_sql(db, kDropStats, "drop stale repair table")) {
    return false;
  }

  if VUNLIKELY (!exec_repair_sql(db, "BEGIN IMMEDIATE;", "begin repair transaction")) {
    return false;
  }

  if VUNLIKELY (!exec_repair_sql(db, kCollectStats, "collect repair statistics") ||
                !exec_repair_sql(db, kRepairUrls, "repair url metadata") ||
                !exec_repair_sql(db, kRepairHeader, "repair header metadata")) {
    exec_repair_sql(db, "ROLLBACK;", "rollback repair transaction");
    exec_repair_sql(db, kDropStats, "drop repair table");
    return false;
  }

  if VUNLIKELY (!exec_repair_sql(db, "COMMIT;", "commit repair transaction")) {
    exec_repair_sql(db, "ROLLBACK;", "rollback repair transaction");
    exec_repair_sql(db, kDropStats, "drop repair table");
    return false;
  }

  if VUNLIKELY (!exec_repair_sql(db, kDropStats, "drop repair table")) {
    return false;
  }

  if (header_completed) {
    ::sqlite3_stmt* complete_stmt = nullptr;
    const int ret = ::sqlite3_prepare_v2(db, "SELECT complete FROM VLinkHeader LIMIT 1;", -1, &complete_stmt, nullptr);
    SqliteStmtPtr complete_stmt_guard(complete_stmt);

    if VLIKELY (ret == SQLITE_OK && ::sqlite3_step(complete_stmt) == SQLITE_ROW) {
      *header_completed = (::sqlite3_column_type(complete_stmt, get_column(0)) == SQLITE_INTEGER &&
                           ::sqlite3_column_int64(complete_stmt, get_column(0)) == 1);
    }
  }

  return true;
}
#endif

#ifdef VLINK_ENABLE_SQLITE
// VDBWrapperFile
struct VDBWrapperFile final {
  std::string path;
  ::sqlite3* db{nullptr};
  ::sqlite3_stmt* stmt{nullptr};
  int index{0};
  int64_t begin{0};
  int64_t end{0};
  DenseMap<std::string, int> url_to_id_map;
  DenseMap<int, std::string> id_to_url_map;
  bool has_idx_elapsed{false};
  bool has_idx_url{false};
  bool has_schema{false};
  bool has_completed{false};
  bool header_completed{true};
  bool is_channel_broken{false};

  VDBWrapperFile();

  VDBWrapperFile(const VDBWrapperFile&) = delete;
  VDBWrapperFile& operator=(const VDBWrapperFile&) = delete;

  VDBWrapperFile(VDBWrapperFile&& other) noexcept;

  VDBWrapperFile& operator=(VDBWrapperFile&& other) noexcept;

  ~VDBWrapperFile();
};

VDBWrapperFile::VDBWrapperFile() {
  url_to_id_map.reserve(128);
  id_to_url_map.reserve(128);
}

VDBWrapperFile::VDBWrapperFile(VDBWrapperFile&& other) noexcept
    : path(std::move(other.path)),
      db(other.db),
      stmt(other.stmt),
      index(other.index),
      begin(other.begin),
      end(other.end),
      url_to_id_map(std::move(other.url_to_id_map)),
      id_to_url_map(std::move(other.id_to_url_map)),
      has_idx_elapsed(other.has_idx_elapsed),
      has_idx_url(other.has_idx_url),
      has_schema(other.has_schema),
      has_completed(other.has_completed),
      header_completed(other.header_completed),
      is_channel_broken(other.is_channel_broken) {
  other.db = nullptr;
  other.stmt = nullptr;
}

VDBWrapperFile& VDBWrapperFile::operator=(VDBWrapperFile&& other) noexcept {
  if (this != &other) {
    if (stmt) {
      ::sqlite3_finalize(stmt);
      stmt = nullptr;
    }

    if (db) {
      ::sqlite3_close_v2(db);
      db = nullptr;
    }

    path = std::move(other.path);
    db = other.db;
    stmt = other.stmt;
    index = other.index;
    begin = other.begin;
    end = other.end;
    url_to_id_map = std::move(other.url_to_id_map);
    id_to_url_map = std::move(other.id_to_url_map);
    has_idx_elapsed = other.has_idx_elapsed;
    has_idx_url = other.has_idx_url;
    has_schema = other.has_schema;
    has_completed = other.has_completed;
    header_completed = other.header_completed;
    is_channel_broken = other.is_channel_broken;
    other.db = nullptr;
    other.stmt = nullptr;
  }

  return *this;
}

VDBWrapperFile::~VDBWrapperFile() {
  if (stmt) {
    ::sqlite3_finalize(stmt);
    stmt = nullptr;
  }

  if (db) {
    ::sqlite3_close_v2(db);
    db = nullptr;
  }
}
#endif

// VDBReader::Impl
struct VDBReader::Impl final {  // NOLINT(clang-analyzer-optin.performance.Padding)
  std::atomic<BagReader::Status> status{BagReader::kStopped};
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
  bool enable_compress{false};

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

// database
#ifdef VLINK_ENABLE_SQLITE
  std::vector<VDBWrapperFile> file_list;

  SqliteStmtPtr cursor_stmt;
  int cursor_file_index{0};
  int64_t cursor_begin_us{0};
  int64_t cursor_end_us{0};
  BagReader::Config cursor_config;
  uint64_t cursor_table_gen{0U};
  BagReader::PlaybackTable cursor_table;

  static std::vector<BagReader::PlaybackUrlSpec> collect_url_specs(const VDBWrapperFile& wrapper_file) {
    std::vector<BagReader::PlaybackUrlSpec> specs;
    specs.reserve(wrapper_file.id_to_url_map.size());

    for (const auto& [url_id, url] : wrapper_file.id_to_url_map) {
      specs.emplace_back(BagReader::PlaybackUrlSpec{url_id, &url, ActionType::kUnknownAction});
    }

    return specs;
  }
#endif
};

// VDBReader
VDBReader::VDBReader(const std::string& path, bool read_only, bool try_to_fix)
    : BagReader(path, read_only, try_to_fix), impl_(std::make_unique<Impl>()) {
  set_name("VDBReader");
  register_quit_condition(impl_->mtx, impl_->cv);

  impl_->read_only = read_only;

  if VUNLIKELY (!open(path)) {
    close();
    impl_->info = {};
    invalidate_start_timestamp(impl_->info);
    impl_->total_has_completed = false;
    impl_->total_start_timestamp_ms = 0;
    return;
  }

  if VUNLIKELY (impl_->info.start_timestamp < 0) {
    invalidate_start_timestamp(impl_->info);
    impl_->total_start_timestamp_ms = std::max<int64_t>(0, impl_->total_start_timestamp_ms);
  } else {
    impl_->total_start_timestamp_ms = impl_->info.start_timestamp;
  }

  sort_bag_url_metas(impl_->info.url_metas);
  impl_->raw_url_metas = impl_->info.url_metas;
  rebuild_url_meta_lookup(impl_->info.url_metas);
}

VDBReader::~VDBReader() {
  if (!impl_->stop_flag.load(std::memory_order_relaxed)) {
    do_stop();
  }

  quit(true);
  wait_for_quit();

  detach_plugin();

  close();
}

void VDBReader::bind_bag_interface(const std::shared_ptr<BagPluginInterface>& bag_interface) {
  bind_plugin(bag_interface, impl_->raw_url_metas, &impl_->info.url_metas);
}

void VDBReader::register_status_callback(StatusCallback&& status_callback) {
  auto callback = status_callback ? std::make_shared<StatusCallback>(std::move(status_callback)) : nullptr;
#ifdef __cpp_lib_atomic_shared_ptr
  impl_->status_callback.store(std::move(callback), std::memory_order_release);
#else
  std::atomic_store_explicit(&impl_->status_callback, std::move(callback), std::memory_order_release);
#endif
}

void VDBReader::register_ready_callback(ReadyCallback&& ready_callback) {
  auto callback = ready_callback ? std::make_shared<ReadyCallback>(std::move(ready_callback)) : nullptr;
#ifdef __cpp_lib_atomic_shared_ptr
  impl_->ready_callback.store(std::move(callback), std::memory_order_release);
#else
  std::atomic_store_explicit(&impl_->ready_callback, std::move(callback), std::memory_order_release);
#endif
}

void VDBReader::register_finish_callback(FinishCallback&& finish_callback) {
  auto callback = finish_callback ? std::make_shared<FinishCallback>(std::move(finish_callback)) : nullptr;
#ifdef __cpp_lib_atomic_shared_ptr
  impl_->finish_callback.store(std::move(callback), std::memory_order_release);
#else
  std::atomic_store_explicit(&impl_->finish_callback, std::move(callback), std::memory_order_release);
#endif
}

void VDBReader::register_output_callback(OutputCallback&& output_callback) {
  BagReader::register_output_callback(std::move(output_callback));
}

void VDBReader::play(const Config& config) {
#ifdef VLINK_ENABLE_SQLITE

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
#else
  (void)config;
#endif
}

void VDBReader::stop() { do_stop(); }

void VDBReader::pause() {
#ifdef VLINK_ENABLE_SQLITE
  {
    std::unique_lock lock(impl_->mtx);
    impl_->pause_flag.store(true, std::memory_order_relaxed);
  }

  impl_->cv.notify_one();
#endif
}

void VDBReader::resume() {
#ifdef VLINK_ENABLE_SQLITE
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
#endif
}

void VDBReader::pause_to_next() {
#ifdef VLINK_ENABLE_SQLITE
  {
    std::unique_lock lock(impl_->mtx);

    if (!impl_->pause_flag.load(std::memory_order_relaxed)) {
      return;
    }

    impl_->pause_next_flag.store(true, std::memory_order_relaxed);
  }

  impl_->cv.notify_one();
#endif
}

void VDBReader::jump(int64_t begin_time, double rate, int times, bool force_to_play) {
#ifdef VLINK_ENABLE_SQLITE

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

  for (const auto& wrapper_file : impl_->file_list) {
    if (wrapper_file.db) {
      ::sqlite3_interrupt(wrapper_file.db);
    }
  }

  post_task([this, play_id, begin_time, rate]() { read(play_id, begin_time, rate); });
#else
  (void)begin_time;
  (void)rate;
  (void)times;
  (void)force_to_play;
#endif
}

std::future<bool> VDBReader::check() {
#ifdef VLINK_ENABLE_SQLITE

  if VUNLIKELY (is_busy()) {
    VLOG_W("VDBReader: Is busy.");
  }

  return invoke_task([this]() {
    int ret = 0;

    if (!impl_->total_has_completed) {
      VLOG_W("VDBReader: Incomplete data detected.");
      return false;
    }

    for (auto& wrapper_file : impl_->file_list) {
      if VUNLIKELY (!wrapper_file.db) {
        continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if (wrapper_file.stmt) {
        ::sqlite3_finalize(wrapper_file.stmt);
        wrapper_file.stmt = nullptr;
      }

      ::sqlite3_stmt* integrity_stmt = nullptr;
      ret = ::sqlite3_prepare_v2(wrapper_file.db, "PRAGMA integrity_check;", -1, &integrity_stmt, nullptr);
      SqliteStmtPtr integrity_stmt_guard(integrity_stmt);

      if VUNLIKELY (is_ready_to_quit()) {
        return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      } else if VUNLIKELY (ret != SQLITE_OK) {
        CLOG_W("Failed to prepare integrity check: %s.",  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
               ::sqlite3_errmsg(wrapper_file.db));        // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        return false;                                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      bool has_integrity_result = false;
      int step_ret = SQLITE_OK;
      for (;;) {
        step_ret = ::sqlite3_step(integrity_stmt);

        if (step_ret != SQLITE_ROW) {
          break;
        }

        has_integrity_result = true;
        const auto integrity_result = sqlite_column_text_or_empty(integrity_stmt, get_column(0));

        if VUNLIKELY (integrity_result != "ok") {
          CLOG_W("Failed integrity check: %s.", integrity_result.c_str());  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          return false;                                                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }
      }

      if VUNLIKELY (step_ret != SQLITE_DONE || !has_integrity_result) {
        CLOG_W("Failed to read integrity check: %s.",  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
               ::sqlite3_errmsg(wrapper_file.db));     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        return false;                                  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      integrity_stmt_guard.reset();

      ret = ::sqlite3_prepare_v2(wrapper_file.db, "SELECT * FROM VLinkDatas;", -1, &wrapper_file.stmt, nullptr);

      if VUNLIKELY (is_ready_to_quit()) {
        return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      } else if VUNLIKELY (ret != SQLITE_OK) {
        CLOG_W("Failed to prepare datas table: %s.",  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
               ::sqlite3_errmsg(wrapper_file.db));    // LCOV_EXCL_LINE GCOVR_EXCL_LINE

        return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      ::sqlite3_step(wrapper_file.stmt);
    }

    bool is_ok = true;

    if VUNLIKELY (impl_->info.total_duration < impl_->info.blank_duration) {
      VLOG_W("VDBReader: Invalid duration, blank=", impl_->info.blank_duration, " total=", impl_->info.total_duration,
             ".");
      is_ok = false;
    }

    if VUNLIKELY (impl_->info.message_count > 0 && impl_->info.url_metas.empty()) {
      VLOG_W("VDBReader: Message count is ", impl_->info.message_count, " but url meta list is empty.");
      is_ok = false;
    }

    size_t total_count = 0;
    size_t total_raw_size = 0;

    for (const auto& url_meta : impl_->info.url_metas) {
      total_count += url_meta.count;
      total_raw_size += url_meta.size;

      if VUNLIKELY (!url_meta.valid) {
        CLOG_W("VDBReader: Invalid url meta detected at index=%d.", url_meta.index);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        is_ok = false;                                                                // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if VUNLIKELY (url_meta.url.empty()) {
        CLOG_W("VDBReader: Empty url detected at index=%d.", url_meta.index);
        is_ok = false;
      }

      if VUNLIKELY (url_meta.url_type.empty()) {
        CLOG_W("VDBReader: Empty url_type detected for url=%s.", url_meta.url.c_str());
        is_ok = false;
      }

      if VUNLIKELY (url_meta.count > 0 && url_meta.ser_type.empty()) {
        CLOG_W("VDBReader: Empty ser_type detected for url=%s.", url_meta.url.c_str());
        is_ok = false;
      }

      if VUNLIKELY (!SchemaData::is_valid_type(url_meta.schema_type)) {
        CLOG_W("VDBReader: Invalid schema_type=%d detected for url=%s.",  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
               static_cast<int>(url_meta.schema_type),                    // LCOV_EXCL_LINE GCOVR_EXCL_LINE
               url_meta.url.c_str());
        is_ok = false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      auto inferred_schema_type = SchemaData::infer_ser_type(url_meta.ser_type);

      if VUNLIKELY (url_meta.schema_type == SchemaType::kUnknown && inferred_schema_type != SchemaType::kUnknown) {
        const auto schema_label = SchemaData::convert_type(inferred_schema_type);
        CLOG_W("VDBReader: Missing schema_type for url=%s, inferred=%.*s.", url_meta.url.c_str(),
               static_cast<int>(schema_label.size()), schema_label.data());
        is_ok = false;
      }

      if VUNLIKELY (!std::isfinite(url_meta.loss) ||
                    (url_meta.loss != -1.0 && (url_meta.loss < 0.0 || url_meta.loss > 1.0))) {
        CLOG_W("VDBReader: Invalid loss=%f detected for url=%s.", url_meta.loss, url_meta.url.c_str());
        is_ok = false;
      }

      if VUNLIKELY (url_meta.freq < 0.0) {
        CLOG_W("VDBReader: Invalid freq=%f detected for url=%s.", url_meta.freq, url_meta.url.c_str());
        is_ok = false;
      }
    }

    if ((!impl_->info.url_metas.empty() || impl_->info.message_count != 0) &&
        total_count != static_cast<size_t>(impl_->info.message_count)) {
      VLOG_W("VDBReader: Message count mismatch, header=", impl_->info.message_count, " metas=", total_count, ".");
      is_ok = false;
    }

    if ((!impl_->info.url_metas.empty() || impl_->info.total_raw_size != 0) &&
        total_raw_size != static_cast<size_t>(impl_->info.total_raw_size)) {
      VLOG_W("VDBReader: Raw size mismatch, header=", impl_->info.total_raw_size,
             " metas=", total_raw_size,  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
             ".");                       // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      is_ok = false;                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    for (const auto& schema_data : detect_schema()) {
      if VUNLIKELY (schema_data.name.empty()) {
        CLOG_W("VDBReader: Empty schema name detected.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        is_ok = false;                                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if VUNLIKELY (schema_data.encoding.empty()) {
        CLOG_W("VDBReader: Empty schema encoding detected for name=%s.", schema_data.name.c_str());
        is_ok = false;
      }

      if VUNLIKELY (!SchemaData::is_valid_type(schema_data.schema_type) ||
                    schema_data.schema_type == SchemaType::kUnknown) {
        CLOG_W("VDBReader: Invalid schema_type=%d detected for schema=%s.", static_cast<int>(schema_data.schema_type),
               schema_data.name.c_str());
        is_ok = false;
      }
    }

    return is_ok;
  });
#else
  return std::future<bool>();
#endif
}

std::future<bool> VDBReader::reindex() {
#ifdef VLINK_ENABLE_SQLITE

  if VUNLIKELY (is_busy()) {
    VLOG_W("VDBReader: Is busy.");
  }

  return invoke_task([this]() {
    int ret = 0;
    char* err_msg = nullptr;

    for (auto& wrapper_file : impl_->file_list) {
      if VUNLIKELY (!wrapper_file.db) {
        continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if (wrapper_file.stmt) {
        ::sqlite3_finalize(wrapper_file.stmt);
        wrapper_file.stmt = nullptr;
      }

      ret = ::sqlite3_exec(wrapper_file.db, "DROP INDEX IF EXISTS idx_elapsed;", nullptr, nullptr, &err_msg);

      if VUNLIKELY (!is_ready_to_quit() && ret != SQLITE_OK) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        CLOG_W("Failed to drop idx_elapsed: %s.", err_msg);

        if (err_msg) {
          ::sqlite3_free(err_msg);
          err_msg = nullptr;
        }

        return false;
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      }

      ret = ::sqlite3_exec(wrapper_file.db, "DROP INDEX IF EXISTS idx_url;", nullptr, nullptr, &err_msg);

      if VUNLIKELY (!is_ready_to_quit() && ret != SQLITE_OK) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        CLOG_W("Failed to drop idx_url: %s.", err_msg);

        if (err_msg) {
          ::sqlite3_free(err_msg);
          err_msg = nullptr;
        }

        return false;
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      }

      ret = ::sqlite3_exec(wrapper_file.db, "DROP INDEX IF EXISTS idx_elapsed_url;", nullptr, nullptr, &err_msg);

      if VUNLIKELY (!is_ready_to_quit() && ret != SQLITE_OK) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        CLOG_W("Failed to drop idx_elapsed_url: %s.", err_msg);

        if (err_msg) {
          ::sqlite3_free(err_msg);
          err_msg = nullptr;
        }

        return false;
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      }

      ret = ::sqlite3_exec(wrapper_file.db, "CREATE INDEX idx_elapsed_url ON VLinkDatas(elapsed, url);", nullptr,
                           nullptr, &err_msg);

      if VUNLIKELY (is_ready_to_quit()) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        if (err_msg) {
          ::sqlite3_free(err_msg);
          err_msg = nullptr;
        }

        return false;
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      } else if VUNLIKELY (ret != SQLITE_OK) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        CLOG_W("Failed to create idx_elapsed_url: %s.", err_msg);

        if (err_msg) {
          ::sqlite3_free(err_msg);
          err_msg = nullptr;
        }

        return false;
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      }

      ret = ::sqlite3_exec(wrapper_file.db, "PRAGMA optimize;", nullptr, nullptr, &err_msg);

      if VUNLIKELY (is_ready_to_quit()) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        if (err_msg) {
          ::sqlite3_free(err_msg);
          err_msg = nullptr;
        }

        return false;
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      } else if VUNLIKELY (ret != SQLITE_OK) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        CLOG_W("Failed to optimize: %s.", err_msg);

        if (err_msg) {
          ::sqlite3_free(err_msg);
          err_msg = nullptr;
        }

        return false;
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      }

      ret = ::sqlite3_prepare_v2(wrapper_file.db, "SELECT * FROM VLinkDatas;", -1, &wrapper_file.stmt, nullptr);

      if VUNLIKELY (is_ready_to_quit()) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        if (err_msg) {
          ::sqlite3_free(err_msg);
          err_msg = nullptr;
        }

        return false;
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      } else if VUNLIKELY (ret != SQLITE_OK) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        CLOG_W("Failed to prepare datas table: %s.", ::sqlite3_errmsg(wrapper_file.db));

        if (err_msg) {
          ::sqlite3_free(err_msg);
          err_msg = nullptr;
        }

        return false;
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      }

      ::sqlite3_step(wrapper_file.stmt);

      if (err_msg) {
        ::sqlite3_free(err_msg);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        err_msg = nullptr;        // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }
    }

    return true;
  });
#else
  return std::future<bool>();
#endif
}

std::future<bool> VDBReader::fix(bool rebuild) {
#ifdef VLINK_ENABLE_SQLITE

  if VUNLIKELY (is_busy()) {
    VLOG_W("VDBReader: Is busy.");
  }

  const bool can_repair_metadata = !impl_->read_only && !is_split_mode();

  if (impl_->read_only) {
    VLOG_W("VDBReader: Read-only reader, metadata repair skipped.");
  } else if (is_split_mode()) {
    VLOG_W("VDBReader: Split bag, metadata repair skipped; the index file is not rewritten.");
  }

  return invoke_task([this, rebuild, can_repair_metadata]() {
    int ret = 0;
    char* err_msg = nullptr;

    for (auto& wrapper_file : impl_->file_list) {
      if VUNLIKELY (!wrapper_file.db) {
        continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if (wrapper_file.stmt) {
        ::sqlite3_finalize(wrapper_file.stmt);
        wrapper_file.stmt = nullptr;
      }

      bool repaired_completed = false;

      if (can_repair_metadata && !repair_bag_metadata(wrapper_file.db, &repaired_completed)) {
        return false;
      }

      if VUNLIKELY (is_ready_to_quit()) {
        return false;
      }

      // opt
      {
        ret = ::sqlite3_exec(wrapper_file.db, "PRAGMA synchronous = OFF;", nullptr, nullptr, &err_msg);

        if VUNLIKELY (!is_ready_to_quit() && ret != SQLITE_OK) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          CLOG_W("Failed to set synchronous: %s.", err_msg);

          if (err_msg) {
            ::sqlite3_free(err_msg);
            err_msg = nullptr;
          }

          return false;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        }

        ret = ::sqlite3_exec(wrapper_file.db, "PRAGMA temp_store = MEMORY;", nullptr, nullptr, &err_msg);

        if VUNLIKELY (!is_ready_to_quit() && ret != SQLITE_OK) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          CLOG_W("Failed to set temp_store: %s.", err_msg);

          if (err_msg) {
            ::sqlite3_free(err_msg);
            err_msg = nullptr;
          }

          return false;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        }

        ret = ::sqlite3_exec(wrapper_file.db, "PRAGMA page_size = 16384;", nullptr, nullptr, &err_msg);

        if VUNLIKELY (!is_ready_to_quit() && ret != SQLITE_OK) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          CLOG_W("Failed to set page_size: %s.", err_msg);

          if (err_msg) {
            ::sqlite3_free(err_msg);
            err_msg = nullptr;
          }

          return false;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        }

        ret = ::sqlite3_exec(wrapper_file.db, "PRAGMA cache_size = 8192;", nullptr, nullptr, &err_msg);

        if VUNLIKELY (!is_ready_to_quit() && ret != SQLITE_OK) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          CLOG_W("Failed to set cache_size: %s.", err_msg);

          if (err_msg) {
            ::sqlite3_free(err_msg);
            err_msg = nullptr;
          }

          return false;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        }

        ret = ::sqlite3_exec(wrapper_file.db, "PRAGMA journal_mode = OFF;", nullptr, nullptr, &err_msg);

        if VUNLIKELY (!is_ready_to_quit() && ret != SQLITE_OK) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          CLOG_W("Failed to restore journal mode: %s.", err_msg);

          if (err_msg) {
            ::sqlite3_free(err_msg);
            err_msg = nullptr;
          }

          return false;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        }

        ret = ::sqlite3_exec(wrapper_file.db, "PRAGMA automatic_index = OFF;", nullptr, nullptr, &err_msg);

        if VUNLIKELY (!is_ready_to_quit() && ret != SQLITE_OK) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          CLOG_W("Failed to set automatic_index: %s.", err_msg);

          if (err_msg) {
            ::sqlite3_free(err_msg);
            err_msg = nullptr;
          }

          return false;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        }

        ret = ::sqlite3_exec(wrapper_file.db, "PRAGMA locking_mode = EXCLUSIVE;", nullptr, nullptr, &err_msg);

        if VUNLIKELY (is_ready_to_quit()) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          if (err_msg) {
            ::sqlite3_free(err_msg);
            err_msg = nullptr;
          }

          return false;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        } else if VUNLIKELY (ret != SQLITE_OK) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          CLOG_W("Failed to set locking_mode: %s.", err_msg);

          if (err_msg) {
            ::sqlite3_free(err_msg);
            err_msg = nullptr;
          }

          return false;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        }
      }

      if (rebuild) {
        ret = ::sqlite3_exec(wrapper_file.db, "VACUUM;", nullptr, nullptr, &err_msg);

        if VUNLIKELY (is_ready_to_quit()) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          if (err_msg) {
            ::sqlite3_free(err_msg);
            err_msg = nullptr;
          }

          return false;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        } else if VUNLIKELY (ret != SQLITE_OK) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          CLOG_W("Failed to vacuum: %s.", err_msg);

          if (err_msg) {
            ::sqlite3_free(err_msg);
            err_msg = nullptr;
          }

          return false;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        }

        ret = ::sqlite3_exec(wrapper_file.db, "DROP INDEX IF EXISTS idx_elapsed;", nullptr, nullptr, &err_msg);

        if VUNLIKELY (!is_ready_to_quit() && ret != SQLITE_OK) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          CLOG_W("Failed to drop idx_elapsed: %s.", err_msg);

          if (err_msg) {
            ::sqlite3_free(err_msg);
            err_msg = nullptr;
          }

          return false;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        }

        ret = ::sqlite3_exec(wrapper_file.db, "DROP INDEX IF EXISTS idx_url;", nullptr, nullptr, &err_msg);

        if VUNLIKELY (!is_ready_to_quit() && ret != SQLITE_OK) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          CLOG_W("Failed to drop idx_url: %s.", err_msg);

          if (err_msg) {
            ::sqlite3_free(err_msg);
            err_msg = nullptr;
          }

          return false;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        }

        ret = ::sqlite3_exec(wrapper_file.db, "DROP INDEX IF EXISTS idx_elapsed_url;", nullptr, nullptr, &err_msg);

        if VUNLIKELY (!is_ready_to_quit() && ret != SQLITE_OK) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          CLOG_W("Failed to drop idx_elapsed_url: %s.", err_msg);

          if (err_msg) {
            ::sqlite3_free(err_msg);
            err_msg = nullptr;
          }

          return false;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        }

        ret = ::sqlite3_exec(wrapper_file.db, "CREATE INDEX idx_elapsed_url ON VLinkDatas(elapsed, url);", nullptr,
                             nullptr, &err_msg);

        if VUNLIKELY (is_ready_to_quit()) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          if (err_msg) {
            ::sqlite3_free(err_msg);
            err_msg = nullptr;
          }

          return false;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        } else if VUNLIKELY (ret != SQLITE_OK) {
          // LCOV_EXCL_START GCOVR_EXCL_START
          CLOG_W("Failed to create idx_elapsed_url: %s.", err_msg);

          if (err_msg) {
            ::sqlite3_free(err_msg);
            err_msg = nullptr;
          }

          return false;
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP
        }
      }

      ret = ::sqlite3_exec(wrapper_file.db, "PRAGMA optimize;", nullptr, nullptr, &err_msg);

      if VUNLIKELY (is_ready_to_quit()) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        if (err_msg) {
          ::sqlite3_free(err_msg);
          err_msg = nullptr;
        }

        return false;
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      } else if VUNLIKELY (ret != SQLITE_OK) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        CLOG_W("Failed to optimize: %s.", err_msg);

        if (err_msg) {
          ::sqlite3_free(err_msg);
          err_msg = nullptr;
        }

        return false;
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      }

      ret = ::sqlite3_prepare_v2(wrapper_file.db, "SELECT * FROM VLinkDatas;", -1, &wrapper_file.stmt, nullptr);

      if VUNLIKELY (is_ready_to_quit()) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        if (err_msg) {
          ::sqlite3_free(err_msg);
          err_msg = nullptr;
        }

        return false;
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      } else if VUNLIKELY (ret != SQLITE_OK) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        CLOG_W("Failed to prepare datas table: %s.", ::sqlite3_errmsg(wrapper_file.db));

        if (err_msg) {
          ::sqlite3_free(err_msg);
          err_msg = nullptr;
        }

        return false;
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      }

      ::sqlite3_step(wrapper_file.stmt);

      if (err_msg) {
        ::sqlite3_free(err_msg);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        err_msg = nullptr;        // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if (can_repair_metadata && repaired_completed) {
        wrapper_file.header_completed = true;
      }
    }

    if (can_repair_metadata) {
      bool all_completed = !impl_->file_list.empty();

      for (const auto& wrapper_file : impl_->file_list) {
        if (!wrapper_file.has_completed || !wrapper_file.header_completed) {
          all_completed = false;
          break;
        }
      }

      impl_->total_has_completed = all_completed;
    }

    return true;
  });
#else
  (void)rebuild;
  return std::future<bool>();
#endif
}

void VDBReader::tag(const std::string& tag_name) {
#ifdef VLINK_ENABLE_SQLITE

  if VUNLIKELY (impl_->read_only) {
    VLOG_W("VDBReader: Read-only mode, cannot set tag.");
    return;
  }

  if VUNLIKELY (is_busy()) {
    VLOG_W("VDBReader: Is busy.");
  }

  post_task([this, tag_name = tag_name]() {
    int ret = 0;
    bool has_updated_db = false;
    std::string update_tag_sql;

    for (auto& wrapper_file : impl_->file_list) {
      if VUNLIKELY (!wrapper_file.db) {
        continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if (wrapper_file.stmt) {
        ::sqlite3_finalize(wrapper_file.stmt);
        wrapper_file.stmt = nullptr;
      }

      update_tag_sql = "ALTER TABLE VLinkHeader ADD COLUMN tag TEXT;";

      ret = sqlite3_exec(wrapper_file.db, update_tag_sql.c_str(), nullptr, nullptr, nullptr);

      (void)ret;

      ::sqlite3_stmt* update_tag_stmt = nullptr;
      ret = ::sqlite3_prepare_v2(wrapper_file.db, "UPDATE VLinkHeader SET tag = ?;", -1, &update_tag_stmt, nullptr);
      SqliteStmtPtr update_tag_stmt_guard(update_tag_stmt);

      if VLIKELY (ret == SQLITE_OK) {
        ret = ::sqlite3_bind_text(update_tag_stmt, 1, tag_name.c_str(), static_cast<int>(tag_name.size()),
                                  SQLITE_TRANSIENT);  // NOLINT(performance-no-int-to-ptr)
      }

      if VLIKELY (ret == SQLITE_OK) {
        ret = ::sqlite3_step(update_tag_stmt);
      }

      if VUNLIKELY (ret != SQLITE_DONE) {
        CLOG_W("Failed to set tag: %s.", ::sqlite3_errmsg(wrapper_file.db));  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        return;                                                               // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      update_tag_stmt_guard.reset();

      ret = ::sqlite3_prepare_v2(wrapper_file.db, "SELECT * FROM VLinkDatas;", -1, &wrapper_file.stmt, nullptr);

      if VUNLIKELY (ret != SQLITE_OK) {
        CLOG_W("Failed to prepare datas table: %s.",  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
               ::sqlite3_errmsg(wrapper_file.db));    // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        return;                                       // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      ret = ::sqlite3_step(wrapper_file.stmt);

      if VUNLIKELY (ret != SQLITE_ROW && ret != SQLITE_DONE) {
        CLOG_W("Failed to step datas table: %s.",   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
               ::sqlite3_errmsg(wrapper_file.db));  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        return;                                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      has_updated_db = true;
    }

    if VUNLIKELY (!has_updated_db) {
      return;
    }

    try {
#ifdef _WIN32
      std::filesystem::path file_path(Helpers::string_to_wstring(impl_->path));
      std::string suffix = Helpers::path_to_string(file_path.extension());
#else
      std::filesystem::path file_path(impl_->path);
      std::string suffix = file_path.extension().string();
#endif

      std::transform(suffix.begin(), suffix.end(), suffix.begin(), [](unsigned char c) { return std::tolower(c); });

      if (suffix == ".vdbx") {
        try {
          nlohmann::ordered_json root_json;

          {
            std::ifstream file(file_path);

            if VUNLIKELY (!file.is_open()) {
              CLOG_W("VDBReader: Failed to open [%s] for reading tag.", impl_->path.c_str());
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
              CLOG_W("VDBReader: Failed to open [%s] for writing tag.", impl_->path.c_str());
              return;
            }

            filex << dumped_json;
            filex.close();

            if VUNLIKELY (!filex) {
              CLOG_W("VDBReader: Failed to write tag to [%s].", impl_->path.c_str());
              return;
            }
          }
        } catch (nlohmann::ordered_json::exception& e) {
          VLOG_W("VDBReader: JSON parse error, ", e.what(), ".");
          return;
        }
      }
    } catch (std::filesystem::filesystem_error& e) {
      VLOG_E("VDBReader: Filesystem error, ", e.what(), ".");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return;                                                  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

    impl_->info.tag_name = tag_name;
  });
#else
  (void)tag_name;
#endif
}

int64_t VDBReader::get_timestamp() const {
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

int64_t VDBReader::get_real_timestamp() const {
  if (impl_->status.load(std::memory_order_relaxed) == kPlaying ||
      impl_->status.load(std::memory_order_relaxed) == kPaused) {
    return impl_->real_elapsed.load(std::memory_order_relaxed) / 1000U;
  } else {
    return 0;
  }
}

VDBReader::Status VDBReader::get_status() const { return impl_->status.load(std::memory_order_relaxed); }

const BagReader::Info& VDBReader::get_info() const { return impl_->info; }

std::vector<SchemaData> VDBReader::detect_schema() {
#ifdef VLINK_ENABLE_SQLITE
  std::vector<SchemaData> schema_list;
  std::unordered_map<std::string, size_t> schema_index_map;

  if (!impl_->info.has_schema) {
    return schema_list;
  }

  schema_index_map.reserve(impl_->info.url_metas.size());

  for (auto& wrapper_file : impl_->file_list) {
    if VUNLIKELY (!wrapper_file.db) {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    ::sqlite3_stmt* schema_stmt = nullptr;

    int ret = ::sqlite3_prepare_v2(wrapper_file.db, "SELECT ser, encoding, data FROM VLinkSchemas;", -1, &schema_stmt,
                                   nullptr);
    SqliteStmtPtr schema_stmt_guard(schema_stmt);

    if VUNLIKELY (ret != SQLITE_OK) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      CLOG_E("Failed to prepare schema table: %s.", ::sqlite3_errmsg(wrapper_file.db));
      return schema_list;
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    }

    const uint8_t* data = nullptr;
    size_t size = 0;

    while (::sqlite3_step(schema_stmt) == SQLITE_ROW) {
      SchemaData schema;
      schema.name = sqlite_column_text_or_empty(schema_stmt, get_column(0));
      schema.encoding = sqlite_column_text_or_empty(schema_stmt, get_column(1));
      schema.schema_type = SchemaData::resolve_type(SchemaType::kUnknown, schema.name, schema.encoding);

      data = static_cast<const uint8_t*>(::sqlite3_column_blob(schema_stmt, get_column(2)));
      size = ::sqlite3_column_bytes(schema_stmt, get_column(2));

      if (!schema.name.empty() && data && size > 0) {
        std::string schema_key = schema.name;
        schema_key.push_back('\x1F');
        schema_key.append(SchemaData::convert_type(schema.schema_type));

        auto schema_index_iter = schema_index_map.find(schema_key);

        if (schema_index_iter == schema_index_map.end()) {
          schema.data = Bytes::deep_copy(data, size);
          schema_index_map.emplace(schema_key, schema_list.size());
          schema_list.emplace_back(std::move(schema));
        } else {
          auto& current_schema = schema_list[schema_index_iter->second];

          if (current_schema.encoding.empty() && !schema.encoding.empty()) {
            current_schema.encoding = schema.encoding;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          if (current_schema.data.empty()) {
            current_schema.data = Bytes::deep_copy(data, size);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }
        }
      }
    }

    schema_stmt_guard.reset();
  }

  return schema_list;
#else
  return std::vector<SchemaData>();
#endif
}

bool VDBReader::is_split_mode() const { return impl_->info.split_count > 0; }

int VDBReader::get_split_index() const { return impl_->split_index.load(std::memory_order_relaxed); }

bool VDBReader::is_jumping() const {
  std::lock_guard lock(impl_->mtx);
  return impl_->jump_flag.load(std::memory_order_relaxed) && impl_->play_id != impl_->session_start_id;
}

size_t VDBReader::get_max_task_count() const { return kMaxTaskSize; }

void VDBReader::on_begin() { MessageLoop::on_begin(); }

void VDBReader::on_end() {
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

bool VDBReader::do_open_cursor(const Config& config) {
#ifdef VLINK_ENABLE_SQLITE
  impl_->cursor_stmt.reset();
  impl_->cursor_table.clear();
  impl_->cursor_table_gen = 0U;
  impl_->cursor_config = config;
  impl_->cursor_begin_us = BagTimer::to_microseconds(config.begin_time);
  impl_->cursor_end_us = BagTimer::to_microseconds(config.end_time);
  impl_->cursor_file_index = 0;

  if VUNLIKELY (impl_->file_list.empty()) {
    VLOG_W("VDBReader: Cursor cannot find any data.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return false;                                       // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  return prepare_cursor_stmt(0);
#else
  (void)config;
  return false;
#endif
}

bool VDBReader::do_read_next(Frame& out, bool& is_error) {
#ifdef VLINK_ENABLE_SQLITE
  is_error = false;

  while (true) {
    if VUNLIKELY (!impl_->cursor_stmt) {
      return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    const int step = ::sqlite3_step(impl_->cursor_stmt.get());

    if VLIKELY (step == SQLITE_ROW) {
      const int64_t timestamp = ::sqlite3_column_int64(impl_->cursor_stmt.get(), get_column(0));
      const int url_id = ::sqlite3_column_int(impl_->cursor_stmt.get(), get_column(1));
      auto& wrapper_file = impl_->file_list.at(impl_->cursor_file_index);
      const uint64_t state_gen = playback_state_generation();

      if VUNLIKELY (impl_->cursor_table_gen != state_gen) {
        build_playback_table(Impl::collect_url_specs(wrapper_file), impl_->cursor_config.filter_urls,
                             impl_->cursor_table);
        impl_->cursor_table_gen = state_gen;
      }

      const auto* meta = impl_->cursor_table.find(url_id);

      if VUNLIKELY (meta == nullptr || !meta->passes_filter) {
        continue;
      }

      std::string_view action_str;
      const auto* action_ptr =
          reinterpret_cast<const char*>(::sqlite3_column_text(impl_->cursor_stmt.get(), get_column(2)));

      if VLIKELY (action_ptr != nullptr) {
        action_str = std::string_view(
            action_ptr, static_cast<size_t>(::sqlite3_column_bytes(impl_->cursor_stmt.get(), get_column(2))));
      }

      const auto* data = static_cast<const uint8_t*>(::sqlite3_column_blob(impl_->cursor_stmt.get(), get_column(3)));
      const int size = ::sqlite3_column_bytes(impl_->cursor_stmt.get(), get_column(3));

      out.timestamp = timestamp;
      out.url = meta->resolved_url();
      out.ser_type = meta->ser_type;
      out.schema_type = meta->schema_type;
      out.action_type = convert_action(action_str);

      if VUNLIKELY (impl_->enable_compress && Bytes::is_compress_data(data, size)) {
        out.data = Bytes::uncompress_data(data, size, false);

        if VUNLIKELY (out.data.empty()) {
          CLOG_W("VDBReader: Failed to decompress cursor frame for url=%s.", out.url.c_str());
          is_error = true;
          return false;
        }
      } else {
        out.data = Bytes::shallow_copy(data, size);
      }

      return true;
    } else if (step == SQLITE_DONE) {
      if (impl_->cursor_file_index + 1 < static_cast<int>(impl_->file_list.size())) {
        if VUNLIKELY (!prepare_cursor_stmt(impl_->cursor_file_index + 1)) {
          is_error = true;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          return false;     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        continue;
      }

      return false;
    } else {
      // LCOV_EXCL_START GCOVR_EXCL_START
      CLOG_W("VDBReader: Cursor step failed: %s.", ::sqlite3_errmsg(::sqlite3_db_handle(impl_->cursor_stmt.get())));
      is_error = true;
      return false;
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    }
  }
#else
  (void)out;
  is_error = false;
  return false;
#endif
}

bool VDBReader::prepare_cursor_stmt(int file_index) {
#ifdef VLINK_ENABLE_SQLITE
  impl_->cursor_stmt.reset();
  impl_->cursor_table.clear();
  impl_->cursor_table_gen = 0U;

  if VUNLIKELY (file_index < 0 || file_index >= static_cast<int>(impl_->file_list.size())) {
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  auto& wrapper_file = impl_->file_list.at(file_index);

  if VUNLIKELY (!wrapper_file.db) {
    VLOG_W("VDBReader: Cursor target db is empty.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return false;                                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  std::string where;

  if (!impl_->cursor_config.filter_urls.empty()) {
    std::string id_list = "url IN (";
    bool id_appended = false;

    for (const auto& [url, id] : wrapper_file.url_to_id_map) {
      if (!match_playback_url_filter(url, impl_->cursor_config.filter_urls)) {
        continue;
      }

      id_list.append(std::to_string(id));
      id_list.append(",");
      id_appended = true;
    }

    if (id_appended) {
      id_list.pop_back();
      id_list.append(")");
    } else {
      id_list = "url IN (NULL)";
    }

    where = std::move(id_list);
  }

  if (impl_->cursor_begin_us > 0) {
    if (!where.empty()) {
      where.append(" AND ");
    }

    where.append("elapsed >= ");
    where.append(std::to_string(impl_->cursor_begin_us));
  }

  if (impl_->cursor_end_us > 0) {
    if (!where.empty()) {
      where.append(" AND ");
    }

    where.append("elapsed <= ");
    where.append(std::to_string(impl_->cursor_end_us));
  }

  std::string select_sql = "SELECT elapsed, url, action, data FROM VLinkDatas";

  if (!where.empty()) {
    select_sql.append(" WHERE ");
    select_sql.append(where);
  }

  const bool order_by_elapsed = wrapper_file.has_idx_elapsed;

  select_sql.append(order_by_elapsed ? kOrderByElapsed : " ORDER BY rowid;");

  ::sqlite3_stmt* stmt = nullptr;
  const int ret = ::sqlite3_prepare_v2(wrapper_file.db, select_sql.c_str(), -1, &stmt, nullptr);

  if VUNLIKELY (ret != SQLITE_OK) {
    CLOG_W("VDBReader: Failed to prepare cursor stmt: %s.",  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
           ::sqlite3_errmsg(wrapper_file.db));               // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return false;                                            // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  impl_->cursor_stmt.reset(stmt);
  impl_->cursor_file_index = file_index;

  return true;
#else
  (void)file_index;
  return false;
#endif
}

void VDBReader::update_status(Status status) {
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

void VDBReader::notify_finish(bool is_interrupted) {
  update_status(kStopped);
  auto callback = std::atomic_load_explicit(&impl_->finish_callback, std::memory_order_acquire);

  if (callback) {
    (*callback)(is_interrupted);
  }
}

void VDBReader::do_stop() {
#ifdef VLINK_ENABLE_SQLITE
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

  for (const auto& wrapper_file : impl_->file_list) {
    if (wrapper_file.db) {
      ::sqlite3_interrupt(wrapper_file.db);
    }
  }
#endif
}

void VDBReader::do_pause(std::unique_lock<std::mutex>& lock, int64_t remain_us) {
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

bool VDBReader::prepare_file(void* file) {
#ifdef VLINK_ENABLE_SQLITE
  auto* wrapper_file = static_cast<VDBWrapperFile*>(file);

  wrapper_file->has_completed = true;

  int ret = 0;

  // opt busy_timeout
  ::sqlite3_busy_timeout(wrapper_file->db, 100);

  // prepare header table
  ::sqlite3_stmt* header_stmt = nullptr;
  ret = ::sqlite3_prepare_v2(
      wrapper_file->db,
      "SELECT major, minor, patch, count, duration, accuracy, compress, process, date, tag, complete, timezone, "
      "start_timestamp FROM VLinkHeader LIMIT 1;",
      -1, &header_stmt, nullptr);

  if VUNLIKELY (ret != SQLITE_OK) {
    wrapper_file->has_completed = false;
    CLOG_F("Failed to prepare header table: %s.", ::sqlite3_errmsg(wrapper_file->db));
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  SqliteStmtPtr header_stmt_guard(header_stmt);

  ret = ::sqlite3_step(header_stmt);

  if VUNLIKELY (ret != SQLITE_ROW) {
    wrapper_file->has_completed = false;                                            // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    CLOG_F("Failed to get header table: %s.", ::sqlite3_errmsg(wrapper_file->db));  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return false;                                                                   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  int major = ::sqlite3_column_int(header_stmt, get_column(0));
  int minor = ::sqlite3_column_int(header_stmt, get_column(1));
  int patch = ::sqlite3_column_int(header_stmt, get_column(2));

  if VUNLIKELY (major != VLINK_VERSION_MAJOR) {
    wrapper_file->has_completed = false;                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    VLOG_F("VDBReader: Database version is incompatible.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return false;                                            // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  impl_->info.version = std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
  impl_->info.storage_type = "SQLite3";
  impl_->info.message_count = ::sqlite3_column_int64(header_stmt, get_column(3));
  impl_->info.total_duration = ::sqlite3_column_int64(header_stmt, get_column(4)) / 1000U;
  impl_->info.time_accuracy = sqlite_column_text_or_empty(header_stmt, get_column(5));
  impl_->info.compression_type = sqlite_column_text_or_empty(header_stmt, get_column(6));
  impl_->info.process_name = sqlite_column_text_or_empty(header_stmt, get_column(7));
  impl_->info.date_time = sqlite_column_text_or_empty(header_stmt, get_column(8));

  const char* tag_name_str = reinterpret_cast<const char*>(::sqlite3_column_text(header_stmt, get_column(9)));

  if (tag_name_str) {
    impl_->info.tag_name = tag_name_str;
  } else {
    impl_->info.tag_name = "Empty";
  }

  wrapper_file->header_completed = (::sqlite3_column_type(header_stmt, get_column(10)) == SQLITE_INTEGER &&
                                    ::sqlite3_column_int64(header_stmt, get_column(10)) == 1);
  impl_->info.has_completed = wrapper_file->header_completed;

  impl_->info.timezone = ::sqlite3_column_int(header_stmt, get_column(11));
  impl_->info.start_timestamp = ::sqlite3_column_type(header_stmt, get_column(12)) == SQLITE_INTEGER
                                    ? ::sqlite3_column_int64(header_stmt, get_column(12))
                                    : -1;

  if VUNLIKELY (impl_->info.start_timestamp < 0) {
    wrapper_file->has_completed = false;

    if (impl_->read_only) {
      VLOG_E("VDBReader: Invalid start_timestamp.");
    }
  }

  if (impl_->info.compression_type.empty() || impl_->info.compression_type == "None" ||
      impl_->info.compression_type == "NONE" || impl_->info.compression_type == "none") {
    impl_->enable_compress = false;
  } else {
    impl_->enable_compress = true;
  }

  if VUNLIKELY (impl_->info.time_accuracy != "MicroSecond") {
    wrapper_file->has_completed = false;
    VLOG_F("VDBReader: Database accuracy is not supported.");
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  header_stmt_guard.reset();
  header_stmt = nullptr;

  // prepare schema table
  ::sqlite3_stmt* schema_stmt = nullptr;

  ret = ::sqlite3_prepare_v2(wrapper_file->db,
                             "SELECT 1 FROM sqlite_master WHERE type='table' AND name='VLinkSchemas' LIMIT 1;", -1,
                             &schema_stmt, nullptr);

  if (ret == SQLITE_OK) {
    if (::sqlite3_step(schema_stmt) == SQLITE_ROW) {
      sqlite3_stmt* count_stmt = nullptr;

      ret = ::sqlite3_prepare_v2(wrapper_file->db, "SELECT EXISTS(SELECT 1 FROM VLinkSchemas LIMIT 1);", -1,
                                 &count_stmt, nullptr);

      if (ret == SQLITE_OK) {
        if (::sqlite3_step(count_stmt) == SQLITE_ROW) {
          int exists = ::sqlite3_column_int(count_stmt, 0);

          if (exists) {
            wrapper_file->has_schema = true;
          }
        }
      }

      if VLIKELY (count_stmt) {
        ::sqlite3_finalize(count_stmt);
        count_stmt = nullptr;
      }
    }
  }

  if VLIKELY (schema_stmt) {
    ::sqlite3_finalize(schema_stmt);
    schema_stmt = nullptr;
  }

  // prepare urls table
  ::sqlite3_stmt* urls_stmt = nullptr;
  ret = ::sqlite3_prepare_v2(wrapper_file->db,
                             "SELECT id, url, type, ser, encoding, count, loss, size, freq FROM VLinkUrls;", -1,
                             &urls_stmt, nullptr);

  if VUNLIKELY (ret != SQLITE_OK) {
    wrapper_file->has_completed = false;
    CLOG_F("Failed to prepare urls table: %s.", ::sqlite3_errmsg(wrapper_file->db));
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  impl_->info.url_metas.clear();

  impl_->info.total_raw_size = 0;

  while (::sqlite3_step(urls_stmt) == SQLITE_ROW) {
    Info::UrlMeta url_meta;
    url_meta.valid = true;
    url_meta.index = ::sqlite3_column_int(urls_stmt, get_column(0));
    url_meta.url = sqlite_column_text_or_empty(urls_stmt, get_column(1));
    url_meta.url_type = sqlite_column_text_or_empty(urls_stmt, get_column(2));
    url_meta.ser_type = sqlite_column_text_or_empty(urls_stmt, get_column(3));
    const auto* encoding_label = reinterpret_cast<const char*>(::sqlite3_column_text(urls_stmt, get_column(4)));
    url_meta.schema_type = SchemaData::resolve_type(SchemaData::convert_encoding(encoding_label ? encoding_label : ""),
                                                    url_meta.ser_type);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

    url_meta.count = static_cast<size_t>(::sqlite3_column_int64(urls_stmt, get_column(5)));
    url_meta.loss = ::sqlite3_column_double(urls_stmt, get_column(6));
    url_meta.size = ::sqlite3_column_int64(urls_stmt, get_column(7));
    url_meta.freq = ::sqlite3_column_double(urls_stmt, get_column(8));

    impl_->info.total_raw_size += url_meta.size;

    wrapper_file->id_to_url_map.emplace(url_meta.index, url_meta.url);
    wrapper_file->url_to_id_map.emplace(url_meta.url, url_meta.index);

    impl_->info.url_metas.emplace_back(std::move(url_meta));
  }

  if VLIKELY (urls_stmt) {
    ::sqlite3_finalize(urls_stmt);
    urls_stmt = nullptr;
  }

  // get idx_elapsed
  ::sqlite3_stmt* idx_elapsed_stmt = nullptr;

  ret = ::sqlite3_prepare_v2(
      wrapper_file->db,
      "SELECT 1 FROM sqlite_master WHERE tbl_name='VLinkDatas' AND type='index' AND name='idx_elapsed' LIMIT 1;", -1,
      &idx_elapsed_stmt, nullptr);

  if (ret == SQLITE_OK) {
    if (::sqlite3_step(idx_elapsed_stmt) == SQLITE_ROW) {
      wrapper_file->has_idx_elapsed = true;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }
  }

  if VLIKELY (idx_elapsed_stmt) {
    ::sqlite3_finalize(idx_elapsed_stmt);
    idx_elapsed_stmt = nullptr;
  }

  // get idx_elapsed_url
  ::sqlite3_stmt* idx_elapsed_url_stmt = nullptr;

  ret = ::sqlite3_prepare_v2(
      wrapper_file->db,
      "SELECT 1 FROM sqlite_master WHERE tbl_name='VLinkDatas' AND type='index' AND name='idx_elapsed_url' LIMIT 1;",
      -1, &idx_elapsed_url_stmt, nullptr);

  if (ret == SQLITE_OK) {
    if (::sqlite3_step(idx_elapsed_url_stmt) == SQLITE_ROW) {
      wrapper_file->has_idx_elapsed = true;
      wrapper_file->has_idx_url = true;
    }
  }

  if VLIKELY (idx_elapsed_url_stmt) {
    ::sqlite3_finalize(idx_elapsed_url_stmt);
    idx_elapsed_url_stmt = nullptr;
  }

  impl_->info.has_idx_elapsed = wrapper_file->has_idx_elapsed;
  impl_->info.has_idx_url = wrapper_file->has_idx_url;
  impl_->info.has_schema = wrapper_file->has_schema;

  // prepare datas

  if (wrapper_file->has_idx_elapsed) {
    ret = ::sqlite3_prepare_v2(wrapper_file->db, "SELECT * FROM VLinkDatas ORDER BY elapsed LIMIT 1;", -1,
                               &wrapper_file->stmt, nullptr);
  } else {
    ret = ::sqlite3_prepare_v2(wrapper_file->db, "SELECT * FROM VLinkDatas LIMIT 1;", -1, &wrapper_file->stmt, nullptr);
  }

  if VUNLIKELY (ret != SQLITE_OK) {
    wrapper_file->has_completed = false;
    CLOG_F("Failed to prepare datas table: %s.", ::sqlite3_errmsg(wrapper_file->db));
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  // get blank time
  ::sqlite3_step(wrapper_file->stmt);
  impl_->info.blank_duration = ::sqlite3_column_int64(wrapper_file->stmt, get_column(0)) / 1000U;

  if VUNLIKELY (impl_->info.blank_duration < 0) {
    impl_->info.blank_duration = 0;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if VLIKELY (wrapper_file->stmt) {
    ::sqlite3_finalize(wrapper_file->stmt);
    wrapper_file->stmt = nullptr;
  }

  // update duration

  if (wrapper_file->has_idx_elapsed && impl_->info.has_completed) {
    ret = ::sqlite3_prepare_v2(wrapper_file->db, "SELECT * FROM VLinkDatas ORDER BY elapsed DESC LIMIT 1;", -1,
                               &wrapper_file->stmt, nullptr);

    if VUNLIKELY (ret != SQLITE_OK) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      wrapper_file->has_completed = false;
      CLOG_F("Failed to prepare datas table: %s.", ::sqlite3_errmsg(wrapper_file->db));
      return false;
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    }

    // get duration time
    ::sqlite3_step(wrapper_file->stmt);
    int64_t total_duration = ::sqlite3_column_int64(wrapper_file->stmt, get_column(0)) / 1000U;

    if (total_duration > impl_->info.blank_duration) {
      impl_->info.total_duration = total_duration;
    }

    if VLIKELY (wrapper_file->stmt) {
      ::sqlite3_finalize(wrapper_file->stmt);
      wrapper_file->stmt = nullptr;
    }
  }

  return true;
#else
  (void)file;
  VLOG_F("VDBReader: The compile macro VLINK_ENABLE_SQLITE is not turned on.");
  return false;
#endif
}

bool VDBReader::open(const std::string& path) {
#ifdef VLINK_ENABLE_SQLITE
  auto to_open = [this](VDBWrapperFile& wrapper_file) -> bool {
    if (impl_->read_only) {
      int ret = ::sqlite3_open_v2(wrapper_file.path.c_str(), &wrapper_file.db, SQLITE_OPEN_READONLY, nullptr);

      if VUNLIKELY (ret != SQLITE_OK) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        CLOG_F("Failed to open database [%s].", wrapper_file.path.c_str());

        if (wrapper_file.db) {
          ::sqlite3_close_v2(wrapper_file.db);
          wrapper_file.db = nullptr;
        }

        return false;
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      }

      if constexpr (sizeof(void*) >= 8U) {
        (void)::sqlite3_exec(wrapper_file.db, "PRAGMA mmap_size = 268435456;", nullptr, nullptr, nullptr);
      }
    } else {
      int ret = ::sqlite3_open_v2(wrapper_file.path.c_str(), &wrapper_file.db,
                                  SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);

      if VUNLIKELY (ret != SQLITE_OK) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        CLOG_F("Failed to open database [%s].", wrapper_file.path.c_str());

        if (wrapper_file.db) {
          ::sqlite3_close_v2(wrapper_file.db);
          wrapper_file.db = nullptr;
        }

        return false;
        // LCOV_EXCL_STOP GCOVR_EXCL_STOP
      }
    }

    if VUNLIKELY (!prepare_file(&wrapper_file)) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      if (wrapper_file.stmt) {
        ::sqlite3_finalize(wrapper_file.stmt);
        wrapper_file.stmt = nullptr;
      }

      if (wrapper_file.db) {
        ::sqlite3_close_v2(wrapper_file.db);
        wrapper_file.db = nullptr;
      }

      return false;
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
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

    if VUNLIKELY (!std::filesystem::exists(file_path)) {
      CLOG_F("Database [%s] does not exist.", path.c_str());
      return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    std::filesystem::path parent_path;

    try {
      parent_path = file_path.parent_path();
    } catch (std::filesystem::filesystem_error&) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

    std::transform(suffix.begin(), suffix.end(), suffix.begin(), [](unsigned char c) { return std::tolower(c); });

    if (suffix == ".vdbx") {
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
        bool has_idx_elapsed = !files_json.empty();
        bool has_idx_url = !files_json.empty();
        bool has_schema = false;

        for (const auto& file_info : files_json) {
          if VUNLIKELY (!file_info.is_string()) {
            VLOG_F("VDBReader: Invalid file entry in vdbx.");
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
            CLOG_F("VDBReader: Unsafe vdb segment path [%s].", file_name.c_str());
            return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          if (parent_path.empty()) {
            file_db = entry_path;
          } else {
            file_db = parent_path / entry_path;
          }

          file_db_str = Helpers::path_to_string(file_db);

          if VUNLIKELY (!std::filesystem::exists(file_db)) {
            CLOG_F("Database [%s] does not exist.", file_db_str.c_str());
            return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          VDBWrapperFile wrapper_file;
          wrapper_file.path = file_db_str;
          wrapper_file.index = file_index;

          if VUNLIKELY (!to_open(wrapper_file)) {
            // LCOV_EXCL_START GCOVR_EXCL_START
            CLOG_W("VDBReader: Skipping invalid database [%s].", file_db_str.c_str());
            continue;
          }
          // LCOV_EXCL_STOP GCOVR_EXCL_STOP

          if (!wrapper_file.has_idx_elapsed) {
            has_idx_elapsed = false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          if (!wrapper_file.has_idx_url) {
            has_idx_url = false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          if (wrapper_file.has_schema) {
            has_schema = true;
          }

          std::error_code db_size_ec;
          std::uintmax_t file_size = std::filesystem::file_size(file_db, db_size_ec);

          if VUNLIKELY (db_size_ec) {
            CLOG_W("VDBReader: file_size failed for [%s]: %s.", file_db_str.c_str(),  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
                   db_size_ec.message().c_str());                                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
            file_size = 0;                                                            // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          impl_->info.file_size += file_size;

          if (impl_->file_list.empty() && impl_->info.start_timestamp >= 0) {
            impl_->total_start_timestamp_ms = impl_->info.start_timestamp;
          }

          wrapper_file.begin = impl_->info.blank_duration;
          wrapper_file.end = impl_->info.total_duration;

          if (!wrapper_file.has_completed || !wrapper_file.header_completed) {
            impl_->total_has_completed = false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }

          if (blank_duration < 0 || impl_->info.blank_duration < blank_duration) {
            blank_duration = impl_->info.blank_duration;
          }

          impl_->file_list.emplace_back(std::move(wrapper_file));
          ++file_index;
        }

        impl_->info.has_idx_elapsed = has_idx_elapsed;
        impl_->info.has_idx_url = has_idx_url;
        impl_->info.has_schema = has_schema;
        impl_->info.split_count = impl_->file_list.size();

        if VUNLIKELY (impl_->file_list.empty()) {
          VLOG_F("VDBReader: DB list is empty.");
          return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        auto& header_json = root_json.at("VLinkHeader");

        int version_major = header_json["major"];
        int version_minor = header_json["minor"];
        int version_patch = header_json["patch"];

        impl_->info.version =
            std::to_string(version_major) + "." + std::to_string(version_minor) + "." + std::to_string(version_patch);
        impl_->info.storage_type = "SQLite3";
        impl_->info.message_count = header_json["count"];
        impl_->info.total_duration = header_json["duration"];
        impl_->info.total_duration /= 1000U;
        impl_->info.time_accuracy = header_json["accuracy"];
        impl_->info.compression_type = header_json["compress"];
        impl_->info.process_name = header_json["process"];
        impl_->info.date_time = header_json["date"];

        if (header_json.contains("start_timestamp")) {
          impl_->info.start_timestamp = header_json["start_timestamp"];
        } else if (impl_->total_start_timestamp_ms >= 0) {
          impl_->info.start_timestamp = impl_->total_start_timestamp_ms;
        } else {
          const auto timestamp_ns = Helpers::convert_date_to_timestamp(impl_->info.date_time);
          impl_->info.start_timestamp = timestamp_ns < 0 ? -1 : timestamp_ns / 1'000'000;
        }

        if VUNLIKELY (impl_->info.start_timestamp < 0 && impl_->read_only) {
          VLOG_E("VDBReader: Invalid start_timestamp.");
        }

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

        if (impl_->info.compression_type.empty() || impl_->info.compression_type == "None" ||
            impl_->info.compression_type == "NONE" || impl_->info.compression_type == "none") {
          impl_->enable_compress = false;
        } else {
          impl_->enable_compress = true;
        }

        if VUNLIKELY (impl_->info.time_accuracy != "MicroSecond") {
          VLOG_F("VDBReader: Database accuracy is not supported.");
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
        VLOG_F("VDBReader: JSON parse error, ", e.what(), ".");
        return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }
    } else {
      VDBWrapperFile wrapper_file;
      wrapper_file.path = impl_->path;
      wrapper_file.index = 0;

      if VUNLIKELY (!to_open(wrapper_file)) {
        CLOG_F("VDBReader: Failed to prepare database [%s].", path.c_str());  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        return false;                                                         // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      impl_->info.file_size = 0;

      std::error_code db_size_ec;
      std::uintmax_t file_size = std::filesystem::file_size(file_path, db_size_ec);

      if VUNLIKELY (db_size_ec) {
        CLOG_W("VDBReader: file_size failed for [%s]: %s.", path.c_str(),  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
               db_size_ec.message().c_str());                              // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        file_size = 0;                                                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      impl_->info.file_size += file_size;

      wrapper_file.begin = impl_->info.blank_duration;
      wrapper_file.end = impl_->info.total_duration;

      if (!wrapper_file.has_completed || !wrapper_file.header_completed) {
        impl_->total_has_completed = false;
      }

      impl_->file_list.emplace_back(std::move(wrapper_file));
    }
  } catch (std::filesystem::filesystem_error& e) {
    VLOG_F("VDBReader: Filesystem error, ", e.what(), ".");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return false;                                            // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

  return true;
#else
  (void)path;
  VLOG_F("VDBReader: The compile macro VLINK_ENABLE_SQLITE is not turned on.");
  return false;
#endif
}

void VDBReader::close() {
#ifdef VLINK_ENABLE_SQLITE
  impl_->cursor_stmt.reset();
  impl_->cursor_table.clear();
  impl_->cursor_table_gen = 0U;

  for (auto& wrapper_file : impl_->file_list) {
    if (wrapper_file.stmt) {
      ::sqlite3_finalize(wrapper_file.stmt);
      wrapper_file.stmt = nullptr;
    }

    if (wrapper_file.db) {
      int ret = ::sqlite3_close_v2(wrapper_file.db);

      if VUNLIKELY (ret != SQLITE_OK) {
        CLOG_W("Failed to close database: %s.", ::sqlite3_errmsg(wrapper_file.db));  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      wrapper_file.db = nullptr;
    }
  }

  impl_->file_list.clear();
#endif
}

int VDBReader::get_reset_index(const Config& config) {
#ifdef VLINK_ENABLE_SQLITE
  int start_index = -1;
  const auto begin_time = impl_->begin_time.load(std::memory_order_relaxed);
  std::string select_sql;
  select_sql.reserve(256);

  for (auto& wrapper_file : impl_->file_list) {
    select_sql = "SELECT elapsed, url, action, data FROM VLinkDatas";
    const bool filter_urls = wrapper_file.has_idx_elapsed && wrapper_file.has_idx_url && !config.filter_urls.empty();

    if (filter_urls) {
      select_sql.append(" WHERE url IN (");
      bool id_appended = false;

      for (const auto& [url, id] : wrapper_file.url_to_id_map) {
        if (!match_playback_url_filter(url, config.filter_urls)) {
          continue;
        }

        select_sql.append(std::to_string(id));
        select_sql.push_back(',');
        id_appended = true;
      }

      if (id_appended) {
        select_sql.pop_back();
      } else {
        select_sql.append("NULL");
      }

      select_sql.push_back(')');
    }

    if (start_index < 0 && begin_time <= wrapper_file.end) {
      start_index = wrapper_file.index;

      if (begin_time > 0) {
        select_sql.append(filter_urls ? " AND elapsed >= " : " WHERE elapsed >= ");
        select_sql.append(std::to_string(BagTimer::to_microseconds(begin_time)));
      }
    }

    select_sql.append(wrapper_file.has_idx_elapsed ? kOrderByElapsed : " ORDER BY rowid;");

    if VLIKELY (wrapper_file.stmt) {
      ::sqlite3_finalize(wrapper_file.stmt);
      wrapper_file.stmt = nullptr;
    }

    const int ret = ::sqlite3_prepare_v2(wrapper_file.db, select_sql.c_str(), -1, &wrapper_file.stmt, nullptr);

    if VUNLIKELY (ret != SQLITE_OK) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      CLOG_W("Failed to prepare datas table: %s.", ::sqlite3_errmsg(wrapper_file.db));
      set_read_fail(true);

      start_index = -1;

      break;
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    }

    ::sqlite3_step(wrapper_file.stmt);
    ::sqlite3_reset(wrapper_file.stmt);
  }

  return start_index;
#else
  (void)config;
  return -1;
#endif
}

void VDBReader::read(uint64_t play_id, int64_t begin_time, double rate) {
#ifdef VLINK_ENABLE_SQLITE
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
    int url_id = -1;
    const uint8_t* data = nullptr;
    int size = 0;
    Bytes decompressed_data;

    // process files
    for (int index = start_index; index < static_cast<int>(impl_->file_list.size()); ++index) {
      impl_->split_index.store(index, std::memory_order_relaxed);

      auto& wrapper_file = impl_->file_list.at(impl_->split_index.load(std::memory_order_relaxed));

      if VUNLIKELY (!wrapper_file.db || !wrapper_file.stmt) {
        VLOG_W("VDBReader: Target db or stmt is empty.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        is_interrupted = true;
        break;
      }

      // process datas
      const bool has_delay = config.force_delay != 0;
      const auto url_specs = Impl::collect_url_specs(wrapper_file);
      PlaybackSnapshot playback_snapshot;
      PlaybackTable playback_table;
      build_playback_table(url_specs, config.filter_urls, playback_table, &playback_snapshot);
      const PlaybackMeta* last_meta = nullptr;

      Frame frame;
      int step_ret = SQLITE_DONE;
      bool reached_end_time = false;

      for ([[maybe_unused]] int row = 0; (step_ret = ::sqlite3_step(wrapper_file.stmt)) == SQLITE_ROW; ++row) {
        timestamp = ::sqlite3_column_int64(wrapper_file.stmt, get_column(0));

        if VUNLIKELY (timestamp < last_timestamp &&
                      static_cast<uint64_t>(last_timestamp) - static_cast<uint64_t>(timestamp) > 10'000U) {
          VLOG_W("VDBReader: The database timestamp is incorrect.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        last_timestamp = timestamp;

        if VUNLIKELY (timestamp < begin_us) {
          continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        if VUNLIKELY (end_us > 0 && timestamp > end_us) {
          is_interrupted = impl_->stop_flag.load(std::memory_order_relaxed) ||
                           impl_->jump_flag.load(std::memory_order_relaxed) || is_ready_to_quit();

          if (is_interrupted || wrapper_file.has_idx_elapsed) {
            reached_end_time = !is_interrupted;
            break;
          }

          continue;
        }

        if VUNLIKELY (playback_state_generation() != playback_snapshot.generation) {
          build_playback_table(url_specs, config.filter_urls, playback_table, &playback_snapshot);
          last_meta = nullptr;
        }

        url_id = ::sqlite3_column_int(wrapper_file.stmt, get_column(1));
        const auto* meta = playback_table.find(url_id);

        if VUNLIKELY (meta == nullptr || !meta->passes_filter) {
          continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }

        if VUNLIKELY (impl_->stop_flag.load(std::memory_order_relaxed) ||
                      impl_->jump_flag.load(std::memory_order_relaxed) || is_ready_to_quit()) {
          is_interrupted = true;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          break;
        }

        std::string_view action_str;
        const auto* action_ptr = reinterpret_cast<const char*>(::sqlite3_column_text(wrapper_file.stmt, get_column(2)));

        if VLIKELY (action_ptr != nullptr) {
          action_str = std::string_view(action_ptr,
                                        static_cast<size_t>(::sqlite3_column_bytes(wrapper_file.stmt, get_column(2))));
        }

        data = static_cast<const uint8_t*>(::sqlite3_column_blob(wrapper_file.stmt, get_column(3)));
        size = ::sqlite3_column_bytes(wrapper_file.stmt, get_column(3));

        if VUNLIKELY (impl_->enable_compress && Bytes::is_compress_data(data, size)) {
          decompressed_data = Bytes::uncompress_data(data, size, false);

          if VUNLIKELY (decompressed_data.empty()) {
            CLOG_W("VDBReader: Failed to decompress frame for url=%s.", meta->raw_url.c_str());
            set_read_fail(true);
            is_interrupted = true;
            break;
          }

          data = decompressed_data.data();
          size = static_cast<int>(decompressed_data.size());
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

        if VUNLIKELY (playback_state_generation() != playback_snapshot.generation ||
                      (!playback_snapshot.callbacks_loaded && !refresh_playback_callbacks(playback_snapshot))) {
          build_playback_table(url_specs, config.filter_urls, playback_table, &playback_snapshot);
          last_meta = nullptr;
          meta = playback_table.find(url_id);

          if VUNLIKELY (meta == nullptr || !meta->passes_filter) {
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
        frame.action_type = convert_action(action_str);
        frame.data = Bytes::shallow_copy(data, size);

        if VLIKELY (playback_snapshot.output_callback) {
          (*playback_snapshot.output_callback)(frame);
        } else {
          playback_snapshot.plugin_interface->on_read(frame);
        }
      }

      playback_snapshot = {};

      if VUNLIKELY (!is_interrupted && !reached_end_time && step_ret != SQLITE_DONE) {
        const bool interrupted_by_control =
            step_ret == SQLITE_INTERRUPT && (impl_->stop_flag.load(std::memory_order_relaxed) ||
                                             impl_->jump_flag.load(std::memory_order_relaxed) || is_ready_to_quit());

        if (!interrupted_by_control) {
          CLOG_W("VDBReader: Failed to step datas table (ret=%d): %s.", step_ret, ::sqlite3_errmsg(wrapper_file.db));
          set_read_fail(true);
        }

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
#else
  (void)play_id;
  (void)begin_time;
  (void)rate;
#endif
}

}  // namespace vlink
