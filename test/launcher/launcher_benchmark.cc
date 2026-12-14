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

#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <future>
#include <nlohmann/json.hpp>
#include <numeric>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "vlink/base/cpu_profiler.h"
#include "vlink/base/elapsed_timer.h"
#include "vlink/base/terminal_stream.h"
#include "vlink/base/uuid.h"
#include "vlink/external/launcher_api.h"
#include "vlink/publisher.h"

using namespace vlink;
using namespace std::chrono_literals;
using nlohmann::json;
using Mode = LauncherScheduler::Mode;
using Samples = std::vector<uint64_t>;

static uint64_t now_ns() { return ElapsedTimer::get_cpu_timestamp(ElapsedTimer::kNano, false); }

static json summary(Samples& ns) {
  REQUIRE_FALSE(ns.empty());
  std::sort(ns.begin(), ns.end());
  const auto percentile = [&ns](size_t p) { return ns[(ns.size() * p + 99U) / 100U - 1U] / 1000.0; };
  return {{"n", ns.size()},
          {"p50_us", percentile(50)},
          {"p95_us", percentile(95)},
          {"p99_us", percentile(99)},
          {"max_us", ns.back() / 1000.0},
          {"mean_us", std::accumulate(ns.begin(), ns.end(), 0.0) / ns.size() / 1000.0}};
}

static void emit(const json& result) { VLINK_TERM_OUT << result.dump() << "\n" << TerminalStream::flush_manip; }

static constexpr size_t kWarmup = 64U;

#ifdef VLINK_ENABLE_COROUTINE
static Co::Task<void> drive_frames(LauncherScheduler& sched, Samples& frames, Samples& tail, const uint64_t& last,
                                   CpuProfiler& profiler) {
  for (size_t i = 0; i < kWarmup + frames.size(); ++i) {
    if (i == kWarmup) {
      profiler.begin();
    }
    const auto start = now_ns();
    if (!co_await sched.co_step()) {
      co_return;
    }
    const auto end = now_ns();
    if (i >= kWarmup) {
      frames[i - kWarmup] = end - start;
      tail[i - kWarmup] = end - last;
    }
  }
}
#endif

static uint64_t measure_graph(Mode mode, uint32_t workers, size_t width, uint32_t iterations, bool coroutine,
                              bool chain = false) {
  LauncherScheduler::Config cfg;
  cfg.mode = mode;
  cfg.threads = workers;
  const size_t frame_count = iterations == 0U ? 10000U : 1000U;
  Samples frames(frame_count);
  Samples tail(frame_count);
  std::vector<uint64_t> values(width);
  uint64_t last = 0U;
  uint64_t checksum = 0U;
  LauncherScheduler sched(cfg);
  std::vector<std::string> deps;

  for (size_t i = 0; i < width; ++i) {
    const auto name = "worker" + std::to_string(i);
    values[i] = i + 1U;
    REQUIRE(sched.add_task(
        name,
        [i, iterations, &values]() {
          uint64_t x = values[i];
          for (uint32_t j = 0; j < iterations; ++j) {
            x ^= x << 13U;
            x ^= x >> 7U;
            x ^= x << 17U;
          }
          values[i] = x;
        },
        chain ? std::exchange(deps, {}) : std::vector<std::string>{}));
    deps.push_back(name);
  }

  REQUIRE(sched.add_task(
      "join",
      [&values, &last, &checksum]() {
        checksum += std::accumulate(values.begin(), values.end(), uint64_t{0});
        last = now_ns();
      },
      std::move(deps)));
  REQUIRE(sched.start());

  CpuProfiler profiler;

  if (coroutine) {
#ifdef VLINK_ENABLE_COROUTINE
    std::promise<std::exception_ptr> completion;
    auto done = completion.get_future();
    REQUIRE(sched.co_spawn(drive_frames(sched, frames, tail, last, profiler),
                           [completion = std::move(completion)](std::exception_ptr error) mutable {
                             completion.set_value(std::move(error));
                           }));
    REQUIRE(done.wait_for(30s) == std::future_status::ready);
    REQUIRE_FALSE(done.get());
#endif
  } else {
    for (size_t i = 0; i < kWarmup + frame_count; ++i) {
      if (i == kWarmup) {
        profiler.begin();
      }
      const auto start = now_ns();
      const bool ok = sched.step();
      const auto end = now_ns();
      if (!ok) {
        break;
      }
      if (i >= kWarmup) {
        frames[i - kWarmup] = end - start;
        tail[i - kWarmup] = end - last;
      }
    }
  }

  profiler.end();
  const double cpu_percent = profiler.get();
  sched.stop();
  REQUIRE(sched.step_count() == kWarmup + frame_count);
  const auto stats = sched.task_stats();
  REQUIRE(stats.size() == width + 1U);
  for (const auto& task : stats) {
    REQUIRE(task.runs == kWarmup + frame_count);
    REQUIRE(task.failures == 0U);
  }
  emit({{"case", coroutine ? "co_step" : "step"},
        {"mode", mode == Mode::kMulti ? "multi" : "deterministic"},
        {"workers", workers},
        {"nodes", width + 1U},
        {"chain", chain},
        {"iterations", iterations},
        {"checksum", checksum},
        {"process_cpu_percent", cpu_percent},
        {"frame", summary(frames)},
        {"after_join", summary(tail)}});
  return checksum;
}

