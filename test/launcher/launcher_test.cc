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

#include <algorithm>
#include <array>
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
#include "../common_test.h"
#include "./launcher_test_utils.h"
#include "vlink/base/elapsed_timer.h"
#include "vlink/base/helpers.h"
#include "vlink/base/logger.h"
#include "vlink/base/timer.h"
#include "vlink/base/uuid.h"
#include "vlink/external/launcher_api.h"
#include "vlink/external/launcher_server.h"
#include "vlink/publisher.h"
#include "vlink/server.h"
#include "vlink/subscriber.h"

using namespace vlink_launcher_test;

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
      LauncherScheduler::Config cfg;
      cfg.queue = queue;
      std::promise<void> entered;
      std::promise<void> release;
      std::vector<int> order;
      LauncherScheduler sched(cfg);
      REQUIRE(sched.add_task("step", [&order]() { order.push_back(200); }));
      CHECK_FALSE(sched.post([]() {}));
      REQUIRE(sched.start());
      REQUIRE(sched.post([&entered, gate = release.get_future()]() {
        entered.set_value();
        (void)gate.wait_for(5s);
      }));
      REQUIRE(entered.get_future().wait_for(2s) == std::future_status::ready);
      REQUIRE(sched.post([&order]() { order.push_back(10); }, 10));
      REQUIRE(sched.post([&order]() { order.push_back(100); }, 100));
      auto step = std::async(std::launch::async, [&sched]() { return sched.step(); });
      REQUIRE(common_test::wait_until([&sched]() { return sched.stats().queued >= 3U; }, 5s));
      auto handle = sched.post_handle([&order]() { order.push_back(-1); });
      CHECK(handle.cancel());
      CHECK(sched.stats().dispatcher_busy);
      release.set_value();
      CHECK(step.get());
      REQUIRE(sched.wait_for_idle(2000));
      sched.stop();
      CHECK(handle.state() == TaskExecutionState::kCancelled);

      if (queue == MessageLoop::kPriorityType) {
        CHECK((order == std::vector<int>{200, 100, 10}));
      } else {
        CHECK((order == std::vector<int>{10, 100, 200}));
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
        LauncherContext ctx(sched, {});
        owned = ctx.post_delayed(5000U, []() {}, MessageLoop::kNormalPriority, backend);
        REQUIRE(owned > 0);

        LauncherContext peer(sched, {});
        CHECK_FALSE(peer.cancel_timer(owned));
        CHECK_FALSE(ctx.cancel_timer(timer));
        CHECK(peer.cancel_timer(peer.post_delayed(5000U, []() {}, MessageLoop::kNormalPriority, backend)));
      }

      CHECK_FALSE(sched.cancel_timer(owned));
      REQUIRE(common_test::wait_until([&ticks, &delayed]() { return ticks.load() >= 2 && delayed.load() == 1; }, 5s));
      CHECK(sched.cancel_timer(timer));
      REQUIRE(sched.wait_for_idle(2000));
      CHECK_FALSE(sched.cancel_timer(once));
      sched.stop();
    }
  }

  TEST_CASE("kmulti_stop_skips_pending_successors") {
    std::promise<void> entered;
    std::promise<void> release;
    auto gate = release.get_future();
    std::atomic<int> tail_runs{0};
    LauncherScheduler::Config cfg;
    cfg.mode = LauncherScheduler::Mode::kMulti;
    LauncherScheduler sched(cfg);
    REQUIRE(sched.add_task("first", [&entered, &gate]() {
      entered.set_value();
      (void)gate.wait_for(5s);
    }));
    REQUIRE(sched.add_task("tail", [&tail_runs]() { tail_runs.fetch_add(1, std::memory_order_relaxed); }, {"first"}));
    REQUIRE(sched.start());
    auto step = std::async(std::launch::async, [&sched]() { return sched.step(); });
    REQUIRE(entered.get_future().wait_for(2s) == std::future_status::ready);

    auto registration = sched.cancellation_token().register_callback([&release, &step]() {
      release.set_value();
      CHECK(step.wait_for(2s) == std::future_status::ready);
    });
    sched.stop();
    CHECK_FALSE(step.get());
    CHECK(tail_runs.load(std::memory_order_relaxed) == 0);
    CHECK(sched.step_count() == 0U);
  }

  TEST_CASE("retiring_event_timer_stays_busy_while_releasing_its_callback") {
    struct Capture final {
      std::promise<void> entered;
      std::future<void> released;
      std::promise<bool> completed;

      ~Capture() {
        entered.set_value();
        completed.set_value(released.wait_for(2s) == std::future_status::ready);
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
    REQUIRE(entered.wait_for(3s) == std::future_status::ready);
    CHECK(sched.cancel_timer(peer));
    release.set_value();
    REQUIRE(completed.wait_for(3s) == std::future_status::ready);
    CHECK(completed.get());
    sched.stop();
  }

#ifdef VLINK_ENABLE_COROUTINE
  TEST_CASE("routine resumptions respect FIFO ties and priority on the loop and a bound worker") {
    int worker = -1;
    LauncherScheduler::Config cfg;

    SUBCASE("loop batch priority budget") {}
    SUBCASE("bound worker priority queue") {
      cfg.mode = LauncherScheduler::Mode::kMulti;
      cfg.threads = 1U;
      worker = 0;
    }

    for (const auto queue : {MessageLoop::kNormalType, MessageLoop::kPriorityType}) {
      cfg.queue = queue;
      std::string trace;
      std::promise<void> entered;
      std::promise<void> release;
      LauncherScheduler sched(cfg);
      REQUIRE(sched.start());
      REQUIRE(sched.post([&entered, gate = release.get_future()]() {
        entered.set_value();
        (void)gate.wait_for(5s);
      }));
      REQUIRE(entered.get_future().wait_for(2s) == std::future_status::ready);

      const auto spawn = [&trace, &sched, worker](char id, uint16_t priority) {
        return sched.spawn_routine(
            {},
            [&trace, id](const LauncherRoutine::Context& self) -> Co::Task<void> {
              trace += id;

              if (co_await self.yield()) {
                trace += id;
              }

              if (co_await self.delay_ms(0U)) {
                trace += id;
              }

              if (co_await self.wait()) {
                trace += id;
              }
            },
            priority, worker);
      };

      auto low = spawn('L', 200);
      auto a = spawn('A', 300);
      auto b = spawn('B', 300);
      auto skipped = spawn('X', 400);
      CHECK(low.notify());
      CHECK(a.notify());
      CHECK(b.notify());
      CHECK(skipped.cancel());
      release.set_value();
      REQUIRE(common_test::wait_until([&sched]() { return sched.active_coroutines() == 0U; }, 5s));
      sched.stop();

      const auto priority_order = worker < 0 ? "ABABABLABLLL" : "ABABABABLLLL";
      CHECK(trace == (queue == MessageLoop::kPriorityType ? priority_order : "LABLABLABLAB"));
      CHECK(a.state() == LauncherRoutine::State::kCompleted);
      CHECK(b.state() == LauncherRoutine::State::kCompleted);
      CHECK(low.priority() == 200);
      CHECK(skipped.state() == LauncherRoutine::State::kCancelled);
      CHECK_FALSE(skipped.notify());
    }
  }

  TEST_CASE("routine placement survives notification, yielding and delayed wakeup on a busy worker") {
    LauncherScheduler::Config cfg;
    cfg.mode = LauncherScheduler::Mode::kMulti;
    cfg.queue = MessageLoop::kPriorityType;
    LauncherContext::InitData init;
    init.name = "control";
    init.params_json = R"({"launcher_routines":{"tick":{"worker":1,"priority":350}}})";
    std::vector<std::thread::id> threads;
    std::promise<std::thread::id> entered;
    std::promise<std::thread::id> idle;
    std::promise<void> release;
    LauncherScheduler sched(cfg);
    LauncherContext ctx(sched, std::move(init));
    REQUIRE(sched.start());
    const auto body = [&threads](const LauncherRoutine::Context& self) -> Co::Task<void> {
      threads.push_back(std::this_thread::get_id());
      co_await self.wait();
      threads.push_back(std::this_thread::get_id());
      co_await self.yield();
      threads.push_back(std::this_thread::get_id());
      co_await self.delay_ms(5U);
      threads.push_back(std::this_thread::get_id());
      co_await self.wait();
    };
    const auto tick = ctx.spawn_routine("tick", body);
    REQUIRE(common_test::wait_until([&tick]() { return tick.state() == LauncherRoutine::State::kWaiting; }, 5s));
    CHECK(tick.priority() == 350U);
    CHECK(tick.worker() == 1);
    CHECK(ctx.spawn_routine("tick", body).state() == LauncherRoutine::State::kInvalid);
    CHECK(sched.spawn_routine("bad", body, 100, 2).state() == LauncherRoutine::State::kInvalid);
    REQUIRE(tick.notify());
    REQUIRE(common_test::wait_until([&tick]() { return tick.state() == LauncherRoutine::State::kWaiting; }, 5s));
    const auto stats = sched.routine_stats();
    REQUIRE(stats.size() == 1U);
    CHECK(stats.front().unit == "control");
    CHECK(stats.front().name == "tick");
    CHECK(stats.front().resumes == 4U);
    CHECK(stats.front().migrations == 0U);
    CHECK(stats.front().state == "waiting");
    REQUIRE(threads.size() == 4U);
    CHECK(std::all_of(threads.begin(), threads.end(), [&threads](auto id) { return id == threads.front(); }));

    auto started = entered.get_future();
    const auto blocker = sched.spawn_routine(
        "busy",
        [&entered, gate = release.get_future()](const LauncherRoutine::Context&) -> Co::Task<void> {
          entered.set_value(std::this_thread::get_id());
          (void)gate.wait_for(5s);
          co_return;
        },
        100, 1);
    REQUIRE(started.wait_for(2s) == std::future_status::ready);
    CHECK(started.get() == threads.front());
    REQUIRE(tick.notify());
    auto other = idle.get_future();
    const auto peer = sched.spawn_routine(
        "peer",
        [&idle](const LauncherRoutine::Context&) -> Co::Task<void> {
          idle.set_value(std::this_thread::get_id());
          co_return;
        },
        100, 0);
    REQUIRE(other.wait_for(2s) == std::future_status::ready);
    CHECK(other.get() != threads.front());
    CHECK(tick.state() == LauncherRoutine::State::kReady);
    CHECK(sched.routine_stats(1U).size() == 1U);
    release.set_value();
    REQUIRE(common_test::wait_until([&sched]() { return sched.active_coroutines() == 0U; }, 5s));
    CHECK(sched.routine_stats().empty());
    CHECK(blocker.state() == LauncherRoutine::State::kCompleted);
    CHECK(peer.state() == LauncherRoutine::State::kCompleted);
    sched.stop();
  }

  TEST_CASE("routine on an idle worker can run while another worker fills its queue") {
    LauncherScheduler::Config cfg;
    cfg.mode = LauncherScheduler::Mode::kMulti;
    std::promise<void> entered;
    std::promise<void> release;
    std::promise<std::thread::id> worker;
    std::promise<std::thread::id> shared;
    LauncherScheduler sched(cfg);
    REQUIRE(sched.start());
    const auto control = sched.spawn_routine(
        "control",
        [&worker](const LauncherRoutine::Context& self) -> Co::Task<void> {
          worker.set_value(std::this_thread::get_id());
          co_await self.wait();
        },
        350, 1);
    REQUIRE(common_test::wait_until([&control]() { return control.state() == LauncherRoutine::State::kWaiting; }, 5s));
    const auto blocker = sched.spawn_routine(
        "busy",
        [&entered, gate = release.get_future()](const LauncherRoutine::Context& self) -> Co::Task<void> {
          entered.set_value();
          (void)gate.wait_for(10s);
          co_await self.yield();
        },
        100, 0);
    REQUIRE(entered.get_future().wait_for(2s) == std::future_status::ready);

    const auto capacity = sched.loop().get_max_task_count();
    const auto work = [](const LauncherRoutine::Context&) -> Co::Task<void> { co_return; };

    LauncherContext ctx(sched, {});
    auto payload = std::make_shared<int>(0);
    std::weak_ptr<int> weak = payload;
    const auto queued = ctx.spawn_routine(
        "queued", [payload = std::move(payload)](const LauncherRoutine::Context&) -> Co::Task<void> { co_return; }, 100,
        0);
    REQUIRE(queued.state() == LauncherRoutine::State::kReady);
    size_t accepted = 1U;

    for (size_t i = 1U; i < capacity; ++i) {
      const auto task = sched.spawn_routine({}, work, 100, 0);

      if (task.state() != LauncherRoutine::State::kInvalid) {
        ++accepted;
      }
    }

    CHECK(accepted == capacity - capacity / (2U * cfg.threads) - 1U);
    CHECK(sched.stats().worker_pending == accepted + 1U);
    CHECK(sched.active_coroutines() == accepted + 2U);
    CHECK(ctx.spawn_routine("full", work, 100, 0).state() == LauncherRoutine::State::kInvalid);
    REQUIRE(ctx.active_coroutines() == 1U);
    REQUIRE(queued.cancel());
    CHECK(queued.state() == LauncherRoutine::State::kCancelled);
    CHECK(weak.expired());
    CHECK(ctx.active_coroutines() == 0U);
    CHECK(sched.active_coroutines() == accepted + 1U);
    CHECK(ctx.spawn_routine("queued", work, 100, 1).state() != LauncherRoutine::State::kInvalid);
    auto posted = shared.get_future();
    REQUIRE(sched.post([&shared]() { shared.set_value(std::this_thread::get_id()); }));
    REQUIRE(posted.wait_for(2s) == std::future_status::ready);
    CHECK(posted.get() == worker.get_future().get());
    REQUIRE(control.notify());
    CHECK(common_test::wait_until([&control]() { return control.state() == LauncherRoutine::State::kCompleted; }, 5s));
    CHECK(blocker.state() == LauncherRoutine::State::kRunning);
    release.set_value();
    REQUIRE(common_test::wait_until([&sched]() { return sched.active_coroutines() == 0U; }, 5s));
    CHECK(blocker.state() == LauncherRoutine::State::kCompleted);
    REQUIRE(sched.wait_for_idle(2000));
    CHECK(sched.stats().worker_pending == 0U);
    sched.stop();
  }

  TEST_CASE("routine cancellation racing first dispatch runs the callback at most once") {
    std::promise<void> release;
    std::promise<void> entered;
    std::array<std::atomic<unsigned>, 256U> calls{};
    std::vector<LauncherRoutine> tasks;
    LauncherScheduler sched;
    LauncherContext ctx(sched, {});
    REQUIRE(sched.start());
    REQUIRE(sched.post([&entered, gate = release.get_future()]() {
      entered.set_value();
      (void)gate.wait_for(5s);
    }));
    REQUIRE(entered.get_future().wait_for(2s) == std::future_status::ready);

    for (auto& count : calls) {
      tasks.push_back(ctx.spawn_routine([&count](const LauncherRoutine::Context&) -> Co::Task<void> {
        ++count;
        co_return;
      }));
    }

    REQUIRE(ctx.active_coroutines() == calls.size());
    release.set_value();

    for (const auto& task : tasks) {
      (void)task.cancel();
    }

    REQUIRE(sched.wait_for_idle(2000));
    CHECK(ctx.active_coroutines() == 0U);

    for (size_t i = 0U; i < calls.size(); ++i) {
      const auto state = tasks[i].state();
      CHECK((state == LauncherRoutine::State::kCompleted || state == LauncherRoutine::State::kCancelled));
      CHECK(calls[i].load() <= 1U);
    }

    sched.stop();
  }

  TEST_CASE("routine cancellation holds its name until the running callback returns") {
    LauncherScheduler::Config cfg;
    cfg.mode = LauncherScheduler::Mode::kMulti;
    std::promise<void> entered;
    std::promise<void> release;
    LauncherScheduler sched(cfg);
    REQUIRE(sched.start());
    const auto first = sched.spawn_routine(
        "report",
        [&entered, gate = release.get_future()](const LauncherRoutine::Context&) -> Co::Task<void> {
          entered.set_value();
          (void)gate.wait_for(5s);
          co_return;
        },
        100, 0);
    REQUIRE(entered.get_future().wait_for(2s) == std::future_status::ready);
    REQUIRE(first.cancel());
    const auto work = [](const LauncherRoutine::Context&) -> Co::Task<void> { co_return; };
    CHECK(sched.spawn_routine("report", work, 100, 1).state() == LauncherRoutine::State::kInvalid);
    const auto stats = sched.routine_stats();
    REQUIRE(stats.size() == 1U);
    CHECK(stats.front().worker == 0);
    release.set_value();
    REQUIRE(common_test::wait_until([&first]() { return first.state() == LauncherRoutine::State::kCancelled; }, 5s));
    CHECK(sched.spawn_routine("report", work, 100, 1).state() != LauncherRoutine::State::kInvalid);
    sched.stop();
  }

  TEST_CASE("routine cancelled during sleep measures only the wait behind a busy worker") {
    std::promise<void> busy;
    std::promise<void> release;
    std::promise<bool> resumed;
    std::promise<void> finish;
    LauncherScheduler sched;
    REQUIRE(sched.start());
    const auto timer = sched.spawn_routine(
        "timer", [&resumed, gate = finish.get_future()](const LauncherRoutine::Context& self) -> Co::Task<void> {
          const bool elapsed = co_await self.delay_ms(60000U);
          resumed.set_value(elapsed);
          (void)gate.wait_for(5s);
        });
    REQUIRE(common_test::wait_until([&timer]() { return timer.state() == LauncherRoutine::State::kSleeping; }, 5s));
    REQUIRE(sched.post([&busy, gate = release.get_future()]() {
      busy.set_value();
      (void)gate.wait_for(5s);
    }));
    REQUIRE(busy.get_future().wait_for(2s) == std::future_status::ready);
    REQUIRE(timer.cancel());
    CHECK(timer.state() == LauncherRoutine::State::kReady);
    auto result = resumed.get_future();
    CHECK(result.wait_for(20ms) == std::future_status::timeout);
    release.set_value();
    REQUIRE(result.wait_for(2s) == std::future_status::ready);
    CHECK_FALSE(result.get());
    const auto stats = sched.routine_stats();
    REQUIRE(stats.size() == 1U);
    CHECK(stats.front().last_wait_us >= 10000U);
    CHECK(stats.front().max_wait_us >= stats.front().last_wait_us);
    finish.set_value();
    sched.stop();
  }

  TEST_CASE("routine component drains bursts, restarts inside on_proc and resumes after saturation") {
    struct Sink final : LauncherComponent<uint64_t> {
      Sink() : LauncherComponent({"intra://launcher/routine/camera#direct"}) {}

      void on_proc(LauncherContext& ctx, const uint64_t& frame) override {
        frames.push_back(frame);

        if (frame == 20U) {
          on_stop(ctx);
          restarted = on_start(ctx);
        }
      }

      std::vector<uint64_t> frames;
      bool restarted{false};
    };

    std::promise<void> entered;
    std::promise<void> release;
    std::promise<bool> cleaned;
    LauncherScheduler::Config cfg;
    cfg.strategy = MessageLoop::kBlockStrategy;
    LauncherScheduler sched(cfg);
    LauncherContext::InitData init;
    init.name = "vision";
    init.params_json = R"({"launcher_routines":{"on_proc":{"priority":320}}})";
    LauncherContext ctx(sched, std::move(init));
    Sink sink;
    REQUIRE(sched.start());
    REQUIRE(sink.on_init(ctx));
    REQUIRE(sink.on_start(ctx));
    Publisher<uint64_t> camera("intra://launcher/routine/camera#direct");
    REQUIRE(sched.post([&camera]() {
      for (uint64_t frame = 1U; frame <= 20U; ++frame) {
        (void)camera.publish(frame);
      }
    }));
    REQUIRE(sched.wait_for_idle(2000));
    REQUIRE(sink.restarted);

    auto result = sched.loop().invoke_task([&sink, &ctx]() {
      sink.on_stop(ctx);
      return sink.on_start(ctx);
    });
    REQUIRE(result.wait_for(2s) == std::future_status::ready);
    REQUIRE(result.get());

    const auto waiter = sched.spawn_routine([&cleaned](const LauncherRoutine::Context& self) -> Co::Task<void> {
      const auto thread = std::this_thread::get_id();
      const bool notified = co_await self.wait();
      cleaned.set_value(!notified && thread == std::this_thread::get_id());
    });
    REQUIRE(common_test::wait_until([&waiter]() { return waiter.state() == LauncherRoutine::State::kWaiting; }, 5s));
    REQUIRE(sched.post([&entered, gate = release.get_future()]() {
      entered.set_value();
      (void)gate.wait_for(5s);
    }));
    REQUIRE(entered.get_future().wait_for(2s) == std::future_status::ready);

    const auto capacity = sched.loop().get_max_task_count();

    for (size_t i = 0; i < capacity; ++i) {
      REQUIRE(sched.post([]() {}));
    }

    REQUIRE(camera.publish(21U));
    REQUIRE(waiter.cancel());
    auto cleanup = cleaned.get_future();
    CHECK(cleanup.wait_for(20ms) == std::future_status::timeout);
    release.set_value();
    REQUIRE(cleanup.wait_for(2s) == std::future_status::ready);
    CHECK(cleanup.get());
    REQUIRE(common_test::wait_until([&sink]() { return sink.processed_count() == 1U; }, 5s));
    REQUIRE(sched.wait_for_idle(2000));
    CHECK(sink.dropped_count() == 0U);
    REQUIRE(sink.frames.size() == 21U);

    for (size_t i = 0U; i < sink.frames.size(); ++i) {
      CHECK(sink.frames[i] == i + 1U);
    }

    const auto stats = sched.routine_stats();
    REQUIRE(stats.size() == 1U);
    CHECK(stats.front().priority == 320U);
    CHECK(stats.front().name == "on_proc");
    sink.on_stop(ctx);
    sched.stop();
    CHECK(sched.routine_stats().empty());
  }

#endif

  TEST_CASE("component serializes a new burst across an on_proc restart on a multi scheduler") {
    struct Sink final : LauncherComponent<uint64_t> {
      Sink() : LauncherComponent({"intra://launcher/routine/restart#direct"}) {}

      bool on_component_start(LauncherContext&) override {
        if (cancel_on_restart && started) {
          (void)source.request_cancel();
        }

        started = true;
        return true;
      }

      void on_proc(LauncherContext& ctx, const uint64_t& frame) override {
        if (frame == 1U) {
          on_stop(ctx);

          if (cancel) {
            (void)source.request_cancel();
          }

          restarted.set_value(on_start(ctx));
          (void)release.get_future().wait_for(5s);

          if (fail) {
            throw 1;
          }
        } else {
          received.set_value(frame);
        }
      }

      CancellationSource source;
      bool cancel{false};
      bool cancel_on_restart{false};
      bool started{false};
      bool fail{false};
      std::promise<bool> restarted;
      std::promise<void> release;
      std::promise<uint64_t> received;
    };

    LauncherScheduler::Config cfg;
    cfg.mode = LauncherScheduler::Mode::kMulti;
    LauncherScheduler sched(cfg);
    Sink sink;
    LauncherContext::InitData init;
    bool stop = false;
    SUBCASE("task dispatch") {
      SUBCASE("external stop waits for the old callback") { stop = true; }
      SUBCASE("exception during handover still delivers the next frame") { sink.fail = true; }
      SUBCASE("deliver the pending frame after the old callback returns") {}
    }
#ifdef VLINK_ENABLE_COROUTINE
    SUBCASE("routine dispatch") {
      init.params_json = R"({"launcher_routines":{"on_proc":{"priority":320}}})";
      SUBCASE("module cancellation prevents handover") { sink.cancel = true; }
      SUBCASE("cancellation during the start hook prevents handover") { sink.cancel_on_restart = true; }
      SUBCASE("external stop waits for the old callback") { stop = true; }
      SUBCASE("exception during handover still delivers the next frame") { sink.fail = true; }
      SUBCASE("exception during handover releases the new strand") {
        stop = true;
        sink.fail = true;
      }
      SUBCASE("deliver the pending frame after the old callback returns") {}
    }
#endif

    init.cancellation_token = sink.source.token();
    LauncherContext ctx(sched, std::move(init));
    REQUIRE(sched.start());
    REQUIRE(sink.on_init(ctx));
    REQUIRE(sink.on_start(ctx));
    Publisher<uint64_t> camera("intra://launcher/routine/restart#direct");

    REQUIRE(camera.publish(1U));
    auto restarted = sink.restarted.get_future();
    REQUIRE(restarted.wait_for(2s) == std::future_status::ready);

    if (sink.cancel || sink.cancel_on_restart) {
      CHECK_FALSE(restarted.get());
      sink.release.set_value();
      sched.stop();
      return;
    }

    REQUIRE(restarted.get());
    REQUIRE(camera.publish(2U));
    auto received = sink.received.get_future();
#ifdef VLINK_ENABLE_COROUTINE
    CHECK(ctx.active_coroutines() == (ctx.has_routine_config("on_proc") ? 1U : 0U));
#endif
    CHECK(received.wait_for(20ms) == std::future_status::timeout);

    if (stop) {
      auto stopped = std::async(std::launch::async, [&sink, &ctx]() { sink.on_stop(ctx); });
      CHECK(stopped.wait_for(20ms) == std::future_status::timeout);
      sink.release.set_value();
      stopped.get();
    } else {
      sink.release.set_value();
      REQUIRE(received.wait_for(2s) == std::future_status::ready);
      CHECK(received.get() == 2U);
      sink.on_stop(ctx);
    }

    sched.stop();
  }

#ifdef VLINK_ENABLE_COROUTINE
  TEST_CASE("routine component destruction after scheduler shutdown does not require a live context") {
    struct Sink final : LauncherComponent<uint64_t> {
      Sink() : LauncherComponent({"intra://launcher/routine/lifetime#direct"}) {}

      void on_proc(LauncherContext&, const uint64_t&) override {}
    };

    LauncherScheduler sched;
    Sink sink;
    REQUIRE(sched.start());

    {
      LauncherContext::InitData init;
      init.params_json = R"({"launcher_routines":{"on_proc":{}}})";
      LauncherContext ctx(sched, std::move(init));
      REQUIRE(sink.on_init(ctx));
      REQUIRE(sink.on_start(ctx));
      sched.stop();
      CHECK(ctx.active_coroutines() == 0U);
    }
  }

  TEST_CASE("routine notifications coalesce until the waiter resumes") {
    std::atomic<unsigned> wakes{0U};
    LauncherScheduler sched;
    REQUIRE(sched.start());
    auto routine = sched.spawn_routine([&wakes](const LauncherRoutine::Context& self) -> Co::Task<void> {
      while (co_await self.wait()) {
        ++wakes;
      }
    });
    REQUIRE(common_test::wait_until([&routine]() { return routine.state() == LauncherRoutine::State::kWaiting; }, 5s));
    REQUIRE(sched.post([routine]() {
      (void)routine.notify();
      (void)routine.notify();
    }));
    REQUIRE(common_test::wait_until(
        [&routine, &wakes]() { return wakes.load() != 0U && routine.state() == LauncherRoutine::State::kWaiting; },
        5s));
    sched.stop();
    CHECK(wakes.load() == 1U);
  }

  TEST_CASE("routine notification and cancellation races resume each waiter once") {
    LauncherScheduler::Config cfg;
    cfg.mode = LauncherScheduler::Mode::kMulti;
    std::atomic<size_t> resumed{0U};
    std::vector<LauncherRoutine> routines;
    LauncherScheduler sched(cfg);
    REQUIRE(sched.start());

    for (size_t i = 0; i < 64U; ++i) {
      routines.push_back(sched.spawn_routine([&resumed](const LauncherRoutine::Context& self) -> Co::Task<void> {
        co_await self.wait();
        ++resumed;
      }));
    }

    REQUIRE(common_test::wait_until(
        [&routines]() {
          return std::all_of(routines.begin(), routines.end(), [](const LauncherRoutine& routine) {
            return routine.state() == LauncherRoutine::State::kWaiting;
          });
        },
        5s));
    std::promise<void> gate;
    auto notifier = std::async(std::launch::async, [&routines, start = gate.get_future()]() {
      start.wait();

      for (const auto& routine : routines) {
        (void)routine.notify();
      }
    });
    gate.set_value();

    for (const auto& routine : routines) {
      (void)routine.cancel();
    }

    notifier.get();
    REQUIRE(common_test::wait_until([&sched]() { return sched.active_coroutines() == 0U; }, 5s));
    CHECK(resumed.load() == routines.size());
    sched.stop();
  }

  TEST_CASE("routine module stays in flight while its exception is being reported") {
    struct Failure final : std::exception {
      explicit Failure(LauncherContext& owner, std::atomic<bool>& result) : ctx(owner), active(result) {}

      ~Failure() override { active.store(ctx.active_coroutines() != 0U); }

      const char* what() const noexcept override { return "routine failure"; }

      LauncherContext& ctx;
      std::atomic<bool>& active;
    };

    bool non_standard = false;
    SUBCASE("standard exception") {}
    SUBCASE("non-standard exception") { non_standard = true; }

    std::atomic<bool> active{false};
    LauncherScheduler sched;
    LauncherContext ctx(sched, {});
    REQUIRE(sched.start());
    const auto task =
        ctx.spawn_routine([&ctx, &active, non_standard](const LauncherRoutine::Context&) -> Co::Task<void> {
          if (non_standard) {
            throw std::make_shared<Failure>(ctx, active);
          }

          throw Failure(ctx, active);
          co_return;
        });
    REQUIRE(common_test::wait_until([&task]() { return task.state() == LauncherRoutine::State::kFailed; }, 5s));
    sched.stop();
    CHECK(active.load());
  }

  TEST_CASE("routine module stays in flight until an external cancellation callback returns") {
    std::promise<void> ready;
    std::promise<void> entered;
    std::promise<void> release;
    LauncherScheduler sched;
    LauncherContext ctx(sched, {});
    REQUIRE(sched.start());

    const auto routine =
        ctx.spawn_routine([&ready, &entered, &release](const LauncherRoutine::Context& self) -> Co::Task<void> {
          auto started = entered.get_future();
          auto registration = self.cancellation_token().register_callback([&entered, gate = release.get_future()]() {
            entered.set_value();
            (void)gate.wait_for(5s);
          });

          ready.set_value();
          (void)started.wait_for(5s);
          co_return;
        });

    REQUIRE(ready.get_future().wait_for(2s) == std::future_status::ready);
    auto cancelling = std::async(std::launch::async, [&routine]() { return routine.cancel(); });
    REQUIRE(
        common_test::wait_until([&routine]() { return routine.state() == LauncherRoutine::State::kCancelled; }, 5s));
    CHECK(ctx.active_coroutines() == 1U);
    release.set_value();
    CHECK(cancelling.get());
    CHECK(ctx.active_coroutines() == 0U);
    sched.stop();
  }

  TEST_CASE("intra sensor bursts wake a module routine and module stop drains it") {
    LauncherScheduler::Config cfg;
    cfg.mode = LauncherScheduler::Mode::kMulti;
    cfg.queue = MessageLoop::kPriorityType;
    CancellationSource source;
    LauncherContext::InitData init;
    init.priority = 350;
    init.cancellation_token = source.token();
    std::atomic<uint64_t> latest{0U};
    std::vector<uint64_t> processed;
    std::promise<void> entered;
    std::promise<void> release;
    LauncherScheduler sched(cfg);
    LauncherContext ctx(sched, std::move(init));
    REQUIRE(sched.start());
    auto routine = ctx.spawn_routine([&entered, gate = release.get_future(), &processed,
                                      &latest](const LauncherRoutine::Context& self) mutable -> Co::Task<void> {
      entered.set_value();
      (void)gate.wait_for(5s);

      while (co_await self.wait()) {
        processed.push_back(latest.load(std::memory_order_acquire));
      }
    });
    REQUIRE(entered.get_future().wait_for(2s) == std::future_status::ready);
    CHECK(routine.priority() == 350);
    CHECK(ctx.active_coroutines() == 1U);

    Subscriber<uint64_t> sub("intra://launcher/routine/lidar#direct");
    Publisher<uint64_t> pub("intra://launcher/routine/lidar#direct");
    REQUIRE(sub.listen([routine, &latest](const uint64_t& frame) {
      latest.store(frame, std::memory_order_release);
      (void)routine.notify();
    }));
    REQUIRE(pub.publish(1U));
    REQUIRE(pub.publish(2U));
    release.set_value();
    REQUIRE(common_test::wait_until([&routine]() { return routine.state() == LauncherRoutine::State::kWaiting; }, 5s));
    REQUIRE(pub.publish(3U));
    REQUIRE(common_test::wait_until([&routine]() { return routine.state() == LauncherRoutine::State::kWaiting; }, 5s));
    source.request_cancel();
    REQUIRE(common_test::wait_until([&ctx]() { return ctx.active_coroutines() == 0U; }, 5s));
    CHECK(routine.state() == LauncherRoutine::State::kCancelled);
    CHECK_FALSE(routine.notify());
    CHECK((processed == std::vector<uint64_t>{2U, 3U}));
    CHECK(sched.is_running());
    sched.stop();
  }

  TEST_CASE("routine cancellation survives handle reset and scheduler restart") {
    std::atomic<bool> delay_cancelled{false};
    LauncherScheduler sched;
    const auto wait = [&delay_cancelled](const LauncherRoutine::Context& self) -> Co::Task<void> {
      co_await self.wait();
      const bool resumed = co_await self.delay_ms(60000U);
      delay_cancelled.store(!resumed);
    };
    CHECK(sched.spawn_routine(wait).state() == LauncherRoutine::State::kInvalid);
    REQUIRE(sched.start());
    auto routine = sched.spawn_routine(wait);
    const auto observer = routine;
    REQUIRE(common_test::wait_until([&routine]() { return routine.state() == LauncherRoutine::State::kWaiting; }, 5s));
    auto registration = routine.cancellation_token().register_callback([&routine]() { routine = {}; });
    CHECK(routine.cancel());
    CHECK(routine.state() == LauncherRoutine::State::kInvalid);
    REQUIRE(
        common_test::wait_until([&observer]() { return observer.state() == LauncherRoutine::State::kCancelled; }, 5s));
    CHECK(delay_cancelled.load());

    auto sleeper = sched.spawn_routine(
        [](const LauncherRoutine::Context& self) -> Co::Task<void> { co_await self.delay_ms(60000U); });
    REQUIRE(common_test::wait_until([&sleeper]() { return sleeper.state() == LauncherRoutine::State::kSleeping; }, 5s));
    sched.stop();
    CHECK(sleeper.state() == LauncherRoutine::State::kCancelled);
    REQUIRE(sched.start());
    CHECK_FALSE(sleeper.notify());
    auto failed = sched.spawn_routine([](const LauncherRoutine::Context& self) -> Co::Task<void> {
      co_await self.yield();
      throw std::runtime_error("routine failure");
    });
    REQUIRE(common_test::wait_until([&failed]() { return failed.state() == LauncherRoutine::State::kFailed; }, 5s));
    CHECK_FALSE(failed.cancel());
    sched.stop();
  }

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
    CHECK(done.wait_for(0s) == std::future_status::timeout);
    gate.set_value();
    CHECK(done.wait_for(3s) == std::future_status::ready);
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
    REQUIRE(completed.wait_for(3s) == std::future_status::ready);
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
    REQUIRE(completed.wait_for(2s) == std::future_status::ready);
    CHECK(completed.get());
    sched.stop();
    CHECK(trace == "ABAB");
  }

  TEST_CASE("cancelled_step_retains_the_coroutine_factory_until_frame_destruction") {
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
    CHECK(common_test::wait_until([&retained]() { return retained.expired(); }, 3s));
    other.quit();
    other.wait_for_quit();
  }
#endif

  TEST_CASE("component_direct_delivery_preserves_snapshots_and_never_blocks_publishers") {
    struct Sink final : LauncherComponent<Bytes, Bytes> {
      Sink() : LauncherComponent({"intra://fusion/data#direct", "intra://fusion/aux#direct"}) {}

      void on_proc(LauncherContext& ctx, const Bytes& data, const Bytes& aux) override {
        if (data[0] == 0U) {
          throw 1;
        }

        if (restart) {
          on_stop(ctx);
          restart = !on_start(ctx);
        }

        primary = data[0];
        auxiliary = aux[0];
      }

      bool restart{false};
      uint8_t primary{0U};
      uint8_t auxiliary{0U};
    };

    LauncherScheduler::Config cfg;
    cfg.strategy = MessageLoop::kBlockStrategy;
    LauncherScheduler sched(cfg);
    REQUIRE(sched.start());
    LauncherContext ctx(sched, {});
    Sink sink;
    REQUIRE(sink.on_init(ctx));
    REQUIRE(sink.on_start(ctx));
    Publisher<Bytes> data("intra://fusion/data#direct");
    Publisher<Bytes> aux("intra://fusion/aux#direct");

    std::promise<void> entered;
    std::promise<void> release;
    REQUIRE(sched.post([&entered, gate = release.get_future()]() {
      entered.set_value();
      (void)gate.wait_for(5s);
    }));
    REQUIRE(entered.get_future().wait_for(2s) == std::future_status::ready);

    uint8_t x = 11U;
    uint8_t y = 22U;
    REQUIRE(aux.publish(Bytes::shallow_copy(&y, 1U)));

    SUBCASE("non_standard_exception_preserves_the_next_sample") {
      REQUIRE(data.publish(Bytes{0U}));
      REQUIRE(data.publish(Bytes::shallow_copy(&x, 1U)));
      release.set_value();
    }

    SUBCASE("queued_primary_owns_the_data_and_its_aux_snapshot") {
      REQUIRE(data.publish(Bytes::shallow_copy(&x, 1U)));
      x = 33U;
      y = 44U;
      REQUIRE(aux.publish(Bytes::shallow_copy(&y, 1U)));
      release.set_value();
    }

    SUBCASE("reentrant_restart_counts_the_next_run_separately") {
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

      for (size_t i = 0; i < capacity; ++i) {
        REQUIRE(sched.post([]() {}));
      }

      auto sent = std::async(std::launch::async, [&data, &x]() { return data.publish(Bytes::shallow_copy(&x, 1U)); });
      CHECK(sent.wait_for(500ms) == std::future_status::ready);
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
    defined(VLINK_SUPPORT_ZENOH) || defined(VLINK_SUPPORT_SHM2)
  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "scheduler status groups component counts by owning scheduler") {
    const auto name = "fusion_" + Uuid::random_hex(6);
    launcher::TransportOpts opts;
    opts.domain_id = 191;
    opts.security = false;
    const auto url = launcher::make_status_url(opts, name);
    LauncherStatusSrv status(url, opts);
    REQUIRE(status.init());
    REQUIRE(status.listen([&name](const launcher::StatusReqPacket& req, launcher::StatusRespPacket& resp) {
      resp.info.name = name;
      resp.instance_id = "id";
      resp.info.units.emplace_back().name = "camera";
      resp.info.units.emplace_back().name = "lidar";
      resp.info.schedulers.emplace_back().unit_indices = {1U};
      resp.info.schedulers.emplace_back().unit_indices = {0U};

      if (req.include_components) {
        resp.components = {{0U, 21U, 3U}, {1U, 42U, 7U}};
      }
    }));

    const auto text =
        run_launcher_cli({"status", name, "--schedulers", "--plain", "--status-url", url, "--no-security"});
    const auto lidar = text.find("component=lidar  processed=42  dropped=7");
    const auto camera = text.find("component=camera  processed=21  dropped=3");
    CHECK(text.find("units=lidar") < lidar);
    CHECK(lidar < text.find("units=camera"));
    CHECK(text.find("units=camera") < camera);
    CHECK(camera != std::string::npos);

    const auto result = nlohmann::json::parse(run_launcher_cli(
        {"status", name, "--schedulers", "--unit", "camera", "--json", "--status-url", url, "--no-security"}));
    REQUIRE(result.at("components").size() == 1U);
    CHECK(result.at("components").at(0).at("unit") == "camera");
    CHECK(result.at("components").at(0).at("dropped") == 3U);

    const auto perf = nlohmann::json::parse(
        run_launcher_cli({"status", name, "--perf", "--json", "--status-url", url, "--no-security"}));
    CHECK(perf.at("schedulers").size() == 2U);
    CHECK_FALSE(perf.contains("components"));
  }

#ifdef VLINK_TEST_LAUNCHER_MODULE
  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "component counts follow local and hosted module lifetimes") {
    const auto name = "counts_" + Uuid::random_hex(6);
    const ScopedRemoveFile manifest(make_temp_path("components", ".toml"));
    std::ofstream(manifest.path) << "launcher = {name=\"" << name << "\"}\n"
                                 << R"(
scheduler = {mode="single"}
group = [{name="io", colocate=true}]
module = [
  {name="consumer", lib="launcher_switch_module", class="ConsumerModule", mode="plugin"},
  {name="sensor", lib="launcher_switch_module", class="SensorModule", mode="plugin", period_ms=20},
  {name="remote_sensor", lib="launcher_switch_module", class="SensorModule", mode="process", group="io", period_ms=20},
  {name="remote_consumer", lib="launcher_switch_module", class="ConsumerModule", mode="process", group="io"}
]
)";

    const ScopedEnvGuard prefix("VLINK_LAUNCHER_URL_PREFIX", "");
    const ScopedEnvGuard status_url("VLINK_LAUNCHER_STATUS_URL", "");
    const ScopedEnvGuard control_url("VLINK_LAUNCHER_CONTROL_URL", "");
    const ScopedEnvGuard notify_url("VLINK_LAUNCHER_NOTIFY_URL", "");
    Launcher::TransportConfig tr;
    tr.security = false;

    Process server;
    server.set_inherit_environment(true);
    server.set_environment(
        {{"VLINK_LAUNCHER_HOST_BIN", launcher_bin()}, {"VLINK_LAUNCHER_PLUGIN_DIR", ""}, {"VLINK_INTRA_BIND", ""}});
    server.start(launcher_bin(), {"run", manifest.path, "--plain", "--no-proxy", "--no-security"});
    REQUIRE(server.wait_for_started());

    LauncherClient client(name, tr);
    LauncherClient::QueryOptions options;
    options.perf = true;
    Launcher::StatusSnapshot snapshot;
    std::vector<Launcher::ComponentDiag> components;
    REQUIRE(common_test::wait_until(
        [&]() {
          return client.query(snapshot, components, options) && snapshot.info.pending_hosts == 0U &&
                 components.size() == 2U && components[0].processed > 0U && components[1].processed > 0U;
        },
        15s));

    std::sort(components.begin(), components.end(),
              [](const auto& lhs, const auto& rhs) { return lhs.unit_index < rhs.unit_index; });
    CHECK(snapshot.info.units.at(components.front().unit_index).name == "consumer");
    const auto& hosted = snapshot.info.units.at(components.back().unit_index);
    CHECK(hosted.name == "remote_consumer");
    CHECK(hosted.pid > 0);
    CHECK(hosted.pid != snapshot.info.pid);

    Launcher::ControlResult result;
    REQUIRE(client.control(Launcher::ControlOp::kStopUnit, "sensor", result));
    REQUIRE(client.control(Launcher::ControlOp::kStopUnit, "consumer", result));
    options.perf = false;
    options.include_dag = true;
    REQUIRE(client.query(snapshot, components, options));
    CHECK(components.empty());
    REQUIRE(client.control(Launcher::ControlOp::kStartUnit, "consumer", result));
    REQUIRE(client.query(snapshot, components, options));
    REQUIRE(components.size() == 1U);
    CHECK(components.front().processed == 0U);
    CHECK(components.front().dropped == 0U);

    REQUIRE(client.control(Launcher::ControlOp::kStopInstance, {}, result));
    REQUIRE(server.wait_for_finished(10000));
    CHECK(server.get_exit_code() == 0);
  }
