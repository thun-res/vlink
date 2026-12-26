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

#include <doctest/doctest.h>

#include <string>
#include <type_traits>

#include "../common_test.h"
#include "./extension/bag_plugin_interface.h"

class DefaultPlugin final : public BagPluginInterface {
 public:
  void on_read(const Frame& frame) override { do_callback(frame); }

  void on_write(const Frame& frame) override { do_callback(frame); }
};

static Frame frame_of(int64_t timestamp, const std::string& url, ActionType action_type, const Bytes& data,
                      const std::string& ser_type = "", SchemaType schema_type = SchemaType::kUnknown) {
  Frame frame;
  frame.timestamp = timestamp;
  frame.url = url;
  frame.ser_type = ser_type;
  frame.schema_type = schema_type;
  frame.action_type = action_type;
  frame.data = data;

  return frame;
}

TEST_SUITE("extension-BagPluginInterface") {
  TEST_CASE("interface is abstract and non-copyable") {
    CHECK(std::is_abstract_v<BagPluginInterface>);
    CHECK_FALSE(std::is_copy_constructible_v<BagPluginInterface>);
    CHECK_FALSE(std::is_copy_assignable_v<BagPluginInterface>);
  }

  TEST_CASE("register_callback is invoked from on_read") {
    DefaultPlugin plugin;
    int call_count = 0;
    int64_t observed_ts = -1;
    std::string observed_url;

    plugin.register_callback([&](const Frame& frame) {
      ++call_count;
      observed_ts = frame.timestamp;
      observed_url = frame.url;
    });

    Bytes data = Bytes::create(4u);
    plugin.on_read(frame_of(7777, "intra://x", ActionType::kSubscribe, data));

    CHECK_EQ(call_count, 1);
    CHECK_EQ(observed_ts, 7777);
    CHECK_EQ(observed_url, "intra://x");
  }

  TEST_CASE("register_callback replaces previously registered callback") {
    DefaultPlugin plugin;
    int first_count = 0;
    int second_count = 0;

    plugin.register_callback([&](const Frame&) { ++first_count; });
    plugin.register_callback([&](const Frame&) { ++second_count; });

    Bytes data = Bytes::create(1u);
    plugin.on_read(frame_of(0, "u", ActionType::kPublish, data));

    CHECK_EQ(first_count, 0);
    CHECK_EQ(second_count, 1);
  }

  TEST_CASE("on_read without registered callback does not crash") {
    DefaultPlugin plugin;
    Bytes data = Bytes::create(4u);
    plugin.on_read(frame_of(1, "intra://x", ActionType::kPublish, data));
  }

  TEST_CASE("register_callback is invoked from on_write") {
    DefaultPlugin plugin;
    int call_count = 0;
    int64_t observed_ts = -1;
    std::string observed_url;
    std::string observed_ser_type;
    SchemaType observed_schema_type = SchemaType::kUnknown;

    plugin.register_callback([&](const Frame& frame) {
      ++call_count;
      observed_ts = frame.timestamp;
      observed_url = frame.url;
      observed_ser_type = frame.ser_type;
      observed_schema_type = frame.schema_type;
    });

    Bytes data = Bytes::create(4u);
    plugin.on_write(frame_of(8888, "dds://jpeg", ActionType::kPublish, data, "jpeg", SchemaType::kProtobuf));

    CHECK_EQ(call_count, 1);
    CHECK_EQ(observed_ts, 8888);
    CHECK_EQ(observed_url, "dds://jpeg");
    CHECK_EQ(observed_ser_type, "jpeg");
    CHECK_EQ(observed_schema_type, SchemaType::kProtobuf);
  }

  TEST_CASE("on_write without registered callback does not crash") {
    DefaultPlugin plugin;
    Bytes data = Bytes::create(4u);
    plugin.on_write(frame_of(1, "dds://x", ActionType::kPublish, data, "raw", SchemaType::kUnknown));
  }

  TEST_CASE("default on_reset and flush hooks are no-ops") {
    DefaultPlugin plugin;
    CHECK_NOTHROW(plugin.on_reset());
    CHECK_NOTHROW(plugin.flush());
  }
}

// NOLINTEND
