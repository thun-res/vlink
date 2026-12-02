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

#ifdef VLINK_SUPPORT_VSOMEIP

#include "./transports/vsomeip_transport.h"

#include <doctest/doctest.h>

#include <set>
#include <sstream>
#include <string>

#include "../common_test.h"

TEST_SUITE("transports-VSomeipTransport") {
  TEST_CASE("rpc constructor stores service instance and method") {
    VSomeipTransport transport(0x1234, 0x5678, 0x0001);

    CHECK_EQ(transport.service, 0x1234);
    CHECK_EQ(transport.instance, 0x5678);
    CHECK_EQ(transport.method, 0x0001);
    CHECK(transport.groups.empty());
    CHECK_EQ(transport.field, false);
  }

  TEST_CASE("event constructor stores service instance groups and method") {
    VSomeipTransport::Groups groups = {0x0001, 0x0002};
    VSomeipTransport transport(0x1234, 0x5678, groups, 0x0010, false);

    CHECK_EQ(transport.service, 0x1234);
    CHECK_EQ(transport.instance, 0x5678);
    CHECK_EQ(transport.groups, groups);
    CHECK_EQ(transport.method, 0x0010);
    CHECK_EQ(transport.field, false);
  }

  TEST_CASE("field constructor stores field flag as true") {
    VSomeipTransport::Groups groups = {0x0001};
    VSomeipTransport transport(0x1234, 0x5678, groups, 0x0020, true);

    CHECK_EQ(transport.field, true);
    CHECK_EQ(transport.method, 0x0020);
  }

  TEST_CASE("groups set stores all provided group ids") {
    VSomeipTransport::Groups groups = {0x0001, 0x0002, 0x0003};
    VSomeipTransport transport(0x1, 0x1, groups, 0x01);

    CHECK_EQ(transport.groups.size(), 3u);
    CHECK_EQ(transport.groups.count(0x0001), 1u);
    CHECK_EQ(transport.groups.count(0x0002), 1u);
    CHECK_EQ(transport.groups.count(0x0003), 1u);
  }

  TEST_CASE("single group is stored correctly") {
    VSomeipTransport::Groups groups = {0x0005};
    VSomeipTransport transport(0x1, 0x1, groups, 0x02);

    CHECK_EQ(transport.groups.size(), 1u);
    CHECK_EQ(transport.groups.count(0x0005), 1u);
  }

  TEST_CASE("operator== holds for equal rpc configs") {
    VSomeipTransport a(0x1234, 0x5678, 0x0001);
    VSomeipTransport b(0x1234, 0x5678, 0x0001);

    CHECK(a == b);
    CHECK_FALSE(a != b);
  }

  TEST_CASE("operator== holds for equal event configs") {
    VSomeipTransport::Groups g = {0x0001};

    VSomeipTransport a(0x1234, 0x5678, g, 0x0010, false);
    VSomeipTransport b(0x1234, 0x5678, g, 0x0010, false);

    CHECK(a == b);
  }

  TEST_CASE("operator!= detects differing service") {
    VSomeipTransport a(0x0001, 0x0002, 0x0003);
    VSomeipTransport b(0x0002, 0x0002, 0x0003);

    CHECK(a != b);
    CHECK_FALSE(a == b);
  }

  TEST_CASE("operator!= detects differing instance") {
    VSomeipTransport a(0x0001, 0x0001, 0x0003);
    VSomeipTransport b(0x0001, 0x0002, 0x0003);

    CHECK(a != b);
  }

  TEST_CASE("operator!= detects differing method") {
    VSomeipTransport a(0x0001, 0x0002, 0x0003);
    VSomeipTransport b(0x0001, 0x0002, 0x0004);

    CHECK(a != b);
  }

  TEST_CASE("operator!= detects differing field flag") {
    VSomeipTransport::Groups g = {0x0001};

    VSomeipTransport a(0x1234, 0x5678, g, 0x0010, false);
    VSomeipTransport b(0x1234, 0x5678, g, 0x0010, true);

    CHECK(a != b);
  }

  TEST_CASE("operator!= detects differing event id") {
    VSomeipTransport::Groups g = {0x0001};

    VSomeipTransport a(0x1, 0x1, g, 0x0010, false);
    VSomeipTransport b(0x1, 0x1, g, 0x0020, false);

    CHECK(a != b);
  }

  TEST_CASE("operator!= detects differing groups") {
    VSomeipTransport::Groups g1 = {0x0001};
    VSomeipTransport::Groups g2 = {0x0002};

    VSomeipTransport a(0x1, 0x1, g1, 0x01, false);
    VSomeipTransport b(0x1, 0x1, g2, 0x01, false);

    CHECK(a != b);
  }

  TEST_CASE("self equality for rpc config") {
    VSomeipTransport a(0x1234, 0x5678, 0x0001);

    CHECK(a == a);
    CHECK_FALSE(a != a);
  }

  TEST_CASE("get_transport_type returns kVSomeip") {
    VSomeipTransport transport(0x0001, 0x0001, 0x0001);

    CHECK(transport.get_transport_type() == TransportType::kVSomeip);
  }

  TEST_CASE("invalid configs url parsing and stream output cover branches") {
    VSomeipTransport::Groups groups = {0x0001, 0x0002};
    VSomeipTransport transport(0x1234, 0x5678, groups, 0x0099, true);

    std::ostringstream transport_stream;
    transport_stream << transport;
    CHECK(transport_stream.str().find("VSomeipTransport:") != std::string::npos);
    CHECK(transport_stream.str().find("[method]0x99") != std::string::npos);
    CHECK(transport_stream.str().find("0x0001") != std::string::npos);
    CHECK(transport_stream.str().find("|") != std::string::npos);
    CHECK(transport_stream.str().find("[field]1") != std::string::npos);
    CHECK(transport_stream.str().find("[event]") == std::string::npos);

    CHECK_FALSE(VSomeipTransport(0, 1, 1).is_valid());
    CHECK_FALSE(VSomeipTransport(1, 0, 1).is_valid());

    VSomeipTransport pub_without_group(1, 1, VSomeipTransport::Groups{}, 0, false);
    CHECK(pub_without_group.parse(kPublisher));
    CHECK_FALSE(pub_without_group.is_valid());

    VSomeipTransport setter_without_field(1, 1, groups, 1, false);
    CHECK(setter_without_field.parse(kSetter));
    CHECK_FALSE(setter_without_field.is_valid());

    Url rpc("vsomeip://4660/22136?method=1");
    CHECK(rpc.parse(kClient));

    Url event("vsomeip://4660/22136?groups=1|2||3&event=16&field=1");
    REQUIRE(event.parse(kGetter));
    const auto* parsed = static_cast<const VSomeipTransport*>(event.get_target());
    REQUIRE(parsed != nullptr);
    CHECK_EQ(parsed->groups.size(), 3u);
    CHECK_EQ(parsed->method, 16);
    CHECK(parsed->field);

    CHECK_FALSE(Url("vsomeip://4660").parse(kClient));
    CHECK_FALSE(Url("vsomeip:///22136?method=1").parse(kClient));
    CHECK_FALSE(Url("vsomeip://4660/1?methd=1").parse(kClient));
    CHECK_FALSE(Url("vsomeip://70000/1?method=1").parse(kClient));
    CHECK_FALSE(Url("vsomeip://1/70000?method=1").parse(kClient));
    CHECK_FALSE(Url("vsomeip://1/1?method=70000").parse(kClient));

    Url leading_zero("vsomeip://0010/0020?method=0030");
    REQUIRE(leading_zero.parse(kClient));
    const auto* parsed_leading_zero = static_cast<const VSomeipTransport*>(leading_zero.get_target());
    REQUIRE(parsed_leading_zero != nullptr);
    CHECK_EQ(parsed_leading_zero->service, 10);
    CHECK_EQ(parsed_leading_zero->instance, 20);
    CHECK_EQ(parsed_leading_zero->method, 30);
  }

  TEST_CASE("compact 3-segment url infers method event field and default group") {
    Url rpc("vsomeip://0x1234/0x5678/0x0010#tcp");
    REQUIRE(rpc.parse(kClient));
    CHECK(rpc.is_valid());
    const auto* parsed_rpc = static_cast<const VSomeipTransport*>(rpc.get_target());
    REQUIRE(parsed_rpc != nullptr);
    CHECK_EQ(parsed_rpc->service, 0x1234);
    CHECK_EQ(parsed_rpc->instance, 0x5678);
    CHECK_EQ(parsed_rpc->method, 0x0010);
    CHECK(parsed_rpc->groups.empty());
    CHECK_EQ(parsed_rpc->type, "tcp");

    Url event("vsomeip://0x1234/0x5678/0x8010");
    REQUIRE(event.parse(kPublisher));
    CHECK(event.is_valid());
    const auto* parsed_event = static_cast<const VSomeipTransport*>(event.get_target());
    REQUIRE(parsed_event != nullptr);
    CHECK_EQ(parsed_event->service, 0x1234);
    CHECK_EQ(parsed_event->instance, 0x5678);
    CHECK_EQ(parsed_event->method, 0x8010);
    CHECK_EQ(parsed_event->groups, VSomeipTransport::Groups{0x8010});
    CHECK_FALSE(parsed_event->field);

    Url event_groups("vsomeip://0x1234/0x5678/0x8010?groups=1|2#udp");
    REQUIRE(event_groups.parse(kSubscriber));
    CHECK(event_groups.is_valid());
    const auto* parsed_event_groups = static_cast<const VSomeipTransport*>(event_groups.get_target());
    REQUIRE(parsed_event_groups != nullptr);
    CHECK_EQ(parsed_event_groups->method, 0x8010);
    CHECK_EQ(parsed_event_groups->groups, VSomeipTransport::Groups({1, 2}));
    CHECK_EQ(parsed_event_groups->type, "udp");

    Url field("vsomeip://0x1234/0x5678/0x8020");
    REQUIRE(field.parse(kSetter));
    CHECK(field.is_valid());
    const auto* parsed_field = static_cast<const VSomeipTransport*>(field.get_target());
    REQUIRE(parsed_field != nullptr);
    CHECK_EQ(parsed_field->method, 0x8020);
    CHECK_EQ(parsed_field->groups, VSomeipTransport::Groups{0x8020});
    CHECK(parsed_field->field);

    Url field_disabled("vsomeip://0x1234/0x5678/0x8020?field=0");
    REQUIRE(field_disabled.parse(kGetter));
    CHECK_FALSE(field_disabled.is_valid());

    Url event_query_only("vsomeip://0x1234/0x5678?event=0x8011");
    REQUIRE(event_query_only.parse(kPublisher));
    CHECK(event_query_only.is_valid());
    const auto* parsed_query_only = static_cast<const VSomeipTransport*>(event_query_only.get_target());
    REQUIRE(parsed_query_only != nullptr);
    CHECK_EQ(parsed_query_only->method, 0x8011);
    CHECK_EQ(parsed_query_only->groups, VSomeipTransport::Groups{0x8011});

    CHECK_FALSE(Url("vsomeip://0x1234/0x5678/0x0010/0x0001").parse(kClient));
    CHECK_FALSE(Url("vsomeip://0x1234/0x5678/").parse(kClient));
    CHECK_FALSE(Url("vsomeip://0x1234/0x5678").parse(kPublisher));
    CHECK_FALSE(Url("vsomeip://0x1234/0x5678/0x0010?method=0x0011").parse(kClient));
    CHECK_FALSE(Url("vsomeip://0x1234/0x5678/0x8010?event=0x8011").parse(kPublisher));
    CHECK_FALSE(Url("vsomeip://0x1234/0x5678/70000").parse(kClient));
    Url zero_event("vsomeip://0x1234/0x5678/0");
    REQUIRE(zero_event.parse(kPublisher));
    CHECK_FALSE(zero_event.is_valid());

    // Reusing the same Url across Getter -> Publisher must reset field=false.
    Url reused("vsomeip://0x1234/0x5678/0x8020");
    REQUIRE(reused.parse(kGetter));
    CHECK(static_cast<const VSomeipTransport*>(reused.get_target())->field);
    REQUIRE(reused.parse(kPublisher));
    CHECK_FALSE(static_cast<const VSomeipTransport*>(reused.get_target())->field);
  }
}

#endif  // VLINK_SUPPORT_VSOMEIP

// NOLINTEND
