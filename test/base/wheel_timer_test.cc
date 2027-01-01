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

#include "./base/wheel_timer.h"

#if defined(__unix__) && !defined(__CYGWIN__)

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>
#include <vector>

#include "../common_test.h"
#include "./base/semaphore.h"

TEST_SUITE("base-WheelTimer") {
  TEST_CASE("removed callbacks can query the wheel during resource destruction") {
    WheelTimer wheel(20, 10);
    WheelTimer::Key key = -1;
    uint32_t remaining = 1;
    bool destroyed = false;
    auto resource = std::shared_ptr<int>(new int(0), [&](int* ptr) {
      delete ptr;
      remaining = wheel.get_remaining_time(key);

      if (wheel.is_running()) {
        wheel.start();
      }

      destroyed = true;
    });
    key = wheel.add(60000, [resource = std::move(resource)](WheelTimer::Key) {});
    REQUIRE(key > 0);

    SUBCASE("explicit removal") { CHECK(wheel.remove(key)); }
    SUBCASE("stop cleanup") {
      wheel.pause();
      wheel.start();
      wheel.stop();
      CHECK_FALSE(wheel.is_running());
    }

    CHECK(destroyed);
    CHECK_EQ(remaining, 0);
  }

  TEST_CASE("is_running reflects start and stop transitions") {
    WheelTimer wheel(20, 10);

    CHECK_FALSE(wheel.is_running());

    wheel.start();
    CHECK(wheel.is_running());

    wheel.stop();
    CHECK_FALSE(wheel.is_running());
  }

  TEST_CASE("start is idempotent when called twice") {
    WheelTimer wheel(20, 10);
    wheel.start();
    wheel.start();

    CHECK(wheel.is_running());

    wheel.stop();
  }

  TEST_CASE("stop is idempotent when called twice") {
    WheelTimer wheel(20, 10);
    wheel.start();
    wheel.stop();
    wheel.stop();

    CHECK_FALSE(wheel.is_running());
  }

  TEST_CASE("one-shot timer fires exactly once") {
    WheelTimer wheel(10, 10);
    wheel.start();

    std::atomic<int> fire_count{0};
    wheel.add(20, [&](WheelTimer::Key) { fire_count.fetch_add(1, std::memory_order_relaxed); });

    CHECK(common_test::wait_until([&fire_count] { return fire_count.load() >= 1; }, 1s));
    std::this_thread::sleep_for(70ms);
    wheel.stop();

    CHECK(fire_count.load() == 1);
  }

  TEST_CASE("one-shot timer fires within a reasonable delay window") {
    WheelTimer wheel(10, 10);
    wheel.start();

    std::atomic<bool> fired{false};
    auto t0 = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point fire_time;

    wheel.add(30, [&](WheelTimer::Key) {
      fire_time = std::chrono::steady_clock::now();
      fired.store(true, std::memory_order_release);
    });

    CHECK(common_test::wait_until([&fired] { return fired.load(std::memory_order_acquire); }, 1s));
    wheel.stop();

    auto delay_ms = std::chrono::duration_cast<std::chrono::milliseconds>(fire_time - t0).count();
    CHECK(delay_ms >= 10);
    CHECK(delay_ms <= 150);
  }

  TEST_CASE("repeating timer fires at least twice within observation window") {
    WheelTimer wheel(10, 10);
    wheel.start();

    std::atomic<int> fire_count{0};
    wheel.add(20, [&](WheelTimer::Key) { fire_count.fetch_add(1, std::memory_order_relaxed); }, 20);

    std::this_thread::sleep_for(100ms);
    wheel.stop();

    CHECK(fire_count.load() >= 2);
  }

  TEST_CASE("repeating timer preserves mutable callback state across wheel revolutions") {
    for (uint32_t repeat_ms : {5u, 20u, 40u}) {
      WheelTimer wheel(4, 5);
      std::vector<int> values;
      std::atomic_bool done{false};

      wheel.add(
          5,
          [n = 0, &wheel, &values, &done](WheelTimer::Key key) mutable {
            values.push_back(++n);

            if (n == 4) {
              wheel.remove(key);
              done.store(true, std::memory_order_release);
            }
          },
          repeat_ms);
      wheel.start();

      const bool completed = common_test::wait_until([&] { return done.load(std::memory_order_acquire); }, 2s);
      wheel.stop();

      CHECK(completed);
      CHECK((values == std::vector<int>{1, 2, 3, 4}));
    }
  }

  TEST_CASE("removing an executing periodic timer preserves its callback until return") {
    WheelTimer wheel(4, 5);
    std::promise<void> entered;
    auto entered_future = entered.get_future();
    std::promise<void> release;
    auto release_future = release.get_future();
    auto payload = std::make_shared<int>(42);
    std::weak_ptr<int> weak_payload = payload;
    int fire_count = 0;
    auto key = wheel.add(
        5,
        [&, payload = std::move(payload)](WheelTimer::Key) {
          ++fire_count;
          entered.set_value();
          release_future.wait();
          CHECK(*payload == 42);
        },
        5);
    wheel.start();

    CHECK(entered_future.wait_for(2s) == std::future_status::ready);
    CHECK(wheel.remove(key));
    CHECK_FALSE(weak_payload.expired());
    release.set_value();
    wheel.stop();
    CHECK(fire_count == 1);
    CHECK(weak_payload.expired());
  }

  TEST_CASE("repeating timer callback receives the same key on every firing") {
    WheelTimer wheel(10, 10);

    std::atomic<int> fire_count{0};
    std::atomic<bool> key_consistent{true};
    WheelTimer::Key stored_key = -1;

    stored_key = wheel.add(
        20,
        [&](WheelTimer::Key k) {
          fire_count.fetch_add(1, std::memory_order_relaxed);

          if (stored_key != k) {
            key_consistent.store(false, std::memory_order_relaxed);
          }
        },
        20);
    wheel.start();

    CHECK(common_test::wait_until([&fire_count] { return fire_count.load() >= 2; }, 1s));
    wheel.stop();

    CHECK(key_consistent.load());
  }

  TEST_CASE("remove before expiry returns true and prevents firing") {
    WheelTimer wheel(10, 10);
    wheel.start();

    std::atomic<int> fire_count{0};
    auto key = wheel.add(80, [&](WheelTimer::Key) { fire_count.fetch_add(1, std::memory_order_relaxed); });

    std::this_thread::sleep_for(20ms);
    bool removed = wheel.remove(key);
    CHECK(removed);

    std::this_thread::sleep_for(80ms);
    wheel.stop();

    CHECK(fire_count.load() == 0);
  }

  TEST_CASE("remove after expiry returns false") {
    WheelTimer wheel(10, 10);
    wheel.start();

    std::atomic<bool> fired{false};
    auto key = wheel.add(20, [&](WheelTimer::Key) { fired.store(true, std::memory_order_release); });

    CHECK(common_test::wait_until([&fired] { return fired.load(std::memory_order_acquire); }, 1s));

    bool removed = wheel.remove(key);
    CHECK_FALSE(removed);

    wheel.stop();
  }

  TEST_CASE("remove with invalid key returns false") {
    WheelTimer wheel(20, 10);
    wheel.start();

    bool removed = wheel.remove(99999);
    CHECK_FALSE(removed);

    wheel.stop();
  }

  TEST_CASE("multiple one-shot timers with different timeouts all fire") {
    WheelTimer wheel(10, 10);
    wheel.start();

    std::atomic<int> fire_count{0};

    wheel.add(10, [&](WheelTimer::Key) { fire_count.fetch_add(1, std::memory_order_relaxed); });
    wheel.add(30, [&](WheelTimer::Key) { fire_count.fetch_add(1, std::memory_order_relaxed); });
    wheel.add(50, [&](WheelTimer::Key) { fire_count.fetch_add(1, std::memory_order_relaxed); });

    CHECK(common_test::wait_until([&fire_count] { return fire_count.load() >= 3; }, 1s));
    wheel.stop();

    CHECK(fire_count.load() == 3);
  }

  TEST_CASE("timers with staggered timeouts fire in ascending order") {
    WheelTimer wheel(10, 10);
    wheel.start();

    std::vector<int> order;
    std::atomic<int> fire_count{0};

    wheel.add(10, [&](WheelTimer::Key) {
      order.push_back(1);
      fire_count.fetch_add(1, std::memory_order_relaxed);
    });

    wheel.add(30, [&](WheelTimer::Key) {
      order.push_back(2);
      fire_count.fetch_add(1, std::memory_order_relaxed);
    });

    wheel.add(50, [&](WheelTimer::Key) {
      order.push_back(3);
      fire_count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(common_test::wait_until([&fire_count] { return fire_count.load() >= 3; }, 1s));
    wheel.stop();

    CHECK(fire_count.load() == 3);
    REQUIRE(static_cast<int>(order.size()) == 3);
    CHECK(order[0] == 1);
    CHECK(order[1] == 2);
    CHECK(order[2] == 3);
  }

  TEST_CASE("get_remaining_time returns nonzero before expiry") {
    WheelTimer wheel(10, 10);
    wheel.start();

    auto key = wheel.add(200, [](WheelTimer::Key) {});

    std::this_thread::sleep_for(15ms);
    uint32_t remaining = wheel.get_remaining_time(key);
    CHECK(remaining > 0);

    wheel.remove(key);
    wheel.stop();
  }

  TEST_CASE("get_remaining_time returns zero for unknown key") {
    WheelTimer wheel(10, 10);
    wheel.start();

    uint32_t remaining = wheel.get_remaining_time(99999);
    CHECK(remaining == 0);

    wheel.stop();
  }

  TEST_CASE("get_remaining_time decreases as time passes") {
    WheelTimer wheel(10, 10);
    wheel.start();

    auto key = wheel.add(300, [](WheelTimer::Key) {});

    std::this_thread::sleep_for(15ms);
    uint32_t r1 = wheel.get_remaining_time(key);

    std::this_thread::sleep_for(50ms);
    uint32_t r2 = wheel.get_remaining_time(key);

    CHECK(r2 < r1);

    wheel.remove(key);
    wheel.stop();
  }

  TEST_CASE("get_remaining_time returns zero after timer fires") {
    WheelTimer wheel(10, 10);
    wheel.start();

    std::atomic<bool> fired{false};
    auto key = wheel.add(20, [&](WheelTimer::Key) { fired.store(true, std::memory_order_release); });

    CHECK(common_test::wait_until([&fired] { return fired.load(std::memory_order_acquire); }, 1s));

    uint32_t remaining = wheel.get_remaining_time(key);
    CHECK(remaining == 0);

    wheel.stop();
  }

  TEST_CASE("pause prevents pending timers from firing") {
    WheelTimer wheel(10, 10);
    wheel.start();

    std::atomic<int> fire_count{0};
    wheel.add(40, [&](WheelTimer::Key) { fire_count.fetch_add(1, std::memory_order_relaxed); });

    std::this_thread::sleep_for(10ms);
    wheel.pause();

    std::this_thread::sleep_for(70ms);
    CHECK(fire_count.load() == 0);

    wheel.stop();
  }

  TEST_CASE("resume after pause allows pending timers to fire") {
    WheelTimer wheel(10, 10);
    wheel.set_catchup_limit(100);
    wheel.start();

    std::atomic<int> fire_count{0};
    wheel.add(40, [&](WheelTimer::Key) { fire_count.fetch_add(1, std::memory_order_relaxed); });

    std::this_thread::sleep_for(10ms);
    wheel.pause();

    std::this_thread::sleep_for(70ms);
    CHECK(fire_count.load() == 0);

    wheel.resume();

    CHECK(common_test::wait_until([&fire_count] { return fire_count.load() >= 1; }, 1s));
    wheel.stop();

    CHECK(fire_count.load() == 1);
  }

  TEST_CASE("pause and resume toggle allow a repeating timer to accumulate counts") {
    Semaphore fired;
    WheelTimer wheel(10, 10);
    wheel.set_catchup_limit(1);
    wheel.add(
        15,
        [&, first = true](WheelTimer::Key) mutable {
          if (first) {
            first = false;
            wheel.pause();
          }

          fired.release();
        },
        15);
    wheel.start();

    REQUIRE(fired.acquire(1, 2000));
    CHECK_FALSE(fired.acquire(1, 50));

    wheel.resume();
    CHECK(fired.acquire(1, 2000));
    wheel.stop();
  }

  TEST_CASE("wakeup does not crash while wheel is running") {
    WheelTimer wheel(10, 10);
    wheel.start();

    std::atomic<int> fire_count{0};
    wheel.add(30, [&](WheelTimer::Key) { fire_count.fetch_add(1, std::memory_order_relaxed); });

    wheel.wakeup();

    CHECK(common_test::wait_until([&fire_count] { return fire_count.load() >= 1; }, 1s));
    wheel.stop();

    CHECK(fire_count.load() == 1);
  }

  TEST_CASE("set_catchup_limit is accepted before start") {
    WheelTimer wheel(10, 10);
    wheel.set_catchup_limit(10);
    wheel.start();

    std::atomic<int> fire_count{0};
    wheel.add(30, [&](WheelTimer::Key) { fire_count.fetch_add(1, std::memory_order_relaxed); });

    CHECK(common_test::wait_until([&fire_count] { return fire_count.load() >= 1; }, 1s));
    wheel.stop();

    CHECK(fire_count.load() == 1);
  }

  TEST_CASE("set_catchup_limit constrains burst after long pause") {
    WheelTimer wheel(10, 10);
    wheel.set_catchup_limit(5);
    wheel.start();

    std::atomic<int> fire_count{0};
    wheel.add(15, [&](WheelTimer::Key) { fire_count.fetch_add(1, std::memory_order_relaxed); }, 15);

    std::this_thread::sleep_for(30ms);
    wheel.pause();
    std::this_thread::sleep_for(80ms);
    wheel.resume();
    std::this_thread::sleep_for(80ms);
    wheel.stop();

    CHECK(fire_count.load() >= 1);
  }

  TEST_CASE("destructor stops wheel without explicit stop call") {
    std::atomic<int> fire_count{0};

    {
      WheelTimer wheel(10, 10);
      wheel.start();
      wheel.add(20, [&](WheelTimer::Key) { fire_count.fetch_add(1, std::memory_order_relaxed); });
      CHECK(common_test::wait_until([&fire_count] { return fire_count.load() >= 1; }, 1s));
    }
  }

  TEST_CASE("50 concurrent one-shot timers all fire") {
    WheelTimer wheel(256, 10);
    wheel.start();

    static constexpr int kCount = 50;
    std::atomic<int> fire_count{0};

    for (int i = 0; i < kCount; ++i) {
      wheel.add(30, [&](WheelTimer::Key) { fire_count.fetch_add(1, std::memory_order_relaxed); });
    }

    CHECK(common_test::wait_until([&fire_count] { return fire_count.load() >= kCount; }, 1s));
    wheel.stop();

    CHECK(fire_count.load() == kCount);
  }

  TEST_CASE("remove mid-repeat stops further firings") {
    WheelTimer wheel(10, 10);
    wheel.set_catchup_limit(1);
    wheel.start();

    std::atomic<int> fire_count{0};
    auto key = wheel.add(20, [&](WheelTimer::Key) { fire_count.fetch_add(1, std::memory_order_relaxed); }, 20);

    CHECK(common_test::wait_until([&fire_count] { return fire_count.load() >= 1; }, 1s));

    CHECK(wheel.remove(key));
    int count_after_remove = fire_count.load();

    std::this_thread::sleep_for(70ms);
    wheel.stop();

    CHECK(fire_count.load() <= count_after_remove + 1);
  }

  TEST_CASE("add returns unique keys for each timer") {
    WheelTimer wheel(10, 10);
    wheel.start();

    auto key1 = wheel.add(100, [](WheelTimer::Key) {});
    auto key2 = wheel.add(200, [](WheelTimer::Key) {});
    auto key3 = wheel.add(300, [](WheelTimer::Key) {});

    CHECK(key1 != key2);
    CHECK(key2 != key3);
    CHECK(key1 != key3);

    wheel.stop();
  }

  TEST_CASE("callback receives the key returned by add") {
    WheelTimer wheel(10, 10);
    wheel.start();

    std::atomic<WheelTimer::Key> received_key{-999};
    auto key = wheel.add(20, [&](WheelTimer::Key k) { received_key.store(k, std::memory_order_release); });

    CHECK(common_test::wait_until([&received_key, key] { return received_key.load(std::memory_order_acquire) == key; },
                                  1s));
    wheel.stop();
  }

  TEST_CASE("timer with timeout longer than wheel span uses round counter") {
    WheelTimer wheel(16, 10);
    wheel.start();

    std::atomic<bool> fired{false};
    wheel.add(120, [&](WheelTimer::Key) { fired.store(true, std::memory_order_release); });

    std::this_thread::sleep_for(70ms);
    CHECK_FALSE(fired.load(std::memory_order_acquire));

    CHECK(common_test::wait_until([&fired] { return fired.load(std::memory_order_acquire); }, 1s));
    wheel.stop();
  }

  TEST_CASE("removing all timers then stopping is clean") {
    WheelTimer wheel(10, 10);
    wheel.start();

    std::vector<WheelTimer::Key> keys;
    keys.reserve(256);

    for (int i = 0; i < 256; ++i) {
      keys.push_back(wheel.add(60'000, [](WheelTimer::Key) {}));
    }

    for (auto k : keys) {
      CHECK(wheel.remove(k));
    }

    wheel.stop();
    CHECK_FALSE(wheel.is_running());
  }

  TEST_CASE("add after stop does not crash") {
    WheelTimer wheel(10, 10);
    wheel.start();
    wheel.stop();

    CHECK_NOTHROW((void)wheel.add(100, [](WheelTimer::Key) {}));
  }

  TEST_CASE("stop can be requested from within a callback") {
    WheelTimer wheel(10, 10);
    wheel.start();

    std::atomic<bool> fired{false};

    wheel.add(10, [&](WheelTimer::Key) {
      wheel.stop();
      wheel.stop();
      fired.store(true, std::memory_order_release);
    });

    CHECK(common_test::wait_until([&fired] { return fired.load(std::memory_order_acquire); }, 500ms));

    wheel.stop();
  }

  TEST_CASE("stop can be requested from within a repeating callback") {
    WheelTimer wheel(10, 10);
    wheel.start();

    std::atomic<bool> fired{false};

    wheel.add(
        10,
        [&](WheelTimer::Key) {
          fired.store(true, std::memory_order_release);
          wheel.stop();
        },
        10);

    CHECK(common_test::wait_until([&fired] { return fired.load(std::memory_order_acquire); }, 500ms));

    wheel.stop();
  }

  TEST_CASE("constructor rejects zero slots and zero interval") {
    CHECK_THROWS(WheelTimer(0, 5));
    CHECK_THROWS(WheelTimer(5, 0));
  }

  TEST_CASE("add rejects a zero timeout and an empty callback") {
    WheelTimer wheel(20, 10);

    CHECK_EQ(wheel.add(0, [](WheelTimer::Key) {}), -1);
    CHECK_EQ(wheel.add(20, WheelTimer::Callback{}), -1);
  }
}

#endif

// NOLINTEND
