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
//
#include <cstdint>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#undef min
#undef max
#undef GetMessage
#elif defined(__APPLE__)
#include <libproc.h>
#include <mach/mach_time.h>
#elif defined(__linux__)
#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#endif

#include "./launcher_process_stats.h"

namespace vlink {

#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)

#ifdef _WIN32
static uint64_t file_time_ticks(const FILETIME& time) noexcept {
  return (static_cast<uint64_t>(time.dwHighDateTime) << 32U) | time.dwLowDateTime;
}

static bool read_process(Launcher::ProcessDiag& diag, uint64_t now_ms, uint64_t& started, double& active_us) {
  const HANDLE process =
      ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, static_cast<DWORD>(diag.pid));

  if (!process) {
    return false;
  }

  FILETIME creation{};
  FILETIME exit_time{};
  FILETIME kernel{};
  FILETIME user{};
  PROCESS_MEMORY_COUNTERS memory{};
  const bool timed = ::WaitForSingleObject(process, 0) == WAIT_TIMEOUT &&
                     ::GetProcessTimes(process, &creation, &exit_time, &kernel, &user);

  if (timed && ::GetProcessMemoryInfo(process, &memory, sizeof(memory))) {
    diag.rss_bytes = static_cast<int64_t>(memory.WorkingSetSize);
  }

  ::CloseHandle(process);

  if (!timed) {
    return false;
  }

  started = file_time_ticks(creation);
  active_us = static_cast<double>(file_time_ticks(kernel) + file_time_ticks(user)) / 10.0;

  if (now_ms >= started / 10'000U) {
    diag.uptime_ms = static_cast<int64_t>(now_ms - started / 10'000U);
  }

  return true;
}
#elif defined(__APPLE__)
static bool read_process(Launcher::ProcessDiag& diag, uint64_t now_ms, uint64_t& started, double& active_us) {
  struct proc_taskallinfo info{};

  const int size = ::proc_pidinfo(static_cast<int>(diag.pid), PROC_PIDTASKALLINFO, 0, &info, sizeof(info));

  if (size != static_cast<int>(sizeof(info)) || info.ptinfo.pti_threadnum <= 0) {
    return false;
  }

  static const double kMicrosPerTick = []() {
    mach_timebase_info_data_t scale{};
    (void)::mach_timebase_info(&scale);
    return static_cast<double>(scale.numer) / scale.denom / 1000.0;
  }();
  started = info.pbsd.pbi_start_tvsec * 1000000U + info.pbsd.pbi_start_tvusec;
  active_us = static_cast<double>(info.ptinfo.pti_total_user + info.ptinfo.pti_total_system) * kMicrosPerTick;
  diag.rss_bytes = static_cast<int64_t>(info.ptinfo.pti_resident_size);
  diag.threads = info.ptinfo.pti_threadnum;

  if (now_ms >= started / 1000U) {
    diag.uptime_ms = static_cast<int64_t>(now_ms - started / 1000U);
  }

  return true;
}
#elif defined(__linux__)
static bool read_process(Launcher::ProcessDiag& diag, uint64_t now_ms, uint64_t& started, double& active_us) {
  static const auto kTicksPerSecond = ::sysconf(_SC_CLK_TCK);
  static const auto kPageSize = ::sysconf(_SC_PAGESIZE);
  char path[64];
  std::snprintf(path, sizeof(path), "/proc/%d/stat", static_cast<int>(diag.pid));
  const int fd = ::open(path, O_RDONLY | O_CLOEXEC);

  if (fd < 0) {
    return false;
  }

  char line[1024];
  const auto length = ::read(fd, line, sizeof(line) - 1U);
  ::close(fd);

  if (length <= 0 || kTicksPerSecond <= 0) {
    return false;
  }

  line[length] = '\0';
  const char* cursor = std::strrchr(line, ')');

  if (!cursor || cursor[1] != ' ' || cursor[2] == 'X') {
    return false;
  }

  const bool zombie = cursor[2] == 'Z';
  uint64_t ticks = 0U;
  cursor += 2;

  for (int field = 4; field <= 24; ++field) {
    cursor = std::strchr(cursor, ' ');

    if (!cursor) {
      return false;
    }

    ++cursor;

    if (field == 14 || field == 15) {
      ticks += std::strtoull(cursor, nullptr, 10);
    } else if (field == 20) {
      diag.threads = static_cast<int32_t>(std::strtol(cursor, nullptr, 10));
    } else if (field == 22) {
      started = std::strtoull(cursor, nullptr, 10);
    } else if (field == 24 && kPageSize > 0) {
      diag.rss_bytes = std::strtoll(cursor, nullptr, 10) * kPageSize;
    }
  }

  active_us = static_cast<double>(ticks) * 1.0e6 / kTicksPerSecond;
  const auto start_ms = started * 1000U / static_cast<uint64_t>(kTicksPerSecond);

  if (now_ms > 0U) {
    diag.uptime_ms = now_ms >= start_ms ? static_cast<int64_t>(now_ms - start_ms) : 0;
  }

  return !zombie || diag.threads > 1;
}
#endif

static uint64_t process_clock_ms() {
#ifdef _WIN32
  FILETIME now{};
  ::GetSystemTimeAsFileTime(&now);
  return file_time_ticks(now) / 10'000U;
#elif defined(__APPLE__)
  return ElapsedTimer::get_sys_timestamp(ElapsedTimer::kMilli, false);
#elif defined(__linux__) && defined(CLOCK_BOOTTIME)
  struct timespec boot{};

  if (::clock_gettime(CLOCK_BOOTTIME, &boot) != 0) {
    return 0U;
  }

  return static_cast<uint64_t>(boot.tv_sec) * 1000U + static_cast<uint64_t>(boot.tv_nsec) / 1000000U;
#else
  return 0U;
#endif
}

void LauncherProcessSampler::sample(std::vector<Launcher::ProcessDiag>& processes) {
  static constexpr uint64_t kRefreshUs = 200'000U;
  std::unordered_map<int64_t, Sample> fresh;
  std::unique_lock lock(mtx_);
  const auto now_us = ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMicro, false);

