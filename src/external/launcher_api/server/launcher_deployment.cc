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
#include <vlink/external/launcher/module.h>
//
#include <vlink/base/helpers.h>
#include <vlink/base/plugin.h>
#include <vlink/base/utils.h>
//
#include <algorithm>
#include <deque>
#include <filesystem>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#undef min
#undef max
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

#include "./launcher_internal.h"

namespace vlink {

std::deque<std::string> launcher_build_plugin_search_paths(const std::vector<std::string>& extra_dirs,
                                                           const std::string& app_dir) {
  std::deque<std::string> paths = Plugin::default_search_path(app_dir);
  auto env_dirs = Helpers::split_any(Utils::get_env("VLINK_LAUNCHER_PLUGIN_DIR"), ",");

  paths.insert(paths.begin(), std::make_move_iterator(env_dirs.begin()), std::make_move_iterator(env_dirs.end()));

  for (size_t i = extra_dirs.size(); i > 0U; --i) {
    if (!extra_dirs[i - 1U].empty()) {
      paths.push_front(extra_dirs[i - 1U]);
    }
  }

  return paths;
}

static std::filesystem::path self_library_dir() noexcept {
#ifdef _WIN32
  HMODULE mod = nullptr;

  if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&launcher_resolve_host_binary), &mod) ||
      mod == nullptr) {
    return {};
  }

  wchar_t buf[MAX_PATH];
  const DWORD len = ::GetModuleFileNameW(mod, buf, MAX_PATH);

  if (len == 0U || len >= MAX_PATH) {
    return {};
  }

  return std::filesystem::path(std::wstring(buf, len)).parent_path();
#else
  Dl_info info{};

  if (::dladdr(reinterpret_cast<const void*>(&launcher_resolve_host_binary), &info) == 0 || info.dli_fname == nullptr ||
      info.dli_fname[0] == '\0') {
    return {};
  }

  return launcher_utf8_path(info.dli_fname).parent_path();
#endif
}

std::string launcher_resolve_host_binary(const std::string& explicit_path) {
  if (!explicit_path.empty()) {
    return explicit_path;
  }

  std::string env_host = Helpers::trim_string(Utils::get_env("VLINK_LAUNCHER_HOST_BIN"));

  if (!env_host.empty()) {
    return env_host;
  }

#ifdef _WIN32
  static constexpr const char* kBinName = "vlink-launcher.exe";
#else
  static constexpr const char* kBinName = "vlink-launcher";
#endif

  auto is_host_exec = [](const std::filesystem::path& p) -> bool {
    std::error_code ec;

    if (!std::filesystem::is_regular_file(p, ec) || ec) {
      return false;
    }

#ifdef _WIN32
    return true;
#else
    return ::access(Helpers::path_to_string(p).c_str(), X_OK) == 0;
#endif
  };

  auto check_base_dir = [&is_host_exec](const std::filesystem::path& base, std::string& resolved) -> bool {
    if (base.empty()) {
      return false;
    }

    for (const auto& cand : {base / kBinName, base.parent_path() / "bin" / kBinName}) {
      if (is_host_exec(cand)) {
        resolved = Helpers::path_to_string(cand);
        return true;
      }
    }

    return false;
  };

  std::string resolved;
  const std::string app_dir = Utils::get_app_dir();

  if (!app_dir.empty() && check_base_dir(launcher_utf8_path(app_dir), resolved)) {
    return resolved;
  }

  if (check_base_dir(self_library_dir(), resolved)) {
    return resolved;
  }

  return kBinName;
}

static std::string safe_canonical_string(const std::filesystem::path& p) {
  std::error_code ec;
  const std::filesystem::path canon = std::filesystem::weakly_canonical(p, ec);

  if (ec || canon.empty()) {
    return Helpers::path_to_string(p);
  }

  return Helpers::path_to_string(canon);
}

