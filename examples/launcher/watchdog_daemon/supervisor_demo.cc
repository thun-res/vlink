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
#include <iostream>
#include <string>
#include <thread>

static const char* state_label(vlink::Launcher::UnitState state) noexcept {
  switch (state) {
    case vlink::Launcher::UnitState::kStandby:
      return "standby";
    case vlink::Launcher::UnitState::kPending:
      return "pending";
    case vlink::Launcher::UnitState::kStarting:
      return "starting";
    case vlink::Launcher::UnitState::kRunning:
      return "running";
    case vlink::Launcher::UnitState::kStopping:
      return "stopping";
    case vlink::Launcher::UnitState::kStopped:
      return "stopped";
    case vlink::Launcher::UnitState::kFailed:
      return "failed";
  }

  return "unknown";
}

int main(int argc, char** argv) {
  vlink::Utils::set_console_utf8_output();
  vlink::Logger::init("launcher_watchdog_demo");

#ifdef _WIN32
  const std::string service_bin =
      (argc > 1) ? std::string(argv[1]) : (vlink::Utils::get_app_dir() + "/example_launcher_watchdog_service.exe");
#else
  const std::string service_bin =
      (argc > 1) ? std::string(argv[1]) : (vlink::Utils::get_app_dir() + "/example_launcher_watchdog_service");
#endif

  vlink::Launcher::Config cfg;
  cfg.name = "systemd-watchdog-demo";
  cfg.stop_timeout_ms = 1000;
  cfg.proxy.enabled = false;

  vlink::Launcher::ProcessSpec svc;
  svc.name = "heartbeat_daemon";
  svc.cmd = service_bin;
  svc.args = {"--hang-after", "3"};
  svc.notify_ready = true;
  svc.required = true;
  svc.policy.watchdog_ms = 350;
  svc.policy.restart = vlink::Launcher::RestartPolicy::kOnFailure;
  svc.policy.restart_delay_ms = 100;
  svc.policy.max_restarts = 1;
  cfg.processes.push_back(std::move(svc));

  vlink::Launcher launcher;
  std::string err;

  if (!launcher.set_config(std::move(cfg), &err) || !launcher.start({}, &err)) {
    std::cerr << "Failed to start supervised service: " << err << "\n";
    return 1;
  }

  std::cout << "[Supervisor] Service signalled LauncherNotify::ready()! Monitoring status...\n";

  std::thread observer([&launcher]() {
    for (int i = 0; i < 20 && launcher.is_running(); ++i) {
      for (const auto& st : launcher.status()) {
        std::cout << "[Supervisor] unit=" << st.name << " state=" << state_label(st.state) << " pid=" << st.pid
                  << " restarts=" << st.restart_count << " status=\"" << st.status_text << "\"\n";
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
  });

  const int rc = launcher.wait();

  observer.join();

  std::cout << "=== Lifecycle Events ===\n";

  for (const auto& ev : launcher.events(20U)) {
    std::cout << "  #" << ev.seq << " unit=" << ev.unit << " event=" << ev.event << " detail=\"" << ev.detail << "\"\n";
  }

  std::cout << "[Supervisor] Exited after watchdog exhaustion (expected rc=1), actual rc=" << rc << "\n";
  return (rc == 1) ? 0 : 1;
}
