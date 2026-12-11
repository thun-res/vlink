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
#include <array>
#include <cstdlib>
#include <deque>
#include <filesystem>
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

std::deque<std::string> launcher_build_plugin_search_paths(const std::vector<std::string>& extra_dirs) {
  std::deque<std::string> paths = Plugin::default_search_path();
  const auto env_dirs = Helpers::split_any(Utils::get_env("VLINK_LAUNCHER_PLUGIN_DIR"));

  for (size_t i = env_dirs.size(); i > 0U; --i) {
    if (!env_dirs[i - 1U].empty()) {
      paths.push_front(env_dirs[i - 1U]);
    }
  }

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

#ifdef _WIN32
  static constexpr std::array<std::string_view, 2> kWinDirectExts{".exe", ".com"};

  auto has_win_exec_ext = [](const std::filesystem::path& p) -> bool {
    const std::string ext = launcher_to_lower_ascii(Helpers::path_to_string(p.extension()));

    if (ext.empty()) {
      return false;
    }

    return std::find(kWinDirectExts.begin(), kWinDirectExts.end(), ext) != kWinDirectExts.end();
  };
#endif

  auto is_exec_file = [
#ifdef _WIN32
                          &has_win_exec_ext
#endif
  ](const std::filesystem::path& p) -> bool {
    std::error_code ec;

    if (!std::filesystem::is_regular_file(p, ec) || ec) {
      return false;
    }

#ifdef _WIN32
    return has_win_exec_ext(p);
#else
    return ::access(Helpers::path_to_string(p).c_str(), X_OK) == 0;
#endif
  };

  auto try_candidate = [&is_exec_file, &resolved_out](const std::filesystem::path& cand) -> bool {
    if (is_exec_file(cand)) {
      resolved_out = safe_canonical_string(cand);
      return true;
    }

#ifdef _WIN32
    if (cand.extension().empty()) {
      const std::string base = Helpers::path_to_string(cand);

      for (const auto ext : kWinDirectExts) {
        const std::filesystem::path with_ext = launcher_utf8_path(base + std::string(ext));

        if (is_exec_file(with_ext)) {
          resolved_out = safe_canonical_string(with_ext);
          return true;
        }
      }
    }
#endif
    return false;
  };

  const std::filesystem::path cwd_path = cwd.empty() ? std::filesystem::path{} : launcher_utf8_path(cwd);
  const bool has_sep = (cmd.find('/') != std::string_view::npos || cmd.find('\\') != std::string_view::npos);

  if (has_sep) {
    std::filesystem::path direct = launcher_utf8_path(cmd);

#ifndef _WIN32
    if (direct.is_relative() && !cwd_path.empty()) {
      direct = cwd_path / direct;
    }
#endif

    return try_candidate(direct);
  }

  std::string path_env;

#ifdef _WIN32
  (void)env;
  path_env = Utils::get_env("PATH");
#else
  bool has_env_path = false;

  for (const auto& kv : env) {
    if (kv.first == "PATH") {
      path_env = kv.second;
      has_env_path = true;
      break;
    }
  }

  if (!has_env_path) {
    const char* parent_path = std::getenv("PATH");  // NOLINT(concurrency-mt-unsafe)
    path_env = (parent_path != nullptr) ? std::string(parent_path) : std::string("/bin:/usr/bin");
  }
#endif

  std::vector<std::filesystem::path> search_dirs;

  auto append_path_dir = [&search_dirs, &cwd_path](std::string_view raw_dir) {
    if (raw_dir.empty()) {
      return;
    }

    std::filesystem::path dp = launcher_utf8_path(raw_dir);

    if (dp.is_relative() && !cwd_path.empty()) {
      dp = cwd_path / dp;
    }

    search_dirs.push_back(std::move(dp));
  };

#ifdef _WIN32
  const std::string self_dir = Utils::get_app_dir();

  if (!self_dir.empty()) {
    search_dirs.push_back(launcher_utf8_path(self_dir));
  }

  for (const auto d : Helpers::split_any_view(path_env, ";")) {
    append_path_dir(d);
  }
#else
  size_t start = 0U;

  while (start <= path_env.size()) {
    const size_t end = path_env.find(':', start);
    const std::string_view seg = (end == std::string::npos) ? std::string_view(path_env).substr(start)
                                                            : std::string_view(path_env).substr(start, end - start);
    append_path_dir(seg.empty() ? std::string_view(".") : seg);

    if (end == std::string::npos) {
      break;
    }

    start = end + 1U;
  }
#endif

  const std::filesystem::path cmd_path = launcher_utf8_path(cmd);

  for (const auto& dir : search_dirs) {
    if (try_candidate(dir / cmd_path)) {
      return true;
    }
  }

  return false;
}