#endif
#endif

#if defined(VLINK_SUPPORT_DDS) || defined(VLINK_SUPPORT_DDSC) || defined(VLINK_SUPPORT_DDSR) || \
    defined(VLINK_SUPPORT_ZENOH) || defined(VLINK_SUPPORT_SHM2) || defined(VLINK_SUPPORT_SHM)
  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "shared host status keeps declaration order across selection") {
    const std::string toml = R"(
group = [{name="shared", colocate=true, autostart=false}]
module = [
  {name="sink", lib="m", mode="process", group="shared", depends_on=["source"]},
  {name="source", lib="m", mode="process", group="shared"},
  {name="tap", lib="m", mode="process", group="shared"},
  {name="unused", lib="m", mode="process", group="shared", enabled=false},
]
)";
    Launcher launcher;
    std::string err;
    REQUIRE_MESSAGE(launcher.load_toml(toml, {}, &err), err);
    REQUIRE_MESSAGE(launcher.start({}, &err), err);
    const auto tap = launcher.unit_status("tap");
    REQUIRE(tap.has_value());
    const auto units = launcher.status();
    REQUIRE_EQ(units.size(), 3U);
    CHECK(tap->colocated_units() == std::vector<std::string>{"sink", "source"});
    CHECK(units.at(2).colocated_units() == tap->colocated_units());
    launcher.stop();
  }

