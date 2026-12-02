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

#ifdef VLINK_SUPPORT_SOMEIP

#include "./transports/someip_transport.h"

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>

#include "../common_test.h"
#include "./base/helpers.h"
#include "./base/utils.h"

TEST_SUITE("transports-SomeipTransport") {
  TEST_CASE("rpc constructor stores service instance and method") {
    SomeipTransport transport(0x1234, 0x5678, 0x0001);

    CHECK_EQ(transport.service, 0x1234);
    CHECK_EQ(transport.instance, 0x5678);
    CHECK_EQ(transport.method, 0x0001);
    CHECK(transport.groups.empty());
    CHECK_EQ(transport.field, false);
  }

  TEST_CASE("event constructor stores service instance groups and method") {
    SomeipTransport::Groups groups = {0x0001, 0x0002};
    SomeipTransport transport(0x1234, 0x5678, groups, 0x0010, false);

    CHECK_EQ(transport.service, 0x1234);
    CHECK_EQ(transport.instance, 0x5678);
    CHECK_EQ(transport.groups, groups);
    CHECK_EQ(transport.method, 0x0010);
    CHECK_EQ(transport.field, false);
  }

  TEST_CASE("field constructor stores field flag as true") {
    SomeipTransport::Groups groups = {0x0001};
    SomeipTransport transport(0x1234, 0x5678, groups, 0x0020, true);

    CHECK_EQ(transport.field, true);
    CHECK_EQ(transport.method, 0x0020);
  }

  TEST_CASE("operator== and operator!= compare all fields") {
    SomeipTransport::Groups g1 = {0x0001};
    SomeipTransport::Groups g2 = {0x0002};

    SomeipTransport a(0x1234, 0x5678, 0x0001);
    SomeipTransport b(0x1234, 0x5678, 0x0001);
    SomeipTransport c(0x1234, 0x5678, 0x0002);

    CHECK(a == a);
    CHECK(a == b);
    CHECK_FALSE(a != b);
    CHECK(a != c);

    SomeipTransport e1(0x1, 0x1, g1, 0x10, false);
    SomeipTransport e2(0x1, 0x1, g2, 0x10, false);
    SomeipTransport e3(0x1, 0x1, g1, 0x10, true);

    CHECK(e1 != e2);
    CHECK(e1 != e3);
  }

  TEST_CASE("get_transport_type returns kSomeip") {
    SomeipTransport transport(0x0001, 0x0001, 0x0001);

    CHECK(transport.get_transport_type() == TransportType::kSomeip);
  }

  TEST_CASE("invalid configs url parsing and stream output cover branches") {
    SomeipTransport::Groups groups = {0x0001, 0x0002};
    SomeipTransport transport(0x1234, 0x5678, groups, 0x0099, true);

    std::ostringstream transport_stream;
    transport_stream << transport;
    CHECK(transport_stream.str().find("SomeipTransport:") != std::string::npos);
    CHECK(transport_stream.str().find("[method]0x99") != std::string::npos);
    CHECK(transport_stream.str().find("0x0001") != std::string::npos);
    CHECK(transport_stream.str().find("|") != std::string::npos);
    CHECK(transport_stream.str().find("[field]1") != std::string::npos);
    CHECK(transport_stream.str().find("[event]") == std::string::npos);

    CHECK_FALSE(SomeipTransport(0, 1, 1).is_valid());
    CHECK_FALSE(SomeipTransport(1, 0, 1).is_valid());

    SomeipTransport pub_without_group(1, 1, SomeipTransport::Groups{}, 0, false);
    CHECK(pub_without_group.parse(kPublisher));
    CHECK_FALSE(pub_without_group.is_valid());

    SomeipTransport setter_without_field(1, 1, groups, 1, false);
    CHECK(setter_without_field.parse(kSetter));
    CHECK_FALSE(setter_without_field.is_valid());

    Url default_rpc("someip://4660/22136?method=1");
    REQUIRE(default_rpc.parse(kClient));
    CHECK_EQ(default_rpc.get_transport_type(), TransportType::kSomeip);
    const auto* parsed_rpc = static_cast<const SomeipTransport*>(default_rpc.get_target());
    REQUIRE(parsed_rpc != nullptr);
    CHECK_EQ(parsed_rpc->service, 4660);
    CHECK_EQ(parsed_rpc->instance, 22136);
    CHECK_EQ(parsed_rpc->method, 1);

    Url event("osomeip://4660/22136?groups=1|2||3&event=16&field=1");
    REQUIRE(event.parse(kGetter));
    CHECK_EQ(event.get_transport_type(), TransportType::kSomeip);
    const auto* parsed = static_cast<const SomeipTransport*>(event.get_target());
    REQUIRE(parsed != nullptr);
    CHECK_EQ(parsed->groups.size(), 3u);
    CHECK_EQ(parsed->method, 16);
    CHECK(parsed->field);

    CHECK_FALSE(Url("osomeip://4660").parse(kClient));
    CHECK_FALSE(Url("someip:///22136?method=1").parse(kClient));
    CHECK_FALSE(Url("someip://4660/1?methd=1").parse(kClient));
    CHECK_FALSE(Url("someip://70000/1?method=1").parse(kClient));
    CHECK_FALSE(Url("someip://1/70000?method=1").parse(kClient));
    CHECK_FALSE(Url("someip://1/1?method=70000").parse(kClient));

    Url leading_zero("someip://0010/0020?method=0030");
    REQUIRE(leading_zero.parse(kClient));
    const auto* parsed_lz = static_cast<const SomeipTransport*>(leading_zero.get_target());
    REQUIRE(parsed_lz != nullptr);
    CHECK_EQ(parsed_lz->service, 10);
    CHECK_EQ(parsed_lz->instance, 20);
    CHECK_EQ(parsed_lz->method, 30);
  }

  TEST_CASE("compact 3-segment url infers method event field and default group") {
    Url rpc("someip://0x1234/0x5678/0x0010#tcp");
    REQUIRE(rpc.parse(kClient));
    CHECK(rpc.is_valid());
    const auto* parsed_rpc = static_cast<const SomeipTransport*>(rpc.get_target());
    REQUIRE(parsed_rpc != nullptr);
    CHECK_EQ(parsed_rpc->service, 0x1234);
    CHECK_EQ(parsed_rpc->instance, 0x5678);
    CHECK_EQ(parsed_rpc->method, 0x0010);
    CHECK(parsed_rpc->groups.empty());
    CHECK_EQ(parsed_rpc->type, "tcp");

    Url event("someip://0x1234/0x5678/0x8010");
    REQUIRE(event.parse(kPublisher));
    CHECK(event.is_valid());
    const auto* parsed_event = static_cast<const SomeipTransport*>(event.get_target());
    REQUIRE(parsed_event != nullptr);
    CHECK_EQ(parsed_event->service, 0x1234);
    CHECK_EQ(parsed_event->instance, 0x5678);
    CHECK_EQ(parsed_event->method, 0x8010);
    CHECK_EQ(parsed_event->groups, SomeipTransport::Groups{0x8010});
    CHECK_FALSE(parsed_event->field);

    Url event_groups("osomeip://0x1234/0x5678/0x8010?groups=1|2#udp");
    REQUIRE(event_groups.parse(kSubscriber));
    CHECK(event_groups.is_valid());
    const auto* parsed_event_groups = static_cast<const SomeipTransport*>(event_groups.get_target());
    REQUIRE(parsed_event_groups != nullptr);
    CHECK_EQ(parsed_event_groups->method, 0x8010);
    CHECK_EQ(parsed_event_groups->groups, SomeipTransport::Groups({1, 2}));
    CHECK_EQ(parsed_event_groups->type, "udp");

    Url field("someip://0x1234/0x5678/0x8020");
    REQUIRE(field.parse(kSetter));
    CHECK(field.is_valid());
    const auto* parsed_field = static_cast<const SomeipTransport*>(field.get_target());
    REQUIRE(parsed_field != nullptr);
    CHECK_EQ(parsed_field->method, 0x8020);
    CHECK_EQ(parsed_field->groups, SomeipTransport::Groups{0x8020});
    CHECK(parsed_field->field);

    Url field_disabled("someip://0x1234/0x5678/0x8020?field=0");
    REQUIRE(field_disabled.parse(kGetter));
    CHECK_FALSE(field_disabled.is_valid());

    Url event_query_only("someip://0x1234/0x5678?event=0x8011");
    REQUIRE(event_query_only.parse(kPublisher));
    CHECK(event_query_only.is_valid());
    const auto* parsed_query_only = static_cast<const SomeipTransport*>(event_query_only.get_target());
    REQUIRE(parsed_query_only != nullptr);
    CHECK_EQ(parsed_query_only->method, 0x8011);
    CHECK_EQ(parsed_query_only->groups, SomeipTransport::Groups{0x8011});

    Url event_max("someip://0x1234/0x5678/0xFFFF");
    REQUIRE(event_max.parse(kPublisher));
    const auto* parsed_max = static_cast<const SomeipTransport*>(event_max.get_target());
    REQUIRE(parsed_max != nullptr);
    CHECK_EQ(parsed_max->method, 0xFFFF);
    CHECK_EQ(parsed_max->groups, SomeipTransport::Groups{1});

    CHECK_FALSE(Url("someip://0x1234/0x5678/0x0010/0x0001").parse(kClient));
    CHECK_FALSE(Url("someip://0x1234/0x5678/").parse(kClient));
    CHECK_FALSE(Url("someip://0x1234/0x5678").parse(kPublisher));
    CHECK_FALSE(Url("someip://0x1234/0x5678/0x0010?method=0x0011").parse(kClient));
    CHECK_FALSE(Url("someip://0x1234/0x5678/0x8010?event=0x8011").parse(kPublisher));
    CHECK_FALSE(Url("someip://0x1234/0x5678/70000").parse(kClient));
    Url zero_event("someip://0x1234/0x5678/0");
    REQUIRE(zero_event.parse(kPublisher));
    CHECK_FALSE(zero_event.is_valid());

    // Reusing the same Url across Getter -> Publisher must reset field=false.
    Url reused("someip://0x1234/0x5678/0x8020");
    REQUIRE(reused.parse(kGetter));
    CHECK(static_cast<const SomeipTransport*>(reused.get_target())->field);
    REQUIRE(reused.parse(kPublisher));
    CHECK_FALSE(static_cast<const SomeipTransport*>(reused.get_target())->field);
  }

  TEST_CASE("load_global_config_file integrates structured mappings and supports reload") {
    const auto base = std::filesystem::path(Utils::get_tmp_dir()) / ("vlink_someip_cfg_remap_" + Utils::get_pid_str());
    const auto cfg1 = std::filesystem::path(base).concat("_1.json");
    const auto cfg2 = std::filesystem::path(base).concat("_2.json");
    const auto bad_cfg = std::filesystem::path(base).concat("_bad.json");
    const auto trailing_cfg = std::filesystem::path(base).concat("_trailing.json");

    {
      std::ofstream out(cfg1);
      out << R"({
        "mappings": [
          {
            "url": "someip://hal/imu",
            "service": "0x1234",
            "instance": "0x0001",
            "method": "0x8010",
            "groups": ["0x0001", "0x0002"],
            "field": false,
            "protocol": "udp"
          },
          {
            "url": "hal/rpc",
            "service": 4660,
            "instance": 1,
            "method": 5,
            "protocol": "tcp"
          },
          {
            "url": "someip://hal/override",
            "service": "0x1234",
            "instance": "0x0001",
            "method": "0x8011",
            "protocol": "tcp"
          },
          {
            "url": "someip://hal/override",
            "service": "0x1234",
            "instance": "0x0001",
            "method": "0x8011",
            "protocol": ""
          },
          {
            "url": "dds://hal/bad_scheme",
            "service": "0x1234",
            "instance": "0x0001",
            "method": "0x8012"
          },
          {
            "url": "someip://hal/bad_proto",
            "service": "0x1234",
            "instance": "0x0001",
            "method": "0x8013",
            "protocol": "sctp"
          },
          {
            "url": "someip://hal/missing_method",
            "service": "0x1234",
            "instance": "0x0001"
          }
        ],
        "opensomeip": {
          "mappings": [
            {
              "url": "osomeip://hal/override",
              "service": "0x2345",
              "instance": "0x0002",
              "method": "0x8022",
              "groups": ["0x9"]
            }
          ]
        }
      })";
    }

    REQUIRE(SomeipTransport::load_global_config_file(Helpers::path_to_string(cfg1)));

    Url imu("someip://hal/imu");
    REQUIRE(imu.parse(kPublisher));
    CHECK(imu.is_valid());
    const auto* parsed_imu = static_cast<const SomeipTransport*>(imu.get_target());
    REQUIRE(parsed_imu != nullptr);
    CHECK_EQ(parsed_imu->service, 0x1234);
    CHECK_EQ(parsed_imu->instance, 0x0001);
    CHECK_EQ(parsed_imu->method, 0x8010);
    CHECK_EQ(parsed_imu->groups, SomeipTransport::Groups({0x0001, 0x0002}));
    CHECK_FALSE(parsed_imu->field);
    CHECK_EQ(parsed_imu->type, "udp");

    // Empty ?groups= preserves mapping groups.
    Url imu_empty_groups("someip://hal/imu?groups=");
    REQUIRE(imu_empty_groups.parse(kPublisher));
    CHECK_EQ(static_cast<const SomeipTransport*>(imu_empty_groups.get_target())->groups,
             SomeipTransport::Groups({0x0001, 0x0002}));

    // Explicit field=false in mappings prevents Getter/Setter unless caller overrides ?field=1.
    Url imu_as_getter("someip://hal/imu");
    REQUIRE(imu_as_getter.parse(kGetter));
    CHECK_FALSE(imu_as_getter.is_valid());

    // Caller query (?event=, ?groups=, ?field=) and fragment override mapping fields.
    Url imu_override("someip://hal/imu?event=0x8099&groups=0x7&field=1#tcp");
    REQUIRE(imu_override.parse(kGetter));
    CHECK(imu_override.is_valid());
    const auto* parsed_imu_override = static_cast<const SomeipTransport*>(imu_override.get_target());
    REQUIRE(parsed_imu_override != nullptr);
    CHECK_EQ(parsed_imu_override->method, 0x8099);
    CHECK_EQ(parsed_imu_override->groups, SomeipTransport::Groups{0x7});
    CHECK(parsed_imu_override->field);
    CHECK_EQ(parsed_imu_override->type, "tcp");

    Url rpc("osomeip://hal/rpc");
    REQUIRE(rpc.parse(kClient));
    CHECK(rpc.is_valid());
    const auto* parsed_rpc = static_cast<const SomeipTransport*>(rpc.get_target());
    REQUIRE(parsed_rpc != nullptr);
    CHECK_EQ(parsed_rpc->service, 0x1234);
    CHECK_EQ(parsed_rpc->instance, 0x0001);
    CHECK_EQ(parsed_rpc->method, 0x0005);
    CHECK_EQ(parsed_rpc->type, "tcp");

    // Caller ?method= overrides mapped RPC method.
    Url rpc_override("someip://hal/rpc?method=0x0006");
    REQUIRE(rpc_override.parse(kClient));
    CHECK_EQ(static_cast<const SomeipTransport*>(rpc_override.get_target())->method, 0x0006);

    Url overridden("someip://hal/override#tcp");
    REQUIRE(overridden.parse(kGetter));
    CHECK(overridden.is_valid());
    const auto* parsed_override = static_cast<const SomeipTransport*>(overridden.get_target());
    REQUIRE(parsed_override != nullptr);
    CHECK_EQ(parsed_override->service, 0x2345);
    CHECK_EQ(parsed_override->instance, 0x0002);
    CHECK_EQ(parsed_override->method, 0x8022);
    CHECK_EQ(parsed_override->groups, SomeipTransport::Groups{0x9});
    CHECK(parsed_override->field);
    CHECK_EQ(parsed_override->type, "tcp");

    CHECK_FALSE(Url("someip://hal/bad_scheme").parse(kPublisher));
    CHECK_FALSE(Url("someip://hal/bad_proto").parse(kPublisher));
    CHECK_FALSE(Url("someip://hal/missing_method").parse(kPublisher));

    // Invalid JSON, trailing garbage JSON, directory path, or missing file must fail without clobbering existing state.
    {
      std::ofstream out(bad_cfg);
      out << "[1, 2, 3]";
    }
    {
      std::ofstream out(trailing_cfg);
      out << "{} {}";
    }
    CHECK_FALSE(SomeipTransport::load_global_config_file(Helpers::path_to_string(bad_cfg)));
    CHECK_FALSE(SomeipTransport::load_global_config_file(Helpers::path_to_string(trailing_cfg)));
    CHECK_FALSE(SomeipTransport::load_global_config_file(Helpers::path_to_string(cfg1.parent_path())));
    CHECK_FALSE(SomeipTransport::load_global_config_file(
        Helpers::path_to_string(std::filesystem::path(base).concat("_missing.json"))));
    CHECK(imu.parse(kPublisher));

    // Reloading a clean config replaces the previous mapping table; even an already-parsed Url must reflect removal.
    {
      std::ofstream out(cfg2);
      out << "{}";
    }
    REQUIRE(SomeipTransport::load_global_config_file(Helpers::path_to_string(cfg2)));
    CHECK_FALSE(imu.parse(kPublisher));
    CHECK_FALSE(Url("someip://hal/imu").parse(kPublisher));

    const std::string prev_someip_cfg = Utils::get_env("VLINK_SOMEIP_CFG");

    if (!prev_someip_cfg.empty()) {
      static_cast<void>(SomeipTransport::load_global_config_file(prev_someip_cfg));
    }

    std::filesystem::remove(cfg1);
    std::filesystem::remove(cfg2);
    std::filesystem::remove(bad_cfg);
    std::filesystem::remove(trailing_cfg);
  }
}

#endif  // VLINK_SUPPORT_SOMEIP

// NOLINTEND
