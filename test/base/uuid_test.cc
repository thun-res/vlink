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

#include "./base/uuid.h"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../common_test.h"

static_assert(Uuid{}.is_nil(), "default-constructed Uuid must be nil at compile time");
static_assert(Uuid{}.variant() == Uuid::Variant::kNcs, "nil UUID must report NCS variant at compile time");
static_assert(Uuid{}.version() == Uuid::Version::kNone, "nil UUID must report no version at compile time");
static_assert(Uuid::kByteSize == 16U, "RFC 4122 UUIDs are 16 bytes");
static_assert(Uuid::kStringSize == 36U, "canonical UUID string is 36 characters");

namespace {

constexpr std::array<uint8_t, 16> kSampleBytes{
    0x47, 0xac, 0x10, 0xb8, 0x58, 0xcc, 0x4a, 0x3c, 0x8c, 0x5b, 0x0e, 0x77, 0x88, 0x99, 0xaa, 0xbb,
};

constexpr Uuid kSampleUuid{kSampleBytes};

static_assert(!kSampleUuid.is_nil(), "non-zero bytes must not be nil at compile time");
static_assert(kSampleUuid.bytes()[0] == 0x47U, "bytes() must be constexpr-accessible");
static_assert(kSampleUuid.bytes()[15] == 0xbbU, "bytes()[15] must be constexpr-accessible");

}  // namespace

