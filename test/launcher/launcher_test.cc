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
#include <fstream>
#include <future>
#include <memory>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <signal.h>
#endif

#if defined(__linux__) && !defined(__ANDROID__)
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cstdlib>
#endif

#include "../../src/external/launcher_api/server/launcher_protocol.h"
#include "./launcher_test_utils.h"
#include "vlink/base/deadline_timer.h"
#include "vlink/base/elapsed_timer.h"
#include "vlink/base/helpers.h"
#include "vlink/base/logger.h"
#include "vlink/base/process.h"
#include "vlink/base/timer.h"
#include "vlink/base/utils.h"
#include "vlink/base/uuid.h"
#include "vlink/external/launcher_api.h"
#include "vlink/external/launcher_server.h"
#include "vlink/publisher.h"
#include "vlink/server.h"

using namespace vlink;
using namespace vlink_launcher_test;

#if defined(VLINK_SUPPORT_DDS) || defined(VLINK_SUPPORT_DDSC) || defined(VLINK_SUPPORT_DDSR) || \
    defined(VLINK_SUPPORT_ZENOH) || defined(VLINK_SUPPORT_SHM2) || defined(VLINK_SUPPORT_SHM)
#define VLINK_TEST_HAS_CROSS_PROC 1
static constexpr Launcher::UnitMode kTestModuleModes[] = {Launcher::UnitMode::kPlugin, Launcher::UnitMode::kProcess};
#else
#define VLINK_TEST_HAS_CROSS_PROC 0
static constexpr Launcher::UnitMode kTestModuleModes[] = {Launcher::UnitMode::kPlugin};
#endif

static std::vector<std::string> read_lines(const std::string& path) {
  std::vector<std::string> lines;
  std::ifstream ifs(path);
  std::string line;

  while (std::getline(ifs, line)) {
    lines.emplace_back(std::move(line));
  }

  return lines;
}

static int find_line_index_prefix(const std::vector<std::string>& lines, const std::string& prefix) {
  for (size_t i = 0; i < lines.size(); ++i) {
    if (Helpers::has_startwith(lines[i], prefix)) {
      return static_cast<int>(i);
    }
  }

  return -1;
}

