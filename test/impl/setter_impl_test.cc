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

#include "./impl/setter_impl.h"

#include <doctest/doctest.h>

#include "../common_test.h"

class TestSetter : public SetterImpl {
 public:
  TestSetter() = default;
  ~TestSetter() override = default;

  void init() override {}
  void deinit() override {}

  void write(const Bytes&) override {}
  void sync(SyncCallback&&) override {}
};

TEST_SUITE("impl-SetterImpl") {
  TEST_CASE("constructor sets kSetter role") {
    TestSetter setter;

    CHECK_EQ(setter.impl_type, kSetter);
  }
}

// NOLINTEND
