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

#include "./extension/trigger_recorder.h"

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../common_test.h"
#include "./base/clock.h"
#include "./base/utils.h"
#include "./extension/bag_plugin_interface.h"
#include "./extension/bag_processor.h"
#include "./extension/bag_reader.h"
#include "./extension/trigger_plugin_interface.h"
#include "./publisher.h"

struct RestoreClock final {
  ~RestoreClock() { vlink::Clock::use_system_clock(); }
};

struct ScratchDir final {
  std::string path;

  explicit ScratchDir(const std::string& name) {
    path = (std::filesystem::temp_directory_path() / ("vlink-trigger-test-" + name)).string();
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }

  ~ScratchDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

static bool wait_until_ready(vlink::TriggerRecorder& recorder, int max_ms = 4000) {
  auto ready = recorder.invoke_task([]() {});

  if (ready.wait_for(std::chrono::milliseconds(max_ms)) != std::future_status::ready) {
    return false;
  }

  ready.get();
  return true;
}

static bool wait_until_idle(vlink::TriggerRecorder& recorder, int max_ms = 4000) {
  return common_test::wait_until([&recorder] { return !recorder.is_dumping(); }, std::chrono::milliseconds(max_ms)) &&
         wait_until_ready(recorder, max_ms);
}

static vlink::TriggerRecorder::RawSubFactory make_raw_sub_factory() {
  return [](const std::string& url, vlink::InitType type) {
    return vlink::TriggerRecorder::RawSub::create_shared(url, type);
  };
}

class RecordingTriggerPlugin : public vlink::TriggerPluginInterface {
 public:
  bool init(const std::string&) override { return true; }

  void on_start() override { ++started; }

  void on_stop() override { ++stopped; }

  void on_trigger(const TriggerContext& context) override {
    ++triggered;
    last_reason = context.reason;
  }

  void on_dump_started(const DumpContext&) override { ++dump_started; }

  void on_frame(const Frame&, const DumpContext&) override { ++frames; }

  void on_dump_finished(const DumpResult& result) override {
    ++finished;
    last_result = result;
    finished_paths.push_back(result.path);
  }

  void on_dump_failed(const DumpResult& result) override {
    ++failed;
    last_result = result;
  }

  void on_file_rotated(const std::string& path) override { rotated.push_back(path); }

  void flush() override { ++flushed; }

  std::atomic<int> started{0};
  std::atomic<int> stopped{0};
  std::atomic<int> triggered{0};
  std::atomic<int> dump_started{0};
  std::atomic<int> frames{0};
  std::atomic<int> finished{0};
  std::atomic<int> failed{0};
  std::atomic<int> flushed{0};
  std::string last_reason;
  std::vector<std::string> rotated;
  std::vector<std::string> finished_paths;
  DumpResult last_result;
};

class PublishingTriggerPlugin final : public RecordingTriggerPlugin {
 public:
  enum Stage : uint8_t { kOnTrigger, kOnFirstFinished };

  PublishingTriggerPlugin(vlink::Publisher<vlink::Bytes>* publisher, Stage stage, int count, int interval_ms = 0)
      : publisher_(publisher), stage_(stage), count_(count), interval_ms_(interval_ms) {}

  void on_trigger(const TriggerContext& context) override {
    RecordingTriggerPlugin::on_trigger(context);

    if (stage_ == kOnTrigger) {
      publish_frames();
    }
  }

  void on_dump_finished(const DumpResult& result) override {
    if (stage_ == kOnFirstFinished && finished.load() == 0) {
      publish_frames();
    }

    RecordingTriggerPlugin::on_dump_finished(result);
  }

  void on_frame(const Frame& frame, const DumpContext& context) override {
    RecordingTriggerPlugin::on_frame(frame, context);

    if (frame.data.empty()) {
      return;
    }

    if (frame.data[0] == 0x71) {
      ++original_frames;
    } else if (frame.data[0] == 0x51) {
      ++hook_frames;
    }
  }

  std::atomic<int> original_frames{0};
  std::atomic<int> hook_frames{0};

 private:
  void publish_frames() {
    const vlink::Bytes payload{0x51, 0x52, 0x53, 0x54};

    for (int index = 0; index < count_; ++index) {
      publisher_->publish(payload);

      if (interval_ms_ > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms_));
      }
    }
  }

  vlink::Publisher<vlink::Bytes>* publisher_;
  Stage stage_;
  int count_;
  int interval_ms_;
};

class CountingBagPlugin final : public vlink::BagPluginInterface {
 public:
  void on_read(const Frame& frame) override {
    ++reads;
    do_callback(frame);
  }

  void on_write(const Frame& frame) override {
    if (throw_on_write) {
      throw std::runtime_error("write failed");
    }

    ++writes;
    do_callback(frame);
  }

  void flush() override {
    if (emit_invalid_tail) {
      do_callback(Frame{});
    }
  }

  bool throw_on_write{false};
  bool emit_invalid_tail{false};
  std::atomic<int> reads{0};
  std::atomic<int> writes{0};
};

class ReorderBagPlugin final : public vlink::BagPluginInterface {
 public:
  ReorderBagPlugin() : processor_(make_config()) {
    processor_.register_output_callback([this](const Frame& frame) { do_callback(frame); });
  }

  void on_read(const Frame& frame) override { do_callback(frame); }

  void on_write(const Frame& frame) override {
    int64_t data_timestamp = 0;
    std::memcpy(&data_timestamp, frame.data.data(), sizeof(data_timestamp));
    processor_.push(data_timestamp, frame);
  }

  void on_reset() override { processor_.reset(); }

  void flush() override { processor_.flush(); }

 private:
  static vlink::BagProcessor::Config make_config() {
    vlink::BagProcessor::Config config;
    config.min_cache_time = 60'000;
    return config;
  }

  vlink::BagProcessor processor_;
};

vlink::Bytes make_data_timestamp(int64_t timestamp) {
  auto data = vlink::Bytes::create(sizeof(timestamp));
  std::memcpy(data.data(), &timestamp, sizeof(timestamp));
  return data;
}