static bool has_line_prefix(const std::vector<std::string>& lines, const std::string& prefix) {
  return find_line_index_prefix(lines, prefix) >= 0;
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

static std::string standalone_test_bin() { return std::string(VLINK_LAUNCHER_TEST_STANDALONE_BIN); }

struct LauncherJoinGuard final {
  Launcher& launcher;
  std::thread& thread;

  ~LauncherJoinGuard() {
    launcher.request_stop();

    if (thread.joinable()) {
      thread.join();
    }
  }
};

struct LauncherTestEnvFixture {
  ScopedEnvGuard no_proxy{"VLINK_LAUNCHER_PROXY", "0"};
  ScopedEnvGuard domain{"VLINK_LAUNCHER_DOMAIN", "191"};
};

TEST_SUITE("launcher") {
  TEST_CASE("log center rejects its own forwarding plugin") {
    for (const auto* name : {"vlink-launcher_log", "/plugins/libvlink-launcher_log.so", "libvlink-launcher_log.dylib",
                             "vlink-launcher_log.dll", "libvlink-launcher_log.dll"}) {
      const ScopedEnvGuard plugin("VLINK_LOG_PLUGIN", name);
      Launcher::Config cfg;
      cfg.proxy.enabled = false;
      cfg.log_center_url = "dds://launcher/log";
      Launcher launcher;
      std::string err;
      REQUIRE_MESSAGE(launcher.set_config(std::move(cfg), &err), err);
      CHECK_FALSE(launcher.start({}, &err));
      CHECK(err.find("vlink-launcher_log") != std::string::npos);
    }
  }

  TEST_CASE("Zenoh peer lists preserve endpoints and explicit ports") {
    CHECK(launcher::zenoh_peer_endpoints("192.0.2.1,192.0.2.2:7448,::1,[::1]:7449,tcp/192.0.2.3:7450") ==
          "tcp/192.0.2.1:7447,tcp/192.0.2.2:7448,tcp/[::1]:7447,tcp/[::1]:7449,tcp/192.0.2.3:7450");
  }

  TEST_CASE("scheduler queues preserve order and cancel pending work") {
    for (const auto queue : {MessageLoop::kNormalType, MessageLoop::kLockfreeType, MessageLoop::kPriorityType}) {
      for (const auto strategy :
           {MessageLoop::kOptimizationStrategy, MessageLoop::kPopStrategy, MessageLoop::kBlockStrategy}) {
        LauncherScheduler::Config cfg;
        cfg.queue = queue;
        cfg.strategy = strategy;
        std::promise<void> entered;
        std::promise<void> release;
        std::vector<int> order;
        LauncherScheduler sched(cfg);
        CHECK_FALSE(sched.post([]() {}));
        REQUIRE(sched.start());
        REQUIRE(sched.post([&entered, gate = release.get_future()]() {
          entered.set_value();
          (void)gate.wait_for(std::chrono::seconds(5));
        }));
        REQUIRE(entered.get_future().wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        REQUIRE(sched.post([&order]() { order.push_back(10); }, 10));
        REQUIRE(sched.post([&order]() { order.push_back(100); }, 100));
        auto handle = sched.post_handle([&order]() { order.push_back(-1); });
        CHECK(handle.cancel());
        CHECK(sched.stats().dispatcher_busy);
        release.set_value();
        REQUIRE(sched.wait_for_idle(2000));
        sched.stop();
        CHECK(handle.state() == TaskExecutionState::kCancelled);

        if (queue == MessageLoop::kPriorityType) {
          CHECK((order == std::vector<int>{100, 10}));
        } else {
          CHECK((order == std::vector<int>{10, 100}));
        }
      }
    }
  }

  TEST_CASE("posted exceptions are isolated and tracked tasks still report failure") {
    for (const auto mode : {LauncherScheduler::Mode::kSingle, LauncherScheduler::Mode::kMulti}) {
      LauncherScheduler::Config cfg;
      cfg.mode = mode;
      std::atomic<int> attempts{0};
      LauncherScheduler sched(cfg);
      LauncherContext ctx(sched, {});
      const auto fail = [&attempts]() {
        attempts.fetch_add(1, std::memory_order_relaxed);
        throw std::runtime_error("posted task failed");
      };
      REQUIRE(sched.start());
      REQUIRE(ctx.post(fail));
      REQUIRE(sched.post(fail));
      REQUIRE(sched.wait_for_idle(2000));
      CHECK(attempts.load(std::memory_order_relaxed) == 2);
      auto failed = ctx.post_handle(fail);
      REQUIRE(failed.wait(2000));
      CHECK(failed.state() == TaskExecutionState::kFailed);
      auto next = ctx.post_handle([]() {});
      REQUIRE(next.wait(2000));
      CHECK(next.state() == TaskExecutionState::kCompleted);
      sched.stop();
    }
  }

  TEST_CASE("deterministic DAG retains tasks and renews cancellation on restart") {
    LauncherScheduler::Config cfg;
    cfg.mode = LauncherScheduler::Mode::kDeterministic;
    std::string trace;
    LauncherScheduler sched(cfg);
    REQUIRE(sched.add_task("A", [&trace]() { trace += 'A'; }));
    REQUIRE(sched.add_task("C", [&trace]() { trace += 'C'; }, {"A", "A"}, 10));
    REQUIRE(sched.add_task(
        "B",
        [&trace]() {
          trace += 'B';
          throw std::runtime_error("boom");
        },
        {}, 100));
    CHECK_FALSE(sched.add_task("B", []() {}));
    REQUIRE(sched.add_edge("A", "B"));
    CHECK((sched.task_order() == std::vector<std::string>{"A", "B", "C"}));
    const auto dot = sched.export_dot();
    constexpr std::string_view kEdge = R"("A" -> "C")";
    REQUIRE(dot.find(kEdge) != std::string::npos);
    CHECK(dot.find(kEdge) == dot.rfind(kEdge));
    REQUIRE(sched.start());
    const auto first = sched.cancellation_token();
    CHECK_FALSE(sched.remove_task("A"));
    REQUIRE(sched.step());
    CHECK(trace == "ABC");
    REQUIRE(sched.set_task_enabled("B", false));
    sched.stop();
    CHECK(first.is_cancellation_requested());
    REQUIRE(sched.start());
    CHECK_FALSE(sched.cancellation_token().is_cancellation_requested());
    REQUIRE(sched.step());
    sched.stop();
    CHECK(trace == "ABCAC");
    CHECK(sched.stats().steps == 2U);
    const auto stats = sched.task_stats();
    REQUIRE(stats.size() == 3U);
    CHECK(stats[0].runs == 2U);
    CHECK(stats[2].failures == 1U);
    CHECK_FALSE(stats[2].enabled);
    REQUIRE(sched.add_edge("C", "A"));
    CHECK(sched.has_cycle());
    CHECK_FALSE(sched.start());

    cfg.tick_ms = 100U;
    LauncherScheduler ticking(cfg);
    std::vector<Timer> timers(ticking.loop().get_max_timer_count());

    for (auto& timer : timers) {
      REQUIRE(timer.attach(&ticking.loop()));
    }

    bool reentered = false;
    const auto level = Logger::get_console_level();
    Logger::set_console_level(Logger::kWarn);
    Logger::register_console_handler([&ticking, &reentered](Logger::Level, std::string_view text) {
      if (text.find("Timer is full") != std::string_view::npos) {
        reentered = !ticking.stats().running;
        ticking.stop();
      }
    });
    const bool started = ticking.start();
    Logger::register_console_handler(nullptr);
    Logger::set_console_level(level);
    CHECK_FALSE(started);
    CHECK(reentered);
    timers.pop_back();
    REQUIRE(ticking.start());
    ticking.stop();
  }

  TEST_CASE("event and wheel timers respect the loop and context lifetime") {
    for (const auto backend : {LauncherScheduler::TimerBackend::kEvent, LauncherScheduler::TimerBackend::kWheel}) {
      std::atomic<int> ticks{0};
      std::atomic<int> delayed{0};
      LauncherScheduler sched;
      REQUIRE(sched.start());
      const auto timer = sched.add_timer(10U, [&ticks]() { ++ticks; }, true, 180, backend);
      REQUIRE(timer > 0);
      const auto once = sched.post_delayed(
          15U,
          [&sched, &delayed]() {
            if (sched.loop().is_in_same_thread()) {
              ++delayed;
            }
          },
          150, backend);
      REQUIRE(once > 0);
      LauncherScheduler::TimerId owned = 0;
      {
        LauncherContext::InitData init;
        init.name = "worker";
        LauncherContext ctx(sched, std::move(init));
        owned = ctx.post_delayed(5000U, []() {}, MessageLoop::kNormalPriority, backend);
        REQUIRE(owned > 0);

        LauncherContext peer(sched, {});
        CHECK_FALSE(peer.cancel_timer(owned));
        CHECK_FALSE(ctx.cancel_timer(timer));
        CHECK(peer.cancel_timer(peer.post_delayed(5000U, []() {}, MessageLoop::kNormalPriority, backend)));
      }

      CHECK_FALSE(sched.cancel_timer(owned));
      REQUIRE(wait_for_condition([&ticks, &delayed]() { return ticks.load() >= 2 && delayed.load() == 1; }));
      CHECK(sched.cancel_timer(timer));
      REQUIRE(sched.wait_for_idle(2000));
      CHECK_FALSE(sched.cancel_timer(once));
      sched.stop();
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "kmulti_stop_skips_pending_successors") {
    std::promise<void> entered;
    std::promise<void> release;
    auto gate = release.get_future();
    std::atomic<int> tail_runs{0};
    LauncherScheduler::Config cfg;
    cfg.mode = LauncherScheduler::Mode::kMulti;
    cfg.threads = 2U;
    LauncherScheduler sched(cfg);
    REQUIRE(sched.add_task("first", [&entered, &gate]() {
      entered.set_value();
      (void)gate.wait_for(std::chrono::seconds(5));
    }));
    REQUIRE(sched.add_task("tail", [&tail_runs]() { tail_runs.fetch_add(1, std::memory_order_relaxed); }, {"first"}));
    REQUIRE(sched.start());
    auto step = std::async(std::launch::async, [&sched]() { return sched.step(); });
    REQUIRE(entered.get_future().wait_for(std::chrono::seconds(2)) == std::future_status::ready);

    auto registration = sched.cancellation_token().register_callback([&release, &step]() {
      release.set_value();
      CHECK(step.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    });
    sched.stop();
    CHECK_FALSE(step.get());
    CHECK(tail_runs.load(std::memory_order_relaxed) == 0);
    CHECK(sched.step_count() == 0U);
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "retiring_event_timer_stays_busy_while_releasing_its_callback") {
    struct Capture final {
      std::promise<void> entered;
      std::future<void> released;
      std::promise<bool> completed;

      ~Capture() {
        entered.set_value();
        completed.set_value(released.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
      }
    };

    LauncherScheduler sched;
    REQUIRE(sched.start());
    const auto peer = sched.post_delayed(60000U, []() {});
    REQUIRE(peer > 0);

    std::promise<void> release;
    auto capture = std::make_shared<Capture>();
    capture->released = release.get_future();
    auto entered = capture->entered.get_future();
    auto completed = capture->completed.get_future();
    std::promise<LauncherScheduler::TimerId> self;
    const auto id = sched.add_timer(1U, [&sched, own = self.get_future().share(), hold = std::move(capture)]() {
      (void)sched.cancel_timer(own.get());
    });
    self.set_value(id);
    REQUIRE(id > 0);
    REQUIRE(entered.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    CHECK(sched.cancel_timer(peer));
    release.set_value();
    REQUIRE(completed.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    CHECK(completed.get());
    sched.stop();
  }

#ifdef VLINK_ENABLE_COROUTINE
  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "standalone_module_outlives_a_coroutine_that_missed_the_drain_deadline") {
    struct WaitingModule final : LauncherCoroutineModule {
      MessageLoop& loop;
      std::future<void> gate;
      std::promise<void> destroyed;

      WaitingModule(MessageLoop& target, std::future<void>&& ready) : loop(target), gate(std::move(ready)) {}

      ~WaitingModule() override { destroyed.set_value(); }

      Co::Task<void> on_run(LauncherContext& ctx) override {
        ctx.request_stop();
        co_await Co::await_future(loop, std::move(gate));
      }
    };

    std::promise<void> gate;
    std::future<void> done;
    MessageLoop loop;
    REQUIRE(loop.async_run());
    char program[] = "standalone";
    char option[] = "--stop-timeout-ms";
    char value[] = "5";
    char* args[] = {program, option, value, nullptr};
    auto create = [&loop, &gate, &done]() {
      auto module = std::make_unique<WaitingModule>(loop, gate.get_future());
      done = module->destroyed.get_future();
      return module;
    };
    CHECK(run_launcher_module(3, args, std::move(create), "standalone") == 1);
    CHECK(done.wait_for(std::chrono::seconds(0)) == std::future_status::timeout);
    gate.set_value();
    CHECK(done.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("co_step completes when a parallel graph stops its only worker") {
    LauncherScheduler::Config cfg;
    cfg.mode = LauncherScheduler::Mode::kMulti;
    cfg.threads = 1U;
    LauncherScheduler sched(cfg);
    REQUIRE(sched.add_task("stop", [&sched]() { sched.stop(); }));
    REQUIRE(sched.add_task("peer", []() {}));
    REQUIRE(sched.start());

    std::promise<bool> result;
    auto completed = result.get_future();
    auto run = [](LauncherScheduler& scheduler, std::promise<bool> done) -> Co::Task<void> {
      done.set_value(co_await scheduler.co_step());
    };
    REQUIRE(sched.co_spawn(run(sched, std::move(result))));
    REQUIRE(completed.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    CHECK_FALSE(completed.get());
    sched.stop();
    CHECK(sched.step_count() == 0U);
  }

  TEST_CASE("mixed DAG runs synchronously and via co_step") {
    std::string trace;
    std::promise<bool> result;
    LauncherScheduler sched;
    REQUIRE(sched.add_co_task("infer", [&sched, &trace]() -> Co::Task<void> {
      co_await sched.delay_ms(5);
      co_await sched.yield();
      trace += 'A';
    }));
    REQUIRE(sched.add_task("publish", [&trace]() { trace += 'B'; }, {"infer"}));
    REQUIRE(sched.start());
    REQUIRE(sched.step());
    auto run = [&sched, &result]() -> Co::Task<void> { result.set_value(co_await sched.co_step()); };
    auto completed = result.get_future();
    REQUIRE(sched.co_spawn(run()));
    REQUIRE(completed.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(completed.get());
    sched.stop();
    CHECK(trace == "ABAB");
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "cancelled_step_retains_the_coroutine_factory_until_frame_destruction") {
    MessageLoop other;
    REQUIRE(other.async_run());
    std::promise<void> gate;
    auto value = std::make_shared<int>(0);
    std::weak_ptr<int> retained = value;
    LauncherScheduler sched;
    REQUIRE(sched.add_co_task("external", [&sched, &other, &gate, held = std::move(value)]() -> Co::Task<void> {
      ++*held;
      sched.stop();
      co_await Co::await_future(other, gate.get_future());
    }));
    REQUIRE(sched.start());
    CHECK_FALSE(sched.step());
    REQUIRE(sched.clear_tasks());
    CHECK_FALSE(retained.expired());
    gate.set_value();
    CHECK(wait_for_condition([&retained]() { return retained.expired(); }, 3000));
    other.quit();
    other.wait_for_quit();
  }
#endif

  TEST_CASE_FIXTURE(LauncherTestEnvFixture,
                    "component_direct_delivery_preserves_snapshots_and_never_blocks_publishers") {
    class Sink final : public LauncherComponent<Bytes, Bytes> {
     public:
      Sink() : LauncherComponent({"intra://fusion/data#direct", "intra://fusion/aux#direct"}) {}

      void on_proc(LauncherContext& ctx, const Bytes& data, const Bytes& aux) override {
        if (stop) {
          on_stop(ctx);
          stop = false;

          if (restart) {
            restart = !on_start(ctx);
          }
        }

        primary = data[0];
        auxiliary = aux[0];
      }

      bool stop{false};
      bool restart{false};
      uint8_t primary{0U};
      uint8_t auxiliary{0U};
    };

    LauncherScheduler::Config cfg;
    cfg.strategy = MessageLoop::kBlockStrategy;
    LauncherScheduler sched(cfg);
    REQUIRE(sched.start());
    LauncherContext::InitData init;
    LauncherContext ctx(sched, std::move(init));
    Sink sink;
    REQUIRE(sink.on_init(ctx));
    REQUIRE(sink.on_start(ctx));
    Publisher<Bytes> data("intra://fusion/data#direct");
    Publisher<Bytes> aux("intra://fusion/aux#direct");
    REQUIRE(data.has_inited());
    REQUIRE(aux.has_inited());

    std::promise<void> entered;
    std::promise<void> release;
    REQUIRE(sched.post([&entered, gate = release.get_future()]() {
      entered.set_value();
      (void)gate.wait_for(std::chrono::seconds(5));
    }));
    REQUIRE(entered.get_future().wait_for(std::chrono::seconds(2)) == std::future_status::ready);

    uint8_t x = 11U;
    uint8_t y = 22U;
    REQUIRE(aux.publish(Bytes::shallow_copy(&y, 1U)));

    SUBCASE("queued_primary_owns_the_data_and_its_aux_snapshot") {
      REQUIRE(data.publish(Bytes::shallow_copy(&x, 1U)));
      x = 33U;
      y = 44U;
      REQUIRE(aux.publish(Bytes::shallow_copy(&y, 1U)));
      release.set_value();
    }

    SUBCASE("reentrant_restart_counts_the_next_run_separately") {
      sink.stop = true;
      sink.restart = true;
      REQUIRE(data.publish(Bytes::shallow_copy(&x, 1U)));
      release.set_value();
      REQUIRE(sched.wait_for_idle(2000));
      REQUIRE_FALSE(sink.restart);
      CHECK(sink.processed_count() == 0U);
      CHECK(sink.primary == x);
      CHECK(sink.auxiliary == y);
      REQUIRE(aux.publish(Bytes::shallow_copy(&y, 1U)));
      REQUIRE(data.publish(Bytes::shallow_copy(&x, 1U)));
    }

    SUBCASE("full_queue_drops_then_recovers") {
      const size_t capacity = sched.loop().get_max_task_count();
      size_t posted = 0U;

      while (posted < capacity && sched.post([]() {})) {
        ++posted;
      }

      REQUIRE(posted == capacity);
      auto sent = std::async(std::launch::async, [&data, &x]() { return data.publish(Bytes::shallow_copy(&x, 1U)); });
      CHECK(sent.wait_for(std::chrono::milliseconds(500)) == std::future_status::ready);
      release.set_value();
      CHECK(sent.get());
      REQUIRE(sched.wait_for_idle(2000));
      CHECK(sink.dropped_count() == 1U);
      REQUIRE(data.publish(Bytes::shallow_copy(&x, 1U)));
    }

    REQUIRE(sched.wait_for_idle(2000));
    CHECK(sink.processed_count() == 1U);
    CHECK(sink.primary == 11U);
    CHECK(sink.auxiliary == 22U);
    sink.on_stop(ctx);
    sched.stop();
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

    REQUIRE(primary_pub.publish("before-aux"));
    REQUIRE(aux_pub.publish(42));
    REQUIRE(primary_pub.publish("frame-1"));
    REQUIRE(primary_pub.publish("frame-2"));

    CHECK(wait_for_condition([&trace_path]() {
      return has_line_prefix(read_lines(trace_path), "fusion_proc:fusion:frame-2:42:same_loop=1");
    }));

    launcher.stop();
    const auto lines = read_lines(trace_path);
    CHECK_FALSE(has_line_prefix(lines, "fusion_proc:fusion:before-aux"));
    CHECK(has_line_prefix(lines, "fusion_proc:fusion:frame-1:42:same_loop=1"));
    CHECK(has_line_prefix(lines, "fusion_stop:fusion:1"));
    CHECK_FALSE(has_line_prefix(lines, "fusion_stop:fusion:2"));
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "plugin_multi_instance_single_class_remaps_and_unit_control") {
    std::string err;
    const auto exported = Launcher::list_modules("vlink_launcher_test_plugin", {plugin_dir_path()}, &err);
    CHECK(err.empty());
    CHECK(std::find(exported.begin(), exported.end(), "ProbeModule") != exported.end());
    CHECK(std::find(exported.begin(), exported.end(), "FusionComponent") != exported.end());

    const std::string trace_path = make_temp_path("plugin_multi", ".log");
    ScopedRemoveFile cleanup(trace_path);

    const std::string toml = "[launcher]\nname = \"multi-inst\"\nplugin_dirs = [\"" +
                             escape_toml_str(plugin_dir_path()) +
                             "\"]\n"
                             "[[module]]\nname = \"p1\"\nlib = \"vlink_launcher_test_plugin\"\n"
                             "class = \"ProbeModule\"\nmode = \"plugin\"\nperiod_ms = 20\n"
                             "params = { trace_file = \"" +
                             escape_toml_str(trace_path) +
                             "\", tag = \"one\", num = 7, flag = true, ratio = 2.5, "
                             "url = \"shm://cam/0?x=0&y=1&y=2\" }\n"
                             "remaps = { \"shm://\" = \"intra://?x=1&x=2\" }\n"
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
    REQUIRE(init_p1 >= 0);
    REQUIRE(init_p2 > init_p1);
    CHECK(init_single > init_p2);
    CHECK(lines[static_cast<size_t>(init_p1)].find("url=intra://cam/0?x=1&x=2&y=1&y=2") != std::string::npos);
    CHECK(lines[static_cast<size_t>(init_p1)].find("tag=one:num=7:flag=1:ratio=25") != std::string::npos);
    CHECK(lines[static_cast<size_t>(init_p2)].find("url=intra://cam/remapped") != std::string::npos);
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "self_stop_during_successful_init_preserves_start_and_stop_hooks") {
    const std::string trace = make_temp_path("stop_on_init", ".log");
    ScopedRemoveFile cleanup(trace);
    const std::string params =
        R"({"stop_on_init":true,"init_wait_ms":120,"trace_file":")" + escape_toml_str(trace) + R"("})";

    Process proc;
    proc.set_inherit_environment(true);
    proc.start(standalone_test_bin(), {"--name", "standalone", "--period-ms", "1", "--params", params});
    REQUIRE(proc.wait_for_finished(5000));
    CHECK(proc.get_exit_code() == 0);

    Launcher launcher;
    std::string err;
    const std::string toml =
        "[launcher]\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
        "\"]\n[[module]]\nname = \"plugin\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
        "required = true\nperiod_ms = 1\nparams = { stop_on_init = true, init_wait_ms = 120, trace_file = \"" +
        escape_toml_str(trace) + "\" }\n";
    REQUIRE(launcher.load_toml(toml, "", &err));
    REQUIRE(launcher.start({}, &err));
    CHECK_MESSAGE(launcher.restart_unit("plugin", &err), err);
    launcher.stop();

    const auto lines = read_lines(trace);
    CHECK(std::count(lines.begin(), lines.end(), "start:standalone") == 1);
    CHECK(std::count(lines.begin(), lines.end(), "stop:standalone") == 1);
    CHECK(std::count(lines.begin(), lines.end(), "start:plugin") == 2);
    CHECK(std::count(lines.begin(), lines.end(), "stop:plugin") == 2);
    CHECK_FALSE(has_line_prefix(lines, "tick:"));
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "startup failure rolls back previous modules") {
    for (const auto mode : kTestModuleModes) {
      const auto path = make_temp_path("rollback", ".log");
      ScopedRemoveFile cleanup(path);
      Launcher::Config cfg;
      cfg.plugin_dirs = {plugin_dir_path()};
      cfg.host_bin = VLINK_LAUNCHER_BIN;
      cfg.modules.resize(2);

      for (auto& mod : cfg.modules) {
        mod.lib = "vlink_launcher_test_plugin";
        mod.class_name = "ProbeModule";
      }

      cfg.modules.front().name = "good";
      cfg.modules.front().params_json = nlohmann::json{{"trace_file", path}}.dump();
      auto& bad = cfg.modules.back();
      bad.name = "bad";
      bad.mode = mode;
      bad.depends_on = {"good"};
      bad.params_json = R"({"fail_init":true})";
      Launcher launcher;
      std::string err;
      REQUIRE(launcher.set_config(std::move(cfg), &err));
      CHECK_FALSE(launcher.start({}, &err));
      CHECK_FALSE(launcher.is_running());
      CHECK(has_line_prefix(read_lines(path), "stop:good"));
    }
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "delayed_ctx_exec_tracks_at_submission_and_drains_cleanly") {
    const std::string trace_path = make_temp_path("exec_delay", ".log");
    ScopedRemoveFile cleanup(trace_path);

    const std::string toml =
        "[launcher]\nname = \"exec-delay\"\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
        "\"]\nstop_timeout_ms = 1000\n"
        "[scheduler]\nmode = \"multi\"\nqueue = \"normal\"\nthreads = 2\n"
        "[[module]]\nname = \"delayed\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
        "params = { trace_file = \"" +
        escape_toml_str(trace_path) + "\", exec_delay_ms = 60000 }\n";

    Launcher launcher;
    std::string err;
    REQUIRE(launcher.load_toml(toml, "", &err));
    REQUIRE(launcher.start({}, &err));
    REQUIRE(launcher.stop_unit("delayed", &err));
    REQUIRE(launcher.start_unit("delayed", &err));
    launcher.stop();
    const auto lines = read_lines(trace_path);
    CHECK(std::count(lines.begin(), lines.end(), "stop:delayed") == 2);
    CHECK_FALSE(has_line_prefix(lines, "exec_delayed:"));
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "manual_stop_uses_the_first_shutdown_request_as_watchdog_cutoff") {
    std::string toml = "[[module]]\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n";
    bool group = false;
    bool expired = true;

    SUBCASE("stop_unit after timeout") {}
    SUBCASE("timeout during shutdown") { expired = false; }

#if !defined(_WIN32) && VLINK_TEST_HAS_CROSS_PROC
    SUBCASE("stop_group after process timeout") {
      group = true;
      toml = "[[process]]\ncmd = \"sleep\"\nargs = [\"15\"]\n";
    }
#endif

    toml = "[launcher]\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) + "\"]\n" + toml +
           "name = \"peer\"\ngroup = \"g\"\nrequired = true\nwatchdog_ms = 200\n";
    Launcher launcher;
    std::string err;
    REQUIRE_MESSAGE(launcher.load_toml(toml, "", &err), err);
    REQUIRE_MESSAGE(launcher.start({}, &err), err);

    if (!expired) {
      launcher.request_stop();
    }

    REQUIRE(wait_for_condition([&launcher]() {
      const auto peer = launcher.unit_status("peer");
      return peer && peer->heartbeat_age_ms > peer->watchdog_ms;
    }));

    launcher.request_stop();
    const auto stop = [&launcher, &err, group]() {
      return group ? launcher.stop_group("g", &err) : launcher.stop_unit("peer", &err);
    };
    CHECK(stop() == !expired);
    CHECK(stop());
    CHECK(launcher.wait() == (expired ? 1 : 0));
    const auto peer = launcher.unit_status("peer");
    REQUIRE(peer.has_value());
    CHECK(peer->state == (expired ? Launcher::UnitState::kFailed : Launcher::UnitState::kStopped));
    CHECK(peer->last_error == (expired ? "Watchdog timeout." : ""));
  }

#if VLINK_TEST_HAS_CROSS_PROC
#ifndef _WIN32
  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "required process fails during graceful shutdown") {
    const ScopedRemoveFile ready(make_temp_path("ignore_term", ".txt"));
    Launcher::Config cfg;
    cfg.proxy.enabled = false;
    auto& proc = cfg.processes.emplace_back();
    proc.name = "worker";
    proc.cmd = "sh";
    proc.required = true;
    std::string expected;

    SUBCASE("ignores termination") {
      proc.args = {"-c", R"(trap '' TERM; echo ready > "$1"; exec sleep 30)", "sh", ready.path};
      proc.policy.stop_timeout_ms = 100U;
      expected = "Stop timeout.";
    }

    SUBCASE("crashes while handling termination") {
      proc.args = {"-c", R"(trap 'kill -KILL $$' TERM; echo ready > "$1"; sleep 30)", "sh", ready.path};
      expected = "Process exited with code " + std::to_string(128 + SIGKILL) + ".";
    }

    Launcher launcher;
    std::string err;
    REQUIRE_MESSAGE(launcher.set_config(std::move(cfg), &err), err);
    REQUIRE_MESSAGE(launcher.start({}, &err), err);
    REQUIRE(wait_for_condition([&ready]() { return has_line_prefix(read_lines(ready.path), "ready"); }));
    launcher.stop();
    CHECK(launcher.wait() == 1);
    const auto worker = launcher.unit_status("worker");
    REQUIRE(worker.has_value());
    CHECK(worker->state == Launcher::UnitState::kFailed);
    CHECK(worker->last_error == expected);
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "downstream restart waits for a signalled host to recover") {
    const std::string toml =
        "[launcher]\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
        "\"]\n[[module]]\nname = \"source\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
        "mode = \"process\"\nprocess_name = \"source-host-01\\u4E2D\"\n"
        "restart = \"on_failure\"\nrestart_delay_ms = 500\n"
        "[[process]]\nname = \"sink\"\ncmd = \"sleep\"\nargs = [\"30\"]\ndepends_on = [\"source\"]\n"
        "restart = \"on_failure\"\nrestart_delay_ms = 0\n";
    Launcher launcher;
    std::string err;
    REQUIRE_MESSAGE(launcher.load_toml(toml, {}, &err), err);
    REQUIRE_MESSAGE(launcher.start({}, &err), err);

    for (const auto& unit : launcher.status()) {
      REQUIRE(unit.pid > 0);
      REQUIRE(::kill(static_cast<pid_t>(unit.pid), unit.is_module ? SIGTERM : SIGKILL) == 0);
    }

    REQUIRE(wait_for_condition([&launcher]() {
      const auto source = launcher.unit_status("source");
      const auto sink = launcher.unit_status("sink");
      return source && sink && source->next_restart_ms > 0 && sink->next_restart_ms == 0;
    }));

    std::thread worker([&launcher]() { (void)launcher.wait(); });
    LauncherJoinGuard guard{launcher, worker};
    REQUIRE(wait_for_condition([&launcher]() {
      const auto sink = launcher.unit_status("sink");
      return sink && sink->ready && sink->restart_count == 1U;
    }));

    const auto source = launcher.unit_status("source");
    REQUIRE(source.has_value());
    CHECK(source->ready);
    CHECK(source->restart_count == 1U);

#ifdef __linux__
    CHECK(read_lines("/proc/" + std::to_string(source->pid) + "/comm") == std::vector<std::string>{"source-host-01"});
#endif

    const auto events = launcher.events(3U);
    REQUIRE(events.size() == 3U);
    CHECK(events[0].unit == "source");
    CHECK(events[0].event == "ready");
    CHECK(events[1].unit == "sink");
    CHECK(events[1].event == "restarting");
  }
#endif

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "startup waits respect peer deadlines") {
    const auto bin = escape_toml_str(standalone_test_bin());
    const std::string toml = "[launcher]\nname = \"early-stop\"\nstart_timeout_ms = 5000\n";
    Launcher launcher;
    std::string err;

    SUBCASE("current process announces stopping before ready") {
      REQUIRE(launcher.load_toml(toml + "[[process]]\nname = \"early\"\ncmd = \"" + bin +
                                     "\"\nargs = [\"--params\", '{\"notify_stopping\":true,\"init_wait_ms\":1500}']\n"
                                     "notify_ready = true\nstop_timeout_ms = 100\n",
                                 "", &err));
      CHECK_FALSE(launcher.start({}, &err));
      CHECK(err == "Stop timeout.");
    }

    SUBCASE("a running peer loses its heartbeat during restart") {
      REQUIRE_MESSAGE(
          launcher.load_toml(toml + "[[process]]\nname='peer'\ncmd=\"" + bin +
                                 "\"\nnotify_ready=true\nwatchdog_ms=500\n"
                                 "[[process]]\nname='slow'\ncmd=\"" +
                                 bin + "\"\nnotify_ready=true\nargs=['--params', '{\"init_wait_ms\":1200}']\n",
                             "", &err),
          err);
      REQUIRE_MESSAGE(launcher.start({}, &err), err);
      const auto initial = launcher.unit_status("peer");
      REQUIRE(initial.has_value());
      CHECK(initial->ready);
      REQUIRE_MESSAGE(launcher.restart_unit("slow", &err), err);
      const auto peer = launcher.unit_status("peer");
      REQUIRE(peer.has_value());
      CHECK(peer->last_error == "Watchdog timeout.");
    }

    SUBCASE("peer stops during another handshake") {
      const std::string tail =
          "[[process]]\ncmd = \"" + bin + "\"\nargs = [\"--params\", '{\"init_wait_ms\":1800}']\nnotify_ready = true\n";

      REQUIRE(launcher.load_toml(
          toml + "plugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
              "\"]\n"
              "[[process]]\nname = \"peer\"\ncmd = \"" +
              bin +
              "\"\nargs = [\"--period-ms\", \"50\", \"--params\", '{\"auto_stop_after\":8,\"stop_delay_ms\":900}']\n"
              "notify_ready = true\nwatchdog_ms = 500\nstop_timeout_ms = 200\nrequired = false\n" +
              tail + "name = \"tail\"\nafter = [\"peer\"]\n",
          "", &err));
      REQUIRE(launcher.start({}, &err));
      const auto st = launcher.unit_status("peer");
      REQUIRE(st.has_value());
      CHECK(st->state == Launcher::UnitState::kFailed);
      CHECK(st->last_error == "Stop timeout.");
      CHECK(st->exit_code != 0);
    }

    launcher.stop();
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "shared_host_attributes_stop_failure_to_the_reporting_member") {
    Launcher::Config cfg;
    cfg.plugin_dirs = {plugin_dir_path()};
    cfg.proxy.enabled = false;
    auto& group = cfg.groups.emplace_back();
    group.name = "host";
    group.colocate = true;
    cfg.modules.resize(2);

    for (auto& mod : cfg.modules) {
      mod.group = group.name;
      mod.mode = Launcher::UnitMode::kProcess;
      mod.lib = "vlink_launcher_test_plugin";
      mod.class_name = "ProbeModule";
    }

    auto& main = cfg.modules.front();
    auto& side = cfg.modules.back();
    main.name = "main";
    main.required = true;
    side.name = "side";
    bool joint = false;

    SUBCASE("shutdown") { side.params_json = R"({"throw_on_stop":true})"; }

    SUBCASE("optional member requests stop first") {
      joint = true;
      main.after = {"side"};
      main.params_json = R"({"stop_on_start":true})";
      side.params_json = R"({"stop_on_start":true,"throw_on_stop":true})";
    }

    SUBCASE("last optional member stops after a sibling failed") {
      main.required = false;
      main.period_ms = 50U;
      main.params_json = R"({"auto_stop_after":8})";
      side.params_json = R"({"stop_on_start":true,"throw_on_stop":true})";
    }

    Launcher launcher;
    std::string err;
    REQUIRE_MESSAGE(launcher.set_config(std::move(cfg), &err), err);
    REQUIRE_MESSAGE(launcher.start({}, &err), err);
    const auto units = launcher.status();
    REQUIRE(units.size() == 2U);
    CHECK(units.front().host_members == units.back().host_members);
    CHECK(units.front().colocated_units() == std::vector<std::string>{"side"});

    if (!joint) {
      CHECK_FALSE(launcher.stop_unit("side", &err));
      CHECK(err.find("stop-group") != std::string::npos);
    }

    auto done = std::async(std::launch::async, [&launcher]() { return launcher.wait(); });

    if (joint) {
      CHECK(done.wait_for(std::chrono::seconds(4)) == std::future_status::ready);
    } else if (!units.front().required) {
      CHECK(wait_for_condition([&launcher]() {
        const auto member = launcher.unit_status("main");
        return member && member->pid < 0;
      }));
    }

    launcher.request_stop();
    CHECK(done.get() == 0);
    const auto healthy = launcher.unit_status("main");
    const auto failed = launcher.unit_status("side");
    REQUIRE(healthy.has_value());
    REQUIRE(failed.has_value());
    INFO("host exit ", healthy->exit_code, ", main: ", healthy->last_error, ", side: ", failed->last_error);
    REQUIRE(failed->host_members);
    REQUIRE(units.front().host_members);
    CHECK(*failed->host_members == *units.front().host_members);
    CHECK(failed->colocated_count() == 1U);
    CHECK(failed->colocated_units() == std::vector<std::string>{"main"});
    CHECK(healthy->state == Launcher::UnitState::kStopped);
    CHECK(healthy->last_error.empty());
    CHECK(failed->state == Launcher::UnitState::kFailed);
    CHECK(failed->last_error.find("threw in on_stop") != std::string::npos);
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "self-stop follows the process exit and restart policy") {
    std::string toml = "[launcher]\nplugin_dirs = [\"" + escape_toml_str(plugin_dir_path()) +
                       "\"]\n[proxy]\nenabled = false\n[scheduler]\nmode = \"multi\"\nthreads = 2\n"
                       "[[module]]\nname = \"worker\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
                       "mode = \"process\"\n";
    bool required = true;
    std::string failure;
    uint32_t restarts = 0U;

    SUBCASE("successful stop callback but late host exit") {
      toml +=
          "watchdog_ms = 2000\nperiod_ms = 25\nstop_timeout_ms = 800\n"
          "params = { auto_stop_after = 4, post_slow_ms = 700, stop_delay_ms = 700 }\n";
      failure = "Stop timeout.";
    }

    SUBCASE("normal exit with one restart and no watchdog") {
      toml +=
          "period_ms = 25\nrestart = \"always\"\nmax_restarts = 1\nrestart_delay_ms = 50\n"
          "params = { auto_stop_after = 4 }\n";
      restarts = 1U;
    }

    SUBCASE("nonzero exit exhausts the required process restart budget") {
      toml = "[[process]]\nname = \"worker\"\ncmd = \"" + escape_toml_str(standalone_test_bin()) +
             "\"\nargs = ['--period-ms', '25', '--params', '{\"auto_stop_after\":4,\"throw_on_stop\":true}']\n"
             "notify_ready = true\nrestart = 'on_failure'\nmax_restarts = 1\nrestart_delay_ms = 50\n";
      failure = "Process exited with code 1.";
      restarts = 1U;
    }

    SUBCASE("only optional module fails while stopping itself") {
      required = false;
      toml += "period_ms = 25\nparams = { auto_stop_after = 4, throw_on_stop = true }\n";
      failure = "Module 'worker' threw in on_stop().";
    }

    toml += required ? "required = true\n" : "required = false\n";
    Launcher launcher;
    std::string err;
    REQUIRE(launcher.load_toml(toml, "", &err));
    REQUIRE(launcher.start({}, &err));

    auto waiter = std::async(std::launch::async, [&launcher]() { return launcher.wait(); });
    const bool finished = waiter.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    CHECK(finished);
    launcher.request_stop();
    CHECK(waiter.get() == (required && !failure.empty() ? 1 : 0));
    const auto st = launcher.unit_status("worker");
    REQUIRE(st.has_value());
    CHECK(st->state == (failure.empty() ? Launcher::UnitState::kStopped : Launcher::UnitState::kFailed));
    CHECK(st->last_error == failure);
    CHECK(st->restart_count == restarts);
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "deployment validates the combined host description") {
    Launcher::Config cfg;
    cfg.host_bin = VLINK_LAUNCHER_BIN;
    cfg.plugin_dirs = {plugin_dir_path()};

    auto& group = cfg.groups.emplace_back();
    group.name = "shared";
    group.colocate = true;

    for (const auto* name : {"left", "right"}) {
      auto& module = cfg.modules.emplace_back();
      module.name = name;
      module.lib = "vlink_launcher_test_plugin";
      module.class_name = "ProbeModule";
      module.mode = Launcher::UnitMode::kProcess;
      module.group = group.name;
    }

    std::string_view expected;

    SUBCASE("invalid UTF-8 in a programmatic host path") {
      cfg.plugin_dirs.emplace_back(1U, '\xff');
      expected = "group:shared";
    }

    SUBCASE("combined payload exceeds the host limit") {
      for (auto& module : cfg.modules) {
        module.params_json = R"({"blob":")" + std::string(2U * 1024U * 1024U, 'a') + R"("})";
      }

      expected = "4 MiB";
    }

    Launcher launcher;
    std::string err;
    REQUIRE_MESSAGE(launcher.set_config(std::move(cfg), &err), err);
    std::vector<Launcher::DeploymentCheckItem> checks;
    CHECK_FALSE(launcher.validate_deployment({}, checks, &err));
    CHECK(err.find(expected) != std::string::npos);
  }
#endif

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "cli_inspect_watch_and_control_a_running_instance") {
    const std::string instance = "cli-" + Uuid::random_hex(6);
    const std::string manifest_path = make_temp_path("cli_v2", ".toml");
    const std::string trace_path = make_temp_path("cli_v2_trace", ".log");
    ScopedRemoveFile cleanup_manifest(manifest_path);
    ScopedRemoveFile cleanup_trace(trace_path);

    {
      std::ofstream ofs(manifest_path);
      ofs << "[launcher]\nname = \"" << instance << "\"\nplugin_dirs = [\"" << escape_toml_str(plugin_dir_path())
          << "\"]\n"
          << "[scheduler]\nname = \"main-loop\"\n"
          << "[[group]]\nname = \"core\"\n"
          << "[group.limits]\ncpu_quota_pct = 50\nmemory_mb = 256\n"
          << "[[module]]\nname = \"svc1\"\nlib = \"vlink_launcher_test_plugin\"\nclass = \"ProbeModule\"\n"
          << "mode = \"process\"\ngroup = \"core\"\nperiod_ms = 30\n"
          << "params = { trace_file = \"" << escape_toml_str(trace_path) << "\", status_text = \"live-ok\" }\n";
    }

    using nlohmann::json;
    const auto inspect = json::parse(run_launcher_cli({"inspect", manifest_path, "--unit-mode", "plugin", "--json"}));
    const auto& module = inspect.at("units").at(0);
    CHECK(module.at("mode") == "plugin");
    CHECK(module.at("group") == "core");
    CHECK(module.at("limits") == "cpu=50%,mem=256M");

    if constexpr (VLINK_TEST_HAS_CROSS_PROC) {
      const ScopedEnvGuard cli_domain("VLINK_LAUNCHER_DOMAIN", "192");
      Process bg;
      bg.set_inherit_environment(true);
      bg.set_process_mode(Process::kForwardedMode);
      bg.start(VLINK_LAUNCHER_BIN, {"run", "--unit-mode", "plugin", manifest_path});
      REQUIRE(bg.wait_for_started(3000));

      const auto ready = json::parse(
          run_launcher_cli({"wait-ready", instance, "--unit", "svc1", "--timeout-ms", "5000", "--json"}, 0, 6000));
      CHECK(ready.at("ready") == true);
      CHECK(ready.at("unit") == "svc1");
      CHECK(ready.at("timed_out") == false);
      CHECK(wait_for_condition([&trace_path]() { return has_line_prefix(read_lines(trace_path), "tick:svc1:1"); }));

      const auto status = json::parse(run_launcher_cli({"status", instance, "--json"}));
      CHECK(status.at("units").at(0).at("name") == "svc1");
      CHECK(status.at("units").at(0).at("colocated_count") == 0);
      CHECK_FALSE(status.at("units").at(0).contains("colocated_units"));
      CHECK(status.at("units").at(0).at("status_text") == "live-ok");
      const auto summary =
          json::parse(run_launcher_cli({"status", instance, "--group", "core", "--summary", "--json"}));
      CHECK(summary.at("summary").at("running") == 1U);
      CHECK_FALSE(summary.contains("units"));
      CHECK(status.at("query_us").is_number_unsigned());
      CHECK_FALSE(status.contains("schedulers"));

      const auto doc = json::parse(run_launcher_cli({"status", instance, "--schedulers", "--unit", "svc1", "--json"}));
      REQUIRE(doc.at("schedulers").size() == 1U);
      const auto& diag = doc.at("schedulers").front();
      CHECK(diag.at("units") == json::array({"svc1"}));
      CHECK(diag.at("stats").at("running").get<bool>());

      Process watch;
      watch.set_inherit_environment(true);
      watch.start(VLINK_LAUNCHER_BIN,
                  {"status", instance, "--watch", "--interval-ms", "100", "--schedulers", "--unit", "svc1", "--json"});

      for (int i = 0; i < 2; ++i) {
        REQUIRE(wait_for_condition([&watch]() { return watch.can_read_line_stdout(); }));
        std::string line;
        REQUIRE(watch.read_line_stdout(line));
        const auto snapshot = json::parse(line);
        CHECK(snapshot.at("pid") == doc.at("pid"));
        CHECK(snapshot.at("query_us").is_number_unsigned());
        CHECK(snapshot.at("schedulers").at(0).at("units") == diag.at("units"));
        CHECK(snapshot.at("dag_tasks").is_array());
        CHECK_FALSE(snapshot.contains("events"));
      }

      watch.terminate();
      REQUIRE(watch.wait_for_finished(5000));

#if defined(__linux__) && !defined(__ANDROID__)
      struct Terminal final {
        int fd{::posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC)};

        ~Terminal() { ::close(fd); }
      } terminal;

      REQUIRE(terminal.fd >= 0);
      REQUIRE(::grantpt(terminal.fd) == 0);
      REQUIRE(::unlockpt(terminal.fd) == 0);
      const auto* slave = ::ptsname(terminal.fd);
      REQUIRE(slave != nullptr);
      struct winsize size{4, 80, 0, 0};
      REQUIRE(::ioctl(terminal.fd, TIOCSWINSZ, &size) == 0);
      Process top;
      top.set_inherit_environment(true);
      top.set_environment({{"TERM", "xterm"}, {"NO_COLOR", ""}});
      top.start("/bin/sh", {"-c", R"(exec "$1" top "$3" <"$2" >"$2" 2>&1)", "sh", VLINK_LAUNCHER_BIN, slave, instance});

      std::string screen;
      auto wait_for_text = [&terminal, &screen](std::string_view text) {
        return wait_for_condition([&terminal, &screen, text]() {
          char buffer[4096];
          const auto n = ::read(terminal.fd, buffer, sizeof(buffer));

          if (n > 0) {
            screen.append(buffer, static_cast<size_t>(n));
          }

          return screen.find(text) != std::string::npos;
        });
      };

      REQUIRE(wait_for_text("1/1"));
      REQUIRE(wait_for_text("[UNIT]"));
      REQUIRE(::write(terminal.fd, " ", 1) == 1);
      REQUIRE(wait_for_text("(Paused)"));
      REQUIRE(::write(terminal.fd, "t", 1) == 1);
      REQUIRE(wait_for_text("read-only"));
      REQUIRE(wait_for_text("main-loop"));
      REQUIRE(::write(terminal.fd, "q", 1) == 1);
      REQUIRE(wait_for_text("\033[?1049l"));
      REQUIRE(top.wait_for_finished(3000));
      CHECK(top.get_exit_code() == 0);
#endif

      const auto control = [&instance](const char* op, const char* target, int expected_exit = 0) {
        return json::parse(
            run_launcher_cli({op, instance, target, "--timeout-ms", "5000", "--json"}, expected_exit, 6000));
      };

      const auto preview = json::parse(run_launcher_cli({"restart-group", instance, "core", "--dry-run", "--json"}));
      REQUIRE(preview.at("ok") == true);
      CHECK(preview.at("stop_order") == json::array({"svc1"}));
      CHECK(preview.at("start_order") == preview.at("stop_order"));

      const auto group = control("restart-group", "core");
      CHECK(group.at("op") == "restart_group");
      CHECK(group.at("affected_units") == json::array({"svc1"}));

      const auto unit = control("restart-unit", "svc1");
      CHECK(unit.at("op") == "restart_unit");
      CHECK(unit.at("affected_units") == json::array({"svc1"}));

      const auto missing = control("restart-unit", "missing", 1);
      CHECK(missing.at("ok") == false);
      CHECK(missing.at("code") == "NOT_FOUND");

      const auto history =
          json::parse(run_launcher_cli({"events", instance, "--group", "core", "--last", "3", "--json"}));
      const auto& events = history.at("events");
      REQUIRE(events.size() == 3U);
      CHECK(events.at(0).at("event") == "control_ok");
      CHECK(events.at(0).at("group") == "core");
      CHECK(events.at(0).at("unit") == "");
      CHECK(events.at(1).at("event") == "manual_stop");
      CHECK(events.at(2).at("event") == "ready");
      CHECK(events.at(2).at("unit") == "svc1");

      (void)run_launcher_cli({"stop", instance, "--timeout-ms", "5000"}, 0, 6000);
      CHECK(bg.wait_for_finished(5000));
      CHECK(bg.get_exit_code() == 0);
    }
  }

  TEST_CASE("status packets validate scheduler membership and enum values") {
    launcher::StatusRespPacket packet;
    packet.info.units.emplace_back().name = "unit";
    packet.info.schedulers.emplace_back();
    auto& diag = packet.info.schedulers.emplace_back();
    diag.unit_indices = {0U};
    diag.config.cpus = {0U, 2U};
    diag.config.name = "worker";
    packet.info.dag_tasks.emplace_back().scheduler_index = 1U;
    Bytes bytes;
    launcher::StatusRespPacket received;
    CHECK_FALSE((received << bytes));
    launcher::NotifyRespPacket notify;
    CHECK_FALSE((notify << bytes));
    REQUIRE((packet >> bytes));
    REQUIRE((received << bytes));
    CHECK(received.info.schedulers.at(1).config.cpus == diag.config.cpus);
    CHECK(received.info.dag_tasks.at(0).scheduler_index == 1U);
    CHECK(received.info.dag_tasks.at(0).scheduler == diag.config.name);

    SUBCASE("invalid index") { diag.unit_indices.front() = 1U; }
    SUBCASE("invalid scheduler index") { packet.info.dag_tasks.front().scheduler_index = 2U; }
    SUBCASE("invalid mode") { diag.config.mode = static_cast<LauncherScheduler::Mode>(255); }

    REQUIRE((packet >> bytes));
    CHECK_FALSE((received << bytes));
    CHECK(received.info.units.empty());
    CHECK(received.info.schedulers.empty());
  }

  TEST_CASE_FIXTURE(LauncherTestEnvFixture,
                    "a controller keeps its business group on standby until the master starts") {
    Launcher::Config cfg;
    cfg.name = "controller-" + Uuid::random_hex(6);
    cfg.transport.url_prefix = "intra://" + cfg.name + "/";
    cfg.proxy.enabled = false;
    cfg.plugin_dirs = {plugin_dir_path()};
    auto& group = cfg.groups.emplace_back();
    group.name = "business";
    group.autostart = false;
    auto& mod = cfg.modules.emplace_back();
    mod.name = "sensor";
    mod.lib = "vlink_launcher_test_plugin";
    mod.class_name = "ProbeModule";
    mod.group = group.name;

    Launcher peer;
    REQUIRE(peer.set_config(cfg));
    std::thread worker([&peer]() { (void)peer.serve(); });
    LauncherJoinGuard guard{peer, worker};
    REQUIRE(wait_for_condition([&peer]() {
      const auto unit = peer.unit_status("sensor");
      return peer.is_running() && unit && unit->state == Launcher::UnitState::kStandby;
    }));

    Launcher::Config master_cfg;
    master_cfg.transport = cfg.transport;
    master_cfg.proxy.enabled = false;
    master_cfg.start_groups.emplace(cfg.name, group.name);
    Launcher master;
    std::string err;
    REQUIRE_MESSAGE(master.set_config(master_cfg, &err), err);
    REQUIRE_MESSAGE(master.start({}, &err), err);
    master.stop();
    CHECK(peer.unit_status("sensor")->ready);
  }

  TEST_CASE("launcher control deadlines and instance identity") {
    SUBCASE("first control shares its deadline with the identity query") {
      Launcher::TransportConfig tr;
      tr.security = false;
      tr.url_prefix = "intra://busy_" + Uuid::random_hex(6) + "/";
      tr.status_url = tr.url_prefix + "status";
      tr.control_url = tr.url_prefix + "control";
      std::promise<void> entered;
      std::promise<void> release;
      auto released = release.get_future();
      Server<launcher::StatusReqPacket, launcher::StatusRespPacket> status(tr.status_url);
      Server<launcher::ControlReqPacket, launcher::ControlRespPacket> control(tr.control_url);
      REQUIRE(status.listen([&entered, &released](const launcher::StatusReqPacket&, launcher::StatusRespPacket& resp) {
        entered.set_value();
        (void)released.wait_for(std::chrono::seconds(2));
        resp.info.name = "busy";
        resp.instance_id = "id";
      }));
      REQUIRE(control.listen([](const launcher::ControlReqPacket&, launcher::ControlRespPacket&) {
        FAIL("expired control reached server");
      }));

      LauncherClient client("busy", tr);
      auto started = entered.get_future();
      std::future<bool> query;

      SUBCASE("waiting for a concurrent query to release the status channel") {
        query = std::async(std::launch::async, [&client]() {
          Launcher::InstanceInfo info;
          return client.query(info, 3000U);
        });
        REQUIRE(started.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
      }

      SUBCASE("waiting for the identity response") {}

      Launcher::ControlResult result;
      ElapsedTimer elapsed;
      elapsed.start();
      CHECK_FALSE(client.control(Launcher::ControlOp::kStopUnit, "w", result, 100U));
      CHECK(elapsed.get() < 1000);
      CHECK(result.code == "TIMEOUT");
      CHECK(result.request_id.empty());
      CHECK(started.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
      release.set_value();

      if (query.valid()) {
        CHECK(query.get());
      }
    }

    SUBCASE("control_requests_queued_during_a_restart") {
      Launcher::Config cfg;
      cfg.name = "interrupt-" + Uuid::random_hex(6);
      cfg.transport.url_prefix = "intra://" + cfg.name + "/";
      cfg.transport.security = false;
      cfg.proxy.enabled = false;
      cfg.plugin_dirs = {plugin_dir_path()};
      auto& mod = cfg.modules.emplace_back();
      mod.name = "worker";
      mod.lib = "vlink_launcher_test_plugin";
      mod.class_name = "ProbeModule";
      mod.params_json = R"({"init_wait_ms":1500})";

      Launcher server;
      std::string err;
      REQUIRE_MESSAGE(server.set_config(cfg, &err), err);
      std::thread worker([&server]() { (void)server.serve(); });
      LauncherJoinGuard guard{server, worker};
      const auto ready = Launcher::wait_instance_ready(cfg.name, mod.name, 5000U, cfg.transport);
      REQUIRE_MESSAGE(ready.ready, ready.detail);

      LauncherClient client(cfg.name, cfg.transport);
      LauncherClient other(cfg.name, cfg.transport);
      auto start_missing = [&other]() {
        Launcher::ControlResult result;
        (void)other.control(Launcher::ControlOp::kStartUnit, "missing", result, 4000U);
        return result.code;
      };
      REQUIRE(start_missing() == "NOT_FOUND");
      auto restart = std::async(std::launch::async, [&client]() {
        Launcher::ControlResult result;
        return client.control(Launcher::ControlOp::kRestartUnit, "worker", result, 4000U);
      });
      REQUIRE(wait_for_condition([&server]() {
        const auto state = server.unit_status("worker");
        return state && state->state == Launcher::UnitState::kStarting;
      }));

      Launcher::ControlResult result;

      CHECK_FALSE(other.control(Launcher::ControlOp::kStopUnit, "worker", result, 100U));
      CHECK(result.code == "TIMEOUT");
      REQUIRE_FALSE(result.request_id.empty());
      CHECK(restart.get());
      CHECK(start_missing() == "NOT_FOUND");
      const auto events = server.events();
      CHECK(std::any_of(events.begin(), events.end(), [&result](const auto& event) {
        return event.event == "control_expired" && event.detail.find(result.request_id) != std::string::npos;
      }));
      const auto state = server.unit_status("worker");
      REQUIRE(state.has_value());
      CHECK(state->state == Launcher::UnitState::kRunning);
    }

    SUBCASE("instance_replacement_ends_stop_and_readiness_probes") {
      Launcher::TransportConfig tr;
      tr.security = false;
      tr.url_prefix = "intra://replace_" + Uuid::random_hex(6) + "/";
      tr.control_url = tr.url_prefix + "control";
      tr.status_url = tr.url_prefix + "status";
      std::atomic<int> generation{1};
      Server<launcher::StatusReqPacket, launcher::StatusRespPacket> status(tr.status_url);
      Server<launcher::ControlReqPacket, launcher::ControlRespPacket> control(tr.control_url + "?event=stop");
      REQUIRE(status.listen([&generation](const launcher::StatusReqPacket& req, launcher::StatusRespPacket& resp) {
        resp.info.name = "replacement";
        resp.info.phase = "starting";
        resp.instance_id = std::to_string(req.identity_only ? generation.load(std::memory_order_relaxed)
                                                            : generation.fetch_add(1, std::memory_order_relaxed));
      }));
      REQUIRE(control.listen([&generation](const launcher::ControlReqPacket& req, launcher::ControlRespPacket& resp) {
        resp.result.ok = req.instance_id == "1";
        resp.result.code = resp.result.ok ? "OK" : "INSTANCE_MISMATCH";
        generation.fetch_add(1, std::memory_order_relaxed);
      }));

      std::string err;
      CHECK_MESSAGE(Launcher::stop_instance("replacement", 2000, &err, tr), err);
      CHECK(generation.load(std::memory_order_relaxed) == 2);
      CHECK_MESSAGE(Launcher::stop_instance("replacement", 2000, &err, tr), err);
      CHECK(generation.load(std::memory_order_relaxed) == 3);
      const auto ready = Launcher::wait_instance_ready("replacement", "", 2000, tr);
      CHECK_FALSE(ready.ready);
      CHECK_FALSE(ready.timed_out);
      CHECK(Helpers::has_startwith(ready.detail, "Target launcher instance changed"));
    }

    SUBCASE("client_rejects_replaced_instance_with_same_name_and_pid") {
      Launcher::Config cfg;
      cfg.name = "replacement-" + Uuid::random_hex(6);
      cfg.transport.url_prefix = "intra://" + cfg.name + "/";
      cfg.transport.security = false;
      cfg.proxy.enabled = false;
      cfg.plugin_dirs = {plugin_dir_path()};
      auto& mod = cfg.modules.emplace_back();
      mod.name = "active";
      mod.lib = "vlink_launcher_test_plugin";
      mod.class_name = "ProbeModule";
      Launcher server;
      std::string err;
      REQUIRE_MESSAGE(server.set_config(cfg, &err), err);
      LauncherClient original(cfg.name, cfg.transport);
      Launcher::ControlResult result;
      Launcher::InstanceInfo snapshot;

      for (int round = 0; round < 2; ++round) {
        std::thread worker([&server]() { (void)server.serve({}, true); });
        LauncherJoinGuard guard{server, worker};

        const auto ready = Launcher::wait_instance_ready(cfg.name, "active", 4000U, cfg.transport);
        REQUIRE_MESSAGE(ready.ready, ready.detail);

        if (round == 0) {
          REQUIRE(original.query(snapshot));
          REQUIRE(original.control(Launcher::ControlOp::kStopUnit, "active", result));
          const auto stopped = Launcher::wait_instance_ready(cfg.name, "active", 120U, cfg.transport);
          CHECK_FALSE(stopped.ready);
          CHECK(stopped.timed_out);
          CHECK(Helpers::contains_substring(stopped.detail, "manually stopped"));
          REQUIRE(original.control(Launcher::ControlOp::kStartUnit, "active", result));
        } else {
          CHECK_FALSE(original.query(snapshot));
          CHECK_FALSE(original.control(Launcher::ControlOp::kStopUnit, "active", result));
          CHECK(result.code == "INSTANCE_MISMATCH");
          CHECK_FALSE(original.control(Launcher::ControlOp::kStopInstance, "", result));
          CHECK(result.code == "INSTANCE_MISMATCH");
          REQUIRE(Launcher::query_instance(cfg.name, snapshot, &err, cfg.transport));
          CHECK(snapshot.running_count == 1U);
        }
      }
    }
  }
}

// NOLINTEND
