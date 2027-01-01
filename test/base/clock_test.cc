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

#include "./base/clock.h"

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "../common_test.h"
#include "./base/clock_plugin_interface.h"
#include "./base/coroutine.h"
#include "./base/message_loop.h"
#include "./base/schedule.h"
#include "./base/timer.h"
#include "./base/utils.h"
#include "./base/wheel_timer.h"
#include "./extension/bag_reader.h"
#include "./extension/bag_writer.h"
#include "./extension/discovery_reporter.h"
#include "./extension/discovery_viewer.h"

#ifdef VLINK_ENABLE_LAUNCHER
#include <vlink/external/launcher_api.h>
#endif

struct ClockTestBag final {
  explicit ClockTestBag(const char* suffix)
      : path(Utils::get_tmp_dir() + "/vlink_clock_bag_" + std::to_string(Clock::steady_now_ns()) + suffix) {}

  ~ClockTestBag() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }

  std::string path;
};

struct ClockResetGuard final {
  ClockResetGuard() noexcept { vlink::Clock::use_system_clock(); }

  ~ClockResetGuard() noexcept { vlink::Clock::use_system_clock(); }
};

class InMemoryTestClock final : public vlink::ClockPluginInterface {
  VLINK_PLUGIN_REGISTER(vlink::ClockPluginInterface)

 public:
  ~InMemoryTestClock() override {
    stop_.store(true, std::memory_order_release);

    if (worker_.joinable()) {
      worker_.join();
    }
  }

