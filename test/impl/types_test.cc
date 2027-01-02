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

#include "./impl/types.h"

#include <doctest/doctest.h>

#include <sstream>
#include <string>
#include <type_traits>

#include "../common_test.h"

TEST_SUITE("impl-ImplType") {
  TEST_CASE("enumerator values match the documented bitmask layout") {
    CHECK_EQ(static_cast<int>(kUnknownImplType), 0);
    CHECK_EQ(static_cast<int>(kPublisher), 1);
    CHECK_EQ(static_cast<int>(kSubscriber), 2);
    CHECK_EQ(static_cast<int>(kSetter), 4);
    CHECK_EQ(static_cast<int>(kGetter), 8);
    CHECK_EQ(static_cast<int>(kServer), 16);
    CHECK_EQ(static_cast<int>(kClient), 32);
  }
}

TEST_SUITE("impl-TransportType") {
  TEST_CASE("enumerator values match the documented transport table") {
    CHECK_EQ(static_cast<uint8_t>(TransportType::kUnknown), 0);
    CHECK_EQ(static_cast<uint8_t>(TransportType::kIntra), 1);
    CHECK_EQ(static_cast<uint8_t>(TransportType::kShm), 2);
    CHECK_EQ(static_cast<uint8_t>(TransportType::kShm2), 3);
    CHECK_EQ(static_cast<uint8_t>(TransportType::kZenoh), 4);
    CHECK_EQ(static_cast<uint8_t>(TransportType::kDds), 5);
    CHECK_EQ(static_cast<uint8_t>(TransportType::kDdsc), 6);
    CHECK_EQ(static_cast<uint8_t>(TransportType::kDdsr), 7);
    CHECK_EQ(static_cast<uint8_t>(TransportType::kVSomeip), 8);
    CHECK_EQ(static_cast<uint8_t>(TransportType::kSomeip), 9);
    CHECK_EQ(static_cast<uint8_t>(TransportType::kMqtt), 10);
    CHECK_EQ(static_cast<uint8_t>(TransportType::kFdbus), 11);
  }
}

TEST_SUITE("impl-InitType") {
  TEST_CASE("enumerator values are 0 and 1") {
    CHECK_EQ(static_cast<uint8_t>(InitType::kWithoutInit), 0);
    CHECK_EQ(static_cast<uint8_t>(InitType::kWithInit), 1);
  }
}

TEST_SUITE("impl-SecurityType") {
  TEST_CASE("enumerator values are 0 and 1") {
    CHECK_EQ(static_cast<uint8_t>(SecurityType::kWithoutSecurity), 0);
    CHECK_EQ(static_cast<uint8_t>(SecurityType::kWithSecurity), 1);
  }
}

TEST_SUITE("impl-ActionType") {
  TEST_CASE("enumerator values follow documented sequence") {
    CHECK_EQ(static_cast<uint8_t>(ActionType::kUnknownAction), 0);
    CHECK_EQ(static_cast<uint8_t>(ActionType::kClientRequest), 1);
    CHECK_EQ(static_cast<uint8_t>(ActionType::kClientResponse), 2);
    CHECK_EQ(static_cast<uint8_t>(ActionType::kServerRequest), 3);
    CHECK_EQ(static_cast<uint8_t>(ActionType::kServerResponse), 4);
    CHECK_EQ(static_cast<uint8_t>(ActionType::kPublish), 5);
    CHECK_EQ(static_cast<uint8_t>(ActionType::kSubscribe), 6);
    CHECK_EQ(static_cast<uint8_t>(ActionType::kSet), 7);
    CHECK_EQ(static_cast<uint8_t>(ActionType::kGet), 8);
  }
}

TEST_SUITE("impl-SchemaType") {
  TEST_CASE("enumerator values follow documented sequence") {
    CHECK_EQ(static_cast<uint8_t>(SchemaType::kUnknown), 0);
    CHECK_EQ(static_cast<uint8_t>(SchemaType::kRaw), 1);
    CHECK_EQ(static_cast<uint8_t>(SchemaType::kZeroCopy), 2);
    CHECK_EQ(static_cast<uint8_t>(SchemaType::kProtobuf), 3);
    CHECK_EQ(static_cast<uint8_t>(SchemaType::kFlatbuffers), 4);
  }
}

