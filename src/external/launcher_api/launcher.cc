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
#include <vlink/base/terminal_stream.h>
#include <vlink/base/utils.h>
#include <vlink/external/launcher/launcher.h>
#include <vlink/version.h>
//
#include <argparse/argparse.hpp>
#include <nlohmann/json.hpp>
//
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "./launcher_cli.h"
#include "./launcher_server_common.h"

static void add_filter_args(argparse::ArgumentParser& cmd) {
  cmd.add_argument("--only").default_value(std::string{}).help("Comma-separated unit names to include with deps");
  cmd.add_argument("--skip").default_value(std::string{}).help("Comma-separated unit names to skip");
  cmd.add_argument("--group").default_value(std::string{}).help("Comma-separated group names to include with deps");
  cmd.add_argument("--unit-mode").default_value(std::string{}).help("Override module deployment mode: plugin|process");
}

static void add_transport_args(argparse::ArgumentParser& cmd) {
  cmd.add_argument("-u", "--url-prefix")
      .default_value(std::string{})
      .help("Internal VLink URL prefix (e.g. dds://, shm://, shm2://, zenoh://, shm://robot1/)");
  cmd.add_argument("--announce-url")
      .default_value(std::string{})
      .help("Optional full URL override for announce channel");
  cmd.add_argument("--status-url").default_value(std::string{}).help("Optional full URL override for status RPC");
  cmd.add_argument("--control-url").default_value(std::string{}).help("Optional full URL override for control RPC");
  cmd.add_argument("--notify-url")
      .default_value(std::string{})
      .help("Optional full URL override for host/watchdog notify RPC");
  cmd.add_argument("-d", "--domain-id").scan<'i', int>().default_value(0).help("VLink transport domain ID (0..255)");
  cmd.add_argument("--remote").flag().help("Allow non-loopback LAN transport instead of loopback native_mode");
  cmd.add_argument("--no-security").flag().help("Disable VLink AEAD encryption on internal launcher channels");
  cmd.add_argument("-k", "--key").default_value(std::string{}).help("Optional VLink security key");
  cmd.add_argument("--allow-ip").default_value(std::string{}).help("Explicit bind IP for DDS/Zenoh transport");
  cmd.add_argument("--peer-ip").default_value(std::string{}).help("Explicit unicast peer IP for DDS/Zenoh transport");
}

static void apply_transport_args(const argparse::ArgumentParser& cmd, vlink::Launcher::TransportConfig& cfg) {
  if (cmd.is_used("--url-prefix")) {
    cfg.url_prefix = cmd.get<std::string>("--url-prefix");
  }

  if (cmd.is_used("--announce-url")) {
    cfg.announce_url = cmd.get<std::string>("--announce-url");
  }

  if (cmd.is_used("--status-url")) {
    cfg.status_url = cmd.get<std::string>("--status-url");
  }

  if (cmd.is_used("--control-url")) {
    cfg.control_url = cmd.get<std::string>("--control-url");
  }

  if (cmd.is_used("--notify-url")) {
    cfg.notify_url = cmd.get<std::string>("--notify-url");
  }

  if (cmd.is_used("--domain-id")) {
    cfg.domain_id = cmd.get<int>("--domain-id");
  }

  if (cmd.get<bool>("--remote")) {
    cfg.native_mode = false;
  }

  if (cmd.get<bool>("--no-security")) {
    cfg.security = false;
  }

  if (cmd.is_used("--key")) {
    cfg.security_key = cmd.get<std::string>("--key");
  }

  if (cmd.is_used("--allow-ip")) {
    cfg.allow_ip = cmd.get<std::string>("--allow-ip");
  }

  if (cmd.is_used("--peer-ip")) {
    cfg.peer_ip = cmd.get<std::string>("--peer-ip");
  }
}

static vlink::Launcher::TransportConfig extract_transport_args(const argparse::ArgumentParser& cmd) {
  vlink::Launcher::TransportConfig cfg;
  apply_transport_args(cmd, cfg);
  return cfg;
}

static void add_control_args(argparse::ArgumentParser& cmd, const char* item_arg, const char* item_help) {
  cmd.add_argument("target").help("Launcher instance name or PID");
  cmd.add_argument(item_arg).help(item_help);
  cmd.add_argument("--timeout-ms")
      .scan<'u', uint32_t>()
      .default_value(15000U)
      .help("Maximum wait time for control operation (ms)");
  add_transport_args(cmd);
  cmd.add_argument("--json").flag().help("Output control result as JSON");
  cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");
}

static bool extract_filter(const argparse::ArgumentParser& cmd, vlink::Launcher::Filter& out, std::string& err) {
  out.only = vlink::Helpers::split_any(cmd.get<std::string>("--only"), ",");
  out.skip = vlink::Helpers::split_any(cmd.get<std::string>("--skip"), ",");
  out.groups = vlink::Helpers::split_any(cmd.get<std::string>("--group"), ",");

  if (cmd.is_used("--only") && out.only.empty()) {
    err = "--only requires at least one unit name.";
    return false;
  }

  if (cmd.is_used("--group") && out.groups.empty()) {
    err = "--group requires at least one group name.";
    return false;
  }

  const auto mode_str = cmd.get<std::string>("--unit-mode");

  if (!mode_str.empty()) {
    vlink::Launcher::UnitMode umode = vlink::Launcher::UnitMode::kPlugin;

    if (!vlink::launcher_parse_unit_mode(mode_str, umode)) {
      err = "Invalid --unit-mode '" + mode_str + "' (expected plugin|process).";
      return false;
    }

    out.mode = umode;
  }

  return true;
}

static bool load_and_validate_manifest(const argparse::ArgumentParser& cmd, vlink::Launcher& launcher,
                                       vlink::Launcher::Filter& filter, std::string& err) {
  if (!extract_filter(cmd, filter, err)) {
    return false;
  }

  return vlink::launcher_load_file_with_overrides(launcher, cmd.get<std::string>("config"), {}, filter, &err);
}

static bool parse_cli_env_overrides(const std::vector<std::string>& env_pairs,
                                    std::vector<std::pair<std::string, std::string>>& out_pairs, std::string& err) {
  out_pairs.clear();
  out_pairs.reserve(env_pairs.size());

  for (const auto& pair : env_pairs) {
    const size_t eq = pair.find('=');

    if (eq == std::string::npos || eq == 0U) {
      err = "Invalid --env entry '" + pair + "' (expected KEY=VALUE).";
      return false;
    }

    std::string key = pair.substr(0, eq);
    std::string val = pair.substr(eq + 1U);
    (void)vlink::Utils::set_env(key, val, true);
    out_pairs.emplace_back(std::move(key), std::move(val));
  }

  return true;
}

static bool is_server_subcommand(std::string_view cmd) noexcept {
  return cmd == "run" || cmd == "exec" || cmd == "host";
}

static bool is_cli_subcommand(std::string_view cmd) noexcept {
  return cmd == "validate" || cmd == "inspect" || cmd == "graph" || cmd == "ps" || cmd == "status" || cmd == "top" ||
         cmd == "stop" || cmd == "start-unit" || cmd == "stop-unit" || cmd == "restart-unit" || cmd == "start-group" ||
         cmd == "stop-group" || cmd == "restart-group" || cmd == "wait-ready" || cmd == "events" || cmd == "list";
}

static bool policy_core_equal(const vlink::Launcher::ProcessPolicy& a,
                              const vlink::Launcher::ProcessPolicy& b) noexcept {
  return a.restart == b.restart && a.max_restarts == b.max_restarts && a.restart_delay_ms == b.restart_delay_ms &&
         a.watchdog_ms == b.watchdog_ms;
}

static std::string resolve_policy_source(const vlink::Launcher::ProcessPolicy& eff,
                                         const vlink::Launcher::GroupSpec* grp, std::string_view unit_name) {
  const vlink::Launcher::ProcessPolicy def;

  if (grp != nullptr && !policy_core_equal(grp->policy, def) && policy_core_equal(eff, grp->policy)) {
    return "group '" + grp->name + "'";
  }

  if (policy_core_equal(eff, def)) {
    return "default";
  }

  return "unit '" + std::string(unit_name) + "'";
}

