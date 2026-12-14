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
  vlink::Logger::init("launcher_ops_client");

  std::string target;
  std::string restart_unit;
  std::string restart_group;
  vlink::Launcher::TransportConfig transport;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    const bool has_value = i + 1 < argc && argv[i + 1][0] != '\0';
    const bool has_name = has_value && argv[i + 1][0] != '-';

    if ((arg == "-u" || arg == "--url-prefix") && has_value) {
      transport.url_prefix = argv[++i];
    } else if ((arg == "-d" || arg == "--domain-id") && has_value) {
      const int dom = vlink::Helpers::to_int(argv[++i], -1);

      if (dom < 0 || dom > 255) {
        std::cerr << "Invalid --domain-id value (expected 0..255)\n";
        return 1;
      }

      transport.domain_id = dom;
    } else if (arg == "--no-security") {
      transport.security = false;
    } else if ((arg == "-k" || arg == "--key") && has_value) {
      transport.security_key = argv[++i];
    } else if (arg == "--restart-unit" && has_name) {
      restart_unit = argv[++i];
    } else if (arg == "--restart-group" && has_name) {
      restart_group = argv[++i];
    } else if (target.empty() && !arg.empty() && arg[0] != '-') {
      target = arg;
    } else {
      std::cerr << "Usage: example_launcher_ops_client [target] [-u prefix] [-d domain] [--no-security] [-k key] "
                   "[--restart-unit unit] [--restart-group group]\n";
      return 1;
    }
  }

  if (target.empty()) {
    target = "robot-stack-demo";
  }

  std::cout << "=== 1. Discover Live Instances ===\n";

  std::string err;
  const auto instances = vlink::Launcher::list_instances(transport, 800U, &err);

  if (!err.empty()) {
    std::cerr << "Discovery failed: " << err << "\n";
    return 1;
  }

  for (const auto& inst : instances) {
    std::cout << "  instance=" << inst.name << " pid=" << inst.pid << " phase=" << inst.phase
              << " proxy=" << (inst.proxy_enabled ? "on" : "off") << " units=" << inst.running_count << "/"
              << inst.unit_count << "\n";
  }

  const bool restart = !restart_unit.empty() || !restart_group.empty();

  if (!restart) {
    const auto result = vlink::Launcher::wait_instance_ready(target, "", 5000U, transport);

    if (!result.ready) {
      std::cerr << "wait_instance_ready failed: " << result.detail << "\n";
      return 1;
    }

    std::cout << "=== 2. Ready ===\n  " << result.detail << "\n";
  }

  vlink::LauncherClient client(target, transport);
  vlink::Launcher::InstanceInfo info;

  if (!client.query(info, restart ? 0U : 10U, true, 4000U, &err)) {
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
    const bool ok = client.control(vlink::Launcher::ControlOp::kRestartUnit, restart_unit, res, 10000U);
    std::cout << "=== 4. Restart Unit '" << restart_unit << "' ===\n  ok=" << (ok ? "true" : "false")
              << " code=" << res.code << " req=" << res.request_id << " msg=" << res.message << "\n";

    if (!ok) {
      return 1;
    }
  }

  if (!restart_group.empty()) {
    vlink::Launcher::ControlResult res;
    const bool ok = client.control(vlink::Launcher::ControlOp::kRestartGroup, restart_group, res, 10000U);
    std::cout << "=== 4. Restart Group '" << restart_group << "' ===\n  ok=" << (ok ? "true" : "false")
              << " code=" << res.code << " req=" << res.request_id << " msg=" << res.message << "\n";

    if (!ok) {
      return 1;
    }
  }

  if (restart && !client.query(info, 10U, false, 2000U, &err)) {
    std::cerr << "Post-restart query failed: " << err << "\n";
    return 1;
  }

  std::cout << "=== 5. Recent Lifecycle Events ===\n";

  for (const auto& ev : info.events) {
    std::cout << "  #" << ev.seq << " [" << ev.event << "] unit=" << ev.unit << " group=" << ev.group << " "
              << ev.detail << "\n";
  }

  return 0;
}
