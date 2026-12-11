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

// NOLINTBEGIN

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>

#include <csignal>
#if defined(__linux__) && !defined(__ANDROID__)
#include <sched.h>
#endif
#endif

#include <private/bitsery_bytes.h>

#include "vlink/base/condition_variable.h"
#include "vlink/base/deadline_timer.h"
#include "vlink/base/elapsed_timer.h"
#include "vlink/base/graph_task.h"
#include "vlink/base/helpers.h"
#include "vlink/base/process.h"
#include "vlink/base/utils.h"
#include "vlink/base/uuid.h"
#include "vlink/client.h"
#include "vlink/extension/discovery_viewer.h"
#include "vlink/external/launcher_api.h"
#include "vlink/external/launcher_server.h"
#ifdef VLINK_ENABLE_PROXY
#include "vlink/external/proxy_api.h"
#endif
#include "vlink/publisher.h"

#ifdef VLINK_TEST_SUPPORT_LAUNCHER

using namespace vlink;

struct CodecReuseSample {
  std::string label;
  std::vector<std::string> items;
};

template <typename S>
void serialize(S& s, CodecReuseSample& msg) {
  s.ext(msg, bitsery::ext::Growable{}, [](S& gs, CodecReuseSample& m) {
    gs(bitsery_codec::bounded(gs, m.label, 256U));
    bitsery_codec::serialize_str_list(gs, m.items, 16U, 128U);
  });
}

#ifdef VLINK_ENABLE_COROUTINE
static Co::Task<void> wait_sched_delay_coro(LauncherScheduler* sched, std::atomic<bool>* entered,
                                            std::atomic<bool>* resumed_on_loop) {
  entered->store(true, std::memory_order_release);
  co_await sched->delay_ms(15000U);
  resumed_on_loop->store(sched->loop().is_in_same_thread(), std::memory_order_release);
}
#endif

static std::string make_temp_path(const std::string& tag, const std::string& ext) {
  return Utils::get_tmp_dir() + "/vlink_launcher_ut_" + tag + "_" + Utils::get_pid_str() + "_" + Uuid::random_hex(6) +
         ext;
}

static std::vector<std::string> read_lines(const std::string& path) {
  std::vector<std::string> lines;
  std::ifstream ifs(path);

  if (!ifs.is_open()) {
    return lines;
  }

  std::string line;

  while (std::getline(ifs, line)) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
      line.pop_back();
    }

    if (!line.empty()) {
      lines.push_back(line);
    }
  }

  return lines;
}

static std::string read_file_text(const std::string& path) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return {};
  }
  return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

static std::optional<Launcher::UnitStatus> find_unit_status(const Launcher& launcher, std::string_view name) {
  for (const auto& st : launcher.status()) {
    if (st.name == name) {
      return st;
    }
  }
  return std::nullopt;
}

static Bytes make_bytes(std::string_view text) {
  return Bytes::deep_copy(reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

static bool has_line_prefix(const std::vector<std::string>& lines, const std::string& prefix) {
  for (const auto& line : lines) {
    if (Helpers::has_startwith(line, prefix)) {
      return true;
    }
  }

  return false;
}

static int find_line_index_prefix(const std::vector<std::string>& lines, const std::string& prefix) {
  for (size_t i = 0; i < lines.size(); ++i) {
    if (Helpers::has_startwith(lines[i], prefix)) {
      return static_cast<int>(i);
    }
  }

  return -1;
}

template <typename PredT>
static bool wait_for_condition(PredT&& pred, int timeout_ms = 5000, int poll_ms = 15) {
  DeadlineTimer deadline(timeout_ms);

  while (!deadline.has_expired()) {
    if (pred()) {
      return true;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(poll_ms));
  }

  return pred();
}

static std::string escape_toml_str(const std::string& path) {
  std::string out;
  out.reserve(path.size());

  for (const char ch : path) {
    if (ch == '\\' || ch == '"') {
      out.push_back('\\');
    }

    out.push_back(ch);
  }

  return out;
}

static std::string plugin_dir_path() { return std::string(VLINK_LAUNCHER_TEST_PLUGIN_DIR); }

static std::string launcher_server_bin() { return std::string(VLINK_LAUNCHER_BIN); }

static std::string launcher_cli_bin() { return std::string(VLINK_LAUNCHER_BIN); }

static std::string standalone_test_bin() { return std::string(VLINK_LAUNCHER_TEST_STANDALONE_BIN); }

struct ScopedRemoveFile final {
  std::string path;

  explicit ScopedRemoveFile(std::string p) : path(std::move(p)) {}

  ~ScopedRemoveFile() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

struct ScopedEnvGuard final {
  std::string key;
  std::string prev;
  bool had_prev{false};

  ScopedEnvGuard(std::string env_key, const std::string& new_val)
      : key(std::move(env_key)), prev(Utils::get_env(key)), had_prev(!prev.empty()) {
    (void)Utils::set_env(key, new_val, true);
  }

  ~ScopedEnvGuard() {
    if (had_prev) {
      (void)Utils::set_env(key, prev, true);
    } else {
      (void)Utils::unset_env(key);
    }
  }
};

struct LauncherTestEnvFixture {
  ScopedEnvGuard no_proxy{"VLINK_LAUNCHER_PROXY", "0"};
  ScopedEnvGuard domain{"VLINK_LAUNCHER_DOMAIN", "191"};
};

TEST_SUITE("launcher") {
  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "toml_parsing_and_strict_validation") {
    Launcher launcher;
    std::string err;

    std::string valid_toml = R"(
[launcher]
name = "robot-stack"
plugin_dirs = ["${this_dir}/plugins"]
stop_timeout_ms = 2500

[scheduler]
mode = "deterministic"
queue = "priority"
strategy = "optimization"
os_policy = "default"
tick_ms = 50

[[module]]
name = "sensor"
lib = "vlink_launcher_test_plugin"
class = "ProbeModule"
mode = "plugin"
priority = 200
params = { num = 42, flag = true, ratio = 1.5, tag = "cam0" }
remaps = { "shm://" = "intra://" }

[[module]]
name = "planner"
lib = "vlink_launcher_test_plugin"
class = "ProbeModule"
mode = "plugin"
depends_on = ["sensor"]
priority = 100
)";

#if defined(VLINK_SUPPORT_DDS) || defined(VLINK_SUPPORT_DDSC) || defined(VLINK_SUPPORT_DDSR) || \
    defined(VLINK_SUPPORT_ZENOH) || defined(VLINK_SUPPORT_SHM2) || defined(VLINK_SUPPORT_SHM)
    constexpr bool kHasCrossProcBackend = true;
    valid_toml += R"(
[[process]]
name = "helper"
cmd = "true"
depends_on = ["planner"]
restart = "no"
)";
#else
    constexpr bool kHasCrossProcBackend = false;
#endif

    REQUIRE(launcher.load_toml(valid_toml, "/opt/app", &err));
    CHECK(err.empty());
    CHECK(launcher.config().name == "robot-stack");
    REQUIRE(launcher.config().plugin_dirs.size() == 1U);
    CHECK(launcher.config().plugin_dirs[0] == "/opt/app/plugins");
    CHECK(launcher.config().scheduler.mode == LauncherScheduler::Mode::kDeterministic);
    CHECK(launcher.config().scheduler.queue == MessageLoop::kPriorityType);

    const auto order = launcher.startup_order();
    REQUIRE(order.size() == (kHasCrossProcBackend ? 3U : 2U));
    CHECK(order[0] == "sensor");
    CHECK(order[1] == "planner");
    if constexpr (kHasCrossProcBackend) {
      CHECK(order[2] == "helper");
    }

    const std::string dot = launcher.export_dot();
    CHECK(dot.find("\"sensor\" -> \"planner\"") != std::string::npos);
    if constexpr (kHasCrossProcBackend) {
      CHECK(dot.find("\"planner\" -> \"helper\"") != std::string::npos);
    }

    Launcher::Filter only_filter;
    only_filter.only = {"planner"};
    const auto only_order = launcher.startup_order(only_filter);
    REQUIRE(only_order.size() == 2U);
    CHECK(only_order[0] == "sensor");
    CHECK(only_order[1] == "planner");

    Launcher::Filter skip_filter;
    skip_filter.skip = {"planner"};
    const auto skip_order = launcher.startup_order(skip_filter);
    REQUIRE(skip_order.size() == 1U);
    CHECK(skip_order[0] == "sensor");

    CHECK_FALSE(launcher.load_toml("[unknown_section]\nfoo = 1\n", "", &err));
    CHECK(err.find("Unknown key") != std::string::npos);

    CHECK_FALSE(
        launcher.load_toml("[[module]]\nname = \"a\"\nlib = \"x\"\ndepends_on = [\"b\"]\n"
                           "[[module]]\nname = \"b\"\nlib = \"x\"\ndepends_on = [\"a\"]\n",
                           "", &err));
    CHECK(err.find("cycle") != std::string::npos);

    CHECK_FALSE(launcher.load_toml("[[group]]\nname = \"g1\"\n[[group]]\nname = \"g1\"\n", "", &err));
    CHECK(err.find("Duplicate group") != std::string::npos);

    CHECK_FALSE(
        launcher.load_toml("[[process]]\nname = \"p\"\ncmd = \"true\"\n[process.limits]\nbad_lim = 1\n", "", &err));
    CHECK(err.find("Unknown key") != std::string::npos);

    CHECK_FALSE(
        launcher.load_toml("[scheduler]\nmode = \"deterministic\"\ntick_ms = 20\n"
                           "[[module]]\nname = \"a\"\nlib = \"x\"\nperiod_ms = 10\n",
                           "", &err));
    CHECK(err.find("period_ms") != std::string::npos);

    CHECK_FALSE(
        launcher.load_toml("[scheduler]\nmode = \"deterministic\"\ntick_ms = 0\n"
                           "[[module]]\nname = \"a\"\nlib = \"x\"\nmode = \"process\"\n",
                           "", &err));
    CHECK(err.find("tick_ms") != std::string::npos);

    CHECK_FALSE(launcher.load_toml("[[module]]\nname = \"a\"\nlib = \"x\"\nparams = { bad = nan }\n", "", &err));
    CHECK(err.find("Non-finite") != std::string::npos);

    CHECK_FALSE(launcher.load_toml("[[module]]\nname = \"a\"\nlib = \"x\"\nparams = { dt = 2026-01-01 }\n", "", &err));
    CHECK(err.find("date/time") != std::string::npos);

    CHECK_FALSE(launcher.load_toml(
        "[[module]]\nname = \"a\"\nlib = \"x\"\nmode = \"process\"\ngroup = \"g1\"\n"
        "[[module]]\nname = \"b\"\nlib = \"x\"\nmode = \"process\"\ngroup = \"g2\"\ndepends_on = [\"a\"]\n"
        "[[module]]\nname = \"c\"\nlib = \"x\"\nmode = \"process\"\ngroup = \"g1\"\ndepends_on = [\"b\"]\n",
        "", &err));
    CHECK(err.find("inter-group") != std::string::npos);
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "scheduler_normal_lockfree_and_priority_queues") {
    for (const auto queue_type : {MessageLoop::kNormalType, MessageLoop::kLockfreeType}) {
      LauncherScheduler::Config cfg;
      cfg.name = "test-queue";
      cfg.mode = LauncherScheduler::Mode::kSingle;
      cfg.queue = queue_type;

      LauncherScheduler sched(cfg);
      REQUIRE(sched.start());

      std::atomic<int> count{0};

      for (int i = 0; i < 20; ++i) {
        CHECK(sched.post([&count]() { count.fetch_add(1, std::memory_order_relaxed); }, 200));
      }

      auto handle = sched.post_handle([&count]() { count.fetch_add(1, std::memory_order_relaxed); });
      CHECK(handle.wait(2000));
      CHECK(wait_for_condition([&count]() { return count.load(std::memory_order_relaxed) == 21; }));
      sched.stop();
    }

    LauncherScheduler::Config prio_cfg;
    prio_cfg.name = "test-priority";
    prio_cfg.mode = LauncherScheduler::Mode::kSingle;
    prio_cfg.queue = MessageLoop::kPriorityType;

    LauncherScheduler prio_sched(prio_cfg);
    REQUIRE(prio_sched.start());

    std::mutex gate_mtx;
    ConditionVariable gate_cv;
    bool gate_entered = false;
    bool gate_release = false;

    CHECK(prio_sched.post(
        [&gate_mtx, &gate_cv, &gate_entered, &gate_release]() {
          std::unique_lock lock(gate_mtx);
          gate_entered = true;
          gate_cv.notify_all();
          gate_cv.wait(lock, [&gate_release]() { return gate_release; });
        },
        MessageLoop::kHighestPriority));

    {
      std::unique_lock lock(gate_mtx);
      CHECK(gate_cv.wait_for(lock, std::chrono::seconds(2), [&gate_entered]() { return gate_entered; }));
    }

    std::mutex order_mtx;
    std::vector<int> order;

    CHECK(prio_sched.post(
        [&order_mtx, &order]() {
          std::lock_guard lock(order_mtx);
          order.push_back(10);
        },
        10));
    CHECK(prio_sched.post(
        [&order_mtx, &order]() {
          std::lock_guard lock(order_mtx);
          order.push_back(100);
        },
        100));
    CHECK(prio_sched.post(
        [&order_mtx, &order]() {
          std::lock_guard lock(order_mtx);
          order.push_back(1000);
        },
        1000));

    {
      std::lock_guard lock(gate_mtx);
      gate_release = true;
    }

    gate_cv.notify_all();

    CHECK(wait_for_condition([&order_mtx, &order]() {
      std::lock_guard lock(order_mtx);
      return order.size() == 3U;
    }));

    REQUIRE(order.size() == 3U);
    CHECK(order[0] == 1000);
    CHECK(order[1] == 100);
    CHECK(order[2] == 10);

    prio_sched.stop();
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "scheduler_deterministic_dag_multi_graph_and_os_policy") {
    LauncherScheduler::Config det_cfg;
    det_cfg.name = "det-dag";
    det_cfg.mode = LauncherScheduler::Mode::kDeterministic;
    det_cfg.queue = MessageLoop::kPriorityType;
    det_cfg.os_policy = LauncherScheduler::OsPolicy::kDefault;
    det_cfg.cpu_mask = 0U;

    LauncherScheduler det(det_cfg);
    std::vector<std::string> trace;

    CHECK(det.add_task("A", [&trace]() { trace.push_back("A"); }, {}, 100));
    CHECK(det.add_task("B", [&trace]() { trace.push_back("B"); }, {"A"}, 200));
    CHECK(det.add_task("C", [&trace]() { trace.push_back("C"); }, {"A"}, 100));
    CHECK(det.add_task("E", [&trace]() { trace.push_back("E"); }, {}, 50));
    CHECK(det.add_task("D", [&trace]() { trace.push_back("D"); }, {"B", "C"}, 100));

    CHECK(det.validate_graph());
    CHECK_FALSE(det.has_cycle());

    const auto topo = det.task_order();
    REQUIRE(topo.size() == 5U);
    CHECK(topo[0] == "A");
    CHECK(topo[1] == "B");
    CHECK(topo[2] == "C");
    CHECK(topo[3] == "D");
    CHECK(topo[4] == "E");

    const std::string dot = det.export_dot();
    CHECK(dot.find("\"A\" -> \"B\"") != std::string::npos);
    CHECK(dot.find("\"C\" -> \"D\"") != std::string::npos);

    REQUIRE(det.start());
    CHECK(det.policy_applied());
    CHECK(det.affinity_applied());

    for (int pass = 0; pass < 3; ++pass) {
      trace.clear();
      CHECK(det.step());
      CHECK(trace == topo);
    }

    CHECK(det.step_count() == 3U);
    det.stop();

    LauncherScheduler cycle_sched(det_cfg);
    CHECK(cycle_sched.add_task("x", []() {}, {"y"}));
    CHECK(cycle_sched.add_task("y", []() {}, {"x"}));
    CHECK(cycle_sched.has_cycle());
    CHECK_FALSE(cycle_sched.start());

    LauncherScheduler self_cycle_sched(det_cfg);
    CHECK(self_cycle_sched.add_task("self", []() {}, {"self"}));
    CHECK(self_cycle_sched.has_cycle());
    CHECK_FALSE(self_cycle_sched.start());

    LauncherScheduler::Config multi_cfg;
    multi_cfg.name = "multi-dag";
    multi_cfg.mode = LauncherScheduler::Mode::kMulti;
    multi_cfg.threads = 2;

    LauncherScheduler multi(multi_cfg);
    std::atomic<int> b_done{0};
    std::atomic<int> c_done{0};
    std::atomic<bool> d_saw_both{false};

    CHECK(multi.add_task("A", []() {}, {}));
    CHECK(multi.add_task("B",
                         [&b_done]() {
                           std::this_thread::sleep_for(std::chrono::milliseconds(15));
                           b_done.store(1, std::memory_order_release);
                         },
                         {"A"}));
    CHECK(multi.add_task("C",
                         [&c_done]() {
                           std::this_thread::sleep_for(std::chrono::milliseconds(15));
                           c_done.store(1, std::memory_order_release);
                         },
                         {"A"}));
    CHECK(multi.add_task("D",
                         [&b_done, &c_done, &d_saw_both]() {
                           d_saw_both.store(b_done.load(std::memory_order_acquire) == 1 &&
                                                c_done.load(std::memory_order_acquire) == 1,
                                            std::memory_order_release);
                         },
                         {"B", "C"}));

    REQUIRE(multi.start());
    CHECK(multi.step());
    CHECK(d_saw_both.load(std::memory_order_acquire));
    multi.stop();

    LauncherScheduler::Config rt_cfg;
    rt_cfg.name = "rt-graceful";
    rt_cfg.mode = LauncherScheduler::Mode::kSingle;
    rt_cfg.os_policy = LauncherScheduler::OsPolicy::kFifo;
    rt_cfg.os_priority = 1;
    rt_cfg.cpu_mask = 1U;

    LauncherScheduler rt_sched(rt_cfg);
    CHECK(rt_sched.start());
    rt_sched.stop();
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "plugin_multi_instance_single_class_remaps_and_unit_control") {
    std::string err;
    const auto exported = Launcher::list_modules("vlink_launcher_test_plugin", {plugin_dir_path()}, &err);
    CHECK(err.empty());
    CHECK(std::find(exported.begin(), exported.end(), "ProbeModule") != exported.end());
    CHECK(std::find(exported.begin(), exported.end(), "IntraPubModule") != exported.end());

    const std::string trace_path = make_temp_path("plugin_multi", ".log");
    ScopedRemoveFile cleanup(trace_path);

    const std::string toml = "[launcher]\nname = \"multi-inst\"\nplugin_dirs = [\"" +
                             escape_toml_str(plugin_dir_path()) +
                             "\"]\n"
                             "[[module]]\nname = \"p1\"\nlib = \"vlink_launcher_test_plugin\"\n"
                             "class = \"ProbeModule\"\nmode = \"plugin\"\nperiod_ms = 20\n"
                             "params = { trace_file = \"" +
                             escape_toml_str(trace_path) +
                             "\", tag = \"one\", num = 7, flag = true, ratio = 2.5, url = \"shm://cam/0\" }\n"
                             "remaps = { \"shm://\" = \"intra://\" }\n"
                             "[[module]]\nname = \"p2\"\nlib = \"vlink_launcher_test_plugin\"\n"
                             "class = \"ProbeModule\"\nmode = \"plugin\"\ndepends_on = [\"p1\"]\nperiod_ms = 20\n"
                             "params = { trace_file = \"" +
                             escape_toml_str(trace_path) +
                             "\", tag = \"two\", url = \"shm://cam/1\" }\n"
                             "remaps = { \"shm://cam/1\" = \"intra://cam/remapped\" }\n"
                             "[[module]]\nname = \"single\"\nlib = \"vlink_launcher_test_single_plugin\"\n"
                             "mode = \"plugin\"\ndepends_on = [\"p2\"]\n"
                             "params = { trace_file = \"" +
                             escape_toml_str(trace_path) + "\" }\n";

    Launcher launcher;
    REQUIRE(launcher.load_toml(toml, "", &err));
    REQUIRE(launcher.start({}, &err));

    CHECK(wait_for_condition([&trace_path]() {
      const auto lines = read_lines(trace_path);
      return has_line_prefix(lines, "tick:p1:") && has_line_prefix(lines, "tick:p2:") &&
             has_line_prefix(lines, "start:single");
    }));

    CHECK_FALSE(launcher.stop_unit("p1", &err));
    CHECK(launcher.stop_unit("single", &err));
    CHECK(launcher.start_unit("single", &err));

    launcher.stop();

    const auto lines = read_lines(trace_path);
    const int init_p1 = find_line_index_prefix(lines, "init:p1:");
    const int init_p2 = find_line_index_prefix(lines, "init:p2:");
    const int init_single = find_line_index_prefix(lines, "init:single:");
    CHECK(init_p1 >= 0);
    CHECK(init_p2 > init_p1);
    CHECK(init_single > init_p2);
    CHECK(lines[static_cast<size_t>(init_p1)].find("url=intra://cam/0") != std::string::npos);
    CHECK(lines[static_cast<size_t>(init_p1)].find("num=7") != std::string::npos);
    CHECK(lines[static_cast<size_t>(init_p2)].find("url=intra://cam/remapped") != std::string::npos);

    {
      const std::string self_stop_trace = make_temp_path("self_stop", ".log");
      ScopedRemoveFile cleanup_self(self_stop_trace);

      const std::string self_toml = "[launcher]\nname = \"self-stop-test\"\nplugin_dirs = [\"" +
                                    escape_toml_str(plugin_dir_path()) +
                                    "\"]\n"
                                    "[[module]]\nname = \"opt\"\nlib = \"vlink_launcher_test_plugin\"\n"
                                    "class = \"ProbeModule\"\nmode = \"plugin\"\nrequired = false\nperiod_ms = 20\n"
                                    "params = { trace_file = \"" +
                                    escape_toml_str(self_stop_trace) +
                                    "\", auto_stop_after = 2 }\n"
                                    "[[module]]\nname = \"keeper\"\nlib = \"vlink_launcher_test_plugin\"\n"
                                    "class = \"ProbeModule\"\nmode = \"plugin\"\nrequired = false\nperiod_ms = 20\n"
                                    "params = { trace_file = \"" +
                                    escape_toml_str(self_stop_trace) + "\" }\n";

      Launcher self_launcher;
      REQUIRE(self_launcher.load_toml(self_toml, "", &err));
      REQUIRE(self_launcher.start({}, &err));

      std::atomic<bool> opt_stopped_while_keeper_running{false};
      std::thread observer([&self_launcher, &opt_stopped_while_keeper_running]() {
        const bool ok = wait_for_condition(
            [&self_launcher]() {
              const auto st = self_launcher.status();
              bool opt_done = false;
              bool keeper_up = false;

              for (const auto& s : st) {
                if (s.name == "opt" && s.state == Launcher::UnitState::kStopped) {
                  opt_done = true;
                }

                if (s.name == "keeper" && s.state == Launcher::UnitState::kRunning) {
                  keeper_up = true;
                }
              }

              return opt_done && keeper_up;
            },
            3000, 15);
        opt_stopped_while_keeper_running.store(ok, std::memory_order_release);
        self_launcher.request_stop();
      });

      CHECK(self_launcher.wait() == 0);
      observer.join();
      CHECK(opt_stopped_while_keeper_running.load(std::memory_order_acquire));
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "seamless_plugin_to_process_and_group_switching") {
    const std::string topic = "intra://launcher/switch/" + Uuid::random_hex(6);

    for (const std::string& mode_label : {std::string("plugin"), std::string("process"), std::string("group")}) {
      const std::string trace_path = make_temp_path("switch_" + mode_label, ".log");
      ScopedRemoveFile cleanup(trace_path);

      std::string toml;

      if (mode_label == "plugin") {
        toml = "[launcher]\nname = \"switch-plugin\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
               "\"]\n"
               "[scheduler]\nmode = \"deterministic\"\nqueue = \"priority\"\ntick_ms = 25\n"
               "[[module]]\nname = \"sub\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"IntraSubModule\"\n"
               "mode = \"plugin\"\npriority = 200\n"
               "params = { trace_file = \"" +
               escape_toml_str(trace_path) + "\", topic = \"" + topic +
               "\" }\n"
               "[[module]]\nname = \"pub\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"IntraPubModule\"\n"
               "mode = \"plugin\"\ndepends_on = [\"sub\"]\npriority = 100\n"
               "params = { trace_file = \"" +
               escape_toml_str(trace_path) + "\", topic = \"" + topic + "\" }\n";
      } else if (mode_label == "process") {
        toml = "[launcher]\nname = \"switch-process\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
               "\"]\n"
               "[[module]]\nname = \"upstream\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
               "mode = \"process\"\nperiod_ms = 25\n"
               "params = { trace_file = \"" +
               escape_toml_str(trace_path) +
               "\", tag = \"proc-up\" }\n"
               "[[module]]\nname = \"downstream\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
               "mode = \"process\"\ndepends_on = [\"upstream\"]\nperiod_ms = 25\n"
               "params = { trace_file = \"" +
               escape_toml_str(trace_path) + "\", tag = \"proc-down\" }\n";
      } else {
        toml = "[launcher]\nname = \"switch-group\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
               "\"]\n"
               "[scheduler]\nmode = \"deterministic\"\nqueue = \"priority\"\ntick_ms = 25\n"
               "[[module]]\nname = \"sub\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"IntraSubModule\"\n"
               "mode = \"process\"\ngroup = \"perception\"\npriority = 200\n"
               "params = { trace_file = \"" +
               escape_toml_str(trace_path) + "\", topic = \"" + topic +
               "\" }\n"
               "[[module]]\nname = \"pub\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"IntraPubModule\"\n"
               "mode = \"process\"\ngroup = \"perception\"\ndepends_on = [\"sub\"]\npriority = 100\n"
               "params = { trace_file = \"" +
               escape_toml_str(trace_path) + "\", topic = \"" + topic + "\" }\n";
      }

      Launcher::Config cfg;
      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      cfg = launcher.config();
      cfg.host_bin = launcher_server_bin();
      REQUIRE(launcher.set_config(cfg, &err));
      REQUIRE(launcher.start({}, &err));

      if (mode_label == "process") {
        const auto statuses = launcher.status();
        REQUIRE(statuses.size() == 2U);
        CHECK(statuses[0].pid > 0);
        CHECK(statuses[1].pid > 0);
        CHECK(statuses[0].pid != statuses[1].pid);

        CHECK(wait_for_condition([&trace_path]() {
          const auto lines = read_lines(trace_path);
          return has_line_prefix(lines, "tick:upstream:") && has_line_prefix(lines, "tick:downstream:");
        }));

        launcher.stop();

        const auto lines = read_lines(trace_path);
        const int start_up = find_line_index_prefix(lines, "start:upstream");
        const int init_down = find_line_index_prefix(lines, "init:downstream:");
        const int stop_down = find_line_index_prefix(lines, "stop:downstream");
        const int stop_up = find_line_index_prefix(lines, "stop:upstream");
        CHECK(start_up >= 0);
        CHECK(init_down > start_up);
        CHECK(stop_down >= 0);
        CHECK(stop_up > stop_down);
      } else {
        if (mode_label == "group") {
          const auto statuses = launcher.status();
          REQUIRE(statuses.size() == 2U);
          CHECK(statuses[0].pid > 0);
          CHECK(statuses[0].pid == statuses[1].pid);
          CHECK(statuses[0].pid != Utils::get_pid());
        }

        CHECK(wait_for_condition([&trace_path]() { return has_line_prefix(read_lines(trace_path), "recv:sub:msg-"); }));

        launcher.stop();

        const auto lines = read_lines(trace_path);
        const int stop_pub = find_line_index_prefix(lines, "stop:pub");
        const int stop_sub = find_line_index_prefix(lines, "stop:sub");
        CHECK(stop_pub >= 0);
        CHECK(stop_sub > stop_pub);
      }
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "startup_failure_rollback_in_plugin_and_process_modes") {
    for (const std::string& bad_mode : {std::string("plugin"), std::string("process")}) {
      const std::string trace_path = make_temp_path("rollback_" + bad_mode, ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml = "[launcher]\nname = \"rollback\"\nplugin_dirs = [\"" +
                               escape_toml_str(plugin_dir_path()) +
                               "\"]\n"
                               "[[module]]\nname = \"good\"\nlib = \"vlink_launcher_test_plugin\"\n"
                               "class = \"ProbeModule\"\nmode = \"plugin\"\n"
                               "params = { trace_file = \"" +
                               escape_toml_str(trace_path) +
                               "\" }\n"
                               "[[module]]\nname = \"bad\"\nlib = \"vlink_launcher_test_plugin\"\n"
                               "class = \"ProbeModule\"\nmode = \"" +
                               bad_mode +
                               "\"\ndepends_on = [\"good\"]\n"
                               "params = { trace_file = \"" +
                               escape_toml_str(trace_path) + "\", fail_init = true }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      Launcher::Config cfg = launcher.config();
      cfg.host_bin = launcher_server_bin();
      REQUIRE(launcher.set_config(cfg, &err));

      CHECK_FALSE(launcher.start({}, &err));
      CHECK_FALSE(launcher.is_running());

      const auto lines = read_lines(trace_path);
      CHECK(has_line_prefix(lines, "start:good"));
      CHECK(has_line_prefix(lines, "stop:good"));
    }
  }

#ifdef VLINK_ENABLE_COROUTINE
  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "cpp20_coroutine_module_plugin_and_process_drain") {
    for (const std::string& mode : {std::string("plugin"), std::string("process")}) {
      const std::string trace_path = make_temp_path("coro_" + mode, ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml = "[launcher]\nname = \"coro-test\"\nplugin_dirs = [\"" +
                               escape_toml_str(plugin_dir_path()) +
                               "\"]\n"
                               "[[module]]\nname = \"coro\"\nlib = \"vlink_launcher_test_plugin\"\n"
                               "class = \"CoroutineProbeModule\"\nmode = \"" +
                               mode +
                               "\"\n"
                               "params = { trace_file = \"" +
                               escape_toml_str(trace_path) + "\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      Launcher::Config cfg = launcher.config();
      cfg.host_bin = launcher_server_bin();
      REQUIRE(launcher.set_config(cfg, &err));
      REQUIRE(launcher.start({}, &err));

      CHECK(wait_for_condition([&trace_path]() {
        const auto lines = read_lines(trace_path);
        return has_line_prefix(lines, "coro_beat:coro") && has_line_prefix(lines, "coro_throw:coro");
      }));

      launcher.stop();

      const auto lines = read_lines(trace_path);
      const int done_idx = find_line_index_prefix(lines, "coro_done:coro");
      const int stop_idx = find_line_index_prefix(lines, "coro_stop:coro");
      CHECK(done_idx >= 0);
      CHECK(stop_idx > done_idx);
    }
  }
#endif

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "raw_process_restart_required_failure_and_pgid_cleanup") {
#ifndef _WIN32
    {
      const std::string toml = R"(
[launcher]
name = "restart-test"
stop_timeout_ms = 1000

[[process]]
name = "failing_worker"
cmd = "/bin/sh"
args = ["-c", "exit 2"]
required = true
restart = "on_failure"
restart_delay_ms = 40
max_restarts = 2
)";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      const int rc = launcher.wait();
      CHECK(rc == 1);

      const auto statuses = launcher.status();
      REQUIRE(statuses.size() == 1U);
      CHECK(statuses[0].restart_count == 2U);
      CHECK(statuses[0].state == Launcher::UnitState::kFailed);
    }

    {
      const std::string gc_pid_file = make_temp_path("grandchild", ".pid");
      ScopedRemoveFile cleanup(gc_pid_file);

      const std::string cmd_script = "sleep 30 & echo $! > \"" + gc_pid_file + "\"; exit 0";
      const std::string toml =
          "[launcher]\nname = \"pgid-test\"\nstop_timeout_ms = 500\n"
          "[[process]]\nname = \"spawner\"\ncmd = \"/bin/sh\"\n"
          "args = [\"-c\", \"" +
          escape_toml_str(cmd_script) + "\"]\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      CHECK(wait_for_condition([&gc_pid_file]() { return !read_lines(gc_pid_file).empty(); }));

      const auto lines = read_lines(gc_pid_file);
      REQUIRE(!lines.empty());
      const pid_t gc_pid = static_cast<pid_t>(Helpers::to_long(lines[0], -1));
      CHECK(gc_pid > 0);
      CHECK(::kill(gc_pid, 0) == 0);

      launcher.stop();

      const bool gc_reaped = wait_for_condition(
          [gc_pid]() {
            if (::kill(gc_pid, 0) != 0) {
              return true;
            }

#ifdef __linux__
            std::ifstream st("/proc/" + std::to_string(gc_pid) + "/stat");
            std::string line;

            if (!std::getline(st, line)) {
              return true;
            }

            const size_t rp = line.rfind(')');

            if (rp != std::string::npos && rp + 2U < line.size() && line[rp + 2U] == 'Z') {
              return true;
            }
#endif
            return false;
          },
          2000, 20);
      CHECK(gc_reaped);
    }
#endif
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "cli_and_standalone_loader_mock_integration") {
    const std::string manifest_path = make_temp_path("cli_manifest", ".toml");
    const std::string trace_path = make_temp_path("cli_trace", ".log");
    ScopedRemoveFile cleanup_manifest(manifest_path);
    ScopedRemoveFile cleanup_trace(trace_path);

    {
      std::ofstream ofs(manifest_path);
      ofs << "[launcher]\nname = \"cli-mock\"\nplugin_dirs = [\"" << escape_toml_str(plugin_dir_path()) << "\"]\n"
          << "[[module]]\nname = \"m1\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          << "mode = \"plugin\"\nperiod_ms = 25\n"
          << "params = { trace_file = \"" << escape_toml_str(trace_path) << "\", auto_stop_after = 2 }\n";
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_cli_bin(), {"list", "vlink_launcher_test_plugin", "--plugin-dir", plugin_dir_path()});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() == 0);
      std::string out;
      (void)proc.read_all_output(out);
      CHECK(out.find("ProbeModule") != std::string::npos);
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_cli_bin(), {"validate", manifest_path});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() == 0);
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_cli_bin(), {"graph", manifest_path});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() == 0);
      std::string dot_out;
      (void)proc.read_all_output(dot_out);
      CHECK(dot_out.find("digraph") != std::string::npos);
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_server_bin(), {"run", "--dry-run", manifest_path});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() == 0);
      std::string dry_out;
      (void)proc.read_all_output(dry_out);
      CHECK(dry_out.find("1. m1") != std::string::npos);
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_server_bin(), {manifest_path, "--dry-run"});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() == 0);
      std::string dry_out;
      (void)proc.read_all_output(dry_out);
      CHECK(dry_out.find("1. m1") != std::string::npos);
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_server_bin(), {"run", manifest_path});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() == 0);
      const auto lines = read_lines(trace_path);
      CHECK(has_line_prefix(lines, "tick:m1:2"));
      CHECK(has_line_prefix(lines, "stop:m1"));
    }

    {
      const std::string exec_trace = make_temp_path("cli_exec", ".log");
      ScopedRemoveFile cleanup_exec(exec_trace);
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_server_bin(),
                 {"exec", "vlink_launcher_test_plugin", "--class", "ProbeModule", "--name", "exec_mod", "--plugin-dir",
                  plugin_dir_path(), "--period-ms", "20", "--params",
                  "{\"trace_file\":\"" + escape_toml_str(exec_trace) + "\",\"auto_stop_after\":2}"});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() == 0);
      const auto lines = read_lines(exec_trace);
      CHECK(has_line_prefix(lines, "tick:exec_mod:2"));
      CHECK(has_line_prefix(lines, "stop:exec_mod"));
    }

    {
      const std::string standalone_trace = make_temp_path("standalone", ".log");
      ScopedRemoveFile cleanup_sa(standalone_trace);
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(standalone_test_bin(),
                 {"--name", "sa_mod", "--period-ms", "20", "--params",
                  "{\"trace_file\":\"" + escape_toml_str(standalone_trace) + "\",\"auto_stop_after\":2}"});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() == 0);
      const auto lines = read_lines(standalone_trace);
      CHECK(has_line_prefix(lines, "tick:sa_mod:2"));
      CHECK(has_line_prefix(lines, "stop:sa_mod"));
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "systemd_watchdog_heartbeat_notify_ready_and_status") {
    {
      const std::string trace_path = make_temp_path("notify_ready", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string params_json =
          "{\"trace_file\":\"" + escape_toml_str(trace_path) + "\",\"heartbeat\":true,\"status_text\":\"healthy-v1\"}";
      const std::string toml =
          "[launcher]\nname = \"systemd-ok\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\n"
          "[[process]]\nname = \"svc\"\ncmd = \"" +
          escape_toml_str(standalone_test_bin()) +
          "\"\nargs = [\"--name\", \"svc\", \"--period-ms\", \"30\", \"--params\", \"" + escape_toml_str(params_json) +
          "\"]\nnotify_ready = true\nwatchdog_ms = 400\n"
          "[[module]]\nname = \"after_svc\"\nlib = \"vlink_launcher_test_plugin\"\n"
          "class = \"ProbeModule\"\nmode = \"plugin\"\ndepends_on = [\"svc\"]\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\", status_text = \"plugin-ok\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      CHECK(wait_for_condition([&launcher]() {
        const auto st = launcher.status();
        bool svc_ok = false;
        bool mod_ok = false;

        for (const auto& s : st) {
          if (s.name == "svc" && s.status_text == "healthy-v1") {
            svc_ok = true;
          }

          if (s.name == "after_svc" && s.status_text == "plugin-ok") {
            mod_ok = true;
          }
        }

        return svc_ok && mod_ok;
      }));

      std::thread stop_thr([&launcher]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        launcher.request_stop();
      });
      CHECK(launcher.wait() == 0);
      stop_thr.join();

      const auto lines = read_lines(trace_path);
      const int svc_start = find_line_index_prefix(lines, "start:svc");
      const int mod_init = find_line_index_prefix(lines, "init:after_svc:");
      CHECK(svc_start >= 0);
      CHECK(mod_init > svc_start);
    }

    {
      const std::string trace_path = make_temp_path("wd_timeout", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml = "[launcher]\nname = \"wd-restart\"\nplugin_dirs = [\"" +
                               escape_toml_str(plugin_dir_path()) +
                               "\"]\nstop_timeout_ms = 500\n"
                               "[[module]]\nname = \"hung_mod\"\nlib = \"vlink_launcher_test_plugin\"\n"
                               "class = \"ProbeModule\"\nmode = \"process\"\nperiod_ms = 30\n"
                               "watchdog_ms = 180\nrequired = true\nrestart = \"on_failure\"\n"
                               "restart_delay_ms = 40\nmax_restarts = 1\n"
                               "params = { trace_file = \"" +
                               escape_toml_str(trace_path) + "\", heartbeat = true, heartbeat_limit = 1 }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      Launcher::Config cfg = launcher.config();
      cfg.host_bin = launcher_server_bin();
      REQUIRE(launcher.set_config(cfg, &err));
      REQUIRE(launcher.start({}, &err));

      const int rc = launcher.wait();
      CHECK(rc == 1);

      const auto st = launcher.status();
      REQUIRE(st.size() == 1U);
      CHECK(st[0].restart_count == 1U);
      CHECK(st[0].state == Launcher::UnitState::kFailed);
      CHECK(st[0].last_error.find("Watchdog") != std::string::npos);
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "toml_config_exhaustive_errors_and_api_state_guards") {
    Launcher launcher;
    std::string err;

    CHECK_FALSE(launcher.load_file("/nonexistent/vlink/missing_manifest.toml", &err));
    CHECK_FALSE(err.empty());

    CHECK_FALSE(launcher.load_toml("[[module]\nbroken = ", "", &err));
    CHECK_FALSE(err.empty());

    const std::vector<std::string> bad_manifests = {
        "[launcher]\nunknown_key = 1\n",
        "[scheduler]\nunknown_sched = 1\n",
        "[scheduler]\nmode = \"bogus\"\n",
        "[scheduler]\nqueue = \"bogus\"\n",
        "[scheduler]\nstrategy = \"bogus\"\n",
        "[scheduler]\nos_policy = \"bogus\"\n",
        "[scheduler]\nthreads = 0\n",
        "[scheduler]\nthreads = 65\n",
        "[[module]]\nlib = \"x\"\n",
        "[[module]]\nname = \"a\"\n",
        "[[module]]\nname = \"a\"\nlib = \"x\"\nunknown_mod_key = 1\n",
        "[[module]]\nname = \"a\"\nlib = \"x\"\nmode = \"bogus\"\n",
        "[[module]]\nname = \"a\"\nlib = \"x\"\npriority = 0\n",
        "[[module]]\nname = \"a\"\nlib = \"x\"\npriority = 70000\n",
        "[[module]]\nname = \"a\"\nlib = \"x\"\nremaps = { a = 123 }\n",
        "[[module]]\nname = \"a\"\nlib = \"x\"\nparams = { v = inf }\n",
        "[[module]]\nname = \"a\"\nlib = \"x\"\nparams = { v = -inf }\n",
        "[[module]]\nname = \"a\"\nlib = \"x\"\nrestart = \"bogus\"\n",
        "[[module]]\nname = \"a\"\nlib = \"x\"\n[module.scheduler]\nunknown_sub = true\n",
        "[[module]]\nname = \"a\"\nlib = \"x\"\nmode = \"process\"\ngroup = \"g1\"\n"
        "[module.scheduler]\ndedicated = false\nqueue = \"priority\"\n"
        "[[module]]\nname = \"b\"\nlib = \"x\"\nmode = \"process\"\ngroup = \"g1\"\n",
        "[[module]]\nname = \"dup\"\nlib = \"x\"\n[[module]]\nname = \"dup\"\nlib = \"y\"\n",
        "[[process]]\ncmd = \"true\"\n",
        "[[process]]\nname = \"p\"\n",
        "[[process]]\nname = \"p\"\ncmd = \"true\"\nunknown_proc_key = 1\n",
        "[[process]]\nname = \"dup\"\ncmd = \"true\"\n[[process]]\nname = \"dup\"\ncmd = \"true\"\n",
        "[[module]]\nname = \"dup\"\nlib = \"x\"\n[[process]]\nname = \"dup\"\ncmd = \"true\"\n",
        "[[module]]\nname = \"a\"\nlib = \"x\"\ndepends_on = [\"missing\"]\n",
        "[[module]]\nname = \"a\"\nlib = \"x\"\ndepends_on = [\"a\"]\n",
    };

    for (const auto& bad : bad_manifests) {
      err.clear();
      CHECK_FALSE(launcher.load_toml(bad, "", &err));
      CHECK_FALSE(err.empty());
    }

    const std::string manifest_file = make_temp_path("load_file_ok", ".toml");
    ScopedRemoveFile cleanup_file(manifest_file);
    {
      std::ofstream ofs(manifest_file);
      ofs << "[launcher]\nname = \"file-loaded\"\nplugin_dirs = [\"${this_dir}\"]\n"
          << "[[module]]\nname = \"u1\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n";
    }

    REQUIRE(launcher.load_file(manifest_file, &err));
    CHECK(launcher.config().name == "file-loaded");

    Launcher::Filter bad_only;
    bad_only.only = {"no_such_unit"};
    CHECK_FALSE(launcher.validate(bad_only, &err));

    Launcher::Filter bad_skip;
    bad_skip.skip = {"no_such_unit"};
    CHECK_FALSE(launcher.validate(bad_skip, &err));

    CHECK_FALSE(launcher.step());
    CHECK_FALSE(launcher.start_unit("u1", &err));
    CHECK_FALSE(launcher.stop_unit("u1", &err));

    Launcher::Config run_cfg = launcher.config();
    run_cfg.plugin_dirs.push_back(plugin_dir_path());
    REQUIRE(launcher.set_config(run_cfg, &err));
    REQUIRE(launcher.start({}, &err));

    CHECK_FALSE(launcher.start({}, &err));
    CHECK_FALSE(launcher.load_file(manifest_file, &err));
    CHECK_FALSE(launcher.load_toml("[launcher]\nname = \"x\"\n", "", &err));
    CHECK_FALSE(launcher.set_config(run_cfg, &err));
    CHECK_FALSE(launcher.start_unit("unknown", &err));
    CHECK_FALSE(launcher.stop_unit("unknown", &err));

    launcher.stop();

    const auto missing_mods = Launcher::list_modules("no_such_vlink_plugin_xyz", {plugin_dir_path()}, &err);
    CHECK(missing_mods.empty());
    CHECK_FALSE(err.empty());
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "scheduler_concurrent_stress_backpressure_dedup_autotick_and_self_stop") {
    for (const auto strategy :
         {MessageLoop::kOptimizationStrategy, MessageLoop::kPopStrategy, MessageLoop::kBlockStrategy}) {
      for (const auto qtype : {MessageLoop::kNormalType, MessageLoop::kLockfreeType}) {
        LauncherScheduler::Config cfg;
        cfg.name = "stress-q";
        cfg.mode = LauncherScheduler::Mode::kSingle;
        cfg.queue = qtype;
        cfg.strategy = strategy;

        LauncherScheduler sched(cfg);
        CHECK_FALSE(sched.post([]() {}));
        CHECK_FALSE(sched.post_handle([]() {}).valid());
        REQUIRE(sched.start());
        CHECK_FALSE(sched.start());

        constexpr int kThreads = 4;
        constexpr int kPerThread = 100;
        std::atomic<int> executed{0};
        std::vector<std::thread> producers;
        producers.reserve(kThreads);

        for (int t = 0; t < kThreads; ++t) {
          producers.emplace_back([&sched, &executed]() {
            for (int i = 0; i < kPerThread; ++i) {
              while (!sched.post([&executed]() { executed.fetch_add(1, std::memory_order_relaxed); })) {
                Utils::yield_cpu();
              }
            }
          });
        }

        for (auto& th : producers) {
          th.join();
        }

        CHECK(wait_for_condition([&executed]() { return executed.load(std::memory_order_relaxed) == 400; }));
        sched.stop();
      }
    }

    {
      LauncherScheduler::Config det_cfg;
      det_cfg.name = "dedup-auto";
      det_cfg.mode = LauncherScheduler::Mode::kDeterministic;
      det_cfg.tick_ms = 15;

      LauncherScheduler sched(det_cfg);
      std::atomic<int> a_cnt{0};
      std::atomic<int> b_cnt{0};

      CHECK_FALSE(sched.add_task("", []() {}));
      CHECK(sched.add_task("A", [&a_cnt]() { a_cnt.fetch_add(1, std::memory_order_relaxed); }));
      CHECK_FALSE(sched.add_task("A", []() {}));
      CHECK(sched.add_task("B", [&b_cnt]() { b_cnt.fetch_add(1, std::memory_order_relaxed); }, {"A", "A"}));

      REQUIRE(sched.start());
      CHECK_FALSE(sched.add_task("C", []() {}));
      CHECK(wait_for_condition([&sched]() { return sched.step_count() >= 3U; }));
      CHECK(a_cnt.load(std::memory_order_relaxed) >= 3);
      CHECK(b_cnt.load(std::memory_order_relaxed) >= 3);
      sched.stop();

      sched.clear_tasks();
      CHECK(sched.task_order().empty());
    }

    {
      LauncherScheduler::Config multi_cfg;
      multi_cfg.name = "wide-multi-dag";
      multi_cfg.mode = LauncherScheduler::Mode::kMulti;
      multi_cfg.threads = 3;

      LauncherScheduler sched(multi_cfg);
      std::atomic<int> leaf_done{0};
      CHECK(sched.add_task("root", []() {}));
      CHECK(sched.add_task("w1", []() {}, {"root", "root"}));
      CHECK(sched.add_task("w2", []() {}, {"root"}));
      CHECK(sched.add_task("w3", []() {}, {"root"}));
      CHECK(sched.add_task("join", [&leaf_done]() { leaf_done.fetch_add(1, std::memory_order_relaxed); },
                           {"w1", "w2", "w3"}));

      REQUIRE(sched.start());

      for (int i = 0; i < 5; ++i) {
        CHECK(sched.step());
      }

      CHECK(leaf_done.load(std::memory_order_relaxed) == 5);
      sched.stop();
    }

    {
      LauncherScheduler::Config self_stop_cfg;
      self_stop_cfg.name = "self-stop-loop";
      self_stop_cfg.mode = LauncherScheduler::Mode::kSingle;

      LauncherScheduler sched(self_stop_cfg);
      REQUIRE(sched.start());
      CHECK(sched.post([&sched]() { sched.stop(); }));
      CHECK(wait_for_condition([&sched]() { return !sched.is_running(); }, 2000, 10));
      sched.stop();
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "module_context_params_remaps_and_exception_resilience") {
    const std::string trace_path = make_temp_path("ctx_resilience", ".log");
    ScopedRemoveFile cleanup(trace_path);

    {
      const std::string toml =
          "[launcher]\nname = \"ctx-check\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\n"
          "[[module]]\nname = \"m\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"plugin\"\nperiod_ms = 20\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) +
          "\", tag = \"alpha\", num = 12, dump_params = true, throw_on_tick = true, throw_on_stop = true, "
          "url = \"shm://cam/front/raw\", nested = { arr = [1, 2, 3] } }\n"
          "remaps = { \"shm://\" = \"dds://\", \"shm://cam/front\" = \"intra://front\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      CHECK(wait_for_condition([&trace_path]() {
        const auto lines = read_lines(trace_path);
        return has_line_prefix(lines, "tick:m:2");
      }));

      launcher.stop();

      const auto lines = read_lines(trace_path);
      const int init_idx = find_line_index_prefix(lines, "init:m:");
      REQUIRE(init_idx >= 0);
      CHECK(lines[static_cast<size_t>(init_idx)].find("url=intra://front/raw") != std::string::npos);

      const int params_idx = find_line_index_prefix(lines, "params:m:");
      REQUIRE(params_idx >= 0);
      CHECK(lines[static_cast<size_t>(params_idx)].find("\"arr\":[1,2,3]") != std::string::npos);

      const int fb_idx = find_line_index_prefix(lines, "fallback:m:");
      REQUIRE(fb_idx >= 0);
      CHECK(lines[static_cast<size_t>(fb_idx)].find("int=99:bool=1:double=7:str=fb") != std::string::npos);
      CHECK(has_line_prefix(lines, "stop:m"));
    }

    for (const std::string& fail_key :
         {std::string("fail_start"), std::string("throw_on_init"), std::string("throw_on_start")}) {
      const std::string err_trace = make_temp_path("fail_" + fail_key, ".log");
      ScopedRemoveFile cleanup_err(err_trace);

      const std::string toml =
          "[launcher]\nname = \"fail-check\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\n"
          "[[module]]\nname = \"bad\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "params = { trace_file = \"" +
          escape_toml_str(err_trace) + "\", " + fail_key + " = true }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      CHECK_FALSE(launcher.start({}, &err));
      CHECK_FALSE(launcher.is_running());

      if (fail_key == "fail_start") {
        CHECK(has_line_prefix(read_lines(err_trace), "stop:bad"));
      }
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "dedicated_scheduler_thread_isolation_and_unit_restart") {
    const std::string trace_path = make_temp_path("dedicated_tid", ".log");
    ScopedRemoveFile cleanup(trace_path);

    const std::string toml =
        "[launcher]\nname = \"dedicated-test\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
        "\"]\n"
        "[scheduler]\nmode = \"single\"\nqueue = \"normal\"\n"
        "[[module]]\nname = \"shared_mod\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
        "mode = \"plugin\"\nperiod_ms = 20\nparams = { trace_file = \"" +
        escape_toml_str(trace_path) +
        "\" }\n"
        "[[module]]\nname = \"ded_lockfree\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
        "mode = \"plugin\"\nperiod_ms = 20\nparams = { trace_file = \"" +
        escape_toml_str(trace_path) +
        "\" }\n"
        "[module.scheduler]\ndedicated = true\nmode = \"single\"\nqueue = \"lockfree\"\n"
        "[[module]]\nname = \"ded_det\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
        "mode = \"plugin\"\nparams = { trace_file = \"" +
        escape_toml_str(trace_path) +
        "\" }\n"
        "[module.scheduler]\ndedicated = true\nmode = \"deterministic\"\ntick_ms = 20\n";

    Launcher launcher;
    std::string err;
    REQUIRE(launcher.load_toml(toml, "", &err));
    REQUIRE(launcher.start({}, &err));

    CHECK(wait_for_condition([&trace_path]() {
      const auto lines = read_lines(trace_path);
      return has_line_prefix(lines, "tick:shared_mod:1") && has_line_prefix(lines, "tick:ded_lockfree:1") &&
             has_line_prefix(lines, "tick:ded_det:1");
    }));

    const auto lines = read_lines(trace_path);
    const int shared_idx = find_line_index_prefix(lines, "tick:shared_mod:1");
    const int ded_idx = find_line_index_prefix(lines, "tick:ded_lockfree:1");
    const int det_idx = find_line_index_prefix(lines, "tick:ded_det:1");
    REQUIRE(shared_idx >= 0);
    REQUIRE(ded_idx >= 0);
    REQUIRE(det_idx >= 0);

    const auto extract_tid = [](const std::string& line) -> std::string {
      const auto pos = line.find(":tid=");
      return (pos != std::string::npos) ? line.substr(pos + 5) : "";
    };
    const std::string shared_tid = extract_tid(lines[static_cast<size_t>(shared_idx)]);
    const std::string ded_tid = extract_tid(lines[static_cast<size_t>(ded_idx)]);
    const std::string det_tid = extract_tid(lines[static_cast<size_t>(det_idx)]);
    CHECK(!shared_tid.empty());
    CHECK(ded_tid != shared_tid);
    CHECK(det_tid != shared_tid);
    CHECK(det_tid != ded_tid);

    CHECK(launcher.stop_unit("ded_lockfree", &err));
    CHECK(launcher.start_unit("ded_lockfree", &err));
    launcher.stop();
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "plugin_watchdog_timeout_and_required_stop_propagation") {
    {
      const std::string trace_path = make_temp_path("plugin_wd_req", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml =
          "[launcher]\nname = \"plugin-wd-req\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\n"
          "[[module]]\nname = \"stalled_plugin\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"plugin\"\nperiod_ms = 25\nwatchdog_ms = 140\nrequired = true\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\", heartbeat = true, heartbeat_limit = 1 }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      CHECK(launcher.wait() == 1);
      const auto st = launcher.status();
      REQUIRE(st.size() == 1U);
      CHECK(st[0].state == Launcher::UnitState::kFailed);
      CHECK(st[0].last_error.find("Watchdog") != std::string::npos);
    }

    {
      const std::string trace_path = make_temp_path("plugin_req_stop", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml =
          "[launcher]\nname = \"plugin-req-stop\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\n"
          "[[module]]\nname = \"req_mod\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"plugin\"\nperiod_ms = 20\nrequired = true\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) +
          "\", auto_stop_after = 2 }\n"
          "[[module]]\nname = \"other_mod\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"plugin\"\nperiod_ms = 20\nrequired = false\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));
      CHECK(launcher.wait() == 0);
      CHECK(has_line_prefix(read_lines(trace_path), "stop:other_mod"));
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "process_restart_policies_and_interruptible_startup_delay") {
#ifndef _WIN32
    {
      const std::string toml = R"(
[launcher]
name = "restart-always"
stop_timeout_ms = 500

[[process]]
name = "clean_worker"
cmd = "/bin/sh"
args = ["-c", "exit 0"]
restart = "always"
restart_delay_ms = 30
max_restarts = 2
)";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      std::thread observer([&launcher]() {
        (void)wait_for_condition([&launcher]() {
          const auto st = launcher.status();
          return !st.empty() && st[0].restart_count == 2U && st[0].state == Launcher::UnitState::kStopped;
        });
        launcher.request_stop();
      });

      CHECK(launcher.wait() == 0);
      observer.join();
      const auto st = launcher.status();
      REQUIRE(st.size() == 1U);
      CHECK(st[0].restart_count == 2U);
    }

    {
      const std::string toml = R"(
[launcher]
name = "optional-fail"
stop_timeout_ms = 500

[[process]]
name = "opt_bad"
cmd = "/bin/sh"
args = ["-c", "exit 3"]
required = false
restart = "no"

[[process]]
name = "keeper"
cmd = "/bin/sleep"
args = ["30"]
required = false
)";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      bool saw_opt_failed_and_keeper_running = false;
      std::thread observer([&launcher, &saw_opt_failed_and_keeper_running]() {
        saw_opt_failed_and_keeper_running = wait_for_condition([&launcher]() {
          const auto st = launcher.status();
          bool opt_failed = false;
          bool keeper_running = false;

          for (const auto& s : st) {
            if (s.name == "opt_bad" && s.state == Launcher::UnitState::kFailed && s.restart_count == 0U) {
              opt_failed = true;
            }

            if (s.name == "keeper" && s.state == Launcher::UnitState::kRunning) {
              keeper_running = true;
            }
          }

          return opt_failed && keeper_running;
        });
        launcher.request_stop();
      });

      CHECK(launcher.wait() == 0);
      observer.join();
      CHECK(saw_opt_failed_and_keeper_running);
    }

    {
      const std::string toml = R"(
[launcher]
name = "delay-cancel"

[[process]]
name = "delayed"
cmd = "/bin/true"
delay_ms = 3000
)";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));

      ElapsedTimer delay_timer;
      delay_timer.start();
      std::thread killer([&launcher]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        launcher.request_stop();
      });

      CHECK_FALSE(launcher.start({}, &err));
      killer.join();
      const int64_t elapsed = delay_timer.get();
      CHECK(elapsed < 1000);
    }
#endif
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture,
                    "notify_unsupervised_ready_timeout_status_sanitization_and_concurrent_status") {
    CHECK_FALSE(LauncherNotify::is_active());
    CHECK(LauncherNotify::watchdog_ms() == 0U);
    CHECK_FALSE(LauncherNotify::ready());
    CHECK_FALSE(LauncherNotify::heartbeat());
    CHECK_FALSE(LauncherNotify::set_status("ignored"));
    CHECK_FALSE(LauncherNotify::stopping());

    {
      const std::string trace_path = make_temp_path("status_sanitize", ".log");
      ScopedRemoveFile cleanup(trace_path);

      std::string dirty_status = "line1\t\x01\nline2-";
      dirty_status.append(240U, 'X');

      Launcher::Config cfg;
      cfg.name = "status-sanitize";
      cfg.plugin_dirs = {plugin_dir_path()};
      Launcher::ModuleSpec m;
      m.name = "smod";
      m.lib = "vlink_launcher_test_plugin";
      m.class_name = "ProbeModule";
      m.mode = Launcher::UnitMode::kPlugin;
      m.params_json = "{\"trace_file\":\"" + escape_toml_str(trace_path) + "\",\"status_text\":\"line1\\t\\nline2-" +
                      std::string(240U, 'X') + "\"}";
      cfg.modules.push_back(std::move(m));

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.set_config(cfg, &err));
      REQUIRE(launcher.start({}, &err));

      std::atomic<bool> stop_readers{false};
      std::thread reader([&launcher, &stop_readers]() {
        while (!stop_readers.load(std::memory_order_acquire)) {
          (void)launcher.status();
          Utils::yield_cpu();
        }
      });
      struct ReaderJoinGuard final {
        std::atomic<bool>& flag;
        std::thread& th;
        ~ReaderJoinGuard() {
          flag.store(true, std::memory_order_release);
          if (th.joinable()) {
            th.join();
          }
        }
      } reader_guard{stop_readers, reader};

      const auto st = launcher.status();
      REQUIRE(st.size() == 1U);
      CHECK(st[0].status_text.size() == 191U);
      CHECK(st[0].status_text.find('\n') == std::string::npos);
      CHECK(st[0].status_text.find('\t') == std::string::npos);

      stop_readers.store(true, std::memory_order_release);
      reader.join();
      launcher.stop();
    }

#ifndef _WIN32
    {
      const std::string trace_path = make_temp_path("ready_timeout", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml =
          "[launcher]\nname = \"ready-timeout\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstart_timeout_ms = 250\nstop_timeout_ms = 500\n"
          "[[module]]\nname = \"first\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) +
          "\" }\n"
          "[[process]]\nname = \"never_ready\"\ncmd = \"/bin/sleep\"\nargs = [\"30\"]\n"
          "depends_on = [\"first\"]\nnotify_ready = true\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      CHECK_FALSE(launcher.start({}, &err));
      CHECK_FALSE(launcher.is_running());
      CHECK(err.find("LauncherNotify::ready()") != std::string::npos);
      CHECK(has_line_prefix(read_lines(trace_path), "stop:first"));
    }
#endif
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "process_group_watchdog_restart_propagates_to_all_group_members") {
    const std::string trace_path = make_temp_path("group_wd", ".log");
    ScopedRemoveFile cleanup(trace_path);

    const std::string toml =
        "[launcher]\nname = \"group-wd\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
        "\"]\nstop_timeout_ms = 500\n"
        "[[group]]\nname = \"workers\"\nrequired = true\nwatchdog_ms = 180\n"
        "restart = \"on_failure\"\nrestart_delay_ms = 40\nmax_restarts = 1\n"
        "[[module]]\nname = \"g_a\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
        "mode = \"process\"\ngroup = \"workers\"\nperiod_ms = 25\n"
        "params = { trace_file = \"" +
        escape_toml_str(trace_path) +
        "\", heartbeat = true, heartbeat_limit = 1 }\n"
        "[[module]]\nname = \"g_b\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
        "mode = \"process\"\ngroup = \"workers\"\ndepends_on = [\"g_a\"]\nperiod_ms = 25\n"
        "params = { trace_file = \"" +
        escape_toml_str(trace_path) + "\" }\n";

    Launcher launcher;
    std::string err;
    REQUIRE(launcher.load_toml(toml, "", &err));
    Launcher::Config cfg = launcher.config();
    cfg.host_bin = launcher_server_bin();
    REQUIRE(launcher.set_config(cfg, &err));
    REQUIRE(launcher.start({}, &err));

    CHECK(launcher.wait() == 1);

    const auto st = launcher.status();
    REQUIRE(st.size() == 2U);
    CHECK(st[0].restart_count == 1U);
    CHECK(st[1].restart_count == 1U);
    CHECK(st[0].state == Launcher::UnitState::kFailed);
    CHECK(st[1].state == Launcher::UnitState::kFailed);
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "cli_error_paths_filters_host_and_standalone_validation") {
    const std::string manifest_path = make_temp_path("cli_filter", ".toml");
    const std::string trace_path = make_temp_path("cli_filter_trace", ".log");
    ScopedRemoveFile cleanup_manifest(manifest_path);
    ScopedRemoveFile cleanup_trace(trace_path);

    {
      std::ofstream ofs(manifest_path);
      ofs << "[launcher]\nname = \"cli-filter\"\nplugin_dirs = [\"" << escape_toml_str(plugin_dir_path()) << "\"]\n"
          << "[[module]]\nname = \"a\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          << "period_ms = 20\nparams = { trace_file = \"" << escape_toml_str(trace_path) << "\" }\n"
          << "[[module]]\nname = \"b\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          << "depends_on = [\"a\"]\nrequired = true\nperiod_ms = 20\n"
          << "params = { trace_file = \"" << escape_toml_str(trace_path) << "\", auto_stop_after = 2 }\n"
          << "[[module]]\nname = \"c\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          << "depends_on = [\"b\"]\nparams = { trace_file = \"" << escape_toml_str(trace_path) << "\" }\n";
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_server_bin(), {"run", "--only", "b", manifest_path});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() == 0);
      const auto lines = read_lines(trace_path);
      CHECK(has_line_prefix(lines, "init:a:"));
      CHECK(has_line_prefix(lines, "init:b:"));
      CHECK_FALSE(has_line_prefix(lines, "init:c:"));
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_cli_bin(), {"validate", "/nonexistent/manifest.toml"});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() != 0);
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_cli_bin(), {"list", "nonexistent_plugin_xyz"});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() != 0);
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_server_bin(), {"exec", "vlink_launcher_test_plugin", "--params", "[1,2,3]"});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() != 0);
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_server_bin(), {"exec", "vlink_launcher_test_plugin", "--remaps", "{\"a\":123}"});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() != 0);
    }

    {
      const std::string det_exec_trace = make_temp_path("cli_exec_det", ".log");
      ScopedRemoveFile cleanup_det(det_exec_trace);
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_server_bin(), {"exec",
                                         "vlink_launcher_test_plugin",
                                         "--class",
                                         "ProbeModule",
                                         "--name",
                                         "det_exec",
                                         "--plugin-dir",
                                         plugin_dir_path(),
                                         "--mode",
                                         "deterministic",
                                         "--queue",
                                         "priority",
                                         "--priority",
                                         "300",
                                         "--os-policy",
                                         "default",
                                         "--tick-ms",
                                         "20",
                                         "--remaps",
                                         "{\"shm://\":\"intra://\"}",
                                         "--params",
                                         "{\"trace_file\":\"" + escape_toml_str(det_exec_trace) +
                                             "\",\"url\":\"shm://x/1\",\"auto_stop_after\":2}"});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() == 0);
      const auto lines = read_lines(det_exec_trace);
      const int idx = find_line_index_prefix(lines, "init:det_exec:");
      REQUIRE(idx >= 0);
      CHECK(lines[static_cast<size_t>(idx)].find("url=intra://x/1") != std::string::npos);
      CHECK(has_line_prefix(lines, "tick:det_exec:2"));
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_server_bin(), {"host", "--help"});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() == 0);
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_server_bin(), {"host"});
      REQUIRE(proc.wait_for_started(3000));
      proc.close_write_channel();
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() != 0);
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(standalone_test_bin(), {"--params", "not-json"});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() != 0);
    }

    {
      const std::string fail_sa_trace = make_temp_path("sa_fail_start", ".log");
      ScopedRemoveFile cleanup_sa_fail(fail_sa_trace);
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(standalone_test_bin(),
                 {"--name", "bad_sa", "--params",
                  "{\"trace_file\":\"" + escape_toml_str(fail_sa_trace) + "\",\"fail_start\":true}"});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() != 0);
      CHECK(has_line_prefix(read_lines(fail_sa_trace), "stop:bad_sa"));
    }
  }

#ifdef VLINK_ENABLE_COROUTINE
  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "cpp20_coroutine_multi_concurrent_priority_and_post_stop_rejection") {
    const std::string trace_path = make_temp_path("coro_multi", ".log");
    ScopedRemoveFile cleanup(trace_path);

    const std::string toml =
        "[launcher]\nname = \"coro-multi\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
        "\"]\n"
        "[scheduler]\nmode = \"single\"\nqueue = \"priority\"\n"
        "[[module]]\nname = \"cm\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"CoroutineProbeModule\"\n"
        "mode = \"plugin\"\n"
        "params = { trace_file = \"" +
        escape_toml_str(trace_path) + "\", coro_count = 6, spawn_after_stop = true }\n";

    Launcher launcher;
    std::string err;
    REQUIRE(launcher.load_toml(toml, "", &err));
    REQUIRE(launcher.start({}, &err));

    CHECK(wait_for_condition([&trace_path]() {
      const auto lines = read_lines(trace_path);

      for (int i = 0; i < 6; ++i) {
        if (!has_line_prefix(lines, "coro_beat:cm:" + std::to_string(i))) {
          return false;
        }
      }

      return has_line_prefix(lines, "coro_throw:cm");
    }));

    launcher.stop();

    const auto lines = read_lines(trace_path);

    for (int i = 0; i < 6; ++i) {
      CHECK(has_line_prefix(lines, "coro_done:cm:" + std::to_string(i)));
    }

    CHECK(has_line_prefix(lines, "coro_post_stop_rejected:1"));
    CHECK(has_line_prefix(lines, "coro_stop:cm"));
  }
#endif

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "scheduler_orchestration_edges_remove_dynamic_enable_and_stats") {
    LauncherScheduler::Config cfg;
    cfg.name = "orch-test";
    cfg.mode = LauncherScheduler::Mode::kDeterministic;
    cfg.queue = MessageLoop::kPriorityType;

    LauncherScheduler sched(cfg);
    std::vector<std::string> log;
    bool should_throw = true;

    CHECK(sched.add_task("n1", [&log]() { log.push_back("n1"); }, {}, 100));
    CHECK(sched.add_task("n2", [&log]() { log.push_back("n2"); }, {}, 200));
    CHECK(sched.add_task(
        "n3",
        [&log, &should_throw]() {
          log.push_back("n3");

          if (should_throw) {
            throw std::runtime_error("boom");
          }
        },
        {}, 100));
    CHECK(sched.add_task("temp", []() {}, {}));

    CHECK(sched.add_edge("n1", "n2"));
    CHECK(sched.add_edge("n2", "n3"));
    CHECK(sched.add_edge("n1", "n2"));
    CHECK_FALSE(sched.add_edge("missing", "n2"));
    CHECK(sched.remove_task("temp"));
    CHECK_FALSE(sched.remove_task("temp"));

    REQUIRE(sched.start());
    CHECK_FALSE(sched.add_edge("n1", "n3"));
    CHECK_FALSE(sched.remove_task("n1"));

    CHECK(sched.step());
    REQUIRE(log.size() == 3U);
    CHECK(log[0] == "n1");
    CHECK(log[1] == "n2");
    CHECK(log[2] == "n3");

    CHECK(sched.set_task_enabled("n2", false));
    CHECK_FALSE(sched.set_task_enabled("no_such", false));
    should_throw = false;
    log.clear();

    CHECK(sched.step());
    REQUIRE(log.size() == 2U);
    CHECK(log[0] == "n1");
    CHECK(log[1] == "n3");

    const auto stats = sched.task_stats();
    REQUIRE(stats.size() == 3U);
    CHECK(stats[0].name == "n1");
    CHECK(stats[0].runs == 2U);
    CHECK(stats[1].name == "n2");
    CHECK(stats[1].runs == 1U);
    CHECK_FALSE(stats[1].enabled);
    CHECK(stats[2].name == "n3");
    CHECK(stats[2].runs == 1U);
    CHECK(stats[2].failures == 1U);

    sched.stop();
  }

#ifdef VLINK_ENABLE_COROUTINE
  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "scheduler_cpp20_coroutine_dag_co_step_when_all_and_drain") {
    LauncherScheduler::Config cfg;
    cfg.name = "coro-orch";
    cfg.mode = LauncherScheduler::Mode::kDeterministic;
    cfg.queue = MessageLoop::kPriorityType;

    LauncherScheduler sched(cfg);
    std::mutex trace_mtx;
    std::vector<std::string> trace;

    CHECK(sched.add_task(
        "prep",
        [&trace_mtx, &trace]() {
          std::lock_guard lock(trace_mtx);
          trace.push_back("prep");
        },
        {}, 200));
    CHECK(sched.add_co_task(
        "async_infer",
        [&sched, &trace_mtx, &trace]() -> Co::Task<void> {
          co_await sched.delay_ms(10);
          co_await sched.yield();
          std::vector<Co::Task<int>> sub_tasks;
          sub_tasks.push_back([]() -> Co::Task<int> { co_return 10; }());
          sub_tasks.push_back([]() -> Co::Task<int> { co_return 32; }());
          const auto vals = co_await sched.co_when_all(std::move(sub_tasks));
          std::lock_guard lock(trace_mtx);
          trace.push_back("infer:" + std::to_string(vals[0] + vals[1]));
        },
        {"prep"}, 150));
    CHECK(sched.add_task(
        "publish",
        [&trace_mtx, &trace]() {
          std::lock_guard lock(trace_mtx);
          trace.push_back("publish");
        },
        {"async_infer"}, 100));

    REQUIRE(sched.start());
    CHECK(sched.step());

    {
      std::lock_guard lock(trace_mtx);
      REQUIRE(trace.size() == 3U);
      CHECK(trace[0] == "prep");
      CHECK(trace[1] == "infer:42");
      CHECK(trace[2] == "publish");
      trace.clear();
    }

    std::atomic<bool> co_step_ok{false};
    std::atomic<bool> on_done_called{false};
    auto driver = [&sched, &co_step_ok]() -> Co::Task<void> {
      const bool ok = co_await sched.co_step();
      co_step_ok.store(ok, std::memory_order_release);
    };
    CHECK(sched.co_spawn(
        driver(),
        [&on_done_called](std::exception_ptr ex) {
          if (ex == nullptr) {
            on_done_called.store(true, std::memory_order_release);
          }
        },
        200));

    CHECK(wait_for_condition([&on_done_called]() { return on_done_called.load(std::memory_order_acquire); }));
    CHECK(co_step_ok.load(std::memory_order_acquire));
    CHECK(wait_for_condition([&sched]() { return sched.active_coroutines() == 0U; }));

    {
      std::lock_guard lock(trace_mtx);
      REQUIRE(trace.size() == 3U);
      CHECK(trace[0] == "prep");
      CHECK(trace[1] == "infer:42");
      CHECK(trace[2] == "publish");
    }

    sched.stop();
  }
#endif

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "functional_groups_limits_unit_mode_override_restart_and_stop_group") {
    const std::string trace_path = make_temp_path("groups_full", ".log");
    ScopedRemoveFile cleanup(trace_path);

    const std::string toml =
        "[launcher]\nname = \"group-full\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
        "\"]\nstop_timeout_ms = 1000\n"
        "[scheduler]\nmode = \"single\"\nqueue = \"normal\"\n"
        "[[group]]\nname = \"perception\"\nrequired = false\nrestart = \"on_failure\"\nmax_restarts = 2\n"
        "[group.scheduler]\nmode = \"single\"\nqueue = \"priority\"\n"
        "[group.limits]\ncpu_quota_pct = 100\nmemory_mb = 512\nmax_pids = 64\ncpu_mask = 1\n"
        "[[module]]\nname = \"cam\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
        "mode = \"process\"\ngroup = \"perception\"\nperiod_ms = 25\n"
        "params = { trace_file = \"" +
        escape_toml_str(trace_path) +
        "\" }\n"
        "[[module]]\nname = \"det\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
        "mode = \"process\"\ngroup = \"perception\"\ndepends_on = [\"cam\"]\nperiod_ms = 25\n"
        "params = { trace_file = \"" +
        escape_toml_str(trace_path) +
        "\" }\n"
        "[[module]]\nname = \"aux\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
        "mode = \"plugin\"\ngroup = \"utils\"\nperiod_ms = 25\n"
        "params = { trace_file = \"" +
        escape_toml_str(trace_path) + "\" }\n";

    Launcher launcher;
    std::string err;
    REQUIRE(launcher.load_toml(toml, "", &err));

    const std::string dot = launcher.export_dot();
    CHECK(dot.find("subgraph \"cluster_perception\"") != std::string::npos);

    Launcher::Filter grp_filter;
    grp_filter.groups = {"perception"};
    const auto grp_order = launcher.startup_order(grp_filter);
    REQUIRE(grp_order.size() == 2U);
    CHECK(grp_order[0] == "cam");
    CHECK(grp_order[1] == "det");

    Launcher::Filter mode_override_filter;
    mode_override_filter.mode = Launcher::UnitMode::kPlugin;
    REQUIRE(launcher.validate(mode_override_filter, &err));
    REQUIRE(launcher.start(mode_override_filter, &err));

    const auto plugin_st = launcher.status();
    REQUIRE(plugin_st.size() == 3U);
    CHECK(plugin_st[0].mode == Launcher::UnitMode::kPlugin);
    CHECK(plugin_st[0].pid == -1);
    CHECK(plugin_st[1].mode == Launcher::UnitMode::kPlugin);

    CHECK(launcher.restart_unit("cam", &err));
    CHECK(launcher.stop_group("perception", &err));
    CHECK_FALSE(launcher.stop_group("no_such_group", &err));

    const auto after_stop = launcher.status();
    CHECK(after_stop[0].state == Launcher::UnitState::kStopped);
    CHECK(after_stop[1].state == Launcher::UnitState::kStopped);
    CHECK(after_stop[2].state == Launcher::UnitState::kRunning);

    launcher.stop();
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "cli_inspect_ps_status_stop_unit_mode_and_env_mock") {
    const std::string manifest_path = make_temp_path("cli_v2", ".toml");
    const std::string trace_path = make_temp_path("cli_v2_trace", ".log");
    const std::string state_dir = make_temp_path("cli_state_dir", "");
    ScopedRemoveFile cleanup_manifest(manifest_path);
    ScopedRemoveFile cleanup_trace(trace_path);

    {
      std::ofstream ofs(manifest_path);
      ofs << "[launcher]\nname = \"cli-v2-inst\"\nplugin_dirs = [\"" << escape_toml_str(plugin_dir_path()) << "\"]\n"
          << "[[group]]\nname = \"core\"\n"
          << "[group.limits]\ncpu_quota_pct = 50\nmemory_mb = 256\n"
          << "[[module]]\nname = \"svc1\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          << "mode = \"process\"\ngroup = \"core\"\nperiod_ms = 30\n"
          << "params = { trace_file = \"" << escape_toml_str(trace_path) << "\", status_text = \"live-ok\" }\n";
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_cli_bin(), {"inspect", manifest_path, "--unit-mode", "plugin", "--json"});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() == 0);
      std::string out;
      (void)proc.read_all_output(out);
      CHECK(out.find("\"mode\": \"plugin\"") != std::string::npos);
      CHECK(out.find("\"group\": \"core\"") != std::string::npos);
      CHECK(out.find("cpu=50%,mem=256M") != std::string::npos);
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_server_bin(), {"run", "--dry-run", "--json", "--group", "core", manifest_path});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() == 0);
      std::string out;
      (void)proc.read_all_output(out);
      CHECK(out.find("\"svc1\"") != std::string::npos);
    }

    {
      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_server_bin(), {"run", "--json", manifest_path});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() != 0);
    }

    {
      Process bg;
      bg.set_inherit_environment(true);
      bg.set_environment({{"VLINK_LAUNCHER_DOMAIN", "192"}, {"VLINK_LAUNCHER_PROXY", "0"}});
      bg.set_process_mode(Process::kForwardedMode);
      bg.start(launcher_server_bin(), {"run", "--unit-mode", "plugin", "--env", "VLINK_TEST_CLI_ENV=1", manifest_path});
      REQUIRE(bg.wait_for_started(3000));

      CHECK(wait_for_condition([&trace_path]() { return has_line_prefix(read_lines(trace_path), "tick:svc1:1"); }));

      std::string ps_out;
      CHECK(wait_for_condition(
          [&ps_out]() {
            Process ps;
            ps.set_inherit_environment(true);
            ps.set_environment({{"VLINK_LAUNCHER_DOMAIN", "192"}});
            ps.start(launcher_cli_bin(), {"ps", "--json"});

            if (!ps.wait_for_finished(4000) || ps.get_exit_code() != 0) {
              return false;
            }

            ps_out.clear();
            (void)ps.read_all_output(ps_out);
            return ps_out.find("cli-v2-inst") != std::string::npos;
          },
          5000, 50));

      {
        Process st_proc;
        st_proc.set_inherit_environment(true);
        st_proc.set_environment({{"VLINK_LAUNCHER_DOMAIN", "192"}});
        st_proc.start(launcher_cli_bin(), {"status", "cli-v2-inst", "--json"});
        CHECK(st_proc.wait_for_finished(5000));
        CHECK(st_proc.get_exit_code() == 0);
        std::string st_out;
        (void)st_proc.read_all_output(st_out);
        CHECK(st_out.find("\"svc1\"") != std::string::npos);
        CHECK(st_out.find("live-ok") != std::string::npos);
      }

      {
        Process stop_proc;
        stop_proc.set_inherit_environment(true);
        stop_proc.set_environment({{"VLINK_LAUNCHER_DOMAIN", "192"}});
        stop_proc.start(launcher_cli_bin(), {"stop", "cli-v2-inst", "--timeout-ms", "5000"});
        CHECK(stop_proc.wait_for_finished(6000));
        CHECK(stop_proc.get_exit_code() == 0);
      }

      CHECK(bg.wait_for_finished(5000));
      CHECK(bg.get_exit_code() == 0);
    }

    std::error_code ec;
    std::filesystem::remove_all(state_dir, ec);
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "cyberrt_component_single_and_multi_channel_fusion_dispatch") {
    const std::string trace_path = make_temp_path("fusion_comp", ".log");
    ScopedRemoveFile cleanup(trace_path);

    const std::string p_topic = "intra://launcher/ut_fusion_p_" + Uuid::random_hex(4);
    const std::string a_topic = "intra://launcher/ut_fusion_a_" + Uuid::random_hex(4);

    const std::string toml =
        "[launcher]\nname = \"fusion-ut\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
        "\"]\nstop_timeout_ms = 2000\n"
        "[scheduler]\nmode = \"single\"\nqueue = \"priority\"\n"
        "[[module]]\nname = \"fusion\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"FusionComponent\"\n"
        "mode = \"plugin\"\npriority = 220\n"
        "params = { trace_file = \"" +
        escape_toml_str(trace_path) +
        "\", throw_first = true, channels = [\"shm://primary\", \"shm://aux\"] }\n"
        "remaps = { \"shm://primary\" = \"" +
        p_topic + "\", \"shm://aux\" = \"" + a_topic + "\" }\n";

    Launcher launcher;
    std::string err;
    REQUIRE(launcher.load_toml(toml, "", &err));
    REQUIRE(launcher.start({}, &err));

    Publisher<std::string> primary_pub(p_topic);
    Publisher<int32_t> aux_pub(a_topic);
    REQUIRE(primary_pub.has_inited());
    REQUIRE(aux_pub.has_inited());

    REQUIRE(
        wait_for_condition([&trace_path]() { return has_line_prefix(read_lines(trace_path), "fusion_init:fusion:"); }));

    // Primary before aux must NOT trigger fusion on_proc
    (void)primary_pub.publish("before-aux");
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    CHECK_FALSE(has_line_prefix(read_lines(trace_path), "fusion_proc:fusion:before-aux"));

    // Publish aux then two primary samples (first throws, second must still execute cleanly)
    (void)aux_pub.publish(42);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    (void)primary_pub.publish("frame-1");
    (void)primary_pub.publish("frame-2");

    CHECK(wait_for_condition([&trace_path]() {
      return has_line_prefix(read_lines(trace_path), "fusion_proc:fusion:frame-2:42:same_loop=1");
    }));
    CHECK(has_line_prefix(read_lines(trace_path), "fusion_proc:fusion:frame-1:42:same_loop=1"));

    launcher.stop();
    const auto lines = read_lines(trace_path);
    CHECK(has_line_prefix(lines, "fusion_stop:fusion:1"));
    CHECK_FALSE(has_line_prefix(lines, "fusion_stop:fusion:2"));
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "scheduler_event_and_wheel_timers_self_cancel_and_module_cleanup") {
    {
      LauncherScheduler::Config cfg;
      cfg.name = "timer-ut";
      cfg.mode = LauncherScheduler::Mode::kSingle;
      cfg.queue = MessageLoop::kPriorityType;
      cfg.wheel_slots = 32;
      cfg.wheel_tick_ms = 5;

      LauncherScheduler sched(cfg);
      REQUIRE(sched.start());

      std::atomic<int> event_count{0};
      std::atomic<int> wheel_count{0};
      std::atomic<int> delayed_count{0};
      std::atomic<bool> wheel_on_loop{false};
      std::atomic<LauncherScheduler::TimerId> self_id{0};

      const auto tid = sched.add_timer(
          10U,
          [&sched, &event_count, &self_id]() {
            const int n = event_count.fetch_add(1, std::memory_order_relaxed) + 1;

            if (n >= 2) {
              (void)sched.cancel_timer(self_id.load(std::memory_order_acquire));
            }
          },
          true, 200, LauncherScheduler::TimerBackend::kEvent);
      self_id.store(tid, std::memory_order_release);
      REQUIRE(tid > 0);

      const auto wid = sched.add_timer(
          15U,
          [&sched, &wheel_count, &wheel_on_loop]() {
            if (sched.loop().is_in_same_thread()) {
              wheel_on_loop.store(true, std::memory_order_release);
            }

            wheel_count.fetch_add(1, std::memory_order_relaxed);
          },
          true, 180, LauncherScheduler::TimerBackend::kWheel);
      REQUIRE(wid > 0);

      const auto did = sched.post_delayed(
          15U, [&delayed_count]() { delayed_count.fetch_add(1, std::memory_order_relaxed); }, 150,
          LauncherScheduler::TimerBackend::kWheel);
      REQUIRE(did > 0);

      CHECK(wait_for_condition([&event_count, &wheel_count, &delayed_count]() {
        return event_count.load() >= 2 && wheel_count.load() >= 2 && delayed_count.load() == 1;
      }));
      CHECK(wheel_on_loop.load());

      CHECK(sched.cancel_timer(wid));
      const int snap = wheel_count.load();
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      CHECK(wheel_count.load() == snap);
      CHECK(event_count.load() == 2);

      sched.stop();
    }

    {
      const std::string trace_path = make_temp_path("mod_timers", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml =
          "[launcher]\nname = \"mod-timer-ut\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[scheduler]\nmode = \"single\"\nqueue = \"priority\"\nwheel_slots = 32\nwheel_tick_ms = 5\n"
          "[[module]]\nname = \"tmod\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"TimerProbeModule\"\n"
          "mode = \"plugin\"\npriority = 180\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      CHECK(wait_for_condition([&trace_path]() {
        const auto lines = read_lines(trace_path);
        return has_line_prefix(lines, "timer_event:tmod:2") &&
               has_line_prefix(lines, "timer_wheel:tmod:1:same_loop=1") && has_line_prefix(lines, "timer_delayed:tmod");
      }));

      launcher.stop();
      const auto lines = read_lines(trace_path);
      CHECK(has_line_prefix(lines, "timer_stop:tmod"));
      CHECK_FALSE(has_line_prefix(lines, "timer_event:tmod:3"));
    }
  }

#ifdef VLINK_ENABLE_COROUTINE
  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "declarative_coroutine_module_and_auto_tick_mixed_coro_dag") {
    {
      const std::string trace_path = make_temp_path("dcoro", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml =
          "[launcher]\nname = \"dcoro-ut\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[[module]]\nname = \"dc\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"DeclarativeCoroModule\"\n"
          "mode = \"plugin\"\npriority = 210\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      CHECK(wait_for_condition([&trace_path]() { return has_line_prefix(read_lines(trace_path), "dcoro_run:dc"); }));
      launcher.stop();

      const auto lines = read_lines(trace_path);
      CHECK(has_line_prefix(lines, "dcoro_exit:dc"));
      CHECK(has_line_prefix(lines, "dcoro_stop:dc:1"));
      CHECK_FALSE(has_line_prefix(lines, "dcoro_stop:dc:2"));
    }

    {
      LauncherScheduler::Config cfg;
      cfg.name = "autotick-coro-dag";
      cfg.mode = LauncherScheduler::Mode::kDeterministic;
      cfg.queue = MessageLoop::kPriorityType;
      cfg.tick_ms = 25;

      LauncherScheduler sched(cfg);
      std::atomic<int> coro_runs{0};
      REQUIRE(sched.add_co_task("c1", [&sched, &coro_runs]() -> Co::Task<void> {
        co_await sched.yield();
        coro_runs.fetch_add(1, std::memory_order_relaxed);
      }));
      REQUIRE(sched.start());
      CHECK(wait_for_condition([&coro_runs]() { return coro_runs.load() >= 2; }));
      sched.stop();
      CHECK(sched.step_count() >= 2U);
    }
  }
#endif

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "launcher_server_api_serve_instance_registry_and_role_flags") {
    const std::string manifest_path = make_temp_path("srv_api", ".toml");
    const std::string trace_path = make_temp_path("srv_api_trace", ".log");
    const std::string state_dir = make_temp_path("srv_api_state", "");
    ScopedRemoveFile cleanup_m(manifest_path);
    ScopedRemoveFile cleanup_t(trace_path);

    {
      std::ofstream ofs(manifest_path);
      ofs << "[launcher]\nname = \"srv-api-inst\"\nplugin_dirs = [\"" << escape_toml_str(plugin_dir_path()) << "\"]\n"
          << "stop_timeout_ms = 2000\n"
          << "[[module]]\nname = \"worker\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          << "mode = \"plugin\"\nperiod_ms = 25\n"
          << "params = { trace_file = \"" << escape_toml_str(trace_path) << "\", status_text = \"srv-ok\" }\n";
    }

    {
      Process p_ok;
      p_ok.set_inherit_environment(true);
      p_ok.start(launcher_server_bin(), {"--server", "--dry-run", manifest_path});
      CHECK(p_ok.wait_for_finished(5000));
      CHECK(p_ok.get_exit_code() != 0);
    }

    {
      Process p_ok;
      p_ok.set_inherit_environment(true);
      p_ok.start(launcher_server_bin(), {"--server", manifest_path, "--dry-run"});
      CHECK(p_ok.wait_for_finished(5000));
      CHECK(p_ok.get_exit_code() == 0);
    }

    {
      Process p_cli_ok;
      p_cli_ok.set_inherit_environment(true);
      p_cli_ok.start(launcher_cli_bin(), {"--cli", "validate", manifest_path});
      CHECK(p_cli_ok.wait_for_finished(5000));
      CHECK(p_cli_ok.get_exit_code() == 0);
    }

    {
      Process p_mismatch1;
      p_mismatch1.set_inherit_environment(true);
      p_mismatch1.start(launcher_server_bin(), {"--server", "ps"});
      CHECK(p_mismatch1.wait_for_finished(5000));
      CHECK(p_mismatch1.get_exit_code() != 0);

      Process p_mismatch2;
      p_mismatch2.set_inherit_environment(true);
      p_mismatch2.start(launcher_cli_bin(), {"--cli", "run", manifest_path});
      CHECK(p_mismatch2.wait_for_finished(5000));
      CHECK(p_mismatch2.get_exit_code() != 0);
    }

    {
      Process bg;
      bg.set_inherit_environment(true);
      bg.set_environment({{"VLINK_LAUNCHER_DOMAIN", "192"}, {"VLINK_LAUNCHER_PROXY", "0"}});
      bg.set_process_mode(Process::kForwardedMode);
      bg.start(launcher_server_bin(), {"--server", "run", manifest_path});
      REQUIRE(bg.wait_for_started(3000));

      CHECK(wait_for_condition([&trace_path]() { return has_line_prefix(read_lines(trace_path), "tick:worker:1"); }));

      Launcher::TransportConfig tcfg;
      tcfg.domain_id = 192;

      Launcher::InstanceInfo info;
      std::string err;
      CHECK(wait_for_condition(
          [&info, &tcfg]() {
            return Launcher::query_instance("srv-api-inst", info, nullptr, tcfg) && info.running &&
                   !info.units.empty() && !info.units[0].status_text.empty();
          },
          5000, 40));
      CHECK(info.name == "srv-api-inst");
      CHECK(info.pid > 0);
      CHECK(info.config_path == manifest_path);
      REQUIRE(info.units.size() == 1U);
      CHECK(info.units[0].name == "worker");
      CHECK(info.units[0].status_text == "srv-ok");

      const auto all = Launcher::list_instances(tcfg, 800U);
      CHECK_FALSE(all.empty());

      CHECK(Launcher::stop_instance("srv-api-inst", 5000, &err, tcfg));
      CHECK(bg.wait_for_finished(5000));
      CHECK(bg.get_exit_code() == 0);
      CHECK_FALSE(Launcher::query_instance("srv-api-inst", info, &err, tcfg));
    }

    std::error_code ec;
    std::filesystem::remove_all(state_dir, ec);
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "algorithm_e2e_bytes_fusion_pipeline_plugin_and_process_shm_switch") {
    {
      const std::string trace_path = make_temp_path("algo_bytes_plugin", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string tag = Uuid::random_hex(4);
      const std::string lidar_url = "intra://algo/lidar_" + tag;
      const std::string imu_url = "intra://algo/imu_" + tag;
      const std::string fused_url = "intra://algo/fused_" + tag;

      const std::string toml =
          "[launcher]\nname = \"algo-e2e-plugin\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[[module]]\nname = \"planner\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"PlannerSinkNode\"\n"
          "mode = \"plugin\"\nremaps = { \"shm://\" = \"intra://\" }\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\", channel = \"shm://algo/fused_" + tag +
          "\" }\n"
          "[[module]]\nname = \"perception\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"BytesPerceptionNode\"\n"
          "mode = \"plugin\"\ndepends_on = [\"planner\"]\nremaps = { \"shm://\" = \"intra://\" }\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\", channels = [\"shm://algo/lidar_" + tag + "\", \"shm://algo/imu_" + tag +
          "\"], out_topic = \"shm://algo/fused_" + tag + "\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      Publisher<Bytes> pub_lidar(lidar_url);
      Publisher<std::string> pub_imu(imu_url);
      REQUIRE(pub_lidar.has_inited());
      REQUIRE(pub_imu.has_inited());

      const std::string early_str = "lidar-early";
      (void)pub_lidar.publish(Bytes::deep_copy(reinterpret_cast<const uint8_t*>(early_str.data()), early_str.size()));
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
      CHECK_FALSE(has_line_prefix(read_lines(trace_path), "bperc_proc:"));

      (void)pub_imu.publish("imu-pose-42");
      std::this_thread::sleep_for(std::chrono::milliseconds(30));

      const std::string frame1 = "lidar-frame-001";
      (void)pub_lidar.publish(Bytes::deep_copy(reinterpret_cast<const uint8_t*>(frame1.data()), frame1.size()));
      const std::string frame2 = "lidar-frame-002";
      (void)pub_lidar.publish(Bytes::deep_copy(reinterpret_cast<const uint8_t*>(frame2.data()), frame2.size()));

      CHECK(wait_for_condition([&trace_path]() {
        const auto lines = read_lines(trace_path);
        return has_line_prefix(lines, "plan_proc:planner:lidar-frame-001+imu-pose-42") &&
               has_line_prefix(lines, "plan_proc:planner:lidar-frame-002+imu-pose-42");
      }));

      launcher.stop();
      const auto lines = read_lines(trace_path);
      CHECK(has_line_prefix(lines, "bperc_stop:perception:overlap=0:proc=2:drop=0:active=0"));
      CHECK(has_line_prefix(lines, "plan_stop:planner:proc=2"));
    }

    {
      const std::string trace_path = make_temp_path("algo_bytes_proc", ".log");
      ScopedRemoveFile cleanup(trace_path);
      const std::string tag = Uuid::random_hex(4);
      const std::string toml =
          "[launcher]\nname = \"algo-e2e-proc\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[[group]]\nname = \"ad_stack\"\n"
          "[[module]]\nname = \"planner\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"PlannerSinkNode\"\n"
          "mode = \"process\"\ngroup = \"ad_stack\"\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\", channel = \"intra://algo/p_fused_" + tag +
          "\" }\n"
          "[[module]]\nname = \"pub_sensor\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"IntraPubModule\"\n"
          "mode = \"process\"\ngroup = \"ad_stack\"\ndepends_on = [\"planner\"]\nperiod_ms = 20\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\", topic = \"intra://algo/p_fused_" + tag +
          "\", prefix = \"proc-fused-\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      Launcher::Config cfg = launcher.config();
      cfg.host_bin = launcher_server_bin();
      REQUIRE(launcher.set_config(cfg, &err));
      REQUIRE(launcher.start({}, &err));

      CHECK(wait_for_condition(
          [&trace_path]() { return has_line_prefix(read_lines(trace_path), "plan_proc:planner:msg-1"); }));

      const auto st = launcher.status();
      REQUIRE(st.size() == 2U);
      CHECK(st[0].pid > 0);
      CHECK(st[0].pid == st[1].pid);
      CHECK(st[0].pid != Utils::get_pid());
      launcher.stop();
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture,
                    "algorithm_multithread_component_serialization_latest_only_and_teardown_drain") {
    {
      const std::string trace_path = make_temp_path("algo_mt_latest", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string tag = Uuid::random_hex(4);
      const std::string lidar_url = "intra://algo/mt_lidar_" + tag;
      const std::string imu_url = "intra://algo/mt_imu_" + tag;

      const std::string toml =
          "[launcher]\nname = \"algo-mt-latest\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[scheduler]\nmode = \"multi\"\nthreads = 4\nqueue = \"priority\"\n"
          "[[module]]\nname = \"perception\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"BytesPerceptionNode\"\n"
          "mode = \"plugin\"\npriority = 220\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\", channels = [\"" + lidar_url + "\", \"" + imu_url +
          "\"], latest_only = true, proc_delay_ms = 25 }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      Publisher<Bytes> pub_lidar(lidar_url);
      Publisher<std::string> pub_imu(imu_url);
      REQUIRE(pub_lidar.has_inited());
      REQUIRE(pub_imu.has_inited());

      (void)pub_imu.publish("imu-ok");
      std::this_thread::sleep_for(std::chrono::milliseconds(20));

      for (int i = 1; i <= 15; ++i) {
        const std::string frame = "f" + std::to_string(i);
        (void)pub_lidar.publish(Bytes::deep_copy(reinterpret_cast<const uint8_t*>(frame.data()), frame.size()));
      }

      CHECK(wait_for_condition(
          [&trace_path]() { return has_line_prefix(read_lines(trace_path), "bperc_proc:perception:f15+imu-ok"); }));

      const std::string final_frame = "f-slow-drain";
      (void)pub_lidar.publish(
          Bytes::deep_copy(reinterpret_cast<const uint8_t*>(final_frame.data()), final_frame.size()));
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      launcher.stop();

      const auto lines = read_lines(trace_path);
      const int stop_idx = find_line_index_prefix(lines, "bperc_stop:perception:");
      REQUIRE(stop_idx >= 0);
      const std::string& stop_line = lines[static_cast<size_t>(stop_idx)];
      CHECK(stop_line.find("overlap=0") != std::string::npos);
      CHECK(stop_line.find("active=0") != std::string::npos);
      CHECK(stop_line.find("drop=0") == std::string::npos);
    }

    {
      const std::string trace_path = make_temp_path("algo_comp_bad", ".log");
      ScopedRemoveFile cleanup(trace_path);
      const std::string toml =
          "[launcher]\nname = \"comp-missing-url\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\n"
          "[[module]]\nname = \"bad_plan\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"PlannerSinkNode\"\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      CHECK_FALSE(launcher.start({}, &err));
      CHECK_FALSE(launcher.is_running());
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "algorithm_sil_deterministic_replay_ablation_and_concurrent_step_stop") {
    {
      LauncherScheduler::Config cfg;
      cfg.name = "sil-replay";
      cfg.mode = LauncherScheduler::Mode::kDeterministic;
      cfg.queue = MessageLoop::kPriorityType;

      LauncherScheduler sched(cfg);
      std::mutex log_mtx;
      std::vector<std::string> frame_log;

      auto rec = [&log_mtx, &frame_log](std::string s) {
        std::lock_guard lock(log_mtx);
        frame_log.push_back(std::move(s));
      };

      REQUIRE(sched.add_task("sensor", [rec]() { rec("sensor"); }, {}, 300));
      REQUIRE(sched.add_task("perception", [rec]() { rec("perception"); }, {"sensor"}, 250));
      REQUIRE(sched.add_task("localization", [rec]() { rec("localization"); }, {"sensor"}, 150));
      REQUIRE(sched.add_task("planner", [rec]() { rec("planner"); }, {"perception", "localization"}, 100));
      REQUIRE(sched.start());

      REQUIRE(sched.step());
      REQUIRE(sched.set_task_enabled("localization", false));
      REQUIRE(sched.step());
      sched.stop();

      REQUIRE(frame_log.size() == 7U);
      CHECK(frame_log[0] == "sensor");
      CHECK(frame_log[1] == "perception");
      CHECK(frame_log[2] == "localization");
      CHECK(frame_log[3] == "planner");
      CHECK(frame_log[4] == "sensor");
      CHECK(frame_log[5] == "perception");
      CHECK(frame_log[6] == "planner");

      const auto stats = sched.task_stats();
      REQUIRE(stats.size() == 4U);
      CHECK(stats[0].runs == 2U);
      CHECK(stats[2].runs == 1U);
      CHECK_FALSE(stats[2].enabled);
    }

    {
      const std::string trace_path = make_temp_path("step_stop_race", ".log");
      ScopedRemoveFile cleanup(trace_path);
      const std::string toml =
          "[launcher]\nname = \"step-stop-race\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[scheduler]\nmode = \"deterministic\"\nqueue = \"priority\"\ntick_ms = 0\n"
          "[[module]]\nname = \"n1\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      std::atomic<bool> stop_driver{false};
      std::thread stepper([&launcher, &stop_driver]() {
        while (!stop_driver.load(std::memory_order_acquire)) {
          (void)launcher.step();
        }
      });

      std::this_thread::sleep_for(std::chrono::milliseconds(25));
      launcher.stop();
      stop_driver.store(true, std::memory_order_release);
      stepper.join();
      CHECK_FALSE(launcher.is_running());
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "scheduler_timer_stop_concurrency_and_multiloop_coro_dag_no_deadlock") {
    {
      LauncherScheduler::Config cfg;
      cfg.name = "timer-race";
      cfg.mode = LauncherScheduler::Mode::kSingle;
      cfg.wheel_slots = 16;
      cfg.wheel_tick_ms = 5;

      LauncherScheduler sched(cfg);
      CHECK(sched.add_timer(10U, []() {}) == 0);
      REQUIRE(sched.start());
      CHECK(sched.add_timer(10U, {}) == 0);

      std::atomic<int> cancelled_hit{0};
      const auto delayed_id = sched.post_delayed(
          80U, [&cancelled_hit]() { cancelled_hit.fetch_add(1, std::memory_order_relaxed); }, 100,
          LauncherScheduler::TimerBackend::kWheel);
      REQUIRE(delayed_id > 0);
      CHECK(sched.cancel_timer(delayed_id));

      std::atomic<bool> hammer_done{false};
      std::thread hammer([&sched, &hammer_done]() {
        for (int i = 0; i < 40 && !hammer_done.load(std::memory_order_acquire); ++i) {
          const auto t1 = sched.add_timer(5U, []() {}, true, 100, LauncherScheduler::TimerBackend::kEvent);
          const auto t2 = sched.add_timer(5U, []() {}, false, 100, LauncherScheduler::TimerBackend::kWheel);

          if (t1 > 0 && (i % 2 == 0)) {
            (void)sched.cancel_timer(t1);
          }

          (void)t2;
        }
      });

      std::this_thread::sleep_for(std::chrono::milliseconds(15));
      std::thread stopper([&sched]() { sched.stop(); });
      sched.stop();
      stopper.join();
      hammer_done.store(true, std::memory_order_release);
      hammer.join();
      CHECK(cancelled_hit.load() == 0);
    }

#ifdef VLINK_ENABLE_COROUTINE
    for (const uint32_t workers : {1U, 2U}) {
      LauncherScheduler::Config cfg;
      cfg.name = "multi-coro-nodeadlock";
      cfg.mode = LauncherScheduler::Mode::kMulti;
      cfg.threads = workers;
      cfg.queue = MessageLoop::kPriorityType;

      LauncherScheduler sched(cfg);
      std::atomic<int> done_count{0};

      REQUIRE(sched.add_co_task(
          "root",
          [&sched, &done_count]() -> Co::Task<void> {
            co_await sched.yield();
            done_count.fetch_add(1, std::memory_order_relaxed);
          },
          {}, 300));
      REQUIRE(sched.add_co_task(
          "b1",
          [&sched, &done_count]() -> Co::Task<void> {
            co_await sched.delay_ms(5);
            done_count.fetch_add(1, std::memory_order_relaxed);
          },
          {"root"}, 200));
      REQUIRE(sched.add_co_task(
          "b2",
          [&sched, &done_count]() -> Co::Task<void> {
            co_await sched.delay_ms(5);
            done_count.fetch_add(1, std::memory_order_relaxed);
          },
          {"root"}, 180));
      REQUIRE(sched.add_co_task(
          "join",
          [&sched, &done_count]() -> Co::Task<void> {
            std::vector<Co::Task<void>> seq;
            seq.push_back([](std::atomic<int>* cnt) -> Co::Task<void> {
              cnt->fetch_add(1, std::memory_order_relaxed);
              co_return;
            }(&done_count));
            co_await sched.co_sequence(std::move(seq));
          },
          {"b1", "b2"}, 100));

      REQUIRE(sched.start());
      REQUIRE(sched.step());
      CHECK(done_count.load() == 4);
      CHECK(sched.step_count() == 1U);
      sched.stop();
    }

    {
      const std::string trace_path = make_temp_path("dcoro_proc", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml =
          "[launcher]\nname = \"dcoro-proc-ut\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[[module]]\nname = \"dcp\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"DeclarativeCoroModule\"\n"
          "mode = \"process\"\nparams = { trace_file = \"" +
          escape_toml_str(trace_path) + "\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      Launcher::Config cfg = launcher.config();
      cfg.host_bin = launcher_server_bin();
      REQUIRE(launcher.set_config(cfg, &err));
      REQUIRE(launcher.start({}, &err));

      CHECK(wait_for_condition([&trace_path]() { return has_line_prefix(read_lines(trace_path), "dcoro_run:dcp"); }));
      launcher.stop();
      CHECK(has_line_prefix(read_lines(trace_path), "dcoro_stop:dcp:1"));
    }
#endif
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture,
                    "group_colocated_single_member_watchdog_reverse_stop_group_and_utf8_status") {
    {
      const std::string trace_path = make_temp_path("grp_masked_wd", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml =
          "[launcher]\nname = \"grp-wd-mask\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 1500\n"
          "[[group]]\nname = \"fusion_grp\"\nrequired = true\nrestart = \"on_failure\"\n"
          "restart_delay_ms = 50\nmax_restarts = 1\nwatchdog_ms = 200\n"
          "[[module]]\nname = \"g_alive\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"process\"\ngroup = \"fusion_grp\"\nperiod_ms = 20\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) +
          "\", heartbeat = true }\n"
          "[[module]]\nname = \"g_hung\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"process\"\ngroup = \"fusion_grp\"\nperiod_ms = 20\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\", heartbeat = true, heartbeat_limit = 1 }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      Launcher::Config cfg = launcher.config();
      cfg.host_bin = launcher_server_bin();
      REQUIRE(launcher.set_config(cfg, &err));
      REQUIRE(launcher.start({}, &err));

      CHECK(launcher.wait() == 1);
      const auto st = launcher.status();
      REQUIRE(st.size() == 2U);
      CHECK(st[0].restart_count == 1U);
      CHECK(st[1].restart_count == 1U);
    }

    {
      const std::string trace_path = make_temp_path("rev_stop_grp", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml =
          "[launcher]\nname = \"rev-stop-grp\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 1500\n"
          "[[group]]\nname = \"g1\"\n"
          "[[module]]\nname = \"downstream\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"plugin\"\ngroup = \"g1\"\ndepends_on = [\"upstream\"]\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) +
          "\" }\n"
          "[[module]]\nname = \"upstream\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"plugin\"\ngroup = \"g1\"\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));
      REQUIRE(launcher.stop_group("g1", &err));
      launcher.stop();

      const auto lines = read_lines(trace_path);
      const int stop_down = find_line_index_prefix(lines, "stop:downstream");
      const int stop_up = find_line_index_prefix(lines, "stop:upstream");
      REQUIRE(stop_down >= 0);
      REQUIRE(stop_up >= 0);
      CHECK(stop_down < stop_up);
    }

    {
      const std::string trace_path = make_temp_path("utf8_status", ".log");
      const std::string state_dir = make_temp_path("utf8_state", "");
      ScopedRemoveFile cleanup(trace_path);

      std::string long_zh;

      for (int i = 0; i < 80; ++i) {
        long_zh += "感知融合正常";
      }

      const std::string toml =
          "[launcher]\nname = \"utf8-inst\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 1500\n"
          "[[module]]\nname = \"zh_mod\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"plugin\"\nperiod_ms = 25\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\", status_text = \"" + long_zh + "\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));

      std::atomic<int> serve_rc{-1};
      std::thread srv([&launcher, &serve_rc]() {
        std::string srv_err;
        serve_rc.store(launcher.serve({}, true, &srv_err), std::memory_order_release);
      });
      struct ServeGuard final {
        Launcher& l;
        std::thread& th;
        ~ServeGuard() {
          l.request_stop();
          if (th.joinable()) {
            th.join();
          }
        }
      } srv_guard{launcher, srv};

      Launcher::InstanceInfo info;
      CHECK(wait_for_condition(
          [&info]() {
            return Launcher::query_instance("utf8-inst", info) && info.running && !info.units.empty() &&
                   !info.units[0].status_text.empty();
          },
          5000, 40));
      REQUIRE(info.units.size() == 1U);
      CHECK_FALSE(info.units[0].status_text.empty());
      CHECK(info.units[0].status_text.size() <= 191U);

      Launcher second;
      std::string re_err;
      REQUIRE(second.load_toml(toml, "", &re_err));
      CHECK(second.serve({}, false, &re_err) == 1);
      CHECK_FALSE(re_err.empty());

      launcher.request_stop();
      srv.join();
      CHECK(serve_rc.load() == 0);
      CHECK_FALSE(Launcher::query_instance("utf8-inst", info));

      std::error_code ec;
      std::filesystem::remove_all(state_dir, ec);
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "unified_launcher_cli_server_full_mock_matrix_and_api_edges") {
    const std::string manifest_path = make_temp_path("mock_full", ".toml");
    const std::string trace_path = make_temp_path("mock_full_trace", ".log");
    const std::string state_dir = make_temp_path("mock_full_state", "");
    ScopedRemoveFile cleanup_m(manifest_path);
    ScopedRemoveFile cleanup_t(trace_path);

    {
      std::ofstream ofs(manifest_path);
      ofs << "[launcher]\nname = \"mock-full-inst\"\nplugin_dirs = [\"" << escape_toml_str(plugin_dir_path()) << "\"]\n"
          << "stop_timeout_ms = 2000\n"
          << "[[module]]\nname = \"m1\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          << "mode = \"plugin\"\nperiod_ms = 20\n"
          << "params = { trace_file = \"" << escape_toml_str(trace_path) << "\", auto_stop_after = 2 }\n";
    }

    for (const std::vector<std::string>& help_args :
         std::vector<std::vector<std::string>>{{"-h"}, {"-v"}, {"--server", "-h"}, {"--cli", "-h"}}) {
      Process p;
      p.set_inherit_environment(true);
      p.start(launcher_server_bin(), help_args);
      CHECK(p.wait_for_finished(5000));
      CHECK(p.get_exit_code() == 0);
    }

    {
      Process p;
      p.set_inherit_environment(true);
      p.start(launcher_cli_bin(),
              {"--cli", "list", "vlink_launcher_test_plugin", "--plugin-dir", plugin_dir_path(), "--json"});
      CHECK(p.wait_for_finished(5000));
      CHECK(p.get_exit_code() == 0);
      std::string out;
      (void)p.read_all_output(out);
      CHECK(out.find("BytesPerceptionNode") != std::string::npos);
    }

    {
      Process p;
      p.set_inherit_environment(true);
      p.start(launcher_cli_bin(), {"--cli", "validate", manifest_path, "--json"});
      CHECK(p.wait_for_finished(5000));
      CHECK(p.get_exit_code() == 0);
      std::string out;
      (void)p.read_all_output(out);
      CHECK(out.find("\"valid\": true") != std::string::npos);
    }

    {
      Process p;
      p.set_inherit_environment(true);
      p.start(launcher_cli_bin(), {"--cli", "inspect", manifest_path});
      CHECK(p.wait_for_finished(5000));
      CHECK(p.get_exit_code() == 0);
      std::string out;
      (void)p.read_all_output(out);
      CHECK(out.find("VLink Launcher Inspect") != std::string::npos);
      CHECK(out.find("Host Key:") != std::string::npos);
      CHECK(out.find("m1") != std::string::npos);
    }

    {
      Process p;
      p.set_inherit_environment(true);
      p.set_environment({{"VLINK_LAUNCHER_DOMAIN", "194"}});
      p.start(launcher_cli_bin(), {"--cli", "ps"});
      CHECK(p.wait_for_finished(5000));
      CHECK(p.get_exit_code() == 0);
      std::string out;
      (void)p.read_all_output(out);
      CHECK(out.find("No running vlink-launcher instances") != std::string::npos);
    }

    for (const std::vector<std::string>& bad_args : std::vector<std::vector<std::string>>{
             {"--cli", "status", "nonexistent-inst"},
             {"--cli", "stop", "nonexistent-inst"},
             {"run", "--env", "INVALID_NO_EQUALS", manifest_path},
             {"exec", "vlink_launcher_test_plugin", "--mode", "bad"},
             {"exec", "vlink_launcher_test_plugin", "--queue", "bad"},
             {"exec", "vlink_launcher_test_plugin", "--os-policy", "bad"},
             {"host", "--unknown-flag"},
         }) {
      Process p;
      p.set_inherit_environment(true);
      p.set_environment({{"VLINK_LAUNCHER_DOMAIN", "194"}});
      p.start(launcher_server_bin(), bad_args);
      CHECK(p.wait_for_finished(5000));
      CHECK(p.get_exit_code() != 0);
    }

    {
      Process p;
      p.set_inherit_environment(true);
      p.start(launcher_server_bin(), {manifest_path, "--no-state"});
      CHECK(p.wait_for_finished(5000));
      CHECK(p.get_exit_code() == 0);
      CHECK(has_line_prefix(read_lines(trace_path), "tick:m1:2"));
    }

    {
      Launcher l;
      std::string err;
      CHECK_FALSE(l.start_unit("x", &err));
      CHECK_FALSE(l.stop_unit("x", &err));
      CHECK_FALSE(l.restart_unit("x", &err));
      CHECK_FALSE(l.stop_group("g", &err));
      CHECK_FALSE(l.step());
      REQUIRE(l.load_file(manifest_path, &err));
      REQUIRE(l.start({}, &err));
      Launcher::Config cfg = l.config();
      CHECK_FALSE(l.set_config(cfg, &err));
      CHECK_FALSE(l.set_config(std::move(cfg), &err));
      CHECK_FALSE(l.start_unit("no_such_unit", &err));
      CHECK_FALSE(l.stop_unit("no_such_unit", &err));
      CHECK_FALSE(l.stop_group("no_such_group", &err));
      l.stop();
    }

    std::error_code ec;
    std::filesystem::remove_all(state_dir, ec);
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture,
                    "scheduler_and_context_message_loop_assets_exec_cancel_idle_and_coro_graph") {
    {
      LauncherScheduler::Config cfg;
      cfg.name = "ml-assets";
      cfg.mode = LauncherScheduler::Mode::kSingle;
      cfg.queue = MessageLoop::kPriorityType;

      LauncherScheduler sched(cfg);
      REQUIRE(sched.start());

      auto tok1 = sched.cancellation_token();
      REQUIRE(tok1.valid());
      CHECK_FALSE(tok1.is_cancellation_requested());

      std::atomic<bool> release_gate{false};
      std::atomic<bool> gate_entered{false};
      std::atomic<bool> queued_ran{false};
      std::atomic<bool> sched_timeout_fired{false};

      REQUIRE(sched.post([&release_gate, &gate_entered]() {
        gate_entered.store(true, std::memory_order_release);

        while (!release_gate.load(std::memory_order_acquire)) {
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
      }));

      REQUIRE(wait_for_condition([&gate_entered]() { return gate_entered.load(std::memory_order_acquire); }));
      CHECK(sched.is_busy());

      Schedule::Config stale_cfg(0, MessageLoop::kNormalPriority, 25, 0);
      sched.exec(stale_cfg, []() {}).on_schedule_timeout([&sched_timeout_fired]() {
        sched_timeout_fired.store(true, std::memory_order_release);
      });

      auto handle = sched.post_handle([&queued_ran]() { queued_ran.store(true, std::memory_order_release); });
      CHECK(handle.valid());
      CHECK(sched.pending_tasks() >= 1U);

      std::this_thread::sleep_for(std::chrono::milliseconds(60));
      release_gate.store(true, std::memory_order_release);

      CHECK(sched.wait_for_idle(2000));
      CHECK_FALSE(sched.is_busy());
      CHECK(sched.pending_tasks() == 0U);
      CHECK(queued_ran.load(std::memory_order_acquire));
      CHECK(sched_timeout_fired.load(std::memory_order_acquire));

      std::atomic<bool> then_fired{false};
      std::atomic<bool> else_fired{false};
      std::atomic<bool> exec_timeout_fired{false};

      sched.exec(Schedule::Config{}, []() -> bool { return true; })
          .on_then([&then_fired]() -> bool {
            then_fired.store(true, std::memory_order_release);
            return true;
          })
          .on_else([&else_fired]() { else_fired.store(true, std::memory_order_release); });

      sched.exec(Schedule::Config{}, []() -> bool { return false; }).on_else([&else_fired]() {
        else_fired.store(true, std::memory_order_release);
      });

      Schedule::Config slow_cfg(0, MessageLoop::kNormalPriority, 0, 15);
      sched.exec(slow_cfg, []() { std::this_thread::sleep_for(std::chrono::milliseconds(40)); })
          .on_execution_timeout([&exec_timeout_fired]() { exec_timeout_fired.store(true, std::memory_order_release); });

      CHECK(sched.wait_for_idle(2000));
      CHECK(then_fired.load(std::memory_order_acquire));
      CHECK(else_fired.load(std::memory_order_acquire));
      CHECK(exec_timeout_fired.load(std::memory_order_acquire));

      sched.stop();
      CHECK(tok1.is_cancellation_requested());

      REQUIRE(sched.start());
      auto tok2 = sched.cancellation_token();
      CHECK(tok2.valid());
      CHECK_FALSE(tok2.is_cancellation_requested());

      CancellationSource mod_cancel;
      LauncherContext::InitData init_data;
      init_data.name = "ctx-asset-test";
      init_data.priority = 300;
      init_data.scheduler = &sched;
      init_data.cancellation_token = mod_cancel.token();

      LauncherContext ctx(std::move(init_data));
      std::atomic<bool> ctx_post_ok{false};
      std::atomic<bool> ctx_exec_ok{false};

      REQUIRE(ctx.post([&ctx_post_ok]() { ctx_post_ok.store(true, std::memory_order_release); }));
      ctx.exec(Schedule::Config{}, []() -> bool { return true; }).on_then([&ctx_exec_ok]() -> bool {
        ctx_exec_ok.store(true, std::memory_order_release);
        return true;
      });
      CHECK(sched.wait_for_idle(2000));
      CHECK(ctx_post_ok.load(std::memory_order_acquire));
      CHECK(ctx_exec_ok.load(std::memory_order_acquire));

      (void)mod_cancel.request_cancel();
      auto cancelled_handle = ctx.post_handle([]() {});
      CHECK(cancelled_handle.valid());
      CHECK(cancelled_handle.state() == TaskExecutionState::kCancelled);

      sched.stop();
    }

#ifdef VLINK_ENABLE_COROUTINE
    {
      LauncherScheduler::Config cfg;
      cfg.name = "ml-coro-multi";
      cfg.mode = LauncherScheduler::Mode::kMulti;
      cfg.threads = 2;
      cfg.queue = MessageLoop::kPriorityType;

      LauncherScheduler sched(cfg);
      std::atomic<int> active{0};
      std::atomic<int> max_active{0};

      auto branch_work = [&active, &max_active]() {
        const int cur = active.fetch_add(1, std::memory_order_acq_rel) + 1;
        int prev = max_active.load(std::memory_order_acquire);

        while (cur > prev && !max_active.compare_exchange_weak(prev, cur, std::memory_order_acq_rel)) {
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        active.fetch_sub(1, std::memory_order_acq_rel);
      };

      REQUIRE(sched.add_task("root", []() {}));
      REQUIRE(sched.add_task("branch_a", branch_work, {"root"}, 150));
      REQUIRE(sched.add_task("branch_b", branch_work, {"root"}, 150));
      REQUIRE(sched.add_task("join", []() {}, {"branch_a", "branch_b"}, 100));
      REQUIRE(sched.start());

      std::atomic<bool> done{false};
      std::atomic<bool> step_ok{false};
      std::atomic<bool> co_exec_ok{false};
      std::atomic<bool> co_exec_timed_out{false};

      auto runner = [](LauncherScheduler* s, std::atomic<bool>* ok_out, std::atomic<bool>* exec_ok_out,
                       std::atomic<bool>* exec_to_out, std::atomic<bool>* done_out) -> Co::Task<void> {
        const bool ok = co_await s->co_step();
        ok_out->store(ok, std::memory_order_release);

        co_await s->co_exec(Schedule::Config{},
                            [exec_ok_out]() { exec_ok_out->store(true, std::memory_order_release); });

        try {
          co_await s->co_exec(Schedule::Config(0, MessageLoop::kNormalPriority, 0, 15),
                              []() { std::this_thread::sleep_for(std::chrono::milliseconds(45)); });
        } catch (const std::runtime_error&) {
          exec_to_out->store(true, std::memory_order_release);
        }

        done_out->store(true, std::memory_order_release);
      };

      REQUIRE(sched.co_spawn(runner(&sched, &step_ok, &co_exec_ok, &co_exec_timed_out, &done)));
      REQUIRE(wait_for_condition([&done]() { return done.load(std::memory_order_acquire); }, 5000));
      CHECK(step_ok.load(std::memory_order_acquire));
      CHECK(max_active.load(std::memory_order_acquire) >= 2);
      CHECK(co_exec_ok.load(std::memory_order_acquire));
      CHECK(co_exec_timed_out.load(std::memory_order_acquire));
      CHECK(sched.step_count() == 1U);
      sched.stop();
    }
#endif

    {
      ScopedEnvGuard env_stop("VLINK_LAUNCHER_STOP_TIMEOUT_MS", "4500");
      ScopedEnvGuard env_start("VLINK_LAUNCHER_START_TIMEOUT_MS", "6200");
      ScopedEnvGuard env_mode("VLINK_LAUNCHER_MODE", "deterministic");
      ScopedEnvGuard env_queue("VLINK_LAUNCHER_QUEUE", "priority");
      ScopedEnvGuard env_pdir("VLINK_LAUNCHER_PLUGIN_DIR", plugin_dir_path());

      Launcher env_launcher;
      std::string err;
      const std::string minimal_toml =
          "[launcher]\nname = \"env-defaults\"\n"
          "[[module]]\nname = \"m1\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n";
      REQUIRE(env_launcher.load_toml(minimal_toml, "", &err));
      CHECK(env_launcher.config().stop_timeout_ms == 4500U);
      CHECK(env_launcher.config().start_timeout_ms == 6200U);
      CHECK(env_launcher.config().scheduler.mode == LauncherScheduler::Mode::kDeterministic);
      CHECK(env_launcher.config().scheduler.queue == MessageLoop::kPriorityType);

      const std::string explicit_toml =
          "[launcher]\nname = \"toml-wins\"\nstop_timeout_ms = 1200\n"
          "[scheduler]\nmode = \"single\"\nqueue = \"lockfree\"\n"
          "[[module]]\nname = \"m1\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n";
      Launcher toml_launcher;
      REQUIRE(toml_launcher.load_toml(explicit_toml, "", &err));
      CHECK(toml_launcher.config().stop_timeout_ms == 1200U);
      CHECK(toml_launcher.config().scheduler.mode == LauncherScheduler::Mode::kSingle);
      CHECK(toml_launcher.config().scheduler.queue == MessageLoop::kLockfreeType);

      const auto modules = Launcher::list_modules("vlink_launcher_test_plugin", {}, &err);
      CHECK(modules.size() >= 2U);
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "systemd_style_functional_groups_depends_on_after_and_group_lifecycle") {
    const std::string trace_path = make_temp_path("fg_systemd", ".log");
    ScopedRemoveFile cleanup(trace_path);

    const std::string toml =
        "[launcher]\nname = \"systemd-groups\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
        "\"]\nstop_timeout_ms = 2000\n"
        "[[group]]\nname = \"sensors\"\n"
        "[[group]]\nname = \"perception\"\ndepends_on = [\"sensors\"]\n"
        "[[group]]\nname = \"planning\"\ndepends_on = [\"group:perception\"]\nafter = [\"telemetry\"]\n"
        "[[group]]\nname = \"telemetry\"\n"
        "[[group]]\nname = \"disabled_grp\"\nenabled = false\n"
        "[[module]]\nname = \"lidar\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\ngroup = "
        "\"sensors\"\nparams = { trace_file = \"" +
        escape_toml_str(trace_path) +
        "\" }\n"
        "[[module]]\nname = \"detector\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\ngroup = "
        "\"perception\"\nparams = { trace_file = \"" +
        escape_toml_str(trace_path) +
        "\" }\n"
        "[[module]]\nname = \"planner\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\ngroup = "
        "\"planning\"\nparams = { trace_file = \"" +
        escape_toml_str(trace_path) +
        "\" }\n"
        "[[module]]\nname = \"diag\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\ngroup = "
        "\"telemetry\"\nparams = { trace_file = \"" +
        escape_toml_str(trace_path) +
        "\" }\n"
        "[[module]]\nname = \"ghost\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\ngroup = "
        "\"disabled_grp\"\nparams = { trace_file = \"" +
        escape_toml_str(trace_path) + "\" }\n";

    Launcher launcher;
    std::string err;
    REQUIRE(launcher.load_toml(toml, "", &err));
    REQUIRE(launcher.validate({}, &err));

    const auto order = launcher.startup_order();
    REQUIRE(order.size() == 4U);
    CHECK(std::find(order.begin(), order.end(), "ghost") == order.end());
    const auto pos = [&order](const std::string& n) {
      return std::distance(order.begin(), std::find(order.begin(), order.end(), n));
    };
    CHECK(pos("lidar") < pos("detector"));
    CHECK(pos("detector") < pos("planner"));
    CHECK(pos("diag") < pos("planner"));

    const std::string dot = launcher.export_dot();
    CHECK(dot.find("\"lidar\" -> \"detector\";") != std::string::npos);
    CHECK(dot.find("\"detector\" -> \"planner\";") != std::string::npos);
    CHECK(dot.find("\"diag\" -> \"planner\" [style=dashed];") != std::string::npos);

    Launcher::Filter skip_telemetry;
    skip_telemetry.skip = {"diag"};
    const auto skip_order = launcher.startup_order(skip_telemetry);
    REQUIRE(skip_order.size() == 3U);
    CHECK(std::find(skip_order.begin(), skip_order.end(), "planner") != skip_order.end());

    Launcher::Filter only_planning;
    only_planning.groups = {"planning"};
    const auto only_order = launcher.startup_order(only_planning);
    REQUIRE(only_order.size() == 3U);
    CHECK(std::find(only_order.begin(), only_order.end(), "diag") == only_order.end());

    auto find_unit_state = [&launcher](const std::string& uname) -> std::optional<Launcher::UnitState> {
      for (const auto& st : launcher.status()) {
        if (st.name == uname) {
          return st.state;
        }
      }

      return std::nullopt;
    };

    REQUIRE(launcher.start({}, &err));
    CHECK_FALSE(launcher.stop_group("perception", &err));
    CHECK(err.find("planner") != std::string::npos);
    REQUIRE(launcher.stop_group("planning", &err));
    REQUIRE(launcher.stop_group("perception", &err));
    auto det_st = find_unit_state("detector");
    REQUIRE(det_st.has_value());
    CHECK(*det_st == Launcher::UnitState::kStopped);

    REQUIRE(launcher.start_group("perception", &err));
    det_st = find_unit_state("detector");
    REQUIRE(det_st.has_value());
    CHECK(*det_st == Launcher::UnitState::kRunning);

    REQUIRE(launcher.start_group("planning", &err));
    REQUIRE(launcher.restart_group("perception", &err));
    det_st = find_unit_state("detector");
    REQUIRE(det_st.has_value());
    CHECK(*det_st == Launcher::UnitState::kRunning);

    CHECK_FALSE(launcher.start_group("no_such_group", &err));
    CHECK_FALSE(launcher.restart_group("no_such_group", &err));
    launcher.stop();

    const std::string cyclic_groups =
        "[launcher]\nname = \"cyclic-grp\"\n"
        "[[group]]\nname = \"g1\"\ndepends_on = [\"g2\"]\n"
        "[[group]]\nname = \"g2\"\ndepends_on = [\"g1\"]\n"
        "[[module]]\nname = \"m1\"\nlib = \"vlink_launcher_test_plugin\"\ngroup = \"g1\"\n"
        "[[module]]\nname = \"m2\"\nlib = \"vlink_launcher_test_plugin\"\ngroup = \"g2\"\n";
    Launcher cyclic;
    CHECK_FALSE(cyclic.load_toml(cyclic_groups, "", &err));
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "adversarial_regressions_scheduler_reentrancy_and_timers") {
    SUBCASE("reentrant_stop_from_cancellation_callback_and_oneshot_event_timer") {
      LauncherScheduler sched;
      REQUIRE(sched.start());

      std::atomic<bool> cancel_cb_ran{false};
      auto reg = sched.cancellation_token().register_callback([&sched, &cancel_cb_ran]() {
        cancel_cb_ran.store(true, std::memory_order_release);
        sched.stop();
      });

      sched.stop();
      CHECK(cancel_cb_ran.load(std::memory_order_acquire));
      CHECK_FALSE(sched.is_running());

      LauncherScheduler oneshot_sched;
      REQUIRE(oneshot_sched.start());
      std::atomic<bool> timer_called_stop{false};
      const auto tid = oneshot_sched.post_delayed(
          10U,
          [&oneshot_sched, &timer_called_stop]() {
            timer_called_stop.store(true, std::memory_order_release);
            oneshot_sched.stop();
          },
          MessageLoop::kNormalPriority, LauncherScheduler::TimerBackend::kEvent);
      REQUIRE(tid > 0);
      CHECK(wait_for_condition([&timer_called_stop]() { return timer_called_stop.load(std::memory_order_acquire); },
                               2000));
      oneshot_sched.stop();
      CHECK_FALSE(oneshot_sched.is_running());
    }

    SUBCASE("multi_mode_timer_self_cancel_does_not_block_2000ms") {
      LauncherScheduler::Config cfg;
      cfg.name = "multi-self-cancel";
      cfg.mode = LauncherScheduler::Mode::kMulti;
      cfg.threads = 2U;
      LauncherScheduler sched(cfg);
      REQUIRE(sched.start());

      std::atomic<LauncherScheduler::TimerId> tid_holder{0};
      std::atomic<int64_t> cancel_elapsed_ms{-1};
      const auto tid = sched.add_timer(
          15U,
          [&sched, &tid_holder, &cancel_elapsed_ms]() {
            const auto my_id = tid_holder.load(std::memory_order_acquire);

            if (my_id > 0 && cancel_elapsed_ms.load(std::memory_order_acquire) < 0) {
              ElapsedTimer cancel_timer;
              cancel_timer.start();
              (void)sched.cancel_timer(my_id);
              cancel_elapsed_ms.store(cancel_timer.get(), std::memory_order_release);
            }
          },
          true, MessageLoop::kNormalPriority, LauncherScheduler::TimerBackend::kEvent);
      REQUIRE(tid > 0);
      tid_holder.store(tid, std::memory_order_release);

      CHECK(wait_for_condition(
          [&cancel_elapsed_ms]() { return cancel_elapsed_ms.load(std::memory_order_acquire) >= 0; }, 2000));
      CHECK(cancel_elapsed_ms.load(std::memory_order_acquire) < 500);
      sched.stop();
    }

    SUBCASE("remove_task_preserves_monotonic_order") {
      LauncherScheduler sched;
      REQUIRE(sched.add_task("a", []() {}, {}, 100));
      REQUIRE(sched.add_task("b", []() {}, {}, 100));
      REQUIRE(sched.add_task("c", []() {}, {}, 100));
      REQUIRE(sched.remove_task("a"));
      REQUIRE(sched.add_task("d", []() {}, {}, 100));
      const auto ord = sched.task_order();
      REQUIRE(ord.size() == 3U);
      CHECK(ord[0] == "b");
      CHECK(ord[1] == "c");
      CHECK(ord[2] == "d");
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "adversarial_regressions_groups_state_dir_and_priority_component_stop") {
    SUBCASE("list_instances_returns_empty_on_unused_domain") {
      Launcher::TransportConfig tcfg;
      tcfg.domain_id = 195;
      const auto instances = Launcher::list_instances(tcfg, 200U);
      CHECK(instances.empty());
    }

    SUBCASE("empty_group_transitive_deps_cycle_and_disabled_group_filter") {
      std::string err;

      const std::string transitive_toml =
          "[launcher]\nname = \"empty-mid\"\n"
          "[[group]]\nname = \"base\"\n"
          "[[group]]\nname = \"mid\"\ndepends_on = [\"base\"]\n"
          "[[group]]\nname = \"app\"\ndepends_on = [\"mid\"]\n"
          "[[module]]\nname = \"u_base\"\nlib = \"vlink_launcher_test_plugin\"\ngroup = \"base\"\npriority = 50\n"
          "[[module]]\nname = \"u_app\"\nlib = \"vlink_launcher_test_plugin\"\ngroup = \"app\"\npriority = 300\n";
      Launcher l_trans;
      REQUIRE(l_trans.load_toml(transitive_toml, "", &err));
      const auto ord = l_trans.startup_order();
      REQUIRE(ord.size() == 2U);
      CHECK(ord[0] == "u_base");
      CHECK(ord[1] == "u_app");

      const std::string empty_cycle_toml =
          "[launcher]\nname = \"empty-cycle\"\n"
          "[[group]]\nname = \"g1\"\ndepends_on = [\"g2\"]\n"
          "[[group]]\nname = \"g2\"\ndepends_on = [\"g1\"]\n";
      Launcher l_cycle;
      CHECK_FALSE(l_cycle.load_toml(empty_cycle_toml, "", &err));

      const std::string disabled_filter_toml =
          "[launcher]\nname = \"disabled-filter\"\n"
          "[[group]]\nname = \"off\"\nenabled = false\n"
          "[[module]]\nname = \"m1\"\nlib = \"vlink_launcher_test_plugin\"\ngroup = \"off\"\n";
      Launcher l_dis;
      REQUIRE(l_dis.load_toml(disabled_filter_toml, "", &err));
      Launcher::Filter f;
      f.groups = {"off"};
      CHECK_FALSE(l_dis.validate(f, &err));
    }

    SUBCASE("start_group_rejects_empty_and_skips_disabled_members_and_shared_dag_uses_group_deps") {
      const std::string trace_path = make_temp_path("shared_group_dag", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml =
          "[launcher]\nname = \"shared-dag\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[scheduler]\nmode = \"deterministic\"\nqueue = \"priority\"\ntick_ms = 0\n"
          "[[group]]\nname = \"g_first\"\n"
          "[[group]]\nname = \"g_second\"\ndepends_on = [\"g_first\"]\n"
          "[[module]]\nname = \"m_first\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\ngroup = "
          "\"g_first\"\npriority = 50\nparams = { trace_file = \"" +
          escape_toml_str(trace_path) +
          "\" }\n"
          "[[module]]\nname = \"m_second\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\ngroup = "
          "\"g_second\"\npriority = 300\nparams = { trace_file = \"" +
          escape_toml_str(trace_path) +
          "\" }\n"
          "[[module]]\nname = \"m_disabled\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\ngroup = "
          "\"g_second\"\nenabled = false\nparams = { trace_file = \"" +
          escape_toml_str(trace_path) + "\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));
      CHECK_FALSE(launcher.start_group("", &err));
      CHECK_FALSE(launcher.stop_group("", &err));
      CHECK_FALSE(launcher.start_unit("m_disabled", &err));
      REQUIRE(launcher.step());

      const auto lines = read_lines(trace_path);
      auto idx_of = [&lines](const std::string& prefix) -> ptrdiff_t {
        for (size_t i = 0; i < lines.size(); ++i) {
          if (Helpers::has_startwith(lines[i], prefix)) {
            return static_cast<ptrdiff_t>(i);
          }
        }

        return -1;
      };
      CHECK(idx_of("tick:m_first:") >= 0);
      CHECK(idx_of("tick:m_second:") >= 0);
      CHECK(idx_of("tick:m_first:") < idx_of("tick:m_second:"));

      REQUIRE(launcher.restart_group("g_second", &err));
      bool disabled_not_active = true;

      for (const auto& st : launcher.status()) {
        if (st.name == "m_disabled") {
          disabled_not_active = false;
        }
      }

      CHECK(disabled_not_active);
      CHECK_FALSE(launcher.stop_unit("m_disabled", &err));
      launcher.stop();
    }

    SUBCASE("priority_single_thread_component_stop_under_burst_never_deadlocks") {
      const std::string url = "intra://launcher/burst_stop_" + Uuid::random_hex(6);
      const std::string trace_path = make_temp_path("comp_burst_stop", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml = "[launcher]\nname = \"comp-burst\"\nplugin_dirs = [\"" +
                               escape_toml_str(plugin_dir_path()) +
                               "\"]\nstop_timeout_ms = 2000\n"
                               "[scheduler]\nmode = \"single\"\nqueue = \"priority\"\n"
                               "[[module]]\nname = \"comp\"\nlib = \"vlink_launcher_test_plugin\"\nclass = "
                               "\"PlannerSinkNode\"\npriority = 50\nparams = { channel = \"" +
                               url + "\", trace_file = \"" + escape_toml_str(trace_path) + "\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      Publisher<std::string> pub(url);
      REQUIRE(pub.has_inited());

      for (int i = 0; i < 64; ++i) {
        (void)pub.publish("msg_" + std::to_string(i));
      }

      launcher.stop();
      CHECK_FALSE(launcher.is_running());
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "real_algorithm_autonomous_driving_full_stack_plugin_and_process_switch") {
    auto run_full_stack = [](bool process_mode) {
      const std::string tag = process_mode ? "ad_proc" : "ad_plug";
      const std::string trace_path = make_temp_path(tag, ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string uid = Uuid::random_hex(6);
      const std::string lidar_url = "shm2://algo_" + uid + "/lidar";
      const std::string imu_url = "shm2://algo_" + uid + "/imu";
      const std::string fused_url = "shm2://algo_" + uid + "/fused";
      const std::string mode_str = process_mode ? "process" : "plugin";
      const std::string remap_line = process_mode ? "" : "remaps = { \"shm2://\" = \"intra://\" }\n";

      const std::string toml =
          "[launcher]\nname = \"ad-stack-" + tag + "\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 3000\nstart_timeout_ms = 8000\n"
          "[scheduler]\nmode = \"multi\"\nqueue = \"priority\"\nthreads = 3\n"
          "[[group]]\nname = \"sensors\"\n"
          "[[group]]\nname = \"perception\"\ndepends_on = [\"sensors\"]\n"
          "[[group]]\nname = \"planning\"\ndepends_on = [\"perception\"]\n"
          "[[group]]\nname = \"control\"\n"
          "[[module]]\nname = \"lidar\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"AlgoPointCloudSensor\"\n"
          "mode = \"" +
          mode_str +
          "\"\ngroup = \"sensors\"\nperiod_ms = 5\npriority = 220\n"
          "params = { topic = \"" +
          lidar_url + "\", payload_bytes = 16384, trace_file = \"" + escape_toml_str(trace_path) + "\" }\n" +
          remap_line +
          "[[module]]\nname = \"imu\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"AlgoImuSensor\"\n"
          "mode = \"" +
          mode_str +
          "\"\ngroup = \"sensors\"\nperiod_ms = 5\npriority = 240\n"
          "params = { topic = \"" +
          imu_url + "\", trace_file = \"" + escape_toml_str(trace_path) + "\" }\n" + remap_line +
          "[[module]]\nname = \"fusion\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"AlgoFusionInference\"\n"
          "mode = \"" +
          mode_str +
          "\"\ngroup = \"perception\"\npriority = 200\n"
          "params = { channels = [\"" +
          lidar_url + "\", \"" + imu_url + "\"], out_topic = \"" + fused_url +
          "\", latest_only = true, infer_ms = 35, trace_file = \"" + escape_toml_str(trace_path) + "\" }\n" +
          remap_line +
          "[[module]]\nname = \"planner\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"AlgoPlannerModule\"\n"
          "mode = \"" +
          mode_str +
          "\"\ngroup = \"planning\"\npriority = 180\n"
          "params = { channel = \"" +
          fused_url + "\", trace_file = \"" + escape_toml_str(trace_path) + "\" }\n" + remap_line +
          "[[module]]\nname = \"ctrl\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"AlgoControlLoop\"\n"
          "mode = \"plugin\"\ngroup = \"control\"\nperiod_ms = 10\npriority = 300\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) +
          "\" }\n"
          "[module.scheduler]\ndedicated = true\nmode = \"single\"\nqueue = \"lockfree\"\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      auto count_prefix = [&trace_path](const std::string& prefix) -> size_t {
        size_t n = 0U;

        for (const auto& line : read_lines(trace_path)) {
          if (Helpers::has_startwith(line, prefix)) {
            ++n;
          }
        }

        return n;
      };

      REQUIRE(wait_for_condition([&count_prefix]() { return count_prefix("algo_plan_rx:planner:") >= 5U; }, 5000));

      const size_t before_restart_rx = count_prefix("algo_plan_rx:planner:");
      REQUIRE(launcher.restart_group("perception", &err));
      REQUIRE(wait_for_condition(
          [&count_prefix, before_restart_rx]() {
            return count_prefix("algo_plan_rx:planner:") >= before_restart_rx + 4U;
          },
          5000));

      launcher.stop();

      const auto lines = read_lines(trace_path);
      size_t fusion_stops = 0U;
      bool saw_zero_corrupt_and_overlap = false;
      bool saw_dropped_under_slow_infer = false;
      bool saw_ctrl_ticks = false;
      std::unordered_set<std::string> fusion_pids;

      for (const auto& line : lines) {
        if (Helpers::has_startwith(line, "algo_fusion_start:fusion:pid=")) {
          fusion_pids.insert(line.substr(std::string("algo_fusion_start:fusion:pid=").size()));
        }

        if (Helpers::has_startwith(line, "algo_fusion_stop:fusion:")) {
          ++fusion_stops;
          CHECK(line.find(":corrupt=0:") != std::string::npos);
          CHECK(line.find(":overlap=0:") != std::string::npos);
          CHECK(line.find(":nonmono=0") != std::string::npos);
          saw_zero_corrupt_and_overlap = true;

          const size_t dpos = line.find(":drop=");

          if (dpos != std::string::npos) {
            const size_t num_start = dpos + 6U;
            const size_t num_end = line.find(':', num_start);
            const std::string drop_str = line.substr(num_start, num_end - num_start);

            if (Helpers::to_long(drop_str, 0) > 0) {
              saw_dropped_under_slow_infer = true;
            }
          }
        }

        if (Helpers::has_startwith(line, "algo_ctrl_stop:ctrl:ticks=")) {
          const int64_t ticks = Helpers::to_long(line.substr(std::string("algo_ctrl_stop:ctrl:ticks=").size()), 0);
          saw_ctrl_ticks = (ticks >= 5);
        }
      }

      CHECK(fusion_stops >= 2U);
      CHECK(saw_zero_corrupt_and_overlap);
      CHECK(saw_dropped_under_slow_infer);
      CHECK(saw_ctrl_ticks);

      if (process_mode) {
        CHECK(fusion_pids.size() >= 2U);
      }
    };

    SUBCASE("in_process_plugin_zero_copy_intra") { run_full_stack(false); }
#ifdef VLINK_TEST_SUPPORT_SHM2
    SUBCASE("multi_process_group_real_shm") { run_full_stack(true); }
#endif
  }

#ifdef VLINK_TEST_SUPPORT_SHM2
  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "real_algorithm_perception_crash_and_watchdog_self_healing_pipeline") {
    auto run_self_heal = [](bool inject_crash) {
      const std::string tag = inject_crash ? "heal_crash" : "heal_wd";
      const std::string trace_path = make_temp_path(tag, ".log");
      const std::string marker_path = make_temp_path(tag + "_marker", ".flag");
      ScopedRemoveFile cleanup1(trace_path);
      ScopedRemoveFile cleanup2(marker_path);

      const std::string uid = Uuid::random_hex(6);
      const std::string lidar_url = "shm2://heal_" + uid + "/lidar";
      const std::string imu_url = "shm2://heal_" + uid + "/imu";
      const std::string fused_url = "shm2://heal_" + uid + "/fused";
      const std::string fault_param = inject_crash ? "crash_after = 25" : "hang_after = 25";

      const std::string toml =
          "[launcher]\nname = \"ad-" + tag + "\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\nstart_timeout_ms = 8000\n"
          "[[group]]\nname = \"sensors\"\n"
          "[[group]]\nname = \"perception\"\ndepends_on = [\"sensors\"]\nrestart = \"on_failure\"\n"
          "restart_delay_ms = 120\nmax_restarts = 3\nwatchdog_ms = 350\n"
          "[[group]]\nname = \"planning\"\ndepends_on = [\"perception\"]\n"
          "[[module]]\nname = \"lidar\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"AlgoPointCloudSensor\"\n"
          "mode = \"plugin\"\ngroup = \"sensors\"\nperiod_ms = 15\n"
          "params = { topic = \"" +
          lidar_url + "\", payload_bytes = 8192, trace_file = \"" + escape_toml_str(trace_path) +
          "\" }\n"
          "[[module]]\nname = \"imu\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"AlgoImuSensor\"\n"
          "mode = \"plugin\"\ngroup = \"sensors\"\nperiod_ms = 10\n"
          "params = { topic = \"" +
          imu_url + "\", trace_file = \"" + escape_toml_str(trace_path) +
          "\" }\n"
          "[[module]]\nname = \"fusion\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"AlgoFusionInference\"\n"
          "mode = \"process\"\ngroup = \"perception\"\n"
          "params = { channels = [\"" +
          lidar_url + "\", \"" + imu_url + "\"], out_topic = \"" + fused_url + "\", latest_only = true, " +
          fault_param + ", fault_marker = \"" + escape_toml_str(marker_path) + "\", trace_file = \"" +
          escape_toml_str(trace_path) +
          "\" }\n"
          "[[module]]\nname = \"planner\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"AlgoPlannerModule\"\n"
          "mode = \"plugin\"\ngroup = \"planning\"\n"
          "params = { channel = \"" +
          fused_url + "\", trace_file = \"" + escape_toml_str(trace_path) + "\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      std::thread waiter([&launcher]() { (void)launcher.wait(); });

      auto distinct_rx_pids = [&trace_path]() -> size_t {
        std::unordered_set<std::string> pids;

        for (const auto& line : read_lines(trace_path)) {
          if (Helpers::has_startwith(line, "algo_plan_rx:planner:")) {
            const size_t ppos = line.find(":pid=");

            if (ppos != std::string::npos) {
              pids.insert(line.substr(ppos + 5U));
            }
          }
        }

        return pids.size();
      };

      const bool healed = wait_for_condition([&distinct_rx_pids]() { return distinct_rx_pids() >= 2U; }, 8000);
      launcher.request_stop();

      if (waiter.joinable()) {
        waiter.join();
      }

      launcher.stop();

      CHECK(healed);
      const auto lines = read_lines(trace_path);
      const std::string fault_prefix = inject_crash ? "algo_fusion_crash:fusion:" : "algo_fusion_hang:fusion:";
      bool saw_fault = false;

      for (const auto& line : lines) {
        if (Helpers::has_startwith(line, fault_prefix)) {
          saw_fault = true;
        }
      }

      CHECK(saw_fault);
    };

    SUBCASE("crash_recovery_reattaches_shm_stream") { run_self_heal(true); }
    SUBCASE("watchdog_hang_recovery_reattaches_shm_stream") { run_self_heal(false); }
  }
#endif

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "adversarial_concurrent_start_coro_timeout_stop_and_host_after") {
    SUBCASE("concurrent_scheduler_start_allows_exactly_one_winner") {
      LauncherScheduler sched;
      std::atomic<int> winners{0};
      std::vector<std::thread> racers;
      racers.reserve(6);

      for (int i = 0; i < 6; ++i) {
        racers.emplace_back([&sched, &winners]() {
          if (sched.start()) {
            winners.fetch_add(1, std::memory_order_relaxed);
          }
        });
      }

      for (auto& t : racers) {
        t.join();
      }

      CHECK(winners.load() == 1);
      CHECK(sched.is_running());
      sched.stop();
      CHECK_FALSE(sched.is_running());
    }

    SUBCASE("managed_host_preserves_intra_group_after_order") {
      const std::string trace_path = make_temp_path("host_after", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml =
          "[launcher]\nname = \"host-after\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[[group]]\nname = \"grp\"\n"
          "[[module]]\nname = \"first_low\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"process\"\ngroup = \"grp\"\npriority = 50\nparams = { trace_file = \"" +
          escape_toml_str(trace_path) +
          "\" }\n"
          "[[module]]\nname = \"second_high\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"process\"\ngroup = \"grp\"\npriority = 300\nafter = [\"first_low\"]\nparams = { trace_file = \"" +
          escape_toml_str(trace_path) + "\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));
      launcher.stop();

      const auto lines = read_lines(trace_path);
      auto idx_of = [&lines](const std::string& target) -> ptrdiff_t {
        auto it = std::find(lines.begin(), lines.end(), target);
        return (it == lines.end()) ? -1 : std::distance(lines.begin(), it);
      };
      CHECK(idx_of("start:first_low") >= 0);
      CHECK(idx_of("start:second_high") >= 0);
      CHECK(idx_of("start:first_low") < idx_of("start:second_high"));
    }

    SUBCASE("programmatic_set_config_inherits_group_policy_defaults") {
      Launcher::Config cfg;
      cfg.name = "prog-grp";
      Launcher::GroupSpec grp;
      grp.name = "workers";
      grp.required = true;
      grp.delay_ms = 50U;
      grp.policy.restart = Launcher::RestartPolicy::kOnFailure;
      grp.policy.max_restarts = 4U;
      grp.policy.watchdog_ms = 1234U;
      cfg.groups.push_back(grp);

      Launcher::ModuleSpec mod;
      mod.name = "m1";
      mod.lib = "vlink_launcher_test_plugin";
      mod.group = "workers";
      cfg.modules.push_back(mod);

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.set_config(cfg, &err));
      REQUIRE(launcher.config().modules.size() == 1U);
      const auto& eff = launcher.config().modules[0];
      CHECK(eff.required);
      CHECK(eff.delay_ms == 50U);
      CHECK(eff.policy.restart == Launcher::RestartPolicy::kOnFailure);
      CHECK(eff.policy.max_restarts == 4U);
      CHECK(eff.policy.watchdog_ms == 1234U);
    }

#ifdef VLINK_ENABLE_COROUTINE
    SUBCASE("coroutine_step_stop_returns_bounded_even_if_coro_stalls") {
      LauncherScheduler::Config cfg;
      cfg.name = "coro-stall-stop";
      cfg.mode = LauncherScheduler::Mode::kDeterministic;
      LauncherScheduler sched(cfg);
      std::atomic<bool> entered{false};
      std::atomic<bool> release_coro{false};

      REQUIRE(sched.add_co_task("stall", [&sched, &entered, &release_coro]() -> Co::Task<void> {
        entered.store(true, std::memory_order_release);

        while (!release_coro.load(std::memory_order_acquire)) {
          co_await sched.delay_ms(50U);
        }
      }));
      REQUIRE(sched.start());
      REQUIRE(sched.co_spawn([](LauncherScheduler* s) -> Co::Task<void> { (void)co_await s->co_step(); }(&sched)));
      REQUIRE(wait_for_condition([&entered]() { return entered.load(std::memory_order_acquire); }, 2000));

      ElapsedTimer stop_timer;
      stop_timer.start();
      sched.stop();
      const int64_t elapsed_ms = stop_timer.get();
      release_coro.store(true, std::memory_order_release);
      CHECK(elapsed_ms < 5000);
      CHECK_FALSE(sched.is_running());
    }
#endif
  }

#ifndef _WIN32
  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "security_and_isolation_notify_owner_pid_and_signal_restore") {
    SUBCASE("serve_restores_previous_sigint_handler") {
      auto custom_handler = +[](int sig) { (void)sig; };
      struct sigaction custom_act{};
      struct sigaction orig_act{};
      custom_act.sa_handler = custom_handler;
      sigemptyset(&custom_act.sa_mask);
      REQUIRE(::sigaction(SIGINT, &custom_act, &orig_act) == 0);

      {
        const std::string toml =
            "[launcher]\nname = \"sig-restore\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
            "\"]\nstop_timeout_ms = 1000\n"
            "[[module]]\nname = \"m\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "period_ms = 15\nparams = { auto_stop_after = 2 }\n";
        Launcher launcher;
        std::string err;
        REQUIRE(launcher.load_toml(toml, "", &err));
        const int rc = launcher.serve({}, true, &err);
        CHECK(rc == 0);
      }

      struct sigaction after_act{};
      REQUIRE(::sigaction(SIGINT, nullptr, &after_act) == 0);
      CHECK(after_act.sa_handler == custom_handler);

      (void)::sigaction(SIGINT, &orig_act, nullptr);
    }

    SUBCASE("launcher_notify_rpc_owner_pid_prevents_grandchild_spoofing") {
      const std::string child_out = make_temp_path("grandchild_env", ".txt");
      ScopedRemoveFile cleanup(child_out);

      const std::string toml =
          "[launcher]\nname = \"notify-clear\"\nstop_timeout_ms = 2000\n"
          "[[process]]\nname = \"helper\"\ncmd = \"/bin/sh\"\n"
          "args = [\"-c\", \"" +
          escape_toml_str(standalone_test_bin()) +
          " --name helper --period-ms 20 --params '{\\\"auto_stop_after\\\":2}' && "
          "printf 'done' > '" +
          escape_toml_str(child_out) + "'\"]\nwatchdog_ms = 2000\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));
      CHECK(wait_for_condition([&child_out]() { return !read_lines(child_out).empty(); }, 5000));
      launcher.stop();
    }
  }
#endif

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "lifecycle_timer_policy_and_boundary_regressions") {
    SUBCASE("kmulti_plugin_hot_restart_drains_in_flight_ctx_post_before_destroy") {
      const std::string trace_path = make_temp_path("post_drain", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml =
          "[launcher]\nname = \"post-drain\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[scheduler]\nmode = \"multi\"\nqueue = \"priority\"\nthreads = 2\n"
          "[[module]]\nname = \"worker\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\", post_slow_ms = 120 }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      REQUIRE(wait_for_condition(
          [&trace_path]() {
            for (const auto& line : read_lines(trace_path)) {
              if (line == "post_begin:120") {
                return true;
              }
            }

            return false;
          },
          2000));

      REQUIRE(launcher.restart_unit("worker", &err));
      const auto mid_lines = read_lines(trace_path);
      size_t post_end_idx = mid_lines.size();
      size_t stop_idx = mid_lines.size();

      for (size_t i = 0; i < mid_lines.size(); ++i) {
        if (mid_lines[i] == "post_end:120" && post_end_idx == mid_lines.size()) {
          post_end_idx = i;
        }

        if (mid_lines[i] == "stop:worker" && stop_idx == mid_lines.size()) {
          stop_idx = i;
        }
      }

      CHECK(post_end_idx < stop_idx);

      REQUIRE(wait_for_condition(
          [&trace_path]() {
            size_t count = 0U;

            for (const auto& line : read_lines(trace_path)) {
              if (line == "post_end:120") {
                ++count;
              }
            }

            return count >= 2U;
          },
          2000));
      launcher.stop();

      size_t post_ends = 0U;

      for (const auto& line : read_lines(trace_path)) {
        if (line == "post_end:120") {
          ++post_ends;
        }
      }

      CHECK(post_ends >= 2U);
    }

    SUBCASE("stop_unit_returns_false_when_plugin_stop_times_out") {
      const std::string toml =
          "[launcher]\nname = \"stop-timeout\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 80\n"
          "[[module]]\nname = \"stuck\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "params = { stop_delay_ms = 350 }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));
      CHECK_FALSE(launcher.stop_unit("stuck", &err));
      CHECK_FALSE(err.empty());
      launcher.stop();
    }

    SUBCASE("deterministic_scheduler_concurrent_start_stop_with_tick_ms") {
      LauncherScheduler::Config cfg;
      cfg.name = "det-race";
      cfg.mode = LauncherScheduler::Mode::kDeterministic;
      cfg.tick_ms = 10U;
      LauncherScheduler sched(cfg);
      std::atomic<int> runs{0};
      REQUIRE(sched.add_task("t", [&runs]() { runs.fetch_add(1, std::memory_order_relaxed); }));

      for (int i = 0; i < 6; ++i) {
        std::atomic<bool> start_ok{false};
        std::thread starter([&sched, &start_ok]() { start_ok.store(sched.start(), std::memory_order_release); });
        std::thread stopper([&sched]() {
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
          sched.stop();
        });
        starter.join();
        stopper.join();
        sched.stop();
        CHECK_FALSE(sched.is_running());
      }
    }

    SUBCASE("wheel_one_shot_cancel_after_expiry_before_execution_and_event_cancel_bounded") {
      LauncherScheduler::Config cfg;
      cfg.name = "timer-edge";
      cfg.mode = LauncherScheduler::Mode::kSingle;
      cfg.wheel_tick_ms = 5U;
      LauncherScheduler sched(cfg);
      REQUIRE(sched.start());

      std::atomic<bool> gate_entered{false};
      std::atomic<bool> gate_release{false};
      std::atomic<int> wheel_fired{0};

      REQUIRE(sched.post([&gate_entered, &gate_release]() {
        gate_entered.store(true, std::memory_order_release);

        while (!gate_release.load(std::memory_order_acquire)) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
      }));
      REQUIRE(wait_for_condition([&gate_entered]() { return gate_entered.load(std::memory_order_acquire); }, 1000));

      const auto wtid = sched.post_delayed(
          15U, [&wheel_fired]() { wheel_fired.fetch_add(1, std::memory_order_relaxed); }, MessageLoop::kNormalPriority,
          LauncherScheduler::TimerBackend::kWheel);
      REQUIRE(wtid > 0);
      std::this_thread::sleep_for(std::chrono::milliseconds(60));
      CHECK(sched.cancel_timer(wtid));

      gate_release.store(true, std::memory_order_release);
      CHECK(sched.wait_for_idle(2000));
      CHECK(wheel_fired.load(std::memory_order_relaxed) == 0);

      std::atomic<bool> ev_entered{false};
      std::atomic<bool> ev_release{false};
      const auto etid = sched.add_timer(
          5U,
          [&ev_entered, &ev_release]() {
            ev_entered.store(true, std::memory_order_release);

            while (!ev_release.load(std::memory_order_acquire)) {
              std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
          },
          false, MessageLoop::kNormalPriority, LauncherScheduler::TimerBackend::kEvent);
      REQUIRE(etid > 0);
      REQUIRE(wait_for_condition([&ev_entered]() { return ev_entered.load(std::memory_order_acquire); }, 1000));

      ElapsedTimer cancel_timer_clock;
      cancel_timer_clock.start();
      const bool drained = sched.cancel_timer(etid);
      const int64_t elapsed_ms = cancel_timer_clock.get();
      ev_release.store(true, std::memory_order_release);
      CHECK_FALSE(drained);
      CHECK(elapsed_ms >= 1800);
      CHECK(elapsed_ms < 3500);
      sched.stop();
    }

    SUBCASE("toml_explicit_member_override_beats_group_defaults_and_single_member_group_keeps_policy") {
      const std::string toml =
          "[launcher]\nname = \"override-test\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 1500\n"
          "[[group]]\nname = \"g1\"\nrestart = \"always\"\nrequired = true\nwatchdog_ms = 2000\n"
          "[[group]]\nname = \"solo\"\n"
          "[[module]]\nname = \"m1\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "group = \"g1\"\nrestart = \"no\"\nrequired = false\nwatchdog_ms = 0\n"
          "[[module]]\nname = \"m2\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"process\"\ngroup = \"solo\"\nrestart = \"on_failure\"\nmax_restarts = 2\n"
          "params = { auto_stop_after = 2 }\nperiod_ms = 20\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      const auto& cfg = launcher.config();
      REQUIRE(cfg.modules.size() == 2U);
      CHECK(cfg.modules[0].policy.restart == Launcher::RestartPolicy::kNo);
      CHECK_FALSE(cfg.modules[0].required);
      CHECK(cfg.modules[0].policy.watchdog_ms == 0U);
      CHECK(cfg.modules[1].policy.restart == Launcher::RestartPolicy::kOnFailure);
      CHECK(cfg.modules[1].policy.max_restarts == 2U);
    }

    SUBCASE("context_get_int_rejects_unsigned_overflow_above_int64_max") {
      LauncherScheduler sched;
      REQUIRE(sched.start());
      LauncherContext::InitData init;
      init.name = "ctx-int";
      init.params_json = "{\"big\": 18446744073709551615, \"ok\": 42, \"neg\": -7}";
      init.scheduler = &sched;
      LauncherContext ctx(std::move(init));
      CHECK(ctx.get_int("big", -1) == -1);
      CHECK(ctx.get_int("ok", -1) == 42);
      CHECK(ctx.get_int("neg", -1) == -7);
      sched.stop();
    }

#ifndef _WIN32
    SUBCASE("posix_lingering_grandchild_killed_on_stop_even_after_leader_exits") {
      const std::string pid_file = make_temp_path("gc_pid", ".txt");
      ScopedRemoveFile cleanup(pid_file);

      const std::string toml =
          "[launcher]\nname = \"gc-reap\"\nstop_timeout_ms = 1000\n"
          "[[process]]\nname = \"spawner\"\ncmd = \"/bin/sh\"\n"
          "args = [\"-c\", \"sleep 30 & echo $! > '" +
          escape_toml_str(pid_file) + "'; exit 0\"]\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));
      REQUIRE(wait_for_condition([&pid_file]() { return !read_lines(pid_file).empty(); }, 2000));
      const auto lines = read_lines(pid_file);
      const pid_t gc_pid = static_cast<pid_t>(Helpers::to_long(lines[0], 0));
      REQUIRE(gc_pid > 1);
      std::this_thread::sleep_for(std::chrono::milliseconds(100));

      launcher.stop();

      const bool gc_gone = wait_for_condition(
          [gc_pid]() { return Utils::get_process_start_time(static_cast<int32_t>(gc_pid)) == 0U; }, 2000);
      CHECK(gc_gone);

      if (!gc_gone) {
        (void)::kill(gc_pid, SIGKILL);
      }
    }

    SUBCASE("serve_interrupts_long_start_delay_on_sigterm") {
      const std::string inst_name = "sig-start-" + Uuid::random_hex(6);
      const std::string toml = "[launcher]\nname = \"" + inst_name +
                               "\"\ndomain_id = 207\nsecurity = false\nplugin_dirs = [\"" +
                               escape_toml_str(plugin_dir_path()) +
                               "\"]\nstop_timeout_ms = 1000\n[proxy]\nenabled = false\n"
                               "[[module]]\nname = \"delayed\"\nlib = \"vlink_launcher_test_plugin\"\n"
                               "class = \"ProbeModule\"\ndelay_ms = 5000\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));

      Launcher::TransportConfig tcfg;
      tcfg.domain_id = 207;
      tcfg.security = false;

      std::thread killer([&launcher, &inst_name, tcfg]() {
        Launcher::InstanceInfo info;
        const bool saw_starting = wait_for_condition(
            [&inst_name, &info, &tcfg]() {
              return Launcher::query_instance(inst_name, info, nullptr, tcfg) && info.phase == "starting";
            },
            2500, 25);

        if (saw_starting) {
          (void)::kill(::getpid(), SIGTERM);
        } else {
          launcher.request_stop();
        }
      });

      ElapsedTimer timer;
      timer.start();
      const int rc = launcher.serve({}, true, &err);
      const int64_t elapsed_ms = timer.get();
      killer.join();

      CHECK(rc != 0);
      CHECK(elapsed_ms < 3500);
    }
#endif

    SUBCASE("kmulti_stop_and_restart_drain_in_flight_ctx_exec_and_preserve_stuck_timer") {
      const std::string trace_path = make_temp_path("exec_drain", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml =
          "[launcher]\nname = \"exec-drain\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[scheduler]\nmode = \"multi\"\nqueue = \"priority\"\nthreads = 2\n"
          "[[module]]\nname = \"exec_worker\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\", exec_slow_ms = 120 }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      REQUIRE(wait_for_condition(
          [&trace_path]() {
            for (const auto& line : read_lines(trace_path)) {
              if (line == "exec_begin:120") {
                return true;
              }
            }

            return false;
          },
          2000));

      REQUIRE(launcher.stop_unit("exec_worker", &err));
      const auto lines = read_lines(trace_path);
      size_t exec_end_idx = lines.size();
      size_t stop_idx = lines.size();

      for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i] == "exec_end:120" && exec_end_idx == lines.size()) {
          exec_end_idx = i;
        }

        if (lines[i] == "stop:exec_worker" && stop_idx == lines.size()) {
          stop_idx = i;
        }
      }

      CHECK(exec_end_idx < stop_idx);
      launcher.stop();

      const std::string timer_trace = make_temp_path("timer_orphan", ".log");
      ScopedRemoveFile cleanup2(timer_trace);
      const std::string timer_toml =
          "[launcher]\nname = \"timer-orphan\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 100\n"
          "[scheduler]\nmode = \"multi\"\nqueue = \"normal\"\nthreads = 2\n"
          "[[module]]\nname = \"timer_stuck\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "params = { trace_file = \"" +
          escape_toml_str(timer_trace) + "\", timer_block_ms = 2350 }\n";

      Launcher timer_launcher;
      REQUIRE(timer_launcher.load_toml(timer_toml, "", &err));
      REQUIRE(timer_launcher.start({}, &err));
      REQUIRE(wait_for_condition(
          [&timer_trace]() {
            for (const auto& line : read_lines(timer_trace)) {
              if (line == "timer_begin:2350") {
                return true;
              }
            }

            return false;
          },
          2000));

      CHECK_FALSE(timer_launcher.stop_unit("timer_stuck", &err));
      CHECK_FALSE(err.empty());
      CHECK(wait_for_condition(
          [&timer_trace]() {
            for (const auto& line : read_lines(timer_trace)) {
              if (line == "timer_end:2350") {
                return true;
              }
            }

            return false;
          },
          4000));
      timer_launcher.stop();
    }

    SUBCASE("plugin_constructor_exception_in_serve_returns_error_without_terminating_host") {
      const std::string toml =
          "[launcher]\nname = \"ctor-throw\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 1000\n"
          "[[module]]\nname = \"bad_ctor\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ThrowingCtorModule\"\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      const int rc = launcher.serve({}, false, &err);
      CHECK(rc != 0);
      CHECK(err.find("injected constructor error") != std::string::npos);
      CHECK_FALSE(launcher.is_running());
    }

    SUBCASE("serve_on_already_started_launcher_fails_without_stopping_running_instance") {
      const std::string toml =
          "[launcher]\nname = \"serve-dup\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 1000\n"
          "[[module]]\nname = \"alive\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));
      REQUIRE(launcher.is_running());

      const int rc = launcher.serve({}, false, &err);
      CHECK(rc != 0);
      CHECK(launcher.is_running());
      launcher.stop();
      CHECK_FALSE(launcher.is_running());
    }

    SUBCASE("queued_on_stop_cancelled_on_timeout_reports_stop_unit_failure") {
      const std::string trace_path = make_temp_path("queued_stop", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml =
          "[launcher]\nname = \"queued-stop\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 80\n"
          "[scheduler]\nmode = \"single\"\nqueue = \"normal\"\n"
          "[[module]]\nname = \"victim\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) +
          "\" }\n"
          "[[module]]\nname = \"blocker\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\", post_slow_ms = 350 }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      REQUIRE(wait_for_condition(
          [&trace_path]() {
            for (const auto& line : read_lines(trace_path)) {
              if (line == "post_begin:350") {
                return true;
              }
            }

            return false;
          },
          2000));

      CHECK_FALSE(launcher.stop_unit("victim", &err));
      CHECK_FALSE(err.empty());
      CHECK(wait_for_condition(
          [&trace_path]() {
            for (const auto& line : read_lines(trace_path)) {
              if (line == "post_end:350") {
                return true;
              }
            }

            return false;
          },
          2000));
      launcher.stop();
    }

    SUBCASE("kmulti_priority_queue_default_priority_dag_step_succeeds") {
      LauncherScheduler::Config cfg;
      cfg.name = "multi-prio-default";
      cfg.mode = LauncherScheduler::Mode::kMulti;
      cfg.queue = LauncherScheduler::QueueType::kPriorityType;
      cfg.threads = 2;

      LauncherScheduler sched(cfg);
      std::atomic<int> count{0};
      REQUIRE(sched.add_task("a", [&count]() { count.fetch_add(1, std::memory_order_relaxed); }));
      REQUIRE(sched.add_task("b", [&count]() { count.fetch_add(10, std::memory_order_relaxed); }, {"a"}));
      REQUIRE(sched.start());
      CHECK(sched.step());
      CHECK_EQ(count.load(std::memory_order_relaxed), 11);
      sched.stop();
    }

    SUBCASE("event_timer_self_cancel_then_stop_does_not_deadlock") {
      LauncherScheduler::Config cfg;
      cfg.name = "timer-self-stop";
      cfg.mode = LauncherScheduler::Mode::kSingle;

      LauncherScheduler sched(cfg);
      REQUIRE(sched.start());

      std::atomic<LauncherScheduler::TimerId> tid{0};
      std::atomic<bool> fired{false};
      const auto id = sched.add_timer(
          10U,
          [&sched, &tid, &fired]() {
            const auto my_id = tid.load(std::memory_order_acquire);
            if (my_id > 0) {
              (void)sched.cancel_timer(my_id);
            }
            fired.store(true, std::memory_order_release);
            sched.stop();
          },
          true, MessageLoop::kNormalPriority, LauncherScheduler::TimerBackend::kEvent);
      REQUIRE(id > 0);
      tid.store(id, std::memory_order_release);

      REQUIRE(wait_for_condition([&fired]() { return fired.load(std::memory_order_acquire); }, 2000));
      sched.stop();
      CHECK_FALSE(sched.is_running());
    }

    SUBCASE("kmulti_high_rate_component_stop_and_unload_is_safe") {
      const std::string topic = "intra://launcher/r2_comp_stop_" + Uuid::random_hex(6);
      const std::string toml =
          "[launcher]\nname = \"comp-stop-r2\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[scheduler]\nmode = \"multi\"\nqueue = \"priority\"\nthreads = 2\n"
          "[[module]]\nname = \"comp\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"PlannerSinkNode\"\n"
          "params = { channel = \"" +
          topic + "\" }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      Publisher<std::string> pub(topic);
      REQUIRE(pub.has_inited());
      std::atomic<bool> stop_pub{false};
      std::thread pub_thread([&pub, &stop_pub]() {
        int seq = 0;
        while (!stop_pub.load(std::memory_order_acquire)) {
          (void)pub.publish("msg-" + std::to_string(++seq));
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      });

      std::this_thread::sleep_for(std::chrono::milliseconds(40));
      CHECK(launcher.stop_unit("comp", &err));
      CHECK(launcher.start_unit("comp", &err));
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      CHECK(launcher.restart_unit("comp", &err));

      stop_pub.store(true, std::memory_order_release);
      pub_thread.join();
      launcher.stop();
    }

    SUBCASE("delayed_ctx_exec_tracks_at_submission_and_drains_cleanly") {
      const std::string trace_path = make_temp_path("exec_delay", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml =
          "[launcher]\nname = \"exec-delay\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 1000\n"
          "[scheduler]\nmode = \"multi\"\nqueue = \"normal\"\nthreads = 2\n"
          "[[module]]\nname = \"delayed\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\", exec_delay_ms = 120 }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));
      REQUIRE(launcher.stop_unit("delayed", &err));
      launcher.stop();
    }

    SUBCASE("config_validation_rejects_reserved_prefixes_collisions_and_directories") {
      Launcher launcher;
      std::string err;

      CHECK_FALSE(launcher.load_file(Utils::get_tmp_dir(), &err));
      CHECK_FALSE(err.empty());

      const std::string bad_prefix =
          "[launcher]\nname = \"bad-prefix\"\n"
          "[[module]]\nname = \"group:foo\"\nlib = \"x\"\n";
      CHECK_FALSE(launcher.load_toml(bad_prefix, "", &err));
      CHECK_FALSE(err.empty());

      const std::string collision =
          "[launcher]\nname = \"name-collide\"\n"
          "[[group]]\nname = \"alpha\"\n"
          "[[module]]\nname = \"alpha\"\nlib = \"x\"\ngroup = \"alpha\"\n";
      CHECK_FALSE(launcher.load_toml(collision, "", &err));
      CHECK_FALSE(err.empty());
    }

    SUBCASE("multi_member_host_non_required_request_stop_keeps_required_member_running") {
      const std::string trace_path = make_temp_path("host_self_stop", ".log");
      ScopedRemoveFile cleanup(trace_path);

      const std::string toml =
          "[launcher]\nname = \"host-self-stop\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[[group]]\nname = \"mix\"\n"
          "[[module]]\nname = \"core\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"process\"\ngroup = \"mix\"\nrequired = true\nperiod_ms = 20\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) +
          "\" }\n"
          "[[module]]\nname = \"helper\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"process\"\ngroup = \"mix\"\nrequired = false\nperiod_ms = 20\n"
          "params = { trace_file = \"" +
          escape_toml_str(trace_path) + "\", auto_stop_after = 2 }\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      REQUIRE(wait_for_condition(
          [&trace_path]() {
            for (const auto& line : read_lines(trace_path)) {
              if (line == "stop:helper") {
                return true;
              }
            }

            return false;
          },
          4000));

      REQUIRE(wait_for_condition(
          [&launcher]() {
            const auto st = find_unit_status(launcher, "helper");
            return st.has_value() && st->state == Launcher::UnitState::kStopped && !st->ready;
          },
          4000));

      CHECK(launcher.is_running());

      const auto helper_st = find_unit_status(launcher, "helper");
      const auto core_st = find_unit_status(launcher, "core");
      REQUIRE(helper_st.has_value());
      REQUIRE(core_st.has_value());
      CHECK(helper_st->state == Launcher::UnitState::kStopped);
      CHECK_FALSE(helper_st->ready);
      CHECK(core_st->state == Launcher::UnitState::kRunning);
      CHECK(core_st->ready);
      const int32_t old_pid = core_st->pid;

      // Even though 'core' is listed first and still Running, start_group("mix") must recover stopped 'helper'.
      REQUIRE(launcher.start_group("mix", &err));
      const auto core_after = find_unit_status(launcher, "core");
      const auto helper_after = find_unit_status(launcher, "helper");
      REQUIRE(core_after.has_value());
      REQUIRE(helper_after.has_value());
      CHECK(core_after->state == Launcher::UnitState::kRunning);
      CHECK(core_after->pid != old_pid);
      CHECK(helper_after->state == Launcher::UnitState::kRunning);
      launcher.stop();
    }

#ifdef VLINK_ENABLE_COROUTINE
    SUBCASE("co_step_destroyed_after_stop_has_no_uaf") {
      Co::Task<bool> orphan_step;

      {
        LauncherScheduler::Config cfg;
        cfg.name = "co-step-uaf";
        cfg.mode = LauncherScheduler::Mode::kDeterministic;

        LauncherScheduler sched(cfg);
        REQUIRE(sched.add_co_task("slow", [&sched]() -> Co::Task<void> { co_await Co::delay_ms(sched.loop(), 5000); }));
        REQUIRE(sched.start());
        orphan_step = sched.co_step();
        sched.stop();
      }

      CHECK(orphan_step.valid());
      orphan_step = Co::Task<bool>{};
    }
#endif

    SUBCASE("manual_stop_suppresses_restart_always_until_explicit_start") {
      const std::string toml =
          "[launcher]\nname = \"manual-stop-rst\"\nstop_timeout_ms = 2000\n"
          "[[process]]\nname = \"flappy\"\n"
#ifdef _WIN32
          "cmd = \"cmd.exe\"\nargs = [\"/C\", \"exit 1\"]\n"
#else
          "cmd = \"/bin/sh\"\nargs = [\"-c\", \"exit 1\"]\n"
#endif
          "restart = \"always\"\nrestart_delay_ms = 200\nmax_restarts = 20\nrequired = false\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      std::thread wait_thread([&launcher]() { (void)launcher.wait(); });
      struct WaitJoinGuard final {
        Launcher& l;
        std::thread& th;
        ~WaitJoinGuard() {
          l.request_stop();
          if (th.joinable()) {
            th.join();
          }
          l.stop();
        }
      } wait_guard{launcher, wait_thread};

      REQUIRE(wait_for_condition(
          [&launcher]() {
            for (const auto& st : launcher.status()) {
              if (st.name == "flappy" && (st.next_restart_ms >= 0 || st.restart_count >= 1U)) {
                return true;
              }
            }

            return false;
          },
          3000));

      REQUIRE(launcher.stop_unit("flappy", &err));
      uint32_t restarts_at_stop = 0U;

      for (const auto& st : launcher.status()) {
        if (st.name == "flappy") {
          CHECK(st.state == Launcher::UnitState::kStopped);
          CHECK(st.manually_stopped);
          CHECK(st.next_restart_ms == -1);
          restarts_at_stop = st.restart_count;
        }
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(450));

      for (const auto& st : launcher.status()) {
        if (st.name == "flappy") {
          CHECK(st.state == Launcher::UnitState::kStopped);
          CHECK(st.manually_stopped);
          CHECK(st.restart_count == restarts_at_stop);
        }
      }

      launcher.request_stop();
      wait_thread.join();
      launcher.stop();
    }

    SUBCASE("colocated_process_host_refuses_unit_ops_and_allows_group_ops") {
      const std::string toml =
          "[launcher]\nname = \"coloc-ctl\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[[group]]\nname = \"perception\"\n"
          "[[module]]\nname = \"cam\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"process\"\ngroup = \"perception\"\n"
          "[[module]]\nname = \"fusion\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"process\"\ngroup = \"perception\"\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      int64_t cam_pid = -1;
      int64_t fusion_pid = -1;

      for (const auto& st : launcher.status()) {
        if (st.name == "cam") {
          cam_pid = st.pid;
          CHECK(st.host_key == "group:perception");
          REQUIRE(st.colocated_units.size() == 1U);
          CHECK(st.colocated_units[0] == "fusion");
        } else if (st.name == "fusion") {
          fusion_pid = st.pid;
        }
      }

      CHECK(cam_pid > 0);
      CHECK(cam_pid == fusion_pid);

      CHECK_FALSE(launcher.stop_unit("cam", &err));
      CHECK(err.find("fusion") != std::string::npos);
      CHECK_FALSE(launcher.restart_unit("cam", &err));
      CHECK(err.find("fusion") != std::string::npos);

      REQUIRE(launcher.stop_group("perception", &err));

      for (const auto& st : launcher.status()) {
        CHECK(st.state == Launcher::UnitState::kStopped);
        CHECK(st.manually_stopped);
      }

      CHECK_FALSE(launcher.start_unit("cam", &err));
      CHECK(err.find("fusion") != std::string::npos);

      REQUIRE(launcher.start_group("perception", &err));
      REQUIRE(launcher.restart_group("perception", &err));

      for (const auto& st : launcher.status()) {
        CHECK(st.state == Launcher::UnitState::kRunning);
      }

      launcher.stop();
    }

    SUBCASE("hard_depends_on_enforced_while_after_does_not_block") {
      const std::string toml =
          "[launcher]\nname = \"hard-dep-ctl\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[[module]]\nname = \"cam\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"plugin\"\n"
          "[[module]]\nname = \"det\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"plugin\"\ndepends_on = [\"cam\"]\n"
          "[[module]]\nname = \"logger\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"plugin\"\nafter = [\"cam\"]\n";

      Launcher launcher;
      std::string err;
      REQUIRE(launcher.load_toml(toml, "", &err));
      REQUIRE(launcher.start({}, &err));

      CHECK_FALSE(launcher.stop_unit("cam", &err));
      CHECK(err.find("det") != std::string::npos);

      REQUIRE(launcher.stop_unit("det", &err));
      REQUIRE(launcher.stop_unit("cam", &err));

      CHECK_FALSE(launcher.start_unit("det", &err));
      CHECK(err.find("cam") != std::string::npos);

      REQUIRE(launcher.stop_unit("logger", &err));
      REQUIRE(launcher.start_unit("logger", &err));

      REQUIRE(launcher.start_unit("cam", &err));
      REQUIRE(launcher.start_unit("det", &err));

      launcher.stop();
    }

    SUBCASE("cross_terminal_vlink_rpc_control_wait_ready_and_events") {
      const std::string inst_name = "ctl-inst-" + Uuid::random_hex(6);

      const std::string toml =
          "[launcher]\nname = \"" + inst_name + "\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[[group]]\nname = \"shared_grp\"\n"
          "[[module]]\nname = \"cam\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"process\"\n"
          "[[module]]\nname = \"planner\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"process\"\n"
          "[[module]]\nname = \"g1\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"process\"\ngroup = \"shared_grp\"\n"
          "[[module]]\nname = \"g2\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"process\"\ngroup = \"shared_grp\"\n";

      Launcher server;
      std::string serr;
      REQUIRE(server.load_toml(toml, "", &serr));
      Launcher::Config scfg = server.config();
      scfg.host_bin = launcher_server_bin();
      REQUIRE(server.set_config(scfg, &serr));

      int serve_rc = -1;
      std::thread serve_thread([&server, &serr, &serve_rc]() { serve_rc = server.serve({}, true, &serr); });
      struct ServeJoinGuard final {
        Launcher& srv;
        std::thread& th;
        ~ServeJoinGuard() {
          srv.request_stop();
          if (th.joinable()) {
            th.join();
          }
        }
      } serve_join{server, serve_thread};

      std::string detail;
      std::string err;
      REQUIRE(Launcher::wait_instance_ready(inst_name, "", 8000, &detail, &err));
      CHECK(detail.find("ready") != std::string::npos);

      Launcher::InstanceInfo before;
      REQUIRE(Launcher::query_instance(inst_name, before, &err));
      CHECK(before.running);
      CHECK_FALSE(before.events.empty());

      int64_t cam_pid_before = -1;
      int64_t planner_pid_before = -1;

      for (const auto& st : before.units) {
        if (st.name == "cam") {
          cam_pid_before = st.pid;
        } else if (st.name == "planner") {
          planner_pid_before = st.pid;
        }
      }

      REQUIRE(cam_pid_before > 0);
      REQUIRE(planner_pid_before > 0);
      CHECK(cam_pid_before != planner_pid_before);

      Launcher::ControlResult ctl_res;
      REQUIRE(Launcher::control_instance(inst_name, Launcher::ControlOp::kRestartUnit, "cam", ctl_res, 8000, &err));
      CHECK(ctl_res.ok);

      Launcher::InstanceInfo after;
      REQUIRE(Launcher::query_instance(inst_name, after, &err));
      int64_t cam_pid_after = -1;
      int64_t planner_pid_after = -1;

      for (const auto& st : after.units) {
        if (st.name == "cam") {
          cam_pid_after = st.pid;
        } else if (st.name == "planner") {
          planner_pid_after = st.pid;
        }
      }

      CHECK(cam_pid_after > 0);
      CHECK(cam_pid_after != cam_pid_before);
      CHECK(planner_pid_after == planner_pid_before);

      Launcher::ControlResult coloc_res;
      CHECK_FALSE(Launcher::control_instance(inst_name, Launcher::ControlOp::kStopUnit, "g1", coloc_res, 5000, &err));
      CHECK(coloc_res.code == "COLOCATED_UNIT");
      REQUIRE(coloc_res.affected_units.size() == 2U);
      CHECK(std::find(coloc_res.affected_units.begin(), coloc_res.affected_units.end(), "g2") !=
            coloc_res.affected_units.end());
      CHECK(coloc_res.hint.find("stop-group") != std::string::npos);

      Launcher::ControlResult grp_res;
      REQUIRE(
          Launcher::control_instance(inst_name, Launcher::ControlOp::kStopGroup, "shared_grp", grp_res, 8000, &err));
      CHECK(grp_res.ok);
      REQUIRE(
          Launcher::control_instance(inst_name, Launcher::ControlOp::kStartGroup, "shared_grp", grp_res, 8000, &err));
      CHECK(grp_res.ok);

      REQUIRE(Launcher::stop_instance(inst_name, 5000, &err));
      serve_thread.join();
      CHECK(serve_rc == 0);
    }

    SUBCASE("startup_visibility_request_id_trace_deployment_check_and_dag_diag") {
      {
        const std::string good_toml =
            "[launcher]\nname = \"deploy-ok\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
            "\"]\n"
            "[[module]]\nname = \"m_ok\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\n"
            "[[process]]\nname = \"p_ok\"\n"
#ifdef _WIN32
            "cmd = \"cmd.exe\"\nargs = [\"/C\", \"exit 0\"]\n"
#else
            "cmd = \"/bin/sh\"\nargs = [\"-c\", \"exit 0\"]\ncwd = \"" +
            escape_toml_str(Utils::get_tmp_dir()) + "\"\n"
#endif
            ;

        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(good_toml, "", &err));
        Launcher::Config cfg = l.config();
        cfg.host_bin = launcher_server_bin();
        REQUIRE(l.set_config(cfg, &err));

        std::vector<Launcher::DeploymentCheckItem> items;
        CHECK(l.validate_deployment({}, items, &err));
        CHECK(items.size() >= 3U);

        for (const auto& it : items) {
          CHECK(it.ok);
          CHECK_FALSE(it.resolved_path.empty());
        }

#ifndef _WIN32
        const std::string custom_dir = make_temp_path("deploy_cwd", "");
        struct ScopedRemoveDir final {
          std::string path;
          ~ScopedRemoveDir() {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
          }
        } cleanup_dir{custom_dir};
        std::error_code ec;
        std::filesystem::create_directories(custom_dir, ec);
        REQUIRE_FALSE(ec);
        const std::string script_path = custom_dir + "/worker.sh";

        {
          std::ofstream ofs(script_path);
          ofs << "#!/bin/sh\nexit 0\n";
        }

        REQUIRE(::chmod(script_path.c_str(), 0755) == 0);
        const std::string rel_toml =
            "[launcher]\nname = \"deploy-rel\"\n"
            "[[process]]\nname = \"p_rel\"\ncmd = \"./worker.sh\"\ncwd = \"" +
            escape_toml_str(custom_dir) +
            "\"\n"
            "[[process]]\nname = \"p_env_path\"\ncmd = \"worker.sh\"\n"
            "env = { PATH = \"" +
            escape_toml_str(custom_dir) + "\" }\n";
        Launcher rel_l;
        REQUIRE(rel_l.load_toml(rel_toml, "", &err));
        std::vector<Launcher::DeploymentCheckItem> rel_items;
        CHECK(rel_l.validate_deployment({}, rel_items, &err));
        CHECK(rel_items.size() == 3U);

        for (const auto& it : rel_items) {
          CHECK(it.ok);
        }

        std::filesystem::remove_all(custom_dir, ec);
#endif
      }

      {
        const std::string bad_toml =
            "[launcher]\nname = \"deploy-bad\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
            "\"]\n"
            "[[module]]\nname = \"m_bad\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"NoSuchClass\"\n"
            "[[process]]\nname = \"p_bad\"\ncmd = \"/no/such/vlink_binary_xyz\"\ncwd = \"/no/such/vlink_dir_xyz\"\n";

        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(bad_toml, "", &err));
        std::vector<Launcher::DeploymentCheckItem> items;
        CHECK_FALSE(l.validate_deployment({}, items, &err));
        CHECK_FALSE(err.empty());
        size_t failed_cnt = 0U;

        for (const auto& it : items) {
          if (!it.ok) {
            ++failed_cnt;
          }
        }

        CHECK(failed_cnt == 3U);
      }

      {
        const std::string inst_name = "start-vis-" + Uuid::random_hex(6);

        const std::string toml =
            "[launcher]\nname = \"" + inst_name + "\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
            "\"]\nstop_timeout_ms = 2000\n"
            "[scheduler]\nmode = \"deterministic\"\ntick_ms = 50\n"
            "[[module]]\nname = \"slow_cam\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"plugin\"\ndelay_ms = 800\n"
            "[[module]]\nname = \"planner\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"plugin\"\ndepends_on = [\"slow_cam\"]\n";

        Launcher server;
        std::string serr;
        REQUIRE(server.load_toml(toml, "", &serr));

        int serve_rc = -1;
        std::thread serve_thread([&server, &serr, &serve_rc]() { serve_rc = server.serve({}, true, &serr); });
        struct ServeJoinGuard final {
          Launcher& srv;
          std::thread& th;
          ~ServeJoinGuard() {
            srv.request_stop();
            if (th.joinable()) {
              th.join();
            }
          }
        } serve_join{server, serve_thread};

        bool saw_starting_delay = false;
        DeadlineTimer dl(3000);

        while (!dl.has_expired()) {
          Launcher::InstanceInfo snap;

          if (Launcher::query_instance(inst_name, snap, nullptr) && snap.phase == "starting") {
            for (const auto& st : snap.units) {
              if (st.name == "slow_cam" && st.state == Launcher::UnitState::kStarting &&
                  st.status_text.find("waiting delay") != std::string::npos) {
                saw_starting_delay = true;
                break;
              }
            }

            if (saw_starting_delay) {
              Launcher::ControlResult busy_res;
              CHECK_FALSE(
                  Launcher::control_instance(inst_name, Launcher::ControlOp::kRestartUnit, "planner", busy_res, 2000));
              CHECK(busy_res.code == "STARTING");
              CHECK_FALSE(busy_res.request_id.empty());
              break;
            }
          }

          std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }

        CHECK(saw_starting_delay);

        std::string detail;
        std::string err;
        REQUIRE(Launcher::wait_instance_ready(inst_name, "", 5000, &detail, &err));

        Launcher::ControlResult ctl_res;
        REQUIRE(
            Launcher::control_instance(inst_name, Launcher::ControlOp::kRestartUnit, "planner", ctl_res, 5000, &err));
        CHECK(ctl_res.ok);
        CHECK_FALSE(ctl_res.request_id.empty());

        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        Launcher::InstanceInfo live;
        REQUIRE(Launcher::query_instance(inst_name, live, &err));
        CHECK(live.phase == "running");
        CHECK(live.dag_tasks.size() == 2U);

        bool found_req_event = false;
        const std::string req_tag = "[req=" + ctl_res.request_id + "]";

        for (const auto& ev : live.events) {
          if (ev.event == "control_ok" && ev.detail.find(req_tag) != std::string::npos) {
            found_req_event = true;
            break;
          }
        }

        CHECK(found_req_event);

        bool saw_dag_budget = false;

        for (const auto& d : live.dag_tasks) {
          if (d.name == "slow_cam" && d.budget_ms == 50U) {
            saw_dag_budget = true;
          }
        }

        CHECK(saw_dag_budget);

        REQUIRE(Launcher::stop_instance(inst_name, 5000, &err));
        serve_thread.join();
        CHECK(serve_rc == 0);
      }
    }
  }

  TEST_CASE("vlink_native_ipc_discovery_isolation_and_embedded_proxy_server") {
    SUBCASE("launcher_client_persistent_rpc_pid_lookup_and_zero_discovery_leak") {
      ScopedEnvGuard no_proxy("VLINK_LAUNCHER_PROXY", "0");
      const int dom = 196;
      const std::string inst_name = "rpc-iso-" + Uuid::random_hex(6);
      const std::string toml =
          "[launcher]\nname = \"" + inst_name + "\"\ndomain_id = " + std::to_string(dom) + "\nplugin_dirs = [\"" +
          escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n"
          "[[module]]\nname = \"worker\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"plugin\"\nperiod_ms = 40\n";

      DiscoveryViewer viewer;
      std::mutex disc_mtx;
      bool saw_launcher_internal = false;
      viewer.register_callback([&disc_mtx, &saw_launcher_internal](const std::vector<DiscoveryViewer::Info>& list) {
        for (const auto& info : list) {
          if (info.url.find("launcher/") != std::string::npos) {
            std::lock_guard lock(disc_mtx);
            saw_launcher_internal = true;
          }
        }
      });
      (void)viewer.async_run();

      Launcher server;
      std::string serr;
      REQUIRE(server.load_toml(toml, "", &serr));
      CHECK(server.config().transport.domain_id == dom);
      CHECK(server.config().transport.native_mode);

      int serve_rc = -1;
      std::thread serve_thread([&server, &serr, &serve_rc]() { serve_rc = server.serve({}, true, &serr); });
      struct JoinGuard final {
        Launcher& s;
        std::thread& t;
        ~JoinGuard() {
          s.request_stop();
          if (t.joinable()) {
            t.join();
          }
        }
      } jguard{server, serve_thread};

      Launcher::TransportConfig tcfg;
      tcfg.domain_id = dom;

      LauncherClient client(inst_name, tcfg);
      Launcher::InstanceInfo snap;
      std::string err;
      REQUIRE(wait_for_condition([&client, &snap]() { return client.query(snap, 1000, nullptr) && snap.running; }, 5000,
                                 50));
      CHECK(snap.name == inst_name);
      CHECK(snap.pid == Utils::get_pid());
      CHECK_FALSE(snap.hostname.empty());
      CHECK(snap.unit_count == 1U);
      CHECK(snap.running_count == 1U);
      CHECK_FALSE(snap.proxy_enabled);

      const auto found = Launcher::list_instances(tcfg, 800U);
      bool matched_announce = false;

      for (const auto& inst : found) {
        if (inst.name == inst_name) {
          matched_announce = true;
          CHECK(inst.pid == Utils::get_pid());
          CHECK(inst.unit_count == 1U);
        }
      }

      CHECK(matched_announce);

      LauncherClient pid_client(std::to_string(Utils::get_pid()), tcfg);
      Launcher::InstanceInfo pid_snap;
      REQUIRE(pid_client.query(pid_snap, 2000, &err));
      CHECK(pid_snap.name == inst_name);

      Launcher::ControlResult ctl;
      REQUIRE(client.control(Launcher::ControlOp::kRestartUnit, "worker", ctl, 5000, &err));
      CHECK(ctl.ok);

      REQUIRE(Launcher::stop_instance(inst_name, 5000, &err, tcfg));
      serve_thread.join();
      CHECK(serve_rc == 0);

      viewer.quit(true);
      viewer.wait_for_quit();
      {
        std::lock_guard lock(disc_mtx);
        CHECK_FALSE(saw_launcher_internal);
      }
    }

    SUBCASE("transport_security_toggle_encrypted_default_plain_and_mismatch") {
      const std::string plain_inst = "sec-plain-" + Uuid::random_hex(6);
      constexpr uint16_t dom = 201U;

      Launcher::Config plain_cfg;
      plain_cfg.name = plain_inst;
      plain_cfg.plugin_dirs = {plugin_dir_path()};
      plain_cfg.stop_timeout_ms = 2000U;
      plain_cfg.transport.domain_id = dom;
      plain_cfg.transport.security = false;
      plain_cfg.proxy.enabled = false;

      Launcher::ModuleSpec mod;
      mod.name = "worker";
      mod.lib = "vlink_launcher_test_plugin";
      mod.class_name = "ProbeModule";
      mod.mode = Launcher::UnitMode::kPlugin;
      mod.period_ms = 40U;
      plain_cfg.modules.push_back(mod);

      {
        Launcher server;
        std::string err;
        REQUIRE(server.set_config(plain_cfg, &err));

        int serve_rc = -1;
        std::thread serve_thread([&server, &serve_rc]() { serve_rc = server.serve({}, true, nullptr); });
        struct JoinGuard {
          Launcher& s;
          std::thread& t;
          ~JoinGuard() {
            s.request_stop();
            if (t.joinable()) {
              t.join();
            }
          }
        } jguard{server, serve_thread};

        Launcher::TransportConfig plain_tcfg;
        plain_tcfg.domain_id = dom;
        plain_tcfg.security = false;

        LauncherClient plain_cli(plain_inst, plain_tcfg);
        Launcher::InstanceInfo snap;
        REQUIRE(wait_for_condition(
            [&plain_cli, &snap]() { return plain_cli.query(snap, 1000, nullptr) && snap.running; }, 5000, 50));
        CHECK(snap.name == plain_inst);

        REQUIRE(Launcher::stop_instance(plain_inst, 5000, &err, plain_tcfg));
        serve_thread.join();
        CHECK(serve_rc == 0);
      }

#ifdef VLINK_ENABLE_SECURITY
      const std::string enc_inst = "sec-enc-" + Uuid::random_hex(6);
      Launcher::Config enc_cfg = plain_cfg;
      enc_cfg.name = enc_inst;
      enc_cfg.transport.security = true;
      enc_cfg.transport.security_key = "vlink-launcher-custom-key-2026";

      {
        Launcher server;
        std::string err;
        REQUIRE(server.set_config(enc_cfg, &err));
        CHECK(server.config().transport.security);

        int serve_rc = -1;
        std::thread serve_thread([&server, &serve_rc]() { serve_rc = server.serve({}, true, nullptr); });
        struct JoinGuard {
          Launcher& s;
          std::thread& t;
          ~JoinGuard() {
            s.request_stop();
            if (t.joinable()) {
              t.join();
            }
          }
        } jguard{server, serve_thread};

        Launcher::TransportConfig ok_tcfg;
        ok_tcfg.domain_id = dom;
        ok_tcfg.security = true;
        ok_tcfg.security_key = enc_cfg.transport.security_key;

        LauncherClient ok_cli(enc_inst, ok_tcfg);
        Launcher::InstanceInfo snap;
        REQUIRE(wait_for_condition([&ok_cli, &snap]() { return ok_cli.query(snap, 1000, nullptr) && snap.running; },
                                   5000, 50));
        CHECK(snap.name == enc_inst);

        Launcher::TransportConfig wrong_key_tcfg = ok_tcfg;
        wrong_key_tcfg.security_key = "wrong-key-must-fail";
        Launcher::InstanceInfo bad_snap;
        LauncherClient wrong_key_cli(enc_inst, wrong_key_tcfg);
        CHECK_FALSE(wrong_key_cli.query(bad_snap, 600, nullptr));

        Launcher::TransportConfig plain_tcfg;
        plain_tcfg.domain_id = dom;
        plain_tcfg.security = false;
        LauncherClient plain_cli(enc_inst, plain_tcfg);
        CHECK_FALSE(plain_cli.query(bad_snap, 600, nullptr));

        REQUIRE(Launcher::stop_instance(enc_inst, 5000, &err, ok_tcfg));
        serve_thread.join();
        CHECK(serve_rc == 0);
      }
#endif
    }

#ifdef VLINK_ENABLE_PROXY
    SUBCASE("embedded_proxy_server_enabled_by_default_accepts_live_proxy_api_and_no_proxy_disables") {
      const std::string manifest_path = make_temp_path("emb_proxy", ".toml");
      ScopedRemoveFile cleanup_m(manifest_path);
      const std::string inst_name = "emb-proxy-" + Uuid::random_hex(6);

      {
        std::ofstream ofs(manifest_path);
        ofs << "[launcher]\nname = \"" << inst_name << "\"\ndomain_id = 199\n"
            << "plugin_dirs = [\"" << escape_toml_str(plugin_dir_path()) << "\"]\nstop_timeout_ms = 2000\n"
            << "[proxy]\ndomain_id = 200\nnative_mode = true\n"
            << "[[module]]\nname = \"svc\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            << "mode = \"plugin\"\nperiod_ms = 50\n";
      }

      Launcher check_cfg;
      std::string err;
      REQUIRE(check_cfg.load_file(manifest_path, &err));
      CHECK(check_cfg.config().proxy.enabled);
      CHECK(check_cfg.config().proxy.domain_id == 200);
      CHECK_FALSE(check_cfg.config().proxy.use_iox);

      Process bg;
      struct ProcKillGuard final {
        Process& p;
        ~ProcKillGuard() {
          p.kill();
          p.close(true);
        }
      } bg_guard{bg};
      bg.set_inherit_environment(true);
      bg.set_environment({{"VLINK_LAUNCHER_PROXY", "1"}});
      bg.set_process_mode(Process::kForwardedMode);
      bg.start(launcher_server_bin(), {"run", manifest_path});
      REQUIRE(bg.wait_for_started(3000));

      Launcher::TransportConfig tcfg;
      tcfg.domain_id = 199;
      Launcher::InstanceInfo info;
      REQUIRE(wait_for_condition(
          [&inst_name, &info, &tcfg]() {
            return Launcher::query_instance(inst_name, info, nullptr, tcfg) && info.running;
          },
          6000, 50));
      CHECK(info.proxy_enabled);
      CHECK_FALSE(info.proxy_use_iox);

      ProxyAPI::Config api_cfg;
      api_cfg.domain_id = 200;
      api_cfg.native = true;
      ProxyAPI api(api_cfg);
      (void)api.async_run();
      const bool connected = wait_for_condition([&api]() { return api.is_connected(); }, 5000, 40);
      api.quit(true);
      api.wait_for_quit();
      CHECK(connected);

      CHECK(Launcher::stop_instance(inst_name, 5000, &err, tcfg));
      CHECK(bg.wait_for_finished(5000));
      CHECK(bg.get_exit_code() == 0);

      Process bg_off;
      ProcKillGuard bg_off_guard{bg_off};
      bg_off.set_inherit_environment(true);
      bg_off.set_process_mode(Process::kForwardedMode);
      bg_off.start(launcher_server_bin(), {"run", "--no-proxy", manifest_path});
      REQUIRE(bg_off.wait_for_started(3000));

      Launcher::InstanceInfo info_off;
      REQUIRE(wait_for_condition(
          [&inst_name, &info_off, &tcfg]() {
            return Launcher::query_instance(inst_name, info_off, nullptr, tcfg) && info_off.running;
          },
          6000, 50));
      CHECK_FALSE(info_off.proxy_enabled);

      CHECK(Launcher::stop_instance(inst_name, 5000, &err, tcfg));
      CHECK(bg_off.wait_for_finished(5000));
      CHECK(bg_off.get_exit_code() == 0);
    }
#endif

    SUBCASE("url_prefix_validation_shm_and_custom_namespace_isolation") {
      // 1. Validate shm://, shm2://, custom path prefix, and reject query/bad scheme.
      {
        Launcher l;
        std::string err;
        CHECK(
            l.load_toml("[launcher]\nname = \"p-shm\"\nurl_prefix = \"shm://robot_alpha/\"\n"
                        "[[module]]\nname = \"m\"\nlib = \"x\"\n",
                        "", &err));
        CHECK(l.config().transport.url_prefix == "shm://robot_alpha/");
        CHECK(
            l.load_toml("[launcher]\nname = \"p-shm2\"\nurl_prefix = \"shm2://\"\n"
                        "[[module]]\nname = \"m\"\nlib = \"x\"\n",
                        "", &err));
        CHECK_FALSE(
            l.load_toml("[launcher]\nname = \"p-bad\"\nurl_prefix = \"http://bad\"\n"
                        "[[module]]\nname = \"m\"\nlib = \"x\"\n",
                        "", &err));
        CHECK_FALSE(
            l.load_toml("[launcher]\nname = \"p-query\"\nurl_prefix = \"shm://a?qos=best\"\n"
                        "[[module]]\nname = \"m\"\nlib = \"x\"\n",
                        "", &err));
      }

      // 1b. Full [proxy] and [proxy.bridge] TOML parsing and validation bounds.
      {
        const std::string full_proxy_toml =
            "[launcher]\nname = \"proxy-full\"\n"
            "[proxy]\n"
            "enabled = true\nasync = true\nreliable = true\nenable_tcp = true\ndirect = false\n"
            "native_mode = true\ndomain_id = 23\nbuf_size = 4194304\nmtu_size = 65000\nmax_packet_size = 8.5\n"
            "security_key = \"pk\"\nallow_ip = \"127.0.0.1\"\npeer_ip = \"127.0.0.1\"\ndds_impl = \"ddsc\"\n"
            "use_iox = false\niox_monitoring = false\niox_strategy = 2\niox_config = \"${this_dir}/roudi.toml\"\n"
            "runnable_version_major = 2\nrunnable_version_minor = 1\nrunnable_prefix = \"libext_\"\n"
            "runnable_list = [\"r1\", \"r2\"]\nbridge_filter = \"shm://\"\nbridge_subscribe = true\n"
            "callback_mode = true\n"
            "[proxy.bridge]\n"
            "domain_id = 44\ndds_impl = \"dds\"\nsecurity_key = \"bk\"\nnative_mode = true\n"
            "reliable = true\nenable_tcp = true\nmatch_version = false\nallow_ip = \"127.0.0.1\"\n"
            "peer_ip = \"10.0.0.2\"\nbuf_size = 1048576\nmtu_size = 1400\n"
            "[[module]]\nname = \"m\"\nlib = \"x\"\n";
        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(full_proxy_toml, "/tmp/demo", &err));
        const auto& pc = l.config().proxy;
        CHECK(pc.async);
        CHECK(pc.reliable);
        CHECK(pc.enable_tcp);
        CHECK(pc.domain_id == 23);
        CHECK(pc.buf_size == 4194304U);
        CHECK(pc.mtu_size == 65000U);
        CHECK(pc.max_packet_size == doctest::Approx(8.5));
        CHECK(pc.dds_impl == "ddsc");
        CHECK_FALSE(pc.iox_monitoring);
        CHECK(pc.iox_strategy == 2);
        CHECK(pc.iox_config == "/tmp/demo/roudi.toml");
        CHECK(pc.runnable_version_major == 2U);
        CHECK(pc.runnable_version_minor == 1U);
        CHECK(pc.runnable_prefix == "libext_");
        REQUIRE(pc.runnable_list.size() == 2U);
        CHECK(pc.runnable_list[0] == "r1");
        CHECK(pc.bridge_filter == "shm://");
        CHECK(pc.bridge_subscribe);
        CHECK(pc.callback_mode);
        REQUIRE(pc.bridge.has_value());
        CHECK(pc.bridge->domain_id == 44);
        CHECK(pc.bridge->dds_impl == "dds");
        CHECK(pc.bridge->security_key == "bk");
        CHECK(pc.bridge->native_mode);
        CHECK(pc.bridge->reliable);
        CHECK(pc.bridge->enable_tcp);
        CHECK_FALSE(pc.bridge->match_version);
        CHECK(pc.bridge->peer_ip == "10.0.0.2");
        CHECK(pc.bridge->buf_size == 1048576);
        CHECK(pc.bridge->mtu_size == 1400);

        CHECK_FALSE(
            l.load_toml("[launcher]\nname = \"p-bad-br\"\n[proxy.bridge]\ndomain_id = 999\n"
                        "[[module]]\nname = \"m\"\nlib = \"x\"\n",
                        "", &err));
        CHECK_FALSE(
            l.load_toml("[launcher]\nname = \"p-bad-bdds\"\n[proxy.bridge]\ndds_impl = \"zenoh\"\n"
                        "[[module]]\nname = \"m\"\nlib = \"x\"\n",
                        "", &err));
      }

#ifdef VLINK_TEST_SUPPORT_SHM2
      // 2. Live shm2:// with custom namespace prefix (zero DDS QoS query) & cross-prefix isolation.
      {
        const std::string inst_name = "shm2-pfx-" + Uuid::random_hex(6);
        const std::string pfx_a = "shm2://ut_" + Uuid::random_hex(4) + "/";
        const std::string pfx_b = "shm2://ut_" + Uuid::random_hex(4) + "/";

        Launcher::Config cfg;
        cfg.name = inst_name;
        cfg.plugin_dirs = {plugin_dir_path()};
        cfg.stop_timeout_ms = 2000U;
        cfg.transport.url_prefix = pfx_a;
        cfg.transport.domain_id = 11;
        cfg.transport.security = false;
        cfg.proxy.enabled = false;
        Launcher::ModuleSpec m;
        m.name = "w";
        m.lib = "vlink_launcher_test_plugin";
        m.class_name = "ProbeModule";
        m.mode = Launcher::UnitMode::kPlugin;
        cfg.modules.push_back(m);

        Launcher srv;
        std::string err;
        REQUIRE(srv.set_config(cfg, &err));
        int serve_rc = -1;
        std::thread sth([&srv, &serve_rc]() { serve_rc = srv.serve({}, true, nullptr); });
        struct JoinGuard final {
          Launcher& s;
          std::thread& t;
          ~JoinGuard() {
            s.request_stop();
            if (t.joinable()) {
              t.join();
            }
          }
        } jg{srv, sth};

        Launcher::TransportConfig ta;
        ta.url_prefix = pfx_a;
        ta.domain_id = 11;
        ta.security = false;

        LauncherClient cli_a(inst_name, ta);
        Launcher::InstanceInfo snap;
        REQUIRE(wait_for_condition([&cli_a, &snap]() { return cli_a.query(snap, 1000, nullptr) && snap.running; }, 5000,
                                   40));
        CHECK(snap.name == inst_name);

        Launcher::TransportConfig tb = ta;
        tb.url_prefix = pfx_b;
        LauncherClient cli_b(inst_name, tb);
        Launcher::InstanceInfo bad_snap;
        CHECK_FALSE(cli_b.query(bad_snap, 400, nullptr));

        Launcher::ControlResult ctl_res;
        REQUIRE(cli_a.control(Launcher::ControlOp::kRestartUnit, "w", ctl_res, 5000, &err));
        CHECK(ctl_res.ok);
        CHECK(ctl_res.code == "OK");

        REQUIRE(Launcher::stop_instance(inst_name, 5000, &err, ta));
        sth.join();
        CHECK(serve_rc == 0);
      }

      // Explicit full channel URL overrides (announce_url / status_url / control_url / notify_url) end-to-end.
      {
        const std::string tag = Uuid::random_hex(5);
        const std::string inst_name = "full-url-" + tag;
        const std::string ann_u = "shm2://ut_ann_" + tag + "/v1?domain=12";
        const std::string st_u = "shm2://ut_st_" + tag + "/v1?domain=12";
        const std::string ctl_u = "shm2://ut_ctl_" + tag + "/v1?domain=12";
        const std::string ntf_u = "shm2://ut_ntf_" + tag + "/v1?domain=12";

        const std::string toml =
            "[launcher]\nname = \"" + inst_name + "\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
            "\"]\nstop_timeout_ms = 2000\nsecurity = false\n"
            "announce_url = \"" +
            ann_u + "\"\nstatus_url = \"" + st_u + "\"\ncontrol_url = \"" + ctl_u + "\"\nnotify_url = \"" + ntf_u +
            "\"\n[proxy]\nenabled = false\n"
            "[[module]]\nname = \"w\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"plugin\"\n";
        Launcher srv;
        std::string err;
        REQUIRE(srv.load_toml(toml, "", &err));
        CHECK(srv.config().transport.announce_url == ann_u);
        CHECK(srv.config().transport.status_url == st_u);
        CHECK(srv.config().transport.control_url == ctl_u);
        CHECK(srv.config().transport.notify_url == ntf_u);

        int serve_rc = -1;
        std::thread sth([&srv, &serve_rc]() { serve_rc = srv.serve({}, true, nullptr); });
        struct JoinGuard final {
          Launcher& s;
          std::thread& t;
          ~JoinGuard() {
            s.request_stop();
            if (t.joinable()) {
              t.join();
            }
          }
        } jg{srv, sth};

        Launcher::TransportConfig tc;
        tc.announce_url = ann_u;
        tc.status_url = st_u;
        tc.control_url = ctl_u;
        tc.notify_url = ntf_u;
        tc.security = false;

        LauncherClient cli(inst_name, tc);
        Launcher::InstanceInfo snap;
        REQUIRE(
            wait_for_condition([&cli, &snap]() { return cli.query(snap, 1000, nullptr) && snap.running; }, 5000, 40));
        CHECK(snap.name == inst_name);

        Launcher::ControlResult cres;
        REQUIRE(cli.control(Launcher::ControlOp::kRestartUnit, "w", cres, 5000, &err));
        CHECK(cres.ok);

        REQUIRE(Launcher::stop_instance(inst_name, 5000, &err, tc));
        sth.join();
        CHECK(serve_rc == 0);

        // Reject malformed or overlong full URL overrides.
        Launcher bad_l;
        CHECK_FALSE(
            bad_l.load_toml("[launcher]\nname = \"bad-full\"\nstatus_url = \"not-a-url\"\n"
                            "[[module]]\nname = \"m\"\nlib = \"x\"\nclass = \"C\"\n",
                            "", &err));
        CHECK_FALSE(
            bad_l.load_toml("[launcher]\nname = \"bad-scheme\"\ncontrol_url = \"http://a/b\"\n"
                            "[[module]]\nname = \"m\"\nlib = \"x\"\nclass = \"C\"\n",
                            "", &err));
      }
#endif

      // Reject port in prefix, overlong prefix/name, native intra with process unit, and invalid proxy combinations.
      {
        Launcher l;
        std::string err;
        CHECK_FALSE(
            l.load_toml("[launcher]\nname = \"bad-port\"\nurl_prefix = \"dds://robot:1/\"\n"
                        "[[module]]\nname = \"m1\"\nlib = \"x\"\nclass = \"C\"\n",
                        "", &err));
        CHECK_FALSE(err.empty());

        const std::string long_prefix = "dds://" + std::string(110, 'a') + "/";
        CHECK_FALSE(l.load_toml("[launcher]\nname = \"long-pfx\"\nurl_prefix = \"" + long_prefix +
                                    "\"\n[[module]]\nname = \"m1\"\nlib = \"x\"\nclass = \"C\"\n",
                                "", &err));

        CHECK_FALSE(
            l.load_toml("[launcher]\nname = \"intra-proc\"\nurl_prefix = \"intra://\"\n"
                        "[[process]]\nname = \"p1\"\ncmd = \"/bin/true\"\n",
                        "", &err));

        CHECK(
            l.load_toml("[launcher]\nname = \"intra-plug\"\nurl_prefix = \"intra://\"\n"
                        "[proxy]\nenabled = false\n"
                        "[[module]]\nname = \"m1\"\nlib = \"x\"\nclass = \"C\"\nmode = \"plugin\"\n",
                        "", &err));

        CHECK_FALSE(
            l.load_toml("[launcher]\nname = \"bad-proxy-direct-bridge\"\n"
                        "[proxy]\nenabled = true\ndirect = true\ndomain_id = 0\n"
                        "[proxy.bridge]\ndomain_id = 1\n"
                        "[[module]]\nname = \"m1\"\nlib = \"x\"\nclass = \"C\"\n",
                        "", &err));

        CHECK_FALSE(
            l.load_toml("[launcher]\nname = \"bad-proxy-same-dom\"\n"
                        "[proxy]\nenabled = true\ndomain_id = 7\n"
                        "[proxy.bridge]\ndomain_id = 7\n"
                        "[[module]]\nname = \"m1\"\nlib = \"x\"\nclass = \"C\"\n",
                        "", &err));

        Launcher::TransportConfig bad_tr;
        bad_tr.url_prefix = "bogus://";
        LauncherClient bad_cli("inst", bad_tr);
        Launcher::InstanceInfo dummy;
        std::string cli_err;
        CHECK_FALSE(bad_cli.query(dummy, 300, &cli_err));
        CHECK_FALSE(cli_err.empty());
      }

      // MultiLoop: worker B cancelling a timer running on worker A must wait for worker A to finish.
      {
        LauncherScheduler::Config scfg;
        scfg.name = "multi-cancel-wait";
        scfg.mode = LauncherScheduler::Mode::kMulti;
        scfg.threads = 2U;
        LauncherScheduler sched(scfg);
        REQUIRE(sched.start());

        std::atomic<bool> in_cb{false};
        std::atomic<bool> cb_finished{false};
        std::atomic<bool> cancel_saw_finished{false};
        std::atomic<bool> cancel_done{false};

        const auto tid = sched.post_delayed(
            10U,
            [&in_cb, &cb_finished]() {
              in_cb.store(true, std::memory_order_release);
              std::this_thread::sleep_for(std::chrono::milliseconds(80));
              cb_finished.store(true, std::memory_order_release);
            },
            MessageLoop::kNormalPriority, LauncherScheduler::TimerBackend::kWheel);
        REQUIRE(tid > 0);
        REQUIRE(wait_for_condition([&in_cb]() { return in_cb.load(std::memory_order_acquire); }, 2000, 5));

        REQUIRE(sched.post([&sched, tid, &cb_finished, &cancel_saw_finished, &cancel_done]() {
          const bool ok = sched.cancel_timer(tid);
          cancel_saw_finished.store(ok && cb_finished.load(std::memory_order_acquire), std::memory_order_release);
          cancel_done.store(true, std::memory_order_release);
        }));

        REQUIRE(wait_for_condition([&cancel_done]() { return cancel_done.load(std::memory_order_acquire); }, 3000, 10));
        CHECK(cancel_saw_finished.load(std::memory_order_acquire));
        sched.stop();
      }
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "fault_injection_zero_timeouts_restart_orphan_and_host_stdin") {
    SUBCASE("zero_start_timeout_inheritance_and_bounded_failure") {
#ifndef _WIN32
      // 1. Unit start_timeout_ms=0 inherits positive global start_timeout_ms=3000 -> succeeds.
      {
        const std::string toml =
            "[launcher]\nname = \"zero-inherit-ok\"\nstart_timeout_ms = 3000\nstop_timeout_ms = 2000\n"
            "[proxy]\nenabled = false\n"
            "[[process]]\nname = \"p_ok\"\ncmd = \"/bin/sh\"\nargs = [\"-c\", \"sleep 5\"]\nstart_timeout_ms = 0\n";
        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        REQUIRE(l.start({}, &err));
        const auto st = find_unit_status(l, "p_ok");
        REQUIRE(st.has_value());
        CHECK(st->state == Launcher::UnitState::kRunning);
        l.stop();
      }

      // 2. Global start_timeout_ms=0 with notify_ready=true raw process -> bounded fast failure + PID cleanup.
      {
        const std::string toml =
            "[launcher]\nname = \"zero-global-raw\"\nstart_timeout_ms = 0\nstop_timeout_ms = 2000\n"
            "[proxy]\nenabled = false\n"
            "[[process]]\nname = \"never_ready\"\ncmd = \"/bin/sh\"\nargs = [\"-c\", \"sleep 10\"]\n"
            "notify_ready = true\n";
        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        ElapsedTimer elapsed;
        elapsed.start();
        CHECK_FALSE(l.start({}, &err));
        CHECK(elapsed.get() < 2500);
        CHECK_FALSE(err.empty());
        CHECK_FALSE(l.is_running());
        l.stop();
      }

      // 3. Global start_timeout_ms=0 with managed host -> bounded failure + rollback.
      {
        const std::string toml =
            "[launcher]\nname = \"zero-global-host\"\nstart_timeout_ms = 0\nstop_timeout_ms = 2000\n"
            "plugin_dirs = [\"" +
            escape_toml_str(plugin_dir_path()) +
            "\"]\n[proxy]\nenabled = false\n"
            "[[module]]\nname = \"h_slow\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\n";
        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        Launcher::Config cfg = l.config();
        cfg.host_bin = launcher_server_bin();
        REQUIRE(l.set_config(cfg, &err));
        ElapsedTimer elapsed;
        elapsed.start();
        CHECK_FALSE(l.start({}, &err));
        CHECK(elapsed.get() < 2500);
        CHECK_FALSE(l.is_running());
        l.stop();
      }
#endif
    }

    SUBCASE("zero_restart_delay_sigkill_recovery_and_exhaustion_required_vs_optional") {
#ifndef _WIN32
      // A. Required=true: 2-member managed host + healthy sibling -> 1st SIGKILL recovers with backoff 0ms,
      //    2nd SIGKILL exhausts max_restarts=1 -> wait() returns 1 and shuts down sibling.
      {
        const std::string toml =
            "[launcher]\nname = \"zero-backoff-req\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
            "\"]\nstop_timeout_ms = 2000\n[proxy]\nenabled = false\n"
            "[[group]]\nname = \"perc\"\nrestart = \"on_failure\"\nrestart_delay_ms = 0\nmax_restarts = 1\n"
            "required = true\n"
            "[[module]]\nname = \"h1\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\ngroup = \"perc\"\n"
            "[[module]]\nname = \"h2\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\ngroup = \"perc\"\n"
            "[[process]]\nname = \"sibling\"\ncmd = \"/bin/sh\"\nargs = [\"-c\", \"sleep 30\"]\n";

        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        Launcher::Config cfg = l.config();
        cfg.host_bin = launcher_server_bin();
        REQUIRE(l.set_config(cfg, &err));
        REQUIRE(l.start({}, &err));

        int wait_rc = -1;
        std::thread wt([&l, &wait_rc]() { wait_rc = l.wait(); });
        struct JoinGuard final {
          Launcher& srv;
          std::thread& th;
          ~JoinGuard() {
            srv.request_stop();
            if (th.joinable()) {
              th.join();
            }
          }
        } jg{l, wt};

        const auto st0 = find_unit_status(l, "h1");
        REQUIRE(st0.has_value());
        const int64_t pid0 = st0->pid;
        REQUIRE(pid0 > 0);

        REQUIRE(::kill(static_cast<pid_t>(pid0), SIGKILL) == 0);

        int64_t pid1 = -1;
        const bool recovered = wait_for_condition(
            [&l, pid0, &pid1]() {
              const auto s1 = find_unit_status(l, "h1");
              const auto s2 = find_unit_status(l, "h2");
              if (s1 && s2 && s1->state == Launcher::UnitState::kRunning &&
                  s2->state == Launcher::UnitState::kRunning && s1->pid > 0 && s1->pid != pid0 && s1->pid == s2->pid &&
                  s1->restart_count == 1U) {
                pid1 = s1->pid;
                return true;
              }
              return false;
            },
            6000, 30);
        REQUIRE(recovered);

        bool saw_zero_backoff = false;
        for (const auto& ev : l.events(64U)) {
          if (ev.event == "restart_scheduled" && ev.detail.find("backoff 0ms") != std::string::npos) {
            saw_zero_backoff = true;
            break;
          }
        }
        CHECK(saw_zero_backoff);

        REQUIRE(::kill(static_cast<pid_t>(pid1), SIGKILL) == 0);
        wt.join();
        CHECK(wait_rc == 1);
        CHECK_FALSE(l.is_running());
      }

      // B. Required=false raw process with restart_delay_ms=0, max_restarts=1 -> exhaustion keeps healthy sibling up.
      {
        const std::string toml =
            "[launcher]\nname = \"zero-backoff-opt\"\nstop_timeout_ms = 2000\n[proxy]\nenabled = false\n"
            "[[process]]\nname = \"opt_worker\"\ncmd = \"/bin/sh\"\nargs = [\"-c\", \"sleep 30\"]\n"
            "restart = \"on_failure\"\nrestart_delay_ms = 0\nmax_restarts = 1\nrequired = false\n"
            "[[process]]\nname = \"healthy\"\ncmd = \"/bin/sh\"\nargs = [\"-c\", \"sleep 30\"]\n";

        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        REQUIRE(l.start({}, &err));

        int wait_rc = -1;
        std::thread wt([&l, &wait_rc]() { wait_rc = l.wait(); });
        struct JoinGuard final {
          Launcher& srv;
          std::thread& th;
          ~JoinGuard() {
            srv.request_stop();
            if (th.joinable()) {
              th.join();
            }
          }
        } jg{l, wt};

        const auto st0 = find_unit_status(l, "opt_worker");
        REQUIRE(st0.has_value());
        const int64_t pid0 = st0->pid;
        REQUIRE(pid0 > 0);
        REQUIRE(::kill(static_cast<pid_t>(pid0), SIGKILL) == 0);

        int64_t pid1 = -1;
        REQUIRE(wait_for_condition(
            [&l, pid0, &pid1]() {
              const auto s = find_unit_status(l, "opt_worker");
              if (s && s->state == Launcher::UnitState::kRunning && s->pid > 0 && s->pid != pid0 &&
                  s->restart_count == 1U) {
                pid1 = s->pid;
                return true;
              }
              return false;
            },
            5000, 30));

        REQUIRE(::kill(static_cast<pid_t>(pid1), SIGKILL) == 0);
        REQUIRE(wait_for_condition(
            [&l]() {
              const auto s = find_unit_status(l, "opt_worker");
              return s && s->state == Launcher::UnitState::kFailed;
            },
            4000, 30));

        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        const auto h = find_unit_status(l, "healthy");
        REQUIRE(h.has_value());
        CHECK(h->state == Launcher::UnitState::kRunning);
        CHECK(l.is_running());

        l.request_stop();
        wt.join();
        CHECK(wait_rc == 0);
      }
#endif
    }

    SUBCASE("scheduler_zero_delay_timers_cycle_vs_missing_dep_and_loop_thread_coro_step") {
      // 1. has_cycle() false on missing dependency vs true on real cycle.
      {
        LauncherScheduler::Config scfg;
        scfg.name = "dag-missing-vs-cycle";
        scfg.mode = LauncherScheduler::Mode::kDeterministic;
        LauncherScheduler sched(scfg);
        REQUIRE(sched.add_task("a", []() {}, {"missing_dep"}));
        std::string err;
        CHECK_FALSE(sched.validate_graph(&err));
        CHECK_FALSE(sched.has_cycle());

        LauncherScheduler cyc(scfg);
        REQUIRE(cyc.add_task("x", []() {}, {"y"}));
        REQUIRE(cyc.add_task("y", []() {}, {"x"}));
        CHECK_FALSE(cyc.validate_graph(&err));
        CHECK(cyc.has_cycle());
      }

      // 2. add_timer(0) one-shot and repeat on both kEvent and kWheel.
      for (const auto backend : {LauncherScheduler::TimerBackend::kEvent, LauncherScheduler::TimerBackend::kWheel}) {
        LauncherScheduler::Config scfg;
        scfg.name = "zero-timer-test";
        scfg.mode = LauncherScheduler::Mode::kSingle;
        LauncherScheduler sched(scfg);
        REQUIRE(sched.start());

        std::atomic<int> oneshot_hits{0};
        const auto tid_once = sched.add_timer(
            0U, [&oneshot_hits]() { oneshot_hits.fetch_add(1, std::memory_order_relaxed); }, false,
            MessageLoop::kNoPriority, backend);
        CHECK(tid_once > 0);
        REQUIRE(wait_for_condition([&oneshot_hits]() { return oneshot_hits.load(std::memory_order_relaxed) == 1; },
                                   2000, 10));
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        CHECK(oneshot_hits.load(std::memory_order_relaxed) == 1);

        std::atomic<int> repeat_hits{0};
        const auto tid_rep = sched.add_timer(
            0U, [&repeat_hits]() { repeat_hits.fetch_add(1, std::memory_order_relaxed); }, true,
            MessageLoop::kNoPriority, backend);
        CHECK(tid_rep > 0);
        REQUIRE(wait_for_condition([&repeat_hits]() { return repeat_hits.load(std::memory_order_relaxed) >= 2; }, 2000,
                                   10));
        CHECK(sched.cancel_timer(tid_rep));
        const int after_cancel = repeat_hits.load(std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        CHECK(repeat_hits.load(std::memory_order_relaxed) == after_cancel);

        sched.stop();
      }

      // 3. kWheel one-shot cancel: before expiry, queued-after-expiry (while loop blocked), and inside callback.
      {
        LauncherScheduler::Config scfg;
        scfg.name = "wheel-cancel-tri";
        scfg.mode = LauncherScheduler::Mode::kSingle;
        LauncherScheduler sched(scfg);
        REQUIRE(sched.start());

        std::atomic<int> pre_hits{0};
        const auto pre_id = sched.add_timer(
            500U, [&pre_hits]() { pre_hits.fetch_add(1, std::memory_order_relaxed); }, false, MessageLoop::kNoPriority,
            LauncherScheduler::TimerBackend::kWheel);
        CHECK(sched.cancel_timer(pre_id));

        std::atomic<bool> blocker_entered{false};
        std::atomic<bool> release_blocker{false};
        REQUIRE(sched.post([&blocker_entered, &release_blocker]() {
          blocker_entered.store(true, std::memory_order_release);
          DeadlineTimer dl(2000);
          while (!release_blocker.load(std::memory_order_acquire) && !dl.has_expired()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
          }
        }));
        REQUIRE(wait_for_condition([&blocker_entered]() { return blocker_entered.load(std::memory_order_acquire); },
                                   1000, 5));

        std::atomic<int> queued_hits{0};
        const auto queued_id = sched.add_timer(
            15U, [&queued_hits]() { queued_hits.fetch_add(1, std::memory_order_relaxed); }, false,
            MessageLoop::kNoPriority, LauncherScheduler::TimerBackend::kWheel);
        REQUIRE(wait_for_condition([&sched]() { return sched.pending_tasks() > 0U; }, 1000, 10));
        CHECK(sched.cancel_timer(queued_id));
        release_blocker.store(true, std::memory_order_release);
        CHECK(sched.wait_for_idle(2000));
        CHECK(queued_hits.load(std::memory_order_relaxed) == 0);
        CHECK(pre_hits.load(std::memory_order_relaxed) == 0);

        sched.stop();
      }

#ifdef VLINK_ENABLE_COROUTINE
      // 4. Calling sync step() on loop thread with mixed coroutine DAG returns false without running sync prefix.
      {
        LauncherScheduler::Config scfg;
        scfg.name = "loop-thread-coro-reject";
        scfg.mode = LauncherScheduler::Mode::kDeterministic;
        LauncherScheduler sched(scfg);
        std::atomic<int> sync_runs{0};
        std::atomic<int> coro_runs{0};
        REQUIRE(sched.add_task("sync_first", [&sync_runs]() { sync_runs.fetch_add(1, std::memory_order_relaxed); }));
        REQUIRE(sched.add_co_task("coro_second",
                                  [&sched, &coro_runs]() -> Co::Task<void> {
                                    co_await Co::yield(sched.loop());
                                    coro_runs.fetch_add(1, std::memory_order_relaxed);
                                  },
                                  {"sync_first"}));
        REQUIRE(sched.start());

        auto fut = sched.loop().invoke_task([&sched]() -> bool { return sched.step(); });
        CHECK_FALSE(fut.get());
        CHECK(sync_runs.load(std::memory_order_relaxed) == 0);
        CHECK(coro_runs.load(std::memory_order_relaxed) == 0);

        // External step() / co_step() succeeds afterwards.
        CHECK(sched.step());
        CHECK(sync_runs.load(std::memory_order_relaxed) == 1);
        CHECK(coro_runs.load(std::memory_order_relaxed) == 1);
        sched.stop();
      }
#endif
    }

    SUBCASE("orphaned_plugin_preserves_second_library_reload_and_sibling_start") {
      const std::string toml =
          "[launcher]\nname = \"orphan-lib-iso\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 80\n[proxy]\nenabled = false\n"
          "[scheduler]\nmode = \"multi\"\nthreads = 2\n"
          "[[module]]\nname = \"stuck\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"plugin\"\nparams = { stop_delay_ms = 600 }\n"
          "[[module]]\nname = \"healthy_other_lib\"\nlib = \"vlink_launcher_test_single_plugin\"\n"
          "mode = \"plugin\"\n";

      Launcher l;
      std::string err;
      REQUIRE(l.load_toml(toml, "", &err));
      REQUIRE(l.start({}, &err));

      // Force stuck to become orphaned via hot restart_unit timeout.
      CHECK_FALSE(l.restart_unit("stuck", &err));
      const auto stuck_st = find_unit_status(l, "stuck");
      REQUIRE(stuck_st.has_value());
      CHECK(stuck_st->state == Launcher::UnitState::kFailed);

      // Healthy module in second library can still stop & restart cleanly while first library is pinned.
      REQUIRE(l.stop_unit("healthy_other_lib", &err));
      REQUIRE(l.start_unit("healthy_other_lib", &err));

      // Full stop() + second start() still reloads second library cleanly without pinning pollution.
      l.stop();
      std::this_thread::sleep_for(std::chrono::milliseconds(650));

      const std::string toml2 =
          "[launcher]\nname = \"orphan-lib-iso-2\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 1000\n[proxy]\nenabled = false\n"
          "[[module]]\nname = \"healthy_other_lib\"\nlib = \"vlink_launcher_test_single_plugin\"\n"
          "mode = \"plugin\"\n";
      REQUIRE(l.load_toml(toml2, "", &err));
      REQUIRE(l.start({}, &err));
      const auto st2 = find_unit_status(l, "healthy_other_lib");
      REQUIRE(st2.has_value());
      CHECK(st2->state == Launcher::UnitState::kRunning);
      l.stop();
    }

    SUBCASE("cross_container_hot_group_restart_respects_container_order_and_external_deps") {
#ifndef _WIN32
      const std::string trace_file = make_temp_path("xcont_grp", ".log");
      ScopedRemoveFile cleanup_trace(trace_file);
      const std::string esc_trace = escape_toml_str(trace_file);

      // Declare members in REVERSE dependency order to verify container_order sorting:
      // P (raw) <- H1, H2 (shared host) <- Q (plugin) <- ext_down (external hard dependent).
      const std::string toml =
          "[launcher]\nname = \"xcont-grp\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
          "\"]\nstop_timeout_ms = 2000\n[proxy]\nenabled = false\n"
          "[[group]]\nname = \"pipe\"\n"
          "[[module]]\nname = \"Q\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"plugin\"\ngroup = \"pipe\"\ndepends_on = [\"H2\"]\nparams = { trace_file = \"" +
          esc_trace +
          "\" }\n"
          "[[module]]\nname = \"H2\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"process\"\ngroup = \"pipe\"\ndepends_on = [\"H1\"]\nparams = { trace_file = \"" +
          esc_trace +
          "\" }\n"
          "[[module]]\nname = \"H1\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"process\"\ngroup = \"pipe\"\ndepends_on = [\"P\"]\nparams = { trace_file = \"" +
          esc_trace +
          "\" }\n"
          "[[process]]\nname = \"P\"\ncmd = \"/bin/sh\"\nargs = [\"-c\", \"sleep 30\"]\ngroup = \"pipe\"\n"
          "[[module]]\nname = \"ext_down\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          "mode = \"plugin\"\ndepends_on = [\"Q\"]\n";

      Launcher l;
      std::string err;
      REQUIRE(l.load_toml(toml, "", &err));
      Launcher::Config cfg = l.config();
      cfg.host_bin = launcher_server_bin();
      REQUIRE(l.set_config(cfg, &err));
      REQUIRE(l.start({}, &err));

      const int64_t h1_pid0 = find_unit_status(l, "H1")->pid;
      const int64_t h2_pid0 = find_unit_status(l, "H2")->pid;
      const int64_t p_pid0 = find_unit_status(l, "P")->pid;
      REQUIRE(h1_pid0 > 0);
      CHECK(h1_pid0 == h2_pid0);
      REQUIRE(p_pid0 > 0);

      // External hard dependent blocks stop_group.
      CHECK_FALSE(l.stop_group("pipe", &err));
      CHECK(err.find("ext_down") != std::string::npos);

      // restart_group preserves ext_down and rotates PIDs of P and shared host(H1, H2).
      REQUIRE(l.restart_group("pipe", &err));
      const int64_t h1_pid1 = find_unit_status(l, "H1")->pid;
      const int64_t h2_pid1 = find_unit_status(l, "H2")->pid;
      const int64_t p_pid1 = find_unit_status(l, "P")->pid;
      CHECK(h1_pid1 > 0);
      CHECK(h1_pid1 == h2_pid1);
      CHECK(h1_pid1 != h1_pid0);
      CHECK(p_pid1 != p_pid0);
      CHECK(find_unit_status(l, "Q")->state == Launcher::UnitState::kRunning);
      CHECK(find_unit_status(l, "ext_down")->state == Launcher::UnitState::kRunning);

      // Stopping ext_down unblocks stop_group -> start_group.
      REQUIRE(l.stop_unit("ext_down", &err));
      REQUIRE(l.stop_group("pipe", &err));
      REQUIRE(l.start_group("pipe", &err));
      CHECK(find_unit_status(l, "Q")->state == Launcher::UnitState::kRunning);
      l.stop();
#endif
    }

    SUBCASE("sanitized_instance_name_collision_rejected_and_host_stdin_faults") {
      // 1. Instance name sanitization collision: "rig/a" vs "rig_a" on same domain.
      {
        constexpr uint16_t dom = 203U;
        const std::string real_name = "rig/a-" + Uuid::random_hex(4);
        std::string fake_name = real_name;
        fake_name[3] = '_';  // Collides after URL sanitization ('/' -> '_').

        Launcher::Config cfg;
        cfg.name = real_name;
        cfg.plugin_dirs = {plugin_dir_path()};
        cfg.stop_timeout_ms = 2000U;
        cfg.transport.domain_id = dom;
        cfg.transport.security = false;
        cfg.proxy.enabled = false;
        Launcher::ModuleSpec m;
        m.name = "w";
        m.lib = "vlink_launcher_test_plugin";
        m.class_name = "ProbeModule";
        m.mode = Launcher::UnitMode::kPlugin;
        cfg.modules.push_back(m);

        Launcher srv;
        std::string err;
        REQUIRE(srv.set_config(cfg, &err));
        int serve_rc = -1;
        std::thread sth([&srv, &serve_rc]() { serve_rc = srv.serve({}, true, nullptr); });
        struct JoinGuard final {
          Launcher& s;
          std::thread& t;
          ~JoinGuard() {
            s.request_stop();
            if (t.joinable()) {
              t.join();
            }
          }
        } jg{srv, sth};

        Launcher::TransportConfig tcfg;
        tcfg.domain_id = dom;
        tcfg.security = false;

        LauncherClient real_cli(real_name, tcfg);
        Launcher::InstanceInfo info;
        REQUIRE(wait_for_condition([&real_cli, &info]() { return real_cli.query(info, 1000, nullptr) && info.running; },
                                   5000, 40));
        CHECK(info.name == real_name);

        LauncherClient fake_cli(fake_name, tcfg);
        Launcher::InstanceInfo fake_info;
        CHECK_FALSE(fake_cli.query(fake_info, 1000, &err));

        Launcher::ControlResult fake_ctl;
        CHECK_FALSE(fake_cli.control(Launcher::ControlOp::kStopUnit, "w", fake_ctl, 2000, &err));
        CHECK(fake_ctl.code == "INSTANCE_MISMATCH");

        // Real instance remained untouched and running.
        Launcher::InstanceInfo still_ok;
        REQUIRE(real_cli.query(still_ok, 1000, &err));
        CHECK(still_ok.running);
        CHECK(still_ok.running_count == 1U);

        REQUIRE(Launcher::stop_instance(real_name, 5000, &err, tcfg));
        sth.join();
        CHECK(serve_rc == 0);
      }

      // 2. Host stdin malformed JSON / EOF / wrong types / multi-chunk (>4096B) payload.
      auto run_host_with_stdin = [](const std::string& input) -> int {
        Process host;
        host.set_inherit_environment(true);
        host.set_process_mode(Process::kForwardedMode);
        host.start(launcher_server_bin(), {"host"});
        if (!host.wait_for_started(3000)) {
          return -99;
        }
        if (!input.empty()) {
          size_t off = 0U;
          while (off < input.size()) {
            const int64_t n = host.write(input.data() + off, input.size() - off);
            if (n <= 0) {
              break;
            }
            off += static_cast<size_t>(n);
          }
        }
        host.close_write_channel();
        if (!host.wait_for_finished(5000)) {
          host.kill();
          (void)host.wait_for_finished(1000);
          return -98;
        }
        return host.get_exit_code();
      };

      CHECK(run_host_with_stdin("{\"name\":\"trunc\"") != 0);
      CHECK(run_host_with_stdin("[]\n") != 0);
      CHECK(run_host_with_stdin("{\"name\":\"bad\",\"modules\":123}\n") != 0);

      // Large valid host spec (>5000 bytes, spans multiple 4096B stdin read chunks) via full Launcher -> host
      // handshake.
      {
        const std::string big_pad(4600U, 'x');
        const std::string toml =
            "[launcher]\nname = \"big-host-spec\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
            "\"]\nstop_timeout_ms = 2000\n[proxy]\nenabled = false\n"
            "[[module]]\nname = \"m_big\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\nparams = { pad = \"" +
            big_pad + "\" }\n";
        Launcher big_l;
        std::string berr;
        REQUIRE(big_l.load_toml(toml, "", &berr));
        Launcher::Config bcfg = big_l.config();
        bcfg.host_bin = launcher_server_bin();
        REQUIRE(big_l.set_config(bcfg, &berr));
        REQUIRE(big_l.start({}, &berr));
        const auto st = find_unit_status(big_l, "m_big");
        REQUIRE(st.has_value());
        CHECK(st->state == Launcher::UnitState::kRunning);
        big_l.stop();
      }
    }

    SUBCASE("validate_deployment_single_fault_isolation_and_relative_path_against_cwd") {
#ifndef _WIN32
      std::string err;

      // 1. Missing host_bin when process module present.
      {
        Launcher l;
        const std::string toml =
            "[launcher]\nname = \"dep-nohost\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
            "\"]\n[[module]]\nname = \"m1\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\n";
        REQUIRE(l.load_toml(toml, "", &err));
        Launcher::Config cfg = l.config();
        cfg.host_bin = "/no/such/vlink_launcher_host_bin";
        REQUIRE(l.set_config(cfg, &err));
        std::vector<Launcher::DeploymentCheckItem> items;
        CHECK_FALSE(l.validate_deployment({}, items, &err));
        bool saw_host_fail = false;
        for (const auto& it : items) {
          if (it.kind == "host" && !it.ok) {
            saw_host_fail = true;
          }
        }
        CHECK(saw_host_fail);
      }

      // 2. Ambiguous multi-class plugin without class specified.
      {
        Launcher l;
        const std::string toml =
            "[launcher]\nname = \"dep-ambig\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
            "\"]\n[[module]]\nname = \"m_amb\"\nlib = \"vlink_launcher_test_plugin\"\nmode = \"plugin\"\n";
        REQUIRE(l.load_toml(toml, "", &err));
        std::vector<Launcher::DeploymentCheckItem> items;
        CHECK_FALSE(l.validate_deployment({}, items, &err));
        CHECK_FALSE(err.empty());
      }

      // 3. Non-executable file & relative PATH=bin resolved against cwd=X (with decoy in parent).
      {
        const std::string root = make_temp_path("dep_relpath", "");
        struct ScopedRemoveDir final {
          std::string path;
          ~ScopedRemoveDir() {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
          }
        } cleanup_root{root};
        const std::string sub_cwd = root + "/sub";
        const std::string sub_bin = sub_cwd + "/bin";
        std::error_code ec;
        std::filesystem::create_directories(sub_bin, ec);
        REQUIRE_FALSE(ec);

        const std::string real_tool = sub_bin + "/tool.sh";
        const std::string nonexec_tool = sub_cwd + "/nonexec.sh";
        {
          std::ofstream f1(real_tool);
          f1 << "#!/bin/sh\nexit 0\n";
          std::ofstream f2(nonexec_tool);
          f2 << "#!/bin/sh\nexit 0\n";
        }
        REQUIRE(::chmod(real_tool.c_str(), 0755) == 0);
        REQUIRE(::chmod(nonexec_tool.c_str(), 0644) == 0);

        // Passing relative PATH against cwd.
        {
          Launcher l;
          const std::string toml =
              "[launcher]\nname = \"dep-relpath-ok\"\n"
              "[[process]]\nname = \"p_rel\"\ncmd = \"tool.sh\"\ncwd = \"" +
              escape_toml_str(sub_cwd) + "\"\nenv = { PATH = \"bin\" }\n";
          REQUIRE(l.load_toml(toml, "", &err));
          std::vector<Launcher::DeploymentCheckItem> items;
          CHECK(l.validate_deployment({}, items, &err));
          bool matched = false;
          for (const auto& it : items) {
            if (it.kind == "command" && it.ok && it.resolved_path.find("sub/bin/tool.sh") != std::string::npos) {
              matched = true;
            }
          }
          CHECK(matched);
        }

        // Failing non-executable script.
        {
          Launcher l;
          const std::string toml =
              "[launcher]\nname = \"dep-nonexec\"\n"
              "[[process]]\nname = \"p_nx\"\ncmd = \"" +
              escape_toml_str(nonexec_tool) + "\"\n";
          REQUIRE(l.load_toml(toml, "", &err));
          std::vector<Launcher::DeploymentCheckItem> items;
          CHECK_FALSE(l.validate_deployment({}, items, &err));
        }

        std::filesystem::remove_all(root, ec);
      }
#endif
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture,
                    "component_fault_injection_gating_ring_eviction_batch_fairness_and_exceptions") {
    SUBCASE("two_aux_gating_exact_ring_eviction_vs_latest_only_and_batch_fairness") {
      const std::string trace_file = make_temp_path("tri_ring", ".log");
      ScopedRemoveFile cleanup_trace(trace_file);
      const std::string esc_trace = escape_toml_str(trace_file);
      const std::string prefix = "intra://tri_" + Uuid::random_hex(4) + "/";

      // A. Fixed ring capacity=2 (overriding ctor default 3 via params.max_queue):
      //    block frame 1, publish 2..7 -> must process 1, 6, 7 with drop=4.
      {
        const std::string toml = "[launcher]\nname = \"tri-fifo\"\nplugin_dirs = [\"" +
                                 escape_toml_str(plugin_dir_path()) +
                                 "\"]\nstop_timeout_ms = 2000\n[proxy]\nenabled = false\n"
                                 "[scheduler]\nmode = \"single\"\n"
                                 "[[module]]\nname = \"fusion\"\nlib = \"vlink_launcher_test_plugin\"\n"
                                 "class = \"TriSensorFusionComponent\"\nmode = \"plugin\"\n"
                                 "params = { trace_file = \"" +
                                 esc_trace + "\", proc_delay_ms = 250, channels = [\"" + prefix + "cam\", \"" + prefix +
                                 "lidar\", \"" + prefix + "imu\"], latest_only = false, max_queue = 2 }\n";

        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        REQUIRE(l.start({}, &err));

        Publisher<Bytes> cam_pub(prefix + "cam");
        Publisher<Bytes> lidar_pub(prefix + "lidar");
        Publisher<std::string> imu_pub(prefix + "imu");
        REQUIRE(cam_pub.has_inited());
        REQUIRE(lidar_pub.has_inited());
        REQUIRE(imu_pub.has_inited());
        std::this_thread::sleep_for(std::chrono::milliseconds(40));

        // 0/2 aux ready -> primary dropped without triggering on_proc.
        (void)cam_pub.publish(make_bytes("c0"));
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        // 1/2 aux ready -> still gated!
        (void)lidar_pub.publish(make_bytes("l0"));
        (void)cam_pub.publish(make_bytes("c0b"));
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        CHECK(read_file_text(trace_file).find("tri_proc:") == std::string::npos);

        // 2/2 aux ready -> wait deterministically for frame 1 to enter on_proc, then burst 2..7.
        (void)imu_pub.publish("imu1");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        (void)cam_pub.publish(make_bytes("c1"));
        REQUIRE(wait_for_condition(
            [&trace_file]() { return read_file_text(trace_file).find("tri_enter:c1") != std::string::npos; }, 3000, 5));

        for (int i = 2; i <= 7; ++i) {
          (void)cam_pub.publish(make_bytes("c" + std::to_string(i)));
        }

        REQUIRE(wait_for_condition(
            [&trace_file]() { return read_file_text(trace_file).find("c7|l0|imu1") != std::string::npos; }, 3000, 20));
        l.stop();

        const std::string trace = read_file_text(trace_file);
        CHECK(trace.find("c1|l0|imu1") != std::string::npos);
        CHECK(trace.find("c2|l0|imu1") == std::string::npos);
        CHECK(trace.find("c3|l0|imu1") == std::string::npos);
        CHECK(trace.find("c4|l0|imu1") == std::string::npos);
        CHECK(trace.find("c5|l0|imu1") == std::string::npos);
        CHECK(trace.find("c6|l0|imu1") != std::string::npos);
        CHECK(trace.find("c7|l0|imu1") != std::string::npos);
        CHECK(trace.find(":proc=3:drop=4:overlap=0") != std::string::npos);
      }

      // B. latest_only=true: block frame 1, publish 2..7 -> processes 1, 7 with drop=5.
      {
        const std::string trace2 = make_temp_path("tri_latest", ".log");
        ScopedRemoveFile cleanup2(trace2);
        const std::string p2 = "intra://tri2_" + Uuid::random_hex(4) + "/";
        const std::string toml =
            "[launcher]\nname = \"tri-latest\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
            "\"]\nstop_timeout_ms = 2000\n[proxy]\nenabled = false\n[scheduler]\nmode = \"single\"\n"
            "[[module]]\nname = \"fusion\"\nlib = \"vlink_launcher_test_plugin\"\n"
            "class = \"TriSensorFusionComponent\"\nmode = \"plugin\"\n"
            "params = { trace_file = \"" +
            escape_toml_str(trace2) + "\", proc_delay_ms = 250, channels = [\"" + p2 + "cam\", \"" + p2 +
            "lidar\", \"" + p2 + "imu\"], latest_only = true }\n";

        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        REQUIRE(l.start({}, &err));

        Publisher<Bytes> cam_pub(p2 + "cam");
        Publisher<Bytes> lidar_pub(p2 + "lidar");
        Publisher<std::string> imu_pub(p2 + "imu");
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        (void)lidar_pub.publish(make_bytes("l1"));
        (void)imu_pub.publish("i1");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

        (void)cam_pub.publish(make_bytes("c1"));
        REQUIRE(wait_for_condition(
            [&trace2]() { return read_file_text(trace2).find("tri_enter:c1") != std::string::npos; }, 3000, 5));

        for (int i = 2; i <= 7; ++i) {
          (void)cam_pub.publish(make_bytes("c" + std::to_string(i)));
        }

        REQUIRE(wait_for_condition([&trace2]() { return read_file_text(trace2).find("c7|l1|i1") != std::string::npos; },
                                   3000, 20));
        l.stop();

        const std::string trace = read_file_text(trace2);
        CHECK(trace.find("c1|l1|i1") != std::string::npos);
        CHECK(trace.find("c6|l1|i1") == std::string::npos);
        CHECK(trace.find("c7|l1|i1") != std::string::npos);
        CHECK(trace.find(":proc=2:drop=5:overlap=0") != std::string::npos);
      }
    }

    SUBCASE("component_start_failure_rollback_and_on_proc_exception_counting") {
      // 1. on_component_start returns false -> clean rollback, no leak, subsequent start succeeds.
      {
        const std::string trace = make_temp_path("tri_failstart", ".log");
        ScopedRemoveFile cleanup(trace);
        const std::string p = "intra://trifs_" + Uuid::random_hex(4) + "/";
        const std::string toml = "[launcher]\nname = \"tri-fs\"\nplugin_dirs = [\"" +
                                 escape_toml_str(plugin_dir_path()) +
                                 "\"]\nstop_timeout_ms = 2000\n[proxy]\nenabled = false\n"
                                 "[[module]]\nname = \"fusion\"\nlib = \"vlink_launcher_test_plugin\"\n"
                                 "class = \"TriSensorFusionComponent\"\nmode = \"plugin\"\n"
                                 "params = { trace_file = \"" +
                                 escape_toml_str(trace) + "\", fail_start = true, channels = [\"" + p + "c\", \"" + p +
                                 "l\", \"" + p + "i\"] }\n";
        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        CHECK_FALSE(l.start({}, &err));
        CHECK_FALSE(l.is_running());
        l.stop();
      }

      // 2. on_proc throws on frame 1 -> processed_count excludes throwing frame, drop=0, frame 2 succeeds.
      {
        const std::string trace = make_temp_path("tri_throw", ".log");
        ScopedRemoveFile cleanup(trace);
        const std::string p = "intra://trith_" + Uuid::random_hex(4) + "/";
        const std::string toml = "[launcher]\nname = \"tri-throw\"\nplugin_dirs = [\"" +
                                 escape_toml_str(plugin_dir_path()) +
                                 "\"]\nstop_timeout_ms = 2000\n[proxy]\nenabled = false\n"
                                 "[[module]]\nname = \"fusion\"\nlib = \"vlink_launcher_test_plugin\"\n"
                                 "class = \"TriSensorFusionComponent\"\nmode = \"plugin\"\n"
                                 "params = { trace_file = \"" +
                                 escape_toml_str(trace) + "\", throw_first = true, channels = [\"" + p + "c\", \"" + p +
                                 "l\", \"" + p + "i\"] }\n";
        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        REQUIRE(l.start({}, &err));

        Publisher<Bytes> cp(p + "c");
        Publisher<Bytes> lp(p + "l");
        Publisher<std::string> ip(p + "i");
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        (void)lp.publish(make_bytes("L"));
        (void)ip.publish("I");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        (void)cp.publish(make_bytes("bad1"));
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        (void)cp.publish(make_bytes("good2"));

        REQUIRE(wait_for_condition([&trace]() { return read_file_text(trace).find("good2|L|I") != std::string::npos; },
                                   2000, 20));
        l.stop();

        const std::string txt = read_file_text(trace);
        CHECK(txt.find(":proc=1:drop=0:overlap=0") != std::string::npos);
      }
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "algorithm_e2e_autonomous_driving_live_fault_isolation_and_recovery") {
#ifndef _WIN32
    const std::string trace_file = make_temp_path("algo_ad_e2e", ".log");
    ScopedRemoveFile cleanup_trace(trace_file);
    const std::string esc_trace = escape_toml_str(trace_file);
    const std::string inst_name = "ad-e2e-" + Uuid::random_hex(6);
    constexpr uint16_t dom = 204U;
    const std::string tag = Uuid::random_hex(4);
    const std::string lidar_url = "dds://ad_" + tag + "/lidar?domain=205";
    const std::string imu_url = "dds://ad_" + tag + "/imu?domain=205";
    const std::string fused_url = "dds://ad_" + tag + "/fused?domain=205";

    const std::string toml =
        "[launcher]\nname = \"" + inst_name + "\"\ndomain_id = " + std::to_string(dom) +
        "\nsecurity = false\n"
        "plugin_dirs = [\"" +
        escape_toml_str(plugin_dir_path()) +
        "\"]\nstop_timeout_ms = 2500\n"
        "[proxy]\nenabled = false\n"
        "[scheduler]\nmode = \"multi\"\nthreads = 2\nqueue = \"priority\"\n"
        "[[group]]\nname = \"perception\"\nrestart = \"on_failure\"\nrestart_delay_ms = 50\nmax_restarts = 5\n"
        "watchdog_ms = 3000\n"
        "[[module]]\nname = \"lidar_drv\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"AlgoPointCloudSensor\"\n"
        "mode = \"plugin\"\nperiod_ms = 30\nparams = { trace_file = \"" +
        esc_trace + "\", topic = \"" + lidar_url +
        "\", payload_bytes = 2048 }\n"
        "[[module]]\nname = \"imu_drv\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"AlgoImuSensor\"\n"
        "mode = \"plugin\"\nperiod_ms = 20\nparams = { trace_file = \"" +
        esc_trace + "\", topic = \"" + imu_url +
        "\" }\n"
        "[[module]]\nname = \"fusion_proc\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"AlgoFusionInference\"\n"
        "mode = \"process\"\ngroup = \"perception\"\ndepends_on = [\"lidar_drv\", \"imu_drv\"]\n"
        "params = { trace_file = \"" +
        esc_trace + "\", channels = [\"" + lidar_url + "\", \"" + imu_url + "\"], out_topic = \"" + fused_url +
        "\", latest_only = true, infer_ms = 10 }\n"
        "[[module]]\nname = \"perception_aux\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
        "mode = \"process\"\ngroup = \"perception\"\nperiod_ms = 50\n"
        "params = { trace_file = \"" +
        esc_trace +
        "\", heartbeat = true }\n"
        "[[module]]\nname = \"planner\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"AlgoPlannerModule\"\n"
        "mode = \"plugin\"\ndepends_on = [\"fusion_proc\"]\n"
        "params = { trace_file = \"" +
        esc_trace + "\", channels = [\"" + fused_url +
        "\"] }\n"
        "[[module]]\nname = \"control_rt\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"AlgoControlLoop\"\n"
        "mode = \"plugin\"\nperiod_ms = 20\nparams = { trace_file = \"" +
        esc_trace +
        "\" }\n"
        "[module.scheduler]\ndedicated = true\nmode = \"single\"\nqueue = \"lockfree\"\n";

    Launcher server;
    std::string serr;
    REQUIRE(server.load_toml(toml, "", &serr));
    Launcher::Config cfg = server.config();
    cfg.host_bin = launcher_server_bin();
    REQUIRE(server.set_config(cfg, &serr));

    int serve_rc = -1;
    std::thread serve_thread([&server, &serr, &serve_rc]() { serve_rc = server.serve({}, true, &serr); });
    struct JoinGuard final {
      Launcher& s;
      std::thread& t;
      ~JoinGuard() {
        s.request_stop();
        if (t.joinable()) {
          t.join();
        }
      }
    } jg{server, serve_thread};

    Launcher::TransportConfig tcfg;
    tcfg.domain_id = dom;
    tcfg.security = false;

    // Phase 1 (Pre-fault): wait ready and verify fusion -> planner receives frames from gen-0 PID.
    std::string err;
    REQUIRE(Launcher::wait_instance_ready(inst_name, "", 8000, nullptr, &err, tcfg));
    LauncherClient cli(inst_name, tcfg);
    Launcher::InstanceInfo snap0;
    REQUIRE(cli.query(snap0, 2000, &err));

    int64_t perc_pid0 = -1;
    for (const auto& u : snap0.units) {
      if (u.name == "fusion_proc") {
        perc_pid0 = u.pid;
      }
    }
    REQUIRE(perc_pid0 > 0);
    const std::string gen0_tag = ":pid=" + std::to_string(perc_pid0);
    REQUIRE(wait_for_condition(
        [&trace_file, &gen0_tag]() {
          const std::string t = read_file_text(trace_file);
          return t.find("algo_plan_rx:") != std::string::npos && t.find(gen0_tag) != std::string::npos;
        },
        6000, 40));

    // Phase 2A: Live cross-terminal group hot restart of perception (control_rt & planner stay untouched).
    Launcher::ControlResult ctl_res;
    REQUIRE(cli.control(Launcher::ControlOp::kRestartGroup, "perception", ctl_res, 8000, &err));
    CHECK(ctl_res.ok);

    Launcher::InstanceInfo snap1;
    REQUIRE(cli.query(snap1, 2000, &err));
    int64_t perc_pid1 = -1;
    for (const auto& u : snap1.units) {
      if (u.name == "fusion_proc") {
        perc_pid1 = u.pid;
      } else if (u.name == "control_rt" || u.name == "planner") {
        CHECK(u.state == Launcher::UnitState::kRunning);
        CHECK(u.restart_count == 0U);
      }
    }
    REQUIRE(perc_pid1 > 0);
    CHECK(perc_pid1 != perc_pid0);

    // Phase 2B: External SIGKILL (simulating CUDA OOM crash) -> supervisor self-heals perception group.
    REQUIRE(::kill(static_cast<pid_t>(perc_pid1), SIGKILL) == 0);

    int64_t perc_pid2 = -1;
    REQUIRE(wait_for_condition(
        [&cli, perc_pid1, &perc_pid2]() {
          Launcher::InstanceInfo s;
          if (!cli.query(s, 1000, nullptr)) {
            return false;
          }
          for (const auto& u : s.units) {
            if (u.name == "fusion_proc" && u.state == Launcher::UnitState::kRunning && u.pid > 0 &&
                u.pid != perc_pid1 && u.restart_count >= 1U) {
              perc_pid2 = u.pid;
              return true;
            }
          }
          return false;
        },
        8000, 50));

    // Phase 3 (Post-recovery): planner receives frames from gen-2 PID, control_rt never restarted and ticked
    // continuously.
    const std::string gen2_tag = ":pid=" + std::to_string(perc_pid2);
    REQUIRE(wait_for_condition(
        [&trace_file, &gen2_tag]() {
          const std::string t = read_file_text(trace_file);
          return t.find("algo_plan_rx:") != std::string::npos && t.find(gen2_tag) != std::string::npos;
        },
        6000, 40));

    REQUIRE(Launcher::stop_instance(inst_name, 5000, &err, tcfg));
    serve_thread.join();
    CHECK(serve_rc == 0);

    const std::string final_trace = read_file_text(trace_file);
    CHECK(final_trace.find(":corrupt=0:overlap=0:nonmono=0") != std::string::npos);
    CHECK(final_trace.find("algo_ctrl_stop:control_rt:ticks=") != std::string::npos);
    // Extract control_rt ticks and verify continuous execution across both perception disruptions.
    const size_t tpos = final_trace.find("algo_ctrl_stop:control_rt:ticks=");
    REQUIRE(tpos != std::string::npos);
    const int64_t ctrl_ticks = std::strtoll(final_trace.c_str() + tpos + 32U, nullptr, 10);
    CHECK(ctrl_ticks >= 15);
#endif
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "kmulti_wheel_timer_single_flight_and_self_cancel_no_stall") {
    LauncherScheduler::Config cfg;
    cfg.name = "multi-wheel-sf";
    cfg.mode = LauncherScheduler::Mode::kMulti;
    cfg.threads = 2U;
    cfg.wheel_tick_ms = 5U;

    LauncherScheduler sched(cfg);
    REQUIRE(sched.start());

    std::atomic<int> active{0};
    std::atomic<bool> overlap{false};
    std::atomic<bool> self_cancelled{false};
    std::atomic<bool> cancel_ok{false};
    std::atomic<int64_t> cancel_ms{-1};
    std::atomic<LauncherScheduler::TimerId> tid_holder{0};

    const auto tid = sched.add_timer(
        10U,
        [&sched, &active, &overlap, &self_cancelled, &cancel_ok, &cancel_ms, &tid_holder]() {
          if (active.fetch_add(1, std::memory_order_acq_rel) > 0) {
            overlap.store(true, std::memory_order_release);
          }

          std::this_thread::sleep_for(std::chrono::milliseconds(60));
          const auto id = tid_holder.load(std::memory_order_acquire);

          if (id > 0 && !self_cancelled.exchange(true, std::memory_order_acq_rel)) {
            ElapsedTimer et;
            et.start();
            cancel_ok.store(sched.cancel_timer(id), std::memory_order_release);
            cancel_ms.store(et.get(), std::memory_order_release);
          }

          active.fetch_sub(1, std::memory_order_acq_rel);
        },
        true, MessageLoop::kNormalPriority, LauncherScheduler::TimerBackend::kWheel);
    REQUIRE(tid > 0);
    tid_holder.store(tid, std::memory_order_release);

    REQUIRE(wait_for_condition([&cancel_ms]() { return cancel_ms.load(std::memory_order_acquire) >= 0; }, 3000, 10));
    CHECK_FALSE(overlap.load(std::memory_order_acquire));
    CHECK(cancel_ok.load(std::memory_order_acquire));
    CHECK(cancel_ms.load(std::memory_order_acquire) < 500);
    sched.stop();
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "protocol_name_length_validation_and_cli_intra_to_dds_mode_switch") {
    // 1. Names exceeding 256-byte wire limit are rejected at validation time.
    {
      const std::string long_name(257U, 'a');
      Launcher l;
      std::string err;
      CHECK_FALSE(
          l.load_toml("[launcher]\nname = \"ok\"\n[[module]]\nname = \"" + long_name + "\"\nlib = \"x\"\n", "", &err));
      CHECK(err.find("256") != std::string::npos);

      err.clear();
      CHECK_FALSE(
          l.load_toml("[launcher]\nname = \"" + long_name + "\"\n[[module]]\nname = \"m\"\nlib = \"x\"\n", "", &err));
      CHECK(err.find("256") != std::string::npos);

      // Group name reserves 6 bytes for "group:" runner_key prefix (max 250 bytes).
      const std::string group_251(251U, 'g');
      err.clear();
      CHECK_FALSE(l.load_toml("[launcher]\nname = \"ok\"\n[[group]]\nname = \"" + group_251 +
                                  "\"\n[[module]]\nname = \"m\"\nlib = \"x\"\ngroup = \"" + group_251 + "\"\n",
                              "", &err));
      CHECK(err.find("250") != std::string::npos);

      const std::string group_250(250U, 'g');
      err.clear();
      CHECK(l.load_toml("[launcher]\nname = \"ok\"\n[[group]]\nname = \"" + group_250 +
                            "\"\n[[module]]\nname = \"m\"\nlib = \"x\"\ngroup = \"" + group_250 + "\"\n",
                        "", &err));
    }

    // 2. Valid intra:// + mode="plugin" manifest can switch to --unit-mode process --url-prefix dds:// on CLI.
    {
      const std::string manifest = make_temp_path("intra_switch", ".toml");
      ScopedRemoveFile cleanup(manifest);
      {
        std::ofstream ofs(manifest);
        ofs << "[launcher]\nname = \"intra-sw\"\nurl_prefix = \"intra://\"\n"
            << "plugin_dirs = [\"" << escape_toml_str(plugin_dir_path()) << "\"]\n"
            << "[[module]]\nname = \"m1\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            << "mode = \"plugin\"\n";
      }

      Process proc;
      proc.set_inherit_environment(true);
      proc.start(launcher_server_bin(),
                 {"run", "--dry-run", "--unit-mode", "process", "--url-prefix", "dds://", manifest});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() == 0);
    }

    // 3. [[process]] manifest with env VLINK_LAUNCHER_URL_PREFIX=intra:// succeeds when CLI passes --url-prefix dds://.
    {
      const std::string manifest = make_temp_path("env_intra_cli_dds", ".toml");
      ScopedRemoveFile cleanup(manifest);
      {
        std::ofstream ofs(manifest);
        ofs << "[launcher]\nname = \"env-override\"\n"
            << "[[process]]\nname = \"p1\"\ncmd = \"true\"\n";
      }

      Process proc;
      proc.set_inherit_environment(true);
      Process::EnvironmentMap env_map;
      env_map["VLINK_LAUNCHER_URL_PREFIX"] = "intra://";
      proc.set_environment(env_map);
      proc.start(launcher_server_bin(), {"run", "--dry-run", "--url-prefix", "dds://", manifest});
      CHECK(proc.wait_for_finished(5000));
      CHECK(proc.get_exit_code() == 0);
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "kmulti_self_stop_step_no_uaf_and_backpressure_cancellation") {
    // 1. External step() racing with in-task self-stop in kMulti must not UAF SyncGraph/StepSyncState.
    for (int iter = 0; iter < 5; ++iter) {
      LauncherScheduler::Config cfg;
      cfg.name = "multi-self-stop";
      cfg.mode = LauncherScheduler::Mode::kMulti;
      cfg.threads = 2U;

      LauncherScheduler sched(cfg);
      REQUIRE(sched.add_task("a", [&sched]() {
        sched.stop();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }));
      REQUIRE(sched.add_task("b", []() {}, {"a"}));
      REQUIRE(sched.start());

      (void)sched.step();
      sched.stop();
    }

#ifdef VLINK_ENABLE_COROUTINE
    // 2. kMulti co_step() returns false promptly when stopped/cancelled instead of hanging on kStatusInActive.
    {
      LauncherScheduler::Config cfg;
      cfg.name = "multi-costep-cancel";
      cfg.mode = LauncherScheduler::Mode::kMulti;
      cfg.threads = 2U;

      LauncherScheduler sched(cfg);
      REQUIRE(sched.add_task("stopper", [&sched]() { sched.stop(); }));
      REQUIRE(sched.add_task("tail", []() {}, {"stopper"}));
      REQUIRE(sched.start());

      std::atomic<int> result{-1};
      REQUIRE(sched.co_spawn([](LauncherScheduler* s, std::atomic<int>* out) -> Co::Task<void> {
        const bool ok = co_await s->co_step();
        out->store(ok ? 1 : 0, std::memory_order_release);
      }(&sched, &result)));

      REQUIRE(wait_for_condition([&result]() { return result.load(std::memory_order_acquire) >= 0; }, 3000, 10));
      CHECK(result.load(std::memory_order_acquire) == 0);
      sched.stop();
    }
#endif

    // 3. Loop-thread self-stop immediately followed by destructor must never self-join/terminate.
    for (int iter = 0; iter < 5; ++iter) {
      LauncherScheduler::Config cfg;
      cfg.name = "self-stop-dtor";
      cfg.mode = LauncherScheduler::Mode::kSingle;

      LauncherScheduler sched(cfg);
      REQUIRE(sched.start());
      REQUIRE(sched.post([&sched]() { sched.stop(); }));
      REQUIRE(wait_for_condition([&sched]() { return !sched.is_running(); }, 2000, 5));
    }

    // 4. inspect --json reflects merged shared-host policy & limits; ps --domain-id 256 fails non-zero.
    {
      const std::string manifest = make_temp_path("inspect_merge", ".toml");
      ScopedRemoveFile cleanup(manifest);
      {
        std::ofstream ofs(manifest);
        ofs << "[launcher]\nname = \"inspect-merge\"\n"
            << "plugin_dirs = [\"" << escape_toml_str(plugin_dir_path()) << "\"]\n"
            << "[[group]]\nname = \"g1\"\n"
            << "[[module]]\nname = \"m1\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            << "mode = \"process\"\ngroup = \"g1\"\n"
            << "[[module]]\nname = \"m2\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            << "mode = \"process\"\ngroup = \"g1\"\nrestart = \"on_failure\"\n"
            << "[module.limits]\nmemory_mb = 256\n";
      }

      Process inspect_proc;
      inspect_proc.set_inherit_environment(true);
      inspect_proc.set_process_mode(Process::kMergedMode);
      inspect_proc.start(launcher_cli_bin(), {"inspect", "--json", manifest});
      REQUIRE(inspect_proc.wait_for_finished(5000));
      CHECK(inspect_proc.get_exit_code() == 0);
      std::string out;
      (void)inspect_proc.read_all_output(out);
      const auto parsed = nlohmann::json::parse(out, nullptr, false);
      REQUIRE(parsed.is_object());
      REQUIRE(parsed.contains("hosts"));
      REQUIRE(parsed["hosts"].is_array());
      REQUIRE(parsed["hosts"].size() == 1U);
      CHECK(parsed["hosts"][0]["host_key"] == "host:group:g1");
      CHECK(parsed["hosts"][0]["policy"].get<std::string>().find("on_failure") != std::string::npos);
      CHECK(parsed["hosts"][0]["limits"].get<std::string>().find("mem=256M") != std::string::npos);

      Process ps_bad;
      ps_bad.set_inherit_environment(true);
      ps_bad.set_process_mode(Process::kMergedMode);
      ps_bad.start(launcher_cli_bin(), {"ps", "--json", "--domain-id", "256"});
      REQUIRE(ps_bad.wait_for_finished(5000));
      CHECK(ps_bad.get_exit_code() != 0);
    }

    // 5. GraphTask::execute() remains compatible with copyable std::function<void()> custom executors.
    {
      struct CopyableExecutor final {
        int runs{0};
        bool post_task(std::function<void()> fn) {
          ++runs;
          fn();
          return true;
        }
      };

      CopyableExecutor exec;
      bool ran = false;
      auto task = GraphTask::create("copyable_exec_node", [&ran]() { ran = true; });
      task->execute(&exec);
      CHECK(exec.runs == 1);
      CHECK(ran);
    }

    // 6. LauncherComponentBase on_component_start failure / subscriber failure invokes on_component_stop cleanly.
    {
      class RollbackProbeComponent final : public LauncherComponent<std::string> {
       public:
        RollbackProbeComponent(bool fail_start, std::string bad_url)
            : LauncherComponent<std::string>({std::move(bad_url)}), fail_start_(fail_start) {}

        bool on_component_start(LauncherContext&) override {
          ++start_calls;
          return !fail_start_;
        }

        void on_component_stop(LauncherContext&) override { ++stop_calls; }

        void on_proc(LauncherContext&, const std::string&) override {}

        int start_calls{0};
        int stop_calls{0};

       private:
        bool fail_start_{false};
      };

      LauncherScheduler::Config cfg;
      cfg.name = "comp-rb";
      LauncherScheduler sched(cfg);
      REQUIRE(sched.start());
      LauncherContext::InitData init;
      init.name = "rb";
      init.scheduler = &sched;
      LauncherContext ctx(std::move(init));

      // Case A: on_component_start returns false -> caller rollback on_stop must NOT call on_component_stop.
      RollbackProbeComponent comp_a(true, "intra://comp_rb_ok");
      REQUIRE(comp_a.on_init(ctx));
      CHECK_FALSE(comp_a.on_start(ctx));
      comp_a.on_stop(ctx);
      CHECK(comp_a.start_calls == 1);
      CHECK(comp_a.stop_calls == 0);

      // Case B: on_component_start succeeds, subscriber setup fails -> on_component_stop called ONCE even after caller
      // rollback on_stop.
      RollbackProbeComponent comp_b(false, "invalid_scheme_xyz://comp_rb_bad");
      REQUIRE(comp_b.on_init(ctx));
      CHECK_FALSE(comp_b.on_start(ctx));
      comp_b.on_stop(ctx);
      CHECK(comp_b.start_calls == 1);
      CHECK(comp_b.stop_calls == 1);

      sched.stop();
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "p0_p1_fast_stop_bounded_rpc_timer_release_and_dep_guards") {
    SUBCASE("cancel_timer_releases_callback_immediately_before_return") {
      LauncherScheduler::Config cfg;
      cfg.name = "timer-cb-release";
      cfg.mode = LauncherScheduler::Mode::kSingle;

      LauncherScheduler sched(cfg);
      REQUIRE(sched.start());

      auto sentinel = std::make_shared<int>(42);
      std::weak_ptr<int> weak_sentinel = sentinel;
      const auto tid = sched.add_timer(
          5000U, [sentinel = std::move(sentinel)]() { (void)sentinel; }, false, MessageLoop::kNormalPriority,
          LauncherScheduler::TimerBackend::kEvent);
      REQUIRE(tid > 0U);
      CHECK_FALSE(weak_sentinel.expired());
      REQUIRE(sched.cancel_timer(tid));
      CHECK(weak_sentinel.expired());

      auto wsentinel = std::make_shared<int>(99);
      std::weak_ptr<int> weak_wsentinel = wsentinel;
      const auto wtid = sched.add_timer(
          5000U, [wsentinel = std::move(wsentinel)]() { (void)wsentinel; }, false, MessageLoop::kNormalPriority,
          LauncherScheduler::TimerBackend::kWheel);
      REQUIRE(wtid > 0U);
      CHECK_FALSE(weak_wsentinel.expired());
      REQUIRE(sched.cancel_timer(wtid));
      CHECK(weak_wsentinel.expired());

      sched.stop();
    }

    SUBCASE("empty_intermediate_group_depends_on_preserves_after_ordering") {
      const std::string toml =
          "[launcher]\nname = \"empty-mid-after\"\n"
          "[[group]]\nname = \"mid\"\nafter = [\"first\"]\n"
          "[[process]]\nname = \"first\"\ncmd = \"/bin/sh\"\nargs = [\"-c\", \"exit 0\"]\n"
          "[[process]]\nname = \"second\"\ncmd = \"/bin/sh\"\nargs = [\"-c\", \"exit 0\"]\ndepends_on = "
          "[\"group:mid\"]\n";
      Launcher l;
      std::string err;
      REQUIRE(l.load_toml(toml, "", &err));
      const auto order = l.startup_order();
      REQUIRE(order.size() == 2U);
      CHECK(order[0] == "first");
      CHECK(order[1] == "second");
    }

    SUBCASE("toml_rejects_empty_launcher_name_and_reads_stream") {
      Launcher l;
      std::string err;
      CHECK_FALSE(l.load_toml("[launcher]\nname = \"\"\n", "", &err));
      CHECK_FALSE(err.empty());
    }

    SUBCASE("pending_restart_blocks_upstream_hard_dep_stop_and_affected_units_pure_names") {
      const std::string long_up(250U, 'u');
      const std::string toml =
          "[launcher]\nname = \"backoff-dep-guard\"\nstop_timeout_ms = 2000\n"
          "[[process]]\nname = \"" +
          long_up +
          "\"\n"
#ifdef _WIN32
          "cmd = \"cmd.exe\"\nargs = [\"/C\", \"ping -n 30 127.0.0.1 >NUL\"]\n"
#else
          "cmd = \"/bin/sh\"\nargs = [\"-c\", \"sleep 30\"]\n"
#endif
          "[[process]]\nname = \"flappy_child\"\ndepends_on = [\"" +
          long_up +
          "\"]\n"
#ifdef _WIN32
          "cmd = \"cmd.exe\"\nargs = [\"/C\", \"exit 1\"]\n"
#else
          "cmd = \"/bin/sh\"\nargs = [\"-c\", \"exit 1\"]\n"
#endif
          "restart = \"always\"\nrestart_delay_ms = 2000\nmax_restarts = 5\nrequired = false\n";

      Launcher l;
      std::string err;
      REQUIRE(l.load_toml(toml, "", &err));
      REQUIRE(l.start({}, &err));

      REQUIRE(wait_for_condition(
          [&l]() {
            const auto st = find_unit_status(l, "flappy_child");
            return st.has_value() && st->next_restart_ms >= 0;
          },
          3000));

      CHECK_FALSE(l.stop_unit(long_up, &err));
      CHECK(err.find("flappy_child") != std::string::npos);
      l.stop();
    }

    SUBCASE("busy_instance_fast_stop_instance_bypasses_slow_control_queue") {
      const std::string toml =
          "[launcher]\nname = \"busy-fast-stop\"\nstop_timeout_ms = 2000\n"
          "domain_id = 179\nsecurity = false\n"
          "[proxy]\nenabled = false\n"
          "[[process]]\nname = \"slow_start\"\n"
#ifdef _WIN32
          "cmd = \"cmd.exe\"\nargs = [\"/C\", \"ping -n 30 127.0.0.1 >NUL\"]\n"
#else
          "cmd = \"/bin/sh\"\nargs = [\"-c\", \"sleep 30\"]\n"
#endif
          "delay_ms = 6000\nrequired = false\n"
          "[[process]]\nname = \"steady\"\n"
#ifdef _WIN32
          "cmd = \"cmd.exe\"\nargs = [\"/C\", \"ping -n 30 127.0.0.1 >NUL\"]\n"
#else
          "cmd = \"/bin/sh\"\nargs = [\"-c\", \"sleep 30\"]\n"
#endif
          ;

      Launcher::TransportConfig tr;
      tr.domain_id = 179;
      tr.security = false;

      Launcher l;
      std::string err;
      REQUIRE(l.load_toml(toml, "", &err));
      std::atomic<int> serve_rc{-1};
      std::thread srv([&l, &serve_rc]() { serve_rc.store(l.serve({}, true), std::memory_order_release); });
      struct JoinGuard final {
        Launcher& launcher;
        std::thread& th;
        ~JoinGuard() {
          launcher.request_stop();
          if (th.joinable()) {
            th.join();
          }
        }
      } jg{l, srv};

      REQUIRE(wait_for_condition(
          [&tr]() {
            Launcher::InstanceInfo info;
            return Launcher::query_instance("busy-fast-stop", info, nullptr, tr) && info.phase == "starting";
          },
          4000));

      std::string stop_err;
      ElapsedTimer timer;
      timer.start();
      CHECK(Launcher::stop_instance("busy-fast-stop", 5000U, &stop_err, tr));
      CHECK(timer.get() < 4000);
      if (srv.joinable()) {
        srv.join();
      }
      CHECK(serve_rc.load(std::memory_order_acquire) != -1);
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "comprehensive_edge_cases_security_codec_teardown_and_isolation") {
    SUBCASE("malformed_growable_short_frames_and_empty_topic_urls_are_rejected_and_long_hint_roundtrips") {
      {
        Bytes reused = Bytes::create(512U);
        REQUIRE(reused.is_owner());
        const size_t init_cap = reused.capacity();

        for (const size_t n : {180U, 12U, 220U}) {
          CodecReuseSample src;
          src.label = std::string(n, 'x');
          src.items = {"alpha", std::string(n / 2U + 1U, 'y')};
          REQUIRE(bitsery_codec::encode_to_bytes(src, reused));
          CHECK(reused.is_owner());
          CHECK(reused.capacity() >= init_cap);

          CodecReuseSample decoded;
          REQUIRE(bitsery_codec::decode_from_bytes(reused, decoded));
          CHECK(decoded.label == src.label);
          CHECK(decoded.items == src.items);
        }

        Bytes forged = Bytes::create(16U);
        std::memset(forged.data(), 0, 16U);
        const uint32_t body_len = 12U;
        std::memcpy(forged.data(), &body_len, sizeof(body_len));
        forged.data()[4] = 0x84U;
        forged.data()[5] = 0x00U;
        CodecReuseSample rejected;
        CHECK_FALSE(bitsery_codec::decode_from_bytes(forged, rejected));
        CHECK(rejected.label.empty());
      }

      for (const char* bad_url : {"dds://?domain=0", "dds:///", "shm2://?qos=fast"}) {
        Launcher bad_l;
        std::string err;
        const std::string bad_toml = "[launcher]\nname = \"bad-url\"\nstatus_url = \"" + std::string(bad_url) +
                                     "\"\n[[process]]\nname = \"p\"\ncmd = \"true\"\n";
        CHECK_FALSE(bad_l.load_toml(bad_toml, "", &err));
        CHECK_FALSE(err.empty());
      }

#ifdef VLINK_SUPPORT_DDS
      const std::string long_grp(110U, 'g');
      std::vector<std::string> long_members;
      for (int idx = 0; idx < 12; ++idx) {
        long_members.push_back("m" + std::to_string(idx) + "_" + std::string(95U, static_cast<char>('a' + idx)));
      }
      const std::string ann_url = "dds://launcher_ut/ann_mal_" + Uuid::random_hex(4) + "?qos=poor&domain=183";
      const std::string st_url = "dds://launcher_ut/st_mal_" + Uuid::random_hex(4) + "?qos=method&domain=183";
      const std::string ctl_url = "dds://launcher_ut/ctl_mal_" + Uuid::random_hex(4) + "?qos=method&domain=183";

      std::string toml =
          "[launcher]\nname = \"codec-hardened\"\ndomain_id = 183\nsecurity = false\n"
          "announce_url = \"" +
          ann_url + "\"\nstatus_url = \"" + st_url + "\"\ncontrol_url = \"" + ctl_url + "\"\nplugin_dirs = [\"" +
          escape_toml_str(plugin_dir_path()) +
          "\"]\n[proxy]\nenabled = false\n"
          "[[group]]\nname = \"" +
          long_grp + "\"\n";

      for (const auto& mname : long_members) {
        toml += "[[module]]\nname = \"" + mname +
                "\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\nmode = \"process\"\ngroup = \"" +
                long_grp + "\"\n";
      }

      Launcher::TransportConfig tr;
      tr.domain_id = 183;
      tr.security = false;
      tr.announce_url = ann_url;
      tr.status_url = st_url;
      tr.control_url = ctl_url;

      Launcher srv_l;
      std::string err;
      REQUIRE(srv_l.load_toml(toml, "", &err));
      Launcher::Config srv_cfg = srv_l.config();
      srv_cfg.host_bin = launcher_server_bin();
      REQUIRE(srv_l.set_config(std::move(srv_cfg), &err));
      std::atomic<int> serve_rc{-1};
      std::thread srv_th([&srv_l, &serve_rc]() { serve_rc.store(srv_l.serve({}, true), std::memory_order_release); });
      struct Guard final {
        Launcher& l;
        std::thread& t;
        ~Guard() {
          l.request_stop();
          if (t.joinable()) {
            t.join();
          }
        }
      } guard{srv_l, srv_th};

      REQUIRE(Launcher::wait_instance_ready("codec-hardened", "", 8000U, nullptr, &err, tr));

      {
        Client<Bytes, Bytes> raw_st_cli(st_url, InitType::kWithoutInit);
        raw_st_cli.set_discovery_enabled(false);
        raw_st_cli.set_property("dds.ip", Utils::get_native_ip());
        REQUIRE(raw_st_cli.init());
        REQUIRE(raw_st_cli.wait_for_connected(std::chrono::milliseconds(1500)));

        Bytes malicious = Bytes::create(12U);
        std::memset(malicious.data(), 0, 12U);
        const uint32_t frame_len = 8U;
        std::memcpy(malicious.data(), &frame_len, sizeof(frame_len));
        malicious.data()[4] = 0x84U;
        malicious.data()[5] = 0x00U;
        Bytes raw_resp;
        CHECK_FALSE(raw_st_cli.invoke(malicious, raw_resp, std::chrono::milliseconds(400)));
        CHECK(raw_resp.empty());
      }

      Launcher::InstanceInfo live_info;
      REQUIRE(Launcher::query_instance("codec-hardened", live_info, &err, tr));
      CHECK(live_info.name == "codec-hardened");
      CHECK(live_info.units.size() == long_members.size());

      Launcher::ControlResult ctl_res;
      CHECK_FALSE(Launcher::control_instance("codec-hardened", Launcher::ControlOp::kStopUnit, long_members.front(),
                                             ctl_res, 4000U, &err, tr));
      CHECK(ctl_res.code == "COLOCATED_UNIT");
      CHECK(ctl_res.message.size() >= 900U);
      CHECK(ctl_res.message.size() <= 1024U);
      CHECK_FALSE(ctl_res.hint.empty());
      CHECK(ctl_res.hint.size() <= 512U);

      const bool stopped_codec = Launcher::stop_instance("codec-hardened", 6000U, &err, tr);
      CHECK(stopped_codec);
      if (!stopped_codec) {
        srv_l.request_stop();
      }
      if (srv_th.joinable()) {
        srv_th.join();
      }
      CHECK(serve_rc.load(std::memory_order_acquire) == 0);
#endif
    }

    SUBCASE("resolve_url_respects_path_boundaries_and_merges_query_parameters") {
      LauncherScheduler sched;
      REQUIRE(sched.start());
      LauncherContext::InitData init;
      init.name = "remap-edge";
      init.scheduler = &sched;
      init.remaps = {
          {"intra://sensor", "shm2://hw/sensor"},
          {"dds://cam/raw", "dds://cam/rect?qos=reliable"},
          {"dds://exact/topic", "dds://target?domain=3"},
      };
      LauncherContext ctx(std::move(init));

      CHECK(ctx.resolve_url("intra://sensor_calib/imu") == "intra://sensor_calib/imu");
      CHECK(ctx.resolve_url("intra://sensor") == "shm2://hw/sensor");
      CHECK(ctx.resolve_url("intra://sensor#raw") == "shm2://hw/sensor#raw");
      CHECK(ctx.resolve_url("intra://sensor/lidar") == "shm2://hw/sensor/lidar");
      CHECK(ctx.resolve_url("intra://sensor?qos=fast") == "shm2://hw/sensor?qos=fast");

      CHECK(ctx.resolve_url("dds://cam/raw?domain=7") == "dds://cam/rect?qos=reliable&domain=7");
      CHECK(ctx.resolve_url("dds://cam/raw/left?domain=7") == "dds://cam/rect/left?qos=reliable&domain=7");
      CHECK(ctx.resolve_url("dds://cam/raw?qos=best_effort&domain=7#ch0") ==
            "dds://cam/rect?qos=reliable&domain=7#ch0");
      CHECK(ctx.resolve_url("dds://exact/topic?qos=method") == "dds://target?domain=3&qos=method");
      CHECK(ctx.resolve_url("dds://exact/topic?domain=9&qos=method#f1") == "dds://target?domain=3&qos=method#f1");

      sched.stop();
    }

    SUBCASE("component_multi_mode_long_on_proc_drains_safely_on_destruction_and_bounds_channel_url") {
      std::atomic<bool> entered_proc{false};
      std::atomic<bool> finished_proc{false};

      class SlowMultiComponent final : public LauncherComponent<std::string> {
       public:
        SlowMultiComponent(const std::string& url, std::atomic<bool>& entered, std::atomic<bool>& finished)
            : LauncherComponent({url}), entered_(entered), finished_(finished), canary_(0x123456789ABCDEF0ULL) {}

        ~SlowMultiComponent() override { canary_ = 0ULL; }

       protected:
        void on_proc(LauncherContext& ctx, const std::string& msg) override {
          (void)ctx;
          (void)msg;
          entered_.store(true, std::memory_order_release);
          std::this_thread::sleep_for(std::chrono::milliseconds(2250));
          CHECK(canary_ == 0x123456789ABCDEF0ULL);
          finished_.store(true, std::memory_order_release);
        }

       private:
        std::atomic<bool>& entered_;
        std::atomic<bool>& finished_;
        uint64_t canary_;
      };

      const std::string topic = "intra://comp_slow_multi_" + Uuid::random_hex(6);
      LauncherScheduler::Config scfg;
      scfg.name = "slow-multi-comp";
      scfg.mode = LauncherScheduler::Mode::kMulti;
      scfg.threads = 2U;
      LauncherScheduler sched(scfg);
      REQUIRE(sched.start());

      LauncherContext::InitData init;
      init.name = "slow-comp";
      init.scheduler = &sched;
      LauncherContext ctx(std::move(init));

      {
        auto comp = std::make_unique<SlowMultiComponent>(topic, entered_proc, finished_proc);
        CHECK(comp->channel_url(99U).empty());
        REQUIRE(comp->on_init(ctx));
        CHECK(comp->channel_url(0U) == topic);
        CHECK(comp->channel_url(1U).empty());
        REQUIRE(comp->on_start(ctx));

        Publisher<std::string> pub(topic);
        REQUIRE(pub.has_inited());
        REQUIRE(pub.publish(std::string("trigger")));
        REQUIRE(wait_for_condition([&entered_proc]() { return entered_proc.load(std::memory_order_acquire); }, 1500));

        comp->on_stop(ctx);
        comp.reset();
        CHECK(finished_proc.load(std::memory_order_acquire));
      }

      sched.stop();

      {
        class FastMultiComp final : public LauncherComponent<std::string> {
         public:
          explicit FastMultiComp(const std::string& url) : LauncherComponent({url}) {}

         protected:
          void on_proc(LauncherContext& c, const std::string& msg) override {
            (void)c;
            (void)msg;
          }
        };

        const std::string qtopic = "intra://comp_1w_queued_" + Uuid::random_hex(6);
        LauncherScheduler::Config one_cfg;
        one_cfg.name = "one-worker-multi";
        one_cfg.mode = LauncherScheduler::Mode::kMulti;
        one_cfg.threads = 1U;
        LauncherScheduler one_sched(one_cfg);
        REQUIRE(one_sched.start());

        LauncherContext::InitData one_init;
        one_init.name = "one-comp";
        one_init.scheduler = &one_sched;
        LauncherContext one_ctx(std::move(one_init));

        auto one_comp = std::make_unique<FastMultiComp>(qtopic);
        REQUIRE(one_comp->on_init(one_ctx));
        REQUIRE(one_comp->on_start(one_ctx));

        Publisher<std::string> qpub(qtopic);
        REQUIRE(qpub.has_inited());

        std::atomic<bool> stop_done{false};
        REQUIRE(one_sched.post([&one_comp, &one_ctx, &qpub, &stop_done]() {
          (void)qpub.publish(std::string("queued-behind-me"));
          one_comp->on_stop(one_ctx);
          stop_done.store(true, std::memory_order_release);
        }));
        CHECK(wait_for_condition([&stop_done]() { return stop_done.load(std::memory_order_acquire); }, 1500));
        one_comp.reset();
        one_sched.stop();
      }

      {
        class BatchRepostComp final : public LauncherComponent<std::string> {
         public:
          BatchRepostComp(const std::string& url, std::atomic<int>& seen)
              : LauncherComponent({url}, MessageLoop::kNoPriority, false, 32U), seen_(seen) {}

         protected:
          void on_proc(LauncherContext& c, const std::string& msg) override {
            (void)c;
            (void)msg;
            const int n = seen_.fetch_add(1, std::memory_order_acq_rel) + 1;

            if (n == 8) {
              std::this_thread::sleep_for(std::chrono::milliseconds(3));
            }
          }

         private:
          std::atomic<int>& seen_;
        };

        LauncherScheduler::Config bcfg;
        bcfg.name = "batch-repost-stop";
        bcfg.mode = LauncherScheduler::Mode::kMulti;
        bcfg.threads = 2U;
        LauncherScheduler bsched(bcfg);
        REQUIRE(bsched.start());

        for (int round = 0; round < 12; ++round) {
          const std::string btopic = "intra://comp_batch_repost_" + std::to_string(round) + "_" + Uuid::random_hex(4);
          std::atomic<int> seen{0};
          LauncherContext::InitData binit;
          binit.name = "batch-comp";
          binit.scheduler = &bsched;
          auto bctx = std::make_unique<LauncherContext>(std::move(binit));
          auto bcomp = std::make_unique<BatchRepostComp>(btopic, seen);
          REQUIRE(bcomp->on_init(*bctx));
          REQUIRE(bcomp->on_start(*bctx));

          Publisher<std::string> bpub(btopic);
          REQUIRE(bpub.has_inited());
          for (int k = 0; k < 16; ++k) {
            REQUIRE(bpub.publish("m" + std::to_string(k)));
          }
          CHECK(wait_for_condition([&seen]() { return seen.load(std::memory_order_acquire) >= 8; }, 1500));
          bcomp->on_stop(*bctx);
          bcomp.reset();
          bctx.reset();
        }

        bsched.stop();
      }
    }

    SUBCASE("scheduler_self_stop_immediate_restart_multi_affinity_and_timer_slot_limits") {
      LauncherScheduler::Config scfg;
      scfg.name = "self-stop-race";
      LauncherScheduler sched(scfg);
      CHECK(sched.policy_applied());
      CHECK(sched.affinity_applied());

      for (int iter = 0; iter < 15; ++iter) {
        REQUIRE(sched.start());
        std::atomic<bool> self_stopped{false};
        REQUIRE(sched.post([&sched, &self_stopped]() {
          sched.stop();
          self_stopped.store(true, std::memory_order_release);
        }));
        REQUIRE(wait_for_condition(
            [&sched, &self_stopped]() { return self_stopped.load(std::memory_order_acquire) && !sched.is_running(); },
            2000));
      }

      LauncherScheduler::Config mcfg;
      mcfg.name = "multi-worker-tune";
      mcfg.mode = LauncherScheduler::Mode::kMulti;
      mcfg.threads = 2U;
      mcfg.cpu_mask = 1U;
      LauncherScheduler msched(mcfg);
      REQUIRE(msched.start());
      std::atomic<int> done_workers{0};
      std::atomic<int> pinned_workers{0};
      for (int i = 0; i < 4; ++i) {
        auto worker_fn = [&done_workers, &pinned_workers]() {
#if defined(__linux__) && !defined(__ANDROID__)
          cpu_set_t mask;
          CPU_ZERO(&mask);
          if (::sched_getaffinity(0, sizeof(cpu_set_t), &mask) == 0 && CPU_COUNT(&mask) == 1 && CPU_ISSET(0, &mask)) {
            pinned_workers.fetch_add(1, std::memory_order_relaxed);
          }
#else
          (void)pinned_workers;
#endif
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
          done_workers.fetch_add(1, std::memory_order_acq_rel);
        };
        REQUIRE(msched.post(std::move(worker_fn)));
      }
      REQUIRE(
          wait_for_condition([&done_workers]() { return done_workers.load(std::memory_order_acquire) == 4; }, 2000));
#if defined(__linux__) && !defined(__ANDROID__)
      if (msched.affinity_applied()) {
        CHECK(pinned_workers.load(std::memory_order_relaxed) == 4);
      }
#endif

      {
        LauncherContext::InitData cinit;
        cinit.name = "timer-cap-ctx";
        cinit.scheduler = &msched;
        LauncherContext ctx(std::move(cinit));

        const auto wtid =
            ctx.post_delayed(5000U, []() {}, MessageLoop::kNoPriority, LauncherScheduler::TimerBackend::kWheel);
        REQUIRE(wtid > 0);
        CHECK(ctx.cancel_timer(wtid));

        std::vector<LauncherScheduler::TimerId> tids;
        bool saw_zero = false;
        for (int i = 0; i < 120; ++i) {
          const auto tid = ctx.add_timer(1000U, []() {}, true);
          if (tid > 0) {
            tids.push_back(tid);
          } else {
            saw_zero = true;
            break;
          }
        }
        CHECK(saw_zero);
        for (const auto tid : tids) {
          CHECK(ctx.cancel_timer(tid));
        }
        const auto reused_tid = ctx.add_timer(1000U, []() {}, true);
        CHECK(reused_tid > 0);
        if (reused_tid > 0) {
          CHECK(ctx.cancel_timer(reused_tid));
        }
      }

      msched.stop();
    }

    SUBCASE("hanging_on_init_respects_start_timeout_and_request_stop_without_deadlock") {
      {
        const std::string toml =
            "[launcher]\nname = \"init-timeout\"\nstart_timeout_ms = 200\nstop_timeout_ms = 200\n"
            "plugin_dirs = [\"" +
            escape_toml_str(plugin_dir_path()) +
            "\"]\n[proxy]\nenabled = false\n"
            "[[module]]\nname = \"hung_init\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"plugin\"\nparams = { init_wait_ms = 5000, init_respect_cancel = true }\n";

        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        ElapsedTimer clock;
        clock.start();
        CHECK_FALSE(l.start({}, &err));
        CHECK(clock.get() < 2500);
        CHECK(err.find("timed out") != std::string::npos);
        l.stop();
      }

      {
        const std::string trace_file = make_temp_path("init_cancel", ".log");
        ScopedRemoveFile clean_trace(trace_file);
        const std::string toml =
            "[launcher]\nname = \"init-stop-cancel\"\nstart_timeout_ms = 8000\nstop_timeout_ms = 500\n"
            "plugin_dirs = [\"" +
            escape_toml_str(plugin_dir_path()) +
            "\"]\n[proxy]\nenabled = false\n"
            "[[module]]\nname = \"cancel_me\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"plugin\"\nparams = { trace_file = \"" +
            escape_toml_str(trace_file) + "\", init_wait_ms = 6000, init_respect_cancel = true }\n";

        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        std::thread stopper([&l, &trace_file]() {
          if (wait_for_condition([&trace_file]() { return !read_lines(trace_file).empty(); }, 2000)) {
            l.request_stop();
          }
        });
        ElapsedTimer clock;
        clock.start();
        CHECK_FALSE(l.start({}, &err));
        CHECK(clock.get() < 3000);
        stopper.join();
        l.stop();
        const auto lines = read_lines(trace_file);
        bool saw_cancelled = false;
        for (const auto& line : lines) {
          if (line.find("init_cancelled:cancel_me") != std::string::npos) {
            saw_cancelled = true;
          }
        }
        CHECK(saw_cancelled);
      }

      {
        const std::string late_trace = make_temp_path("init_no_start", ".log");
        ScopedRemoveFile clean_late(late_trace);
        const std::string toml =
            "[launcher]\nname = \"init-late-no-start\"\nstart_timeout_ms = 120\nstop_timeout_ms = 120\n"
            "plugin_dirs = [\"" +
            escape_toml_str(plugin_dir_path()) +
            "\"]\n[proxy]\nenabled = false\n"
            "[[module]]\nname = \"late_mod\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"plugin\"\nparams = { trace_file = \"" +
            escape_toml_str(late_trace) + "\", init_wait_ms = 450, init_respect_cancel = false }\n";

        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        CHECK_FALSE(l.start({}, &err));
        std::this_thread::sleep_for(std::chrono::milliseconds(350));
        l.stop();

        const auto lines = read_lines(late_trace);
        bool saw_init = false;
        bool saw_start = false;
        for (const auto& line : lines) {
          if (Helpers::has_startwith(line, "init:late_mod:")) {
            saw_init = true;
          }
          if (Helpers::has_startwith(line, "start:late_mod")) {
            saw_start = true;
          }
        }
        CHECK(saw_init);
        CHECK_FALSE(saw_start);
      }

      {
        const std::string toml =
            "[launcher]\nname = \"proc-init-timeout\"\ndomain_id = 184\nsecurity = false\n"
            "start_timeout_ms = 5000\nstop_timeout_ms = 200\n"
            "plugin_dirs = [\"" +
            escape_toml_str(plugin_dir_path()) +
            "\"]\n[proxy]\nenabled = false\n"
            "[[module]]\nname = \"proc_hung\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\nstart_timeout_ms = 200\n"
            "params = { init_wait_ms = 4000, init_respect_cancel = true }\n";

        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        Launcher::Config cfg = l.config();
        cfg.host_bin = launcher_server_bin();
        REQUIRE(l.set_config(std::move(cfg), &err));
        ElapsedTimer clock;
        clock.start();
        CHECK_FALSE(l.start({}, &err));
        CHECK(clock.get() < 2500);
        CHECK(err.find("200ms") != std::string::npos);
        l.stop();
      }
    }

    SUBCASE("shared_host_unwatched_sibling_raw_process_stdin_open_and_host_spec_size_limit") {
      {
        const std::string toml =
            "[launcher]\nname = \"shared-wd-optout\"\ndomain_id = 185\nsecurity = false\n"
            "plugin_dirs = [\"" +
            escape_toml_str(plugin_dir_path()) +
            "\"]\n[proxy]\nenabled = false\n"
            "[[group]]\nname = \"g_optout\"\n"
            "[[module]]\nname = \"watched_peer\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\ngroup = \"g_optout\"\nrequired = true\nperiod_ms = 25\nwatchdog_ms = 220\n"
            "params = { heartbeat = true }\n"
            "[[module]]\nname = \"unwatched_peer\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\ngroup = \"g_optout\"\nrequired = true\nwatchdog_ms = 0\n";

        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        Launcher::Config cfg = l.config();
        cfg.host_bin = launcher_server_bin();
        REQUIRE(l.set_config(std::move(cfg), &err));
        REQUIRE(l.start({}, &err));
        std::thread waiter([&l]() { (void)l.wait(); });

        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        const auto w_st = find_unit_status(l, "watched_peer");
        const auto u_st = find_unit_status(l, "unwatched_peer");
        REQUIRE(w_st.has_value());
        REQUIRE(u_st.has_value());
        CHECK(w_st->state == Launcher::UnitState::kRunning);
        CHECK(u_st->state == Launcher::UnitState::kRunning);
        CHECK(w_st->restart_count == 0U);
        l.request_stop();
        waiter.join();
        l.stop();
      }

#ifndef _WIN32
      if (::access("/bin/cat", X_OK) == 0) {
        const std::string toml =
            "[launcher]\nname = \"raw-stdin-open\"\n[proxy]\nenabled = false\n"
            "[[process]]\nname = \"stdin_holder\"\ncmd = \"/bin/cat\"\n";

        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        REQUIRE(l.start({}, &err));
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        const auto st = find_unit_status(l, "stdin_holder");
        REQUIRE(st.has_value());
        CHECK(st->state == Launcher::UnitState::kRunning);
        CHECK(st->restart_count == 0U);
        l.stop();
        const auto stopped_st = find_unit_status(l, "stdin_holder");
        REQUIRE(stopped_st.has_value());
        CHECK(stopped_st->state == Launcher::UnitState::kStopped);
      }
#endif

      {
        Launcher::Config huge_cfg;
        huge_cfg.name = "huge-host-spec";
        huge_cfg.proxy.enabled = false;
        Launcher::ModuleSpec huge_mod;
        huge_mod.name = "huge_mod";
        huge_mod.lib = "vlink_launcher_test_plugin";
        huge_mod.class_name = "ProbeModule";
        huge_mod.mode = Launcher::UnitMode::kProcess;
        huge_mod.params_json = "{\"blob\":\"" + std::string(4U * 1024U * 1024U + 4096U, 'z') + "\"}";
        huge_cfg.modules.push_back(std::move(huge_mod));

        Launcher huge_l;
        std::string err;
        CHECK_FALSE(huge_l.set_config(std::move(huge_cfg), &err));
        CHECK(err.find("4 MiB") != std::string::npos);
      }

      {
        const std::string toml =
            "[launcher]\nname = \"standalone-short-wd\"\ndomain_id = 186\nsecurity = false\n"
            "[proxy]\nenabled = false\n"
            "[[process]]\nname = \"fast_sa\"\ncmd = \"" +
            escape_toml_str(standalone_test_bin()) +
            "\"\nargs = [\"--period-ms\", \"5\"]\nnotify_ready = true\nwatchdog_ms = 45\n";

        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        REQUIRE(l.start({}, &err));
        std::thread waiter([&l]() { (void)l.wait(); });

        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const auto st = find_unit_status(l, "fast_sa");
        REQUIRE(st.has_value());
        CHECK(st->state == Launcher::UnitState::kRunning);
        CHECK(st->restart_count == 0U);
        l.request_stop();
        waiter.join();
        l.stop();
      }
    }

    SUBCASE("default_dedicated_module_scheduler_and_shared_host_watchdog_isolation_and_required_stop") {
      {
        const std::string manifest = make_temp_path("auto_ded", ".toml");
        ScopedRemoveFile clean_manifest(manifest);
        {
          std::ofstream ofs(manifest);
          ofs << "[launcher]\nname = \"auto-ded\"\nplugin_dirs = [\"" << escape_toml_str(plugin_dir_path())
              << "\"]\n[proxy]\nenabled = false\n"
              << "[[group]]\nname = \"solo_grp\"\n"
              << "[[module]]\nname = \"m_auto\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
              << "mode = \"process\"\ngroup = \"solo_grp\"\n"
              << "[module.scheduler]\nqueue = \"lockfree\"\n";
        }

        Process insp;
        insp.set_inherit_environment(true);
        insp.set_process_mode(Process::kMergedMode);
        insp.start(launcher_cli_bin(), {"inspect", "--json", manifest});
        REQUIRE(insp.wait_for_finished(5000));
        CHECK(insp.get_exit_code() == 0);
        std::string insp_out;
        (void)insp.read_all_output(insp_out);
        const auto jdoc = nlohmann::json::parse(insp_out, nullptr, false);
        REQUIRE(jdoc.is_object());
        REQUIRE(jdoc["hosts"].size() == 1U);
        CHECK(jdoc["hosts"][0]["host_key"] == "host:group:solo_grp");

        Launcher l;
        std::string err;
        REQUIRE(l.load_file(manifest, &err));
        Launcher::Filter as_plugin;
        as_plugin.mode = Launcher::UnitMode::kPlugin;
        REQUIRE(l.validate(as_plugin, &err));
        REQUIRE(l.start(as_plugin, &err));
        const auto st = find_unit_status(l, "m_auto");
        REQUIRE(st.has_value());
        CHECK(st->host_key == "<dedicated:m_auto>");
        l.stop();
      }

      {
        const std::string toml =
            "[launcher]\nname = \"shared-wd-iso\"\ndomain_id = 181\nsecurity = false\n"
            "plugin_dirs = [\"" +
            escape_toml_str(plugin_dir_path()) +
            "\"]\n[proxy]\nenabled = false\n"
            "[[group]]\nname = \"g_iso\"\n"
            "[[module]]\nname = \"req_alive\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\ngroup = \"g_iso\"\nrequired = true\nperiod_ms = 25\nwatchdog_ms = 800\n"
            "params = { heartbeat = true, status_text = \"healthy\" }\n"
            "[[module]]\nname = \"opt_stalled\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\ngroup = \"g_iso\"\nrequired = false\nperiod_ms = 25\nwatchdog_ms = 180\n"
            "params = { heartbeat = true, heartbeat_limit = 1 }\n";

        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        REQUIRE(l.start({}, &err));

        REQUIRE(wait_for_condition(
            [&l]() {
              const auto opt = find_unit_status(l, "opt_stalled");
              return opt.has_value() && opt->state == Launcher::UnitState::kFailed;
            },
            3500));

        const auto req = find_unit_status(l, "req_alive");
        REQUIRE(req.has_value());
        CHECK(req->state == Launcher::UnitState::kRunning);
        CHECK(req->status_text == "healthy");
        l.stop();
      }

      {
        const std::string toml =
            "[launcher]\nname = \"shared-req-stop\"\ndomain_id = 182\nsecurity = false\n"
            "plugin_dirs = [\"" +
            escape_toml_str(plugin_dir_path()) +
            "\"]\n[proxy]\nenabled = false\n"
            "[[group]]\nname = \"g_stop\"\n"
            "[[module]]\nname = \"req_stopper\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\ngroup = \"g_stop\"\nrequired = true\nperiod_ms = 20\n"
            "params = { auto_stop_after = 3 }\n"
            "[[module]]\nname = \"opt_peer\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\ngroup = \"g_stop\"\nrequired = false\nperiod_ms = 40\n";

        Launcher l;
        std::string err;
        REQUIRE(l.load_toml(toml, "", &err));
        REQUIRE(l.start({}, &err));
        const int rc = l.wait();
        CHECK(rc == 0);
      }
    }

#ifdef VLINK_ENABLE_COROUTINE
    SUBCASE("coroutine_delay_ms_wakes_immediately_on_module_and_scheduler_cancellation") {
      class SleepingCoroModule final : public LauncherCoroutineModule {
       public:
        explicit SleepingCoroModule(std::atomic<bool>& entered, std::atomic<bool>& stopped)
            : entered_(entered), stopped_(stopped) {}

       protected:
        Co::Task<void> on_run(LauncherContext& ctx) override {
          entered_.store(true, std::memory_order_release);
          while (!ctx.cancellation_token().is_cancellation_requested()) {
            co_await ctx.delay_ms(15000U);
          }
        }

        void on_coro_stop(LauncherContext& ctx) override {
          (void)ctx;
          stopped_.store(true, std::memory_order_release);
        }

       private:
        std::atomic<bool>& entered_;
        std::atomic<bool>& stopped_;
      };

      std::atomic<bool> entered{false};
      std::atomic<bool> coro_stopped{false};
      LauncherScheduler sched;
      REQUIRE(sched.start());

      CancellationSource csrc;
      LauncherContext::InitData init;
      init.name = "sleep-coro";
      init.scheduler = &sched;
      init.cancellation_token = csrc.token();
      LauncherContext ctx(std::move(init));

      SleepingCoroModule mod(entered, coro_stopped);
      REQUIRE(mod.on_init(ctx));
      REQUIRE(mod.on_start(ctx));
      REQUIRE(wait_for_condition([&entered]() { return entered.load(std::memory_order_acquire); }, 1500));

      ElapsedTimer timer;
      timer.start();
      csrc.request_cancel();
      REQUIRE(wait_for_condition([&ctx]() { return ctx.active_coroutines() == 0U; }, 1000));
      mod.on_stop(ctx);
      CHECK(timer.get() < 1000);
      CHECK(coro_stopped.load(std::memory_order_acquire));

      {
        auto suspended_h = sched.delay_ms(30U).release();
        REQUIRE(static_cast<bool>(suspended_h));
        suspended_h.resume();
        suspended_h.destroy();
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
      }

      std::atomic<bool> sched_coro_entered{false};
      std::atomic<bool> sched_resumed_on_loop{false};
      REQUIRE(sched.co_spawn(wait_sched_delay_coro(&sched, &sched_coro_entered, &sched_resumed_on_loop)));
      REQUIRE(wait_for_condition([&sched_coro_entered]() { return sched_coro_entered.load(std::memory_order_acquire); },
                                 1000));

      ElapsedTimer stop_timer;
      stop_timer.start();
      sched.stop();
      CHECK(stop_timer.get() < 1000);
      CHECK(sched.active_coroutines() == 0U);
      CHECK(sched_resumed_on_loop.load(std::memory_order_acquire));
    }
#endif

    SUBCASE("status_does_not_mask_watchdog_colocated_delay_numeric_target_and_aggregate_group") {
      {
        Launcher::Config bad_cfg;
        bad_cfg.name.clear();
        Launcher bad_l;
        std::string bad_err;
        CHECK_FALSE(bad_l.set_config(bad_cfg, &bad_err));
        CHECK_FALSE(bad_err.empty());
      }

      {
        const std::string agg_toml =
            "[launcher]\nname = \"agg-group-test\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
            "\"]\n[proxy]\nenabled = false\n"
            "[[group]]\nname = \"sensors\"\n"
            "[[group]]\nname = \"aggregate\"\ndepends_on = [\"sensors\"]\n"
            "[[module]]\nname = \"cam\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "group = \"sensors\"\n"
            "[[module]]\nname = \"unrelated\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n";
        Launcher agg_l;
        std::string agg_err;
        REQUIRE(agg_l.load_toml(agg_toml, "", &agg_err));
        Launcher::Filter agg_filter;
        agg_filter.groups = {"aggregate"};
        REQUIRE(agg_l.validate(agg_filter, &agg_err));
        const auto agg_order = agg_l.startup_order(agg_filter);
        REQUIRE(agg_order.size() == 1U);
        CHECK(agg_order[0] == "cam");
      }

#ifndef _WIN32
      {
        const std::string status_wd_toml =
            "[launcher]\nname = \"status-no-hb-mask\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
            "\"]\nstop_timeout_ms = 400\n[proxy]\nenabled = false\n"
            "[[module]]\nname = \"status_spammer\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\nrequired = true\nperiod_ms = 25\nwatchdog_ms = 200\nrestart = \"no\"\n"
            "params = { heartbeat = true, heartbeat_limit = 1, tick_set_status = true }\n";
        Launcher wd_l;
        std::string wd_err;
        REQUIRE(wd_l.load_toml(status_wd_toml, "", &wd_err));
        Launcher::Config wd_cfg = wd_l.config();
        wd_cfg.host_bin = launcher_server_bin();
        REQUIRE(wd_l.set_config(std::move(wd_cfg), &wd_err));
        REQUIRE(wd_l.start({}, &wd_err));
        ElapsedTimer wd_timer;
        wd_timer.start();
        const int wd_rc = wd_l.wait();
        CHECK(wd_rc == 1);
        CHECK(wd_timer.get() < 3500);
        const auto st = find_unit_status(wd_l, "status_spammer");
        REQUIRE(st.has_value());
        CHECK(st->state == Launcher::UnitState::kFailed);
        CHECK(st->last_error.find("Watchdog") != std::string::npos);
        wd_l.stop();
      }

      {
        const std::string delay_trace = make_temp_path("colocated_delay", ".log");
        ScopedRemoveFile clean_delay(delay_trace);
        const std::string delay_toml =
            "[launcher]\nname = \"colocated-member-delay\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
            "\"]\n[proxy]\nenabled = false\n"
            "[[group]]\nname = \"g_delay\"\n"
            "[[module]]\nname = \"mod_a\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\ngroup = \"g_delay\"\ndelay_ms = 0\n"
            "params = { trace_file = \"" +
            escape_toml_str(delay_trace) +
            "\", record_start_ts = true }\n"
            "[[module]]\nname = \"mod_b\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\ngroup = \"g_delay\"\ndepends_on = [\"mod_a\"]\ndelay_ms = 260\n"
            "params = { trace_file = \"" +
            escape_toml_str(delay_trace) + "\", record_start_ts = true }\n";
        Launcher dl_l;
        std::string dl_err;
        REQUIRE(dl_l.load_toml(delay_toml, "", &dl_err));
        Launcher::Config dl_cfg = dl_l.config();
        dl_cfg.host_bin = launcher_server_bin();
        REQUIRE(dl_l.set_config(std::move(dl_cfg), &dl_err));
        REQUIRE(dl_l.start({}, &dl_err));
        dl_l.stop();

        uint64_t ts_a = 0U;
        uint64_t ts_b = 0U;
        for (const auto& line : read_lines(delay_trace)) {
          if (Helpers::has_startwith(line, "start_ts:mod_a:")) {
            ts_a = static_cast<uint64_t>(std::stoull(line.substr(15)));
          } else if (Helpers::has_startwith(line, "start_ts:mod_b:")) {
            ts_b = static_cast<uint64_t>(std::stoull(line.substr(15)));
          }
        }
        REQUIRE(ts_a > 0U);
        REQUIRE(ts_b >= ts_a);
        CHECK((ts_b - ts_a) >= 220U);
      }

      {
        const std::filesystem::path tmp_cwd =
            std::filesystem::temp_directory_path() / ("vlink_path_check_" + Uuid::random_hex(8));
        std::filesystem::create_directories(tmp_cwd);
        const std::filesystem::path local_bin = tmp_cwd / "local_probe_tool";
        {
          std::ofstream ofs(local_bin);
          ofs << "#!/bin/sh\nexit 0\n";
        }
        std::filesystem::permissions(local_bin,
                                     std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
                                         std::filesystem::perms::owner_exec,
                                     std::filesystem::perm_options::replace);

        Launcher::Config dep_cfg;
        dep_cfg.name = "posix-path-check";
        dep_cfg.proxy.enabled = false;

        Launcher::ProcessSpec empty_path_proc;
        empty_path_proc.name = "empty_path";
        empty_path_proc.cmd = "sh";
        empty_path_proc.env["PATH"] = "";
        dep_cfg.processes.push_back(empty_path_proc);

        Launcher dep_l;
        std::string dep_err;
        REQUIRE(dep_l.set_config(dep_cfg, &dep_err));
        std::vector<Launcher::DeploymentCheckItem> items;
        CHECK_FALSE(dep_l.validate_deployment({}, items, &dep_err));

        dep_cfg.processes.clear();
        Launcher::ProcessSpec empty_cwd_proc;
        empty_cwd_proc.name = "empty_path_cwd";
        empty_cwd_proc.cmd = "local_probe_tool";
        empty_cwd_proc.cwd = Helpers::path_to_string(tmp_cwd);
        empty_cwd_proc.env["PATH"] = "";
        dep_cfg.processes.push_back(empty_cwd_proc);
        REQUIRE(dep_l.set_config(dep_cfg, &dep_err));
        CHECK(dep_l.validate_deployment({}, items, &dep_err));

        dep_cfg.processes.clear();
        Launcher::ProcessSpec colon_proc;
        colon_proc.name = "colon_cwd";
        colon_proc.cmd = "local_probe_tool";
        colon_proc.cwd = Helpers::path_to_string(tmp_cwd);
        colon_proc.env["PATH"] = ":/nonexistent_dir_xyz";
        dep_cfg.processes.push_back(colon_proc);
        REQUIRE(dep_l.set_config(dep_cfg, &dep_err));
        CHECK(dep_l.validate_deployment({}, items, &dep_err));

        std::error_code ec;
        std::filesystem::remove_all(tmp_cwd, ec);
      }
#endif

      {
        Launcher::TransportConfig bad_tr;
        bad_tr.status_url = "dds://";
        std::string ready_err;
        ElapsedTimer fast_clock;
        fast_clock.start();
        CHECK_FALSE(Launcher::wait_instance_ready("98765", "", 4000U, nullptr, &ready_err, bad_tr));
        CHECK(fast_clock.get() < 800);
        CHECK_FALSE(Helpers::has_startwith(ready_err, "Timed out"));
      }

#ifdef VLINK_SUPPORT_DDS
      {
        const std::string uid = Uuid::random_hex(6);
        Launcher::TransportConfig tr;
        tr.domain_id = 186;
        tr.security = false;
        tr.announce_url = "dds://vlink_num_" + uid + "/ann";
        tr.status_url = "dds://vlink_num_" + uid + "/st";
        tr.control_url = "dds://vlink_num_" + uid + "/ctl";

        Launcher::Config num_cfg;
        num_cfg.name = "987654";
        num_cfg.proxy.enabled = false;
        num_cfg.transport = tr;
        num_cfg.plugin_dirs = {plugin_dir_path()};
        Launcher::ModuleSpec m;
        m.name = "m_num";
        m.lib = "vlink_launcher_test_plugin";
        m.class_name = "ProbeModule";
        num_cfg.modules.push_back(m);

        Launcher num_srv;
        std::string num_err;
        REQUIRE(num_srv.set_config(num_cfg, &num_err));
        std::atomic<int> srv_rc{-1};
        std::thread srv_th([&num_srv, &srv_rc]() { srv_rc.store(num_srv.serve({}, true), std::memory_order_release); });
        struct NumGuard final {
          Launcher& l;
          std::thread& t;
          ~NumGuard() {
            l.request_stop();
            if (t.joinable()) {
              t.join();
            }
          }
        } guard{num_srv, srv_th};

        REQUIRE(Launcher::wait_instance_ready("987654", "m_num", 5000U, nullptr, &num_err, tr));
        Launcher::InstanceInfo num_info;
        REQUIRE(Launcher::query_instance("987654", num_info, &num_err, tr));
        CHECK(num_info.name == "987654");
        const bool stopped_num = Launcher::stop_instance("987654", 2500U, &num_err, tr);
        CHECK(stopped_num);
        if (!stopped_num) {
          num_srv.request_stop();
        }
        srv_th.join();
        CHECK(srv_rc.load(std::memory_order_acquire) == 0);
      }
#endif

      {
        const std::string arm_trace = make_temp_path("shared_det_wd_arm", ".log");
        ScopedRemoveFile clean_arm(arm_trace);
        const std::string arm_toml =
            "[launcher]\nname = \"shared-det-wd-arm\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
            "\"]\n[proxy]\nenabled = false\n[scheduler]\nmode = \"deterministic\"\ntick_ms = 25\n"
            "[[module]]\nname = \"early_dag\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"plugin\"\nrequired = true\nwatchdog_ms = 160\n"
            "params = { trace_file = \"" +
            escape_toml_str(arm_trace) +
            "\", heartbeat = true }\n"
            "[[module]]\nname = \"slow_tail\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"plugin\"\ndepends_on = [\"early_dag\"]\ndelay_ms = 340\n";

        Launcher arm_l;
        std::string arm_err;
        REQUIRE(arm_l.load_toml(arm_toml, "", &arm_err));
        REQUIRE(arm_l.start({}, &arm_err));
        std::atomic<int> arm_rc{-99};
        std::thread arm_waiter([&arm_l, &arm_rc]() { arm_rc.store(arm_l.wait(), std::memory_order_release); });
        std::this_thread::sleep_for(std::chrono::milliseconds(260));
        const auto early_st = find_unit_status(arm_l, "early_dag");
        REQUIRE(early_st.has_value());
        CHECK(early_st->state == Launcher::UnitState::kRunning);
        arm_l.request_stop();
        arm_waiter.join();
        CHECK(arm_rc.load(std::memory_order_acquire) == 0);
        arm_l.stop();
        CHECK(has_line_prefix(read_lines(arm_trace), "tick:early_dag:3"));
      }

#ifndef _WIN32
      {
        const std::string host_to_toml =
            "[launcher]\nname = \"shared-host-member-timeout\"\nstart_timeout_ms = 5000\n"
            "plugin_dirs = [\"" +
            escape_toml_str(plugin_dir_path()) +
            "\"]\n[proxy]\nenabled = false\n"
            "[[group]]\nname = \"g_mixed_to\"\n"
            "[[module]]\nname = \"fast_member\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\ngroup = \"g_mixed_to\"\nstart_timeout_ms = 220\n"
            "[[module]]\nname = \"default_member\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
            "mode = \"process\"\ngroup = \"g_mixed_to\"\ndepends_on = [\"fast_member\"]\n"
            "params = { init_wait_ms = 380, init_respect_cancel = true }\n";

        Launcher hto_l;
        std::string hto_err;
        REQUIRE(hto_l.load_toml(host_to_toml, "", &hto_err));
        Launcher::Config hto_cfg = hto_l.config();
        hto_cfg.host_bin = launcher_server_bin();
        REQUIRE(hto_l.set_config(std::move(hto_cfg), &hto_err));
        REQUIRE(hto_l.start({}, &hto_err));
        const auto def_st = find_unit_status(hto_l, "default_member");
        REQUIRE(def_st.has_value());
        CHECK(def_st->state == Launcher::UnitState::kRunning);
        hto_l.stop();
      }
#endif
    }

#ifdef VLINK_ENABLE_COROUTINE
    SUBCASE("cross_scheduler_co_step_executes_sequential_dag_on_target_loop_thread") {
      LauncherScheduler::Config cfg_a;
      cfg_a.name = "cross_a";
      cfg_a.mode = LauncherScheduler::Mode::kSingle;
      LauncherScheduler sched_a(cfg_a);

      LauncherScheduler::Config cfg_b;
      cfg_b.name = "cross_b";
      cfg_b.mode = LauncherScheduler::Mode::kSingle;
      LauncherScheduler sched_b(cfg_b);

      std::atomic<bool> ran_on_b{false};
      std::atomic<bool> ran_on_a{true};
      std::atomic<bool> after_hop_on_b{false};
      REQUIRE(sched_b.add_co_task("hop_node", [&sched_a]() -> Co::Task<void> {
        // NOLINTNEXTLINE(readability-static-accessed-through-instance)
        co_await Co::schedule(sched_a.loop(), MessageLoop::kNormalPriority);
      }));
      REQUIRE(sched_b.add_task("node_b",
                               [&sched_a, &sched_b, &ran_on_b, &ran_on_a, &after_hop_on_b]() {
                                 const bool on_b = sched_b.loop().is_in_same_thread();
                                 ran_on_b.store(on_b, std::memory_order_release);
                                 after_hop_on_b.store(on_b, std::memory_order_release);
                                 ran_on_a.store(sched_a.loop().is_in_same_thread(), std::memory_order_release);
                               },
                               {"hop_node"}));

      REQUIRE(sched_a.start());
      REQUIRE(sched_b.start());

      std::atomic<bool> orphan_delay_done{false};
      Co::Task<void> orphan_delay_task;
      {
        LauncherContext::InitData tmp_init;
        tmp_init.name = "ephemeral-ctx";
        tmp_init.scheduler = &sched_a;
        auto tmp_ctx = std::make_unique<LauncherContext>(std::move(tmp_init));
        orphan_delay_task = tmp_ctx->delay_ms(15U);
      }
      auto run_orphan_delay = [](Co::Task<void> t, std::atomic<bool>* done) -> Co::Task<void> {
        co_await std::move(t);
        done->store(true, std::memory_order_release);
      };
      REQUIRE(sched_a.co_spawn(run_orphan_delay(std::move(orphan_delay_task), &orphan_delay_done)));
      REQUIRE(wait_for_condition([&orphan_delay_done]() { return orphan_delay_done.load(std::memory_order_acquire); },
                                 2000));

      std::atomic<bool> cross_done{false};
      std::atomic<bool> cross_ok{false};
      auto driver_coro = [](LauncherScheduler* target, std::atomic<bool>* ok_out,
                            std::atomic<bool>* done_out) -> Co::Task<void> {
        const bool ok = co_await target->co_step();
        ok_out->store(ok, std::memory_order_release);
        done_out->store(true, std::memory_order_release);
      };

      REQUIRE(sched_a.co_spawn(driver_coro(&sched_b, &cross_ok, &cross_done)));
      REQUIRE(wait_for_condition([&cross_done]() { return cross_done.load(std::memory_order_acquire); }, 2000));
      CHECK(cross_ok.load(std::memory_order_acquire));
      CHECK(ran_on_b.load(std::memory_order_acquire));
      CHECK(after_hop_on_b.load(std::memory_order_acquire));
      CHECK_FALSE(ran_on_a.load(std::memory_order_acquire));

      sched_a.stop();
      sched_b.stop();
    }
#endif
  }
}

#endif

// NOLINTEND
