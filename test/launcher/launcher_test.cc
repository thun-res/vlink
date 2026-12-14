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

#include "../../src/external/launcher_api/server/launcher_protocol.h"
#include "./launcher_test_utils.h"
#include "vlink/base/deadline_timer.h"
#include "vlink/base/elapsed_timer.h"
#include "vlink/base/helpers.h"
#include "vlink/base/logger.h"
#include "vlink/base/timer.h"
#include "vlink/base/uuid.h"
#include "vlink/external/launcher_api.h"
#include "vlink/external/launcher_server.h"
#include "vlink/publisher.h"
#include "vlink/server.h"

using namespace vlink;
using namespace vlink_launcher_test;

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

#if defined(VLINK_SUPPORT_DDS) || defined(VLINK_SUPPORT_DDSC) || defined(VLINK_SUPPORT_DDSR) || \
    defined(VLINK_SUPPORT_ZENOH) || defined(VLINK_SUPPORT_SHM2) || defined(VLINK_SUPPORT_SHM)
#ifndef _WIN32
  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "stop_group after process timeout") {
    const std::string toml =
        "[[process]]\ncmd = \"sleep\"\nargs = [\"15\"]\n"
        "name = \"peer\"\ngroup = \"g\"\nrequired = true\nwatchdog_ms = 200\n";
    Launcher launcher;
    std::string err;
    REQUIRE_MESSAGE(launcher.load_toml(toml, "", &err), err);
    REQUIRE_MESSAGE(launcher.start({}, &err), err);

    REQUIRE(wait_for_condition([&launcher]() {
      const auto peer = launcher.unit_status("peer");
      return peer && peer->heartbeat_age_ms > peer->watchdog_ms;
    }));

    launcher.request_stop();
    CHECK_FALSE(launcher.stop_group("g", &err));
    CHECK(launcher.stop_group("g", &err));
    CHECK(launcher.wait() == 1);
    const auto peer = launcher.unit_status("peer");
    REQUIRE(peer.has_value());
    CHECK(peer->state == Launcher::UnitState::kFailed);
    CHECK(peer->last_error == "Watchdog timeout.");
  }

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
      proc.args = {"-c", R"(trap 'kill -KILL $$' TERM; sleep 30 & echo ready > "$1"; wait)", "sh", ready.path};
      expected = "Process exited with code " + std::to_string(128 + SIGKILL) + ".";
    }

    Launcher launcher;
    std::string err;
    REQUIRE_MESSAGE(launcher.set_config(std::move(cfg), &err), err);
    REQUIRE_MESSAGE(launcher.start({}, &err), err);
    REQUIRE(wait_for_condition([&ready]() {
      std::ifstream input(ready.path);
      std::string line;
      return std::getline(input, line) && line == "ready";
    }));
    launcher.stop();
    CHECK(launcher.wait() == 1);
    const auto worker = launcher.unit_status("worker");
    REQUIRE(worker.has_value());
    CHECK(worker->state == Launcher::UnitState::kFailed);
    CHECK(worker->last_error == expected);
  }
#endif

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "deployment validates the combined host description") {
    Launcher::Config cfg;
    cfg.host_bin = VLINK_LAUNCHER_BIN;

    auto& group = cfg.groups.emplace_back();
    group.name = "shared";
    group.colocate = true;

    for (const auto* name : {"left", "right"}) {
      auto& module = cfg.modules.emplace_back();
      module.name = name;
      module.lib = "driver";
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

  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "cli_inspect_unit_mode_and_group_limits") {
    const ScopedRemoveFile manifest(make_temp_path("cli_inspect", ".toml"));
    std::ofstream(manifest.path) << "[launcher]\nname = \"inspect\"\n"
                                 << "[scheduler]\nname = \"main-loop\"\n"
                                 << "[[group]]\nname = \"core\"\n"
                                 << "[group.limits]\ncpu_quota_pct = 50\nmemory_mb = 256\n"
                                 << "[[module]]\nname = \"svc1\"\nlib = \"driver\"\n"
                                 << "mode = \"process\"\ngroup = \"core\"\n";

    using nlohmann::json;
    const auto inspect = json::parse(run_launcher_cli({"inspect", manifest.path, "--unit-mode", "plugin", "--json"}));
    const auto& module = inspect.at("units").at(0);
    CHECK(module.at("mode") == "plugin");
    CHECK(module.at("group") == "core");
    CHECK(module.at("limits") == "cpu=50%,mem=256M");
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
  }
}

// NOLINTEND