TEST_SUITE("extension-TriggerRecorder") {
  TEST_CASE("construction rejects an empty raw subscriber factory") {
    vlink::TriggerRecorder::Config config;

    CHECK_THROWS(vlink::TriggerRecorder(config, nullptr));
  }

  TEST_CASE("construction rejects unsafe numeric limits") {
    ScratchDir scratch("invalid-limits");

    vlink::TriggerRecorder::Config config;
    config.dump_dir = scratch.path;

    SUBCASE("window conversion would overflow") { config.default_pre_ms = std::numeric_limits<int64_t>::max(); }
    SUBCASE("global byte cap is negative") { config.max_cache_size = -1; }

    CHECK_THROWS(vlink::TriggerRecorder(config, make_raw_sub_factory()));
  }

  TEST_CASE("construction rejects a dump path that is a regular file") {
    ScratchDir scratch("dump-path-file");
    const std::string path = scratch.path + "/blocked";
    std::error_code ec;
    std::filesystem::create_directories(scratch.path, ec);
    REQUIRE_FALSE(ec);

    std::ofstream file(path);
    REQUIRE(file.is_open());
    file.close();

    vlink::TriggerRecorder::Config config;
    config.dump_dir = path;

    CHECK_THROWS(vlink::TriggerRecorder(config, make_raw_sub_factory()));
  }

  TEST_CASE("discovery restarts with the inherited message-loop lifecycle") {
    const std::string url = "intra://__trigger_test_restart__";
    vlink::Publisher<vlink::Bytes> pub(url);

    vlink::TriggerRecorder::Config config;
    config.dump_dir.clear();
    config.whitelist = {url};
    vlink::TriggerRecorder recorder(config, make_raw_sub_factory());

    REQUIRE(recorder.async_run());
    REQUIRE(wait_until_ready(recorder));
    CHECK_FALSE(recorder.async_run());

    if (!pub.wait_for_subscribers(3s)) {
      MESSAGE("multicast discovery unavailable; skipping the restart assertion");
      return;
    }

    recorder.quit();
    REQUIRE(recorder.wait_for_quit(5000));
    CHECK_FALSE(recorder.is_running());
    CHECK_FALSE(recorder.dump());
    REQUIRE(common_test::wait_until([&pub] { return !pub.has_subscribers(); }, 2s));

    REQUIRE(recorder.async_run());
    REQUIRE(wait_until_ready(recorder));
    CHECK(pub.wait_for_subscribers(3s));
    recorder.quit();
    recorder.wait_for_quit();
  }

  TEST_CASE("an empty window dump still writes a readable bag and drives every trigger-plugin hook") {
    ScratchDir scratch("empty-dump");

    vlink::TriggerRecorder::Config config;
    config.dump_dir = scratch.path;
    config.default_pre_ms = -5;
    config.default_post_ms = -5;
    config.retention_guard_ms = -5;
    config.enable_compress = false;
    config.whitelist = {"intra://__trigger_test_absent__"};

    vlink::TriggerRecorder recorder(config, make_raw_sub_factory());

    auto plugin = std::make_shared<RecordingTriggerPlugin>();
    recorder.bind_trigger_interface(plugin);

    auto bag_plugin = std::make_shared<CountingBagPlugin>();
    recorder.bind_bag_interface(bag_plugin);
    recorder.clear_bag_interface();
    recorder.bind_bag_interface(bag_plugin);
    CHECK_FALSE(recorder.is_running());
    CHECK_FALSE(recorder.is_dumping());
    CHECK_FALSE(recorder.dump());
    REQUIRE(recorder.async_run());
    REQUIRE(wait_until_ready(recorder));
    CHECK_EQ(plugin->started.load(), 1);

    const std::string out = scratch.path + "/manual" + common_test::kBagSuffixes[0];

    vlink::TriggerRecorder::TriggerParams params;
    params.pre_ms = std::numeric_limits<int64_t>::max();
    CHECK_FALSE(recorder.dump(params));
    CHECK_FALSE(recorder.is_dumping());

    params.pre_ms = 0;
    params.reason = "manual";
    params.out_file = out;

    REQUIRE(recorder.dump(params, params.out_file));
    CHECK_EQ(params.out_file, out);
    REQUIRE(wait_until_idle(recorder));

    recorder.quit();
    recorder.wait_for_quit();

    CHECK_EQ(plugin->triggered.load(), 1);
    CHECK_EQ(plugin->last_reason, "manual");
    CHECK_EQ(plugin->dump_started.load(), 1);
    CHECK_EQ(plugin->finished.load(), 1);
    CHECK_EQ(plugin->failed.load(), 0);
    CHECK_EQ(plugin->frames.load(), 0);
    CHECK_EQ(plugin->stopped.load(), 1);
    CHECK_EQ(plugin->last_result.path, out);
    CHECK(plugin->last_result.success);
    CHECK_EQ(plugin->last_result.frame_count, 0);
    CHECK_EQ(plugin->last_result.url_count, 0);

    CHECK_EQ(bag_plugin->writes.load(), 0);

    REQUIRE(std::filesystem::exists(out));

    auto reader = vlink::BagReader::create(out);
    REQUIRE(reader != nullptr);
    CHECK_EQ(reader->get_info().message_count, 0);
  }

  TEST_CASE("a delayed dump rejected by a full timer set clears its dump state") {
    ScratchDir scratch("timer-full");
    const std::string url = "intra://__trigger_test_timer_full__";
    vlink::Publisher<vlink::Bytes> pub(url);

    vlink::TriggerRecorder::Config config;
    config.dump_dir = scratch.path;
    config.default_pre_ms = 0;
    config.default_post_ms = 100;
    config.retention_guard_ms = 0;
    config.whitelist = {url};

    vlink::TriggerRecorder recorder(config, make_raw_sub_factory());
    REQUIRE(recorder.async_run());
    REQUIRE(wait_until_ready(recorder));

    if (!pub.wait_for_subscribers(3s)) {
      MESSAGE("multicast discovery unavailable; skipping the timer-capacity assertion");
      return;
    }

    std::vector<std::unique_ptr<vlink::Timer>> timers;
    bool scheduling_rejected = false;

    for (int attempt = 0; attempt < 100 && !scheduling_rejected; ++attempt) {
      while (true) {
        auto timer = std::make_unique<vlink::Timer>();

        if (!timer->attach(&recorder)) {
          break;
        }

        timers.push_back(std::move(timer));
      }

      REQUIRE_FALSE(timers.empty());
      std::string path;
      scheduling_rejected = !recorder.dump({}, path);
      CHECK_EQ(path.empty(), scheduling_rejected);

      if (!scheduling_rejected) {
        timers.clear();
        REQUIRE(wait_until_idle(recorder));
        std::this_thread::sleep_for(5ms);
      }
    }

    REQUIRE(scheduling_rejected);
    CHECK_FALSE(recorder.is_dumping());

    timers.clear();
    recorder.quit();
    recorder.wait_for_quit();
  }

  TEST_CASE("quit and clock reset abandon a dump still waiting for its post window") {
    RestoreClock restore_clock;
    ScratchDir scratch("quit-post-window");
    const std::string url = "intra://__trigger_test_quit_post__";
    const std::string sync_url = url + "/ready";
    const std::string out = scratch.path + "/quit-post" + common_test::kBagSuffixes[0];
    vlink::Publisher<vlink::Bytes> pub(url);

    vlink::TriggerRecorder::Config config;
    config.dump_dir = scratch.path;
    config.default_pre_ms = 0;
    config.default_post_ms = 300;
    config.retention_guard_ms = 0;
    config.enable_compress = false;
    config.whitelist = {url, sync_url};

    vlink::TriggerRecorder recorder(config, make_raw_sub_factory());
    auto plugin = std::make_shared<RecordingTriggerPlugin>();
    recorder.bind_trigger_interface(plugin);
    REQUIRE(recorder.async_run());
    REQUIRE(wait_until_ready(recorder));

    if (!pub.wait_for_subscribers(3s)) {
      MESSAGE("multicast discovery unavailable; skipping the pending-dump assertion");
      return;
    }

    vlink::Publisher<vlink::Bytes> sync_pub(sync_url);
    REQUIRE(sync_pub.wait_for_subscribers(3s));

    vlink::TriggerRecorder::TriggerParams params;
    params.reason = "quit-post";
    params.out_file = out;

    SUBCASE("rewind to a paused epoch without any new frames") {
      vlink::Clock::use_sim_clock(500'000'000ULL, 1.0, true);
      REQUIRE(recorder.dump(params));
      REQUIRE(recorder.is_dumping());
      recorder.set_sim_lock(false);
      recorder.set_sim_lock(true);
      REQUIRE(vlink::Clock::set_now_ns(0U));
      REQUIRE(wait_until_idle(recorder, 2000));
      REQUIRE_EQ(plugin->failed.load(), 1);
      CHECK_EQ(plugin->last_result.error, "clock changed during capture");
      CHECK_FALSE(std::filesystem::exists(out));

      vlink::Clock::use_system_clock();
      recorder.set_sim_lock(false);
      const auto start = std::chrono::steady_clock::now();
      REQUIRE(recorder.dump(params));
      REQUIRE(wait_until_idle(recorder, 2000));
      CHECK_GE(std::chrono::steady_clock::now() - start, 300ms);
      CHECK_EQ(plugin->finished.load(), 1);
      CHECK_EQ(plugin->failed.load(), 1);
      recorder.quit();
      recorder.wait_for_quit();
    }

    SUBCASE("paused shutdown drains queued writes and abandons the pending post window") {
      vlink::Clock::use_sim_clock(0U, 1.0, true);
      params.post_ms = 0;
      params.out_file = scratch.path + "/immediate" + common_test::kBagSuffixes[0];
      REQUIRE(recorder.dump(params));
      REQUIRE(recorder.wait_for_idle(5000));
      REQUIRE_EQ(plugin->finished.load(), 1);
      CHECK(std::filesystem::exists(params.out_file));

      params.post_ms = 300;
      params.out_file = scratch.path + "/due" + common_test::kBagSuffixes[0];
      REQUIRE(recorder.dump(params));
      REQUIRE(vlink::Clock::advance_ns(300'000'000ULL));
      REQUIRE(recorder.post_task([]() {}));
      REQUIRE(recorder.wait_for_idle(5000));
      REQUIRE_EQ(plugin->finished.load(), 2);
      CHECK(std::filesystem::exists(params.out_file));

      params.out_file = out;
      REQUIRE(recorder.dump(params));
      REQUIRE(recorder.post_task([]() {}));
      REQUIRE(recorder.wait_for_idle(5000));
      REQUIRE(recorder.is_dumping());
      recorder.quit();
      REQUIRE(recorder.wait_for_quit(5000));
      REQUIRE_EQ(plugin->failed.load(), 1);
      CHECK_EQ(plugin->last_result.error, "dump abandoned at shutdown");
      CHECK_FALSE(std::filesystem::exists(out));
    }

    SUBCASE("quit") {
      auto stopped = recorder.invoke_task([&recorder, params = std::move(params)] {
        return recorder.dump(params) && recorder.is_dumping() && !recorder.dump() && recorder.quit();
      });
      REQUIRE(stopped.wait_for(std::chrono::milliseconds(5000)) == std::future_status::ready);
      REQUIRE(stopped.get());
      REQUIRE(recorder.wait_for_quit(5000));
      CHECK_EQ(plugin->finished.load(), 0);
      REQUIRE_EQ(plugin->failed.load(), 1);
      CHECK_EQ(plugin->last_result.reason, "quit-post");
      CHECK_EQ(plugin->last_result.path, out);
      CHECK_EQ(plugin->last_result.error, "dump abandoned at shutdown");
      CHECK_EQ(plugin->stopped.load(), 1);

      std::this_thread::sleep_for(std::chrono::milliseconds(350));
      REQUIRE(recorder.async_run());
      REQUIRE(wait_until_ready(recorder));
      CHECK_EQ(plugin->started.load(), 2);
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      CHECK_FALSE(std::filesystem::exists(out));
      recorder.quit();
      recorder.wait_for_quit();

      CHECK_FALSE(std::filesystem::exists(out));
      CHECK_EQ(plugin->finished.load(), 0);
      CHECK_EQ(plugin->failed.load(), 1);
      CHECK_EQ(plugin->stopped.load(), 2);
    }
  }

  TEST_CASE("a slow on_trigger hook cannot evict the already captured pre window") {
    ScratchDir scratch("slow-trigger-hook");
    const std::string url = "intra://__trigger_test_slow_hook__";
    const std::string out = scratch.path + "/slow-hook" + common_test::kBagSuffixes[0];
    vlink::Publisher<vlink::Bytes> pub(url);

    vlink::TriggerRecorder::Config config;
    config.dump_dir = scratch.path;
    config.default_pre_ms = 500;
    config.default_post_ms = 0;
    config.retention_guard_ms = 0;
    config.enable_compress = false;
    config.whitelist = {url};

    vlink::TriggerRecorder recorder(config, make_raw_sub_factory());
    auto plugin = std::make_shared<PublishingTriggerPlugin>(&pub, PublishingTriggerPlugin::kOnTrigger, 80, 10);
    recorder.bind_trigger_interface(plugin);
    REQUIRE(recorder.async_run());
    REQUIRE(wait_until_ready(recorder));

    if (!pub.wait_for_subscribers(3s)) {
      MESSAGE("multicast discovery unavailable; skipping the slow-hook data assertion");
      return;
    }

    const vlink::Bytes payload{0x71, 0x72, 0x73};

    for (int index = 0; index < 50; ++index) {
      CHECK(pub.publish(payload));
      std::this_thread::sleep_for(5ms);
    }

    vlink::TriggerRecorder::TriggerParams params;
    params.reason = "slow-hook";
    params.out_file = out;
    REQUIRE(recorder.dump(params));
    REQUIRE(wait_until_idle(recorder, 6000));
    recorder.quit();
    recorder.wait_for_quit();

    REQUIRE_EQ(plugin->finished.load(), 1);
    CHECK_GT(plugin->last_result.frame_count, 0);
    CHECK_GT(plugin->original_frames.load(), 0);
    CHECK_EQ(plugin->hook_frames.load(), 0);
  }

  TEST_CASE("busy_skip_data ends when the writer closes before post-write hooks") {
    ScratchDir scratch("busy-finished-hook");
    const std::string url = "intra://__trigger_test_busy_hook__#direct";
    const std::string sync_url = "intra://__trigger_test_busy_ready__";
    vlink::Publisher<vlink::Bytes> pub(url);

    vlink::TriggerRecorder::Config config;
    config.dump_dir = scratch.path;
    config.default_pre_ms = 2000;
    config.default_post_ms = 0;
    config.retention_guard_ms = 0;
    config.enable_compress = false;
    config.busy_skip_data = true;
    config.whitelist = {url, sync_url};

    vlink::TriggerRecorder recorder(config, make_raw_sub_factory());
    auto plugin = std::make_shared<PublishingTriggerPlugin>(&pub, PublishingTriggerPlugin::kOnFirstFinished, 20);
    recorder.bind_trigger_interface(plugin);
    REQUIRE(recorder.async_run());
    REQUIRE(wait_until_ready(recorder));

    if (!pub.wait_for_subscribers(3s)) {
      MESSAGE("multicast discovery unavailable; skipping the busy-hook data assertion");
      return;
    }

    vlink::Publisher<vlink::Bytes> sync_pub(sync_url);
    REQUIRE(sync_pub.wait_for_subscribers(3s));

    vlink::TriggerRecorder::TriggerParams first;
    first.whitelist = {url};
    first.out_file = scratch.path + "/first" + common_test::kBagSuffixes[0];
    REQUIRE(recorder.dump(first));
    REQUIRE(wait_until_idle(recorder, 5000));

    vlink::TriggerRecorder::TriggerParams second;
    second.whitelist = {url};
    second.out_file = scratch.path + "/second" + common_test::kBagSuffixes[0];
    REQUIRE(recorder.dump(second));
    REQUIRE(wait_until_idle(recorder, 5000));
    recorder.quit();
    recorder.wait_for_quit();

    REQUIRE_EQ(plugin->finished.load(), 2);
    CHECK_GT(plugin->last_result.frame_count, 0);

    auto reader = vlink::BagReader::create(second.out_file);
    REQUIRE(reader != nullptr);
    CHECK_GT(reader->get_info().message_count, 0);
  }

  TEST_CASE("generated paths sanitize separators, avoid collisions and rotate only after successful writes") {
    ScratchDir scratch("unique-name");

    vlink::TriggerRecorder::Config config;
    config.file_type = vlink::TriggerRecorder::kVcap;
#ifdef VLINK_TEST_SUPPORT_SQLITE
    SUBCASE("vdb") { config.file_type = vlink::TriggerRecorder::kVdb; }
    SUBCASE("vcap") { config.file_type = vlink::TriggerRecorder::kVcap; }
#endif
    const std::string suffix = config.file_type == vlink::TriggerRecorder::kVcap ? ".vcap" : ".vdb";

    config.dump_dir = scratch.path;
    config.max_dump_file_count = 2;
    config.default_post_ms = 0;
    config.whitelist = {"intra://__trigger_test_absent__"};

    vlink::TriggerRecorder recorder(config, make_raw_sub_factory());
    auto plugin = std::make_shared<RecordingTriggerPlugin>();
    recorder.bind_trigger_interface(plugin);
    auto bag_plugin = std::make_shared<CountingBagPlugin>();
    recorder.bind_bag_interface(bag_plugin);
    REQUIRE(recorder.async_run());
    REQUIRE(wait_until_ready(recorder));

    vlink::TriggerRecorder::TriggerParams params;
    params.name_hint = "front/camera\\event";

    for (int i = 0; i < 3; ++i) {
      REQUIRE(recorder.dump(params));
      REQUIRE(wait_until_idle(recorder));
    }

    bag_plugin->emit_invalid_tail = true;
    params.name_hint = "failed";
    std::string failed_path;
    REQUIRE(recorder.dump(params, failed_path));
    REQUIRE(wait_until_idle(recorder));
    REQUIRE_EQ(plugin->failed.load(), 1);
    CHECK_EQ(plugin->last_result.error, "writer persistence failure");
    CHECK_FALSE(std::filesystem::exists(failed_path));

    const auto& paths = plugin->finished_paths;
    REQUIRE_EQ(paths.size(), 3u);
    CHECK(vlink::Helpers::has_endwith(paths[0], "front_camera_event" + suffix));
    CHECK(vlink::Helpers::has_endwith(paths[1], "front_camera_event_1" + suffix));
    REQUIRE_EQ(plugin->rotated.size(), 1u);
    CHECK_EQ(std::filesystem::path(plugin->rotated.front()), std::filesystem::path(paths.front()));
    CHECK_FALSE(std::filesystem::exists(paths[0]));
    CHECK(std::filesystem::exists(paths[1]));
    CHECK(std::filesystem::exists(paths[2]));

    bag_plugin->emit_invalid_tail = false;
    REQUIRE(recorder.dump(params));
    REQUIRE(wait_until_idle(recorder));
    REQUIRE_EQ(paths.size(), 4u);
    CHECK_EQ(paths.back(), failed_path);
    CHECK_EQ(plugin->rotated.size(), 2u);
    CHECK(std::filesystem::exists(paths[2]));
    CHECK(std::filesystem::exists(paths[3]));

    params.name_hint = "occupied";
    auto occupied = recorder.invoke_task([&recorder, &params]() {
      std::string path;

      if (!recorder.dump(params, path)) {
        return false;
      }

      std::ofstream file(path, std::ios::binary);
      file << "keep";
      return file.good();
    });
    REQUIRE(occupied.get());
    REQUIRE(wait_until_idle(recorder));
    REQUIRE_EQ(plugin->failed.load(), 2);
    CHECK_EQ(std::filesystem::file_size(plugin->last_result.path), 4u);
    CHECK_EQ(plugin->rotated.size(), 2u);

    bag_plugin->register_callback([](const Frame&) {});
    params.name_hint = "conflict";
#ifndef _WIN32
    std::filesystem::create_symlink("missing", scratch.path + "/conflict" + suffix);
#endif
    REQUIRE(recorder.dump(params, failed_path));
    REQUIRE(wait_until_idle(recorder));
#ifndef _WIN32
    CHECK(vlink::Helpers::has_endwith(failed_path, "conflict_1" + suffix));
#endif
    REQUIRE_EQ(plugin->failed.load(), 3);
    CHECK_FALSE(std::filesystem::exists(failed_path));

    params.out_file = scratch.path + "/explicit" + suffix;
    REQUIRE(recorder.dump(params));
    REQUIRE(wait_until_idle(recorder));
    REQUIRE_EQ(plugin->failed.load(), 4);
    CHECK(std::filesystem::exists(params.out_file));
    CHECK_EQ(plugin->rotated.size(), 2u);

    recorder.quit();
    recorder.wait_for_quit();
  }

  TEST_CASE("mixed Event and Field trigger dumps preserve actions and payloads during playback") {
    for (const std::string_view suffix : common_test::kBagSuffixes) {
      ScratchDir scratch("mixed-actions");
      const std::string event_url = "intra://__trigger_test_event__#direct";
      const std::string field_url = "intra://__trigger_test_field__#direct";
      const std::string empty_url = "intra://__trigger_test_empty__#direct";
      vlink::Publisher<vlink::Bytes> empty_pub(empty_url);
      vlink::Publisher<vlink::Bytes> event_pub(event_url);
      vlink::Subscriber<vlink::Bytes> event_observer(event_url);
      event_observer.mark_as_getter();
      vlink::Publisher<vlink::Bytes> field_pub(field_url, vlink::InitType::kWithoutInit);
      field_pub.set_ser_type("", vlink::SchemaType::kUnknown);
      field_pub.mark_as_setter();
      REQUIRE(field_pub.init());
      REQUIRE(field_pub.get_ser_type().empty());

      vlink::TriggerRecorder::Config config;
      config.dump_dir = scratch.path;
      config.default_pre_ms = 4000;
      config.default_post_ms = 0;
      config.enable_compress = false;
      config.whitelist = {event_url, field_url, empty_url};
      config.file_type = vlink::TriggerRecorder::kVcap;
      config.url_overrides[empty_url].only_back = true;

      std::unordered_map<std::string, vlink::TriggerRecorder::CaptureInfo> captures;
      vlink::TriggerRecorder::TriggerParams params;
      std::string path;
      vlink::TriggerRecorder recorder(config, make_raw_sub_factory());

      auto plugin = std::make_shared<RecordingTriggerPlugin>();
      recorder.bind_trigger_interface(plugin);
      auto bag_plugin = std::make_shared<CountingBagPlugin>();

      if (suffix == ".vcap") {
        recorder.bind_bag_interface(bag_plugin);
      }

      REQUIRE(recorder.async_run());
      REQUIRE(wait_until_ready(recorder));

      if (!event_pub.wait_for_subscribers(3s) || !field_pub.wait_for_subscribers(3s)) {
        MESSAGE("multicast discovery unavailable; skipping the mixed-action playback assertions");
        continue;
      }

      REQUIRE(empty_pub.wait_for_subscribers(3s));
      REQUIRE(wait_until_ready(recorder));

      const vlink::Bytes event_payload{0x11, 0x22};
      const vlink::Bytes field_payload{0x33, 0x44};
      for (int index = 0; index < 3; ++index) {
        REQUIRE(field_pub.publish(field_payload));
        std::this_thread::sleep_for(5ms);
        REQUIRE(event_pub.publish(event_payload));
        std::this_thread::sleep_for(5ms);
      }

      if (suffix == ".vcap") {
        bag_plugin->throw_on_write = true;
        REQUIRE(recorder.dump(params, path));
        REQUIRE(wait_until_idle(recorder));
        CHECK_EQ(plugin->failed.load(), 1);
        CHECK_EQ(plugin->finished.load(), 0);
        CHECK_FALSE(std::filesystem::exists(path));
        bag_plugin->throw_on_write = false;
      }

      params.out_file = scratch.path + "/mixed" + std::string(suffix);
      params.pre_ms = 3000;
      REQUIRE(recorder.dump(params, path, [&captures, &path, &params](const std::string& url, const auto& info) {
        if (path == params.out_file) {
          captures.emplace(url, info);
        }
      }));
      REQUIRE(wait_until_idle(recorder, 8000));
      recorder.quit();
      recorder.wait_for_quit();

      CHECK_EQ(path, params.out_file);
      REQUIRE_EQ(captures.size(), 3U);
      CHECK_EQ(captures.at(empty_url).pre_ms, 0);
      CHECK_EQ(captures.at(empty_url).frame_count, 0);
      CHECK_EQ(plugin->frames.load(), 6);
      CHECK_EQ(bag_plugin->writes.load(), suffix == ".vcap" ? 6 : 0);
      CHECK_EQ(bag_plugin->reads.load(), 0);
      CHECK_EQ(plugin->last_result.url_count, 3);
      std::vector<vlink::Frame> played;
      std::atomic<bool> finished{false};
      auto reader = vlink::BagReader::create(params.out_file);
      REQUIRE(reader != nullptr);
      REQUIRE_EQ(reader->get_info().url_metas.size(), 2u);
      for (const auto& meta : reader->get_info().url_metas) {
        REQUIRE((meta.url == event_url || meta.url == field_url));
        const bool is_field = meta.url == field_url;
        CHECK_EQ(meta.url_type, is_field ? "Field" : "Event");
        CHECK_EQ(meta.ser_type, "raw");
        CHECK(meta.schema_type == vlink::SchemaType::kRaw);

        if (suffix == ".vcap") {
          CHECK(meta.action_type == (is_field ? vlink::ActionType::kGet : vlink::ActionType::kSubscribe));
        } else {
          CHECK(meta.action_type == vlink::ActionType::kUnknownAction);
        }

        CHECK_EQ(meta.count, 3u);
        CHECK_EQ(meta.loss, -1.0);
      }

      reader->register_output_callback([&](const vlink::Frame& output) { played.push_back(output); });
      reader->register_finish_callback([&](bool interrupted) {
        CHECK_FALSE(interrupted);
        finished.store(true, std::memory_order_release);
      });
      REQUIRE(reader->async_run());
      CHECK(reader->check().get());
      vlink::BagReader::Config play_config;
      play_config.force_delay = 0;
      reader->play(play_config);
      REQUIRE(common_test::wait_until([&] { return finished.load(std::memory_order_acquire); }, 3s));
      REQUIRE(reader->wait_for_idle(3000));
      reader->quit();
      REQUIRE(reader->wait_for_quit(3000));
      REQUIRE_EQ(played.size(), 6u);
      for (size_t index = 0; index < played.size(); ++index) {
        const bool is_field = index % 2 == 0;
        const auto& captured = played[index];
        CHECK_EQ(captured.ser_type, "raw");
        CHECK(captured.schema_type == vlink::SchemaType::kRaw);
        CHECK_EQ(captured.url, is_field ? field_url : event_url);
        CHECK(captured.action_type == (is_field ? vlink::ActionType::kGet : vlink::ActionType::kSubscribe));
        CHECK(captured.data == (is_field ? field_payload : event_payload));

        if (index > 0) {
          CHECK_GE(captured.timestamp, played[index - 1].timestamp);
        }
      }

      for (size_t i = 0; i < 2U; ++i) {
        const auto& capture = captures.at(played[i].url);
        CHECK_EQ(capture.pre_ms, 3000);
        CHECK_EQ(capture.post_ms, 0);
        CHECK_EQ(capture.frame_count, 3);
        CHECK_LE(capture.last_us, 0);
        CHECK_EQ(capture.last_us - capture.first_us, played[i + 4].timestamp - played[i].timestamp);
        CHECK_EQ(capture.max_gap_us, std::max(played[i + 2].timestamp - played[i].timestamp,
                                              played[i + 4].timestamp - played[i + 2].timestamp));
      }
    }
  }

  TEST_CASE("per-trigger whitelist and blacklist can be applied together") {
    ScratchDir scratch("dump-url-lists");

    const std::string keep_url = "intra://__trigger_test_list_keep__#direct";
    const std::string drop_url = "intra://__trigger_test_list_drop__#direct";
    const std::string outside_url = "intra://__trigger_test_list_outside__#direct";
    const std::string sync_url = "intra://__trigger_test_list_ready__";
    vlink::Publisher<vlink::Bytes> keep_pub(keep_url);
    vlink::Publisher<vlink::Bytes> drop_pub(drop_url);
    vlink::Publisher<vlink::Bytes> outside_pub(outside_url);

    vlink::TriggerRecorder::Config config;
    config.dump_dir = scratch.path;
    config.default_pre_ms = 4000;
    config.default_post_ms = 0;
    config.enable_compress = false;
    config.whitelist = {keep_url, drop_url, outside_url, sync_url};

    vlink::TriggerRecorder recorder(config, make_raw_sub_factory());
    REQUIRE(recorder.async_run());
    REQUIRE(wait_until_ready(recorder));

    if (!keep_pub.wait_for_subscribers(3s) || !drop_pub.wait_for_subscribers(3s) ||
        !outside_pub.wait_for_subscribers(3s)) {
      MESSAGE("multicast discovery unavailable; skipping the dump-list assertions");
      return;
    }

    vlink::Publisher<vlink::Bytes> sync_pub(sync_url);
    REQUIRE(sync_pub.wait_for_subscribers(3s));

    const vlink::Bytes payload{0x31, 0x32, 0x33, 0x34};
    for (int index = 0; index < 5; ++index) {
      REQUIRE(keep_pub.publish(payload));
      REQUIRE(drop_pub.publish(payload));
      REQUIRE(outside_pub.publish(payload));
      std::this_thread::sleep_for(5ms);
    }

    const std::string out = scratch.path + "/lists" + common_test::kBagSuffixes[0];
    vlink::TriggerRecorder::TriggerParams params;
    params.out_file = out;
    params.whitelist = {keep_url, drop_url};
    params.blacklist = {drop_url};

    REQUIRE(recorder.dump(params));
    REQUIRE(wait_until_idle(recorder, 8000));
    recorder.quit();
    recorder.wait_for_quit();

    auto reader = vlink::BagReader::create(out);
    REQUIRE(reader != nullptr);
    REQUIRE_EQ(reader->get_info().url_metas.size(), 1u);
    CHECK_EQ(reader->get_info().url_metas.front().url, keep_url);
    CHECK_GT(reader->get_info().message_count, 0);
  }

  TEST_CASE("trigger dumps flush bag-plugin frames in data-time order") {
    ScratchDir scratch("reorder-data-path");

    const std::string url = "intra://__trigger_test_reorder__#direct";
    const std::string sync_url = "intra://__trigger_test_reorder_ready__";
    vlink::Publisher<vlink::Bytes> pub(url);

    vlink::TriggerRecorder::Config config;
    config.dump_dir = scratch.path;
    config.default_pre_ms = 4000;
    config.default_post_ms = 0;
    config.enable_compress = false;
    config.whitelist = {url, sync_url};

    vlink::TriggerRecorder recorder(config, make_raw_sub_factory());
    recorder.bind_bag_interface(std::make_shared<ReorderBagPlugin>());

    REQUIRE(recorder.async_run());
    REQUIRE(wait_until_ready(recorder));

    if (!pub.wait_for_subscribers(3s)) {
      MESSAGE("multicast discovery unavailable; skipping the reorder assertions");
      return;
    }

    vlink::Publisher<vlink::Bytes> sync_pub(sync_url);
    REQUIRE(sync_pub.wait_for_subscribers(3s));

    REQUIRE(pub.publish(make_data_timestamp(3'000)));
    std::this_thread::sleep_for(5ms);
    REQUIRE(pub.publish(make_data_timestamp(1'000)));
    std::this_thread::sleep_for(5ms);
    REQUIRE(pub.publish(make_data_timestamp(2'000)));

    const std::string out = scratch.path + "/reordered" + common_test::kBagSuffixes[0];
    vlink::TriggerRecorder::TriggerParams params;
    params.out_file = out;
    params.whitelist = {url};

    REQUIRE(recorder.dump(params));
    REQUIRE(wait_until_idle(recorder, 8000));
    recorder.quit();
    recorder.wait_for_quit();

    auto reader = vlink::BagReader::create(out);
    REQUIRE(reader != nullptr);
    REQUIRE(reader->open_cursor());

    std::vector<int64_t> timestamps;
    vlink::Frame frame;
    while (reader->read_next(frame)) {
      int64_t timestamp = 0;
      std::memcpy(&timestamp, frame.data.data(), sizeof(timestamp));
      timestamps.emplace_back(timestamp);
    }

    REQUIRE_EQ(timestamps.size(), 3u);
    CHECK_EQ(timestamps[0], 1'000);
    CHECK_EQ(timestamps[1], 2'000);
    CHECK_EQ(timestamps[2], 3'000);
  }

  TEST_CASE("kDropNewest honors per-url max_size and resumes after retention expiry") {
    RestoreClock restore_clock;

    ScratchDir scratch("drop-newest-local-" + vlink::Utils::get_pid_str());
    const std::string url = "intra://__trigger_test_drop_local__#direct";
    const std::string sync_url = "intra://__trigger_test_drop_local_ready__";
    vlink::Publisher<vlink::Bytes> pub(url);

    vlink::TriggerRecorder::Config config;
    config.dump_dir = scratch.path;
    config.file_type = vlink::TriggerRecorder::kVcap;
    config.default_pre_ms = 200;
    config.default_post_ms = 0;
    config.retention_guard_ms = 20;
    config.default_max_size = 256;
    config.overflow = vlink::TriggerRecorder::kDropNewest;
    config.whitelist = {url, sync_url};

    vlink::TriggerRecorder::CaptureInfo capture;
    size_t callbacks = 0U;
    vlink::TriggerRecorder recorder(config, make_raw_sub_factory());
    REQUIRE(recorder.async_run());
    REQUIRE(wait_until_ready(recorder));

    if (!pub.wait_for_subscribers(3s)) {
      MESSAGE("multicast discovery unavailable; skipping kDropNewest local assertions");
      return;
    }

    vlink::Publisher<vlink::Bytes> sync_pub(sync_url);
    REQUIRE(sync_pub.wait_for_subscribers(3s));

    auto make_payload = [](uint8_t tag) {
      vlink::Bytes payload = vlink::Bytes::create(128);
      std::memset(payload.data(), tag, payload.size());
      return payload;
    };

    REQUIRE(pub.publish(make_payload(0x01)));
    REQUIRE(pub.publish(make_payload(0x02)));
    REQUIRE(pub.publish(make_payload(0x03)));

    const std::string out_first = scratch.path + "/first.vcap";
    vlink::TriggerRecorder::TriggerParams params_first;
    params_first.out_file = out_first;
    params_first.whitelist = {url};
    REQUIRE(recorder.dump(params_first));
    REQUIRE(wait_until_idle(recorder, 8000));

    SUBCASE("retention expiry") { std::this_thread::sleep_for(std::chrono::milliseconds(300)); }
    SUBCASE("simulation reset") { vlink::Clock::use_sim_clock(0U, 1.0, true); }

    REQUIRE(pub.publish(make_payload(0x04)));

    const std::string out_second = scratch.path + "/second.vcap";
    vlink::TriggerRecorder::TriggerParams params_second;
    params_second.out_file = out_second;
    params_second.whitelist = {url};
    auto on_capture = [&capture, &callbacks](const std::string&, const auto& info) {
      capture = info;
      ++callbacks;
    };
    std::string path;
    REQUIRE(recorder.dump(params_second, path, on_capture));
    REQUIRE(wait_until_idle(recorder, 8000));
    REQUIRE_EQ(callbacks, 1U);
    CHECK_EQ(capture.frame_count, 1);
    CHECK_EQ(capture.first_us, capture.last_us);

    params_second.out_file = scratch.path + "/unsupported.ext";
    REQUIRE(recorder.dump(params_second, path, on_capture));
    REQUIRE(wait_until_idle(recorder, 8000));

    recorder.quit();
    recorder.wait_for_quit();
    CHECK_EQ(callbacks, 1U);

    auto read_tags = [](const std::string& path) {
      auto reader = vlink::BagReader::create(path);
      REQUIRE(reader != nullptr);
      REQUIRE(reader->open_cursor());

      std::vector<uint8_t> tags;
      vlink::Frame frame;

      while (reader->read_next(frame)) {
        REQUIRE_EQ(frame.data.size(), 128u);
        tags.push_back(frame.data[0]);
      }

      return tags;
    };

    const auto first_tags = read_tags(out_first);
    REQUIRE_EQ(first_tags.size(), 2u);
    CHECK_EQ(first_tags[0], 0x01u);
    CHECK_EQ(first_tags[1], 0x02u);

    if (vlink::Clock::is_sim_active()) {
      auto reader = vlink::BagReader::create(out_second);
      REQUIRE(reader != nullptr);
      CHECK_EQ(reader->get_info().start_timestamp, 0);
    }

    const auto second_tags = read_tags(out_second);
    REQUIRE_EQ(second_tags.size(), 1u);
    CHECK_EQ(second_tags[0], 0x04u);
  }

  TEST_CASE("global cache limits isolate URLs and survive concurrent ingestion") {
    RestoreClock restore_clock;

    for (auto policy : {vlink::TriggerRecorder::kDropNewest, vlink::TriggerRecorder::kCoverOldest}) {
      for (bool concurrent : {false, true}) {
        ScratchDir scratch((policy == vlink::TriggerRecorder::kDropNewest ? "global-drop-" : "global-cover-") +
                           vlink::Utils::get_pid_str());
        const std::string url_a = "intra://__trigger_test_global_a__#direct";
        const std::string url_b = "intra://__trigger_test_global_b__#direct";
        const std::string sync_url = "intra://__trigger_test_global_ready__";
        vlink::Publisher<vlink::Bytes> pub_a(url_a);
        vlink::Publisher<vlink::Bytes> pub_b(url_b);

        vlink::TriggerRecorder::Config config;
        config.dump_dir = scratch.path;
        config.file_type = vlink::TriggerRecorder::kVcap;
        config.default_pre_ms = 5000;
        config.default_post_ms = 0;
        config.max_cache_size = 256;
        config.overflow = policy;
        config.whitelist = {url_a, url_b, sync_url};

        vlink::TriggerRecorder recorder(config, make_raw_sub_factory());
        REQUIRE(recorder.async_run());
        REQUIRE(wait_until_ready(recorder));

        if (!pub_a.wait_for_subscribers(3s) || !pub_b.wait_for_subscribers(3s)) {
          MESSAGE("multicast discovery unavailable; skipping global overflow assertions");
          return;
        }

        vlink::Publisher<vlink::Bytes> sync_pub(sync_url);
        REQUIRE(sync_pub.wait_for_subscribers(3s));

        auto make_payload = [](uint8_t tag) {
          vlink::Bytes payload = vlink::Bytes::create(128);
          std::memset(payload.data(), tag, payload.size());
          return payload;
        };

        if (concurrent) {
          std::atomic<bool> go{false};
          auto worker = [&](vlink::Publisher<vlink::Bytes>& pub, uint8_t tag) {
            auto payload = make_payload(tag);

            while (!go.load(std::memory_order_acquire)) {
            }

            for (int i = 0; i < 64; ++i) {
              pub.publish(payload);
            }
          };

          std::thread t1(worker, std::ref(pub_a), static_cast<uint8_t>(0x11));
          std::thread t2(worker, std::ref(pub_b), static_cast<uint8_t>(0x22));
          go.store(true, std::memory_order_release);
          t1.join();
          t2.join();
        } else {
          REQUIRE(pub_a.publish(make_payload(0xA1)));
          REQUIRE(pub_a.publish(make_payload(0xA2)));
          REQUIRE(pub_b.publish(make_payload(0xB1)));
          REQUIRE(pub_a.publish(make_payload(0xA3)));
        }

        const std::string out = scratch.path + "/global.vcap";
        vlink::TriggerRecorder::TriggerParams params;
        params.out_file = out;
        REQUIRE(recorder.dump(params));
        REQUIRE(wait_until_idle(recorder, 8000));

        if (!concurrent) {
          vlink::Clock::use_sim_clock(1'000'000U, 1.0, true);
          CHECK(pub_a.publish(make_payload(0xA4)));
          CHECK(pub_b.publish(make_payload(0xB1)));
          CHECK(vlink::Clock::set_now_ns(0U));
          CHECK(pub_b.publish(make_payload(0xB2)));
          CHECK(pub_b.publish(make_payload(0xB3)));
          params.out_file = scratch.path + "/reset.vcap";
          CHECK(recorder.dump(params));
          CHECK(wait_until_idle(recorder, 8000));
          vlink::Clock::use_system_clock();

          auto reset = vlink::BagReader::create(params.out_file);
          REQUIRE(reset != nullptr);
          REQUIRE(reset->open_cursor());
          vlink::Frame frame;

          for (auto tag : {0xB2, 0xB3}) {
            REQUIRE(reset->read_next(frame));
            CHECK_EQ(frame.url, url_b);
            REQUIRE_EQ(frame.data.size(), 128U);
            CHECK_EQ(frame.data[0], tag);
          }

          CHECK_FALSE(reset->read_next(frame));
        }

        recorder.quit();
        recorder.wait_for_quit();

        auto reader = vlink::BagReader::create(out);
        REQUIRE(reader != nullptr);
        REQUIRE(reader->open_cursor());

        vlink::Frame frame;
        size_t count = 0;

        while (reader->read_next(frame)) {
          REQUIRE_EQ(frame.data.size(), 128u);

          if (!concurrent) {
            CHECK_EQ(frame.url, url_a);
            CHECK_EQ(frame.data[0], (policy == vlink::TriggerRecorder::kDropNewest ? 0xA1u : 0xA2u) + count);
          }

          ++count;
        }

        CHECK_EQ(count, 2u);
      }
    }
  }
}

// NOLINTEND
