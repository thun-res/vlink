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

#include "./impl/abstract_factory.h"

#include <doctest/doctest.h>

#include <future>
#include <memory>

#include "../common_test.h"
#include "./impl/calculate_sample.h"

namespace {

class FactoryTestNode final : public NodeImpl {
 public:
  FactoryTestNode() : NodeImpl(kSubscriber) {}

  void init() override {}
  void deinit() override {}
};

class FactoryTestObject final : public AbstractObject<int> {
 public:
  FactoryTestObject() = default;
  ~FactoryTestObject() override = default;
};

}  // namespace

TEST_SUITE("impl-AbstractFactory") {
  TEST_CASE("tracking can change while a subscriber callback is running") {
    FactoryTestObject receiver;
    CalculateSample sample(false);
    CalculateSample::Tracking tracking;
    FactoryTestNode owner;
    REQUIRE(receiver.add_impl(&owner));
    tracking.set_receiver(&sample);

    std::future<void> change;
    REQUIRE(receiver.register_msg_callback(&owner, [&](const Bytes&) {
      change = std::async(std::launch::async, [&tracking] { tracking.set_enabled(true); });
      CHECK(change.wait_for(1s) == std::future_status::ready);
    }));
    REQUIRE(receiver.invoke_msg_callback(&owner, Bytes{}));
    change.get();
    CHECK(tracking.is_enabled());
    CHECK(sample.is_enabled());
    tracking.set_receiver(nullptr);
    CHECK_FALSE(sample.is_enabled());
  }

  TEST_CASE("owner dispatch preserves mutable callback state and cancels after removal") {
    FactoryTestObject object;
    FactoryTestNode owner;
    REQUIRE(object.add_impl(&owner));
    int value = 0;
    REQUIRE(object.register_msg_callback(&owner, [state = 0, &value](const Bytes&) mutable { value = ++state; }));
    CHECK(object.invoke_msg_callback(&owner, Bytes{}));
    CHECK(object.invoke_msg_callback(&owner, Bytes{}));
    CHECK_EQ(value, 2);
    CHECK(object.remove_impl(&owner));
    CHECK_FALSE(object.invoke_msg_callback(&owner, Bytes{}));
    CHECK_FALSE(object.invoke_callback(&owner, [&] { value = -1; }));
    CHECK_EQ(value, 2);
  }

  TEST_CASE("owner dispatch keeps a self-removed callable alive until it returns") {
    FactoryTestObject object;
    FactoryTestNode owner;
    REQUIRE(object.add_impl(&owner));
    auto lifetime = std::make_shared<int>(7);
    std::weak_ptr<int> weak_lifetime = lifetime;
    bool retained = false;
    REQUIRE(object.register_msg_callback(&owner, [&, lifetime](const Bytes&) {
      object.remove_impl(&owner);
      retained = !weak_lifetime.expired() && *lifetime == 7;
    }));
    lifetime.reset();
    CHECK(object.invoke_msg_callback(&owner, Bytes{}));
    CHECK(retained);
    CHECK(weak_lifetime.expired());
  }

  TEST_CASE("owner dispatch visits the request handler of the registered owner only") {
    FactoryTestObject object;
    FactoryTestNode owner;
    FactoryTestNode other;
    REQUIRE(object.add_impl(&owner));
    uint64_t seen_seq = 0;
    REQUIRE(object.register_req_resp_callback(&owner, [&seen_seq](uint64_t seq, const Bytes&, Bytes* response) {
      seen_seq = seq;

      if (response) {
        *response = Bytes::from_string("ack");
      }
    }));
    NodeImpl* visited = nullptr;
    Bytes response;
    CHECK(object.invoke_req_resp_callback(&owner, [&](NodeImpl* impl, const auto& handler) {
      visited = impl;
      handler(42, Bytes{}, &response);
    }));
    CHECK_EQ(visited, &owner);
    CHECK_EQ(seen_seq, 42U);
    CHECK_EQ(response.size(), 3U);
    CHECK_FALSE(object.invoke_req_resp_callback(&other, [&](NodeImpl*, const auto&) { seen_seq = 0; }));
    CHECK_EQ(seen_seq, 42U);
  }

  TEST_CASE("deferred removal callback teardown re-entering remove_impl preserves has_impl") {
    struct RemoveOnDestroy final {
      FactoryTestObject* obj{nullptr};
      FactoryTestNode* peer{nullptr};
      RemoveOnDestroy(FactoryTestObject* o, FactoryTestNode* p) : obj(o), peer(p) {}
      ~RemoveOnDestroy() { obj->remove_impl(peer); }
      RemoveOnDestroy(const RemoveOnDestroy&) = delete;
      RemoveOnDestroy& operator=(const RemoveOnDestroy&) = delete;
    };

    {
      FactoryTestObject object;
      FactoryTestNode node_a;
      FactoryTestNode node_b;
      FactoryTestNode node_c;
      REQUIRE(object.add_impl(&node_a));
      REQUIRE(object.add_impl(&node_b));
      REQUIRE(object.add_impl(&node_c));
      auto guard = std::make_shared<RemoveOnDestroy>(&object, &node_b);
      REQUIRE(object.register_msg_callback(&node_a, [&object, &node_a, guard](const Bytes&) {
        static_cast<void>(guard);
        object.remove_impl(&node_a);
      }));
      guard.reset();
      CHECK(object.invoke_msg_callback(&node_a, Bytes{}));
      CHECK(object.has_impl());
      CHECK(object.remove_impl(&node_c));
      CHECK_FALSE(object.has_impl());
    }

    {
      FactoryTestObject object;
      FactoryTestNode node_a;
      FactoryTestNode node_b;
      REQUIRE(object.add_impl(&node_a));
      REQUIRE(object.add_impl(&node_b));
      auto guard = std::make_shared<RemoveOnDestroy>(&object, &node_b);
      REQUIRE(object.register_msg_callback(&node_a, [&object, &node_a, guard](const Bytes&) {
        static_cast<void>(guard);
        object.remove_impl(&node_a);
      }));
      guard.reset();
      CHECK(object.invoke_msg_callback(&node_a, Bytes{}));
      CHECK_FALSE(object.has_impl());
    }

    {
      struct DispatchOnDestroy final {
        FactoryTestObject* obj{nullptr};
        FactoryTestNode* peer{nullptr};
        DispatchOnDestroy(FactoryTestObject* o, FactoryTestNode* p) : obj(o), peer(p) {}
        ~DispatchOnDestroy() { static_cast<void>(obj->invoke_msg_callback(peer, Bytes{})); }
        DispatchOnDestroy(const DispatchOnDestroy&) = delete;
        DispatchOnDestroy& operator=(const DispatchOnDestroy&) = delete;
      };

      FactoryTestObject object;
      FactoryTestNode node_a;
      FactoryTestNode node_b;
      int peer_calls = 0;
      REQUIRE(object.add_impl(&node_a));
      REQUIRE(object.add_impl(&node_b));
      auto guard = std::make_shared<DispatchOnDestroy>(&object, &node_b);
      REQUIRE(object.register_msg_callback(&node_a, [&object, &node_a, &node_b, guard](const Bytes&) {
        static_cast<void>(guard);
        object.remove_impl(&node_a);
        object.remove_impl(&node_b);
      }));
      REQUIRE(object.register_msg_callback(&node_b, [&peer_calls](const Bytes&) { ++peer_calls; }));
      guard.reset();
      CHECK(object.invoke_msg_callback(&node_a, Bytes{}));
      CHECK_EQ(peer_calls, 0);
      CHECK_FALSE(object.has_impl());
    }
  }

  TEST_CASE("registration token rejects stale callbacks after same-address re-registration") {
    FactoryTestObject object;
    FactoryTestNode owner;
    CHECK_EQ(object.get_impl_token(&owner), 0U);
    const uint64_t first_token = object.add_impl(&owner);
    REQUIRE_NE(first_token, 0U);
    CHECK_EQ(object.get_impl_token(&owner), first_token);
    CHECK_EQ(object.add_impl(&owner), 0U);

    int calls = 0;
    CHECK(object.invoke_callback(&owner, first_token, [&calls]() { ++calls; }));
    CHECK_EQ(calls, 1);

    REQUIRE(object.remove_impl(&owner));
    CHECK_EQ(object.get_impl_token(&owner), 0U);
    CHECK_FALSE(object.invoke_callback(&owner, first_token, [&calls]() { ++calls; }));

    const uint64_t second_token = object.add_impl(&owner);
    CHECK_NE(second_token, 0U);
    CHECK_NE(second_token, first_token);

    CHECK_FALSE(object.invoke_callback(&owner, first_token, [&calls]() { ++calls; }));
    CHECK(object.invoke_callback(&owner, second_token, [&calls]() { ++calls; }));
    CHECK_EQ(calls, 2);

    uint64_t third_token = 0U;
    CHECK(object.invoke_callback(&owner, second_token, [&object, &owner, &third_token]() {
      REQUIRE(object.remove_impl(&owner));
      third_token = object.add_impl(&owner);
    }));
    CHECK_NE(third_token, 0U);
    CHECK_NE(third_token, second_token);
    CHECK_FALSE(object.invoke_callback(&owner, second_token, [&calls]() { ++calls; }));
    CHECK(object.invoke_callback(&owner, third_token, [&calls]() { ++calls; }));
    CHECK_EQ(calls, 3);
  }
}

// NOLINTEND
