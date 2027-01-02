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

#include "./base/deadline_timer.h"

#include <doctest/doctest.h>

#include <limits>
#include <thread>

#include "../common_test.h"
#include "./base/elapsed_timer.h"

TEST_SUITE("base-DeadlineTimer") {
  TEST_CASE("relative deadlines can be renewed and cleared") {
    DeadlineTimer t;
    CHECK_FALSE(t.is_valid());
    CHECK_EQ(t.deadline(), 0U);
    CHECK_FALSE(t.has_expired());
    CHECK_EQ(t.get_accuracy(), ElapsedTimer::kMilli);

    t.set_deadline(10000);
    CHECK(t.is_valid());
    CHECK_GT(t.remaining_time(), 0);
    const auto first = t.deadline();
    std::this_thread::sleep_for(10ms);
    t.set_deadline(10000);
    CHECK_GT(t.deadline(), first);

    t.set_deadline(0);
    CHECK_FALSE(t.is_valid());
    CHECK_FALSE(t.has_expired());
  }

  TEST_CASE("interval construction preserves the selected time unit") {
    for (auto accuracy : {ElapsedTimer::kMilli, ElapsedTimer::kMicro, ElapsedTimer::kNano}) {
      DeadlineTimer t(100000000, accuracy);
      CHECK(t.is_valid());
      CHECK_FALSE(t.has_expired());
      CHECK_EQ(t.get_accuracy(), accuracy);
      CHECK_GT(t.deadline(), 0U);
      CHECK_GT(t.remaining_time(), 0);
    }
  }

  TEST_CASE("remaining_time saturates without changing a far future absolute deadline") {
    DeadlineTimer t;
    t.set_deadline_abs(std::numeric_limits<uint64_t>::max());
    CHECK_EQ(t.deadline(), std::numeric_limits<uint64_t>::max());
    CHECK_FALSE(t.has_expired());
    CHECK_EQ(t.remaining_time(), std::numeric_limits<int64_t>::max());
  }

  TEST_CASE("set_deadline_abs with a future timestamp yields unexpired timer") {
    DeadlineTimer t;
    uint64_t abs = ElapsedTimer::get_cpu_timestamp() + 5000;
    t.set_deadline_abs(abs);

    CHECK(t.is_valid());
    CHECK_EQ(t.deadline(), abs);
    CHECK_FALSE(t.has_expired());

    uint64_t past = ElapsedTimer::get_cpu_timestamp() - 1U;
    t.set_deadline_abs(past);

    CHECK(t.has_expired());
  }

  TEST_CASE("reset invalidates a previously set timer") {
    DeadlineTimer t(500);
    CHECK(t.is_valid());

    t.reset();
    CHECK_FALSE(t.is_valid());
    CHECK_EQ(t.deadline(), 0U);
    t.set_deadline(200);

    CHECK(t.is_valid());
  }

  TEST_CASE("timer expires after sleeping longer than the deadline") {
    DeadlineTimer t(50);
    std::this_thread::sleep_for(100ms);

    CHECK(t.has_expired());
    CHECK_LE(t.remaining_time(), 0);
  }

  TEST_CASE("remaining_time decreases over time") {
    DeadlineTimer t(2000);
    int64_t r1 = t.remaining_time();

    std::this_thread::sleep_for(20ms);
    int64_t r2 = t.remaining_time();

    CHECK(r2 < r1);
  }

  TEST_CASE("copy and move preserve the deadline") {
    DeadlineTimer orig(1000);
    const auto deadline = orig.deadline();
    DeadlineTimer copy(orig);
    DeadlineTimer moved(std::move(orig));
    DeadlineTimer assigned;
    assigned = copy;

    for (const auto* timer : {&copy, &moved, &assigned}) {
      CHECK(timer->is_valid());
      CHECK_EQ(timer->deadline(), deadline);
    }

    DeadlineTimer target;
    target = std::move(assigned);
    CHECK(target.is_valid());
    CHECK_EQ(target.deadline(), deadline);
  }
}

// NOLINTEND