static bool resolve_executable_path(std::string_view cmd, std::string_view cwd,
                                    const std::unordered_map<std::string, std::string>& env,
                                    std::string& resolved_out) {
  resolved_out.clear();

  if (cmd.empty()) {
    return false;
  }

  auto try_candidate = [&resolved_out](const std::filesystem::path& p) {
    std::error_code ec;

    if (!std::filesystem::is_regular_file(p, ec) || ec) {
      return false;
    }

#ifndef _WIN32
    if (::access(p.c_str(), X_OK) != 0) {
      return false;
    }
#endif

    resolved_out = safe_canonical_string(p);
    return true;
  };

  auto cmd_path = launcher_utf8_path(cmd);

#ifdef _WIN32
  (void)cwd;
  (void)env;
  const std::string ext = launcher_to_lower_ascii(Helpers::path_to_string(cmd_path.extension()));

  if (!ext.empty() && ext != ".exe" && ext != ".com") {
    return false;
  }

  if (cmd_path.has_parent_path()) {
    return try_candidate(cmd_path);
  }

  if (ext.empty()) {
    cmd_path += L".exe";
  }

  std::wstring search = Helpers::string_to_wstring(Utils::get_app_dir());

  if (::NeedCurrentDirectoryForExePathW(cmd_path.c_str())) {
    search.append(L";.");
  }

  wchar_t buf[MAX_PATH];
  const UINT sys_len = ::GetSystemDirectoryW(buf, MAX_PATH);

  if (sys_len > 0U && sys_len < MAX_PATH) {
    search.append(L";").append(buf, sys_len);
  }

  const UINT win_len = ::GetWindowsDirectoryW(buf, MAX_PATH);

  if (win_len > 0U && win_len < MAX_PATH) {
    search.append(L";").append(buf, win_len).append(L"\\System;").append(buf, win_len);
  }

  search.append(L";").append(Helpers::string_to_wstring(Utils::get_env("PATH")));
  const DWORD len = ::SearchPathW(search.c_str(), cmd_path.c_str(), nullptr, MAX_PATH, buf, nullptr);
  return len > 0U && len < MAX_PATH && try_candidate(buf);
#else
  const auto cwd_path = launcher_utf8_path(cwd);

  if (cmd_path.has_parent_path()) {
    return try_candidate(cwd_path / cmd_path);
  }

  const auto it = env.find("PATH");
  const std::string inherited = it == env.end() ? Utils::get_env("PATH", "/bin:/usr/bin") : std::string{};
  std::string_view path = it == env.end() ? inherited : it->second;

  while (true) {
    const size_t end = path.find(':');

    if (try_candidate(cwd_path / launcher_utf8_path(path.substr(0U, end)) / cmd_path)) {
      return true;
    }

    if (end == std::string_view::npos) {
      return false;
    }

    path.remove_prefix(end + 1U);
  }
#endif
}

static std::vector<std::string> list_module_names(const std::string& lib_name,
                                                  const std::deque<std::string>& search_paths, std::string* error_msg,
                                                  std::string* resolved_path = nullptr) {
  Plugin plugin;
  auto factory = plugin.load<LauncherModuleFactory>(lib_name, kLauncherModuleAbiMajor, kLauncherModuleAbiMinor, "",
                                                    search_paths, resolved_path);

  if (!factory) {
    if (error_msg != nullptr) {
      error_msg->assign("Failed to load module plugin library '").append(lib_name).append("'.");
    }

    return {};
  }

  return factory->module_names();
}

