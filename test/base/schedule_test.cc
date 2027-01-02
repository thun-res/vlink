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

#include "./base/schedule.h"

#include <doctest/doctest.h>

#include <atomic>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "../common_test.h"
#include "./base/message_loop.h"

TEST_SUITE("base-Schedule") {
  TEST_CASE("Config preserves supplied values and defaults omitted fields to zero") {
    auto check = [](const Schedule::Config& cfg, uint32_t delay, uint16_t priority, uint32_t schedule,
                    uint32_t execution) {
      CHECK_EQ(cfg.delay_ms, delay);
      CHECK_EQ(cfg.priority, priority);
      CHECK_EQ(cfg.schedule_timeout_ms, schedule);
      CHECK_EQ(cfg.execution_timeout_ms, execution);
    };

    check(Schedule::Config{}, 0, 0, 0, 0);
    check(Schedule::Config{50}, 50, 0, 0, 0);
    check(Schedule::Config{10, 5}, 10, 5, 0, 0);
    check(Schedule::Config{100, 50, 200, 300}, 100, 50, 200, 300);
  }

  TEST_CASE("Status validity survives moves") {
    Schedule::Status status;
    CHECK(status.is_valid());
    status.set_valid(false);
    CHECK_FALSE(status.is_valid());
    status.set_valid(true);
    Schedule::Status moved(std::move(status));
    CHECK(moved.is_valid());
    status = std::move(moved);
    CHECK(status.is_valid());
  }

  TEST_CASE("process with void callback wrapper fires the callback") {
    std::atomic<bool> ran{false};
    Schedule::Callback wrapper;
    auto status = Schedule::process(Schedule::Config{0, 0, 60000}, [&ran]() { ran.store(true); }, wrapper);

    CHECK(status.is_valid());
    CHECK_EQ(&status.on_schedule_timeout([]() {}), &status);
    CHECK_EQ(&status.on_execution_timeout([]() {}), &status);
    CHECK_EQ(&status.on_catch([](std::exception&) {}), &status);
    REQUIRE(wrapper != nullptr);

    wrapper();
    CHECK(ran.load());
  }

  TEST_CASE("two process wrappers are independent") {
    std::atomic<int> count{0};
    Schedule::Callback w1;
    Schedule::Callback w2;
    (void)Schedule::process(Schedule::Config{}, [&count]() { count.fetch_add(1); }, w1);
    (void)Schedule::process(Schedule::Config{}, [&count]() { count.fetch_add(10); }, w2);

    w1();
    w2();
    CHECK_EQ(count.load(), 11);
  }

  TEST_CASE("process_with_ret selects the matching continuation") {
    for (bool result : {false, true}) {
      bool then_ran = false;
      bool else_ran = false;
      Schedule::Callback wrapper;
      auto status = Schedule::process_with_ret({}, [result] { return result; }, wrapper);
      auto& next = status.on_then([&then_ran] {
        then_ran = true;
        return true;
      });
      CHECK_EQ(&next, &status);
      next.on_else([&else_ran] { else_ran = true; });
      REQUIRE(wrapper != nullptr);
      wrapper();
      CHECK_EQ(then_ran, result);
      CHECK_NE(else_ran, result);
    }
  }

  TEST_CASE("chained on_then stops when one callback returns false") {
    std::atomic<int> count{0};
    Schedule::Callback wrapper;
    auto ret_status = Schedule::process_with_ret(Schedule::Config{}, []() -> bool { return true; }, wrapper);

    ret_status
        .on_then([&count]() -> bool {
          count.fetch_add(1);
          return false;
        })
        .on_then([&count]() -> bool {
          count.fetch_add(1);
          return true;
        });

    REQUIRE(wrapper != nullptr);
    wrapper();
    CHECK_EQ(count.load(), 1);
  }

  TEST_CASE("RetStatus on_catch fires and on_then on_else do not on exception") {
    std::atomic<bool> caught{false};
    std::atomic<bool> then_ran{false};
    std::atomic<bool> else_ran{false};
    Schedule::Callback wrapper;
    auto ret_status =
        Schedule::process_with_ret(Schedule::Config{}, []() -> bool { throw std::runtime_error("fail"); }, wrapper);

    ret_status
        .on_then([&then_ran]() -> bool {
          then_ran.store(true);
          return true;
        })
        .on_else([&else_ran]() { else_ran.store(true); })
        .on_catch([&caught](std::exception&) { caught.store(true); });

    REQUIRE(wrapper != nullptr);
    wrapper();

    CHECK(caught.load());
    CHECK_FALSE(then_ran.load());
    CHECK_FALSE(else_ran.load());
  }

  TEST_CASE("RetStatus stops without on_else when the task throws and no on_catch is set") {
    std::atomic<bool> then_ran{false};
    std::atomic<bool> else_ran{false};
    Schedule::Callback wrapper;
    auto ret_status =
        Schedule::process_with_ret(Schedule::Config{}, []() -> bool { throw std::runtime_error("fail"); }, wrapper);

    ret_status
        .on_then([&then_ran]() -> bool {
          then_ran.store(true);
          return true;
        })
        .on_else([&else_ran]() { else_ran.store(true); });

    REQUIRE(wrapper != nullptr);
    wrapper();

    CHECK_FALSE(then_ran.load());
    CHECK_FALSE(else_ran.load());
  }

  TEST_CASE("schedule timeout starts when a stored status is dispatched") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<bool> ran{false};
    std::atomic<bool> timed_out{false};
    auto status = loop.exec_task(Schedule::Config{0, 0, 20, 0}, [&ran]() { ran.store(true); });
    status.on_schedule_timeout([&timed_out]() { timed_out.store(true); });

    std::this_thread::sleep_for(60ms);
    REQUIRE(status.dispatch());
    loop.wait_for_idle();

    CHECK(ran.load());
    CHECK_FALSE(timed_out.load());

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("delay_ms defers execution") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<bool> ran{false};
    std::atomic<int64_t> elapsed_ms{-1};
    const auto start = std::chrono::steady_clock::now();
    auto status = loop.exec_task(Schedule::Config{80}, [&ran, &elapsed_ms, start]() {
      const auto elapsed = std::chrono::steady_clock::now() - start;
      elapsed_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
                       std::memory_order_release);
      ran.store(true, std::memory_order_release);
    });
    CHECK(status.dispatch());

    CHECK(common_test::wait_until([&ran] { return ran.load(std::memory_order_acquire); }, 2s));
    CHECK_GE(elapsed_ms.load(std::memory_order_acquire), 40);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("multiple exec_task void callbacks all run") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> count{0};
    for (int i = 0; i < 5; ++i) {
      loop.exec_task(Schedule::Config{}, [&count]() { count.fetch_add(1); });
    }
    loop.wait_for_idle();
    CHECK_EQ(count.load(), 5);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("on_execution_timeout fires when task exceeds limit") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<bool> timeout_fired{false};
    loop.exec_task(Schedule::Config{50, 0, 0, 30}, []() { std::this_thread::sleep_for(100ms); })
        .on_execution_timeout([&timeout_fired]() { timeout_fired.store(true); });

    CHECK(common_test::wait_until([&timeout_fired] { return timeout_fired.load(); }, 2s));

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("a prompt task completes without timeouts or exceptions") {
    MessageLoop loop;
    REQUIRE(loop.async_run());
    std::atomic<bool> ran{false};
    auto status =
        loop.exec_task(Schedule::Config{0, 0, 200, 200}, [&ran] { ran.store(true, std::memory_order_release); });
    status.on_execution_timeout([] { FAIL_CHECK("unexpected execution timeout"); })
        .on_schedule_timeout([] { FAIL_CHECK("unexpected schedule timeout"); })
        .on_catch([](std::exception&) { FAIL_CHECK("unexpected exception"); });
    CHECK(status.dispatch());
    CHECK(loop.wait_for_idle());
    CHECK(ran.load(std::memory_order_acquire));
    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("on_schedule_timeout fires when task waits too long in queue") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<bool> sched_timeout{false};
    std::atomic<bool> gate{false};

    loop.post_task([&gate]() {
      while (!gate.load()) {
        std::this_thread::yield();
      }
    });

    std::this_thread::sleep_for(30ms);

    loop.exec_task(Schedule::Config{0, 0, 50, 0}, []() {}).on_schedule_timeout([&sched_timeout]() {
      sched_timeout.store(true);
    });

    std::this_thread::sleep_for(120ms);
    gate.store(true);
    loop.wait_for_idle();

    CHECK(sched_timeout.load());

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("on_catch fires when void callback throws std::exception") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<bool> caught{false};
    std::string caught_msg;
    std::mutex msg_mtx;

    loop.exec_task(Schedule::Config{100}, []() { throw std::runtime_error("test error"); })
        .on_catch([&caught, &caught_msg, &msg_mtx](std::exception& e) {
          std::lock_guard lk(msg_mtx);
          caught.store(true);
          caught_msg = e.what();
        });

    CHECK(common_test::wait_until([&caught] { return caught.load(); }, 2s));
    {
      std::lock_guard lk(msg_mtx);
      CHECK_EQ(caught_msg, "test error");
    }

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("exec_task bool callback on_then fires when returns true") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<bool> then_ran{false};
    std::atomic<bool> else_ran{false};

    {
      auto status = loop.exec_task(Schedule::Config{}, []() -> bool { return true; });

      std::this_thread::sleep_for(20ms);

      status
          .on_then([&then_ran]() -> bool {
            then_ran.store(true);
            return true;
          })
          .on_else([&else_ran]() { else_ran.store(true); });
    }

    loop.wait_for_idle();
    CHECK(then_ran.load());
    CHECK_FALSE(else_ran.load());

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("RetStatus on_catch fires on exception in bool callback") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<bool> caught{false};
    std::atomic<bool> then_ran{false};

    loop.exec_task(Schedule::Config{100},
                   []() -> bool {
                     throw std::logic_error("boom");
                     return true;
                   })
        .on_then([&then_ran]() -> bool {
          then_ran.store(true);
          return true;
        })
        .on_catch([&caught](std::exception&) { caught.store(true); });

    CHECK(common_test::wait_until(
        [&loop, &caught] {
          loop.wait_for_idle();
          return caught.load();
        },
        2s));
    CHECK_FALSE(then_ran.load());

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("Config priority used by kPriorityType loop for ordering") {
    MessageLoop loop(MessageLoop::kPriorityType);
    loop.async_run();

    std::atomic<bool> gate{false};
    std::vector<int> order;
    std::mutex mtx;

    loop.post_task([&gate]() {
      while (!gate.load()) {
        std::this_thread::yield();
      }
    });
    std::this_thread::sleep_for(20ms);

    loop.exec_task(Schedule::Config{0, MessageLoop::kLowestPriority}, [&order, &mtx]() {
      std::lock_guard lk(mtx);
      order.push_back(1);
    });
    loop.exec_task(Schedule::Config{0, MessageLoop::kHighestPriority}, [&order, &mtx]() {
      std::lock_guard lk(mtx);
      order.push_back(3);
    });
    loop.exec_task(Schedule::Config{0, MessageLoop::kNormalPriority}, [&order, &mtx]() {
      std::lock_guard lk(mtx);
      order.push_back(2);
    });

    gate.store(true);
    loop.wait_for_idle();

    REQUIRE_EQ(order.size(), 3u);
    CHECK_EQ(order[0], 3);
    CHECK_EQ(order[1], 2);
    CHECK_EQ(order[2], 1);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("chained on_then all fire when each returns true") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> chain_count{0};
    loop.exec_task(Schedule::Config{50}, []() -> bool { return true; })
        .on_then([&chain_count]() -> bool {
          chain_count.fetch_add(1);
          return true;
        })
        .on_then([&chain_count]() -> bool {
          chain_count.fetch_add(1);
          return true;
        })
        .on_then([&chain_count]() -> bool {
          chain_count.fetch_add(1);
          return true;
        });

    CHECK(common_test::wait_until(
        [&loop, &chain_count] {
          loop.wait_for_idle();
          return chain_count.load() >= 3;
        },
        3s));

    CHECK_EQ(chain_count.load(), 3);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("on_then registered after dispatch is ignored") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> first_then_count{0};
    std::atomic<int> late_then_count{0};

    auto status = loop.exec_task(Schedule::Config{50}, []() -> bool { return true; });
    status.on_then([&first_then_count]() -> bool {
      first_then_count.fetch_add(1);
      return true;
    });
    CHECK(status.dispatch());

    REQUIRE(common_test::wait_until(
        [&loop, &first_then_count] {
          loop.wait_for_idle();
          return first_then_count.load() != 0;
        },
        3s));

    REQUIRE_EQ(first_then_count.load(), 1);
    status.on_then([&late_then_count]() -> bool {
      late_then_count.fetch_add(1);
      return true;
    });

    CHECK_EQ(late_then_count.load(), 0);
    loop.wait_for_idle();
    CHECK_EQ(late_then_count.load(), 0);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("exec_task does not post the task before the handle is committed") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<bool> ran{false};
    auto status = loop.exec_task(Schedule::Config{}, [&ran]() { ran.store(true); });

    loop.wait_for_idle();
    std::this_thread::sleep_for(30ms);
    CHECK_FALSE(ran.load());

    CHECK(status.dispatch());
    loop.wait_for_idle();
    CHECK(ran.load());

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("move-assignment commits the replaced handle and transfers the new one") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<bool> first_ran{false};
    std::atomic<bool> second_ran{false};

    auto first = loop.exec_task(Schedule::Config{}, [&first_ran]() { first_ran.store(true); });
    auto second = loop.exec_task(Schedule::Config{}, [&second_ran]() { second_ran.store(true); });

    first = std::move(second);

    loop.wait_for_idle();
    std::this_thread::sleep_for(30ms);
    CHECK(first_ran.load());
    CHECK_FALSE(second_ran.load());

    CHECK(first.dispatch());
    loop.wait_for_idle();
    CHECK(second_ran.load());

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("dispatch is idempotent and posts the task exactly once") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> run_count{0};
    auto status = loop.exec_task(Schedule::Config{}, [&run_count]() { run_count.fetch_add(1); });

    const bool first_dispatch = status.dispatch();
    const bool second_dispatch = status.dispatch();
    CHECK(first_dispatch);
    CHECK_EQ(first_dispatch, second_dispatch);

    loop.wait_for_idle();
    std::this_thread::sleep_for(30ms);
    CHECK_EQ(run_count.load(), 1);

    loop.quit();
    loop.wait_for_quit();
  }
}

// NOLINTEND