static std::string resolve_limits_source(const vlink::Launcher::ResourceLimit& eff,
                                         const vlink::Launcher::GroupSpec* grp, std::string_view unit_name) {
  if (!eff.enabled()) {
    return "none";
  }

  if (grp != nullptr && grp->policy.limits.enabled() && vlink::launcher_same_resource_limit(eff, grp->policy.limits)) {
    return "group '" + grp->name + "'";
  }

  return "unit '" + std::string(unit_name) + "'";
}

static std::string format_scheduler_summary(const vlink::LauncherScheduler::Config& sched) {
  std::string out =
      std::string(vlink::launcher_to_string(sched.mode)) + "/" + std::string(vlink::launcher_to_string(sched.queue));

  if (sched.mode == vlink::LauncherScheduler::Mode::kMulti && sched.threads > 0U) {
    out += " (" + std::to_string(sched.threads) + " threads)";
  } else if (sched.mode == vlink::LauncherScheduler::Mode::kDeterministic && sched.tick_ms > 0U) {
    out += " (tick=" + std::to_string(sched.tick_ms) + "ms)";
  }

  return out;
}

static int run_control_command(const argparse::ArgumentParser& cmd, vlink::Launcher::ControlOp op, const char* item_arg,
                               std::string_view verb_past) {
  const auto target = cmd.get<std::string>("target");
  const auto item = cmd.get<std::string>(item_arg);
  const auto timeout_ms = cmd.get<uint32_t>("--timeout-ms");
  const bool json_mode = cmd.get<bool>("--json");
  const bool plain_mode = cmd.get<bool>("--plain");
  const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
  const auto transport = extract_transport_args(cmd);

  if (json_mode) {
    vlink::Logger::set_console_level(vlink::Logger::kOff);
  }

  vlink::Launcher::ControlResult res;
  std::string err;
  const bool ok = vlink::Launcher::control_instance(target, op, item, res, timeout_ms, &err, transport);

  if (json_mode) {
    nlohmann::json out{{"ok", ok},
                       {"op", vlink::launcher_to_string(op)},
                       {"instance", target},
                       {"target", item},
                       {"request_id", res.request_id},
                       {"code", res.code},
                       {"message", res.message.empty() ? err : res.message},
                       {"affected_units", res.affected_units},
                       {"hint", res.hint}};
    std::cout << out.dump(2) << "\n";
    return ok ? 0 : 1;
  }

  if (!ok) {
    if (res.message.empty()) {
      res.message = err;
    }

    vlink::cli_print_action_err(res, colorize);
    return 1;
  }

  vlink::cli_print_action_ok(res.message.empty() ? (std::string(verb_past) + " '" + item + "'.") : res.message,
                             colorize);
  return 0;
}

