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

#include "./base/utils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <new>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "./base/condition_variable.h"
#include "./base/helpers.h"
#include "./base/memory_pool.h"

#if __has_include(<unistd.h>)
#include <unistd.h>
#endif

#ifdef _WIN32

#include <unordered_map>

#ifndef _WINSOCK2API_
#include <winsock2.h>
#endif

#include <Windows.h>
#include <Ws2tcpip.h>
#include <iphlpapi.h>
#include <iptypes.h>
#include <mbctype.h>
#include <process.h>
#include <psapi.h>
#include <tlhelp32.h>

// #pragma comment(lib, "Iphlpapi.lib")
// #pragma comment(lib, "ws2_32.lib")

#if defined(__MINGW32__) && defined(_GLIBCXX_GCC_GTHR_POSIX_H)
#include <pthread.h>
#endif

#else

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <termios.h>

#include <cstdlib>

#if defined(__linux__)
#include <malloc.h>
#include <sys/syscall.h>
#elif defined(__FreeBSD__)
#include <pthread_np.h>
#include <sys/sysctl.h>
#elif defined(__ANDROID__)
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <sys/sysctl.h>
#elif defined(__QNX__)
#include <devctl.h>
#include <net/if_dl.h>
#include <process.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>
#include <sys/syspage.h>
#endif

#endif

#ifdef __CYGWIN__
#include <Windows.h>
#endif

namespace vlink {

namespace Utils {

std::string get_app_path() noexcept {
  static std::string file_path;
  static std::once_flag flag;

  static auto trim_trailing = [](char* buffer, size_t size) -> size_t {
    while (size > 0 && (buffer[size - 1] == '\n' || buffer[size - 1] == '\r' || buffer[size - 1] == ' ' ||
                        buffer[size - 1] == '\0')) {
      --size;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    buffer[size] = '\0';

    return size;
  };

  static auto resolve_path = [](const char* path, std::string& result) -> bool {
#if defined(_WIN32) || defined(__CYGWIN__)
    char resolved[MAX_PATH] = {0};
    auto len = ::GetFullPathNameA(path, sizeof(resolved), resolved, nullptr);

    if (len > 0 && len < MAX_PATH) {
      result.assign(resolved, len);
      std::replace(result.begin(), result.end(), '\\', '/');
      return true;
    }
#else
    char resolved[PATH_MAX] = {0};

    if (::realpath(path, resolved) != nullptr) {
      result.assign(resolved);
      return true;
    }
#endif

    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  };

  std::call_once(flag, []() {
#if defined(_WIN32) || defined(__CYGWIN__)
    char buffer[MAX_PATH] = {0};
    auto size = ::GetModuleFileNameA(nullptr, buffer, sizeof(buffer));

    if VLIKELY (size > 0 && size < MAX_PATH) {
      trim_trailing(buffer, size);

      if (!resolve_path(buffer, file_path)) {
        file_path.assign(buffer);
        std::replace(file_path.begin(), file_path.end(), '\\', '/');
      }
    }
#elif defined(__linux__)
    char buffer[PATH_MAX] = {0};
    auto size = ::readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);

    if VLIKELY (size > 0 && size < PATH_MAX) {
      trim_trailing(buffer, static_cast<size_t>(size));

      if (!resolve_path(buffer, file_path)) {
        file_path.assign(buffer);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }
    }
#elif defined(__FreeBSD__)
    char buffer[PATH_MAX] = {0};
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1};
    size_t len = sizeof(buffer);

    if VLIKELY (sysctl(mib, 4, buffer, &len, nullptr, 0) == 0 && len > 0) {
      if (buffer[len - 1] == '\0') {
        --len;
      }

      trim_trailing(buffer, len);

      if (!resolve_path(buffer, file_path)) {
        file_path.assign(buffer);
      }
    }
#elif defined(__QNX__)
    char buffer[PATH_MAX] = {0};
    FILE* fp = ::fopen("/proc/self/exefile", "r");

    if VLIKELY (fp) {
      auto size = ::fread(buffer, 1, sizeof(buffer) - 1, fp);
      ::fclose(fp);

      trim_trailing(buffer, size);

      if (!resolve_path(buffer, file_path)) {
        file_path.assign(buffer);
      }
    }
#elif defined(__APPLE__)
    char buffer[PATH_MAX] = {0};
    uint32_t size = sizeof(buffer);

    if VLIKELY (::_NSGetExecutablePath(buffer, &size) == 0) {
      trim_trailing(buffer, std::strlen(buffer));

      if (!resolve_path(buffer, file_path)) {
        file_path.assign(buffer);
      }
    }
#endif
  });

  return file_path;
}

std::string get_app_dir() noexcept {
  std::string path = get_app_path();

  if VUNLIKELY (path.empty()) {
    return path;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  return path.substr(0, path.rfind('/'));
}

std::string get_app_name() noexcept {
  std::string path = get_app_path();

  if VUNLIKELY (path.empty()) {
    return path;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  std::string app_name = path.substr(path.rfind('/') + 1, path.length());

#if defined(_WIN32) || defined(__CYGWIN__)
  static std::string exe_suffix = ".exe";

  if (app_name.length() > exe_suffix.length() &&
      app_name.compare(app_name.length() - exe_suffix.length(), exe_suffix.length(), exe_suffix) == 0) {
    app_name = app_name.substr(0, app_name.length() - exe_suffix.length());
  }
#endif

  return app_name;
}

std::string get_host_name() noexcept {
#ifdef _WIN32
  DWORD size = 0U;
  (void)::GetComputerNameExW(ComputerNameDnsHostname, nullptr, &size);

  if VUNLIKELY (size <= 1U) {
    return "";  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  std::wstring hostname(size, L'\0');

  if VLIKELY (::GetComputerNameExW(ComputerNameDnsHostname, hostname.data(), &size) != FALSE && size > 0U) {
    hostname.resize(size);
    return Helpers::wstring_to_string(hostname);
  }

  return "";  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
#else
  char hostname[256] = {};

  if VLIKELY (::gethostname(hostname, sizeof(hostname) - 1) == 0) {
    return hostname;
  } else {
    return "";  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }
#endif
}

int32_t get_pid() noexcept {
#ifdef _WIN32
  return static_cast<int32_t>(_getpid());
#else
  return static_cast<int32_t>(getpid());
#endif
}

std::string get_pid_str() noexcept { return std::to_string(get_pid()); }

uint64_t get_process_start_time(int32_t pid) noexcept {
  if VUNLIKELY (pid <= 0) {
    return 0;
  }

#if defined(_WIN32)
  HANDLE handle = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));

  if (!handle) {
    return ::GetLastError() == ERROR_INVALID_PARAMETER ? 0 : kUnknownProcessStartTime;
  }

  FILETIME creation_time{};
  FILETIME exit_time{};
  FILETIME kernel_time{};
  FILETIME user_time{};
  const bool exited = ::WaitForSingleObject(handle, 0) == WAIT_OBJECT_0;
  const bool timed = !exited && ::GetProcessTimes(handle, &creation_time, &exit_time, &kernel_time, &user_time);
  ::CloseHandle(handle);

  if (exited) {
    return 0;
  }

  const uint64_t start_time = (static_cast<uint64_t>(creation_time.dwHighDateTime) << 32) | creation_time.dwLowDateTime;
  return timed && start_time != 0 ? start_time : kUnknownProcessStartTime;
#elif defined(__APPLE__)
  struct kinfo_proc info{};
  size_t length = sizeof(info);
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(pid)};

  if (::sysctl(mib, 4, &info, &length, nullptr, 0) != 0) {
    return kUnknownProcessStartTime;
  }

  if (length == 0 || info.kp_proc.p_stat == SZOMB) {
    return 0;
  }

  const uint64_t start_time = static_cast<uint64_t>(info.kp_proc.p_starttime.tv_sec) * 1000000ULL +
                              static_cast<uint64_t>(info.kp_proc.p_starttime.tv_usec);
  return start_time != 0 ? start_time : kUnknownProcessStartTime;
#elif defined(__QNX__)
  char path[64];
  std::snprintf(path, sizeof(path), "/proc/%d/as", static_cast<int>(pid));
  const int fd = ::open(path, O_RDONLY);

  if (fd == -1) {
    return errno == ENOENT ? 0 : kUnknownProcessStartTime;
  }

  procfs_info info{};
  const int result = ::devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), nullptr);
  ::close(fd);

  if (result != EOK || info.start_time == 0) {
    return kUnknownProcessStartTime;
  }

  return (info.flags & _NTO_PF_ZOMBIE) != 0 ? 0 : static_cast<uint64_t>(info.start_time);
