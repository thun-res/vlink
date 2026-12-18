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
#include <vlink/base/logger.h>
#include <vlink/base/utils.h>
//
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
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
#undef GetMessage
#elif defined(__linux__) && !defined(__ANDROID__)
#include <fcntl.h>
#include <sched.h>
#include <unistd.h>

#include <cerrno>
#endif

#include "./launcher_internal.h"

namespace vlink {

#if defined(__linux__) && !defined(__ANDROID__)

static std::atomic<uint64_t> g_cgroup_seq{0U};

static bool read_text_file(const std::string& path, std::string& out) {
  std::ifstream ifs(path);

  if VUNLIKELY (!ifs.is_open()) {
    return false;
  }

  out.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  return true;
}

static bool write_text_file(const std::string& path, std::string_view content) {
  int fd = -1;

  do {
    fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
  } while (fd < 0 && errno == EINTR);

  if VUNLIKELY (fd < 0) {
    return false;
  }

  ssize_t n = 0;

  do {
    n = ::write(fd, content.data(), content.size());
  } while (n < 0 && errno == EINTR);

  (void)::close(fd);
  return n == static_cast<ssize_t>(content.size());
}

static constexpr std::string_view kSupervisorLeafSuffix = "/vlink-supervisor";

static std::string detect_cgroup_v2_parent() {
  std::error_code ec;
  std::string env_root = Helpers::trim_string(Utils::get_env("VLINK_LAUNCHER_CGROUP_ROOT"));

  if (!env_root.empty() && std::filesystem::exists(env_root + "/cgroup.controllers", ec)) {
    return env_root;
  }

  if (!std::filesystem::exists("/sys/fs/cgroup/cgroup.controllers", ec)) {
    return "";
  }

  std::ifstream ifs("/proc/self/cgroup");

  if VUNLIKELY (!ifs.is_open()) {
    return "";
  }

  std::string line;

  while (std::getline(ifs, line)) {
    if (Helpers::has_startwith(line, "0::")) {
      std::string rel = Helpers::trim_string(line.substr(3));

      if (rel.empty() || rel == "/") {
        return "/sys/fs/cgroup";
      }

      if (rel.front() != '/') {
        rel.insert(rel.begin(), '/');
      }

      if (rel.size() >= kSupervisorLeafSuffix.size() && Helpers::has_endwith(rel, kSupervisorLeafSuffix)) {
        rel.resize(rel.size() - kSupervisorLeafSuffix.size());
      }

      return rel.empty() ? std::string("/sys/fs/cgroup") : ("/sys/fs/cgroup" + rel);
    }
  }

  return "";
}

static bool has_controller(const std::string& controllers_text, std::string_view name) {
  const auto tokens = Helpers::split_any_view(controllers_text, " \t\r\n");

  for (const auto tok : tokens) {
    if (tok == name) {
      return true;
    }
  }

  return false;
}

// LauncherLimitGuard
void LauncherLimitGuard::prepare_cgroup(const Launcher::ResourceLimit& limits) {
  const std::string parent_dir = detect_cgroup_v2_parent();
  std::string available;

  if (parent_dir.empty() || !read_text_file(parent_dir + "/cgroup.controllers", available)) {
    return;
  }

  std::string enabled;
  (void)read_text_file(parent_dir + "/cgroup.subtree_control", enabled);

  std::vector<std::string_view> needed;

  if (limits.cpu_quota_pct > 0U && has_controller(available, "cpu") && !has_controller(enabled, "cpu")) {
    needed.emplace_back("cpu");
  }

  if (limits.memory_mb > 0U && has_controller(available, "memory") && !has_controller(enabled, "memory")) {
    needed.emplace_back("memory");
  }

  if (limits.max_pids > 0U && has_controller(available, "pids") && !has_controller(enabled, "pids")) {
    needed.emplace_back("pids");
  }

  if (!limits.cpus.empty() && has_controller(available, "cpuset") && !has_controller(enabled, "cpuset")) {
    needed.emplace_back("cpuset");
  }

  if (needed.empty()) {
    return;
  }

  std::error_code ec;

  if (std::filesystem::exists(parent_dir + "/cgroup.type", ec)) {
    std::string procs;

    if (!read_text_file(parent_dir + "/cgroup.procs", procs)) {
      return;
    }

    if (!procs.empty()) {
      const std::string pid = Utils::get_pid_str();

      if (Helpers::trim_string(procs) != pid) {
        return;
      }

      const std::string supervisor = parent_dir + std::string(kSupervisorLeafSuffix);
      (void)std::filesystem::create_directory(supervisor, ec);

      if (ec || !write_text_file(supervisor + "/cgroup.procs", pid + "\n")) {
        return;
      }
    }
  }

  for (const auto ctrl : needed) {
    (void)write_text_file(parent_dir + "/cgroup.subtree_control", "+" + std::string(ctrl) + "\n");
  }
}

static bool apply_linux_affinity_fallback(int64_t pid, const std::vector<uint32_t>& cpus) {
  cpu_set_t cpuset;
  CPU_ZERO(&cpuset);

  for (const uint32_t cpu : cpus) {
    if VUNLIKELY (cpu >= CPU_SETSIZE) {
      return false;
    }

    CPU_SET(cpu, &cpuset);
  }

  auto apply_thread = [&cpuset](pid_t tid) {
    cpu_set_t previous;
    cpu_set_t effective;

    if VUNLIKELY (::sched_getaffinity(tid, sizeof(previous), &previous) != 0 ||
                  ::sched_setaffinity(tid, sizeof(cpuset), &cpuset) != 0) {
      return errno;
    }

    const int rc = ::sched_getaffinity(tid, sizeof(effective), &effective);

    if (rc == 0 && CPU_EQUAL(&cpuset, &effective)) {
      return 0;
    }

    const int err = rc == 0 ? EINVAL : errno;
    (void)::sched_setaffinity(tid, sizeof(previous), &previous);
    return err;
  };

  bool any_applied = false;
  bool all_ok = true;
  std::error_code ec;
  const std::filesystem::path task_dir("/proc/" + std::to_string(pid) + "/task");
  std::filesystem::directory_iterator it(task_dir, ec);

  if VUNLIKELY (ec) {
    return apply_thread(static_cast<pid_t>(pid)) == 0;
  }

  for (; !ec && it != std::filesystem::directory_iterator{}; it.increment(ec)) {
    const int64_t tid = Helpers::to_long(Helpers::path_to_string(it->path().filename()), 0);

    if (tid <= 0) {
      continue;
    }

    const int err = apply_thread(static_cast<pid_t>(tid));

    if (err == 0) {
      any_applied = true;
    } else if (err != ESRCH) {
      all_ok = false;
    }
  }

  return !ec && any_applied && all_ok;
}

#endif

bool LauncherLimitGuard::apply(int64_t pid, std::string_view unit_key, const Launcher::ResourceLimit& limits) {
  release();

  if (!limits.enabled() || pid <= 0) {
    return true;
  }

#if defined(__linux__) && !defined(__ANDROID__)
  std::vector<std::string> applied_tags;
  bool cgroup_attached = false;
  bool use_affinity = !limits.cpus.empty();
  const std::string parent_dir = detect_cgroup_v2_parent();

  if (!parent_dir.empty()) {
    const uint64_t seq = g_cgroup_seq.fetch_add(1, std::memory_order_relaxed) + 1U;
    const std::string cg_dir = parent_dir + "/vlink-launcher-" + Utils::get_pid_str() + "-" +
                               launcher_sanitize_token(unit_key) + "-" + std::to_string(seq);

    std::error_code ec;

    if (std::filesystem::create_directory(cg_dir, ec)) {
      if (limits.cpu_quota_pct > 0U) {
        const uint64_t quota_us = std::max<uint64_t>(1000ULL, static_cast<uint64_t>(limits.cpu_quota_pct) * 1000ULL);

        if (write_text_file(cg_dir + "/cpu.max", std::to_string(quota_us) + " 100000\n")) {
          applied_tags.emplace_back("cpu");
        }
      }

      if (limits.memory_mb > 0U) {
        const uint64_t bytes = limits.memory_mb * 1024ULL * 1024ULL;

        if (write_text_file(cg_dir + "/memory.max", std::to_string(bytes) + "\n")) {
          applied_tags.emplace_back("mem");
        }
      }

      if (limits.max_pids > 0U && write_text_file(cg_dir + "/pids.max", std::to_string(limits.max_pids) + "\n")) {
        applied_tags.emplace_back("pids");
      }

      if (!limits.cpus.empty()) {
        std::string mems;

        if (read_text_file(parent_dir + "/cpuset.mems.effective", mems) ||
            read_text_file(parent_dir + "/cpuset.mems", mems)) {
          mems = Helpers::trim_string(mems);

          if (!mems.empty()) {
            (void)write_text_file(cg_dir + "/cpuset.mems", mems + "\n");
          }
        }

        std::string requested;
        std::string effective;

        if (write_text_file(cg_dir + "/cpuset.cpus", launcher_format_cpus(limits.cpus) + "\n")) {
          if (read_text_file(cg_dir + "/cpuset.cpus", requested) && !requested.empty() &&
              read_text_file(cg_dir + "/cpuset.cpus.effective", effective) && requested == effective) {
            applied_tags.emplace_back("cpuset");
          } else {
            use_affinity = false;
            const bool cleared = write_text_file(cg_dir + "/cpuset.cpus", "\n");
            VLOG_W("Launcher: CPU set for '", unit_key, "' could not be fully applied; ",
                   cleared ? "inheriting parent CPU set." : "failed to reset cpuset.cpus.");
          }
        }
      }

      if (!applied_tags.empty() && write_text_file(cg_dir + "/cgroup.procs", std::to_string(pid) + "\n")) {
        cgroup_path_ = cg_dir;
        cgroup_attached = true;
      } else {
        std::filesystem::remove(cg_dir, ec);
        applied_tags.clear();
      }
    }
  }

  if (use_affinity && std::find(applied_tags.begin(), applied_tags.end(), "cpuset") == applied_tags.end()) {
    if (apply_linux_affinity_fallback(pid, limits.cpus)) {
      if (cgroup_attached) {
        applied_tags.emplace_back("affinity");
      } else {
        limit_status_ = "affinity";
      }
    } else {
      VLOG_W("Launcher: Failed to apply CPU affinity for '", unit_key, "' (pid=", pid, ").");
    }
  }

  if (cgroup_attached) {
    std::vector<std::string> missing_tags;

    if (limits.cpu_quota_pct > 0U && std::find(applied_tags.begin(), applied_tags.end(), "cpu") == applied_tags.end()) {
      missing_tags.emplace_back("cpu");
    }

    if (limits.memory_mb > 0U && std::find(applied_tags.begin(), applied_tags.end(), "mem") == applied_tags.end()) {
      missing_tags.emplace_back("mem");
    }

    if (limits.max_pids > 0U && std::find(applied_tags.begin(), applied_tags.end(), "pids") == applied_tags.end()) {
      missing_tags.emplace_back("pids");
    }

    if (!missing_tags.empty()) {
      VLOG_W("Launcher: cgroup v2 partial degradation for '", unit_key, "': controllers [",
             launcher_join_strings(missing_tags, ","), "] could not be enabled.");
    }

    limit_status_ = "cgroup2(" + launcher_join_strings(applied_tags, ",") + ")";
    return true;
  }

  if (limits.cpu_quota_pct > 0U || limits.memory_mb > 0U || limits.max_pids > 0U) {
    VLOG_W("Launcher: cgroup v2 unavailable or unwritable for '", unit_key,
           "'; cpu/memory/pids quotas degraded gracefully.");
  }

  return !limit_status_.empty();
#elif defined(_WIN32)
  HANDLE proc_handle = ::OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                     static_cast<DWORD>(pid));

