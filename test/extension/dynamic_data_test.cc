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

#include "./extension/dynamic_data.h"

#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "../common_test.h"
#include "./extension/someip_serializer.h"

struct DynamicSomeipChild {
  int16_t delta{0};
  std::string label;

  VLINK_SOMEIP_FIELDS(delta, label)
};

struct DynamicSomeipMessage {
  uint8_t state{0};
  std::vector<DynamicSomeipChild> children;

  VLINK_SOMEIP_FIELDS(state, children)
};

TEST_SUITE("extension-DynamicData") {
  TEST_CASE("dynamic frames reuse owned storage within capacity and refresh the type tag") {
    DynamicData source;
    DynamicData decoded;
    Bytes wire;
    source.load("first", std::string(512, 'a'));
    REQUIRE((source >> wire));
    REQUIRE((decoded << wire));
    const auto* storage = decoded.get_data().real_data();

    for (const auto& value : {std::string(512, 'b'), std::string(32, 'c'), std::string(), std::string(384, 'd')}) {
      source.load("second", value);
      REQUIRE((source >> wire));
      REQUIRE((decoded << wire));
      CHECK_EQ(decoded.get_data().real_data(), storage);
      CHECK_EQ(decoded.get_type(), "second");
      CHECK_EQ(decoded.as<std::string>(), value);
    }

    decoded.load("outer", wire);
    REQUIRE((decoded << decoded.get_data()));
    CHECK_EQ(decoded, source);
  }

  TEST_CASE("shared ptr dynamic data remains a forbidden nested dynamic category") {
    CHECK(Serializer::is_dynamic_type<std::shared_ptr<DynamicData>>());
    CHECK(Serializer::get_type_of<std::shared_ptr<DynamicData>>() == Serializer::kDynamicType);
  }

  TEST_CASE("static constexpr traits") {
    static constexpr bool kIsDd = DynamicData::is_vlink_dynamic_data();
    static constexpr uint8_t kOffset = DynamicData::get_offset();
    CHECK(kIsDd);
    CHECK_EQ(kOffset, 20u);
  }

  TEST_CASE("load replaces the value and type and returns the same instance") {
    DynamicData dd;
    CHECK(dd.is_empty());
    CHECK(dd.get_type().empty());
    CHECK(dd.get_data().empty());
    int out = 0;
    CHECK_FALSE(dd.convert(out));
    CHECK_EQ(out, 0);

    for (int value : {42, 0, -99}) {
      CHECK_EQ(&dd.load("int", value), &dd);
      CHECK_FALSE(dd.is_empty());
      CHECK_FALSE(dd.get_data().empty());
      CHECK_EQ(dd.get_type(), "int");
      CHECK_EQ(dd.as<int>(), value);
      CHECK(dd.convert(out));
      CHECK_EQ(out, value);
    }

    dd.load("dbl", 3.14);
    CHECK_EQ(dd.get_type(), "dbl");
    CHECK_EQ(dd.as<double>(), doctest::Approx(3.14));

    dd.load("float", 1.5f);
    CHECK_EQ(dd.as<float>(), doctest::Approx(1.5f));
    dd.load("bool", true);
    CHECK(dd.as<bool>());

    const uint64_t value = 0xFFFFFFFFFFFFFFFFULL;
    dd.load("u64", value);
    CHECK_EQ(dd.as<uint64_t>(), value);

    for (const auto& text : {std::string("hello vlink"), std::string(), std::string("abc\n\t\r123")}) {
      dd.load("str", text);
      CHECK_EQ(dd.get_type(), "str");
      CHECK_EQ(dd.as<std::string>(), text);
    }
  }

#ifdef VLINK_TEST_SUPPORT_PROTOBUF
  TEST_CASE("empty protobuf preserves its dynamic type prefix and round trips") {
    DynamicData data;
    pb::Message source;

    SUBCASE("value") { data.load("proto", source); }
    SUBCASE("shared pointer") { data.load("proto", std::make_shared<pb::Message>()); }
    SUBCASE("raw pointer") { data.load("proto", &source); }

    REQUIRE_FALSE(data.is_empty());
    CHECK_EQ(data.get_type(), "proto");
    CHECK_EQ(data.get_data().size(), 0u);
    CHECK_EQ(data.get_data().offset(), DynamicData::get_offset());

    Bytes wire;
    REQUIRE((data >> wire));
    CHECK_EQ(wire.size(), DynamicData::get_offset());

    DynamicData received;
    REQUIRE((received << wire));
    CHECK_EQ(received.get_type(), "proto");

    pb::Message target;
    target.set_value("old");
    REQUIRE(received.convert(target));
    CHECK(target.value().empty());
  }
#endif

  TEST_CASE("load accepts a character pointer through the chars codec") {
    const char* source = "hello chars";

    DynamicData data;
    data.load("chars", source);

    REQUIRE_FALSE(data.is_empty());
    CHECK_EQ(data.as<std::string>(), source);
  }

  TEST_CASE("load and convert preserve a nested SOME/IP payload") {
    DynamicSomeipMessage source;
    source.state = 0x7FU;
    source.children = {{-2, "x"}};

    DynamicData data;
    data.load("SomeipMessage", source);

    REQUIRE_FALSE(data.is_empty());
    CHECK(data.get_type() == "SomeipMessage");
    CHECK(Serializer::get_schema_type<DynamicSomeipMessage>() == SchemaType::kRaw);

    const std::array<uint8_t, 16> expected = {0x7F, 0x00, 0x00, 0x00, 0x0B, 0xFF, 0xFE, 0x00,
                                              0x00, 0x00, 0x05, 0xEF, 0xBB, 0xBF, 'x',  0x00};
    REQUIRE(data.get_data().size() == expected.size());
    CHECK(std::memcmp(data.get_data().data(), expected.data(), expected.size()) == 0);

    Bytes wire;
    REQUIRE((data >> wire));

    DynamicData received;
    REQUIRE((received << wire));

    DynamicSomeipMessage target;
    REQUIRE(received.convert(target));
    CHECK(target.state == source.state);
    REQUIRE(target.children.size() == source.children.size());
    CHECK(target.children[0].delta == source.children[0].delta);
    CHECK(target.children[0].label == source.children[0].label);
  }

  TEST_CASE("equality compares type and payload, including empty instances") {
    DynamicData a;
    DynamicData b;
    CHECK(a == b);
    a.load("int", 42);
    CHECK(a != b);
    CHECK(a == a);

    b.load("int", 42);
    CHECK(a == b);
    CHECK_FALSE(a != b);

    b.load("int", 1);
    CHECK(a != b);
    CHECK_FALSE(a == b);

    b.load("dbl", 42.0);
    CHECK(a != b);
  }

  TEST_CASE("copy and move of an empty instance keep the type view empty") {
    DynamicData empty;

    DynamicData copied(empty);
    CHECK(copied.is_empty());
    CHECK(copied.get_type().empty());

    DynamicData moved(std::move(empty));
    CHECK(moved.is_empty());
    CHECK(moved.get_type().empty());

    DynamicData assigned;
    assigned.load("int", 1);
    assigned = copied;
    CHECK(assigned.is_empty());
    CHECK(assigned.get_type().empty());
  }

  TEST_CASE("copy and move preserve the value and type through assignment") {
    DynamicData orig;
    orig.load("int", 77);
    DynamicData copy(orig);
    CHECK(copy == orig);

    DynamicData assigned;
    assigned = orig;
    CHECK(assigned == orig);

    DynamicData moved(std::move(copy));
    CHECK(copy.is_empty());
    CHECK_EQ(moved.as<int>(), 77);
    DynamicData target;
    target = std::move(assigned);
    CHECK_EQ(target.as<int>(), 77);

    DynamicData& self = moved;
    CHECK_EQ(&(moved = self), &moved);
    CHECK_EQ(moved.as<int>(), 77);
    CHECK_EQ(moved.get_type(), "int");
    CHECK_EQ(&(moved = std::move(self)), &moved);
    CHECK_EQ(moved.as<int>(), 77);
    CHECK_EQ(moved.get_type(), "int");
  }

  TEST_CASE("wire operations reject empty input") {
    DynamicData dd;
    Bytes wire;
    CHECK_FALSE((dd >> wire));
    CHECK_FALSE((dd << wire));
  }

  TEST_CASE("operator<< rejects header without null terminator") {
    std::array<uint8_t, DynamicData::get_offset()> raw{};
    raw.fill('x');
    Bytes bytes = Bytes::deep_copy(raw.data(), raw.size());

    DynamicData dd;
    const bool de_ok = (dd << bytes);
    CHECK_FALSE(de_ok);
    CHECK(dd.is_empty());
    CHECK(dd.get_type().empty());
  }

  TEST_CASE("wire round-trips preserve both type and payload") {
    const auto round_trip = [](const auto& type, auto value) {
      DynamicData data;
      data.load(type, value);

      for (int i = 0; i < 3; ++i) {
        Bytes wire;
        REQUIRE((data >> wire));
        CHECK_FALSE(wire.empty());
        DynamicData decoded;
        REQUIRE((decoded << wire));
        CHECK_EQ(decoded.get_type(), type);
        CHECK_EQ(decoded.as<decltype(value)>(), value);
        data = decoded;
      }
    };

    round_trip("named_int", 42);
    round_trip("dbl", 2.71828);
  }
}

// NOLINTEND
