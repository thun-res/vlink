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

#include "./impl/publisher_impl.h"

#include <doctest/doctest.h>

#include <atomic>
#include <thread>

#include "../common_test.h"

namespace {

class TestPublisher : public PublisherImpl {
 public:
  TestPublisher() { init_state.store(InitState::kReady, std::memory_order_relaxed); }
  ~TestPublisher() override = default;

  void init() override {}
  void deinit() override {}

  bool has_subscribers() const override {
    has_subscriber_checks_.fetch_add(1, std::memory_order_relaxed);
    return has_subs_.load();
  }

  bool write(const Bytes& msg) override {
    (void)msg;

    ++write_count;
    return true;
  }

  void set_has_subs(bool v) { has_subs_ = v; }

  int has_subscriber_checks() const { return has_subscriber_checks_.load(std::memory_order_relaxed); }

  int write_count{0};

 private:
  std::atomic_bool has_subs_{false};
  mutable std::atomic<int> has_subscriber_checks_{0};
};

}  // namespace

TEST_SUITE("impl-PublisherImpl") {
  TEST_CASE("constructor sets kPublisher role") {
    TestPublisher pub;

    CHECK_EQ(pub.impl_type, kPublisher);
  }

  TEST_CASE("has_subscribers returns false on default construction") {
    TestPublisher pub;

    CHECK_FALSE(pub.has_subscribers());
  }

  TEST_CASE("detect_subscribers does not fire when no subscribers present") {
    TestPublisher pub;
    bool called = false;

    pub.detect_subscribers([&](bool) { called = true; });

    CHECK_FALSE(called);
  }

  TEST_CASE("an idle publisher ignores cached subscribers and late updates") {
    TestPublisher pub;
    pub.set_has_subs(true);
    pub.update_subscribers();

    pub.init_state.store(NodeImpl::InitState::kIdle, std::memory_order_release);
    int calls = 0;
    pub.detect_subscribers([&](bool) { ++calls; });
    pub.reset_subscribers();
    pub.update_subscribers();
    CHECK_EQ(calls, 0);

    pub.init_state.store(NodeImpl::InitState::kReady, std::memory_order_release);
    pub.update_subscribers();
    CHECK_EQ(calls, 1);
  }

  TEST_CASE("detect_subscribers fires immediately when subscribers already present") {
    TestPublisher pub;
    pub.set_has_subs(true);
    pub.update_subscribers();

    bool called = false;
    bool value = false;

    pub.detect_subscribers([&](bool v) {
      called = true;
      value = v;
    });

    CHECK(called);
    CHECK(value);
  }

  TEST_CASE("detect_subscribers keeps the active callback alive while replacing it") {
    TestPublisher pub;
    int old_count = 0;
    int new_count = 0;
    pub.detect_subscribers([&pub, &old_count, &new_count](bool subscribed) {
      if (!subscribed) {
        pub.detect_subscribers([&new_count](bool) { ++new_count; });
      }

      ++old_count;
    });

    pub.set_has_subs(true);
    pub.update_subscribers();
    pub.set_has_subs(false);
    pub.update_subscribers();
    CHECK(old_count == 2);
    CHECK(new_count == 0);

    pub.set_has_subs(true);
    pub.update_subscribers();
    pub.set_has_subs(false);
    pub.update_subscribers();
    CHECK(old_count == 2);
    CHECK(new_count == 2);
  }

  TEST_CASE("DDS callback replacement cancels queued notifications during synchronous replay") {
    for (auto type : {TransportType::kDds, TransportType::kDdsc, TransportType::kDdsr}) {
      MessageLoop loop;
      TestPublisher pub;
      pub.transport_type = type;
      REQUIRE(pub.attach(&loop));
      int old_count = 0;
      int new_count = 0;
      pub.detect_subscribers([&](bool) { ++old_count; });
      pub.set_has_subs(true);
      pub.update_subscribers();
      REQUIRE_EQ(loop.get_task_count(), 1U);

      pub.detect_subscribers([&loop, &new_count, calls = 0](bool subscribed) mutable {
        CHECK_EQ(++calls, 1);
        new_count += subscribed ? 1 : -1;
        if (subscribed) {
          CHECK(loop.spin_once(false));
        }
      });

      CHECK_EQ(old_count, 0);
      CHECK_EQ(new_count, 1);
      pub.set_has_subs(false);
      pub.update_subscribers();
      REQUIRE(loop.spin_once(false));
      CHECK_EQ(new_count, 0);
    }
  }

  TEST_CASE("clearing an active DDS callback also cancels its queued disconnect") {
    MessageLoop loop;
    TestPublisher pub;
    pub.transport_type = TransportType::kDds;
    REQUIRE(pub.attach(&loop));
    pub.set_has_subs(true);
    pub.update_subscribers();

    int count = 0;
    pub.detect_subscribers([&](bool connected) {
      ++count;
      if (connected) {
        pub.set_has_subs(false);
        pub.update_subscribers();
        pub.detect_subscribers(nullptr);
        CHECK(loop.spin_once(false));
      }
    });
    CHECK_EQ(count, 1);
  }

  TEST_CASE("detect_subscribers can clear a callback while already subscribed") {
    TestPublisher pub;
    pub.set_has_subs(true);
    pub.update_subscribers();

    int count = 0;
    pub.detect_subscribers([&](bool) { ++count; });
    CHECK(count == 1);
    pub.detect_subscribers(nullptr);

    pub.set_has_subs(false);
    pub.update_subscribers();
    pub.set_has_subs(true);
    pub.update_subscribers();
    CHECK(count == 1);
  }

  TEST_CASE("update_subscribers fires callback when subscriber state changes") {
    TestPublisher pub;
    int count = 0;
    bool last = false;

    pub.detect_subscribers([&](bool v) {
      ++count;
      last = v;
    });

    pub.set_has_subs(true);
    pub.update_subscribers();

    CHECK_EQ(count, 1);
    CHECK(last);

    pub.set_has_subs(false);
    pub.update_subscribers();

    CHECK_EQ(count, 2);
    CHECK_FALSE(last);
  }

  TEST_CASE("update_subscribers is no-op when state unchanged") {
    TestPublisher pub;
    int count = 0;

    pub.detect_subscribers([&](bool) { ++count; });

    pub.update_subscribers();
    pub.update_subscribers();

    CHECK_EQ(count, 0);
  }

  TEST_CASE("wait_for_subscribers returns true immediately when already subscribed") {
    TestPublisher pub;
    pub.set_has_subs(true);

    CHECK(pub.wait_for_subscribers(100ms));
  }

  TEST_CASE("wait_for_subscribers times out when no subscribers appear") {
    TestPublisher pub;

    bool result = pub.wait_for_subscribers(50ms);

    CHECK_FALSE(result);
  }

  TEST_CASE("wait_for_subscribers does not query transport state under its wait lock") {
    TestPublisher pub;

    CHECK_FALSE(pub.wait_for_subscribers(20ms));
    CHECK_EQ(pub.has_subscriber_checks(), 1);
  }

  TEST_CASE("wait_for_subscribers rechecks a stale discovery state") {
    TestPublisher pub;
    int callbacks = 0;
    pub.detect_subscribers([&](bool) { ++callbacks; });

    pub.set_has_subs(true);
    pub.update_subscribers();
    pub.set_has_subs(false);

    CHECK_FALSE(pub.wait_for_subscribers(20ms));

    const int checks = pub.has_subscriber_checks();
    bool connected = false;
    std::thread waiter([&]() { connected = pub.wait_for_subscribers(2s); });

    CHECK(common_test::wait_until([&]() { return pub.has_subscriber_checks() >= checks + 3; }, 1s));
    pub.set_has_subs(true);
    waiter.join();

    CHECK(connected);
    CHECK_EQ(callbacks, 1);
  }

  TEST_CASE("wait_for_subscribers returns true when subscriber appears mid-wait") {
    TestPublisher pub;

    std::thread t([&] {
      std::this_thread::sleep_for(20ms);
      pub.set_has_subs(true);
      pub.update_subscribers();
    });

    bool result = pub.wait_for_subscribers(500ms);
    t.join();

    CHECK(result);
  }

  TEST_CASE("interrupt sets interrupted flag and unblocks wait") {
    TestPublisher pub;

    std::thread t([&] {
      std::this_thread::sleep_for(20ms);
      pub.interrupt();
    });

    pub.wait_for_subscribers(2000ms);
    t.join();

    CHECK(pub.is_interrupted());
  }

  TEST_CASE("write(IntraData) returns false in base implementation") {
    TestPublisher pub;
    IntraData data = std::make_shared<IntraDataType>();

    bool result = static_cast<PublisherImpl&>(pub).write(data);

    CHECK_FALSE(result);
  }

  TEST_CASE("rvalue write defaults to the transport byte writer") {
    TestPublisher pub;
    PublisherImpl& impl = pub;

    CHECK(impl.write(Bytes::from_string("payload")));
    CHECK_EQ(pub.write_count, 1);
  }

  TEST_CASE("write(Bytes) delegates to subclass override") {
    TestPublisher pub;
    Bytes msg = Bytes::create(4);

    pub.write(msg);

    CHECK_EQ(pub.write_count, 1);
  }

  TEST_CASE("multiple writes increment write_count independently") {
    TestPublisher pub;
    Bytes msg = Bytes::create(8);

    for (int i = 0; i < 10; ++i) {
      pub.write(msg);
    }

    CHECK_EQ(pub.write_count, 10);
  }

  TEST_CASE("write with empty bytes does not crash") {
    TestPublisher pub;
    Bytes empty;

    pub.write(empty);

    CHECK_EQ(pub.write_count, 1);
  }

  TEST_CASE("detect_subscribers callback fires on transition true then false") {
    TestPublisher pub;
    std::vector<bool> events;

    pub.detect_subscribers([&](bool v) { events.push_back(v); });

    pub.set_has_subs(true);
    pub.update_subscribers();
    pub.set_has_subs(false);
    pub.update_subscribers();

    REQUIRE_EQ(events.size(), 2u);
    CHECK(events[0]);
    CHECK_FALSE(events[1]);
  }

  TEST_CASE("detect_subscribers replaces previous callback") {
    TestPublisher pub;
    int first_count = 0;
    int second_count = 0;

    pub.detect_subscribers([&](bool) { ++first_count; });
    pub.detect_subscribers([&](bool) { ++second_count; });

    pub.set_has_subs(true);
    pub.update_subscribers();

    CHECK_EQ(first_count, 0);
    CHECK_EQ(second_count, 1);
  }

  TEST_CASE("concurrent update_subscribers calls are safe") {
    TestPublisher pub;
    std::atomic<int> count{0};

    pub.detect_subscribers([&](bool) { count.fetch_add(1, std::memory_order_relaxed); });

    pub.set_has_subs(true);

    std::vector<std::thread> threads;
    threads.reserve(4);

    for (int i = 0; i < 4; ++i) {
      threads.emplace_back([&] { pub.update_subscribers(); });
    }

    for (auto& t : threads) {
      t.join();
    }

    CHECK(count.load() >= 1);
  }

  TEST_CASE("reset_interrupted clears interrupted flag") {
    TestPublisher pub;

    pub.interrupt();
    CHECK(pub.is_interrupted());

    pub.reset_interrupted();
    CHECK_FALSE(pub.is_interrupted());
  }

  TEST_CASE("wait_for_subscribers with negative timeout blocks until subscriber") {
    TestPublisher pub;

    std::thread t([&] {
      std::this_thread::sleep_for(30ms);
      pub.set_has_subs(true);
      pub.update_subscribers();
    });

    bool result = pub.wait_for_subscribers(-1ms);
    t.join();

    CHECK(result);
  }

  TEST_CASE("impl_type is kPublisher not kSubscriber or other roles") {
    TestPublisher pub;

    CHECK_NE(pub.impl_type, kSubscriber);
    CHECK_NE(pub.impl_type, kServer);
    CHECK_NE(pub.impl_type, kClient);
    CHECK_EQ(pub.impl_type, kPublisher);
  }

  TEST_CASE("set_property and get_property persist on publisher") {
    TestPublisher pub;

    pub.set_property("custom.key", "custom.value");
    CHECK_EQ(pub.get_property("custom.key"), "custom.value");
  }

  TEST_CASE("get_property returns empty for unset key") {
    TestPublisher pub;

    CHECK(pub.get_property("nonexistent.key").empty());
  }
}

// NOLINTEND
