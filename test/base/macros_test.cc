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

#include "./base/macros.h"

#include <doctest/doctest.h>

#include <stdexcept>
#include <type_traits>

#include "../common_test.h"

namespace {

class NoCopyClass {
 public:
  NoCopyClass() = default;
  VLINK_DISALLOW_COPY_AND_ASSIGN(NoCopyClass)
};

class MySingleton final {
  VLINK_SINGLETON_DECLARE(MySingleton)

 public:
  int value{0};

 private:
  MySingleton() = default;
};

class SingletonProbe final {
 public:
  explicit SingletonProbe(int tag) { (void)tag; }

 private:
  VLINK_SINGLETON_CHECK(SingletonProbe)
};

struct VLINK_EXPORT_AND_ALIGNED(64) AlignedProbe {
  char c{0};
};

}  // namespace

#define MY_TEST_TOKEN hello
#define MY_NUM_TOKEN 12345

TEST_SUITE("base-Macros") {
  TEST_CASE("VLINK_DISALLOW_COPY_AND_ASSIGN deletes copy ctor and copy assignment") {
    CHECK_FALSE(std::is_copy_constructible_v<NoCopyClass>);
    CHECK_FALSE(std::is_copy_assignable_v<NoCopyClass>);
    CHECK_FALSE(std::is_move_constructible_v<NoCopyClass>);
  }

  TEST_CASE("VLINK_SINGLETON_DECLARE exposes one mutable non-copyable instance") {
    auto& s = MySingleton::get();
    CHECK_EQ(&s, &MySingleton::get());
    s.value = 42;
    CHECK_EQ(MySingleton::get().value, 42);
    s.value = 0;
    CHECK_FALSE(std::is_copy_constructible_v<MySingleton>);
    CHECK_FALSE(std::is_copy_assignable_v<MySingleton>);
  }

  TEST_CASE("string macros handle literals, expansion and numeric tokens") {
    VLINK_ASSERT_CONSTANT("constant string");
    CHECK_EQ(std::string(VLINK_MACRO_STRING_IFY(hello)), "hello");
    CHECK_EQ(std::string(VLINK_MACRO_STRING_GET(MY_TEST_TOKEN)), "hello");
    CHECK_EQ(std::string(VLINK_MACRO_STRING_GET(MY_NUM_TOKEN)), "12345");
  }

  TEST_CASE("branch hints preserve both truth values") {
    for (bool value : {false, true}) {
      bool likely_taken = false;
      bool unlikely_taken = false;

      if VLIKELY (value) {
        likely_taken = true;
      }

      if VUNLIKELY (value) {
        unlikely_taken = true;
      }

      CHECK_EQ(likely_taken, value);
      CHECK_EQ(unlikely_taken, value);
    }
  }

  TEST_CASE("VLINK_SINGLETON_CHECK throws on the second instantiation") {
    SingletonProbe first(1);

    CHECK_THROWS_AS(SingletonProbe(2), std::runtime_error);
  }

  TEST_CASE("VLINK_EXPORT_AND_ALIGNED applies the requested alignment") { CHECK_EQ(alignof(AlignedProbe), 64u); }
}

// NOLINTEND
