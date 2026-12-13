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

#include "./base/graph_task.h"

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../common_test.h"
#include "./base/thread_pool.h"

namespace {

ThreadPool& shared_pool() {
  static auto* pool = new ThreadPool(1);
  return *pool;
}

void run_graph(const GraphTaskPtr& entry, int timeout_ms = 50) {
  entry->execute(&shared_pool());
  std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));
}

struct RejectEngine {
  bool post_task(GraphTask::Callback&&) { return false; }
};

struct ManualGraphEngine {
  std::vector<std::pair<uint16_t, GraphTask::Callback>> pending;
  bool reject{false};

  int get_type() const { return 2; }

  bool post_task(GraphTask::Callback&& callback) { return post_task_with_priority(std::move(callback), 100); }

  bool post_task_with_priority(GraphTask::Callback&& callback, uint16_t priority) {
    if (reject) {
      return false;
    }

    pending.emplace_back(priority, std::move(callback));
    return true;
  }

  void run_one() {
    REQUIRE_FALSE(pending.empty());
    auto iter = std::max_element(pending.begin(), pending.end(),
                                 [](const auto& left, const auto& right) { return left.first < right.first; });
    auto callback = std::move(iter->second);
    pending.erase(iter);
    callback();
  }

  void drain() {
    for (size_t count = 0; !pending.empty() && count < 100; ++count) {
      run_one();
    }
    CHECK(pending.empty());
  }
};

}  // namespace

