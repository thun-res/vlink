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

#include "./base/uint128.h"

#include <doctest/doctest.h>

#include <cstdint>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <utility>

#include "../common_test.h"

TEST_SUITE("base-Uint128") {
  TEST_CASE("integral constructors zero-extend or sign-extend both words") {
    const Uint128 zero;
    CHECK_EQ(zero.get_high(), 0u);
    CHECK_EQ(zero.get_low(), 0u);
    CHECK_EQ(Uint128(0), zero);
    CHECK_EQ(Uint128(42), Uint128(0u, 42u));
    CHECK_EQ(Uint128(UINT64_MAX), Uint128(0u, UINT64_MAX));
    CHECK_EQ(Uint128(-1), Uint128(UINT64_MAX, UINT64_MAX));
  }

#if defined(__SIZEOF_INT128__)
  TEST_CASE("native uint128 conversion preserves high and low halves") {
    const auto native = (static_cast<__uint128_t>(0x12u) << 64) | 0x34u;
    Uint128 v(native);

    CHECK_EQ(v.get_high(), 0x12u);
    CHECK_EQ(v.get_low(), 0x34u);
    CHECK_EQ(static_cast<__uint128_t>(v), native);
  }

  TEST_CASE("native signed uint128 construction preserves all bits") {
    const auto positive = static_cast<__int128_t>((static_cast<__uint128_t>(0x12u) << 64) | 0x34u);
    const Uint128 positive_value(positive);

    CHECK_EQ(positive_value.get_high(), 0x12u);
    CHECK_EQ(positive_value.get_low(), 0x34u);

    const Uint128 negative_value(static_cast<__int128_t>(-2));
    CHECK_EQ(negative_value.get_high(), UINT64_MAX);
    CHECK_EQ(negative_value.get_low(), UINT64_MAX - 1U);
  }
#endif

  TEST_CASE("explicit high and low words survive construction through the alias") {
    uint128_t value(UINT64_MAX, 0x1234u);
    CHECK_EQ(value.get_high(), UINT64_MAX);
    CHECK_EQ(value.get_low(), 0x1234u);
  }

  TEST_CASE("public arithmetic covers carry propagation and high-word multiplication") {
    Uint128 sum(7u, UINT64_MAX);
    sum += Uint128(2u, 1u);
    CHECK_EQ(sum.get_high(), 10u);
    CHECK_EQ(sum.get_low(), 0u);

    const auto product = Uint128(UINT64_MAX, UINT64_MAX) * Uint128(0u, 2u);
    CHECK_EQ(product.get_high(), UINT64_MAX);
    CHECK_EQ(product.get_low(), UINT64_MAX - 1u);
  }

  TEST_CASE("equality and inequality operators work correctly") {
    Uint128 a(1u, 2u);
    Uint128 b(1u, 2u);
    Uint128 c(0u, 2u);
    Uint128 d(1u, 0u);

    CHECK(a == b);
    CHECK_FALSE(a != b);
    CHECK(a != c);
    CHECK(a != d);
    CHECK_FALSE(a == c);
  }

  TEST_CASE("less-than compares high word first then low word") {
    CHECK(Uint128(0u, 1u) < Uint128(0u, 2u));
    CHECK_FALSE(Uint128(0u, 2u) < Uint128(0u, 1u));
    CHECK(Uint128(1u, UINT64_MAX) < Uint128(2u, 0u));
    CHECK_FALSE(Uint128(0u, 1u) < Uint128(0u, 1u));
  }

  TEST_CASE("greater-than less-equal greater-equal are consistent") {
    Uint128 a(0u, 10u);
    Uint128 b(0u, 5u);
    Uint128 c(0u, 5u);

    CHECK(a > b);
    CHECK_FALSE(b > a);
    CHECK(b <= c);
    CHECK(b >= c);
    CHECK_FALSE(a <= b);
    CHECK(a >= b);
  }

  TEST_CASE("addition and subtraction carry, borrow and wrap at 128 bits") {
    const Uint128 low(0u, UINT64_MAX);
    const Uint128 high(1u, 0u);
    const Uint128 max_value(UINT64_MAX, UINT64_MAX);
    CHECK_LT(low, high);
    CHECK_GT(max_value, Uint128(UINT64_MAX, UINT64_MAX - 1u));
    CHECK_EQ(Uint128(10u) + Uint128(20u), Uint128(30u));
    CHECK_EQ(low + Uint128(1u), high);
    CHECK_EQ(max_value + Uint128(1u), Uint128());
    CHECK_EQ(Uint128(20u) - Uint128(7u), Uint128(13u));
    CHECK_EQ(high - Uint128(1u), low);
    CHECK_EQ(Uint128() - Uint128(1u), max_value);

    Uint128 a(5u);
    a += Uint128(3u);
    CHECK_EQ(a, Uint128(8u));
    a -= Uint128(4u);
    CHECK_EQ(a, Uint128(4u));
  }

  TEST_CASE("multiplication includes cross-word products") {
    Uint128 a(2u, 7u);
    CHECK_EQ(a * Uint128(), Uint128());
    CHECK_EQ(a * Uint128(1u), a);
    CHECK_EQ(Uint128(6u) * Uint128(7u), Uint128(42u));
    CHECK_EQ(Uint128(UINT64_MAX) * Uint128(2u), Uint128(1u, UINT64_MAX - 1u));
    CHECK_EQ(Uint128(0u, UINT64_MAX) * Uint128(0u, UINT64_MAX), Uint128(UINT64_MAX - 1u, 1u));
    CHECK_EQ(Uint128(0u, 3u) * Uint128(2u, 0u), Uint128(6u, 0u));
    a *= Uint128(4u);
    CHECK_EQ(a, Uint128(8u, 28u));
  }

  TEST_CASE("division and modulo produce correct quotient and remainder") {
    auto check = [](Uint128 a, Uint128 b, Uint128 quotient, Uint128 remainder) {
      CHECK_EQ(a / b, quotient);
      CHECK_EQ(a % b, remainder);
      Uint128 copy = a;
      a /= b;
      copy %= b;
      CHECK_EQ(a, quotient);
      CHECK_EQ(copy, remainder);
    };

    check(Uint128(81u), Uint128(9u), Uint128(9u), Uint128());
    check(Uint128(17u), Uint128(5u), Uint128(3u), Uint128(2u));
    check(Uint128(1u, 0u), Uint128(2u), Uint128(uint64_t{1} << 63), Uint128());
    check(Uint128(3u, 1u), Uint128(3u), Uint128(1u, 0u), Uint128(1u));
    check(Uint128(3u, 1u), Uint128(2u, 0u), Uint128(1u), Uint128(1u, 1u));
  }

  TEST_CASE("division and modulo by zero throw") {
    Uint128 a(0u, 10u);
    Uint128 zero;

    CHECK_THROWS_AS(a / zero, std::domain_error);
    CHECK_THROWS_AS(a % zero, std::domain_error);
    CHECK_THROWS_AS(a /= zero, std::domain_error);
    CHECK_THROWS_AS(a %= zero, std::domain_error);
  }

  TEST_CASE("bitwise operators work on both words") {
    const Uint128 lhs(0xA5u, 0x3Cu);
    const Uint128 rhs(0x3Fu, 0x5Au);
    CHECK_EQ(~Uint128(), Uint128(UINT64_MAX, UINT64_MAX));
    CHECK_EQ(lhs | rhs, Uint128(0xBFu, 0x7Eu));
    CHECK_EQ(lhs & rhs, Uint128(0x25u, 0x18u));
    CHECK_EQ(lhs ^ rhs, Uint128(0x9Au, 0x66u));

    auto value = lhs;
    value |= rhs;
    CHECK_EQ(value, lhs | rhs);
    value = lhs;
    value &= rhs;
    CHECK_EQ(value, lhs & rhs);
    value = lhs;
    value ^= rhs;
    CHECK_EQ(value, lhs ^ rhs);
  }

  TEST_CASE("shifts handle zero, word boundaries, carry and overflow") {
    const Uint128 value(1u, 0x20u);
    CHECK_EQ(value << 0, value);
    CHECK_EQ(value >> 0, value);
    CHECK_EQ(value << 1, Uint128(2u, 0x40u));
    CHECK_EQ(value >> 4, Uint128(0u, 0x1000000000000002ULL));
    CHECK_EQ(value << 64, Uint128(0x20u, 0u));
    CHECK_EQ(value >> 64, Uint128(1u));
    CHECK_EQ(value << 128, Uint128());
    CHECK_EQ(value >> 128, Uint128());

    for (int shift : {0, 1, 64, 128}) {
      auto left = value;
      auto right = value;
      left <<= shift;
      right >>= shift;
      CHECK_EQ(left, value << shift);
      CHECK_EQ(right, value >> shift);
    }
  }

  TEST_CASE("pre and post increment and decrement cross the word boundary") {
    const Uint128 low(0u, UINT64_MAX);
    const Uint128 high(1u, 0u);
    auto value = low;
    CHECK_EQ(++value, high);
    CHECK_EQ(--value, low);
    CHECK_EQ(value++, low);
    CHECK_EQ(value, high);
    CHECK_EQ(value--, high);
    CHECK_EQ(value, low);
    CHECK_EQ(--value, Uint128(0u, UINT64_MAX - 1u));
    CHECK_EQ(++value, low);
  }

  TEST_CASE("stream output produces hexadecimal representation") {
    std::ostringstream out;
    out << Uint128() << ' ' << Uint128(42u) << ' ' << Uint128(0x12u, 0x34u);
    CHECK_EQ(out.str(), "0x0 0x2A 0x120000000000000034");

    SUBCASE("stream flags are restored after output") {
      Uint128 v(0u, 10u);
      std::ostringstream oss;
      oss << std::dec << v << ' ' << 10;
      CHECK_EQ(oss.str(), "0xA 10");
    }

    SUBCASE("showbase and left do not alter the value and are preserved") {
      std::ostringstream oss;
      oss << std::showbase << std::left;
      const auto flags = oss.flags();
      oss << Uint128(0x12u, 0x34u);
      CHECK_EQ(oss.str(), "0x120000000000000034");
      CHECK_EQ(oss.flags(), flags);
    }

    SUBCASE("stream fill character is restored after output") {
      Uint128 v(0u, 10u);
      std::ostringstream oss;
      oss << std::setfill('*') << v << ' ' << std::setw(3) << 1;
      CHECK_EQ(oss.str(), "0xA **1");
    }
  }

  TEST_CASE("std::hash specialisation enables use as unordered_map key") {
    std::hash<Uint128> h;
    Uint128 a(1u, 2u);
    Uint128 b(1u, 2u);

    CHECK_EQ(h(a), h(b));

    std::unordered_map<Uint128, std::string> map;
    map[Uint128(0xDEADu, 0xBEEFu)] = "entry";

    CHECK_EQ(map[Uint128(0xDEADu, 0xBEEFu)], "entry");
  }
}

// NOLINTEND
