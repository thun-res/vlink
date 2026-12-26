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

#pragma once

#include <vlink/base/helpers.h>
#include <vlink/base/macros.h>
#include <vlink/external/launcher/launcher.h>
//
#include <algorithm>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../launcher_server_common.h"

namespace vlink {

inline constexpr size_t kLauncherMaxHostSpecBytes = 4U * 1024U * 1024U;

class LauncherLimitGuard final {
 public:
  LauncherLimitGuard() = default;

  ~LauncherLimitGuard() { release(); }

  LauncherLimitGuard(LauncherLimitGuard&& other) noexcept
      : limit_status_(std::move(other.limit_status_)),
        cgroup_path_(std::move(other.cgroup_path_))
#ifdef _WIN32
        ,
        job_handle_(other.job_handle_)
#endif
  {
#ifdef _WIN32
    other.job_handle_ = nullptr;
#endif
  }

  LauncherLimitGuard& operator=(LauncherLimitGuard&& other) noexcept {
    if (this != &other) {
      release();
      limit_status_ = std::move(other.limit_status_);
      cgroup_path_ = std::move(other.cgroup_path_);
#ifdef _WIN32
      job_handle_ = other.job_handle_;
      other.job_handle_ = nullptr;
#endif
    }

    return *this;
  }

#if defined(__linux__) && !defined(__ANDROID__)
  static void prepare_cgroup(const Launcher::ResourceLimit& limits);
#endif

  bool apply(int64_t pid, std::string_view unit_key, const Launcher::ResourceLimit& limits);

  void kill_remaining() noexcept;

  void release() noexcept;

  [[nodiscard]] const std::string& limit_status() const noexcept { return limit_status_; }

  [[nodiscard]] const std::string& cgroup_path() const noexcept { return cgroup_path_; }

 private:
  std::string limit_status_;
  std::string cgroup_path_;
#ifdef _WIN32
  void* job_handle_{nullptr};
#endif

  VLINK_DISALLOW_COPY_AND_ASSIGN(LauncherLimitGuard)
};

[[nodiscard]] inline std::filesystem::path launcher_utf8_path(std::string_view utf8_path) {
#ifdef _WIN32
  return std::filesystem::path(Helpers::string_to_wstring(std::string(utf8_path)));
#else
  return std::filesystem::path(utf8_path);
#endif
}

[[nodiscard]] bool launcher_parse_manifest(const LauncherManifestSource& source, Launcher::Config& out_config,
                                           std::string* error_msg);

[[nodiscard]] inline uint32_t launcher_host_timeout(uint32_t unit_ms, uint32_t group_ms, uint32_t global_ms) noexcept {
  if (unit_ms > 0U) {
    return unit_ms;
  }

  return group_ms > 0U ? group_ms : global_ms;
}

template <typename SameSchedulerT>
inline void launcher_filter_task_deps(LauncherDagNode& node, const SameSchedulerT& same_scheduler) {
  auto& deps = node.deps;
  deps.erase(std::remove_if(deps.begin(), deps.end(),
                            [&same_scheduler](const std::string& dep) { return !same_scheduler(dep); }),
             deps.end());

  for (auto& dep : node.soft_deps) {
    if (same_scheduler(dep)) {
      deps.push_back(std::move(dep));
    }
  }

  node.soft_deps.clear();
}

[[nodiscard]] bool launcher_validate_config(const Launcher::Config& config, const Launcher::Filter& filter,
                                            std::string* error_msg, bool is_managed_host,
                                            const LauncherPlan& plan = {});

[[nodiscard]] bool launcher_deserialize_host_spec(std::string_view json_text, Launcher::Config& out_config,
                                                  std::string& out_process_name, std::string* error_msg);

[[nodiscard]] std::deque<std::string> launcher_build_plugin_search_paths(const std::vector<std::string>& extra_dirs,
                                                                         const std::string& app_dir = {});

[[nodiscard]] std::string launcher_resolve_host_binary(const std::string& explicit_path);

}  // namespace vlink
