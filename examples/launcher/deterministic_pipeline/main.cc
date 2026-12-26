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

#include <vlink/base/exception.h>
#include <vlink/base/logger.h>
#include <vlink/base/utils.h>
#include <vlink/extension/bag_reader.h>
#include <vlink/external/launcher_server.h>
#include <vlink/serializer.h>
#include <vlink/setter.h>

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

int main(int argc, char** argv) {
  vlink::Utils::set_console_utf8_output();
  vlink::Logger::init("launcher_pipeline_demo");

  auto* const end = argv + argc;
  auto* const bag = argc > 1 ? std::find(argv + 1, end, std::string_view("--bag")) : end;
  const auto positional = bag - argv;

  if (positional > 3 || (bag != end && end - bag != 2)) {
    std::cerr << "Usage: example_launcher_pipeline [plugin_dir [manifest]] [--bag file]\n";
    return 1;
  }

  const char* bag_path = bag == end ? nullptr : bag[1];
  const std::string manifest_path = positional > 2 ? argv[2] : "examples/launcher/deterministic_pipeline/pipeline.toml";

  vlink::Launcher launcher;
  std::string err;

  if (!launcher.load_file(manifest_path, &err)) {
    std::cerr << "Failed to load manifest '" << manifest_path << "': " << err << "\n";
    return 1;
  }

  auto cfg = launcher.config_snapshot();

  if (positional > 1) {
    cfg.plugin_dirs.emplace(cfg.plugin_dirs.begin(), argv[1]);
  }

  cfg.scheduler.tick_ms = 0U;

  std::shared_ptr<vlink::BagReader> reader;
  std::optional<vlink::Setter<uint64_t>> input;

  if (bag_path) {
    vlink::Utils::unset_env("VLINK_BAG_PATH");
    vlink::BagReader::Config cursor;
    cursor.filter_urls.emplace("intra://ad/camera/front#direct");

    try {
      reader = vlink::BagReader::create(bag_path);
    } catch (const vlink::Exception::RuntimeError& ex) {
      std::cerr << "Failed to open bag '" << bag_path << "': " << ex.what() << "\n";
      return 1;
    }

    if (!reader || !reader->open_cursor(cursor)) {
      std::cerr << "Failed to open bag cursor for '" << bag_path << "'\n";
      return 1;
    }

    input.emplace("intra://ad/replay#direct");

    if (!input->has_inited()) {
      std::cerr << "Failed to initialize replay input\n";
      return 1;
    }

    for (auto& module : cfg.modules) {
      if (module.name == "camera") {
        module.params_json = R"({"replay":true})";
        module.remaps["intra://ad/replay#direct"] = "intra://ad/replay#direct";
      }
    }
  }

  if (!launcher.set_config(std::move(cfg), &err)) {
    std::cerr << "Invalid config: " << err << "\n";
    return 1;
  }

  std::cout << "=== Dependency Graph (DOT) ===\n" << launcher.export_dot() << "\n";

  if (!launcher.start({}, &err)) {
    std::cerr << "Failed to start pipeline: " << err << "\n";
    return 1;
  }

  vlink::Frame record;
  uint64_t count = 0U;

  while (reader ? reader->read_next(record) : count < 8U) {
    if (reader && record.action_type != vlink::ActionType::kSet) {
      continue;
    }

    uint64_t frame = ++count;

    if (reader) {
      if (!vlink::Serializer::deserialize(record.data, frame)) {
        std::cerr << "Expected a uint64_t frame ID at camera record " << count << "\n";
        launcher.stop();
        return 1;
      }

      input->set(frame);
    }

    if (!launcher.step()) {
      std::cerr << "Deterministic step failed at frame " << frame << "\n";
      launcher.stop();
      return 1;
    }

    const auto planner = launcher.unit_status("planner");

    if (!planner || planner->status_text != "planner:frame#" + std::to_string(frame)) {
      std::cerr << "Missing planner output for frame " << frame << "\n";
      launcher.stop();
      return 1;
    }
  }

  if (reader && reader->fail()) {
    std::cerr << "Failed to read bag '" << bag_path << "' after " << count << " camera records\n";
    launcher.stop();
    return 1;
  }

  if (count == 0U) {
    std::cerr << "No Set frames for intra://ad/camera/front#direct in '" << bag_path << "'\n";
    launcher.stop();
    return 1;
  }

  std::cout << "=== DAG Frame Diagnostics ===\n";

  for (const auto& d : launcher.dag_diagnostics()) {
    std::cout << "  [" << d.scheduler << "] task=" << d.name << " runs=" << d.runs << " failures=" << d.failures
              << " last=" << d.last_us << "us max=" << d.max_us << "us\n";
  }

  std::cout << "=== Unit Statuses ===\n";

  for (const auto& st : launcher.status()) {
    std::cout << "  " << st.name << " status=" << st.status_text << "\n";
  }

  launcher.stop();
  return 0;
}
