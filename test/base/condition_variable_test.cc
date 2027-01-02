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

#include "./base/condition_variable.h"

#ifdef VLINK_ENABLE_BASE_CONDITION

#include <doctest/doctest.h>

#include <atomic>
#include <cstdlib>
#include <exception>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "../common_test.h"
#include "./base/process.h"
#include "./base/utils.h"

template <typename ConditionT>
static void check_condition_waits() {
  ConditionT cv;
  std::mutex mtx;

  SUBCASE("notify_one wakes a waiting thread") {
    bool ready = false;

    std::thread producer([&]() {
      std::this_thread::sleep_for(20ms);
      {
        std::lock_guard lock(mtx);
        ready = true;
      }
      cv.notify_one();
    });

    std::unique_lock lock(mtx);
    cv.wait(lock, [&] { return ready; });

    CHECK(ready);
    producer.join();
  }

  SUBCASE("notify_all wakes all waiting threads") {
    bool go = false;
    std::atomic<int> woken{0};
    static constexpr int kThreads = 4;

    std::vector<std::thread> consumers;
    consumers.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
      consumers.emplace_back([&]() {
        std::unique_lock lock(mtx);
        cv.wait(lock, [&] { return go; });
        woken.fetch_add(1, std::memory_order_relaxed);
      });
    }

    std::this_thread::sleep_for(20ms);
    {
      std::lock_guard lock(mtx);
      go = true;
    }
    cv.notify_all();

    for (auto& t : consumers) {
      t.join();
    }
    CHECK_EQ(woken.load(), kThreads);
  }

  SUBCASE("timeouts and predicate exceptions") {
    std::unique_lock lock(mtx);
    CHECK(cv.wait_for(lock, 30ms) == std::cv_status::timeout);
    CHECK_FALSE(cv.wait_for(lock, 30ms, [] { return false; }));
    CHECK(cv.wait_until(lock, std::chrono::steady_clock::now() + 30ms) == std::cv_status::timeout);
    CHECK(cv.wait_until(lock, std::chrono::system_clock::now() + 30ms) == std::cv_status::timeout);
    CHECK_FALSE(cv.wait_until(lock, std::chrono::steady_clock::now() + 30ms, [] { return false; }));
    CHECK_THROWS_AS(cv.wait(lock, []() -> bool { throw std::runtime_error("predicate failure"); }), std::runtime_error);
  }

  SUBCASE("notify_one satisfies a timed predicate") {
    bool flag = false;
    std::unique_lock lock(mtx);

    std::thread producer([&]() {
      std::lock_guard guard(mtx);
      flag = true;
      cv.notify_one();
    });

    SUBCASE("wait_for") {
      CHECK(cv.wait_for(lock, 500ms, [&] { return flag; }));
    }
    SUBCASE("wait_until") {
      CHECK(cv.wait_until(lock, std::chrono::steady_clock::now() + 500ms, [&] { return flag; }));
    }

    lock.unlock();
    producer.join();
  }
}

TEST_SUITE("base-ConditionVariable") {
  TEST_CASE("condition_variable notifications and deadlines") {
    vlink::condition_variable cv;
    CHECK(cv.native_handle() != nullptr);
    check_condition_waits<ConditionVariable>();
  }

  TEST_CASE("wait_for returns no_timeout when notified before deadline") {
    ConditionVariable cv;
    std::mutex mtx;
    std::unique_lock lock(mtx);

    std::thread producer([&]() {
      std::lock_guard guard(mtx);
      cv.notify_one();
    });

    auto status = cv.wait_for(lock, 500ms);
    lock.unlock();

    CHECK(status == std::cv_status::no_timeout);
    producer.join();
  }

  TEST_CASE("producer-consumer ping-pong across multiple rounds") {
    ConditionVariable cv;
    std::mutex mtx;
    int value = 0;
    static constexpr int kRounds = 5;

    std::thread producer([&]() {
      for (int i = 1; i <= kRounds; ++i) {
        std::unique_lock lock(mtx);
        cv.wait(lock, [&] { return value == 0; });
        value = i;
        cv.notify_one();
      }
    });

    for (int expected = 1; expected <= kRounds; ++expected) {
      std::unique_lock lock(mtx);
      cv.wait(lock, [&] { return value == expected; });
      CHECK_EQ(value, expected);
      value = 0;
      cv.notify_one();
    }

    producer.join();
  }
}

TEST_SUITE("base-ConditionVariableAny") {
  TEST_CASE("condition_variable_any notifications and deadlines") {
    check_condition_waits<vlink::condition_variable_any>();
  }

  TEST_CASE("failed relocking after a wait terminates the process") {
    const auto mode = Utils::get_env("VLINK_TEST_CONDITION_RELOCK");

    if (!mode.empty()) {
      struct ThrowingLock {
        std::promise<void> unlocked;

        void unlock() { unlocked.set_value(); }

        void lock() {
          std::set_terminate([] { std::_Exit(42); });
          throw std::runtime_error("relock failed");
        }
      } lock;

      ConditionVariableAny cva;
      std::thread notifier([&] {
        lock.unlocked.get_future().wait();
        cva.notify_one();
      });

      if (mode == "timed") {
        cva.wait_until(lock, std::chrono::steady_clock::time_point::max());
      } else {
        cva.wait(lock);
      }

      notifier.join();
      return;
    }

    for (const char* child_mode : {"timed", "untimed"}) {
      Process child;
      child.set_inherit_environment(true);
      child.set_environment({{"VLINK_TEST_CONDITION_RELOCK", child_mode}});
      child.start(Utils::get_app_path(), {"--test-case=failed relocking after a wait terminates the process"});
      REQUIRE(child.wait_for_finished(Process::kDefaultExecuteTimeoutMs));
      CHECK_EQ(child.get_exit_code(), 42);
    }
  }
}

#endif  // VLINK_ENABLE_BASE_CONDITION

// NOLINTEND
