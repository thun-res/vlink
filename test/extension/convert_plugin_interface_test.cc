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

#include "./extension/convert_plugin_interface.h"

#include <doctest/doctest.h>

#include <cstdint>
#include <string>
#include <type_traits>

#include "../common_test.h"

using FrontendChannel = ConvertPluginInterface::FrontendChannel;
using PublishInfo = ConvertPluginInterface::PublishInfo;
using SchemaInfo = ConvertPluginInterface::SchemaInfo;
using Target = ConvertPluginInterface::Target;

class FakeConvertPlugin final : public ConvertPluginInterface {
 public:
  bool init(const std::string&) override { return false; }

  bool can_convert(const std::string&, Target) override { return false; }

  bool get_schema(const std::string&, Target, SchemaInfo&) override { return false; }

  bool convert(const std::string&, const Bytes&, Target, Bytes&) override { return false; }
};

TEST_SUITE("extension-ConvertPluginInterface") {
  TEST_CASE("convert target enum values are sequential and distinct") {
    CHECK_EQ(static_cast<uint8_t>(Target::kFoxglove), 0u);
    CHECK_EQ(static_cast<uint8_t>(Target::kRerun), 1u);
    CHECK_NE(Target::kFoxglove, Target::kRerun);
  }

  TEST_CASE("web channel default construction yields all empty fields") {
    FrontendChannel ch;
    CHECK(ch.topic.empty());
    CHECK(ch.encoding.empty());
    CHECK(ch.schema_name.empty());
    CHECK(ch.schema_encoding.empty());
    CHECK(ch.schema.empty());
  }

  TEST_CASE("vlink publish default construction yields kUnknown schema type") {
    PublishInfo p;
    CHECK(p.url.empty());
    CHECK(p.ser_type.empty());
    CHECK_EQ(p.schema_type, SchemaType::kUnknown);
  }

  TEST_CASE("interface is abstract and non-copyable") {
    CHECK(std::is_abstract_v<ConvertPluginInterface>);
    CHECK_FALSE(std::is_copy_constructible_v<ConvertPluginInterface>);
    CHECK_FALSE(std::is_copy_assignable_v<ConvertPluginInterface>);
  }

  TEST_CASE("get_timestamp default implementation returns -1") {
    FakeConvertPlugin plugin;
    Bytes raw = Bytes::create(8u);
    int64_t ts = plugin.get_timestamp("my_pkg.MyMessage", raw, Target::kFoxglove);
    CHECK_EQ(ts, -1);
  }

  TEST_CASE("can_publish default implementation returns false") {
    FakeConvertPlugin plugin;
    FrontendChannel ch;
    ch.topic = "any";
    CHECK_FALSE(plugin.can_publish(ch, Target::kFoxglove));
  }

  TEST_CASE("get_publish default implementation returns false and leaves output unchanged") {
    FakeConvertPlugin plugin;
    FrontendChannel ch;
    PublishInfo pub;
    pub.url = "preset";
    CHECK_FALSE(plugin.get_publish(ch, Target::kFoxglove, pub));
    CHECK_EQ(pub.url, "preset");
  }

  TEST_CASE("convert_publish default implementation returns false") {
    FakeConvertPlugin plugin;
    FrontendChannel ch;
    Bytes raw = Bytes::create(4u);
    Bytes payload;
    CHECK_FALSE(plugin.convert_publish(ch, raw, Target::kFoxglove, payload));
  }
}

// NOLINTEND
