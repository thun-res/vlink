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

#include <cstdint>
#include <vector>

#include "../common_test.h"
#include "./extension/discovery_reporter.h"
#include "./extension/discovery_viewer.h"

TEST_SUITE("extension-DiscoveryViewer") {
  TEST_CASE("filter type enum values are sequential and distinct") {
    CHECK_EQ(static_cast<uint8_t>(DiscoveryViewer::kFilterNone), 0u);
    CHECK_EQ(static_cast<uint8_t>(DiscoveryViewer::kFilterAvailable), 1u);
    CHECK_EQ(static_cast<uint8_t>(DiscoveryViewer::kFilterNative), 2u);
  }

  TEST_CASE("the listen port follows the discovery domain") {
    CHECK_FALSE(DiscoveryViewer::get_listen_address().empty());
    CHECK_LE(DiscoveryViewer::get_listen_domain(), 255U);
    CHECK_EQ(DiscoveryViewer::get_listen_port(),
             static_cast<uint16_t>(29600 + static_cast<int>(DiscoveryViewer::get_listen_domain())));
  }

  TEST_CASE("convert_type maps all known role tokens") {
    CHECK_EQ(DiscoveryViewer::convert_type("Ser"), kServer);
    CHECK_EQ(DiscoveryViewer::convert_type("Cli"), kClient);
    CHECK_EQ(DiscoveryViewer::convert_type("Pub"), kPublisher);
    CHECK_EQ(DiscoveryViewer::convert_type("Sub"), kSubscriber);
    CHECK_EQ(DiscoveryViewer::convert_type("Set"), kSetter);
    CHECK_EQ(DiscoveryViewer::convert_type("Get"), kGetter);
  }

  TEST_CASE("convert_type returns kUnknownImplType for unknown tokens") {
    CHECK_EQ(DiscoveryViewer::convert_type(""), kUnknownImplType);
    CHECK_EQ(DiscoveryViewer::convert_type("xyz"), kUnknownImplType);
    CHECK_EQ(DiscoveryViewer::convert_type("pub"), kUnknownImplType);
    CHECK_EQ(DiscoveryViewer::convert_type(" Pub"), kUnknownImplType);
  }

  TEST_CASE("role labels and process counts agree for single and combined roles") {
    std::vector<DiscoveryViewer::Process> procs;
    for (auto type : {kPublisher, kSetter, kSubscriber, kGetter, kServer, kClient}) {
      procs.emplace_back().type = type;
    }

    const auto check = [&procs](uint32_t type, const char* label, const char* counts) {
      CAPTURE(type);
      CHECK_EQ(DiscoveryViewer::convert_type_to_view(type), label);
      CHECK_EQ(DiscoveryViewer::convert_type_to_view(type, procs), counts);
    };

    check(kPublisher, "Pub|---", "Pub*1|-----");
    check(kSubscriber, "---|Sub", "-----|Sub*1");
    check(kSetter, "Set|---", "Set*1|-----");
    check(kGetter, "---|Get", "-----|Get*1");
    check(kServer, "Ser|---", "Ser*1|-----");
    check(kClient, "---|Cli", "-----|Cli*1");
    check(kPublisher | kSubscriber, "Pub|Sub", "Pub*1|Sub*1");
    check(kPublisher | kGetter, "Pub|Get", "Pub*1|Get*1");
    check(kSetter | kSubscriber, "Set|Sub", "Set*1|Sub*1");
    check(kPublisher | kSetter, "Pub|---", "Pub*2|-----");
    check(kPublisher | kSetter | kSubscriber, "Pub|Sub", "Pub*2|Sub*1");
    check(kPublisher | kSetter | kGetter, "Pub|Get", "Pub*2|Get*1");
    check(kPublisher | kSetter | kSubscriber | kGetter, "Pub|Sub", "Pub*2|Sub*2");
    check(kSubscriber | kGetter, "---|Sub", "-----|Sub*2");
    check(kSubscriber | kGetter | kPublisher, "Pub|Sub", "Pub*1|Sub*2");
    check(kSubscriber | kGetter | kSetter, "Set|Sub", "Set*1|Sub*2");
    check(kServer | kPublisher, "???|???", "?????|?????");

    procs.emplace_back().type = kGetter;
    procs.emplace_back().type = kServer;
    check(kSetter | kGetter, "Set|Get", "Set*1|Get*2");
    check(kServer | kClient, "Ser|Cli", "Ser*2|Cli*1");

    procs.clear();
    check(0u, "???|???", "?????|?????");
    DiscoveryViewer::Process publisher;
    publisher.type = kPublisher;
    procs.assign(15, publisher);
    CHECK_EQ(DiscoveryViewer::convert_type_to_view(kPublisher, procs), "Pub*~|-----");
  }

  TEST_CASE("process default construction has zero pid, type and profiler -1") {
    DiscoveryViewer::Process p;
    CHECK_EQ(p.pid, 0u);
    CHECK_EQ(p.type, 0u);
    CHECK_EQ(p.profiler, doctest::Approx(-1.0));
    CHECK(p.host.empty());
    CHECK(p.name.empty());
    CHECK(p.ip_list.empty());
  }

  TEST_CASE("process ordering breaks ties by host, name, pid and numeric IP") {
    DiscoveryViewer::Process a;
    DiscoveryViewer::Process b;
    a.type = kPublisher;
    b.type = kSubscriber;
    CHECK(a < b);

    b.type = a.type;
    a.host = "alpha";
    b.host = "beta";
    a.pid = 100;
    b.pid = 1;
    CHECK(a < b);
    CHECK_FALSE(b < a);

    b.host = a.host;
    a.name = "alpha";
    b.name = "beta";
    a.ip_list = {"10.0.0.2"};
    b.ip_list = {"10.0.0.1"};
    CHECK(a < b);

    b.name = a.name;
    b.pid = 200;
    CHECK(a < b);
    CHECK_FALSE(b < a);

    b.pid = a.pid;
    b.ip_list = {"10.0.0.10"};
    CHECK(a < b);
    CHECK_FALSE(b < a);
    CHECK_FALSE(a < a);
  }

  TEST_CASE("info default construction has sort_index -1 and empty fields") {
    DiscoveryViewer::Info info;
    CHECK_EQ(info.sort_index, -1);
    CHECK_EQ(info.type, 0u);
    CHECK(info.url.empty());
    CHECK(info.ser_type.empty());
    CHECK_EQ(info.schema_type, SchemaType::kUnknown);
    CHECK(info.process_list.empty());
  }

  TEST_CASE("info ordering breaks URL ties by schema, serializer and process list") {
    DiscoveryViewer::Info a;
    DiscoveryViewer::Info b;
    a.type = kPublisher;
    b.type = kSubscriber;
    CHECK(a < b);

    b.type = a.type;
    a.sort_index = 1;
    b.sort_index = 2;
    a.url = "intra://z";
    b.url = "intra://a";
    CHECK(a < b);
    CHECK_FALSE(b < a);

    b.sort_index = a.sort_index;
    CHECK(b < a);
    CHECK_FALSE(a < b);

    b.url = a.url;
    a.schema_type = SchemaType::kRaw;
    b.schema_type = SchemaType::kProtobuf;
    CHECK(a < b);

    b.schema_type = a.schema_type;
    a.ser_type = "alpha";
    b.ser_type = "beta";
    CHECK(a < b);

    b.ser_type = a.ser_type;
    a.process_list.emplace_back().pid = 1;
    b.process_list.emplace_back().pid = 2;
    CHECK(a < b);
    CHECK_FALSE(a < a);
  }

  TEST_CASE("viewers start with an empty snapshot for each filter") {
    for (auto filter :
         {DiscoveryViewer::kFilterNone, DiscoveryViewer::kFilterAvailable, DiscoveryViewer::kFilterNative}) {
      DiscoveryViewer viewer(filter);
      CHECK(viewer.get_info_list().empty());
      CHECK(viewer.get_ser_type("intra://nonexistent").empty());
      CHECK_EQ(viewer.get_schema_type("intra://nonexistent"), SchemaType::kUnknown);
    }
  }

  TEST_CASE("the change timer preserves the available application timer slots") {
    DiscoveryViewer viewer(DiscoveryViewer::kFilterNone);
    std::vector<Timer> timers(viewer.MessageLoop::get_max_timer_count());

    for (size_t i = 0; i + 1U < timers.size(); ++i) {
      REQUIRE(timers[i].attach(&viewer));
    }

    CHECK_FALSE(timers.back().attach(&viewer));
  }

  TEST_CASE("a discovery callback can read the snapshot and replace itself") {
    DiscoveryViewer viewer(DiscoveryViewer::kFilterNone);
    viewer.register_callback([&viewer](const std::vector<DiscoveryViewer::Info>& list) {
      CHECK(viewer.is_in_same_thread());
      CHECK_EQ(viewer.get_info_list().size(), list.size());
      viewer.register_callback([&viewer](const std::vector<DiscoveryViewer::Info>&) { viewer.quit(); });
    });

    REQUIRE(viewer.async_run());
    CHECK(viewer.wait_for_quit(3000));
  }
}

TEST_SUITE("extension-DiscoveryReporter") {
  TEST_CASE("construction and destruction do not crash") { DiscoveryReporter reporter; }
}

// NOLINTEND