  bool init(std::string_view config) noexcept override {
    if (config == "fail" || worker_.joinable()) {
      return false;
    }

    now_.store(1'000'000ULL, std::memory_order_release);
    paused_.store(config != "worker", std::memory_order_release);
    rate_.store(config == "worker" ? 1.0 : 0.0, std::memory_order_release);

    if (config == "worker") {
      stop_.store(false, std::memory_order_release);
      worker_ = std::thread([this]() {
        while (!stop_.load(std::memory_order_acquire)) {
          step_to(now_.load(std::memory_order_acquire) + 20'000'000ULL);
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
      });
    }

    return true;
  }

  void set_notify_callback(NotifyCallback&& callback) noexcept override {
    std::lock_guard lock(mtx_);
    notify_ = std::move(callback);
  }

  [[nodiscard]] uint64_t now_ns() const noexcept override {
    std::lock_guard lock(mtx_);
    return now_.load(std::memory_order_acquire);
  }

  [[nodiscard]] bool is_paused() const noexcept override { return paused_.load(std::memory_order_acquire); }

  [[nodiscard]] double get_rate() const noexcept override { return rate_.load(std::memory_order_acquire); }

  [[nodiscard]] std::unique_lock<std::mutex> lock_callback() { return std::unique_lock(mtx_); }

  [[nodiscard]] NotifyCallback get_notify_callback() {
    std::lock_guard lock(mtx_);
    return notify_;
  }

  void step_to(uint64_t target_ns) {
    std::lock_guard lock(mtx_);
    const uint64_t previous = now_.exchange(target_ns, std::memory_order_acq_rel);

    if (notify_) {
      notify_(target_ns, target_ns < previous);
    }
  }

 private:
  std::atomic<uint64_t> now_{0U};
  std::atomic_bool paused_{true};
  std::atomic<double> rate_{0.0};
  std::atomic_bool stop_{false};
  mutable std::mutex mtx_;
  NotifyCallback notify_;
  std::thread worker_;
};

#ifdef VLINK_ENABLE_COROUTINE
static vlink::Co::Task<void> run_sim_delay_coroutine(vlink::MessageLoop* loop, std::atomic<int>* stage) {
  stage->store(1, std::memory_order_release);
  co_await vlink::Co::delay_ms(*loop, 120U);
  stage->store(2, std::memory_order_release);
  co_await vlink::Co::delay_ms(*loop, 80U);
  stage->store(3, std::memory_order_release);
}

static vlink::Co::Task<> run_steady_delay_coroutine(vlink::MessageLoop* loop, std::atomic<int>* fired) {
  co_await vlink::Co::delay_ms(*loop, 15U);
  fired->fetch_add(1, std::memory_order_acq_rel);
}

static vlink::Co::Task<> run_sim_exec_coroutine(vlink::MessageLoop* loop, vlink::Schedule::Config cfg,
                                                std::atomic<int>* outcome) {
  try {
    co_await vlink::Co::exec(*loop, cfg, [outcome]() { outcome->store(1, std::memory_order_release); });
  } catch (const std::exception&) {
    outcome->store(-1, std::memory_order_release);
  }
}
#endif

TEST_SUITE("base-Clock") {
  TEST_CASE("system mode pass-through and sim mode control transitions") {
    ClockResetGuard reset_guard;

    CHECK_EQ(Clock::get_mode(), Clock::kSystem);
    CHECK_FALSE(Clock::is_sim_active());
    CHECK_FALSE(Clock::is_paused());
    CHECK_EQ(Clock::get_rate(), doctest::Approx(1.0));
    CHECK_FALSE(Clock::pause());
    CHECK_FALSE(Clock::resume());
    CHECK_FALSE(Clock::set_rate(2.0));
    CHECK_FALSE(Clock::advance_ns(1000U));
    CHECK_FALSE(Clock::set_now_ns(1000U));

    const uint64_t s1 = Clock::steady_now_ns();
    const uint64_t n1 = Clock::now_ns();
    const uint64_t sys1 = Clock::system_now_ns();
    CHECK_GE(n1, s1);
    CHECK_GT(sys1, 0U);

    {
      MessageLoop loop;
      Timer timer(&loop, 100U, Timer::kInfinite, []() {});
      timer.start();
      std::this_thread::sleep_for(10ms);
      timer.set_interval(1U);
      const auto ticks = timer.get_invoke_count();
      REQUIRE_GT(ticks, 0U);
      loop.set_sim_lock(true);
      CHECK_EQ(timer.get_invoke_count(), ticks);
      loop.set_sim_lock(false);
      CHECK_EQ(timer.get_invoke_count(), ticks);
    }

    const uint64_t epoch_before = Clock::get_epoch();
    Clock::use_sim_clock(0U, 1.0, true);
    CHECK_EQ(Clock::get_mode(), Clock::kSim);
    CHECK(Clock::is_sim_active());
    CHECK(Clock::is_paused());
    CHECK_GT(Clock::get_epoch(), epoch_before);
    CHECK_EQ(Clock::now_ns(), 0U);
    CHECK_EQ(Clock::system_now_ns(), 0U);

    std::mutex mtx;
    ConditionVariableAny cv;
    std::unique_lock lock(mtx);
    bool ready = true;
    CHECK(Clock::wait_until_ns(cv, lock, 1U, [&ready]() { return std::exchange(ready, false); }));
    CHECK_FALSE(ready);
    CHECK(Clock::wait_for_ns(cv, lock, 2U, []() {
      if (Clock::now_ns() >= 1U) {
        return true;
      }

      (void)Clock::advance_ns(1U);
      return false;
    }));
    lock.unlock();
    CHECK(Clock::set_now_ns(0U));

    std::this_thread::sleep_for(15ms);
    CHECK_EQ(Clock::now_ns(), 0U);

    CHECK(Clock::advance_ns(50'000'000ULL));
    CHECK_EQ(Clock::now_ns(), 50'000'000ULL);

    const uint64_t epoch_at_50 = Clock::get_epoch();
    CHECK(Clock::set_now_ns(80'000'000ULL));
    CHECK_EQ(Clock::get_epoch(), epoch_at_50);
    CHECK_EQ(Clock::now_ns(), 80'000'000ULL);

    CHECK(Clock::set_now_ns(10'000'000ULL));
    CHECK_GT(Clock::get_epoch(), epoch_at_50);
    CHECK_EQ(Clock::now_ns(), 10'000'000ULL);

    CHECK_FALSE(Clock::set_rate(-1.0));
    CHECK(Clock::set_rate(20.0));
    CHECK_EQ(Clock::get_rate(), doctest::Approx(20.0));
    CHECK(Clock::resume());
    CHECK_FALSE(Clock::is_paused());

    CHECK(common_test::wait_until([]() { return Clock::now_ns() >= 210'000'000ULL; }, 500ms));
    CHECK(Clock::pause());
    const uint64_t frozen = Clock::now_ns();
    std::this_thread::sleep_for(15ms);
    CHECK_EQ(Clock::now_ns(), frozen);
  }

  TEST_CASE("Timer, MessageLoop, call_once and Schedule follow sim clock from t=0 and across backward jumps") {
    ClockResetGuard reset_guard;
    Clock::use_sim_clock(0U, 1.0, true);

    Timer detached(10U, Timer::kInfinite, []() {});

    {
      MessageLoop loop;
      loop.set_sim_lock(true);
      REQUIRE(detached.attach(&loop));
      detached.start();
    }

    REQUIRE(detached.is_active());
    detached.set_interval(5U);
    CHECK_EQ(detached.get_invoke_count(), 0U);

    for (const auto loop_type : {MessageLoop::kNormalType, MessageLoop::kLockfreeType, MessageLoop::kPriorityType}) {
      Clock::use_sim_clock(0U, 1.0, true);

      MessageLoop loop(loop_type);
      loop.set_sim_lock(true);
      REQUIRE(loop.async_run());

      std::atomic<int> periodic_count{0};
      std::atomic<int> once_count{0};
      std::atomic<int> sched_ok{0};
      std::atomic<int> sched_timeout{0};

      Timer periodic(&loop, 50U, Timer::kInfinite,
                     [&periodic_count]() { periodic_count.fetch_add(1, std::memory_order_acq_rel); });
      periodic.set_strict(true);
      periodic.start();
      CHECK(periodic.is_active());

      CHECK(Timer::call_once(&loop, 75U, [&once_count]() { once_count.fetch_add(1, std::memory_order_acq_rel); }));

      loop.exec_task(Schedule::Config{40U, 0U, 200U, 0U},
                     [&sched_ok]() { sched_ok.fetch_add(1, std::memory_order_acq_rel); })
          .on_schedule_timeout([&sched_timeout]() { sched_timeout.fetch_add(1, std::memory_order_acq_rel); });

      std::this_thread::sleep_for(25ms);
      CHECK_EQ(periodic_count.load(std::memory_order_acquire), 0);
      CHECK_EQ(once_count.load(std::memory_order_acquire), 0);
      CHECK_EQ(sched_ok.load(std::memory_order_acquire), 0);
      CHECK_EQ(sched_timeout.load(std::memory_order_acquire), 0);

      CHECK(Clock::advance_ns(40'000'000ULL));
      CHECK(common_test::wait_until([&sched_ok]() { return sched_ok.load(std::memory_order_acquire) == 1; }, 1s));
      CHECK_EQ(sched_timeout.load(std::memory_order_acquire), 0);
      CHECK_EQ(periodic_count.load(std::memory_order_acquire), 0);

      CHECK(Clock::advance_ns(60'000'000ULL));
      CHECK(common_test::wait_until(
          [&periodic_count, &once_count]() {
            return periodic_count.load(std::memory_order_acquire) == 2 &&
                   once_count.load(std::memory_order_acquire) == 1;
          },
          1s));

      CHECK(Clock::set_now_ns(0U));
      CHECK_EQ(periodic_count.load(std::memory_order_acquire), 2);

      CHECK(Clock::advance_ns(50'000'000ULL));
      CHECK(common_test::wait_until([&periodic_count]() { return periodic_count.load(std::memory_order_acquire) == 3; },
                                    1s));

      CHECK(Clock::advance_ns(5'000'000'000ULL));
      CHECK(common_test::wait_until(
          [&periodic_count]() { return periodic_count.load(std::memory_order_acquire) == 103; }, 1s));
      periodic.stop();
      loop.quit();
      loop.wait_for_quit();
    }
  }

  TEST_CASE("WheelTimer steps deterministically across multi-slot jumps and backward resets") {
    ClockResetGuard reset_guard;
    Clock::use_sim_clock(0U, 1.0, true);

    WheelTimer wheel(64U, 10U);
    wheel.start();

    std::mutex order_mtx;
    std::vector<int> fired_order;
    std::atomic<int> repeat_count{0};

    CHECK_GT(wheel.add(100U,
                       [&order_mtx, &fired_order](WheelTimer::Key) {
                         std::lock_guard lock(order_mtx);
                         fired_order.push_back(100);
                       }),
             0);
    CHECK_GT(wheel.add(250U,
                       [&order_mtx, &fired_order](WheelTimer::Key) {
                         std::lock_guard lock(order_mtx);
                         fired_order.push_back(250);
                       }),
             0);
    CHECK_GT(wheel.add(
                 50U, [&repeat_count](WheelTimer::Key) { repeat_count.fetch_add(1, std::memory_order_acq_rel); }, 50U),
             0);

    std::this_thread::sleep_for(25ms);
    CHECK_EQ(repeat_count.load(std::memory_order_acquire), 0);

    CHECK(Clock::advance_ns(250'000'000ULL));
    CHECK(common_test::wait_until(
        [&order_mtx, &fired_order, &repeat_count]() {
          std::lock_guard lock(order_mtx);
          return fired_order.size() == 2U && repeat_count.load(std::memory_order_acquire) == 5;
        },
        1s));

    {
      std::lock_guard lock(order_mtx);
      REQUIRE_EQ(fired_order.size(), 2U);
      CHECK_EQ(fired_order[0], 100);
      CHECK_EQ(fired_order[1], 250);
    }

    CHECK(Clock::set_now_ns(0U));
    const int before_reanchor_step = repeat_count.load(std::memory_order_acquire);
    CHECK(Clock::advance_ns(60'000'000ULL));
    CHECK(common_test::wait_until(
        [&repeat_count, before_reanchor_step]() {
          return repeat_count.load(std::memory_order_acquire) >= before_reanchor_step + 1;
        },
        1s));

    CHECK(Clock::set_now_ns(1'700'000'000'000'000'000ULL));
    std::atomic_bool added{false};
    CHECK_GT(wheel.add(10U, [&added](WheelTimer::Key) { added.store(true, std::memory_order_release); }), 0);
    CHECK(Clock::advance_ns(20'000'000ULL));
    CHECK(common_test::wait_until([&added]() { return added.load(std::memory_order_acquire); }, 1s));
    wheel.stop();

    Clock::use_sim_clock(0U, 1.0, true);
    WheelTimer empty_wheel(16U, 1U);
    empty_wheel.start();
    CHECK(Clock::set_now_ns(1'700'000'000'000'500'000ULL));
    std::atomic_bool fired{false};
    CHECK_GT(empty_wheel.add(1U, [&fired](WheelTimer::Key) { fired.store(true, std::memory_order_release); }), 0);
    CHECK(Clock::advance_ns(1'000'000ULL));
    CHECK(common_test::wait_until([&fired]() { return fired.load(std::memory_order_acquire); }, 1s));
    empty_wheel.stop();
  }

#ifdef VLINK_ENABLE_COROUTINE
  TEST_CASE("Coroutine delay_ms follows simulation pause, stepping and fast-forward") {
    ClockResetGuard reset_guard;
    Clock::use_sim_clock(0U, 1.0, true);

    MessageLoop loop;
    loop.set_sim_lock(true);
    REQUIRE(loop.async_run());

    std::atomic<int> stage{0};
    Co::co_spawn(loop, run_sim_delay_coroutine(&loop, &stage));

    REQUIRE(loop.post_task_handle([]() {}).wait(1000));
    CHECK_EQ(stage.load(std::memory_order_acquire), 1);

    CHECK(Clock::advance_ns(120'000'000ULL));
    CHECK(common_test::wait_until([&stage]() { return stage.load(std::memory_order_acquire) == 2; }, 1s));

    REQUIRE(loop.post_task_handle([]() {}).wait(1000));
    CHECK(Clock::advance_ns(80'000'000ULL));
    CHECK(common_test::wait_until([&stage]() { return stage.load(std::memory_order_acquire) == 3; }, 1s));

    Clock::use_sim_clock(std::numeric_limits<uint64_t>::max(), 1.0, true);
    std::atomic<int> overflow{0};
    Co::co_spawn(loop, run_steady_delay_coroutine(&loop, &overflow));
    REQUIRE(loop.post_task_handle([]() {}).wait(1000));

    MessageLoop physical;
    REQUIRE(physical.async_run());
    std::atomic<int> completed{0};
    Co::co_spawn(physical, run_steady_delay_coroutine(&physical, &completed));
    REQUIRE(common_test::wait_until([&completed]() { return completed.load() == 1; }, 1s));
    CHECK_EQ(overflow.load(), 0);
    Clock::use_sim_clock(0U, 1.0, true);
    REQUIRE(Clock::advance_ns(15'000'000ULL));
    CHECK(common_test::wait_until([&overflow]() { return overflow.load() == 1; }, 1s));
    physical.quit();
    physical.wait_for_quit();

    loop.quit();
    loop.wait_for_quit();
  }
#endif

  TEST_CASE("ClockPluginInterface custom provider and dynamic shared-library loading") {
    ClockResetGuard reset_guard;

    auto plugin = std::make_shared<InMemoryTestClock>();
    CHECK_FALSE(Clock::set_plugin(plugin, "fail"));
    CHECK_EQ(Clock::get_mode(), Clock::kSystem);

    CHECK(Clock::set_plugin(plugin, "ok"));
    CHECK_EQ(Clock::get_mode(), Clock::kPlugin);
    CHECK(Clock::is_sim_active());
    CHECK(Clock::is_paused());
    CHECK_EQ(Clock::now_ns(), 1'000'000ULL);

    MessageLoop loop;
    loop.set_sim_lock(true);
    REQUIRE(loop.async_run());
    std::atomic<int> fired{0};
    Timer timer(&loop, 50U, 1, [&fired]() { fired.fetch_add(1, std::memory_order_acq_rel); });
    timer.start();

    std::this_thread::sleep_for(15ms);
    CHECK_EQ(fired.load(std::memory_order_acquire), 0);

    plugin->step_to(55'000'000ULL);
    CHECK(common_test::wait_until([&fired]() { return fired.load(std::memory_order_acquire) == 1; }, 1s));

    const uint64_t epoch_before_back = Clock::get_epoch();
    plugin->step_to(5'000'000ULL);
    plugin->step_to(55'000'000ULL);
    CHECK_GT(Clock::get_epoch(), epoch_before_back);

    auto old_notify = plugin->get_notify_callback();
    auto blocked = plugin->lock_callback();
    auto detach = std::async(std::launch::async, []() { Clock::use_system_clock(); });
    CHECK(common_test::wait_until([]() { return Clock::get_mode() == Clock::kSystem; }, 1s));
    auto replacement = std::make_shared<InMemoryTestClock>();
    auto install = std::async(std::launch::async, [&replacement]() {
      return Clock::set_plugin(replacement) && replacement->get_notify_callback();
    });
    CHECK(common_test::wait_until([&replacement]() { return replacement->now_ns() != 0U; }, 1s));
    CHECK_EQ(install.wait_for(20ms), std::future_status::timeout);
    replacement->step_to(101'000'000ULL);
    blocked.unlock();
    detach.get();
    REQUIRE(install.get());

    uint64_t epoch = 0U;
    uint64_t origin_ns = 0U;
    CHECK_EQ(Clock::sample_now_ns(epoch, &origin_ns), 101'000'000ULL);
    CHECK_EQ(origin_ns, 101'000'000ULL);

    auto replacing = replacement->lock_callback();
    const auto before_replace = Clock::get_epoch();
    auto reinstall = std::async(std::launch::async, [&plugin]() { return Clock::set_plugin(plugin); });
    CHECK(common_test::wait_until([before_replace]() { return Clock::get_epoch() != before_replace; }, 1s));
    plugin->step_to(20'000'000ULL);
    CHECK_EQ(Clock::now_ns(), 1'000'000ULL);
    plugin->step_to(5'000'000ULL);
    CHECK_EQ(Clock::system_now_ns(), 1'000'000ULL);
    replacing.unlock();
    REQUIRE(reinstall.get());
    CHECK_EQ(Clock::now_ns(), 5'000'000ULL);
    const auto new_epoch = Clock::get_epoch();
    old_notify(0U, true);
    CHECK_EQ(Clock::get_epoch(), new_epoch);
    plugin->step_to(0U);
    CHECK_GT(Clock::get_epoch(), new_epoch);

    CHECK_FALSE(Clock::set_plugin(std::make_shared<InMemoryTestClock>(), "fail"));
    CHECK_EQ(Clock::get_mode(), Clock::kPlugin);
    CHECK_FALSE(Clock::load_plugin("vlink_nonexistent_clock_plugin"));
    CHECK_EQ(Clock::get_mode(), Clock::kPlugin);

#ifndef VLINK_LIBRARY_STATIC
    CHECK_FALSE(Clock::load_plugin("vlink_test_clock", "invalid"));
    REQUIRE(Clock::load_plugin("vlink_test_clock", "frozen"));
    CHECK_EQ(Clock::now_ns(), 123'456'789ULL);
    CHECK(Clock::is_paused());
    CHECK_EQ(Clock::get_rate(), 0.0);
#endif

    CHECK(Clock::set_plugin(std::make_shared<InMemoryTestClock>(), "worker"));
    std::atomic<int> dyn_fired{0};
    Timer dyn_timer(&loop, 40U, 1, [&dyn_fired]() { dyn_fired.fetch_add(1, std::memory_order_acq_rel); });
    dyn_timer.start();
    CHECK(common_test::wait_until([&dyn_fired]() { return dyn_fired.load(std::memory_order_acquire) == 1; }, 2s));
    Clock::use_system_clock();
    CHECK_EQ(Clock::get_mode(), Clock::kSystem);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("BagWriter and BagReader integrate bidirectionally with simulation Clock") {
    ClockResetGuard reset_guard;
    static constexpr uint64_t kStartNs = 10'000'000'000'000'000'000ULL;

    for (const auto* suffix : common_test::kBagSuffixes) {
      ClockTestBag bag(suffix);
      const auto& bag_path = bag.path;

      Clock::use_sim_clock(kStartNs, 1.0, true);
      {
        BagWriter::Config wcfg;
        wcfg.sync_mode = true;
        wcfg.start_timestamp = -1;
        auto writer = BagWriter::create(bag_path, wcfg);
        REQUIRE(writer != nullptr);

        for (int idx = 0; idx < 3; ++idx) {
          Frame frame;
          frame.timestamp = -1;
          frame.url = "intra://clock/bag_topic";
          frame.ser_type = "Bytes";
          frame.schema_type = SchemaType::kRaw;
          frame.action_type = ActionType::kPublish;
          const auto byte_val = static_cast<uint8_t>(idx + 1);
          frame.data = Bytes::deep_copy(&byte_val, 1U);
          REQUIRE_EQ(writer->push(std::move(frame)), idx * 60'000);

          if (idx == 1) {
            CHECK(Clock::set_now_ns(0U));
          }

          if (idx < 2) {
            CHECK(Clock::advance_ns(60'000'000ULL));
          }
        }

        writer->close();
        CHECK_FALSE(writer->fail());
      }

      Clock::use_sim_clock(0U, 1.0, true);
      {
        std::atomic<int> received{0};
        auto reader = BagReader::create(bag_path);
        REQUIRE(reader != nullptr);
        CHECK_EQ(reader->get_info().start_timestamp, static_cast<int64_t>(kStartNs / 1'000'000U));

        reader->register_output_callback([&received](const Frame& frame) {
          if (frame.timestamp == 60'000) {
            CHECK(Clock::set_now_ns(0U));
          }

          received.fetch_add(1, std::memory_order_release);
        });
        REQUIRE(reader->async_run());

        BagReader::Config rcfg;
        rcfg.rate = 1.0;
        rcfg.times = 1;
        rcfg.auto_quit = true;
        reader->set_drive_clock(false);
        reader->play(rcfg);

        CHECK(common_test::wait_until([&received]() { return received.load(std::memory_order_acquire) == 1; }, 1s));
        std::this_thread::sleep_for(25ms);
        CHECK_EQ(received.load(std::memory_order_acquire), 1);

        CHECK(Clock::advance_ns(60'000'000ULL));
        CHECK(common_test::wait_until([&received]() { return received.load(std::memory_order_acquire) == 2; }, 1s));

        CHECK_EQ(Clock::now_ns(), 0U);
        reader->pause();
        CHECK(common_test::wait_until([&reader]() { return reader->get_status() == BagReader::kPaused; }, 1s));
        CHECK(Clock::advance_ns(60'000'000ULL));
        CHECK_EQ(reader->get_timestamp(), 60);
        CHECK(Clock::set_now_ns(0U));
        CHECK_EQ(reader->get_timestamp(), 60);
        CHECK_EQ(received.load(std::memory_order_acquire), 2);
        reader->resume();
        CHECK(Clock::advance_ns(60'000'000ULL));
        CHECK(common_test::wait_until([&received]() { return received.load(std::memory_order_acquire) == 3; }, 1s));
        REQUIRE(reader->wait_for_quit(2000));
      }

      {
        int frames = 0;
        auto reader = BagReader::create(bag_path);
        REQUIRE(reader != nullptr);
        reader->set_drive_clock(false);
        reader->register_output_callback([player = reader.get(), &frames](const Frame&) {
          if (++frames > 1) {
            player->stop();
          }
        });
        REQUIRE(reader->async_run());
        BagReader::Config cfg;
        cfg.begin_time = -1;
        cfg.end_time = 1;
        cfg.times = BagReader::kInfinite;
        cfg.auto_quit = true;
        reader->play(cfg);
        REQUIRE(reader->wait_for_quit(2000));
        CHECK_EQ(frames, 1);
      }

      {
        Clock::use_sim_clock(0U, 1.0, true);
        int frames = 0;
        auto reader = BagReader::create(bag_path);
        REQUIRE(reader != nullptr);
        reader->set_drive_clock(false);
        reader->register_output_callback([&frames](const Frame& frame) {
          CHECK_EQ(frame.timestamp, 60'000);
          ++frames;
        });
        reader->register_status_callback([player = reader.get()](BagReader::Status status) {
          if (status == BagReader::kPaused) {
            player->resume();
            CHECK(Clock::advance_ns(20'000'000ULL));
            player->pause();
          } else if (status == BagReader::kPlaying) {
            CHECK_EQ(player->get_timestamp(), 30);
            CHECK(Clock::advance_ns(30'000'000ULL));
          }
        });
        REQUIRE(reader->async_run());
        BagReader::Config cfg;
        cfg.begin_time = 10;
        cfg.end_time = 60;
        cfg.auto_pause = true;
        cfg.auto_quit = true;
        reader->play(cfg);
        REQUIRE(common_test::wait_until([&reader]() { return reader->get_timestamp() == 30; }, 1s));
        reader->resume();
        REQUIRE(reader->wait_for_quit(2000));
        CHECK_EQ(frames, 1);
      }

      {
        Clock::use_sim_clock(123U, 0.0, false);
        auto reader = BagReader::create(bag_path);
        REQUIRE(reader != nullptr);
        reader->set_drive_clock(true);
        REQUIRE(reader->async_run());
        BagReader::Config cfg;
        cfg.begin_time = std::numeric_limits<int64_t>::max();
        cfg.auto_quit = true;
        reader->play(cfg);
        REQUIRE(reader->wait_for_quit(2000));
        CHECK_FALSE(Clock::is_paused());
        CHECK_EQ(Clock::now_ns(), 123U);
      }

      {
        std::atomic_bool repaused{false};
        auto reader = BagReader::create(bag_path);
        REQUIRE(reader != nullptr);
        reader->set_drive_clock(true);
        reader->register_status_callback([player = reader.get(), &repaused](BagReader::Status status) {
          if (status == BagReader::kPaused) {
            player->pause_to_next();
            player->resume();
            player->pause();
            repaused.store(true, std::memory_order_release);
          } else if (status == BagReader::kPlaying) {
            CHECK_FALSE(Clock::is_paused());
          }
        });
        reader->register_output_callback([player = reader.get()](const Frame&) {
          BagReader::Config next;
          next.begin_time = 1000;
          next.auto_pause = true;
          next.auto_quit = true;
          player->register_ready_callback([player]() { player->resume(); });
          player->play(next);
        });
        REQUIRE(reader->async_run());
        BagReader::Config cfg;
        cfg.auto_pause = true;
        reader->play(cfg);
        CHECK(common_test::wait_until(
            [&repaused]() { return repaused.load(std::memory_order_acquire) && Clock::is_paused(); }, 1s));
        CHECK_EQ(reader->get_status(), BagReader::kPaused);
        reader->resume();
        REQUIRE(reader->wait_for_quit(2000));
        CHECK(Clock::is_paused());
      }

      {
        auto reader = BagReader::create(bag_path);
        int frames = 0;
        int pauses = 0;
        reader->set_drive_clock(true);
        reader->register_ready_callback([player = reader.get(), &frames]() {
          if (frames == 0) {
            player->pause_to_next();
          }
        });
        reader->register_status_callback([player = reader.get(), &pauses](BagReader::Status status) {
          if (status == BagReader::kPaused && ++pauses == 2) {
            player->jump(0, 1.0, 1, false);
            player->pause_to_next();
          }
        });
        reader->register_output_callback([player = reader.get(), &frames](const Frame& frame) {
          CHECK_EQ(player->get_status(), BagReader::kPlaying);
          CHECK_EQ(Clock::is_paused(), frames < 2);

          if (++frames == 2) {
            CHECK_EQ(frame.timestamp, 0);
            player->resume();
          }
        });
        REQUIRE(reader->async_run());
        BagReader::Config cfg;
        cfg.auto_pause = true;
        cfg.auto_quit = true;
        reader->play(cfg);
        REQUIRE(reader->wait_for_quit(2000));
        CHECK_EQ(frames, 4);
        CHECK_EQ(pauses, 2);
        CHECK(Clock::is_paused());
      }

      Clock::use_system_clock();
      {
        MessageLoop app_loop;
        app_loop.set_sim_lock(true);
        REQUIRE(app_loop.async_run());

        std::atomic<int> replayed{0};
        std::atomic<int> driven_timer_ticks{0};
        std::unique_ptr<Timer> app_timer;
        auto reader = BagReader::create(bag_path);
        REQUIRE(reader != nullptr);

        reader->register_ready_callback([player = reader.get(), &app_loop, &app_timer, &driven_timer_ticks]() {
          player->resume();
          CHECK(Clock::is_paused());
          CHECK_EQ(Clock::now_ns(), kStartNs);
          app_timer = std::make_unique<Timer>(&app_loop, 50U, Timer::kInfinite, [&driven_timer_ticks]() {
            driven_timer_ticks.fetch_add(1, std::memory_order_acq_rel);
          });
          app_timer->set_strict(true);
          app_timer->start();
        });
        reader->register_status_callback(
            [](BagReader::Status status) { CHECK_EQ(Clock::is_paused(), status == BagReader::kStopped); });
        reader->register_output_callback(
            [&replayed](const Frame&) { replayed.fetch_add(1, std::memory_order_acq_rel); });
        REQUIRE(reader->async_run());

        BagReader::Config dcfg;
        dcfg.auto_pause = true;
        dcfg.rate = 4.0;
        dcfg.end_time = std::numeric_limits<int64_t>::max();
        dcfg.times = 1;
        dcfg.auto_quit = true;
        reader->set_drive_clock(true);
        reader->play(dcfg);
        REQUIRE(reader->wait_for_quit(2000));

        CHECK_EQ(replayed.load(std::memory_order_acquire), 3);
        CHECK_EQ(Clock::get_mode(), Clock::kSim);
        CHECK_GE(Clock::now_ns(), kStartNs + 120'000'000ULL);
        CHECK(common_test::wait_until(
            [&driven_timer_ticks]() { return driven_timer_ticks.load(std::memory_order_acquire) >= 2; }, 1s));

        if (app_timer) {
          app_timer->stop();
          app_timer.reset();
        }

        app_loop.quit();
        app_loop.wait_for_quit();
      }

      for (const auto start : {BagWriter::Config::kEpochStart, int64_t{5000}}) {
        ClockTestBag empty(suffix);
        BagWriter::Config config;
        config.start_timestamp = start;
        auto writer = BagWriter::create(empty.path, config);
        REQUIRE(writer != nullptr);
        writer->close();
        writer.reset();
        auto reader = BagReader::create(empty.path);
        REQUIRE(reader != nullptr);
        CHECK(reader->has_start_timestamp());
        CHECK_EQ(reader->get_info().start_timestamp, start == BagWriter::Config::kEpochStart ? 0 : start);
        CHECK_EQ(reader->get_info().message_count, 0);
        CHECK_EQ(reader->get_info().blank_duration, 0);
        CHECK_EQ(reader->get_info().total_duration, 0);
      }
    }

    static constexpr uint64_t kMaxNs = std::numeric_limits<uint64_t>::max();
    Clock::use_sim_clock(kMaxNs, 0.0, true);
    ClockTestBag last_ms(".vcap");
    BagWriter::Config config;
    config.sync_mode = true;
    auto writer = BagWriter::create(last_ms.path, config);
    REQUIRE(writer != nullptr);

    Frame frame;
    frame.url = "intra://clock/bag_topic";
    frame.action_type = ActionType::kPublish;
    frame.data = Bytes::from_string("last");
    frame.timestamp = kMaxNs / 1000U % 1000U;
    CHECK_EQ(writer->push(frame), frame.timestamp);
    ++frame.timestamp;
    CHECK_LT(writer->push(frame), 0);
    writer->close();

    auto reader = BagReader::create(last_ms.path);
    REQUIRE(reader != nullptr);
    CHECK_EQ(reader->get_info().start_timestamp, static_cast<int64_t>(kMaxNs / 1'000'000U));
    CHECK_EQ(reader->get_info().message_count, 1);

    ClockTestBag invalid(".vcap");
    config.sync_mode = false;
    config.start_timestamp = kMaxNs / 1'000'000U + 1U;
    auto failed = BagWriter::create(invalid.path, config);
    REQUIRE(failed != nullptr);
    CHECK(failed->fail());
    frame.timestamp = 0;
    CHECK_LT(failed->push(frame), 0);
    frame.timestamp = -1;
    CHECK_LT(failed->push(std::move(frame)), 0);
    failed->close();
  }

#ifdef VLINK_ENABLE_LAUNCHER
  TEST_CASE("LauncherScheduler event timers, wheel timers and routines follow simulation Clock") {
    ClockResetGuard reset_guard;
    Clock::use_sim_clock(0U, 1.0, true);

    LauncherScheduler::Config cfg;
    cfg.name = "sim_sched";
    cfg.mode = LauncherScheduler::Mode::kSingle;
    cfg.wheel_slots = 64U;
    cfg.wheel_tick_ms = 10U;

    LauncherScheduler scheduler(cfg);
    REQUIRE(scheduler.start());

    std::atomic<int> event_ticks{0};
    std::atomic<int> wheel_ticks{0};

    const auto ev_id = scheduler.add_timer(
        40U, [&event_ticks]() { event_ticks.fetch_add(1, std::memory_order_acq_rel); }, true, 0U,
        LauncherScheduler::TimerBackend::kEvent);
    const auto wh_id = scheduler.add_timer(
        50U, [&wheel_ticks]() { wheel_ticks.fetch_add(1, std::memory_order_acq_rel); }, true, 0U,
        LauncherScheduler::TimerBackend::kWheel);
    CHECK_NE(ev_id, 0U);
    CHECK_NE(wh_id, 0U);

#ifdef VLINK_ENABLE_COROUTINE
    std::atomic<int> routine_done{0};
    auto routine =
        scheduler.spawn_routine("sim_routine", [&routine_done](const LauncherRoutine::Context& ctx) -> Co::Task<void> {
          if (co_await ctx.delay_ms(60U)) {
            routine_done.store(1, std::memory_order_release);
          }
        });
    REQUIRE(common_test::wait_until([&routine]() { return routine.state() == LauncherRoutine::State::kSleeping; }, 1s));

    std::promise<void> entered;
    std::promise<void> release;
    REQUIRE(scheduler.post([&entered, wait = release.get_future()]() mutable {
      entered.set_value();
      (void)wait.wait_for(2s);
    }));
    REQUIRE(entered.get_future().wait_for(1s) == std::future_status::ready);
#endif

    CHECK_EQ(event_ticks.load(std::memory_order_acquire), 0);
    CHECK_EQ(wheel_ticks.load(std::memory_order_acquire), 0);

    CHECK(Clock::advance_ns(100'000'000ULL));

#ifdef VLINK_ENABLE_COROUTINE
    CHECK(common_test::wait_until([&routine]() { return routine.state() == LauncherRoutine::State::kReady; }, 1s));
    CHECK_EQ(routine_done.load(std::memory_order_acquire), 0);
    release.set_value();
#endif

    CHECK(common_test::wait_until(
        [&event_ticks, &wheel_ticks]() {
          return event_ticks.load(std::memory_order_acquire) >= 1 && wheel_ticks.load(std::memory_order_acquire) >= 2;
        },
        1s));

#ifdef VLINK_ENABLE_COROUTINE
    CHECK(common_test::wait_until([&routine_done]() { return routine_done.load(std::memory_order_acquire) == 1; }, 1s));
#endif

    CHECK(scheduler.cancel_timer(ev_id));
    CHECK(scheduler.cancel_timer(wh_id));
    scheduler.stop();
  }
#endif

  TEST_CASE("system-to-sim live wakeup, concurrent wait/advance race, schedule_timeout and UINT64_MAX ceiling") {
    ClockResetGuard reset_guard;

    {
      MessageLoop loop;
      loop.set_sim_lock(true);
      REQUIRE(loop.async_run());
      std::atomic<int> long_fired{0};
      Timer long_timer(&loop, 60'000U, 1, [&long_fired]() { long_fired.fetch_add(1, std::memory_order_acq_rel); });
      long_timer.start();
      std::this_thread::sleep_for(20ms);
      CHECK_EQ(long_fired.load(std::memory_order_acquire), 0);

      Clock::use_sim_clock(0U, 1.0, true);
      CHECK(Clock::advance_ns(60'000'000'000ULL));
      CHECK(common_test::wait_until([&long_fired]() { return long_fired.load(std::memory_order_acquire) == 1; }, 1s));
      loop.quit();
      loop.wait_for_quit();
    }

    {
      Clock::use_sim_clock(0U, 1.0, true);
      std::mutex step_mtx;
      ConditionVariableAny step_cv;
      std::atomic<uint64_t> ready_round{0U};
      static constexpr uint64_t kRounds = 200U;

      std::thread waiter([&step_mtx, &step_cv, &ready_round]() {
        for (uint64_t r = 1U; r <= kRounds; ++r) {
          const uint64_t target = r * 1'000'000ULL;
          std::unique_lock lock(step_mtx);
          ready_round.store(r, std::memory_order_release);
          (void)Clock::wait_until_ns(step_cv, lock, target, [target]() { return Clock::now_ns() >= target; });
          CHECK_GE(Clock::now_ns(), target);
        }
      });

      for (uint64_t r = 1U; r <= kRounds; ++r) {
        while (ready_round.load(std::memory_order_acquire) < r) {
          Utils::yield_cpu();
        }
        std::unique_lock lock(step_mtx, std::defer_lock);

        if ((r & 1U) != 0U) {
          lock.lock();
        }

        CHECK(Clock::advance_ns(1'000'000ULL));
      }

      waiter.join();
    }

    for (const uint64_t base_ns : {uint64_t{0U}, uint64_t{1'700'000'000'000'000'000ULL}}) {
      Clock::use_sim_clock(base_ns, 1.0, true);
      MessageLoop loop;
      loop.set_sim_lock(true);
      bool completed = false;
      loop.exec_task(Schedule::Config{0U, 0U, 5U, 5U},
                     [&completed]() {
                       CHECK(Clock::advance_ns(5'999'999ULL));
                       completed = true;
                     })
          .on_execution_timeout([]() { FAIL("fractional millisecond exceeded the budget"); });
      CHECK(Clock::advance_ns(5'999'999ULL));
      CHECK(loop.spin_once(false));
      CHECK(completed);
      REQUIRE(loop.async_run());

      std::mutex gate_mtx;
      ConditionVariable gate_cv;
      bool release_blocker = false;
      std::atomic_bool blocker_entered{false};

      CHECK(loop.post_task([&gate_mtx, &gate_cv, &release_blocker, &blocker_entered]() {
        blocker_entered.store(true, std::memory_order_release);
        std::unique_lock lock(gate_mtx);
        gate_cv.wait(lock, [&release_blocker]() { return release_blocker; });
      }));

      REQUIRE(common_test::wait_until([&blocker_entered]() { return blocker_entered.load(std::memory_order_acquire); },
                                      1s));

      std::atomic<int> sched_timed_out{0};
      std::atomic<int> sched_ran{0};
      loop.exec_task(Schedule::Config{0U, 0U, 50U, 0U},
                     [&sched_ran]() { sched_ran.fetch_add(1, std::memory_order_acq_rel); })
          .on_schedule_timeout([&sched_timed_out]() { sched_timed_out.fetch_add(1, std::memory_order_acq_rel); });

      CHECK(Clock::advance_ns(51'000'000ULL));
      {
        std::lock_guard lock(gate_mtx);
        release_blocker = true;
      }
      gate_cv.notify_all();

      CHECK(common_test::wait_until(
          [&sched_timed_out]() { return sched_timed_out.load(std::memory_order_acquire) == 1; }, 1s));
      CHECK_EQ(sched_ran.load(std::memory_order_acquire), 0);

      std::atomic<int> exec_timed_out{0};
      loop.exec_task(Schedule::Config{0U, 0U, 0U, 30U}, []() { (void)Clock::advance_ns(31'000'000ULL); })
          .on_execution_timeout([&exec_timed_out]() { exec_timed_out.fetch_add(1, std::memory_order_acq_rel); });

      CHECK(common_test::wait_until([&exec_timed_out]() { return exec_timed_out.load(std::memory_order_acquire) == 1; },
                                    1s));

      loop.quit();
      loop.wait_for_quit();
    }

    {
      const uint64_t near_max = std::numeric_limits<uint64_t>::max() - 15'000'000ULL;
      Clock::use_sim_clock(near_max, 1.0, true);
      WheelTimer wheel(16U, 10U);
      wheel.start();

      std::atomic<int> ceiling_ticks{0};
      CHECK_GT(
          wheel.add(10U, [&ceiling_ticks](WheelTimer::Key) { ceiling_ticks.fetch_add(1, std::memory_order_acq_rel); }),
          0);
      CHECK(Clock::set_now_ns(std::numeric_limits<uint64_t>::max()));
      CHECK(common_test::wait_until([&ceiling_ticks]() { return ceiling_ticks.load(std::memory_order_acquire) == 1; },
                                    1s));
      wheel.stop();
    }

    SUBCASE("steady-clock MessageLoop, infrastructure loops, and coroutines stay live while sim clock is paused") {
      Clock::use_sim_clock(0U, 1.0, true);

      MessageLoop sim_loop;
      CHECK_FALSE(sim_loop.is_sim_lock());
      sim_loop.set_sim_lock(true);
      REQUIRE(sim_loop.async_run());

      MessageLoop steady_loop;
      CHECK_FALSE(steady_loop.is_sim_lock());
      REQUIRE(steady_loop.async_run());

      std::atomic<int> sim_ticks{0};
      Timer sim_timer(10U, Timer::kInfinite, [&sim_ticks]() { sim_ticks.fetch_add(1, std::memory_order_acq_rel); });
      sim_timer.start();
      REQUIRE(sim_timer.attach(&sim_loop));

      std::atomic<int> steady_ticks{0};
      Timer steady_timer(&steady_loop, 10U, Timer::kInfinite,
                         [&steady_ticks]() { steady_ticks.fetch_add(1, std::memory_order_acq_rel); });
      steady_timer.start();

      std::atomic<bool> steady_exec_ran{false};
      steady_loop.exec_task(Schedule::Config(15U, 0U, 500U, 0U),
                            [&steady_exec_ran]() { steady_exec_ran.store(true, std::memory_order_release); });

      CHECK(common_test::wait_until(
          [&steady_ticks, &steady_exec_ran]() {
            return steady_ticks.load(std::memory_order_acquire) >= 2 && steady_exec_ran.load(std::memory_order_acquire);
          },
          1s));
      CHECK_EQ(sim_ticks.load(std::memory_order_acquire), 0);

      bool timed_out = false;
      Schedule::Callback task;
      auto status = Schedule::process(Schedule::Config{0U, 0U, 5U}, []() { FAIL("expired task ran"); }, task);
      status.on_schedule_timeout([&timed_out]() { timed_out = true; });
      std::this_thread::sleep_for(15ms);
      task();
      CHECK(timed_out);

      sim_loop.set_sim_lock(false);
      CHECK_FALSE(sim_loop.is_sim_lock());
      CHECK(common_test::wait_until([&sim_ticks]() { return sim_ticks.load(std::memory_order_acquire) >= 1; }, 1s));
      sim_timer.stop();
      sim_loop.set_sim_lock(true);
      CHECK(sim_loop.is_sim_lock());

      CHECK_FALSE(DiscoveryReporter{}.is_sim_lock());

      ClockTestBag tmp_vcap(".vcap");
      BagWriter::Config wcfg;
      wcfg.sync_mode = false;
      auto writer = BagWriter::create(tmp_vcap.path, wcfg);
      REQUIRE(writer != nullptr);
      CHECK_FALSE(writer->is_sim_lock());
      REQUIRE(writer->async_run());
      std::atomic<bool> writer_timer_ok{false};
      CHECK(Timer::call_once(writer.get(), 10U,
                             [&writer_timer_ok]() { writer_timer_ok.store(true, std::memory_order_release); }));
      CHECK(common_test::wait_until([&writer_timer_ok]() { return writer_timer_ok.load(std::memory_order_acquire); },
                                    1s));
      writer->quit();
      writer->wait_for_quit();
      writer->close();
      writer.reset();

      Subscriber<Bytes> sub("intra://clock_test/steady_pipeline?type=queue");
      std::atomic<int> recv_count{0};
      REQUIRE(sub.listen([&recv_count](const Bytes& msg) {
        if (msg.size() == 4U) {
          recv_count.fetch_add(1, std::memory_order_acq_rel);
        }
      }));
      Publisher<Bytes> pub("intra://clock_test/steady_pipeline?type=queue");
      auto payload = Bytes::create(4U);
      CHECK(pub.publish(payload));
      CHECK(common_test::wait_until([&recv_count]() { return recv_count.load(std::memory_order_acquire) == 1; }, 1s));

#ifdef VLINK_ENABLE_COROUTINE
      std::atomic<int> sim_coro_ok{0};
      Co::co_spawn(sim_loop, run_sim_exec_coroutine(&sim_loop, Schedule::Config(10U, 0U, 20U, 0U), &sim_coro_ok));
      REQUIRE(sim_loop.post_task_handle([]() {}).wait(1000));

      std::atomic<int> steady_coro_fired{0};
      Co::co_spawn(steady_loop, run_steady_delay_coroutine(&steady_loop, &steady_coro_fired));
      CHECK(common_test::wait_until(
          [&steady_coro_fired]() { return steady_coro_fired.load(std::memory_order_acquire) == 1; }, 1s));
      std::this_thread::sleep_for(35ms);
      CHECK_EQ(sim_coro_ok.load(std::memory_order_acquire), 0);
      CHECK(Clock::advance_ns(15'000'000ULL));
      CHECK(common_test::wait_until([&sim_coro_ok]() { return sim_coro_ok.load(std::memory_order_acquire) == 1; }, 1s));

      std::mutex blocker_mtx;
      ConditionVariable blocker_cv;
      bool release_blocker = false;
      std::atomic<bool> blocker_entered{false};
      REQUIRE(sim_loop.post_task([&blocker_mtx, &blocker_cv, &release_blocker, &blocker_entered]() {
        blocker_entered.store(true, std::memory_order_release);
        std::unique_lock lock(blocker_mtx);
        blocker_cv.wait(lock, [&release_blocker]() { return release_blocker; });
      }));
      REQUIRE(common_test::wait_until([&blocker_entered]() { return blocker_entered.load(std::memory_order_acquire); },
                                      1s));

      std::atomic<int> sim_coro_timeout{0};
      Co::co_spawn(steady_loop,
                   run_sim_exec_coroutine(&sim_loop, Schedule::Config(0U, 0U, 20U, 0U), &sim_coro_timeout));
      CHECK(steady_loop.post_task_handle([]() {}).wait(1000));
      CHECK(Clock::advance_ns(50'000'000ULL));
      {
        std::lock_guard lock(blocker_mtx);
        release_blocker = true;
      }
      blocker_cv.notify_all();
      CHECK(common_test::wait_until(
          [&sim_coro_timeout]() { return sim_coro_timeout.load(std::memory_order_acquire) == -1; }, 1s));
#endif

      steady_timer.stop();
      steady_loop.quit();
      steady_loop.wait_for_quit();
      sim_loop.quit();
      sim_loop.wait_for_quit();
    }
  }
}

// NOLINTEND
