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

#include <vlink/base/deadline_timer.h>
#include <vlink/base/elapsed_timer.h>
#include <vlink/base/helpers.h>
#include <vlink/base/logger.h>
#include <vlink/base/terminal_stream.h>
#include <vlink/base/utils.h>
#include <vlink/external/launcher/launcher.h>
#include <vlink/impl/url.h>
#include <vlink/version.h>
//
#include <argparse/argparse.hpp>
#include <nlohmann/json.hpp>
//
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "./launcher_cli.h"
#include "./launcher_server_common.h"

static void add_manifest_args(argparse::ArgumentParser& cmd) {
  cmd.add_argument("config").help("Path to TOML launch manifest");
  cmd.add_argument("--env").append().help("Set KEY=VALUE before loading");
  cmd.add_argument("--overlay").append().help("Apply a TOML overlay last");
  cmd.add_argument("--only")
      .default_value(std::string{})
      .nargs(1)
      .help("Comma-separated unit names to include with deps");
  cmd.add_argument("--skip").default_value(std::string{}).nargs(1).help("Comma-separated unit names to skip");
  cmd.add_argument("--group")
      .default_value(std::string{})
      .nargs(1)
      .help("Comma-separated group names to include with deps");
  cmd.add_argument("--unit-mode").help("Override module deployment mode: plugin|process");
}