static int handle_inspect_command(const argparse::ArgumentParser& inspect_cmd) {
  vlink::Launcher launcher;
  vlink::Launcher::Filter filter;
  std::string err;

  if (!load_and_validate_manifest(inspect_cmd, launcher, filter, err)) {
    std::cerr << "Error: " << err << "\n";
    return 1;
  }

  const auto& cfg = launcher.config();
  const auto order = launcher.startup_order(filter);
  const std::unordered_set<std::string> active_set(order.begin(), order.end());
  const bool json_mode = inspect_cmd.get<bool>("--json");
  const bool plain_mode = inspect_cmd.get<bool>("--plain");
  const bool colorize = vlink::cli_use_color(json_mode, plain_mode);

  std::unordered_map<std::string, const vlink::Launcher::GroupSpec*> group_map;

  for (const auto& g : cfg.groups) {
    group_map.emplace(g.name, &g);
  }

  std::unordered_map<std::string, size_t> group_proc_mod_counts;

  for (const auto& m : cfg.modules) {
    if (active_set.find(m.name) == active_set.end()) {
      continue;
    }

    if (filter.mode.value_or(m.mode) == vlink::Launcher::UnitMode::kProcess && !m.group.empty()) {
      ++group_proc_mod_counts[m.group];
    }
  }

  struct InspectHost final {
    std::string host_key;
    std::string kind;
    std::string title;
    std::string group;
    std::string scheduler_desc;
    std::string scheduler_source;
    std::string policy_desc;
    std::string policy_source;
    std::string limits_desc;
    std::string limits_source;
    std::string note;
    std::vector<std::string> members;
    std::vector<std::string> member_details;
  };

  std::vector<InspectHost> hosts;
  std::unordered_map<std::string, size_t> host_index;

  auto get_or_add_host = [&hosts, &host_index](const std::string& key) -> InspectHost& {
    const auto it = host_index.find(key);

    if (it != host_index.end()) {
      return hosts[it->second];
    }

    host_index.emplace(key, hosts.size());
    hosts.emplace_back();
    hosts.back().host_key = key;
    return hosts.back();
  };

  auto format_policy_brief = [](const vlink::Launcher::ProcessPolicy& p) -> std::string {
    std::string s = "restart=" + std::string(vlink::launcher_to_string(p.restart));

    if (p.restart != vlink::Launcher::RestartPolicy::kNo) {
      s += " (max=" + std::to_string(p.max_restarts) + ")";
    }

    if (p.watchdog_ms > 0U) {
      s += " watchdog=" + std::to_string(p.watchdog_ms) + "ms";
    }

    return s;
  };

  std::unordered_map<std::string, const vlink::Launcher::ModuleSpec*> mod_map;
  std::unordered_map<std::string, const vlink::Launcher::ProcessSpec*> proc_map;

  for (const auto& m : cfg.modules) {
    mod_map.emplace(m.name, &m);
  }

  for (const auto& p : cfg.processes) {
    proc_map.emplace(p.name, &p);
  }

  for (const auto& name : order) {
    const auto mit = mod_map.find(name);

    if (mit != mod_map.end()) {
      const auto& m = *mit->second;
      const vlink::Launcher::UnitMode eff_mode = filter.mode.value_or(m.mode);
      const auto git = group_map.find(m.group);
      const vlink::Launcher::GroupSpec* grp = (git != group_map.end()) ? git->second : nullptr;

      std::string deps_note;

      if (!m.depends_on.empty()) {
        deps_note += " depends_on=[" + vlink::launcher_join_strings(m.depends_on, ",") + "]";
      }

      if (!m.after.empty()) {
        deps_note += " after=[" + vlink::launcher_join_strings(m.after, ",") + "]";
      }

      if (eff_mode == vlink::Launcher::UnitMode::kPlugin) {
        std::string hkey;
        std::string hkind;
        std::string htitle;
        vlink::LauncherScheduler::Config eff_sched = cfg.scheduler;
        std::string sched_src = "launcher";

        if (m.scheduler.has_value() && m.scheduler->dedicated) {
          hkey = "inproc:unit:" + m.name;
          hkind = "inproc_dedicated";
          htitle = "IN-PROCESS DEDICATED (" + m.name + ")";
          eff_sched = vlink::launcher_resolve_scheduler_config(cfg.scheduler, m.scheduler, m.name);
          sched_src = "unit '" + m.name + "'";
        } else {
          hkey = "inproc:shared";
          hkind = "inproc_shared";
          htitle = "IN-PROCESS SHARED SCHEDULER (launcher '" + cfg.name + "')";
        }

        auto& h = get_or_add_host(hkey);

        if (h.kind.empty()) {
          h.kind = hkind;
          h.title = htitle;
          h.group = m.group;
          h.scheduler_desc = format_scheduler_summary(eff_sched);
          h.scheduler_source = sched_src;
          h.policy_desc = "in-process plugin (no OS restart/cgroup)";
          h.policy_source = "n/a";
          h.limits_desc = "-";
          h.limits_source = "n/a";
        }

        h.members.push_back(m.name);
        std::string detail = m.name + "  plugin  lib=" + m.lib;

        if (!m.class_name.empty()) {
          detail += " class=" + m.class_name;
        }

        if (m.period_ms > 0U) {
          detail += " period=" + std::to_string(m.period_ms) + "ms";
        }

        if (!m.required) {
          detail += " optional";
        }

        detail += deps_note;
        h.member_details.push_back(std::move(detail));
      } else {
        const bool shared_group_host = (!m.group.empty() && group_proc_mod_counts[m.group] > 1U);
        const std::string hkey = shared_group_host ? ("host:group:" + m.group) : ("host:unit:" + m.name);
        auto& h = get_or_add_host(hkey);

        if (h.kind.empty()) {
          h.group = m.group;

          if (shared_group_host) {
            h.kind = "shared_process_host";
            h.title = "SHARED PROCESS HOST (group '" + m.group + "', 1 PID)";
            vlink::Launcher::ProcessPolicy eff_pol = (grp != nullptr) ? grp->policy : vlink::Launcher::ProcessPolicy{};
            std::string pol_src = (grp != nullptr && grp->policy.restart != vlink::Launcher::RestartPolicy::kNo)
                                      ? ("group '" + grp->name + "'")
                                      : "default";
            std::string lim_src =
                (grp != nullptr && grp->policy.limits.enabled()) ? ("group '" + grp->name + "'") : "none";

            for (const auto& cand_name : order) {
              const auto cmit = mod_map.find(cand_name);

              if (cmit != mod_map.end() && cmit->second->group == m.group &&
                  filter.mode.value_or(cmit->second->mode) == vlink::Launcher::UnitMode::kProcess) {
                vlink::launcher_merge_shared_host_policy(eff_pol, cmit->second->policy, &pol_src, &lim_src,
                                                         cmit->second->name);
              }
            }

            const vlink::LauncherScheduler::Config eff_sched =
                (grp != nullptr && grp->scheduler.has_value())
                    ? vlink::launcher_resolve_scheduler_config(cfg.scheduler, grp->scheduler, grp->name)
                    : cfg.scheduler;
            h.scheduler_desc = format_scheduler_summary(eff_sched);
            h.scheduler_source =
                (grp != nullptr && grp->scheduler.has_value()) ? ("group '" + grp->name + "'") : "launcher";
            h.policy_desc = format_policy_brief(eff_pol);
            h.policy_source = pol_src;
            h.limits_desc = vlink::launcher_format_limits_summary(eff_pol.limits);
            h.limits_source = lim_src;
            h.note = "Co-located modules share 1 host PID; use start-group/stop-group/restart-group.";
          } else {
            h.kind = "isolated_process_host";
            h.title = "ISOLATED PROCESS HOST (unit '" + m.name + "', 1 PID)";
            const vlink::LauncherScheduler::Config group_base =
                (grp != nullptr && grp->scheduler.has_value())
                    ? vlink::launcher_resolve_scheduler_config(cfg.scheduler, grp->scheduler, grp->name)
                    : cfg.scheduler;
            vlink::LauncherScheduler::Config eff_sched =
                vlink::launcher_resolve_scheduler_config(group_base, m.scheduler, m.name);
            std::string sched_src = "launcher";

            if (m.scheduler.has_value()) {
              sched_src = "unit '" + m.name + "'";
            } else if (grp != nullptr && grp->scheduler.has_value()) {
              sched_src = "group '" + grp->name + "'";
            }

            h.scheduler_desc = format_scheduler_summary(eff_sched);
            h.scheduler_source = sched_src;
            h.policy_desc = format_policy_brief(m.policy);
            h.policy_source = resolve_policy_source(m.policy, grp, m.name);
            h.limits_desc = vlink::launcher_format_limits_summary(m.policy.limits);
            h.limits_source = resolve_limits_source(m.policy.limits, grp, m.name);
          }
        }

        h.members.push_back(m.name);
        std::string detail = m.name + "  process-module  lib=" + m.lib;

        if (!m.class_name.empty()) {
          detail += " class=" + m.class_name;
        }

        if (m.period_ms > 0U) {
          detail += " period=" + std::to_string(m.period_ms) + "ms";
        }

        if (!m.required) {
          detail += " optional";
        }

        detail += deps_note;
        h.member_details.push_back(std::move(detail));
      }

      continue;
    }

    const auto pit = proc_map.find(name);

    if (pit != proc_map.end()) {
      const auto& p = *pit->second;
      const auto git = group_map.find(p.group);
      const vlink::Launcher::GroupSpec* grp = (git != group_map.end()) ? git->second : nullptr;
      auto& h = get_or_add_host("proc:" + p.name);
      h.kind = "external_process";
      h.title = "EXTERNAL PROCESS (unit '" + p.name + "', 1 PID)";
      h.group = p.group;
      h.scheduler_desc = "OS process";
      h.scheduler_source = "external";
      h.policy_desc = format_policy_brief(p.policy);
      h.policy_source = resolve_policy_source(p.policy, grp, p.name);
      h.limits_desc = vlink::launcher_format_limits_summary(p.policy.limits);
      h.limits_source = resolve_limits_source(p.policy.limits, grp, p.name);

      if (!p.notify_ready) {
        h.note = "notify_ready=false: readiness confirms OS process launch only.";
      }

      h.members.push_back(p.name);
      std::string detail = p.name + "  cmd=" + p.cmd + (p.notify_ready ? "  notify_ready=yes" : "  notify_ready=no");

      if (!p.required) {
        detail += "  optional";
      }

      h.member_details.push_back(std::move(detail));
    }
  }

  if (json_mode) {
    nlohmann::json units = nlohmann::json::array();

    for (const auto& m : cfg.modules) {
      if (active_set.find(m.name) != active_set.end()) {
        const vlink::Launcher::UnitMode eff_mode = filter.mode.value_or(m.mode);
        units.push_back(nlohmann::json{{"name", m.name},
                                       {"kind", "module"},
                                       {"mode", vlink::launcher_to_string(eff_mode)},
                                       {"group", m.group},
                                       {"lib", m.lib},
                                       {"class", m.class_name},
                                       {"priority", m.priority},
                                       {"period_ms", m.period_ms},
                                       {"restart", vlink::launcher_to_string(m.policy.restart)},
                                       {"watchdog_ms", m.policy.watchdog_ms},
                                       {"limits", vlink::launcher_format_limits_summary(m.policy.limits)},
                                       {"depends_on", m.depends_on},
                                       {"after", m.after}});
      }
    }

    for (const auto& p : cfg.processes) {
      if (active_set.find(p.name) != active_set.end()) {
        units.push_back(nlohmann::json{{"name", p.name},
                                       {"kind", "process"},
                                       {"mode", "process"},
                                       {"group", p.group},
                                       {"cmd", p.cmd},
                                       {"args", p.args},
                                       {"notify_ready", p.notify_ready},
                                       {"restart", vlink::launcher_to_string(p.policy.restart)},
                                       {"watchdog_ms", p.policy.watchdog_ms},
                                       {"limits", vlink::launcher_format_limits_summary(p.policy.limits)},
                                       {"depends_on", p.depends_on},
                                       {"after", p.after}});
      }
    }

    nlohmann::json hosts_json = nlohmann::json::array();

    for (const auto& h : hosts) {
      hosts_json.push_back(nlohmann::json{{"host_key", h.host_key},
                                          {"kind", h.kind},
                                          {"group", h.group},
                                          {"scheduler", h.scheduler_desc},
                                          {"scheduler_source", h.scheduler_source},
                                          {"policy", h.policy_desc},
                                          {"policy_source", h.policy_source},
                                          {"limits", h.limits_desc},
                                          {"limits_source", h.limits_source},
                                          {"members", h.members},
                                          {"note", h.note}});
    }

    nlohmann::json out{{"name", cfg.name},
                       {"scheduler",
                        {{"mode", vlink::launcher_to_string(cfg.scheduler.mode)},
                         {"queue", vlink::launcher_to_string(cfg.scheduler.queue)},
                         {"os_policy", vlink::launcher_to_string(cfg.scheduler.os_policy)},
                         {"threads", cfg.scheduler.threads},
                         {"tick_ms", cfg.scheduler.tick_ms},
                         {"wheel_slots", cfg.scheduler.wheel_slots},
                         {"wheel_tick_ms", cfg.scheduler.wheel_tick_ms}}},
                       {"order", order},
                       {"hosts", std::move(hosts_json)},
                       {"units", std::move(units)}};
    std::cout << out.dump(2) << "\n";
    return 0;
  }

  std::string out;
  const int width = vlink::cli_panel_width(colorize);
  vlink::cli_print_box_header(
      out, "VLink Launcher Inspect (Resolved Host Layout)",
      {"Manifest:  " + cfg.name + "   Active Units: " + std::to_string(order.size()) +
           "   Execution Contexts: " + std::to_string(hosts.size()),
       "Scheduler: " + format_scheduler_summary(cfg.scheduler) +
           "  (wheel=" + std::to_string(cfg.scheduler.wheel_slots) + "x" + std::to_string(cfg.scheduler.wheel_tick_ms) +
           "ms, stop_timeout=" + std::to_string(cfg.stop_timeout_ms) + "ms)"},
      width, colorize);

  for (size_t i = 0; i < hosts.size(); ++i) {
    const auto& h = hosts[i];

    if (colorize) {
      out += vlink::kCliAnsiHeaderBar;
      out += vlink::cli_pad_right(" [" + std::to_string(i + 1U) + "] " + h.title, static_cast<size_t>(width));
      out += vlink::kCliAnsiReset;
      out += '\n';
    } else {
      out += "[" + std::to_string(i + 1U) + "] " + h.title + "\n";
    }

    out += "  Host Key:   " + h.host_key + "\n";
    out += "  Scheduler:  " + h.scheduler_desc + "  [source: " + h.scheduler_source + "]\n";
    out += "  Policy:     " + h.policy_desc + "  [source: " + h.policy_source + "]\n";
    out += "  Limits:     " + h.limits_desc + "  [source: " + h.limits_source + "]\n";

    if (!h.note.empty()) {
      out += colorize ? ("  " + std::string(vlink::kCliAnsiYellow) + "Note:       " + h.note +
                         std::string(vlink::kCliAnsiReset) + "\n")
                      : ("  Note:       " + h.note + "\n");
    }

    out += "  Members (" + std::to_string(h.member_details.size()) + "):\n";

    for (const auto& md : h.member_details) {
      out += "    - " + md + "\n";
    }

    out += '\n';
  }

  out += colorize ? (std::string(vlink::kCliAnsiBold) + "Startup Order:" + std::string(vlink::kCliAnsiReset) + "\n")
                  : "Startup Order:\n";

  for (size_t i = 0; i < order.size(); ++i) {
    out += "  " + std::to_string(i + 1U) + ". " + order[i] + "\n";
  }

  vlink::cli_write_stdout(out, colorize);

  return 0;
}

