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

#include "./zerocopy/occupancy_grid.h"

#include <doctest/doctest.h>

#include <cstring>
#include <string>
#include <vector>

#include "message_test_helpers.h"

TEST_SUITE("zerocopy-OccupancyGrid") {
  TEST_CASE("default construction yields invalid empty grid") {
    zerocopy::OccupancyGrid og;

    CHECK_FALSE(og.is_valid());
    CHECK_EQ(og.size(), 0u);
    CHECK_FALSE(og.is_owner());
    CHECK_EQ(og.data(), nullptr);
    CHECK_EQ(og.width(), 0u);
    CHECK_EQ(og.height(), 0u);
    CHECK_EQ(og.channel(), 0u);
    CHECK_EQ(og.freq(), 0u);
    CHECK_EQ(og.valid_cell_count(), 0u);
    CHECK_EQ(og.resolution(), doctest::Approx(0.0f));
    CHECK_EQ(og.origin_x(), doctest::Approx(0.0f));
    CHECK_EQ(og.origin_y(), doctest::Approx(0.0f));
    CHECK_EQ(og.origin_z(), doctest::Approx(0.0f));
    CHECK_EQ(og.origin_yaw(), doctest::Approx(0.0f));
    CHECK_EQ(og.value_min(), doctest::Approx(0.0f));
    CHECK_EQ(og.value_max(), doctest::Approx(0.0f));
    CHECK_EQ(og.default_value(), 0);
    CHECK_EQ(og.occupied_threshold(), doctest::Approx(0.0f));
    CHECK_EQ(og.free_threshold(), doctest::Approx(0.0f));
    CHECK_EQ(og.cell_type(), zerocopy::OccupancyGrid::kCellUnknown);
    CHECK_EQ(og.cell_size(), 0u);
    CHECK_EQ(og.update_time_ns(), 0u);
    CHECK(og.map_id().empty());
  }

  TEST_CASE("sizeof is exactly 152 bytes") { CHECK_EQ(sizeof(zerocopy::OccupancyGrid), 152u); }

  TEST_CASE("cell_size_of returns byte size for each CellType") {
    CHECK_EQ(zerocopy::OccupancyGrid::cell_size_of(zerocopy::OccupancyGrid::kCellUnknown), 0u);
    CHECK_EQ(zerocopy::OccupancyGrid::cell_size_of(zerocopy::OccupancyGrid::kCellInt8), 1u);
    CHECK_EQ(zerocopy::OccupancyGrid::cell_size_of(zerocopy::OccupancyGrid::kCellUint8), 1u);
    CHECK_EQ(zerocopy::OccupancyGrid::cell_size_of(zerocopy::OccupancyGrid::kCellUint16), 2u);
    CHECK_EQ(zerocopy::OccupancyGrid::cell_size_of(zerocopy::OccupancyGrid::kCellFloat32), 4u);
  }

  TEST_CASE("cell_size returns cached size derived from cell_type") {
    zerocopy::OccupancyGrid og;

    og.set_cell_type(zerocopy::OccupancyGrid::kCellInt8);
    CHECK_EQ(og.cell_size(), 1u);

    og.set_cell_type(zerocopy::OccupancyGrid::kCellUint16);
    CHECK_EQ(og.cell_size(), 2u);

    og.set_cell_type(zerocopy::OccupancyGrid::kCellFloat32);
    CHECK_EQ(og.cell_size(), 4u);

    og.set_cell_type(zerocopy::OccupancyGrid::kCellUnknown);
    CHECK_EQ(og.cell_size(), 0u);
  }

  TEST_CASE("set_map_id stores identifier and truncates oversize input") {
    zerocopy::OccupancyGrid og;

    og.set_map_id("local_map");
    CHECK_EQ(std::string(og.map_id()), "local_map");

    SUBCASE("own string view and substring") {
      og.set_map_id(og.map_id());
      CHECK_EQ(og.map_id(), "local_map");
      og.set_map_id(og.map_id().substr(1));
      CHECK_EQ(og.map_id(), "ocal_map");
    }

    SUBCASE("oversize input is truncated to fit") {
      og.set_map_id("this_string_is_definitely_longer_than_sixteen_bytes");
      CHECK_LE(og.map_id().size(), 15u);
    }

    SUBCASE("empty input clears identifier") {
      og.set_map_id("");
      CHECK(og.map_id().empty());
    }
  }

  TEST_CASE("allocation, borrowed buffers and overlapping copies") {
    common_test::check_buffer_storage<zerocopy::OccupancyGrid>();
  }

  TEST_CASE("clear resets all fields including header") {
    zerocopy::OccupancyGrid og;

    og.set_width(400u);
    og.set_height(300u);
    og.set_cell_type(zerocopy::OccupancyGrid::kCellFloat32);
    og.set_map_id("local_map");
    og.set_update_time_ns(99999u);
    og.create(1024);
    og.header.seq = 11u;

    og.clear();

    CHECK_FALSE(og.is_valid());
    CHECK_FALSE(og.is_owner());
    CHECK_EQ(og.size(), 0u);
    CHECK_EQ(og.data(), nullptr);
    CHECK_EQ(og.width(), 0u);
    CHECK_EQ(og.height(), 0u);
    CHECK_EQ(og.cell_type(), zerocopy::OccupancyGrid::kCellUnknown);
    CHECK(og.map_id().empty());
    CHECK_EQ(og.update_time_ns(), 0u);
    CHECK_EQ(og.header.seq, 0u);
  }

  TEST_CASE("get_reserved2 is writable and not reset by clear") {
    zerocopy::OccupancyGrid og;

    og.get_reserved2() = 0xDEADBEEFu;
    CHECK_EQ(og.get_reserved2(), 0xDEADBEEFu);

    og.create(64);
    og.clear();

    CHECK_EQ(og.get_reserved2(), 0xDEADBEEFu);
  }

  TEST_CASE("copies preserve grid metadata and transfer ownership on move") {
    zerocopy::OccupancyGrid src;

    src.set_width(400u);
    src.set_height(300u);
    src.set_resolution(0.05f);
    src.set_origin_x(-10.0f);
    src.set_origin_y(-20.0f);
    src.set_origin_yaw(0.5f);
    src.set_cell_type(zerocopy::OccupancyGrid::kCellUint8);
    src.set_default_value(255);
    src.set_value_min(0.0f);
    src.set_value_max(255.0f);
    src.set_occupied_threshold(0.7f);
    src.set_free_threshold(0.2f);
    src.set_map_id("global");
    REQUIRE(src.create(256));

    common_test::check_buffer_copies(src, [](const zerocopy::OccupancyGrid& dst) {
      CHECK_EQ(dst.width(), 400u);
      CHECK_EQ(dst.height(), 300u);
      CHECK_EQ(dst.resolution(), doctest::Approx(0.05f));
      CHECK_EQ(dst.cell_type(), zerocopy::OccupancyGrid::kCellUint8);
      CHECK_EQ(dst.default_value(), 255);
      CHECK_EQ(dst.occupied_threshold(), doctest::Approx(0.7f));
      CHECK_EQ(dst.free_threshold(), doctest::Approx(0.2f));
      CHECK_EQ(dst.map_id(), "global");
    });

    CHECK_EQ(src.width(), 0u);
    CHECK_EQ(src.cell_type(), zerocopy::OccupancyGrid::kCellUnknown);
  }

  TEST_CASE("serialize and deserialize round-trip preserves all fields") {
    zerocopy::OccupancyGrid src;

    src.set_width(40u);
    src.set_height(30u);
    src.set_channel(2u);
    src.set_freq(5u);
    src.set_valid_cell_count(99u);
    src.set_resolution(0.1f);
    src.set_origin_x(-5.0f);
    src.set_origin_y(-7.5f);
    src.set_origin_z(0.5f);
    src.set_origin_yaw(0.785f);
    src.set_value_min(-1.0f);
    src.set_value_max(100.0f);
    src.set_default_value(-1);
    src.set_occupied_threshold(0.65f);
    src.set_free_threshold(0.20f);
    src.set_cell_type(zerocopy::OccupancyGrid::kCellInt8);
    src.set_map_id("global_map");
    src.set_update_time_ns(987654321ull);

    static constexpr size_t kCells = 40u * 30u;
    REQUIRE(src.create(kCells));

    common_test::fill_pattern(src);

    src.header.seq = 7u;
    std::strncpy(src.header.frame_id, "map", sizeof(src.header.frame_id) - 1);
    src.header.frame_id[sizeof(src.header.frame_id) - 1] = '\0';
    src.header.time_meas = 111111u;
    src.header.time_pub = 222222u;

    Bytes wire;
    CHECK((src >> wire));
    CHECK(zerocopy::OccupancyGrid::check_valid(wire));
    CHECK_EQ(wire.size(), src.get_serialized_size());
    uintptr_t serialized_pointer = 1;
    std::memcpy(&serialized_pointer, wire.data() + 8u + 40u, sizeof(serialized_pointer));
    CHECK_EQ(serialized_pointer, 0u);

    zerocopy::OccupancyGrid dst;
    CHECK((dst << wire));

    CHECK(dst.is_valid());
    CHECK_FALSE(dst.is_owner());
    CHECK_EQ(dst.size(), kCells);
    CHECK_EQ(dst.width(), 40u);
    CHECK_EQ(dst.height(), 30u);
    CHECK_EQ(dst.channel(), 2u);
    CHECK_EQ(dst.freq(), 5u);
    CHECK_EQ(dst.valid_cell_count(), 99u);
    CHECK_EQ(dst.resolution(), doctest::Approx(0.1f));
    CHECK_EQ(dst.origin_x(), doctest::Approx(-5.0f));
    CHECK_EQ(dst.origin_y(), doctest::Approx(-7.5f));
    CHECK_EQ(dst.origin_z(), doctest::Approx(0.5f));
    CHECK_EQ(dst.origin_yaw(), doctest::Approx(0.785f));
    CHECK_EQ(dst.value_min(), doctest::Approx(-1.0f));
    CHECK_EQ(dst.value_max(), doctest::Approx(100.0f));
    CHECK_EQ(dst.default_value(), -1);
    CHECK_EQ(dst.occupied_threshold(), doctest::Approx(0.65f));
    CHECK_EQ(dst.free_threshold(), doctest::Approx(0.20f));
    CHECK_EQ(dst.cell_type(), zerocopy::OccupancyGrid::kCellInt8);
    CHECK_EQ(std::string(dst.map_id()), "global_map");
    CHECK_EQ(dst.update_time_ns(), 987654321ull);
    CHECK_EQ(dst.header.seq, 7u);
    CHECK_EQ(std::string(dst.header.frame_id), "map");
    CHECK_EQ(dst.header.time_meas, 111111u);
    CHECK_EQ(dst.header.time_pub, 222222u);
    CHECK_EQ(std::memcmp(src.data(), dst.data(), kCells), 0);
    common_test::check_wire_errors<zerocopy::OccupancyGrid>(wire);
  }

  TEST_CASE("serialize empty grid produces valid wire buffer") {
    zerocopy::OccupancyGrid og;

    Bytes wire;
    CHECK((og >> wire));
    CHECK(zerocopy::OccupancyGrid::check_valid(wire));

    zerocopy::OccupancyGrid og2;
    CHECK((og2 << wire));
    CHECK_EQ(og2.width(), 0u);
    CHECK_EQ(og2.height(), 0u);
  }

  TEST_CASE("wire operations reuse output and reject inconsistent embedded size") {
    zerocopy::OccupancyGrid src;
    src.set_width(8u);
    src.set_height(4u);
    REQUIRE(src.create(32));

    Bytes wire = Bytes::create(src.get_serialized_size());
    uint8_t* original = wire.data();
    CHECK((src >> wire));
    CHECK_EQ(wire.data(), original);

    zerocopy::OccupancyGrid dst;
    REQUIRE(dst.create(4));
    REQUIRE(dst.is_owner());
    CHECK((dst << wire));
    CHECK_FALSE(dst.is_owner());
    CHECK_EQ(dst.size(), 32u);
    CHECK_EQ(dst.width(), 8u);
    CHECK_EQ(dst.height(), 4u);

    CHECK_FALSE((dst << Bytes()));

    static constexpr size_t kWireStructOffset = sizeof(uint32_t) + sizeof(uint32_t);
    static constexpr size_t kSizeOffset = 48u;
    const size_t impossible_size = src.size() + 1u;
    std::memcpy(wire.data() + kWireStructOffset + kSizeOffset, &impossible_size, sizeof(impossible_size));

    CHECK_FALSE((dst << wire));
    CHECK_FALSE(dst.is_valid());
  }

  TEST_CASE("count_above matches scalar reference across multi-block SIMD accumulator boundaries") {
    for (size_t n : {0u, 1u, 15u, 16u, 31u, 32u, 33u, 8160u, 8177u, 17003u}) {
      std::vector<int8_t> cells(n, 100);
      const auto all_hit = zerocopy::OccupancyGrid::count_above(cells.data(), cells.size(), 50, 99);
      CHECK_EQ(all_hit.first, n);
      CHECK_EQ(all_hit.second, n);

      size_t ref_first = 0;
      size_t ref_second = 0;

      for (size_t i = 0; i < n; ++i) {
        const auto v = static_cast<int8_t>(static_cast<int>((i * 37u + 11u) % 203u) - 101);
        cells[i] = v;
        ref_first += static_cast<size_t>(v > 0);
        ref_second += static_cast<size_t>(v > 50);
      }

      const auto mixed = zerocopy::OccupancyGrid::count_above(cells.data(), cells.size(), 0, 50);
      CHECK_EQ(mixed.first, ref_first);
      CHECK_EQ(mixed.second, ref_second);
    }
  }
}

// NOLINTEND