TEST_SUITE("launcher-performance") {
  TEST_CASE("synchronous fan out and join") {
    for (const size_t width : {1U, 16U, 128U}) {
      const auto expected = measure_graph(Mode::kDeterministic, 1U, width, 0U, false);
      CHECK(measure_graph(Mode::kMulti, 4U, width, 0U, false) == expected);
    }
  }

  TEST_CASE("four branches with fixed work per frame") {
    for (const uint32_t iterations : {0U, 4096U, 32768U}) {
      const auto expected = measure_graph(Mode::kDeterministic, 1U, 4U, iterations, false);
      for (const uint32_t workers : {1U, 2U, 4U}) {
        CHECK(measure_graph(Mode::kMulti, workers, 4U, iterations, false) == expected);
      }
      CHECK(measure_graph(Mode::kMulti, 4U, 4U, iterations, false, true) == expected);
#ifdef VLINK_ENABLE_COROUTINE
      for (const uint32_t workers : {1U, 4U}) {
        CHECK(measure_graph(Mode::kMulti, workers, 4U, iterations, true) == expected);
      }
#endif
    }
  }

  TEST_CASE("periodic dispatch under an overloaded tick budget") {
    for (const auto work : {0ms, 5ms}) {
      LauncherScheduler::Config cfg;
      cfg.mode = Mode::kDeterministic;
      cfg.tick_ms = 2U;
      Samples times(501U);
      size_t count = 0U;
      std::promise<uint64_t> complete;
      LauncherScheduler sched(cfg);
      REQUIRE(sched.add_task("sample", [&times, &count, &complete, &sched, work]() {
        if (count < times.size()) {
          times[count++] = now_ns();
          if (count == times.size()) {
            complete.set_value(sched.stats().overruns);
          } else if (work.count() != 0) {
            std::this_thread::sleep_for(work);
          }
        }
      }));
      auto done = complete.get_future();
      REQUIRE(sched.start());
      const auto result = done.wait_for(15s);
      sched.stop();
      REQUIRE(result == std::future_status::ready);
      REQUIRE(count == times.size());
      const auto hz = 1.0e9 * (count - 1U) / (times.back() - times.front());
      std::adjacent_difference(times.begin(), times.end(), times.begin());
      times.erase(times.begin());
      emit({{"case", "tick"},
            {"period_ms", cfg.tick_ms},
            {"sleep_ms", work.count()},
            {"interval", summary(times)},
            {"hz", hz},
            {"overruns", done.get()}});
    }
  }

  TEST_CASE("timer bursts") {
    using Backend = LauncherScheduler::TimerBackend;
    for (const auto backend : {Backend::kEvent, Backend::kWheel}) {
      for (const uint32_t tick : {1U, 10U}) {
        if (backend == Backend::kEvent && tick != 1U) {
          continue;
        }

        LauncherScheduler::Config cfg;
        cfg.wheel_tick_ms = tick;
        LauncherScheduler sched(cfg);
        REQUIRE(sched.start());
        Samples elapsed;
        for (size_t round = 0; round < 21U; ++round) {
          Samples burst(64U);
          size_t received = 0U;
          std::promise<void> complete;
          auto done = complete.get_future();
          for (size_t i = 0; i < burst.size(); ++i) {
            const auto start = now_ns();
            const auto id = sched.post_delayed(
                20U,
                [&burst, &received, &complete, start, i]() {
                  burst[i] = now_ns() - start;
                  if (++received == burst.size()) {
                    complete.set_value();
                  }
                },
                MessageLoop::kNormalPriority, backend);
            if (id <= 0) {
              sched.stop();
              FAIL("Timer rejected");
            }
          }
          if (done.wait_for(2s) != std::future_status::ready || !sched.wait_for_idle(2000)) {
            sched.stop();
            FAIL("Timer burst did not drain");
          }
          REQUIRE(received == burst.size());
          REQUIRE(std::count(burst.begin(), burst.end(), 0U) == 0);
          if (round != 0U) {
            elapsed.insert(elapsed.end(), burst.begin(), burst.end());
          }
        }
        sched.stop();
        emit({{"case", "timer"},
              {"backend", backend == Backend::kEvent ? "event" : "wheel"},
              {"wheel_tick_ms", backend == Backend::kEvent ? 0U : tick},
              {"delay_ms", 20},
              {"elapsed", summary(elapsed)}});
      }
    }
  }

  TEST_CASE("single producer task submission bursts") {
    for (const auto queue : {MessageLoop::kNormalType, MessageLoop::kPriorityType, MessageLoop::kLockfreeType}) {
      LauncherScheduler::Config cfg;
      cfg.queue = queue;
      Samples delay;
      delay.reserve(25600U);
      LauncherScheduler sched(cfg);
      REQUIRE(sched.start());
      const auto batch = [&sched, &delay]() {
        for (size_t i = 0; i < 256U; ++i) {
          const auto start = now_ns();
          if (!sched.post([&delay, start]() { delay.push_back(now_ns() - start); })) {
            return false;
          }
        }
        return sched.wait_for_idle(2000);
      };
      REQUIRE(batch());
      delay.clear();
      const auto start = now_ns();
      size_t rounds = 0U;
      while (rounds < 100U && batch()) {
        ++rounds;
      }
      const auto elapsed = now_ns() - start;
      sched.stop();
      REQUIRE(rounds == 100U);
      REQUIRE(delay.size() == 25600U);
      const auto* name = queue == MessageLoop::kNormalType     ? "normal"
                         : queue == MessageLoop::kPriorityType ? "priority"
                                                               : "lockfree";
      emit({{"case", "post"},
            {"queue", name},
            {"dispatch", summary(delay)},
            {"tasks_per_s", 1.0e9 * delay.size() / elapsed}});
    }
  }

  TEST_CASE("two channel fusion under backpressure") {
    class Sink final : public LauncherComponent<Bytes, uint64_t> {
     public:
      Sink(const std::string& base, bool latest, size_t bytes)
          : LauncherComponent({base + "/data#direct", base + "/aux#direct"}, MessageLoop::kNoPriority, latest, 17U),
            size(bytes) {}

      void on_proc(LauncherContext&, const Bytes& data, const uint64_t& aux) override {
        uint64_t header[2];
        if (data.size() != size || size < sizeof(header)) {
          valid = false;
          return;
        }
        std::memcpy(header, data.data(), sizeof(header));
        delay.push_back(now_ns() - header[0]);
        if (last == 0U) {
          first = aux;
        }
        valid = valid && header[1] == aux && aux > last;
        last = aux;
      }

      Samples delay;
      size_t size{0U};
      uint64_t first{0U};
      uint64_t last{0U};
      bool valid{true};
    };

    for (const size_t bytes : {64U, 4096U, 1048576U}) {
      for (const bool latest : {false, true}) {
        const size_t n = bytes < 1048576U ? 50000U : 512U;
        const std::string base = "intra://bench_" + Uuid::random_hex(6);
        LauncherScheduler sched;
        LauncherContext ctx(sched, {});
        Sink sink(base, latest, bytes);
        sink.delay.reserve(n);
        REQUIRE(sched.start());
        REQUIRE(sink.on_init(ctx));
        REQUIRE(sink.on_start(ctx));
        Publisher<Bytes> data(base + "/data#direct");
        Publisher<uint64_t> aux(base + "/aux#direct");
        REQUIRE(data.has_inited());
        REQUIRE(aux.has_inited());
        REQUIRE(data.get_transport_type() == TransportType::kIntra);
        REQUIRE(aux.get_transport_type() == TransportType::kIntra);
        auto payload = Bytes::create(bytes);
        REQUIRE(payload.size() == bytes);
        std::memset(payload.data(), 0, bytes);
        const auto send = [&payload, &aux, &data](uint64_t id) {
          const uint64_t header[]{now_ns(), id};
          std::memcpy(payload.data(), header, sizeof(header));
          return aux.publish(id) && data.publish(payload);
        };

        std::promise<void> gate;
        REQUIRE(sched.post([wait = gate.get_future()]() { wait.wait(); }));
        bool accepted = data.publish(payload);
        for (size_t i = 1; i <= 100U; ++i) {
          accepted = accepted && send(i);
        }
        gate.set_value();
        if (!sched.wait_for_idle(5000)) {
          sched.stop();
          FAIL("Fusion warm-up did not drain");
        }
        const auto kept = sink.processed_count();
        const auto evicted = sink.dropped_count();
        const bool snapshots = sink.valid && sink.first == (latest ? 100U : 84U) && sink.last == 100U;
        sink.delay.clear();

        const auto start = now_ns();
        size_t sent = 0U;
        while (sent < n && send(sent + 101U)) {
          ++sent;
        }
        const auto submitted = now_ns();
        const bool drained = sched.wait_for_idle(5000);
        const auto end = now_ns();
        sink.on_stop(ctx);
        sched.stop();
        REQUIRE(accepted);
        REQUIRE(snapshots);
        REQUIRE(kept == (latest ? 1U : 17U));
        REQUIRE(kept + evicted == 100U);
        REQUIRE(drained);
        REQUIRE(sent == n);
        REQUIRE(sink.valid);
        REQUIRE(sink.last == 100U + n);
        const auto processed = sink.processed_count() - kept;
        const auto dropped = sink.dropped_count() - evicted;
        REQUIRE(processed == sink.delay.size());
        REQUIRE(processed + dropped == sent);
        emit({{"case", "fusion"},
              {"bytes", bytes},
              {"latest", latest},
              {"sent", sent},
              {"processed", processed},
              {"dropped", dropped},
              {"latency", summary(sink.delay)},
              {"sent_per_s", 1.0e9 * sent / (submitted - start)},
              {"processed_per_s", 1.0e9 * processed / (end - start)}});
      }
    }
  }
}

// NOLINTEND