static bool resolve_plugin_library_path(std::string_view lib_name, const std::vector<std::string>& plugin_dirs,
                                        std::string& resolved_out) {
  resolved_out.clear();

  if (lib_name.empty()) {
    return false;
  }

#ifdef _WIN32
  static constexpr std::string_view kPrefix = "";
  static constexpr std::string_view kSuffix = ".dll";
  const bool has_suffix = Helpers::has_endwith(launcher_to_lower_ascii(lib_name), kSuffix);
#elif defined(__APPLE__)
  static constexpr std::string_view kPrefix = "lib";
  static constexpr std::string_view kSuffix = ".dylib";
  const bool has_suffix = Helpers::has_endwith(lib_name, kSuffix);
#else
  static constexpr std::string_view kPrefix = "lib";
  static constexpr std::string_view kSuffix = ".so";
  const bool has_suffix = Helpers::has_endwith(lib_name, kSuffix);
#endif

  const bool has_sep = (lib_name.find('/') != std::string_view::npos || lib_name.find('\\') != std::string_view::npos);
  const bool path_like = has_sep || has_suffix;

  std::error_code ec;

  if (path_like) {
    const std::filesystem::path direct = launcher_utf8_path(lib_name);

    if (std::filesystem::is_regular_file(direct, ec) && !ec) {
      resolved_out = safe_canonical_string(direct);
      return true;
    }

    return false;
  }

  const std::string fname = std::string(kPrefix) + std::string(lib_name) + std::string(kSuffix);
  const auto search_paths = launcher_build_plugin_search_paths(plugin_dirs);

  for (const auto& dir : search_paths) {
    if (dir.empty()) {
      continue;
    }

    const std::filesystem::path cand = launcher_utf8_path(dir) / launcher_utf8_path(fname);

    if (std::filesystem::is_regular_file(cand, ec) && !ec) {
      resolved_out = safe_canonical_string(cand);
      return true;
    }
  }

  return false;
}

std::vector<Launcher::DeploymentCheckItem> launcher_validate_deployment(const Launcher::Config& cfg,
                                                                        const Launcher::Filter& filter,
                                                                        const std::vector<std::string>& active_order) {
  std::vector<Launcher::DeploymentCheckItem> out_items;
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

  if (needs_host) {
    Launcher::DeploymentCheckItem item;
    item.unit = "<host>";
    item.kind = "host";
    item.target = launcher_resolve_host_binary(cfg.host_bin);
    item.ok = resolve_executable_path(item.target, {}, kEmptyEnv, item.resolved_path);
    item.detail = item.ok ? "host binary executable"
                          : "host binary not found or not executable (set VLINK_LAUNCHER_HOST_BIN or add to PATH)";
    out_items.push_back(std::move(item));
  }

  struct LibCheckRecord final {
    bool loaded_ok{false};
    std::string resolved_path;
    std::string error;
    std::vector<std::string> exported;
  };

  std::unordered_map<std::string, LibCheckRecord> lib_cache;

  for (const auto& mod : cfg.modules) {
    if (active_set.find(mod.name) == active_set.end()) {
      continue;
    }

    Launcher::DeploymentCheckItem item;
    item.unit = mod.name;
    item.kind = "plugin";
    item.target = mod.class_name.empty() ? mod.lib : (mod.lib + "::" + mod.class_name);

    auto cache_it = lib_cache.find(mod.lib);

    if (cache_it == lib_cache.end()) {
      LibCheckRecord rec;
      rec.exported = Launcher::list_modules(mod.lib, cfg.plugin_dirs, &rec.error);
      rec.loaded_ok = rec.error.empty();

      if (rec.loaded_ok) {
        (void)resolve_plugin_library_path(mod.lib, cfg.plugin_dirs, rec.resolved_path);
      }

      cache_it = lib_cache.emplace(mod.lib, std::move(rec)).first;
    }

    const LibCheckRecord& rec = cache_it->second;
    item.resolved_path = rec.resolved_path;

    if (!rec.loaded_ok) {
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
      item.detail = "ambiguous module library (" + std::to_string(rec.exported.size()) +
                    " classes exported); specify class = \"...\"";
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

      if (cwd_item.ok) {
        cwd_item.resolved_path = safe_canonical_string(cwd_p);
        cwd_item.detail = "working directory exists";
      } else {
        cwd_item.detail = "working directory does not exist";
      }

      out_items.push_back(std::move(cwd_item));
    }
  }

  return out_items;
}

std::vector<std::string> Launcher::list_modules(std::string_view lib_name, const std::vector<std::string>& plugin_dirs,
                                                std::string* error_msg) {
  Plugin plugin;
  const std::string lib_str(lib_name);
  const auto search_paths = launcher_build_plugin_search_paths(plugin_dirs);
  auto factory =
      plugin.load<LauncherModuleFactory>(lib_str, kLauncherModuleAbiMajor, kLauncherModuleAbiMinor, "", search_paths);

  if (!factory) {
    launcher_set_error(error_msg, "Failed to load module plugin library '" + lib_str + "'.");
    return {};
  }

  auto names = factory->module_names();
  factory.reset();
  plugin.clear();
  return names;
}

}  // namespace vlink
