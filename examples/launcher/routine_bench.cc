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

#include <vlink/external/launcher_api.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <iostream>
#include <string>
#include <vector>

#ifdef VLINK_ENABLE_COROUTINE
enum class Load : uint8_t {
  kShared = 0,
  kBound = 1,
  kNamed = 2,
  kPost = 3,
  kPostAfterBind = 4,
  kMixed = 5,
  kSaturated = 6,
};

static const char* load_name(Load load) noexcept {
  switch (load) {
    case Load::kShared:
      return "shared";
    case Load::kBound:
      return "bound";
    case Load::kNamed:
      return "named";
    case Load::kPost:
      return "post";
    case Load::kPostAfterBind:
      return "post_after_bind";
    case Load::kMixed:
      return "mixed";
    case Load::kSaturated:
      return "saturated";
  }

  return "unknown";
}

static bool measure_burst(size_t count, vlink::LauncherScheduler::QueueType queue, Load load, uint32_t workers = 2U,
                          size_t senders = 1U) {
  using Clock = std::chrono::steady_clock;

  vlink::LauncherScheduler::Config cfg;
  cfg.mode = vlink::LauncherScheduler::Mode::kMulti;
  cfg.threads = workers;
  cfg.queue = queue;

  const bool post = load == Load::kPost || load == Load::kPostAfterBind;
  const bool mixed = load == Load::kMixed;
  const bool saturated = load == Load::kSaturated;

  std::vector<Clock::time_point> sent(count);
  std::vector<uint64_t> latency(count);
  std::vector<vlink::LauncherRoutine> tasks;
  std::atomic<size_t> finished{0U};
  std::promise<void> done;
  std::promise<void> entered;

  const auto record = [&sent, &latency, &finished, count, &done](size_t i) {
    const auto elapsed = Clock::now() - sent[i];
    latency[i] = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());

    if (++finished == count) {
      done.set_value();
    }
  };

  vlink::LauncherScheduler sched(cfg);

  if (!sched.start()) {
    return false;
  }

  const auto total = post ? 0U : count;
  const auto routines = mixed ? (total + 1U) / 2U : total;
  const auto batch_size = sched.loop().get_max_task_count() / 2U;
  tasks.reserve(routines);

  for (size_t i = 0U; i < routines; ++i) {
    const int worker = load == Load::kShared ? -1 : static_cast<int>(i % workers);
    const auto index = mixed ? 2U * i : i;
    auto task = sched.spawn_routine(
        load == Load::kNamed ? std::to_string(i) : std::string{},
        [index, &record](const vlink::LauncherRoutine::Context& self) -> vlink::Co::Task<void> {
          if (co_await self.wait()) {
            record(index);
          }
        },
        vlink::MessageLoop::kNormalPriority, saturated ? 1 : worker);

    if (task.state() == vlink::LauncherRoutine::State::kInvalid) {
      return false;
    }

    tasks.push_back(std::move(task));

    if ((tasks.size() == routines || tasks.size() % batch_size == 0U) && !sched.wait_for_idle(10000)) {
      return false;
    }
  }

  std::promise<void> release;

  if (load == Load::kPostAfterBind || saturated) {
    const auto busy = sched.spawn_routine(
        {},
        [&entered, saturated,
         gate = release.get_future()](const vlink::LauncherRoutine::Context&) -> vlink::Co::Task<void> {
          entered.set_value();

          if (saturated) {
            gate.wait();
          }

          co_return;
        },
        100, 0);

    if (busy.state() == vlink::LauncherRoutine::State::kInvalid ||
        entered.get_future().wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
      return false;
    }

    if (saturated) {
      const auto capacity = sched.loop().get_max_task_count();
      const auto work = [](const vlink::LauncherRoutine::Context&) -> vlink::Co::Task<void> { co_return; };

      size_t accepted = 0U;

      for (size_t i = 0U; i < capacity; ++i) {
        const auto task = sched.spawn_routine({}, work, 100, 0);

        if (task.state() != vlink::LauncherRoutine::State::kInvalid) {
          ++accepted;
        }
      }

      if (accepted == 0U || accepted >= capacity || sched.stats().worker_pending != accepted + 1U) {
        return false;
      }
    }
  }

  const auto send = [count, senders, &sent, post, mixed, &sched, &record, &tasks](size_t offset) {
    for (size_t i = offset; i < count; i += senders) {
      const bool shared = post || (mixed && i % 2U != 0U);
      const auto index = mixed ? i / 2U : i;
      sent[i] = Clock::now();
      const bool accepted = shared ? sched.post([&record, i]() { record(i); }) : tasks[index].notify();

      if (!accepted) {
        return false;
      }
    }

    return true;
  };

  std::vector<std::future<bool>> producers;
  producers.reserve(senders - 1U);
  std::promise<void> start_gate;
  const auto gate = start_gate.get_future().share();

  for (size_t i = 1U; i < senders; ++i) {
    producers.push_back(std::async(std::launch::async, [i, &send, gate]() {
      gate.get();
      return send(i);
    }));
  }

  const auto start = Clock::now();
  start_gate.set_value();
  bool accepted = send(0U);

  for (auto& producer : producers) {
    accepted = producer.get() && accepted;
  }

  const bool completed = accepted && done.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready;
  const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
  release.set_value();

  if (!completed) {
    return false;
  }

  sched.stop();
  std::sort(latency.begin(), latency.end());

  const auto percentile = [&latency, count](size_t permille) {
    return latency[(count * permille + 999U) / 1000U - 1U] / 1000.0;
  };

  std::cout << "queue=" << (queue == vlink::MessageLoop::kPriorityType ? "priority" : "fifo") << " workers=" << workers
            << " load=" << load_name(load) << " senders=" << senders << " samples=" << count
            << " wakes_per_s=" << static_cast<uint64_t>(count / elapsed) << " p50_us=" << percentile(500U)
            << " p99_us=" << percentile(990U) << " p999_us=" << percentile(999U)
            << " max_us=" << latency.back() / 1000.0 << '\n';

  return true;
}
#endif

int main() {
#ifdef VLINK_ENABLE_COROUTINE
  for (const auto count : {1000U, 10000U}) {
    for (const auto queue : {vlink::MessageLoop::kNormalType, vlink::MessageLoop::kPriorityType}) {
      if (!measure_burst(count, queue, Load::kShared) || !measure_burst(count, queue, Load::kBound) ||
          !measure_burst(count, queue, Load::kNamed)) {
        std::cerr << "Failed to dispatch all routine wakeups.\n";
        return 1;
      }
    }
  }

  for (const auto workers : {2U, 4U, 8U, 16U}) {
    for (const auto load : {Load::kPost, Load::kPostAfterBind, Load::kMixed, Load::kNamed}) {
      if (!measure_burst(8000U, vlink::MessageLoop::kNormalType, load, workers, 4U)) {
        std::cerr << "Failed to complete the concurrent burst.\n";
        return 1;
      }
    }
  }

  return measure_burst(1000U, vlink::MessageLoop::kPriorityType, Load::kSaturated) ? 0 : 1;
#else
  std::cerr << "This example requires C++20 coroutine support.\n";
  return 1;
#endif
}
