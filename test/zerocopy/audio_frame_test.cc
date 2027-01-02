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

#include "./zerocopy/audio_frame.h"

#include <doctest/doctest.h>

#include <cstring>
#include <string>

#include "message_test_helpers.h"

TEST_SUITE("zerocopy-AudioFrame") {
  TEST_CASE("default construction yields invalid empty frame") {
    zerocopy::AudioFrame frame;

    CHECK_FALSE(frame.is_valid());
    CHECK_EQ(frame.size(), 0u);
    CHECK_FALSE(frame.is_owner());
    CHECK_EQ(frame.data(), nullptr);
    CHECK_EQ(frame.format(), zerocopy::AudioFrame::kFormatUnknown);
    CHECK_EQ(frame.layout(), zerocopy::AudioFrame::kLayoutUnknown);
    CHECK_EQ(frame.sample_rate(), 0u);
    CHECK_EQ(frame.num_samples(), 0u);
    CHECK_EQ(frame.num_channels(), 0u);
    CHECK_EQ(frame.bit_depth(), 0u);
    CHECK_EQ(frame.bitrate(), 0u);
    CHECK_EQ(frame.channel(), 0u);
    CHECK_EQ(frame.freq(), 0u);
    CHECK_EQ(frame.duration_ns(), 0u);
    CHECK_EQ(frame.update_time_ns(), 0u);
    CHECK(frame.codec().empty());
    CHECK(frame.language().empty());
  }

  TEST_CASE("sizeof is exactly 128 bytes") { CHECK_EQ(sizeof(zerocopy::AudioFrame), 128u); }

  TEST_CASE("all Format enum values can be set and retrieved") {
    const zerocopy::AudioFrame::Format formats[] = {
        zerocopy::AudioFrame::kFormatPcmS16, zerocopy::AudioFrame::kFormatPcmS24, zerocopy::AudioFrame::kFormatPcmS32,
        zerocopy::AudioFrame::kFormatPcmF32, zerocopy::AudioFrame::kFormatPcmU8,  zerocopy::AudioFrame::kFormatOpus,
        zerocopy::AudioFrame::kFormatAac,    zerocopy::AudioFrame::kFormatMp3,    zerocopy::AudioFrame::kFormatFlac,
    };

    for (auto fmt : formats) {
      zerocopy::AudioFrame f;
      f.set_format(fmt);
      CHECK_EQ(f.format(), fmt);
    }
  }

  TEST_CASE("set_codec stores string and truncates oversize input") {
    zerocopy::AudioFrame f;

    f.set_codec("OPUS");
    CHECK_EQ(std::string(f.codec()), "OPUS");

    SUBCASE("own string view and substring") {
      f.set_codec(f.codec());
      CHECK_EQ(f.codec(), "OPUS");
      f.set_codec(f.codec().substr(1));
      CHECK_EQ(f.codec(), "PUS");
    }

    SUBCASE("oversize codec is truncated to fit") {
      f.set_codec("this_codec_name_is_definitely_longer_than_sixteen_bytes");
      CHECK_LE(f.codec().size(), 15u);
    }

    SUBCASE("empty input clears codec") {
      f.set_codec("");
      CHECK(f.codec().empty());
    }
  }

  TEST_CASE("set_language stores tag and truncates oversize input") {
    zerocopy::AudioFrame f;

    f.set_language("en");
    CHECK_EQ(std::string(f.language()), "en");

    SUBCASE("own string view and substring") {
      f.set_language(f.language());
      CHECK_EQ(f.language(), "en");
      f.set_language(f.language().substr(1));
      CHECK_EQ(f.language(), "n");
    }

    SUBCASE("oversize language is truncated to fit") {
      f.set_language("very_long_language_tag");
      CHECK_LE(f.language().size(), 7u);
    }

    SUBCASE("empty input clears language") {
      f.set_language("");
      CHECK(f.language().empty());
    }
  }

  TEST_CASE("allocation, borrowed buffers and overlapping copies") {
    common_test::check_buffer_storage<zerocopy::AudioFrame>();
  }

  TEST_CASE("clear resets all fields") {
    zerocopy::AudioFrame frame;

    frame.set_sample_rate(48000u);
    frame.set_num_channels(2u);
    frame.set_bit_depth(16u);
    frame.set_format(zerocopy::AudioFrame::kFormatPcmS16);
    frame.set_layout(zerocopy::AudioFrame::kLayoutInterleaved);
    frame.set_codec("PCM");
    frame.set_language("en");
    frame.set_duration_ns(20000000ull);
    frame.create(1024);
    frame.header.seq = 99u;

    frame.clear();

    CHECK_FALSE(frame.is_valid());
    CHECK_FALSE(frame.is_owner());
    CHECK_EQ(frame.size(), 0u);
    CHECK_EQ(frame.data(), nullptr);
    CHECK_EQ(frame.sample_rate(), 0u);
    CHECK_EQ(frame.num_channels(), 0u);
    CHECK_EQ(frame.bit_depth(), 0u);
    CHECK_EQ(frame.format(), zerocopy::AudioFrame::kFormatUnknown);
    CHECK_EQ(frame.layout(), zerocopy::AudioFrame::kLayoutUnknown);
    CHECK(frame.codec().empty());
    CHECK(frame.language().empty());
    CHECK_EQ(frame.duration_ns(), 0u);
    CHECK_EQ(frame.header.seq, 0u);
  }

  TEST_CASE("get_reserved2 is writable and not reset by clear") {
    zerocopy::AudioFrame frame;

    frame.get_reserved2() = 0xDEADBEEFu;
    CHECK_EQ(frame.get_reserved2(), 0xDEADBEEFu);

    frame.create(64);
    frame.clear();

    CHECK_EQ(frame.get_reserved2(), 0xDEADBEEFu);
  }

  TEST_CASE("copies preserve audio metadata and transfer ownership on move") {
    zerocopy::AudioFrame src;

    src.set_sample_rate(44100u);
    src.set_num_channels(2u);
    src.set_num_samples(1024u);
    src.set_bit_depth(24u);
    src.set_format(zerocopy::AudioFrame::kFormatPcmS24);
    src.set_layout(zerocopy::AudioFrame::kLayoutPlanar);
    src.set_codec("PCM");
    src.set_language("zh");
    REQUIRE(src.create(256));

    common_test::check_buffer_copies(src, [](const zerocopy::AudioFrame& dst) {
      CHECK_EQ(dst.sample_rate(), 44100u);
      CHECK_EQ(dst.num_channels(), 2u);
      CHECK_EQ(dst.num_samples(), 1024u);
      CHECK_EQ(dst.bit_depth(), 24u);
      CHECK_EQ(dst.format(), zerocopy::AudioFrame::kFormatPcmS24);
      CHECK_EQ(dst.layout(), zerocopy::AudioFrame::kLayoutPlanar);
      CHECK_EQ(dst.codec(), "PCM");
      CHECK_EQ(dst.language(), "zh");
    });

    CHECK_EQ(src.sample_rate(), 0u);
    CHECK_EQ(src.format(), zerocopy::AudioFrame::kFormatUnknown);
    CHECK_EQ(src.layout(), zerocopy::AudioFrame::kLayoutUnknown);
  }

  TEST_CASE("serialize and deserialize round-trip preserves all fields") {
    zerocopy::AudioFrame src;

    src.set_sample_rate(48000u);
    src.set_num_samples(960u);
    src.set_num_channels(2u);
    src.set_bit_depth(16u);
    src.set_bitrate(64000u);
    src.set_channel(3u);
    src.set_freq(50u);
    src.set_format(zerocopy::AudioFrame::kFormatPcmS16);
    src.set_layout(zerocopy::AudioFrame::kLayoutInterleaved);
    src.set_codec("PCM");
    src.set_language("zh");
    src.set_duration_ns(20000000ull);
    src.set_update_time_ns(987654321ull);

    static constexpr size_t kPayload = 960u * 2u * sizeof(int16_t);
    REQUIRE(src.create(kPayload));

    common_test::fill_pattern(src);

    src.header.seq = 7u;
    std::strncpy(src.header.frame_id, "mic_0", sizeof(src.header.frame_id) - 1);
    src.header.frame_id[sizeof(src.header.frame_id) - 1] = '\0';
    src.header.time_meas = 111111u;
    src.header.time_pub = 222222u;

    Bytes wire;
    CHECK((src >> wire));
    CHECK(zerocopy::AudioFrame::check_valid(wire));
    CHECK_EQ(wire.size(), src.get_serialized_size());
    uintptr_t serialized_pointer = 1;
    std::memcpy(&serialized_pointer, wire.data() + 8u + 40u, sizeof(serialized_pointer));
    CHECK_EQ(serialized_pointer, 0u);

    zerocopy::AudioFrame dst;
    CHECK((dst << wire));

    CHECK(dst.is_valid());
    CHECK_FALSE(dst.is_owner());
    CHECK_EQ(dst.size(), kPayload);
    CHECK_EQ(dst.sample_rate(), 48000u);
    CHECK_EQ(dst.num_samples(), 960u);
    CHECK_EQ(dst.num_channels(), 2u);
    CHECK_EQ(dst.bit_depth(), 16u);
    CHECK_EQ(dst.bitrate(), 64000u);
    CHECK_EQ(dst.channel(), 3u);
    CHECK_EQ(dst.freq(), 50u);
    CHECK_EQ(dst.format(), zerocopy::AudioFrame::kFormatPcmS16);
    CHECK_EQ(dst.layout(), zerocopy::AudioFrame::kLayoutInterleaved);
    CHECK_EQ(std::string(dst.codec()), "PCM");
    CHECK_EQ(std::string(dst.language()), "zh");
    CHECK_EQ(dst.duration_ns(), 20000000ull);
    CHECK_EQ(dst.update_time_ns(), 987654321ull);
    CHECK_EQ(dst.header.seq, 7u);
    CHECK_EQ(std::string(dst.header.frame_id), "mic_0");
    CHECK_EQ(dst.header.time_meas, 111111u);
    CHECK_EQ(dst.header.time_pub, 222222u);
    CHECK_EQ(std::memcmp(src.data(), dst.data(), kPayload), 0);
    common_test::check_wire_errors<zerocopy::AudioFrame>(wire);
  }

  TEST_CASE("serialize empty frame produces valid wire buffer") {
    zerocopy::AudioFrame frame;

    Bytes wire;
    CHECK((frame >> wire));
    CHECK(zerocopy::AudioFrame::check_valid(wire));

    zerocopy::AudioFrame frame2;
    CHECK((frame2 << wire));
    CHECK_EQ(frame2.sample_rate(), 0u);
    CHECK_EQ(frame2.num_channels(), 0u);
  }

  TEST_CASE("wire operations reuse output and reject inconsistent embedded size") {
    zerocopy::AudioFrame src;
    src.set_sample_rate(48000u);
    REQUIRE(src.create(32));

    Bytes wire = Bytes::create(src.get_serialized_size());
    uint8_t* original = wire.data();
    CHECK((src >> wire));
    CHECK_EQ(wire.data(), original);

    zerocopy::AudioFrame dst;
    REQUIRE(dst.create(4));
    REQUIRE(dst.is_owner());
    CHECK((dst << wire));
    CHECK_FALSE(dst.is_owner());
    CHECK_EQ(dst.size(), 32u);
    CHECK_EQ(dst.sample_rate(), 48000u);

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