#else
  char path[64];
  std::snprintf(path, sizeof(path), "/proc/%d/stat", static_cast<int>(pid));
  const int fd = ::open(path, O_RDONLY | O_CLOEXEC);

  if (fd == -1) {
    return ::kill(static_cast<pid_t>(pid), 0) == -1 && errno == ESRCH ? 0 : kUnknownProcessStartTime;
  }

  char line[1024];
  const ssize_t length = ::read(fd, line, sizeof(line) - 1);
  ::close(fd);

  if (length <= 0) {
    return kUnknownProcessStartTime;
  }

  line[length] = '\0';
  const char* cursor = std::strrchr(line, ')');

  if (!cursor || cursor[1] != ' ') {
    return kUnknownProcessStartTime;
  }

  cursor += 2;

  if (*cursor == 'X') {
    return 0;
  }

  const bool zombie = *cursor == 'Z';
  uint64_t threads = 0;

  for (int field = 3; field < 22; ++field) {
    cursor = std::strchr(cursor, ' ');

    if (!cursor) {
      return kUnknownProcessStartTime;
    }

    ++cursor;

    if (field == 19) {
      threads = std::strtoull(cursor, nullptr, 10);
    }
  }

  if (zombie && threads <= 1) {
    return 0;
  }

  const uint64_t start_time = std::strtoull(cursor, nullptr, 10);
  return start_time != 0 ? start_time : kUnknownProcessStartTime;
#endif
}

std::string get_tmp_dir() noexcept {
  static std::string env_tmp_dir = get_env("VLINK_TMP_DIR");

  if (!env_tmp_dir.empty()) {
    return env_tmp_dir;
  }

  std::string tmp_dir;

#if defined(__QNX__)
  tmp_dir = "/var/log";
#else
  try {
    tmp_dir = std::filesystem::temp_directory_path().string();
  } catch (std::filesystem::filesystem_error&) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    tmp_dir = "/tmp";                             // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
#endif

#if defined(_WIN32) || defined(__CYGWIN__)
  std::replace(tmp_dir.begin(), tmp_dir.end(), '\\', '/');

  if (!tmp_dir.empty() && tmp_dir.back() == '/') {
    tmp_dir.pop_back();
  }
#endif

  return tmp_dir;
}

std::string get_env(const std::string& key, const std::string& default_value) noexcept {
#ifdef _WIN32
  const auto name = Helpers::string_to_wstring(key);
  const DWORD size = ::GetEnvironmentVariableW(name.c_str(), nullptr, 0);

  if (size == 0U) {
    return default_value;
  }

  std::wstring value(size, L'\0');
  const DWORD length = ::GetEnvironmentVariableW(name.c_str(), value.data(), size);

  if VUNLIKELY (length >= size) {
    return default_value;
  }

  value.resize(length);
  return Helpers::wstring_to_string(value);
#else
  const char* value = std::getenv(key.c_str());

  if (!value) {
    return default_value;
  }

  return std::string(value);
#endif
}

bool set_env(const std::string& key, const std::string& value, bool force) noexcept {
#ifdef _WIN32
  const auto name = Helpers::string_to_wstring(key);

  if (!force && ::GetEnvironmentVariableW(name.c_str(), nullptr, 0) != 0U) {
    return true;
  }

  if VUNLIKELY (::_wputenv_s(name.c_str(), Helpers::string_to_wstring(value).c_str()) != 0) {
    return false;
  }

  return !value.empty() || ::SetEnvironmentVariableW(name.c_str(), L"") != FALSE;
#else
  return ::setenv(key.c_str(), value.c_str(), static_cast<int>(force)) == 0;
#endif
}

bool unset_env(const std::string& key) noexcept {
#ifdef _WIN32
  const auto name = Helpers::string_to_wstring(key);

  if (::GetEnvironmentVariableW(name.c_str(), nullptr, 0) == 1U) {
    return ::SetEnvironmentVariableW(name.c_str(), nullptr) != FALSE;
  }

  return ::_wputenv_s(name.c_str(), L"") == 0;
#else
  return ::unsetenv(key.c_str()) == 0;
#endif
}

bool is_ignored_iface_name(const char* name) noexcept {
  if VUNLIKELY (!name) {
    return true;
  }

  switch (name[0]) {
    case 'l': {
      // if (std::strcmp(name, "lo") == 0) {
      //   return true;
      // }

      // if (std::strncmp(name, "lo0", 3) == 0) {
      //   return true;
      // }

      if (std::strncmp(name, "l2tp", 4) == 0) {
        return true;
      }

      if (std::strncmp(name, "lxc", 3) == 0) {
        return true;
      }

      if (std::strncmp(name, "llw", 3) == 0) {
        return true;
      }

      return false;
    }

    case 'v': {
      if (std::strncmp(name, "vmnet", 5) == 0) {
        return true;
      }

      if (std::strncmp(name, "veth", 4) == 0) {
        return true;
      }

      if (std::strncmp(name, "virbr", 5) == 0) {
        return true;
      }

      if (std::strncmp(name, "vboxnet", 7) == 0) {
        return true;
      }

      if (std::strncmp(name, "vti", 3) == 0) {
        return true;
      }

      if (std::strncmp(name, "vrf", 3) == 0) {
        return true;
      }

      if (std::strncmp(name, "vxlan", 5) == 0) {
        return true;
      }

      return false;
    }

    case 'b': {
      if (std::strncmp(name, "br-", 3) == 0) {
        return true;
      }

      if (std::strncmp(name, "bridge", 6) == 0) {
        return true;
      }

      return false;
    }

    case 'd': {
      if (std::strncmp(name, "docker", 6) == 0) {
        return true;
      }

      return false;
    }

    case 'p': {
      if (std::strncmp(name, "podman", 6) == 0) {
        return true;
      }

      if (std::strncmp(name, "ppp", 3) == 0) {
        return true;
      }

      if (std::strncmp(name, "pptp", 4) == 0) {
        return true;
      }

      if (std::strncmp(name, "patch-", 6) == 0) {
        return true;
      }

      return false;
    }

    case 'o': {
      if (std::strncmp(name, "ovs", 3) == 0) {
        return true;
      }

      return false;
    }

    case 'c': {
      if (std::strncmp(name, "cni", 3) == 0) {
        return true;
      }

      if (std::strncmp(name, "cali", 4) == 0) {
        return true;
      }

      if (std::strncmp(name, "cri", 3) == 0) {
        return true;
      }

      return false;
    }

    case 'f': {
      if (std::strncmp(name, "flannel", 7) == 0) {
        return true;
      }

      if (std::strncmp(name, "fwln", 4) == 0) {
        return true;
      }

      if (std::strncmp(name, "fwpr", 4) == 0) {
        return true;
      }

      return false;
    }

    case 'q': {
      if (std::strncmp(name, "qbr", 3) == 0) {
        return true;
      }

      if (std::strncmp(name, "qvb", 3) == 0) {
        return true;
      }

      if (std::strncmp(name, "qvo", 3) == 0) {
        return true;
      }

      if (std::strncmp(name, "qr-", 3) == 0) {
        return true;
      }

      if (std::strncmp(name, "qg-", 3) == 0) {
        return true;
      }

      return false;
    }

    case 't': {
      if (std::strncmp(name, "tun", 3) == 0) {
        return true;
      }

      if (std::strncmp(name, "tap", 3) == 0) {
        return true;
      }

      if (std::strncmp(name, "tailscale", 9) == 0) {
        return true;
      }

      return false;
    }

    case 'w': {
      if (std::strncmp(name, "wg", 2) == 0) {
        return true;
      }

      if (std::strncmp(name, "weave", 5) == 0) {
        return true;
      }

      if (std::strncmp(name, "wlanmon", 7) == 0) {
        return true;
      }

      return false;
    }

    case 'z': {
      if (std::strncmp(name, "zt", 2) == 0) {
        return true;
      }

      if (std::strncmp(name, "zerotier", 8) == 0) {
        return true;
      }

      return false;
    }

    case 'i': {
      if (std::strncmp(name, "ipip", 4) == 0) {
        return true;
      }

      if (std::strncmp(name, "ip_vti", 6) == 0) {
        return true;
      }

      if (std::strncmp(name, "ip6_vti", 7) == 0) {
        return true;
      }

      if (std::strncmp(name, "ipvlan", 6) == 0) {
        return true;
      }

      return false;
    }

    case 'g': {
      if (std::strncmp(name, "gre", 3) == 0) {
        return true;
      }

      if (std::strncmp(name, "gretap", 6) == 0) {
        return true;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      if (std::strncmp(name, "gif", 3) == 0) {
        return true;
      }

      return false;
    }

    case 'e': {
      if (std::strncmp(name, "erspan", 6) == 0) {
        return true;
      }

      return false;
    }

    case 'k': {
      if (std::strncmp(name, "kube-ipvs", 9) == 0) {
        return true;
      }

      return false;
    }

    case 'm': {
      if (std::strncmp(name, "macvlan", 7) == 0) {
        return true;
      }

      if (std::strncmp(name, "mon", 3) == 0) {
        return true;
      }

      return false;
    }

    case 's': {
      if (std::strncmp(name, "sit", 3) == 0) {
        return true;
      }

      return false;
    }

    case 'u': {
      if (std::strncmp(name, "utun", 4) == 0) {
        return true;
      }

      return false;
    }

    case 'a': {
      if (std::strncmp(name, "awdl", 4) == 0) {
        return true;
      }

      return false;
    }

    default: {
      return false;
    }
  }
}

bool ip_less(const std::string& lhs, const std::string& rhs) noexcept {
  const bool lhs_ipv6 = lhs.find(':') != std::string::npos;
  const bool rhs_ipv6 = rhs.find(':') != std::string::npos;

  if VUNLIKELY (lhs_ipv6 != rhs_ipv6) {
    return !lhs_ipv6;
  }

  std::array<uint8_t, 16> lhs_bytes{};
  std::array<uint8_t, 16> rhs_bytes{};
  const int family = lhs_ipv6 ? AF_INET6 : AF_INET;

  inet_pton(family, lhs.c_str(), lhs_bytes.data());
  inet_pton(family, rhs.c_str(), rhs_bytes.data());

  return lhs_bytes < rhs_bytes;
}

std::vector<std::string> get_all_ipv4_address(bool filter_available) noexcept {
  std::vector<std::string> ip_addresses;

#ifdef _WIN32
  PIP_ADAPTER_ADDRESSES p_addresses = nullptr;
  ULONG out_buf_len = 0;
  DWORD ret = 0;

  ret = ::GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, nullptr, p_addresses, &out_buf_len);

  if (ret == ERROR_BUFFER_OVERFLOW) {
    // NOLINTNEXTLINE(bugprone-unhandled-exception-at-new)
    p_addresses = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(new char[out_buf_len]);

    ret = ::GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, nullptr, p_addresses, &out_buf_len);

    if (ret == NO_ERROR) {
      char ip_buffer[INET_ADDRSTRLEN];

      for (auto* p_curr_addresses = p_addresses; p_curr_addresses != nullptr;
           p_curr_addresses = p_curr_addresses->Next) {
        if (p_curr_addresses->OperStatus != IfOperStatusUp) {
          continue;
        }

        if (filter_available) {
          bool is_physical_eth_or_wifi =
              (p_curr_addresses->IfType == IF_TYPE_ETHERNET_CSMACD) || (p_curr_addresses->IfType == IF_TYPE_IEEE80211);

          bool is_virtual_or_tunnel_iftype =
              (p_curr_addresses->IfType == IF_TYPE_TUNNEL || p_curr_addresses->IfType == IF_TYPE_PPP ||
               p_curr_addresses->IfType == IF_TYPE_PROP_VIRTUAL);

          if (!is_physical_eth_or_wifi && is_virtual_or_tunnel_iftype) {
            continue;
          }
        }

        for (auto* p_unicast = p_curr_addresses->FirstUnicastAddress; p_unicast != nullptr;
             p_unicast = p_unicast->Next) {
          sockaddr* sockaddr = p_unicast->Address.lpSockaddr;

          if VLIKELY (::inet_ntop(AF_INET, &(reinterpret_cast<sockaddr_in*>(sockaddr)->sin_addr), ip_buffer,
                                  INET_ADDRSTRLEN) != nullptr) {
            ip_addresses.emplace_back(ip_buffer);
          }
        }
      }
    }

    delete[] reinterpret_cast<char*>(p_addresses);
  }