  if VUNLIKELY (proc_handle == nullptr) {
    VLOG_W("Launcher: Failed to open Windows process handle for resource limits (pid=", pid, ").");
    return false;
  }

  HANDLE job = ::CreateJobObjectW(nullptr, nullptr);

  if VUNLIKELY (job == nullptr) {
    VLOG_W("Launcher: Failed to create Windows Job Object for '", unit_key, "' (pid=", pid, ").");
    ::CloseHandle(proc_handle);
    return false;
  }

  std::vector<std::string> applied_tags;
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION ext_info{};
  ext_info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;

  if (limits.memory_mb > 0U) {
    ext_info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_JOB_MEMORY;
    ext_info.JobMemoryLimit = static_cast<SIZE_T>(limits.memory_mb * 1024ULL * 1024ULL);
    applied_tags.emplace_back("mem");
  }

  if (limits.max_pids > 0U) {
    ext_info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    ext_info.BasicLimitInformation.ActiveProcessLimit = static_cast<DWORD>(limits.max_pids);
    applied_tags.emplace_back("pids");
  }

  if (!limits.cpus.empty()) {
    DWORD_PTR requested = 0;

    for (const uint32_t cpu : limits.cpus) {
      if VUNLIKELY (cpu >= std::numeric_limits<DWORD_PTR>::digits) {
        requested = 0;
        break;
      }

      requested |= DWORD_PTR{1} << cpu;
    }

    DWORD_PTR proc_mask = 0;
    DWORD_PTR sys_mask = 0;

    if (requested != 0 && ::GetProcessAffinityMask(proc_handle, &proc_mask, &sys_mask) != FALSE &&
        (requested & proc_mask & sys_mask) == requested) {
      ext_info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_AFFINITY;
      ext_info.BasicLimitInformation.Affinity = requested;
      applied_tags.emplace_back("affinity");
    } else {
      VLOG_W("Launcher: Failed to apply CPU affinity for '", unit_key, "' (pid=", pid, ").");
    }
  }