  if (now_us >= next_refresh_us_) {
    next_refresh_us_ = now_us + kRefreshUs;
    lock.unlock();
    const auto now_ms = process_clock_ms();
    fresh.reserve(processes.size());

    for (const auto& process : processes) {
      auto& sample = fresh[process.pid];
      sample.diag.pid = process.pid;

      if (process.pid <= 0 || !read_process(sample.diag, now_ms, sample.started, sample.active_us)) {
        fresh.erase(process.pid);
      }
    }

#ifdef _WIN32
    const HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);

    if (snapshot != INVALID_HANDLE_VALUE) {
      PROCESSENTRY32W entry{};
      entry.dwSize = sizeof(entry);

      if (::Process32FirstW(snapshot, &entry)) {
        do {
          const auto it = fresh.find(entry.th32ProcessID);

          if (it != fresh.end()) {
            it->second.diag.threads = static_cast<int32_t>(entry.cntThreads);
          }
        } while (::Process32NextW(snapshot, &entry));
      }

      ::CloseHandle(snapshot);
    }
#endif

    lock.lock();

    if (now_us > sampled_us_) {
      for (auto& [pid, current] : fresh) {
        const auto it = samples_.find(pid);

        if (it != samples_.end() && current.started == it->second.started &&
            current.active_us >= it->second.active_us) {
          current.diag.cpu_percent = 100.0 * (current.active_us - it->second.active_us) / (now_us - sampled_us_);
        }
      }

      samples_.swap(fresh);
      sampled_us_ = now_us;
    }
  }

  const Launcher::ProcessDiag unavailable;

  for (auto& process : processes) {
    const auto it = samples_.find(process.pid);
    const auto& diag = it != samples_.end() ? it->second.diag : unavailable;
    process.cpu_percent = diag.cpu_percent;
    process.rss_bytes = diag.rss_bytes;
    process.threads = diag.threads;
    process.uptime_ms = diag.uptime_ms;
  }
}

#else

void LauncherProcessSampler::sample(std::vector<Launcher::ProcessDiag>&) {}

#endif

}  // namespace vlink