#else
  struct ifaddrs* if_addr_struct = nullptr;
  struct ifaddrs* ifa = nullptr;
  void* tmp_addr_ptr = nullptr;

  ::getifaddrs(&if_addr_struct);

  char ip_buffer[INET_ADDRSTRLEN];

  for (ifa = if_addr_struct; ifa != nullptr; ifa = ifa->ifa_next) {
    if (ifa->ifa_addr == nullptr || !(ifa->ifa_flags & IFF_UP)) {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if (ifa->ifa_addr->sa_family != AF_INET) {
      continue;
    }

    if (filter_available && is_ignored_iface_name(ifa->ifa_name)) {
      continue;
    }

    // NOLINTNEXTLINE(readability-redundant-parentheses)
    tmp_addr_ptr = &(reinterpret_cast<struct sockaddr_in*>(ifa->ifa_addr)->sin_addr);

    if VLIKELY (::inet_ntop(AF_INET, tmp_addr_ptr, ip_buffer, INET_ADDRSTRLEN) != nullptr) {
      ip_addresses.emplace_back(ip_buffer);
    }
  }

  if (if_addr_struct != nullptr) {
    ::freeifaddrs(if_addr_struct);
  }
#endif

  return ip_addresses;
}

std::vector<std::string> get_all_ipv6_address(bool filter_available) noexcept {
  std::vector<std::string> ip_addresses;

#ifdef _WIN32
  PIP_ADAPTER_ADDRESSES p_addresses = nullptr;
  ULONG out_buf_len = 0;
  DWORD ret = 0;

  ret = ::GetAdaptersAddresses(AF_INET6, GAA_FLAG_INCLUDE_PREFIX, nullptr, p_addresses, &out_buf_len);

  if (ret == ERROR_BUFFER_OVERFLOW) {
    // NOLINTNEXTLINE(bugprone-unhandled-exception-at-new)
    p_addresses = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(new char[out_buf_len]);

    ret = ::GetAdaptersAddresses(AF_INET6, GAA_FLAG_INCLUDE_PREFIX, nullptr, p_addresses, &out_buf_len);

    if (ret == NO_ERROR) {
      char ip_buffer[INET6_ADDRSTRLEN];

      for (auto* p_curr_addresses = p_addresses; p_curr_addresses != nullptr;
           p_curr_addresses = p_curr_addresses->Next) {
        if (p_curr_addresses->OperStatus != IfOperStatusUp) {
          continue;
        }

        if (filter_available) {
          bool is_physical_eth_or_wifi =
              (p_curr_addresses->IfType == IF_TYPE_ETHERNET_CSMACD) || (p_curr_addresses->IfType == IF_TYPE_IEEE80211);

          bool is_virtual_or_tunnel_iftype =
              (p_curr_addresses->IfType == IF_TYPE_TUNNEL || p_curr_addresses->IfType == IF_TYPE_PPP ||
               p_curr_addresses->IfType == IF_TYPE_PROP_VIRTUAL);

          if (!is_physical_eth_or_wifi && is_virtual_or_tunnel_iftype) {
            continue;
          }
        }

        for (auto* p_unicast = p_curr_addresses->FirstUnicastAddress; p_unicast != nullptr;
             p_unicast = p_unicast->Next) {
          sockaddr* sockaddr = p_unicast->Address.lpSockaddr;

          if VLIKELY (::inet_ntop(AF_INET6, &(reinterpret_cast<sockaddr_in6*>(sockaddr)->sin6_addr), ip_buffer,
                                  INET6_ADDRSTRLEN) != nullptr) {
            ip_addresses.emplace_back(ip_buffer);
          }
        }
      }
    }

    delete[] reinterpret_cast<char*>(p_addresses);
  }
#else
  struct ifaddrs* if_addr_struct = nullptr;
  struct ifaddrs* ifa = nullptr;
  void* tmp_addr_ptr = nullptr;

  ::getifaddrs(&if_addr_struct);

  char ip_buffer[INET6_ADDRSTRLEN];

  for (ifa = if_addr_struct; ifa != nullptr; ifa = ifa->ifa_next) {
    if (ifa->ifa_addr == nullptr || !(ifa->ifa_flags & IFF_UP)) {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if (ifa->ifa_addr->sa_family != AF_INET6) {
      continue;
    }

    if (filter_available && is_ignored_iface_name(ifa->ifa_name)) {
      continue;
    }

    // NOLINTNEXTLINE(readability-redundant-parentheses)
    tmp_addr_ptr = &(reinterpret_cast<struct sockaddr_in6*>(ifa->ifa_addr)->sin6_addr);

    if VLIKELY (::inet_ntop(AF_INET6, tmp_addr_ptr, ip_buffer, INET6_ADDRSTRLEN) != nullptr) {
      ip_addresses.emplace_back(ip_buffer);
    }
  }

  if (if_addr_struct != nullptr) {
    ::freeifaddrs(if_addr_struct);
  }
#endif

  return ip_addresses;
}

std::string get_interface_name_by_ipv4(const std::string& ipv4) noexcept {
#ifdef _WIN32
  ULONG buf_size = 15 * 1024;
  std::vector<BYTE> buf(buf_size);
  PIP_ADAPTER_ADDRESSES adapters = nullptr;

  ULONG ret = ERROR_BUFFER_OVERFLOW;

  for (int retry = 0; retry < 3 && ret == ERROR_BUFFER_OVERFLOW; ++retry) {
    buf.resize(buf_size);
    adapters = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
    ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, nullptr, adapters, &buf_size);
  }

  if (ret != NO_ERROR) {
    return {};
  }

  char addr_str[INET_ADDRSTRLEN] = {};

  for (auto* adapter = adapters; adapter; adapter = adapter->Next) {
    for (auto* ua = adapter->FirstUnicastAddress; ua; ua = ua->Next) {
      auto* sa = ua->Address.lpSockaddr;

      if (sa->sa_family != AF_INET) {
        continue;
      }

      addr_str[0] = '\0';
      ::inet_ntop(AF_INET, &(reinterpret_cast<sockaddr_in*>(sa)->sin_addr), addr_str, sizeof(addr_str));

      if (ipv4 == addr_str) {
        int len = WideCharToMultiByte(CP_UTF8, 0, adapter->FriendlyName, -1, nullptr, 0, nullptr, nullptr);

        if (len <= 0) {
          return {};
        }

        std::string name(len - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, adapter->FriendlyName, -1, name.data(), len, nullptr, nullptr);

        return name;
      }
    }
  }
#else
  struct ifaddrs* ifaddr = nullptr;

  if (::getifaddrs(&ifaddr) != 0) {
    return {};  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  char addr_str[INET_ADDRSTRLEN] = {};

  for (auto* ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
    if (!ifa->ifa_addr || !ifa->ifa_name) {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if (ifa->ifa_addr->sa_family != AF_INET) {
      continue;
    }

    addr_str[0] = '\0';
    // NOLINTNEXTLINE(readability-redundant-parentheses)
    ::inet_ntop(AF_INET, &(reinterpret_cast<sockaddr_in*>(ifa->ifa_addr)->sin_addr), addr_str, sizeof(addr_str));

    if (ipv4 == addr_str) {
      std::string name(ifa->ifa_name);
      ::freeifaddrs(ifaddr);

      return name;
    }
  }

  ::freeifaddrs(ifaddr);
#endif
  return {};
}

std::string get_interface_name_by_ipv6(const std::string& ipv6) noexcept {
#ifdef _WIN32
  ULONG buf_size = 15 * 1024;
  std::vector<BYTE> buf(buf_size);
  PIP_ADAPTER_ADDRESSES adapters = nullptr;

  ULONG ret = ERROR_BUFFER_OVERFLOW;

  for (int retry = 0; retry < 3 && ret == ERROR_BUFFER_OVERFLOW; ++retry) {
    buf.resize(buf_size);
    adapters = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
    ret = GetAdaptersAddresses(AF_INET6, GAA_FLAG_INCLUDE_PREFIX, nullptr, adapters, &buf_size);
  }

  if (ret != NO_ERROR) {
    return {};
  }

  char addr_str[INET6_ADDRSTRLEN] = {};

  for (auto* adapter = adapters; adapter; adapter = adapter->Next) {
    for (auto* ua = adapter->FirstUnicastAddress; ua; ua = ua->Next) {
      auto* sa = ua->Address.lpSockaddr;

      if (sa->sa_family != AF_INET6) {
        continue;
      }

      addr_str[0] = '\0';
      ::inet_ntop(AF_INET6, &(reinterpret_cast<sockaddr_in6*>(sa)->sin6_addr), addr_str, sizeof(addr_str));

      if (ipv6 == addr_str) {
        int len = WideCharToMultiByte(CP_UTF8, 0, adapter->FriendlyName, -1, nullptr, 0, nullptr, nullptr);

        if (len <= 0) {
          return {};
        }

        std::string name(len - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, adapter->FriendlyName, -1, name.data(), len, nullptr, nullptr);

        return name;
      }
    }
  }
#else
  struct ifaddrs* ifaddr = nullptr;

  if (::getifaddrs(&ifaddr) != 0) {
    return {};  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  char addr_str[INET6_ADDRSTRLEN] = {};

  for (auto* ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
    if (!ifa->ifa_addr || !ifa->ifa_name) {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if (ifa->ifa_addr->sa_family != AF_INET6) {
      continue;
    }

    addr_str[0] = '\0';
    // NOLINTNEXTLINE(readability-redundant-parentheses)
    ::inet_ntop(AF_INET6, &(reinterpret_cast<sockaddr_in6*>(ifa->ifa_addr)->sin6_addr), addr_str, sizeof(addr_str));

    if (ipv6 == addr_str) {
      std::string name(ifa->ifa_name);
      ::freeifaddrs(ifaddr);

      return name;
    }
  }

  ::freeifaddrs(ifaddr);
#endif
  return {};
}

std::string get_native_ip() noexcept {
  std::string ip = get_env("VLINK_DDS_NATIVE_IP");

  if (ip.empty()) {
    ip = get_env("VLINK_DISCOVERY_NATIVE_IP");
  }

  if (ip.empty()) {
    return "127.0.0.1";
  }

  return ip;
}

std::vector<std::string> get_dds_default_address(bool filter_available, int max_count) noexcept {
  if VUNLIKELY (max_count <= 0) {
    return {};
  }

  const auto all = get_all_ipv4_address(filter_available);
  std::vector<std::string> list;

  list.reserve(max_count);

  for (const auto& ip : all) {
    if (ip == "127.0.0.1") {
      list.emplace_back("127.0.0.1");
      break;
    }
  }

  for (const auto& ip : all) {
    if (list.size() >= static_cast<size_t>(max_count)) {
      break;
    }

    if (ip == "127.0.0.1") {
      continue;
    } else if (ip == "0.0.0.0") {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    } else if (ip == "10.0.0.100") {
      continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    list.emplace_back(ip);
  }

  return list;
}

bool check_singleton(const std::string& program_name) noexcept {
  std::string check_str;

  if (program_name.empty()) {
    check_str = get_app_name();
  } else {
    check_str = program_name;
  }

#if defined(_WIN32)
  HANDLE h_object = ::CreateMutex(nullptr, FALSE, check_str.c_str());

  if (::GetLastError() == ERROR_ALREADY_EXISTS) {
    ::CloseHandle(h_object);
    return false;
  }
#elif defined(_POSIX_VERSION)
  std::string lock_dir;

  static std::string env_lock_dir = get_env("VLINK_LOCK_DIR");

  if (env_lock_dir.empty()) {
#if defined(__QNX__)
    lock_dir = "/var/lock";
#elif defined(__ANDROID__)
    lock_dir = "/data/local/tmp";
#else
    lock_dir = get_tmp_dir();
#endif
  } else {
    lock_dir = env_lock_dir;
  }

  try {
    if (!std::filesystem::exists(lock_dir)) {
      std::filesystem::create_directories(lock_dir);
    }
    // LCOV_EXCL_START GCOVR_EXCL_START
  } catch (std::filesystem::filesystem_error&) {
    std::cerr << "Can not create lock dir." << std::endl;
    return false;
  }
  // LCOV_EXCL_STOP GCOVR_EXCL_STOP

  std::string lock_path = lock_dir + "/" + check_str + ".lock";

  int fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0666);

  if VUNLIKELY (fd < 0) {
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if VUNLIKELY (::flock(fd, LOCK_EX | LOCK_NB) == -1) {
    ::close(fd);
    return false;
  }
#endif

  return true;
}

bool wait_for_device(const std::string& path, int timeout_ms, int poll_ms) noexcept {
  if VUNLIKELY (path.empty()) {
    return false;
  }

  auto start_time = std::chrono::steady_clock::now();

  for (;;) {
    try {
      if (std::filesystem::exists(path)) {
        return true;
      }
    } catch (std::filesystem::filesystem_error&) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

    auto current_time = std::chrono::steady_clock::now();
    auto elapsed_time = std::chrono::duration_cast<std::chrono::milliseconds>(current_time - start_time);

    if VUNLIKELY (timeout_ms >= 0 && elapsed_time.count() > timeout_ms) {
      return false;
    }

    if VLIKELY (poll_ms >= 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(poll_ms));
    }
  }

  return false;
}

void set_console_utf8_output() noexcept {
#ifdef _WIN32
  ::SetConsoleOutputCP(CP_UTF8);
  ::SetConsoleCP(CP_UTF8);
  // _setmbcp(CP_UTF8);
  // SetThreadLocale(MAKELCID(MAKELANGID(LANG_ENGLISH, SUBLANG_DEFAULT), SORT_DEFAULT));
#endif
}

#ifdef _WIN32
void* windows_thread_handle(std::thread* thread) noexcept {
  if (!thread) {
    return ::GetCurrentThread();
  }

#if defined(__MINGW32__) && defined(_GLIBCXX_GCC_GTHR_POSIX_H)
  return ::pthread_gethandle(thread->native_handle());
#else
  return thread->native_handle();
#endif
}
#endif

bool set_thread_name(const std::string& name, std::thread* thread) noexcept {
#ifdef _WIN32
  const auto wname = Helpers::string_to_wstring(name);
  return SUCCEEDED(::SetThreadDescription(windows_thread_handle(thread), wname.c_str()));
#elif defined(__linux__)
  const auto handle = thread ? thread->native_handle() : ::pthread_self();

  if VUNLIKELY (name.size() > 15U) {
    char truncated[16];
    std::memcpy(truncated, name.data(), 15U);
    truncated[15] = '\0';
    return ::pthread_setname_np(handle, truncated) == 0;
  }

  return ::pthread_setname_np(handle, name.c_str()) == 0;
#elif defined(__QNX__)
  const auto handle = thread ? thread->native_handle() : ::pthread_self();
  return ::pthread_setname_np(handle, name.c_str()) == 0;
#else
  (void)name;
  (void)thread;
  return false;
#endif
}

bool set_thread_priority(int priority_level, int policy, std::thread* thread) noexcept {
#ifdef _WIN32
  (void)policy;
  return ::SetThreadPriority(windows_thread_handle(thread), priority_level) != FALSE;
#elif defined(__linux__) || defined(__QNX__) || defined(__APPLE__)
  const auto handle = thread ? thread->native_handle() : ::pthread_self();
  sched_param sch{};

  if (policy < 0 && ::pthread_getschedparam(handle, &policy, &sch) != 0) {
    return false;
  }

  sch.sched_priority = priority_level;
  return ::pthread_setschedparam(handle, policy, &sch) == 0;
#else
  (void)priority_level;
  (void)policy;
  (void)thread;
  return false;
#endif
}

bool set_thread_affinity(const uint32_t* cpus, size_t count, std::thread* thread) noexcept {
  if VUNLIKELY (cpus == nullptr || count == 0U) {
    return false;
  }

#if defined(__linux__)
  cpu_set_t requested;
  CPU_ZERO(&requested);

  for (size_t i = 0; i < count; ++i) {
    if VUNLIKELY (cpus[i] >= CPU_SETSIZE) {
      return false;
    }

    CPU_SET(cpus[i], &requested);
  }

  cpu_set_t effective;
#ifdef __ANDROID__
  const pid_t tid = thread ? ::pthread_gettid_np(thread->native_handle()) : 0;
  return ::sched_setaffinity(tid, sizeof(requested), &requested) == 0 &&
         ::sched_getaffinity(tid, sizeof(effective), &effective) == 0 && CPU_EQUAL(&requested, &effective);
#else
  const auto handle = thread ? thread->native_handle() : ::pthread_self();
  return ::pthread_setaffinity_np(handle, sizeof(requested), &requested) == 0 &&
         ::pthread_getaffinity_np(handle, sizeof(effective), &effective) == 0 && CPU_EQUAL(&requested, &effective);
#endif
#elif defined(_WIN32) || defined(__QNX__)
  uintptr_t mask = 0U;

  for (size_t i = 0; i < count; ++i) {
    if VUNLIKELY (cpus[i] >= sizeof(mask) * CHAR_BIT) {
      return false;
    }

    mask |= uintptr_t{1} << cpus[i];
  }

#ifdef _WIN32
  return ::SetThreadAffinityMask(windows_thread_handle(thread), mask) != 0;
#else
  return thread == nullptr && mask <= UINT32_MAX && ::ThreadCtl(_NTO_TCTL_RUNMASK, reinterpret_cast<void*>(mask)) == 0;
#endif
#else
  (void)thread;
  return false;
#endif
}

bool set_thread_stick(uint32_t core_mask, std::thread* thread) noexcept {
  std::array<uint32_t, 32> cpus;
  size_t count = 0U;

  for (uint32_t cpu = 0; cpu < cpus.size(); ++cpu) {
    if ((core_mask & (1U << cpu)) != 0U) {
      cpus[count++] = cpu;
    }
  }

  return set_thread_affinity(cpus.data(), count, thread);
}

uint64_t get_native_thread_id() noexcept {
#if defined(_WIN32)
  return static_cast<uint64_t>(::GetCurrentThreadId());
#elif defined(__linux__)
  return static_cast<uint64_t>(::syscall(SYS_gettid));
#elif defined(__FreeBSD__)
  return static_cast<uint64_t>(::pthread_getthreadid_np());
#elif defined(__ANDROID__)
#if defined(__ANDROID_API__) && (__ANDROID_API__ < 21)
#define SYS_gettid __NR_gettid
#endif
  return static_cast<uint64_t>(::syscall(SYS_gettid));
#elif defined(__APPLE__)
  uint64_t tid = 0;

#ifdef MAC_OS_X_VERSION_MAX_ALLOWED
  {
#if (MAC_OS_X_VERSION_MAX_ALLOWED < 1060) || defined(__POWERPC__)
    tid = ::pthread_mach_thread_np(pthread_self());
#elif MAC_OS_X_VERSION_MIN_REQUIRED < 1060

    if (&::pthread_threadid_np) {
      ::pthread_threadid_np(nullptr, &tid);
    } else {
      tid = ::pthread_mach_thread_np(pthread_self());
    }
#else
    ::pthread_threadid_np(nullptr, &tid);
#endif
  }
#else
  ::pthread_threadid_np(nullptr, &tid);
#endif
  return static_cast<size_t>(tid);
#elif defined(__QNX__)
  return ::gettid();
#else
  return static_cast<uint64_t>(std::hash<std::thread::id>()(std::this_thread::get_id()));
#endif
}

bool is_terminating() noexcept {
#if defined(_WIN32)
  using RtlDllShutdownInProgressT = BOOLEAN(NTAPI*)();

  static std::atomic<RtlDllShutdownInProgressT> rtl_dll_shutdown_in_progress{nullptr};
  auto proc = rtl_dll_shutdown_in_progress.load(std::memory_order_relaxed);

  if VUNLIKELY (proc == nullptr) {
    const auto symbol = ::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "RtlDllShutdownInProgress");
    static_assert(sizeof(proc) == sizeof(symbol));
    std::memcpy(&proc, &symbol, sizeof(proc));
    rtl_dll_shutdown_in_progress.store(proc, std::memory_order_relaxed);
  }

  return proc != nullptr && proc() != FALSE;
#else
  return false;
#endif
}

// SignalHelper
struct SignalHelper final {
  bool is_async{false};
  bool pass_through{false};
  MoveFunction<void(int)> terminate_callback{nullptr};
  MoveFunction<void(int)> crash_callback{nullptr};

  static SignalHelper& get() {
    static SignalHelper instance;
    return instance;
  }

  static void on_terminate(int signal) {
    static auto& instance = SignalHelper::get();

#ifndef _WIN32
    if (instance.terminate_callback && !instance.pass_through) {
      struct sigaction act{};
      act.sa_handler = SIG_IGN;
#ifdef __APPLE__
      act.sa_mask = 0;
#else
      ::sigemptyset(&act.sa_mask);
#endif
      ::sigaction(signal, &act, nullptr);
    }
#endif

    auto invoke = [signal]() {
      if (instance.terminate_callback) {
        instance.terminate_callback(signal);
      }

      if (instance.pass_through) {
        ::signal(signal, SIG_DFL);
#ifdef _WIN32
        ::raise(signal);
#else
        ::kill(::getpid(), signal);
#endif
      }
    };

    if (instance.is_async) {
      std::thread thread(std::move(invoke));
      thread.detach();
    } else {
      invoke();
    }
  }

  // LCOV_EXCL_START GCOVR_EXCL_START
  static void on_crash(int signal) {
    static auto& instance = SignalHelper::get();

    if (instance.crash_callback) {
      instance.crash_callback(signal);
    }

#ifndef _WIN32
    ::signal(signal, SIG_DFL);
    ::raise(signal);
#endif
  }
  // LCOV_EXCL_STOP GCOVR_EXCL_STOP

 private:
  SignalHelper() { MemoryPool::global_instance(); }

  ~SignalHelper() = default;
};

void register_terminate_signal(MoveFunction<void(int)>&& callback, bool is_async, bool pass_through) noexcept {
  static auto& instance = SignalHelper::get();

  if VUNLIKELY (!callback) {
    instance.terminate_callback = nullptr;

    ::signal(SIGINT, SIG_DFL);
    ::signal(SIGTERM, SIG_DFL);
#ifndef _WIN32
    ::signal(SIGHUP, SIG_DFL);
#endif

    return;
  }

  instance.terminate_callback = std::move(callback);
  instance.is_async = is_async;
  instance.pass_through = pass_through;

#ifdef _WIN32
  static constexpr size_t kTerminateSignals[] = {SIGINT, SIGTERM};

  for (auto signal : kTerminateSignals) {
    ::signal(signal, SignalHelper::on_terminate);
  }
#else

  static constexpr size_t kTerminateSignals[] = {SIGINT, SIGTERM, SIGHUP};

  struct sigaction act{};

#ifdef SA_RESTART
  act.sa_flags = SA_RESTART;
#else
  act.sa_flags = 0;
#endif

  act.sa_handler = SignalHelper::on_terminate;

#ifdef __APPLE__
  act.sa_mask = 0;
#else
  ::sigemptyset(&act.sa_mask);
#endif

  for (auto signal : kTerminateSignals) {
    ::sigaction(signal, &act, nullptr);
  }
#endif
}

void register_crash_signal(MoveFunction<void(int)>&& callback) noexcept {
  static auto& instance = SignalHelper::get();

  instance.crash_callback = std::move(callback);

#ifdef _WIN32
  static constexpr size_t kCrashSignals[] = {SIGABRT, SIGSEGV, SIGFPE, SIGILL};

  for (auto signal : kCrashSignals) {
    ::signal(signal, SignalHelper::on_crash);
  }
#else

  static constexpr size_t kCrashSignals[] = {SIGABRT, SIGSEGV, SIGFPE, SIGILL, SIGBUS, SIGSYS};

  struct sigaction act{};

  act.sa_flags = SA_RESETHAND;
  act.sa_handler = SignalHelper::on_crash;

#ifdef __APPLE__
  act.sa_mask = 0;
#else
  ::sigemptyset(&act.sa_mask);
#endif

  for (auto signal : kCrashSignals) {
    ::sigaction(signal, &act, nullptr);
  }
#endif
}

// KeyboardHelper
struct KeyboardHelper final {
  std::atomic_bool quit_flag{false};
  std::atomic_bool has_detect{false};

  std::mutex mtx;
  ConditionVariable cv;
  std::thread thread;
  MoveFunction<void(const std::string& key)> callback;

  static KeyboardHelper& get() {
    static KeyboardHelper instance;
    return instance;
  }

 private:
  KeyboardHelper() { MemoryPool::global_instance(); }

  ~KeyboardHelper() {
#ifdef _WIN32
    if (is_terminating()) {
      if (thread.joinable()) {
        thread.detach();
      }

      (void)::new (std::nothrow) auto(std::move(callback));
      return;
    }
#endif

    {
      std::lock_guard lock(mtx);
      quit_flag.store(true, std::memory_order_release);
    }

    cv.notify_all();

    if (thread.joinable()) {
      thread.join();
    }
  }
};

void start_detect_keyboard(MoveFunction<void(const std::string& key)>&& callback, int poll_ms) noexcept {
  static auto& instance = KeyboardHelper::get();

  if (instance.has_detect.load(std::memory_order_acquire)) {
    if (!instance.quit_flag.load(std::memory_order_acquire) || instance.thread.get_id() == std::this_thread::get_id()) {
      return;
    }

    stop_detect_keyboard();
  }

  if (callback) {
    instance.callback = std::move(callback);
  }

  if VUNLIKELY (!instance.callback) {
    return;
  }

#ifndef _WIN32
  if VUNLIKELY (!::isatty(STDIN_FILENO)) {
    return;
  }

  const pid_t fg_pgrp = ::tcgetpgrp(STDIN_FILENO);

  if VUNLIKELY (fg_pgrp != -1 && fg_pgrp != ::getpgrp()) {
    return;
  }

  termios last_ttystate{};

  if VUNLIKELY (::tcgetattr(STDIN_FILENO, &last_ttystate) != 0) {
    return;
  }

  termios tmp_ttystate = last_ttystate;
  tmp_ttystate.c_lflag &= ~(ICANON | ECHO);
  tmp_ttystate.c_cc[VTIME] = 0;
  tmp_ttystate.c_cc[VMIN] = 0;

  if VUNLIKELY (::tcsetattr(STDIN_FILENO, TCSANOW, &tmp_ttystate) != 0) {
    return;
  }
#endif

  instance.quit_flag.store(false, std::memory_order_release);

#ifdef _WIN32
  auto detector = [poll_ms]() {
#else
  auto detector = [poll_ms, last_ttystate]() {
#endif
    std::unique_lock lock(instance.mtx);

#ifdef _WIN32
    HANDLE hconsole = ::GetStdHandle(STD_INPUT_HANDLE);

    DWORD hmode = 0;
    DWORD last_hmode = 0;

    ::GetConsoleMode(hconsole, &hmode);
    last_hmode = hmode;

    hmode &= ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT);
    ::SetConsoleMode(hconsole, hmode);

    while (!instance.quit_flag.load(std::memory_order_acquire)) {
      INPUT_RECORD input_record[128];
      DWORD events = 0;

      auto wait_ret = ::WaitForSingleObject(hconsole, poll_ms / 2);

      if VLIKELY (wait_ret != WAIT_OBJECT_0) {
        instance.cv.wait_for(lock, std::chrono::milliseconds(poll_ms / 2));
        continue;
      }

      if (::ReadConsoleInput(hconsole, input_record, 128, &events)) {
        for (DWORD i = 0; i < events; ++i) {
          if (input_record[i].EventType == KEY_EVENT && input_record[i].Event.KeyEvent.bKeyDown) {
            std::string key;
            auto& event = input_record[i].Event.KeyEvent;

            if (event.uChar.AsciiChar >= 'A' && event.uChar.AsciiChar <= 'Z') {
              key = std::string(1, std::tolower(event.uChar.AsciiChar));
            } else {
              switch (event.wVirtualKeyCode) {
                case VK_UP:
                  key = "up";
                  break;
                case VK_DOWN:
                  key = "down";
                  break;
                case VK_LEFT:
                  key = "left";
                  break;
                case VK_RIGHT:
                  key = "right";
                  break;
                case VK_HOME:
                  key = "home";
                  break;
                case VK_END:
                  key = "end";
                  break;
                case VK_PRIOR:
                  key = "pgup";
                  break;
                case VK_NEXT:
                  key = "pgdown";
                  break;
                case VK_ESCAPE:
                  key = "esc";
                  break;
                case VK_BACK:
                  key = "backspace";
                  break;
                default: {
                  const auto ascii_char = static_cast<unsigned char>(event.uChar.AsciiChar);

                  if (std::isprint(ascii_char)) {
                    key = std::string(1, static_cast<char>(std::tolower(ascii_char)));
                  } else if (ascii_char == '\n' || ascii_char == '\r') {
                    key = "enter";
                  }

                  break;
                }
              }
            }

            if (!key.empty()) {
              instance.callback(key);
            }
          }
        }
      }
    }

    ::SetConsoleMode(hconsole, last_hmode);

    ::FlushConsoleInputBuffer(hconsole);

#else
    int pending_escape_polls = 0;
    std::string pending_input;
    pending_input.reserve(64);

    while (!instance.quit_flag.load(std::memory_order_acquire)) {
      char buffer[64] = {0};
      pollfd pfd{};
      pfd.fd = STDIN_FILENO;
      pfd.events = POLLIN;
      ssize_t size = 0;

      if (::poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN) != 0) {
        size = ::read(STDIN_FILENO, &buffer, sizeof(buffer));  // NOLINT(clang-analyzer-unix.BlockInCriticalSection)
      }

      if VUNLIKELY (size > 0) {
        pending_escape_polls = 0;
        pending_input.append(buffer, static_cast<size_t>(size));

        size_t index = 0;

        while (index < pending_input.size()) {
          if (pending_input[index] == '\033') {
            if (index + 1 >= pending_input.size()) {
              break;
            }

            if (pending_input[index + 1] == 'O') {
              if (index + 2 >= pending_input.size()) {
                break;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
              }

              switch (pending_input[index + 2]) {
                case 'A':
                  instance.callback("up");
                  break;
                case 'B':
                  instance.callback("down");
                  break;
                case 'C':
                  instance.callback("right");
                  break;
                case 'D':
                  instance.callback("left");
                  break;
                case 'H':
                  instance.callback("home");
                  break;
                case 'F':
                  instance.callback("end");
                  break;
                default:  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
                  break;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
              }

              index += 3;

              continue;
            }

            if (pending_input[index + 1] == '[') {
              size_t seq_end = index + 2;

              while (seq_end < pending_input.size() &&
                     !(pending_input[seq_end] >= '@' && pending_input[seq_end] <= '~')) {
                ++seq_end;
              }

              if (seq_end >= pending_input.size()) {
                break;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
              }

              const char key = pending_input[seq_end];

              if (key >= 'A' && key <= 'Z') {
                switch (key) {
                  case 'A':
                    instance.callback("up");
                    break;
                  case 'B':
                    instance.callback("down");
                    break;
                  case 'C':
                    instance.callback("right");
                    break;
                  case 'D':
                    instance.callback("left");
                    break;
                  case 'H':
                    instance.callback("home");
                    break;
                  case 'F':
                    instance.callback("end");
                    break;
                  default:  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
                    break;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
                }
                index = seq_end + 1;
                continue;
              }

              if (key == '~') {
                const std::string code = pending_input.substr(index + 2, seq_end - (index + 2));

                if (code == "1" || code == "7") {
                  instance.callback("home");
                } else if (code == "4" || code == "8") {
                  instance.callback("end");
                } else if (code == "5") {
                  instance.callback("pgup");
                } else if (code == "6") {
                  instance.callback("pgdown");
                }

                index = seq_end + 1;

                continue;
              }

              index = seq_end + 1;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

              continue;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
            }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

            instance.callback("esc");
            ++index;

            continue;
          }

          const auto ch = static_cast<unsigned char>(pending_input[index]);

          if (ch == '\n' || ch == '\r') {
            instance.callback("enter");
          } else if (ch == 0x7f || ch == 0x08) {
            instance.callback("backspace");
          } else if (std::isprint(ch)) {
            instance.callback(std::string(1, static_cast<char>(std::tolower(ch))));
          } else if (ch >= 0xC2 && ch <= 0xF4) {
            size_t utf8_len = 0;

            if ((ch & 0xE0) == 0xC0) {
              utf8_len = 2;
            } else if ((ch & 0xF0) == 0xE0) {
              utf8_len = 3;
            } else if ((ch & 0xF8) == 0xF0) {
              utf8_len = 4;
            }

            if (utf8_len > 0) {
              if (index + utf8_len > pending_input.size()) {
                break;
              }

              bool valid_utf8 = true;

              for (size_t k = 1; k < utf8_len; ++k) {
                if ((static_cast<unsigned char>(pending_input[index + k]) & 0xC0) != 0x80) {
                  valid_utf8 = false;
                  break;
                }
              }

              if (valid_utf8 && utf8_len >= 3) {
                const auto b1 = static_cast<unsigned char>(pending_input[index + 1]);

                if ((ch == 0xE0 && b1 < 0xA0) || (ch == 0xED && b1 >= 0xA0) || (ch == 0xF0 && b1 < 0x90) ||
                    (ch == 0xF4 && b1 >= 0x90)) {
                  valid_utf8 = false;
                }
              }

              if (valid_utf8) {
                instance.callback(pending_input.substr(index, utf8_len));
                index += utf8_len;
                continue;
              }
            }
          }

          ++index;
        }

        if (index > 0) {
          pending_input.erase(0, index);
        }
      } else if (!pending_input.empty()) {
        ++pending_escape_polls;

        if (pending_escape_polls >= 2) {
          if (pending_input == "\033") {
            instance.callback("esc");
          }

          pending_input.clear();
          pending_escape_polls = 0;
        }
      }

      instance.cv.wait_for(lock, std::chrono::milliseconds(poll_ms));
    }

    ::tcsetattr(STDIN_FILENO, TCSANOW, &last_ttystate);
#endif
  };

  try {
    instance.thread = std::thread(std::move(detector));
  } catch (...) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
#ifndef _WIN32
    ::tcsetattr(STDIN_FILENO, TCSANOW, &last_ttystate);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
#endif
    return;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  instance.has_detect.store(true, std::memory_order_release);
}

void stop_detect_keyboard() noexcept {
  static auto& instance = KeyboardHelper::get();

  if (instance.thread.get_id() == std::this_thread::get_id()) {
    instance.quit_flag.store(true, std::memory_order_release);
    return;
  }

  bool expected = true;

  if VUNLIKELY (!instance.has_detect.compare_exchange_strong(expected, false, std::memory_order_acq_rel,
                                                             std::memory_order_relaxed)) {
    return;
  }

  {
    std::lock_guard lock(instance.mtx);
    instance.quit_flag.store(true, std::memory_order_release);
  }

  instance.cv.notify_all();

  if VLIKELY (instance.thread.joinable()) {
    instance.thread.join();
  }
}

std::pair<int, int> get_terminal_size() noexcept {
#ifdef _WIN32
  CONSOLE_SCREEN_BUFFER_INFO size;

  if VLIKELY (::GetConsoleScreenBufferInfo(::GetStdHandle(STD_OUTPUT_HANDLE), &size)) {
    return std::pair<int, int>{size.srWindow.Right - size.srWindow.Left + 1,
                               size.srWindow.Bottom - size.srWindow.Top + 1};
  }
#else
  struct winsize size;

  if VLIKELY (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0 && size.ws_row > 0) {
    return std::pair<int, int>{size.ws_col, size.ws_row};  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if VLIKELY (::ioctl(STDERR_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0 && size.ws_row > 0) {
    return std::pair<int, int>{size.ws_col, size.ws_row};  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if VLIKELY (::ioctl(STDIN_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0 && size.ws_row > 0) {
    return std::pair<int, int>{size.ws_col, size.ws_row};  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  {
    int fd = ::open("/dev/tty", O_RDONLY);

    if VLIKELY (fd >= 0) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      if VLIKELY (::ioctl(fd, TIOCGWINSZ, &size) == 0 && size.ws_col > 0 && size.ws_row > 0) {
        ::close(fd);
        return std::pair<int, int>{size.ws_col, size.ws_row};
      }

      ::close(fd);
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    }
  }
#endif

  return std::pair<int, int>{-1, -1};
}

double get_cpu_usage() noexcept {
  static std::mutex sample_mtx;
  std::lock_guard sample_lock(sample_mtx);

#ifdef _WIN32
  FILETIME idle_time;
  FILETIME kernel_time;
  FILETIME user_time;

  if VUNLIKELY (!GetSystemTimes(&idle_time, &kernel_time, &user_time)) {
    return -1;
  }

  ULARGE_INTEGER idle;
  ULARGE_INTEGER kernel;
  ULARGE_INTEGER user;
  idle.LowPart = idle_time.dwLowDateTime;
  idle.HighPart = idle_time.dwHighDateTime;
  kernel.LowPart = kernel_time.dwLowDateTime;
  kernel.HighPart = kernel_time.dwHighDateTime;
  user.LowPart = user_time.dwLowDateTime;
  user.HighPart = user_time.dwHighDateTime;

  static ULARGE_INTEGER last_idle_time = {{0, 0}};
  static ULARGE_INTEGER last_kernel_time = {{0, 0}};
  static ULARGE_INTEGER last_user_time = {{0, 0}};

  ULARGE_INTEGER total;
  total.QuadPart = (kernel.QuadPart - last_kernel_time.QuadPart) + (user.QuadPart - last_user_time.QuadPart);
  ULARGE_INTEGER idle_diff;
  idle_diff.QuadPart = idle.QuadPart - last_idle_time.QuadPart;

  last_idle_time = idle;
  last_kernel_time = kernel;
  last_user_time = user;

  if VUNLIKELY (total.QuadPart == 0) {
    return -1;
  }

  return (1.0 - (static_cast<double>(idle_diff.QuadPart) / total.QuadPart)) * 100.0;
#elif defined(__linux__)
  std::ifstream cpu_file("/proc/stat");
  std::string line;
  std::getline(cpu_file, line);

  thread_local std::istringstream iss;
  iss.clear();
  iss.str(line);

  std::string cpu;
  uint64_t user = 0;
  uint64_t nice = 0;
  uint64_t system = 0;
  uint64_t idle = 0;
  uint64_t io_wait = 0;
  uint64_t irq = 0;
  uint64_t soft_irq = 0;
  uint64_t steal = 0;

  iss >> cpu >> user >> nice >> system >> idle;

  if VUNLIKELY (!iss || cpu != "cpu") {
    return -1;
  }

  iss >> io_wait >> irq >> soft_irq >> steal;

  static uint64_t last_idle = 0;
  static uint64_t last_total = 0;

  uint64_t idle_all = idle + io_wait;
  uint64_t total = user + nice + system + idle_all + irq + soft_irq + steal;

  if VUNLIKELY (idle_all < last_idle || total < last_total) {
    last_idle = idle_all;
    last_total = total;
    return -1;
  }

  uint64_t idle_diff = idle_all - last_idle;
  uint64_t total_diff = total - last_total;

  last_idle = idle_all;
  last_total = total;

  if VUNLIKELY (total_diff == 0 || idle_diff > total_diff) {
    return -1;
  }

  return (1.0 - static_cast<double>(idle_diff) / total_diff) * 100.0;
#elif defined(__APPLE__)
  host_cpu_load_info_data_t cpu_info;
  mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
  kern_return_t kr = host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)&cpu_info, &count);

  if VUNLIKELY (kr != KERN_SUCCESS) {
    return -1;
  }

  static uint64_t last_user = 0;
  static uint64_t last_nice = 0;
  static uint64_t last_system = 0;
  static uint64_t last_idle = 0;

  uint64_t user = cpu_info.cpu_ticks[CPU_STATE_USER];
  uint64_t nice = cpu_info.cpu_ticks[CPU_STATE_NICE];
  uint64_t system = cpu_info.cpu_ticks[CPU_STATE_SYSTEM];
  uint64_t idle = cpu_info.cpu_ticks[CPU_STATE_IDLE];

  uint64_t total = (user - last_user) + (nice - last_nice) + (system - last_system) + (idle - last_idle);
  uint64_t idle_diff = idle - last_idle;

  last_user = user;
  last_nice = nice;
  last_system = system;
  last_idle = idle;

  if VUNLIKELY (total == 0) {
    return -1;
  }

  return (1.0 - static_cast<double>(idle_diff) / total) * 100.0;
#elif defined(__QNX__)
  uint64_t current_time = 0;

  if VUNLIKELY (::ClockTime(CLOCK_MONOTONIC, nullptr, &current_time) != 0) {
    return -1;
  }

  const uint16_t cpu_count = _syspage_ptr->num_cpu;

  if VUNLIKELY (cpu_count == 0) {
    return -1;
  }

  uint64_t idle_time = 0;

  for (uint16_t cpu = 0; cpu < cpu_count; ++cpu) {
    const int clock_id = ::ClockId(1, static_cast<int>(cpu + 1));
    uint64_t cpu_idle_time = 0;

    if VUNLIKELY (clock_id < 0 || ::ClockTime(clock_id, nullptr, &cpu_idle_time) != 0) {
      return -1;
    }

    idle_time += cpu_idle_time;
  }

  static uint64_t last_time = 0;
  static uint64_t last_idle_time = 0;

  if VUNLIKELY (current_time < last_time || idle_time < last_idle_time) {
    last_time = current_time;
    last_idle_time = idle_time;
    return -1;
  }

  const uint64_t time_diff = current_time - last_time;
  const uint64_t idle_diff = idle_time - last_idle_time;

  last_time = current_time;
  last_idle_time = idle_time;

  const double total_time = static_cast<double>(time_diff) * cpu_count;

  if VUNLIKELY (total_time == 0 || static_cast<double>(idle_diff) > total_time) {
    return -1;
  }

  return (1.0 - static_cast<double>(idle_diff) / total_time) * 100.0;
#else
  return -1;
#endif
}

double get_memory_usage() noexcept {
#ifdef _WIN32
  MEMORYSTATUSEX mem_status;
  mem_status.dwLength = sizeof(MEMORYSTATUSEX);

  if VUNLIKELY (!GlobalMemoryStatusEx(&mem_status) || mem_status.ullTotalPhys == 0) {
    return -1;
  }

  return (static_cast<double>(mem_status.ullTotalPhys - mem_status.ullAvailPhys) / mem_status.ullTotalPhys) * 100.0;
#elif defined(__linux__)
  std::ifstream mem_file("/proc/meminfo");

  if (!mem_file.is_open()) {
    return -1;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  std::string key;
  int64_t mem_total = 0;
  int64_t mem_free = 0;
  int64_t mem_available = 0;
  int64_t buffers = 0;
  int64_t cached = 0;
  bool has_mem_available = false;

  while (mem_file >> key) {
    if (key == "MemTotal:") {
      mem_file >> mem_total;
    } else if (key == "MemAvailable:") {
      mem_file >> mem_available;
      has_mem_available = true;
    } else if (key == "MemFree:") {
      mem_file >> mem_free;
    } else if (key == "Buffers:") {
      mem_file >> buffers;
    } else if (key == "Cached:") {
      mem_file >> cached;
    }

    mem_file.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
  }

  if VUNLIKELY (mem_total == 0) {
    return -1;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if (!has_mem_available) {
    mem_available = mem_free + buffers + cached;
  }

  return (static_cast<double>(mem_total - mem_available) / mem_total) * 100.0;
#elif defined(__APPLE__)
  vm_size_t page_size;
  mach_port_t mach_port = mach_host_self();
  mach_msg_type_number_t count = HOST_VM_INFO_COUNT;
  vm_statistics_data_t vm_stats;

  if VUNLIKELY (host_page_size(mach_port, &page_size) != KERN_SUCCESS) {
    return -1;
  }

  if VUNLIKELY (host_statistics(mach_port, HOST_VM_INFO, (host_info_t)&vm_stats, &count) != KERN_SUCCESS) {
    return -1;
  }

  uint64_t free_memory = static_cast<uint64_t>(vm_stats.free_count) * page_size;
  uint64_t active_memory = static_cast<uint64_t>(vm_stats.active_count) * page_size;
  uint64_t inactive_memory = static_cast<uint64_t>(vm_stats.inactive_count) * page_size;
  uint64_t wired_memory = static_cast<uint64_t>(vm_stats.wire_count) * page_size;
  uint64_t total_memory = free_memory + active_memory + inactive_memory + wired_memory;

  if VUNLIKELY (total_memory == 0) {
    return -1;
  }

  return (static_cast<double>(active_memory + inactive_memory + wired_memory) / total_memory) * 100.0;
#elif defined(__QNX__)
  struct stat proc_status{};

  if VUNLIKELY (::stat("/proc", &proc_status) != 0 || proc_status.st_size < 0) {
    return -1;
  }

  const auto* strings = SYSPAGE_ENTRY(strings)->data;
  const size_t entry_count = SYSPAGE_ENTRY_SIZE(asinfo) / SYSPAGE_ELEMENT_SIZE(asinfo);
  uint64_t total_memory = 0;

  for (size_t index = 0; index < entry_count; ++index) {
    const auto* entry = SYSPAGE_ARRAY_IDX(asinfo, index);

    if (std::strcmp(strings + entry->name, "ram") == 0) {
      total_memory += entry->end - entry->start + 1;
    }
  }

  const uint64_t available_memory = static_cast<uint64_t>(proc_status.st_size);

  if VUNLIKELY (total_memory == 0 || available_memory > total_memory) {
    return -1;
  }

  return static_cast<double>(total_memory - available_memory) / total_memory * 100.0;
#else
  return -1;
#endif
}

bool is_process_running(const std::string& process_name) noexcept {
  if VUNLIKELY (process_name.empty()) {
    return false;
  }

#ifdef _WIN32
  HANDLE hsnapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);

  if VUNLIKELY (hsnapshot == INVALID_HANDLE_VALUE) {
    return false;
  }

  PROCESSENTRY32 pe32;
  pe32.dwSize = sizeof(PROCESSENTRY32);

  if (::Process32First(hsnapshot, &pe32)) {
    do {
      if (process_name == pe32.szExeFile) {
        ::CloseHandle(hsnapshot);
        return true;
      }
    } while (::Process32Next(hsnapshot, &pe32));
  }

  ::CloseHandle(hsnapshot);
  return false;
#else
  const bool safe_name = std::all_of(process_name.begin(), process_name.end(), [](unsigned char c) {
    return std::isalnum(c) != 0 || c == '_' || c == '-' || c == '.';
  });

  if VUNLIKELY (!safe_name) {
    return false;
  }

  std::string process_pattern;
  process_pattern.reserve(process_name.size() + 4U);

  for (char c : process_name) {
    if (c == '.') {
      process_pattern.append("\\.");
    } else {
      process_pattern.push_back(c);
    }
  }

  std::ostringstream oss;

#if defined(__QNX__)
  oss << "pidin | grep -- '" << process_pattern << "' | grep -v grep > /dev/null";
#elif defined(__ANDROID__)
  oss << "ps -A | grep -- '" << process_pattern << "' | grep -v grep > /dev/null";
#elif defined(__APPLE__)
  oss << "pgrep -x -- '" << process_pattern << "' > /dev/null 2>&1";
#elif defined(__linux__)
  oss << "pgrep -x -- '" << process_pattern << "' > /dev/null 2>&1";
#else
  oss << "ps aux | grep -- '" << process_pattern << "' | grep -v grep > /dev/null";
#endif

  std::string command = oss.str();

  // NOLINTNEXTLINE(bugprone-command-processor)
  return std::system(command.c_str()) == 0;
#endif
}

int32_t get_timezone_diff() noexcept {
#ifdef _WIN32
  TIME_ZONE_INFORMATION tzi;
  DWORD result = GetTimeZoneInformation(&tzi);
  int bias = tzi.Bias;

  if (result == TIME_ZONE_ID_DAYLIGHT) {
    bias += tzi.DaylightBias;
  } else if (result == TIME_ZONE_ID_STANDARD) {
    bias += tzi.StandardBias;
  }

  return -bias;
#else
  std::time_t now = std::time(nullptr);
  std::tm local_tm{};
  ::localtime_r(&now, &local_tm);
#ifdef __APPLE__
  return local_tm.tm_gmtoff / 60;
#else
  std::tm gm_tm{};
  ::gmtime_r(&now, &gm_tm);
  gm_tm.tm_isdst = local_tm.tm_isdst;
  int diff_seconds = static_cast<int>(std::mktime(&local_tm) - std::mktime(&gm_tm));

  return diff_seconds / 60;
#endif
#endif
}

std::string get_machine_id() noexcept {
#ifdef _WIN32
  HKEY hkey;
  const char* subkey = "SOFTWARE\\Microsoft\\Cryptography";
  const char* value_name = "MachineGuid";

  char value[256];
  DWORD value_length = sizeof(value);
  LONG result;

  result = ::RegOpenKeyExA(HKEY_LOCAL_MACHINE, subkey, 0, KEY_READ | KEY_WOW64_64KEY, &hkey);

  if (result != ERROR_SUCCESS) {
    return "";
  }

  result = ::RegQueryValueExA(hkey, value_name, nullptr, nullptr, reinterpret_cast<LPBYTE>(value), &value_length);
  ::RegCloseKey(hkey);

  if (result == ERROR_SUCCESS) {
    return std::string(value, value_length - 1);
  }
#elif defined(__linux__)
  const char* paths[] = {
      "/etc/machine-id",
      "/var/lib/dbus/machine-id",
  };

  std::string id;

  for (const char* path : paths) {
    try {
      if (!std::filesystem::exists(path)) {
        // LCOV_EXCL_START GCOVR_EXCL_START
        continue;
      }
    } catch (std::filesystem::filesystem_error&) {
      continue;
    }
    // LCOV_EXCL_STOP GCOVR_EXCL_STOP

    std::ifstream file(path);

    if (file) {
      std::getline(file, id);

      id.erase(std::remove_if(id.begin(), id.end(), ::isspace), id.end());

      if (!id.empty()) {
        return id;
      }
    }
  }
#elif defined(__QNX__)
  struct ifaddrs* interfaces = nullptr;

  if VUNLIKELY (::getifaddrs(&interfaces) != 0) {
    return {};
  }

  std::array<uint8_t, 6> machine_address{};
  bool found = false;

  for (auto* interface = interfaces; interface != nullptr; interface = interface->ifa_next) {
    if (interface->ifa_addr == nullptr || interface->ifa_addr->sa_family != AF_LINK ||
        (interface->ifa_flags & IFF_LOOPBACK) != 0) {
      continue;
    }

    const auto* link_address = reinterpret_cast<const struct sockaddr_dl*>(interface->ifa_addr);

    if (link_address->sdl_alen != machine_address.size()) {
      continue;
    }

    const auto* address = reinterpret_cast<const uint8_t*>(LLADDR(link_address));
    const bool valid = (address[0] & 0x01U) == 0 &&
                       std::any_of(address, address + machine_address.size(), [](uint8_t value) { return value != 0; });

    if (valid && (!found || std::lexicographical_compare(address, address + machine_address.size(),
                                                         machine_address.begin(), machine_address.end()))) {
      std::copy_n(address, machine_address.size(), machine_address.begin());
      found = true;
    }
  }

  ::freeifaddrs(interfaces);

  if VUNLIKELY (!found) {
    return {};
  }

  static constexpr char kHexDigits[] = "0123456789abcdef";
  std::string id;
  id.reserve(machine_address.size() * 2);

  for (uint8_t value : machine_address) {
    id.push_back(kHexDigits[value >> 4U]);
    id.push_back(kHexDigits[value & 0x0fU]);
  }

  return id;
#endif

  return std::string();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
}

void try_release_sys_memory() noexcept {
#if defined(__linux__) && !defined(__ANDROID__)
  malloc_trim(0);
#endif
}

}  // namespace Utils

}  // namespace vlink
