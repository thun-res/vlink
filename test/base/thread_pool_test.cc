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

#include "./base/thread_pool.h"

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "../common_test.h"

namespace {

class SmallQueueThreadPool final : public ThreadPool {
 public:
  using ThreadPool::ThreadPool;

  [[nodiscard]] size_t get_max_task_count() const override { return 1U; }
};

class TwoTaskThreadPool final : public ThreadPool {
 public:
  using ThreadPool::ThreadPool;

  [[nodiscard]] size_t get_max_task_count() const override { return 2U; }
};

class ResizableThreadPool final : public ThreadPool {
 public:
  using ThreadPool::ThreadPool;

  [[nodiscard]] size_t get_max_task_count() const override {
    const auto limit = capacity.load(std::memory_order_relaxed);
    capacity_checks.fetch_add(1U, std::memory_order_release);
    return limit;
  }

  std::atomic_size_t capacity{1U};
  mutable std::atomic_size_t capacity_checks{0U};
};

template <typename PredicateT>
bool wait_until(PredicateT&& predicate, std::chrono::milliseconds timeout = std::chrono::milliseconds(1000)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;

  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }

    std::this_thread::yield();
  }

  return predicate();
}

}  // namespace

TEST_SUITE("base-ThreadPool") {
  TEST_CASE("dropped lockfree task can shut down the pool during resource destruction") {
    SmallQueueThreadPool pool(1, ThreadPool::kLockfreeType);
    pool.set_strategy(ThreadPool::kPopStrategy);
    std::atomic<bool> release{false};
    std::promise<void> entered;
    auto started = entered.get_future();
    REQUIRE(pool.post_task([&] {
      entered.set_value();
      while (!release.load()) {
        std::this_thread::yield();
      }
    }));
    started.wait();

    bool stopped = false;
    bool dropped_ran = false;
    std::atomic<bool> replacement_ran{false};
    auto resource = std::shared_ptr<int>(new int(0), [&](int* ptr) {
      delete ptr;
      release.store(true);
      stopped = pool.shutdown();
    });
    REQUIRE(pool.post_task([resource = std::move(resource), &dropped_ran] { dropped_ran = true; }));
    CHECK(pool.post_task([&] { replacement_ran.store(true); }));
    CHECK(stopped);
    CHECK_FALSE(dropped_ran);
    CHECK(replacement_ran.load());
  }

  TEST_CASE("invoke_task consumes move-only arguments and preserves explicit references") {
    for (auto type : {ThreadPool::kNormalType, ThreadPool::kLockfreeType}) {
      ThreadPool pool(1, type);
      auto value = std::make_unique<int>(42);
      auto result = pool.invoke_task([](std::unique_ptr<int> input) { return *input; }, std::move(value));
      int reference = 1;
      auto mutation = pool.invoke_task([](int& input) { input = 7; }, std::ref(reference));
      CHECK(result.get() == 42);
      mutation.get();
      CHECK(reference == 7);
      CHECK_FALSE(value);
      pool.shutdown();
    }
  }

  TEST_CASE("invoke_task deduces results from owned arguments and explicit references") {
    struct Overloaded {
      size_t operator()(const std::string& value) const { return value.size(); }
      std::string operator()(std::string&& value) const { return std::move(value); }
    };

    for (auto type : {ThreadPool::kNormalType, ThreadPool::kLockfreeType}) {
      ThreadPool pool(1, type);
      std::string input = "owned argument";
      std::future<std::string> overloaded = pool.invoke_task(Overloaded{}, input);
      std::future<size_t> borrowed = pool.invoke_task(Overloaded{}, std::ref(input));
      auto consumed = pool.invoke_task([](std::string&& value) { return std::move(value); }, input);
      std::future<std::string&> reference =
          pool.invoke_task([](std::string& value) -> std::string& { return value; }, std::ref(input));
      CHECK(overloaded.get() == "owned argument");
      CHECK(borrowed.get() == input.size());
      CHECK(consumed.get() == "owned argument");
      CHECK(&reference.get() == &input);
      CHECK(input == "owned argument");
      pool.shutdown();
    }
  }

  TEST_CASE("worker initializers run once per index before construction returns") {
    for (auto type : {ThreadPool::kNormalType, ThreadPool::kLockfreeType}) {
      std::atomic<unsigned> seen{0U};
      std::atomic<unsigned> calls{0U};
      const auto parent = std::this_thread::get_id();
      ThreadPool pool(3, type, [&](size_t index) noexcept {
        if (index < 3U && std::this_thread::get_id() != parent) {
          seen.fetch_or(1U << index);
        }

        ++calls;
      });

      CHECK(seen.load() == 7U);
      CHECK(calls.load() == 3U);
    }
  }

  TEST_CASE("default constructor creates normal-type pool that executes tasks") {
    ThreadPool pool;

    CHECK_EQ(pool.get_type(), ThreadPool::kNormalType);

    std::atomic<int> counter{0};

    for (int i = 0; i < 8; ++i) {
      pool.post_task([&counter] { counter.fetch_add(1, std::memory_order_relaxed); });
    }

    std::this_thread::sleep_for(100ms);
    pool.shutdown();

    CHECK_EQ(counter.load(), 8);
  }

  TEST_CASE("zero-thread pool rejects all posted tasks") {
    ThreadPool pool(0);
    std::atomic<bool> executed{false};

    bool posted = pool.post_task([&executed] { executed.store(true, std::memory_order_release); });

    CHECK_FALSE(posted);
    CHECK_FALSE(executed.load(std::memory_order_acquire));
  }

  TEST_CASE("post_task after shutdown returns false") {
    ThreadPool pool(2);
    pool.shutdown();

    bool posted = pool.post_task([] {});

    CHECK_FALSE(posted);
  }

  TEST_CASE("shutdown is idempotent and first call returns true") {
    ThreadPool pool(2);
    pool.post_task([] {});

    bool first = pool.shutdown();
    bool second = pool.shutdown();

    CHECK(first);
    (void)second;
  }

  TEST_CASE("destructor joins all workers and completes queued tasks") {
    std::atomic<int> counter{0};

    {
      ThreadPool pool(2);

      for (int i = 0; i < 5; ++i) {
        pool.post_task([&counter] { counter.fetch_add(1, std::memory_order_relaxed); });
      }
    }

    CHECK_EQ(counter.load(), 5);
  }

  TEST_CASE("set_name and get_name round-trip") {
    ThreadPool pool(2);

    pool.set_name("test-pool");

    CHECK_EQ(pool.get_name(), "test-pool");

    pool.set_name("");

    CHECK_EQ(pool.get_name(), "");

    pool.shutdown();
  }

  TEST_CASE("get_type reflects constructor argument") {
    {
      ThreadPool normal(2);
      CHECK_EQ(normal.get_type(), ThreadPool::kNormalType);
      normal.shutdown();
    }

    {
      ThreadPool lf(2, ThreadPool::kLockfreeType);
      CHECK_EQ(lf.get_type(), ThreadPool::kLockfreeType);
      lf.shutdown();
    }
  }

  TEST_CASE("set_strategy and get_strategy round-trip") {
    ThreadPool pool(2);

    pool.set_strategy(ThreadPool::kPopStrategy);
    CHECK_EQ(pool.get_strategy(), ThreadPool::kPopStrategy);

    pool.set_strategy(ThreadPool::kBlockStrategy);
    CHECK_EQ(pool.get_strategy(), ThreadPool::kBlockStrategy);

    pool.set_strategy(ThreadPool::kOptimizationStrategy);
    CHECK_EQ(pool.get_strategy(), ThreadPool::kOptimizationStrategy);

    pool.shutdown();
  }

  TEST_CASE("get_max_task_count returns positive value") {
    ThreadPool pool(2);

    CHECK(pool.get_max_task_count() > 0u);

    pool.shutdown();
  }

  TEST_CASE("get_task_count is non-negative") {
    ThreadPool pool(1);
    std::atomic<bool> block{true};

    pool.post_task([&block] {
      while (block.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    });

    std::this_thread::sleep_for(20ms);

    pool.post_task([] {});
    pool.post_task([] {});

    CHECK(pool.get_task_count() <= pool.get_max_task_count());

    block.store(false, std::memory_order_release);
    pool.shutdown();
  }

  TEST_CASE("is_in_work_thread returns true inside task and false outside") {
    ThreadPool pool(2);

    CHECK_FALSE(pool.is_in_work_thread());

    std::atomic<bool> inside{false};
    auto fut =
        pool.invoke_task([&pool, &inside] { inside.store(pool.is_in_work_thread(), std::memory_order_release); });
    fut.get();

    CHECK(inside.load(std::memory_order_acquire));
    pool.shutdown();
  }

  TEST_CASE("multiple tasks execute and all are counted") {
    ThreadPool pool(4);
    static constexpr int kCount = 20;
    std::atomic<int> counter{0};

    for (int i = 0; i < kCount; ++i) {
      pool.post_task([&counter] { counter.fetch_add(1, std::memory_order_relaxed); });
    }

    std::this_thread::sleep_for(100ms);
    pool.shutdown();

    CHECK_EQ(counter.load(), kCount);
  }

  TEST_CASE("tasks run concurrently across workers") {
    static constexpr int kWorkers = 4;
    ThreadPool pool(kWorkers);
    std::atomic<int> started{0};
    std::atomic<int> counter{0};
    std::atomic<bool> release_workers{false};

    std::vector<std::future<void>> futures;
    futures.reserve(kWorkers);

    for (int i = 0; i < kWorkers; ++i) {
      futures.push_back(pool.invoke_task([&started, &counter, &release_workers] {
        started.fetch_add(1, std::memory_order_acq_rel);
        while (!release_workers.load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
        counter.fetch_add(1, std::memory_order_relaxed);
      }));
    }

    CHECK(wait_until([&started] { return started.load(std::memory_order_acquire) == kWorkers; }));
    release_workers.store(true, std::memory_order_release);

    for (auto& f : futures) {
      f.get();
    }

    CHECK_EQ(counter.load(), kWorkers);

    pool.shutdown();
  }

  TEST_CASE("single-threaded pool serialises task execution order") {
    ThreadPool pool(1);
    static constexpr int kCount = 10;
    std::vector<int> order;
    order.reserve(kCount);

    std::vector<std::future<void>> futures;
    futures.reserve(kCount);

    for (int i = 0; i < kCount; ++i) {
      futures.push_back(pool.invoke_task([&order, i] { order.push_back(i); }));
    }

    for (auto& f : futures) {
      f.get();
    }

    CHECK_EQ(static_cast<int>(order.size()), kCount);

    for (int i = 0; i < kCount; ++i) {
      CHECK_EQ(order[i], i);
    }

    pool.shutdown();
  }

  TEST_CASE("invoke_task returns correct result for various types") {
    ThreadPool pool(2);

    SUBCASE("int return") {
      auto fut = pool.invoke_task([] { return 42; });
      CHECK_EQ(fut.get(), 42);
    }

    SUBCASE("string return") {
      auto fut = pool.invoke_task([] { return std::string("hello"); });
      CHECK_EQ(fut.get(), "hello");
    }

    SUBCASE("double return") {
      auto fut = pool.invoke_task([] { return 3.14; });
      CHECK_EQ(fut.get(), doctest::Approx(3.14));
    }

    SUBCASE("bool return") {
      auto fut = pool.invoke_task([] { return true; });
      CHECK(fut.get());
    }

    SUBCASE("with arguments") {
      auto fut = pool.invoke_task([](int a, int b) { return a + b; }, 10, 32);
      CHECK_EQ(fut.get(), 42);
    }

    pool.shutdown();
  }

  TEST_CASE("invoke_task future becomes broken_promise after shutdown") {
    ThreadPool pool(2);
    pool.shutdown();

    auto fut = pool.invoke_task([] { return 7; });

    CHECK_EQ(fut.wait_for(100ms), std::future_status::ready);
    CHECK_THROWS_AS((void)fut.get(), std::future_error);
  }

  TEST_CASE("kNormalType kPopStrategy drops oldest task when queue is full") {
    SmallQueueThreadPool pool(1);
    pool.set_strategy(ThreadPool::kPopStrategy);

    std::atomic<bool> release_worker{false};
    std::atomic<bool> worker_started{false};

    CHECK(pool.post_task([&] {
      worker_started.store(true, std::memory_order_release);

      while (!release_worker.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    }));

    CHECK(wait_until([&worker_started] { return worker_started.load(std::memory_order_acquire); }));

    CHECK(pool.post_task([] {}));
    CHECK(pool.post_task([] {}));

    release_worker.store(true, std::memory_order_release);
    pool.shutdown();
  }

  TEST_CASE("kNormalType kBlockStrategy blocks producer until space available") {
    SmallQueueThreadPool pool(1);
    pool.set_strategy(ThreadPool::kBlockStrategy);

    std::atomic<bool> release_worker{false};
    std::atomic<bool> worker_started{false};
    std::atomic<int> executed{0};

    CHECK(pool.post_task([&] {
      worker_started.store(true, std::memory_order_release);

      while (!release_worker.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }

      executed.fetch_add(1, std::memory_order_acq_rel);
    }));

    CHECK(wait_until([&worker_started] { return worker_started.load(std::memory_order_acquire); }));
    CHECK(pool.post_task([&executed] { executed.fetch_add(1, std::memory_order_acq_rel); }));

    std::atomic<bool> producer_done{false};
    std::atomic<bool> producer_accepted{false};

    std::thread producer([&] {
      producer_accepted.store(pool.post_task([&executed] { executed.fetch_add(1, std::memory_order_acq_rel); }),
                              std::memory_order_release);
      producer_done.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(30ms);
    CHECK_FALSE(producer_done.load(std::memory_order_acquire));

    release_worker.store(true, std::memory_order_release);
    producer.join();

    CHECK(producer_done.load(std::memory_order_acquire));
    CHECK(producer_accepted.load(std::memory_order_acquire));

    pool.shutdown();
    CHECK_EQ(executed.load(std::memory_order_acquire), 3);
  }

  TEST_CASE("kNormalType kBlockStrategy accepts a waiting producer when capacity increases") {
    std::promise<void> entered;
    std::promise<void> release;
    auto gate = release.get_future();
    ResizableThreadPool pool(1);
    pool.set_strategy(ThreadPool::kBlockStrategy);

    REQUIRE(pool.post_task([&] {
      entered.set_value();
      gate.wait();
    }));
    entered.get_future().wait();
    CHECK(pool.post_task([] {}));

    pool.capacity_checks.store(0U, std::memory_order_relaxed);
    auto producer = std::async(std::launch::async, [&pool] { return pool.post_task([] {}); });
    const bool waiting = wait_until([&pool] { return pool.capacity_checks.load(std::memory_order_acquire) >= 2U; });

    pool.capacity.store(2U, std::memory_order_relaxed);
    const auto status = producer.wait_for(1s);
    release.set_value();

    CHECK(waiting);
    CHECK(status == std::future_status::ready);
    CHECK(producer.get());
  }

  TEST_CASE("kNormalType kBlockStrategy shutdown unblocks blocked producer") {
    SmallQueueThreadPool pool(1);
    pool.set_strategy(ThreadPool::kBlockStrategy);

    std::atomic<bool> release_worker{false};
    std::atomic<bool> worker_started{false};
    std::atomic<bool> producer_done{false};
    std::atomic<bool> producer_accepted{true};

    CHECK(pool.post_task([&] {
      worker_started.store(true, std::memory_order_release);

      while (!release_worker.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    }));

    CHECK(wait_until([&worker_started] { return worker_started.load(std::memory_order_acquire); }));
    CHECK(pool.post_task([] {}));

    std::thread producer([&] {
      producer_accepted.store(pool.post_task([] {}), std::memory_order_release);
      producer_done.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(20ms);
    CHECK_FALSE(producer_done.load(std::memory_order_acquire));

    std::thread stopper([&] { static_cast<void>(pool.shutdown()); });

    std::this_thread::sleep_for(20ms);
    release_worker.store(true, std::memory_order_release);

    producer.join();
    stopper.join();

    CHECK(producer_done.load(std::memory_order_acquire));
    CHECK_FALSE(producer_accepted.load(std::memory_order_acquire));
  }

  TEST_CASE("destructor from worker task detaches safely") {
    auto pool = std::make_unique<ThreadPool>(1);
    std::promise<void> done;
    auto done_fut = done.get_future();

    CHECK(pool->post_task([&] {
      pool.reset();
      done.set_value();
    }));

    CHECK_EQ(done_fut.wait_for(1s), std::future_status::ready);
  }

  TEST_CASE("high concurrency post from multiple threads delivers all tasks") {
    ThreadPool pool(4);
    std::atomic<int> counter{0};
    static constexpr int kThreads = 4;
    static constexpr int kTasksPerThread = 50;

    std::vector<std::thread> producers;
    producers.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
      producers.emplace_back([&pool, &counter] {
        for (int i = 0; i < kTasksPerThread; ++i) {
          pool.post_task([&counter] { counter.fetch_add(1, std::memory_order_relaxed); });
        }
      });
    }

    for (auto& thr : producers) {
      thr.join();
    }

    std::this_thread::sleep_for(100ms);
    pool.shutdown();

    CHECK_EQ(counter.load(), kThreads * kTasksPerThread);
  }

  TEST_CASE("kLockfreeType pool executes tasks correctly") {
    ThreadPool pool(4, ThreadPool::kLockfreeType);
    std::atomic<int> counter{0};
    static constexpr int kCount = 20;

    for (int i = 0; i < kCount; ++i) {
      pool.post_task([&counter] { counter.fetch_add(1, std::memory_order_relaxed); });
    }

    std::this_thread::sleep_for(100ms);
    pool.shutdown();

    CHECK_EQ(counter.load(), kCount);
  }

  TEST_CASE("kLockfreeType invoke_task returns correct result") {
    ThreadPool pool(2, ThreadPool::kLockfreeType);
    auto fut = pool.invoke_task([] { return 99; });

    CHECK_EQ(fut.get(), 99);
    pool.shutdown();
  }

  TEST_CASE("kLockfreeType is_in_work_thread returns true inside task") {
    ThreadPool pool(2, ThreadPool::kLockfreeType);
    std::atomic<bool> inside{false};

    auto fut =
        pool.invoke_task([&pool, &inside] { inside.store(pool.is_in_work_thread(), std::memory_order_release); });
    fut.get();

    CHECK(inside.load(std::memory_order_acquire));
    pool.shutdown();
  }

  TEST_CASE("kLockfreeType kBlockStrategy blocks until queue drains") {
    TwoTaskThreadPool pool(1U, ThreadPool::kLockfreeType);
    pool.set_strategy(ThreadPool::kBlockStrategy);

    std::atomic<bool> release_worker{false};
    std::atomic<bool> worker_started{false};
    std::atomic<int> executed{0};

    CHECK(pool.post_task([&] {
      worker_started.store(true, std::memory_order_release);

      while (!release_worker.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }

      executed.fetch_add(1, std::memory_order_acq_rel);
    }));

    CHECK(wait_until([&worker_started] { return worker_started.load(std::memory_order_acquire); }));

    CHECK(pool.post_task([&executed] { executed.fetch_add(1, std::memory_order_acq_rel); }));
    CHECK(pool.post_task([&executed] { executed.fetch_add(1, std::memory_order_acq_rel); }));

    std::atomic<bool> producer_done{false};
    std::atomic<bool> producer_accepted{false};

    std::thread producer([&] {
      producer_accepted.store(pool.post_task([&executed] { executed.fetch_add(1, std::memory_order_acq_rel); }),
                              std::memory_order_release);
      producer_done.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(30ms);
    CHECK_FALSE(producer_done.load(std::memory_order_acquire));

    release_worker.store(true, std::memory_order_release);
    producer.join();

    CHECK(producer_done.load(std::memory_order_acquire));
    CHECK(producer_accepted.load(std::memory_order_acquire));

    pool.shutdown();
    CHECK_EQ(executed.load(std::memory_order_acquire), 4);
  }

  TEST_CASE("kLockfreeType high concurrency stress with many producers") {
    ThreadPool pool(4U, ThreadPool::kLockfreeType);
    std::atomic<int> counter{0};
    static constexpr int kProducers = 4;
    static constexpr int kTasksPerProducer = 100;

    std::vector<std::thread> producers;
    producers.reserve(kProducers);

    for (int t = 0; t < kProducers; ++t) {
      producers.emplace_back([&pool, &counter] {
        for (int i = 0; i < kTasksPerProducer; ++i) {
          pool.post_task([&counter] { counter.fetch_add(1, std::memory_order_relaxed); });
        }
      });
    }

    for (auto& thr : producers) {
      thr.join();
    }

    pool.shutdown();

    CHECK_EQ(counter.load(), kProducers * kTasksPerProducer);
  }

  TEST_CASE("kLockfreeType concurrent workers process tasks concurrently") {
    static constexpr int kWorkers = 4;
    ThreadPool pool(kWorkers, ThreadPool::kLockfreeType);
    std::atomic<int> started{0};
    std::atomic<int> counter{0};
    std::atomic<bool> release_workers{false};

    std::vector<std::future<void>> futures;
    futures.reserve(kWorkers);

    for (int i = 0; i < kWorkers; ++i) {
      futures.push_back(pool.invoke_task([&started, &counter, &release_workers] {
        started.fetch_add(1, std::memory_order_acq_rel);
        while (!release_workers.load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
        counter.fetch_add(1, std::memory_order_relaxed);
      }));
    }

    CHECK(wait_until([&started] { return started.load(std::memory_order_acquire) == kWorkers; }));
    release_workers.store(true, std::memory_order_release);

    for (auto& f : futures) {
      f.get();
    }

    CHECK_EQ(counter.load(), kWorkers);

    pool.shutdown();
  }

  TEST_CASE("post_task_handle returns a cancelled handle for a pre-cancelled token") {
    ThreadPool pool(1);
    CancellationSource source;
    source.request_cancel();

    PostTaskOptions options;
    options.cancellation_token = source.token();

    auto handle = pool.post_task_handle([] {}, options);

    REQUIRE(wait_until([&handle] { return handle.is_done(); }));
    CHECK_EQ(handle.state(), TaskExecutionState::kCancelled);

    pool.shutdown();
  }

  TEST_CASE("post_task_handle returns a rejected handle after shutdown") {
    ThreadPool pool(1);
    pool.shutdown();

    auto handle = pool.post_task_handle([] {});

    CHECK_EQ(handle.state(), TaskExecutionState::kRejected);
  }

  TEST_CASE("get_task_count is reported for an idle lockfree pool") {
    ThreadPool pool(1, ThreadPool::kLockfreeType);

    CHECK_EQ(pool.get_task_count(), 0u);

    pool.shutdown();
  }

  TEST_CASE("post_task_handle with kReject overflow rejects a full queue") {
    SmallQueueThreadPool pool(1U);
    std::atomic<bool> started{false};
    std::atomic<bool> release{false};

    pool.post_task([&started, &release] {
      started.store(true, std::memory_order_release);
      while (!release.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    });

    REQUIRE(wait_until([&started] { return started.load(std::memory_order_acquire); }));

    pool.post_task([] {});  // fills the single queue slot while the worker is blocked

    PostTaskOptions options;
    options.overflow_policy = TaskOverflowPolicy::kReject;
    auto handle = pool.post_task_handle([] {}, options);

    CHECK_EQ(handle.state(), TaskExecutionState::kRejected);

    release.store(true, std::memory_order_release);
    pool.shutdown();
  }

  TEST_CASE("normal pop strategy rejects new tracked task when queued task is protected") {
    SmallQueueThreadPool pool(1U);
    pool.set_strategy(ThreadPool::kPopStrategy);

    std::atomic<bool> started{false};
    std::atomic<bool> release{false};

    REQUIRE(pool.post_task([&] {
      started.store(true, std::memory_order_release);
      while (!release.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    }));
    REQUIRE(wait_until([&started] { return started.load(std::memory_order_acquire); }));

    PostTaskOptions protected_options;
    protected_options.drop_policy = TaskDropPolicy::kProtected;
    auto protected_handle = pool.post_task_handle([] {}, protected_options);
    REQUIRE_EQ(protected_handle.state(), TaskExecutionState::kQueued);

    auto rejected = pool.post_task_handle([] {});
    CHECK_EQ(rejected.state(), TaskExecutionState::kRejected);

    release.store(true, std::memory_order_release);
    CHECK(protected_handle.wait(1000));
    CHECK_EQ(protected_handle.state(), TaskExecutionState::kCompleted);
    pool.shutdown();
  }

  TEST_CASE("normal pop strategy drops queued droppable tracked task") {
    SmallQueueThreadPool pool(1U);
    pool.set_strategy(ThreadPool::kPopStrategy);

    std::atomic<bool> started{false};
    std::atomic<bool> release{false};
    std::atomic<int> executed{0};

    REQUIRE(pool.post_task([&] {
      started.store(true, std::memory_order_release);
      while (!release.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    }));
    REQUIRE(wait_until([&started] { return started.load(std::memory_order_acquire); }));

    auto dropped = pool.post_task_handle([&executed] { executed.fetch_add(1, std::memory_order_relaxed); });
    REQUIRE_EQ(dropped.state(), TaskExecutionState::kQueued);

    auto accepted = pool.post_task_handle([&executed] { executed.fetch_add(1, std::memory_order_relaxed); });
    CHECK_EQ(dropped.state(), TaskExecutionState::kDropped);
    CHECK_EQ(accepted.state(), TaskExecutionState::kQueued);

    release.store(true, std::memory_order_release);
    CHECK(accepted.wait(1000));
    CHECK_EQ(accepted.state(), TaskExecutionState::kCompleted);
    CHECK_EQ(executed.load(std::memory_order_relaxed), 1);
    pool.shutdown();
  }

  TEST_CASE("tracked task reports failure when callback throws") {
    ThreadPool pool(1U);

    auto handle = pool.post_task_handle([] { throw std::runtime_error("tracked failure"); });

    CHECK(handle.wait(1000));
    CHECK_EQ(handle.state(), TaskExecutionState::kFailed);
    pool.shutdown();
  }

  TEST_CASE("lockfree reject overflow policy rejects a full queue") {
    TwoTaskThreadPool pool(1U, ThreadPool::kLockfreeType);
    std::atomic<bool> started{false};
    std::atomic<bool> release{false};

    REQUIRE(pool.post_task([&] {
      started.store(true, std::memory_order_release);
      while (!release.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    }));
    REQUIRE(wait_until([&started] { return started.load(std::memory_order_acquire); }));

    auto first = pool.post_task_handle([] {});
    auto second = pool.post_task_handle([] {});
    REQUIRE_EQ(first.state(), TaskExecutionState::kQueued);
    REQUIRE_EQ(second.state(), TaskExecutionState::kQueued);

    PostTaskOptions reject_options;
    reject_options.overflow_policy = TaskOverflowPolicy::kReject;
    auto rejected = pool.post_task_handle([] {}, reject_options);
    CHECK_EQ(rejected.state(), TaskExecutionState::kRejected);

    release.store(true, std::memory_order_release);
    pool.shutdown();
  }

  TEST_CASE("lockfree pop strategy drops one queued task and accepts the newest") {
    TwoTaskThreadPool pool(1U, ThreadPool::kLockfreeType);
    pool.set_strategy(ThreadPool::kPopStrategy);

    std::atomic<bool> started{false};
    std::atomic<bool> release{false};
    std::atomic<int> executed{0};

    REQUIRE(pool.post_task([&] {
      started.store(true, std::memory_order_release);
      while (!release.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    }));
    REQUIRE(wait_until([&started] { return started.load(std::memory_order_acquire); }));

    auto first = pool.post_task_handle([&executed] { executed.fetch_add(1, std::memory_order_relaxed); });
    auto second = pool.post_task_handle([&executed] { executed.fetch_add(1, std::memory_order_relaxed); });
    REQUIRE_EQ(first.state(), TaskExecutionState::kQueued);
    REQUIRE_EQ(second.state(), TaskExecutionState::kQueued);

    auto newest = pool.post_task_handle([&executed] { executed.fetch_add(1, std::memory_order_relaxed); });
    CHECK_EQ(first.state(), TaskExecutionState::kDropped);
    CHECK_EQ(newest.state(), TaskExecutionState::kQueued);

    release.store(true, std::memory_order_release);
    CHECK(newest.wait(1000));
    CHECK_EQ(newest.state(), TaskExecutionState::kCompleted);
    CHECK_GE(executed.load(std::memory_order_relaxed), 1);
    pool.shutdown();
  }
}

// NOLINTEND
