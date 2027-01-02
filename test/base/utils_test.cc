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

// NOLINTBEGIN

#include "./base/utils.h"

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "../common_test.h"
#include "./base/elapsed_timer.h"
#include "./base/process.h"

#if defined(__linux__) || defined(__APPLE__)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

class ScopedUtilsTempPath {
 public:
  ScopedUtilsTempPath(const std::string& name, bool create_directory = false)
      : path_(std::filesystem::path(Utils::get_tmp_dir()) / name) {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);

    if (create_directory) {
      std::filesystem::create_directories(path_, ec);
    }
  }

  ScopedUtilsTempPath(const ScopedUtilsTempPath&) = delete;
  ScopedUtilsTempPath& operator=(const ScopedUtilsTempPath&) = delete;

  ~ScopedUtilsTempPath() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  const std::filesystem::path& path() const { return path_; }
  std::string string() const { return path_.string(); }

 private:
  std::filesystem::path path_;
};

class ScopedUtilsEnv {
 public:
  ScopedUtilsEnv(std::string key, std::string value) : key_(std::move(key)), old_value_(Utils::get_env(key_)) {
    Utils::set_env(key_, value, true);
  }

  ScopedUtilsEnv(const ScopedUtilsEnv&) = delete;
  ScopedUtilsEnv& operator=(const ScopedUtilsEnv&) = delete;

  ~ScopedUtilsEnv() {
    if (old_value_.empty()) {
      Utils::unset_env(key_);
    } else {
      Utils::set_env(key_, old_value_, true);
    }
  }

 private:
  std::string key_;
  std::string old_value_;
};

#if defined(__linux__) || defined(__APPLE__)
bool write_all_to_fd(int fd, const char* data, size_t size) {
  size_t written = 0;
  while (written < size) {
    const auto ret = ::write(fd, data + written, size - written);

    if (ret < 0) {
      if (errno == EINTR) {
        continue;
      }

      return false;
    }

    if (ret == 0) {
      return false;
    }

    written += static_cast<size_t>(ret);
  }
  return true;
}
#endif

}  // namespace

