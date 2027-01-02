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

// NOLINTBEGIN

#include "./extension/bag_writer.h"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "../common_test.h"
#include "./base/process.h"
#include "./base/utils.h"
#include "./extension/bag_plugin_interface.h"
#include "./extension/bag_processor.h"
#include "./extension/bag_reader.h"
#include "./impl/node_impl.h"

class StubBagWriter : public BagWriter {
 public:
  explicit StubBagWriter(const std::string& path = (std::filesystem::path(Utils::get_tmp_dir()) / "stub.vdb").string(),
                         const BagWriter::Config& config = {})
      : BagWriter(path, config) {}

  explicit StubBagWriter(const BagWriter::Config& config)
      : BagWriter((std::filesystem::path(Utils::get_tmp_dir()) / "stub.vdb").string(), config) {}

  ~StubBagWriter() override = default;

  using BagWriter::detach_plugin;
  using BagWriter::flush_plugin;

  void register_split_callback(SplitCallback&&, bool) override {}

  void register_schema_callback(SchemaCallback&&) override {}

  bool push_schema(const SchemaData&) override {
    ++schema_push_count;
    return true;
  }

  int64_t record(const Frame& frame, int64_t timestamp) override {
    std::lock_guard lock(record_mtx);

    ++record_count;
    last_url = frame.url;
    last_ser_type = frame.ser_type;
    last_schema_type = frame.schema_type;
    last_action_type = frame.action_type;
    last_size = frame.data.size();
    last_timestamp = timestamp;
    recorded_timestamps.push_back(timestamp);
    record_cv.notify_all();

    return timestamp;
  }

  int64_t get_record_timestamp() const override { return 4242; }

  std::mutex record_mtx;
  ConditionVariable record_cv;
  std::vector<int64_t> recorded_timestamps;
  int record_count{0};
  int schema_push_count{0};
  std::string last_url;
  std::string last_ser_type;
  SchemaType last_schema_type{SchemaType::kUnknown};
  ActionType last_action_type{ActionType::kUnknownAction};
  size_t last_size{0};
  int64_t last_timestamp{0};

  bool is_dumping() const override { return false; }

  bool is_split_mode() const override { return false; }

  int get_split_index() const override { return 0; }

  void set_url_loss(const std::string& url, double loss) override { BagWriter::set_url_loss(url, loss); }

  double get_url_loss(const std::string& url) { return url_loss_map_ref().at(url); }

  double get_total_url_loss(const std::string& url) { return total_url_loss_map_ref().at(url); }

  using BagWriter::convert_action;
  using BagWriter::convert_recorded_url;
  using BagWriter::get_default_app_name;
  using BagWriter::get_default_tag_name;
  using BagWriter::get_default_timezone_diff;
  using BagWriter::get_format_date;
  using BagWriter::get_schema_interface;
  using BagWriter::get_url_meta;
  using BagWriter::recorded_urls_for_origin;
  using BagWriter::recover_recorded_url;
};

class RewriteWritePlugin final : public BagPluginInterface {
 public:
  void on_read(const Frame& frame) override { do_callback(frame); }

  void on_write(const Frame& frame) override {
    Frame out;
    out.timestamp = frame.timestamp;
    out.url = "dds://jpeg";
    out.ser_type = "jpeg";
    out.schema_type = SchemaType::kProtobuf;
    out.action_type = frame.action_type;
    out.data = frame.data;

    do_callback(out);
  }

  void flush() override {
    if (on_flush) {
      on_flush();
    }
  }

  MoveFunction<void()> on_flush;
};

class DropWritePlugin final : public BagPluginInterface {
 public:
  void on_read(const Frame& frame) override { do_callback(frame); }

  void on_write(const Frame&) override {}
};

class EmptyUrlWritePlugin final : public BagPluginInterface {
 public:
  void on_read(const Frame& frame) override { do_callback(frame); }

  void on_write(const Frame& frame) override {
    Frame out = frame;
    out.url.clear();
    do_callback(out);
  }
};

class TranscodeWritePlugin final : public BagPluginInterface {
 public:
  void on_read(const Frame& frame) override { do_callback(frame); }

  void on_write(const Frame& frame) override {
    Frame out;
    out.timestamp = frame.timestamp;
    out.url = frame.url;
    out.ser_type = "jpeg";
    out.schema_type = frame.schema_type;
    out.action_type = frame.action_type;
    out.data = Bytes::create(99u);

    do_callback(out);
  }
};

class FanOutWritePlugin final : public BagPluginInterface {
 public:
  void on_read(const Frame& frame) override { do_callback(frame); }

  void on_write(const Frame& frame) override {
    Frame first = frame;
    first.url = "dds://jpeg";
    do_callback(first);

    Frame second = frame;
    second.url = "dds://thumb";
    do_callback(second);
  }
};

class ReorderWritePlugin final : public BagPluginInterface {
 public:
  explicit ReorderWritePlugin(int64_t min_cache_time = 1) : processor_(make_config(min_cache_time)) {
    processor_.register_output_callback([this](const Frame& frame) { do_callback(frame); });
  }

  ~ReorderWritePlugin() override = default;

  void on_read(const Frame& frame) override { do_callback(frame); }

  void on_write(const Frame& frame) override {
    int64_t data_timestamp = 0;
    std::memcpy(&data_timestamp, frame.data.data(), sizeof(int64_t));

    Frame out = frame;
    out.timestamp = data_timestamp;

    processor_.push(data_timestamp, out);
  }

  void flush() override { processor_.flush(); }

 private:
  static BagProcessor::Config make_config(int64_t min_cache_time) {
    BagProcessor::Config config;
    config.min_cache_time = min_cache_time;
    return config;
  }

  BagProcessor processor_;
};

Frame write_frame(const std::string& url, const std::string& ser_type, SchemaType schema_type, ActionType action_type,
                  const Bytes& data, int64_t timestamp = 0) {
  Frame frame;
  frame.timestamp = timestamp;
  frame.url = url;
  frame.ser_type = ser_type;
  frame.schema_type = schema_type;
  frame.action_type = action_type;
  frame.data = data;

  return frame;
}

Bytes timestamp_payload(int64_t timestamp) {
  Bytes payload = Bytes::create(sizeof(timestamp));
  std::memcpy(payload.data(), &timestamp, sizeof(timestamp));
  return payload;
}

SchemaData writer_schema_data(const std::string& name, SchemaType schema_type, const std::string& data) {
  SchemaData schema;
  schema.name = name;
  schema.schema_type = schema_type;
  schema.encoding = std::string(SchemaData::convert_type(schema_type));
  schema.data = Bytes::from_string(data);
  return schema;
}

std::filesystem::path make_writer_tmp_path(const char* suffix) {
  const auto root =
      std::filesystem::path(Utils::get_tmp_dir()) / "vlink-extension-tests" / "bag-writer" / Utils::get_pid_str();
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto dir = root / ("bag_writer_" + Utils::get_pid_str() + "_" + std::to_string(stamp));
  REQUIRE(std::filesystem::create_directories(dir));
  return dir / (std::string("bag") + suffix);
}

struct ScopedWriterPath final {
  explicit ScopedWriterPath(const char* suffix) : path(make_writer_tmp_path(suffix)) {}

  ~ScopedWriterPath() {
    std::error_code ec;
    std::filesystem::remove_all(path.parent_path(), ec);
  }

  std::filesystem::path path;
};

struct ScopedWriterCurrentPath final {
  explicit ScopedWriterCurrentPath(const char* name)
      : old_path(std::filesystem::current_path()),
        path(std::filesystem::path(Utils::get_tmp_dir()) / "vlink-extension-tests" / "bag-writer" /
             Utils::get_pid_str() /
             (std::string(name) + "_" + Utils::get_pid_str() + "_" +
              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    std::filesystem::create_directories(path);
    std::filesystem::current_path(path);
  }

  ~ScopedWriterCurrentPath() {
    std::error_code ec;
    std::filesystem::current_path(old_path, ec);
    std::filesystem::remove_all(path, ec);
  }

  std::filesystem::path old_path;
  std::filesystem::path path;
};

void write_stale_split_manifest(const std::filesystem::path& manifest, const std::string& split_filename) {
  std::ofstream out(manifest, std::ios::binary | std::ios::trunc);
  REQUIRE(out.is_open());
  out << "{\"VLinkFiles\":[\"" << split_filename << "\"]}";
}

class FailingBagWriter final : public StubBagWriter {
 public:
  using StubBagWriter::StubBagWriter;

  int64_t record(const Frame& frame, int64_t timestamp) override {
    (void)StubBagWriter::record(frame, timestamp);
    return -1;
  }
};

std::vector<Frame> read_writer_frames(const std::filesystem::path& path);

uint32_t read_first_vcap_chunk_crc(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  REQUIRE(file.is_open());
  file.seekg(8);

  char opcode = 0;
  while (file.read(&opcode, 1)) {
    std::array<uint8_t, 8> length_bytes{};
    file.read(reinterpret_cast<char*>(length_bytes.data()), length_bytes.size());
    REQUIRE(static_cast<bool>(file));

    uint64_t length = 0;
    for (size_t index = 0; index < length_bytes.size(); ++index) {
      length |= static_cast<uint64_t>(length_bytes[index]) << (index * 8);
    }

    if (static_cast<uint8_t>(opcode) == 0x06) {
      REQUIRE_GE(length, 28);
      file.seekg(24, std::ios::cur);
      std::array<uint8_t, 4> crc_bytes{};
      file.read(reinterpret_cast<char*>(crc_bytes.data()), crc_bytes.size());
      REQUIRE(static_cast<bool>(file));
      return static_cast<uint32_t>(crc_bytes[0]) | (static_cast<uint32_t>(crc_bytes[1]) << 8) |
             (static_cast<uint32_t>(crc_bytes[2]) << 16) | (static_cast<uint32_t>(crc_bytes[3]) << 24);
    }

    file.seekg(static_cast<std::streamoff>(length), std::ios::cur);
  }

  REQUIRE(false);
  return 0;
}

void verify_async_write_failure_latches(const char* suffix) {
  ScopedWriterPath bag(suffix);

  BagWriter::Config config;
  config.compress = BagWriter::kCompressNone;
  config.cache_size = 1;

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);
  REQUIRE(writer->async_run());