  bool ok = true;

  if VUNLIKELY (!::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &ext_info, sizeof(ext_info))) {
    ok = false;
    applied_tags.clear();
  }

#if defined(JOB_OBJECT_CPU_RATE_CONTROL_ENABLE) && defined(JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP)
  if (ok && limits.cpu_quota_pct > 0U) {
    const DWORD total_procs = ::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    const uint64_t cpus = (total_procs > 0U) ? static_cast<uint64_t>(total_procs) : 1ULL;
    const uint64_t raw_rate = (static_cast<uint64_t>(limits.cpu_quota_pct) * 100ULL) / cpus;
    const DWORD rate = static_cast<DWORD>(std::clamp<uint64_t>(raw_rate, 1ULL, 10000ULL));

    JOBOBJECT_CPU_RATE_CONTROL_INFORMATION cpu_info{};
    cpu_info.ControlFlags = JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP;
    cpu_info.CpuRate = rate;

    if (::SetInformationJobObject(job, JobObjectCpuRateControlInformation, &cpu_info, sizeof(cpu_info))) {
      applied_tags.emplace_back("cpu");
    }
  }
#endif

  if (ok && !applied_tags.empty() && ::AssignProcessToJobObject(job, proc_handle) != FALSE) {
    if (limits.cpu_quota_pct > 0U && std::find(applied_tags.begin(), applied_tags.end(), "cpu") == applied_tags.end()) {
      VLOG_W("Launcher: Failed to apply CPU quota for '", unit_key, "' (pid=", pid, ").");
    }

    job_handle_ = job;
    limit_status_ = "job(" + launcher_join_strings(applied_tags, ",") + ")";
    ::CloseHandle(proc_handle);
    return true;
  }

  ::CloseHandle(job);
  ::CloseHandle(proc_handle);
  VLOG_W("Launcher: Failed to apply Windows Job Object resource limits (pid=", pid, ").");
  return false;