TEST_SUITE("base-Uuid") {
  TEST_CASE("default constructed uuid is nil and serialises to all-zero string") {
    Uuid id;

    CHECK(id.is_nil());
    CHECK(id.to_string() == "00000000-0000-0000-0000-000000000000");
    CHECK(id.to_compact_string() == "00000000000000000000000000000000");
  }

  TEST_CASE("nil uuid reports ncs variant and no version") {
    Uuid id;

    CHECK(id.variant() == Uuid::Variant::kNcs);
    CHECK(id.version() == Uuid::Version::kNone);
  }

  TEST_CASE("constructs from std::array and preserves all bytes") {
    Uuid id{kSampleBytes};

    CHECK_FALSE(id.is_nil());
    CHECK(id.bytes() == kSampleBytes);
  }

  TEST_CASE("constructs from raw c array and preserves all bytes") {
    uint8_t raw[16] = {0x47, 0xac, 0x10, 0xb8, 0x58, 0xcc, 0x4a, 0x3c, 0x8c, 0x5b, 0x0e, 0x77, 0x88, 0x99, 0xaa, 0xbb};
    Uuid id{raw};

    for (size_t i = 0; i < 16; ++i) {
      CHECK(id.bytes()[i] == raw[i]);
    }
  }

  TEST_CASE("constructs from iterator range of exactly 16 bytes") {
    std::vector<uint8_t> src(16, 0xa5);
    Uuid id{src.begin(), src.end()};

    for (size_t i = 0; i < 16; ++i) {
      CHECK(id.bytes()[i] == 0xa5U);
    }
  }

  TEST_CASE("iterator range with fewer than 16 bytes leaves nil state") {
    std::vector<uint8_t> too_short(8, 0xff);
    Uuid id{too_short.begin(), too_short.end()};

    CHECK(id.is_nil());
  }

  TEST_CASE("iterator range with more than 16 bytes leaves nil state") {
    std::vector<uint8_t> too_long(32, 0xff);
    Uuid id{too_long.begin(), too_long.end()};

    CHECK(id.is_nil());
  }

  TEST_CASE("iterator range accepts raw pointer pair") {
    const uint8_t buffer[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    Uuid id{std::begin(buffer), std::end(buffer)};

    CHECK(id.bytes()[0] == 1U);
    CHECK(id.bytes()[15] == 16U);
  }

  TEST_CASE("copy and move preserve the payload") {
    std::array<uint8_t, 16> data{};
    data[5] = 0xcd;
    Uuid src{data};

    Uuid copied = src;
    Uuid moved = std::move(src);

    CHECK(copied.bytes()[5] == 0xcdU);
    CHECK(moved.bytes()[5] == 0xcdU);
  }

  TEST_CASE("variant detection covers all four cases") {
    std::array<uint8_t, 16> data{};

    SUBCASE("ncs variant for bit pattern 0xxx") {
      for (uint8_t octet : {uint8_t{0x00}, uint8_t{0x40}, uint8_t{0x7f}}) {
        data[8] = octet;
        CHECK(Uuid{data}.variant() == Uuid::Variant::kNcs);
      }
    }

    SUBCASE("rfc variant for bit pattern 10xx") {
      for (uint8_t octet : {uint8_t{0x80}, uint8_t{0xbf}}) {
        data[8] = octet;
        CHECK(Uuid{data}.variant() == Uuid::Variant::kRfc);
      }
    }

    SUBCASE("microsoft variant for bit pattern 110x") {
      for (uint8_t octet : {uint8_t{0xc0}, uint8_t{0xdf}}) {
        data[8] = octet;
        CHECK(Uuid{data}.variant() == Uuid::Variant::kMicrosoft);
      }
    }

    SUBCASE("reserved variant for bit pattern 111x") {
      for (uint8_t octet : {uint8_t{0xe0}, uint8_t{0xff}}) {
        data[8] = octet;
        CHECK(Uuid{data}.variant() == Uuid::Variant::kReserved);
      }
    }
  }

  TEST_CASE("version detection covers all rfc version values") {
    std::array<uint8_t, 16> data{};

    data[6] = 0x10;
    CHECK(Uuid{data}.version() == Uuid::Version::kTimeBased);

    data[6] = 0x20;
    CHECK(Uuid{data}.version() == Uuid::Version::kDceSecurity);

    data[6] = 0x30;
    CHECK(Uuid{data}.version() == Uuid::Version::kNameBasedMd5);

    data[6] = 0x40;
    CHECK(Uuid{data}.version() == Uuid::Version::kRandomBased);

    data[6] = 0x50;
    CHECK(Uuid{data}.version() == Uuid::Version::kNameBasedSha1);

    data[6] = 0x70;
    CHECK(Uuid{data}.version() == Uuid::Version::kNone);

    data[6] = 0xf0;
    CHECK(Uuid{data}.version() == Uuid::Version::kNone);
  }

  TEST_CASE("to_string produces canonical 36-character hyphenated lowercase hex") {
    Uuid id{kSampleBytes};
    const auto str = id.to_string();

    CHECK(str.size() == 36U);
    CHECK(str == "47ac10b8-58cc-4a3c-8c5b-0e778899aabb");
    CHECK(str[8] == '-');
    CHECK(str[13] == '-');
    CHECK(str[18] == '-');
    CHECK(str[23] == '-');
  }

  TEST_CASE("to_compact_string produces 32-character lowercase hex without hyphens") {
    Uuid id{kSampleBytes};
    const auto str = id.to_compact_string();

    CHECK(str.size() == 32U);
    CHECK(str == "47ac10b858cc4a3c8c5b0e778899aabb");
    CHECK(str.find('-') == std::string::npos);
  }

  TEST_CASE("stream insertion matches to_string") {
    Uuid id{kSampleBytes};
    std::ostringstream oss;
    oss << id;

    CHECK(oss.str() == id.to_string());
  }

  TEST_CASE("from_string round-trips canonical form") {
    const std::string text = "47ac10b8-58cc-4a3c-8c5b-0e778899aabb";
    auto parsed = Uuid::from_string(text);

    REQUIRE(parsed.has_value());
    CHECK(parsed->to_string() == text);
  }

  TEST_CASE("from_string normalises supported spellings of the same uuid") {
    for (const char* text : {"47ac10b8-58cc-4a3c-8c5b-0e778899aabb", "47AC10B8-58CC-4A3C-8C5B-0E778899AABB",
                             "47Ac10B8-58cc-4A3c-8C5b-0e778899AaBb", "{47ac10b8-58cc-4a3c-8c5b-0e778899aabb}",
                             "47ac10b858cc4a3c8c5b0e778899aabb", "{47ac10b858cc4a3c8c5b0e778899aabb}",
                             "47-ac10b858cc-4a3c-8c5b-0e7788-99aabb"}) {
      CAPTURE(text);
      CHECK(Uuid::is_valid(text));
      const auto parsed = Uuid::from_string(text);
      REQUIRE(parsed.has_value());
      CHECK(parsed->to_string() == "47ac10b8-58cc-4a3c-8c5b-0e778899aabb");
      CHECK(parsed->to_compact_string() == "47ac10b858cc4a3c8c5b0e778899aabb");
    }
  }

  TEST_CASE("from_string and is_valid reject malformed inputs") {
    for (const char* text : {"", "0", "{}", "47ac10b8", "not-a-uuid", "47ac10b8-58cc-4a3c-8c5b-0e778899aab",
                             "47ac10b858cc4a3c8c5b0e778899aabb0", "47ac10b8-58cc-4a3c-8c5b-0e778899aabZ",
                             "47ac10b8 58cc 4a3c 8c5b 0e778899aabb", "{47ac10b8-58cc-4a3c-8c5b-0e778899aabb",
                             "--------------------------------"}) {
      CAPTURE(text);
      CHECK_FALSE(Uuid::from_string(text).has_value());
      CHECK_FALSE(Uuid::is_valid(text));
    }

    const char* null_ptr = nullptr;
    CHECK_FALSE(Uuid::from_string(null_ptr).has_value());
    CHECK_FALSE(Uuid::is_valid(null_ptr));
  }

  TEST_CASE("from_string c-string overload stops at first nul byte") {
    const char buffer[] = "47ac10b8-58cc-4a3c-8c5b-0e778899aabb\0junk-trailing";
    auto parsed = Uuid::from_string(static_cast<const char*>(buffer));

    REQUIRE(parsed.has_value());
    CHECK(parsed->to_string() == "47ac10b8-58cc-4a3c-8c5b-0e778899aabb");
  }

  TEST_CASE("equality and inequality operators") {
    Uuid a;
    Uuid b;
    std::array<uint8_t, 16> data{};
    data[0] = 1;
    Uuid c{data};

    CHECK(a == b);
    CHECK_FALSE(a != b);
    CHECK(a != c);
    CHECK_FALSE(a == c);
  }

  TEST_CASE("less-than operator uses lexicographic byte order") {
    std::array<uint8_t, 16> low{};
    std::array<uint8_t, 16> high{};
    high[0] = 1;

    Uuid lo{low};
    Uuid hi{high};

    CHECK(lo < hi);
    CHECK_FALSE(hi < lo);
    CHECK_FALSE(lo < lo);
  }

  TEST_CASE("ordering compares from byte index zero first") {
    std::array<uint8_t, 16> first{};
    std::array<uint8_t, 16> second{};
    first[15] = 0xff;
    second[0] = 0x01;

    CHECK(Uuid{first} < Uuid{second});
  }

  TEST_CASE("swap exchanges payloads") {
    std::array<uint8_t, 16> data{};
    data[0] = 0x11;
    Uuid a{data};
    Uuid b;

    a.swap(b);

    CHECK(a.is_nil());
    CHECK(b.bytes()[0] == 0x11U);
  }

  TEST_CASE("std::swap works on uuid") {
    std::array<uint8_t, 16> data{};
    data[0] = 0x77;
    Uuid a{data};
    Uuid b;

    std::swap(a, b);

    CHECK(a.is_nil());
    CHECK(b.bytes()[0] == 0x77U);
  }

  TEST_CASE("generate_random is reproducible for a fixed seed and advances the engine") {
    std::mt19937 engine_a(0xdeadbeef);
    std::mt19937 engine_b(0xdeadbeef);
    const auto first = Uuid::generate_random(engine_a);
    CHECK(first == Uuid::generate_random(engine_b));
    CHECK(first.variant() == Uuid::Variant::kRfc);
    CHECK(first.version() == Uuid::Version::kRandomBased);

    const auto next = Uuid::generate_random(engine_a);
    CHECK(first != next);
    CHECK(next.variant() == Uuid::Variant::kRfc);
    CHECK(next.version() == Uuid::Version::kRandomBased);
  }

  TEST_CASE("generate_random produces distinct uuids in ordered and unordered sets") {
    std::set<Uuid> ordered;
    std::unordered_set<Uuid> unordered;

    for (int i = 0; i < 1000; ++i) {
      const auto id = Uuid::generate_random();
      ordered.insert(id);
      unordered.insert(id);
    }

    CHECK(ordered.size() == 1000U);
    CHECK(unordered.size() == 1000U);
  }

  TEST_CASE("std::hash gives same result for equal uuids") {
    std::array<uint8_t, 16> data{};
    data[3] = 0x42;
    Uuid a{data};
    Uuid b{data};

    CHECK(std::hash<Uuid>{}(a) == std::hash<Uuid>{}(b));
  }

  TEST_CASE("uuid is usable as unordered_map key") {
    std::unordered_map<Uuid, int> map;
    Uuid a = Uuid::generate_random();
    Uuid b = Uuid::generate_random();

    map.emplace(a, 1);
    map.emplace(b, 2);

    REQUIRE(map.size() == 2U);
    CHECK(map.at(a) == 1);
    CHECK(map.at(b) == 2);
  }

  TEST_CASE("random_bytes returns the exact requested count") {
    for (size_t n : {0U, 1U, 3U, 4U, 7U, 8U, 15U, 16U, 17U, 32U, 64U, 127U, 128U}) {
      CHECK(Uuid::random_bytes(n).size() == n);
    }
  }

  TEST_CASE("random_bytes produces different output on successive calls") {
    auto a = Uuid::random_bytes(32);
    auto b = Uuid::random_bytes(32);

    CHECK(a != b);
  }

  TEST_CASE("random_hex returns two lowercase hex characters per byte") {
    CHECK(Uuid::random_hex().size() == 32U);
    CHECK(Uuid::random_hex(0).empty());
    CHECK(Uuid::random_hex(5).size() == 10U);

    const auto hex = Uuid::random_hex(16);
    CHECK(hex.size() == 32U);
    CHECK(hex != Uuid::random_hex(16));

    for (char ch : hex) {
      const bool is_lower_hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
      CHECK(is_lower_hex);
    }

    const auto parsed = Uuid::from_string(hex);
    REQUIRE(parsed.has_value());
    CHECK(parsed->to_compact_string() == hex);
  }

  TEST_CASE("random RFC v4 uuids round-trip through canonical and compact strings") {
    for (int i = 0; i < 256; ++i) {
      const auto id = Uuid::generate_random();
      CHECK_FALSE(id.is_nil());
      CHECK(id.variant() == Uuid::Variant::kRfc);
      CHECK(id.version() == Uuid::Version::kRandomBased);
      CHECK(Uuid::from_string(id.to_string()) == id);
      CHECK(Uuid::from_string(id.to_compact_string()) == id);
    }
  }
}

// NOLINTEND
