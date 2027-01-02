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

#include <type_traits>

#include "../common_test.h"
#include "./extension/bag_plugin_interface.h"

class DefaultPlugin final : public BagPluginInterface {
 public:
  void on_read(const Frame& frame) override { do_callback(frame); }

  void on_write(const Frame& frame) override { do_callback(frame); }
};

TEST_SUITE("extension-BagPluginInterface") {
  TEST_CASE("interface is abstract and non-copyable") {
    CHECK(std::is_abstract_v<BagPluginInterface>);
    CHECK_FALSE(std::is_copy_constructible_v<BagPluginInterface>);
    CHECK_FALSE(std::is_copy_assignable_v<BagPluginInterface>);
  }

  TEST_CASE("read and write hooks forward frames to the current callback") {
    DefaultPlugin plugin;
    Frame input;
    input.timestamp = 7777;
    input.url = "intra://x";
    input.action_type = ActionType::kSubscribe;
    input.data = Bytes::create(4u);
    CHECK_NOTHROW(plugin.on_read(input));
    CHECK_NOTHROW(plugin.on_write(input));
    CHECK_NOTHROW(plugin.on_reset());
    CHECK_NOTHROW(plugin.flush());

    int reads = 0;
    plugin.register_callback([&](const Frame& frame) {
      ++reads;
      CHECK_EQ(frame.timestamp, 7777);
      CHECK_EQ(frame.url, "intra://x");
    });
    plugin.on_read(input);
    CHECK_EQ(reads, 1);

    input.timestamp = 8888;
    input.url = "dds://jpeg";
    input.action_type = ActionType::kPublish;
    input.ser_type = "jpeg";
    input.schema_type = SchemaType::kProtobuf;
    int writes = 0;
    plugin.register_callback([&](const Frame& frame) {
      ++writes;
      CHECK_EQ(frame.timestamp, 8888);
      CHECK_EQ(frame.url, "dds://jpeg");
      CHECK_EQ(frame.ser_type, "jpeg");
      CHECK_EQ(frame.schema_type, SchemaType::kProtobuf);
    });
    plugin.on_write(input);
    CHECK_EQ(reads, 1);
    CHECK_EQ(writes, 1);
  }
}

// NOLINTEND
