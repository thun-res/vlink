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

#include "./zerocopy/header.h"

#include <doctest/doctest.h>

#include <cstring>
#include <string>
#include <type_traits>

#include "../common_test.h"

TEST_SUITE("zerocopy-Header") {
  TEST_CASE("default construction initialises all fields to zero or known defaults") {
    zerocopy::Header h;

    CHECK_EQ(h.seq, 0u);
    CHECK_EQ(std::string(h.frame_id), "unknown");
    CHECK_EQ(h.time_meas, 0u);
    CHECK_EQ(h.time_pub, 0u);
    CHECK_EQ(h.reserved, 0u);
  }

  TEST_CASE("header keeps its fixed wire layout") {
    CHECK_EQ(sizeof(zerocopy::Header), 40u);
    CHECK_EQ(sizeof(zerocopy::Header::frame_id), 16u);
    CHECK(std::is_standard_layout_v<zerocopy::Header>);
    CHECK(std::is_trivially_copyable_v<zerocopy::Header>);
  }

  TEST_CASE("all fields can hold max boundary values simultaneously") {
    zerocopy::Header h;

    h.seq = 0xFFFFFFFFu;
    std::memset(h.frame_id, 0xFF, sizeof(h.frame_id));
    h.time_meas = 0xFFFFFFFFFFFFFFFFULL;
    h.time_pub = 0xFFFFFFFFFFFFFFFFULL;
    h.reserved = 0xFFFFFFFFu;

    CHECK_EQ(h.seq, 0xFFFFFFFFu);
    CHECK_EQ(static_cast<uint8_t>(h.frame_id[0]), 0xFFu);
    CHECK_EQ(h.time_meas, 0xFFFFFFFFFFFFFFFFULL);
    CHECK_EQ(h.time_pub, 0xFFFFFFFFFFFFFFFFULL);
    CHECK_EQ(h.reserved, 0xFFFFFFFFu);
  }
}

// NOLINTEND