static void add_transport_args(argparse::ArgumentParser& cmd) {
  cmd.add_argument("-u", "--url-prefix")
      .help("Internal VLink URL prefix (e.g. dds://, shm://, shm2://, zenoh://, shm://robot1/)");
  cmd.add_argument("--announce-url").help("Optional full URL override for announce channel");
  cmd.add_argument("--status-url").help("Optional full URL override for status RPC");
  cmd.add_argument("--control-url").help("Optional full URL override for control RPC");
  cmd.add_argument("--notify-url").help("Optional full URL override for host/watchdog notify RPC");
  cmd.add_argument("-d", "--domain-id")
      .scan<'i', int>()
      .help("Launcher control domain ID (0..255), independent of [proxy].domain_id");
  cmd.add_argument("--remote").flag().help("Allow non-loopback LAN transport instead of loopback native_mode");
  cmd.add_argument("--no-security").flag().help("Disable VLink AEAD encryption on internal launcher channels");
  cmd.add_argument("-k", "--key").help("VLink key required for encrypted remote control");
  cmd.add_argument("--allow-ip").help("Explicit bind IP for DDS/Zenoh transport");
  cmd.add_argument("--peer-ip").help("Peer IP or comma-separated Zenoh endpoints (default TCP port 7447)");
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

static vlink::Launcher::TransportConfig client_transport(const argparse::ArgumentParser& cmd, bool quiet) {
  if (quiet) {
    vlink::Logger::set_console_level(vlink::Logger::kOff);
  }

#ifdef VLINK_SUPPORT_ZENOH
  if (quiet || vlink::Utils::get_env("RUST_LOG").empty()) {
    vlink::Utils::set_env("RUST_LOG", "off");
  }
#endif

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
      .nargs(1)
      .help("Maximum wait time for control operation (ms)");
  add_transport_args(cmd);
  cmd.add_argument("--dry-run").flag().help("Validate the action and show affected units without executing it");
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

  if (cmd.is_used("--skip") && out.skip.empty()) {
    err = "--skip requires at least one unit name.";
    return false;
  }

  if (cmd.is_used("--group") && out.groups.empty()) {
    err = "--group requires at least one group name.";
    return false;
  }

  if (cmd.is_used("--unit-mode")) {
    const auto mode_str = cmd.get<std::string>("--unit-mode");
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
                                       vlink::Launcher::Filter& filter, std::string& err,
                                       const vlink::LauncherPlan& plan, bool run = false) {
  if (!extract_filter(cmd, filter, err)) {
    return false;
  }

  auto env_keys = cmd.get<std::vector<std::string>>("--env");

  for (auto& entry : env_keys) {
    const auto eq = entry.find('=');

    if (eq == std::string::npos || eq == 0U) {
      err = "Invalid --env entry (expected KEY=VALUE).";
      return false;
    }

    const auto value = entry.substr(eq + 1U);
    entry.resize(eq);

    if (!vlink::Utils::set_env(entry, value, true)) {
      err = "Failed to set --env variable '" + entry + "'.";
      return false;
    }
  }

  std::optional<bool> proxy_enabled;

  if (run) {
    if (cmd.get<bool>("--no-proxy")) {
      proxy_enabled = false;
    }

    if (cmd.get<bool>("--use-iox")) {
      proxy_enabled = true;
    }
  }

  auto apply = [&cmd, run](vlink::Launcher::Config& cfg) {
    if (run) {
      apply_transport_args(cmd, cfg.transport);

      if (cmd.get<bool>("--no-proxy")) {
        cfg.proxy.enabled = false;
      }

      if (cmd.get<bool>("--use-iox")) {
        cfg.proxy.enabled = true;
        cfg.proxy.use_iox = true;
      }
    }
  };

  return vlink::launcher_load_manifest(launcher,
                                       {cmd.get<std::string>("config"), cmd.get<std::vector<std::string>>("--overlay"),
                                        std::nullopt, env_keys, proxy_enabled},
                                       std::move(apply), filter, &err, plan);
}

static bool is_server_subcommand(std::string_view cmd) noexcept {
  return cmd == "run" || cmd == "exec" || cmd == "host";
}

static bool is_cli_subcommand(std::string_view cmd) noexcept {
  return cmd == "validate" || cmd == "inspect" || cmd == "doctor" || cmd == "graph" || cmd == "ps" || cmd == "status" ||
         cmd == "top" || cmd == "stop" || cmd == "start-unit" || cmd == "stop-unit" || cmd == "restart-unit" ||
         cmd == "start-group" || cmd == "stop-group" || cmd == "restart-group" || cmd == "wait-ready" ||
         cmd == "events" || cmd == "list";
}

static std::string format_transport_summary(const vlink::launcher::TransportOpts& tr) {
  const std::string eff_scheme = vlink::launcher::resolve_effective_scheme(tr.scheme);
  const char* security = "off";
#ifdef VLINK_ENABLE_SECURITY
  if (tr.security) {
    const auto chan_encrypted = [&tr](std::string_view url) {
      return vlink::launcher::resolve_channel_scheme(url, tr) != "intra";
    };
    const bool a_enc = chan_encrypted(tr.announce_url);
    const bool s_enc = chan_encrypted(tr.status_url);
    const bool c_enc = chan_encrypted(tr.control_url);
    const bool n_enc = chan_encrypted(tr.notify_url);

    if (a_enc && s_enc && c_enc && n_enc) {
      security = "on";
    } else if (a_enc || s_enc || c_enc || n_enc) {
      security = "mixed";
    }
  }
#endif
  return "Control:   " + eff_scheme + "://" + vlink::cli_sanitize_text(tr.path_prefix) +
         " (domain=" + std::to_string(tr.domain_id) + ", security=" + security +
         ", mode=" + (tr.native_mode ? "native" : "remote") + ")";
}

static std::string format_proxy_summary(const vlink::Launcher::ProxyConfig& proxy) {
  if (!proxy.enabled) {
    return "Proxy:     OFF";
  }

#ifndef VLINK_ENABLE_PROXY
  return "Proxy:     unavailable (ENABLE_PROXY=OFF)";
#else
  return "Proxy:     ON (domain=" + std::to_string(proxy.domain_id) +
         ", mode=" + (proxy.native_mode ? "loopback" : "remote") + ", RouDi=" + (proxy.use_iox ? "on" : "off") +
         ", bridge=" + (proxy.bridge ? std::to_string(proxy.bridge->domain_id) : "off") + ")";
#endif
}

static void add_transport_summary(nlohmann::ordered_json& out, const vlink::Launcher::Config& cfg) {
  const auto& proxy = cfg.proxy;
  out["transport"] = {{"domain_id", cfg.transport.domain_id}, {"native_mode", cfg.transport.native_mode}};
  out["proxy"] = {{"enabled", proxy.enabled},
                  {"domain_id", proxy.domain_id},
                  {"native_mode", proxy.native_mode},
                  {"use_iox", proxy.enabled && proxy.use_iox}};

  if (proxy.enabled && proxy.bridge) {
    out["proxy"]["bridge"] = {{"domain_id", proxy.bridge->domain_id}};
  }

  if (!cfg.log_center_url.empty()) {
    out["log_center_enabled"] = true;
  }
}

static std::string format_startup_scope(const vlink::Launcher::Config& cfg, size_t local_units,
                                        std::optional<size_t> contexts = std::nullopt) {
  std::string text;

  if (!cfg.start_groups.empty()) {
    text = "Remote groups: " + std::to_string(cfg.start_groups.size());
  }

  if (local_units > 0U || text.empty()) {
    if (!text.empty()) {
      text += "   ";
    }

    text += "Local units: " + std::to_string(local_units);

    if (contexts) {
      text += "   Contexts: " + std::to_string(*contexts);
    }
  }

  if (!cfg.log_center_url.empty()) {
    text += "   Log center: enabled";
  }

  return text;
}

static void add_startup_groups(nlohmann::ordered_json& out, const vlink::Launcher::Config& cfg,
                               const std::vector<vlink::LauncherDagNode>& nodes) {
  if (!cfg.start_groups.empty()) {
    out["start_groups"] = cfg.start_groups;
  }

  for (const auto& node : nodes) {
    if (!node.autostart) {
      out["standby_groups"][node.group].push_back(node.name);
    }
  }
}

static void append_startup_plan(std::string& out, const vlink::Launcher::Config& cfg,
                                const std::vector<std::string>& order, const std::vector<vlink::LauncherDagNode>& nodes,
                                bool colorize) {
  if (!cfg.start_groups.empty()) {
    out += "Remote groups (parallel preflight and start before local units)\n";

    for (const auto& [instance, group] : cfg.start_groups) {
      out += "  " + vlink::cli_sanitize_text(instance) + " -> " + vlink::cli_sanitize_text(group) + "\n";
    }
  }

  if (order.empty()) {
    return;
  }

  std::unordered_map<std::string_view, std::string_view> standby;

  for (const auto& node : nodes) {
    if (!node.autostart) {
      standby.emplace(node.name, node.group);
    }
  }

  const char* title = standby.empty() ? "Startup Order:" : "Local units (standby marked below):";
  out += colorize ? std::string(vlink::kCliAnsiBold) + title + std::string(vlink::kCliAnsiReset) : title;
  out += '\n';
  const size_t step_width = std::to_string(order.size()).size() + 2U;
  size_t step = 0U;

  for (const auto& name : order) {
    const auto it = standby.find(name);
    const auto label = it == standby.end() ? std::to_string(++step) + "." : "-";
    out += "  " + vlink::cli_pad_right(label, step_width) + vlink::cli_sanitize_text(name);

    if (it != standby.end()) {
      out += "  [standby group: " + vlink::cli_sanitize_text(it->second) + "]";
    }

    out += '\n';
  }
}

static std::string format_monitor_command(const std::string& name, const vlink::launcher::TransportOpts& tr) {
  const bool use_pid = name.front() == '-' || vlink::launcher_sanitize_token(name) != name;
  std::string cmd = "vlink-launcher top " + (use_pid ? vlink::Utils::get_pid_str() : name);
  cmd += " -d " + std::to_string(tr.domain_id);

  const bool simple_prefix = std::all_of(tr.path_prefix.begin(), tr.path_prefix.end(), [](unsigned char ch) {
    return std::isalnum(ch) || ch == '_' || ch == '.' || ch == '/' || ch == '-';
  });

  if (simple_prefix) {
    cmd += " -u " + tr.url_prefix;
  }

  if (!tr.native_mode) {
    cmd += " --remote";
  }

  if (!tr.security) {
    cmd += " --no-security";
  }

  int32_t pid = 0;
  const bool needs_discovery = use_pid || vlink::launcher_parse_decimal_pid(name, pid);

  if (!simple_prefix || !tr.status_url.empty() || !tr.control_url.empty() ||
      (needs_discovery && !tr.announce_url.empty()) || (tr.security && !tr.security_key.empty()) ||
      !tr.allow_ip.empty() || !tr.peer_ip.empty()) {
    cmd += "\n           Use matching launcher transport settings in the client environment.";
  }

  return cmd;
}

static int serve_launcher(vlink::Launcher& launcher, const vlink::Launcher::Filter& filter, size_t unit_count,
                          size_t host_count, bool state_enabled, bool plain_mode) {
  const bool colorize = vlink::cli_use_color(false, plain_mode);
  const auto& cfg = launcher.config();
  const std::string clean_name = vlink::cli_sanitize_text(cfg.name);
  const auto tr = vlink::launcher::to_transport_opts(cfg.transport);
  const std::string line1 = "Instance:  " + clean_name + " (pid=" + std::to_string(vlink::Utils::get_pid()) + ")   " +
                            format_startup_scope(cfg, unit_count, host_count);

  std::string out;
  if (colorize) {
    vlink::cli_print_box_header(out, "VLink Launcher Server (Ctrl+C to stop)",
                                {line1, format_transport_summary(tr), format_proxy_summary(cfg.proxy)},
                                vlink::cli_panel_width(true), true);
  } else {
    if (vlink::Utils::get_env("NO_COLOR").empty()) {
      vlink::Utils::set_env("NO_COLOR", "1");
    }

    out = line1 + "\n";
  }

  out += state_enabled ? "Monitor:   " + format_monitor_command(cfg.name, tr) + "\n"
                       : "Monitor:   disabled (--no-state)\n";
  vlink::cli_write_stdout(out);

  std::string err;
  vlink::Logger::init(cfg.name);
  const int rc = launcher.serve(filter, state_enabled, &err);

  if (rc != 0 && !err.empty()) {
    vlink::cli_print_error(err, !plain_mode);
  }

  return rc;
}

static int run_control_command(const argparse::ArgumentParser& cmd, vlink::Launcher::ControlOp op, const char* item_arg,
                               std::string_view verb_ing, std::string_view verb_past) {
  const auto target = cmd.get<std::string>("target");
  const auto item = cmd.get<std::string>(item_arg);
  const bool dry_run = cmd.get<bool>("--dry-run");
  const auto timeout_ms = cmd.get<uint32_t>("--timeout-ms");
  const bool json_mode = cmd.get<bool>("--json");
  const bool plain_mode = cmd.get<bool>("--plain");
  const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
  const auto transport = client_transport(cmd, json_mode);

  vlink::ElapsedTimer elapsed;
  elapsed.start();
  vlink::Launcher::ControlResult res;
  bool ok = false;

  {
    vlink::CliProgressGuard progress(
        (dry_run ? "Checking" : std::string(verb_ing)) + " '" + item + "' on '" + target + "'", colorize);
    ok = vlink::Launcher::control_instance(target, op, item, res, timeout_ms, nullptr, transport, dry_run);
  }

  const uint64_t elapsed_ms = elapsed.get();

  if (json_mode) {
    nlohmann::ordered_json out{{"ok", ok},
                               {"op", vlink::launcher_to_string(op)},
                               {"instance", target},
                               {"target", item},
                               {"request_id", res.request_id},
                               {"code", res.code},
                               {"message", res.message},
                               {"affected_units", res.affected_units},
                               {"hint", res.hint},
                               {"elapsed_ms", elapsed_ms}};

    if (dry_run) {
      out["dry_run"] = true;
      out["stop_order"] = res.stop_order;
      out["start_order"] = res.start_order;
    }

    vlink::cli_write_json(out);
    return ok ? 0 : 1;
  }

  if (!ok) {
    vlink::cli_print_action_err(res, colorize);
    return 1;
  }

  if (dry_run) {
    std::string summary =
        "Dry run  " + std::string(vlink::launcher_to_string(op)) + "  " + vlink::cli_sanitize_text(item) + "\n";
    summary += "Affected   " +
               (res.affected_units.empty()
                    ? "none"
                    : vlink::cli_sanitize_text(vlink::launcher_join_strings(res.affected_units, ", "))) +
               "\n";

    if (!res.stop_order.empty()) {
      summary += "Stop       " + vlink::cli_sanitize_text(vlink::launcher_join_strings(res.stop_order, " -> ")) + "\n";
    }

    if (!res.start_order.empty()) {
      summary += "Start      " + vlink::cli_sanitize_text(vlink::launcher_join_strings(res.start_order, " -> ")) + "\n";
    }

    vlink::cli_write_stdout(summary);
    return 0;
  }

  std::string ok_msg = res.message.empty() ? (std::string(verb_past) + " '" + item + "'.") : res.message;
  ok_msg += " (" + std::to_string(elapsed_ms) + "ms)";
  vlink::cli_print_action_ok(ok_msg, colorize);
  return 0;
}

static int handle_inspect_command(const argparse::ArgumentParser& inspect_cmd) {
  const bool json_mode = inspect_cmd.get<bool>("--json");
  const bool plain_mode = inspect_cmd.get<bool>("--plain");
  const bool explain = inspect_cmd.get<bool>("--explain");
  vlink::Launcher launcher;
  vlink::Launcher::Filter filter;
  std::vector<std::string> order;
  std::vector<vlink::LauncherDagNode> nodes;
  std::vector<vlink::LauncherSelection> selection;
  vlink::LauncherSharedHosts shared_hosts;
  vlink::LauncherPlan plan{&order, nullptr, &nodes};
  plan.shared_hosts = &shared_hosts;
  plan.selection = explain ? &selection : nullptr;
  std::string err;

  if (!load_and_validate_manifest(inspect_cmd, launcher, filter, err, plan)) {
    if (json_mode) {
      vlink::cli_write_json({{"ok", false}, {"error", err}});
    } else {
      vlink::cli_print_error(err, !plain_mode);
    }

    return 1;
  }

  const auto& cfg = launcher.config();
  const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
  const auto hosts = vlink::launcher_resolve_inspect_hosts(cfg, filter, order, shared_hosts, nodes);
  const auto routine_overrides = [](const vlink::Launcher::ModuleSpec& mod) -> nlohmann::ordered_json {
    if (mod.params_json != "{}") {
      auto params = nlohmann::ordered_json::parse(mod.params_json, nullptr, false);
      const auto it = params.find("launcher_routines");

      if (it != params.end()) {
        return std::move(*it);
      }
    }

    return {};
  };

  if (json_mode) {
    nlohmann::ordered_json units = nlohmann::ordered_json::array();

    for (const auto& node : nodes) {
      if (node.order < cfg.modules.size()) {
        const auto& m = cfg.modules[node.order];
        const vlink::Launcher::UnitMode eff_mode = filter.mode.value_or(m.mode);
        units.push_back(nlohmann::ordered_json{{"name", m.name},
                                               {"kind", "module"},
                                               {"mode", vlink::launcher_to_string(eff_mode)},
                                               {"process_name", m.process_name},
                                               {"group", m.group},
                                               {"scheduler_group", m.scheduler_group},
                                               {"lib", m.lib},
                                               {"class", m.class_name},
                                               {"priority", m.priority},
                                               {"period_ms", m.period_ms},
                                               {"restart", vlink::launcher_to_string(m.policy.restart)},
                                               {"watchdog_ms", m.policy.watchdog_ms},
                                               {"limits", vlink::launcher_format_limits_summary(m.policy.limits)},
                                               {"depends_on", node.deps},
                                               {"after", node.soft_deps}});

        auto routines = routine_overrides(m);

        if (!routines.empty()) {
          units.back()["launcher_routines"] = std::move(routines);
        }
      } else {
        const auto& p = cfg.processes[node.order - cfg.modules.size()];
        units.push_back(nlohmann::ordered_json{{"name", p.name},
                                               {"kind", "process"},
                                               {"mode", "process"},
                                               {"group", p.group},
                                               {"cmd", p.cmd},
                                               {"notify_ready", p.notify_ready},
                                               {"restart", vlink::launcher_to_string(p.policy.restart)},
                                               {"watchdog_ms", p.policy.watchdog_ms},
                                               {"limits", vlink::launcher_format_limits_summary(p.policy.limits)},
                                               {"depends_on", node.deps},
                                               {"after", node.soft_deps}});

        if (!explain) {
          units.back()["args"] = p.args;
        }
      }
    }

    auto groups = nlohmann::ordered_json::array();

    for (const auto& group : cfg.groups) {
      groups.push_back({{"name", group.name},
                        {"enabled", group.enabled},
                        {"colocate", group.colocate},
                        {"autostart", group.autostart}});
    }

    nlohmann::ordered_json hosts_json = nlohmann::ordered_json::array();

    for (const auto& h : hosts) {
      hosts_json.push_back(nlohmann::ordered_json{{"host_key", h.host_key},
                                                  {"kind", h.kind},
                                                  {"group", h.group},
                                                  {"scheduler", h.scheduler_desc},
                                                  {"scheduler_source", h.scheduler_source},
                                                  {"policy", h.policy_desc},
                                                  {"policy_source", h.policy_source},
                                                  {"limits", h.limits_desc},
                                                  {"limits_source", h.limits_source},
                                                  {"members", h.members},
                                                  {"member_details", h.member_details},
                                                  {"note", h.note}});
    }

    nlohmann::ordered_json out{{"name", cfg.name},
                               {"scheduler", cfg.scheduler},
                               {"scheduler_groups", cfg.scheduler_groups},
                               {"groups", std::move(groups)},
                               {"order", order},
                               {"hosts", std::move(hosts_json)},
                               {"units", std::move(units)}};
    add_transport_summary(out, cfg);
    add_startup_groups(out, cfg, nodes);

    if (explain) {
      auto decisions = nlohmann::ordered_json::array();

      for (const auto& item : selection) {
        decisions.push_back(
            {{"name", item.name}, {"selected", item.selected}, {"reason", item.reason}, {"source", item.source}});
      }

      out["selection"] = std::move(decisions);
    }

    vlink::cli_write_json(out);
    return 0;
  }

  std::string out;
  const size_t panel_cols = vlink::cli_panel_width(colorize);
  vlink::cli_print_box_header(
      out, "VLink Launcher Inspect (Resolved Host Layout)",
      {"Manifest:  " + vlink::cli_sanitize_text(cfg.name) + "   " +
           format_startup_scope(cfg, order.size(), hosts.size()),
       "Scheduler: " + vlink::launcher_format_scheduler_summary(cfg.scheduler) +
           "  (wheel=" + std::to_string(cfg.scheduler.wheel_slots) + "x" + std::to_string(cfg.scheduler.wheel_tick_ms) +
           "ms, stop_timeout=" + std::to_string(cfg.stop_timeout_ms) + "ms)",
       format_transport_summary(vlink::launcher::to_transport_opts(cfg.transport)), format_proxy_summary(cfg.proxy)},
      panel_cols, colorize);

  if (explain) {
    out += "Unit selection\n";

    for (const auto& item : selection) {
      out += item.selected ? "  + " : "  - ";
      out += vlink::cli_sanitize_text(item.name) + "  ";
      out += item.reason;

      if (!item.source.empty()) {
        out += " (" + vlink::cli_sanitize_text(item.source) + ")";
      }

      out += '\n';
    }

    out += '\n';
  }

  for (size_t i = 0; i < hosts.size(); ++i) {
    const auto& h = hosts[i];
    const std::string clean_title = vlink::cli_sanitize_text(h.title);

    if (colorize) {
      out += vlink::kCliAnsiHeaderBar;
      out += vlink::cli_pad_right(vlink::cli_clip_plain(" [" + std::to_string(i + 1U) + "] " + clean_title, panel_cols),
                                  panel_cols);
      out += vlink::kCliAnsiReset;
      out += '\n';
    } else {
      out += "[" + std::to_string(i + 1U) + "] " + clean_title + "\n";
    }

    out += "  Host Key:   " + vlink::cli_sanitize_text(h.host_key) + "\n";
    out += "  Scheduler:  " + h.scheduler_desc + "  [source: " + vlink::cli_sanitize_text(h.scheduler_source) + "]\n";
    out += "  Policy:     " + h.policy_desc + "  [source: " + vlink::cli_sanitize_text(h.policy_source) + "]\n";
    out += "  Limits:     " + h.limits_desc + "  [source: " + vlink::cli_sanitize_text(h.limits_source) + "]\n";

    if (!h.note.empty()) {
      const std::string clean_note = vlink::cli_sanitize_text(h.note);
      out += colorize ? ("  " + std::string(vlink::kCliAnsiYellow) + "Note:       " + clean_note +
                         std::string(vlink::kCliAnsiReset) + "\n")
                      : ("  Note:       " + clean_note + "\n");
    }

    out += "  Members (" + std::to_string(h.member_details.size()) + "):\n";

    for (const auto& md : h.member_details) {
      out += "    - " + vlink::cli_sanitize_text(md) + "\n";
    }

    out += '\n';
  }

  for (const auto& node : nodes) {
    if (node.order < cfg.modules.size()) {
      const auto& mod = cfg.modules[node.order];
      const auto routines = routine_overrides(mod);

      if (!routines.empty()) {
        out += "  " + vlink::cli_sanitize_text(mod.name) +
               " launcher_routines=" + vlink::cli_sanitize_text(routines.dump()) + "\n";
      }
    }
  }

  append_startup_plan(out, cfg, order, nodes, colorize);
  vlink::cli_write_stdout(out);

  return 0;
}

static void add_doctor_args(argparse::ArgumentParser& cmd) {
  cmd.add_description("[cli]    Check local capabilities, a deployment or an instance");
  add_manifest_args(cmd);
  cmd["config"]
      .default_value(std::string{})
      .nargs(argparse::nargs_pattern::optional)
      .help("Optional TOML manifest (loads plugin libraries to check exported classes)");
  cmd.add_argument("--instance").help("Query a running launcher by name or PID instead of checking a manifest");
  cmd.add_argument("--timeout-ms").scan<'u', uint32_t>().help("Maximum wait for the instance query (ms)");
  cmd.add_argument("--no-proxy").flag().help("Check the manifest without the embedded proxy");
  cmd.add_argument("--use-iox").flag().help("Check the manifest with embedded Iceoryx RouDi");
  add_transport_args(cmd);
  cmd.add_argument("--json").flag().help("Output diagnostic checks as JSON");
  cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");
}

static int handle_doctor_command(const argparse::ArgumentParser& cmd) {
  const bool json_mode = cmd.get<bool>("--json");
  const bool colorize = vlink::cli_use_color(json_mode, cmd.get<bool>("--plain"));
  const bool manifest = cmd.is_used("config");
  const bool online = cmd.is_used("--instance");
  const auto target = online ? cmd.get<std::string>("--instance") : std::string{};
  bool ok = true;
  std::string out;
  auto checks = nlohmann::ordered_json::array();
  nlohmann::ordered_json report;
  const size_t cols = vlink::cli_panel_width(colorize);

  if (!json_mode) {
    vlink::cli_print_box_header(out, "VLink Launcher Doctor", {"Version " VLINK_VERSION}, cols, colorize);
  }

  const auto check = [json_mode, colorize, cols, &ok, &out, &checks](std::string_view name, std::string_view status,
                                                                     std::string_view detail) {
    if (status == "fail") {
      ok = false;
    }

    if (json_mode) {
      checks.push_back({{"check", name}, {"status", status}, {"detail", detail}});
      return;
    }

    if (colorize) {
      const auto alert_color = status == "warn" ? vlink::kCliAnsiYellow : vlink::kCliAnsiRed;
      out += status == "pass" ? vlink::kCliAnsiGreen : alert_color;
    }

    out.push_back('[');
    out += status;
    out.push_back(']');

    if (colorize) {
      out += vlink::kCliAnsiReset;
    }

    const auto text = vlink::cli_sanitize_text(detail);
    out += "  ";

    if (colorize && 24U + vlink::cli_display_width(text) > cols) {
      out += vlink::cli_sanitize_text(name) + "\n  ";
    } else {
      out += vlink::cli_pad_right(vlink::cli_sanitize_text(name), 14U) + "  ";
    }

    out += text;
    out += '\n';
  };

  if (online && manifest) {
    check("arguments", "fail", "--instance cannot be used with a manifest.");
  } else if (online && target.empty()) {
    check("arguments", "fail", "--instance requires a name or PID.");
  } else if (cmd.get<bool>("--no-proxy") && cmd.get<bool>("--use-iox")) {
    check("arguments", "fail", "--no-proxy and --use-iox cannot be used together.");
  } else if (!online && cmd.is_used("--timeout-ms")) {
    check("arguments", "fail", "--timeout-ms requires --instance.");
  } else if (!manifest) {
    for (const auto* option :
         {"--env", "--overlay", "--group", "--only", "--skip", "--unit-mode", "--no-proxy", "--use-iox"}) {
      if (cmd.is_used(option)) {
        check("arguments", "fail", std::string(option) + " requires a manifest.");
        break;
      }
    }
  }

  using vlink::Url;
  static constexpr std::pair<const char*, Url::TransportEnableFlag> kBackends[] = {
      {"dds", Url::kEnableDds}, {"ddsc", Url::kEnableDdsc}, {"ddsr", Url::kEnableDdsr},  {"zenoh", Url::kEnableZenoh},
      {"shm", Url::kEnableShm}, {"shm2", Url::kEnableShm2}, {"intra", Url::kEnableIntra}};
  const auto flags = Url::get_transport_enable_flags();
  std::vector<std::string_view> linked;

  for (const auto& [name, flag] : kBackends) {
    if ((flags & flag) != 0U) {
      linked.emplace_back(name);
    }
  }

  check("built-in", linked.empty() ? "warn" : "pass", vlink::launcher_join_strings(linked));
  auto transport = client_transport(cmd, json_mode);
  vlink::launcher::TransportOpts tr;
  std::string instance_name;
  std::string log_center_url;
  std::vector<vlink::Launcher::DeploymentCheckItem> items;
  std::string err;

  if (ok && manifest) {
    vlink::Launcher launcher;
    vlink::Launcher::Filter filter;
    std::vector<std::string> order;
    vlink::LauncherPlan plan{&order};
    plan.deployment = true;

    if (!load_and_validate_manifest(cmd, launcher, filter, err, plan, true)) {
      check("manifest", "fail", err);
    } else {
      const auto& cfg = launcher.config();
      transport = cfg.transport;
      instance_name = cfg.name;
      log_center_url = cfg.log_center_url;
      const bool empty = order.empty() && cfg.start_groups.empty() && cfg.log_center_url.empty();
      check("manifest", empty ? "warn" : "pass",
            cfg.name + "  " + format_startup_scope(cfg, order.size()) +
                (cfg.start_groups.empty() ? "" : "  (peers checked at startup)"));

#ifndef VLINK_ENABLE_PROXY
      if (cfg.proxy.enabled && !cfg.proxy.use_iox) {
        check("proxy", "warn", "Embedded proxy requested but ENABLE_PROXY is off.");
      }
#endif

      (void)vlink::launcher_check_deployment(cfg, filter, order, items, &err);
      tr = vlink::launcher::to_transport_opts(transport);
    }
  } else if (ok) {
    tr = vlink::launcher::to_raw_transport_opts(transport);

    if (!vlink::launcher::validate_transport_opts(tr, {}, &err)) {
      check("transport", "fail", err);
    }
  }

  if (ok) {
    auto plugins = vlink::Utils::get_env("VLINK_TRANSPORT_PLUGINS");

    if (plugins.empty()) {
      plugins = vlink::Utils::get_env("VLINK_URL_PLUGINS");
    }

    const bool autoload = vlink::launcher_to_lower_ascii(plugins) == "auto";
    auto enabled = vlink::Helpers::split_any(plugins);

    for (auto& name : enabled) {
      vlink::Helpers::replace_string(name, "vlink-", "");

      if (name == "ddsf") {
        name = "dds";
      }
    }

    const auto prefix = vlink::launcher::parse_url_prefix(transport.url_prefix).scheme;
    const auto channel = [&tr, &check, &linked, &enabled, &prefix, &checks, autoload, json_mode](
                             std::string_view name, const std::string& url, bool custom) {
      const auto requested = custom ? vlink::launcher::extract_url_scheme(url) : prefix;
      const auto resolution = vlink::Url::inspect_transport(url, tr.scheme);
      const auto effective = resolution.scheme;

      if (!vlink::launcher::is_valid_transport_scheme(effective)) {
        check(name, "fail", "URL does not resolve to a supported launcher transport.");
        return;
      }

      std::string binding;

      if (!custom && prefix != tr.scheme) {
        binding = "VLINK_INTRA_BIND";
      }

      if (resolution.remapped) {
        binding += binding.empty() ? "VLINK_URL_REMAP" : " + VLINK_URL_REMAP";
      }

      if (!resolution.binding.empty()) {
        if (!binding.empty()) {
          binding += " + ";
        }

        binding += resolution.binding;
      }

      const bool builtin = std::find(linked.begin(), linked.end(), effective) != linked.end();
      const bool dynamic = autoload || std::find(enabled.begin(), enabled.end(), effective) != enabled.end();
      const char* fallback = dynamic ? "plugin unverified" : "unavailable";
      const char* availability = builtin ? "built-in" : fallback;
      const char* unavailable = dynamic ? "warn" : "fail";
      std::string detail = requested + "://";

      if (!binding.empty()) {
        detail.append(" -> ").append(effective).append(":// via ").append(binding);
      }

      if (!resolution.remapped) {
        detail += custom ? "  URL override" : "  domain=" + std::to_string(tr.domain_id);
      }

      detail.append("  ").append(availability);
      check(name, builtin ? "pass" : unavailable, detail);

      if (json_mode) {
        auto& item = checks.back();
        item["requested"] = requested;
        item["effective"] = effective;
        item["binding"] = std::move(binding);
        item["availability"] = availability;
      }
    };

    int32_t pid = 0;

    if (!online || vlink::launcher_parse_decimal_pid(target, pid)) {
      channel("announce", vlink::launcher::make_announce_url(tr), !tr.announce_url.empty());
    } else {
      instance_name = target;
    }

    const bool resolve_status = online && instance_name.empty() && tr.status_url.empty();

    if (!resolve_status) {
      channel("status", instance_name.empty() ? tr.status_url : vlink::launcher::make_status_url(tr, instance_name),
              !tr.status_url.empty());
    }

    if (!online) {
      channel("control", instance_name.empty() ? tr.control_url : vlink::launcher::make_control_url(tr, instance_name),
              !tr.control_url.empty());

      if (!manifest || std::any_of(items.begin(), items.end(),
                                   [](const auto& item) { return item.kind == "host" || item.kind == "command"; })) {
        const std::string notify_probe_url =
            tr.notify_url.empty()
                ? vlink::launcher::make_notify_url(tr, std::string(vlink::launcher::kNotifySessionBytes * 2U, '0'))
                : tr.notify_url;
        channel("notify", notify_probe_url, !tr.notify_url.empty());
      }

      if (!log_center_url.empty()) {
        channel("log", log_center_url, true);
      }
    }

#ifndef VLINK_ENABLE_SECURITY
    if (tr.security) {
      check("security", "warn", "AEAD requested but ENABLE_SECURITY is off.");
    }
#endif

    if (online && ok) {
      const uint32_t timeout =
          cmd.is_used("--timeout-ms") ? cmd.get<uint32_t>("--timeout-ms") : vlink::launcher_query_timeout_ms(target);
      vlink::LauncherClient client(target, transport);
      vlink::CliStatusSnapshot snapshot;
      const auto& info = snapshot.status.info;
      uint64_t query_us = 0U;

      vlink::CliStatusOptions options;
      options.schedulers = true;
      options.warmup = true;

      if (!vlink::cli_query_status(client, snapshot, 0U, true, timeout, query_us, err, options)) {
        check("instance", "fail", err);
      } else {
        if (resolve_status) {
          channel("status", vlink::launcher::make_status_url(tr, info.name), false);
        }

        if (json_mode) {
          report = {{"name", info.name}, {"pid", info.pid}, {"query_us", query_us}};
        }

        check("instance", info.running ? "pass" : "fail",
              info.name + "  pid=" + std::to_string(info.pid) + "  " + info.phase + "  " +
                  std::to_string(info.running_count) + "/" + std::to_string(info.unit_count));

        size_t standby = 0U;

        for (const auto& unit : info.units) {
          if (unit.state == vlink::Launcher::UnitState::kStandby) {
            ++standby;
          } else if (!unit.ready) {
            const bool failed =
                unit.state == vlink::Launcher::UnitState::kFailed || (unit.required && !unit.manually_stopped);
            check("unit", failed ? "fail" : "warn",
                  unit.name + "  " + std::string(vlink::launcher_to_string(unit.state)));
          } else if (unit.watchdog_ms > 0U && unit.heartbeat_age_ms > unit.watchdog_ms) {
            check("watchdog", "fail", unit.name + "  heartbeat overdue");
          } else if (unit.restart_count > 0U) {
            check("restarts", "warn", unit.name + "  restarts=" + std::to_string(unit.restart_count));
          }
        }

        if (standby > 0U) {
          check("standby", "pass", std::to_string(standby) + " waiting for an explicit start");
        }

        if (info.pending_hosts > 0U) {
          check("scheduler", "warn", "Pending hosts: " + std::to_string(info.pending_hosts));
        }

        for (const auto& sched : info.schedulers) {
          if (!sched.stats.policy_applied) {
            check("scheduler", "warn", sched.config.name + "  OS policy not applied");
          }

          if (!sched.stats.affinity_applied) {
            check("scheduler", "warn", sched.config.name + "  CPU affinity not applied");
          }

          if (sched.stats.overruns > 0U) {
            check("scheduler", "warn", sched.config.name + "  overruns=" + std::to_string(sched.stats.overruns));
          }
        }

        for (const auto& task : info.dag_tasks) {
          if (task.failures > 0U) {
            check("task", "warn", task.scheduler + "/" + task.name + "  failures=" + std::to_string(task.failures));
          }
        }
      }
    }
  }

  for (const auto& item : items) {
    check(item.kind, item.ok ? "pass" : "fail", item.unit + "  " + item.detail);
  }

  if (json_mode) {
    report["ok"] = ok;
    report["version"] = VLINK_VERSION;
    report["checks"] = std::move(checks);
    vlink::cli_write_json(report);
  } else {
    vlink::cli_write_stdout(out);
  }

  return ok ? 0 : 1;
}

static int handle_graph_command(const argparse::ArgumentParser& cmd) {
  const bool schedulers = cmd.get<bool>("--schedulers");
  const bool text = cmd.get<bool>("--text");
  const bool dot = cmd.get<bool>("--dot");
  const bool json = cmd.get<bool>("--json");
  vlink::Launcher launcher;
  vlink::Launcher::Filter filter;
  std::vector<vlink::LauncherDagNode> nodes;
  std::string err;

  if ((text && dot) || (json && (text || dot))) {
    err = "Choose only one graph format (--text, --dot or --json).";
  }

  if (!err.empty() || !load_and_validate_manifest(cmd, launcher, filter, err, {nullptr, nullptr, &nodes, schedulers})) {
    if (json) {
      vlink::cli_write_json({{"ok", false}, {"error", err}});
    } else {
      vlink::cli_print_error(err, !text);
    }
    return 1;
  }

  const auto& cfg = launcher.config();

  if (json) {
    auto items = nlohmann::ordered_json::array();

    for (const auto& node : nodes) {
      items.push_back({{"name", node.name},
                       {schedulers ? "host" : "group", node.group},
                       {"depends_on", node.deps},
                       {"after", node.soft_deps}});

      if (schedulers) {
        items.back()["scheduler"] = node.scheduler;
      }
    }

    nlohmann::ordered_json out{
        {"name", cfg.name}, {"graph", schedulers ? "schedulers" : "startup"}, {"nodes", std::move(items)}};
    vlink::cli_write_json(out);
  } else if (text || (!dot && VLINK_TERM_OUT.is_tty())) {
    vlink::cli_write_stdout(vlink::cli_render_graph(cfg.name, nodes, schedulers, vlink::cli_use_color(false, text)));
  } else {
    vlink::cli_write_stdout(vlink::launcher_format_dot_graph(cfg.name, nodes));
  }

  return 0;
}

static int handle_events_command(const argparse::ArgumentParser& cmd, const vlink::CliEventFilter& filter) {
  const auto target = cmd.get<std::string>("target");
  const bool follow = cmd.get<bool>("--follow");
  const bool json_mode = cmd.get<bool>("--json");
  const bool plain_mode = cmd.get<bool>("--plain");
  const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
  const auto interval = cmd.get<uint32_t>("--interval-ms");
  const bool resume = cmd.is_used("--since-seq");
  const uint32_t last = resume && !cmd.is_used("--last") ? 0U : cmd.get<uint32_t>("--last");

  static std::atomic<bool> stopped{false};
  struct SignalCleanup final {
    bool active{false};

    ~SignalCleanup() {
      if (active) {
        vlink::Utils::register_terminate_signal(nullptr, false, false);
      }
    }
  };

  SignalCleanup cleanup{follow};

  vlink::LauncherClient client(target, client_transport(cmd, json_mode || follow));

  if (follow) {
    vlink::Utils::register_terminate_signal([](int) { stopped.store(true, std::memory_order_release); }, false, false);
    vlink::launcher_watch_roudi(client, stopped);
  }

  vlink::LauncherClient::QueryOptions options;
  options.events_only = true;
  options.since_seq = cmd.get<uint64_t>("--since-seq");
  options.max_events = vlink::kLauncherMaxLifecycleEvents;
  bool first = true;

  do {
    std::string err;
    vlink::Launcher::InstanceInfo info;
    const auto timeout = first ? vlink::launcher_query_timeout_ms(target) : 2000U;
    const bool ok = client.query(info, options, timeout, &err);

    if (stopped.load(std::memory_order_acquire)) {
      break;
    }

    if (!ok || ((resume || !first) && info.oldest_event_seq > 0U && options.since_seq < info.oldest_event_seq - 1U)) {
      if (ok) {
        err = "Event history gap. Oldest retained sequence is " + std::to_string(info.oldest_event_seq) + ".";
      }

      if (json_mode) {
        vlink::cli_write_json({{"ok", false}, {"error", err}, {"oldest_seq", info.oldest_event_seq}}, -1);
      } else {
        vlink::cli_print_error(err, !plain_mode);
      }

      return 1;
    }

    vlink::cli_print_events(info, filter, first ? last : 0U, json_mode, colorize, follow);

    if (!follow) {
      break;
    }

    if (!info.events.empty()) {
      options.since_seq = info.events.back().seq;
    }

    first = false;
    vlink::DeadlineTimer delay(interval);

    while (!stopped.load(std::memory_order_acquire) && !delay.has_expired()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(std::min<int64_t>(delay.remaining_time(), 100)));
    }
  } while (!stopped.load(std::memory_order_acquire));

  return 0;
}

int main(int argc, char* argv[]) {
  vlink::Utils::set_console_utf8_output();
  VLINK_TERM_OUT.init();

  const auto has_flag = [argc, argv](std::string_view flag) {
    return std::find(argv + 1, argv + argc, flag) != argv + argc;
  };

  if (has_flag("--plain") && vlink::Utils::get_env("NO_COLOR").empty()) {
    vlink::Utils::set_env("NO_COLOR", "1");
  }

  const auto argument_error = [&has_flag](std::string_view message, const argparse::ArgumentParser* usage = nullptr) {
    if (has_flag("--json")) {
      vlink::cli_write_json({{"ok", false}, {"error", message}}, -1);
    } else {
      vlink::cli_print_error(message, !has_flag("--plain") && !has_flag("--text"));

      if (usage != nullptr) {
        std::cerr << *usage;
      }
    }

    return 1;
  };

  enum class RoleFilter : uint8_t {
    kAll = 0,
    kServer = 1,
    kCli = 2,
  };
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
      return argument_error("'" + std::string(token) + "' is a CLI command; omit --server or use --cli.");
    }

    if (role_filter == RoleFilter::kCli && is_server_subcommand(token)) {
      return argument_error("'" + std::string(token) + "' is a server command; omit --cli or use --server.");
    }

    if (token == "host") {
      if (argc == arg_start + 1) {
        return vlink::run_launcher_host();
      }

      const std::string_view arg(argv[arg_start + 1]);

      if (arg != "-h" && arg != "--help") {
        return argument_error("Unknown host argument '" + std::string(arg) + "'.");
      }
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
  program.set_usage_max_line_width(80);

  if (role_filter == RoleFilter::kServer) {
    program.add_description("Run a module or a TOML manifest");
  } else if (role_filter == RoleFilter::kCli) {
    program.add_description("Inspect manifests and manage running instances");
  } else {
    program.add_description("Use --server or --cli to list commands for one role");
  }

  std::string example_str = "Example:";

  if (role_filter != RoleFilter::kCli) {
    example_str += "\n  vlink-launcher run robot.toml";
    example_str += "\n  vlink-launcher robot.toml";
  }

  if (role_filter != RoleFilter::kServer) {
    example_str += "\n  vlink-launcher inspect robot.toml --explain";
    example_str += "\n  vlink-launcher doctor --instance robot";
    example_str += "\n  vlink-launcher graph robot.toml --schedulers";
    example_str += "\n  vlink-launcher graph robot.toml > startup.dot";
    example_str += "\n  vlink-launcher status robot --watch";
    example_str += "\n  vlink-launcher restart-unit robot camera";
    example_str += "\n  vlink-launcher stop-group robot perception";
    example_str += "\n  vlink-launcher wait-ready robot --unit camera";
  }

  program.add_epilog(std::move(example_str));

  argparse::ArgumentParser run_cmd("run", VLINK_VERSION, argparse::default_arguments::help);
  run_cmd.add_description("[server] Start and supervise a TOML launch manifest");
  add_manifest_args(run_cmd);
  run_cmd.add_argument("--dry-run").flag().help("Validate and print startup plan without executing units");
  run_cmd.add_argument("--json").flag().help("Output --dry-run plan as JSON");
  run_cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");
  run_cmd.add_argument("--no-state").flag().help("Disable VLink control/announce server channels");
  run_cmd.add_argument("--no-proxy").flag().help("Disable embedded ProxyServer");
  run_cmd.add_argument("--use-iox").flag().help("Enable embedded Iceoryx RouDi via ProxyServer");
  add_transport_args(run_cmd);

  argparse::ArgumentParser exec_cmd("exec", VLINK_VERSION, argparse::default_arguments::help);
  exec_cmd.add_description("[server] Run a module without a manifest");
  exec_cmd.add_argument("lib").help("Shared library name or path");
  exec_cmd.add_argument("--class").default_value(std::string{}).nargs(1).help("Exported module class name");
  exec_cmd.add_argument("--name")
      .default_value(std::string{})
      .nargs(1)
      .help("Instance and unit name (defaults to the class name or library filename)");
  exec_cmd.add_argument("--plugin-dir").append().help("Plugin search dir");
  exec_cmd.add_argument("--params").default_value(std::string("{}")).nargs(1).help("JSON object of module parameters");
  exec_cmd.add_argument("--remaps").default_value(std::string("{}")).nargs(1).help("JSON object of URL remap rules");
  exec_cmd.add_argument("--period-ms")
      .scan<'u', uint32_t>()
      .default_value(0U)
      .nargs(1)
      .help("Periodic on_tick interval (ms)");
  exec_cmd.add_argument("--mode")
      .default_value(std::string("single"))
      .nargs(1)
      .help("Scheduler mode: single|multi|deterministic");
  exec_cmd.add_argument("--threads").scan<'u', uint32_t>().help("Worker threads for --mode multi");
  exec_cmd.add_argument("--queue")
      .default_value(std::string("normal"))
      .nargs(1)
      .help("Task and coroutine queue: normal|fifo|lockfree|priority (fifo aliases normal)");
  exec_cmd.add_argument("--priority")
      .scan<'u', uint16_t>()
      .default_value(static_cast<uint16_t>(vlink::MessageLoop::kNormalPriority))
      .nargs(1)
      .help("Module task and routine priority (1..65535, higher first on priority queues)");
  exec_cmd.add_argument("--os-policy")
      .default_value(std::string("default"))
      .nargs(1)
      .help("OS policy: default|fifo|rr");
  exec_cmd.add_argument("--os-priority").scan<'i', int>().default_value(0).nargs(1).help("OS thread priority");
  exec_cmd.add_argument("--cpus").help("Comma-separated CPU IDs, e.g. 2,3,4");
  exec_cmd.add_argument("--pin-workers").flag().help("Pin one multi-mode worker per CPU in --cpus order");
  exec_cmd.add_argument("--tick-ms")
      .scan<'u', uint32_t>()
      .default_value(0U)
      .nargs(1)
      .help("Deterministic scheduler auto-tick interval (ms)");
  exec_cmd.add_argument("--stop-timeout-ms")
      .scan<'u', uint32_t>()
      .default_value(3000U)
      .nargs(1)
      .help("Graceful stop timeout (ms)");
  exec_cmd.add_argument("--no-state").flag().help("Disable VLink control/announce server channels");
  exec_cmd.add_argument("--no-proxy").flag().help("Disable embedded ProxyServer");
  exec_cmd.add_argument("--use-iox").flag().help("Enable embedded Iceoryx RouDi via ProxyServer");
  exec_cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");
  add_transport_args(exec_cmd);

  argparse::ArgumentParser host_cmd("host", VLINK_VERSION, argparse::default_arguments::help);
  host_cmd.add_description("[server] Load a managed process host (internal)");

  argparse::ArgumentParser validate_cmd("validate", VLINK_VERSION, argparse::default_arguments::help);
  validate_cmd.add_description("[cli]    Validate a manifest and optionally check deployment");
  add_manifest_args(validate_cmd);
  validate_cmd.add_argument("--deployment")
      .flag()
      .help("Verify host binary, plugin libs/classes, commands, and cwds on this machine");
  validate_cmd.add_argument("--json").flag().help("Output validation result as JSON");
  validate_cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");

  argparse::ArgumentParser inspect_cmd("inspect", VLINK_VERSION, argparse::default_arguments::help);
  inspect_cmd.add_description("[cli]    Inspect hosts, groups, policies and limits");
  add_manifest_args(inspect_cmd);
  inspect_cmd.add_argument("--explain")
      .flag()
      .help("Show why each unit is selected or excluded (omit process arguments)");
  inspect_cmd.add_argument("--json").flag().help("Output inspection details as JSON");
  inspect_cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");

  argparse::ArgumentParser doctor_cmd("doctor", VLINK_VERSION, argparse::default_arguments::help);
  add_doctor_args(doctor_cmd);

  argparse::ArgumentParser graph_cmd("graph", VLINK_VERSION, argparse::default_arguments::help);
  graph_cmd.add_description("[cli]    Show startup or scheduler dependencies");
  add_manifest_args(graph_cmd);
  graph_cmd.add_argument("--schedulers").flag().help("Show task dependencies within each scheduler");
  graph_cmd.add_argument("--text").flag().help("List nodes and predecessors in plain text");
  graph_cmd.add_argument("--dot").flag().help("Output Graphviz DOT, including in a terminal");
  graph_cmd.add_argument("--json").flag().help("Output graph nodes and dependencies as JSON");

  argparse::ArgumentParser ps_cmd("ps", VLINK_VERSION, argparse::default_arguments::help);
  ps_cmd.add_description("[cli]    List running instances");
  ps_cmd.add_argument("--timeout-ms")
      .scan<'u', uint32_t>()
      .nargs(1)
      .help("Fixed window in ms (max 10000). Defaults to 3500 ms total, up to 550 ms after first match");
  add_transport_args(ps_cmd);
  ps_cmd.add_argument("--json").flag().help("Output instance list as JSON");
  ps_cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");

  std::string unit_filter;
  std::string group_filter;
  const char* empty_filter = nullptr;
  const auto add_filter = [&empty_filter](argparse::ArgumentParser& cmd, const char* option,
                                          std::string& filter) -> argparse::Argument& {
    return cmd.add_argument(option).action([&filter, &empty_filter, option](const std::string& value) {
      if (value.empty()) {
        empty_filter = option;
      }

      filter = value;
    });
  };

  argparse::ArgumentParser status_cmd("status", VLINK_VERSION, argparse::default_arguments::help);
  status_cmd.add_description("[cli]    Show unit status and failures");
  status_cmd.add_argument("target").help("Launcher instance name or PID");
  add_filter(status_cmd, "--unit", unit_filter).help("Show detailed view for a single unit");
  add_filter(status_cmd, "--group", group_filter).help("Show only members of this group");
  status_cmd.add_argument("--failed").flag().help("Show only failed units");
  status_cmd.add_argument("--summary").flag().help("Show lifecycle counts for the selected units");
  status_cmd.add_argument("--watch").flag().help("Live auto-refresh view; interactive keyboard TUI on TTY");
  status_cmd.add_argument("--interval-ms")
      .scan<'u', uint32_t>()
      .default_value(500U)
      .nargs(1)
      .help("Refresh interval for --watch (ms)");
  add_transport_args(status_cmd);
  status_cmd.add_argument("--json").flag().help("Output status snapshot (or NDJSON stream with --watch)");
  status_cmd.add_argument("--plain").flag().help("Disable ANSI colors and interactive TUI");

  argparse::ArgumentParser top_cmd("top", VLINK_VERSION, argparse::default_arguments::help);
  top_cmd.add_description("[cli]    Monitor a running instance");
  top_cmd.add_argument("target").help("Launcher instance name or PID");
  add_filter(top_cmd, "--unit", unit_filter).help("Initial unit filter");
  for (auto* cmd : {&status_cmd, &top_cmd}) {
    cmd->add_argument("--schedulers")
        .flag()
        .help("Show scheduler queues, policies, frame timings, routines and component counts");
    cmd->add_argument("--processes").flag().help("Sample CPU, resident memory and threads by process");
    cmd->add_argument("--perf").flag().help("Sample DAG task latency and rates");
  }
  top_cmd.add_argument("--interval-ms")
      .scan<'u', uint32_t>()
      .default_value(500U)
      .nargs(1)
      .help("Refresh interval (ms)");
  add_transport_args(top_cmd);
  top_cmd.add_argument("--plain").flag().help("Disable interactive TUI and emit plain snapshots");

  argparse::ArgumentParser stop_cmd("stop", VLINK_VERSION, argparse::default_arguments::help);
  stop_cmd.add_description("[cli]    Stop a running instance");
  stop_cmd.add_argument("target").help("Launcher instance name or PID");
  stop_cmd.add_argument("--timeout-ms")
      .scan<'u', uint32_t>()
      .default_value(5000U)
      .nargs(1)
      .help("Maximum wait time for instance shutdown (ms)");
  add_transport_args(stop_cmd);
  stop_cmd.add_argument("--json").flag().help("Output stop result as JSON");
  stop_cmd.add_argument("--plain").flag().help("Disable ANSI colors");

  argparse::ArgumentParser start_unit_cmd("start-unit", VLINK_VERSION, argparse::default_arguments::help);
  start_unit_cmd.add_description("[cli]    Start a stopped unit");
  add_control_args(start_unit_cmd, "unit", "Target unit name");

  argparse::ArgumentParser stop_unit_cmd("stop-unit", VLINK_VERSION, argparse::default_arguments::help);
  stop_unit_cmd.add_description("[cli]    Stop a unit and suppress automatic restarts");
  add_control_args(stop_unit_cmd, "unit", "Target unit name");

  argparse::ArgumentParser restart_unit_cmd("restart-unit", VLINK_VERSION, argparse::default_arguments::help);
  restart_unit_cmd.add_description("[cli]    Restart a single unit in place");
  add_control_args(restart_unit_cmd, "unit", "Target unit name");

  argparse::ArgumentParser start_group_cmd("start-group", VLINK_VERSION, argparse::default_arguments::help);
  start_group_cmd.add_description("[cli]    Start all units in a functional group");
  add_control_args(start_group_cmd, "group", "Target group name");

  argparse::ArgumentParser stop_group_cmd("stop-group", VLINK_VERSION, argparse::default_arguments::help);
  stop_group_cmd.add_description("[cli]    Stop all units in a functional group");
  add_control_args(stop_group_cmd, "group", "Target group name");

  argparse::ArgumentParser restart_group_cmd("restart-group", VLINK_VERSION, argparse::default_arguments::help);
  restart_group_cmd.add_description("[cli]    Restart all units in a functional group");
  add_control_args(restart_group_cmd, "group", "Target group name");

  argparse::ArgumentParser wait_ready_cmd("wait-ready", VLINK_VERSION, argparse::default_arguments::help);
  wait_ready_cmd.add_description("[cli]    Wait for an instance, unit or group to be ready");
  wait_ready_cmd.add_argument("target").help("Launcher instance name or PID");
  add_filter(wait_ready_cmd, "--unit", unit_filter).help("Wait for a single unit");
  add_filter(wait_ready_cmd, "--group", group_filter).help("Wait for all active units of a group");
  wait_ready_cmd.add_argument("--stable-ms")
      .scan<'u', uint32_t>()
      .default_value(0U)
      .nargs(1)
      .help("Require continuous readiness for this many milliseconds");
  wait_ready_cmd.add_argument("--timeout-ms")
      .scan<'u', uint32_t>()
      .default_value(10000U)
      .nargs(1)
      .help("Maximum readiness wait time (ms)");
  add_transport_args(wait_ready_cmd);
  wait_ready_cmd.add_argument("--json").flag().help("Output readiness result as JSON");
  wait_ready_cmd.add_argument("--plain").flag().help("Disable ANSI colors");

  argparse::ArgumentParser events_cmd("events", VLINK_VERSION, argparse::default_arguments::help);
  events_cmd.add_description("[cli]    Show recent lifecycle events");
  events_cmd.add_argument("target").help("Launcher instance name or PID");
  add_filter(events_cmd, "--unit", unit_filter).help("Filter events by recorded unit name");
  add_filter(events_cmd, "--group", group_filter).help("Filter events by recorded group name");
  events_cmd.add_argument("--last").scan<'u', uint32_t>().default_value(20U).nargs(1).help(
      "Number of most recent matching events to show (0 = all)");
  events_cmd.add_argument("--follow").flag().help("Follow new lifecycle events (NDJSON with --json)");
  events_cmd.add_argument("--since-seq")
      .scan<'u', uint64_t>()
      .default_value(uint64_t{0})
      .nargs(1)
      .help("Return events after this sequence in the current run");
  events_cmd.add_argument("--interval-ms")
      .scan<'u', uint32_t>()
      .default_value(500U)
      .nargs(1)
      .help("Polling interval for --follow in ms (100..60000)");
  add_transport_args(events_cmd);
  events_cmd.add_argument("--json").flag().help("Output events as JSON");
  events_cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");

  argparse::ArgumentParser list_cmd("list", VLINK_VERSION, argparse::default_arguments::help);
  list_cmd.add_description("[cli]    List module classes exported by a plugin");
  list_cmd.add_argument("lib").help("Shared library name or path");
  list_cmd.add_argument("--plugin-dir").append().help("Plugin search dir");
  list_cmd.add_argument("--json").flag().help("Output module list as JSON");

  std::vector<argparse::ArgumentParser*> registered_subparsers;
  registered_subparsers.reserve(20U);

  if (role_filter != RoleFilter::kCli) {
    registered_subparsers.insert(registered_subparsers.end(), {&run_cmd, &exec_cmd, &host_cmd});
  }

  if (role_filter != RoleFilter::kServer) {
    registered_subparsers.insert(registered_subparsers.end(),
                                 {&validate_cmd, &inspect_cmd, &doctor_cmd, &graph_cmd, &ps_cmd, &status_cmd, &top_cmd,
                                  &stop_cmd, &start_unit_cmd, &stop_unit_cmd, &restart_unit_cmd, &start_group_cmd,
                                  &stop_group_cmd, &restart_group_cmd, &wait_ready_cmd, &events_cmd, &list_cmd});
  }

  for (auto* sp : registered_subparsers) {
    sp->set_usage_max_line_width(80);
    program.add_subparser(*sp);
  }

  try {
    program.parse_args(effective_args);
  } catch (const std::exception& ex) {
    for (const auto* sp : registered_subparsers) {
      if (program.is_subcommand_used(*sp)) {
        return argument_error(ex.what(), sp);
      }
    }

    return argument_error(ex.what(), &program);
  }

  if (empty_filter != nullptr) {
    return argument_error(std::string(empty_filter) + " requires a non-empty name.");
  }

  if (!unit_filter.empty() && !group_filter.empty() && !program.is_subcommand_used(events_cmd)) {
    return argument_error("--unit and --group are mutually exclusive.");
  }

  if (role_filter != RoleFilter::kCli && program.is_subcommand_used(run_cmd)) {
    const bool plain_mode = run_cmd.get<bool>("--plain");
    const bool json_mode = run_cmd.get<bool>("--json");
    const bool dry_run = run_cmd.get<bool>("--dry-run");

    auto emit_run_err = [plain_mode, json_mode, dry_run](const std::string& message) {
      if (json_mode) {
        vlink::cli_write_json({{"ok", false}, {"dry_run", dry_run}, {"error", message}});
      } else {
        vlink::cli_print_error(message, !plain_mode);
      }
    };

    if (json_mode && !dry_run) {
      emit_run_err("--json is only supported with --dry-run.");
      return 1;
    }

    if (run_cmd.get<bool>("--no-proxy") && run_cmd.get<bool>("--use-iox")) {
      emit_run_err("--no-proxy and --use-iox cannot be used together.");
      return 1;
    }

    vlink::Launcher launcher;
    vlink::Launcher::Filter filter;
    std::vector<std::string> order;
    std::string err;

    vlink::LauncherSharedHosts shared_hosts;
    std::vector<vlink::LauncherDagNode> nodes;
    vlink::LauncherPlan plan{&order, nullptr, dry_run ? &nodes : nullptr};
    plan.shared_hosts = &shared_hosts;

    if (!load_and_validate_manifest(run_cmd, launcher, filter, err, plan, true)) {
      emit_run_err(err);
      return 1;
    }

    const auto& cfg = launcher.config();

    if (dry_run && json_mode) {
      nlohmann::ordered_json out{{"dry_run", true}, {"name", cfg.name}, {"order", order}};
      add_transport_summary(out, cfg);
      add_startup_groups(out, cfg, nodes);
      vlink::cli_write_json(out);
      return 0;
    }

    const size_t host_count = vlink::launcher_resolve_inspect_hosts(cfg, filter, order, shared_hosts).size();

    if (dry_run) {
      const bool colorize = vlink::cli_use_color(false, plain_mode);
      const std::string clean_name = vlink::cli_sanitize_text(cfg.name);
      std::string out;
      vlink::cli_print_box_header(
          out, "VLink Launcher Dry-Run Plan",
          {"Manifest:  " + clean_name + "   " + format_startup_scope(cfg, order.size(), host_count),
           format_transport_summary(vlink::launcher::to_transport_opts(cfg.transport)),
           format_proxy_summary(cfg.proxy)},
          vlink::cli_panel_width(colorize), colorize);
      append_startup_plan(out, cfg, order, nodes, colorize);
      vlink::cli_write_stdout(out);
      return 0;
    }

    return serve_launcher(launcher, filter, order.size(), host_count, !run_cmd.get<bool>("--no-state"), plain_mode);
  }

  if (role_filter != RoleFilter::kCli && program.is_subcommand_used(exec_cmd)) {
    const bool plain_mode = exec_cmd.get<bool>("--plain");

    if (exec_cmd.get<bool>("--no-proxy") && exec_cmd.get<bool>("--use-iox")) {
      vlink::cli_print_error("--no-proxy and --use-iox cannot be used together.", !plain_mode);
      return 1;
    }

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
    cfg.scheduler.pin_workers = exec_cmd.get<bool>("--pin-workers");
    cfg.scheduler.tick_ms = exec_cmd.get<uint32_t>("--tick-ms");

    if (exec_cmd.is_used("--mode") &&
        !vlink::launcher_parse_scheduler_mode(exec_cmd.get<std::string>("--mode"), cfg.scheduler.mode)) {
      vlink::cli_print_error("Invalid --mode value.", !plain_mode);
      return 1;
    }

    if (exec_cmd.is_used("--threads")) {
      cfg.scheduler.threads = exec_cmd.get<uint32_t>("--threads");
    }

    if (exec_cmd.is_used("--queue") &&
        !vlink::launcher_parse_queue_type(exec_cmd.get<std::string>("--queue"), cfg.scheduler.queue)) {
      vlink::cli_print_error("Invalid --queue value.", !plain_mode);
      return 1;
    }

    if (!vlink::launcher_parse_os_policy(exec_cmd.get<std::string>("--os-policy"), cfg.scheduler.os_policy)) {
      vlink::cli_print_error("Invalid --os-policy value.", !plain_mode);
      return 1;
    }

    if (exec_cmd.is_used("--cpus") &&
        !vlink::launcher_parse_cpus(exec_cmd.get<std::string>("--cpus"), cfg.scheduler.cpus)) {
      vlink::cli_print_error("Invalid --cpus value.", !plain_mode);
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
      mod.name = mod.class_name.empty() ? vlink::Logger::extract_filename(mod.lib) : mod.class_name;
    }

    cfg.name = mod.name;
    cfg.scheduler.name = mod.name;

    {
      const auto remap_json = nlohmann::ordered_json::parse(exec_cmd.get<std::string>("--remaps"), nullptr, false);

      if (!remap_json.is_object()) {
        vlink::cli_print_error("--remaps must be a valid JSON object.", !plain_mode);
        return 1;
      }

      for (const auto& item : remap_json.items()) {
        if (!item.value().is_string()) {
          vlink::cli_print_error("--remaps values must be strings.", !plain_mode);
          return 1;
        }

        mod.remaps.emplace(item.key(), item.value().get<std::string>());
      }
    }

    cfg.modules.push_back(std::move(mod));

    vlink::Launcher launcher;
    std::string err;

    if (!launcher.set_config(std::move(cfg), &err)) {
      vlink::cli_print_error(err, !plain_mode);
      return 1;
    }

    const auto& config = launcher.config();

    if (config.scheduler.mode == vlink::LauncherScheduler::Mode::kDeterministic && config.scheduler.tick_ms == 0U) {
      vlink::cli_write_stdout("Scheduler: tick=manual. Use a positive --tick-ms to drive on_tick() automatically.\n");
    }

    return serve_launcher(launcher, {}, 1U, 1U, !exec_cmd.get<bool>("--no-state"), plain_mode);
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(validate_cmd)) {
    const bool json_mode = validate_cmd.get<bool>("--json");
    const bool plain_mode = validate_cmd.get<bool>("--plain");
    const bool deployment = validate_cmd.get<bool>("--deployment");

    if (json_mode || deployment) {
      vlink::Logger::set_console_level(json_mode ? vlink::Logger::kOff : vlink::Logger::kError);
    }

    vlink::Launcher launcher;
    vlink::Launcher::Filter filter;
    std::vector<std::string> order;
    std::string err;
    std::vector<vlink::LauncherDagNode> nodes;
    vlink::LauncherPlan plan{&order, nullptr, &nodes};
    plan.deployment = deployment;

    vlink::LauncherSharedHosts shared_hosts;
    plan.shared_hosts = &shared_hosts;

    if (!load_and_validate_manifest(validate_cmd, launcher, filter, err, plan)) {
      if (json_mode) {
        vlink::cli_write_json({{"valid", false}, {"error", err}});
      } else {
        vlink::cli_print_error(err, !plain_mode);
      }

      return 1;
    }

    const bool colorize = vlink::cli_use_color(json_mode, plain_mode);

    if (plan.deployment) {
      std::vector<vlink::Launcher::DeploymentCheckItem> items;
      std::string deploy_err;
      const size_t failed_n = vlink::launcher_check_deployment(launcher.config(), filter, order, items, &deploy_err);
      const bool deploy_ok = failed_n == 0U;

      if (!json_mode && items.empty() && deploy_ok) {
        const auto& cfg = launcher.config();
        std::string out = "No local deployment checks for '" + vlink::cli_sanitize_text(cfg.name) + "'.\n";
        append_startup_plan(out, cfg, order, nodes, colorize);
        vlink::cli_write_stdout(out);
        return 0;
      }

      if (json_mode) {
        nlohmann::ordered_json checks = nlohmann::ordered_json::array();

        for (const auto& it : items) {
          checks.push_back(nlohmann::ordered_json{{"unit", it.unit},
                                                  {"kind", it.kind},
                                                  {"target", it.target},
                                                  {"ok", it.ok},
                                                  {"resolved_path", it.resolved_path},
                                                  {"detail", it.detail}});
        }

        nlohmann::ordered_json out{{"valid", deploy_ok}, {"deployment_ok", deploy_ok}, {"name", launcher.config().name},
                                   {"order", order},     {"error", deploy_err},        {"checks", std::move(checks)}};
        add_startup_groups(out, launcher.config(), nodes);
        vlink::cli_write_json(out);
        return deploy_ok ? 0 : 1;
      }

      const size_t passed_n = items.size() - failed_n;
      size_t w_unit = 14U;

      for (const auto& it : items) {
        const size_t unit_w = vlink::cli_display_width(vlink::cli_sanitize_text(it.unit));
        w_unit = std::max(w_unit, std::min<size_t>(28U, unit_w + 2U));
      }

      std::string out;
      const size_t panel_cols = vlink::cli_panel_width(colorize);
      vlink::cli_print_box_header(
          out, "VLink Launcher Deployment Check",
          {"Manifest: " + vlink::cli_sanitize_text(launcher.config().name) + "   " +
           format_startup_scope(launcher.config(), order.size()) + "   Checks: " + std::to_string(items.size()) + " (" +
           std::to_string(passed_n) + " passed, " + std::to_string(failed_n) + " failed)"},
          panel_cols, colorize);
      const std::string hdr = vlink::cli_pad_right("UNIT", w_unit) + vlink::cli_pad_right("KIND", 10U) +
                              vlink::cli_pad_right("RESULT", 10U) + "RESOLVED / DETAIL";

      if (colorize) {
        out += vlink::kCliAnsiHeaderBar;
        out += vlink::cli_pad_right(vlink::cli_clip_plain(hdr, panel_cols), panel_cols);
        out += vlink::kCliAnsiReset;
        out += '\n';
      } else {
        out += hdr;
        out += '\n';
      }

      for (const auto& it : items) {
        std::string badge;

        if (it.ok) {
          badge = colorize ? (std::string(vlink::kCliAnsiGreen) + "OK" + std::string(vlink::kCliAnsiReset)) : "OK";
        } else {
          badge = colorize ? (std::string(vlink::kCliAnsiRed) + "FAIL" + std::string(vlink::kCliAnsiReset)) : "FAIL";
        }

        std::string row_line = vlink::cli_pad_right(vlink::cli_clip_plain(it.unit, w_unit - 2U), w_unit);
        row_line += vlink::cli_pad_right(vlink::cli_sanitize_text(it.kind), 10U);
        row_line += vlink::cli_pad_right(badge, 10U);
        const auto path = vlink::cli_sanitize_text(it.resolved_path.empty() ? it.target : it.resolved_path);
        const auto detail = vlink::cli_sanitize_text(it.detail);
        const bool wrap = colorize && vlink::cli_display_width(row_line) + vlink::cli_display_width(path) +
                                              vlink::cli_display_width(detail) + 3U >
                                          panel_cols;
        out += row_line;

        if (wrap) {
          out += "\n  ";
        }

        out += path;

        if (!detail.empty()) {
          out += wrap ? "\n  " : " ";
          out.append("(").append(detail).append(")");
        }

        out += '\n';
      }

      vlink::cli_write_stdout(out);

      if (!deploy_ok) {
        vlink::cli_print_error(deploy_err, !plain_mode);
        return 1;
      }

      vlink::cli_print_action_ok("Local deployment checks passed for '" + launcher.config().name + "'.", colorize);
      return 0;
    }

    if (json_mode) {
      nlohmann::ordered_json out{{"valid", true}, {"name", launcher.config().name}, {"order", order}};
      add_startup_groups(out, launcher.config(), nodes);
      vlink::cli_write_json(out);
    } else {
      const auto hosts = vlink::launcher_resolve_inspect_hosts(launcher.config(), filter, order, shared_hosts);
      vlink::cli_print_action_ok("Manifest '" + launcher.config().name + "' valid (" +
                                     format_startup_scope(launcher.config(), order.size(), hosts.size()) + ").",
                                 colorize);
      std::string list_out;

      append_startup_plan(list_out, launcher.config(), order, nodes, colorize);
      vlink::cli_write_stdout(list_out);
    }

    return 0;
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(inspect_cmd)) {
    return handle_inspect_command(inspect_cmd);
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(doctor_cmd)) {
    return handle_doctor_command(doctor_cmd);
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(graph_cmd)) {
    return handle_graph_command(graph_cmd);
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(ps_cmd)) {
    const bool json_mode = ps_cmd.get<bool>("--json");
    const bool plain_mode = ps_cmd.get<bool>("--plain");
    const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
    const auto transport = client_transport(ps_cmd, json_mode);
    std::string tr_err;
    std::vector<vlink::Launcher::InstanceInfo> instances;

    {
      vlink::CliProgressGuard progress("Discovering running launcher instances", colorize);
      instances = vlink::launcher_list_instances(transport, ps_cmd.present<uint32_t>("--timeout-ms"), &tr_err);
    }

    if (!tr_err.empty()) {
      if (json_mode) {
        vlink::cli_write_json({{"ok", false}, {"error", tr_err}});
      } else {
        vlink::cli_print_error(tr_err, !plain_mode);
      }

      return 1;
    }

    if (json_mode) {
      nlohmann::ordered_json arr = nlohmann::ordered_json::array();

      for (const auto& inst : instances) {
        arr.push_back(nlohmann::ordered_json{{"name", inst.name},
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

      vlink::cli_write_json(arr);
      return 0;
    }

    if (instances.empty()) {
      if (colorize) {
        const std::string line = std::string(vlink::kCliAnsiDim) + "No vlink-launcher instances discovered." +
                                 std::string(vlink::kCliAnsiReset);
        vlink::cli_write_stdout(vlink::cli_clip_ansi(line, vlink::cli_panel_width(true)) + "\n");
      } else {
        vlink::cli_write_stdout("No vlink-launcher instances discovered.\n");
      }

      return 0;
    }

    const auto format_health = [](const vlink::Launcher::InstanceInfo& inst) {
      std::string health = std::to_string(inst.running_count) + "/" + std::to_string(inst.unit_count);

      if (inst.phase == "starting") {
        return "starting " + health;
      }

      health += " ok";

      if (inst.failed_count > 0U) {
        health += " (" + std::to_string(inst.failed_count) + " fail)";
      }

      return health;
    };

    size_t w_name = 16U;
    size_t w_health = 10U;

    for (const auto& inst : instances) {
      const size_t name_w = vlink::cli_display_width(vlink::cli_sanitize_text(inst.name));
      w_name = std::max(w_name, std::min<size_t>(28U, name_w + 2U));
      w_health = std::max(w_health, format_health(inst).size() + 2U);
    }

    std::string out;
    const size_t panel_cols = vlink::cli_panel_width(colorize);
    vlink::cli_print_box_header(out, "VLink Launcher Instances",
                                {"Active Instances: " + std::to_string(instances.size())}, panel_cols, colorize);
    const size_t fixed = 11U + w_health;
    const bool show_config = !colorize || panel_cols >= fixed + 24U;
    const bool show_details = !colorize || panel_cols >= fixed + w_name + 34U;

    if (colorize) {
      const size_t used = fixed + (show_config ? 12U : 0U) + (show_details ? 22U : 0U);
      w_name = std::clamp<size_t>(panel_cols > used ? panel_cols - used : 0U, 8U, w_name);
    }

    std::string hdr = vlink::cli_pad_right("NAME", w_name) + vlink::cli_pad_right("PID", 11U) +
                      vlink::cli_pad_right("HEALTH", w_health);

    if (show_details) {
      hdr += vlink::cli_pad_right("PROXY", 10U) + vlink::cli_pad_right("UPTIME", 12U);
    }

    const size_t w_config = colorize && show_config ? panel_cols - hdr.size() : SIZE_MAX;

    if (show_config) {
      hdr += "CONFIG";
    }

    if (colorize) {
      out += vlink::kCliAnsiHeaderBar;
      out += vlink::cli_pad_right(vlink::cli_clip_plain(hdr, panel_cols), panel_cols);
      out += vlink::kCliAnsiReset;
      out += '\n';
    } else {
      out += hdr;
      out += '\n';
    }

    for (const auto& inst : instances) {
      const auto health = format_health(inst);
      std::string row_line = vlink::cli_pad_right(vlink::cli_clip_plain(inst.name, w_name - 2U), w_name);
      row_line += vlink::cli_pad_right(std::to_string(inst.pid), 11U);

      if (colorize) {
        const auto color = inst.failed_count > 0U ? vlink::kCliAnsiRed : vlink::kCliAnsiGreen;
        row_line += inst.phase == "starting" ? vlink::kCliAnsiYellow : color;
      }

      row_line += vlink::cli_pad_right(health, w_health);

      if (colorize) {
        row_line += vlink::kCliAnsiReset;
      }

      if (show_details) {
        const auto up = inst.uptime_ms > 0U
                            ? vlink::Helpers::format_milliseconds(static_cast<int64_t>(inst.uptime_ms), false)
                            : "-";
        const auto* proxy = inst.proxy_use_iox ? "on+iox" : "on";
        row_line += vlink::cli_pad_right(inst.proxy_enabled ? proxy : "off", 10U);
        row_line += vlink::cli_pad_right(up, 12U);
      }

      if (show_config) {
        row_line += inst.config_path.empty() ? "-" : vlink::cli_clip_plain(inst.config_path, w_config);
      }

      out += colorize ? vlink::cli_clip_ansi(row_line, panel_cols) : row_line;
      out += '\n';
    }

    vlink::cli_write_stdout(out);

    return 0;
  }

  if (role_filter != RoleFilter::kServer &&
      (program.is_subcommand_used(status_cmd) || program.is_subcommand_used(top_cmd))) {
    const bool top = program.is_subcommand_used(top_cmd);
    const auto& cmd = top ? top_cmd : status_cmd;
    const auto target = cmd.get<std::string>("target");
    const bool watch = top || cmd.get<bool>("--watch");
    const auto interval_ms = cmd.get<uint32_t>("--interval-ms");
    const bool json_mode = !top && cmd.get<bool>("--json");
    const bool plain_mode = cmd.get<bool>("--plain");
    vlink::CliStatusOptions options;
    options.perf = cmd.get<bool>("--perf");
    options.routines = cmd.get<bool>("--schedulers");
    options.schedulers = options.perf || options.routines;
    options.processes = cmd.get<bool>("--processes");
    options.group = group_filter;
    options.failed = !top && cmd.get<bool>("--failed");
    options.summary = !top && cmd.get<bool>("--summary");
    options.warmup = !watch || interval_ms > 1000U;

    if (options.schedulers && options.processes) {
      return argument_error("--processes cannot be combined with --schedulers or --perf.");
    }

    if ((options.schedulers || options.processes) && (options.summary || options.failed || !group_filter.empty())) {
      return argument_error("Diagnostic views cannot be combined with --summary, --failed or --group.");
    }

    if (!unit_filter.empty() && (options.summary || options.failed)) {
      return argument_error("--unit cannot be combined with --summary or --failed.");
    }

    const auto transport = client_transport(cmd, json_mode || watch);

    if (watch) {
      return vlink::cli_run_interactive_status_tui(target, unit_filter, interval_ms, plain_mode, json_mode, transport,
                                                   options);
    }

    const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
    vlink::CliStatusSnapshot snapshot;
    std::string err;
    uint64_t query_us = 0U;
    bool queried = false;

    {
      vlink::CliProgressGuard progress("Querying '" + target + "'", colorize);
      vlink::LauncherClient client(target, transport);
      const uint32_t events =
          !json_mode && unit_filter.empty() ? vlink::kCliRecentEventCount : vlink::kLauncherMaxLifecycleEvents;
      queried = vlink::cli_query_status(client, snapshot, options.schedulers ? 0U : events, true,
                                        vlink::launcher_query_timeout_ms(target), query_us, err, options);
    }

    if (!queried || !vlink::cli_validate_unit_filter(snapshot.status.info, unit_filter, err)) {
      if (json_mode) {
        vlink::cli_write_json({{"ok", false}, {"error", err}});
      } else {
        vlink::cli_print_error(err, !plain_mode);
      }

      return 1;
    }

    if (json_mode) {
      vlink::cli_write_json(vlink::cli_instance_info_to_json(snapshot, unit_filter, query_us, true, options));
      return 0;
    }

    vlink::cli_write_stdout(vlink::cli_render_status_snapshot(snapshot, unit_filter, colorize, options));
    return 0;
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(stop_cmd)) {
    const auto target = stop_cmd.get<std::string>("target");
    const auto timeout_ms = stop_cmd.get<uint32_t>("--timeout-ms");
    const bool json_mode = stop_cmd.get<bool>("--json");
    const bool plain_mode = stop_cmd.get<bool>("--plain");
    const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
    const auto transport = client_transport(stop_cmd, json_mode);

    void (*on_shm)() = nullptr;
#if defined(VLINK_SUPPORT_SHM) && !defined(_WIN32)
    on_shm = []() { std::signal(SIGTERM, SIG_IGN); };
#endif

    vlink::ElapsedTimer elapsed;
    elapsed.start();
    std::string err;
    bool ok = false;

    {
      vlink::CliProgressGuard progress("Stopping '" + target + "'", colorize);
      ok = vlink::launcher_stop_instance(target, timeout_ms, &err, transport, on_shm);
    }

    const uint64_t elapsed_ms = elapsed.get();

    if (json_mode) {
      nlohmann::ordered_json out{{"ok", ok}, {"instance", target}, {"elapsed_ms", elapsed_ms}, {"error", err}};
      vlink::cli_write_json(out);
      return ok ? 0 : 1;
    }

    if (!ok) {
      vlink::cli_print_error(err, !plain_mode);
      return 1;
    }

    vlink::cli_print_action_ok("Stopped '" + target + "' (" + std::to_string(elapsed_ms) + "ms).", colorize);
    return 0;
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(start_unit_cmd)) {
    return run_control_command(start_unit_cmd, vlink::Launcher::ControlOp::kStartUnit, "unit", "Starting unit",
                               "Started unit");
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(stop_unit_cmd)) {
    return run_control_command(stop_unit_cmd, vlink::Launcher::ControlOp::kStopUnit, "unit", "Stopping unit",
                               "Stopped unit");
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(restart_unit_cmd)) {
    return run_control_command(restart_unit_cmd, vlink::Launcher::ControlOp::kRestartUnit, "unit", "Restarting unit",
                               "Restarted unit");
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(start_group_cmd)) {
    return run_control_command(start_group_cmd, vlink::Launcher::ControlOp::kStartGroup, "group", "Starting group",
                               "Started group");
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(stop_group_cmd)) {
    return run_control_command(stop_group_cmd, vlink::Launcher::ControlOp::kStopGroup, "group", "Stopping group",
                               "Stopped group");
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(restart_group_cmd)) {
    return run_control_command(restart_group_cmd, vlink::Launcher::ControlOp::kRestartGroup, "group",
                               "Restarting group", "Restarted group");
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(wait_ready_cmd)) {
    const auto target = wait_ready_cmd.get<std::string>("target");
    const auto timeout_ms = wait_ready_cmd.get<uint32_t>("--timeout-ms");
    const bool json_mode = wait_ready_cmd.get<bool>("--json");
    const bool plain_mode = wait_ready_cmd.get<bool>("--plain");
    const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
    const auto transport = client_transport(wait_ready_cmd, json_mode);

    vlink::ElapsedTimer elapsed;
    elapsed.start();
    const auto stable_ms = wait_ready_cmd.get<uint32_t>("--stable-ms");
    const auto subject = group_filter.empty() ? unit_filter : "@" + group_filter;
    const std::string label = "Waiting for '" + target + (subject.empty() ? "" : ":" + subject) + "' readiness";
    vlink::CliProgressGuard progress(label, colorize);
    const auto result =
        vlink::Launcher::wait_instance_ready(target, unit_filter, timeout_ms, transport, group_filter, stable_ms);
    progress.clear();

    if (json_mode) {
      nlohmann::ordered_json out{{"ready", result.ready},       {"instance", target},
                                 {"unit", unit_filter},         {"group", group_filter},
                                 {"stable_ms", stable_ms},      {"timed_out", result.timed_out},
                                 {"elapsed_ms", elapsed.get()}, {"detail", result.detail}};
      vlink::cli_write_json(out);
    } else if (result.ready) {
      vlink::cli_print_action_ok(result.detail, colorize);
    } else {
      vlink::cli_print_error(result.detail, !plain_mode);
    }

    if (result.ready) {
      return 0;
    }

    return result.timed_out ? 2 : 1;
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(events_cmd)) {
    const auto interval = events_cmd.get<uint32_t>("--interval-ms");

    if (events_cmd.is_used("--interval-ms") && !events_cmd.get<bool>("--follow")) {
      return argument_error("--interval-ms requires --follow.");
    }

    if (interval < 100U || interval > 60000U) {
      return argument_error("--interval-ms must be in [100, 60000].");
    }

    return handle_events_command(events_cmd, {unit_filter, group_filter});
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(list_cmd)) {
    const bool json_mode = list_cmd.get<bool>("--json");

    if (json_mode) {
      vlink::Logger::set_console_level(vlink::Logger::kOff);
    }

    std::string err;
    const auto lib_name = list_cmd.get<std::string>("lib");
    const auto names =
        vlink::Launcher::list_modules(lib_name, list_cmd.get<std::vector<std::string>>("--plugin-dir"), &err);

    if (!err.empty()) {
      if (json_mode) {
        vlink::cli_write_json({{"ok", false}, {"lib", lib_name}, {"error", err}});
      } else {
        vlink::cli_print_error(err);
      }

      return 1;
    }

    if (json_mode) {
      nlohmann::ordered_json out{{"lib", lib_name}, {"modules", names}};
      vlink::cli_write_json(out);
      return 0;
    }

    std::string out;

    for (const auto& name : names) {
      out += vlink::cli_sanitize_text(name);
      out += '\n';
    }

    vlink::cli_write_stdout(out);
    return 0;
  }

  std::ostringstream help_oss;
  help_oss << program;
  vlink::cli_write_stdout(help_oss.str());
  return 0;
}