size_t launcher_check_deployment(const Launcher::Config& cfg, const Launcher::Filter& filter,
                                 const std::vector<std::string>& active_order,
                                 std::vector<Launcher::DeploymentCheckItem>& out_items, std::string* error_msg) {
#if !defined(VLINK_ENABLE_PROXY) || !defined(VLINK_SUPPORT_SHM)
  if (cfg.proxy.enabled && cfg.proxy.use_iox) {
    out_items.push_back(
        {"<proxy>", "proxy", "use_iox", false, {}, "Embedded Iceoryx RouDi requires both Proxy and SHM support."});
  }
#endif

  const std::unordered_set<std::string> active_set(active_order.begin(), active_order.end());
  bool needs_host = false;

  for (const auto& mod : cfg.modules) {
    if (active_set.find(mod.name) != active_set.end() &&
        filter.mode.value_or(mod.mode) == Launcher::UnitMode::kProcess) {
      needs_host = true;
      break;
    }
  }

  static const std::unordered_map<std::string, std::string> kEmptyEnv;
  const std::string app_dir = Utils::get_app_dir();
  std::string host_dir;

  if (needs_host) {
    Launcher::DeploymentCheckItem item;
    item.unit = "<host>";
    item.kind = "host";
    item.target = launcher_resolve_host_binary(cfg.host_bin);
    item.ok = resolve_executable_path(item.target, {}, kEmptyEnv, item.resolved_path);

    if (item.ok) {
      host_dir = Helpers::path_to_string(launcher_utf8_path(item.resolved_path).parent_path());
    }

    item.detail = item.ok ? "host binary executable"
                          : "host binary not found or not executable (set VLINK_LAUNCHER_HOST_BIN or add to PATH)";
    out_items.push_back(std::move(item));
  }

  struct LibCheckRecord final {
    std::string resolved_path;
    std::string error;
    std::vector<std::string> exported;
  };

  std::unordered_map<std::string_view, LibCheckRecord> local_cache;
  std::unordered_map<std::string_view, LibCheckRecord> host_cache;

  for (const auto& mod : cfg.modules) {
    if (active_set.find(mod.name) == active_set.end()) {
      continue;
    }

    Launcher::DeploymentCheckItem item;
    item.unit = mod.name;
    item.kind = "plugin";
    item.target = mod.class_name.empty() ? mod.lib : (mod.lib + "::" + mod.class_name);

    const bool use_host =
        !host_dir.empty() && host_dir != app_dir && filter.mode.value_or(mod.mode) == Launcher::UnitMode::kProcess;
    auto& lib_cache = use_host ? host_cache : local_cache;
    auto [cache_it, inserted] = lib_cache.try_emplace(mod.lib);
    auto& rec = cache_it->second;

    if (inserted) {
      const auto search_paths = launcher_build_plugin_search_paths(cfg.plugin_dirs, use_host ? host_dir : app_dir);
      // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage)
      rec.exported = list_module_names(mod.lib, search_paths, &rec.error, &rec.resolved_path);

      if (!rec.resolved_path.empty()) {
        rec.resolved_path = safe_canonical_string(launcher_utf8_path(rec.resolved_path));
      }
    }

    item.resolved_path = rec.resolved_path;

    if (!rec.error.empty()) {
      item.ok = false;
      item.detail = rec.error;
    } else if (!mod.class_name.empty()) {
      const bool has_cls = (std::find(rec.exported.begin(), rec.exported.end(), mod.class_name) != rec.exported.end());
      item.ok = has_cls;
      item.detail = has_cls ? ("plugin loaded; class '" + mod.class_name + "' exported")
                            : ("class '" + mod.class_name +
                               "' not exported (available: " + launcher_join_strings(rec.exported) + ")");
    } else if (rec.exported.size() == 1U) {
      item.ok = true;
      item.detail = "plugin loaded; single exported class '" + rec.exported[0] + "'";
    } else if (rec.exported.empty()) {
      item.ok = false;
      item.detail = "module library exports no LauncherModule classes";
    } else {
      item.ok = false;
      item.detail = "ambiguous module library (";
      item.detail.append(std::to_string(rec.exported.size())).append(" classes exported); specify class = \"...\"");
    }

    out_items.push_back(std::move(item));
  }

  std::error_code ec;

  for (const auto& proc : cfg.processes) {
    if (active_set.find(proc.name) == active_set.end()) {
      continue;
    }

    Launcher::DeploymentCheckItem cmd_item;
    cmd_item.unit = proc.name;
    cmd_item.kind = "command";
    cmd_item.target = proc.cmd;
    cmd_item.ok = resolve_executable_path(proc.cmd, proc.cwd, proc.env, cmd_item.resolved_path);
    cmd_item.detail = cmd_item.ok ? "executable found" : "command not found or not executable";
    out_items.push_back(std::move(cmd_item));

    if (!proc.cwd.empty()) {
      Launcher::DeploymentCheckItem cwd_item;
      cwd_item.unit = proc.name;
      cwd_item.kind = "cwd";
      cwd_item.target = proc.cwd;
      const std::filesystem::path cwd_p = launcher_utf8_path(proc.cwd);
      cwd_item.ok = std::filesystem::is_directory(cwd_p, ec) && !ec;

      if (!cwd_item.ok) {
        cwd_item.detail = "working directory does not exist";
#ifndef _WIN32
      } else if (::access(cwd_p.c_str(), X_OK) != 0) {
        cwd_item.ok = false;
        cwd_item.detail = "working directory is not searchable";
#endif
      } else {
        cwd_item.resolved_path = safe_canonical_string(cwd_p);
        cwd_item.detail = "working directory exists";
      }

      out_items.push_back(std::move(cwd_item));
    }
  }

  const auto failures = std::count_if(out_items.begin(), out_items.end(), [](const auto& item) { return !item.ok; });

  if VUNLIKELY (failures > 0) {
    launcher_set_error(error_msg, "Deployment check failed (" + std::to_string(failures) + " issue(s) across " +
                                      std::to_string(out_items.size()) + " check(s)).");
  }

  return static_cast<size_t>(failures);
}

// Launcher
std::vector<std::string> Launcher::list_modules(std::string_view lib_name, const std::vector<std::string>& plugin_dirs,
                                                std::string* error_msg) {
  return list_module_names(std::string(lib_name), launcher_build_plugin_search_paths(plugin_dirs), error_msg);
}

}  // namespace vlink