TEST_SUITE("impl-Timeout") {
  TEST_CASE("default and infinite timeouts use the documented millisecond values") {
    CHECK_EQ(Timeout::kDefaultInterval.count(), 5000);
    CHECK_EQ(Timeout::kInfinite.count(), -1);
  }

  TEST_CASE("Timeout is a final struct") { CHECK(std::is_final_v<Timeout>); }
}

TEST_SUITE("impl-SampleLostInfo") {
  TEST_CASE("default construction yields total and lost equal to zero") {
    SampleLostInfo info;

    CHECK_EQ(info.total, 0u);
    CHECK_EQ(info.lost, 0u);
  }

  TEST_CASE("operator<< produces non-empty output containing numeric values") {
    SampleLostInfo info;
    info.total = 42;
    info.lost = 3;

    std::ostringstream oss;
    oss << info;
    std::string out = oss.str();

    CHECK_FALSE(out.empty());
    CHECK_NE(out.find("42"), std::string::npos);
    CHECK_NE(out.find("3"), std::string::npos);
  }
}

TEST_SUITE("impl-Version") {
  TEST_CASE("the default version has unset components") {
    Version v;
    CHECK_EQ(v.major, -1);
    CHECK_EQ(v.minor, -1);
    CHECK_EQ(v.patch, -1);
    CHECK_FALSE(v.is_valid());
    CHECK_EQ(v.to_string(), "-1.-1.-1");
  }

  TEST_CASE("from_string parses major.minor.patch including zero and multi-digit components") {
    const auto check_version = [](const char* text, int major, int minor, int patch) {
      CAPTURE(text);
      const auto v = Version::from_string(text);
      CHECK_EQ(v.major, major);
      CHECK_EQ(v.minor, minor);
      CHECK_EQ(v.patch, patch);
      CHECK(v.is_valid());
      CHECK_EQ(v.to_string(), text);
    };

    check_version("2.1.0", 2, 1, 0);
    check_version("0.0.0", 0, 0, 0);
    check_version("100.200.300", 100, 200, 300);
  }

  TEST_CASE("partial versions retain the supplied components and remain invalid") {
    CHECK_FALSE(Version::from_string("").is_valid());
    const auto major = Version::from_string("3");
    CHECK_EQ(major.major, 3);
    CHECK_FALSE(major.is_valid());

    const auto partial = Version::from_string("2.5");
    CHECK_EQ(partial.major, 2);
    CHECK_EQ(partial.minor, 5);
    CHECK_FALSE(partial.is_valid());
  }

  TEST_CASE("operator== and operator!= compare all three components") {
    Version a = Version::from_string("1.2.3");
    Version b = Version::from_string("1.2.3");
    Version c = Version::from_string("1.2.4");

    CHECK(a == b);
    CHECK_FALSE(a != b);
    CHECK(a != c);
    CHECK_FALSE(a == c);
    CHECK_FALSE(a < b);
    CHECK_FALSE(a > b);
  }

  TEST_CASE("version ordering compares major then minor then patch") {
    const auto base = Version::from_string("1.2.3");
    for (const char* text : {"2.0.0", "1.3.0", "1.2.4"}) {
      CAPTURE(text);
      const auto higher = Version::from_string(text);
      CHECK(base < higher);
      CHECK(higher > base);
      CHECK_FALSE(higher < base);
      CHECK_FALSE(base > higher);
    }
  }
}

