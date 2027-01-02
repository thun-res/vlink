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

#include "./zerocopy/camera_frame.h"

#include <doctest/doctest.h>

#include <cstring>
#include <string>

#include "message_test_helpers.h"

TEST_SUITE("zerocopy-CameraFrame") {
  TEST_CASE("default construction yields invalid empty frame") {
    zerocopy::CameraFrame frame;

    CHECK_FALSE(frame.is_valid());
    CHECK_EQ(frame.format(), zerocopy::CameraFrame::kFormatUnknown);
    CHECK_EQ(frame.stream(), zerocopy::CameraFrame::kStreamUnknown);
    CHECK_EQ(frame.width(), 0u);
    CHECK_EQ(frame.height(), 0u);
    CHECK_EQ(frame.freq(), 0u);
    CHECK_EQ(frame.channel(), 0u);
    CHECK_EQ(frame.size(), 0u);
    CHECK_EQ(frame.data(), nullptr);
    CHECK_FALSE(frame.is_owner());
  }

  TEST_CASE("sizeof is exactly 80 bytes") { CHECK_EQ(sizeof(zerocopy::CameraFrame), 80u); }

  TEST_CASE("all Format enum values can be set and retrieved") {
    struct FormatCase {
      zerocopy::CameraFrame::Format format;
      uint8_t value;
    };

    const FormatCase formats[] = {
        {zerocopy::CameraFrame::kFormatUnknown, 0U},
        {zerocopy::CameraFrame::kFormatYuv420, 1U},
        {zerocopy::CameraFrame::kFormatYuv422, 2U},
        {zerocopy::CameraFrame::kFormatYuv444, 3U},
        {zerocopy::CameraFrame::kFormatNv12, 4U},
        {zerocopy::CameraFrame::kFormatNv21, 5U},
        {zerocopy::CameraFrame::kFormatYuyv, 6U},
        {zerocopy::CameraFrame::kFormatYvyu, 7U},
        {zerocopy::CameraFrame::kFormatUyvy, 8U},
        {zerocopy::CameraFrame::kFormatVyuy, 9U},
        {zerocopy::CameraFrame::kFormatBgr888Packed, 10U},
        {zerocopy::CameraFrame::kFormatRgb888Packed, 11U},
        {zerocopy::CameraFrame::kFormatRgb888Planar, 12U},
        {zerocopy::CameraFrame::kFormatMono8, 13U},
        {zerocopy::CameraFrame::kFormatMono16, 14U},
        {zerocopy::CameraFrame::kFormatRgba8888Packed, 15U},
        {zerocopy::CameraFrame::kFormatBgra8888Packed, 16U},
        {zerocopy::CameraFrame::kFormatUint8C1, 20U},
        {zerocopy::CameraFrame::kFormatUint8C2, 21U},
        {zerocopy::CameraFrame::kFormatUint8C3, 22U},
        {zerocopy::CameraFrame::kFormatUint8C4, 23U},
        {zerocopy::CameraFrame::kFormatInt8C1, 24U},
        {zerocopy::CameraFrame::kFormatInt8C2, 25U},
        {zerocopy::CameraFrame::kFormatInt8C3, 26U},
        {zerocopy::CameraFrame::kFormatInt8C4, 27U},
        {zerocopy::CameraFrame::kFormatUint16C1, 28U},
        {zerocopy::CameraFrame::kFormatUint16C2, 29U},
        {zerocopy::CameraFrame::kFormatUint16C3, 30U},
        {zerocopy::CameraFrame::kFormatUint16C4, 31U},
        {zerocopy::CameraFrame::kFormatInt16C1, 32U},
        {zerocopy::CameraFrame::kFormatInt16C2, 33U},
        {zerocopy::CameraFrame::kFormatInt16C3, 34U},
        {zerocopy::CameraFrame::kFormatInt16C4, 35U},
        {zerocopy::CameraFrame::kFormatInt32C1, 36U},
        {zerocopy::CameraFrame::kFormatInt32C2, 37U},
        {zerocopy::CameraFrame::kFormatInt32C3, 38U},
        {zerocopy::CameraFrame::kFormatInt32C4, 39U},
        {zerocopy::CameraFrame::kFormatFloat32C1, 40U},
        {zerocopy::CameraFrame::kFormatFloat32C2, 41U},
        {zerocopy::CameraFrame::kFormatFloat32C3, 42U},
        {zerocopy::CameraFrame::kFormatFloat32C4, 43U},
        {zerocopy::CameraFrame::kFormatFloat64C1, 44U},
        {zerocopy::CameraFrame::kFormatFloat64C2, 45U},
        {zerocopy::CameraFrame::kFormatFloat64C3, 46U},
        {zerocopy::CameraFrame::kFormatFloat64C4, 47U},
        {zerocopy::CameraFrame::kFormatBayerRggb8, 60U},
        {zerocopy::CameraFrame::kFormatBayerBggr8, 61U},
        {zerocopy::CameraFrame::kFormatBayerGbrg8, 62U},
        {zerocopy::CameraFrame::kFormatBayerGrbg8, 63U},
        {zerocopy::CameraFrame::kFormatBayerRggb16, 64U},
        {zerocopy::CameraFrame::kFormatBayerBggr16, 65U},
        {zerocopy::CameraFrame::kFormatBayerGbrg16, 66U},
        {zerocopy::CameraFrame::kFormatBayerGrbg16, 67U},
        {zerocopy::CameraFrame::kFormatJpeg, 101U},
        {zerocopy::CameraFrame::kFormatH264, 102U},
        {zerocopy::CameraFrame::kFormatH265, 103U},
        {zerocopy::CameraFrame::kFormatMjpeg, 104U},
        {zerocopy::CameraFrame::kFormatPng, 105U},
        {zerocopy::CameraFrame::kFormatWebp, 106U},
        {zerocopy::CameraFrame::kFormatH266, 107U},
        {zerocopy::CameraFrame::kFormatAv1, 108U},
    };

    for (const auto& item : formats) {
      CHECK_EQ(static_cast<uint8_t>(item.format), item.value);
      zerocopy::CameraFrame f;
      f.set_format(item.format);
      CHECK_EQ(f.format(), item.format);
    }
  }

  TEST_CASE("encoding helpers cover common ROS OpenCV and codec names") {
    CHECK_EQ(zerocopy::CameraFrame::format_from_encoding("rgb8"), zerocopy::CameraFrame::kFormatRgb888Packed);
    CHECK_EQ(zerocopy::CameraFrame::format_from_encoding("BGR8"), zerocopy::CameraFrame::kFormatBgr888Packed);
    CHECK_EQ(zerocopy::CameraFrame::format_from_encoding("mono16"), zerocopy::CameraFrame::kFormatMono16);
    CHECK_EQ(zerocopy::CameraFrame::format_from_encoding("32FC1"), zerocopy::CameraFrame::kFormatFloat32C1);
    CHECK_EQ(zerocopy::CameraFrame::format_from_encoding("bayer-rggb8"), zerocopy::CameraFrame::kFormatBayerRggb8);
    CHECK_EQ(zerocopy::CameraFrame::format_from_encoding("hevc"), zerocopy::CameraFrame::kFormatH265);
    CHECK_EQ(zerocopy::CameraFrame::format_from_encoding("jpg"), zerocopy::CameraFrame::kFormatJpeg);
    CHECK_EQ(zerocopy::CameraFrame::format_from_encoding("webp"), zerocopy::CameraFrame::kFormatWebp);
    CHECK_EQ(zerocopy::CameraFrame::encoding_from_format(zerocopy::CameraFrame::kFormatFloat32C1), "32FC1");
    CHECK_EQ(zerocopy::CameraFrame::encoding_from_format(zerocopy::CameraFrame::kFormatUnknown), "unknown");
  }

  TEST_CASE("allocation, borrowed buffers and overlapping copies") {
    common_test::check_buffer_storage<zerocopy::CameraFrame>();
  }

  TEST_CASE("clear resets all fields") {
    zerocopy::CameraFrame frame;

    frame.set_width(1280u);
    frame.set_height(720u);
    frame.set_format(zerocopy::CameraFrame::kFormatH264);
    frame.create(1000);
    frame.header.seq = 99u;

    frame.clear();

    CHECK_FALSE(frame.is_valid());
    CHECK_FALSE(frame.is_owner());
    CHECK_EQ(frame.size(), 0u);
    CHECK_EQ(frame.data(), nullptr);
    CHECK_EQ(frame.width(), 0u);
    CHECK_EQ(frame.height(), 0u);
    CHECK_EQ(frame.header.seq, 0u);
  }

  TEST_CASE("copies preserve image metadata and transfer ownership on move") {
    zerocopy::CameraFrame src;

    src.set_width(1920u);
    src.set_height(1080u);
    src.set_format(zerocopy::CameraFrame::kFormatH265);
    src.set_stream(zerocopy::CameraFrame::kStreamP);
    src.set_freq(60u);
    src.set_channel(3u);
    REQUIRE(src.create(256));

    common_test::check_buffer_copies(src, [](const zerocopy::CameraFrame& dst) {
      CHECK_EQ(dst.width(), 1920u);
      CHECK_EQ(dst.height(), 1080u);
      CHECK_EQ(dst.format(), zerocopy::CameraFrame::kFormatH265);
      CHECK_EQ(dst.stream(), zerocopy::CameraFrame::kStreamP);
      CHECK_EQ(dst.freq(), 60u);
      CHECK_EQ(dst.channel(), 3u);
    });
  }

  TEST_CASE("serialize and deserialize round-trip preserves all fields") {
    zerocopy::CameraFrame src;

    src.set_width(640u);
    src.set_height(480u);
    src.set_format(zerocopy::CameraFrame::kFormatRgb888Packed);
    src.set_freq(25u);
    src.set_channel(1u);
    src.set_stream(zerocopy::CameraFrame::kStreamI);

    static constexpr size_t kPixelSize = 640u * 480u * 3u;
    REQUIRE(src.create(kPixelSize));

    common_test::fill_pattern(src);
    src.header.seq = 7u;
    std::strncpy(src.header.frame_id, "cam_0", sizeof(src.header.frame_id) - 1);
    src.header.frame_id[sizeof(src.header.frame_id) - 1] = '\0';
    src.header.time_meas = 111111u;
    src.header.time_pub = 222222u;

    Bytes wire;
    CHECK((src >> wire));
    CHECK(zerocopy::CameraFrame::check_valid(wire));
    CHECK_EQ(wire.size(), src.get_serialized_size());
    uintptr_t serialized_pointer = 1;
    std::memcpy(&serialized_pointer, wire.data() + 8u + 40u, sizeof(serialized_pointer));
    CHECK_EQ(serialized_pointer, 0u);

    zerocopy::CameraFrame dst;
    CHECK((dst << wire));

    CHECK(dst.is_valid());
    CHECK_FALSE(dst.is_owner());
    CHECK_EQ(dst.width(), 640u);
    CHECK_EQ(dst.height(), 480u);
    CHECK_EQ(dst.format(), zerocopy::CameraFrame::kFormatRgb888Packed);
    CHECK_EQ(dst.stream(), zerocopy::CameraFrame::kStreamI);
    CHECK_EQ(dst.freq(), 25u);
    CHECK_EQ(dst.channel(), 1u);
    CHECK_EQ(dst.size(), kPixelSize);
    CHECK_EQ(dst.header.seq, 7u);
    CHECK_EQ(std::string(dst.header.frame_id), "cam_0");
    CHECK_EQ(dst.header.time_meas, 111111u);
    CHECK_EQ(dst.header.time_pub, 222222u);
    CHECK_EQ(std::memcmp(src.data(), dst.data(), kPixelSize), 0);
    common_test::check_wire_errors<zerocopy::CameraFrame>(wire);
  }

  TEST_CASE("serialize empty frame produces valid wire buffer") {
    zerocopy::CameraFrame frame;

    Bytes wire;
    CHECK((frame >> wire));
    CHECK(zerocopy::CameraFrame::check_valid(wire));

    zerocopy::CameraFrame frame2;
    CHECK((frame2 << wire));
    CHECK_EQ(frame2.width(), 0u);
    CHECK_EQ(frame2.height(), 0u);
  }

  TEST_CASE("get_reserved is writable and not reset by clear") {
    zerocopy::CameraFrame frame;

    frame.get_reserved() = 0xDEADBEEFu;
    CHECK_EQ(frame.get_reserved(), 0xDEADBEEFu);

    frame.create(64);
    frame.clear();

    CHECK_EQ(frame.get_reserved(), 0xDEADBEEFu);
  }

  TEST_CASE("wire operations reuse output and reject inconsistent embedded size") {
    zerocopy::CameraFrame src;
    src.set_width(8u);
    src.set_height(4u);
    REQUIRE(src.create(32));

    Bytes wire = Bytes::create(src.get_serialized_size());
    uint8_t* original = wire.data();
    CHECK((src >> wire));
    CHECK_EQ(wire.data(), original);

    zerocopy::CameraFrame dst;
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
}

// NOLINTEND
