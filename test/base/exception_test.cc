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

#include "./base/exception.h"

#include <doctest/doctest.h>

#include <stdexcept>
#include <string>

#include "../common_test.h"

TEST_SUITE("base-Exception") {
  TEST_CASE("exception messages are preserved through standard base classes") {
    CHECK_THROWS_WITH_AS(throw Exception::RuntimeError("error"), "error", std::runtime_error);
    CHECK_THROWS_WITH_AS(throw Exception::OutOfRange("error"), "error", std::out_of_range);
    CHECK_THROWS_WITH_AS(throw Exception::InvalidArgument("error"), "error", std::invalid_argument);
    CHECK_THROWS_WITH_AS(throw Exception::LogicError("error"), "error", std::logic_error);
    CHECK_THROWS_WITH_AS(throw Exception::DomainError("error"), "error", std::domain_error);
    CHECK_THROWS_WITH_AS(throw Exception::LengthError("error"), "error", std::length_error);
    CHECK_THROWS_WITH_AS(throw Exception::RangeError("error"), "error", std::range_error);
    CHECK_THROWS_WITH_AS(throw Exception::OverflowError("error"), "error", std::overflow_error);
    CHECK_THROWS_WITH_AS(throw Exception::UnderflowError("error"), "error", std::underflow_error);
    CHECK_THROWS_WITH_AS(throw Exception::OperationCancelled{}, "vlink operation cancelled", std::exception);
  }

  TEST_CASE("what returns the message passed to the constructor") {
    const std::string msg = "detailed error message";
    Exception::RuntimeError err(msg);
    CHECK_EQ(std::string(err.what()), msg);
  }

  TEST_CASE("exception constructed from std::string preserves the message") {
    std::string s = "from std::string";
    Exception::InvalidArgument err(s);
    CHECK_EQ(std::string(err.what()), s);
  }

  TEST_CASE("RuntimeError is not caught by a sibling LogicError handler") {
    bool caught_runtime = false;
    bool caught_logic = false;

    try {
      throw Exception::RuntimeError("runtime");
    } catch (const Exception::LogicError&) {
      caught_logic = true;
    } catch (const Exception::RuntimeError&) {
      caught_runtime = true;
    }

    CHECK(caught_runtime);
    CHECK_FALSE(caught_logic);
  }

  TEST_CASE("LogicError is not caught by std::runtime_error handler") {
    bool caught_runtime = false;
    bool caught_logic = false;

    try {
      throw Exception::LogicError("logic");
    } catch (const std::runtime_error&) {
      caught_runtime = true;
    } catch (const std::logic_error&) {
      caught_logic = true;
    }

    CHECK_FALSE(caught_runtime);
    CHECK(caught_logic);
  }
}

// NOLINTEND
