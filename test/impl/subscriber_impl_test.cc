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

#include "./impl/subscriber_impl.h"

#include <doctest/doctest.h>

#include "../common_test.h"

class TestSubscriber : public SubscriberImpl {
 public:
  TestSubscriber() = default;
  ~TestSubscriber() override = default;

  void init() override {}
  void deinit() override {}

  using SubscriberImpl::listen;

  bool listen(MsgCallback&&) override { return false; }
};

TEST_SUITE("impl-SubscriberImpl") {
  TEST_CASE("base subscriber defaults and unsupported latency tracking") {
    TestSubscriber sub;
    CHECK_EQ(sub.impl_type, kSubscriber);
    CHECK_FALSE(sub.is_listened);
    CHECK_FALSE(sub.is_latency_and_lost_enabled());
    sub.set_latency_and_lost_enabled(true);
    CHECK_FALSE(sub.is_latency_and_lost_enabled());
    CHECK_EQ(sub.get_latency(), 0);
    const auto info = sub.get_lost();
    CHECK_EQ(info.total, 0u);
    CHECK_EQ(info.lost, 0u);
  }

  TEST_CASE("listen(IntraMsgCallback) returns false in base implementation") {
    TestSubscriber sub;
    bool invoked = false;
    NodeImpl::IntraMsgCallback cb = [&](const IntraData&) { invoked = true; };

    bool ok = sub.listen(std::move(cb));

    CHECK_FALSE(ok);
    CHECK_FALSE(invoked);
  }
}

// NOLINTEND
