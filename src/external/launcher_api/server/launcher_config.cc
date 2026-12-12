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

#include <vlink/external/launcher/launcher.h>
//
#include <vlink/base/helpers.h>
//
#include <nlohmann/json.hpp>
#include <toml++/toml.hpp>
//
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <queue>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

#include "./launcher_internal.h"

namespace vlink {

static void inherit_group_policy_defaults(Launcher::ProcessPolicy& dst, const Launcher::ProcessPolicy& grp) {
  static const Launcher::ProcessPolicy kDefaultPolicy{};

  if (dst.restart == Launcher::RestartPolicy::kNo && grp.restart != Launcher::RestartPolicy::kNo) {
    dst.restart = grp.restart;
  }

  if (dst.max_restarts == kDefaultPolicy.max_restarts && grp.max_restarts != kDefaultPolicy.max_restarts) {
    dst.max_restarts = grp.max_restarts;
  }

  if (dst.restart_delay_ms == kDefaultPolicy.restart_delay_ms &&
      grp.restart_delay_ms != kDefaultPolicy.restart_delay_ms) {
    dst.restart_delay_ms = grp.restart_delay_ms;
  }

  if (dst.stop_timeout_ms == 0U && grp.stop_timeout_ms > 0U) {
    dst.stop_timeout_ms = grp.stop_timeout_ms;
  }

  if (dst.start_timeout_ms == 0U && grp.start_timeout_ms > 0U) {
    dst.start_timeout_ms = grp.start_timeout_ms;
  }

  if (dst.watchdog_ms == 0U && grp.watchdog_ms > 0U) {
    dst.watchdog_ms = grp.watchdog_ms;
  }

  if (dst.limits.cpu_quota_pct == 0U && grp.limits.cpu_quota_pct > 0U) {
    dst.limits.cpu_quota_pct = grp.limits.cpu_quota_pct;
  }

  if (dst.limits.memory_mb == 0U && grp.limits.memory_mb > 0U) {
    dst.limits.memory_mb = grp.limits.memory_mb;
  }

  if (dst.limits.max_pids == 0U && grp.limits.max_pids > 0U) {
    dst.limits.max_pids = grp.limits.max_pids;
  }

  if (dst.limits.cpus.empty() && !grp.limits.cpus.empty()) {
    dst.limits.cpus = grp.limits.cpus;
  }
}

void launcher_apply_group_defaults(Launcher::Config& cfg) {
  if (cfg.groups.empty()) {
    return;
  }

  std::unordered_map<std::string_view, const Launcher::GroupSpec*> group_map;
  group_map.reserve(cfg.groups.size());

  for (const auto& grp : cfg.groups) {
    if (!grp.name.empty()) {
      group_map.emplace(grp.name, &grp);
    }
  }

  auto apply_unit = [&group_map](auto& unit) {
    if (unit.group.empty()) {
      return;
    }

    auto it = group_map.find(unit.group);

    if (it == group_map.end()) {
      return;
    }

    const Launcher::GroupSpec& grp = *it->second;

    if (!unit.required && grp.required) {
      unit.required = true;
    }

    if (unit.delay_ms == 0U && grp.delay_ms > 0U) {
      unit.delay_ms = grp.delay_ms;
    }

    inherit_group_policy_defaults(unit.policy, grp.policy);
  };

  for (auto& mod : cfg.modules) {
    apply_unit(mod);
  }

  for (auto& proc : cfg.processes) {
    apply_unit(proc);
  }
}

static void expand_this_dir(std::string& input, const std::string& base_dir) {
  static constexpr std::string_view kToken = "${this_dir}";

  if (input.find(kToken) == std::string_view::npos) {
    return;
  }

  if (base_dir == "/") {
    Helpers::replace_string(input, "${this_dir}/", "/");
  }

  Helpers::replace_string(input, std::string(kToken), base_dir);
}

template <size_t N>
static bool check_allowed_keys(const toml::table& tbl, const std::array<std::string_view, N>& allowed,
                               const std::string& scope, std::string* error_msg) {
  for (const auto& entry : tbl) {
    const std::string_view key = entry.first.str();

    if VUNLIKELY (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) {
      launcher_set_error(error_msg, "Unknown key '" + std::string(key) + "' in " + scope + ".");
      return false;
    }
  }

  return true;
}

template <typename IntT>
static bool parse_integer_field(const toml::table& tbl, const char* key, const std::string& scope, IntT& out,
                                bool& present, std::string* error_msg) {
  present = false;
  const toml::node* node = tbl.get(key);

  if (node == nullptr) {
    return true;
  }

  present = true;

  if VUNLIKELY (!node->is_integer()) {
    launcher_set_error(error_msg, "Field '" + scope + "." + key + "' must be an integer.");
    return false;
  }

  const int64_t val = node->as_integer()->get();

  if constexpr (std::is_unsigned_v<IntT>) {
    if VUNLIKELY (val < 0 || static_cast<uint64_t>(val) > static_cast<uint64_t>(std::numeric_limits<IntT>::max())) {
      launcher_set_error(error_msg, "Field '" + scope + "." + key + "' out of range.");
      return false;
    }
  } else {
    if VUNLIKELY (val < static_cast<int64_t>(std::numeric_limits<IntT>::min()) ||
                  val > static_cast<int64_t>(std::numeric_limits<IntT>::max())) {
      launcher_set_error(error_msg, "Field '" + scope + "." + key + "' out of range.");
      return false;
    }
  }

  out = static_cast<IntT>(val);
  return true;
}

static bool parse_double_field(const toml::table& tbl, const char* key, const std::string& scope, double& out,
                               bool& present, std::string* error_msg) {
  present = false;
  const toml::node* node = tbl.get(key);

  if (node == nullptr) {
    return true;
  }

  present = true;

  if (node->is_floating_point()) {
    out = node->as_floating_point()->get();
    return true;
  }

  if (node->is_integer()) {
    out = static_cast<double>(node->as_integer()->get());
    return true;
  }

  launcher_set_error(error_msg, "Field '" + scope + "." + key + "' must be a number.");
  return false;
}

static bool parse_bool_field(const toml::table& tbl, const char* key, const std::string& scope, bool& out,
                             bool& present, std::string* error_msg) {
  present = false;
  const toml::node* node = tbl.get(key);

  if (node == nullptr) {
    return true;
  }

  present = true;

  if VUNLIKELY (!node->is_boolean()) {
    launcher_set_error(error_msg, "Field '" + scope + "." + key + "' must be a boolean.");
    return false;
  }

  out = node->as_boolean()->get();
  return true;
}

static bool parse_string_field(const toml::table& tbl, const char* key, const std::string& scope, std::string& out,
                               bool& present, std::string* error_msg) {
  present = false;
  const toml::node* node = tbl.get(key);

  if (node == nullptr) {
    return true;
  }

  present = true;

  if VUNLIKELY (!node->is_string()) {
    launcher_set_error(error_msg, "Field '" + scope + "." + key + "' must be a string.");
    return false;
  }

  out = node->as_string()->get();
  return true;
}

static bool parse_string_array_field(const toml::table& tbl, const char* key, const std::string& scope,
                                     std::vector<std::string>& out, std::string* error_msg) {
  const toml::node* node = tbl.get(key);

  if (node == nullptr) {
    return true;
  }

  if VUNLIKELY (!node->is_array()) {
    launcher_set_error(error_msg, "Field '" + scope + "." + key + "' must be an array of strings.");
    return false;
  }

  const auto* arr = node->as_array();
  out.clear();
  out.reserve(arr->size());

  for (size_t i = 0; i < arr->size(); ++i) {
    const toml::node* elem = arr->get(i);

    if VUNLIKELY (elem == nullptr || !elem->is_string()) {
      launcher_set_error(error_msg,
                         "Element " + std::to_string(i) + " of '" + scope + "." + key + "' must be a string.");
      return false;
    }

    out.push_back(elem->as_string()->get());
  }

  return true;
}

static bool parse_string_map_field(const toml::table& tbl, const char* key, const std::string& scope,
                                   std::unordered_map<std::string, std::string>& out, std::string* error_msg) {
  const toml::node* node = tbl.get(key);

  if (node == nullptr) {
    return true;
  }

  if VUNLIKELY (!node->is_table()) {
    launcher_set_error(error_msg, "Field '" + scope + "." + key + "' must be a table of strings.");
    return false;
  }

  const auto* sub = node->as_table();

  for (const auto& kv : *sub) {
    if VUNLIKELY (!kv.second.is_string()) {
      launcher_set_error(error_msg,
                         "Value for '" + scope + "." + key + "." + std::string(kv.first.str()) + "' must be a string.");
      return false;
    }

    out[std::string(kv.first.str())] = kv.second.as_string()->get();
  }

  return true;
}

static bool toml_node_to_json(const toml::node& node, const std::string& key_path, nlohmann::json& out,
                              std::string* error_msg) {
  if (node.is_boolean()) {
    out = node.as_boolean()->get();
    return true;
  }

  if (node.is_integer()) {
    out = node.as_integer()->get();
    return true;
  }

  if (node.is_floating_point()) {
    const double val = node.as_floating_point()->get();

    if VUNLIKELY (!std::isfinite(val)) {
      launcher_set_error(error_msg, "Non-finite floating-point value (NaN/Inf) at '" + key_path + "'.");
      return false;
    }

    out = val;
    return true;
  }

  if (node.is_string()) {
    out = node.as_string()->get();
    return true;
  }

  if (node.is_array()) {
    const auto* arr = node.as_array();
    nlohmann::json jarr = nlohmann::json::array();

    for (size_t i = 0; i < arr->size(); ++i) {
      nlohmann::json elem_json;

      if (!toml_node_to_json(*arr->get(i), key_path + "[" + std::to_string(i) + "]", elem_json, error_msg)) {
        return false;
      }

      jarr.push_back(std::move(elem_json));
    }

    out = std::move(jarr);
    return true;
  }

  if (node.is_table()) {
    const auto* tbl = node.as_table();
    nlohmann::json jobj = nlohmann::json::object();

    for (const auto& kv : *tbl) {
      nlohmann::json val_json;
      const std::string child_key(kv.first.str());

      std::string child_path = key_path;
      child_path.push_back('.');
      child_path.append(child_key);

      if (!toml_node_to_json(kv.second, child_path, val_json, error_msg)) {
        return false;
      }

      jobj.emplace(child_key, std::move(val_json));
    }

    out = std::move(jobj);
    return true;
  }

  launcher_set_error(error_msg, "Unsupported TOML value type (date/time) at '" + key_path + "'.");
  return false;
}

static bool parse_cpus(const toml::node& node, const std::string& scope, std::vector<uint32_t>& out,
                       std::string* error_msg) {
  const auto* arr = node.as_array();

  if VUNLIKELY (arr == nullptr) {
    launcher_set_error(error_msg, "Field '" + scope + ".cpus' must be an array of CPU IDs.");
    return false;
  }

  out.clear();
  out.reserve(arr->size());

  for (size_t i = 0; i < arr->size(); ++i) {
    const auto cpu = (*arr)[i].value_exact<int64_t>();

    if VUNLIKELY (!cpu || *cpu < 0 || *cpu > std::numeric_limits<uint32_t>::max()) {
      launcher_set_error(error_msg, "Element " + std::to_string(i) + " of '" + scope + ".cpus' must be a uint32.");
      return false;
    }

    out.push_back(static_cast<uint32_t>(*cpu));
  }

  return true;
}

static bool parse_resource_limit_table(const toml::table& tbl, const std::string& scope, Launcher::ResourceLimit& out,
                                       std::string* error_msg) {
  static constexpr std::array<std::string_view, 4> kAllowed = {"cpu_quota_pct", "memory_mb", "max_pids", "cpus"};

  if (!check_allowed_keys(tbl, kAllowed, scope, error_msg)) {
    return false;
  }

  bool present = false;

  if (!parse_integer_field(tbl, "cpu_quota_pct", scope, out.cpu_quota_pct, present, error_msg) ||
      !parse_integer_field(tbl, "memory_mb", scope, out.memory_mb, present, error_msg) ||
      !parse_integer_field(tbl, "max_pids", scope, out.max_pids, present, error_msg)) {
    return false;
  }

  const auto* cpus = tbl.get("cpus");
  return cpus == nullptr || parse_cpus(*cpus, scope, out.cpus, error_msg);
}

static bool parse_scheduler_override_table(const toml::table& tbl, const std::string& scope, bool allow_dedicated,
                                           bool allow_name, Launcher::SchedulerOverride& out, std::string* error_msg) {
  static constexpr std::array<std::string_view, 12> kGlobalAllowed = {
      "name",        "mode", "queue",       "strategy", "threads",     "os_policy",
      "os_priority", "cpus", "pin_workers", "tick_ms",  "wheel_slots", "wheel_tick_ms"};
  static constexpr std::array<std::string_view, 12> kModAllowed = {
      "dedicated",   "mode", "queue",       "strategy", "threads",     "os_policy",
      "os_priority", "cpus", "pin_workers", "tick_ms",  "wheel_slots", "wheel_tick_ms"};
  static constexpr std::array<std::string_view, 11> kGroupAllowed = {
      "mode", "queue",       "strategy", "threads",     "os_policy",    "os_priority",
      "cpus", "pin_workers", "tick_ms",  "wheel_slots", "wheel_tick_ms"};

  if (allow_dedicated) {
    if (!check_allowed_keys(tbl, kModAllowed, scope, error_msg)) {
      return false;
    }
  } else if (allow_name) {
    if (!check_allowed_keys(tbl, kGlobalAllowed, scope, error_msg)) {
      return false;
    }
  } else {
    if (!check_allowed_keys(tbl, kGroupAllowed, scope, error_msg)) {
      return false;
    }
  }

  bool present = false;

  if (allow_dedicated) {
    out.dedicated = true;
    bool dedicated = true;

    if (!parse_bool_field(tbl, "dedicated", scope, dedicated, present, error_msg)) {
      return false;
    }

    if (present) {
      out.dedicated = dedicated;
    }
  } else {
    out.dedicated = false;
  }

  std::string text;

  if (!parse_string_field(tbl, "mode", scope, text, present, error_msg)) {
    return false;
  }

  if (present) {
    LauncherScheduler::Mode mode = LauncherScheduler::Mode::kSingle;

    if VUNLIKELY (!launcher_parse_scheduler_mode(text, mode)) {
      launcher_set_error(error_msg, "Invalid " + scope + ".mode: '" + text + "'.");
      return false;
    }

    out.mode = mode;
  }

  if (!parse_string_field(tbl, "queue", scope, text, present, error_msg)) {
    return false;
  }

  if (present) {
    LauncherScheduler::QueueType queue = MessageLoop::kNormalType;

    if VUNLIKELY (!launcher_parse_queue_type(text, queue)) {
      launcher_set_error(error_msg, "Invalid " + scope + ".queue: '" + text + "'.");
      return false;
    }

    out.queue = queue;
  }

  if (!parse_string_field(tbl, "strategy", scope, text, present, error_msg)) {
    return false;
  }

  if (present) {
    LauncherScheduler::QueueStrategy strategy = MessageLoop::kOptimizationStrategy;

    if VUNLIKELY (!launcher_parse_queue_strategy(text, strategy)) {
      launcher_set_error(error_msg, "Invalid " + scope + ".strategy: '" + text + "'.");
      return false;
    }

    out.strategy = strategy;
  }

  uint32_t u32 = 0;

  if (!parse_integer_field(tbl, "threads", scope, u32, present, error_msg)) {
    return false;
  }

  if (present) {
    if VUNLIKELY (u32 < 1U || u32 > 64U) {
      launcher_set_error(error_msg, scope + ".threads must be in [1, 64].");
      return false;
    }

    out.threads = u32;
  }

  if (!parse_string_field(tbl, "os_policy", scope, text, present, error_msg)) {
    return false;
  }

  if (present) {
    LauncherScheduler::OsPolicy policy = LauncherScheduler::OsPolicy::kDefault;

    if VUNLIKELY (!launcher_parse_os_policy(text, policy)) {
      launcher_set_error(error_msg, "Invalid " + scope + ".os_policy: '" + text + "'.");
      return false;
    }

    out.os_policy = policy;
  }

  int i32 = 0;

  if (!parse_integer_field(tbl, "os_priority", scope, i32, present, error_msg)) {
    return false;
  }

  if (present) {
    out.os_priority = i32;
  }

  const auto* cpus = tbl.get("cpus");

  if (cpus != nullptr && !parse_cpus(*cpus, scope, out.cpus.emplace(), error_msg)) {
    return false;
  }

  bool pin_workers = false;

  if (!parse_bool_field(tbl, "pin_workers", scope, pin_workers, present, error_msg)) {
    return false;
  }

  if (present) {
    out.pin_workers = pin_workers;
  }

  if (!parse_integer_field(tbl, "tick_ms", scope, u32, present, error_msg)) {
    return false;
  }

  if (present) {
    out.tick_ms = u32;
  }

  if (!parse_integer_field(tbl, "wheel_slots", scope, u32, present, error_msg)) {
    return false;
  }

  if (present) {
    if VUNLIKELY (u32 < 8U || u32 > 4096U) {
      launcher_set_error(error_msg, scope + ".wheel_slots must be in [8, 4096].");
      return false;
    }

    out.wheel_slots = u32;
  }

  if (!parse_integer_field(tbl, "wheel_tick_ms", scope, u32, present, error_msg)) {
    return false;
  }

  if (present) {
    if VUNLIKELY (u32 < 1U || u32 > 1000U) {
      launcher_set_error(error_msg, scope + ".wheel_tick_ms must be in [1, 1000].");
      return false;
    }

    out.wheel_tick_ms = u32;
  }

  return true;
}

static bool parse_process_policy_fields(const toml::table& tbl, const std::string& scope, Launcher::ProcessPolicy& out,
                                        std::string* error_msg) {
  bool present = false;
  std::string text;

  if (!parse_string_field(tbl, "restart", scope, text, present, error_msg)) {
    return false;
  }

  if (present) {
    if VUNLIKELY (!launcher_parse_restart_policy(text, out.restart)) {
      launcher_set_error(error_msg, "Invalid " + scope + ".restart: '" + text + "'.");
      return false;
    }
  }

  if (!parse_integer_field(tbl, "restart_delay_ms", scope, out.restart_delay_ms, present, error_msg) ||
      !parse_integer_field(tbl, "max_restarts", scope, out.max_restarts, present, error_msg) ||
      !parse_integer_field(tbl, "stop_timeout_ms", scope, out.stop_timeout_ms, present, error_msg) ||
      !parse_integer_field(tbl, "start_timeout_ms", scope, out.start_timeout_ms, present, error_msg) ||
      !parse_integer_field(tbl, "watchdog_ms", scope, out.watchdog_ms, present, error_msg)) {
    return false;
  }

  const toml::node* limits_node = tbl.get("limits");

  if (limits_node != nullptr) {
    if VUNLIKELY (!limits_node->is_table()) {
      launcher_set_error(error_msg, scope + ".limits must be a table.");
      return false;
    }

    if (!parse_resource_limit_table(*limits_node->as_table(), scope + ".limits", out.limits, error_msg)) {
      return false;
    }
  }

  return true;
}

bool launcher_parse_toml_config(std::string_view toml_content, std::string_view base_dir, Launcher::Config& out_config,
                                std::string* error_msg) {
  out_config = Launcher::Config{};
  launcher_apply_env_defaults(out_config);
  std::string resolved_base(base_dir);

  if (resolved_base.empty()) {
    std::error_code ec;
    resolved_base = Helpers::path_to_string(std::filesystem::current_path(ec));
  }

  while (resolved_base.size() > 1U && (resolved_base.back() == '/' || resolved_base.back() == '\\')) {
    resolved_base.pop_back();
  }

  toml::table root;

  try {
    root = toml::parse(toml_content);
  } catch (const toml::parse_error& err) {
    const auto& pos = err.source().begin;
    launcher_set_error(error_msg, "TOML parse error (line " + std::to_string(pos.line) + ", col " +
                                      std::to_string(pos.column) + "): " + std::string(err.description()));
    return false;
  }

  static constexpr std::array<std::string_view, 7> kTopAllowed = {"launcher", "proxy",  "scheduler", "scheduler_group",
                                                                  "group",    "module", "process"};

  if (!check_allowed_keys(root, kTopAllowed, "root", error_msg)) {
    return false;
  }

  const toml::node* launcher_node = root.get("launcher");

  if (launcher_node != nullptr) {
    if VUNLIKELY (!launcher_node->is_table()) {
      launcher_set_error(error_msg, "[launcher] must be a table.");
      return false;
    }

    static constexpr std::array<std::string_view, 15> kLauncherAllowed = {
        "name",         "plugin_dirs", "stop_timeout_ms", "start_timeout_ms", "url_prefix",
        "announce_url", "status_url",  "control_url",     "notify_url",       "domain_id",
        "native_mode",  "security",    "security_key",    "allow_ip",         "peer_ip"};
    const auto& tbl = *launcher_node->as_table();

    if (!check_allowed_keys(tbl, kLauncherAllowed, "[launcher]", error_msg)) {
      return false;
    }

    bool present = false;
    std::string name;

    if (!parse_string_field(tbl, "name", "[launcher]", name, present, error_msg)) {
      return false;
    }

    if (present) {
      if (name.empty()) {
        launcher_set_error(error_msg, "[launcher].name must not be empty.");
        return false;
      }

      out_config.name = std::move(name);
    }

    if (!parse_string_array_field(tbl, "plugin_dirs", "[launcher]", out_config.plugin_dirs, error_msg)) {
      return false;
    }

    for (auto& path : out_config.plugin_dirs) {
      expand_this_dir(path, resolved_base);
    }

    uint32_t u32 = 0;

    if (!parse_integer_field(tbl, "stop_timeout_ms", "[launcher]", u32, present, error_msg)) {
      return false;
    }

    if (present) {
      out_config.stop_timeout_ms = u32;
    }

    if (!parse_integer_field(tbl, "start_timeout_ms", "[launcher]", u32, present, error_msg)) {
      return false;
    }

    if (present) {
      out_config.start_timeout_ms = u32;
    }

    std::string url_prefix;

    if (!parse_string_field(tbl, "url_prefix", "[launcher]", url_prefix, present, error_msg)) {
      return false;
    }

    if (present) {
      out_config.transport.url_prefix = std::move(url_prefix);
    }

    if (!parse_string_field(tbl, "announce_url", "[launcher]", out_config.transport.announce_url, present, error_msg) ||
        !parse_string_field(tbl, "status_url", "[launcher]", out_config.transport.status_url, present, error_msg) ||
        !parse_string_field(tbl, "control_url", "[launcher]", out_config.transport.control_url, present, error_msg) ||
        !parse_string_field(tbl, "notify_url", "[launcher]", out_config.transport.notify_url, present, error_msg)) {
      return false;
    }

    int dom_id = 0;

    if (!parse_integer_field(tbl, "domain_id", "[launcher]", dom_id, present, error_msg)) {
      return false;
    }

    if (present) {
      if VUNLIKELY (dom_id < 0 || dom_id > 255) {
        launcher_set_error(error_msg, "Field '[launcher].domain_id' must be in [0, 255].");
        return false;
      }

      out_config.transport.domain_id = dom_id;
    }

    if (!parse_bool_field(tbl, "native_mode", "[launcher]", out_config.transport.native_mode, present, error_msg)) {
      return false;
    }

    if (!parse_bool_field(tbl, "security", "[launcher]", out_config.transport.security, present, error_msg)) {
      return false;
    }

    if (!parse_string_field(tbl, "security_key", "[launcher]", out_config.transport.security_key, present, error_msg)) {
      return false;
    }

    if (!parse_string_field(tbl, "allow_ip", "[launcher]", out_config.transport.allow_ip, present, error_msg)) {
      return false;
    }

    if (!parse_string_field(tbl, "peer_ip", "[launcher]", out_config.transport.peer_ip, present, error_msg)) {
      return false;
    }
  }

  const toml::node* proxy_node = root.get("proxy");

  if (proxy_node != nullptr) {
    if VUNLIKELY (!proxy_node->is_table()) {
      launcher_set_error(error_msg, "[proxy] must be a table.");
      return false;
    }

    static constexpr std::array<std::string_view, 26> kProxyAllowed = {"enabled",
                                                                       "async",
                                                                       "reliable",
                                                                       "enable_tcp",
                                                                       "direct",
                                                                       "native_mode",
                                                                       "domain_id",
                                                                       "buf_size",
                                                                       "mtu_size",
                                                                       "max_packet_size",
                                                                       "security_key",
                                                                       "allow_ip",
                                                                       "peer_ip",
                                                                       "dds_impl",
                                                                       "use_iox",
                                                                       "iox_monitoring",
                                                                       "iox_strategy",
                                                                       "iox_config",
                                                                       "runnable_version_major",
                                                                       "runnable_version_minor",
                                                                       "runnable_prefix",
                                                                       "runnable_list",
                                                                       "bridge",
                                                                       "bridge_filter",
                                                                       "bridge_subscribe",
                                                                       "callback_mode"};
    const auto& tbl = *proxy_node->as_table();

    if (!check_allowed_keys(tbl, kProxyAllowed, "[proxy]", error_msg)) {
      return false;
    }

    bool present = false;

    if (!parse_bool_field(tbl, "enabled", "[proxy]", out_config.proxy.enabled, present, error_msg) ||
        !parse_bool_field(tbl, "async", "[proxy]", out_config.proxy.async, present, error_msg) ||
        !parse_bool_field(tbl, "reliable", "[proxy]", out_config.proxy.reliable, present, error_msg) ||
        !parse_bool_field(tbl, "enable_tcp", "[proxy]", out_config.proxy.enable_tcp, present, error_msg) ||
        !parse_bool_field(tbl, "direct", "[proxy]", out_config.proxy.direct, present, error_msg) ||
        !parse_bool_field(tbl, "native_mode", "[proxy]", out_config.proxy.native_mode, present, error_msg) ||
        !parse_bool_field(tbl, "use_iox", "[proxy]", out_config.proxy.use_iox, present, error_msg) ||
        !parse_bool_field(tbl, "iox_monitoring", "[proxy]", out_config.proxy.iox_monitoring, present, error_msg)) {
      return false;
    }

    int p_dom = 0;

    if (!parse_integer_field(tbl, "domain_id", "[proxy]", p_dom, present, error_msg)) {
      return false;
    }

    if (present) {
      if VUNLIKELY (p_dom < 0 || p_dom > 255) {
        launcher_set_error(error_msg, "Field '[proxy].domain_id' must be in [0, 255].");
        return false;
      }

      out_config.proxy.domain_id = p_dom;
    }

    if (!parse_integer_field(tbl, "buf_size", "[proxy]", out_config.proxy.buf_size, present, error_msg) ||
        !parse_integer_field(tbl, "mtu_size", "[proxy]", out_config.proxy.mtu_size, present, error_msg)) {
      return false;
    }

    double max_pkt = 0.0;

    if (!parse_double_field(tbl, "max_packet_size", "[proxy]", max_pkt, present, error_msg)) {
      return false;
    }

    if (present) {
      if VUNLIKELY (!std::isfinite(max_pkt) || max_pkt < 0.0) {
        launcher_set_error(error_msg, "Field '[proxy].max_packet_size' must be a finite value >= 0.");
        return false;
      }

      out_config.proxy.max_packet_size = max_pkt;
    }

    if (!parse_string_field(tbl, "security_key", "[proxy]", out_config.proxy.security_key, present, error_msg) ||
        !parse_string_field(tbl, "allow_ip", "[proxy]", out_config.proxy.allow_ip, present, error_msg) ||
        !parse_string_field(tbl, "peer_ip", "[proxy]", out_config.proxy.peer_ip, present, error_msg) ||
        !parse_string_field(tbl, "dds_impl", "[proxy]", out_config.proxy.dds_impl, present, error_msg)) {
      return false;
    }

    int iox_strat = 3;

    if (!parse_integer_field(tbl, "iox_strategy", "[proxy]", iox_strat, present, error_msg)) {
      return false;
    }

    if (present) {
      if VUNLIKELY (iox_strat < 1 || iox_strat > 4) {
        launcher_set_error(error_msg, "Field '[proxy].iox_strategy' must be in [1, 4].");
        return false;
      }

      out_config.proxy.iox_strategy = iox_strat;
    }

    if (!parse_string_field(tbl, "iox_config", "[proxy]", out_config.proxy.iox_config, present, error_msg)) {
      return false;
    }

    if (present && !out_config.proxy.iox_config.empty()) {
      expand_this_dir(out_config.proxy.iox_config, resolved_base);
    }

    if (!parse_integer_field(tbl, "runnable_version_major", "[proxy]", out_config.proxy.runnable_version_major, present,
                             error_msg) ||
        !parse_integer_field(tbl, "runnable_version_minor", "[proxy]", out_config.proxy.runnable_version_minor, present,
                             error_msg) ||
        !parse_string_field(tbl, "runnable_prefix", "[proxy]", out_config.proxy.runnable_prefix, present, error_msg) ||
        !parse_string_array_field(tbl, "runnable_list", "[proxy]", out_config.proxy.runnable_list, error_msg) ||
        !parse_string_field(tbl, "bridge_filter", "[proxy]", out_config.proxy.bridge_filter, present, error_msg) ||
        !parse_bool_field(tbl, "bridge_subscribe", "[proxy]", out_config.proxy.bridge_subscribe, present, error_msg) ||
        !parse_bool_field(tbl, "callback_mode", "[proxy]", out_config.proxy.callback_mode, present, error_msg)) {
      return false;
    }

    const toml::node* bridge_node = tbl.get("bridge");

    if (bridge_node != nullptr) {
      if VUNLIKELY (!bridge_node->is_table()) {
        launcher_set_error(error_msg, "[proxy.bridge] must be a table.");
        return false;
      }

      static constexpr std::array<std::string_view, 11> kBridgeAllowed = {
          "domain_id",     "dds_impl", "security_key", "native_mode", "reliable", "enable_tcp",
          "match_version", "allow_ip", "peer_ip",      "buf_size",    "mtu_size"};
      const auto& btbl = *bridge_node->as_table();

      if (!check_allowed_keys(btbl, kBridgeAllowed, "[proxy.bridge]", error_msg)) {
        return false;
      }

      Launcher::ProxyConfig::BridgeConfig bcfg;
      int b_dom = 0;

      if (!parse_integer_field(btbl, "domain_id", "[proxy.bridge]", b_dom, present, error_msg)) {
        return false;
      }

      if (present) {
        if VUNLIKELY (b_dom < 0 || b_dom > 255) {
          launcher_set_error(error_msg, "Field '[proxy.bridge].domain_id' must be in [0, 255].");
          return false;
        }

        bcfg.domain_id = b_dom;
      }

      int b_buf = 0;
      int b_mtu = 0;

      if (!parse_string_field(btbl, "dds_impl", "[proxy.bridge]", bcfg.dds_impl, present, error_msg) ||
          !parse_string_field(btbl, "security_key", "[proxy.bridge]", bcfg.security_key, present, error_msg) ||
          !parse_bool_field(btbl, "native_mode", "[proxy.bridge]", bcfg.native_mode, present, error_msg) ||
          !parse_bool_field(btbl, "reliable", "[proxy.bridge]", bcfg.reliable, present, error_msg) ||
          !parse_bool_field(btbl, "enable_tcp", "[proxy.bridge]", bcfg.enable_tcp, present, error_msg) ||
          !parse_bool_field(btbl, "match_version", "[proxy.bridge]", bcfg.match_version, present, error_msg) ||
          !parse_string_field(btbl, "allow_ip", "[proxy.bridge]", bcfg.allow_ip, present, error_msg) ||
          !parse_string_field(btbl, "peer_ip", "[proxy.bridge]", bcfg.peer_ip, present, error_msg) ||
          !parse_integer_field(btbl, "buf_size", "[proxy.bridge]", b_buf, present, error_msg) ||
          !parse_integer_field(btbl, "mtu_size", "[proxy.bridge]", b_mtu, present, error_msg)) {
        return false;
      }

      if VUNLIKELY (b_buf < 0 || b_mtu < 0) {
        launcher_set_error(error_msg, "Fields '[proxy.bridge].buf_size' and 'mtu_size' must be >= 0.");
        return false;
      }

      bcfg.buf_size = b_buf;
      bcfg.mtu_size = b_mtu;
      out_config.proxy.bridge = std::move(bcfg);
    }
  }

  auto parse_scheduler = [error_msg](const toml::table& tbl, const std::string& scope, bool require_name,
                                     LauncherScheduler::Config& cfg) {
    Launcher::SchedulerOverride ov;
    std::string name;
    bool present = false;

    if (!parse_scheduler_override_table(tbl, scope, false, true, ov, error_msg) ||
        !parse_string_field(tbl, "name", scope, name, present, error_msg)) {
      return false;
    }

    if VUNLIKELY (require_name && name.empty()) {
      launcher_set_error(error_msg, scope + ".name must be a non-empty string.");
      return false;
    }

    cfg = launcher_resolve_scheduler_config(cfg, std::move(ov), name);
    return true;
  };

  const auto* sched_node = root.get("scheduler");

  if (sched_node != nullptr) {
    if VUNLIKELY (!sched_node->is_table()) {
      launcher_set_error(error_msg, "[scheduler] must be a table.");
      return false;
    }

    if (!parse_scheduler(*sched_node->as_table(), "[scheduler]", false, out_config.scheduler)) {
      return false;
    }
  }

  const auto* sched_groups_node = root.get("scheduler_group");

  if (sched_groups_node != nullptr) {
    if VUNLIKELY (!sched_groups_node->is_array_of_tables()) {
      launcher_set_error(error_msg, "[[scheduler_group]] must be an array of tables.");
      return false;
    }

    const auto* arr = sched_groups_node->as_array();
    out_config.scheduler_groups.reserve(arr->size());

    for (size_t i = 0; i < arr->size(); ++i) {
      const std::string scope = "scheduler_group[" + std::to_string(i) + "]";

      if (!parse_scheduler(*arr->get(i)->as_table(), scope, true, out_config.scheduler_groups.emplace_back())) {
        return false;
      }
    }
  }

  std::unordered_map<std::string, size_t> group_index;
  const toml::node* groups_node = root.get("group");

  if (groups_node != nullptr) {
    if VUNLIKELY (!groups_node->is_array_of_tables()) {
      launcher_set_error(error_msg, "[[group]] must be an array of tables.");
      return false;
    }

    static constexpr std::array<std::string_view, 14> kGroupKeys = {
        "name",    "enabled",          "required",     "delay_ms",        "depends_on",       "after",
        "restart", "restart_delay_ms", "max_restarts", "stop_timeout_ms", "start_timeout_ms", "watchdog_ms",
        "limits",  "scheduler"};
    const auto* arr = groups_node->as_array();
    out_config.groups.reserve(arr->size());

    for (size_t i = 0; i < arr->size(); ++i) {
      const auto& tbl = *arr->get(i)->as_table();
      const std::string scope = "group[" + std::to_string(i) + "]";

      if (!check_allowed_keys(tbl, kGroupKeys, scope, error_msg)) {
        return false;
      }

      Launcher::GroupSpec gspec;
      bool present = false;

      if (!parse_string_field(tbl, "name", scope, gspec.name, present, error_msg)) {
        return false;
      }

      if VUNLIKELY (gspec.name.empty()) {
        launcher_set_error(error_msg, scope + ".name cannot be empty.");
        return false;
      }

      if (!parse_bool_field(tbl, "enabled", scope, gspec.enabled, present, error_msg)) {
        return false;
      }

      if (!parse_bool_field(tbl, "required", scope, gspec.required, present, error_msg)) {
        return false;
      }

      if (!parse_integer_field(tbl, "delay_ms", scope, gspec.delay_ms, present, error_msg)) {
        return false;
      }

      if (!parse_string_array_field(tbl, "depends_on", scope, gspec.depends_on, error_msg)) {
        return false;
      }

      if (!parse_string_array_field(tbl, "after", scope, gspec.after, error_msg)) {
        return false;
      }

      if (!parse_process_policy_fields(tbl, scope, gspec.policy, error_msg)) {
        return false;
      }

      const toml::node* grp_sched_node = tbl.get("scheduler");

      if (grp_sched_node != nullptr) {
        if VUNLIKELY (!grp_sched_node->is_table()) {
          launcher_set_error(error_msg, scope + ".scheduler must be a table.");
          return false;
        }

        Launcher::SchedulerOverride ov;

        if (!parse_scheduler_override_table(*grp_sched_node->as_table(), scope + ".scheduler", false, false, ov,
                                            error_msg)) {
          return false;
        }

        gspec.scheduler = std::move(ov);
      }

      if VUNLIKELY (!group_index.emplace(gspec.name, out_config.groups.size()).second) {
        launcher_set_error(error_msg, "Duplicate group name: " + gspec.name);
        return false;
      }

      out_config.groups.push_back(std::move(gspec));
    }
  }

  const toml::node* modules_node = root.get("module");

  if (modules_node != nullptr) {
    if VUNLIKELY (!modules_node->is_array_of_tables()) {
      launcher_set_error(error_msg, "[[module]] must be an array of tables.");
      return false;
    }

    static constexpr std::array<std::string_view, 23> kModKeys = {"name",
                                                                  "lib",
                                                                  "class",
                                                                  "mode",
                                                                  "group",
                                                                  "enabled",
                                                                  "required",
                                                                  "priority",
                                                                  "period_ms",
                                                                  "delay_ms",
                                                                  "depends_on",
                                                                  "after",
                                                                  "restart",
                                                                  "restart_delay_ms",
                                                                  "max_restarts",
                                                                  "stop_timeout_ms",
                                                                  "start_timeout_ms",
                                                                  "watchdog_ms",
                                                                  "limits",
                                                                  "scheduler_group",
                                                                  "scheduler",
                                                                  "params",
                                                                  "remaps"};
    const auto* arr = modules_node->as_array();
    out_config.modules.reserve(arr->size());

    for (size_t i = 0; i < arr->size(); ++i) {
      const auto& tbl = *arr->get(i)->as_table();
      const std::string scope = "module[" + std::to_string(i) + "]";

      if (!check_allowed_keys(tbl, kModKeys, scope, error_msg)) {
        return false;
      }

      Launcher::ModuleSpec spec;
      bool present = false;

      if (!parse_string_field(tbl, "group", scope, spec.group, present, error_msg)) {
        return false;
      }

      if (!spec.group.empty()) {
        auto git = group_index.find(spec.group);

        if (git != group_index.end()) {
          const Launcher::GroupSpec& grp = out_config.groups[git->second];
          spec.policy = grp.policy;
          spec.required = grp.required;
          spec.delay_ms = grp.delay_ms;
        }
      }

      if (!parse_string_field(tbl, "name", scope, spec.name, present, error_msg)) {
        return false;
      }

      if (!parse_string_field(tbl, "lib", scope, spec.lib, present, error_msg)) {
        return false;
      }

      expand_this_dir(spec.lib, resolved_base);

      if (!parse_string_field(tbl, "class", scope, spec.class_name, present, error_msg)) {
        return false;
      }

      std::string mode_text;

      if (!parse_string_field(tbl, "mode", scope, mode_text, present, error_msg)) {
        return false;
      }

      if (present) {
        if VUNLIKELY (!launcher_parse_unit_mode(mode_text, spec.mode)) {
          std::string msg = "Invalid ";
          msg.append(scope).append(".mode: '").append(mode_text).append("'.");
          launcher_set_error(error_msg, msg);
          return false;
        }
      }

      if (!parse_bool_field(tbl, "enabled", scope, spec.enabled, present, error_msg)) {
        return false;
      }

      if (!parse_bool_field(tbl, "required", scope, spec.required, present, error_msg)) {
        return false;
      }

      uint32_t u32 = 0;

      if (!parse_integer_field(tbl, "priority", scope, u32, present, error_msg)) {
        return false;
      }

      if (present) {
        if VUNLIKELY (u32 < 1U || u32 > static_cast<uint32_t>(std::numeric_limits<uint16_t>::max())) {
          launcher_set_error(error_msg, scope + ".priority must be in [1, 65535].");
          return false;
        }

        spec.priority = static_cast<uint16_t>(u32);
      }

      if (!parse_integer_field(tbl, "period_ms", scope, spec.period_ms, present, error_msg)) {
        return false;
      }

      if (!parse_integer_field(tbl, "delay_ms", scope, spec.delay_ms, present, error_msg)) {
        return false;
      }

      if (!parse_string_array_field(tbl, "depends_on", scope, spec.depends_on, error_msg)) {
        return false;
      }

      if (!parse_string_array_field(tbl, "after", scope, spec.after, error_msg)) {
        return false;
      }

      if (!parse_process_policy_fields(tbl, scope, spec.policy, error_msg)) {
        return false;
      }

      if (!parse_string_field(tbl, "scheduler_group", scope, spec.scheduler_group, present, error_msg)) {
        return false;
      }

      if VUNLIKELY (present && spec.scheduler_group.empty()) {
        launcher_set_error(error_msg, scope + ".scheduler_group must be a non-empty string.");
        return false;
      }

      const toml::node* mod_sched_node = tbl.get("scheduler");

      if (mod_sched_node != nullptr) {
        if VUNLIKELY (!mod_sched_node->is_table()) {
          launcher_set_error(error_msg, scope + ".scheduler must be a table.");
          return false;
        }

        Launcher::SchedulerOverride ov;

        if (!parse_scheduler_override_table(*mod_sched_node->as_table(), scope + ".scheduler", true, false, ov,
                                            error_msg)) {
          return false;
        }

        spec.scheduler = std::move(ov);
      }

      const toml::node* params_node = tbl.get("params");

      if (params_node != nullptr) {
        if VUNLIKELY (!params_node->is_table()) {
          launcher_set_error(error_msg, scope + ".params must be a table.");
          return false;
        }

        nlohmann::json params_json;

        if (!toml_node_to_json(*params_node, scope + ".params", params_json, error_msg)) {
          return false;
        }

        spec.params_json = params_json.dump();
      }

      if (!parse_string_map_field(tbl, "remaps", scope, spec.remaps, error_msg)) {
        return false;
      }

      out_config.modules.push_back(std::move(spec));
    }
  }

  const toml::node* processes_node = root.get("process");

  if (processes_node != nullptr) {
    if VUNLIKELY (!processes_node->is_array_of_tables()) {
      launcher_set_error(error_msg, "[[process]] must be an array of tables.");
      return false;
    }

    static constexpr std::array<std::string_view, 19> kProcKeys = {"name",
                                                                   "cmd",
                                                                   "args",
                                                                   "cwd",
                                                                   "group",
                                                                   "env",
                                                                   "enabled",
                                                                   "required",
                                                                   "notify_ready",
                                                                   "delay_ms",
                                                                   "depends_on",
                                                                   "after",
                                                                   "restart",
                                                                   "restart_delay_ms",
                                                                   "max_restarts",
                                                                   "stop_timeout_ms",
                                                                   "start_timeout_ms",
                                                                   "watchdog_ms",
                                                                   "limits"};
    const auto* arr = processes_node->as_array();
    out_config.processes.reserve(arr->size());

    for (size_t i = 0; i < arr->size(); ++i) {
      const auto& tbl = *arr->get(i)->as_table();
      const std::string scope = "process[" + std::to_string(i) + "]";

      if (!check_allowed_keys(tbl, kProcKeys, scope, error_msg)) {
        return false;
      }

      Launcher::ProcessSpec spec;
      bool present = false;

      if (!parse_string_field(tbl, "group", scope, spec.group, present, error_msg)) {
        return false;
      }

      if (!spec.group.empty()) {
        auto git = group_index.find(spec.group);

        if (git != group_index.end()) {
          const Launcher::GroupSpec& grp = out_config.groups[git->second];
          spec.policy = grp.policy;
          spec.required = grp.required;
          spec.delay_ms = grp.delay_ms;
        }
      }

      if (!parse_string_field(tbl, "name", scope, spec.name, present, error_msg)) {
        return false;
      }

      if (!parse_string_field(tbl, "cmd", scope, spec.cmd, present, error_msg)) {
        return false;
      }

      expand_this_dir(spec.cmd, resolved_base);

      if (!parse_string_array_field(tbl, "args", scope, spec.args, error_msg)) {
        return false;
      }

      for (auto& arg : spec.args) {
        expand_this_dir(arg, resolved_base);
      }

      if (!parse_string_field(tbl, "cwd", scope, spec.cwd, present, error_msg)) {
        return false;
      }

      expand_this_dir(spec.cwd, resolved_base);

      if (!parse_string_map_field(tbl, "env", scope, spec.env, error_msg)) {
        return false;
      }

      for (auto& kv : spec.env) {
        expand_this_dir(kv.second, resolved_base);
      }

      if (!parse_bool_field(tbl, "enabled", scope, spec.enabled, present, error_msg)) {
        return false;
      }

      if (!parse_bool_field(tbl, "required", scope, spec.required, present, error_msg)) {
        return false;
      }

      if (!parse_bool_field(tbl, "notify_ready", scope, spec.notify_ready, present, error_msg)) {
        return false;
      }

      if (!parse_integer_field(tbl, "delay_ms", scope, spec.delay_ms, present, error_msg)) {
        return false;
      }

      if (!parse_string_array_field(tbl, "depends_on", scope, spec.depends_on, error_msg)) {
        return false;
      }

      if (!parse_string_array_field(tbl, "after", scope, spec.after, error_msg)) {
        return false;
      }

      if (!parse_process_policy_fields(tbl, scope, spec.policy, error_msg)) {
        return false;
      }

      out_config.processes.push_back(std::move(spec));
    }
  }

  return true;
}

bool launcher_parse_toml_file(std::string_view path, Launcher::Config& out_config, std::string* error_msg) {
  const std::string path_str(path);
  std::error_code ec;
  const std::filesystem::path fs_path = launcher_utf8_path(path_str);

  if VUNLIKELY (std::filesystem::is_directory(fs_path, ec)) {
    launcher_set_error(error_msg, "TOML manifest path is a directory: " + path_str);
    return false;
  }

  std::ifstream ifs(fs_path, std::ios::binary);

  if VUNLIKELY (!ifs.is_open()) {
    launcher_set_error(error_msg, "Failed to open TOML manifest: " + path_str);
    return false;
  }

  static constexpr size_t kMaxManifestBytes = 16U * 1024U * 1024U;
  std::string content;
  char chunk[8192];

  while (ifs) {
    ifs.read(chunk, sizeof(chunk));
    const std::streamsize got = ifs.gcount();

    if (got > 0) {
      if VUNLIKELY (content.size() + static_cast<size_t>(got) > kMaxManifestBytes) {
        launcher_set_error(error_msg, "TOML manifest exceeds maximum size (16MB): " + path_str);
        return false;
      }

      content.append(chunk, static_cast<size_t>(got));
    }
  }

  if VUNLIKELY (ifs.bad()) {
    launcher_set_error(error_msg, "Failed to read TOML manifest: " + path_str);
    return false;
  }

  const auto abs_path = std::filesystem::weakly_canonical(fs_path, ec);
  const std::string base_dir =
      ec ? Helpers::path_to_string(fs_path.parent_path()) : Helpers::path_to_string(abs_path.parent_path());

  return launcher_parse_toml_config(content, base_dir, out_config, error_msg);
}

static bool validate_proxy_config(const Launcher::ProxyConfig& proxy, std::string* error_msg) {
  if (proxy.domain_id < 0 || proxy.domain_id > 255) {
    launcher_set_error(error_msg, "proxy.domain_id must be in [0, 255].");
    return false;
  }

  const auto valid_dds_impl = [](std::string_view name) {
    const std::string impl = launcher_to_lower_ascii(name);
    return impl.empty() || impl == "dds" || impl == "ddsc" || impl == "ddsr";
  };

  if (!valid_dds_impl(proxy.dds_impl)) {
    launcher_set_error(error_msg, "proxy.dds_impl must be 'dds', 'ddsc', or 'ddsr'.");
    return false;
  }

  if (proxy.bridge.has_value()) {
    const auto& br = *proxy.bridge;

    if (br.domain_id < 0 || br.domain_id > 255) {
      launcher_set_error(error_msg, "proxy.bridge.domain_id must be in [0, 255].");
      return false;
    }

    if (proxy.direct) {
      launcher_set_error(error_msg, "proxy.bridge cannot be enabled when proxy.direct is true.");
      return false;
    }

    if (br.domain_id == proxy.domain_id) {
      launcher_set_error(error_msg, "proxy.bridge.domain_id cannot equal proxy.domain_id (loop risk).");
      return false;
    }

    if (!valid_dds_impl(br.dds_impl)) {
      launcher_set_error(error_msg, "proxy.bridge.dds_impl must be 'dds', 'ddsc', or 'ddsr'.");
      return false;
    }

    if (br.buf_size < 0 || br.mtu_size < 0) {
      launcher_set_error(error_msg, "proxy.bridge.buf_size and mtu_size must be >= 0.");
      return false;
    }
  }

  if (proxy.iox_strategy < 1 || proxy.iox_strategy > 4) {
    launcher_set_error(error_msg, "proxy.iox_strategy must be in [1, 4].");
    return false;
  }

  const double max_packet_bytes = proxy.max_packet_size * 1024.0 * 1024.0;

  if (!std::isfinite(max_packet_bytes) || max_packet_bytes < 0.0 ||
      max_packet_bytes >= std::ldexp(1.0, std::numeric_limits<size_t>::digits)) {
    launcher_set_error(error_msg, "proxy.max_packet_size must be a finite value in valid MiB range.");
    return false;
  }

  return true;
}

bool launcher_validate_config(const Launcher::Config& config, const Launcher::Filter& filter,
                              std::vector<std::string>* out_order, std::string* error_msg,
                              std::vector<std::string>* out_container_order,
                              std::vector<LauncherDagNode>* out_active_nodes, bool is_managed_host) {
  if VUNLIKELY (config.name.empty()) {
    launcher_set_error(error_msg, "Launcher instance name must not be empty.");
    return false;
  }

  if VUNLIKELY (config.name.size() > launcher::kMaxNameSize) {
    launcher_set_error(error_msg, "Launcher instance name exceeds maximum length of " +
                                      std::to_string(launcher::kMaxNameSize) + " bytes.");
    return false;
  }

  bool native_intra = false;

  if (!is_managed_host) {
    const auto raw = launcher::to_raw_transport_opts(config.transport);

    if (!launcher::validate_transport_opts(raw, config.name, error_msg)) {
      return false;
    }

    const auto tr = launcher::normalize_transport_opts(raw);
    const auto scheme = tr.notify_url.empty() ? tr.scheme : launcher::extract_url_scheme(tr.notify_url);
    native_intra = launcher::resolve_effective_scheme(scheme) == "intra";
  }

  if (!validate_proxy_config(config.proxy, error_msg)) {
    return false;
  }

  static constexpr uint64_t kMaxMemoryMiB =
      static_cast<uint64_t>(std::numeric_limits<size_t>::max()) / (1024ULL * 1024ULL);

  auto validate_limits = [error_msg](const auto& spec, const char* kind) {
    const auto& limits = spec.policy.limits;

    if VUNLIKELY (limits.memory_mb > kMaxMemoryMiB) {
      launcher_set_error(error_msg,
                         std::string(kind) + " '" + spec.name + "' limits.memory_mb overflows host memory byte limit.");
      return false;
    }

    return launcher_validate_cpus(limits.cpus, error_msg);
  };

  if (config.scheduler.threads < 1U || config.scheduler.threads > 64U) {
    launcher_set_error(error_msg, "scheduler.threads must be in [1, 64].");
    return false;
  }

  if (!launcher_validate_scheduler_cpus(config.scheduler, error_msg)) {
    return false;
  }

  std::unordered_map<std::string_view, const LauncherScheduler::Config*> scheduler_groups;
  scheduler_groups.reserve(config.scheduler_groups.size());

  for (const auto& sched : config.scheduler_groups) {
    if VUNLIKELY (sched.name.empty() || sched.name.size() > launcher::kMaxNameSize) {
      launcher_set_error(
          error_msg, "Scheduler group name must contain 1 to " + std::to_string(launcher::kMaxNameSize) + " bytes.");
      return false;
    }

    if VUNLIKELY (!scheduler_groups.emplace(sched.name, &sched).second) {
      launcher_set_error(error_msg, "Duplicate scheduler group name: " + sched.name);
      return false;
    }

    if VUNLIKELY (sched.threads < 1U || sched.threads > 64U) {
      launcher_set_error(error_msg, "Scheduler group '" + sched.name + "' threads must be in [1, 64].");
      return false;
    }

    if (!launcher_validate_scheduler_cpus(sched, error_msg)) {
      return false;
    }
  }

  struct ProcessGroup final {
    size_t enabled_count{0};
    size_t active_count{0};
    const Launcher::ModuleSpec* first{nullptr};
    const Launcher::ResourceLimit* limits{nullptr};
    std::optional<LauncherScheduler::Config> scheduler;
  };

  auto base_scheduler = [&config, &scheduler_groups](const Launcher::ModuleSpec& mod,
                                                     const ProcessGroup* group) -> const LauncherScheduler::Config& {
    if (!mod.scheduler_group.empty()) {
      return *scheduler_groups.at(mod.scheduler_group);
    }

    return group != nullptr && group->scheduler ? *group->scheduler : config.scheduler;
  };

  std::unordered_map<std::string, ProcessGroup> process_groups;
  std::unordered_map<std::string, const Launcher::GroupSpec*> declared_groups;
  declared_groups.reserve(config.groups.size());

  static constexpr size_t kMaxGroupNameSize = launcher::kMaxNameSize - kLauncherGroupPrefix.size();

  for (const auto& grp : config.groups) {
    if VUNLIKELY (grp.name.empty()) {
      launcher_set_error(error_msg, "Group name cannot be empty.");
      return false;
    }

    if VUNLIKELY (grp.name.size() > kMaxGroupNameSize) {
      launcher_set_error(error_msg, "Group name '" + grp.name + "' exceeds maximum length of " +
                                        std::to_string(kMaxGroupNameSize) + " bytes.");
      return false;
    }

    if VUNLIKELY (launcher_has_reserved_prefix(grp.name)) {
      launcher_set_error(error_msg, "Group name '" + grp.name + "' cannot use reserved prefix 'group:' or 'unit:'.");
      return false;
    }

    if VUNLIKELY (!declared_groups.emplace(grp.name, &grp).second) {
      launcher_set_error(error_msg, "Duplicate group name: " + grp.name);
      return false;
    }

    if (!validate_limits(grp, "Group")) {
      return false;
    }

    if (grp.policy.limits.enabled()) {
      process_groups[grp.name].limits = &grp.policy.limits;
    }

    if (grp.scheduler.has_value()) {
      auto& grp_sched = process_groups[grp.name].scheduler;
      grp_sched = launcher_resolve_scheduler_config(config.scheduler, grp.scheduler, grp.name);

      if VUNLIKELY (grp_sched->threads < 1U || grp_sched->threads > 64U) {
        launcher_set_error(error_msg, "Group '" + grp.name + "' scheduler.threads must be in [1, 64].");
        return false;
      }

      if (!launcher_validate_scheduler_cpus(*grp_sched, error_msg)) {
        return false;
      }
    }
  }

  struct UnitMeta final {
    const std::string& name;
    const std::string& group;
    bool enabled{true};
    bool is_module{true};
    Launcher::UnitMode mode{Launcher::UnitMode::kPlugin};
    uint16_t priority{MessageLoop::kNormalPriority};
    size_t order{0};
    const std::vector<std::string>& raw_deps;
    const std::vector<std::string>& raw_after;
    std::vector<std::string> deps;
    std::vector<std::string> soft_deps;
  };

  std::vector<UnitMeta> all_units;
  all_units.reserve(config.modules.size() + config.processes.size());
  std::unordered_map<std::string, size_t> unit_index;
  std::unordered_set<std::string> known_groups;

  for (const auto& grp : config.groups) {
    known_groups.insert(grp.name);
  }

  for (const auto& mod : config.modules) {
    const Launcher::UnitMode eff_mode = filter.mode.value_or(mod.mode);

    if (!mod.group.empty()) {
      if VUNLIKELY (mod.group.size() > kMaxGroupNameSize) {
        launcher_set_error(error_msg, "Group name '" + mod.group + "' exceeds maximum length of " +
                                          std::to_string(kMaxGroupNameSize) + " bytes.");
        return false;
      }

      if VUNLIKELY (launcher_has_reserved_prefix(mod.group)) {
        launcher_set_error(error_msg, "Group name '" + mod.group + "' cannot use reserved prefix 'group:' or 'unit:'.");
        return false;
      }

      known_groups.insert(mod.group);

      auto dgit = declared_groups.find(mod.group);
      const bool grp_enabled = (dgit == declared_groups.end()) || dgit->second->enabled;

      if (mod.enabled && grp_enabled && eff_mode == Launcher::UnitMode::kProcess) {
        auto& group = process_groups[mod.group];
        ++group.enabled_count;

        if (group.first == nullptr) {
          group.first = &mod;
        }
      }
    }
  }

  for (const auto& proc : config.processes) {
    if (!proc.group.empty()) {
      if VUNLIKELY (proc.group.size() > kMaxGroupNameSize) {
        launcher_set_error(error_msg, "Group name '" + proc.group + "' exceeds maximum length of " +
                                          std::to_string(kMaxGroupNameSize) + " bytes.");
        return false;
      }

      if VUNLIKELY (launcher_has_reserved_prefix(proc.group)) {
        launcher_set_error(error_msg,
                           "Group name '" + proc.group + "' cannot use reserved prefix 'group:' or 'unit:'.");
        return false;
      }

      known_groups.insert(proc.group);
    }
  }

  for (const auto& mod : config.modules) {
    if VUNLIKELY (mod.name.empty()) {
      launcher_set_error(error_msg, "Module name cannot be empty.");
      return false;
    }

    if VUNLIKELY (mod.name.size() > launcher::kMaxNameSize) {
      launcher_set_error(error_msg, "Module name '" + mod.name + "' exceeds maximum length of " +
                                        std::to_string(launcher::kMaxNameSize) + " bytes.");
      return false;
    }

    if VUNLIKELY (launcher_has_reserved_prefix(mod.name)) {
      launcher_set_error(error_msg, "Module name '" + mod.name + "' cannot use reserved prefix 'group:' or 'unit:'.");
      return false;
    }

    if VUNLIKELY (known_groups.find(mod.name) != known_groups.end()) {
      launcher_set_error(error_msg, "Module name '" + mod.name + "' conflicts with group name '" + mod.name + "'.");
      return false;
    }

    if VUNLIKELY (mod.lib.empty()) {
      launcher_set_error(error_msg, "Module '" + mod.name + "' requires a non-empty 'lib'.");
      return false;
    }

    if VUNLIKELY (mod.priority == 0U) {
      launcher_set_error(error_msg, "Module '" + mod.name + "' priority must be >= 1.");
      return false;
    }

    const Launcher::UnitMode eff_mode = filter.mode.value_or(mod.mode);

    if (!mod.scheduler_group.empty()) {
      if VUNLIKELY (mod.scheduler.has_value()) {
        launcher_set_error(error_msg, "Module '" + mod.name + "' cannot specify both scheduler_group and scheduler.");
        return false;
      }

      if VUNLIKELY (scheduler_groups.find(mod.scheduler_group) == scheduler_groups.end()) {
        launcher_set_error(
            error_msg, "Module '" + mod.name + "' references unknown scheduler_group '" + mod.scheduler_group + "'.");
        return false;
      }
    }

    if VUNLIKELY (eff_mode == Launcher::UnitMode::kPlugin && mod.scheduler.has_value() && !mod.scheduler->dedicated) {
      launcher_set_error(error_msg, "Plugin module '" + mod.name +
                                        "' specifies a per-module scheduler table without dedicated = true.");
      return false;
    }

    const auto* group =
        eff_mode == Launcher::UnitMode::kProcess && !mod.group.empty() ? &process_groups[mod.group] : nullptr;

    if VUNLIKELY (group != nullptr && group->enabled_count > 1U && mod.scheduler && !mod.scheduler->dedicated) {
      launcher_set_error(error_msg, "Grouped module '" + mod.name + "' in group '" + mod.group +
                                        "' specifies a per-module scheduler table without dedicated = true.");
      return false;
    }

    if (!validate_limits(mod, "Module")) {
      return false;
    }

    const auto& base_sched = base_scheduler(mod, group);
    std::optional<LauncherScheduler::Config> resolved;

    if (mod.scheduler) {
      resolved = launcher_resolve_scheduler_config(base_sched, mod.scheduler, mod.name);

      if VUNLIKELY (resolved->threads < 1U || resolved->threads > 64U) {
        launcher_set_error(error_msg, "Module '" + mod.name + "' scheduler.threads must be in [1, 64].");
        return false;
      }

      if (!launcher_validate_scheduler_cpus(*resolved, error_msg)) {
        return false;
      }
    }

    const auto& eff_sched = resolved ? *resolved : base_sched;

    if VUNLIKELY (eff_sched.mode == LauncherScheduler::Mode::kDeterministic && mod.period_ms > 0U) {
      launcher_set_error(error_msg,
                         "Module '" + mod.name +
                             "' cannot set period_ms > 0 under deterministic scheduler (use scheduler.tick_ms or "
                             "step()).");
      return false;
    }

    if VUNLIKELY (eff_mode == Launcher::UnitMode::kProcess &&
                  eff_sched.mode == LauncherScheduler::Mode::kDeterministic && eff_sched.tick_ms == 0U) {
      launcher_set_error(error_msg,
                         "Process-mode module '" + mod.name +
                             "' uses deterministic scheduler with tick_ms = 0; set tick_ms > 0 for remote process "
                             "execution.");
      return false;
    }

    if VUNLIKELY (eff_mode == Launcher::UnitMode::kProcess && mod.params_json.size() >= kLauncherMaxHostSpecBytes) {
      launcher_set_error(error_msg, "Module '" + mod.name + "' params_json exceeds 4 MiB host specification limit.");
      return false;
    }

    const auto dgit = declared_groups.find(mod.group);
    const bool grp_enabled = (dgit == declared_groups.end()) || dgit->second->enabled;

    if (mod.enabled && group != nullptr && dgit == declared_groups.end()) {
      const auto* first = group->first;

      if VUNLIKELY (mod.policy.restart != first->policy.restart) {
        launcher_set_error(error_msg, "Modules '" + first->name + "' and '" + mod.name + "' in group '" + mod.group +
                                          "' declare conflicting restart policies (use [[group]] for shared policy).");
        return false;
      }
    }

    const size_t idx = all_units.size();

    if VUNLIKELY (!unit_index.emplace(mod.name, idx).second) {
      launcher_set_error(error_msg, "Duplicate unit name: " + mod.name);
      return false;
    }

    const bool eff_enabled = mod.enabled && grp_enabled;

    all_units.push_back(UnitMeta{
        mod.name, mod.group, eff_enabled, true, eff_mode, mod.priority, idx, mod.depends_on, mod.after, {}, {}});
  }

  for (const auto& proc : config.processes) {
    if VUNLIKELY (proc.name.empty()) {
      launcher_set_error(error_msg, "Process name cannot be empty.");
      return false;
    }

    if (!validate_limits(proc, "Process")) {
      return false;
    }

    if VUNLIKELY (proc.name.size() > launcher::kMaxNameSize) {
      launcher_set_error(error_msg, "Process name '" + proc.name + "' exceeds maximum length of " +
                                        std::to_string(launcher::kMaxNameSize) + " bytes.");
      return false;
    }

    if VUNLIKELY (launcher_has_reserved_prefix(proc.name)) {
      launcher_set_error(error_msg, "Process name '" + proc.name + "' cannot use reserved prefix 'group:' or 'unit:'.");
      return false;
    }

    if VUNLIKELY (known_groups.find(proc.name) != known_groups.end()) {
      launcher_set_error(error_msg, "Process name '" + proc.name + "' conflicts with group name '" + proc.name + "'.");
      return false;
    }

    if VUNLIKELY (proc.cmd.empty()) {
      launcher_set_error(error_msg, "Process '" + proc.name + "' requires a non-empty 'cmd'.");
      return false;
    }

    const size_t idx = all_units.size();

    if VUNLIKELY (!unit_index.emplace(proc.name, idx).second) {
      launcher_set_error(error_msg, "Duplicate unit name: " + proc.name);
      return false;
    }

    bool eff_enabled = proc.enabled;

    if (!proc.group.empty()) {
      auto dgit = declared_groups.find(proc.group);

      if (dgit != declared_groups.end() && !dgit->second->enabled) {
        eff_enabled = false;
      }
    }

    all_units.push_back(UnitMeta{proc.name,
                                 proc.group,
                                 eff_enabled,
                                 false,
                                 Launcher::UnitMode::kProcess,
                                 MessageLoop::kNormalPriority,
                                 idx,
                                 proc.depends_on,
                                 proc.after,
                                 {},
                                 {}});
  }

  std::unordered_map<std::string, std::vector<std::string>> group_members;

  for (const auto& u : all_units) {
    if (!u.group.empty()) {
      group_members[u.group].push_back(u.name);
    }
  }

  auto expand_group_closure = [&known_groups, &declared_groups, &group_members, &unit_index, &all_units, error_msg](
                                  const std::string& owner_label, const std::string& owner_group,
                                  const std::string& root_group, bool is_hard,
                                  std::vector<std::string>& out_targets) -> bool {
    if VUNLIKELY (known_groups.find(root_group) == known_groups.end()) {
      launcher_set_error(error_msg, owner_label + " references unknown group '" + root_group + "'.");
      return false;
    }

    if VUNLIKELY (!owner_group.empty() && owner_group == root_group) {
      launcher_set_error(error_msg, owner_label + " has a self-dependency on group '" + root_group + "'.");
      return false;
    }

    std::queue<std::string> pending_groups;
    std::unordered_set<std::string> visited_groups;
    pending_groups.push(root_group);
    visited_groups.insert(root_group);

    while (!pending_groups.empty()) {
      const std::string gname = std::move(pending_groups.front());
      pending_groups.pop();
      auto dgit = declared_groups.find(gname);

      if (is_hard && dgit != declared_groups.end() && !dgit->second->enabled) {
        std::string msg = owner_label;
        msg.append(" depends on disabled group '").append(gname).append("'.");
        launcher_set_error(error_msg, msg);
        return false;
      }

      if (dgit != declared_groups.end() && !dgit->second->enabled) {
        continue;
      }

      auto mit = group_members.find(gname);

      if (mit != group_members.end()) {
        size_t enabled_members = 0U;

        for (const auto& member : mit->second) {
          if (all_units[unit_index[member]].enabled) {
            ++enabled_members;

            if (std::find(out_targets.begin(), out_targets.end(), member) == out_targets.end()) {
              out_targets.push_back(member);
            }
          }
        }

        if VUNLIKELY (is_hard && !mit->second.empty() && enabled_members == 0U) {
          std::string msg = owner_label;
          msg.append(" depends on group '").append(gname).append("' whose members are all disabled.");
          launcher_set_error(error_msg, msg);
          return false;
        }
      }

      if (dgit == declared_groups.end()) {
        continue;
      }

      auto enqueue_dep = [&gname, &known_groups, &unit_index, &all_units, &out_targets, &visited_groups,
                          &pending_groups, error_msg](const std::string& dep_target, bool dep_is_hard) -> bool {
        std::string next_group;

        if (Helpers::has_startwith(dep_target, "group:")) {
          next_group = dep_target.substr(6);
        } else if (unit_index.find(dep_target) != unit_index.end()) {
          const auto& target_unit = all_units[unit_index[dep_target]];

          if (dep_is_hard && !target_unit.enabled) {
            std::string msg = "Group '";
            msg.append(gname).append("' depends on disabled unit '").append(dep_target).append("'.");
            launcher_set_error(error_msg, msg);
            return false;
          }

          if (target_unit.enabled &&
              std::find(out_targets.begin(), out_targets.end(), dep_target) == out_targets.end()) {
            out_targets.push_back(dep_target);
          }

          return true;
        } else if (known_groups.find(dep_target) != known_groups.end()) {
          next_group = dep_target;
        } else {
          return true;
        }

        if (!next_group.empty() && visited_groups.insert(next_group).second) {
          pending_groups.push(std::move(next_group));
        }

        return true;
      };

      for (const auto& dep : dgit->second->depends_on) {
        if (!enqueue_dep(dep, is_hard)) {
          return false;
        }
      }

      if (!is_hard) {
        for (const auto& dep : dgit->second->after) {
          if (!enqueue_dep(dep, false)) {
            return false;
          }
        }
      }
    }

    return true;
  };

  auto resolve_target = [&known_groups, &unit_index, &expand_group_closure, error_msg](
                            const std::string& owner_label, const std::string& owner_group, const std::string& target,
                            bool is_hard, std::vector<std::string>& out_targets) -> bool {
    if (Helpers::has_startwith(target, "group:")) {
      return expand_group_closure(owner_label, owner_group, target.substr(6), is_hard, out_targets);
    }

    if (unit_index.find(target) != unit_index.end()) {
      if (std::find(out_targets.begin(), out_targets.end(), target) == out_targets.end()) {
        out_targets.push_back(target);
      }

      return true;
    }

    if (known_groups.find(target) != known_groups.end()) {
      return expand_group_closure(owner_label, owner_group, target, is_hard, out_targets);
    }

    if (is_hard) {
      launcher_set_error(error_msg, owner_label + " depends on unknown unit or group '" + target + "'.");
      return false;
    }

    launcher_set_error(error_msg, owner_label + " specifies unknown 'after' unit or group '" + target + "'.");
    return false;
  };

  std::vector<LauncherDagNode> group_dag_nodes;
  group_dag_nodes.reserve(config.groups.size());

  for (size_t gi = 0; gi < config.groups.size(); ++gi) {
    const auto& grp = config.groups[gi];

    if (!grp.enabled) {
      continue;
    }

    const std::string glabel = "Group '" + grp.name + "'";
    std::vector<std::string> scratch;
    LauncherDagNode gnode;
    gnode.name = grp.name;
    gnode.order = gi;

    auto collect_group_edge = [&resolve_target, &glabel, &grp, &scratch, &unit_index, &known_groups, &declared_groups,
                               &gnode](const std::string& dep, bool is_hard) -> bool {
      if (!resolve_target(glabel, grp.name, dep, is_hard, scratch)) {
        return false;
      }

      std::string target_group;

      if (Helpers::has_startwith(dep, "group:")) {
        target_group = dep.substr(6);
      } else if (unit_index.find(dep) == unit_index.end() && known_groups.find(dep) != known_groups.end()) {
        target_group = dep;
      }

      if (!target_group.empty()) {
        auto dgit = declared_groups.find(target_group);

        if (dgit != declared_groups.end() && dgit->second->enabled) {
          if (is_hard) {
            gnode.deps.push_back(target_group);
          } else {
            gnode.soft_deps.push_back(target_group);
          }
        }
      }

      return true;
    };

    for (const auto& dep : grp.depends_on) {
      if (!collect_group_edge(dep, true)) {
        return false;
      }
    }

    for (const auto& dep : grp.after) {
      if (!collect_group_edge(dep, false)) {
        return false;
      }
    }

    group_dag_nodes.push_back(std::move(gnode));
  }

  if (!group_dag_nodes.empty()) {
    const auto gdag = launcher_compute_topological_order(group_dag_nodes, "group");

    if VUNLIKELY (!gdag.ok) {
      launcher_set_error(error_msg, "Group dependency cycle: " + gdag.error);
      return false;
    }
  }

  for (auto& u : all_units) {
    if (!u.enabled) {
      continue;
    }

    const std::string ulabel = "Unit '" + u.name + "'";

    for (const auto& dep : u.raw_deps) {
      if (!resolve_target(ulabel, u.group, dep, true, u.deps)) {
        return false;
      }

      const std::string_view gcand =
          Helpers::has_startwith(dep, "group:") ? std::string_view(dep).substr(6) : std::string_view(dep);
      auto mit = group_members.find(std::string(gcand));

      if (known_groups.find(std::string(gcand)) != known_groups.end() &&
          (mit == group_members.end() || mit->second.empty()) &&
          !resolve_target(ulabel, u.group, dep, false, u.soft_deps)) {
        return false;
      }
    }

    for (const auto& dep : u.raw_after) {
      if (!resolve_target(ulabel, u.group, dep, false, u.soft_deps)) {
        return false;
      }
    }

    if (!u.group.empty()) {
      auto dgit = declared_groups.find(u.group);

      if (dgit != declared_groups.end()) {
        const std::string glabel = "Group '" + u.group + "'";

        for (const auto& dep : dgit->second->depends_on) {
          if (!resolve_target(glabel, u.group, dep, true, u.deps)) {
            return false;
          }

          const std::string_view gcand =
              Helpers::has_startwith(dep, "group:") ? std::string_view(dep).substr(6) : std::string_view(dep);
          auto mit = group_members.find(std::string(gcand));

          if (known_groups.find(std::string(gcand)) != known_groups.end() &&
              (mit == group_members.end() || mit->second.empty()) &&
              !resolve_target(glabel, u.group, dep, false, u.soft_deps)) {
            return false;
          }
        }

        for (const auto& dep : dgit->second->after) {
          if (!resolve_target(glabel, u.group, dep, false, u.soft_deps)) {
            return false;
          }
        }
      }
    }
  }

  for (const auto& gname : filter.groups) {
    if VUNLIKELY (known_groups.find(gname) == known_groups.end()) {
      launcher_set_error(error_msg, "Filter --group references unknown group '" + gname + "'.");
      return false;
    }

    auto dgit = declared_groups.find(gname);

    if VUNLIKELY (dgit != declared_groups.end() && !dgit->second->enabled) {
      launcher_set_error(error_msg, "Filter --group references disabled group '" + gname + "'.");
      return false;
    }

    auto mit = group_members.find(gname);

    if (mit != group_members.end() && !mit->second.empty()) {
      bool any_enabled = false;

      for (const auto& member : mit->second) {
        if (all_units[unit_index[member]].enabled) {
          any_enabled = true;
          break;
        }
      }

      if VUNLIKELY (!any_enabled) {
        launcher_set_error(error_msg, "Filter --group '" + gname + "' has all members disabled.");
        return false;
      }
    }
  }

  for (const auto& name : filter.only) {
    if VUNLIKELY (unit_index.find(name) == unit_index.end()) {
      launcher_set_error(error_msg, "Filter --only references unknown unit '" + name + "'.");
      return false;
    }
  }

  for (const auto& name : filter.skip) {
    if VUNLIKELY (unit_index.find(name) == unit_index.end()) {
      launcher_set_error(error_msg, "Filter --skip references unknown unit '" + name + "'.");
      return false;
    }
  }

  std::vector<std::string> seed_only = filter.only;

  if (!filter.groups.empty()) {
    for (const auto& gname : filter.groups) {
      if (!expand_group_closure("Filter --group '" + gname + "'", "", gname, true, seed_only)) {
        return false;
      }
    }
  }

  std::unordered_set<std::string> selected;

  if (filter.only.empty() && filter.groups.empty()) {
    for (const auto& u : all_units) {
      if (u.enabled) {
        selected.insert(u.name);
      }
    }
  } else {
    std::queue<std::string> bfs;

    for (const auto& name : seed_only) {
      if (selected.insert(name).second) {
        bfs.push(name);
      }
    }

    while (!bfs.empty()) {
      const std::string cur = std::move(bfs.front());
      bfs.pop();
      const auto& meta = all_units[unit_index[cur]];

      if VUNLIKELY (!meta.enabled) {
        launcher_set_error(error_msg, "Selected unit or dependency '" + cur + "' is disabled.");
        return false;
      }

      for (const auto& dep : meta.deps) {
        if (selected.insert(dep).second) {
          bfs.push(dep);
        }
      }
    }
  }

  if (!filter.skip.empty()) {
    std::unordered_map<std::string, std::vector<std::string>> dependents;

    for (const auto& u : all_units) {
      for (const auto& dep : u.deps) {
        dependents[dep].push_back(u.name);
      }
    }

    std::queue<std::string> skip_q;
    std::unordered_set<std::string> skipped;

    for (const auto& name : filter.skip) {
      if (skipped.insert(name).second) {
        skip_q.push(name);
      }
    }

    while (!skip_q.empty()) {
      const std::string cur = std::move(skip_q.front());
      skip_q.pop();
      selected.erase(cur);

      auto dit = dependents.find(cur);

      if (dit != dependents.end()) {
        for (const auto& child : dit->second) {
          if (skipped.insert(child).second) {
            skip_q.push(child);
          }
        }
      }
    }
  }

  static constexpr size_t kMaxActiveUnits = 1024U;

  if VUNLIKELY (selected.size() > kMaxActiveUnits) {
    launcher_set_error(error_msg, "Active unit count (" + std::to_string(selected.size()) +
                                      ") exceeds protocol limit (" + std::to_string(kMaxActiveUnits) + ").");
    return false;
  }

  if (native_intra) {
    for (const auto& u : all_units) {
      if (selected.find(u.name) != selected.end() && (!u.is_module || u.mode == Launcher::UnitMode::kProcess)) {
        launcher_set_error(error_msg, "Native 'intra://' url_prefix cannot supervise cross-process unit '" + u.name +
                                          "'; use a cross-process prefix such as 'dds://' or 'shm2://'.");
        return false;
      }
    }
  }

  std::vector<LauncherDagNode> active_nodes;
  active_nodes.reserve(selected.size());

  for (auto& u : all_units) {
    if (selected.find(u.name) == selected.end()) {
      continue;
    }

    for (const auto& dep : u.deps) {
      if VUNLIKELY (selected.find(dep) == selected.end()) {
        launcher_set_error(error_msg,
                           "Active unit '" + u.name + "' depends on disabled or unknown unit '" + dep + "'.");
        return false;
      }
    }

    auto& soft = u.soft_deps;
    soft.erase(std::remove_if(soft.begin(), soft.end(),
                              [&selected](const std::string& dep) { return selected.find(dep) == selected.end(); }),
               soft.end());

    active_nodes.push_back({u.name, u.group, u.priority, u.order, std::move(u.deps), std::move(soft)});
  }

  const auto unit_dag = launcher_compute_topological_order(active_nodes, "unit");

  if (!unit_dag.ok) {
    launcher_set_error(error_msg, unit_dag.error);
    return false;
  }

  for (const size_t idx : unit_dag.topo_indices) {
    const auto& node = active_nodes[idx];
    const auto& unit = all_units[node.order];

    if (unit.is_module && unit.mode == Launcher::UnitMode::kProcess && !unit.group.empty()) {
      auto& group = process_groups[unit.group];
      ++group.active_count;

      const auto& limits = config.modules[node.order].policy.limits;

      if (group.limits == nullptr && limits.enabled()) {
        group.limits = &limits;
      }
    }
  }

  std::unordered_map<std::string, size_t> container_index;
  std::vector<LauncherDagNode> collapsed_nodes;
  collapsed_nodes.reserve(active_nodes.size());

  auto unit_container_key = [&all_units, &unit_index](const std::string& unit_name) -> std::string {
    const auto& meta = all_units[unit_index[unit_name]];

    if (meta.is_module && meta.mode == Launcher::UnitMode::kProcess && !meta.group.empty()) {
      return "group:" + meta.group;
    }

    return "unit:" + unit_name;
  };

  for (const auto& node : active_nodes) {
    const auto& unit = all_units[node.order];

    if (unit.is_module && unit.mode == Launcher::UnitMode::kProcess) {
      const auto& mod = config.modules[node.order];
      const auto* group = mod.group.empty() ? nullptr : &process_groups.at(mod.group);
      const auto* limits = group != nullptr && group->active_count > 1U ? group->limits : &mod.policy.limits;

      if (limits != nullptr && !limits->cpus.empty()) {
        const auto& base_sched = base_scheduler(mod, group);
        const auto& cpus = mod.scheduler && mod.scheduler->cpus ? *mod.scheduler->cpus : base_sched.cpus;

        for (const uint32_t cpu : cpus) {
          if VUNLIKELY (std::find(limits->cpus.begin(), limits->cpus.end(), cpu) == limits->cpus.end()) {
            launcher_set_error(error_msg, "Module '" + mod.name + "' scheduler.cpus contains CPU " +
                                              std::to_string(cpu) + " outside host limits.cpus.");
            return false;
          }
        }
      }
    }

    auto key = unit_container_key(node.name);
    const auto [it, inserted] = container_index.try_emplace(key, collapsed_nodes.size());

    if (inserted) {
      collapsed_nodes.push_back({std::move(key), {}, node.priority, node.order, {}, {}});
    }

    auto& container = collapsed_nodes[it->second];
    container.priority = std::max(container.priority, node.priority);

    for (const auto& dep : node.deps) {
      auto dep_key = unit_container_key(dep);

      if (dep_key != container.name) {
        container.deps.push_back(std::move(dep_key));
      }
    }

    for (const auto& dep : node.soft_deps) {
      auto dep_key = unit_container_key(dep);

      if (dep_key != container.name) {
        container.soft_deps.push_back(std::move(dep_key));
      }
    }
  }

  const auto collapsed_dag = launcher_compute_topological_order(collapsed_nodes, "container");

  if VUNLIKELY (!collapsed_dag.ok) {
    launcher_set_error(error_msg, "Grouping introduces an inter-group dependency cycle: " + collapsed_dag.error);
    return false;
  }

  if (out_order != nullptr) {
    out_order->clear();
    out_order->reserve(unit_dag.topo_indices.size());

    for (const size_t idx : unit_dag.topo_indices) {
      out_order->push_back(active_nodes[idx].name);
    }
  }

  if (out_container_order != nullptr) {
    out_container_order->clear();
    out_container_order->reserve(collapsed_dag.topo_indices.size());

    for (const size_t idx : collapsed_dag.topo_indices) {
      out_container_order->push_back(std::move(collapsed_nodes[idx].name));
    }
  }

  if (out_active_nodes != nullptr) {
    *out_active_nodes = std::move(active_nodes);
  }

  return true;
}

static bool scheduler_config_from_json(const nlohmann::json& obj, LauncherScheduler::Config& out,
                                       std::string* error_msg) {
  if VUNLIKELY (!obj.is_object()) {
    launcher_set_error(error_msg, "Host spec scheduler must be a JSON object.");
    return false;
  }

  out.name = obj.value("name", out.name);
  out.threads = obj.value("threads", out.threads);
  out.os_priority = obj.value("os_priority", out.os_priority);
  out.pin_workers = obj.value("pin_workers", out.pin_workers);
  out.tick_ms = obj.value("tick_ms", out.tick_ms);
  out.wheel_slots = obj.value("wheel_slots", out.wheel_slots);
  out.wheel_tick_ms = obj.value("wheel_tick_ms", out.wheel_tick_ms);

  const auto cpus = obj.find("cpus");

  if (cpus != obj.end()) {
    if VUNLIKELY (!cpus->is_array()) {
      launcher_set_error(error_msg, "Host spec scheduler.cpus must be an array of CPU IDs.");
      return false;
    }

    out.cpus.reserve(cpus->size());

    for (const auto& cpu : *cpus) {
      if VUNLIKELY (!cpu.is_number_unsigned() || cpu.get<uint64_t>() > std::numeric_limits<uint32_t>::max()) {
        launcher_set_error(error_msg, "Host spec scheduler.cpus must contain uint32 values.");
        return false;
      }

      out.cpus.push_back(cpu.get<uint32_t>());
    }
  }

  if VUNLIKELY (!launcher_parse_scheduler_mode(obj.value("mode", std::string("single")), out.mode) ||
                !launcher_parse_queue_type(obj.value("queue", std::string("normal")), out.queue) ||
                !launcher_parse_queue_strategy(obj.value("strategy", std::string("optimization")), out.strategy) ||
                !launcher_parse_os_policy(obj.value("os_policy", std::string("default")), out.os_policy)) {
    launcher_set_error(error_msg, "Invalid scheduler enum in host spec JSON.");
    return false;
  }

  return true;
}

std::string launcher_serialize_host_spec(const Launcher::Config& host_config) {
  nlohmann::json root;
  root["name"] = host_config.name;
  root["plugin_dirs"] = host_config.plugin_dirs;
  root["stop_timeout_ms"] = host_config.stop_timeout_ms;
  root["start_timeout_ms"] = host_config.start_timeout_ms;
  root["scheduler"] = host_config.scheduler;

  if (!host_config.scheduler_groups.empty()) {
    root["scheduler_groups"] = host_config.scheduler_groups;
  }

  nlohmann::json mods = nlohmann::json::array();

  for (const auto& mod : host_config.modules) {
    nlohmann::json m;
    m["name"] = mod.name;
    m["lib"] = mod.lib;
    m["class"] = mod.class_name;
    m["group"] = mod.group;
    m["required"] = mod.required;
    m["priority"] = mod.priority;
    m["period_ms"] = mod.period_ms;
    m["delay_ms"] = mod.delay_ms;
    m["stop_timeout_ms"] = mod.policy.stop_timeout_ms;
    m["start_timeout_ms"] = mod.policy.start_timeout_ms;
    m["watchdog_ms"] = mod.policy.watchdog_ms;
    m["depends_on"] = mod.depends_on;
    m["after"] = mod.after;
    m["params_json"] = mod.params_json;
    m["remaps"] = mod.remaps;

    if (!mod.scheduler_group.empty()) {
      m["scheduler_group"] = mod.scheduler_group;
    } else if (mod.scheduler.has_value() && mod.scheduler->dedicated) {
      const LauncherScheduler::Config eff =
          launcher_resolve_scheduler_config(host_config.scheduler, mod.scheduler, mod.name);
      nlohmann::json s = eff;
      s["dedicated"] = true;
      m["scheduler"] = std::move(s);
    }

    mods.push_back(std::move(m));
  }

  root["modules"] = std::move(mods);
  return root.dump();
}

bool launcher_deserialize_host_spec(std::string_view json_text, Launcher::Config& out_config, std::string* error_msg) {
  out_config = Launcher::Config{};
  out_config.proxy.enabled = false;

  try {
    const nlohmann::json root = nlohmann::json::parse(json_text);

    if VUNLIKELY (!root.is_object()) {
      launcher_set_error(error_msg, "Host spec root must be a JSON object.");
      return false;
    }

    out_config.name = root.value("name", std::string("vlink-launcher-host"));
    out_config.stop_timeout_ms = root.value("stop_timeout_ms", 3000U);
    out_config.start_timeout_ms = root.value("start_timeout_ms", 10000U);

    if (root.contains("plugin_dirs") && root["plugin_dirs"].is_array()) {
      for (const auto& dir : root["plugin_dirs"]) {
        if (dir.is_string()) {
          out_config.plugin_dirs.push_back(dir.get<std::string>());
        }
      }
    }

    if (root.contains("scheduler") && !scheduler_config_from_json(root["scheduler"], out_config.scheduler, error_msg)) {
      return false;
    }

    const auto groups = root.find("scheduler_groups");

    if (groups != root.end()) {
      if VUNLIKELY (!groups->is_array()) {
        launcher_set_error(error_msg, "Host spec scheduler_groups must be an array.");
        return false;
      }

      out_config.scheduler_groups.reserve(groups->size());

      for (const auto& group : *groups) {
        if VUNLIKELY (!group.contains("name")) {
          launcher_set_error(error_msg, "Host spec scheduler group requires a name.");
          return false;
        }

        if (!scheduler_config_from_json(group, out_config.scheduler_groups.emplace_back(), error_msg)) {
          return false;
        }
      }
    }

    if VUNLIKELY (!root.contains("modules") || !root["modules"].is_array()) {
      launcher_set_error(error_msg, "Host spec requires 'modules' array.");
      return false;
    }

    for (const auto& item : root["modules"]) {
      if (!item.is_object()) {
        continue;
      }

      Launcher::ModuleSpec spec;
      spec.mode = Launcher::UnitMode::kPlugin;
      spec.name = item.value("name", std::string{});
      spec.lib = item.value("lib", std::string{});
      spec.class_name = item.value("class", std::string{});
      spec.group = item.value("group", std::string{});
      spec.scheduler_group = item.value("scheduler_group", std::string{});
      spec.required = item.value("required", false);
      spec.priority = item.value("priority", static_cast<uint16_t>(MessageLoop::kNormalPriority));
      spec.period_ms = item.value("period_ms", 0U);
      spec.delay_ms = item.value("delay_ms", 0U);
      spec.policy.stop_timeout_ms = item.value("stop_timeout_ms", 0U);
      spec.policy.start_timeout_ms = item.value("start_timeout_ms", 0U);
      spec.policy.watchdog_ms = item.value("watchdog_ms", 0U);
      spec.params_json = item.value("params_json", std::string("{}"));

      if (item.contains("depends_on") && item["depends_on"].is_array()) {
        for (const auto& dep : item["depends_on"]) {
          if (dep.is_string()) {
            spec.depends_on.push_back(dep.get<std::string>());
          }
        }
      }

      if (item.contains("after") && item["after"].is_array()) {
        for (const auto& dep : item["after"]) {
          if (dep.is_string()) {
            spec.after.push_back(dep.get<std::string>());
          }
        }
      }

      if (item.contains("remaps") && item["remaps"].is_object()) {
        for (auto it = item["remaps"].begin(); it != item["remaps"].end(); ++it) {
          if (it.value().is_string()) {
            spec.remaps.emplace(it.key(), it.value().get<std::string>());
          }
        }
      }

      if (item.contains("scheduler") && item["scheduler"].is_object()) {
        LauncherScheduler::Config dedicated_cfg;

        if (!scheduler_config_from_json(item["scheduler"], dedicated_cfg, error_msg)) {
          return false;
        }

        Launcher::SchedulerOverride ov;
        ov.dedicated = true;
        ov.mode = dedicated_cfg.mode;
        ov.queue = dedicated_cfg.queue;
        ov.strategy = dedicated_cfg.strategy;
        ov.threads = dedicated_cfg.threads;
        ov.os_policy = dedicated_cfg.os_policy;
        ov.os_priority = dedicated_cfg.os_priority;
        ov.cpus = std::move(dedicated_cfg.cpus);
        ov.pin_workers = dedicated_cfg.pin_workers;
        ov.tick_ms = dedicated_cfg.tick_ms;
        ov.wheel_slots = dedicated_cfg.wheel_slots;
        ov.wheel_tick_ms = dedicated_cfg.wheel_tick_ms;
        spec.scheduler = std::move(ov);
      }

      out_config.modules.push_back(std::move(spec));
    }

    return true;
  } catch (const std::exception& ex) {
    out_config = Launcher::Config{};
    launcher_set_error(error_msg, std::string("Host spec JSON error: ") + ex.what());
    return false;
  }
}

}  // namespace vlink
