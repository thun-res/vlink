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

#include "./impl/getter_impl.h"

#include <doctest/doctest.h>

#include "../common_test.h"
#include "./base/bytes.h"
#include "./impl/types.h"

class TestGetterImpl : public GetterImpl {
 public:
  TestGetterImpl() = default;
  ~TestGetterImpl() override = default;

  void init() override {}
  void deinit() override {}

  bool listen(MsgCallback&&) override { return false; }
};

TEST_SUITE("impl-GetterImpl") {
  TEST_CASE("constructor sets kGetter impl_type") {
    TestGetterImpl getter;
    CHECK_EQ(getter.impl_type, kGetter);
  }

  TEST_CASE("is_listened defaults to false") {
    TestGetterImpl getter;
    CHECK(getter.is_listened == false);
  }

  TEST_CASE("base set_latency_and_lost_enabled is a no-op") {
    TestGetterImpl getter;
    getter.set_latency_and_lost_enabled(true);
    CHECK(getter.is_latency_and_lost_enabled() == false);
  }

  TEST_CASE("is_latency_and_lost_enabled returns false by default") {
    TestGetterImpl getter;
    CHECK(getter.is_latency_and_lost_enabled() == false);
  }

  TEST_CASE("get_latency returns zero by default") {
    TestGetterImpl getter;
    CHECK_EQ(getter.get_latency(), 0);
  }

  TEST_CASE("get_lost returns zero-initialised SampleLostInfo by default") {
    TestGetterImpl getter;
    auto info = getter.get_lost();
    CHECK_EQ(info.total, 0u);
    CHECK_EQ(info.lost, 0u);
  }

  TEST_CASE("disabling latency tracking when it was never enabled is a no-op") {
    TestGetterImpl getter;
    getter.set_latency_and_lost_enabled(false);
    CHECK(getter.is_latency_and_lost_enabled() == false);
  }
}

// NOLINTEND
