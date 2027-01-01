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

#include "./base/timer.h"

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

#if defined(__linux__)
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "../common_test.h"
#include "./base/clock.h"
#include "./base/message_loop.h"
#include "./base/multi_loop.h"

TEST_SUITE("base-Timer") {
  TEST_CASE("kInfinite sentinel equals -1") { CHECK_EQ(Timer::kInfinite, -1); }

  TEST_CASE("restarting faster than the interval never fires and resumes afterwards") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> fired{0};
    Timer t(&loop, 1000, Timer::kInfinite, [&fired] { fired.fetch_add(1, std::memory_order_acq_rel); });
    t.start();

    for (int i = 0; i < 200; ++i) {
      t.restart();
      std::this_thread::sleep_for(1ms);
    }

    CHECK_EQ(fired.load(std::memory_order_acquire), 0);
    CHECK(common_test::wait_until([&fired] { return fired.load(std::memory_order_acquire) > 0; }, 3000ms));

    t.stop();
    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("default constructor creates detached inactive timer with 1000ms interval") {
    Timer t;

    CHECK_FALSE(t.is_active());
    CHECK(t.get_message_loop() == nullptr);
    CHECK_EQ(t.get_interval(), 1000u);
    CHECK_EQ(t.get_loop_count(), Timer::kInfinite);
  }

  TEST_CASE("constructor with loop attaches and sets detached state as inactive") {
    MessageLoop loop;
    loop.async_run();

    Timer t(&loop);

    CHECK_FALSE(t.is_active());
    CHECK_EQ(t.get_message_loop(), &loop);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("fully configured constructor stores interval and loop count") {
    MessageLoop loop;
    loop.async_run();

    Timer t(&loop, 100, 3, nullptr);

    CHECK_EQ(t.get_interval(), 100u);
    CHECK_EQ(t.get_loop_count(), 3);
    CHECK_EQ(t.get_message_loop(), &loop);
    CHECK_FALSE(t.is_active());

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("constructor without loop stores interval and loop count") {
    Timer t(200, 5, nullptr);

    CHECK_EQ(t.get_interval(), 200u);
    CHECK_EQ(t.get_loop_count(), 5);
    CHECK(t.get_message_loop() == nullptr);
    CHECK_FALSE(t.is_active());
  }

  TEST_CASE("set_interval and get_interval round-trip") {
    MessageLoop loop;
    loop.async_run();

    Timer t(&loop, 100, Timer::kInfinite, nullptr);

    t.set_interval(100);
    CHECK_EQ(t.get_interval(), 100u);

    t.set_interval(250);

    CHECK_EQ(t.get_interval(), 250u);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("set_loop_count and get_loop_count round-trip") {
    MessageLoop loop;
    loop.async_run();

    Timer t(&loop, 10, 3, nullptr);

    t.set_loop_count(3);
    CHECK_EQ(t.get_loop_count(), 3);

    t.set_loop_count(7);
    CHECK_EQ(t.get_loop_count(), 7);

    t.set_loop_count(Timer::kInfinite);
    CHECK_EQ(t.get_loop_count(), Timer::kInfinite);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("is_active transitions false before start, true after start, false after stop") {
    MessageLoop loop;
    loop.async_run();

    Timer t(&loop, 10, Timer::kInfinite, [] {});

    CHECK_FALSE(t.is_active());

    t.start();

    CHECK(t.is_active());

    t.stop();

    CHECK_FALSE(t.is_active());

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("start without callback leaves timer inactive") {
    MessageLoop loop;
    loop.async_run();

    Timer t(&loop, 10, 1, nullptr);
    t.start();

    CHECK_FALSE(t.is_active());
    CHECK_EQ(t.get_remain_loop_count(), 1);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("is_strict defaults false and toggles with set_strict") {
    MessageLoop loop;
    loop.async_run();

    Timer t(&loop, 10, Timer::kInfinite, [] {});

    CHECK_FALSE(t.is_strict());

    t.set_strict(true);
    CHECK(t.is_strict());

    t.set_strict(false);
    CHECK_FALSE(t.is_strict());

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("get_priority and set_priority round-trip") {
    MessageLoop loop;
    loop.async_run();

    Timer t(&loop, 10, Timer::kInfinite, [] {});

    t.set_priority(100);

    CHECK_EQ(t.get_priority(), 100u);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("get_message_loop returns the attached loop pointer") {
    MessageLoop loop;
    loop.async_run();

    Timer t(&loop, 10, Timer::kInfinite, [] {});

    CHECK_EQ(t.get_message_loop(), &loop);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("get_remain_loop_count returns kInfinite for infinite timer while running") {
    MessageLoop loop;
    loop.async_run();

    Timer t(&loop, 10, Timer::kInfinite, [] {});
    t.start();

    CHECK_EQ(t.get_remain_loop_count(), Timer::kInfinite);

    t.stop();

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("finite timer fires the configured number of times then stops") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> fire_count{0};
    Timer t(&loop, 10, 3, [&fire_count] { fire_count.fetch_add(1); });

    t.start();

    CHECK(common_test::wait_until([&t, &fire_count] { return !t.is_active() && fire_count.load() == 3; }));
    CHECK(t.get_invoke_count() >= 3u);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("infinite timer fires many times and stop prevents further fires") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> count{0};
    Timer t(&loop, 50, Timer::kInfinite, [&count] { count.fetch_add(1); });

    t.start();
    CHECK(common_test::wait_until([&count] { return count.load() >= 3; }, 1s));
    t.stop();
    std::this_thread::sleep_for(30ms);

    int count_at_stop = count.load();

    CHECK(count_at_stop >= 3);

    std::this_thread::sleep_for(100ms);
    CHECK_EQ(count.load(), count_at_stop);
    CHECK_FALSE(t.is_active());

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("get_invoke_count tracks cumulative fires while running") {
    MessageLoop loop;
    REQUIRE(loop.async_run());

    Timer t(&loop, 10, Timer::kInfinite, [] {});
    t.start();

    CHECK(common_test::wait_until([&t] { return t.get_invoke_count() >= 1u; }, 1s));

    t.stop();

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("restart re-arms timer and fires again") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> fire_count{0};
    Timer t(&loop, 10, 2, [&fire_count] { fire_count.fetch_add(1); });

    t.start();

    CHECK(common_test::wait_until([&t, &fire_count] { return !t.is_active() && fire_count.load() == 2; }));

    fire_count.store(0);
    t.restart();

    CHECK(t.is_active());

    CHECK(common_test::wait_until([&t, &fire_count] { return !t.is_active() && fire_count.load() == 2; }));

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("stop and restart discard a tick queued by an earlier activation") {
    SUBCASE("stop then start") {
      MessageLoop loop;
      std::atomic<int> fire_count{0};
      Timer timer(&loop, 20, Timer::kInfinite, [&fire_count] { fire_count.fetch_add(1); });

      timer.start();
      std::this_thread::sleep_for(30ms);
      CHECK(loop.spin_once(false));
      CHECK_EQ(loop.get_task_count(), 1U);

      timer.stop();
      timer.start();
      CHECK(loop.spin_once(false));
      CHECK_EQ(fire_count.load(), 0);

      std::this_thread::sleep_for(30ms);
      CHECK(loop.spin_once(false));
      CHECK(loop.spin_once(false));
      CHECK_EQ(fire_count.load(), 1);
    }

    SUBCASE("restart") {
      MessageLoop loop;
      std::atomic<int> fire_count{0};
      Timer timer(&loop, 20, Timer::kInfinite, [&fire_count] { fire_count.fetch_add(1); });

      timer.start();
      std::this_thread::sleep_for(30ms);
      CHECK(loop.spin_once(false));
      CHECK_EQ(loop.get_task_count(), 1U);

      timer.restart();
      CHECK(loop.spin_once(false));
      CHECK_EQ(fire_count.load(), 0);

      std::this_thread::sleep_for(30ms);
      CHECK(loop.spin_once(false));
      CHECK(loop.spin_once(false));
      CHECK_EQ(fire_count.load(), 1);
    }
  }

  TEST_CASE("start with replacement callback uses new callback") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> original_count{0};
    std::atomic<int> replacement_count{0};
    Timer t(&loop, 10, 1, [&original_count] { original_count.fetch_add(1); });

    t.start([&replacement_count] { replacement_count.fetch_add(1); });

    CHECK(
        common_test::wait_until([&t, &replacement_count] { return !t.is_active() && replacement_count.load() == 1; }));
    CHECK_EQ(original_count.load(), 0);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("start callback replacement does not block behind a running callback") {
    MessageLoop loop;
    loop.async_run();

    std::atomic_bool callback_entered{false};
    std::atomic_bool release_callback{false};
    std::atomic_bool replacement_returned{false};
    std::atomic<int> replacement_count{0};
    Timer timer(&loop, 1, Timer::kInfinite, [&callback_entered, &release_callback] {
      callback_entered.store(true, std::memory_order_release);

      while (!release_callback.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    });

    timer.start();
    REQUIRE(
        common_test::wait_until([&callback_entered] { return callback_entered.load(std::memory_order_acquire); }, 1s));

    std::thread replacer([&timer, &replacement_returned, &replacement_count] {
      timer.start([&replacement_count] { replacement_count.fetch_add(1, std::memory_order_relaxed); });
      replacement_returned.store(true, std::memory_order_release);
    });

    const bool returned_while_running = common_test::wait_until(
        [&replacement_returned] { return replacement_returned.load(std::memory_order_acquire); }, 200ms);

    release_callback.store(true, std::memory_order_release);
    replacer.join();

    CHECK(returned_while_running);
    CHECK(common_test::wait_until(
        [&replacement_count] { return replacement_count.load(std::memory_order_relaxed) > 0; }, 1s));

    timer.stop();
    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("a throwing callback installs its replacement and lets the timer shut down") {
    MessageLoop loop;
    Timer timer(&loop, 1, 1, nullptr);
    bool replaced = false;

    timer.start([&] {
      timer.set_callback([&] {
        replaced = true;
        loop.quit();
      });
      throw std::logic_error("timer failed");
    });
    CHECK_THROWS_AS(loop.run(), std::logic_error);

    timer.restart();
    CHECK(loop.run());
    CHECK(replaced);
  }

  TEST_CASE("set_callback replaces callback before start") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> a_count{0};
    std::atomic<int> b_count{0};
    Timer t(&loop, 10, 1, nullptr);

    t.set_callback([&a_count] { a_count.fetch_add(1); });
    t.set_callback([&b_count] { b_count.fetch_add(1); });
    t.start();

    CHECK(common_test::wait_until([&t, &b_count] { return !t.is_active() && b_count.load() == 1; }));
    CHECK_EQ(a_count.load(), 0);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("active timer accepts interval zero and active loop count updates") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> count{0};
    Timer t(&loop, 50, Timer::kInfinite, [&count] { count.fetch_add(1, std::memory_order_relaxed); });

    t.start();
    CHECK(t.is_active());

    t.set_interval(0);
    CHECK_EQ(t.get_interval(), 0u);

    t.set_loop_count(2);
    CHECK_EQ(t.get_loop_count(), 2);

    CHECK(common_test::wait_until([&count] { return count.load(std::memory_order_relaxed) >= 1; }, 1s));

    t.stop();
    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("attach and detach bind and unbind loop pointer") {
    MessageLoop loop;
    loop.async_run();

    Timer t(10, Timer::kInfinite, nullptr);

    CHECK(t.get_message_loop() == nullptr);

    bool attached = t.attach(&loop);

    CHECK(attached);
    CHECK_EQ(t.get_message_loop(), &loop);

    bool detached = t.detach();

    CHECK(detached);
    CHECK(t.get_message_loop() == nullptr);
    CHECK_FALSE(t.detach());

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("re-attach to different loop changes delivery target") {
    MessageLoop loop1;
    MessageLoop loop2;
    loop1.async_run();
    loop2.async_run();

    std::atomic<int> count{0};
    Timer t(20, 1, [&count] { count.fetch_add(1, std::memory_order_relaxed); });

    CHECK(t.attach(&loop1));
    CHECK(t.attach(&loop2));
    CHECK_EQ(t.get_message_loop(), &loop2);

    t.start();

    CHECK(common_test::wait_until([&count] { return count.load(std::memory_order_relaxed) == 1; }));
    CHECK_EQ(count.load(), 1);

    loop1.quit();
    loop2.quit();
    loop1.wait_for_quit();
    loop2.wait_for_quit();
  }

  TEST_CASE("detached timer does not fire after detach") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> count{0};
    Timer t(&loop, 10, Timer::kInfinite, [&count] { count.fetch_add(1); });
    t.start();

    CHECK(common_test::wait_until([&count] { return count.load() >= 1; }, 1s));
    t.detach();
    std::this_thread::sleep_for(30ms);

    int count_at_detach = count.load();

    std::this_thread::sleep_for(50ms);

    CHECK_EQ(count.load(), count_at_detach);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("attach with nullptr throws") {
    Timer t;

    CHECK_THROWS(t.attach(nullptr));
  }

  TEST_CASE("detached timer with callback can be armed but cannot dispatch") {
    Timer t(10, 1, [] {});

    t.start();
    CHECK(t.is_active());

    t.stop();
    CHECK_FALSE(t.is_active());
  }

  TEST_CASE("call_once rejects null callback") {
    MessageLoop loop;
    loop.async_run();

    CHECK_FALSE(Timer::call_once(&loop, 10, nullptr));

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("call_once fires exactly once") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> count{0};
    bool ret = Timer::call_once(&loop, 10, [&count] { count.fetch_add(1); });

    CHECK(ret);

    CHECK(common_test::wait_until([&count] { return count.load() >= 1; }, 1s));
    std::this_thread::sleep_for(200ms);

    CHECK_EQ(count.load(), 1);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("call_once with priority parameter delivers on priority loop") {
    MessageLoop loop(MessageLoop::kPriorityType);
    loop.async_run();

    std::atomic<int> count{0};
    bool ret = Timer::call_once(&loop, 10, [&count] { count.fetch_add(1); }, 100);

    CHECK(ret);

    CHECK(common_test::wait_until([&count] { return count.load() >= 1; }, 1s));

    CHECK_EQ(count.load(), 1);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("stop then start fires callback again from the beginning") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> count{0};
    Timer t(&loop, 10, Timer::kInfinite, [&count] { count.fetch_add(1); });

    t.start();
    CHECK(common_test::wait_until([&count] { return count.load() >= 1; }, 1s));
    t.stop();
    std::this_thread::sleep_for(30ms);

    int after_stop = count.load();

    CHECK(after_stop >= 1);

    t.start();
    CHECK(common_test::wait_until([&count, after_stop] { return count.load() > after_stop; }, 1s));
    t.stop();

    CHECK(count.load() > after_stop);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("set_loop_count changes count for next restart") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> count{0};
    Timer t(&loop, 10, 1, [&count] { count.fetch_add(1); });

    t.start();
    CHECK(common_test::wait_until([&t, &count] { return !t.is_active() && count.load() == 1; }));

    count.store(0);
    t.set_loop_count(3);
    t.restart();
    CHECK(common_test::wait_until([&t, &count] { return !t.is_active() && count.load() == 3; }));

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("destructor stops timer automatically") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> count{0};

    {
      Timer t(&loop, 10, Timer::kInfinite, [&count] { count.fetch_add(1); });
      t.start();
      CHECK(common_test::wait_until([&count] { return count.load() >= 1; }, 1s));
    }

    std::this_thread::sleep_for(30ms);

    int count_at_destroy = count.load();

    std::this_thread::sleep_for(50ms);

    CHECK_EQ(count.load(), count_at_destroy);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("destroying a detached timer waits for its running callback") {
    MessageLoop loop;
    loop.async_run();

    std::promise<void> entered;
    auto entered_future = entered.get_future();
    std::promise<void> release;
    auto release_future = release.get_future();
    auto timer = std::make_unique<Timer>(&loop, 1, 1, [&] {
      entered.set_value();
      release_future.wait();
    });
    timer->start();

    const bool started = entered_future.wait_for(2s) == std::future_status::ready;

    if (!started) {
      release.set_value();
      timer.reset();
      loop.quit();
      loop.wait_for_quit();
      FAIL("timer callback did not start");
    }

    CHECK(timer->detach());
    std::promise<void> destroying;
    auto destroying_future = destroying.get_future();
    auto destroyed = std::async(std::launch::async, [&] {
      destroying.set_value();
      timer.reset();
    });
    destroying_future.wait();

    CHECK(destroyed.wait_for(30ms) == std::future_status::timeout);
    release.set_value();
    CHECK(destroyed.wait_for(2s) == std::future_status::ready);
    destroyed.get();

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("overlapping ticks of a non-strict infinite timer leave other MultiLoop workers available") {
    MultiLoop loop(2);
    std::promise<void> release;
    auto released = release.get_future().share();
    std::atomic<int> calls{0};
    Timer timer(&loop, 5, Timer::kInfinite, [&calls, released] {
      ++calls;
      released.wait();
    });

    REQUIRE(loop.async_run());
    timer.start();
    CHECK(common_test::wait_until([&timer, &calls] { return calls == 1 && timer.get_invoke_count() >= 3U; }, 2s));
    timer.set_interval(5000);

    std::promise<void> probe;
    auto done = probe.get_future();
    CHECK(loop.post_task([&probe] { probe.set_value(); }));
    CHECK(done.wait_for(2s) == std::future_status::ready);
    CHECK_EQ(calls.load(), 1);

    timer.set_loop_count(1);
    timer.set_interval(5);
    CHECK(common_test::wait_until([&timer] { return !timer.is_active(); }, 2s));
    release.set_value();
    CHECK(loop.wait_for_idle(2000));
    CHECK_EQ(calls.load(), 2);
    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("queued finite ticks retain their count when the next run is configured as infinite") {
    MultiLoop loop(2);
    std::promise<void> release;
    auto released = release.get_future().share();
    std::atomic<int> calls{0};
    Timer timer(&loop, 5, 4, [&calls, released] {
      ++calls;
      released.wait();
    });

    REQUIRE(loop.async_run());
    timer.start();
    CHECK(common_test::wait_until([&timer, &calls] { return calls == 1 && !timer.is_active(); }, 2s));
    timer.set_loop_count(Timer::kInfinite);
    release.set_value();

    CHECK(loop.wait_for_idle(2000));
    CHECK_EQ(calls.load(), 4);
    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("destroying a timer from another MultiLoop thread waits for its running callback") {
    bool destroy_on_dispatcher = false;

    SUBCASE("another worker") {}

    SUBCASE("dispatcher idle handler") { destroy_on_dispatcher = true; }

    MultiLoop loop(2);
    std::promise<void> entered;
    auto entered_future = entered.get_future();
    std::promise<void> release;
    auto release_future = release.get_future();
    std::promise<void> destroying;
    auto destroying_future = destroying.get_future();
    std::promise<void> destroyed;
    auto destroyed_future = destroyed.get_future();
    std::atomic<bool> destroy_requested{false};
    auto timer = std::make_unique<Timer>(&loop, 1, 1, [&] {
      entered.set_value();
      release_future.wait();
    });
    auto destroy_timer = [&] {
      destroying.set_value();
      timer.reset();
      destroyed.set_value();
    };

    if (destroy_on_dispatcher) {
      loop.register_idle_handler([&] {
        if (destroy_requested.exchange(false, std::memory_order_acq_rel)) {
          destroy_timer();
        }
      });
    }

    loop.async_run();
    timer->start();

    if (entered_future.wait_for(2s) != std::future_status::ready) {
      release.set_value();
      timer.reset();
      loop.quit();
      loop.wait_for_quit();
      FAIL("timer callback did not start");
    }

    bool posted = false;

    if (destroy_on_dispatcher) {
      destroy_requested.store(true, std::memory_order_release);
      posted = loop.post_task([] {});
    } else {
      posted = loop.post_task(std::move(destroy_timer));
    }

    CHECK(posted);

    if (posted) {
      CHECK(destroying_future.wait_for(2s) == std::future_status::ready);
      CHECK(destroyed_future.wait_for(100ms) == std::future_status::timeout);
    }

    release.set_value();

    if (posted) {
      CHECK(destroyed_future.wait_for(2s) == std::future_status::ready);
    }

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("constructor without loop then attach then start fires correctly") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> count{0};
    Timer t(10, 2, [&count] { count.fetch_add(1); });

    CHECK_FALSE(t.is_active());

    t.attach(&loop);
    t.start();

    CHECK(t.is_active());

    CHECK(common_test::wait_until([&t, &count] { return !t.is_active() && count.load() == 2; }));

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("set_interval takes effect and timer fires with new period") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> count{0};
    std::atomic<int64_t> first_elapsed_ms{-1};
    Timer t(&loop, 10, Timer::kInfinite);

    t.set_interval(200);
    CHECK_EQ(t.get_interval(), 200u);

    const auto first_start = std::chrono::steady_clock::now();
    t.start([&count, &first_elapsed_ms, first_start] {
      const auto elapsed = std::chrono::steady_clock::now() - first_start;
      int64_t expected = -1;
      first_elapsed_ms.compare_exchange_strong(expected,
                                               std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
                                               std::memory_order_release, std::memory_order_relaxed);
      count.fetch_add(1, std::memory_order_release);
    });

    REQUIRE(common_test::wait_until([&count] { return count.load(std::memory_order_acquire) >= 1; }, 2s));
    CHECK_GE(first_elapsed_ms.load(std::memory_order_acquire), 150);

    t.stop();
    REQUIRE(loop.wait_for_idle(1000));

    const int count_before_restart = count.load(std::memory_order_acquire);
    t.set_interval(10);
    CHECK_EQ(t.get_interval(), 10u);
    t.start();

    REQUIRE(common_test::wait_until(
        [&count, count_before_restart] { return count.load(std::memory_order_acquire) >= count_before_restart + 3; },
        2s));
    t.stop();

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("concurrent stop never fires an unexpired strict timer") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> fire_count{0};
    Timer t(&loop, 60000, Timer::kInfinite, [&fire_count] { fire_count.fetch_add(1, std::memory_order_acq_rel); });
    t.set_strict(true);

    for (int i = 0; i < 200; ++i) {
      t.start();
      loop.wakeup();
      t.stop();
    }

    REQUIRE(loop.wait_for_idle(1000));
    CHECK_EQ(fire_count.load(std::memory_order_acquire), 0);
    CHECK_FALSE(t.is_active());

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("timer can stop itself from inside its own callback") {
    MessageLoop loop;
    loop.async_run();

    std::atomic<int> fire_count{0};
    Timer t(&loop, 10, Timer::kInfinite);
    t.start([&t, &fire_count] {
      fire_count.fetch_add(1, std::memory_order_acq_rel);
      t.stop();
    });

    REQUIRE(common_test::wait_until([&fire_count] { return fire_count.load(std::memory_order_acquire) >= 1; }, 2s));
    REQUIRE(loop.wait_for_idle(1000));
    CHECK_FALSE(t.is_active());
    CHECK_EQ(fire_count.load(std::memory_order_acquire), 1);

    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("clearing callback on an active timer stops it on scan without deadlocking") {
    MessageLoop loop;
    Timer t(&loop, 10, Timer::kInfinite, [] {});
    t.start();
    REQUIRE(t.is_active());

    t.set_callback(nullptr);
    CHECK(loop.spin_once(false));
    CHECK_FALSE(t.is_active());
  }

  TEST_CASE("timer expiration dispatches directly without an extra idle pass across queue modes") {
    class IdleCountingLoop final : public MessageLoop {
     public:
      explicit IdleCountingLoop(Type type) : MessageLoop(type) {}

      ~IdleCountingLoop() override {
        quit();
        wait_for_quit();
      }

      std::atomic<int> idle_count{0};

     protected:
      void on_idle() override { idle_count.fetch_add(1, std::memory_order_acq_rel); }
    };

    const MessageLoop::Type types[] = {
        MessageLoop::kNormalType,
        MessageLoop::kLockfreeType,
        MessageLoop::kPriorityType,
    };

    for (const auto type : types) {
      std::atomic<int> idle_at_fire{-1};
      bool fired = false;

      {
        IdleCountingLoop loop(type);
        Timer t(&loop, 40, 1, [&loop, &idle_at_fire] {
          idle_at_fire.store(loop.idle_count.load(std::memory_order_acquire), std::memory_order_release);
        });
        t.start();
        loop.async_run();

        fired =
            common_test::wait_until([&idle_at_fire] { return idle_at_fire.load(std::memory_order_acquire) != -1; }, 2s);
        t.stop();
        loop.quit();
        loop.wait_for_quit();
      }

      REQUIRE(fired);
      CHECK_EQ(idle_at_fire.load(std::memory_order_acquire), 1);
    }
  }

#if defined(__linux__) && defined(SYS_prctl) && defined(PR_GET_TIMERSLACK) && defined(PR_SET_TIMERSLACK)
  TEST_CASE("high-precision timer tightens and restores Linux timer slack accurately") {
    auto get_slack = []() -> int64_t {
      return static_cast<int64_t>(::syscall(SYS_prctl, static_cast<uintptr_t>(PR_GET_TIMERSLACK),
                                            static_cast<uintptr_t>(0U), static_cast<uintptr_t>(0U),
                                            static_cast<uintptr_t>(0U), static_cast<uintptr_t>(0U)));
    };
    auto set_slack = [](uintptr_t slack_ns) -> int64_t {
      return static_cast<int64_t>(::syscall(SYS_prctl, static_cast<uintptr_t>(PR_SET_TIMERSLACK), slack_ns,
                                            static_cast<uintptr_t>(0U), static_cast<uintptr_t>(0U),
                                            static_cast<uintptr_t>(0U)));
    };

    const int64_t initial_slack = get_slack();

    if (initial_slack > 1) {
      {
        std::atomic<int64_t> boundary_high_slack{-1};
        std::atomic<int64_t> boundary_low_slack{-1};
        std::atomic<int64_t> strict_long_slack{-1};
        std::atomic<int64_t> followup_slack{-1};
        std::atomic<int64_t> sim_slack{-1};

        MessageLoop loop;
        loop.async_run();

        const int64_t worker_initial = loop.invoke_task(get_slack).get();
        REQUIRE_GT(worker_initial, 1);

        Timer boundary_high(&loop, 11, 1, [&get_slack, &boundary_high_slack] {
          boundary_high_slack.store(get_slack(), std::memory_order_release);
        });
        boundary_high.start();
        REQUIRE(common_test::wait_until(
            [&boundary_high_slack] { return boundary_high_slack.load(std::memory_order_acquire) != -1; }, 2s));
        CHECK_EQ(boundary_high_slack.load(std::memory_order_acquire), worker_initial);
        boundary_high.stop();

        Timer boundary_low(&loop, 10, Timer::kInfinite, [&get_slack, &boundary_low_slack] {
          boundary_low_slack.store(get_slack(), std::memory_order_release);
        });
        boundary_low.start();
        REQUIRE(common_test::wait_until(
            [&boundary_low_slack] { return boundary_low_slack.load(std::memory_order_acquire) == 1; }, 2s));
        boundary_low.stop();
        loop.invoke_task([] {}).get();
        REQUIRE(loop.wait_for_idle(1000));
        CHECK_EQ(loop.invoke_task(get_slack).get(), worker_initial);

        Timer strict_long(&loop, 20, Timer::kInfinite, [&get_slack, &strict_long_slack] {
          strict_long_slack.store(get_slack(), std::memory_order_release);
        });
        strict_long.set_strict(true);
        strict_long.start();
        REQUIRE(common_test::wait_until(
            [&strict_long_slack] { return strict_long_slack.load(std::memory_order_acquire) == 1; }, 2s));
        strict_long.stop();
        loop.invoke_task([] {}).get();
        REQUIRE(loop.wait_for_idle(1000));
        CHECK_EQ(loop.invoke_task(get_slack).get(), worker_initial);

        Timer oneshot_short(&loop, 5, 1, [&loop, &get_slack, &followup_slack] {
          loop.post_task(
              [&get_slack, &followup_slack] { followup_slack.store(get_slack(), std::memory_order_release); });
        });
        oneshot_short.start();
        REQUIRE(common_test::wait_until(
            [&followup_slack] { return followup_slack.load(std::memory_order_acquire) != -1; }, 2s));
        CHECK_EQ(followup_slack.load(std::memory_order_acquire), worker_initial);
        oneshot_short.stop();

        struct SimClockGuard final {
          ~SimClockGuard() noexcept { Clock::use_system_clock(); }
        };

        {
          SimClockGuard clock_guard;
          Clock::use_sim_clock(1000U, 0.0, true);
          loop.set_sim_lock(true);

          Timer sim_timer(&loop, 5, 1,
                          [&get_slack, &sim_slack] { sim_slack.store(get_slack(), std::memory_order_release); });
          sim_timer.set_strict(true);
          sim_timer.start();
          REQUIRE(loop.wait_for_idle(1000));
          Clock::advance_ns(10'000'000U);
          REQUIRE(
              common_test::wait_until([&sim_slack] { return sim_slack.load(std::memory_order_acquire) != -1; }, 2s));
          CHECK_EQ(sim_slack.load(std::memory_order_acquire), worker_initial);
          sim_timer.stop();
          loop.set_sim_lock(false);
        }

        loop.quit();
        loop.wait_for_quit();
      }

      {
        struct SelfPostChain final {
          MessageLoop* loop{nullptr};
          decltype(get_slack)& read_slack;
          std::atomic<int64_t> first_slack{-1};
          std::atomic<int64_t> last_slack{-1};
          std::atomic<int> steps{0};

          void post_next() {
            loop->post_task([this] {
              const int idx = steps.fetch_add(1, std::memory_order_acq_rel);

              if (idx == 0) {
                first_slack.store(read_slack(), std::memory_order_release);
              }

              if (idx + 1 < 128) {
                post_next();
              } else {
                last_slack.store(read_slack(), std::memory_order_release);
              }
            });
          }
        };

        SelfPostChain chain{nullptr, get_slack};
        bool chain_done = false;
        int64_t lf_initial = -1;

        {
          MessageLoop lockfree_loop(MessageLoop::kLockfreeType);
          chain.loop = &lockfree_loop;
          lockfree_loop.async_run();

          lf_initial = lockfree_loop.invoke_task(get_slack).get();
          REQUIRE_GT(lf_initial, 1);

          REQUIRE(Timer::call_once(&lockfree_loop, 5, [&chain] { chain.post_next(); }));

          chain_done =
              common_test::wait_until([&chain] { return chain.last_slack.load(std::memory_order_acquire) != -1; }, 2s);
          lockfree_loop.quit();
          lockfree_loop.wait_for_quit();
        }

        REQUIRE(chain_done);
        CHECK_EQ(chain.first_slack.load(std::memory_order_acquire), lf_initial);
        CHECK_EQ(chain.last_slack.load(std::memory_order_acquire), lf_initial);
      }

      {
        std::atomic<int64_t> run_slack{-1};
        std::atomic<int64_t> after_unwind_slack{-1};
        std::atomic<int64_t> target_slack{initial_slack};
        std::atomic<bool> caught_expected{false};

        std::thread runner([&get_slack, &set_slack, &run_slack, &after_unwind_slack, &target_slack, &caught_expected] {
          int64_t expected = get_slack();

          if constexpr (sizeof(uintptr_t) >= 8U) {
            constexpr uint64_t kWideSlackNs = 5'000'000'000ULL;

            if (set_slack(static_cast<uintptr_t>(kWideSlackNs)) == 0 &&
                get_slack() == static_cast<int64_t>(kWideSlackNs)) {
              expected = static_cast<int64_t>(kWideSlackNs);
            }
          }

          target_slack.store(expected, std::memory_order_release);

          MessageLoop loop;
          std::atomic<int> fires{0};
          Timer timer(&loop, 5, Timer::kInfinite, [&get_slack, &fires, &run_slack] {
            const int64_t slack = get_slack();
            run_slack.store(slack, std::memory_order_release);

            if (slack == 1 || fires.fetch_add(1, std::memory_order_acq_rel) >= 5) {
              throw std::runtime_error("timer slack unwind");
            }
          });
          timer.start();

          try {
            loop.run();
          } catch (const std::runtime_error& ex) {
            caught_expected.store(std::string_view(ex.what()) == "timer slack unwind", std::memory_order_release);
          }

          timer.stop();
          after_unwind_slack.store(get_slack(), std::memory_order_release);
        });
        runner.join();

        CHECK(caught_expected.load(std::memory_order_acquire));
        CHECK_EQ(run_slack.load(std::memory_order_acquire), 1);
        CHECK_EQ(after_unwind_slack.load(std::memory_order_acquire), target_slack.load(std::memory_order_acquire));
      }
    }
  }
#endif
}

// NOLINTEND