TEST_SUITE("base-GraphTask") {
  TEST_CASE("empty work callbacks propagate completion and empty conditions skip all branches") {
    ManualGraphEngine engine;
    auto root = GraphTask::create({});
    auto middle = GraphTask::create({});
    auto condition = GraphTask::create_condition({});
    auto branch = GraphTask::create([] { FAIL("unselected branch ran"); });
    auto join = GraphTask::create([] {});
    middle->set_policy(GraphTask::kPolicyMultiple);
    join->set_policy(GraphTask::kPolicyWaitAll);
    root->precede(middle);
    root->precede(condition);
    condition->precede(branch);
    branch->precede(join);
    middle->precede(join);

    root->execute(&engine);
    engine.drain();
    CHECK_EQ(root->get_status(), GraphTask::kStatusDone);
    CHECK_EQ(middle->get_status(), GraphTask::kStatusDone);
    CHECK_EQ(condition->get_status(), GraphTask::kStatusDone);
    CHECK_EQ(branch->get_status(), GraphTask::kStatusInActive);
    CHECK_EQ(join->get_status(), GraphTask::kStatusDone);
  }

  TEST_CASE("negative condition results skip descendants without occupying workers") {
    ManualGraphEngine engine;
    auto root = GraphTask::create_condition([] { return -1; }, 2);
    auto child = GraphTask::create([] { FAIL("unselected branch ran"); });
    auto leaf = GraphTask::create([] { FAIL("unselected descendant ran"); });
    root->precede(child);
    child->precede(leaf);
    root->execute(&engine);
    engine.run_one();
    CHECK_EQ(child->get_status(), GraphTask::kStatusInActive);
    CHECK_EQ(leaf->get_status(), GraphTask::kStatusInActive);
    CHECK(engine.pending.empty());
  }

  TEST_CASE("depth counts the longest path to a shared successor in either edge order") {
    for (bool direct_first : {false, true}) {
      ManualGraphEngine engine;
      auto root = GraphTask::create([] {});
      auto branch = GraphTask::create([] {});
      int calls = 0;
      auto leaf = GraphTask::create([&calls] { ++calls; });
      leaf->set_policy(GraphTask::kPolicyMultiple);
      root->precede(direct_first ? leaf : branch);
      root->precede(direct_first ? branch : leaf);
      branch->precede(leaf);

      root->set_max_recursion_depth(2U);
      CHECK_THROWS_AS((void)root->has_cycle(), std::runtime_error);
      CHECK_THROWS_AS(root->execute(&engine), std::runtime_error);
      REQUIRE(engine.pending.empty());

      root->set_max_recursion_depth(3U);
      CHECK_FALSE(root->has_cycle());
      root->execute(&engine);
      engine.drain();
      CHECK_EQ(calls, 2);
    }
  }

  TEST_CASE("wide graphs do not consume recursion depth per edge") {
    ManualGraphEngine engine;
    auto root = GraphTask::create([] {});
    auto branch = GraphTask::create([] {});
    std::vector<GraphTaskPtr> leaves;

    for (int i = 0; i < 4; ++i) {
      leaves.emplace_back(GraphTask::create([] {}));
      branch->precede(leaves.back());
    }

    root->set_max_recursion_depth(3U);
    root->precede(branch);
    CHECK_FALSE(root->has_cycle());
    root->execute(&engine);
    engine.drain();

    for (const auto& leaf : leaves) {
      CHECK_EQ(leaf->get_status(), GraphTask::kStatusDone);
    }
  }

  TEST_CASE("multiple intermediate nodes propagate every invocation downstream") {
    ManualGraphEngine engine;
    int middle_count = 0;
    int leaf_count = 0;
    auto root = GraphTask::create([] {});
    auto left = GraphTask::create([] {});
    auto right = GraphTask::create([] {});
    auto middle = GraphTask::create([&] { ++middle_count; });
    auto leaf = GraphTask::create([&] { ++leaf_count; });
    auto join = GraphTask::create([&] { CHECK_EQ(leaf_count, 2); });
    middle->set_policy(GraphTask::kPolicyMultiple);
    leaf->set_policy(GraphTask::kPolicyMultiple);
    join->set_policy(GraphTask::kPolicyWaitAll);
    root->precede(left);
    root->precede(right);
    left->precede(middle);
    right->precede(middle);
    middle->precede(leaf);
    leaf->precede(join);
    root->execute(&engine);
    engine.run_one();
    REQUIRE_EQ(engine.pending.size(), 2U);
    engine.run_one();
    CHECK_EQ(leaf_count, 1);
    CHECK_EQ(engine.pending.size(), 1U);
    engine.drain();
    CHECK_EQ(middle_count, 2);
    CHECK_EQ(leaf_count, 2);
    CHECK_EQ(join->get_status(), GraphTask::kStatusDone);
  }

  TEST_CASE("WaitAll waits for both concurrent Multiple invocations in either completion order") {
    for (int first : {0, 1}) {
      ManualGraphEngine engine;
      std::promise<void> entered[2];
      std::promise<void> release[2];
      std::atomic<int> calls{0};
      int joins = 0;
      auto root = GraphTask::create([] {});
      auto left = GraphTask::create([] {});
      auto right = GraphTask::create([] {});
      auto middle = GraphTask::create_condition([&] {
        const int index = calls.fetch_add(1, std::memory_order_relaxed);
        entered[index].set_value();
        release[index].get_future().wait();
        return index;
      });
      auto join = GraphTask::create([&] { ++joins; }, first);
      middle->set_policy(GraphTask::kPolicyMultiple);
      join->set_policy(GraphTask::kPolicyWaitAll);
      root->precede(left);
      root->precede(right);
      left->precede(middle);
      right->precede(middle);
      middle->precede(join);
      root->execute(&engine);
      engine.run_one();
      REQUIRE_EQ(engine.pending.size(), 2U);
      auto branches = std::exchange(engine.pending, {});
      std::thread workers[2];

      for (int i = 0; i < 2; ++i) {
        workers[i] = std::thread([&branches, i]() { branches[i].second(); });
        const auto ready = entered[i].get_future().wait_for(std::chrono::seconds(2));

        if (ready != std::future_status::ready) {
          for (int j = 0; j <= i; ++j) {
            release[j].set_value();
            workers[j].join();
          }

          FAIL("Multiple callbacks did not overlap");
        }
      }

      release[first].set_value();
      workers[first].join();
      const auto overlap_status = middle->get_status();
      const bool posted_early = !engine.pending.empty();
      release[1 - first].set_value();
      workers[1 - first].join();
      CHECK_EQ(overlap_status, GraphTask::kStatusRunning);
      CHECK_FALSE(posted_early);
      CHECK_EQ(middle->get_status(), GraphTask::kStatusDone);
      REQUIRE_EQ(engine.pending.size(), 1U);
      engine.drain();
      CHECK_EQ(joins, 1);
    }
  }

  TEST_CASE("dropping a predecessor during a Multiple invocation cancels WaitAll") {
    ManualGraphEngine engine;
    std::promise<void> entered;
    std::promise<void> release;
    auto root = GraphTask::create([] {});
    auto left = GraphTask::create([] {});
    auto right = GraphTask::create([] {});
    auto middle = GraphTask::create([&] {
      entered.set_value();
      release.get_future().wait();
    });
    auto join = GraphTask::create([] { FAIL("incomplete join ran"); });
    middle->set_policy(GraphTask::kPolicyMultiple);
    join->set_policy(GraphTask::kPolicyWaitAll);
    root->precede(left);
    root->precede(right);
    left->precede(middle);
    right->precede(middle);
    middle->precede(join);

    root->execute(&engine);
    engine.run_one();
    REQUIRE_EQ(engine.pending.size(), 2U);
    auto branches = std::exchange(engine.pending, {});
    std::thread worker([&branches] { branches.front().second(); });
    const auto ready = entered.get_future().wait_for(std::chrono::seconds(2));
    branches.back().second = GraphTask::Callback{};
    const auto status = middle->get_status();
    release.set_value();
    worker.join();

    REQUIRE_EQ(ready, std::future_status::ready);
    CHECK_EQ(status, GraphTask::kStatusRunning);
    CHECK_EQ(middle->get_status(), GraphTask::kStatusDone);
    CHECK_EQ(join->get_status(), GraphTask::kStatusInActive);
    CHECK(engine.pending.empty());
  }

  TEST_CASE("a dropped Multiple input cancels WaitAll in either delivery order") {
    ManualGraphEngine engine;
    int middle_count = 0;
    int once_count = 0;
    int join_count = 0;
    auto root = GraphTask::create([] {});
    auto left = GraphTask::create([] {});
    auto right = GraphTask::create([] {});
    auto middle = GraphTask::create([&] { ++middle_count; });
    auto once = GraphTask::create([&] { ++once_count; });
    auto skipped = GraphTask::create([] { FAIL("unselected branch ran"); });
    auto join = GraphTask::create([&] { ++join_count; });
    auto conditional_join = GraphTask::create([] {});
    middle->set_policy(GraphTask::kPolicyMultiple);
    skipped->set_condition_number(1);
    join->set_policy(GraphTask::kPolicyWaitAll);
    conditional_join->set_policy(GraphTask::kPolicyWaitAll);
    root->precede(left);
    root->precede(right);
    left->precede(middle);
    right->precede(middle);
    middle->precede(once);
    middle->precede(join);
    middle->precede(skipped);
    skipped->precede(conditional_join);
    once->precede(conditional_join);

    for (size_t dropped : {0U, 1U}) {
      root->execute(&engine);
      engine.run_one();
      REQUIRE_EQ(engine.pending.size(), 2U);
      auto branches = std::exchange(engine.pending, {});

      for (size_t i = 0; i < branches.size(); ++i) {
        if (i == dropped) {
          branches[i].second = GraphTask::Callback{};
        } else {
          branches[i].second();
        }
      }

      engine.drain();
      CHECK_EQ(middle->get_status(), GraphTask::kStatusDone);
      CHECK_EQ(once->get_status(), GraphTask::kStatusDone);
      CHECK_EQ(join->get_status(), GraphTask::kStatusInActive);
      CHECK_EQ(conditional_join->get_status(), GraphTask::kStatusInActive);
    }

    CHECK_EQ(middle_count, 2);
    CHECK_EQ(once_count, 2);
    CHECK_EQ(join_count, 0);
    root->execute(&engine);
    engine.drain();
    CHECK_EQ(join_count, 1);
    CHECK_EQ(conditional_join->get_status(), GraphTask::kStatusDone);
  }

  TEST_CASE("priority orders ready siblings while high priority successors await predecessors") {
    ManualGraphEngine engine;
    std::vector<int> order;
    auto root = GraphTask::create([&] { order.push_back(0); });
    auto low = GraphTask::create([&] { order.push_back(2); });
    auto high = GraphTask::create([&] { order.push_back(1); });
    auto join = GraphTask::create([&] { order.push_back(3); });
    root->set_priority(1);
    low->set_priority(10);
    high->set_priority(200);
    join->set_priority(250);
    join->set_policy(GraphTask::kPolicyWaitAll);
    root->precede(low);
    root->precede(high);
    low->precede(join);
    high->precede(join);

    for (int pass = 0; pass < 2; ++pass) {
      order.clear();
      root->execute(&engine);
      REQUIRE_EQ(engine.pending.size(), 1U);
      engine.drain();
      CHECK((order == std::vector<int>{0, 1, 2, 3}));
    }
  }

  TEST_CASE("WaitAll counts each Multiple predecessor once while Multiple successors keep every invocation") {
    ManualGraphEngine engine;
    int middle_count = 0;
    int leaf_count = 0;
    int join_count = 0;
    bool last_done = false;
    auto root = GraphTask::create([] {});
    auto left = GraphTask::create([] {});
    auto right = GraphTask::create([] {});
    auto last = GraphTask::create([&] { last_done = true; });
    auto middle = GraphTask::create([&] { ++middle_count; });
    auto leaf = GraphTask::create([&] { ++leaf_count; });
    auto join = GraphTask::create([&] {
      CHECK(last_done);
      ++join_count;
    });
    left->set_priority(200);
    right->set_priority(100);
    last->set_priority(1);
    join->set_priority(250);
    middle->set_policy(GraphTask::kPolicyMultiple);
    leaf->set_policy(GraphTask::kPolicyMultiple);
    join->set_policy(GraphTask::kPolicyWaitAll);
    root->precede(left);
    root->precede(right);
    root->precede(last);
    left->precede(middle);
    right->precede(middle);
    middle->precede(leaf);
    middle->precede(join);
    last->precede(join);

    for (int pass = 1; pass <= 2; ++pass) {
      last_done = false;
      root->execute(&engine);
      engine.run_one();
      engine.run_one();
      engine.run_one();
      CHECK_EQ(middle_count, pass * 2);
      CHECK_EQ(leaf_count, pass * 2);
      CHECK_EQ(join_count, pass - 1);
      CHECK_FALSE(last_done);
      REQUIRE_EQ(engine.pending.size(), 1U);
      engine.drain();
      CHECK_EQ(join_count, pass);
    }
  }

  TEST_CASE("WaitAll preserves a later selected branch from a Multiple condition predecessor") {
    ManualGraphEngine engine;
    int condition_count = 0;
    int join_count = 0;
    bool last_done = false;
    auto root = GraphTask::create([] {});
    auto left = GraphTask::create([] {});
    auto right = GraphTask::create([] {});
    auto middle = GraphTask::create_condition([&] { return condition_count++; });
    auto last = GraphTask::create_condition([&] {
      last_done = true;
      return 0;
    });
    auto join = GraphTask::create([&] {
      CHECK(last_done);
      ++join_count;
    });
    left->set_priority(200);
    right->set_priority(100);
    last->set_priority(1);
    middle->set_policy(GraphTask::kPolicyMultiple);
    join->set_policy(GraphTask::kPolicyWaitAll);
    join->set_condition_number(1);
    root->precede(left);
    root->precede(right);
    root->precede(last);
    left->precede(middle);
    right->precede(middle);
    middle->precede(join);
    last->precede(join);

    for (int pass = 1; pass <= 2; ++pass) {
      condition_count = 0;
      last_done = false;
      root->execute(&engine);
      engine.run_one();
      engine.run_one();
      engine.run_one();
      CHECK_EQ(condition_count, 2);
      CHECK_EQ(join_count, pass - 1);
      CHECK_FALSE(last_done);
      REQUIRE_EQ(engine.pending.size(), 1U);
      engine.drain();
      CHECK_EQ(join_count, pass);
      CHECK_EQ(join->get_status(), GraphTask::kStatusDone);
    }
  }

  TEST_CASE("repeated unselected Multiple branches satisfy each downstream dependency once") {
    ManualGraphEngine engine;
    bool last_done = false;
    int join_count = 0;
    auto root = GraphTask::create([] {});
    auto left = GraphTask::create([] {});
    auto right = GraphTask::create([] {});
    auto middle = GraphTask::create_condition([] { return 0; });
    auto skipped = GraphTask::create([] { FAIL("unselected branch ran"); });
    auto last = GraphTask::create([&] { last_done = true; });
    auto join = GraphTask::create([&] {
      CHECK(last_done);
      ++join_count;
    });
    left->set_priority(200);
    right->set_priority(100);
    last->set_priority(1);
    middle->set_policy(GraphTask::kPolicyMultiple);
    skipped->set_condition_number(1);
    join->set_policy(GraphTask::kPolicyWaitAll);
    root->precede(left);
    root->precede(right);
    root->precede(last);
    left->precede(middle);
    right->precede(middle);
    middle->precede(skipped);
    skipped->precede(join);
    last->precede(join);
    root->execute(&engine);
    engine.run_one();
    engine.run_one();
    engine.run_one();
    CHECK_EQ(join->get_status(), GraphTask::kStatusPending);
    CHECK_FALSE(last_done);
    REQUIRE_EQ(engine.pending.size(), 1U);
    engine.drain();
    CHECK_EQ(join_count, 1);
  }

  TEST_CASE("ready dispatch owns the whole graph until completion without ownership cycles") {
    ManualGraphEngine engine;
    int count = 0;
    auto root = GraphTask::create([&] { ++count; });
    auto child = GraphTask::create([&] { ++count; });
    root->precede(child);
    std::weak_ptr<GraphTask> weak_root = root;
    std::weak_ptr<GraphTask> weak_child = child;
    root->execute(&engine);
    root.reset();
    child.reset();
    CHECK_FALSE(weak_child.expired());
    engine.drain();
    CHECK_EQ(count, 2);
    CHECK(weak_root.expired());
    CHECK(weak_child.expired());
  }

  TEST_CASE("rejected ready successor cancels its descendants") {
    ManualGraphEngine engine;
    auto root = GraphTask::create([] {});
    auto child = GraphTask::create([] {});
    auto leaf = GraphTask::create([] {});
    root->precede(child);
    child->precede(leaf);
    root->execute(&engine);
    engine.reject = true;
    engine.run_one();
    CHECK_EQ(child->get_status(), GraphTask::kStatusInActive);
    CHECK_EQ(leaf->get_status(), GraphTask::kStatusInActive);
    CHECK(engine.pending.empty());
  }

  TEST_CASE("get_name and set_name") {
    auto task = GraphTask::create("my_task", [] {});

    CHECK_EQ(task->get_name(), "my_task");

    task->set_name("renamed");
    CHECK_EQ(task->get_name(), "renamed");
  }

  TEST_CASE("unnamed task gets auto-generated non-empty name") {
    auto task = GraphTask::create([] {});
    CHECK_FALSE(task->get_name().empty());
  }

  TEST_CASE("initial status is kStatusInActive") {
    auto task = GraphTask::create("t", [] {});
    CHECK_EQ(task->get_status(), GraphTask::kStatusInActive);
  }

  TEST_CASE("set_policy and get_policy round-trip all values") {
    auto task = GraphTask::create([] {});
    CHECK_EQ(task->get_policy(), GraphTask::kPolicyOnce);

    task->set_policy(GraphTask::kPolicyMultiple);
    CHECK_EQ(task->get_policy(), GraphTask::kPolicyMultiple);

    task->set_policy(GraphTask::kPolicyWaitAll);
    CHECK_EQ(task->get_policy(), GraphTask::kPolicyWaitAll);
  }

  TEST_CASE("is_condition_task is false for regular task") {
    auto task = GraphTask::create([] {});
    CHECK_FALSE(task->is_condition_task());
  }

  TEST_CASE("is_condition_task is true for condition task") {
    auto task = GraphTask::create_condition([] { return 0; });
    CHECK(task->is_condition_task());
  }

  TEST_CASE("named condition factory sets name and condition number") {
    auto task = GraphTask::create_condition("my_cond", [] { return 0; }, 2);
    CHECK(task->is_condition_task());
    CHECK_EQ(task->get_name(), "my_cond");
    CHECK_EQ(task->get_condition_number(), 2);
  }

  TEST_CASE("unnamed condition task has non-empty name") {
    auto task = GraphTask::create_condition([] { return 0; }, 3);
    CHECK(task->is_condition_task());
    CHECK_EQ(task->get_condition_number(), 3);
    CHECK_FALSE(task->get_name().empty());
  }

  TEST_CASE("get_condition_number and set_condition_number") {
    auto task = GraphTask::create("c", [] {}, 3);
    CHECK_EQ(task->get_condition_number(), 3);

    task->set_condition_number(5);
    CHECK_EQ(task->get_condition_number(), 5);
  }

  TEST_CASE("get_priority and set_priority") {
    auto task = GraphTask::create([] {});
    task->set_priority(42u);
    CHECK_EQ(task->get_priority(), 42u);
  }

  TEST_CASE("get_max_recursion_depth and set_max_recursion_depth") {
    auto task = GraphTask::create([] {});
    task->set_max_recursion_depth(128u);
    CHECK_EQ(task->get_max_recursion_depth(), 128u);
  }

  TEST_CASE("get_group_name and set_group_name") {
    auto task = GraphTask::create("t", [] {});
    task->set_group_name("my_group");
    CHECK_EQ(task->get_group_name(), "my_group");
  }

  TEST_CASE("has_cycle false for single node") {
    auto task = GraphTask::create("solo", [] {});
    CHECK_FALSE(task->has_cycle());
  }

  TEST_CASE("has_cycle false for linear chain a->b->c") {
    auto a = GraphTask::create("A", [] {});
    auto b = GraphTask::create("B", [] {});
    auto c = GraphTask::create("C", [] {});

    a->succeed(b);
    b->succeed(c);

    CHECK_FALSE(a->has_cycle());
  }

  TEST_CASE("has_cycle false for diamond DAG") {
    auto a = GraphTask::create("A", [] {});
    auto b = GraphTask::create("B", [] {});
    auto c = GraphTask::create("C", [] {});
    auto d = GraphTask::create("D", [] {});

    a->succeed(b);
    a->succeed(c);
    b->succeed(d);
    c->succeed(d);

    CHECK_FALSE(a->has_cycle());
  }

  TEST_CASE("back-edge creating cycle is rejected") {
    auto a = GraphTask::create("A", [] {});
    auto b = GraphTask::create("B", [] {});
    auto c = GraphTask::create("C", [] {});

    a->precede(b);
    b->precede(c);

    REQUIRE_FALSE(a->has_cycle());

    c->precede(a);

    CHECK_FALSE(a->has_cycle());
  }

  TEST_CASE("self-loop precede throws and leaves graph unchanged") {
    auto a = GraphTask::create("A", [] {});
    CHECK_THROWS(a->precede(a));
    CHECK(a->get_succeed_task_list().empty());
    CHECK(a->get_precede_task_list().empty());
  }

  TEST_CASE("precede cycle rejection leaves lists intact") {
    auto a = GraphTask::create("a", [] {});
    auto b = GraphTask::create("b", [] {});
    auto c = GraphTask::create("c", [] {});

    a->precede(b);
    b->precede(c);

    REQUIRE_EQ(a->get_succeed_task_list().size(), 1u);
    REQUIRE_EQ(b->get_succeed_task_list().size(), 1u);
    REQUIRE(c->get_succeed_task_list().empty());

    c->precede(a);

    CHECK_EQ(a->get_succeed_task_list().size(), 1u);
    CHECK_EQ(b->get_succeed_task_list().size(), 1u);
    CHECK(c->get_succeed_task_list().empty());
    CHECK(a->get_precede_task_list().empty());
  }

  TEST_CASE("succeed cycle rejection leaves lists intact") {
    auto a = GraphTask::create("a", [] {});
    auto b = GraphTask::create("b", [] {});
    auto c = GraphTask::create("c", [] {});

    a->precede(b);
    b->precede(c);

    a->succeed(c);

    CHECK_EQ(a->get_succeed_task_list().size(), 1u);
    CHECK_EQ(b->get_succeed_task_list().size(), 1u);
    CHECK(c->get_succeed_task_list().empty());
    CHECK(a->get_precede_task_list().empty());
  }

  TEST_CASE("invalid duplicate and missing edge mutations are ignored") {
    auto a = GraphTask::create("a", [] {});
    auto b = GraphTask::create("b", [] {});
    auto c = GraphTask::create("c", [] {});

    CHECK_THROWS(a->precede(nullptr));
    CHECK_THROWS(a->succeed(nullptr));
    CHECK_THROWS(a->remove_precede_task(nullptr));
    CHECK_THROWS(a->remove_succeed_task(nullptr));

    CHECK(a->get_succeed_task_list().empty());
    CHECK(a->get_precede_task_list().empty());

    a->precede(b);
    CHECK_THROWS(a->precede(b));
    a->succeed(c);
    CHECK_THROWS(a->succeed(c));

    CHECK_EQ(a->get_succeed_task_list().size(), 1u);
    CHECK_EQ(a->get_precede_task_list().size(), 1u);
    CHECK_EQ(b->get_precede_task_list().size(), 1u);
    CHECK_EQ(c->get_succeed_task_list().size(), 1u);

    CHECK_THROWS(a->remove_precede_task(c));
    CHECK_THROWS(a->remove_precede_task(a));
    CHECK_NOTHROW(a->remove_succeed_task(a));
    a->remove_succeed_task(b);
    CHECK_EQ(a->get_succeed_task_list().size(), 1u);
    CHECK_EQ(a->get_precede_task_list().size(), 1u);
  }

  TEST_CASE("precede and succeed list sizes after edge building") {
    auto a = GraphTask::create("A", [] {});
    auto b = GraphTask::create("B", [] {});
    auto c = GraphTask::create("C", [] {});

    a->succeed(b);
    a->succeed(c);

    CHECK_EQ(a->get_precede_task_list().size(), 2u);
    CHECK_EQ(b->get_succeed_task_list().size(), 1u);
    CHECK_EQ(c->get_succeed_task_list().size(), 1u);
  }

  TEST_CASE("remove_succeed_task removes edge from both sides") {
    auto a = GraphTask::create("A", [] {});
    auto b = GraphTask::create("B", [] {});

    a->succeed(b);
    REQUIRE_EQ(b->get_succeed_task_list().size(), 1u);

    a->remove_succeed_task(b);
    CHECK(b->get_succeed_task_list().empty());
    CHECK(a->get_precede_task_list().empty());
  }

  TEST_CASE("remove_precede_task removes edge from both sides") {
    auto a = GraphTask::create("A", [] {});
    auto b = GraphTask::create("B", [] {});

    b->precede(a);
    REQUIRE_EQ(b->get_succeed_task_list().size(), 1u);

    b->remove_precede_task(a);
    CHECK(b->get_succeed_task_list().empty());
  }

  TEST_CASE("cancel sets status to kStatusInActive without executing callback") {
    std::atomic<int> executed{0};
    auto task = GraphTask::create("cancelable", [&] { executed.store(1); });

    task->cancel();
    CHECK_EQ(task->get_status(), GraphTask::kStatusInActive);
    CHECK_EQ(executed.load(), 0);
  }

  TEST_CASE("export_to_dot retains children while external owners release them") {
    for (int round = 0; round < 32; ++round) {
      auto root = GraphTask::create("root", [] {});
      std::vector<std::shared_ptr<GraphTask>> children;
      for (int i = 0; i < 256; ++i) {
        auto child = GraphTask::create(std::to_string(i), [] {});
        root->precede(child);
        children.emplace_back(std::move(child));
      }

      std::atomic<bool> started{false};
      std::thread release([&] {
        while (!started.load()) {
          std::this_thread::yield();
        }
        for (auto& child : children) {
          child.reset();
          std::this_thread::yield();
        }
      });
      started.store(true);
      const auto dot = root->export_to_dot();
      release.join();
      CHECK(dot.find("digraph TaskGraph") != std::string::npos);
    }
  }

  TEST_CASE("export_to_dot is non-empty and contains digraph keyword") {
    auto a = GraphTask::create("node_alpha", [] {});
    auto b = GraphTask::create("node_beta", [] {});
    a->succeed(b);

    std::string dot = b->export_to_dot();
    CHECK_FALSE(dot.empty());
    CHECK(dot.find("digraph") != std::string::npos);
    CHECK(dot.find("node_alpha") != std::string::npos);
    CHECK(dot.find("node_beta") != std::string::npos);
  }

  TEST_CASE("export_to_dot for single node is non-empty") {
    auto task = GraphTask::create("standalone", [] {});
    CHECK_FALSE(task->export_to_dot().empty());
  }

  TEST_CASE("single task executes and transitions to done") {
    auto ran = std::make_shared<std::atomic<int>>(0);
    auto task = GraphTask::create("solo", [ran] { ran->store(1); });

    run_graph(task);

    CHECK_EQ(ran->load(), 1);
  }

  TEST_CASE("linear chain a->b->c executes in topological order") {
    auto order = std::make_shared<std::vector<int>>();
    auto mtx = std::make_shared<std::mutex>();

    auto ta = GraphTask::create("A", [order, mtx] {
      std::lock_guard lock(*mtx);
      order->push_back(0);
    });
    auto tb = GraphTask::create("B", [order, mtx] {
      std::lock_guard lock(*mtx);
      order->push_back(1);
    });
    auto tc = GraphTask::create("C", [order, mtx] {
      std::lock_guard lock(*mtx);
      order->push_back(2);
    });

    ta->precede(tb);
    tb->precede(tc);

    run_graph(ta);

    REQUIRE_EQ(order->size(), 3u);
    CHECK_EQ((*order)[0], 0);
    CHECK_EQ((*order)[1], 1);
    CHECK_EQ((*order)[2], 2);
  }

  TEST_CASE("fan-out a->b and a->c executes both children after a") {
    auto a_done = std::make_shared<std::atomic<int>>(0);
    auto b_done = std::make_shared<std::atomic<int>>(0);
    auto c_done = std::make_shared<std::atomic<int>>(0);

    auto ta = GraphTask::create("A", [a_done] { a_done->store(1); });
    auto tb = GraphTask::create("B", [a_done, b_done] {
      CHECK_EQ(a_done->load(), 1);
      b_done->store(1);
    });
    auto tc = GraphTask::create("C", [a_done, c_done] {
      CHECK_EQ(a_done->load(), 1);
      c_done->store(1);
    });

    ta->precede(tb);
    ta->precede(tc);

    run_graph(ta);

    CHECK_EQ(a_done->load(), 1);
    CHECK_EQ(b_done->load(), 1);
    CHECK_EQ(c_done->load(), 1);
  }

  TEST_CASE("kPolicyWaitAll join fires exactly once after all predecessors") {
    auto fired = std::make_shared<std::atomic<int>>(0);

    auto root = GraphTask::create("root", [] {});
    auto p1 = GraphTask::create("p1", [] {});
    auto p2 = GraphTask::create("p2", [] {});
    auto p3 = GraphTask::create("p3", [] {});
    auto sink = GraphTask::create("sink", [fired] { fired->fetch_add(1); });

    sink->set_policy(GraphTask::kPolicyWaitAll);
    root->precede(p1);
    root->precede(p2);
    root->precede(p3);
    p1->precede(sink);
    p2->precede(sink);
    p3->precede(sink);

    run_graph(root, 100);

    CHECK_EQ(sink->get_status(), GraphTask::kStatusDone);
    CHECK_EQ(fired->load(), 1);
  }

  TEST_CASE("diamond DAG executes all four tasks") {
    auto a_ran = std::make_shared<std::atomic<int>>(0);
    auto b_ran = std::make_shared<std::atomic<int>>(0);
    auto c_ran = std::make_shared<std::atomic<int>>(0);
    auto d_ran = std::make_shared<std::atomic<int>>(0);

    auto ta = GraphTask::create("A", [a_ran] { a_ran->store(1); });
    auto tb = GraphTask::create("B", [b_ran] { b_ran->store(1); });
    auto tc = GraphTask::create("C", [c_ran] { c_ran->store(1); });
    auto td = GraphTask::create("D", [d_ran] { d_ran->store(1); });

    td->set_policy(GraphTask::kPolicyWaitAll);
    ta->precede(tb);
    ta->precede(tc);
    tb->precede(td);
    tc->precede(td);

    run_graph(ta, 100);

    CHECK_EQ(a_ran->load(), 1);
    CHECK_EQ(b_ran->load(), 1);
    CHECK_EQ(c_ran->load(), 1);
    CHECK_EQ(d_ran->load(), 1);
  }

  TEST_CASE("condition branch 0 selected when callback returns 0") {
    auto branch0 = std::make_shared<std::atomic<int>>(0);
    auto branch1 = std::make_shared<std::atomic<int>>(0);

    auto cond = GraphTask::create_condition("cond", [] { return 0; }, 2);
    auto b0 = GraphTask::create("b0", [branch0] { branch0->store(1); });
    auto b1 = GraphTask::create("b1", [branch1] { branch1->store(1); });

    b1->set_condition_number(1);
    cond->precede(b0);
    cond->precede(b1);

    run_graph(cond);

    CHECK_EQ(branch0->load(), 1);
    CHECK_EQ(branch1->load(), 0);
  }

  TEST_CASE("condition branch 1 selected when callback returns 1") {
    auto branch0 = std::make_shared<std::atomic<int>>(0);
    auto branch1 = std::make_shared<std::atomic<int>>(0);

    auto cond = GraphTask::create_condition("cond", [] { return 1; }, 2);
    auto b0 = GraphTask::create("b0", [branch0] { branch0->store(1); });
    auto b1 = GraphTask::create("b1", [branch1] { branch1->store(1); });

    b1->set_condition_number(1);
    cond->precede(b0);
    cond->precede(b1);

    run_graph(cond);

    CHECK_EQ(branch0->load(), 0);
    CHECK_EQ(branch1->load(), 1);
  }

  TEST_CASE("condition out-of-range index skips all branches") {
    auto branch0 = std::make_shared<std::atomic<int>>(0);
    auto branch1 = std::make_shared<std::atomic<int>>(0);

    auto cond = GraphTask::create_condition("cond", [] { return 99; }, 2);
    auto b0 = GraphTask::create("b0", [branch0] { branch0->store(1); });
    auto b1 = GraphTask::create("b1", [branch1] { branch1->store(1); });

    b1->set_condition_number(1);
    cond->precede(b0);
    cond->precede(b1);

    run_graph(cond);

    CHECK_EQ(branch0->load(), 0);
    CHECK_EQ(branch1->load(), 0);
  }

  TEST_CASE("throwing condition callback gracefully disables all branches") {
    auto b0_ran = std::make_shared<std::atomic<int>>(0);
    auto b1_ran = std::make_shared<std::atomic<int>>(0);

    auto cond = GraphTask::create_condition("cond", []() -> int { throw std::runtime_error("boom"); }, 2);
    auto b0 = GraphTask::create("b0", [b0_ran] { b0_ran->store(1); });
    auto b1 = GraphTask::create("b1", [b1_ran] { b1_ran->store(1); });

    b1->set_condition_number(std::numeric_limits<int>::max());
    cond->precede(b0);
    cond->precede(b1);

    run_graph(cond);

    CHECK_EQ(cond->get_status(), GraphTask::kStatusDone);
    CHECK_EQ(b0_ran->load(), 0);
    CHECK_EQ(b1_ran->load(), 0);
  }

  TEST_CASE("operator --> builds chain with correct execution order") {
    auto order = std::make_shared<std::vector<int>>();
    auto mtx = std::make_shared<std::mutex>();

    auto ta = GraphTask::create("A", [order, mtx] {
      std::lock_guard lock(*mtx);
      order->push_back(0);
    });
    auto tb = GraphTask::create("B", [order, mtx] {
      std::lock_guard lock(*mtx);
      order->push_back(1);
    });
    auto tc = GraphTask::create("C", [order, mtx] {
      std::lock_guard lock(*mtx);
      order->push_back(2);
    });

    ta-- > tb-- > tc;  // NOLINT(bugprone-chained-comparison)

    run_graph(ta);

    REQUIRE_EQ(order->size(), 3u);
    CHECK_EQ((*order)[0], 0);
    CHECK_EQ((*order)[1], 1);
    CHECK_EQ((*order)[2], 2);
  }

  TEST_CASE("status transitions pending->running->done are observed") {
    auto statuses = std::make_shared<std::vector<GraphTask::Status>>();
    auto mtx = std::make_shared<std::mutex>();
    auto inside = std::make_shared<std::atomic<bool>>(false);
    auto release = std::make_shared<std::atomic<bool>>(false);

    auto task = GraphTask::create("status_track", [inside, release] {
      inside->store(true);
      while (!release->load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    });

    task->register_status_callback([statuses, mtx](const std::string&, GraphTask::Status s) {
      std::lock_guard lock(*mtx);
      statuses->push_back(s);
    });

    task->execute(&shared_pool());

    REQUIRE(common_test::wait_until([&inside] { return inside->load(); }, std::chrono::seconds(2)));

    GraphTask::Status mid = task->get_status();
    release->store(true);

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    auto has_status = [&statuses, &mtx](GraphTask::Status expected) {
      std::lock_guard lock(*mtx);
      return std::find(statuses->begin(), statuses->end(), expected) != statuses->end();
    };

    while (std::chrono::steady_clock::now() < deadline) {
      if (task->get_status() == GraphTask::kStatusDone && has_status(GraphTask::kStatusDone)) {
        break;
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    CHECK_EQ(mid, GraphTask::kStatusRunning);
    CHECK_EQ(task->get_status(), GraphTask::kStatusDone);

    std::lock_guard lock(*mtx);
    bool has_running = false;
    bool has_done = false;
    for (auto s : *statuses) {
      if (s == GraphTask::kStatusRunning) {
        has_running = true;
      }

      if (s == GraphTask::kStatusDone) {
        has_done = true;
      }
    }
    CHECK(has_running);
    CHECK(has_done);
  }

  TEST_CASE("register_status_callback returns unique non-zero ids") {
    auto task = GraphTask::create("uniq", [] {});
    std::unordered_set<uint32_t> ids;

    for (int i = 0; i < 256; ++i) {
      uint32_t id = task->register_status_callback([](const std::string&, GraphTask::Status) {});
      REQUIRE_NE(id, 0u);
      CHECK(ids.insert(id).second);
    }

    for (uint32_t id : ids) {
      CHECK(task->unregister_status_callback(id));
    }
  }

  TEST_CASE("register_status_callback returns 0 for empty callback") {
    auto task = GraphTask::create("empty_cb", [] {});
    GraphTask::StatusCallback empty;
    uint32_t id = task->register_status_callback(std::move(empty));
    CHECK_EQ(id, 0u);
  }

  TEST_CASE("unregister_status_callback removes specific subscriber") {
    auto subA = std::make_shared<std::atomic<int>>(0);
    auto subB = std::make_shared<std::atomic<int>>(0);
    auto task = GraphTask::create("unreg", [] {});

    uint32_t id_a =
        task->register_status_callback([subA](const std::string&, GraphTask::Status) { subA->fetch_add(1); });
    task->register_status_callback([subB](const std::string&, GraphTask::Status) { subB->fetch_add(1); });

    CHECK(task->unregister_status_callback(id_a));
    CHECK_FALSE(task->unregister_status_callback(id_a));

    run_graph(task);

    CHECK_EQ(subA->load(), 0);
    CHECK(subB->load() >= 1);
  }

  TEST_CASE("multiple status subscribers all fire") {
    auto subA = std::make_shared<std::atomic<int>>(0);
    auto subB = std::make_shared<std::atomic<int>>(0);
    auto task = GraphTask::create("multi_sub", [] {});

    task->register_status_callback([subA](const std::string&, GraphTask::Status) { subA->fetch_add(1); });
    task->register_status_callback([subB](const std::string&, GraphTask::Status) { subB->fetch_add(1); });

    run_graph(task);

    CHECK(subA->load() >= 1);
    CHECK_EQ(subA->load(), subB->load());
  }

  TEST_CASE("reentrant cancellation supersedes pending notifications") {
    ManualGraphEngine engine;
    std::vector<GraphTask::Status> statuses;
    auto root = GraphTask::create([] {});
    auto child = GraphTask::create([] { FAIL("cancelled child ran"); });
    root->precede(child);
    root->register_status_callback([child](const std::string&, GraphTask::Status status) {
      if (status == GraphTask::kStatusPending) {
        child->cancel();
      }
    });
    child->register_status_callback(
        [&statuses](const std::string&, GraphTask::Status status) { statuses.push_back(status); });

    root->execute(&engine);
    engine.drain();

    CHECK_EQ(child->get_status(), GraphTask::kStatusInActive);
    CHECK(statuses == std::vector<GraphTask::Status>{GraphTask::kStatusInActive});
  }

  TEST_CASE("reentrant execution supersedes cancellation notifications") {
    ManualGraphEngine engine;
    std::vector<GraphTask::Status> statuses;
    auto root = GraphTask::create([] {});
    auto child = GraphTask::create([] {});
    root->precede(child);
    root->register_status_callback([&root, &engine](const std::string&, GraphTask::Status status) {
      if (status == GraphTask::kStatusInActive) {
        root->execute(&engine);
      }
    });
    child->register_status_callback(
        [&statuses](const std::string&, GraphTask::Status status) { statuses.push_back(status); });

    root->execute(&engine);
    root->cancel();
    CHECK(statuses == std::vector<GraphTask::Status>{GraphTask::kStatusPending, GraphTask::kStatusPending});
    engine.drain();
    CHECK_EQ(child->get_status(), GraphTask::kStatusDone);
  }

  TEST_CASE("status callback snapshots survive reentrant subscription changes") {
    ManualGraphEngine engine;
    auto task = GraphTask::create("snapshot", [] {});
    int removed_calls = 0;
    int original_calls = 0;
    std::vector<GraphTask::Status> added_statuses;
    uint32_t id = task->register_status_callback([&](const std::string&, GraphTask::Status status) {
      CHECK(status == GraphTask::kStatusPending);
      ++removed_calls;
      CHECK(task->unregister_status_callback(id));
      task->clear_status_callbacks();
      task->register_status_callback(
          [&](const std::string&, GraphTask::Status next) { added_statuses.push_back(next); });
    });
    task->register_status_callback([&](const std::string&, GraphTask::Status) { ++original_calls; });

    task->execute(&engine);
    engine.drain();

    CHECK(removed_calls == 1);
    CHECK(original_calls == 1);
    CHECK(added_statuses == std::vector<GraphTask::Status>{GraphTask::kStatusRunning, GraphTask::kStatusDone});
  }

  TEST_CASE("throwing task callback does not block downstream task") {
    auto downstream_ran = std::make_shared<std::atomic<int>>(0);
    auto a = GraphTask::create("A", [] { throw std::runtime_error("boom"); });
    auto b = GraphTask::create("B", [downstream_ran] { downstream_ran->store(1); });

    a->precede(b);
    run_graph(a);

    CHECK_EQ(a->get_status(), GraphTask::kStatusDone);
    CHECK_EQ(downstream_ran->load(), 1);
  }

  TEST_CASE("non-std task and condition exceptions are isolated") {
    auto downstream_ran = std::make_shared<std::atomic<int>>(0);
    auto task = GraphTask::create("throw_int", [] { throw 7; });
    auto downstream = GraphTask::create("downstream", [downstream_ran] { downstream_ran->store(1); });
    task->precede(downstream);

    run_graph(task);

    CHECK_EQ(task->get_status(), GraphTask::kStatusDone);
    CHECK_EQ(downstream_ran->load(), 1);

    auto branch_ran = std::make_shared<std::atomic<int>>(0);
    auto cond = GraphTask::create_condition("cond_throw_int", []() -> int { throw 9; }, 1);
    auto branch = GraphTask::create("branch", [branch_ran] { branch_ran->store(1); });
    cond->precede(branch);

    run_graph(cond);

    CHECK_EQ(cond->get_status(), GraphTask::kStatusDone);
    CHECK_EQ(branch_ran->load(), 0);
  }

  TEST_CASE("throwing status callback does not prevent remaining subscribers") {
    auto throwing_calls = std::make_shared<std::atomic<int>>(0);
    auto safe_calls = std::make_shared<std::atomic<int>>(0);
    auto task = GraphTask::create("throw_sub", [] {});

    task->register_status_callback([throwing_calls](const std::string&, GraphTask::Status) {
      throwing_calls->fetch_add(1);
      throw std::runtime_error("boom");
    });
    task->register_status_callback([safe_calls](const std::string&, GraphTask::Status) { safe_calls->fetch_add(1); });

    run_graph(task);

    CHECK_EQ(task->get_status(), GraphTask::kStatusDone);
    CHECK(throwing_calls->load() >= 1);
    CHECK_EQ(safe_calls->load(), throwing_calls->load());
  }

  TEST_CASE("non-std status callback exception does not prevent remaining subscribers") {
    auto throwing_calls = std::make_shared<std::atomic<int>>(0);
    auto safe_calls = std::make_shared<std::atomic<int>>(0);
    auto task = GraphTask::create("throw_int_sub", [] {});

    task->register_status_callback([throwing_calls](const std::string&, GraphTask::Status) {
      throwing_calls->fetch_add(1);
      throw 11;
    });
    task->register_status_callback([safe_calls](const std::string&, GraphTask::Status) { safe_calls->fetch_add(1); });

    run_graph(task);

    CHECK_EQ(task->get_status(), GraphTask::kStatusDone);
    CHECK(throwing_calls->load() >= 1);
    CHECK_EQ(safe_calls->load(), throwing_calls->load());
  }

  TEST_CASE("execute cancels task when engine rejects post") {
    auto task = GraphTask::create("reject_post", [] {});
    RejectEngine engine;

    task->execute(&engine);

    CHECK_EQ(task->get_status(), GraphTask::kStatusInActive);
  }

  TEST_CASE("a copied graph callback stays pending until execution or the last copy is dropped") {
    struct CopyingEngine final {
      std::function<void()> pending;

      void post_task(std::function<void()>&& callback) { pending = std::move(callback); }
    } engine;

    auto task = GraphTask::create("copied", [] {});
    task->execute(&engine);
    auto copy = engine.pending;
    engine.pending = nullptr;
    CHECK_EQ(task->get_status(), GraphTask::kStatusPending);

    SUBCASE("executed") {
      copy();
      copy = nullptr;
      CHECK_EQ(task->get_status(), GraphTask::kStatusDone);
    }

    SUBCASE("discarded") {
      copy = nullptr;
      CHECK_EQ(task->get_status(), GraphTask::kStatusInActive);
    }
  }

  TEST_CASE("cancel cascades to reachable successors") {
    auto a = GraphTask::create("a", [] {});
    auto b = GraphTask::create("b", [] {});
    auto c = GraphTask::create("c", [] {});

    a->precede(b);
    b->precede(c);

    a->cancel();

    CHECK_EQ(a->get_status(), GraphTask::kStatusInActive);
    CHECK_EQ(b->get_status(), GraphTask::kStatusInActive);
    CHECK_EQ(c->get_status(), GraphTask::kStatusInActive);
  }

  TEST_CASE("cancel after a completed run resets every node to inactive") {
    auto a = GraphTask::create("a", [] {});
    auto b = GraphTask::create("b", [] {});
    auto c = GraphTask::create("c", [] {});

    a->precede(b);
    b->precede(c);

    run_graph(a, 100);
    REQUIRE_EQ(c->get_status(), GraphTask::kStatusDone);

    a->cancel();

    CHECK_EQ(a->get_status(), GraphTask::kStatusInActive);
    CHECK_EQ(b->get_status(), GraphTask::kStatusInActive);
    CHECK_EQ(c->get_status(), GraphTask::kStatusInActive);
  }

  TEST_CASE("clear_status_callbacks stops further notifications") {
    auto task = GraphTask::create("t", [] {});
    auto count = std::make_shared<std::atomic<int>>(0);

    task->register_status_callback([count](const std::string&, GraphTask::Status) { count->fetch_add(1); });
    task->clear_status_callbacks();

    run_graph(task, 100);

    CHECK_EQ(count->load(), 0);
  }

  TEST_CASE("kPolicyMultiple successor is invoked through the multi-policy schedule path") {
    auto ran = std::make_shared<std::atomic<int>>(0);

    auto a = GraphTask::create("a", [] {});
    auto b = GraphTask::create("b", [ran] { ran->fetch_add(1); });
    b->set_policy(GraphTask::kPolicyMultiple);
    a->precede(b);

    run_graph(a, 100);

    CHECK(ran->load() >= 1);
  }

  TEST_CASE("condition skip cascades to the unselected branch's successors") {
    auto b0_ran = std::make_shared<std::atomic<int>>(0);
    auto b0_child_ran = std::make_shared<std::atomic<int>>(0);
    auto b1_ran = std::make_shared<std::atomic<int>>(0);
    auto b1_child_ran = std::make_shared<std::atomic<int>>(0);

    auto cond = GraphTask::create_condition("cond", [] { return 0; }, 2);
    auto b0 = GraphTask::create("b0", [b0_ran] { b0_ran->fetch_add(1); });
    auto b0_child = GraphTask::create("b0_child", [b0_child_ran] { b0_child_ran->fetch_add(1); });
    auto b1 = GraphTask::create("b1", [b1_ran] { b1_ran->fetch_add(1); });
    auto b1_child = GraphTask::create("b1_child", [b1_child_ran] { b1_child_ran->fetch_add(1); });

    b1->set_condition_number(1);
    cond->precede(b0);
    cond->precede(b1);
    b0->precede(b0_child);
    b1->precede(b1_child);

    run_graph(cond, 100);

    CHECK_EQ(b0_ran->load(), 1);
    CHECK_EQ(b0_child_ran->load(), 1);
    CHECK_EQ(b1_ran->load(), 0);
    CHECK_EQ(b1_child_ran->load(), 0);
  }

  TEST_CASE("has_cycle reports a cycle when the recursion depth limit is exceeded") {
    auto a = GraphTask::create("a", [] {});
    auto b = GraphTask::create("b", [] {});
    auto c = GraphTask::create("c", [] {});
    auto d = GraphTask::create("d", [] {});

    a->precede(b);
    b->precede(c);
    c->precede(d);

    a->set_max_recursion_depth(1);

    auto detect_cycle = [&a] { (void)a->has_cycle(); };
    CHECK_THROWS_AS(detect_cycle(), std::runtime_error);

    ManualGraphEngine engine;
    CHECK_THROWS_AS(a->execute(&engine), std::runtime_error);
    CHECK(engine.pending.empty());
  }

  TEST_CASE("export_to_dot encodes condition group and policy styling") {
    auto cond = GraphTask::create_condition("selector", [] { return 0; });
    auto multiple = GraphTask::create("multi_node", [] {});
    auto waitall = GraphTask::create("wait_node", [] {});

    multiple->set_policy(GraphTask::kPolicyMultiple);
    waitall->set_policy(GraphTask::kPolicyWaitAll);
    multiple->set_group_name("groupA");
    waitall->set_group_name("groupA");

    cond->precede(multiple);
    cond->precede(waitall);

    std::string dot = cond->export_to_dot();

    CHECK_NE(dot.find("style=dashed, arrowhead=vee"), std::string::npos);
    CHECK_NE(dot.find("shape=diamond"), std::string::npos);
    CHECK_NE(dot.find("subgraph cluster_groupA"), std::string::npos);
    CHECK_NE(dot.find("[Multiple]"), std::string::npos);
    CHECK_NE(dot.find("[Waitfor]"), std::string::npos);
  }

  TEST_CASE("single-thread engine submits a deep cross-branch join in topological order") {
    auto deep_ran = std::make_shared<std::atomic<int>>(0);
    auto join_ran = std::make_shared<std::atomic<int>>(0);

    auto root = GraphTask::create("root", [] {});
    auto branch_a = GraphTask::create("branch_a", [] {});
    auto branch_b = GraphTask::create("branch_b", [] {});
    auto deep = GraphTask::create("deep", [deep_ran] { deep_ran->store(1); });
    auto join = GraphTask::create("join", [deep_ran, join_ran] { join_ran->store(deep_ran->load()); });

    join->set_policy(GraphTask::kPolicyWaitAll);
    root->precede(branch_a);
    root->precede(branch_b);
    branch_a->precede(deep);
    deep->precede(join);
    branch_b->precede(join);

    run_graph(root, 100);

    CHECK_EQ(deep_ran->load(), 1);
    CHECK_EQ(join_ran->load(), 1);
    CHECK_EQ(join->get_status(), GraphTask::kStatusDone);
  }

  TEST_CASE("dropped branch preserves completed kPolicyOnce sink and unblocks kPolicyWaitAll across epochs") {
    struct SelectiveDropExecutor final {
      bool drop_slow{false};
      bool drop_all_branches{false};
      int call_idx{0};
      std::vector<GraphTask::Callback> queue;

      bool post_task(GraphTask::Callback&& fn) {
        const int idx = ++call_idx;

        if (drop_all_branches && (idx == 2 || idx == 3)) {
          return false;
        }

        if (drop_slow && idx == 3) {
          return false;
        }

        queue.push_back(std::move(fn));
        return true;
      }

      void drain() {
        for (size_t i = 0U; i < queue.size(); ++i) {
          auto cb = std::move(queue[i]);

          if (cb) {
            cb();
          }
        }

        queue.clear();
      }
    };

    {
      auto sink_runs = std::make_shared<std::atomic<int>>(0);
      auto root = GraphTask::create("root_once", [] {});
      auto fast = GraphTask::create("fast_once", [] {});
      auto slow = GraphTask::create("slow_once", [] {});
      auto sink = GraphTask::create("sink_once", [sink_runs] { sink_runs->fetch_add(1); });
      sink->set_policy(GraphTask::kPolicyOnce);

      root->precede(fast);
      root->precede(slow);
      fast->precede(sink);
      slow->precede(sink);

      SelectiveDropExecutor exec_drop_one;
      exec_drop_one.drop_slow = true;
      root->execute(&exec_drop_one);
      exec_drop_one.drain();

      CHECK_EQ(sink_runs->load(), 1);
      CHECK_EQ(fast->get_status(), GraphTask::kStatusDone);
      CHECK_EQ(slow->get_status(), GraphTask::kStatusInActive);
      CHECK_EQ(sink->get_status(), GraphTask::kStatusDone);

      SelectiveDropExecutor exec_drop_both;
      exec_drop_both.drop_all_branches = true;
      root->execute(&exec_drop_both);
      exec_drop_both.drain();

      CHECK_EQ(sink_runs->load(), 1);
      CHECK_EQ(fast->get_status(), GraphTask::kStatusInActive);
      CHECK_EQ(slow->get_status(), GraphTask::kStatusInActive);
      CHECK_EQ(sink->get_status(), GraphTask::kStatusInActive);
    }

    {
      auto join_runs = std::make_shared<std::atomic<int>>(0);
      auto root = GraphTask::create("root_wait", [] {});
      auto b1 = GraphTask::create("b1_wait", [] {});
      auto b2 = GraphTask::create("b2_wait", [] {});
      auto join = GraphTask::create("join_wait", [join_runs] { join_runs->fetch_add(1); });
      join->set_policy(GraphTask::kPolicyWaitAll);

      root->precede(b1);
      root->precede(b2);
      b1->precede(join);
      b2->precede(join);

      SelectiveDropExecutor exec_fail;
      exec_fail.drop_slow = true;
      root->execute(&exec_fail);
      exec_fail.drain();

      CHECK_EQ(join_runs->load(), 0);
      CHECK_EQ(join->get_status(), GraphTask::kStatusInActive);

      SelectiveDropExecutor exec_stale;
      root->execute(&exec_stale);
      REQUIRE_EQ(exec_stale.queue.size(), 1U);
      auto stale_runner = std::move(exec_stale.queue[0]);
      exec_stale.queue.clear();

      SelectiveDropExecutor exec_ok;
      root->execute(&exec_ok);
      stale_runner();
      stale_runner = GraphTask::Callback{};
      exec_ok.drain();

      CHECK_EQ(join_runs->load(), 1);
      CHECK_EQ(join->get_status(), GraphTask::kStatusDone);
    }

    {
      ManualGraphEngine engine1;
      ManualGraphEngine engine2;
      int pass_idx = 0;
      int b0_runs = 0;
      int b1_runs = 0;

      auto cond = GraphTask::create_condition("reentrant_cond", [&] { return pass_idx++; });
      auto b0 = GraphTask::create("b0_reentrant", [&] { ++b0_runs; }, 0);
      auto b1 = GraphTask::create("b1_reentrant", [&] { ++b1_runs; }, 1);
      cond->precede(b0);
      cond->precede(b1);

      int done_calls = 0;
      auto restart = [&cond, &engine2, &done_calls](const std::string&, GraphTask::Status st) {
        if (st == GraphTask::kStatusDone && ++done_calls == 1) {
          cond->execute(&engine2);
        }
      };
      (void)cond->register_status_callback(restart);
      (void)cond->register_status_callback(std::move(restart));

      cond->execute(&engine1);
      engine1.drain();
      CHECK(engine1.pending.empty());
      CHECK_EQ(b0_runs, 0);
      CHECK_EQ(done_calls, 2);

      engine2.drain();
      CHECK_EQ(done_calls, 4);
      CHECK_EQ(b0_runs, 0);
      CHECK_EQ(b1_runs, 1);
      CHECK_EQ(b0->get_status(), GraphTask::kStatusInActive);
      CHECK_EQ(b1->get_status(), GraphTask::kStatusDone);
    }

    {
      ManualGraphEngine engine1;
      ManualGraphEngine engine2;
      int a_runs = 0;
      int b_runs = 0;

      auto node_a = GraphTask::create("pending_reentry_a", [&] { ++a_runs; });
      auto node_b = GraphTask::create("pending_reentry_b", [&] { ++b_runs; });
      node_a->precede(node_b);

      bool reentered_on_pending = false;
      (void)node_a->register_status_callback([&](const std::string&, GraphTask::Status st) {
        if (st == GraphTask::kStatusPending && !reentered_on_pending) {
          reentered_on_pending = true;
          node_a->execute(&engine2);
        }
      });

      node_a->execute(&engine1);
      CHECK(engine1.pending.empty());
      REQUIRE_EQ(engine2.pending.size(), 1U);
      engine2.drain();
      CHECK_EQ(a_runs, 1);
      CHECK_EQ(b_runs, 1);
      CHECK_EQ(node_a->get_status(), GraphTask::kStatusDone);
      CHECK_EQ(node_b->get_status(), GraphTask::kStatusDone);
    }

    {
      ManualGraphEngine engine;
      int ran = 0;
      auto task = GraphTask::create("cancel_queued", [&] { ++ran; });
      task->execute(&engine);
      REQUIRE_EQ(engine.pending.size(), 1U);
      task->cancel();
      engine.drain();
      CHECK_EQ(ran, 0);
      CHECK_EQ(task->get_status(), GraphTask::kStatusInActive);
    }
  }
}

// NOLINTEND