TEST_SUITE("impl-SchemaData") {
  TEST_CASE("default construction leaves all fields at zero/empty/kUnknown") {
    SchemaData sd;

    CHECK(sd.name.empty());
    CHECK(sd.encoding.empty());
    CHECK_EQ(sd.schema_type, SchemaType::kUnknown);
    CHECK(sd.data.empty());
  }

  TEST_CASE("infer_ser_type classifies textual and raw aliases as kRaw") {
    CHECK_EQ(SchemaData::infer_ser_type("raw"), SchemaType::kRaw);
    CHECK_EQ(SchemaData::infer_ser_type("string"), SchemaType::kRaw);
    CHECK_EQ(SchemaData::infer_ser_type("std::string"), SchemaType::kRaw);
    CHECK_EQ(SchemaData::infer_ser_type("text"), SchemaType::kRaw);
    CHECK_EQ(SchemaData::infer_ser_type("json"), SchemaType::kRaw);
    CHECK_EQ(SchemaData::infer_ser_type("application/json"), SchemaType::kRaw);
    CHECK_EQ(SchemaData::infer_ser_type("text/json"), SchemaType::kRaw);
  }

  TEST_CASE("infer_ser_type classifies vlink::zerocopy:: prefixed types as kZeroCopy") {
    CHECK_EQ(SchemaData::infer_ser_type("vlink::zerocopy::CameraFrame"), SchemaType::kZeroCopy);
    CHECK_EQ(SchemaData::infer_ser_type("vlink::zerocopy::PointCloud"), SchemaType::kZeroCopy);
    CHECK_EQ(SchemaData::infer_ser_type("vlink::zerocopy::RawData"), SchemaType::kZeroCopy);
  }

  TEST_CASE("infer_ser_type returns kUnknown for unrecognised names") {
    CHECK_EQ(SchemaData::infer_ser_type(""), SchemaType::kUnknown);
    CHECK_EQ(SchemaData::infer_ser_type("demo.proto.PointCloud"), SchemaType::kUnknown);
    CHECK_EQ(SchemaData::infer_ser_type("demo.fbs.Table"), SchemaType::kUnknown);
  }

  TEST_CASE("resolve_type uses explicit schema_type first") {
    CHECK_EQ(SchemaData::resolve_type(SchemaType::kProtobuf, "vlink::zerocopy::X", "flatbuffers"),
             SchemaType::kProtobuf);
  }

  TEST_CASE("resolve_type falls back to encoding when schema_type is kUnknown") {
    CHECK_EQ(SchemaData::resolve_type(SchemaType::kUnknown, "irrelevant", "protobuf"), SchemaType::kProtobuf);
    CHECK_EQ(SchemaData::resolve_type(SchemaType::kUnknown, "irrelevant", "bfbs"), SchemaType::kFlatbuffers);
    CHECK_EQ(SchemaData::resolve_type(SchemaType::kUnknown, "irrelevant", "blob"), SchemaType::kRaw);
  }

  TEST_CASE("resolve_type falls back to ser_type when schema_type and encoding are unknown") {
    CHECK_EQ(SchemaData::resolve_type(SchemaType::kUnknown, "vlink::zerocopy::PointCloud", ""), SchemaType::kZeroCopy);
    CHECK_EQ(SchemaData::resolve_type(SchemaType::kUnknown, "string", ""), SchemaType::kRaw);
  }

  TEST_CASE("SchemaData copies and moves preserve all fields") {
    SchemaData a;
    a.name = "test.Message";
    a.encoding = "protobuf";
    a.schema_type = SchemaType::kProtobuf;
    a.data = Bytes::create(10);

    SchemaData b = a;

    CHECK_EQ(b.name, a.name);
    CHECK_EQ(b.encoding, a.encoding);
    CHECK_EQ(b.schema_type, a.schema_type);
    CHECK_EQ(b.data.size(), a.data.size());
    CHECK_NE(b.data.data(), a.data.data());

    SchemaData moved = std::move(a);
    CHECK_EQ(moved.name, "test.Message");
    CHECK_EQ(moved.encoding, "protobuf");
    CHECK_EQ(moved.schema_type, SchemaType::kProtobuf);
    CHECK_EQ(moved.data.size(), 10u);
  }
}

// NOLINTEND
