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

#include <vlink/base/helpers.h>
#include <vlink/base/logger.h>
#include <vlink/base/utils.h>
#include <vlink/external/launcher_server.h>

#include <iostream>
#include <string>
#include <string_view>

static const char* unit_state_name(vlink::Launcher::UnitState state) noexcept {
  switch (state) {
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
  vlink::Logger::init("launcher_ops_client");

  std::string target = "robot-stack-demo";
  std::string restart_unit;
  std::string restart_group;
  vlink::Launcher::TransportConfig transport;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);

    if ((arg == "-u" || arg == "--url-prefix") && i + 1 < argc) {
      transport.url_prefix = argv[++i];
    } else if ((arg == "-d" || arg == "--domain-id") && i + 1 < argc) {
      const int dom = vlink::Helpers::to_int(argv[++i], -1);

      if (dom < 0 || dom > 255) {
        std::cerr << "Invalid --domain-id value (expected 0..255)\n";
        return 1;
      }

      transport.domain_id = dom;
    } else if (arg == "--no-security") {
      transport.security = false;
    } else if ((arg == "-k" || arg == "--key") && i + 1 < argc) {
      transport.security_key = argv[++i];
    } else if (arg == "--restart-unit" && i + 1 < argc) {
      restart_unit = argv[++i];
    } else if (arg == "--restart-group" && i + 1 < argc) {
      restart_group = argv[++i];
    } else if (!arg.empty() && arg[0] != '-') {
      target = std::string(arg);
    }
  }

  std::cout << "=== 1. Discover Live Instances ===\n";
  const auto instances = vlink::Launcher::list_instances(transport, 800U);

  for (const auto& inst : instances) {
    std::cout << "  instance=" << inst.name << " pid=" << inst.pid << " phase=" << inst.phase
              << " proxy=" << (inst.proxy_enabled ? "on" : "off") << " units=" << inst.running_count << "/"
              << inst.unit_count << "\n";
  }

  std::string detail;
  std::string err;

  if (!vlink::Launcher::wait_instance_ready(target, "", 5000U, &detail, &err, transport)) {
    std::cerr << "wait_instance_ready failed: " << err << "\n";
    return 1;
  }

  std::cout << "=== 2. Ready ===\n  " << detail << "\n";

  vlink::LauncherClient client(target, transport);
  vlink::Launcher::InstanceInfo info;

  if (!client.query(info, 2000U, &err)) {
    std::cerr << "query failed: " << err << "\n";
    return 1;
  }

  std::cout << "=== 3. Units & DAG Diagnostics ===\n";

  for (const auto& u : info.units) {
    std::cout << "  unit=" << u.name << " group=" << (u.group.empty() ? "-" : u.group)
              << " state=" << unit_state_name(u.state) << " pid=" << u.pid << " limits=" << u.limit_status
              << " status=\"" << u.status_text << "\"\n";
  }

  for (const auto& d : info.dag_tasks) {
    std::cout << "  dag[" << d.scheduler << "] " << d.name << " runs=" << d.runs << " last=" << d.last_us
              << "us max=" << d.max_us << "us\n";
  }

  if (!restart_unit.empty()) {
    vlink::Launcher::ControlResult res;
    const bool ok = client.control(vlink::Launcher::ControlOp::kRestartUnit, restart_unit, res, 10000U, &err);
    std::cout << "=== 4. Restart Unit '" << restart_unit << "' ===\n  ok=" << (ok ? "true" : "false")
              << " code=" << res.code << " req=" << res.request_id << " msg=" << res.message << "\n";

    if (!ok) {
      return 1;
    }
  }

  if (!restart_group.empty()) {
    vlink::Launcher::ControlResult res;
    const bool ok = client.control(vlink::Launcher::ControlOp::kRestartGroup, restart_group, res, 10000U, &err);
    std::cout << "=== 4. Restart Group '" << restart_group << "' ===\n  ok=" << (ok ? "true" : "false")
              << " code=" << res.code << " req=" << res.request_id << " msg=" << res.message << "\n";

    if (!ok) {
      return 1;
    }
  }

  if (!restart_unit.empty() || !restart_group.empty()) {
    vlink::Launcher::InstanceInfo refreshed;

    if (client.query(refreshed, 2000U, &err)) {
      info = std::move(refreshed);
    }
  }

  std::cout << "=== 5. Recent Lifecycle Events ===\n";

  for (const auto& ev : info.events) {
    std::cout << "  #" << ev.seq << " [" << ev.event << "] unit=" << ev.unit << " group=" << ev.group << " "
              << ev.detail << "\n";
  }

  return 0;
}
