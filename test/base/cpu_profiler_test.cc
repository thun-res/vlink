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

#include "./base/cpu_profiler.h"

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <thread>

#include "../common_test.h"

TEST_SUITE("base-CpuProfiler") {
  TEST_CASE("profiler starts at zero and can be sampled repeatedly across restarts") {
    (void)CpuProfiler::is_global_enabled();
    CpuProfiler p;
    CHECK(p.get() == doctest::Approx(0.0));
    p.end();
    CHECK(p.restart() == doctest::Approx(0.0));

    for (int cycle = 0; cycle < 2; ++cycle) {
      for (int i = 0; i < 5; ++i) {
        p.begin();
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        p.end();
        CHECK_GE(p.get(), 0.0);
      }

      CHECK_GE(p.get(), 0.0);
      CHECK_GE(p.restart(), 0.0);
      CHECK(p.get() == doctest::Approx(0.0));
    }
  }

  TEST_CASE("utilisation stays within 0..200 percent range under full CPU load") {
    CpuProfiler p;

    auto start = std::chrono::steady_clock::now();
    p.begin();

    std::atomic<int> busy{0};

    while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(10)) {
      ++busy;
    }

    p.end();

    double usage = p.get();
    CHECK(usage >= 0.0);
    CHECK(usage <= 200.0);
  }

  TEST_CASE("idle work yields non-negative utilisation well below 100") {
    CpuProfiler p;

    for (int i = 0; i < 3; ++i) {
      p.begin();
      p.end();
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }

    double usage = p.get();
    CHECK(usage >= 0.0);
    CHECK(usage < 100.0);
  }
}

// NOLINTEND
