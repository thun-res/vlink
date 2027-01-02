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

#include "./base/elapsed_timer.h"

#include <doctest/doctest.h>

#include <atomic>
#include <thread>
#include <vector>

#include "../common_test.h"

static void busy_wait_ms(int ms) {
  auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);

  while (std::chrono::steady_clock::now() < end) {
  }
}

static void busy_wait_for_cpu_active_tick() {
  auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);

  while (ElapsedTimer::get_cpu_active_time(ElapsedTimer::kMilli) == 0U && std::chrono::steady_clock::now() < end) {
  }
}

TEST_SUITE("base-ElapsedTimer") {
  TEST_CASE("concurrent restart never reports an active timer as inactive") {
    ElapsedTimer timer(ElapsedTimer::kNano);
    timer.start();
    std::atomic<bool> ready{false};
    std::atomic<bool> negative{false};
    std::vector<std::thread> threads;

    for (int i = 0; i < 4; ++i) {
      threads.emplace_back([&] {
        while (!ready.load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
        for (int j = 0; j < 10000; ++j) {
          if (timer.restart() < 0) {
            negative.store(true, std::memory_order_relaxed);
          }
        }
      });
    }

    ready.store(true, std::memory_order_release);
    for (auto& thread : threads) {
      thread.join();
    }

    CHECK_FALSE(negative.load(std::memory_order_relaxed));
    CHECK(timer.is_active());
  }

  TEST_CASE("system and CPU timestamps increase across accuracies and readings") {
    const auto sys = ElapsedTimer::get_sys_timestamp(ElapsedTimer::kMilli);
    CHECK_GT(sys, 0U);
    CHECK_GT(ElapsedTimer::get_sys_timestamp(ElapsedTimer::kMicro), 0U);
    CHECK_GT(ElapsedTimer::get_sys_timestamp(ElapsedTimer::kNano), 0U);
    CHECK_GT(ElapsedTimer::get_sys_timestamp(ElapsedTimer::kMilli, false), 0U);

    uint64_t ms = ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMilli);
    uint64_t us = ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMicro);
    uint64_t ns = ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kNano);
    CHECK_GT(ms, 0U);
    CHECK_GE(us, ms);
    CHECK_GE(ns, us);
    CHECK_GT(ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMilli, false), 0U);

    busy_wait_ms(5);
    CHECK_GE(ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kMicro), us);
    CHECK_GE(ElapsedTimer::get_sys_timestamp(ElapsedTimer::kMilli), sys);
  }

  TEST_CASE("get_cpu_active_time returns valid value for all accuracies") {
    busy_wait_for_cpu_active_tick();
    uint64_t ms = ElapsedTimer::get_cpu_active_time(ElapsedTimer::kMilli);
    uint64_t us = ElapsedTimer::get_cpu_active_time(ElapsedTimer::kMicro);
    uint64_t ns = ElapsedTimer::get_cpu_active_time(ElapsedTimer::kNano);

#ifdef _WIN32
    CHECK(us >= ms);
    CHECK(ns >= us);
#else
    CHECK(ms > 0U);
    CHECK(us > 0U);
    CHECK(ns > 0U);
#endif
  }

  TEST_CASE("default constructor yields inactive timer with kCpuTimestamp and kMilli") {
    ElapsedTimer t;
    CHECK_FALSE(t.is_active());
    CHECK_EQ(t.get(), -1);
    CHECK_EQ(t.get_method(), ElapsedTimer::kCpuTimestamp);
    CHECK_EQ(t.get_accuracy(), ElapsedTimer::kMilli);
  }

  TEST_CASE("constructor(Method) sets method and uses default kMilli accuracy") {
    ElapsedTimer t(ElapsedTimer::kCpuActiveTime);
    CHECK_EQ(t.get_method(), ElapsedTimer::kCpuActiveTime);
    CHECK_EQ(t.get_accuracy(), ElapsedTimer::kMilli);
    CHECK_FALSE(t.is_active());
  }

  TEST_CASE("accuracy constructor uses CPU timestamps") {
    for (auto accuracy : {ElapsedTimer::kMilli, ElapsedTimer::kMicro, ElapsedTimer::kNano}) {
      ElapsedTimer timer(accuracy);
      CHECK_EQ(timer.get_accuracy(), accuracy);
      CHECK_EQ(timer.get_method(), ElapsedTimer::kCpuTimestamp);
      CHECK_FALSE(timer.is_active());
    }
  }

  TEST_CASE("constructor(Method, Accuracy) sets both fields") {
    ElapsedTimer t(ElapsedTimer::kCpuActiveTime, ElapsedTimer::kNano);
    CHECK_EQ(t.get_method(), ElapsedTimer::kCpuActiveTime);
    CHECK_EQ(t.get_accuracy(), ElapsedTimer::kNano);
    CHECK_FALSE(t.is_active());
  }

  TEST_CASE("start is idempotent and stop clears the active interval") {
    ElapsedTimer t;
    t.start();
    const auto first = t.get();
    CHECK_GE(first, 0);
    t.start();
    CHECK(t.is_active());
    CHECK_GE(t.get(), first);

    t.stop();
    CHECK_FALSE(t.is_active());
    CHECK_EQ(t.get(), -1);
    t.start();
    CHECK(t.is_active());
    CHECK_GE(t.get(), 0);
  }

  TEST_CASE("crossing a millisecond boundary only counts whole elapsed milliseconds") {
    ElapsedTimer timer;
    const auto start = std::chrono::steady_clock::now();
    timer.start();

    const auto boundary = std::chrono::floor<std::chrono::milliseconds>(start) + 1ms;
    while (std::chrono::steady_clock::now() < boundary) {
      std::this_thread::yield();
    }

    const auto elapsed = timer.get();
    const auto restarted = timer.restart();
    const auto interval = std::chrono::steady_clock::now() - start;
    CHECK(std::chrono::milliseconds(elapsed) <= interval);
    CHECK(std::chrono::milliseconds(restarted) <= interval);
  }

  TEST_CASE("elapsed milliseconds and microseconds track the same interval") {
    ElapsedTimer ms(ElapsedTimer::kMilli);
    ElapsedTimer us(ElapsedTimer::kCpuTimestamp, ElapsedTimer::kMicro);
    ms.start();
    us.start();
    const auto first = ms.get();
    std::this_thread::sleep_for(20ms);
    CHECK_GE(ms.get(), first);
    CHECK_GE(ms.get(), 10);
    CHECK_GE(us.get(), 5000);
    ms.stop();
    CHECK_EQ(ms.get(), -1);
  }

  TEST_CASE("restart returns elapsed time and resets the timer") {
    ElapsedTimer t(ElapsedTimer::kCpuTimestamp, ElapsedTimer::kMilli);
    t.start();
    std::this_thread::sleep_for(10ms);

    int64_t elapsed = t.restart();

    CHECK(elapsed >= 0);
    CHECK(t.is_active());
    CHECK(t.get() >= 0);
  }

  TEST_CASE("restart without prior start activates the timer") {
    ElapsedTimer t;
    (void)t.restart();

    CHECK(t.is_active());
  }

  TEST_CASE("kCpuActiveTime method start and get work") {
    ElapsedTimer t(ElapsedTimer::kCpuActiveTime, ElapsedTimer::kMilli);
    t.start();
    CHECK(t.is_active());

    busy_wait_ms(10);

    CHECK(t.get() >= 0);
  }

  TEST_CASE("copy and move preserve elapsed timer configuration and state") {
    ElapsedTimer original(ElapsedTimer::kCpuTimestamp, ElapsedTimer::kMicro);
    original.start();
    ElapsedTimer copy(original);
    ElapsedTimer moved(std::move(original));
    for (const auto* timer : {&copy, &moved}) {
      CHECK_EQ(timer->get_method(), ElapsedTimer::kCpuTimestamp);
      CHECK_EQ(timer->get_accuracy(), ElapsedTimer::kMicro);
      CHECK(timer->is_active());
    }

    ElapsedTimer src(ElapsedTimer::kCpuActiveTime, ElapsedTimer::kNano);
    copy = src;
    CHECK_EQ(copy.get_method(), ElapsedTimer::kCpuActiveTime);
    CHECK_EQ(copy.get_accuracy(), ElapsedTimer::kNano);
    CHECK_FALSE(copy.is_active());
  }

  TEST_CASE("kNano accuracy gives larger raw values than kMilli for same interval") {
    ElapsedTimer t_ms(ElapsedTimer::kCpuTimestamp, ElapsedTimer::kMilli);
    ElapsedTimer t_ns(ElapsedTimer::kCpuTimestamp, ElapsedTimer::kNano);

    t_ms.start();
    t_ns.start();
    busy_wait_ms(5);

    int64_t elapsed_ms = t_ms.get();
    int64_t elapsed_ns = t_ns.get();

    CHECK(elapsed_ms >= 0);
    CHECK(elapsed_ns >= 0);
    CHECK(elapsed_ns > elapsed_ms);
  }
}

// NOLINTEND
