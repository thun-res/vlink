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

#include "./zerocopy/raw_data.h"

#include <doctest/doctest.h>

#include <cstring>
#include <string>

#include "message_test_helpers.h"

TEST_SUITE("zerocopy-RawData") {
  TEST_CASE("default construction yields invalid empty object") {
    zerocopy::RawData rd;

    CHECK_FALSE(rd.is_valid());
    CHECK_EQ(rd.size(), 0u);
    CHECK_FALSE(rd.is_owner());
    CHECK_EQ(rd.data(), nullptr);
    CHECK_EQ(rd.get_reserved(), 0u);
  }

  TEST_CASE("sizeof is exactly 64 bytes") { CHECK_EQ(sizeof(zerocopy::RawData), 64u); }

  TEST_CASE("allocation, borrowed buffers and overlapping copies") {
    common_test::check_buffer_storage<zerocopy::RawData>();
  }

  TEST_CASE("header fields are preserved across create") {
    zerocopy::RawData rd;

    rd.header.seq = 5u;
    std::strncpy(rd.header.frame_id, "raw_0", sizeof(rd.header.frame_id) - 1);
    rd.header.frame_id[sizeof(rd.header.frame_id) - 1] = '\0';
    rd.header.time_meas = 12345u;
    rd.header.time_pub = 67890u;

    rd.create(256);

    CHECK_EQ(rd.header.seq, 5u);
    CHECK_EQ(std::string(rd.header.frame_id), "raw_0");
    CHECK_EQ(rd.header.time_meas, 12345u);
    CHECK_EQ(rd.header.time_pub, 67890u);
  }

  TEST_CASE("clear resets all fields including header and reserved") {
    zerocopy::RawData rd;

    rd.create(200);
    rd.header.seq = 99u;
    rd.get_reserved() = 0x1234u;
    REQUIRE(rd.is_valid());

    rd.clear();

    CHECK_FALSE(rd.is_valid());
    CHECK_FALSE(rd.is_owner());
    CHECK_EQ(rd.size(), 0u);
    CHECK_EQ(rd.data(), nullptr);
    CHECK_EQ(rd.header.seq, 0u);
    CHECK_EQ(rd.get_reserved(), 0u);
  }

  TEST_CASE("copies preserve the payload and reserved field across ownership changes") {
    zerocopy::RawData src;
    REQUIRE(src.create(64));
    src.get_reserved() = 0xFFFFu;
    common_test::check_buffer_copies(src, [](zerocopy::RawData& dst) { CHECK_EQ(dst.get_reserved(), 0xFFFFu); });
  }

  TEST_CASE("serialize and deserialize round-trip preserves all data") {
    static constexpr size_t kSize = 512;

    zerocopy::RawData rd;
    rd.header.seq = 1u;
    std::memcpy(rd.header.frame_id, "sensor_1", sizeof("sensor_1"));
    rd.header.time_meas = 100000u;
    rd.header.time_pub = 999999u;
    rd.get_reserved() = 0xBEEFu;
    REQUIRE(rd.create(kSize));
    common_test::fill_pattern(rd);

    Bytes wire;
    CHECK((rd >> wire));
    CHECK(zerocopy::RawData::check_valid(wire));
    CHECK_EQ(wire.size(), rd.get_serialized_size());
    uintptr_t serialized_pointer = 1;
    std::memcpy(&serialized_pointer, wire.data() + 8u + 40u, sizeof(serialized_pointer));
    CHECK_EQ(serialized_pointer, 0u);

    const uintptr_t legacy_pointer = reinterpret_cast<uintptr_t>(rd.data());
    std::memcpy(wire.data() + 8u + 40u, &legacy_pointer, sizeof(legacy_pointer));

    zerocopy::RawData rd2;
    CHECK((rd2 << wire));

    CHECK(rd2.is_valid());
    CHECK_EQ(rd2.size(), kSize);
    CHECK_FALSE(rd2.is_owner());
    CHECK_EQ(rd2.header.seq, 1u);
    CHECK_EQ(std::string(rd2.header.frame_id), "sensor_1");
    CHECK_EQ(rd2.header.time_meas, 100000u);
    CHECK_EQ(rd2.header.time_pub, 999999u);
    CHECK_EQ(rd2.get_reserved(), 0xBEEFu);
    CHECK_EQ(std::memcmp(rd.data(), rd2.data(), kSize), 0);
    common_test::check_wire_errors<zerocopy::RawData>(wire);
  }

  TEST_CASE("serialize empty RawData produces valid wire buffer") {
    zerocopy::RawData rd;

    Bytes wire;
    CHECK((rd >> wire));
    CHECK(zerocopy::RawData::check_valid(wire));
  }

  TEST_CASE("serialization preserves payload bytes when reusing their storage") {
    Bytes payload{7, 8, 9};
    zerocopy::RawData source;
    REQUIRE(source.shallow_copy(payload.data(), payload.size()));
    Bytes wire;
    REQUIRE((source >> wire));

    zerocopy::RawData borrowed;
    REQUIRE((borrowed << wire));

    SUBCASE("the original wire can be written in place") {
      borrowed.header.seq = 17;
      REQUIRE((borrowed >> wire));
      CHECK_EQ(std::memcmp(borrowed.data(), payload.data(), payload.size()), 0);
      zerocopy::RawData decoded;
      REQUIRE((decoded << wire));
      CHECK_EQ(decoded.header.seq, 17U);
    }

    SUBCASE("replacing the payload owner is rejected") {
      REQUIRE(wire.shrink_to(0));
      REQUIRE_FALSE((borrowed >> wire));
      CHECK_EQ(wire.size(), 0U);
      CHECK_EQ(std::memcmp(borrowed.data(), payload.data(), payload.size()), 0);
    }

    SUBCASE("a payload within the destination header is moved before writing the header") {
      std::memcpy(wire.data(), payload.data(), payload.size());
      REQUIRE(borrowed.shallow_copy(wire.data(), payload.size()));
      REQUIRE((borrowed >> wire));
      zerocopy::RawData decoded;
      REQUIRE((decoded << wire));
      CHECK_EQ(std::memcmp(decoded.data(), payload.data(), payload.size()), 0);
    }
  }

  TEST_CASE("wire operations reuse output and reject inconsistent embedded size") {
    zerocopy::RawData src;
    REQUIRE(src.create(16));

    Bytes wire = Bytes::create(src.get_serialized_size() + 64u);
    uint8_t* original = wire.data();
    CHECK((src >> wire));
    CHECK_EQ(wire.data(), original);
    CHECK_EQ(wire.size(), src.get_serialized_size());

    zerocopy::RawData larger;
    REQUIRE(larger.create(48));
    CHECK((larger >> wire));
    CHECK_EQ(wire.data(), original);
    CHECK_EQ(wire.size(), larger.get_serialized_size());

    Bytes shifted = Bytes::create(src.get_serialized_size() + 64u, 8u);
    CHECK((src >> shifted));
    CHECK_EQ(shifted.offset(), 0u);
    CHECK_EQ(shifted.size(), src.get_serialized_size());

    CHECK((src >> wire));
    CHECK_EQ(wire.data(), original);
    CHECK_EQ(wire.size(), src.get_serialized_size());

    zerocopy::RawData dst;
    REQUIRE(dst.create(4));
    REQUIRE(dst.is_owner());
    CHECK((dst << wire));
    CHECK_FALSE(dst.is_owner());
    CHECK_EQ(dst.size(), 16u);

    CHECK_FALSE((dst << Bytes()));

    static constexpr size_t kWireStructOffset = sizeof(uint32_t) + sizeof(uint32_t);
    static constexpr size_t kSizeOffset = 48u;
    const size_t impossible_size = src.size() + 1u;
    std::memcpy(wire.data() + kWireStructOffset + kSizeOffset, &impossible_size, sizeof(impossible_size));

    CHECK_FALSE((dst << wire));
    CHECK_FALSE(dst.is_valid());
  }
}

// NOLINTEND