int main(int argc, char* argv[]) {
  vlink::Utils::set_console_utf8_output();
  VLINK_TERM_OUT.init();

  int host_exit = 0;

  if (vlink::try_run_launcher_host(argc, argv, host_exit)) {
    return host_exit;
  }

  enum class RoleFilter : uint8_t { kAll = 0, kServer = 1, kCli = 2 };
  RoleFilter role_filter = RoleFilter::kAll;

  std::vector<std::string> effective_args;
  effective_args.reserve(static_cast<size_t>(argc) + 1U);
  effective_args.emplace_back(argv[0]);

  int arg_start = 1;

  if (argc >= 2) {
    const std::string_view first(argv[1]);

    if (first == "--server") {
      role_filter = RoleFilter::kServer;
      arg_start = 2;
    } else if (first == "--cli") {
      role_filter = RoleFilter::kCli;
      arg_start = 2;
    }
  }

  if (arg_start < argc) {
    const std::string_view token(argv[arg_start]);
    const bool is_flag = (!token.empty() && token[0] == '-');

    if (role_filter == RoleFilter::kServer && is_cli_subcommand(token)) {
      std::cerr << "Error: '" << token << "' is a CLI command; omit --server or use --cli.\n";
      return 1;
    }

    if (role_filter == RoleFilter::kCli && is_server_subcommand(token)) {
      std::cerr << "Error: '" << token << "' is a server command; omit --cli or use --server.\n";
      return 1;
    }

    if (role_filter != RoleFilter::kCli && !is_server_subcommand(token) && !is_cli_subcommand(token) && !is_flag &&
        vlink::Helpers::has_endwith(token, ".toml")) {
      effective_args.emplace_back("run");
    }
  }

  for (int i = arg_start; i < argc; ++i) {
    effective_args.emplace_back(argv[i]);
  }

  argparse::ArgumentParser program("vlink-launcher", VLINK_VERSION, argparse::default_arguments::all);
  program.add_description(
      "VLink launcher server & CLI (server: [--server] run|exec|host|<file.toml>; "
      "cli: [--cli] validate|inspect|graph|ps|status|top|stop|start-unit|stop-unit|restart-unit|"
      "start-group|stop-group|restart-group|wait-ready|events|list)");
  program.add_epilog(
      "Examples:\n"
      "  vlink-launcher run robot.toml                   Start and supervise a TOML manifest\n"
      "  vlink-launcher inspect robot.toml               Inspect resolved process hosts and limits\n"
      "  vlink-launcher status robot --watch             Interactive keyboard TUI dashboard\n"
      "  vlink-launcher restart-unit robot camera        Restart a single isolated unit\n"
      "  vlink-launcher stop-group robot perception      Stop a co-located process group\n"
      "  vlink-launcher wait-ready robot --unit camera   Wait for unit readiness in scripts");

  argparse::ArgumentParser run_cmd("run");
  run_cmd.add_description("[server] Start and supervise a TOML launch manifest");
  run_cmd.add_argument("config").help("Path to TOML launch manifest");
  add_filter_args(run_cmd);
  run_cmd.add_argument("--env").append().default_value(std::vector<std::string>{}).help("Inject env var KEY=VALUE");
  run_cmd.add_argument("--dry-run").flag().help("Validate and print startup plan without executing units");
  run_cmd.add_argument("--json").flag().help("Output --dry-run plan as JSON");
  run_cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");
  run_cmd.add_argument("--no-state").flag().help("Disable VLink control/announce server channels");
  run_cmd.add_argument("--no-proxy").flag().help("Disable embedded ProxyServer");
  run_cmd.add_argument("--use-iox").flag().help("Enable embedded Iceoryx RouDi via ProxyServer");
  add_transport_args(run_cmd);

  argparse::ArgumentParser exec_cmd("exec");
  exec_cmd.add_description("[server] Run a single module plugin directly without a TOML manifest");
  exec_cmd.add_argument("lib").help("Shared library name or path");
  exec_cmd.add_argument("--class").default_value(std::string{}).help("Exported module class name");
  exec_cmd.add_argument("--name").default_value(std::string{}).help("Instance unit name");
  exec_cmd.add_argument("--plugin-dir").append().default_value(std::vector<std::string>{}).help("Plugin search dir");
  exec_cmd.add_argument("--params").default_value(std::string("{}")).help("JSON object of module parameters");
  exec_cmd.add_argument("--remaps").default_value(std::string("{}")).help("JSON object of URL remap rules");
  exec_cmd.add_argument("--period-ms").scan<'u', uint32_t>().default_value(0U).help("Periodic on_tick interval (ms)");
  exec_cmd.add_argument("--mode")
      .default_value(std::string("single"))
      .help("Scheduler mode: single|multi|deterministic");
  exec_cmd.add_argument("--threads").scan<'u', uint32_t>().default_value(0U).help("Worker threads for --mode multi");
  exec_cmd.add_argument("--queue").default_value(std::string("normal")).help("Queue: normal|lockfree|priority");
  exec_cmd.add_argument("--priority")
      .scan<'u', uint16_t>()
      .default_value(static_cast<uint16_t>(vlink::MessageLoop::kNormalPriority))
      .help("Module task priority");
  exec_cmd.add_argument("--os-policy").default_value(std::string("default")).help("OS policy: default|fifo|rr");
  exec_cmd.add_argument("--os-priority").scan<'i', int>().default_value(0).help("OS thread priority");
  exec_cmd.add_argument("--cpu-mask").scan<'u', uint32_t>().default_value(0U).help("CPU affinity bitmask");
  exec_cmd.add_argument("--tick-ms")
      .scan<'u', uint32_t>()
      .default_value(0U)
      .help("Deterministic scheduler auto-tick interval (ms)");
  exec_cmd.add_argument("--stop-timeout-ms")
      .scan<'u', uint32_t>()
      .default_value(3000U)
      .help("Graceful stop timeout (ms)");
  exec_cmd.add_argument("--no-state").flag().help("Disable VLink control/announce server channels");
  exec_cmd.add_argument("--no-proxy").flag().help("Disable embedded ProxyServer");
  exec_cmd.add_argument("--use-iox").flag().help("Enable embedded Iceoryx RouDi via ProxyServer");
  add_transport_args(exec_cmd);

  argparse::ArgumentParser host_cmd("host");
  host_cmd.add_description("[server] Internal managed process-host loader mode");

  argparse::ArgumentParser validate_cmd("validate");
  validate_cmd.add_description("[cli] Validate a TOML launch manifest and optionally check host deployment");
  validate_cmd.add_argument("config").help("Path to TOML launch manifest");
  add_filter_args(validate_cmd);
  validate_cmd.add_argument("--deployment")
      .flag()
      .help("Verify host binary, plugin libs/classes, commands, and cwds on this machine");
  validate_cmd.add_argument("--json").flag().help("Output validation result as JSON");
  validate_cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");

  argparse::ArgumentParser inspect_cmd("inspect");
  inspect_cmd.add_description("[cli] Inspect resolved process hosts, groups, policy sources, and limits");
  inspect_cmd.add_argument("config").help("Path to TOML launch manifest");
  add_filter_args(inspect_cmd);
  inspect_cmd.add_argument("--json").flag().help("Output inspection details as JSON");
  inspect_cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");

  argparse::ArgumentParser graph_cmd("graph");
  graph_cmd.add_description("[cli] Export unit startup dependency DAG in Graphviz DOT format");
  graph_cmd.add_argument("config").help("Path to TOML launch manifest");
  add_filter_args(graph_cmd);

  argparse::ArgumentParser ps_cmd("ps");
  ps_cmd.add_description("[cli] Discover running vlink-launcher server instances over VLink");
  add_transport_args(ps_cmd);
  ps_cmd.add_argument("--json").flag().help("Output instance list as JSON");
  ps_cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");

  argparse::ArgumentParser status_cmd("status");
  status_cmd.add_description("[cli] Show unit status, failure reasons, and optional interactive TUI (--watch)");
  status_cmd.add_argument("target").help("Launcher instance name or PID");
  status_cmd.add_argument("--unit").default_value(std::string{}).help("Show detailed view for a single unit");
  status_cmd.add_argument("--watch").flag().help("Live auto-refresh view; interactive keyboard TUI on TTY");
  status_cmd.add_argument("--interval-ms")
      .scan<'u', uint32_t>()
      .default_value(500U)
      .help("Refresh interval for --watch (ms)");
  add_transport_args(status_cmd);
  status_cmd.add_argument("--json").flag().help("Output status snapshot (or NDJSON stream with --watch)");
  status_cmd.add_argument("--plain").flag().help("Disable ANSI colors and interactive TUI");

  argparse::ArgumentParser top_cmd("top");
  top_cmd.add_description("[cli] Launch interactive keyboard TUI dashboard for a running instance");
  top_cmd.add_argument("target").help("Launcher instance name or PID");
  top_cmd.add_argument("--unit").default_value(std::string{}).help("Initial unit filter");
  top_cmd.add_argument("--interval-ms").scan<'u', uint32_t>().default_value(500U).help("Refresh interval (ms)");
  add_transport_args(top_cmd);
  top_cmd.add_argument("--plain").flag().help("Disable interactive TUI and emit plain snapshots");

  argparse::ArgumentParser stop_cmd("stop");
  stop_cmd.add_description("[cli] Gracefully stop a running vlink-launcher server instance");
  stop_cmd.add_argument("target").help("Launcher instance name or PID");
  stop_cmd.add_argument("--timeout-ms")
      .scan<'u', uint32_t>()
      .default_value(5000U)
      .help("Maximum wait time for process exit (ms)");
  add_transport_args(stop_cmd);
  stop_cmd.add_argument("--plain").flag().help("Disable ANSI colors");

  argparse::ArgumentParser start_unit_cmd("start-unit");
  start_unit_cmd.add_description("[cli] Start a stopped unit in a running launcher instance");
  add_control_args(start_unit_cmd, "unit", "Target unit name");

  argparse::ArgumentParser stop_unit_cmd("stop-unit");
  stop_unit_cmd.add_description("[cli] Stop a unit (suppresses auto-restart until start-unit)");
  add_control_args(stop_unit_cmd, "unit", "Target unit name");

  argparse::ArgumentParser restart_unit_cmd("restart-unit");
  restart_unit_cmd.add_description("[cli] Restart a single unit in place");
  add_control_args(restart_unit_cmd, "unit", "Target unit name");

  argparse::ArgumentParser start_group_cmd("start-group");
  start_group_cmd.add_description("[cli] Start all units in a functional group");
  add_control_args(start_group_cmd, "group", "Target group name");

  argparse::ArgumentParser stop_group_cmd("stop-group");
  stop_group_cmd.add_description("[cli] Stop all units in a functional group");
  add_control_args(stop_group_cmd, "group", "Target group name");

  argparse::ArgumentParser restart_group_cmd("restart-group");
  restart_group_cmd.add_description("[cli] Restart all units in a functional group");
  add_control_args(restart_group_cmd, "group", "Target group name");

  argparse::ArgumentParser wait_ready_cmd("wait-ready");
  wait_ready_cmd.add_description("[cli] Wait until a running instance (or one unit) reports ready");
  wait_ready_cmd.add_argument("target").help("Launcher instance name or PID");
  wait_ready_cmd.add_argument("--unit").default_value(std::string{}).help("Wait for a single unit");
  wait_ready_cmd.add_argument("--timeout-ms")
      .scan<'u', uint32_t>()
      .default_value(10000U)
      .help("Maximum readiness wait time (ms)");
  add_transport_args(wait_ready_cmd);
  wait_ready_cmd.add_argument("--json").flag().help("Output readiness result as JSON");
  wait_ready_cmd.add_argument("--plain").flag().help("Disable ANSI colors");

  argparse::ArgumentParser events_cmd("events");
  events_cmd.add_description("[cli] Show recent bounded lifecycle events of a running instance");
  events_cmd.add_argument("target").help("Launcher instance name or PID");
  events_cmd.add_argument("--unit").default_value(std::string{}).help("Filter events by unit name");
  events_cmd.add_argument("--last").scan<'u', uint32_t>().default_value(20U).help(
      "Number of most recent events to show (0 = all)");
  add_transport_args(events_cmd);
  events_cmd.add_argument("--json").flag().help("Output events as JSON");
  events_cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");

  argparse::ArgumentParser list_cmd("list");
  list_cmd.add_description("[cli] List exported module class names from a shared library plugin");
  list_cmd.add_argument("lib").help("Shared library name or path");
  list_cmd.add_argument("--plugin-dir").append().default_value(std::vector<std::string>{}).help("Plugin search dir");
  list_cmd.add_argument("--json").flag().help("Output module list as JSON");

  if (role_filter != RoleFilter::kCli) {
    program.add_subparser(run_cmd);
    program.add_subparser(exec_cmd);
    program.add_subparser(host_cmd);
  }

  if (role_filter != RoleFilter::kServer) {
    program.add_subparser(validate_cmd);
    program.add_subparser(inspect_cmd);
    program.add_subparser(graph_cmd);
    program.add_subparser(ps_cmd);
    program.add_subparser(status_cmd);
    program.add_subparser(top_cmd);
    program.add_subparser(stop_cmd);
    program.add_subparser(start_unit_cmd);
    program.add_subparser(stop_unit_cmd);
    program.add_subparser(restart_unit_cmd);
    program.add_subparser(start_group_cmd);
    program.add_subparser(stop_group_cmd);
    program.add_subparser(restart_group_cmd);
    program.add_subparser(wait_ready_cmd);
    program.add_subparser(events_cmd);
    program.add_subparser(list_cmd);
  }

  try {
    program.parse_args(effective_args);
  } catch (const std::exception& ex) {
    std::cerr << ex.what() << "\n" << program;
    return 1;
  }

  if (role_filter != RoleFilter::kCli && program.is_subcommand_used(run_cmd)) {
    vlink::Launcher launcher;
    vlink::Launcher::Filter filter;
    std::string err;
    std::vector<std::pair<std::string, std::string>> parsed_env;
    const auto env_pairs = run_cmd.get<std::vector<std::string>>("--env");

    if (!env_pairs.empty() && !parse_cli_env_overrides(env_pairs, parsed_env, err)) {
      std::cerr << "Error: " << err << "\n";
      return 1;
    }

    if (!extract_filter(run_cmd, filter, err)) {
      std::cerr << "Error: " << err << "\n";
      return 1;
    }

    const bool no_proxy = run_cmd.get<bool>("--no-proxy");
    const bool use_iox = run_cmd.get<bool>("--use-iox");

    auto apply_overrides = [&parsed_env, &run_cmd, no_proxy, use_iox](vlink::Launcher::Config& cfg) {
      for (auto& proc : cfg.processes) {
        for (const auto& kv : parsed_env) {
          proc.env[kv.first] = kv.second;
        }
      }

      apply_transport_args(run_cmd, cfg.transport);

      if (no_proxy) {
        cfg.proxy.enabled = false;
      }

      if (use_iox) {
        cfg.proxy.enabled = true;
        cfg.proxy.use_iox = true;
      }
    };

    if (!vlink::launcher_load_file_with_overrides(launcher, run_cmd.get<std::string>("config"),
                                                  std::move(apply_overrides), filter, &err)) {
      std::cerr << "Error: " << err << "\n";
      return 1;
    }

    if (run_cmd.get<bool>("--dry-run")) {
      const auto order = launcher.startup_order(filter);
      const bool json_mode = run_cmd.get<bool>("--json");
      const bool plain_mode = run_cmd.get<bool>("--plain");
      const bool colorize = vlink::cli_use_color(json_mode, plain_mode);

      if (json_mode) {
        nlohmann::json out{{"dry_run", true}, {"name", launcher.config().name}, {"order", order}};
        std::cout << out.dump(2) << "\n";
      } else {
        std::string out;
        vlink::cli_print_box_header(
            out, "VLink Launcher Dry-Run Plan",
            {"Manifest: " + launcher.config().name + "   Active Units: " + std::to_string(order.size())},
            vlink::cli_panel_width(colorize), colorize);

        for (size_t i = 0; i < order.size(); ++i) {
          out += "  " + std::to_string(i + 1U) + ". " + order[i] + "\n";
        }

        vlink::cli_write_stdout(out, colorize);
      }

      return 0;
    }

    if (run_cmd.get<bool>("--json")) {
      std::cerr << "Error: --json is only supported with --dry-run.\n";
      return 1;
    }

    vlink::Logger::init(launcher.config().name);
    const int rc = launcher.serve(filter, !run_cmd.get<bool>("--no-state"), &err);

    if (rc != 0 && !err.empty()) {
      std::cerr << "Error: " << err << "\n";
    }

    return rc;
  }

  if (role_filter != RoleFilter::kCli && program.is_subcommand_used(exec_cmd)) {
    vlink::Launcher::Config cfg;
    vlink::launcher_apply_env_defaults(cfg);

    if (exec_cmd.get<bool>("--no-proxy")) {
      cfg.proxy.enabled = false;
    }

    if (exec_cmd.get<bool>("--use-iox")) {
      cfg.proxy.enabled = true;
      cfg.proxy.use_iox = true;
    }

    apply_transport_args(exec_cmd, cfg.transport);

    cfg.plugin_dirs = exec_cmd.get<std::vector<std::string>>("--plugin-dir");

    if (exec_cmd.is_used("--stop-timeout-ms")) {
      cfg.stop_timeout_ms = exec_cmd.get<uint32_t>("--stop-timeout-ms");
    }

    cfg.scheduler.os_priority = exec_cmd.get<int>("--os-priority");
    cfg.scheduler.cpu_mask = exec_cmd.get<uint32_t>("--cpu-mask");
    cfg.scheduler.tick_ms = exec_cmd.get<uint32_t>("--tick-ms");

    if (exec_cmd.is_used("--mode") &&
        !vlink::launcher_parse_scheduler_mode(exec_cmd.get<std::string>("--mode"), cfg.scheduler.mode)) {
      std::cerr << "Error: Invalid --mode value.\n";
      return 1;
    }

    if (exec_cmd.is_used("--threads")) {
      const auto th = exec_cmd.get<uint32_t>("--threads");

      if (th == 0U) {
        std::cerr << "Error: --threads must be >= 1.\n";
        return 1;
      }

      cfg.scheduler.threads = th;
    }

    if (exec_cmd.is_used("--queue") &&
        !vlink::launcher_parse_queue_type(exec_cmd.get<std::string>("--queue"), cfg.scheduler.queue)) {
      std::cerr << "Error: Invalid --queue value.\n";
      return 1;
    }

    if (!vlink::launcher_parse_os_policy(exec_cmd.get<std::string>("--os-policy"), cfg.scheduler.os_policy)) {
      std::cerr << "Error: Invalid --os-policy value.\n";
      return 1;
    }

    vlink::Launcher::ModuleSpec mod;
    mod.lib = exec_cmd.get<std::string>("lib");
    mod.class_name = exec_cmd.get<std::string>("--class");
    mod.name = exec_cmd.get<std::string>("--name");
    mod.mode = vlink::Launcher::UnitMode::kPlugin;
    mod.required = true;
    mod.priority = exec_cmd.get<uint16_t>("--priority");
    mod.period_ms = exec_cmd.get<uint32_t>("--period-ms");
    mod.params_json = exec_cmd.get<std::string>("--params");

    if (mod.name.empty()) {
      mod.name = mod.class_name.empty() ? mod.lib : mod.class_name;
    }

    cfg.name = mod.name;
    cfg.scheduler.name = mod.name;

    try {
      const auto params_json = nlohmann::json::parse(mod.params_json);

      if (!params_json.is_object()) {
        std::cerr << "Error: --params must be a JSON object.\n";
        return 1;
      }

      const auto remap_json = nlohmann::json::parse(exec_cmd.get<std::string>("--remaps"));

      if (!remap_json.is_object()) {
        std::cerr << "Error: --remaps must be a JSON object.\n";
        return 1;
      }

      for (auto it = remap_json.begin(); it != remap_json.end(); ++it) {
        if (!it.value().is_string()) {
          std::cerr << "Error: --remaps values must be strings.\n";
          return 1;
        }

        mod.remaps.emplace(it.key(), it.value().get<std::string>());
      }
    } catch (const std::exception& ex) {
      std::cerr << "Error: Invalid JSON argument: " << ex.what() << "\n";
      return 1;
    }

    cfg.modules.push_back(std::move(mod));
    vlink::Logger::init(cfg.name);

    vlink::Launcher launcher;
    std::string err;

    if (!launcher.set_config(std::move(cfg), &err)) {
      std::cerr << "Error: " << err << "\n";
      return 1;
    }

    const int rc = launcher.serve({}, !exec_cmd.get<bool>("--no-state"), &err);

    if (rc != 0 && !err.empty()) {
      std::cerr << "Error: " << err << "\n";
    }

    return rc;
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(validate_cmd)) {
    vlink::Launcher launcher;
    vlink::Launcher::Filter filter;
    std::string err;

    if (!load_and_validate_manifest(validate_cmd, launcher, filter, err)) {
      std::cerr << "Error: " << err << "\n";
      return 1;
    }

    const auto order = launcher.startup_order(filter);
    const bool check_deploy = validate_cmd.get<bool>("--deployment");
    const bool json_mode = validate_cmd.get<bool>("--json");
    const bool plain_mode = validate_cmd.get<bool>("--plain");
    const bool colorize = vlink::cli_use_color(json_mode, plain_mode);

    if (check_deploy) {
      vlink::Logger::set_console_level(json_mode ? vlink::Logger::kOff : vlink::Logger::kError);
      std::vector<vlink::Launcher::DeploymentCheckItem> items;
      std::string deploy_err;
      const bool deploy_ok = launcher.validate_deployment(filter, items, &deploy_err);

      if (json_mode) {
        nlohmann::json checks = nlohmann::json::array();

        for (const auto& it : items) {
          checks.push_back(nlohmann::json{{"unit", it.unit},
                                          {"kind", it.kind},
                                          {"target", it.target},
                                          {"ok", it.ok},
                                          {"resolved_path", it.resolved_path},
                                          {"detail", it.detail}});
        }

        nlohmann::json out{{"valid", deploy_ok}, {"deployment_ok", deploy_ok}, {"name", launcher.config().name},
                           {"order", order},     {"error", deploy_err},        {"checks", std::move(checks)}};
        std::cout << out.dump(2) << "\n";
        return deploy_ok ? 0 : 1;
      }

      std::string out;
      const int width = vlink::cli_panel_width(colorize);
      vlink::cli_print_box_header(out, "VLink Launcher Deployment Check",
                                  {"Manifest: " + launcher.config().name + "   Active Units: " +
                                   std::to_string(order.size()) + "   Checks: " + std::to_string(items.size())},
                                  width, colorize);
      const std::string hdr = vlink::cli_pad_right("UNIT", 18U) + vlink::cli_pad_right("KIND", 10U) +
                              vlink::cli_pad_right("RESULT", 9U) + "RESOLVED / DETAIL";

      if (colorize) {
        out += vlink::kCliAnsiHeaderBar;
        out += vlink::cli_pad_right(hdr, static_cast<size_t>(width));
        out += vlink::kCliAnsiReset;
        out += '\n';
      } else {
        out += hdr;
        out += '\n';
      }

      for (const auto& it : items) {
        std::string badge;

        if (it.ok) {
          badge = colorize ? (std::string(vlink::kCliAnsiGreen) + "● OK" + std::string(vlink::kCliAnsiReset)) : "OK";
        } else {
          badge = colorize ? (std::string(vlink::kCliAnsiRed) + "✖ FAIL" + std::string(vlink::kCliAnsiReset)) : "FAIL";
        }

        std::string info_cell = it.resolved_path.empty() ? it.target : it.resolved_path;

        if (!it.detail.empty()) {
          info_cell += " (" + it.detail + ")";
        }

        out += vlink::cli_pad_right(vlink::cli_clip_plain(it.unit, 16U), 18U);
        out += vlink::cli_pad_right(it.kind, 10U);
        out += vlink::cli_pad_right(badge, 9U);
        out += vlink::cli_sanitize_text(info_cell);
        out += '\n';
      }

      vlink::cli_write_stdout(out, colorize);

      if (!deploy_ok) {
        std::cerr << "Error: " << deploy_err << "\n";
        return 1;
      }

      vlink::cli_print_action_ok("All deployment checks passed for '" + launcher.config().name + "'.", colorize);
      return 0;
    }

    if (json_mode) {
      nlohmann::json out{{"valid", true}, {"name", launcher.config().name}, {"order", order}};
      std::cout << out.dump(2) << "\n";
    } else {
      vlink::cli_print_action_ok(
          "Manifest '" + launcher.config().name + "' valid (" + std::to_string(order.size()) + " active units).",
          colorize);

      for (size_t i = 0; i < order.size(); ++i) {
        std::cout << "  " << (i + 1U) << ". " << order[i] << "\n";
      }
    }

    return 0;
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(inspect_cmd)) {
    return handle_inspect_command(inspect_cmd);
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(graph_cmd)) {
    vlink::Launcher launcher;
    vlink::Launcher::Filter filter;
    std::string err;

    if (!load_and_validate_manifest(graph_cmd, launcher, filter, err)) {
      std::cerr << "Error: " << err << "\n";
      return 1;
    }

    std::cout << launcher.export_dot(filter);
    return 0;
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(ps_cmd)) {
    const bool json_mode = ps_cmd.get<bool>("--json");
    const bool plain_mode = ps_cmd.get<bool>("--plain");
    const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
    const auto transport = extract_transport_args(ps_cmd);
    std::string tr_err;

    if (!vlink::launcher::validate_transport_opts(vlink::launcher::to_raw_transport_opts(transport), "", &tr_err)) {
      if (json_mode) {
        std::cout << nlohmann::json{{"ok", false}, {"error", tr_err}}.dump(2) << "\n";
      } else {
        std::cerr << "Error: " << tr_err << "\n";
      }

      return 1;
    }

    if (json_mode) {
      vlink::Logger::set_console_level(vlink::Logger::kOff);
    }

    const auto instances = vlink::Launcher::list_instances(transport);

    if (json_mode) {
      nlohmann::json arr = nlohmann::json::array();

      for (const auto& inst : instances) {
        arr.push_back(nlohmann::json{{"name", inst.name},
                                     {"pid", inst.pid},
                                     {"hostname", inst.hostname},
                                     {"running", inst.running},
                                     {"proxy_enabled", inst.proxy_enabled},
                                     {"proxy_use_iox", inst.proxy_use_iox},
                                     {"phase", inst.phase},
                                     {"uptime_ms", inst.uptime_ms},
                                     {"units", inst.unit_count},
                                     {"running_units", inst.running_count},
                                     {"failed_units", inst.failed_count},
                                     {"config_path", inst.config_path}});
      }

      std::cout << arr.dump(2) << "\n";
      return 0;
    }

    if (instances.empty()) {
      std::cout << "No running vlink-launcher instances.\n";
      return 0;
    }

    std::string out;
    const int width = vlink::cli_panel_width(colorize);
    vlink::cli_print_box_header(out, "VLink Launcher Instances",
                                {"Active Instances: " + std::to_string(instances.size())}, width, colorize);
    const std::string hdr = vlink::cli_pad_right("NAME", 20U) + vlink::cli_pad_right("PID", 9U) +
                            vlink::cli_pad_right("HEALTH", 16U) + vlink::cli_pad_right("PROXY", 10U) +
                            vlink::cli_pad_right("UPTIME", 12U) + "CONFIG";

    if (colorize) {
      out += vlink::kCliAnsiHeaderBar;
      out += vlink::cli_pad_right(hdr, static_cast<size_t>(width));
      out += vlink::kCliAnsiReset;
      out += '\n';
    } else {
      out += hdr;
      out += '\n';
    }

    for (const auto& inst : instances) {
      const uint32_t total_n = inst.unit_count;
      const uint32_t run_n = inst.running_count;
      const uint32_t fail_n = inst.failed_count;
      std::string health;

      if (inst.phase == "starting") {
        health = "starting " + std::to_string(run_n) + "/" + std::to_string(total_n);
      } else {
        health = std::to_string(run_n) + "/" + std::to_string(total_n) + " ok";

        if (fail_n > 0U) {
          health += " (" + std::to_string(fail_n) + " fail)";
        }
      }

      std::string proxy_col = "off";

      if (inst.proxy_enabled) {
        proxy_col = inst.proxy_use_iox ? "on+iox" : "on";
      }

      const std::string up = (inst.uptime_ms > 0U)
                                 ? vlink::Helpers::format_milliseconds(static_cast<int64_t>(inst.uptime_ms), false)
                                 : "-";
      out += vlink::cli_pad_right(vlink::cli_clip_plain(inst.name, 18U), 20U);
      out += vlink::cli_pad_right(std::to_string(inst.pid), 9U);
      out += vlink::cli_pad_right(health, 16U);
      out += vlink::cli_pad_right(proxy_col, 10U);
      out += vlink::cli_pad_right(up, 12U);
      out += (inst.config_path.empty() ? "-" : inst.config_path);
      out += '\n';
    }

    vlink::cli_write_stdout(out, colorize);

    return 0;
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(status_cmd)) {
    const auto target = status_cmd.get<std::string>("target");
    const auto unit_filter = status_cmd.get<std::string>("--unit");
    const bool watch = status_cmd.get<bool>("--watch");
    const auto interval_ms = status_cmd.get<uint32_t>("--interval-ms");
    const bool json_mode = status_cmd.get<bool>("--json");
    const bool plain_mode = status_cmd.get<bool>("--plain");
    const auto transport = extract_transport_args(status_cmd);

    if (json_mode) {
      vlink::Logger::set_console_level(vlink::Logger::kOff);
    }

    if (watch) {
      return vlink::cli_run_interactive_status_tui(target, unit_filter, interval_ms, plain_mode, json_mode, transport);
    }

    vlink::Launcher::InstanceInfo info;
    std::string err;

    if (!vlink::Launcher::query_instance(target, info, &err, transport)) {
      std::cerr << "Error: " << err << "\n";
      return 1;
    }

    if (!unit_filter.empty()) {
      bool found = false;

      for (const auto& st : info.units) {
        if (st.name == unit_filter) {
          found = true;
          break;
        }
      }

      if (!found) {
        std::cerr << "Error: Unknown unit '" << unit_filter << "' in instance '" << info.name << "'.\n";
        return 1;
      }
    }

    if (json_mode) {
      std::cout << vlink::cli_instance_info_to_json(info, unit_filter, true).dump(2) << "\n";
      return 0;
    }

    const bool colorize = vlink::cli_use_color(false, plain_mode);
    vlink::cli_write_stdout(vlink::cli_render_status_snapshot(info, unit_filter, colorize), colorize);
    return 0;
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(top_cmd)) {
    const auto transport = extract_transport_args(top_cmd);
    return vlink::cli_run_interactive_status_tui(top_cmd.get<std::string>("target"), top_cmd.get<std::string>("--unit"),
                                                 top_cmd.get<uint32_t>("--interval-ms"), top_cmd.get<bool>("--plain"),
                                                 false, transport);
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(stop_cmd)) {
    const auto target = stop_cmd.get<std::string>("target");
    const auto timeout_ms = stop_cmd.get<uint32_t>("--timeout-ms");
    const bool colorize = vlink::cli_use_color(false, stop_cmd.get<bool>("--plain"));
    const auto transport = extract_transport_args(stop_cmd);
    std::string err;

    if (!vlink::Launcher::stop_instance(target, timeout_ms, &err, transport)) {
      std::cerr << "Error: " << err << "\n";
      return 1;
    }

    vlink::cli_print_action_ok("Stopped '" + target + "'.", colorize);
    return 0;
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(start_unit_cmd)) {
    return run_control_command(start_unit_cmd, vlink::Launcher::ControlOp::kStartUnit, "unit", "Started unit");
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(stop_unit_cmd)) {
    return run_control_command(stop_unit_cmd, vlink::Launcher::ControlOp::kStopUnit, "unit", "Stopped unit");
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(restart_unit_cmd)) {
    return run_control_command(restart_unit_cmd, vlink::Launcher::ControlOp::kRestartUnit, "unit", "Restarted unit");
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(start_group_cmd)) {
    return run_control_command(start_group_cmd, vlink::Launcher::ControlOp::kStartGroup, "group", "Started group");
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(stop_group_cmd)) {
    return run_control_command(stop_group_cmd, vlink::Launcher::ControlOp::kStopGroup, "group", "Stopped group");
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(restart_group_cmd)) {
    return run_control_command(restart_group_cmd, vlink::Launcher::ControlOp::kRestartGroup, "group",
                               "Restarted group");
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(wait_ready_cmd)) {
    const auto target = wait_ready_cmd.get<std::string>("target");
    const auto unit_filter = wait_ready_cmd.get<std::string>("--unit");
    const auto timeout_ms = wait_ready_cmd.get<uint32_t>("--timeout-ms");
    const bool json_mode = wait_ready_cmd.get<bool>("--json");
    const bool plain_mode = wait_ready_cmd.get<bool>("--plain");
    const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
    const auto transport = extract_transport_args(wait_ready_cmd);

    if (json_mode) {
      vlink::Logger::set_console_level(vlink::Logger::kOff);
    }

    std::string detail;
    std::string err;
    const bool ok = vlink::Launcher::wait_instance_ready(target, unit_filter, timeout_ms, &detail, &err, transport);
    const bool timed_out = (!ok && vlink::Helpers::has_startwith(err, "Timed out"));
    int exit_rc = 0;

    if (!ok) {
      exit_rc = timed_out ? 2 : 1;
    }

    if (json_mode) {
      nlohmann::json out{{"ready", ok},
                         {"instance", target},
                         {"unit", unit_filter},
                         {"timed_out", timed_out},
                         {"detail", ok ? detail : err}};
      std::cout << out.dump(2) << "\n";
      return exit_rc;
    }

    if (!ok) {
      if (colorize) {
        std::cerr << vlink::kCliAnsiRed << "[ERR] " << vlink::kCliAnsiReset << err << "\n";
      } else {
        std::cerr << "Error: " << err << "\n";
      }

      return exit_rc;
    }

    vlink::cli_print_action_ok(detail, colorize);
    return 0;
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(events_cmd)) {
    const auto target = events_cmd.get<std::string>("target");
    const auto unit_filter = events_cmd.get<std::string>("--unit");
    const auto last_n = events_cmd.get<uint32_t>("--last");
    const bool json_mode = events_cmd.get<bool>("--json");
    const bool plain_mode = events_cmd.get<bool>("--plain");
    const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
    const auto transport = extract_transport_args(events_cmd);

    if (json_mode) {
      vlink::Logger::set_console_level(vlink::Logger::kOff);
    }

    vlink::Launcher::InstanceInfo info;
    std::string err;

    if (!vlink::Launcher::query_instance(target, info, &err, transport)) {
      std::cerr << "Error: " << err << "\n";
      return 1;
    }

    if (json_mode) {
      std::vector<const vlink::Launcher::LifecycleEvent*> matched;

      for (const auto& ev : info.events) {
        if (unit_filter.empty() || ev.unit == unit_filter) {
          matched.push_back(&ev);
        }
      }

      const size_t total = matched.size();
      const size_t take = (last_n == 0U || static_cast<size_t>(last_n) >= total) ? total : static_cast<size_t>(last_n);
      nlohmann::json arr = nlohmann::json::array();

      for (size_t i = total - take; i < total; ++i) {
        arr.push_back(vlink::cli_lifecycle_event_to_json(*matched[i]));
      }

      nlohmann::json out{{"name", info.name}, {"pid", info.pid}, {"events", std::move(arr)}};
      std::cout << out.dump(2) << "\n";
      return 0;
    }

    const std::string rendered =
        vlink::cli_render_events_table(info, unit_filter, static_cast<size_t>(last_n), colorize);

    vlink::cli_write_stdout(rendered, colorize);

    return 0;
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(list_cmd)) {
    if (list_cmd.get<bool>("--json")) {
      vlink::Logger::set_console_level(vlink::Logger::kOff);
    }

    std::string err;
    const auto lib_name = list_cmd.get<std::string>("lib");
    const auto names =
        vlink::Launcher::list_modules(lib_name, list_cmd.get<std::vector<std::string>>("--plugin-dir"), &err);

    if (!err.empty()) {
      std::cerr << "Error: " << err << "\n";
      return 1;
    }

    if (list_cmd.get<bool>("--json")) {
      nlohmann::json out{{"lib", lib_name}, {"modules", names}};
      std::cout << out.dump(2) << "\n";
      return 0;
    }

    for (const auto& name : names) {
      std::cout << name << "\n";
    }

    return 0;
  }

  std::cout << program;
  return 0;
}