#ifndef _WIN32
  TEST_CASE_FIXTURE(LauncherTestEnvFixture, "stop_group after process timeout") {
    const std::string toml =
        "[[process]]\ncmd = \"sleep\"\nargs = [\"15\"]\n"
        "name = \"peer\"\ngroup = \"g\"\nrequired = true\nwatchdog_ms = 200\n";
    Launcher launcher;
    std::string err;
    REQUIRE_MESSAGE(launcher.load_toml(toml, "", &err), err);
    REQUIRE_MESSAGE(launcher.start({}, &err), err);

    REQUIRE(common_test::wait_until(
        [&launcher]() {
          const auto peer = launcher.unit_status("peer");
          return peer && peer->heartbeat_age_ms > peer->watchdog_ms;
        },
        5s));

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
    REQUIRE(common_test::wait_until(
        [&ready]() {
          std::ifstream input(ready.path);
          std::string line;
          return std::getline(input, line) && line == "ready";
        },
        5s));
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
    cfg.host_bin = launcher_bin();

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
    std::ofstream(manifest.path) << R"(
group = [{name="core", limits={cpu_quota_pct=50, memory_mb=256}}]
module = [{name="svc1", lib="driver", mode="process", group="core"}]
)";

    using json = nlohmann::ordered_json;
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
    auto& routine = packet.routines.emplace_back();
    routine.scheduler_index = 1U;
    routine.stats.unit = "unit";
    routine.stats.name = "on_proc";
    routine.stats.max_wait_us = 432U;
    packet.routines_sampled = true;
    packet.components.push_back({0U, 1ULL << 34, 7U});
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
    REQUIRE(received.routines.size() == 1U);
    CHECK(received.routines_sampled);
    CHECK(received.routines.front().stats.max_wait_us == 432U);
    CHECK(received.routines.front().stats.unit == "unit");
    REQUIRE(received.components.size() == 1U);
    CHECK(received.components.front().processed == (1ULL << 34));
    CHECK(received.components.front().dropped == 7U);

    SUBCASE("component on missing unit") { packet.components.front().unit_index = 1U; }
    SUBCASE("component on external process") { packet.info.units.front().is_module = false; }
    SUBCASE("routine on unrelated scheduler") { routine.scheduler_index = 0U; }
    SUBCASE("routine on missing worker") { routine.stats.worker = 0; }
    SUBCASE("invalid index") { diag.unit_indices.front() = 1U; }
    SUBCASE("invalid scheduler index") { packet.info.dag_tasks.front().scheduler_index = 2U; }
    SUBCASE("invalid mode") { diag.config.mode = static_cast<LauncherScheduler::Mode>(255); }

    REQUIRE((packet >> bytes));
    CHECK_FALSE((received << bytes));
    CHECK(received.info.units.empty());
    CHECK(received.info.schedulers.empty());
  }

  TEST_CASE("routine and component diagnostics are requested only for scheduler snapshots") {
    Launcher::TransportConfig tr;
    tr.security = false;
    tr.url_prefix = "intra://routines_" + Uuid::random_hex(6) + "/";
    tr.status_url = tr.url_prefix + "status";
    std::atomic<unsigned> samples{0U};
    std::atomic<unsigned> component_samples{0U};
    Server<launcher::StatusReqPacket, launcher::StatusRespPacket> status(tr.status_url);
    REQUIRE(status.listen([&](const launcher::StatusReqPacket& req, launcher::StatusRespPacket& resp) {
      resp.info.name = "fusion";
      resp.instance_id = "id";

      if (req.include_routines) {
        ++samples;
        resp.info.units.emplace_back().name = "consumer";
        resp.info.schedulers.emplace_back().unit_indices.push_back(0U);
        resp.routines.emplace_back().stats.name = "worker";
      }

      if (req.include_components) {
        ++component_samples;
        resp.components.push_back({0U, 21U, 3U});
      }
    }));
    LauncherClient client("fusion", tr);
    Launcher::StatusSnapshot snapshot;
    LauncherClient::QueryOptions options;
    REQUIRE(client.query(snapshot, options));
    options.include_dag = true;
    REQUIRE(client.query(snapshot.info, options));
    CHECK(samples.load() == 0U);
    REQUIRE(client.query(snapshot, options));
    CHECK(samples.load() == 1U);
    CHECK(component_samples.load() == 0U);
    REQUIRE(snapshot.routines.size() == 1U);
    CHECK(snapshot.routines.front().stats.name == "worker");

    std::vector<Launcher::ComponentDiag> components;
    REQUIRE(client.query(snapshot, components, options));
    CHECK(component_samples.load() == 1U);
    REQUIRE(components.size() == 1U);
    CHECK(snapshot.info.units.at(components.front().unit_index).name == "consumer");
    CHECK(components.front().processed == 21U);
    CHECK(components.front().dropped == 3U);

    options.include_dag = false;
    REQUIRE(client.query(snapshot, components, options));
    CHECK(component_samples.load() == 1U);
    CHECK(components.empty());
  }

  TEST_CASE("launcher control deadlines and instance identity") {
    Launcher::TransportConfig tr;
    tr.security = false;
    tr.url_prefix = "intra://control_" + Uuid::random_hex(6) + "/";
    tr.status_url = tr.url_prefix + "status";
    tr.control_url = tr.url_prefix + "control";

    SUBCASE("first control shares its deadline with the identity query") {
      std::promise<void> entered;
      std::promise<void> release;
      auto released = release.get_future();
      Server<launcher::StatusReqPacket, launcher::StatusRespPacket> status(tr.status_url);
      Server<launcher::ControlReqPacket, launcher::ControlRespPacket> control(tr.control_url);
      REQUIRE(status.listen([&entered, &released](const launcher::StatusReqPacket&, launcher::StatusRespPacket& resp) {
        entered.set_value();
        (void)released.wait_for(2s);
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
        REQUIRE(started.wait_for(2s) == std::future_status::ready);
      }

      SUBCASE("waiting for the identity response") {}

      Launcher::ControlResult result;
      ElapsedTimer elapsed;
      elapsed.start();
      CHECK_FALSE(client.control(Launcher::ControlOp::kStopUnit, "w", result, 100U));
      CHECK(elapsed.get() < 1000);
      CHECK(result.code == "TIMEOUT");
      CHECK(result.request_id.empty());
      CHECK(started.wait_for(0s) == std::future_status::ready);
      release.set_value();

      if (query.valid()) {
        CHECK(query.get());
      }
    }

    SUBCASE("instance_replacement_ends_stop_and_readiness_probes") {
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
