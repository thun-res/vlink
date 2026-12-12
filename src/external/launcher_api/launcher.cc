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

#include <vlink/base/elapsed_timer.h>
#include <vlink/base/exception.h>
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
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <iostream>
#include <sstream>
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
  cmd.add_argument("-d", "--domain-id")
      .scan<'i', int>()
      .default_value(0)
      .help("Launcher control domain ID (0..255), independent of [proxy].domain_id");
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

  if (cmd.is_used("--skip") && out.skip.empty()) {
    err = "--skip requires at least one unit name.";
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

static std::string format_transport_summary(const vlink::launcher::TransportOpts& tr) {
  const std::string eff_scheme = vlink::launcher::resolve_effective_scheme(tr.scheme);
  const char* security = "off";
#ifdef VLINK_ENABLE_SECURITY
  if (tr.security) {
    auto chan_encrypted = [&eff_scheme](std::string_view full_url) -> bool {
      if (full_url.empty()) {
        return eff_scheme != "intra";
      }

      return vlink::launcher::resolve_effective_scheme(vlink::launcher::extract_url_scheme(full_url)) != "intra";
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
         ", mode=" + (tr.native_mode ? "loopback" : "remote") + ")";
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

static void add_transport_summary(nlohmann::json& out, const vlink::Launcher::Config& cfg) {
  const auto& proxy = cfg.proxy;
  out["transport"] = {{"domain_id", cfg.transport.domain_id}, {"native_mode", cfg.transport.native_mode}};
  out["proxy"] = {{"enabled", proxy.enabled},
                  {"domain_id", proxy.domain_id},
                  {"native_mode", proxy.native_mode},
                  {"use_iox", proxy.enabled && proxy.use_iox}};

  if (proxy.enabled && proxy.bridge) {
    out["proxy"]["bridge"] = {{"domain_id", proxy.bridge->domain_id}};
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

static void print_server_startup_banner(const vlink::Launcher& launcher, const vlink::Launcher::Filter& filter,
                                        bool state_enabled, bool colorize) {
  if (!colorize) {
    return;
  }

  const auto& cfg = launcher.config();
  const std::string clean_name = vlink::cli_sanitize_text(cfg.name);
  const auto order = launcher.startup_order(filter);
  const auto hosts = vlink::launcher_resolve_inspect_hosts(cfg, filter, order);
  const auto tr = vlink::launcher::to_transport_opts(cfg.transport);
  const std::string line1 = "Instance:  " + clean_name + " (pid=" + std::to_string(vlink::Utils::get_pid()) +
                            ")   Active Units: " + std::to_string(order.size()) +
                            "   Contexts: " + std::to_string(hosts.size());

  std::string out;
  vlink::cli_print_box_header(out, "VLink Launcher Server (Ctrl+C to stop)",
                              {line1, format_transport_summary(tr), format_proxy_summary(cfg.proxy)},
                              vlink::cli_panel_width(true), true);
  out += state_enabled ? "Monitor:   " + format_monitor_command(cfg.name, tr) + "\n"
                       : "Monitor:   disabled (--no-state)\n";
  vlink::cli_write_stdout(out);
}

static int run_control_command(const argparse::ArgumentParser& cmd, vlink::Launcher::ControlOp op, const char* item_arg,
                               std::string_view verb_ing, std::string_view verb_past) {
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

  vlink::ElapsedTimer elapsed;
  elapsed.start();
  vlink::Launcher::ControlResult res;
  bool ok = false;

  {
    vlink::CliProgressGuard progress(std::string(verb_ing) + " '" + item + "' on '" + target + "'", colorize);
    ok = vlink::Launcher::control_instance(target, op, item, res, timeout_ms, nullptr, transport);
  }

  const uint64_t elapsed_ms = elapsed.get();

  if (json_mode) {
    nlohmann::json out{{"ok", ok},
                       {"op", vlink::launcher_to_string(op)},
                       {"instance", target},
                       {"target", item},
                       {"request_id", res.request_id},
                       {"code", res.code},
                       {"message", res.message},
                       {"affected_units", res.affected_units},
                       {"hint", res.hint},
                       {"elapsed_ms", elapsed_ms}};
    vlink::cli_write_stdout(out.dump(2) + "\n");
    return ok ? 0 : 1;
  }

  if (!ok) {
    vlink::cli_print_action_err(res, colorize);
    return 1;
  }

  std::string ok_msg = res.message.empty() ? (std::string(verb_past) + " '" + item + "'.") : res.message;
  ok_msg += " (" + std::to_string(elapsed_ms) + "ms)";
  vlink::cli_print_action_ok(ok_msg, colorize);
  return 0;
}

static int handle_inspect_command(const argparse::ArgumentParser& inspect_cmd) {
  const bool json_mode = inspect_cmd.get<bool>("--json");
  const bool plain_mode = inspect_cmd.get<bool>("--plain");
  vlink::Launcher launcher;
  vlink::Launcher::Filter filter;
  std::string err;

  if (!load_and_validate_manifest(inspect_cmd, launcher, filter, err)) {
    if (json_mode) {
      vlink::cli_write_stdout(nlohmann::json{{"ok", false}, {"error", err}}.dump(2) + "\n");
    } else {
      vlink::cli_print_error(err, !plain_mode);
    }

    return 1;
  }

  const auto& cfg = launcher.config();
  const auto order = launcher.startup_order(filter);
  const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
  const auto hosts = vlink::launcher_resolve_inspect_hosts(cfg, filter, order);

  if (json_mode) {
    const std::unordered_set<std::string_view> active_set(order.begin(), order.end());
    nlohmann::json units = nlohmann::json::array();

    for (const auto& m : cfg.modules) {
      if (active_set.find(m.name) != active_set.end()) {
        const vlink::Launcher::UnitMode eff_mode = filter.mode.value_or(m.mode);
        units.push_back(nlohmann::json{{"name", m.name},
                                       {"kind", "module"},
                                       {"mode", vlink::launcher_to_string(eff_mode)},
                                       {"group", m.group},
                                       {"scheduler_group", m.scheduler_group},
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
                                          {"member_details", h.member_details},
                                          {"note", h.note}});
    }

    nlohmann::json out{{"name", cfg.name}, {"scheduler", cfg.scheduler},     {"scheduler_groups", cfg.scheduler_groups},
                       {"order", order},   {"hosts", std::move(hosts_json)}, {"units", std::move(units)}};
    add_transport_summary(out, cfg);
    vlink::cli_write_stdout(out.dump(2) + "\n");
    return 0;
  }

  std::string out;
  const size_t panel_cols = vlink::cli_panel_width(colorize);
  vlink::cli_print_box_header(
      out, "VLink Launcher Inspect (Resolved Host Layout)",
      {"Manifest:  " + vlink::cli_sanitize_text(cfg.name) + "   Active Units: " + std::to_string(order.size()) +
           "   Execution Contexts: " + std::to_string(hosts.size()),
       "Scheduler: " + vlink::launcher_format_scheduler_summary(cfg.scheduler) +
           "  (wheel=" + std::to_string(cfg.scheduler.wheel_slots) + "x" + std::to_string(cfg.scheduler.wheel_tick_ms) +
           "ms, stop_timeout=" + std::to_string(cfg.stop_timeout_ms) + "ms)",
       format_transport_summary(vlink::launcher::to_transport_opts(cfg.transport)), format_proxy_summary(cfg.proxy)},
      panel_cols, colorize);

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

  out += colorize ? (std::string(vlink::kCliAnsiBold) + "Startup Order:" + std::string(vlink::kCliAnsiReset) + "\n")
                  : "Startup Order:\n";

  for (size_t i = 0; i < order.size(); ++i) {
    out += "  " + std::to_string(i + 1U) + ". " + vlink::cli_sanitize_text(order[i]) + "\n";
  }

  vlink::cli_write_stdout(out);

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
      vlink::cli_print_error("'" + std::string(token) + "' is a CLI command; omit --server or use --cli.");
      return 1;
    }

    if (role_filter == RoleFilter::kCli && is_server_subcommand(token)) {
      vlink::cli_print_error("'" + std::string(token) + "' is a server command; omit --cli or use --server.");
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

  argparse::ArgumentParser run_cmd("run", VLINK_VERSION, argparse::default_arguments::help);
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

  argparse::ArgumentParser exec_cmd("exec", VLINK_VERSION, argparse::default_arguments::help);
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
  exec_cmd.add_argument("--cpus").help("Comma-separated CPU IDs, e.g. 2,3,4");
  exec_cmd.add_argument("--pin-workers").flag().help("Pin one multi-mode worker per CPU in --cpus order");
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
  exec_cmd.add_argument("--plain").flag().help("Disable ANSI colors and startup banner");
  add_transport_args(exec_cmd);

  argparse::ArgumentParser host_cmd("host", VLINK_VERSION, argparse::default_arguments::help);
  host_cmd.add_description("[server] Internal managed process-host loader mode");

  argparse::ArgumentParser validate_cmd("validate", VLINK_VERSION, argparse::default_arguments::help);
  validate_cmd.add_description("[cli] Validate a TOML launch manifest and optionally check host deployment");
  validate_cmd.add_argument("config").help("Path to TOML launch manifest");
  add_filter_args(validate_cmd);
  validate_cmd.add_argument("--deployment")
      .flag()
      .help("Verify host binary, plugin libs/classes, commands, and cwds on this machine");
  validate_cmd.add_argument("--json").flag().help("Output validation result as JSON");
  validate_cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");

  argparse::ArgumentParser inspect_cmd("inspect", VLINK_VERSION, argparse::default_arguments::help);
  inspect_cmd.add_description("[cli] Inspect control and proxy settings, process hosts, groups, policies, and limits");
  inspect_cmd.add_argument("config").help("Path to TOML launch manifest");
  add_filter_args(inspect_cmd);
  inspect_cmd.add_argument("--json").flag().help("Output inspection details as JSON");
  inspect_cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");

  argparse::ArgumentParser graph_cmd("graph", VLINK_VERSION, argparse::default_arguments::help);
  graph_cmd.add_description("[cli] Export unit startup dependency DAG in Graphviz DOT format");
  graph_cmd.add_argument("config").help("Path to TOML launch manifest");
  add_filter_args(graph_cmd);

  argparse::ArgumentParser ps_cmd("ps", VLINK_VERSION, argparse::default_arguments::help);
  ps_cmd.add_description("[cli] Discover running vlink-launcher server instances over VLink");
  ps_cmd.add_argument("--timeout-ms")
      .scan<'u', uint32_t>()
      .default_value(550U)
      .help("Instance discovery window in ms (maximum 10000)");
  add_transport_args(ps_cmd);
  ps_cmd.add_argument("--json").flag().help("Output instance list as JSON");
  ps_cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");

  argparse::ArgumentParser status_cmd("status", VLINK_VERSION, argparse::default_arguments::help);
  status_cmd.add_description("[cli] Show unit status, failure reasons, and optional interactive TUI (--watch)");
  status_cmd.add_argument("target").help("Launcher instance name or PID");
  status_cmd.add_argument("--unit").default_value(std::string{}).help("Show detailed view for a single unit");
  status_cmd.add_argument("--schedulers").flag().help("Show in-process scheduler queues, policies and frame timings");
  status_cmd.add_argument("--watch").flag().help("Live auto-refresh view; interactive keyboard TUI on TTY");
  status_cmd.add_argument("--interval-ms")
      .scan<'u', uint32_t>()
      .default_value(500U)
      .help("Refresh interval for --watch (ms)");
  add_transport_args(status_cmd);
  status_cmd.add_argument("--json").flag().help("Output status snapshot (or NDJSON stream with --watch)");
  status_cmd.add_argument("--plain").flag().help("Disable ANSI colors and interactive TUI");

  argparse::ArgumentParser top_cmd("top", VLINK_VERSION, argparse::default_arguments::help);
  top_cmd.add_description("[cli] Launch interactive keyboard TUI dashboard for a running instance");
  top_cmd.add_argument("target").help("Launcher instance name or PID");
  top_cmd.add_argument("--unit").default_value(std::string{}).help("Initial unit filter");
  top_cmd.add_argument("--schedulers").flag().help("Open the in-process scheduler view");
  top_cmd.add_argument("--interval-ms").scan<'u', uint32_t>().default_value(500U).help("Refresh interval (ms)");
  add_transport_args(top_cmd);
  top_cmd.add_argument("--plain").flag().help("Disable interactive TUI and emit plain snapshots");

  argparse::ArgumentParser stop_cmd("stop", VLINK_VERSION, argparse::default_arguments::help);
  stop_cmd.add_description("[cli] Gracefully stop a running vlink-launcher server instance");
  stop_cmd.add_argument("target").help("Launcher instance name or PID");
  stop_cmd.add_argument("--timeout-ms")
      .scan<'u', uint32_t>()
      .default_value(5000U)
      .help("Maximum wait time for process exit (ms)");
  add_transport_args(stop_cmd);
  stop_cmd.add_argument("--json").flag().help("Output stop result as JSON");
  stop_cmd.add_argument("--plain").flag().help("Disable ANSI colors");

  argparse::ArgumentParser start_unit_cmd("start-unit", VLINK_VERSION, argparse::default_arguments::help);
  start_unit_cmd.add_description("[cli] Start a stopped unit in a running launcher instance");
  add_control_args(start_unit_cmd, "unit", "Target unit name");

  argparse::ArgumentParser stop_unit_cmd("stop-unit", VLINK_VERSION, argparse::default_arguments::help);
  stop_unit_cmd.add_description("[cli] Stop a unit (suppresses auto-restart until start-unit)");
  add_control_args(stop_unit_cmd, "unit", "Target unit name");

  argparse::ArgumentParser restart_unit_cmd("restart-unit", VLINK_VERSION, argparse::default_arguments::help);
  restart_unit_cmd.add_description("[cli] Restart a single unit in place");
  add_control_args(restart_unit_cmd, "unit", "Target unit name");

  argparse::ArgumentParser start_group_cmd("start-group", VLINK_VERSION, argparse::default_arguments::help);
  start_group_cmd.add_description("[cli] Start all units in a functional group");
  add_control_args(start_group_cmd, "group", "Target group name");

  argparse::ArgumentParser stop_group_cmd("stop-group", VLINK_VERSION, argparse::default_arguments::help);
  stop_group_cmd.add_description("[cli] Stop all units in a functional group");
  add_control_args(stop_group_cmd, "group", "Target group name");

  argparse::ArgumentParser restart_group_cmd("restart-group", VLINK_VERSION, argparse::default_arguments::help);
  restart_group_cmd.add_description("[cli] Restart all units in a functional group");
  add_control_args(restart_group_cmd, "group", "Target group name");

  argparse::ArgumentParser wait_ready_cmd("wait-ready", VLINK_VERSION, argparse::default_arguments::help);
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

  argparse::ArgumentParser events_cmd("events", VLINK_VERSION, argparse::default_arguments::help);
  events_cmd.add_description("[cli] Show recent bounded lifecycle events of a running instance");
  events_cmd.add_argument("target").help("Launcher instance name or PID");
  events_cmd.add_argument("--unit").default_value(std::string{}).help("Filter events by recorded unit name");
  events_cmd.add_argument("--last").scan<'u', uint32_t>().default_value(20U).help(
      "Number of most recent events to show (0 = all)");
  add_transport_args(events_cmd);
  events_cmd.add_argument("--json").flag().help("Output events as JSON");
  events_cmd.add_argument("--plain").flag().help("Disable ANSI colors and box drawing");

  argparse::ArgumentParser list_cmd("list", VLINK_VERSION, argparse::default_arguments::help);
  list_cmd.add_description("[cli] List exported module class names from a shared library plugin");
  list_cmd.add_argument("lib").help("Shared library name or path");
  list_cmd.add_argument("--plugin-dir").append().default_value(std::vector<std::string>{}).help("Plugin search dir");
  list_cmd.add_argument("--json").flag().help("Output module list as JSON");

  std::vector<argparse::ArgumentParser*> registered_subparsers;
  registered_subparsers.reserve(19U);

  if (role_filter != RoleFilter::kCli) {
    registered_subparsers.insert(registered_subparsers.end(), {&run_cmd, &exec_cmd, &host_cmd});
  }

  if (role_filter != RoleFilter::kServer) {
    registered_subparsers.insert(registered_subparsers.end(),
                                 {&validate_cmd, &inspect_cmd, &graph_cmd, &ps_cmd, &status_cmd, &top_cmd, &stop_cmd,
                                  &start_unit_cmd, &stop_unit_cmd, &restart_unit_cmd, &start_group_cmd, &stop_group_cmd,
                                  &restart_group_cmd, &wait_ready_cmd, &events_cmd, &list_cmd});
  }

  for (auto* sp : registered_subparsers) {
    program.add_subparser(*sp);
  }

  try {
    program.parse_args(effective_args);
  } catch (const std::exception& ex) {
    vlink::cli_print_error(ex.what());

    for (const auto* sp : registered_subparsers) {
      if (program.is_subcommand_used(*sp)) {
        std::cerr << *sp;
        return 1;
      }
    }

    std::cerr << program;
    return 1;
  }

  if (role_filter != RoleFilter::kCli && program.is_subcommand_used(run_cmd)) {
    const bool plain_mode = run_cmd.get<bool>("--plain");
    const bool json_mode = run_cmd.get<bool>("--json");
    const bool dry_run = run_cmd.get<bool>("--dry-run");
    const bool no_proxy = run_cmd.get<bool>("--no-proxy");
    const bool use_iox = run_cmd.get<bool>("--use-iox");

    if (json_mode && !dry_run) {
      vlink::cli_print_error("--json is only supported with --dry-run.", false);
      return 1;
    }

    auto emit_run_err = [plain_mode, json_mode](const std::string& message) {
      if (json_mode) {
        vlink::cli_write_stdout(nlohmann::json{{"ok", false}, {"dry_run", true}, {"error", message}}.dump(2) + "\n");
      } else {
        vlink::cli_print_error(message, !plain_mode);
      }
    };

    if (no_proxy && use_iox) {
      emit_run_err("--no-proxy and --use-iox cannot be used together.");
      return 1;
    }

    vlink::Launcher launcher;
    vlink::Launcher::Filter filter;
    std::string err;
    std::vector<std::pair<std::string, std::string>> parsed_env;
    const auto env_pairs = run_cmd.get<std::vector<std::string>>("--env");

    if (!env_pairs.empty() && !parse_cli_env_overrides(env_pairs, parsed_env, err)) {
      emit_run_err(err);
      return 1;
    }

    if (!extract_filter(run_cmd, filter, err)) {
      emit_run_err(err);
      return 1;
    }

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
      emit_run_err(err);
      return 1;
    }

    if (dry_run) {
      const auto& cfg = launcher.config();
      const auto order = launcher.startup_order(filter);
      const bool colorize = vlink::cli_use_color(json_mode, plain_mode);

      if (json_mode) {
        nlohmann::json out{{"dry_run", true}, {"name", cfg.name}, {"order", order}};
        add_transport_summary(out, cfg);
        vlink::cli_write_stdout(out.dump(2) + "\n");
      } else {
        const auto hosts = vlink::launcher_resolve_inspect_hosts(cfg, filter, order);
        const std::string clean_name = vlink::cli_sanitize_text(cfg.name);
        std::string out;
        vlink::cli_print_box_header(out, "VLink Launcher Dry-Run Plan",
                                    {"Manifest:  " + clean_name + "   Active Units: " + std::to_string(order.size()) +
                                         "   Execution Contexts: " + std::to_string(hosts.size()),
                                     format_transport_summary(vlink::launcher::to_transport_opts(cfg.transport)),
                                     format_proxy_summary(cfg.proxy)},
                                    vlink::cli_panel_width(colorize), colorize);

        for (size_t i = 0; i < order.size(); ++i) {
          out += "  " + std::to_string(i + 1U) + ". " + vlink::cli_sanitize_text(order[i]) + "\n";
        }

        vlink::cli_write_stdout(out);
      }

      return 0;
    }

    const bool state_enabled = !run_cmd.get<bool>("--no-state");
    const bool colorize = vlink::cli_use_color(false, plain_mode);
    print_server_startup_banner(launcher, filter, state_enabled, colorize);
    vlink::Logger::init(launcher.config().name);
    const int rc = launcher.serve(filter, state_enabled, &err);

    if (rc != 0 && !err.empty()) {
      vlink::cli_print_error(err, !plain_mode);
    }

    return rc;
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
      mod.name = mod.class_name.empty() ? mod.lib : mod.class_name;
    }

    cfg.name = mod.name;
    cfg.scheduler.name = mod.name;

    try {
      const auto params_json = nlohmann::json::parse(mod.params_json);

      if (!params_json.is_object()) {
        vlink::cli_print_error("--params must be a JSON object.", !plain_mode);
        return 1;
      }

      const auto remap_json = nlohmann::json::parse(exec_cmd.get<std::string>("--remaps"));

      if (!remap_json.is_object()) {
        vlink::cli_print_error("--remaps must be a JSON object.", !plain_mode);
        return 1;
      }

      for (auto it = remap_json.begin(); it != remap_json.end(); ++it) {
        if (!it.value().is_string()) {
          vlink::cli_print_error("--remaps values must be strings.", !plain_mode);
          return 1;
        }

        mod.remaps.emplace(it.key(), it.value().get<std::string>());
      }
    } catch (const std::exception& ex) {
      vlink::cli_print_error(std::string("Invalid JSON argument: ") + ex.what(), !plain_mode);
      return 1;
    }

    cfg.modules.push_back(std::move(mod));

    vlink::Launcher launcher;
    std::string err;

    if (!launcher.set_config(std::move(cfg), &err)) {
      vlink::cli_print_error(err, !plain_mode);
      return 1;
    }

    const bool state_enabled = !exec_cmd.get<bool>("--no-state");
    print_server_startup_banner(launcher, {}, state_enabled, vlink::cli_use_color(false, plain_mode));
    vlink::Logger::init(launcher.config().name);
    const int rc = launcher.serve({}, state_enabled, &err);

    if (rc != 0 && !err.empty()) {
      vlink::cli_print_error(err, !plain_mode);
    }

    return rc;
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(validate_cmd)) {
    const bool json_mode = validate_cmd.get<bool>("--json");
    const bool plain_mode = validate_cmd.get<bool>("--plain");
    const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
    vlink::Launcher launcher;
    vlink::Launcher::Filter filter;
    std::string err;

    if (!load_and_validate_manifest(validate_cmd, launcher, filter, err)) {
      if (json_mode) {
        vlink::cli_write_stdout(nlohmann::json{{"valid", false}, {"error", err}}.dump(2) + "\n");
      } else {
        vlink::cli_print_error(err, !plain_mode);
      }

      return 1;
    }

    const auto order = launcher.startup_order(filter);
    const bool check_deploy = validate_cmd.get<bool>("--deployment");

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
        vlink::cli_write_stdout(out.dump(2) + "\n");
        return deploy_ok ? 0 : 1;
      }

      size_t passed_n = 0U;
      size_t failed_n = 0U;
      size_t w_unit = 14U;

      for (const auto& it : items) {
        if (it.ok) {
          ++passed_n;
        } else {
          ++failed_n;
        }

        const size_t unit_w = vlink::cli_display_width(vlink::cli_sanitize_text(it.unit));
        w_unit = std::max(w_unit, std::min<size_t>(28U, unit_w + 2U));
      }

      std::string out;
      const size_t panel_cols = vlink::cli_panel_width(colorize);
      vlink::cli_print_box_header(
          out, "VLink Launcher Deployment Check",
          {"Manifest: " + vlink::cli_sanitize_text(launcher.config().name) +
           "   Active Units: " + std::to_string(order.size()) + "   Checks: " + std::to_string(items.size()) + " (" +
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
          badge = colorize ? (std::string(vlink::kCliAnsiGreen) + "● OK" + std::string(vlink::kCliAnsiReset)) : "OK";
        } else {
          badge = colorize ? (std::string(vlink::kCliAnsiRed) + "✖ FAIL" + std::string(vlink::kCliAnsiReset)) : "FAIL";
        }

        std::string info_cell = it.resolved_path.empty() ? it.target : it.resolved_path;

        if (!it.detail.empty()) {
          info_cell += " (" + it.detail + ")";
        }

        std::string row_line = vlink::cli_pad_right(vlink::cli_clip_plain(it.unit, w_unit - 2U), w_unit);
        row_line += vlink::cli_pad_right(vlink::cli_sanitize_text(it.kind), 10U);
        row_line += vlink::cli_pad_right(badge, 10U);
        row_line += vlink::cli_sanitize_text(info_cell);
        out += colorize ? vlink::cli_clip_ansi(row_line, panel_cols) : row_line;
        out += '\n';
      }

      vlink::cli_write_stdout(out);

      if (!deploy_ok) {
        vlink::cli_print_error(deploy_err, !plain_mode);
        return 1;
      }

      vlink::cli_print_action_ok("All deployment checks passed for '" + launcher.config().name + "'.", colorize);
      return 0;
    }

    if (json_mode) {
      nlohmann::json out{{"valid", true}, {"name", launcher.config().name}, {"order", order}};
      vlink::cli_write_stdout(out.dump(2) + "\n");
    } else {
      const auto hosts = vlink::launcher_resolve_inspect_hosts(launcher.config(), filter, order);
      vlink::cli_print_action_ok("Manifest '" + launcher.config().name + "' valid (" + std::to_string(order.size()) +
                                     " active units, " + std::to_string(hosts.size()) + " execution contexts).",
                                 colorize);
      std::string list_out;

      for (size_t i = 0; i < order.size(); ++i) {
        list_out += "  " + std::to_string(i + 1U) + ". " + vlink::cli_sanitize_text(order[i]) + "\n";
      }

      vlink::cli_write_stdout(list_out);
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
      vlink::cli_print_error(err);
      return 1;
    }

    vlink::cli_write_stdout(launcher.export_dot(filter));
    return 0;
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(ps_cmd)) {
    const bool json_mode = ps_cmd.get<bool>("--json");
    const bool plain_mode = ps_cmd.get<bool>("--plain");
    const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
    const auto transport = extract_transport_args(ps_cmd);
    std::string tr_err;
    std::vector<vlink::Launcher::InstanceInfo> instances;

    if (json_mode) {
      vlink::Logger::set_console_level(vlink::Logger::kOff);
    }

    if (vlink::launcher::validate_transport_opts(vlink::launcher::to_raw_transport_opts(transport), "", &tr_err)) {
      try {
        vlink::CliProgressGuard progress("Discovering running launcher instances", colorize);
        instances = vlink::Launcher::list_instances(transport, ps_cmd.get<uint32_t>("--timeout-ms"));
      } catch (const vlink::Exception::RuntimeError& ex) {
        tr_err = ex.what();
      }
    }

    if (!tr_err.empty()) {
      if (json_mode) {
        vlink::cli_write_stdout(nlohmann::json{{"ok", false}, {"error", tr_err}}.dump(2) + "\n");
      } else {
        vlink::cli_print_error(tr_err, !plain_mode);
      }

      return 1;
    }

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

      vlink::cli_write_stdout(arr.dump(2) + "\n");
      return 0;
    }

    if (instances.empty()) {
      if (colorize) {
        const std::string line = std::string(vlink::kCliAnsiDim) + "○ No vlink-launcher instances discovered." +
                                 std::string(vlink::kCliAnsiReset);
        vlink::cli_write_stdout(vlink::cli_clip_ansi(line, vlink::cli_panel_width(true)) + "\n");
      } else {
        vlink::cli_write_stdout("No vlink-launcher instances discovered.\n");
      }

      return 0;
    }

    size_t w_name = 16U;
    size_t w_health = 18U;

    for (const auto& inst : instances) {
      const size_t name_w = vlink::cli_display_width(vlink::cli_sanitize_text(inst.name));
      w_name = std::max(w_name, std::min<size_t>(28U, name_w + 2U));
      std::string plain_health =
          (inst.phase == "starting")
              ? ("starting " + std::to_string(inst.running_count) + "/" + std::to_string(inst.unit_count))
              : (std::to_string(inst.running_count) + "/" + std::to_string(inst.unit_count) + " ok");

      if (inst.phase != "starting" && inst.failed_count > 0U) {
        plain_health += " (" + std::to_string(inst.failed_count) + " fail)";
      }

      w_health = std::max(w_health, plain_health.size() + 4U);
    }

    std::string out;
    const size_t panel_cols = vlink::cli_panel_width(colorize);
    vlink::cli_print_box_header(out, "VLink Launcher Instances",
                                {"Active Instances: " + std::to_string(instances.size())}, panel_cols, colorize);
    const std::string hdr = vlink::cli_pad_right("NAME", w_name) + vlink::cli_pad_right("PID", 9U) +
                            vlink::cli_pad_right("HEALTH", w_health) + vlink::cli_pad_right("PROXY", 10U) +
                            vlink::cli_pad_right("UPTIME", 12U) + "CONFIG";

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
      const uint32_t total_n = inst.unit_count;
      const uint32_t run_n = inst.running_count;
      const uint32_t fail_n = inst.failed_count;
      std::string health;

      if (inst.phase == "starting") {
        const std::string raw = "starting " + std::to_string(run_n) + "/" + std::to_string(total_n);
        health = colorize ? (std::string(vlink::kCliAnsiYellow) + "◐ " + raw + std::string(vlink::kCliAnsiReset)) : raw;
      } else if (fail_n > 0U) {
        const std::string raw =
            std::to_string(run_n) + "/" + std::to_string(total_n) + " ok (" + std::to_string(fail_n) + " fail)";
        health = colorize ? (std::string(vlink::kCliAnsiRed) + "✖ " + raw + std::string(vlink::kCliAnsiReset)) : raw;
      } else {
        const std::string raw = std::to_string(run_n) + "/" + std::to_string(total_n) + " ok";
        health = colorize ? (std::string(vlink::kCliAnsiGreen) + "● " + raw + std::string(vlink::kCliAnsiReset)) : raw;
      }

      std::string proxy_col = "off";

      if (inst.proxy_enabled) {
        proxy_col = inst.proxy_use_iox ? "on+iox" : "on";
      }

      const std::string up = (inst.uptime_ms > 0U)
                                 ? vlink::Helpers::format_milliseconds(static_cast<int64_t>(inst.uptime_ms), false)
                                 : "-";
      std::string row_line = vlink::cli_pad_right(vlink::cli_clip_plain(inst.name, w_name - 2U), w_name);
      row_line += vlink::cli_pad_right(std::to_string(inst.pid), 9U);
      row_line += vlink::cli_pad_right(health, w_health);
      row_line += vlink::cli_pad_right(proxy_col, 10U);
      row_line += vlink::cli_pad_right(up, 12U);
      row_line += inst.config_path.empty() ? "-" : vlink::cli_sanitize_text(inst.config_path);
      out += colorize ? vlink::cli_clip_ansi(row_line, panel_cols) : row_line;
      out += '\n';
    }

    vlink::cli_write_stdout(out);

    return 0;
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(status_cmd)) {
    const auto target = status_cmd.get<std::string>("target");
    const auto unit_filter = status_cmd.get<std::string>("--unit");
    const bool schedulers = status_cmd.get<bool>("--schedulers");
    const bool watch = status_cmd.get<bool>("--watch");
    const auto interval_ms = status_cmd.get<uint32_t>("--interval-ms");
    const bool json_mode = status_cmd.get<bool>("--json");
    const bool plain_mode = status_cmd.get<bool>("--plain");
    const auto transport = extract_transport_args(status_cmd);

    if (json_mode) {
      vlink::Logger::set_console_level(vlink::Logger::kOff);
    }

    if (watch) {
      return vlink::cli_run_interactive_status_tui(target, unit_filter, interval_ms, plain_mode, json_mode, transport,
                                                   schedulers);
    }

    const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
    vlink::Launcher::InstanceInfo info;
    std::string err;
    bool queried = false;

    {
      vlink::CliProgressGuard progress("Querying '" + target + "'", colorize);
      vlink::LauncherClient client(target, transport);
      const uint32_t events =
          !json_mode && unit_filter.empty() ? vlink::kCliRecentEventCount : vlink::kLauncherMaxLifecycleEvents;
      queried = client.query(info, schedulers ? 0U : events, true, vlink::launcher_query_timeout_ms(target), &err);
    }

    if (!queried || !vlink::cli_validate_unit_filter(info, unit_filter, err)) {
      if (json_mode) {
        vlink::cli_write_stdout(nlohmann::json{{"ok", false}, {"error", err}}.dump(2) + "\n");
      } else {
        vlink::cli_print_error(err, !plain_mode);
      }

      return 1;
    }

    if (json_mode) {
      vlink::cli_write_stdout(vlink::cli_instance_info_to_json(info, unit_filter, true, schedulers).dump(2) + "\n");
      return 0;
    }

    vlink::cli_write_stdout(vlink::cli_render_status_snapshot(info, unit_filter, colorize, schedulers));
    return 0;
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(top_cmd)) {
    const auto transport = extract_transport_args(top_cmd);
    return vlink::cli_run_interactive_status_tui(top_cmd.get<std::string>("target"), top_cmd.get<std::string>("--unit"),
                                                 top_cmd.get<uint32_t>("--interval-ms"), top_cmd.get<bool>("--plain"),
                                                 false, transport, top_cmd.get<bool>("--schedulers"));
  }

  if (role_filter != RoleFilter::kServer && program.is_subcommand_used(stop_cmd)) {
    const auto target = stop_cmd.get<std::string>("target");
    const auto timeout_ms = stop_cmd.get<uint32_t>("--timeout-ms");
    const bool json_mode = stop_cmd.get<bool>("--json");
    const bool plain_mode = stop_cmd.get<bool>("--plain");
    const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
    const auto transport = extract_transport_args(stop_cmd);

    if (json_mode) {
      vlink::Logger::set_console_level(vlink::Logger::kOff);
    }

    vlink::ElapsedTimer elapsed;
    elapsed.start();
    std::string err;
    bool ok = false;

    {
      vlink::CliProgressGuard progress("Stopping '" + target + "'", colorize);
      ok = vlink::Launcher::stop_instance(target, timeout_ms, &err, transport);
    }

    const uint64_t elapsed_ms = elapsed.get();

    if (json_mode) {
      nlohmann::json out{{"ok", ok}, {"instance", target}, {"elapsed_ms", elapsed_ms}, {"error", err}};
      vlink::cli_write_stdout(out.dump(2) + "\n");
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
    const auto unit_filter = wait_ready_cmd.get<std::string>("--unit");
    const auto timeout_ms = wait_ready_cmd.get<uint32_t>("--timeout-ms");
    const bool json_mode = wait_ready_cmd.get<bool>("--json");
    const bool plain_mode = wait_ready_cmd.get<bool>("--plain");
    const bool colorize = vlink::cli_use_color(json_mode, plain_mode);
    const auto transport = extract_transport_args(wait_ready_cmd);

    if (json_mode) {
      vlink::Logger::set_console_level(vlink::Logger::kOff);
    }

    vlink::ElapsedTimer elapsed;
    elapsed.start();
    std::string detail;
    std::string err;
    bool ok = false;

    {
      const std::string label = unit_filter.empty() ? ("Waiting for '" + target + "' readiness")
                                                    : ("Waiting for '" + target + ":" + unit_filter + "' readiness");
      vlink::CliProgressGuard progress(label, colorize);
      ok = vlink::Launcher::wait_instance_ready(target, unit_filter, timeout_ms, &detail, &err, transport);
    }

    const uint64_t elapsed_ms = elapsed.get();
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
                         {"elapsed_ms", elapsed_ms},
                         {"detail", ok ? detail : err}};
      vlink::cli_write_stdout(out.dump(2) + "\n");
      return exit_rc;
    }

    if (!ok) {
      vlink::cli_print_error(err, !plain_mode);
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
    bool queried = false;

    {
      vlink::CliProgressGuard progress("Fetching events from '" + target + "'", colorize);
      vlink::LauncherClient client(target, transport);
      const uint32_t max_events = json_mode && unit_filter.empty() && last_n > 0U
                                      ? std::min(last_n, vlink::kLauncherMaxLifecycleEvents)
                                      : vlink::kLauncherMaxLifecycleEvents;
      queried = client.query(info, max_events, false, vlink::launcher_query_timeout_ms(target), &err);
    }

    if (!queried) {
      if (json_mode) {
        vlink::cli_write_stdout(nlohmann::json{{"ok", false}, {"error", err}}.dump(2) + "\n");
      } else {
        vlink::cli_print_error(err, !plain_mode);
      }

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
      vlink::cli_write_stdout(out.dump(2) + "\n");
      return 0;
    }

    const std::string rendered =
        vlink::cli_render_events_table(info, unit_filter, static_cast<size_t>(last_n), colorize);

    vlink::cli_write_stdout(rendered);

    return 0;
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
        vlink::cli_write_stdout(nlohmann::json{{"ok", false}, {"lib", lib_name}, {"error", err}}.dump(2) + "\n");
      } else {
        vlink::cli_print_error(err);
      }

      return 1;
    }

    if (json_mode) {
      nlohmann::json out{{"lib", lib_name}, {"modules", names}};
      vlink::cli_write_stdout(out.dump(2) + "\n");
      return 0;
    }

    std::string out;

    for (const auto& name : names) {
      out += name;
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