TEST_SUITE("base-Utils") {
  TEST_CASE("terminate signal pass through runs the callback before default termination") {
    const auto mode = Utils::get_env("VLINK_UTILS_SIGNAL_CHILD");

    if (!mode.empty()) {
      const bool async_consume = mode == "async-consume";
      const bool pass_through = mode != "consume" && !async_consume;
      std::atomic<int> calls{0};
      std::promise<void> release;
      auto release_future = release.get_future();
      std::promise<void> completed;
      auto completed_future = completed.get_future();
      Utils::register_terminate_signal(
          [&](int signal) {
            CHECK_EQ(signal, SIGTERM);
            std::fputs("terminate-callback\n", stdout);
            std::fflush(stdout);
            calls.fetch_add(1, std::memory_order_release);

            if (async_consume) {
              release_future.wait();
            }

            completed.set_value();
          },
          mode == "async" || async_consume, pass_through);
      std::raise(SIGTERM);

      if (pass_through) {
        std::this_thread::sleep_for(2s);
      } else {
        if (async_consume) {
#ifdef __unix__
          struct sigaction disposition{};
          CHECK_EQ(::sigaction(SIGTERM, nullptr, &disposition), 0);
          CHECK(disposition.sa_handler == SIG_IGN);
#endif
          release.set_value();
          CHECK(completed_future.wait_for(2s) == std::future_status::ready);
        }

        CHECK_EQ(calls.load(std::memory_order_acquire), 1);
#ifdef __unix__
        std::raise(SIGTERM);
        CHECK_EQ(calls.load(std::memory_order_acquire), 1);
#endif
      }

      return;
    }

    for (const auto* child_mode : {"sync", "async", "consume", "async-consume"}) {
      Process child;
      child.set_inherit_environment(true);
      child.set_environment({{"VLINK_UTILS_SIGNAL_CHILD", child_mode}});
      child.start(
          Utils::get_app_path(),
          {"--test-suite=base-Utils",
           "--test-case=terminate signal pass through runs the callback before default termination", "--no-version"});
      REQUIRE(child.wait_for_finished(Process::kDefaultExecuteTimeoutMs));
      std::string output;
      child.read_all_output(output);
      CHECK(output.find("terminate-callback") != std::string::npos);
      INFO(output);

      if (std::string(child_mode) == "consume" || std::string(child_mode) == "async-consume") {
        CHECK_EQ(child.get_exit_code(), 0);
      } else {
        CHECK_NE(child.get_exit_code(), 0);
      }
    }
  }

#ifndef _WIN32
  TEST_CASE("timezone offset includes daylight saving in an isolated process") {
    if (Utils::get_env("VLINK_UTILS_TIMEZONE_CHILD") == "1") {
      const auto now = std::time(nullptr);
      const bool first_half = std::gmtime(&now)->tm_mon < 6;
      REQUIRE(Utils::set_env("TZ", first_half ? "XST5XDT4,M10.1.0,M9.1.0" : "XST5XDT4,M3.1.0,M2.1.0"));
      ::tzset();
      REQUIRE(std::localtime(&now)->tm_isdst > 0);
      CHECK_EQ(Utils::get_timezone_diff(), -240);
      REQUIRE(Utils::set_env("TZ", "XST-5:30"));
      ::tzset();
      CHECK_EQ(Utils::get_timezone_diff(), 330);
      return;
    }

    Process child;
    child.set_process_mode(Process::kForwardedMode);
    child.set_inherit_environment(true);
    child.set_environment({{"VLINK_UTILS_TIMEZONE_CHILD", "1"}});
    child.start(Utils::get_app_path(),
                {"--test-suite=base-Utils",
                 "--test-case=timezone offset includes daylight saving in an isolated process", "--no-version"});
    REQUIRE(child.wait_for_finished(Process::kDefaultExecuteTimeoutMs));
    CHECK_EQ(child.get_exit_code(), 0);
  }
#endif

#if defined(__linux__) || defined(__APPLE__)
  TEST_CASE("keyboard callback can stop and the detector can restart in an isolated process") {
    if (Utils::get_env("VLINK_UTILS_KEYBOARD_CHILD") == "1") {
      const int saved_stdin = ::dup(STDIN_FILENO);
      REQUIRE(saved_stdin >= 0);
      const int master_fd = ::posix_openpt(O_RDWR | O_NOCTTY);
      REQUIRE(master_fd >= 0);
      REQUIRE_EQ(::grantpt(master_fd), 0);
      REQUIRE_EQ(::unlockpt(master_fd), 0);
      const auto* slave_name = ::ptsname(master_fd);
      REQUIRE(slave_name != nullptr);
      const int slave_fd = ::open(slave_name, O_RDWR | O_NOCTTY);
      REQUIRE(slave_fd >= 0);
      REQUIRE(::dup2(slave_fd, STDIN_FILENO) >= 0);
      const int initial_flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
      std::atomic<int> stopped{0};

      for (int pass = 1; pass <= 2; ++pass) {
        Utils::start_detect_keyboard(
            [&](const std::string& key) {
              if (key == "q") {
                Utils::stop_detect_keyboard();
                stopped.fetch_add(1, std::memory_order_release);
              }
            },
            1);
        REQUIRE(write_all_to_fd(master_fd, "q", 1));
        REQUIRE(common_test::wait_until([&] { return stopped.load(std::memory_order_acquire) == pass; }, 2000ms));
      }

      Utils::stop_detect_keyboard();
      CHECK_EQ(::fcntl(STDIN_FILENO, F_GETFL, 0), initial_flags);
      REQUIRE(::dup2(saved_stdin, STDIN_FILENO) >= 0);
      ::close(saved_stdin);
      ::close(slave_fd);
      ::close(master_fd);
      return;
    }

    Process child;
    child.set_process_mode(Process::kForwardedMode);
    child.set_inherit_environment(true);
    child.set_environment({{"VLINK_UTILS_KEYBOARD_CHILD", "1"}});
    child.start(
        Utils::get_app_path(),
        {"--test-suite=base-Utils",
         "--test-case=keyboard callback can stop and the detector can restart in an isolated process", "--no-version"});
    REQUIRE(child.wait_for_finished(Process::kDefaultExecuteTimeoutMs));
    CHECK_EQ(child.get_exit_code(), 0);
  }
#endif

  TEST_CASE("child process covers environment driven singleton helpers") {
    const auto child_case = Utils::get_env("VLINK_UTILS_CHILD_CASE");

    if (child_case == "tmp-dir-env") {
      CHECK_EQ(Utils::get_tmp_dir(), Utils::get_env("VLINK_TMP_DIR"));
      return;
    }

    if (child_case == "lock-dir-default") {
      const std::string name = "vlink_utils_child_singleton_" + Utils::get_pid_str();
      CHECK(Utils::check_singleton(name));
      return;
    }

    const ScopedUtilsTempPath tmp_dir("vlink-utils-child-tmp", true);

    const std::vector<Process::EnvironmentMap> child_envs{
        {{"VLINK_UTILS_CHILD_CASE", "tmp-dir-env"}, {"VLINK_TMP_DIR", tmp_dir.string()}},
        {{"VLINK_UTILS_CHILD_CASE", "lock-dir-default"}, {"VLINK_LOCK_DIR", ""}}};

    for (const auto& environment : child_envs) {
      Process child;
      child.set_process_mode(Process::kForwardedMode);
      child.set_inherit_environment(true);
      child.set_environment(environment);
      child.start(Utils::get_app_path(),
                  {"--test-suite=base-Utils", "--test-case=child process covers environment driven singleton helpers",
                   "--no-version"});
      REQUIRE(child.wait_for_finished(Process::kDefaultExecuteTimeoutMs));
      CHECK_EQ(child.get_exit_code(), 0);
    }
  }

  TEST_CASE("application path includes the directory and executable name") {
    const auto path = Utils::get_app_path();
    const auto dir = Utils::get_app_dir();
    const auto name = Utils::get_app_name();
    CHECK_FALSE(dir.empty());
    CHECK_FALSE(name.empty());
    CHECK_EQ(path.find(dir), 0U);
    CHECK_NE(path.find(name), std::string::npos);
    CHECK_EQ(name, Utils::get_app_name());
    CHECK_NOTHROW((void)Utils::is_process_running(name));
  }

  TEST_CASE("process id is positive, stable and rendered as decimal") {
    const auto pid = Utils::get_pid();
    CHECK_GT(pid, 0);
    CHECK_EQ(pid, Utils::get_pid());
    CHECK_EQ(Utils::get_pid_str(), std::to_string(pid));
  }

  TEST_CASE("get_process_start_time distinguishes live invalid and finished processes") {
    const std::string signal_dir = Utils::get_env("VLINK_UTILS_START_TIME_CHILD");

    if (!signal_dir.empty()) {
      const std::filesystem::path ready = std::filesystem::path(signal_dir) / "ready";
      const std::filesystem::path checked = std::filesystem::path(signal_dir) / "checked";
      const auto wait_checked = [checked]() {
        ElapsedTimer timer;
        timer.start();
        std::error_code ec;

        while (!std::filesystem::exists(checked, ec) && timer.get() < 10000) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
      };
#if defined(__linux__)
      std::thread worker([ready, wait_checked]() {
        for (;;) {
          std::ifstream stat("/proc/self/stat");
          std::string line;
          std::getline(stat, line);
          const size_t end = line.rfind(')');

          if (end != std::string::npos && end + 2 < line.size() && line[end + 2] == 'Z') {
            break;
          }

          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        {
          std::ofstream file(ready);
        }
        wait_checked();
        ::_exit(0);
      });
      worker.detach();
      ::syscall(SYS_exit, 0);
#else
      {
        std::ofstream file(ready);
      }
      wait_checked();
      return;
#endif
    }

    const uint64_t self_start = Utils::get_process_start_time(Utils::get_pid());
    CHECK_NE(self_start, 0);
    CHECK_NE(self_start, Utils::kUnknownProcessStartTime);
    CHECK_EQ(Utils::get_process_start_time(Utils::get_pid()), self_start);
    CHECK_EQ(Utils::get_process_start_time(0), 0);
    CHECK_EQ(Utils::get_process_start_time(-1), 0);

    const ScopedUtilsTempPath dir("vlink_utils_start_time_" + Utils::get_pid_str(), true);
    Process child;
    child.set_process_mode(Process::kForwardedMode);
    child.set_inherit_environment(true);
    child.set_environment({{"VLINK_UTILS_START_TIME_CHILD", dir.string()}});
    child.start(
        Utils::get_app_path(),
        {"--test-suite=base-Utils",
         "--test-case=get_process_start_time distinguishes live invalid and finished processes", "--no-version"});
    REQUIRE(child.wait_for_started(5000));
    const auto child_pid = static_cast<int32_t>(child.get_process_id());
    ElapsedTimer timer;
    timer.start();
    std::error_code ec;

    while (!std::filesystem::exists(dir.path() / "ready", ec) && timer.get() < 5000) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    REQUIRE(std::filesystem::exists(dir.path() / "ready", ec));
    const uint64_t child_start = Utils::get_process_start_time(child_pid);
    CHECK_NE(child_start, 0);
    CHECK_NE(child_start, Utils::kUnknownProcessStartTime);
    {
      std::ofstream file(dir.path() / "checked");
    }
    REQUIRE(child.wait_for_finished(5000));
    CHECK_EQ(child.get_exit_code(), 0);
    CHECK_EQ(Utils::get_process_start_time(child_pid), 0);
  }

  TEST_CASE("host name is stable and the temporary directory exists") {
    const auto host = Utils::get_host_name();
    CHECK_FALSE(host.empty());
    CHECK_EQ(host, Utils::get_host_name());
    CHECK(std::filesystem::exists(Utils::get_tmp_dir()));
  }

  TEST_CASE("environment updates distinguish missing, populated and empty values") {
    const char* key = "VLINK_TEST_ROUNDTRIP";
    (void)Utils::unset_env(key);
    CHECK(Utils::get_env(key).empty());
    CHECK_EQ(Utils::get_env(key, "missing"), "missing");

    CHECK(Utils::set_env(key, "first"));
    CHECK(Utils::set_env(key, "ignored", false));
    CHECK_EQ(Utils::get_env(key), "first");
    CHECK(Utils::set_env(key, "second", true));
    CHECK_EQ(Utils::get_env(key), "second");

    CHECK(Utils::set_env(key, ""));
    CHECK(Utils::set_env(key, "ignored", false));
    CHECK(Utils::get_env(key, "missing").empty());
    CHECK(Utils::unset_env(key));
    CHECK_EQ(Utils::get_env(key, "missing"), "missing");
  }

  TEST_CASE("environment values preserve UTF-8 and literal backslashes") {
    const std::string value =
        "caf\xc3\xa9"
        R"(\user\literal\n)";
    ScopedUtilsEnv environment("VLINK_TEST_LITERAL_ENV", value);
    CHECK_EQ(Utils::get_env("VLINK_TEST_LITERAL_ENV"), value);
  }

  TEST_CASE("native address prioritizes DDS and skips empty environment values") {
    ScopedUtilsEnv dds_ip("VLINK_DDS_NATIVE_IP", "");
    ScopedUtilsEnv discover_ip("VLINK_DISCOVERY_NATIVE_IP", "");

    CHECK_EQ(Utils::get_native_ip(), "127.0.0.1");

    REQUIRE(Utils::set_env("VLINK_DISCOVERY_NATIVE_IP", "192.0.2.10"));
    CHECK_EQ(Utils::get_native_ip(), "192.0.2.10");

    REQUIRE(Utils::set_env("VLINK_DDS_NATIVE_IP", "192.0.2.20,192.0.2.21"));
    CHECK_EQ(Utils::get_native_ip(), "192.0.2.20,192.0.2.21");

    REQUIRE(Utils::set_env("VLINK_DDS_NATIVE_IP", ""));
    CHECK_EQ(Utils::get_native_ip(), "192.0.2.10");

    REQUIRE(Utils::unset_env("VLINK_DISCOVERY_NATIVE_IP"));
    CHECK_EQ(Utils::get_native_ip(), "127.0.0.1");
  }

  TEST_CASE("ip_less orders IPv4 and IPv6 numerically") {
    const std::vector<std::string> ordered{"0.0.0.0",
                                           "10.0.0.2",
                                           "10.0.0.10",
                                           "10.0.1.0",
                                           "10.1.0.0",
                                           "128.0.0.0",
                                           "255.255.255.255",
                                           "::",
                                           "::2",
                                           "::10",
                                           "::ffff:192.0.2.1",
                                           "2001:db8::2",
                                           "2001:db8::10",
                                           "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"};

    for (size_t i = 0; i < ordered.size(); ++i) {
      for (size_t j = 0; j < ordered.size(); ++j) {
        CHECK_EQ(Utils::ip_less(ordered[i], ordered[j]), i < j);
      }
    }

    CHECK_FALSE(Utils::ip_less("2001:db8::1", "2001:0db8:0:0:0:0:0:0001"));
    CHECK_FALSE(Utils::ip_less("2001:0db8:0:0:0:0:0:0001", "2001:db8::1"));
    CHECK_FALSE(Utils::ip_less("::ffff:192.0.2.1", "::ffff:c000:201"));
    CHECK_FALSE(Utils::ip_less("::ffff:c000:201", "::ffff:192.0.2.1"));
  }

  TEST_CASE("IPv4 and IPv6 addresses identify their interfaces") {
    const auto ipv4 = Utils::get_all_ipv4_address(false);
    const auto ipv6 = Utils::get_all_ipv6_address(false);
    CHECK_LE(Utils::get_all_ipv4_address(true).size(), ipv4.size());
    CHECK_LE(Utils::get_all_ipv6_address(true).size(), ipv6.size());

    for (const auto& addr : ipv4) {
      CHECK_NE(addr.find('.'), std::string::npos);
    }

    for (const auto& addr : ipv6) {
      CHECK_NE(addr.find(':'), std::string::npos);
    }

    if (!ipv4.empty()) {
      CHECK_FALSE(Utils::get_interface_name_by_ipv4(ipv4.front()).empty());
    }

    if (!ipv6.empty()) {
      CHECK_FALSE(Utils::get_interface_name_by_ipv6(ipv6.front()).empty());
    }

    (void)Utils::get_interface_name_by_ipv4("127.0.0.1");
    (void)Utils::get_interface_name_by_ipv4("192.0.2.255");
    (void)Utils::get_interface_name_by_ipv6("::1");
    CHECK(Utils::get_interface_name_by_ipv6("2001:db8::ffff").empty());
  }

  TEST_CASE("is_ignored_iface_name filters virtual and tunnel interface prefixes") {
    struct Sample final {
      const char* name{nullptr};
      bool ignored{false};
    };

    const Sample samples[] = {
        {nullptr, true},    {"l2tp0", true},     {"lxcbr0", true},     {"llw0", true},       {"lo", false},
        {"vmnet1", true},   {"veth123", true},   {"virbr0", true},     {"vboxnet0", true},   {"vti0", true},
        {"vrf-blue", true}, {"vxlan100", true},  {"br-test", true},    {"bridge0", true},    {"docker0", true},
        {"podman1", true},  {"ppp0", true},      {"pptp0", true},      {"patch-int", true},  {"ovs-system", true},
        {"cni0", true},     {"cali123", true},   {"cri0", true},       {"flannel.1", true},  {"fwln1", true},
        {"fwpr1", true},    {"qbr1", true},      {"qvb1", true},       {"qvo1", true},       {"qr-1", true},
        {"qg-1", true},     {"tun0", true},      {"tap0", true},       {"tailscale0", true}, {"wg0", true},
        {"weave0", true},   {"wlanmon0", true},  {"zt0", true},        {"zerotier0", true},  {"ipip0", true},
        {"ip_vti0", true},  {"ip6_vti0", true},  {"ipvlan0", true},    {"gre0", true},       {"gretap0", true},
        {"gif0", true},     {"erspan0", true},   {"kube-ipvs0", true}, {"macvlan0", true},   {"mon0", true},
        {"sit0", true},     {"utun0", true},     {"awdl0", true},      {"eth0", false},      {"en0", false},
        {"wlan0", false},   {"bond0", false},    {"xfrm0", false},     {"vio0", false},      {"dummy0", false},
        {"p2p0", false},    {"onboard0", false}, {"can0", false},      {"foo0", false},      {"queue0", false},
        {"tty0", false},    {"zebra0", false},   {"ib0", false},       {"gpu0", false},      {"kvm0", false},
        {"media0", false},  {"storage0", false}, {"usb0", false},      {"audio0", false},
    };

    for (const auto& sample : samples) {
      CHECK_EQ(Utils::is_ignored_iface_name(sample.name), sample.ignored);
    }
  }

  TEST_CASE("DDS locator count includes loopback and each request honors its availability filter") {
    CHECK(Utils::get_dds_default_address(false, 0).empty());
    CHECK(Utils::get_dds_default_address(true, -1).empty());

    for (const bool filter_available : {false, true, false}) {
      const auto available = Utils::get_all_ipv4_address(filter_available);
      for (const int limit : {1, 2, 10}) {
        const auto addresses = Utils::get_dds_default_address(filter_available, limit);
        CHECK(addresses.size() <= static_cast<size_t>(limit));
        for (const auto& address : addresses) {
          CHECK(std::find(available.begin(), available.end(), address) != available.end());
          CHECK_NE(address.find('.'), std::string::npos);
        }

        if (std::find(available.begin(), available.end(), "127.0.0.1") != available.end()) {
          REQUIRE_FALSE(addresses.empty());
          CHECK_EQ(addresses.front(), "127.0.0.1");
        }
      }
    }
  }

  TEST_CASE("is_terminating is false during normal execution") { CHECK_FALSE(Utils::is_terminating()); }

  TEST_CASE("native thread ids are stable within a thread and distinct across threads") {
    const auto main_tid = Utils::get_native_thread_id();
    CHECK_GT(main_tid, 0U);
    CHECK_EQ(main_tid, Utils::get_native_thread_id());
    uint64_t other_tid = 0;

    std::thread t([&other_tid] { other_tid = Utils::get_native_thread_id(); });
    t.join();

    CHECK(main_tid != other_tid);
  }

  TEST_CASE("console utilities support non-interactive use") {
    Utils::set_console_utf8_output();
    (void)Utils::get_terminal_size();
  }

  TEST_CASE("thread settings support the caller and a live worker") {
    (void)Utils::set_thread_name("test_worker");
    (void)Utils::set_thread_name("");
    (void)Utils::set_thread_name(std::string(64, 'a'));
    (void)Utils::set_thread_priority(0, 0);
    (void)Utils::set_thread_priority(0);
    Utils::yield_cpu();

    std::atomic_bool keep_running{true};
    std::thread worker([&keep_running]() {
      while (keep_running.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(1ms);
      }
    });

    (void)Utils::set_thread_name("named_thr", &worker);
    bool ok = Utils::set_thread_priority(0, 0, &worker);
#ifdef _WIN32
    CHECK(ok);
#else
    (void)ok;
#endif

    keep_running.store(false, std::memory_order_release);
    worker.join();
  }

  TEST_CASE("set_thread_affinity rejects empty and out-of-range CPU lists") {
    const uint32_t cpus[] = {0U, UINT32_MAX};
    CHECK_FALSE(Utils::set_thread_affinity(nullptr, 1U));
    CHECK_FALSE(Utils::set_thread_affinity(cpus, 0U));
    CHECK_FALSE(Utils::set_thread_affinity(cpus, 2U));
  }

  TEST_CASE("set_thread_stick with zero mask returns false") {
    bool ok = Utils::set_thread_stick(0);

    CHECK_FALSE(ok);
  }

  TEST_CASE("set_thread_stick with core zero mask does not crash") {
    std::thread worker([]() { (void)Utils::set_thread_stick(0x1); });
    worker.join();
  }

  TEST_CASE("set_thread_stick with explicit thread object does not crash") {
    std::atomic_bool keep_running{true};
    std::thread worker([&keep_running]() {
      while (keep_running.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(1ms);
      }
    });

    bool ok = Utils::set_thread_stick(0x1, &worker);
    (void)ok;

    keep_running.store(false, std::memory_order_release);
    worker.join();
  }

  TEST_CASE("is_process_running rejects missing or empty names") {
    CHECK_FALSE(Utils::is_process_running("__vlink_fake_process_xyz__"));
    CHECK_FALSE(Utils::is_process_running("__vlink_fake_process_._xyz__"));
    CHECK_FALSE(Utils::is_process_running(""));
  }

  TEST_CASE("is_process_running does not execute shell metacharacters") {
    const ScopedUtilsTempPath marker("vlink_is_process_shell_injection_marker");

    const std::string payload = "__vlink_fake_xyz__; touch " + marker.string();
    CHECK_FALSE(Utils::is_process_running(payload));
    CHECK_FALSE(std::filesystem::exists(marker.path()));
  }

  TEST_CASE("timezone offset is stable and within the supported range") {
    const auto diff = Utils::get_timezone_diff();
    CHECK_GE(diff, -720);
    CHECK_LE(diff, 840);
    CHECK_EQ(diff, Utils::get_timezone_diff());
  }

  TEST_CASE("get_machine_id is consistent across calls") { CHECK_EQ(Utils::get_machine_id(), Utils::get_machine_id()); }

  TEST_CASE("get_cpu_usage remains bounded during concurrent sampling") {
    CHECK_GE(Utils::get_cpu_usage(), 0.0);

    std::atomic<bool> valid{true};
    std::vector<std::thread> workers;

    for (int i = 0; i < 4; ++i) {
      workers.emplace_back([&valid]() {
        for (int j = 0; j < 20; ++j) {
          const double cpu = Utils::get_cpu_usage();

          if (cpu != -1.0 && (cpu < 0.0 || cpu > 100.0)) {
            valid.store(false, std::memory_order_relaxed);
          }
        }
      });
    }

    for (auto& worker : workers) {
      worker.join();
    }

    CHECK(valid.load(std::memory_order_relaxed));
  }

  TEST_CASE("memory usage is a percentage") {
    const auto mem = Utils::get_memory_usage();
    CHECK_GE(mem, 0.0);
    CHECK_LT(mem, 100.0);
  }

#if defined(__linux__)
  TEST_CASE("get_memory_usage follows MemAvailable when provided by Linux") {
    std::ifstream mem_file("/proc/meminfo");
    std::string key;
    int64_t mem_total = 0;
    int64_t mem_available = 0;
    bool has_mem_available = false;

    while (mem_file >> key) {
      if (key == "MemTotal:") {
        mem_file >> mem_total;
      } else if (key == "MemAvailable:") {
        mem_file >> mem_available;
        has_mem_available = true;
      }

      mem_file.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
    }

    REQUIRE(mem_total > 0);
    REQUIRE(has_mem_available);

    const double expected = static_cast<double>(mem_total - mem_available) / mem_total * 100.0;
    CHECK_EQ(Utils::get_memory_usage(), doctest::Approx(expected).epsilon(0.02));
  }
#endif

  TEST_CASE("try_release_sys_memory does not crash") { Utils::try_release_sys_memory(); }

  TEST_CASE("check_singleton honors an explicit lock directory") {
    const ScopedUtilsTempPath lock_dir("vlink-utils-lock-dir-" + Utils::get_pid_str());
    const ScopedUtilsEnv lock_env("VLINK_LOCK_DIR", lock_dir.string());

    const std::string name = "vlink_utils_singleton_lock_dir_" + Utils::get_pid_str();
    CHECK(Utils::check_singleton(name));

#if !defined(_WIN32)
    CHECK(std::filesystem::exists(lock_dir.path()));
#endif
  }

  TEST_CASE("check_singleton rejects a duplicate program name in the same process") {
    const std::string name = "vlink_utils_singleton_dup_" + Utils::get_pid_str();
    CHECK(Utils::check_singleton(name));
    CHECK_FALSE(Utils::check_singleton(name));
  }

  TEST_CASE("check_singleton accepts the default program name") { CHECK(Utils::check_singleton()); }

  TEST_CASE("wait_for_device handles existing, empty and missing paths") {
    const ScopedUtilsTempPath missing("vlink_nonexistent_device");
    CHECK(Utils::wait_for_device(Utils::get_tmp_dir(), 200, 20));
    CHECK_FALSE(Utils::wait_for_device("", 0, 0));
    CHECK_FALSE(Utils::wait_for_device(missing.string(), 100, 20));
    CHECK_FALSE(Utils::wait_for_device(missing.string(), 0, -1));
  }

  TEST_CASE("wait_for_device returns true when a file appears before timeout") {
    const ScopedUtilsTempPath marker("vlink_wait_for_device_" + Utils::get_pid_str());

    std::thread creator([path = marker.path()]() {
      std::this_thread::sleep_for(20ms);
      std::ofstream file(path.string());
      file << "ready";
    });

    CHECK(Utils::wait_for_device(marker.string(), 1000, 5));
    creator.join();
  }

  TEST_CASE("signal registration accepts terminate and crash callbacks") {
    Utils::register_terminate_signal([](int) {}, false, false);
    Utils::register_terminate_signal([](int) {}, true, false);
    Utils::register_crash_signal([](int) {});
  }

  TEST_CASE("keyboard detector can start without a callback and stop repeatedly") {
    Utils::stop_detect_keyboard();
    Utils::start_detect_keyboard(nullptr, 1);
    Utils::start_detect_keyboard(nullptr, 1);
    Utils::stop_detect_keyboard();
    Utils::stop_detect_keyboard();
  }

#if defined(__linux__) || defined(__APPLE__)
  TEST_CASE("keyboard detector parses printable and escape input from a pty") {
    int saved_stdin = ::dup(STDIN_FILENO);

    if (saved_stdin < 0) {
      return;
    }

    int master_fd = ::posix_openpt(O_RDWR | O_NOCTTY);

    if (master_fd < 0) {
      ::close(saved_stdin);
      return;
    }

    if (::grantpt(master_fd) != 0 || ::unlockpt(master_fd) != 0) {
      ::close(master_fd);
      ::close(saved_stdin);
      return;
    }

    char* slave_name = ::ptsname(master_fd);

    if (slave_name == nullptr) {
      ::close(master_fd);
      ::close(saved_stdin);
      return;
    }

    int slave_fd = ::open(slave_name, O_RDWR | O_NOCTTY);

    if (slave_fd < 0) {
      ::close(master_fd);
      ::close(saved_stdin);
      return;
    }

    int null_fd = ::open("/dev/null", O_RDONLY);

    if (null_fd >= 0) {
      if (::dup2(null_fd, STDIN_FILENO) >= 0) {
        Utils::start_detect_keyboard([](const std::string&) {}, 1);
        Utils::stop_detect_keyboard();
      }

      ::close(null_fd);
    }

    if (::dup2(slave_fd, STDIN_FILENO) < 0) {
      ::close(slave_fd);
      ::close(master_fd);
      ::close(saved_stdin);
      return;
    }

    int initial_stdin_flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);

    if (initial_stdin_flags < 0) {
      (void)::dup2(saved_stdin, STDIN_FILENO);
      ::close(slave_fd);
      ::close(master_fd);
      ::close(saved_stdin);
      return;
    }

    std::mutex keys_mtx;
    std::vector<std::string> keys;

    Utils::start_detect_keyboard(
        [&keys_mtx, &keys](const std::string& key) {
          std::lock_guard lock(keys_mtx);
          keys.emplace_back(key);
        },
        1);

    const char lone_escape[] = "\033";
    REQUIRE(write_all_to_fd(master_fd, lone_escape, sizeof(lone_escape) - 1));

    CHECK(common_test::wait_until(
        [&keys_mtx, &keys]() {
          std::lock_guard lock(keys_mtx);
          return std::find(keys.begin(), keys.end(), "esc") != keys.end();
        },
        1000ms));

    const char input[] =
        "A\r\177\033OA\033OB\033OC\033OD\033OH\033OF\033[A\033[B\033[C\033[D\033[H\033[F"
        "\033[1~\033[4~\033[5~\033[6~\033[9~\033X";
    REQUIRE(write_all_to_fd(master_fd, input, sizeof(input) - 1));

    CHECK(common_test::wait_until(
        [&keys_mtx, &keys]() {
          std::lock_guard lock(keys_mtx);
          return keys.size() >= 22;
        },
        1000ms));

    Utils::stop_detect_keyboard();
    CHECK_EQ(::fcntl(STDIN_FILENO, F_GETFL, 0), initial_stdin_flags);
    (void)::dup2(saved_stdin, STDIN_FILENO);

    std::vector<std::string> observed;
    {
      std::lock_guard lock(keys_mtx);
      observed = keys;
    }

    CHECK(std::find(observed.begin(), observed.end(), "a") != observed.end());
    CHECK(std::find(observed.begin(), observed.end(), "enter") != observed.end());
    CHECK(std::find(observed.begin(), observed.end(), "backspace") != observed.end());
    CHECK(std::find(observed.begin(), observed.end(), "up") != observed.end());
    CHECK(std::find(observed.begin(), observed.end(), "down") != observed.end());
    CHECK(std::find(observed.begin(), observed.end(), "right") != observed.end());
    CHECK(std::find(observed.begin(), observed.end(), "left") != observed.end());
    CHECK(std::find(observed.begin(), observed.end(), "home") != observed.end());
    CHECK(std::find(observed.begin(), observed.end(), "end") != observed.end());
    CHECK(std::find(observed.begin(), observed.end(), "pgup") != observed.end());
    CHECK(std::find(observed.begin(), observed.end(), "pgdown") != observed.end());
    CHECK(std::find(observed.begin(), observed.end(), "esc") != observed.end());
    CHECK(std::find(observed.begin(), observed.end(), "x") != observed.end());

    ::close(slave_fd);
    ::close(master_fd);
    ::close(saved_stdin);
  }
#endif
}

// NOLINTEND