  REQUIRE_GE(writer->push(write_frame("dds://failure", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("first"), 1'000)),
             0);
  REQUIRE_GE(writer->push(write_frame("dds://failure", "other_raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("second"), 2'000)),
             0);
  REQUIRE(writer->wait_for_idle(3000));
  CHECK(writer->fail());

  writer->quit();
  REQUIRE(writer->wait_for_quit(3000));
  writer.reset();

  const auto frames = read_writer_frames(bag.path);
  REQUIRE_EQ(frames.size(), 1u);
  CHECK_EQ(frames.front().data.to_string(), "first");
}

std::vector<Frame> read_writer_frames(const std::filesystem::path& path) {
  auto reader = BagReader::create(path.string(), false);
  REQUIRE(reader != nullptr);
  REQUIRE(reader->open_cursor());

  std::vector<Frame> frames;
  Frame frame;
  while (reader->read_next(frame)) {
    frames.emplace_back(frame);
  }

  return frames;
}

void verify_sync_mode_plugin_output_without_writer_loop(const char* suffix) {
  ScopedWriterPath bag(suffix);

  BagWriter::Config config;
  config.sync_mode = true;
  config.compress = BagWriter::kCompressNone;
  config.cache_size = 1;

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);
  writer->bind_bag_interface(std::make_shared<ReorderWritePlugin>(60'000));

  REQUIRE_GE(writer->push(write_frame("dds://late", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      timestamp_payload(100'000'000), 1)),
             0);
  REQUIRE_GE(writer->push(write_frame("dds://early", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      timestamp_payload(1'000'000), 2)),
             0);

  writer->clear_bag_interface();
  writer->close();
  CHECK_FALSE(writer->fail());
  writer.reset();

  const auto frames = read_writer_frames(bag.path);
  REQUIRE_EQ(frames.size(), 2u);
  CHECK_EQ(frames[0].timestamp, 1'000'000);
  CHECK_EQ(frames[1].timestamp, 100'000'000);
}

void verify_persistent_queue_rejects_without_dropping(const char* suffix) {
  ScopedWriterPath bag(suffix);

  BagWriter::Config config;
  config.compress = BagWriter::kCompressNone;
  config.cache_size = 1;
  config.max_task_depth = 1;
  config.max_memory_size = 4;

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);

  REQUIRE_EQ(writer->push(write_frame("dds://queue", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("aa"), 1'000)),
             1'000);
  CHECK_LT(writer->push(write_frame("dds://queue", "raw", SchemaType::kRaw, ActionType::kPublish,
                                    Bytes::from_string("bb"), 2'000)),
           0);

  REQUIRE(writer->async_run());
  REQUIRE(writer->wait_for_idle(3000));

  REQUIRE_EQ(writer->push(write_frame("dds://queue", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("cccc"), 3'000)),
             3'000);
  REQUIRE(writer->wait_for_idle(3000));
  CHECK_FALSE(writer->fail());

  writer->quit();
  REQUIRE(writer->wait_for_quit(3000));
  writer.reset();

  const auto frames = read_writer_frames(bag.path);
  REQUIRE_EQ(frames.size(), 2u);
  CHECK_EQ(frames[0].data.to_string(), "aa");
  CHECK_EQ(frames[1].data.to_string(), "cccc");
}

void verify_vcap_schema_failure_can_retry() {
  ScopedWriterPath bag(".vcap");

  BagWriter::Config config;
  config.sync_mode = true;
  config.compress = BagWriter::kCompressNone;

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);

  bool valid_schema = false;
  writer->register_schema_callback([&valid_schema](const std::string& ser_type, SchemaType) {
    return writer_schema_data(ser_type, valid_schema ? SchemaType::kProtobuf : SchemaType::kFlatbuffers,
                              valid_schema ? "protobuf schema" : "flatbuffers schema");
  });

  CHECK_LT(writer->push(write_frame("dds://schema_retry", "demo.Retry", SchemaType::kProtobuf, ActionType::kPublish,
                                    Bytes::from_string("rejected"), 1'000)),
           0);

  valid_schema = true;
  REQUIRE_EQ(writer->push(write_frame("dds://schema_retry", "demo.Retry", SchemaType::kProtobuf, ActionType::kPublish,
                                      Bytes::from_string("accepted"), 2'000)),
             2'000);
  writer.reset();

  const auto frames = read_writer_frames(bag.path);
  REQUIRE_EQ(frames.size(), 1u);
  CHECK_EQ(frames.front().data.to_string(), "accepted");
}

void verify_relative_vcap_close_survives_chdir() {
  ScopedWriterCurrentPath cwd("relative_vcap_close");
  const auto other_dir = cwd.path / "other";
  std::filesystem::create_directories(other_dir);

  BagWriter::Config config;
  config.sync_mode = true;
  auto writer = BagWriter::create("relative.vcap", config);
  REQUIRE(writer != nullptr);
  REQUIRE_EQ(writer->push(write_frame("dds://relative_close", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("relative"), 1'000)),
             1'000);

  std::filesystem::current_path(other_dir);
  writer->close();
  CHECK_FALSE(writer->fail());
  std::filesystem::current_path(cwd.path);
  writer.reset();

  const auto frames = read_writer_frames(cwd.path / "relative.vcap");
  REQUIRE_EQ(frames.size(), 1u);
  CHECK_EQ(frames.front().data.to_string(), "relative");
}

void verify_relative_split_close_survives_chdir(const char* suffix) {
  ScopedWriterCurrentPath cwd("relative_split_close");
  const auto other_dir = cwd.path / "other";
  const std::string manifest = std::string("relative") + suffix;
  std::filesystem::create_directories(other_dir);

  BagWriter::Config config;
  config.sync_mode = true;
  config.compress = BagWriter::kCompressNone;
  config.split_by_size = 1;

  auto writer = BagWriter::create(manifest, config);
  REQUIRE(writer != nullptr);
  REQUIRE(writer->is_split_mode());
  REQUIRE_EQ(writer->push(write_frame("dds://relative_split_close", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("relative"), 1'000)),
             1'000);

  std::filesystem::current_path(other_dir);
  REQUIRE_EQ(writer->push(write_frame("dds://relative_split_close", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("rotated"), 2'000)),
             2'000);
  writer->close();
  CHECK_FALSE(writer->fail());
  CHECK_FALSE(std::filesystem::exists(other_dir / manifest));

  const std::string suffix_str = suffix;
  const std::string split_suffix = suffix_str == ".vdbx" ? ".vdb" : ".vcap";
  CHECK(std::filesystem::exists(cwd.path / ("relative.1" + split_suffix)));
  CHECK(std::filesystem::exists(cwd.path / ("relative.2" + split_suffix)));
  CHECK_FALSE(std::filesystem::exists(other_dir / ("relative.2" + split_suffix)));

  const auto root = nlohmann::ordered_json::parse(std::ifstream(cwd.path / manifest));
  CHECK(root.at("VLinkHeader").at("complete").get<bool>());
  CHECK_EQ(root.at("VLinkFiles"),
           nlohmann::ordered_json::array({"relative.1" + split_suffix, "relative.2" + split_suffix}));

  writer.reset();
  CHECK_FALSE(std::filesystem::exists(other_dir / manifest));
  std::filesystem::current_path(cwd.path);

  const auto frames = read_writer_frames(manifest);
  REQUIRE_EQ(frames.size(), 2u);
}

Bytes make_unhelpful_compression_payload(size_t size, bool high_ratio) {
  for (uint32_t seed = 1; seed < 128; ++seed) {
    Bytes payload = Bytes::create(size);
    REQUIRE(payload.data() != nullptr);

    uint32_t state = 0x9E3779B9u ^ (seed * 0x85EBCA6Bu);
    for (size_t index = 0; index < payload.size(); ++index) {
      state ^= state << 13U;
      state ^= state >> 17U;
      state ^= state << 5U;
      payload[index] = static_cast<uint8_t>(state >> 24U);
    }

    Bytes compressed = Bytes::compress_data(payload.data(), payload.size(), high_ratio);

    if (compressed.empty() || static_cast<double>(compressed.size()) >= static_cast<double>(payload.size()) * 0.95) {
      return payload;
    }
  }

  FAIL("failed to build deterministic incompressible payload");
  return Bytes{};
}

void verify_async_memory_limit_rejects_before_enqueue(const char* suffix) {
  ScopedWriterPath bag(suffix);

  BagWriter::Config config;
  config.max_memory_size = 0;
  config.max_task_depth = 1;
  config.tag_name = "memory-limit";

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);

  CHECK_LT(writer->push(write_frame("dds://coverage/memory_limit", "raw", SchemaType::kRaw, ActionType::kPublish,
                                    Bytes::from_string("x"))),
           0);

  writer.reset();

  auto frames = read_writer_frames(bag.path);
  CHECK(frames.empty());
}

void verify_real_writer_config_variants(const char* suffix) {
  ScopedWriterPath bag(suffix);

  BagWriter::Config config;
  config.sync_mode = true;
  config.max_task_depth = 0;
  config.cache_size = 0;
  config.start_timestamp = 1'700'000'600'000LL;
  config.tag_name = "config-variants";

  const std::string suffix_str = suffix;

  if (suffix_str == ".vdb") {
    config.wal_mode = true;
    config.optimize_on_exit = true;
  } else {
    config.enable_limit = true;
    config.compress = BagWriter::kCompressZstd;
  }

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);
  CHECK_EQ(writer->get_max_task_count(), static_cast<size_t>(BagWriter::Config().max_task_depth));

  REQUIRE_EQ(writer->push(write_frame("dds://coverage/config", "raw", SchemaType::kRaw, ActionType::kSubscribe,
                                      Bytes::from_string("config"), 1'000)),
             1'000);
  writer->set_url_loss("dds://coverage/config", 0.0);
  writer.reset();

  auto frames = read_writer_frames(bag.path);
  REQUIRE_EQ(frames.size(), 1u);
  CHECK_EQ(frames[0].url, "dds://coverage/config");
  CHECK_EQ(frames[0].action_type, ActionType::kSubscribe);
  CHECK_EQ(frames[0].data.to_string(), "config");
}

void verify_split_manifest_constructor_removes_stale_file(const char* suffix, const char* split_suffix) {
  ScopedWriterPath bag(suffix);
  const std::string stale_name = std::string("obsolete_") + Utils::get_pid_str() + split_suffix;
  const auto stale_path = bag.path.parent_path() / stale_name;

  {
    std::error_code ec;
    std::filesystem::create_directories(stale_path.parent_path(), ec);
    REQUIRE_FALSE(ec);
    std::ofstream stale(stale_path, std::ios::binary | std::ios::trunc);
    REQUIRE(stale.is_open());
    stale << "stale";
  }
  REQUIRE(std::filesystem::exists(stale_path));
  write_stale_split_manifest(bag.path, stale_name);

  BagWriter::Config config;
  config.compress = BagWriter::kCompressNone;
  config.tag_name = "stale-cleanup";

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);
  CHECK(writer->is_split_mode());
  CHECK_FALSE(std::filesystem::exists(stale_path));
  writer.reset();
}

void verify_split_manifest_rejects_unsafe_paths(const char* suffix) {
  ScopedWriterPath scoped(suffix);
  const auto root = scoped.path.parent_path();
  const auto output_dir = root / "output";
  const auto manifest = output_dir / (std::string("bag") + suffix);
  const auto traversal_target = root / "traversal-target";
  const auto absolute_target = root / "absolute-target";
  const auto blocked_directory = output_dir / "blocked-directory";
  const auto blocked_sentinel = blocked_directory / "keep";
  const auto stale_after_blocked = output_dir / "stale-after-blocked";

  std::filesystem::create_directories(output_dir);
  std::filesystem::create_directories(blocked_directory);
  {
    std::ofstream traversal(traversal_target, std::ios::binary | std::ios::trunc);
    std::ofstream absolute(absolute_target, std::ios::binary | std::ios::trunc);
    std::ofstream sentinel(blocked_sentinel, std::ios::binary | std::ios::trunc);
    std::ofstream stale(stale_after_blocked, std::ios::binary | std::ios::trunc);
    REQUIRE(traversal.is_open());
    REQUIRE(absolute.is_open());
    REQUIRE(sentinel.is_open());
    REQUIRE(stale.is_open());
    traversal << "keep";
    absolute << "keep";
    sentinel << "keep";
    stale << "stale";
  }

  nlohmann::ordered_json root_json;
  root_json["VLinkFiles"] =
      nlohmann::ordered_json::array({"../traversal-target", absolute_target.string(), "nested/file", 7,
                                     blocked_directory.filename().string(), stale_after_blocked.filename().string()});
  {
    std::ofstream out(manifest, std::ios::binary | std::ios::trunc);
    REQUIRE(out.is_open());
    out << root_json;
  }

  BagWriter::Config config;
  config.sync_mode = true;
  config.compress = BagWriter::kCompressNone;
  auto writer = BagWriter::create(manifest.string(), config);
  REQUIRE(writer != nullptr);
  CHECK(writer->is_split_mode());
  CHECK(std::filesystem::exists(traversal_target));
  CHECK(std::filesystem::exists(absolute_target));
  CHECK(std::filesystem::exists(blocked_sentinel));
  CHECK_FALSE(std::filesystem::exists(stale_after_blocked));
  REQUIRE_EQ(writer->push(write_frame("dds://coverage/manifest_cleanup", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("usable"), 1'000)),
             1'000);
  writer.reset();
}

void verify_vcap_compression_level_variants() {
  for (int level : {0, 1, 2, 3, 4, 5, 99}) {
    ScopedWriterPath bag(".vcap");

    BagWriter::Config config;
    config.sync_mode = true;
    config.cache_size = 256;
    config.compress = BagWriter::kCompressZstd;
    config.compress_level = level;
    config.tag_name = "compress-level";
    config.start_timestamp = 1'700'000'700'000LL + level;

    auto writer = BagWriter::create(bag.path.string(), config);
    REQUIRE(writer != nullptr);
    REQUIRE_EQ(writer->push(write_frame("dds://coverage/compress_level", "raw", SchemaType::kRaw, ActionType::kPublish,
                                        Bytes::from_string("level-" + std::to_string(level)))),
               0);
    writer.reset();

    auto frames = read_writer_frames(bag.path);
    REQUIRE_EQ(frames.size(), 1u);
    CHECK_EQ(frames[0].data.to_string(), "level-" + std::to_string(level));
  }
}

#ifdef VLINK_TEST_SUPPORT_SQLITE
void verify_vdb_compression_skip_after_repeated_unhelpful_frames() {
  ScopedWriterPath bag(".vdb");

  BagWriter::Config config;
  config.sync_mode = true;
  config.cache_size = 1;
  config.compress = BagWriter::kCompressLzav;
  config.compress_start_size = 1;
  config.compress_level = 5;
  config.tag_name = "vdb-compress-skip";
  config.start_timestamp = 1'700'000'760'000LL;

  Bytes payload = make_unhelpful_compression_payload(4096, config.compress_level > 3);
  Bytes compressed = Bytes::compress_data(payload.data(), payload.size(), config.compress_level > 3);
  const bool compression_is_unhelpful =
      compressed.empty() || static_cast<double>(compressed.size()) >= static_cast<double>(payload.size()) * 0.95;
  REQUIRE(compression_is_unhelpful);

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);

  for (int index = 0; index < 6; ++index) {
    REQUIRE_EQ(writer->push(write_frame("dds://coverage/vdb_compress_skip", "raw", SchemaType::kRaw,
                                        ActionType::kPublish, payload, 1'000 + index)),
               1'000 + index);
  }
  writer.reset();

  auto frames = read_writer_frames(bag.path);
  REQUIRE_EQ(frames.size(), 6u);
  for (const auto& frame : frames) {
    REQUIRE_EQ(frame.data.size(), payload.size());
    CHECK_EQ(std::memcmp(frame.data.data(), payload.data(), payload.size()), 0);
  }
}

void verify_vdb_periodic_metadata_update_branch() {
  ScopedWriterPath bag(".vdb");

  BagWriter::Config config;
  config.sync_mode = true;
  config.cache_size = 1;
  config.compress = BagWriter::kCompressNone;
  config.tag_name = "vdb-periodic-update";
  config.start_timestamp = 1'700'000'765'000LL;

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);

  REQUIRE_EQ(writer->push(write_frame("dds://coverage/vdb_periodic_update", "raw", SchemaType::kRaw,
                                      ActionType::kPublish, Bytes::from_string("first"), 1'000)),
             1'000);
  std::this_thread::sleep_for(1200ms);
  REQUIRE_EQ(writer->push(write_frame("dds://coverage/vdb_periodic_update", "raw", SchemaType::kRaw,
                                      ActionType::kPublish, Bytes::from_string("second"), 2'000)),
             2'000);
  writer.reset();

  auto frames = read_writer_frames(bag.path);
  REQUIRE_EQ(frames.size(), 2u);
  CHECK_EQ(frames[0].data.to_string(), "first");
  CHECK_EQ(frames[1].data.to_string(), "second");
}

void verify_vdb_wal_optimize_and_async_schema_paths() {
  ScopedWriterPath bag(".vdb");

  BagWriter::Config config;
  config.cache_size = 1;
  config.compress = BagWriter::kCompressLzav;
  config.compress_start_size = 1;
  config.compress_level = 4;
  config.wal_mode = true;
  config.optimize_on_exit = true;
  config.tag_name = "wal-optimize";
  config.start_timestamp = 1'700'000'775'000LL;

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);
  REQUIRE(writer->async_run());

  const uint8_t schema_bytes[] = {'a', 's', 'y', 'n', 'c'};
  SchemaData schema;
  schema.name = "demo.AsyncSchema";
  schema.schema_type = SchemaType::kProtobuf;
  schema.encoding = std::string(SchemaData::convert_type(SchemaType::kProtobuf));
  schema.data = Bytes::shallow_copy(schema_bytes, sizeof(schema_bytes));

  CHECK(writer->push_schema(schema));
  REQUIRE(writer->wait_for_idle(3000));

  const std::string payload(512, 'W');
  REQUIRE_GE(writer->push(write_frame("dds://coverage/vdb_wal_async_schema", "demo.AsyncSchema", SchemaType::kProtobuf,
                                      ActionType::kPublish, Bytes::from_string(payload), 1'000)),
             0);
  REQUIRE(writer->wait_for_idle(3000));
  writer.reset();

  auto reader = BagReader::create(bag.path.string(), false);
  REQUIRE(reader != nullptr);
  REQUIRE(reader->async_run());
  CHECK_EQ(reader->get_info().tag_name, "wal-optimize");
  CHECK(reader->get_info().has_completed);
  CHECK(reader->check().get());

  REQUIRE(reader->open_cursor());
  Frame frame;
  REQUIRE(reader->read_next(frame));
  CHECK_EQ(frame.url, "dds://coverage/vdb_wal_async_schema");
  CHECK_EQ(frame.ser_type, "demo.AsyncSchema");
  CHECK_EQ(frame.schema_type, SchemaType::kProtobuf);
  CHECK_EQ(frame.data.to_string(), payload);
  CHECK_FALSE(reader->read_next(frame));
}
#endif

void verify_schema_merge_and_failure_variants(const char* suffix) {
  ScopedWriterPath bag(suffix);

  BagWriter::Config config;
  config.sync_mode = true;
  config.cache_size = 1;
  config.tag_name = "schema-merge";
  config.start_timestamp = 1'700'000'800'000LL;

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);

  SchemaData empty;
  CHECK(writer->push_schema(empty));

  SchemaData placeholder;
  placeholder.name = "demo.Merge";
  placeholder.schema_type = SchemaType::kUnknown;
  CHECK(writer->push_schema(placeholder));

  const uint8_t schema_bytes[] = {'s', 'c', 'h', 'e', 'm', 'a'};
  SchemaData full;
  full.name = "demo.Merge";
  full.schema_type = SchemaType::kProtobuf;
  full.data = Bytes::shallow_copy(schema_bytes, sizeof(schema_bytes));
  CHECK(writer->push_schema(full));

  CHECK(writer->push_schema(full));

  REQUIRE_EQ(writer->push(write_frame("dds://coverage/schema_merge", "demo.Merge", SchemaType::kUnknown,
                                      ActionType::kPublish, Bytes::from_string("schema-merge"), 1'000)),
             1'000);

  SchemaData conflict = full;
  conflict.data = Bytes::from_string("different");
  CHECK_FALSE(writer->push_schema(conflict));

  writer->register_schema_callback([](const std::string& ser_type, SchemaType) {
    return writer_schema_data(ser_type, SchemaType::kFlatbuffers, "flatbuffer schema");
  });

  CHECK_LT(writer->push(write_frame("dds://coverage/schema_mismatch", "demo.Mismatch", SchemaType::kProtobuf,
                                    ActionType::kPublish, Bytes::from_string("mismatch"), 2'000)),
           0);

  writer.reset();

  auto frames = read_writer_frames(bag.path);
  REQUIRE_EQ(frames.size(), 1u);
  CHECK_EQ(frames[0].url, "dds://coverage/schema_merge");
  CHECK_EQ(frames[0].schema_type, SchemaType::kProtobuf);
  CHECK_EQ(frames[0].data.to_string(), "schema-merge");
}

void verify_real_writer_rejects_url_metadata_conflicts(const char* suffix) {
  ScopedWriterPath bag(suffix);

  BagWriter::Config config;
  config.sync_mode = true;
  config.compress = BagWriter::kCompressNone;
  config.tag_name = "metadata-conflict";
  config.start_timestamp = 1'700'001'000'000LL;

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);

  REQUIRE_EQ(writer->push(write_frame("dds://coverage/meta_conflict", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("first"), 1'000)),
             1'000);

  CHECK_LT(writer->push(write_frame("dds://coverage/meta_conflict", "other_raw", SchemaType::kRaw, ActionType::kPublish,
                                    Bytes::from_string("changed-ser"), 2'000)),
           0);

  CHECK_LT(writer->push(write_frame("dds://coverage/meta_conflict", "raw", SchemaType::kProtobuf, ActionType::kPublish,
                                    Bytes::from_string("changed-schema"), 3'000)),
           0);

  writer.reset();
}

void verify_relative_split_writer_paths(const char* suffix, bool split_before) {
  ScopedWriterCurrentPath cwd("relative_split");
  const std::string manifest = std::string("relative") + suffix;
  const std::string suffix_str = suffix;
  const std::string split_suffix = suffix_str == ".vdbx" ? ".vdb" : ".vcap";

  BagWriter::Config config;
  config.sync_mode = true;
  config.compress = BagWriter::kCompressNone;
  config.split_by_size = 0;
  config.split_by_time = 1;
  config.split_name_by_time = true;
  config.tag_name = split_before ? "relative-before" : "relative-after";
  config.start_timestamp = 1'700'000'900'000LL;

  auto writer = BagWriter::create(manifest, config);
  REQUIRE(writer != nullptr);
  REQUIRE(writer->is_split_mode());

  std::vector<std::string> callback_files;
  writer->register_split_callback(
      [&callback_files](int split_index, const std::string& split_filename) {
        CHECK_GE(split_index, 0);
        callback_files.emplace_back(split_filename);
      },
      split_before);

  REQUIRE_EQ(writer->push(write_frame("dds://coverage/relative_split", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("first"), 0)),
             0);
  REQUIRE_EQ(writer->push(write_frame("dds://coverage/relative_split", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("second"), 5'000)),
             5'000);
  writer.reset();

  REQUIRE_EQ(callback_files.size(), split_before ? 1u : 2u);

  for (const auto& file : callback_files) {
    CHECK(std::filesystem::path(file).parent_path().empty());
    CHECK_EQ(std::filesystem::path(file).extension().string(), split_suffix);
    CHECK(std::filesystem::exists(cwd.path / file));
  }

  const auto root = nlohmann::ordered_json::parse(std::ifstream(cwd.path / manifest));
  CHECK(root.at("VLinkHeader").at("complete").get<bool>());
  CHECK_EQ(root.at("VLinkFiles").at(1).get<std::string>(), callback_files.back());

  auto frames = read_writer_frames(manifest);
  REQUIRE_EQ(frames.size(), 2u);
  CHECK_EQ(frames[0].data.to_string(), "first");
  CHECK_EQ(frames[1].data.to_string(), "second");
}

void verify_real_writer_timestamp_and_unknown_action_variants(const char* suffix) {
  ScopedWriterPath bag(suffix);

  BagWriter::Config config;
  config.sync_mode = true;
  config.compress = BagWriter::kCompressNone;
  config.tag_name = "timestamp-variants";
  config.start_timestamp = 1'700'001'100'000LL;

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);

  const int64_t auto_timestamp = writer->push(write_frame("dds://coverage/auto_timestamp", "raw", SchemaType::kRaw,
                                                          ActionType::kPublish, Bytes::from_string("auto"), -1));
  CHECK_GE(auto_timestamp, 0);

  REQUIRE_EQ(writer->push(write_frame("dds://coverage/out_of_order", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("first"), 5'000'000)),
             5'000'000);
  REQUIRE_EQ(writer->push(write_frame("dds://coverage/unknown_action", "raw", SchemaType::kRaw,
                                      ActionType::kUnknownAction, Bytes::from_string("unknown"), 6'000'000)),
             6'000'000);
  REQUIRE_EQ(writer->push(write_frame("dds://coverage/out_of_order", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("second"), 4'999'950)),
             4'999'950);
  writer.reset();

  auto reader = BagReader::create(bag.path.string(), false);
  REQUIRE(reader != nullptr);
  REQUIRE(reader->async_run());
  CHECK(reader->check().get());
  CHECK_EQ(reader->get_info().total_duration, 6'000);

  bool saw_auto_timestamp = false;
  bool saw_unknown_action = false;
  for (const auto& meta : reader->get_info().url_metas) {
    if (meta.url == "dds://coverage/auto_timestamp") {
      saw_auto_timestamp = true;
    } else if (meta.url == "dds://coverage/unknown_action") {
      saw_unknown_action = true;
      CHECK_EQ(meta.url_type, "Unknown");
    }
  }
  CHECK(saw_auto_timestamp);
  CHECK(saw_unknown_action);

  REQUIRE(reader->open_cursor());
  std::vector<Frame> frames;
  Frame frame;
  while (reader->read_next(frame)) {
    frames.emplace_back(frame);
  }

  std::vector<int64_t> out_of_order_timestamps;
  for (const auto& stored_frame : frames) {
    if (stored_frame.url == "dds://coverage/out_of_order") {
      out_of_order_timestamps.emplace_back(stored_frame.timestamp);
    }
  }

  REQUIRE_EQ(out_of_order_timestamps.size(), 2u);
  std::sort(out_of_order_timestamps.begin(), out_of_order_timestamps.end());
  CHECK_EQ(out_of_order_timestamps[0], 4'999'950);
  CHECK_EQ(out_of_order_timestamps[1], 5'000'000);
}

void verify_auto_compression_writer_remains_readable(const char* suffix) {
  ScopedWriterPath bag(suffix);
  const auto path = bag.path.parent_path() / "nested" / bag.path.filename();

  BagWriter::Config config;
  config.sync_mode = true;
  config.compress = BagWriter::kCompressAuto;
  config.compress_start_size = 1;
  config.compress_level = 5;
  config.cache_size = 1;
  config.tag_name = "auto-compress";
  config.ignore_compress_urls.insert("dds://coverage/ignore_compress");

  const Bytes payload = Bytes::from_string(std::string(4096, 'A'));
  auto writer = BagWriter::create(path.string(), config);
  REQUIRE(writer != nullptr);
  REQUIRE_EQ(writer->push(write_frame("dds://coverage/auto_compress", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      payload, 1'000)),
             1'000);
  REQUIRE_EQ(writer->push(write_frame("dds://coverage/ignore_compress", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      payload, 2'000)),
             2'000);
  writer.reset();

  const auto frames = read_writer_frames(path);
  REQUIRE_EQ(frames.size(), 2u);
  CHECK_EQ(frames[0].url, "dds://coverage/auto_compress");
  CHECK_EQ(frames[1].url, "dds://coverage/ignore_compress");
  CHECK(frames[0].data == payload);
  CHECK(frames[1].data == payload);
}

#ifdef VLINK_TEST_SUPPORT_SQLITE
void verify_vdb_compressed_byte_limit_eviction(const char* suffix) {
  ScopedWriterPath bag(suffix);

  BagWriter::Config config;
  config.sync_mode = true;
  config.compress = BagWriter::kCompressLzav;
  config.compress_start_size = 1;
  config.cache_size = 1;
  config.max_bytes_size = 3 * 4096;
  config.enable_limit = true;
  config.tag_name = "compressed-limit-evict";

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);
  char value = 'A';

  for (const int64_t timestamp : {1'000'000, 2'000'000, 10'000'000, 20'000'000}) {
    const auto data = Bytes::from_string(std::string(4096, value++));
    REQUIRE_EQ(writer->push(write_frame("dds://coverage/compressed_limit", "raw", SchemaType::kRaw,
                                        ActionType::kPublish, data, timestamp)),
               timestamp);
  }

  writer.reset();

  auto reader = BagReader::create(bag.path.string(), false);
  REQUIRE(reader != nullptr);
  REQUIRE(reader->async_run());
  CHECK(reader->check().get());
  REQUIRE_EQ(reader->get_info().message_count, 3);
  REQUIRE_EQ(reader->get_info().url_metas.size(), 1u);
  CHECK_EQ(reader->get_info().url_metas.front().count, 3u);
  CHECK_EQ(reader->get_info().url_metas.front().size, 3u * 4096u);
  CHECK_EQ(reader->get_info().url_metas.front().freq, doctest::Approx(1.0 / 6.0));

  REQUIRE(reader->open_cursor());
  Frame frame;
  for (const auto expected : {'B', 'C', 'D'}) {
    REQUIRE(reader->read_next(frame));
    CHECK_EQ(frame.data.to_string(), std::string(4096, expected));
  }

  CHECK_FALSE(reader->read_next(frame));
}

void verify_vdb_precompressed_byte_limit_eviction(const char* suffix) {
  ScopedWriterPath bag(suffix);
  const std::string url = "dds://coverage/precompressed_limit";
  const std::string payload(4096, 'P');
  const Bytes packed = Bytes::compress_data(reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
  REQUIRE(Bytes::is_compress_data(packed.data(), packed.size()));
  REQUIRE_LT(packed.size(), payload.size());

  BagWriter::Config config;
  config.sync_mode = true;
  config.compress = BagWriter::kCompressLzav;
  config.compress_start_size = 1;
  config.cache_size = 1;
  config.max_bytes_size = static_cast<int64_t>(payload.size());
  config.enable_limit = true;
  config.ignore_compress_urls.insert(url);
  config.tag_name = "precompressed-limit-evict";

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);
  for (const int64_t timestamp : {1'000'000, 2'000'000, 3'000'000}) {
    REQUIRE_EQ(writer->push(write_frame(url, "raw", SchemaType::kRaw, ActionType::kPublish, packed, timestamp)),
               timestamp);
  }
  writer.reset();

  auto reader = BagReader::create(bag.path.string(), false);
  REQUIRE(reader != nullptr);
  REQUIRE(reader->async_run());
  CHECK(reader->check().get());
  REQUIRE_EQ(reader->get_info().message_count, 1);
  REQUIRE_EQ(reader->get_info().url_metas.size(), 1u);
  CHECK_EQ(reader->get_info().url_metas.front().count, 1u);
  CHECK_EQ(reader->get_info().url_metas.front().size, payload.size());

  REQUIRE(reader->open_cursor());
  Frame frame;
  REQUIRE(reader->read_next(frame));
  CHECK_EQ(frame.timestamp, 3'000'000);
  CHECK_EQ(frame.data.to_string(), payload);
  CHECK_FALSE(reader->read_next(frame));
}
#endif

void verify_split_count_limit_removes_oldest_file(const char* suffix) {
  ScopedWriterPath bag(suffix);

  BagWriter::Config config;
  config.sync_mode = true;
  config.compress = BagWriter::kCompressNone;
  config.split_by_size = 0;
  config.split_by_time = 1;
  config.max_split_count = 2;

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);

  std::vector<std::string> split_files;
  writer->register_split_callback(
      [&split_files](int split_index, const std::string& split_filename) {
        CHECK_GE(split_index, 0);
        split_files.emplace_back(split_filename);
      },
      false);

  REQUIRE_EQ(writer->push(write_frame("dds://coverage/split_limit", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("first"), 0)),
             0);
  REQUIRE_EQ(writer->push(write_frame("dds://coverage/split_limit", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("second"), 1'001)),
             1'001);
  REQUIRE_EQ(writer->push(write_frame("dds://coverage/split_limit", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("third"), 2'001)),
             2'001);
  REQUIRE_EQ(writer->push(write_frame("dds://coverage/split_limit", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("fourth"), 2'002)),
             2'002);
  writer.reset();

  REQUIRE_EQ(split_files.size(), 3u);
  CHECK_FALSE(std::filesystem::exists(split_files[0]));
  CHECK(std::filesystem::exists(split_files[1]));
  CHECK(std::filesystem::exists(split_files[2]));

  auto reader = BagReader::create(bag.path.string());
  REQUIRE(reader != nullptr);
  CHECK_EQ(reader->get_info().split_count, 2);
  CHECK_EQ(reader->get_info().message_count, 3);
  REQUIRE_EQ(reader->get_info().url_metas.size(), 1u);
  CHECK_EQ(reader->get_info().url_metas.front().count, 3u);
  CHECK_EQ(reader->get_info().url_metas.front().size, 17u);
  reader.reset();

  auto frames = read_writer_frames(bag.path);
  REQUIRE_EQ(frames.size(), 3u);
  CHECK_EQ(frames[0].data.to_string(), "second");
  CHECK_EQ(frames[1].data.to_string(), "third");
  CHECK_EQ(frames[2].data.to_string(), "fourth");
}

void verify_split_count_limit_rolls_back_on_delete_failure(const char* suffix) {
  ScopedWriterPath bag(suffix);

  BagWriter::Config config;
  config.sync_mode = true;
  config.compress = BagWriter::kCompressNone;
  config.split_by_size = 0;
  config.split_by_time = 1;
  config.max_split_count = 2;

  auto writer = BagWriter::create(bag.path.string(), config);
  REQUIRE(writer != nullptr);

  std::vector<std::string> split_files;
  writer->register_split_callback(
      [&split_files](int, const std::string& split_filename) { split_files.emplace_back(split_filename); }, false);

  REQUIRE_EQ(writer->push(write_frame("dds://coverage/split_rollback", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("first"), 0)),
             0);
  REQUIRE_EQ(writer->push(write_frame("dds://coverage/split_rollback", "raw", SchemaType::kRaw, ActionType::kPublish,
                                      Bytes::from_string("second"), 1'001)),
             1'001);
  REQUIRE_EQ(split_files.size(), 2u);

  const std::filesystem::path oldest_path(split_files.front());
  REQUIRE(std::filesystem::remove(oldest_path));
  REQUIRE(std::filesystem::create_directory(oldest_path));
  {
    std::ofstream blocker(oldest_path / "blocker");
    REQUIRE(blocker.is_open());
    blocker << "block deletion";
  }

  CHECK_EQ(writer->push(write_frame("dds://coverage/split_rollback", "raw", SchemaType::kRaw, ActionType::kPublish,
                                    Bytes::from_string("third"), 2'001)),
           -1);
  CHECK(writer->fail());
  writer.reset();

  nlohmann::ordered_json manifest;
  {
    std::ifstream manifest_file(bag.path);
    REQUIRE(manifest_file.is_open());
    manifest_file >> manifest;
  }

  const auto& files = manifest["VLinkFiles"];
  REQUIRE_EQ(files.size(), 2u);
  CHECK_EQ(files[0].get<std::string>(), oldest_path.filename().string());
  CHECK_EQ(files[1].get<std::string>(), std::filesystem::path(split_files[1]).filename().string());
  CHECK(std::filesystem::is_directory(oldest_path));
  CHECK(std::filesystem::exists(split_files[1]));
}

TEST_SUITE("extension-BagWriter") {
  TEST_CASE("max_split_count retains exact frame tails across split modes") {
    for (const auto* suffix : common_test::kSplitBagSuffixes) {
      for (const auto& [limit, by_time, time_name, sync] :
           {std::tuple{0, false, false, true}, std::tuple{1, true, true, false}, std::tuple{2, false, true, false},
            std::tuple{4, true, false, true}}) {
        ScopedWriterPath bag(suffix);
        BagWriter::Config config;
        config.sync_mode = sync;
        config.compress = BagWriter::kCompressNone;
        config.cache_size = 0;
        config.split_by_size = by_time ? 0 : 1;
        config.split_by_time = by_time ? 1 : 0;
        config.split_name_by_time = time_name;
        config.max_split_count = limit;
        auto writer = BagWriter::create(bag.path.string(), config);
        REQUIRE(writer != nullptr);
        std::vector<std::string> files;
        writer->register_split_callback([&files](int, const std::string& filename) { files.emplace_back(filename); },
                                        false);

        if (!sync) {
          REQUIRE(writer->async_run());
        }

        for (int64_t i = 0; i < 12; ++i) {
          const auto data = Bytes::from_string("frame-" + std::to_string(i));
          int64_t timestamp = i * (by_time ? 1'001 : 10);
          REQUIRE_GE(writer->push(write_frame("dds://test/retention", "raw", SchemaType::kRaw, ActionType::kPublish,
                                              data, timestamp)),
                     0);
        }

        if (!sync) {
          writer->wait_for_idle();
          writer->quit(true);
        }

        writer->close();
        REQUIRE_FALSE(writer->fail());
        REQUIRE_EQ(files.size(), 12U);
        const auto retained = limit == 0 ? 12 : limit;
        for (int64_t i = 0; i < 12; ++i) {
          CHECK_EQ(std::filesystem::exists(files[i]), i >= 12 - retained);
        }
        auto reader = BagReader::create(bag.path.string());
        REQUIRE(reader != nullptr);
        CHECK(reader->get_info().has_completed);
        writer->close();
        CHECK_FALSE(writer->fail());
        CHECK_EQ(reader->get_info().split_count, retained);
        CHECK_EQ(reader->get_info().message_count, retained);
        REQUIRE_EQ(reader->get_info().url_metas.size(), 1U);
        CHECK_EQ(reader->get_info().url_metas.front().count, retained);
        reader.reset();
        const auto frames = read_writer_frames(bag.path);
        REQUIRE_EQ(frames.size(), retained);
        for (int64_t i = 0; i < retained; ++i) {
          CHECK_EQ(frames[i].data.to_string(), "frame-" + std::to_string(12 - retained + i));
        }
      }
    }
  }

  TEST_CASE("a plugin belongs to one writer until detached") {
    StubBagWriter writer;
    StubBagWriter other;
    auto plugin = std::make_shared<RewriteWritePlugin>();
    plugin->register_callback([](const Frame&) {});
    CHECK_THROWS_AS(writer.bind_bag_interface(plugin), std::runtime_error);
    plugin->register_callback({});
    writer.bind_bag_interface(plugin);
    CHECK_EQ(plugin->get_direction(), BagPluginInterface::Direction::kWrite);
    other.bind_bag_interface(std::make_shared<DropWritePlugin>());
    CHECK_THROWS_AS(other.bind_bag_interface(plugin), std::runtime_error);
    CHECK_THROWS_AS(plugin->register_callback({}), std::runtime_error);
    CHECK_THROWS_AS(plugin->bind_direction(BagPluginInterface::kRead), std::runtime_error);

    const auto frame = write_frame("dds://raw", "raw", SchemaType::kRaw, ActionType::kPublish, {}, 100);
    writer.push(frame);
    other.push(frame);
    CHECK_EQ(writer.record_count, 1);
    CHECK_EQ(other.record_count, 0);

    plugin->on_flush = [&] {
      writer.clear_bag_interface();
      CHECK_THROWS_AS(writer.bind_bag_interface(plugin), std::runtime_error);
      CHECK_THROWS_AS(other.bind_bag_interface(plugin), std::runtime_error);
    };
    writer.clear_bag_interface();
    other.bind_bag_interface(plugin);
    other.push(frame);
    CHECK_EQ(other.record_count, 1);

    std::shared_ptr<BagPluginInterface> next = std::make_shared<DropWritePlugin>();
    plugin->on_flush = [&] { next.reset(); };
    other.bind_bag_interface(next);
    other.push(frame);
    CHECK_EQ(other.record_count, 1);
  }

  TEST_CASE("writer replacement reserves the new plugin while flushing the old one") {
    StubBagWriter writer;
    auto plugin = std::make_shared<RewriteWritePlugin>();
    std::promise<void> flushing;
    std::promise<void> resume;
    auto resumed = resume.get_future();
    plugin->on_flush = [&] {
      flushing.set_value();
      resumed.wait_for(std::chrono::seconds(3));
    };
    writer.bind_bag_interface(plugin);

    StubBagWriter other;
    auto next = std::make_shared<RewriteWritePlugin>();
    auto replace = std::async(std::launch::async, [&] { writer.bind_bag_interface(next); });
    REQUIRE(flushing.get_future().wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK_THROWS_AS(writer.clear_bag_interface(), std::runtime_error);
    CHECK_THROWS_AS(other.bind_bag_interface(next), std::runtime_error);
    resume.set_value();
    replace.get();
  }

  TEST_CASE("synchronous recording can clear its plugin from the record callback") {
    class ClearingWriter final : public StubBagWriter {
     public:
      int64_t record(const Frame& frame, int64_t timestamp) override {
        clear_bag_interface();
        return StubBagWriter::record(frame, timestamp);
      }
    };

    std::packaged_task<int()> emit([] {
      ClearingWriter writer;
      auto plugin = std::make_shared<RewriteWritePlugin>();
      writer.bind_bag_interface(plugin);
      const auto frame = write_frame("dds://raw", "raw", SchemaType::kRaw, ActionType::kPublish, {}, 100);
      writer.push(frame);
      plugin->on_write(frame);
      return writer.record_count;
    });

    auto result = emit.get_future();
    std::thread(std::move(emit)).detach();
    REQUIRE(result.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    CHECK_EQ(result.get(), 1);
  }

  TEST_CASE("on_write re-emits rewritten url/ser/schema via do_callback before record") {
    StubBagWriter writer;
    writer.bind_bag_interface(std::make_shared<RewriteWritePlugin>());

    Bytes data = Bytes::create(8u);
    writer.push(write_frame("dds://raw", "raw", SchemaType::kUnknown, ActionType::kPublish, data, 100));

    CHECK_EQ(writer.record_count, 1);
    CHECK_EQ(writer.last_url, "dds://jpeg");
    CHECK_EQ(writer.last_ser_type, "jpeg");
    CHECK_EQ(writer.last_schema_type, SchemaType::kProtobuf);
    CHECK_EQ(writer.convert_recorded_url("dds://raw"), "dds://jpeg");
    CHECK_EQ(writer.recover_recorded_url("dds://jpeg"), "dds://raw");
    CHECK_EQ(writer.convert_recorded_url("dds://unmapped"), "dds://unmapped");

    writer.bind_bag_interface(nullptr);

    CHECK_EQ(writer.convert_recorded_url("dds://raw"), "dds://jpeg");
    CHECK_EQ(writer.recover_recorded_url("dds://jpeg"), "dds://raw");
  }

  TEST_CASE("operator<< chains frame and schema to push and push_schema") {
    StubBagWriter writer;

    Bytes data_a = Bytes::create(4u);
    Bytes data_b = Bytes::create(8u);
    SchemaData schema;

    BagWriter& chained = writer << schema
                                << write_frame("dds://a", "raw", SchemaType::kUnknown, ActionType::kPublish, data_a, 1)
                                << write_frame("dds://b", "raw", SchemaType::kUnknown, ActionType::kPublish, data_b, 2);

    CHECK_EQ(&chained, &writer);
    CHECK_EQ(writer.last_timestamp, 2);
    CHECK_EQ(writer.schema_push_count, 1);
    CHECK_EQ(writer.record_count, 2);
    CHECK_EQ(writer.last_url, "dds://b");
  }

  TEST_CASE("operator<< latches fail state on a rejected push and clear() resets it") {
    StubBagWriter writer;

    CHECK(static_cast<bool>(writer));
    CHECK_FALSE(writer.fail());

    Bytes data = Bytes::create(4u);
    writer << write_frame("", "raw", SchemaType::kUnknown, ActionType::kPublish, data, 100);

    CHECK(writer.fail());
    CHECK_FALSE(static_cast<bool>(writer));
    CHECK_EQ(writer.record_count, 0);

    writer.clear();
    CHECK_FALSE(writer.fail());
    CHECK(static_cast<bool>(writer));

    writer << write_frame("dds://ok", "raw", SchemaType::kUnknown, ActionType::kPublish, data, 200);
    CHECK_FALSE(writer.fail());
    CHECK_EQ(writer.record_count, 1);
  }

  TEST_CASE("deferred writer failures latch fail state") {
    for (const auto* suffix : common_test::kBagSuffixes) {
      verify_async_write_failure_latches(suffix);
    }
  }

  TEST_CASE("on_write that does not emit drops the frame") {
    StubBagWriter writer;
    writer.bind_bag_interface(std::make_shared<DropWritePlugin>());

    Bytes data = Bytes::create(4u);
    int64_t result = writer.push(write_frame("dds://x", "raw", SchemaType::kUnknown, ActionType::kPublish, data, -1));

    CHECK_EQ(result, 4242);
    CHECK_EQ(writer.record_count, 0);
  }

  TEST_CASE("plugin path propagates synchronous record failure") {
    FailingBagWriter writer;
    writer.bind_bag_interface(std::make_shared<RewriteWritePlugin>());

    Bytes data = Bytes::create(4u);
    int64_t result = writer.push(write_frame("dds://x", "raw", SchemaType::kUnknown, ActionType::kPublish, data, 100));

    CHECK_LT(result, 0);
    CHECK_EQ(writer.record_count, 1);
  }

  TEST_CASE("plugin path treats synchronously emitted empty url as failure") {
    StubBagWriter writer;
    writer.bind_bag_interface(std::make_shared<EmptyUrlWritePlugin>());

    Bytes data = Bytes::create(4u);
    int64_t result = writer.push(write_frame("dds://x", "raw", SchemaType::kUnknown, ActionType::kPublish, data, 100));

    CHECK_LT(result, 0);
    CHECK_EQ(writer.record_count, 0);
  }

  TEST_CASE("on_write re-emits a replacement payload via do_callback") {
    StubBagWriter writer;
    writer.bind_bag_interface(std::make_shared<TranscodeWritePlugin>());

    Bytes data = Bytes::create(8u);
    writer.push(write_frame("dds://raw", "raw", SchemaType::kUnknown, ActionType::kPublish, data, 100));

    CHECK_EQ(writer.record_count, 1);
    CHECK_EQ(writer.last_ser_type, "jpeg");
    CHECK_EQ(writer.last_size, 99u);
  }

  TEST_CASE("fan-out plugin tracks every recorded url for one origin") {
    StubBagWriter writer;
    writer.bind_bag_interface(std::make_shared<FanOutWritePlugin>());

    Bytes data = Bytes::create(8u);
    writer.push(write_frame("dds://raw", "raw", SchemaType::kUnknown, ActionType::kPublish, data, 100));

    auto recorded_urls = writer.recorded_urls_for_origin("dds://raw");
    std::sort(recorded_urls.begin(), recorded_urls.end());

    REQUIRE_EQ(recorded_urls.size(), 3u);
    CHECK_EQ(recorded_urls[0], "dds://jpeg");
    CHECK_EQ(recorded_urls[1], "dds://raw");
    CHECK_EQ(recorded_urls[2], "dds://thumb");
  }

  TEST_CASE("write plugin reorders by data-plane time (not arrival order) before record") {
    StubBagWriter writer;
    writer.bind_bag_interface(std::make_shared<ReorderWritePlugin>(60'000));

    writer.push(
        write_frame("dds://c", "raw", SchemaType::kUnknown, ActionType::kPublish, timestamp_payload(50'000'001), 1));
    writer.push(write_frame("dds://a", "raw", SchemaType::kUnknown, ActionType::kPublish, timestamp_payload(1), 2));
    writer.push(
        write_frame("dds://b", "raw", SchemaType::kUnknown, ActionType::kPublish, timestamp_payload(20'000'000), 3));

    writer.flush_plugin();

    {
      std::lock_guard lock(writer.record_mtx);
      REQUIRE_EQ(writer.recorded_timestamps.size(), 3u);
      CHECK_EQ(writer.recorded_timestamps[0], 1);
      CHECK_EQ(writer.recorded_timestamps[1], 20'000'000);
      CHECK_EQ(writer.recorded_timestamps[2], 50'000'001);
    }

    writer.bind_bag_interface(nullptr);
  }

  TEST_CASE("sync-mode plugin output bypasses the writer queue for worker and flush emissions") {
    BagWriter::Config config;
    config.sync_mode = true;
    StubBagWriter writer(config);
    writer.bind_bag_interface(std::make_shared<ReorderWritePlugin>(60'000));

    writer.push(
        write_frame("dds://a", "raw", SchemaType::kUnknown, ActionType::kPublish, timestamp_payload(100'000'000), 1));
    writer.push(
        write_frame("dds://b", "raw", SchemaType::kUnknown, ActionType::kPublish, timestamp_payload(1'000'000), 2));

    {
      std::unique_lock lock(writer.record_mtx);
      REQUIRE(
          writer.record_cv.wait_for(lock, std::chrono::seconds(1), [&writer]() { return writer.record_count > 0; }));
    }

    writer.clear_bag_interface();

    std::lock_guard lock(writer.record_mtx);
    REQUIRE_EQ(writer.recorded_timestamps.size(), 2u);
    CHECK_EQ(writer.recorded_timestamps[0], 1'000'000);
    CHECK_EQ(writer.recorded_timestamps[1], 100'000'000);
  }

  TEST_CASE("real sync-mode writers persist plugin output without a recording loop") {
    for (const auto* suffix : common_test::kBagSuffixes) {
      verify_sync_mode_plugin_output_without_writer_loop(suffix);
    }
  }

  TEST_CASE("real writers finalize the recorded tail when the plugin flush throws during destruction") {
    for (const auto* suffix : common_test::kBagSuffixes) {
      ScopedWriterPath bag(suffix);
      BagWriter::Config config;
      config.sync_mode = true;
      auto writer = BagWriter::create(bag.path.string(), config);
      REQUIRE(writer != nullptr);

      auto plugin = std::make_shared<RewriteWritePlugin>();
      plugin->on_flush = [ptr = plugin.get()] {
        ptr->do_callback(
            write_frame("dds://tail", "raw", SchemaType::kRaw, ActionType::kPublish, Bytes::from_string("end"), 1));
        throw std::runtime_error("flush failed");
      };
      writer->bind_bag_interface(plugin);
      writer.reset();

      auto reader = BagReader::create(bag.path.string());
      REQUIRE(reader != nullptr);
      CHECK(reader->get_info().has_completed);
      REQUIRE(reader->open_cursor());
      Frame frame;
      REQUIRE(reader->read_next(frame));
      CHECK_EQ(frame.url, "dds://tail");
      CHECK_EQ(frame.data.to_string(), "end");
      CHECK_FALSE(reader->read_next(frame));
    }
  }

  TEST_CASE("sync-mode plugin-worker output latches record failures") {
    BagWriter::Config config;
    config.sync_mode = true;
    FailingBagWriter writer(config);
    writer.bind_bag_interface(std::make_shared<ReorderWritePlugin>(60'000));

    REQUIRE_GE(writer.push(write_frame("dds://late", "raw", SchemaType::kRaw, ActionType::kPublish,
                                       timestamp_payload(100'000'000), 1)),
               0);
    REQUIRE_GE(writer.push(write_frame("dds://early", "raw", SchemaType::kRaw, ActionType::kPublish,
                                       timestamp_payload(1'000'000), 2)),
               0);

    REQUIRE(common_test::wait_until([&writer]() { return writer.fail(); }));
    writer.clear_bag_interface();
  }

  TEST_CASE("teardown, unbind and explicit flush drain buffered frames in timestamp order") {
    StubBagWriter writer;
    writer.bind_bag_interface(std::make_shared<ReorderWritePlugin>(60'000));
    writer.push(
        write_frame("dds://a", "raw", SchemaType::kUnknown, ActionType::kPublish, timestamp_payload(10'000'000), 1));
    writer.push(
        write_frame("dds://b", "raw", SchemaType::kUnknown, ActionType::kPublish, timestamp_payload(5'000'000), 2));

    {
      std::lock_guard lock(writer.record_mtx);
      CHECK(writer.recorded_timestamps.empty());
    }

    SUBCASE("teardown") { writer.detach_plugin(); }
    SUBCASE("unbind") { writer.bind_bag_interface(nullptr); }
    SUBCASE("flush keeps the plugin bound") {
      writer.flush_plugin();
      writer.push(
          write_frame("dds://c", "raw", SchemaType::kUnknown, ActionType::kPublish, timestamp_payload(1'000'000), 3));
    }

    std::lock_guard lock(writer.record_mtx);
    CHECK((writer.recorded_timestamps == std::vector<int64_t>{5'000'000, 10'000'000}));
  }

  TEST_CASE("push without plugin records the frame unchanged") {
    StubBagWriter writer;

    Bytes data = Bytes::create(5u);
    writer.push(write_frame("dds://x", "raw", SchemaType::kUnknown, ActionType::kPublish, data, 100));

    CHECK_EQ(writer.record_count, 1);
    CHECK_EQ(writer.last_url, "dds://x");
    CHECK_EQ(writer.last_ser_type, "raw");
  }

  TEST_CASE("negative frame timestamp is assigned by the backend clock") {
    StubBagWriter writer;

    Bytes data = Bytes::create(5u);
    const int64_t result =
        writer.push(write_frame("dds://auto_time", "raw", SchemaType::kUnknown, ActionType::kPublish, data, -1));

    CHECK_EQ(result, 4242);
    CHECK_EQ(writer.record_count, 1);
    CHECK_EQ(writer.last_timestamp, 4242);
  }

  TEST_CASE("set_url_loss stores valid values and normalizes impossible loss") {
    StubBagWriter writer;

    writer.set_url_loss("dds://loss/ok", 0.5);
    writer.set_url_loss("dds://loss/bad", 1.5);

    CHECK_EQ(writer.get_url_loss("dds://loss/ok"), doctest::Approx(0.5));
    CHECK_EQ(writer.get_total_url_loss("dds://loss/ok"), doctest::Approx(0.5));
    CHECK_EQ(writer.get_url_loss("dds://loss/bad"), doctest::Approx(-1.0));
    CHECK_EQ(writer.get_total_url_loss("dds://loss/bad"), doctest::Approx(-1.0));
  }

  TEST_CASE("convert_action maps all known action types to strings") {
    CHECK_EQ(StubBagWriter::convert_action(ActionType::kPublish), "Pub");
    CHECK_EQ(StubBagWriter::convert_action(ActionType::kSubscribe), "Sub");
    CHECK_EQ(StubBagWriter::convert_action(ActionType::kClientRequest), "C/Req");
    CHECK_EQ(StubBagWriter::convert_action(ActionType::kClientResponse), "C/Resp");
    CHECK_EQ(StubBagWriter::convert_action(ActionType::kServerRequest), "S/Req");
    CHECK_EQ(StubBagWriter::convert_action(ActionType::kServerResponse), "S/Resp");
    CHECK_EQ(StubBagWriter::convert_action(ActionType::kSet), "Set");
    CHECK_EQ(StubBagWriter::convert_action(ActionType::kGet), "Get");
    CHECK_EQ(StubBagWriter::convert_action(ActionType::kUnknownAction), "Unknown");
  }

  TEST_CASE("create returns nullptr for unsupported file extension") {
    auto writer = BagWriter::create((std::filesystem::path(Utils::get_tmp_dir()) / "unsupported.xyz").string());
    CHECK_EQ(writer, nullptr);
  }

  TEST_CASE("filter_get returns nullptr for unsupported file extension") {
    auto writer = BagWriter::filter_get((std::filesystem::path(Utils::get_tmp_dir()) / "unsupported.xyz").string());
    CHECK_EQ(writer, nullptr);
  }

  TEST_CASE("filter_get reuses live writers and recreates them after expiry") {
    for (const auto* suffix : common_test::kBagSuffixes) {
      ScopedWriterPath bag(suffix);

      auto first = BagWriter::filter_get(bag.path.string());
      REQUIRE(first != nullptr);
      CHECK_EQ(BagWriter::filter_get(bag.path.string()).get(), first.get());

      first->quit();
      REQUIRE(first->wait_for_quit(3000));
      first.reset();

      auto second = BagWriter::filter_get(bag.path.string());
      REQUIRE(second != nullptr);

      second->quit();
      REQUIRE(second->wait_for_quit(3000));
    }
  }

  TEST_CASE("global writer is initialized from environment in a child process") {
    const auto child_case = Utils::get_env("VLINK_BAG_WRITER_GLOBAL_CHILD");

    if (!child_case.empty()) {
      auto* writer = BagWriter::global_get();

      if (child_case == "unsupported") {
        CHECK_EQ(writer, nullptr);
        return;
      }

      REQUIRE_NE(writer, nullptr);
      Bytes data = Bytes::from_string("global payload");
      CHECK_GE(writer->push(
                   write_frame("dds://coverage/global_writer", "raw", SchemaType::kRaw, ActionType::kPublish, data)),
               0);
      REQUIRE(writer->wait_for_idle(3000));

      struct RecordingNode final : NodeImpl {
        RecordingNode() : NodeImpl(kPublisher) {}

        void init() override {}
        void deinit() override {}
      };

      ScopedWriterPath bag(common_test::kBagSuffixes[0]);
      auto local = BagWriter::filter_get(bag.path.string());
      REQUIRE(local != nullptr);
      RecordingNode node;
      node.url = "dds://coverage/auto_record";
      node.set_record_path(bag.path.string());
      writer->bind_bag_interface(std::make_shared<EmptyUrlWritePlugin>());
      local->bind_bag_interface(std::make_shared<EmptyUrlWritePlugin>());
      REQUIRE_FALSE(writer->fail());
      REQUIRE_FALSE(local->fail());
      node.try_record(ActionType::kPublish, data);
      CHECK(writer->fail());
      CHECK(local->fail());

      writer->quit();
      CHECK(writer->wait_for_quit(3000));
      return;
    }

    const auto dir =
        std::filesystem::path(Utils::get_tmp_dir()) / "vlink-bag-writer-global-tests" / Utils::get_pid_str();
    std::filesystem::create_directories(dir);

    auto run_child = [](const std::filesystem::path& bag_path, const std::string& child_value) {
      Process child;
      child.set_process_mode(Process::kForwardedMode);
      child.set_inherit_environment(true);
      child.set_environment({{"VLINK_BAG_WRITER_GLOBAL_CHILD", child_value}, {"VLINK_BAG_PATH", bag_path.string()}});
      child.start(Utils::get_app_path(),
                  {"--test-suite=extension-BagWriter",
                   "--test-case=global writer is initialized from environment in a child process", "--no-version"});
      REQUIRE(child.wait_for_finished(Process::kDefaultExecuteTimeoutMs));
      CHECK_EQ(child.get_exit_code(), 0);
    };

    run_child(dir / ("global_" + Utils::get_pid_str() + common_test::kBagSuffixes[0]), "supported");
    run_child(dir / ("global_" + Utils::get_pid_str() + ".unsupported"), "unsupported");
  }

  TEST_CASE("vcap chunk CRC defaults off and can be enabled without changing replay") {
    ScopedWriterPath bag(".vcap");
    BagWriter::Config config;
    config.sync_mode = true;
    SUBCASE("default") {}
    SUBCASE("enabled") { config.enable_chunk_crc = true; }

    auto writer = BagWriter::create(bag.path.string(), config);
    REQUIRE(writer != nullptr);
    REQUIRE_EQ(writer->push(write_frame("dds://coverage/chunk_crc", "raw", SchemaType::kRaw, ActionType::kPublish,
                                        Bytes::from_string(std::string(4096, 'x')))),
               0);
    writer.reset();

    CHECK_EQ(read_first_vcap_chunk_crc(bag.path) == 0U, !config.enable_chunk_crc);
    const auto frames = read_writer_frames(bag.path);
    REQUIRE_EQ(frames.size(), 1u);
    CHECK_EQ(frames.front().data.size(), 4096u);
  }

  TEST_CASE("real writers reject oversized frames and full queues without dropping accepted frames") {
    for (const auto* suffix : common_test::kBagSuffixes) {
      verify_async_memory_limit_rejects_before_enqueue(suffix);
      verify_persistent_queue_rejects_without_dropping(suffix);
    }
  }

  TEST_CASE("split writers remove stale files and reject unsafe paths in old manifests") {
    for (const auto* suffix : common_test::kSplitBagSuffixes) {
      verify_split_manifest_constructor_removes_stale_file(suffix,
                                                           std::string_view(suffix) == ".vdbx" ? ".vdb" : ".vcap");
      verify_split_manifest_rejects_unsafe_paths(suffix);
    }
  }

  TEST_CASE("vcap compression level variants remain readable") { verify_vcap_compression_level_variants(); }

#ifdef VLINK_TEST_SUPPORT_SQLITE
  TEST_CASE("vdb skips compression after repeated unhelpful frames") {
    verify_vdb_compression_skip_after_repeated_unhelpful_frames();
  }

  TEST_CASE("vdb periodically updates metadata during a long sync-mode write") {
    verify_vdb_periodic_metadata_update_branch();
  }

  TEST_CASE("vdb wal optimize and async schema paths remain readable") {
    verify_vdb_wal_optimize_and_async_schema_paths();
  }
#endif

  TEST_CASE("writers merge schemas and reject conflicts") {
    for (const auto* suffix : common_test::kBagSuffixes) {
      verify_schema_merge_and_failure_variants(suffix);
      verify_real_writer_rejects_url_metadata_conflicts(suffix);
    }
  }

  TEST_CASE("vcap can retry a new url after schema resolution fails") { verify_vcap_schema_failure_can_retry(); }

  TEST_CASE("vcap waits for an active asynchronous schema callback before replacing it") {
    ScopedWriterPath bag(".vcap");
    std::promise<void> entered;
    std::promise<void> release;
    auto gate = release.get_future();

    auto writer = BagWriter::create(bag.path.string());
    REQUIRE(writer != nullptr);

    writer->register_schema_callback([&](const std::string& ser_type, SchemaType schema_type) {
      auto schema = writer_schema_data(ser_type, schema_type, "protobuf schema");
      entered.set_value();
      gate.wait();
      return schema;
    });

    REQUIRE(writer->async_run());
    REQUIRE_EQ(writer->push(write_frame("dds://schema", "demo.Message", SchemaType::kProtobuf, ActionType::kPublish,
                                        Bytes::from_string("payload"), 1'000)),
               1'000);
    const auto callback_status = entered.get_future().wait_for(std::chrono::seconds(3));

    std::promise<void> registering;
    auto replacement = std::async(std::launch::async, [&] {
      registering.set_value();
      writer->register_schema_callback({});
    });

    registering.get_future().wait();
    const auto replacement_status = replacement.wait_for(std::chrono::milliseconds(50));
    release.set_value();
    replacement.get();

    CHECK(callback_status == std::future_status::ready);
    CHECK(replacement_status == std::future_status::timeout);
    REQUIRE(writer->wait_for_idle(3000));
    CHECK_FALSE(writer->fail());
  }

  TEST_CASE("real writers preserve metadata and payloads across recording modes") {
    for (const auto* suffix : common_test::kBagSuffixes) {
      verify_real_writer_config_variants(suffix);
      verify_real_writer_timestamp_and_unknown_action_variants(suffix);
      verify_auto_compression_writer_remains_readable(suffix);
    }
  }

  TEST_CASE("asynchronous rvalue writes move owned data and snapshot borrowed data") {
    for (const auto* suffix : common_test::kBagSuffixes) {
      ScopedWriterPath bag(suffix);
      auto writer = BagWriter::create(bag.path.string());
      REQUIRE(writer != nullptr);

      std::string payload(4096, 'a');
      Frame frame = write_frame("dds://ownership", "raw", SchemaType::kRaw, ActionType::kPublish, {}, 0);
      frame.data = Bytes::create(payload.size(), 8);
      std::memcpy(frame.data.data(), payload.data(), payload.size());
      REQUIRE_EQ(writer->push(std::move(frame)), 0);
      CHECK(frame.data.empty());

      Frame borrowed = write_frame("dds://ownership", "raw", SchemaType::kRaw, ActionType::kPublish, {}, 1);
      auto* buffer = reinterpret_cast<uint8_t*>(payload.data());
      borrowed.data = Bytes::shallow_copy(buffer, payload.size());
      REQUIRE_EQ(writer->push(std::move(borrowed)), 1);
      payload.front() = 'b';

      Frame loan = write_frame("dds://ownership", "raw", SchemaType::kRaw, ActionType::kPublish, {}, 2);
      loan.data = Bytes::loan_internal(buffer, payload.size());
      REQUIRE_EQ(writer->push(std::move(loan)), 2);
      payload.front() = 'c';

      static constexpr size_t kBatch = 256U;
      auto push_topics = [&writer](size_t first) {
        for (size_t i = first; i < first + kBatch; ++i) {
          const auto id = std::to_string(i);
          auto item = write_frame("dds://ownership/" + id, "test.QueuedMessage" + id, SchemaType::kRaw,
                                  ActionType::kPublish, Bytes::from_string(id), i + 3);

          if (writer->push(std::move(item)) < 0) {
            return false;
          }
        }

        return true;
      };

      REQUIRE(push_topics(0));
      REQUIRE(writer->async_run());
      auto other = std::async(std::launch::async, push_topics, kBatch);
      REQUIRE(push_topics(2 * kBatch));
      REQUIRE(other.get());
      REQUIRE(writer->wait_for_idle(3000));
      CHECK_FALSE(writer->fail());
      writer.reset();

      auto frames = read_writer_frames(bag.path);
      REQUIRE_EQ(frames.size(), 3u + 3 * kBatch);
      payload.front() = 'a';
      CHECK_EQ(frames[0].data.to_string(), payload);
      CHECK_EQ(frames[1].data.to_string(), payload);
      payload.front() = 'b';
      CHECK_EQ(frames[2].data.to_string(), payload);

      std::sort(frames.begin() + 3 + kBatch, frames.end(),
                [](const Frame& a, const Frame& b) { return a.timestamp < b.timestamp; });

      for (size_t i = 0; i < 3 * kBatch; ++i) {
        const auto id = std::to_string(i);
        CHECK_EQ(frames[i + 3].url, "dds://ownership/" + id);
        CHECK_EQ(frames[i + 3].ser_type, "test.QueuedMessage" + id);
        CHECK_EQ(frames[i + 3].data.to_string(), id);
      }
    }
  }

  TEST_CASE("automatic frame timestamps keep their origin across recording loop starts") {
    for (const auto* suffix : common_test::kBagSuffixes) {
      ScopedWriterPath bag(suffix);
      auto writer = BagWriter::create(bag.path.string());
      REQUIRE(writer != nullptr);

      Frame frame =
          write_frame("dds://clock", "raw", SchemaType::kRaw, ActionType::kPublish, Bytes::from_string("a"), -1);
      std::vector<int64_t> timestamps{writer->push(frame)};
      REQUIRE_GE(timestamps.front(), 0);

      for (int i = 0; i < 2; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        REQUIRE(writer->async_run());
        const auto timestamp = writer->invoke_task([&] { return writer->push(frame); }).get();
        CHECK_GE(timestamp - timestamps.back(), 20'000);
        timestamps.push_back(timestamp);
        REQUIRE(writer->wait_for_idle(3000));
        REQUIRE(writer->quit());
        REQUIRE(writer->wait_for_quit(3000));
      }

      writer.reset();
      const auto frames = read_writer_frames(bag.path);
      REQUIRE_EQ(frames.size(), timestamps.size());

      for (size_t i = 0; i < frames.size(); ++i) {
        CHECK_EQ(frames[i].timestamp, timestamps[i]);
      }
    }
  }

  TEST_CASE("asynchronous stream insertion transfers an owned frame and latches rejection") {
    for (const auto* suffix : common_test::kBagSuffixes) {
      ScopedWriterPath bag(suffix);
      BagWriter::Config config;
      config.max_task_depth = 1;
      auto writer = BagWriter::create(bag.path.string(), config);
      REQUIRE(writer != nullptr);

      const std::string payload(4096, 'a');
      Frame frame =
          write_frame("dds://stream", "raw", SchemaType::kRaw, ActionType::kPublish, Bytes::from_string(payload));
      CHECK_EQ(&(*writer << std::move(frame)), writer.get());
      CHECK(frame.data.empty());
      CHECK_FALSE(writer->fail());

      frame.data = Bytes::from_string("rejected");
      *writer << frame;
      CHECK(writer->fail());
      CHECK_EQ(frame.data.to_string(), "rejected");

      REQUIRE(writer->async_run());
      REQUIRE(writer->wait_for_idle(3000));
      writer.reset();

      const auto frames = read_writer_frames(bag.path);
      REQUIRE_EQ(frames.size(), 1U);
      CHECK_EQ(frames.front().data.to_string(), payload);
    }
  }

  TEST_CASE("asynchronous writes budget the storage retained by the queue") {
    for (const auto* suffix : common_test::kBagSuffixes) {
      ScopedWriterPath bag(suffix);
      BagWriter::Config config;
      config.max_memory_size = 1024 * 1024;
      auto writer = BagWriter::create(bag.path.string(), config);
      REQUIRE(writer != nullptr);

      Frame frame = write_frame("dds://budget", "raw", SchemaType::kRaw, ActionType::kPublish, {}, 0);
      frame.data = Bytes::create(64 * 1024 * 1024, 8);
      REQUIRE(frame.data.shrink_to(1024));
      std::memset(frame.data.data(), 'a', frame.data.size());
      REQUIRE_EQ(writer->push(std::move(frame)), 0);
      REQUIRE_EQ(frame.data.capacity(), 64U * 1024 * 1024);
      frame.data.data()[0] = 'b';

      frame.timestamp = 1;
      frame.data = Bytes::create(1024 * 1024 - 1024 - 8, 8);
      REQUIRE(frame.data.shrink_to(1024));
      std::memset(frame.data.data(), 'c', frame.data.size());
      REQUIRE_EQ(writer->push(std::move(frame)), 1);
      CHECK(frame.data.empty());

      frame.timestamp = 2;
      frame.data = Bytes::from_string("x");
      CHECK_LT(writer->push(std::move(frame)), 0);
      REQUIRE_EQ(frame.data.to_string(), "x");
      REQUIRE(writer->async_run());
      REQUIRE(writer->wait_for_idle(3000));
      CHECK_EQ(writer->push(std::move(frame)), 2);
      REQUIRE(writer->wait_for_idle(3000));
      CHECK_FALSE(writer->fail());
      writer.reset();

      const auto frames = read_writer_frames(bag.path);
      REQUIRE_EQ(frames.size(), 3u);
      CHECK_EQ(frames[0].data.to_string(), std::string(1024, 'a'));
      CHECK_EQ(frames[1].data.to_string(), std::string(1024, 'c'));
      CHECK_EQ(frames[2].data.to_string(), "x");
    }
  }

  TEST_CASE("concurrent asynchronous writes share one memory budget") {
    for (const auto* suffix : common_test::kBagSuffixes) {
      ScopedWriterPath bag(suffix);
      BagWriter::Config config;
      config.max_memory_size = 4 * 65536;
      auto writer = BagWriter::create(bag.path.string(), config);
      REQUIRE(writer != nullptr);

      std::promise<void> start;
      const auto gate = start.get_future().share();
      std::array<std::future<int64_t>, 8> results;

      for (size_t i = 0; i < results.size(); ++i) {
        results[i] = std::async(std::launch::async, [&, i] {
          Frame frame = write_frame("dds://budget", "raw", SchemaType::kRaw, ActionType::kPublish, {}, i);
          frame.data = Bytes::create(65536);
          std::memset(frame.data.data(), static_cast<int>(i), frame.data.size());
          gate.wait();
          return writer->push(std::move(frame));
        });
      }

      start.set_value();
      size_t accepted = 0;
      for (auto& result : results) {
        if (result.get() >= 0) {
          ++accepted;
        }
      }

      CHECK_EQ(accepted, 4u);
      REQUIRE(writer->async_run());
      REQUIRE(writer->wait_for_idle(3000));
      CHECK_FALSE(writer->fail());
      writer.reset();
      CHECK_EQ(read_writer_frames(bag.path).size(), accepted);
    }
  }

#ifdef VLINK_TEST_SUPPORT_SQLITE
  TEST_CASE("vdb persists schemas supplied after their first frame") {
    ScopedWriterPath bag(".vdb");
    BagWriter::Config config;
    config.sync_mode = true;
    SUBCASE("synchronous") {}
    SUBCASE("asynchronous") { config.sync_mode = false; }

    auto writer = BagWriter::create(bag.path.string(), config);
    REQUIRE(writer != nullptr);
    REQUIRE(writer->async_run());
    REQUIRE_EQ(writer->push(write_frame("dds://coverage/late_schema", "demo.Late", SchemaType::kProtobuf,
                                        ActionType::kPublish, Bytes::from_string("payload"), 1'000)),
               1'000);
    const auto schema = writer_schema_data("demo.Late", SchemaType::kProtobuf, "late schema");
    REQUIRE(writer->push_schema(schema));
    REQUIRE(writer->push_schema(schema));
    REQUIRE(writer->wait_for_idle(3000));
    CHECK_FALSE(writer->fail());
    writer.reset();

    auto reader = BagReader::create(bag.path.string());
    REQUIRE(reader != nullptr);
    const auto schemas = reader->detect_schema();
    REQUIRE_EQ(schemas.size(), 1u);
    CHECK_EQ(schemas.front().name, schema.name);
    CHECK_EQ(schemas.front().schema_type, schema.schema_type);
    CHECK_EQ(schemas.front().data, schema.data);
    REQUIRE(reader->open_cursor());
    Frame frame;
    REQUIRE(reader->read_next(frame));
    CHECK_EQ(frame.data.to_string(), "payload");
    CHECK_FALSE(reader->read_next(frame));
  }

  TEST_CASE("vdb compressed byte limits evict using raw payload sizes") {
    verify_vdb_compressed_byte_limit_eviction(".vdb");
    verify_vdb_compressed_byte_limit_eviction(".vdbx");
  }

  TEST_CASE("vdb precompressed byte limits keep eviction accounting reversible") {
    verify_vdb_precompressed_byte_limit_eviction(".vdb");
    verify_vdb_precompressed_byte_limit_eviction(".vdbx");
  }

  TEST_CASE("vdb preserves precompressed frames and splits by their original size") {
    ScopedWriterPath bag(".vdbx");
    Bytes payload = Bytes::create(16u * 1024u);

    for (size_t i = 0; i < payload.size(); ++i) {
      payload[i] = static_cast<uint8_t>(0x80u + i / 512u);
    }

    BagWriter::Config config;
    config.sync_mode = true;
    config.compress = BagWriter::kCompressLzav;
    config.compress_level = 4;
    config.split_by_size = 24 * 1024;

    auto writer = BagWriter::create(bag.path.string(), config);
    REQUIRE(writer != nullptr);

    Frame frame = write_frame("dds://coverage/precompressed", "raw", SchemaType::kRaw, ActionType::kPublish, {}, 1'000);
    frame.data = Bytes::compress_data(payload.data(), payload.size());
    REQUIRE_FALSE(frame.data.empty());

    REQUIRE_EQ(writer->push(frame), 1'000);
    frame.timestamp = 2'000;
    REQUIRE_EQ(writer->push(frame), 2'000);
    CHECK_EQ(writer->get_split_index(), 1);
    writer.reset();

    const auto frames = read_writer_frames(bag.path);
    REQUIRE_EQ(frames.size(), 2u);
    CHECK_EQ(frames[0].data, payload);
    CHECK_EQ(frames[1].data, payload);
  }
#endif

  TEST_CASE("split writers rotate and finalize manifests within the retained file count") {
    for (const auto* suffix : common_test::kSplitBagSuffixes) {
      verify_split_count_limit_removes_oldest_file(suffix);
      verify_split_count_limit_rolls_back_on_delete_failure(suffix);
    }
  }

  TEST_CASE("relative split manifests stay readable across time naming and directory changes") {
    for (const auto* suffix : common_test::kSplitBagSuffixes) {
      verify_relative_split_writer_paths(suffix, false);
      verify_relative_split_writer_paths(suffix, true);
      verify_relative_split_close_survives_chdir(suffix);
    }

    verify_relative_vcap_close_survives_chdir();
  }

  TEST_CASE("URL and serializer indices are independent and reversible") {
    StubBagWriter writer;
    int url = -1;
    int ser = -1;
    int other_url = -1;
    int other_ser = -1;
    writer.get_url_meta("dds://a", "proto", url, ser);
    CHECK_GT(url, 0);
    CHECK_GT(ser, 0);

    writer.get_url_meta("shm://b", "raw", other_url, other_ser);
    CHECK_NE(url, other_url);
    CHECK_NE(ser, other_ser);

    int repeated_url = -1;
    int repeated_ser = -1;
    writer.get_url_meta("dds://a", "raw", repeated_url, repeated_ser);
    CHECK_EQ(repeated_url, url);
    CHECK_EQ(repeated_ser, other_ser);

    std::string name;
    std::string type;
    writer.get_url_meta(url, other_ser, name, type);
    CHECK_EQ(name, "dds://a");
    CHECK_EQ(type, "raw");
    writer.get_url_meta(99999, 99999, name, type);
    CHECK_EQ(name, "dds://a");
    CHECK_EQ(type, "raw");
  }

  TEST_CASE("writer defaults and date formats") {
    CHECK_FALSE(StubBagWriter::get_default_tag_name().empty());
    CHECK_FALSE(StubBagWriter::get_default_app_name().empty());
    int32_t tz = StubBagWriter::get_default_timezone_diff();
    CHECK_GE(tz, -12 * 3600);
    CHECK_LE(tz, 14 * 3600);
    CHECK_NE(StubBagWriter::get_format_date(nullptr, true).find('-'), std::string::npos);

    BagWriter::SystemClock tp{std::chrono::milliseconds(1'000'000'000'000LL)};
    const auto date = StubBagWriter::get_format_date(&tp, false);
    CHECK_NE(date.find('/'), std::string::npos);
    CHECK_NE(date.find(':'), std::string::npos);
    CHECK_NE(date.find("2001"), std::string::npos);
  }

  TEST_CASE("custom start_timestamp aligns persisted date_time and time-named splits") {
    const int64_t custom_start_ms = 1'700'000'500'000LL;
    BagWriter::SystemClock expected_tp{std::chrono::milliseconds(custom_start_ms)};
    const std::string expected_date = StubBagWriter::get_format_date(&expected_tp, false);
    const std::string expected_file_stem = StubBagWriter::get_format_date(&expected_tp, true);

    BagWriter::SystemClock far_future_tp{std::chrono::milliseconds(10'000'000'000'000LL)};
    CHECK_NE(StubBagWriter::get_format_date(&far_future_tp, false).find("2286"), std::string::npos);

    const char* suffix = ".vcap";
    SUBCASE("vcap") { suffix = ".vcap"; }
    SUBCASE("vcapx") { suffix = ".vcapx"; }
#ifdef VLINK_TEST_SUPPORT_SQLITE
    SUBCASE("vdb") { suffix = ".vdb"; }
    SUBCASE("vdbx") { suffix = ".vdbx"; }
#endif

    ScopedWriterPath bag(suffix);
    BagWriter::Config config;
    config.sync_mode = true;
    config.compress = BagWriter::kCompressNone;
    config.start_timestamp = custom_start_ms;
    config.split_name_by_time = true;

    auto writer = BagWriter::create(bag.path.string(), config);
    REQUIRE(writer != nullptr);
    REQUIRE_EQ(writer->push(write_frame("dds://coverage/custom_start", "raw", SchemaType::kRaw, ActionType::kPublish,
                                        Bytes::from_string("first-manifest"), 1'000)),
               1'000);
    writer.reset();

    auto reader = BagReader::create(bag.path.string(), false);
    REQUIRE(reader != nullptr);
    const auto& info = reader->get_info();
    CHECK_EQ(info.start_timestamp, custom_start_ms);
    CHECK_EQ(info.date_time, expected_date);

    const std::string suffix_str = suffix;

    if (suffix_str == ".vdbx" || suffix_str == ".vcapx") {
      const std::string split_suffix = suffix_str == ".vdbx" ? ".vdb" : ".vcap";
      const auto expected_split = bag.path.parent_path() / (expected_file_stem + split_suffix);
      CHECK(std::filesystem::exists(expected_split));

      const auto second_manifest = bag.path.parent_path() / (std::string("bag_second") + suffix_str);
      auto second_writer = BagWriter::create(second_manifest.string(), config);
      REQUIRE(second_writer != nullptr);
      REQUIRE_EQ(second_writer->push(write_frame("dds://coverage/custom_start", "raw", SchemaType::kRaw,
                                                 ActionType::kPublish, Bytes::from_string("second-manifest"), 1'000)),
                 1'000);
      second_writer.reset();

      const auto first_frames = read_writer_frames(bag.path);
      const auto second_frames = read_writer_frames(second_manifest);
      REQUIRE_EQ(first_frames.size(), 1u);
      REQUIRE_EQ(second_frames.size(), 1u);
      CHECK_EQ(first_frames.front().data.to_string(), "first-manifest");
      CHECK_EQ(second_frames.front().data.to_string(), "second-manifest");
    }
  }

#ifdef VLINK_TEST_SUPPORT_SQLITE
  TEST_CASE("vdb steady-state schema cache invalidates on late schema callback and split method actions") {
    ScopedWriterPath bag(".vdb");
    BagWriter::Config config;
    config.sync_mode = true;
    config.compress = BagWriter::kCompressNone;

    auto writer = BagWriter::create(bag.path.string(), config);
    REQUIRE(writer != nullptr);

    REQUIRE_EQ(writer->push(write_frame("dds://steady/topic", "demo.Steady", SchemaType::kProtobuf,
                                        ActionType::kPublish, Bytes::from_string("p1"), 1'000)),
               1'000);
    REQUIRE_EQ(writer->push(write_frame("dds://steady/topic", "demo.Steady", SchemaType::kProtobuf,
                                        ActionType::kPublish, Bytes::from_string("p2"), 2'000)),
               2'000);
    REQUIRE_EQ(writer->push(write_frame("dds://steady/late_a", "demo.LateA", SchemaType::kUnknown, ActionType::kPublish,
                                        Bytes::from_string("a1"), 2'500)),
               2'500);
    REQUIRE_EQ(writer->push(write_frame("dds://steady/late_b", "raw", SchemaType::kRaw, ActionType::kPublish,
                                        Bytes::from_string("b1"), 2'800)),
               2'800);

    const auto steady_schema = writer_schema_data("demo.Steady", SchemaType::kProtobuf, "steady schema");
    const auto req_schema = writer_schema_data("demo.Req", SchemaType::kProtobuf, "req schema");
    const auto resp_schema = writer_schema_data("demo.Resp", SchemaType::kProtobuf, "resp schema");

    writer->register_schema_callback([&](const std::string& ser_type, SchemaType) -> SchemaData {
      if (ser_type == "demo.Steady") {
        return steady_schema;
      }

      if (ser_type == "demo.Req") {
        return req_schema;
      }

      if (ser_type == "demo.Resp") {
        return resp_schema;
      }

      return SchemaData{};
    });

    REQUIRE_EQ(writer->push(write_frame("dds://steady/topic", "demo.Steady", SchemaType::kProtobuf,
                                        ActionType::kPublish, Bytes::from_string("p3"), 3'000)),
               3'000);
    REQUIRE_EQ(writer->push(write_frame("dds://steady/rpc", "demo.Req|demo.Resp", SchemaType::kProtobuf,
                                        ActionType::kClientRequest, Bytes::from_string("req"), 4'000)),
               4'000);
    REQUIRE_EQ(writer->push(write_frame("dds://steady/rpc", "demo.Req|demo.Resp", SchemaType::kProtobuf,
                                        ActionType::kClientResponse, Bytes::from_string("resp"), 5'000)),
               5'000);

    const auto late_a_schema = writer_schema_data("demo.LateA", SchemaType::kProtobuf, "late a schema");
    REQUIRE(writer->push_schema(late_a_schema));

    REQUIRE_EQ(writer->push(write_frame("dds://steady/late_a", "demo.LateA", SchemaType::kUnknown, ActionType::kPublish,
                                        Bytes::from_string("a2"), 6'000)),
               6'000);

    writer->close();
    CHECK_FALSE(writer->fail());
    writer.reset();

    auto reader = BagReader::create(bag.path.string(), false);
    REQUIRE(reader != nullptr);
    const auto schemas = reader->detect_schema();
    REQUIRE_EQ(schemas.size(), 4U);

    bool saw_steady = false;
    bool saw_req = false;
    bool saw_resp = false;
    bool saw_late_a = false;

    for (const auto& item : schemas) {
      saw_steady = saw_steady || (item.name == "demo.Steady" && item.data == steady_schema.data);
      saw_req = saw_req || (item.name == "demo.Req" && item.data == req_schema.data);
      saw_resp = saw_resp || (item.name == "demo.Resp" && item.data == resp_schema.data);
      saw_late_a = saw_late_a || (item.name == "demo.LateA" && item.data == late_a_schema.data);
    }

    CHECK(saw_steady);
    CHECK(saw_req);
    CHECK(saw_resp);
    CHECK(saw_late_a);

    bool verified_late_a_meta = false;

    for (const auto& meta : reader->get_info().url_metas) {
      if (meta.url == "dds://steady/late_a") {
        CHECK_EQ(meta.schema_type, SchemaType::kProtobuf);
        CHECK_EQ(meta.count, 2U);
        verified_late_a_meta = true;
      }
    }

    CHECK(verified_late_a_meta);
  }
#endif
}

// NOLINTEND
