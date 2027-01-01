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

#include <vlink/external/launcher/launcher.h>
//
#include <vlink/base/helpers.h>
#include <vlink/base/utils.h>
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
#include <set>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

#ifdef _WIN32
#include <Windows.h>
#undef min
#undef max
#endif

#include "./launcher_internal.h"

namespace vlink {

static bool manifest_error(std::string* error_msg, const toml::node& node, std::string_view reason) {
  if (error_msg != nullptr) {
    const auto& src = node.source();
    error_msg->assign(src.path ? std::string_view(*src.path) : "TOML");
    error_msg->append(":").append(std::to_string(src.begin.line)).append(": ").append(reason);
  }

  return false;
}

template <size_t N, size_t M = 0>
static bool check_allowed_keys(const toml::table& tbl, const std::array<std::string_view, N>& allowed,
                               const std::string& scope, std::string* error_msg,
                               const std::array<std::string_view, M>& common = {}) {
  for (const auto& entry : tbl) {
    const std::string_view key = entry.first.str();

    if VUNLIKELY (std::find(allowed.begin(), allowed.end(), key) == allowed.end() &&
                  std::find(common.begin(), common.end(), key) == common.end()) {
      return manifest_error(error_msg, entry.second, "Unknown key '" + std::string(key) + "' in " + scope + ".");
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
    return manifest_error(error_msg, *node, "Field '" + scope + "." + key + "' must be an integer.");
  }

  const int64_t val = node->as_integer()->get();

  if constexpr (std::is_unsigned_v<IntT>) {
    if VUNLIKELY (val < 0 || static_cast<uint64_t>(val) > static_cast<uint64_t>(std::numeric_limits<IntT>::max())) {
      return manifest_error(error_msg, *node, "Field '" + scope + "." + key + "' out of range.");
    }
  } else {
    if VUNLIKELY (val < static_cast<int64_t>(std::numeric_limits<IntT>::min()) ||
                  val > static_cast<int64_t>(std::numeric_limits<IntT>::max())) {
      return manifest_error(error_msg, *node, "Field '" + scope + "." + key + "' out of range.");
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

  return manifest_error(error_msg, *node, "Field '" + scope + "." + key + "' must be a number.");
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
    return manifest_error(error_msg, *node, "Field '" + scope + "." + key + "' must be a boolean.");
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
    return manifest_error(error_msg, *node, "Field '" + scope + "." + key + "' must be a string.");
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
    return manifest_error(error_msg, *node, "Field '" + scope + "." + key + "' must be an array of strings.");
  }

  const auto* arr = node->as_array();
  out.clear();
  out.reserve(arr->size());

  for (size_t i = 0; i < arr->size(); ++i) {
    const auto& elem = (*arr)[i];

    if VUNLIKELY (!elem.is_string()) {
      return manifest_error(error_msg, elem,
                            "Element " + std::to_string(i) + " of '" + scope + "." + key + "' must be a string.");
    }

    out.push_back(elem.as_string()->get());
  }

  return true;
}

template <typename MapT>
static bool parse_string_map_field(const toml::table& tbl, const char* key, const std::string& scope, MapT& out,
                                   std::string* error_msg) {
  const toml::node* node = tbl.get(key);

  if (node == nullptr) {
    return true;
  }

  if VUNLIKELY (!node->is_table()) {
    return manifest_error(error_msg, *node, "Field '" + scope + "." + key + "' must be a table of strings.");
  }

  const auto* sub = node->as_table();

  for (const auto& kv : *sub) {
    if VUNLIKELY (!kv.second.is_string()) {
      return manifest_error(error_msg, kv.second,
                            "Field '" + scope + "." + key + "." + std::string(kv.first.str()) + "' must be a string.");
    }

    out[std::string(kv.first.str())] = kv.second.as_string()->get();
  }

  return true;
}

static void erase_env_key(toml::table& env, std::string_view name) {
#ifdef _WIN32
  const auto key = Helpers::string_to_wstring(std::string(name));

  for (auto it = env.begin(); it != env.end();) {
    const auto other = Helpers::string_to_wstring(std::string(it->first.str()));

    if (::CompareStringOrdinal(key.c_str(), -1, other.c_str(), -1, TRUE) == CSTR_EQUAL) {
      it = env.erase(it);
    } else {
      ++it;
    }
  }
#else
  env.erase(name);
#endif
}

static void merge_table(toml::table& dst, toml::table& src) {
  for (auto&& [key, value] : src) {
    auto* table = dst.get_as<toml::table>(key.str());

    if (table != nullptr && value.is_table()) {
      merge_table(*table, *value.as_table());
    } else {
      dst.insert_or_assign(key, std::move(value));
    }
  }
}

static void merge_manifest(toml::table& dst, toml::table& layer, bool overlay) {
  if (dst.empty()) {
    dst = std::move(layer);
    return;
  }

  for (const auto* key : {"scheduler_group", "group", "module", "process"}) {
    auto* items = dst.get_as<toml::array>(key);
    auto* incoming = layer.get_as<toml::array>(key);

    if (items == nullptr || incoming == nullptr) {
      continue;
    }

    std::unordered_map<std::string_view, toml::table*> by_name;

    if (overlay) {
      by_name.reserve(items->size());

      for (auto& item : *items) {
        const auto name = (*item.as_table())["name"].value_or(std::string_view{});

        if (!name.empty()) {
          by_name.emplace(name, item.as_table());
        }
      }
    }

    for (auto& item : *incoming) {
      const auto it = overlay ? by_name.find((*item.as_table())["name"].value_or(std::string_view{})) : by_name.end();

      if (it == by_name.end()) {
        items->push_back(std::move(item));
      } else {
        auto* target = it->second;
        by_name.erase(it);

        auto& changes = *item.as_table();

        if (changes.contains("when")) {
          target->erase("when");
        }

#ifdef _WIN32
        auto* env = target->get_as<toml::table>("env");
        const auto* overrides = changes.get_as<toml::table>("env");

        if (env && overrides) {
          for (const auto& entry : *overrides) {
            erase_env_key(*env, entry.first.str());
          }
        }
#endif

        merge_table(*target, changes);
      }
    }

    layer.erase(key);
  }

  merge_table(dst, layer);
}

static bool expand_string(toml::value<std::string>& str, const std::filesystem::path& base, bool active,
                          std::string* error_msg) {
  auto& text = str.get();
  auto pos = text.find("${");

  if (pos == std::string::npos) {
    return true;
  }

  const auto& src = str.source();
  std::string out;
  out.reserve(text.size());
  size_t start = 0U;

  for (; pos != std::string::npos; pos = text.find("${", start)) {
    out.append(text, start, pos - start);

    if (pos > start && text[pos - 1U] == '$') {
      start = pos + 1U;
      continue;
    }

    size_t depth = 1U;
    size_t bracket_depth = 0U;
    size_t end = std::string::npos;
    bool in_quote = false;
    bool escaped = false;

    for (size_t i = pos + 2U; i < text.size(); ++i) {
      if (text[i] == '$' && i + 1U < text.size() && text[i + 1U] == '{') {
        return manifest_error(error_msg, str, "Nested variable references are not supported");
      }

      if (in_quote) {
        if (escaped) {
          escaped = false;
        } else if (text[i] == '\\') {
          escaped = true;
        } else if (text[i] == '"') {
          in_quote = false;
        }

        continue;
      }

      if ((depth > 1U || bracket_depth > 0U) && text[i] == '"') {
        const char prev = text[text.find_last_not_of(" \t\r\n", i - 1U)];
        in_quote = prev == '{' || prev == '[' || prev == ':' || prev == ',';
      } else if (text[i] == '[') {
        ++bracket_depth;
      } else if (text[i] == ']' && bracket_depth > 0U) {
        --bracket_depth;
      } else if (text[i] == '{') {
        ++depth;
      } else if (text[i] == '}') {
        --depth;

        if (depth == 0U) {
          end = i;
          break;
        }
      }
    }

    if (end == std::string::npos) {
      return manifest_error(error_msg, str, "Unclosed variable reference");
    }

    const auto expr = std::string_view(text).substr(pos + 2U, end - pos - 2U);
    start = end + 1U;

    if (expr == "this_dir") {
      const auto dir = src.path ? Helpers::path_to_string(launcher_utf8_path(*src.path).parent_path())
                                : Helpers::path_to_string(base);
      out += dir;

      if (!dir.empty() && (dir.back() == '/' || dir.back() == '\\') && text[start] == '/') {
        ++start;
      }

      continue;
    }

    const auto sep = expr.find(":-");
    const std::string name(expr.substr(0U, sep));

    if (name.empty()) {
      return manifest_error(error_msg, str, "Empty environment variable name");
    }

    const auto value = Utils::get_env(name);

    if (!value.empty()) {
      out += value;
    } else if (sep != std::string_view::npos) {
      out += expr.substr(sep + 2U);
    } else if (!active) {
      out.append(text, pos, start - pos);
    } else {
      return manifest_error(error_msg, str, "Missing environment variable '" + name + "'");
    }
  }

  out.append(text, start);

  if VUNLIKELY (!Helpers::is_valid_utf8(reinterpret_cast<const uint8_t*>(out.data()), out.size())) {
    return manifest_error(error_msg, str, "Invalid UTF-8 after variable expansion");
  }

  text = std::move(out);
  return true;
}

static bool expand_value(toml::node& node, const std::filesystem::path& base, std::string* error_msg,
                         bool active = true) {
  if (node.is_string()) {
    return expand_string(*node.as_string(), base, active, error_msg);
  }

  if (node.is_array()) {
    for (auto& item : *node.as_array()) {
      if (!expand_value(item, base, error_msg, active)) {
        return false;
      }
    }
  } else if (node.is_table()) {
    for (auto&& [key, value] : *node.as_table()) {
      if (!expand_value(value, base, error_msg, active)) {
        return false;
      }
    }
  }

  return true;
}

static bool resolve_manifest(toml::table& root, const std::filesystem::path& base,
                             const std::vector<std::string>& inherited_env, std::optional<bool> proxy_enabled,
                             std::string* error_msg) {
  for (const auto* key : {"launcher", "proxy", "scheduler"}) {
    auto* value = root.get(key);

    if (value == nullptr) {
      continue;
    }

    bool section_active = true;

    if (std::string_view(key) == "proxy" && value->is_table()) {
      if (proxy_enabled.has_value()) {
        section_active = *proxy_enabled;
      } else {
        const auto* enabled = value->as_table()->get("enabled");

        if (enabled != nullptr && enabled->is_boolean()) {
          section_active = enabled->as_boolean()->get();
        } else {
          section_active = launcher_parse_bool_str(Utils::get_env("VLINK_LAUNCHER_PROXY")).value_or(true);
        }
      }
    }

    if (!expand_value(*value, base, error_msg, section_active)) {
      return false;
    }
  }

  std::unordered_set<std::string_view> disabled_groups;

  for (const auto* key : {"group", "module", "process", "scheduler_group"}) {
    auto* items = root.get_as<toml::array>(key);

    if (items == nullptr) {
      continue;
    }

    for (auto& item : *items) {
      auto& tbl = *item.as_table();
      auto* condition = std::string_view(key) == "scheduler_group" ? nullptr : tbl.get("when");

      if (condition != nullptr) {
        if (!condition->is_table()) {
          return manifest_error(error_msg, *condition,
                                std::string(key) + ".when must be a table of environment matches.");
        }

        bool matches = true;

        for (const auto& [var, expected] : *condition->as_table()) {
          if (!expected.is_string() || expected.as_string()->get().empty()) {
            return manifest_error(error_msg, expected, std::string(key) + ".when values must be non-empty strings.");
          }

          if (Utils::get_env(std::string(var.str())) != expected.as_string()->get()) {
            matches = false;
          }
        }

        if (!matches && (!tbl.contains("enabled") || tbl["enabled"].is_boolean())) {
          tbl.insert_or_assign("enabled", false);
        }

        tbl.erase("when");
      }

      const bool enabled = tbl["enabled"].value_or(true);
      auto* group = tbl.get("group");

      if (group != nullptr && !expand_value(*group, base, error_msg, enabled)) {
        return false;
      }

      if (!enabled && std::string_view(key) == "group") {
        disabled_groups.emplace(tbl["name"].value_or(std::string_view{}));
      }

      const auto group_name = tbl["group"].value_or(std::string_view{});
      const bool active = enabled && (group_name.empty() || disabled_groups.count(group_name) == 0U);

      auto* env = std::string_view(key) == "process" ? tbl.get_as<toml::table>("env") : nullptr;

      if (env != nullptr) {
        for (const auto& name : inherited_env) {
          erase_env_key(*env, name);
        }
      }

      for (auto&& [field, value] : tbl) {
        if (field != "name" && field != "group" && !expand_value(value, base, error_msg, active)) {
          return false;
        }
      }
    }
  }

  return true;
}

// ManifestReader
struct ManifestReader final {
  struct Layer final {
    toml::table root;
    std::set<std::filesystem::path> files;
  };

  std::string* error_msg{nullptr};
  std::vector<std::filesystem::path> stack;
  size_t remaining_bytes{16U * 1024U * 1024U};
  std::array<char, 8192> buffer{};

  explicit ManifestReader(std::string* err) : error_msg(err) {}

  bool account_bytes(size_t size, const std::filesystem::path& file) {
    if (size > remaining_bytes) {
      launcher_set_error(error_msg, "TOML manifests exceed the 16 MiB total limit" +
                                        (file.empty() ? std::string{} : ": " + Helpers::path_to_string(file)));
      return false;
    }

    remaining_bytes -= size;
    return true;
  }

  bool read(const std::filesystem::path& file, Layer& out) {
    std::error_code ec;
    auto path = std::filesystem::canonical(file, ec);

    if (ec) {
      path = file;
    }

    if (std::filesystem::is_directory(path, ec)) {
      launcher_set_error(error_msg, "TOML manifest path is a directory: " + Helpers::path_to_string(file));
      return false;
    }

    if (std::find(stack.begin(), stack.end(), path) != stack.end()) {
      launcher_set_error(error_msg, "TOML include/overlay cycle at " + Helpers::path_to_string(path));
      return false;
    }

    if (!out.files.insert(path).second) {
      return true;
    }

    static constexpr size_t kMaxManifestDepth = 64U;

    if (stack.size() >= kMaxManifestDepth) {
      launcher_set_error(error_msg, "TOML include/overlay depth exceeds " + std::to_string(kMaxManifestDepth) +
                                        " files at " + Helpers::path_to_string(path));
      return false;
    }

    std::ifstream input(path, std::ios::binary);

    if (!input.is_open()) {
      launcher_set_error(error_msg, "Failed to open TOML manifest: " + Helpers::path_to_string(file));
      return false;
    }

    std::string content;

    while (input) {
      input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
      const auto size = static_cast<size_t>(input.gcount());

      if (!account_bytes(size, file)) {
        return false;
      }

      content.append(buffer.data(), size);
    }

    if (input.bad()) {
      launcher_set_error(error_msg, "Failed to read TOML manifest: " + Helpers::path_to_string(file));
      return false;
    }

    input.close();
    stack.push_back(path);
    const bool ok = parse(content, path.parent_path(), out);
    stack.pop_back();
    return ok;
  }

  bool apply_overlay(const std::filesystem::path& path, toml::table& root) {
    Layer layer;

    if (!read(path, layer)) {
      return false;
    }

    merge_manifest(root, layer.root, true);
    return true;
  }

  bool parse(std::string_view content, const std::filesystem::path& base, Layer& out) {
    toml::table layer;
    const auto source = stack.empty() ? std::string{} : Helpers::path_to_string(stack.back());

    try {
      layer = toml::parse(content, source);
    } catch (const toml::parse_error& err) {
      const auto& pos = err.source().begin;
      launcher_set_error(error_msg, "TOML parse error " + source + " (line " + std::to_string(pos.line) + ", col " +
                                        std::to_string(pos.column) + "): " + std::string(err.description()));
      return false;
    }

    for (const auto* key : {"scheduler_group", "group", "module", "process"}) {
      auto* items = layer.get(key);

      if (items == nullptr) {
        continue;
      }

      if (!items->is_array() || (!items->as_array()->empty() && !items->is_array_of_tables())) {
        return manifest_error(error_msg, *items, "[[" + std::string(key) + "]] must be an array of tables.");
      }

      for (auto& item : *items->as_array()) {
        auto* name = item.as_table()->get("name");

        if (name != nullptr && !expand_value(*name, base, error_msg)) {
          return false;
        }
      }
    }

    std::vector<std::string> includes;
    std::vector<std::string> overlays;

    for (const auto* key : {"include", "overlay"}) {
      auto* files = layer.get(key);

      if (files == nullptr) {
        continue;
      }

      auto& paths = std::string_view(key) == "include" ? includes : overlays;

      if (!expand_value(*files, base, error_msg) || !parse_string_array_field(layer, key, "root", paths, error_msg)) {
        return false;
      }

      layer.erase(key);
    }

    for (const auto& file : includes) {
      if (!read(base / launcher_utf8_path(file), out)) {
        return false;
      }
    }

    merge_manifest(out.root, layer, false);

    for (const auto& file : overlays) {
      if (!apply_overlay(base / launcher_utf8_path(file), out.root)) {
        return false;
      }
    }

    return true;
  }
};

static bool toml_node_to_json(const toml::node& node, const std::string& key_path, nlohmann::ordered_json& out,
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
      return manifest_error(error_msg, node, "Non-finite floating-point value (NaN/Inf) at '" + key_path + "'.");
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
    nlohmann::ordered_json jarr = nlohmann::ordered_json::array();

    for (size_t i = 0; i < arr->size(); ++i) {
      nlohmann::ordered_json elem_json;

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
    nlohmann::ordered_json jobj = nlohmann::ordered_json::object();

    for (const auto& kv : *tbl) {
      nlohmann::ordered_json val_json;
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

  return manifest_error(error_msg, node, "Unsupported TOML value type (date/time) at '" + key_path + "'.");
}

static bool parse_cpus(const toml::node& node, const std::string& scope, std::vector<uint32_t>& out,
                       std::string* error_msg) {
  const auto* arr = node.as_array();

  if VUNLIKELY (arr == nullptr) {
    return manifest_error(error_msg, node, "Field '" + scope + ".cpus' must be an array of CPU IDs.");
  }

  out.clear();
  out.reserve(arr->size());

  for (size_t i = 0; i < arr->size(); ++i) {
    const auto cpu = (*arr)[i].value_exact<int64_t>();

    if VUNLIKELY (!cpu || *cpu < 0 || *cpu > std::numeric_limits<uint32_t>::max()) {
      return manifest_error(error_msg, (*arr)[i],
                            "Element " + std::to_string(i) + " of '" + scope + ".cpus' must be a uint32.");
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

  out.dedicated = allow_dedicated;

  if (allow_dedicated && !parse_bool_field(tbl, "dedicated", scope, out.dedicated, present, error_msg)) {
    return false;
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
    out.wheel_slots = u32;
  }

  if (!parse_integer_field(tbl, "wheel_tick_ms", scope, u32, present, error_msg)) {
    return false;
  }

  if (present) {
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
      return manifest_error(error_msg, *limits_node, scope + ".limits must be a table.");
    }

    if (!parse_resource_limit_table(*limits_node->as_table(), scope + ".limits", out.limits, error_msg)) {
      return false;
    }
  }

  return true;
}

static bool decode_manifest(const toml::table& root, Launcher::Config& out_config, std::string* error_msg) {
  launcher_apply_env_defaults(out_config);

  static constexpr std::array<std::string_view, 7> kTopAllowed = {"launcher", "proxy",  "scheduler", "scheduler_group",
                                                                  "group",    "module", "process"};

  if (!check_allowed_keys(root, kTopAllowed, "root", error_msg)) {
    return false;
  }

  std::unordered_map<std::string, std::string> shared_remaps;
  const toml::node* launcher_node = root.get("launcher");

  if (launcher_node != nullptr) {
    if VUNLIKELY (!launcher_node->is_table()) {
      return manifest_error(error_msg, *launcher_node, "[launcher] must be a table.");
    }

    static constexpr std::array<std::string_view, 18> kLauncherAllowed = {
        "name",         "plugin_dirs", "stop_timeout_ms", "start_timeout_ms", "url_prefix",   "announce_url",
        "status_url",   "control_url", "notify_url",      "domain_id",        "native_mode",  "security",
        "security_key", "allow_ip",    "peer_ip",         "remaps",           "start_groups", "log_center_url"};
    const auto& tbl = *launcher_node->as_table();

    if (!check_allowed_keys(tbl, kLauncherAllowed, "[launcher]", error_msg)) {
      return false;
    }

    bool present = false;

    if (!parse_string_field(tbl, "name", "[launcher]", out_config.name, present, error_msg)) {
      return false;
    }

    if VUNLIKELY (present && out_config.name.empty()) {
      launcher_set_error(error_msg, "[launcher].name must not be empty.");
      return false;
    }

    if (!parse_string_array_field(tbl, "plugin_dirs", "[launcher]", out_config.plugin_dirs, error_msg) ||
        !parse_string_map_field(tbl, "start_groups", "[launcher]", out_config.start_groups, error_msg) ||
        !parse_string_map_field(tbl, "remaps", "[launcher]", shared_remaps, error_msg)) {
      return false;
    }

    if (!parse_integer_field(tbl, "stop_timeout_ms", "[launcher]", out_config.stop_timeout_ms, present, error_msg) ||
        !parse_integer_field(tbl, "start_timeout_ms", "[launcher]", out_config.start_timeout_ms, present, error_msg) ||
        !parse_string_field(tbl, "log_center_url", "[launcher]", out_config.log_center_url, present, error_msg) ||
        !parse_string_field(tbl, "url_prefix", "[launcher]", out_config.transport.url_prefix, present, error_msg) ||
        !parse_string_field(tbl, "announce_url", "[launcher]", out_config.transport.announce_url, present, error_msg) ||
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
      return manifest_error(error_msg, *proxy_node, "[proxy] must be a table.");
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
        return manifest_error(error_msg, *bridge_node, "[proxy.bridge] must be a table.");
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
      return manifest_error(error_msg, *sched_node, "[scheduler] must be a table.");
    }

    if (!parse_scheduler(*sched_node->as_table(), "[scheduler]", false, out_config.scheduler)) {
      return false;
    }
  }

  const auto* sched_groups_node = root.get("scheduler_group");

  if (sched_groups_node != nullptr) {
    const auto* arr = sched_groups_node->as_array();
    out_config.scheduler_groups.reserve(arr->size());

    for (size_t i = 0; i < arr->size(); ++i) {
      const std::string scope = "scheduler_group[" + std::to_string(i) + "]";

      if (!parse_scheduler(*arr->get(i)->as_table(), scope, true, out_config.scheduler_groups.emplace_back())) {
        return false;
      }
    }
  }

  static constexpr std::array<std::string_view, 13> kUnitKeys = {
      "name",    "enabled",          "required",     "delay_ms",        "depends_on",       "after",
      "restart", "restart_delay_ms", "max_restarts", "stop_timeout_ms", "start_timeout_ms", "watchdog_ms",
      "limits"};
  std::unordered_map<std::string_view, const Launcher::GroupSpec*> group_index;

  auto parse_unit = [&group_index, error_msg](const toml::table& tbl, const std::string& scope, auto& spec) {
    bool present = false;

    if constexpr (!std::is_same_v<std::decay_t<decltype(spec)>, Launcher::GroupSpec>) {
      if (!parse_string_field(tbl, "group", scope, spec.group, present, error_msg)) {
        return false;
      }

      const auto it = group_index.find(spec.group);

      if (it != group_index.end()) {
        const auto& group = *it->second;
        spec.policy = group.policy;
        spec.required = group.required;
        spec.delay_ms = group.delay_ms;
      }
    }

    return parse_string_field(tbl, "name", scope, spec.name, present, error_msg) &&
           parse_bool_field(tbl, "enabled", scope, spec.enabled, present, error_msg) &&
           parse_bool_field(tbl, "required", scope, spec.required, present, error_msg) &&
           parse_integer_field(tbl, "delay_ms", scope, spec.delay_ms, present, error_msg) &&
           parse_string_array_field(tbl, "depends_on", scope, spec.depends_on, error_msg) &&
           parse_string_array_field(tbl, "after", scope, spec.after, error_msg) &&
           parse_process_policy_fields(tbl, scope, spec.policy, error_msg);
  };

  const toml::node* groups_node = root.get("group");

  if (groups_node != nullptr) {
    static constexpr std::array<std::string_view, 3> kGroupKeys = {"autostart", "colocate", "scheduler"};
    const auto* arr = groups_node->as_array();
    out_config.groups.reserve(arr->size());

    for (size_t i = 0; i < arr->size(); ++i) {
      const auto& tbl = *arr->get(i)->as_table();
      const std::string scope = "group[" + std::to_string(i) + "]";

      if (!check_allowed_keys(tbl, kGroupKeys, scope, error_msg, kUnitKeys)) {
        return false;
      }

      Launcher::GroupSpec gspec;
      bool present = false;

      if (!parse_unit(tbl, scope, gspec) ||
          !parse_bool_field(tbl, "autostart", scope, gspec.autostart, present, error_msg) ||
          !parse_bool_field(tbl, "colocate", scope, gspec.colocate, present, error_msg)) {
        return false;
      }

      if VUNLIKELY (gspec.name.empty()) {
        launcher_set_error(error_msg, scope + ".name cannot be empty.");
        return false;
      }

      const toml::node* grp_sched_node = tbl.get("scheduler");

      if (grp_sched_node != nullptr) {
        if VUNLIKELY (!grp_sched_node->is_table()) {
          return manifest_error(error_msg, *grp_sched_node, scope + ".scheduler must be a table.");
        }

        Launcher::SchedulerOverride ov;

        if (!parse_scheduler_override_table(*grp_sched_node->as_table(), scope + ".scheduler", false, false, ov,
                                            error_msg)) {
          return false;
        }

        gspec.scheduler = std::move(ov);
      }

      const auto& group = out_config.groups.emplace_back(std::move(gspec));

      if VUNLIKELY (!group_index.emplace(group.name, &group).second) {
        launcher_set_error(error_msg, "Duplicate group name: " + group.name);
        return false;
      }
    }
  }

  const toml::node* modules_node = root.get("module");

  if (modules_node != nullptr) {
    static constexpr std::array<std::string_view, 11> kModKeys = {
        "lib",       "class",           "mode",      "process_name", "group", "priority",
        "period_ms", "scheduler_group", "scheduler", "params",       "remaps"};
    const auto* arr = modules_node->as_array();
    out_config.modules.reserve(arr->size());

    for (size_t i = 0; i < arr->size(); ++i) {
      const auto& tbl = *arr->get(i)->as_table();
      const std::string scope = "module[" + std::to_string(i) + "]";

      if (!check_allowed_keys(tbl, kModKeys, scope, error_msg, kUnitKeys)) {
        return false;
      }

      Launcher::ModuleSpec spec;
      bool present = false;

      if (!parse_unit(tbl, scope, spec) || !parse_string_field(tbl, "lib", scope, spec.lib, present, error_msg) ||
          !parse_string_field(tbl, "class", scope, spec.class_name, present, error_msg) ||
          !parse_string_field(tbl, "process_name", scope, spec.process_name, present, error_msg)) {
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

      if (!parse_integer_field(tbl, "period_ms", scope, spec.period_ms, present, error_msg) ||
          !parse_string_field(tbl, "scheduler_group", scope, spec.scheduler_group, present, error_msg)) {
        return false;
      }

      if VUNLIKELY (present && spec.scheduler_group.empty()) {
        launcher_set_error(error_msg, scope + ".scheduler_group must be a non-empty string.");
        return false;
      }

      const toml::node* mod_sched_node = tbl.get("scheduler");

      if (mod_sched_node != nullptr) {
        if VUNLIKELY (!mod_sched_node->is_table()) {
          return manifest_error(error_msg, *mod_sched_node, scope + ".scheduler must be a table.");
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
          return manifest_error(error_msg, *params_node, scope + ".params must be a table.");
        }

        nlohmann::ordered_json params_json;

        if (!toml_node_to_json(*params_node, scope + ".params", params_json, error_msg)) {
          return false;
        }

        spec.params_json = params_json.dump();
      }

      if (!parse_string_map_field(tbl, "remaps", scope, spec.remaps, error_msg)) {
        return false;
      }

      if (spec.enabled && !shared_remaps.empty()) {
        const auto group = group_index.find(spec.group);

        if (group == group_index.end() || group->second->enabled) {
          for (const auto& [source, target] : shared_remaps) {
            spec.remaps.try_emplace(source, target);
          }
        }
      }

      out_config.modules.push_back(std::move(spec));
    }
  }

  const toml::node* processes_node = root.get("process");

  if (processes_node != nullptr) {
    static constexpr std::array<std::string_view, 6> kProcKeys = {"cmd", "args", "cwd", "group", "env", "notify_ready"};
    const auto* arr = processes_node->as_array();
    out_config.processes.reserve(arr->size());

    for (size_t i = 0; i < arr->size(); ++i) {
      const auto& tbl = *arr->get(i)->as_table();
      const std::string scope = "process[" + std::to_string(i) + "]";

      if (!check_allowed_keys(tbl, kProcKeys, scope, error_msg, kUnitKeys)) {
        return false;
      }

      Launcher::ProcessSpec spec;
      bool present = false;

      if (!parse_unit(tbl, scope, spec) || !parse_string_field(tbl, "cmd", scope, spec.cmd, present, error_msg) ||
          !parse_string_array_field(tbl, "args", scope, spec.args, error_msg) ||
          !parse_string_field(tbl, "cwd", scope, spec.cwd, present, error_msg) ||
          !parse_string_map_field(tbl, "env", scope, spec.env, error_msg) ||
          !parse_bool_field(tbl, "notify_ready", scope, spec.notify_ready, present, error_msg)) {
        return false;
      }

      out_config.processes.push_back(std::move(spec));
    }
  }

  return true;
}

bool launcher_parse_manifest(const LauncherManifestSource& source, Launcher::Config& out_config,
                             std::string* error_msg) {
  ManifestReader reader(error_msg);
  ManifestReader::Layer layer;
  std::filesystem::path base;

  if (source.text) {
    if (!reader.account_bytes(source.text->size(), {})) {
      return false;
    }

    base = launcher_utf8_path(source.location);

    if (!base.is_absolute()) {
      std::error_code ec;
      base = base.empty() ? std::filesystem::current_path(ec) : std::filesystem::absolute(base, ec);

      if (ec) {
        launcher_set_error(error_msg, "Cannot resolve TOML base directory: " + ec.message());
        return false;
      }
    }

    if (!reader.parse(*source.text, base, layer)) {
      return false;
    }
  } else if (!reader.read(launcher_utf8_path(source.location), layer)) {
    return false;
  }

  for (const auto& path : source.overlays) {
    if (!reader.apply_overlay(launcher_utf8_path(path), layer.root)) {
      return false;
    }
  }

  return resolve_manifest(layer.root, base, source.inherited_env, source.proxy_enabled, error_msg) &&
         decode_manifest(layer.root, out_config, error_msg);
}

}  // namespace vlink
