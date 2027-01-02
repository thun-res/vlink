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

#include <doctest/doctest.h>

#include "../common_test.h"
#include "./extension/bag_reader.h"
#include "./extension/bag_writer.h"

TEST_SUITE("extension-BagWriter") {
  TEST_CASE("compress type enum values are sequential and distinct") {
    CHECK_EQ(static_cast<uint8_t>(BagWriter::kCompressNone), 0u);
    CHECK_EQ(static_cast<uint8_t>(BagWriter::kCompressAuto), 1u);
    CHECK_EQ(static_cast<uint8_t>(BagWriter::kCompressZstd), 2u);
    CHECK_EQ(static_cast<uint8_t>(BagWriter::kCompressLz4), 3u);
    CHECK_EQ(static_cast<uint8_t>(BagWriter::kCompressLzav), 4u);
  }

  TEST_CASE("config default construction yields zero/false/empty fields") {
    BagWriter::Config cfg;

    CHECK(cfg.tag_name.empty());
    CHECK_EQ(cfg.compress, BagWriter::kCompressNone);
    CHECK_FALSE(cfg.wal_mode);
    CHECK_FALSE(cfg.enable_limit);
    CHECK_FALSE(cfg.split_name_by_time);
    CHECK_FALSE(cfg.sync_mode);
    CHECK_FALSE(cfg.optimize_on_exit);
    CHECK_FALSE(cfg.enable_chunk_crc);
    CHECK_EQ(cfg.max_row_count, 5'000'000'000LL);
    CHECK_EQ(cfg.max_bytes_size, 1024LL * 1024LL * 1024LL * 512LL);
    CHECK_EQ(cfg.split_by_size, 1024LL * 1024LL * 1024LL * 1LL);
    CHECK_EQ(cfg.split_by_time, 0);
    CHECK_EQ(cfg.max_split_count, 0);
    CHECK_EQ(cfg.begin_time, 0);
    CHECK_EQ(cfg.cache_size, 1024LL * 1024LL * 4);
    CHECK_EQ(cfg.compress_start_size, 128);
    CHECK_EQ(cfg.compress_level, 1);
    CHECK_EQ(cfg.max_task_depth, 20000);
    CHECK_EQ(cfg.max_memory_size, 1024LL * 1024LL * 1024LL * 2LL);
    CHECK_EQ(cfg.start_timestamp, 0);
    CHECK(cfg.ignore_compress_urls.empty());
  }
}

TEST_SUITE("extension-BagReader") {
  TEST_CASE("status values and infinite playback sentinel") {
    CHECK_EQ(BagReader::kInfinite, -1);
    CHECK_EQ(static_cast<uint8_t>(BagReader::kStopped), 0u);
    CHECK_EQ(static_cast<uint8_t>(BagReader::kPaused), 1u);
    CHECK_EQ(static_cast<uint8_t>(BagReader::kPlaying), 2u);
  }

  TEST_CASE("config default construction yields zero/false/empty fields") {
    BagReader::Config cfg;

    CHECK_EQ(cfg.begin_time, 0);
    CHECK_EQ(cfg.end_time, 0);
    CHECK_EQ(cfg.times, 1);
    CHECK_EQ(cfg.rate, doctest::Approx(1.0));
    CHECK_FALSE(cfg.skip_blank);
    CHECK_EQ(cfg.force_delay, -1);
    CHECK_FALSE(cfg.auto_pause);
    CHECK_FALSE(cfg.auto_quit);
    CHECK(cfg.filter_urls.empty());
  }

  TEST_CASE("new bag metadata starts incomplete and unindexed") {
    BagReader::Info info;
    CHECK_FALSE(info.has_completed);
    CHECK_FALSE(info.has_idx_elapsed);
    CHECK_FALSE(info.has_idx_url);
    CHECK_FALSE(info.has_schema);
    CHECK_EQ(info.timezone, 0);
    CHECK_EQ(info.start_timestamp, 0);
    CHECK_EQ(info.blank_duration, 0);
    CHECK_EQ(info.total_duration, 0);
    CHECK_EQ(info.file_size, 0);
    CHECK_EQ(info.total_raw_size, 0);
    CHECK_EQ(info.message_count, 0);
    CHECK_EQ(info.split_count, 0);
    CHECK_EQ(info.split_by_size, 0);
    CHECK_EQ(info.split_by_time, 0);
    CHECK(info.url_metas.empty());

    BagReader::Info::UrlMeta meta;

    CHECK_FALSE(meta.valid);
    CHECK_EQ(meta.index, 0);
    CHECK(meta.url.empty());
    CHECK(meta.url_type.empty());
    CHECK_EQ(meta.action_type, ActionType::kUnknownAction);
    CHECK(meta.ser_type.empty());
    CHECK_EQ(meta.count, 0u);
    CHECK_EQ(meta.size, 0u);
    CHECK_EQ(meta.freq, doctest::Approx(0.0));
    CHECK_EQ(meta.loss, doctest::Approx(0.0));
  }
}

// NOLINTEND