#else
  (void)pid;
  VLOG_W("Launcher: Process-level resource limits for '", unit_key,
         "' are not enforced natively on this platform; continuing without cgroup limits.");
  return false;
#endif
}

void LauncherLimitGuard::kill_remaining() noexcept {
  try {
#if defined(__linux__) && !defined(__ANDROID__)
    if (cgroup_path_.empty()) {
      return;
    }

    const std::string kill_path = cgroup_path_ + "/cgroup.kill";
    std::error_code ec;

    if (std::filesystem::exists(kill_path, ec) && write_text_file(kill_path, "1\n")) {
      return;
    }

    for (int attempt = 0; attempt < 5; ++attempt) {
      std::string procs_text;

      if (!read_text_file(cgroup_path_ + "/cgroup.procs", procs_text)) {
        break;
      }

      const auto lines = Helpers::split(procs_text, '\n');
      bool killed_any = false;

      for (const auto& line : lines) {
        const int64_t p = Helpers::to_long(Helpers::trim_string(line), 0);

        if (p > 0) {
          (void)::kill(static_cast<pid_t>(p), SIGKILL);
          killed_any = true;
        }
      }

      if (!killed_any) {
        break;
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
#elif defined(_WIN32)
    if (job_handle_ != nullptr) {
      (void)::TerminateJobObject(static_cast<HANDLE>(job_handle_), 1);
    }
#endif
  } catch (const std::exception&) {
    return;
  }
}

void LauncherLimitGuard::release() noexcept {
  try {
#if defined(__linux__) && !defined(__ANDROID__)
    if (!cgroup_path_.empty()) {
      std::error_code ec;

      for (int i = 0;; ++i) {
        std::filesystem::remove(cgroup_path_, ec);

        if (ec != std::errc::device_or_resource_busy || i == 10) {
          break;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }

      if (ec) {
        VLOG_W("Launcher: Failed to remove cgroup '", cgroup_path_, "': ", ec.message());
      }

      cgroup_path_.clear();
    }
#elif defined(_WIN32)
    if (job_handle_ != nullptr) {
      ::CloseHandle(static_cast<HANDLE>(job_handle_));
      job_handle_ = nullptr;
    }
#endif

    limit_status_.clear();
  } catch (const std::exception&) {
    cgroup_path_.clear();
    limit_status_.clear();
  }
}

}  // namespace vlink
