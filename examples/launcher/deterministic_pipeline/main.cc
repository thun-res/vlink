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

#include <vlink/base/logger.h>
#include <vlink/base/utils.h>
#include <vlink/external/launcher_server.h>

#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

int main(int argc, char** argv) {
  vlink::Utils::set_console_utf8_output();
  vlink::Logger::init("launcher_pipeline_demo");

  const std::string plugin_dir = (argc > 1) ? std::string(argv[1]) : (vlink::Utils::get_app_dir() + "/../lib");
  std::string manifest_path =
      (argc > 2) ? std::string(argv[2]) : "examples/launcher/deterministic_pipeline/pipeline.toml";

  if (!std::filesystem::exists(manifest_path)) {
    const std::string fallback =
        vlink::Utils::get_app_dir() + "/../../../examples/launcher/deterministic_pipeline/pipeline.toml";

    if (std::filesystem::exists(fallback)) {
      manifest_path = fallback;
    }
  }

  vlink::Launcher launcher;
  std::string err;

  if (!launcher.load_file(manifest_path, &err)) {
    std::cerr << "Failed to load manifest '" << manifest_path << "': " << err << "\n";
    return 1;
  }

  vlink::Launcher::Config cfg = launcher.config();
  cfg.plugin_dirs.insert(cfg.plugin_dirs.begin(), plugin_dir);
  cfg.scheduler.tick_ms = 0U;

  if (!launcher.set_config(std::move(cfg), &err)) {
    std::cerr << "Invalid config: " << err << "\n";
    return 1;
  }

  std::cout << "=== Dependency Graph (DOT) ===\n" << launcher.export_dot() << "\n";

  if (!launcher.start({}, &err)) {
    std::cerr << "Failed to start pipeline: " << err << "\n";
    return 1;
  }

  for (int frame = 1; frame <= 8; ++frame) {
    if (!launcher.step()) {
      std::cerr << "Deterministic step failed at frame " << frame << "\n";
      launcher.stop();
      return 1;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(15));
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
