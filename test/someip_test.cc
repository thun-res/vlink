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

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include "./common_test.h"

#ifdef VLINK_SUPPORT_SOMEIP

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "./base/helpers.h"
#include "./base/process.h"
#include "./base/utils.h"
#include "./extension/someip_serializer.h"
#include "./transports/someip_transport.h"

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

struct SomeipTransportChild {
  int16_t delta{0};
  std::string label;

  VLINK_SOMEIP_FIELDS(delta, label)
};

struct SomeipTransportMessage {
  uint8_t state{0};
  std::array<uint32_t, 2> limits{};
  std::vector<SomeipTransportChild> children;

  VLINK_SOMEIP_FIELDS(state, limits, children)
};

TEST_SUITE("someip-init") {
  TEST_CASE("rpc transport defaults are set correctly") {
    MESSAGE("[someip-init] rpc transport defaults are set correctly");

    SomeipTransport transport(0x0001, 0x0001, 0x0001);

    CHECK(transport.service == 0x0001);
    CHECK(transport.instance == 0x0001);
    CHECK(transport.method == 0x0001);
    CHECK(transport.groups.empty());
    CHECK(transport.field == false);
    CHECK(transport.get_transport_type() == TransportType::kSomeip);
  }

  TEST_CASE("event transport defaults are set correctly") {
    MESSAGE("[someip-init] event transport defaults are set correctly");

    SomeipTransport transport(0x0002, 0x0001, SomeipTransport::Groups{0x0001}, 0x0010);

    CHECK(transport.service == 0x0002);
    CHECK(transport.instance == 0x0001);
    CHECK(transport.method == 0x0010);
    CHECK(transport.groups == SomeipTransport::Groups{0x0001});
    CHECK(transport.field == false);
  }

  TEST_CASE("field flag distinguishes field transport from event transport") {
    MESSAGE("[someip-init] field flag distinguishes field transport from event transport");

    SomeipTransport transport(0x0003, 0x0001, SomeipTransport::Groups{0x0001}, 0x0010, true);

    CHECK(transport.method == 0x0010);
    CHECK(transport.field == true);
  }

  TEST_CASE("cfg remap drives live pubsub rpc and field communication") {
    MESSAGE("[someip-init] cfg remap drives live pubsub rpc and field communication");

    const auto cfg_path =
        std::filesystem::path(Utils::get_tmp_dir()) / ("vlink_someip_live_remap_" + Utils::get_pid_str() + ".json");
    const auto reset_path =
        std::filesystem::path(Utils::get_tmp_dir()) / ("vlink_someip_live_reset_" + Utils::get_pid_str() + ".json");
    {
      std::ofstream out(cfg_path);
      out << R"({
        "mappings": [
          {
            "url": "someip://live/event",
            "service": "0x1701",
            "instance": "0x0001",
            "method": "0x8010"
          },
          {
            "url": "someip://live/rpc",
            "service": "0x1702",
            "instance": "0x0001",
            "method": "0x0001"
          },
          {
            "url": "someip://live/field",
            "service": "0x1703",
            "instance": "0x0001",
            "method": "0x8020",
            "field": true
          }
        ]
      })";
    }
    {
      std::ofstream out(reset_path);
      out << "{}";
    }

    REQUIRE(SomeipTransport::load_global_config_file(Helpers::path_to_string(cfg_path)));

    {
      std::atomic<int> received{0};
      Publisher<int> pub("someip://live/event");
      Subscriber<int> sub("someip://live/event");
      sub.listen([&](const int& value) { received.store(value, std::memory_order_release); });
      REQUIRE(pub.wait_for_subscribers(3s));
      REQUIRE(pub.publish(77));
      REQUIRE(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 77; }, 3s));
    }

    {
      Server<int, int> server("someip://live/rpc");
      server.listen([](const int& req, int& resp) { resp = req + 10; });
      Client<int, int> client("someip://live/rpc");
      REQUIRE(client.wait_for_connected(3s));
      int resp = 0;
      REQUIRE(client.invoke(32, resp, 3s));
      CHECK_EQ(resp, 42);
    }

    {
      Setter<int> setter("someip://live/field");
      setter.set(99);
      Getter<int> getter("someip://live/field");
      REQUIRE(common_test::wait_until(
          [&] {
            auto value = getter.get();
            return value.has_value() && *value == 99;
          },
          3s));
    }

    REQUIRE(SomeipTransport::load_global_config_file(Helpers::path_to_string(reset_path)));

    const std::string prev_someip_cfg = Utils::get_env("VLINK_SOMEIP_CFG");

    if (!prev_someip_cfg.empty()) {
      static_cast<void>(SomeipTransport::load_global_config_file(prev_someip_cfg));
    }

    std::filesystem::remove(cfg_path);
    std::filesystem::remove(reset_path);
  }

  TEST_CASE("someip.cfg per-node property isolates endpoints and supports explicit overrides") {
    MESSAGE("[someip-init] someip.cfg per-node property isolates endpoints and supports explicit overrides");

    const auto node_cfg =
        std::filesystem::path(Utils::get_tmp_dir()) / ("vlink_someip_node_cfg_" + Utils::get_pid_str() + ".json");
    const auto udp_cfg =
        std::filesystem::path(Utils::get_tmp_dir()) / ("vlink_someip_udp_cfg_" + Utils::get_pid_str() + ".json");

    const std::string prev_ver = Utils::get_env("VLINK_SOMEIP_INTERFACE_VERSION");
    REQUIRE(Utils::set_env("VLINK_SOMEIP_INTERFACE_VERSION", "6"));

    struct ScopedFilesCleanup final {
      std::string prev_version;
      std::filesystem::path p1;
      std::filesystem::path p2;

      ~ScopedFilesCleanup() {
        if (prev_version.empty()) {
          static_cast<void>(Utils::unset_env("VLINK_SOMEIP_INTERFACE_VERSION"));
        } else {
          static_cast<void>(Utils::set_env("VLINK_SOMEIP_INTERFACE_VERSION", prev_version));
        }

        std::error_code ec;
        std::filesystem::remove(p1, ec);
        std::filesystem::remove(p2, ec);
      }
    } cleanup{prev_ver, node_cfg, udp_cfg};

    {
      std::ofstream out(node_cfg);
      out << R"({
        "transport": "tcp",
        "local_ip": "127.0.0.1",
        "remote_ip": "127.0.0.1",
        "interface_version": 2,
        "e2e": { "enabled": true },
        "services": [
          {
            "service": "0x1704",
            "instance": "0x0001",
            "reliable": { "port": 43188, "enable-magic-cookies": true }
          }
        ]
      })";
    }

    {
      std::ofstream out(udp_cfg);
      out << R"({
        "transport": "udp",
        "local_ip": "127.0.0.1",
        "services": [
          {
            "service": "0x1705",
            "instance": "0x0001",
            "unreliable": 43190,
            "reliable": { "port": 43190, "enable-magic-cookies": true }
          }
        ]
      })";
    }

    {
      std::atomic<int> received{0};
      Publisher<int> pub("someip://0x1704/1/0x8010", InitType::kWithoutInit);
      pub.set_property("someip.cfg", Helpers::path_to_string(node_cfg));
      REQUIRE(pub.init());

      Publisher<int> pub_sibling("someip://0x1704/1/0x8011", InitType::kWithoutInit);
      const auto alias_path = node_cfg.parent_path() / "." / node_cfg.filename();
      pub_sibling.set_property("someip.cfg", Helpers::path_to_string(alias_path));
      REQUIRE(pub_sibling.init());
      CHECK_EQ(pub.get_abstract_node(), pub_sibling.get_abstract_node());

      Subscriber<int> sub("someip://0x1704/1/0x8010", InitType::kWithoutInit);
      sub.set_property("osomeip.cfg", Helpers::path_to_string(node_cfg));
      REQUIRE(sub.init());
      sub.listen([&](const int& value) { received.store(value, std::memory_order_release); });

      REQUIRE(pub.wait_for_subscribers(3s));
      REQUIRE(pub.publish(123));
      REQUIRE(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 123; }, 3s));
    }

    {
      std::atomic<int> override_received{0};
      Publisher<int> pub_override("someip://0x1704/1/0x8010", InitType::kWithoutInit);
      pub_override.set_property("someip.cfg", Helpers::path_to_string(node_cfg));
      pub_override.set_property("someip.local_port", "43189");
      REQUIRE(pub_override.init());

      Subscriber<int> sub_default_port("someip://0x1704/1/0x8010", InitType::kWithoutInit);
      sub_default_port.set_property("someip.cfg", Helpers::path_to_string(node_cfg));
      REQUIRE(sub_default_port.init());
      CHECK_FALSE(pub_override.wait_for_subscribers(300ms));

      Subscriber<int> sub_override("someip://0x1704/1/0x8010", InitType::kWithoutInit);
      sub_override.set_property("someip.cfg", Helpers::path_to_string(node_cfg));
      sub_override.set_property("someip.remote_port", "43189");
      REQUIRE(sub_override.init());
      sub_override.listen([&](const int& value) { override_received.store(value, std::memory_order_release); });

      REQUIRE(pub_override.wait_for_subscribers(3s));
      REQUIRE(pub_override.publish(456));
      REQUIRE(common_test::wait_until([&] { return override_received.load(std::memory_order_acquire) == 456; }, 3s));
    }

    {
      std::atomic<int> sibling_received{0};
      Publisher<int> sibling_pub("someip://0x1704/1/0x8010");
      Subscriber<int> explicit_default_sub("someip://0x1704/1/0x8010#udp", InitType::kWithoutInit);
      explicit_default_sub.set_property("someip.interface_version", "6");
      explicit_default_sub.set_property("someip.e2e.enabled", "false");
      REQUIRE(explicit_default_sub.init());
      explicit_default_sub.listen([&](const int& value) { sibling_received.store(value, std::memory_order_release); });
      REQUIRE(sibling_pub.wait_for_subscribers(2s));
      REQUIRE(sibling_pub.publish(88));
      REQUIRE(common_test::wait_until([&] { return sibling_received.load(std::memory_order_acquire) == 88; }, 2s));
    }

    {
      Publisher<int> udp_from_cfg("someip://0x1705/1/0x8012#udp", InitType::kWithoutInit);
      udp_from_cfg.set_property("someip.cfg", Helpers::path_to_string(udp_cfg));
      REQUIRE(udp_from_cfg.init());

      Publisher<int> udp_direct("someip://0x1705/1/0x8013#udp", InitType::kWithoutInit);
      udp_direct.set_property("someip.local_port", "43190");
      udp_direct.set_property("someip.interface_version", "0");
      REQUIRE(udp_direct.init());
      CHECK_EQ(udp_from_cfg.get_abstract_node(), udp_direct.get_abstract_node());
    }
  }

  TEST_CASE("mappings entry supports root-level parameters per service instance") {
    MESSAGE("[someip-init] mappings entry supports root-level parameters per service instance");

    const auto cfg_path =
        std::filesystem::path(Utils::get_tmp_dir()) / ("vlink_someip_mapping_detail_" + Utils::get_pid_str() + ".json");
    const auto reset_path =
        std::filesystem::path(Utils::get_tmp_dir()) / ("vlink_someip_mapping_reset_" + Utils::get_pid_str() + ".json");

    struct ScopedGlobalConfigReset final {
      std::filesystem::path cfg;
      std::filesystem::path reset;

      ~ScopedGlobalConfigReset() {
        static_cast<void>(SomeipTransport::load_global_config_file(Helpers::path_to_string(reset)));
        const std::string prev_someip_cfg = Utils::get_env("VLINK_SOMEIP_CFG");

        if (!prev_someip_cfg.empty()) {
          static_cast<void>(SomeipTransport::load_global_config_file(prev_someip_cfg));
        }

        std::error_code ec;
        std::filesystem::remove(cfg, ec);
        std::filesystem::remove(reset, ec);
      }
    } cleanup{cfg_path, reset_path};

    {
      std::ofstream out(reset_path);
      out << "{}";
    }

    {
      std::ofstream out(cfg_path);
      out << R"({
        "transport": "udp",
        "local_ip": "127.0.0.1",
        "interface_version": 0,
        "sd": { "enabled": false },
        "e2e": { "enabled": false },
        "mappings": [
          {
            "url": "someip://mapped/detail",
            "service": "0x1708",
            "instance": "0x0001",
            "method": "0x8014",
            "groups": ["0x0001"],
            "protocol": "tcp",
            "transport": "tcp",
            "local_ip": "127.0.0.1",
            "local_port": 43191,
            "remote_ip": "127.0.0.1",
            "remote_port": 43191,
            "client_id": "0x0202",
            "interface_version": 4,
            "sd": {
              "enabled": true,
              "multicast_ip": "224.224.224.245",
              "multicast_port": 30593,
              "ttl": 3,
              "cyclic_offer_delay": 200,
              "initial_delay_min": 10,
              "initial_delay_max": 20,
              "repetitions_base_delay": 100
            },
            "e2e": { "enabled": true }
          },
          {
            "url": "someip://mapped/plain",
            "service": "0x1709",
            "instance": "0x0001",
            "method": "0x8015",
            "groups": ["0x0001"]
          },
          {
            "url": "someip://mapped/replaced",
            "service": "0x170A",
            "instance": "0x0001",
            "method": "0x8016",
            "groups": ["0x0001"],
            "interface_version": 7
          },
          {
            "url": "someip://mapped/order_a",
            "service": "0x170C",
            "instance": "0x0001",
            "method": "0x8018",
            "groups": ["0x0001"],
            "interface_version": 1
          },
          {
            "url": "someip://mapped/order_b",
            "service": "0x170C",
            "instance": "0x0001",
            "method": "0x8019",
            "groups": ["0x0002"],
            "interface_version": 2,
            "e2e": { "enabled": true }
          }
        ],
        "opensomeip": {
          "mappings": [
            {
              "url": "someip://mapped/replaced",
              "service": "0x170B",
              "instance": "0x0001",
              "method": "0x8017",
              "groups": ["0x0001"]
            },
            {
              "url": "someip://mapped/order_a",
              "service": "0x170C",
              "instance": "0x0001",
              "method": "0x8018",
              "groups": ["0x0001"],
              "interface_version": 5
            }
          ]
        }
      })";
    }

    REQUIRE(SomeipTransport::load_global_config_file(Helpers::path_to_string(cfg_path)));

    {
      std::atomic<int> received{0};
      Publisher<int> pub("someip://mapped/detail");
      Subscriber<int> sub("someip://mapped/detail", InitType::kWithoutInit);
      sub.set_property("someip.local_port", "0");
      REQUIRE(sub.init());
      sub.listen([&](const int& value) { received.store(value, std::memory_order_release); });
      REQUIRE(pub.wait_for_subscribers(3s));
      REQUIRE(pub.publish(321));
      REQUIRE(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 321; }, 3s));
    }

    {
      std::atomic<int> received{0};
      Publisher<int> pub("someip://mapped/detail");
      Subscriber<int> sub("someip://mapped/detail", InitType::kWithoutInit);
      sub.set_property("someip.local_port", "0");
      sub.set_property("someip.interface_version", "1");
      REQUIRE(sub.init());
      sub.listen([&](const int& value) { received.store(value, std::memory_order_release); });
      CHECK_FALSE(pub.wait_for_subscribers(400ms));
      CHECK_EQ(received.load(std::memory_order_acquire), 0);
    }

    {
      std::atomic<int> received{0};
      Publisher<int> pub("someip://mapped/plain");
      Subscriber<int> sub("someip://mapped/plain");
      sub.listen([&](const int& value) { received.store(value, std::memory_order_release); });
      REQUIRE(pub.wait_for_subscribers(2s));
      REQUIRE(pub.publish(654));
      REQUIRE(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 654; }, 2s));
    }

    {
      std::atomic<int> received{0};
      Publisher<int> pub("someip://0x170A/1/0x8016");
      Subscriber<int> sub("someip://0x170A/1/0x8016", InitType::kWithoutInit);
      sub.set_property("someip.interface_version", "0");
      REQUIRE(sub.init());
      sub.listen([&](const int& value) { received.store(value, std::memory_order_release); });
      REQUIRE(pub.wait_for_subscribers(2s));
      REQUIRE(pub.publish(987));
      REQUIRE(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 987; }, 2s));
    }

    {
      std::atomic<int> received{0};
      Publisher<int> pub("someip://mapped/replaced");
      Subscriber<int> sub("someip://mapped/replaced", InitType::kWithoutInit);
      sub.set_property("someip.interface_version", "0");
      REQUIRE(sub.init());
      sub.listen([&](const int& value) { received.store(value, std::memory_order_release); });
      REQUIRE(pub.wait_for_subscribers(2s));
      REQUIRE(pub.publish(741));
      REQUIRE(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 741; }, 2s));
    }

    {
      std::atomic<int> received{0};
      Publisher<int> pub("someip://mapped/order_a");
      Subscriber<int> sub("someip://mapped/order_a", InitType::kWithoutInit);
      sub.set_property("someip.interface_version", "5");
      sub.set_property("someip.e2e.enabled", "true");
      REQUIRE(sub.init());
      sub.listen([&](const int& value) { received.store(value, std::memory_order_release); });
      REQUIRE(pub.wait_for_subscribers(2s));
      REQUIRE(pub.publish(555));
      REQUIRE(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 555; }, 2s));

      std::atomic<int> mismatched_e2e{0};
      Subscriber<int> no_e2e_sub("someip://mapped/order_a", InitType::kWithoutInit);
      no_e2e_sub.set_property("someip.interface_version", "5");
      no_e2e_sub.set_property("someip.e2e.enabled", "false");
      REQUIRE(no_e2e_sub.init());
      no_e2e_sub.listen([&](const int& value) { mismatched_e2e.store(value, std::memory_order_release); });
      REQUIRE(pub.publish(556));
      std::this_thread::sleep_for(150ms);
      CHECK_EQ(mismatched_e2e.load(std::memory_order_acquire), 0);
    }

    {
      Url udp_url("someip://mapped/detail#udp");
      REQUIRE(udp_url.parse(kPublisher));
      const auto* parsed = static_cast<const SomeipTransport*>(udp_url.get_target());
      REQUIRE(parsed != nullptr);
      CHECK_EQ(parsed->type, "udp");

      Url default_url("someip://mapped/detail");
      REQUIRE(default_url.parse(kPublisher));
      const auto* default_parsed = static_cast<const SomeipTransport*>(default_url.get_target());
      REQUIRE(default_parsed != nullptr);
      CHECK_EQ(default_parsed->type, "tcp");
    }
  }

  TEST_CASE("transport with multiple groups stores all entries") {
    MESSAGE("[someip-init] transport with multiple groups stores all entries");

    SomeipTransport::Groups grps{0x0001, 0x0002, 0x0003};
    SomeipTransport transport(0x0004, 0x0001, grps, 0x0020);

    CHECK(transport.groups.size() == 3u);
    CHECK(transport.groups.count(0x0002) == 1u);
  }

  TEST_CASE("rpc transport equality compares service instance and method") {
    MESSAGE("[someip-init] rpc transport equality compares service instance and method");

    SomeipTransport a(0x1234, 0x5678, 0x0001);
    SomeipTransport b(0x1234, 0x5678, 0x0001);
    SomeipTransport c(0x1234, 0x5678, 0x0002);

    CHECK(a == b);
    CHECK(a != c);
  }

  TEST_CASE("event transport equality compares service instance and event") {
    MESSAGE("[someip-init] event transport equality compares service instance and event");

    SomeipTransport a(0x1234, 0x5678, SomeipTransport::Groups{0x0001}, 0x0010);
    SomeipTransport b(0x1234, 0x5678, SomeipTransport::Groups{0x0001}, 0x0010);
    SomeipTransport c(0x1234, 0x5678, SomeipTransport::Groups{0x0001}, 0x0020);

    CHECK(a == b);
    CHECK(a != c);
  }

  TEST_CASE("field flag is part of equality") {
    MESSAGE("[someip-init] field flag is part of equality");

    SomeipTransport a(0x1234, 0x5678, SomeipTransport::Groups{0x0001}, 0x0010, false);
    SomeipTransport b(0x1234, 0x5678, SomeipTransport::Groups{0x0001}, 0x0010, true);

    CHECK(a != b);
  }

  TEST_CASE("rpc url parses for server and client") {
    MESSAGE("[someip-init] rpc url parses for server and client");

    Url url("someip://4660/22136?method=1");

    CHECK(url.parse(kServer));
    CHECK(url.parse(kClient));
  }

  TEST_CASE("event url parses for publisher and subscriber") {
    MESSAGE("[someip-init] event url parses for publisher and subscriber");

    Url url("someip://4660/22136?groups=1&event=16");

    CHECK(url.parse(kPublisher));
    CHECK(url.parse(kSubscriber));
  }

  TEST_CASE("multi-group event url parses with pipe separator") {
    MESSAGE("[someip-init] multi-group event url parses with pipe separator");

    Url url("someip://4660/22136?groups=1|2&event=16");

    CHECK(url.parse(kPublisher));
    CHECK(url.parse(kSubscriber));
  }

  TEST_CASE("field url parses for setter and getter") {
    MESSAGE("[someip-init] field url parses for setter and getter");

    Url url("someip://4660/22136?groups=1&event=16&field=1");

    CHECK(url.parse(kSetter));
    CHECK(url.parse(kGetter));
  }

  TEST_CASE("invalid transport scheme throws on construction") { CHECK_THROWS(Publisher<int>("someip1://bad/url")); }

  TEST_CASE("node properties configure explicit udp endpoints") {
    MESSAGE("[someip-init] node properties configure explicit udp endpoints");

    std::atomic<bool> received{false};
    int captured = 0;

    Publisher<int> pub(SomeipTransport(0x7101, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001),
                       InitType::kWithoutInit);
    Subscriber<int> sub("someip://28929/1?groups=1&event=1#udp", InitType::kWithoutInit);

    pub.set_property("someip.transport", "udp");
    pub.set_property("someip.local_ip", "127.0.0.1");
    pub.set_property("someip.local_port", "43101");
    sub.set_property("someip.local_ip", "127.0.0.1");
    sub.set_property("someip.remote_ip", "127.0.0.1");
    sub.set_property("someip.remote_port", "43101");

    REQUIRE(pub.init());
    REQUIRE(sub.init());

    sub.listen([&](const int& value) {
      captured = value;
      received.store(true, std::memory_order_release);
    });

    REQUIRE(pub.wait_for_subscribers(1s));
    REQUIRE(pub.publish(17));
    REQUIRE(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    CHECK(captured == 17);
  }

  TEST_CASE("tcp properties configure rpc endpoints") {
    MESSAGE("[someip-init] tcp properties configure rpc endpoints");

    Server<std::string, std::string> server(SomeipTransport(0x7102, 0x0001, 0x0001), InitType::kWithoutInit);
    Client<std::string, std::string> client("someip://28930/1?method=1#tcp", InitType::kWithoutInit);

    server.set_property("someip.transport", "tcp");
    server.set_property("someip.e2e.enabled", "true");
    server.set_property("someip.interface_version", "7");
    server.set_property("someip.local_ip", "127.0.0.1");
    server.set_property("someip.local_port", "43102");
    client.set_property("someip.e2e.enabled", "true");
    client.set_property("someip.interface_version", "7");
    client.set_property("someip.local_ip", "127.0.0.1");
    client.set_property("someip.remote_ip", "127.0.0.1");
    client.set_property("someip.remote_port", "43102");

    REQUIRE(server.init());
    server.listen([](const std::string& request, std::string& response) { response = "tcp:" + request; });

    REQUIRE(client.init());
    REQUIRE(client.wait_for_connected(1s));

    std::string response;
    REQUIRE(client.invoke("property", response, 5s));
    CHECK(response == "tcp:property");
  }

  TEST_CASE("non-sd tcp client created before server connects after server starts") {
    MESSAGE("[someip-init] non-sd tcp client created before server connects after server starts");

    Client<std::string, std::string> client("someip://28938/1?method=1", InitType::kWithoutInit);
    client.set_property("someip.transport", "tcp");
    client.set_property("someip.local_ip", "127.0.0.1");
    client.set_property("someip.remote_ip", "127.0.0.1");
    client.set_property("someip.remote_port", "43112");
    REQUIRE(client.init());

    std::this_thread::sleep_for(150ms);

    Server<std::string, std::string> server(SomeipTransport(0x710A, 0x0001, 0x0001), InitType::kWithoutInit);
    server.set_property("someip.transport", "tcp");
    server.set_property("someip.local_ip", "127.0.0.1");
    server.set_property("someip.local_port", "43112");
    REQUIRE(server.init());
    server.listen([](const std::string& request, std::string& response) { response = "late:" + request; });

    REQUIRE(client.wait_for_connected(3s));

    std::string response;
    REQUIRE(client.invoke("retry", response, 3s));
    CHECK_EQ(response, "late:retry");
  }

  TEST_CASE("attached message loop executes subscriber and server callbacks on loop thread") {
    MESSAGE("[someip-init] attached message loop executes subscriber and server callbacks on loop thread");

    MessageLoop loop;
    std::atomic<uint64_t> loop_tid{0};
    std::thread loop_thread([&]() {
      loop_tid.store(Utils::get_native_thread_id(), std::memory_order_release);
      loop.run();
    });

    REQUIRE(common_test::wait_until([&] { return loop_tid.load(std::memory_order_acquire) != 0; }, 2s));

    std::atomic<uint64_t> sub_cb_tid{0};
    std::atomic<uint64_t> srv_cb_tid{0};

    Publisher<int> pub(SomeipTransport(0x710B, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<int> sub("someip://28939/1?groups=1&event=1");
    REQUIRE(sub.attach(&loop));
    sub.listen([&](const int& value) {
      if (value == 77) {
        sub_cb_tid.store(Utils::get_native_thread_id(), std::memory_order_release);
      }
    });

    Server<int, int> server(SomeipTransport(0x710C, 0x0001, 0x0001));
    REQUIRE(server.attach(&loop));
    server.listen([&](const int& req, int& resp) {
      srv_cb_tid.store(Utils::get_native_thread_id(), std::memory_order_release);
      resp = req + 1;
    });
    Client<int, int> client("someip://28940/1?method=1");

    REQUIRE(pub.wait_for_subscribers(2s));
    REQUIRE(pub.publish(77));
    REQUIRE(common_test::wait_until([&] { return sub_cb_tid.load(std::memory_order_acquire) != 0; }, 2s));
    CHECK_EQ(sub_cb_tid.load(std::memory_order_acquire), loop_tid.load(std::memory_order_acquire));

    REQUIRE(client.wait_for_connected(2s));
    int resp = 0;
    REQUIRE(client.invoke(41, resp, 2s));
    CHECK_EQ(resp, 42);
    CHECK_EQ(srv_cb_tid.load(std::memory_order_acquire), loop_tid.load(std::memory_order_acquire));

    loop.quit();
    loop_thread.join();
  }

  TEST_CASE("standard sd udp publisher clears unsubscribed endpoint after subscriber exits") {
    MESSAGE("[someip-init] standard sd udp publisher clears unsubscribed endpoint after subscriber exits");

    Publisher<int> pub(SomeipTransport(0x710D, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001),
                       InitType::kWithoutInit);
    pub.set_property("someip.sd.enabled", "true");
    pub.set_property("someip.local_ip", "127.0.0.1");
    pub.set_property("someip.local_port", "43113");
    pub.set_property("someip.sd.multicast_port", "43490");
    REQUIRE(pub.init());

    {
      Subscriber<int> sub("someip://28941/1?groups=1&event=1", InitType::kWithoutInit);
      sub.set_property("someip.sd.enabled", "true");
      sub.set_property("someip.local_ip", "127.0.0.1");
      sub.set_property("someip.local_port", "43114");
      sub.set_property("someip.sd.multicast_port", "43490");
      REQUIRE(sub.init());

      std::atomic<int> received{0};
      sub.listen([&](const int& v) { received.store(v, std::memory_order_release); });

      REQUIRE(pub.wait_for_subscribers(3s));
      REQUIRE(pub.publish(55));
      REQUIRE(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 55; }, 2s));
    }

    CHECK(common_test::wait_until([&] { return !pub.has_subscribers(); }, 3s));
  }

#ifndef _WIN32
  TEST_CASE("standard sd udp publisher expires silent offline subscriber after ttl") {
    MESSAGE("[someip-init] standard sd udp publisher expires silent offline subscriber after ttl");

    std::atomic<int> disconnect_count{0};
    Publisher<int> pub(SomeipTransport(0x710F, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001),
                       InitType::kWithoutInit);
    pub.set_property("someip.sd.enabled", "true");
    pub.set_property("someip.sd.ttl", "1");
    pub.set_property("someip.local_ip", "127.0.0.1");
    pub.set_property("someip.local_port", "43125");
    pub.set_property("someip.sd.multicast_port", "43492");
    pub.detect_subscribers([&](bool connected) {
      if (!connected) {
        disconnect_count.fetch_add(1, std::memory_order_release);
      }
    });
    REQUIRE(pub.init());

    // Raw SOME/IP-SD SubscribeEventgroup(service=0x710F, instance=0x0001, group=0x0001, ttl=1, ep=127.0.0.1:43126 UDP)
    const uint8_t packet[] = {
        0xFF, 0xFF, 0x81, 0x00, 0x00, 0x00, 0x00, 0x30, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01,
        0x02, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x06, 0x00, 0x00, 0x10,
        0x71, 0x0F, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
        0x00, 0x0C, 0x00, 0x09, 0x04, 0x00, 0x7F, 0x00, 0x00, 0x01, 0x00, 0x11, 0xA8, 0x76,
    };

    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    REQUIRE(fd >= 0);

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(43492);
    REQUIRE(inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr) == 1);

    REQUIRE(sendto(fd, packet, sizeof(packet), 0, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) ==
            static_cast<ssize_t>(sizeof(packet)));
    close(fd);

    REQUIRE(pub.wait_for_subscribers(3s));
    std::this_thread::sleep_for(1200ms);
    CHECK(!pub.publish(88));
    CHECK(!pub.has_subscribers());
    CHECK_EQ(disconnect_count.load(std::memory_order_acquire), 1);
  }

  TEST_CASE("standard sd udp keeps subscription when stop-subscribe precedes subscribe in same packet") {
    MESSAGE("[someip-init] standard sd udp keeps subscription when stop-subscribe precedes subscribe in same packet");

    Publisher<int> pub(SomeipTransport(0x7111, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001),
                       InitType::kWithoutInit);
    pub.set_property("someip.sd.enabled", "true");
    pub.set_property("someip.sd.ttl", "3");
    pub.set_property("someip.local_ip", "127.0.0.1");
    pub.set_property("someip.local_port", "43129");
    pub.set_property("someip.sd.multicast_port", "43494");
    REQUIRE(pub.init());

    // Raw SOME/IP-SD packet with StopSubscribe(ttl=0) followed by Subscribe(ttl=3) for (0x7111, 0x0001, group 1)
    const uint8_t packet[] = {
        0xFF, 0xFF, 0x81, 0x00, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x02, 0x00, 0xC0, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x06, 0x00, 0x00, 0x10, 0x71, 0x11, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x01, 0x06, 0x00, 0x00, 0x10, 0x71, 0x11, 0x00, 0x01, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00,
        0x00, 0x01, 0x00, 0x00, 0x00, 0x0C, 0x00, 0x09, 0x04, 0x00, 0x7F, 0x00, 0x00, 0x01, 0x00, 0x11, 0xA8, 0x7A,
    };

    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    REQUIRE(fd >= 0);

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(43494);
    REQUIRE(inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr) == 1);

    REQUIRE(sendto(fd, packet, sizeof(packet), 0, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) ==
            static_cast<ssize_t>(sizeof(packet)));
    close(fd);

    CHECK(pub.wait_for_subscribers(3s));
    CHECK(pub.has_subscribers());
  }
#endif

  TEST_CASE("standard sd udp publisher honors subscriber ttl longer than publisher ttl") {
    MESSAGE("[someip-init] standard sd udp publisher honors subscriber ttl longer than publisher ttl");

    Publisher<int> pub(SomeipTransport(0x7110, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001),
                       InitType::kWithoutInit);
    pub.set_property("someip.sd.enabled", "true");
    pub.set_property("someip.sd.ttl", "1");
    pub.set_property("someip.local_ip", "127.0.0.1");
    pub.set_property("someip.local_port", "43127");
    pub.set_property("someip.sd.multicast_port", "43493");
    REQUIRE(pub.init());

    Subscriber<int> sub("someip://28944/1?groups=1&event=1", InitType::kWithoutInit);
    sub.set_property("someip.sd.enabled", "true");
    sub.set_property("someip.sd.ttl", "6");
    sub.set_property("someip.local_ip", "127.0.0.1");
    sub.set_property("someip.local_port", "43128");
    sub.set_property("someip.sd.multicast_port", "43493");
    REQUIRE(sub.init());

    std::atomic<int> received{0};
    sub.listen([&](const int& v) { received.store(v, std::memory_order_release); });

    REQUIRE(pub.wait_for_subscribers(3s));
    std::this_thread::sleep_for(1500ms);

    CHECK(pub.has_subscribers());
    REQUIRE(pub.publish(73));
    CHECK(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 73; }, 2s));
  }

  TEST_CASE("bidirectional sd offer and subscribe share unicast session stream without false reboot") {
    MESSAGE("[someip-init] bidirectional sd offer and subscribe share unicast session stream without false reboot");

    Publisher<int> pub_a(SomeipTransport(0x710E, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001),
                         InitType::kWithoutInit);
    pub_a.set_property("someip.sd.enabled", "true");
    pub_a.set_property("someip.local_ip", "127.0.0.1");
    pub_a.set_property("someip.local_port", "43121");
    pub_a.set_property("someip.sd.multicast_port", "43491");
    REQUIRE(pub_a.init());

    Publisher<int> pub_b(SomeipTransport(0x710F, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001),
                         InitType::kWithoutInit);
    pub_b.set_property("someip.sd.enabled", "true");
    pub_b.set_property("someip.local_ip", "127.0.0.1");
    pub_b.set_property("someip.local_port", "43122");
    pub_b.set_property("someip.sd.multicast_port", "43491");
    REQUIRE(pub_b.init());

    Subscriber<int> sub_a("someip://28942/1?groups=1&event=1", InitType::kWithoutInit);
    sub_a.set_property("someip.sd.enabled", "true");
    sub_a.set_property("someip.local_ip", "127.0.0.1");
    sub_a.set_property("someip.local_port", "43123");
    sub_a.set_property("someip.sd.multicast_port", "43491");
    REQUIRE(sub_a.init());

    Subscriber<int> sub_b("someip://28943/1?groups=1&event=1", InitType::kWithoutInit);
    sub_b.set_property("someip.sd.enabled", "true");
    sub_b.set_property("someip.local_ip", "127.0.0.1");
    sub_b.set_property("someip.local_port", "43124");
    sub_b.set_property("someip.sd.multicast_port", "43491");
    REQUIRE(sub_b.init());

    std::atomic<int> recv_a{0};
    std::atomic<int> recv_b{0};
    sub_a.listen([&](const int& v) { recv_a.store(v, std::memory_order_release); });
    sub_b.listen([&](const int& v) { recv_b.store(v, std::memory_order_release); });

    REQUIRE(pub_a.wait_for_subscribers(3s));
    REQUIRE(pub_b.wait_for_subscribers(3s));
    REQUIRE(pub_a.publish(101));
    REQUIRE(pub_b.publish(202));
    REQUIRE(common_test::wait_until([&] { return recv_a.load(std::memory_order_acquire) == 101; }, 2s));
    REQUIRE(common_test::wait_until([&] { return recv_b.load(std::memory_order_acquire) == 202; }, 2s));
    CHECK(pub_a.has_subscribers());
    CHECK(pub_b.has_subscribers());
  }

  TEST_CASE("destroyed client rejects a response already queued on its loop") {
    MESSAGE("[someip-init] destroyed client rejects a response already queued on its loop");

    MessageLoop loop;
    REQUIRE(loop.async_run());
    std::promise<void> entered;
    auto entered_result = entered.get_future();
    std::promise<void> release;
    auto released = release.get_future();
    const SomeipTransport transport(0x710E, 0x0001, 0x0001);
    Server<std::string, std::string> server(transport);
    REQUIRE(server.listen([](const std::string& req, std::string& resp) { resp = req; }));
    auto first = std::make_unique<Client<std::string, std::string>>(transport);
    REQUIRE(first->attach(&loop));
    Client<std::string, std::string> second(transport);
    REQUIRE(first->wait_for_connected(2s));
    loop.wait_for_idle();

    loop.post_task([&]() {
      entered.set_value();
      released.wait_for(5s);
    });
    REQUIRE(entered_result.wait_for(2s) == std::future_status::ready);
    loop.post_task([&]() { first.reset(); });
    auto cancelled = first->async_invoke("first");
    const bool queued = common_test::wait_until([&]() { return loop.get_task_count() >= 2; }, 2s);
    release.set_value();
    loop.wait_for_idle();
    CHECK(queued);
    CHECK_FALSE(first);
    REQUIRE(cancelled.wait_for(2s) == std::future_status::ready);
    CHECK_THROWS_AS(cancelled.get(), std::future_error);
    auto response = second.invoke("second", 2s);
    REQUIRE(response.has_value());
    CHECK(*response == "second");
  }

  TEST_CASE("sd tcp client reconnects after server restarts") {
    MESSAGE("[someip-init] sd tcp client reconnects after server restarts");

    Client<std::string, std::string> client("someip://28943/1?method=1", InitType::kWithoutInit);
    client.set_property("someip.transport", "tcp");
    client.set_property("someip.sd.enabled", "true");
    client.set_property("someip.local_ip", "127.0.0.1");
    client.set_property("someip.sd.multicast_port", "43491");
    REQUIRE(client.init());

    {
      Server<std::string, std::string> server(SomeipTransport(0x710F, 0x0001, 0x0001), InitType::kWithoutInit);
      server.set_property("someip.transport", "tcp");
      server.set_property("someip.sd.enabled", "true");
      server.set_property("someip.local_ip", "127.0.0.1");
      server.set_property("someip.local_port", "43115");
      server.set_property("someip.sd.multicast_port", "43491");
      REQUIRE(server.init());
      server.listen([](const std::string& req, std::string& resp) { resp = "first:" + req; });

      REQUIRE(client.wait_for_connected(3s));
      std::string resp;
      REQUIRE(client.invoke("ping", resp, 3s));
      CHECK_EQ(resp, "first:ping");
    }

    REQUIRE(common_test::wait_until([&] { return !client.is_connected(); }, 3s));

    {
      Server<std::string, std::string> server(SomeipTransport(0x710F, 0x0001, 0x0001), InitType::kWithoutInit);
      server.set_property("someip.transport", "tcp");
      server.set_property("someip.sd.enabled", "true");
      server.set_property("someip.local_ip", "127.0.0.1");
      server.set_property("someip.local_port", "43116");
      server.set_property("someip.sd.multicast_port", "43491");
      REQUIRE(server.init());
      server.listen([](const std::string& req, std::string& resp) { resp = "second:" + req; });

      REQUIRE(client.wait_for_connected(3s));
      std::string resp;
      REQUIRE(client.invoke("ping", resp, 3s));
      CHECK_EQ(resp, "second:ping");
    }
  }

  TEST_CASE("case-insensitive properties and role-scoped server sharing work cleanly") {
    MESSAGE("[someip-init] case-insensitive properties and role-scoped server sharing work cleanly");

    Server<std::string, std::string> server(SomeipTransport(0x7110, 0x0001, 0x0001), InitType::kWithoutInit);
    server.set_property("someip.transport", "TCP");
    server.set_property("someip.e2e.enabled", "TRUE");
    server.set_property("someip.local_ip", "127.0.0.1");
    server.set_property("someip.local_port", "43117");
    server.set_property("someip.client_id", "101");
    REQUIRE(server.init());
    server.listen([](const std::string& req, std::string& resp) { resp = "upper:" + req; });

    Publisher<int> pub(SomeipTransport(0x7110, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001),
                       InitType::kWithoutInit);
    pub.set_property("someip.transport", "tcp");
    pub.set_property("someip.e2e.enabled", "true");
    pub.set_property("someip.local_ip", "127.0.0.1");
    pub.set_property("someip.local_port", "43117");
    pub.set_property("someip.client_id", "202");
    REQUIRE(pub.init());

    Client<std::string, std::string> client("someip://28944/1?method=1", InitType::kWithoutInit);
    client.set_property("someip.transport", "TCP");
    client.set_property("someip.e2e.enabled", "TRUE");
    client.set_property("someip.local_ip", "127.0.0.1");
    client.set_property("someip.remote_ip", "127.0.0.1");
    client.set_property("someip.remote_port", "43117");
    REQUIRE(client.init());
    REQUIRE(client.wait_for_connected(3s));

    std::string resp;
    REQUIRE(client.invoke("ok", resp, 3s));
    CHECK_EQ(resp, "upper:ok");
  }

  TEST_CASE("sync invoke inside async callback on attached loop does not deadlock") {
    MESSAGE("[someip-init] sync invoke inside async callback on attached loop does not deadlock");

    MessageLoop loop;
    REQUIRE(loop.async_run());

    const SomeipTransport transport(0x7111, 0x0001, 0x0001);
    Server<std::string, std::string> server(transport);
    REQUIRE(server.listen([](const std::string& req, std::string& resp) { resp = "echo:" + req; }));

    Client<std::string, std::string> client(transport);
    REQUIRE(client.attach(&loop));
    REQUIRE(client.wait_for_connected(2s));

    std::promise<std::string> nested_result;
    auto nested_future = nested_result.get_future();

    REQUIRE(client.invoke("outer", [&](const std::string& outer_resp) {
      std::string inner_resp;
      if (client.invoke("inner", inner_resp, 2s)) {
        nested_result.set_value(outer_resp + "|" + inner_resp);
      } else {
        nested_result.set_value("timeout");
      }
    }));

    REQUIRE(nested_future.wait_for(3s) == std::future_status::ready);
    CHECK_EQ(nested_future.get(), "echo:outer|echo:inner");
    loop.quit();
  }

  TEST_CASE("e2e enabled rpc works across distinct client ids") {
    MESSAGE("[someip-init] e2e enabled rpc works across distinct client ids");

    Server<std::string, std::string> server(SomeipTransport(0x7112, 0x0001, 0x0001), InitType::kWithoutInit);
    server.set_property("someip.e2e.enabled", "true");
    server.set_property("someip.local_ip", "127.0.0.1");
    server.set_property("someip.local_port", "43118");
    REQUIRE(server.init());
    server.listen([](const std::string& req, std::string& resp) { resp = "e2e:" + req; });

    Client<std::string, std::string> client_a("someip://28946/1?method=1", InitType::kWithoutInit);
    client_a.set_property("someip.e2e.enabled", "true");
    client_a.set_property("someip.client_id", "301");
    client_a.set_property("someip.local_ip", "127.0.0.1");
    client_a.set_property("someip.remote_ip", "127.0.0.1");
    client_a.set_property("someip.remote_port", "43118");
    REQUIRE(client_a.init());
    REQUIRE(client_a.wait_for_connected(2s));

    std::string resp_a;
    REQUIRE(client_a.invoke("a1", resp_a, 2s));
    CHECK_EQ(resp_a, "e2e:a1");
    REQUIRE(client_a.invoke("a2", resp_a, 2s));
    CHECK_EQ(resp_a, "e2e:a2");

    Client<std::string, std::string> client_b("someip://28946/1?method=1", InitType::kWithoutInit);
    client_b.set_property("someip.e2e.enabled", "true");
    client_b.set_property("someip.client_id", "302");
    client_b.set_property("someip.local_ip", "127.0.0.1");
    client_b.set_property("someip.remote_ip", "127.0.0.1");
    client_b.set_property("someip.remote_port", "43118");
    REQUIRE(client_b.init());
    REQUIRE(client_b.wait_for_connected(2s));

    std::string resp_b;
    REQUIRE(client_b.invoke("b1", resp_b, 2s));
    CHECK_EQ(resp_b, "e2e:b1");
  }

  TEST_CASE("e2e data_id crc crc_type and offset_bits behave as configured") {
    MESSAGE("[someip-init] e2e data_id crc crc_type and offset_bits behave as configured");

    Server<std::string, std::string> server(SomeipTransport(0x7120, 0x0001, 0x0001), InitType::kWithoutInit);
    server.set_property("someip.local_ip", "127.0.0.1");
    server.set_property("someip.local_port", "43133");
    server.set_property("someip.e2e.enabled", "true");
    server.set_property("someip.e2e.data_id", "0x4242");
    server.set_property("someip.e2e.crc", "true");
    server.set_property("someip.e2e.crc_type", "crc32");
    server.set_property("someip.e2e.offset_bits", "96");
    REQUIRE(server.init());
    server.listen([](const std::string& req, std::string& resp) { resp = "e2e_cfg:" + req; });

    auto configure_matching = [](Client<std::string, std::string>& client) {
      client.set_property("someip.local_ip", "127.0.0.1");
      client.set_property("someip.remote_ip", "127.0.0.1");
      client.set_property("someip.remote_port", "43133");
      client.set_property("someip.e2e.enabled", "true");
      client.set_property("someip.e2e.data_id", "0x4242");
      client.set_property("someip.e2e.crc", "true");
      client.set_property("someip.e2e.crc_type", "2");
      client.set_property("someip.e2e.offset_bits", "96");
    };

    Client<std::string, std::string> matched("someip://0x7120/0x0001/0x0001", InitType::kWithoutInit);
    configure_matching(matched);
    REQUIRE(matched.init());
    REQUIRE(matched.wait_for_connected(2s));

    std::string resp;
    REQUIRE(matched.invoke("ok1", resp, 2s));
    CHECK_EQ(resp, "e2e_cfg:ok1");

    Client<std::string, std::string> typo_crc("someip://0x7120/0x0001/0x0001", InitType::kWithoutInit);
    configure_matching(typo_crc);
    typo_crc.set_property("someip.e2e.crc", "ture");
    REQUIRE(typo_crc.init());
    REQUIRE(typo_crc.wait_for_connected(2s));
    REQUIRE(typo_crc.invoke("ok_typo", resp, 2s));
    CHECK_EQ(resp, "e2e_cfg:ok_typo");

    Client<std::string, std::string> bad_data_id("someip://0x7120/0x0001/0x0001", InitType::kWithoutInit);
    configure_matching(bad_data_id);
    bad_data_id.set_property("someip.e2e.data_id", "0x4243");
    REQUIRE(bad_data_id.init());
    CHECK_FALSE(bad_data_id.wait_for_connected(350ms));

    Client<std::string, std::string> bad_crc("someip://0x7120/0x0001/0x0001", InitType::kWithoutInit);
    configure_matching(bad_crc);
    bad_crc.set_property("someip.e2e.crc_type", "crc16");
    REQUIRE(bad_crc.init());
    CHECK_FALSE(bad_crc.wait_for_connected(350ms));

    Client<std::string, std::string> bad_offset("someip://0x7120/0x0001/0x0001", InitType::kWithoutInit);
    configure_matching(bad_offset);
    bad_offset.set_property("someip.e2e.offset_bits", "64");
    REQUIRE(bad_offset.init());
    CHECK_FALSE(bad_offset.wait_for_connected(350ms));

    Server<int, int> zero_id_server("someip://0x7121/0x0001/0x0001", InitType::kWithoutInit);
    zero_id_server.set_property("someip.local_ip", "127.0.0.1");
    zero_id_server.set_property("someip.local_port", "43134");
    zero_id_server.set_property("someip.e2e.enabled", "true");
    zero_id_server.set_property("someip.e2e.data_id", "0");
    zero_id_server.set_property("someip.e2e.offset_bits", "68");
    REQUIRE(zero_id_server.init());
    zero_id_server.listen([](const int& req, int& out) { out = req + 1; });

    Client<int, int> zero_id_client("someip://0x7121/0x0001/0x0001", InitType::kWithoutInit);
    zero_id_client.set_property("someip.local_ip", "127.0.0.1");
    zero_id_client.set_property("someip.remote_ip", "127.0.0.1");
    zero_id_client.set_property("someip.remote_port", "43134");
    zero_id_client.set_property("someip.e2e.enabled", "true");
    zero_id_client.set_property("someip.e2e.data_id", "0");
    zero_id_client.set_property("someip.e2e.offset_bits", "32");
    REQUIRE(zero_id_client.init());
    REQUIRE(zero_id_client.wait_for_connected(2s));

    int reply = 0;
    REQUIRE(zero_id_client.invoke(41, reply, 2s));
    CHECK_EQ(reply, 42);

    Client<int, int> overflow_offset_client("someip://0x7121/0x0001/0x0001", InitType::kWithoutInit);
    overflow_offset_client.set_property("someip.local_ip", "127.0.0.1");
    overflow_offset_client.set_property("someip.remote_ip", "127.0.0.1");
    overflow_offset_client.set_property("someip.remote_port", "43134");
    overflow_offset_client.set_property("someip.e2e.enabled", "true");
    overflow_offset_client.set_property("someip.e2e.data_id", "0");
    overflow_offset_client.set_property("someip.e2e.offset_bits", "12000");
    REQUIRE(overflow_offset_client.init());
    REQUIRE(overflow_offset_client.wait_for_connected(2s));
    reply = 0;
    REQUIRE(overflow_offset_client.invoke(51, reply, 2s));
    CHECK_EQ(reply, 52);

    Client<int, int> default_id_client("someip://0x7121/0x0001/0x0001", InitType::kWithoutInit);
    default_id_client.set_property("someip.local_ip", "127.0.0.1");
    default_id_client.set_property("someip.remote_ip", "127.0.0.1");
    default_id_client.set_property("someip.remote_port", "43134");
    default_id_client.set_property("someip.e2e.enabled", "true");
    REQUIRE(default_id_client.init());
    CHECK_FALSE(default_id_client.wait_for_connected(350ms));

    Server<int, int> nocrc_a("someip://0x7122/0x0001/0x0001#tcp", InitType::kWithoutInit);
    nocrc_a.set_property("someip.local_ip", "127.0.0.1");
    nocrc_a.set_property("someip.local_port", "43135");
    nocrc_a.set_property("someip.e2e.enabled", "true");
    nocrc_a.set_property("someip.e2e.crc", "false");
    nocrc_a.set_property("someip.e2e.crc_type", "0");
    REQUIRE(nocrc_a.init());
    nocrc_a.listen([](const int& req, int& out) { out = req + 5; });

    Server<int, int> nocrc_b("someip://0x7122/0x0001/0x0002#tcp", InitType::kWithoutInit);
    nocrc_b.set_property("someip.local_ip", "127.0.0.1");
    nocrc_b.set_property("someip.local_port", "43135");
    nocrc_b.set_property("someip.e2e.enabled", "true");
    nocrc_b.set_property("someip.e2e.crc", "false");
    nocrc_b.set_property("someip.e2e.crc_type", "2");
    REQUIRE(nocrc_b.init());
    CHECK_EQ(nocrc_a.get_abstract_node(), nocrc_b.get_abstract_node());

    Client<int, int> nocrc_client("someip://0x7122/0x0001/0x0001#tcp", InitType::kWithoutInit);
    nocrc_client.set_property("someip.local_ip", "127.0.0.1");
    nocrc_client.set_property("someip.remote_ip", "127.0.0.1");
    nocrc_client.set_property("someip.remote_port", "43135");
    nocrc_client.set_property("someip.e2e.enabled", "true");
    nocrc_client.set_property("someip.e2e.crc", "false");
    REQUIRE(nocrc_client.init());
    REQUIRE(nocrc_client.wait_for_connected(2s));
    REQUIRE(nocrc_client.invoke(37, reply, 2s));
    CHECK_EQ(reply, 42);
  }

  TEST_CASE("e2e per-node someip.cfg applies non-default e2e options against explicit peer") {
    MESSAGE("[someip-init] e2e per-node someip.cfg applies non-default e2e options against explicit peer");

    const std::string cfg_path = Utils::get_tmp_dir() + "/vlink_someip_e2e_cfg_" + Utils::get_pid_str() + ".json";
    struct FileCleanup final {
      std::string path;

      ~FileCleanup() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
      }
    } cleanup{cfg_path};

    {
      std::ofstream out(cfg_path);
      REQUIRE(out.is_open());
      out << R"({
        "transport": "udp",
        "local_ip": "127.0.0.1",
        "remote_ip": "127.0.0.1",
        "e2e": {
          "enabled": true,
          "data_id": "0x2026",
          "crc": false,
          "offset_bits": 128
        }
      })";
    }

    Server<int, int> server("someip://0x7124/0x0001/0x0001", InitType::kWithoutInit);
    server.set_property("someip.cfg", cfg_path);
    server.set_property("someip.local_port", "43137");
    REQUIRE(server.init());
    server.listen([](const int& req, int& resp) { resp = req * 3; });

    Client<int, int> client("someip://0x7124/0x0001/0x0001", InitType::kWithoutInit);
    client.set_property("someip.local_ip", "127.0.0.1");
    client.set_property("someip.remote_ip", "127.0.0.1");
    client.set_property("someip.remote_port", "43137");
    client.set_property("someip.e2e.enabled", "true");
    client.set_property("someip.e2e.data_id", "0x2026");
    client.set_property("someip.e2e.crc", "false");
    client.set_property("someip.e2e.offset_bits", "128");
    REQUIRE(client.init());
    REQUIRE(client.wait_for_connected(2s));

    int reply = 0;
    REQUIRE(client.invoke(14, reply, 2s));
    CHECK_EQ(reply, 42);
  }

  TEST_CASE("shared monitor bounds threads isolates tcp reconnect and detects udp timeout") {
    MESSAGE("[someip-init] shared monitor bounds threads isolates tcp reconnect and detects udp timeout");

#ifdef __linux__
    auto read_thread_count = []() -> int {
      std::ifstream in("/proc/self/status");
      std::string line;

      while (std::getline(in, line)) {
        if (line.rfind("Threads:", 0) == 0) {
          return std::stoi(line.substr(8));
        }
      }

      return 0;
    };

    const int threads_before = read_thread_count();
#endif

    constexpr int kClientCount = 16;
    std::atomic<bool> udp_disconnected{false};
    std::vector<std::unique_ptr<Client<int, int>>> clients;
    clients.reserve(kClientCount);

    for (int i = 0; i < kClientCount; ++i) {
      const uint16_t svc = static_cast<uint16_t>(0x7140 + i);
      auto client =
          std::make_unique<Client<int, int>>("someip://" + std::to_string(svc) + "/1/1", InitType::kWithoutInit);
      client->set_property("someip.local_ip", "127.0.0.1");
      client->set_property("someip.remote_ip", "127.0.0.1");
      client->set_property("someip.remote_port", std::to_string(43140 + i));
      REQUIRE(client->init());
      clients.push_back(std::move(client));
    }

#ifdef __linux__
    const int threads_peak = read_thread_count();

    if (threads_before > 0 && threads_peak > 0) {
      CHECK_LE(threads_peak - threads_before, kClientCount + 4);
    }
#endif

    Client<int, int> tcp_client_a("someip://0x7158/1/1#tcp", InitType::kWithoutInit);
    tcp_client_a.set_property("someip.local_ip", "127.0.0.1");
    tcp_client_a.set_property("someip.remote_ip", "127.0.0.1");
    tcp_client_a.set_property("someip.remote_port", "43158");
    REQUIRE(tcp_client_a.init());

    Client<int, int> tcp_client_b("someip://0x7159/1/1#tcp", InitType::kWithoutInit);
    tcp_client_b.set_property("someip.local_ip", "127.0.0.1");
    tcp_client_b.set_property("someip.remote_ip", "127.0.0.1");
    tcp_client_b.set_property("someip.remote_port", "43159");
    REQUIRE(tcp_client_b.init());

    clients.back()->detect_connected([&udp_disconnected](bool connected) {
      if (!connected) {
        udp_disconnected.store(true, std::memory_order_release);
      }
    });

    {
      Server<int, int> late_udp_server("someip://0x714F/1/1", InitType::kWithoutInit);
      late_udp_server.set_property("someip.local_ip", "127.0.0.1");
      late_udp_server.set_property("someip.local_port", std::to_string(43140 + kClientCount - 1));
      REQUIRE(late_udp_server.init());
      late_udp_server.listen([](const int& req, int& resp) { resp = req + 7; });

      REQUIRE(clients.back()->wait_for_connected(2s));
      int udp_reply = 0;
      REQUIRE(clients.back()->invoke(35, udp_reply, 2s));
      CHECK_EQ(udp_reply, 42);
    }

    Server<int, int> late_tcp_server_a("someip://0x7158/1/1#tcp", InitType::kWithoutInit);
    late_tcp_server_a.set_property("someip.local_ip", "127.0.0.1");
    late_tcp_server_a.set_property("someip.local_port", "43158");
    REQUIRE(late_tcp_server_a.init());
    late_tcp_server_a.listen([](const int& req, int& resp) { resp = req * 2; });

    Server<int, int> late_tcp_server_b("someip://0x7159/1/1#tcp", InitType::kWithoutInit);
    late_tcp_server_b.set_property("someip.local_ip", "127.0.0.1");
    late_tcp_server_b.set_property("someip.local_port", "43159");
    REQUIRE(late_tcp_server_b.init());
    late_tcp_server_b.listen([](const int& req, int& resp) { resp = req + 10; });

    REQUIRE(tcp_client_a.wait_for_connected(2s));
    REQUIRE(tcp_client_b.wait_for_connected(2s));

    int tcp_reply = 0;
    REQUIRE(tcp_client_a.invoke(21, tcp_reply, 2s));
    CHECK_EQ(tcp_reply, 42);
    REQUIRE(tcp_client_b.invoke(32, tcp_reply, 2s));
    CHECK_EQ(tcp_reply, 42);

    REQUIRE(common_test::wait_until([&]() { return udp_disconnected.load(std::memory_order_acquire); }, 3s));

    Publisher<int> blocked_pub("someip://0x7156/1/0x8010?groups=1", InitType::kWithoutInit);
    blocked_pub.set_property("someip.local_ip", "127.0.0.1");
    blocked_pub.set_property("someip.local_port", "43156");
    REQUIRE(blocked_pub.init());

    Client<int, int> peer_client("someip://0x7157/1/1", InitType::kWithoutInit);
    peer_client.set_property("someip.local_ip", "127.0.0.1");
    peer_client.set_property("someip.remote_ip", "127.0.0.1");
    peer_client.set_property("someip.remote_port", "43157");
    REQUIRE(peer_client.init());

    std::atomic<bool> in_callback{false};
    std::atomic<bool> peer_connected{false};
    std::atomic<bool> callback_done{false};

    Subscriber<int> blocked_sub("someip://0x7156/1/0x8010?groups=1", InitType::kWithoutInit);
    blocked_sub.set_property("someip.local_ip", "127.0.0.1");
    blocked_sub.set_property("someip.remote_ip", "127.0.0.1");
    blocked_sub.set_property("someip.remote_port", "43156");
    REQUIRE(blocked_sub.init());
    blocked_sub.listen([&](const int&) {
      if (!in_callback.exchange(true, std::memory_order_acq_rel)) {
        peer_connected.store(peer_client.wait_for_connected(2s), std::memory_order_release);
        callback_done.store(true, std::memory_order_release);
      }
    });

    REQUIRE(blocked_pub.wait_for_subscribers(2s));
    REQUIRE(blocked_pub.publish(1));
    REQUIRE(common_test::wait_until([&]() { return in_callback.load(std::memory_order_acquire); }, 2s));
    std::this_thread::sleep_for(350ms);

    Server<int, int> peer_server("someip://0x7157/1/1", InitType::kWithoutInit);
    peer_server.set_property("someip.local_ip", "127.0.0.1");
    peer_server.set_property("someip.local_port", "43157");
    REQUIRE(peer_server.init());
    peer_server.listen([](const int& req, int& resp) { resp = req * 2; });

    REQUIRE(common_test::wait_until([&]() { return callback_done.load(std::memory_order_acquire); }, 3s));
    CHECK(peer_connected.load(std::memory_order_acquire));

    int peer_reply = 0;
    REQUIRE(peer_client.invoke(10, peer_reply, 2s));
    CHECK_EQ(peer_reply, 20);
  }

  TEST_CASE("callback self-destruction cleans up via managed pool and rebinds distinct backends on same port") {
    MESSAGE(
        "[someip-init] callback self-destruction cleans up via managed pool and rebinds distinct backends on same "
        "port");

    Publisher<int> pub("someip://0x7160/1/0x8010?groups=1", InitType::kWithoutInit);
    pub.set_property("someip.local_ip", "127.0.0.1");
    pub.set_property("someip.local_port", "43160");
    REQUIRE(pub.init());

    for (int round = 0; round < 6; ++round) {
      struct SubState final {
        std::mutex mtx;
        std::unique_ptr<Subscriber<int>> sub;
        std::atomic<int> received{0};
      };

      auto state = std::make_shared<SubState>();
      auto sub = std::make_unique<Subscriber<int>>("someip://0x7160/1/0x8010?groups=1", InitType::kWithoutInit);
      sub->set_property("someip.local_ip", "127.0.0.1");
      sub->set_property("someip.local_port", "43161");
      sub->set_property("someip.remote_ip", "127.0.0.1");
      sub->set_property("someip.remote_port", "43160");
      sub->set_property("someip.client_id", std::to_string(1001 + round));
      REQUIRE(sub->init());
      state->sub = std::move(sub);

      std::weak_ptr<SubState> weak_state(state);
      state->sub->listen([weak_state](const int& value) {
        auto locked = weak_state.lock();

        if (!locked) {
          return;
        }

        std::unique_ptr<Subscriber<int>> dead_sub;

        {
          std::lock_guard lock(locked->mtx);
          dead_sub = std::move(locked->sub);
        }

        dead_sub.reset();
        int expected = 0;
        locked->received.compare_exchange_strong(expected, value, std::memory_order_acq_rel);
      });

      const int expected_value = round + 100;
      REQUIRE(common_test::wait_until(
          [&]() {
            static_cast<void>(pub.publish(expected_value));
            return state->received.load(std::memory_order_acquire) == expected_value;
          },
          2s));
      REQUIRE(common_test::wait_until([&]() { return !pub.has_subscribers(); }, 2s));
    }

    for (int round = 0; round < 3; ++round) {
      struct ServerState final {
        std::mutex mtx;
        std::unique_ptr<Server<int>> srv;
        std::atomic<int> handled{-1};
      };

      const std::string url = "someip://" + std::to_string(0x7162 + round) + "/1/1#tcp";
      auto state = std::make_shared<ServerState>();
      auto srv = std::make_unique<Server<int>>(url, InitType::kWithoutInit);
      srv->set_property("someip.local_ip", "127.0.0.1");
      srv->set_property("someip.local_port", "43162");
      REQUIRE(srv->init());
      state->srv = std::move(srv);

      std::weak_ptr<ServerState> weak_state(state);
      state->srv->listen([weak_state](const int& req) {
        auto locked = weak_state.lock();

        if (!locked) {
          return;
        }

        std::unique_ptr<Server<int>> dead_srv;

        {
          std::lock_guard lock(locked->mtx);
          dead_srv = std::move(locked->srv);
        }

        dead_srv.reset();
        locked->handled.store(req, std::memory_order_release);
      });

      Client<int> client(url, InitType::kWithoutInit);
      client.set_property("someip.local_ip", "127.0.0.1");
      client.set_property("someip.remote_ip", "127.0.0.1");
      client.set_property("someip.remote_port", "43162");
      client.set_property("someip.client_id", std::to_string(2001 + round));
      REQUIRE(client.init());
      REQUIRE(client.wait_for_connected(2s));

      REQUIRE(client.send(round + 50));
      REQUIRE(
          common_test::wait_until([&]() { return state->handled.load(std::memory_order_acquire) == round + 50; }, 2s));
      REQUIRE(common_test::wait_until([&]() { return !client.is_connected(); }, 2s));
    }
  }

  TEST_CASE("environment configures udp service port") {
    MESSAGE("[someip-init] environment configures udp service port");

    const auto original_port = Utils::get_env("VLINK_SOMEIP_LOCAL_PORT");
    REQUIRE(Utils::set_env("VLINK_SOMEIP_LOCAL_PORT", "43103"));

    Publisher<int> pub(SomeipTransport(0x7103, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));

    if (original_port.empty()) {
      REQUIRE(Utils::unset_env("VLINK_SOMEIP_LOCAL_PORT"));
    } else {
      REQUIRE(Utils::set_env("VLINK_SOMEIP_LOCAL_PORT", original_port));
    }

    std::atomic<bool> received{false};
    int captured = 0;
    Subscriber<int> sub("someip://28931/1?groups=1&event=1", InitType::kWithoutInit);

    sub.set_property("someip.remote_port", "43103");
    REQUIRE(sub.init());

    sub.listen([&](const int& value) {
      captured = value;
      received.store(true, std::memory_order_release);
    });

    REQUIRE(pub.wait_for_subscribers(1s));
    REQUIRE(pub.publish(19));
    REQUIRE(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 2s));
    CHECK(captured == 19);
  }
}

TEST_SUITE("someip-pubsub") {
  TEST_CASE("subscriber created before publisher resubscribes after connection") {
    MESSAGE("[someip-pubsub] subscriber created before publisher resubscribes after connection");

    std::atomic<bool> received{false};
    int captured = 0;
    Subscriber<int> sub("someip://4117/1?groups=1&event=1");

    sub.listen([&](const int& value) {
      captured = value;
      received.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(300ms);

    Publisher<int> pub(SomeipTransport(0x1015, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));

    REQUIRE(pub.wait_for_subscribers(2s));
    REQUIRE(pub.publish(23));
    REQUIRE(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 2s));
    CHECK(captured == 23);
  }

  TEST_CASE("bytes payload is delivered to subscriber") {
    MESSAGE("[someip-pubsub] bytes payload is delivered to subscriber");

    std::atomic<bool> received{false};
    Bytes captured;

    Publisher<Bytes> pub(SomeipTransport(0x1001, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<Bytes> sub("someip://4097/1?groups=1&event=1");

    sub.listen([&](const Bytes& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.has_subscribers());

    std::this_thread::sleep_for(10ms);

    Bytes payload{0xAB, 0xCD, 0xEF};
    CHECK(pub.publish(payload));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    REQUIRE(captured.size() == 3u);
    CHECK(captured[0] == 0xAB);
    CHECK(captured[2] == 0xEF);
  }

  TEST_CASE("string payload round trips correctly") {
    MESSAGE("[someip-pubsub] string payload round trips correctly");

    std::atomic<bool> received{false};
    std::string captured;

    Publisher<std::string> pub(SomeipTransport(0x1002, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<std::string> sub("someip://4098/1?groups=1&event=1");

    sub.listen([&](const std::string& val) {
      captured = val;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    std::this_thread::sleep_for(10ms);

    CHECK(pub.publish(std::string("hello_someip")));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    CHECK(captured == "hello_someip");
  }

  TEST_CASE("all published messages are received") {
    MESSAGE("[someip-pubsub] all published messages are received");

    std::atomic<int> count{0};

    Publisher<int> pub(SomeipTransport(0x1003, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<int> sub("someip://4099/1?groups=1&event=1");

    sub.listen([&](const int& /*v*/) { count.fetch_add(1, std::memory_order_relaxed); });

    CHECK(pub.wait_for_subscribers(1s));

    std::this_thread::sleep_for(10ms);

    for (int i = 0; i < 10; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(20ms);
    }

    std::this_thread::sleep_for(1000ms);

    CHECK(count.load() >= 10);
  }

  TEST_CASE("multiple subscribers each receive all messages") {
    MESSAGE("[someip-pubsub] multiple subscribers each receive all messages");

    std::atomic<int> count1{0};
    std::atomic<int> count2{0};

    Publisher<Bytes> pub(SomeipTransport(0x1004, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<Bytes> sub1("someip://4100/1?groups=1&event=1");
    Subscriber<Bytes> sub2("someip://4100/1?groups=1&event=1");

    sub1.listen([&](const Bytes& /*d*/) { count1.fetch_add(1, std::memory_order_relaxed); });
    sub2.listen([&](const Bytes& /*d*/) { count2.fetch_add(1, std::memory_order_relaxed); });

    CHECK(pub.wait_for_subscribers(1s));

    std::this_thread::sleep_for(10ms);

    for (int i = 0; i < 3; ++i) {
      pub.publish(Bytes{static_cast<uint8_t>(i)});
      std::this_thread::sleep_for(30ms);
    }

    std::this_thread::sleep_for(300ms);

    CHECK(count1.load() >= 3);
    CHECK(count2.load() >= 3);
  }

  TEST_CASE("force publish succeeds without subscribers") {
    MESSAGE("[someip-pubsub] force publish succeeds without subscribers");

    Publisher<Bytes> pub(SomeipTransport(0x1005, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));

    CHECK(!pub.has_subscribers());

    for (int i = 0; i < 5; ++i) {
      CHECK(pub.publish(Bytes{static_cast<uint8_t>(i)}, true));
    }
  }

  TEST_CASE("subscriber connect and disconnect are detected") {
    MESSAGE("[someip-pubsub] subscriber connect and disconnect are detected");

    std::atomic<int> connected_count{0};

    Publisher<Bytes> pub(SomeipTransport(0x1006, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));

    pub.detect_subscribers([&](bool connected) {
      if (connected) {
        connected_count.fetch_add(1, std::memory_order_relaxed);
      }
    });

    {
      Subscriber<Bytes> sub("someip://4102/1?groups=1&event=1");
      sub.listen([](const Bytes& /*d*/) {});

      std::this_thread::sleep_for(500ms);
      CHECK(pub.has_subscribers());
    }

    std::this_thread::sleep_for(500ms);
    CHECK(!pub.has_subscribers());
  }
}

TEST_SUITE("someip-serializer") {
  TEST_CASE("macro declared nested structure round trips through someip transport") {
    MESSAGE("[someip-serializer] macro declared nested structure round trips through someip transport");

    std::atomic<bool> received{false};
    std::atomic<bool> matches{false};

    SomeipTransportMessage source;
    source.state = 0x7FU;
    source.limits = {0x12345678U, 0xABCDEF01U};
    source.children = {{-2, "left"}, {3, "right"}};

    Publisher<SomeipTransportMessage> pub(SomeipTransport(0x1023, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<SomeipTransportMessage> sub("someip://4131/1?groups=1&event=1");

    sub.listen([&](const SomeipTransportMessage& value) {
      const bool equal =
          value.state == source.state && value.limits == source.limits &&
          value.children.size() == source.children.size() && value.children[0].delta == source.children[0].delta &&
          value.children[0].label == source.children[0].label && value.children[1].delta == source.children[1].delta &&
          value.children[1].label == source.children[1].label;
      matches.store(equal, std::memory_order_release);
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    std::this_thread::sleep_for(10ms);
    CHECK(pub.publish(source));

    REQUIRE(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    CHECK(matches.load(std::memory_order_acquire));
  }
}

TEST_SUITE("someip-method") {
  TEST_CASE("queued replies cannot cross a client restart") {
    common_test::check_client_restart(SomeipTransport(0x2087, 1, 1));
  }

  TEST_CASE("fire and forget send increments server counter") {
    MESSAGE("[someip-method] fire and forget send increments server counter");

    std::atomic<int> counter{0};

    Server<std::string> server(SomeipTransport(0x2001, 0x0001, 0x0001));
    server.listen([&](const std::string& /*req*/) { counter.fetch_add(1, std::memory_order_relaxed); });

    Client<std::string> client("someip://8193/1?method=1");
    CHECK(client.wait_for_connected(1s));
    CHECK(client.is_connected());

    CHECK(client.send("fire1"));
    std::this_thread::sleep_for(200ms);
    CHECK(counter.load() == 1);

    CHECK(client.send("fire2"));
    std::this_thread::sleep_for(200ms);
    CHECK(counter.load() == 2);
  }

  TEST_CASE("invoke returns correct response for all overloads") {
    MESSAGE("[someip-method] invoke returns correct response for all overloads");

    Server<std::string, std::string> server(SomeipTransport(0x2002, 0x0001, 0x0001));
    server.listen([](const std::string& req, std::string& resp) { resp = "someip:" + req; });

    Client<std::string, std::string> client("someip://8194/1?method=1");
    CHECK(client.wait_for_connected(1s));

    SUBCASE("sync optional") {
      auto resp = client.invoke("ping");
      CHECK(resp.has_value());
      CHECK(*resp == "someip:ping");
    }

    SUBCASE("sync ref overload") {
      std::string out;
      CHECK(client.invoke("pong", out, 5s));
      CHECK(out == "someip:pong");
    }

    SUBCASE("async future") {
      auto fut = client.async_invoke("async");
      REQUIRE(fut.wait_for(5s) == std::future_status::ready);
      CHECK(fut.get() == "someip:async");
    }
  }

  TEST_CASE("async callback receives the response") {
    MESSAGE("[someip-method] async callback receives the response");

    Server<std::string, std::string> server(SomeipTransport(0x2004, 0x0001, 0x0001));
    server.listen([](const std::string& /*req*/, std::string& resp) { resp = "someip_cb"; });

    Client<std::string, std::string> client("someip://8196/1?method=1");
    CHECK(client.wait_for_connected(1s));

    std::atomic<bool> got{false};
    std::string resp_val;

    bool ok = client.invoke("msg", [&](const std::string& resp) {
      resp_val = resp;
      got.store(true, std::memory_order_release);
    });

    CHECK(ok);

    CHECK(common_test::wait_until([&got] { return got.load(std::memory_order_acquire); }, 5s));
    CHECK(resp_val == "someip_cb");
  }

  TEST_CASE("client connection is reported via detect callback") {
    MESSAGE("[someip-method] client connection is reported via detect callback");

    std::atomic<bool> conn_flag{false};

    Server<std::string, std::string> server(SomeipTransport(0x2005, 0x0001, 0x0001));
    server.listen([](const std::string& /*req*/, std::string& resp) { resp = "ok"; });

    Client<std::string, std::string> client("someip://8197/1?method=1");
    client.detect_connected([&](bool connected) { conn_flag.store(connected, std::memory_order_release); });

    CHECK(client.wait_for_connected(1s));
    std::this_thread::sleep_for(200ms);
    CHECK(conn_flag.load(std::memory_order_acquire));
  }
}

TEST_SUITE("someip-field") {
  TEST_CASE("setter and getter exchange values") {
    MESSAGE("[someip-field] setter and getter exchange values");

    SUBCASE("polling get") {
      Setter<Bytes> setter(SomeipTransport(0x3001, 0x0001, SomeipTransport::Groups{0x0001}, 0x0010, true));
      Getter<Bytes> getter("someip://12289/1?groups=1&event=16&field=1");

      setter.set(Bytes{0x13, 0x37});
      std::this_thread::sleep_for(300ms);

      auto v = getter.get();
      REQUIRE(v.has_value());
      REQUIRE(v->size() == 2u);
      CHECK((*v)[0] == 0x13);
      CHECK((*v)[1] == 0x37);
    }

    SUBCASE("wait for value") {
      Setter<Bytes> setter(SomeipTransport(0x3002, 0x0001, SomeipTransport::Groups{0x0001}, 0x0010, true));
      Getter<Bytes> getter("someip://12290/1?groups=1&event=16&field=1");

      std::thread writer([&] {
        std::this_thread::sleep_for(100ms);
        setter.set(Bytes{0xF0, 0x0D});
      });

      const bool got_value = getter.wait_for_value(2s);
      writer.join();

      CHECK(got_value);
      auto v = getter.get();
      REQUIRE(v.has_value());
      CHECK((*v)[0] == 0xF0);
    }

    SUBCASE("listen callback is invoked on set") {
      std::atomic<bool> notified{false};

      Setter<Bytes> setter(SomeipTransport(0x3003, 0x0001, SomeipTransport::Groups{0x0001}, 0x0010, true));
      Getter<Bytes> getter("someip://12291/1?groups=1&event=16&field=1");

      getter.listen([&](const Bytes& /*val*/) { notified.store(true, std::memory_order_release); });

      std::this_thread::sleep_for(100ms);
      setter.set(Bytes{0x42});

      CHECK(common_test::wait_until([&notified] { return notified.load(std::memory_order_acquire); }, 5s));
    }

    SUBCASE("change reporting suppresses duplicate values") {
      std::atomic<int> cb_count{0};

      Setter<Bytes> setter(SomeipTransport(0x3004, 0x0001, SomeipTransport::Groups{0x0001}, 0x0010, true));
      Getter<Bytes> getter("someip://12292/1?groups=1&event=16&field=1");

      getter.set_change_reporting(true);
      getter.listen([&](const Bytes& /*v*/) { cb_count.fetch_add(1, std::memory_order_relaxed); });

      std::this_thread::sleep_for(100ms);

      setter.set(Bytes{0x5A});
      REQUIRE(common_test::wait_until([&cb_count] { return cb_count.load(std::memory_order_relaxed) == 1; }, 2s));
      setter.set(Bytes{0x5A});
      std::this_thread::sleep_for(200ms);

      CHECK(cb_count.load() == 1);
    }

    SUBCASE("late getter receives cached value") {
      Setter<Bytes> setter(SomeipTransport(0x3005, 0x0001, SomeipTransport::Groups{0x0001}, 0x0010, true));
      setter.set(Bytes{0xC0, 0xDE});
      std::this_thread::sleep_for(200ms);

      Getter<Bytes> late_getter("someip://12293/1?groups=1&event=16&field=1");
      CHECK(late_getter.wait_for_value(1s));
      auto v = late_getter.get();
      REQUIRE(v.has_value());
      CHECK((*v)[0] == 0xC0);
    }

    SUBCASE("multiple set calls are all received by getter") {
      std::atomic<int> update_count{0};

      Setter<Bytes> setter(SomeipTransport(0x3006, 0x0001, SomeipTransport::Groups{0x0001}, 0x0010, true));
      Getter<Bytes> getter("someip://12294/1?groups=1&event=16&field=1");

      getter.listen([&](const Bytes& /*v*/) { update_count.fetch_add(1, std::memory_order_relaxed); });

      std::this_thread::sleep_for(100ms);

      for (int i = 0; i < 5; ++i) {
        setter.set(Bytes{static_cast<uint8_t>(i), static_cast<uint8_t>(i + 1)});
        std::this_thread::sleep_for(50ms);
      }

      std::this_thread::sleep_for(200ms);
      CHECK(update_count.load() >= 5);

      auto v = getter.get();
      REQUIRE(v.has_value());
      CHECK(v->size() == 2u);
    }
  }
}

TEST_SUITE("someip-pubsub") {
  TEST_CASE("TCP large payload roundtrip") {
    MESSAGE("[someip-pubsub] TCP large payload roundtrip");

    static constexpr size_t kPayload256K = 262144;
    static constexpr size_t kMaxPayload = 16 * 1024 * 1024;
    auto verify_roundtrip = [](uint16_t service, size_t size) {
      auto payload = Bytes::create(size);
      for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<uint8_t>((i ^ 0x5AU) + (i >> 16U));
      }

      std::atomic<bool> received{false};

      const std::string url = "someip://" + std::to_string(service) + "/1?groups=1&event=1#tcp";
      Publisher<Bytes> pub(url);
      Subscriber<Bytes> sub(url);
      sub.listen(
          [&received, &payload](const Bytes& data) { received.store(data == payload, std::memory_order_release); });

      REQUIRE(pub.wait_for_subscribers(2s));
      REQUIRE(pub.publish(payload));
      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 10s));
      CHECK_FALSE(pub.publish(Bytes::create(kMaxPayload + 1)));
    };

    verify_roundtrip(0x1012, kPayload256K);
    verify_roundtrip(0x1028, kMaxPayload);
  }

  TEST_CASE("compact 3-segment url round trips event method and field") {
    MESSAGE("[someip-pubsub] compact 3-segment url round trips event method and field");

    std::atomic<int> received_event{0};
    Publisher<int> pub("someip://0x1029/1/0x8010");
    Subscriber<int> sub("someip://0x1029/1/0x8010");
    sub.listen([&received_event](const int& value) { received_event.store(value, std::memory_order_release); });
    REQUIRE(pub.wait_for_subscribers(2s));
    REQUIRE(pub.publish(77));
    CHECK(common_test::wait_until([&received_event] { return received_event.load(std::memory_order_acquire) == 77; },
                                  5s));

    Server<int, int> server("someip://0x1029/1/0x0010");
    server.listen([](const int& req, int& res) { res = req * 2; });
    Client<int, int> client("someip://0x1029/1/0x0010");
    REQUIRE(client.wait_for_connected(2s));
    const auto reply = client.invoke(21, 2s);
    REQUIRE(reply.has_value());
    CHECK_EQ(*reply, 42);

    Setter<int> setter("someip://0x1029/1/0x8020");
    setter.set(99);
    Getter<int> getter("someip://0x1029/1/0x8020");
    CHECK(common_test::wait_until(
        [&getter] {
          const auto v = getter.get();
          return v.has_value() && *v == 99;
        },
        5s));
  }

  TEST_CASE("empty bytes payload is received without crash") {
    MESSAGE("[someip-pubsub] empty bytes payload is received without crash");

    std::atomic<bool> received{false};
    size_t captured_size{1};

    Publisher<Bytes> pub(SomeipTransport(0x1011, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<Bytes> sub("someip://4113/1?groups=1&event=1");

    sub.listen([&](const Bytes& data) {
      captured_size = data.size();
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    std::this_thread::sleep_for(10ms);
    CHECK(pub.publish(Bytes{}));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    CHECK_EQ(captured_size, 0u);
  }

  TEST_CASE("late-joining subscriber processes receive events over sd without restarting server") {
    MESSAGE("[someip-pubsub] late-joining subscriber processes receive events over sd without restarting server");

    const std::string role = Utils::get_env("VLINK_SOMEIP_SD_MP_ROLE");
    const std::string dir = Utils::get_env("VLINK_SOMEIP_SD_MP_DIR");

    auto apply_sd_props = [](auto& node) {
      node.set_property("someip.sd.enabled", "true");
      node.set_property("someip.sd.multicast_ip", "224.224.224.245");
      node.set_property("someip.sd.multicast_port", "30591");
      node.set_property("someip.sd.ttl", "3");
      node.set_property("someip.sd.initial_delay_min", "10");
      node.set_property("someip.sd.initial_delay_max", "20");
      node.set_property("someip.sd.cyclic_offer_delay", "200");
      node.set_property("someip.local_ip", "127.0.0.1");
    };

    if (role == "server") {
      REQUIRE_FALSE(dir.empty());
      Publisher<int> pub("someip://0x102A/1/0x8001", InitType::kWithoutInit);
      apply_sd_props(pub);
      REQUIRE(pub.init());

      {
        std::ofstream ready(dir + "/ready");
        REQUIRE(ready.good());
      }

      const auto deadline = std::chrono::steady_clock::now() + 20s;
      int seq = 1;

      while (std::chrono::steady_clock::now() < deadline && !std::filesystem::exists(dir + "/stop")) {
        static_cast<void>(pub.publish(seq++));
        std::this_thread::sleep_for(50ms);
      }

      return;
    }

    if (role == "sub1" || role == "sub2") {
      REQUIRE_FALSE(dir.empty());
      std::atomic<int> received{0};
      Subscriber<int> sub("someip://0x102A/1/0x8001", InitType::kWithoutInit);
      apply_sd_props(sub);
      REQUIRE(sub.init());

      sub.listen([&received](const int& value) {
        if (value > 0) {
          received.store(value, std::memory_order_release);
        }
      });

      REQUIRE(common_test::wait_until([&received] { return received.load(std::memory_order_acquire) > 0; }, 5s));

      if (role == "sub1") {
        {
          std::ofstream ready(dir + "/sub1_ready");
          REQUIRE(ready.good());
        }

        REQUIRE(common_test::wait_until([&dir] { return std::filesystem::exists(dir + "/sub2_done"); }, 8s));
        const int baseline = received.load(std::memory_order_acquire);
        REQUIRE(common_test::wait_until(
            [&received, baseline] { return received.load(std::memory_order_acquire) > baseline; }, 3s));
      } else {
        std::ofstream done(dir + "/sub2_done");
        REQUIRE(done.good());
      }

      return;
    }

    const std::string work_dir = Utils::get_tmp_dir() + "/vlink_someip_sd_mp_" + std::to_string(Utils::get_pid());
    std::error_code ec;
    std::filesystem::remove_all(work_dir, ec);
    REQUIRE(std::filesystem::create_directories(work_dir, ec));

    const std::vector<std::string> child_args = {
        "--test-suite=someip-pubsub",
        "--test-case=late-joining subscriber processes receive events over sd without restarting server",
        "--no-intro",
        "--no-version",
    };

    Process server_proc;
    server_proc.set_process_mode(Process::kForwardedMode);
    server_proc.set_inherit_environment(true);
    server_proc.set_environment({{"VLINK_SOMEIP_SD_MP_ROLE", "server"}, {"VLINK_SOMEIP_SD_MP_DIR", work_dir}});
    server_proc.start(Utils::get_app_path(), child_args);

    const bool server_ready =
        common_test::wait_until([&work_dir] { return std::filesystem::exists(work_dir + "/ready"); }, 5s);
    if (!server_ready) {
      server_proc.kill();
      static_cast<void>(server_proc.wait_for_finished(3000));
      std::filesystem::remove_all(work_dir, ec);
      FAIL("server child process failed to become ready");
    }

    std::this_thread::sleep_for(100ms);

    Process sub1_proc;
    sub1_proc.set_process_mode(Process::kForwardedMode);
    sub1_proc.set_inherit_environment(true);
    sub1_proc.set_environment({{"VLINK_SOMEIP_SD_MP_ROLE", "sub1"}, {"VLINK_SOMEIP_SD_MP_DIR", work_dir}});
    sub1_proc.start(Utils::get_app_path(), child_args);

    const bool sub1_ready =
        common_test::wait_until([&work_dir] { return std::filesystem::exists(work_dir + "/sub1_ready"); }, 6s);

    Process sub2_proc;
    bool sub2_done = false;

    if (sub1_ready) {
      sub2_proc.set_process_mode(Process::kForwardedMode);
      sub2_proc.set_inherit_environment(true);
      sub2_proc.set_environment({{"VLINK_SOMEIP_SD_MP_ROLE", "sub2"}, {"VLINK_SOMEIP_SD_MP_DIR", work_dir}});
      sub2_proc.start(Utils::get_app_path(), child_args);
      sub2_done = sub2_proc.wait_for_finished(8000);

      if (!sub2_done) {
        sub2_proc.kill();
        static_cast<void>(sub2_proc.wait_for_finished(3000));
      }
    }

    const bool sub1_done = sub1_proc.wait_for_finished(8000);

    if (!sub1_done) {
      sub1_proc.kill();
      static_cast<void>(sub1_proc.wait_for_finished(3000));
    }

    {
      std::ofstream stop_file(work_dir + "/stop");
      static_cast<void>(stop_file.good());
    }

    const bool server_done = server_proc.wait_for_finished(5000);

    if (!server_done) {
      server_proc.kill();
      static_cast<void>(server_proc.wait_for_finished(3000));
    }

    std::filesystem::remove_all(work_dir, ec);

    CHECK(sub1_ready);
    CHECK(sub1_done);
    CHECK_EQ(sub1_proc.get_exit_code(), 0);
    CHECK(sub2_done);
    CHECK_EQ(sub2_proc.get_exit_code(), 0);
    CHECK(server_done);
    CHECK_EQ(server_proc.get_exit_code(), 0);
  }

  TEST_CASE("concurrent sends from multiple threads reach subscriber") {
    MESSAGE("[someip-pubsub] concurrent sends from multiple threads reach subscriber");

    static constexpr int kThreads = 3;
    static constexpr int kPerThread = 4;

    std::atomic<int> total{0};

    Publisher<int> pub(SomeipTransport(0x1012, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<int> sub("someip://4114/1?groups=1&event=1");

    sub.listen([&](const int& /*v*/) { total.fetch_add(1, std::memory_order_relaxed); });

    CHECK(pub.wait_for_subscribers(1s));
    std::this_thread::sleep_for(10ms);

    std::vector<std::thread> threads;
    threads.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([t, &pub] {
        for (int i = 0; i < kPerThread; ++i) {
          pub.publish(t * kPerThread + i, true);
          std::this_thread::sleep_for(20ms);
        }
      });
    }

    for (auto& th : threads) {
      th.join();
    }

    std::this_thread::sleep_for(500ms);
    CHECK(total.load() >= kThreads * kPerThread);
  }

  TEST_CASE("subscriber destroyed mid-flight does not crash publisher") {
    MESSAGE("[someip-pubsub] subscriber destroyed mid-flight does not crash publisher");

    Publisher<int> pub(SomeipTransport(0x1013, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));

    {
      Subscriber<int> sub("someip://4115/1?groups=1&event=1");
      sub.listen([](const int& /*v*/) {});

      CHECK(pub.wait_for_subscribers(1s));

      for (int i = 0; i < 3; ++i) {
        pub.publish(i, true);
        std::this_thread::sleep_for(30ms);
      }
    }

    std::this_thread::sleep_for(500ms);
    CHECK(!pub.has_subscribers());

    for (int i = 0; i < 3; ++i) {
      CHECK(pub.publish(i, true));
    }
  }
}

TEST_SUITE("someip-method") {
  TEST_CASE("invoke times out when server is absent") {
    MESSAGE("[someip-method] invoke times out when server is absent");

    Client<std::string, std::string> orphan("someip://65000/1?method=1");

    std::string out;
    bool ok = orphan.invoke("req", out, 300ms);
    CHECK_FALSE(ok);
  }

  TEST_CASE("multiple sequential invocations all succeed") {
    MESSAGE("[someip-method] multiple sequential invocations all succeed");

    Server<std::string, std::string> server(SomeipTransport(0x2007, 0x0001, 0x0001));
    server.listen([](const std::string& req, std::string& resp) { resp = "si:" + req; });

    Client<std::string, std::string> client("someip://8199/1?method=1");
    CHECK(client.wait_for_connected(1s));

    for (int i = 0; i < 5; ++i) {
      std::string key = std::to_string(i);
      auto resp = client.invoke(key);
      CHECK(resp.has_value());
      CHECK_EQ(*resp, "si:" + key);
    }
  }

  TEST_CASE("rapid server restart on same service rebinds cleanly") {
    MESSAGE("[someip-method] rapid server restart on same service rebinds cleanly");

    for (int round = 0; round < 8; ++round) {
      struct CallbackState final {
        std::mutex mtx;
        std::unique_ptr<Publisher<std::string>> pub;
        std::promise<void> destroyed;
        bool signaled{false};
      };

      auto state = std::make_shared<CallbackState>();
      auto destroyed_fut = state->destroyed.get_future();
      state->pub = std::make_unique<Publisher<std::string>>(
          SomeipTransport(0x2008, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));
      std::weak_ptr<CallbackState> weak_state = state;
      state->pub->detect_subscribers([weak_state](bool connected) {
        if (!connected) {
          return;
        }

        auto state = weak_state.lock();

        if (!state) {
          return;
        }

        std::unique_ptr<Publisher<std::string>> to_destroy;

        {
          std::lock_guard lock(state->mtx);

          if (!state->pub || state->signaled) {
            return;
          }

          to_destroy = std::move(state->pub);
          state->signaled = true;
        }

        to_destroy.reset();
        state->destroyed.set_value();
      });

      {
        Subscriber<std::string> sub("someip://8200/1?groups=1&event=1");
        REQUIRE(destroyed_fut.wait_for(2s) == std::future_status::ready);
      }

      {
        std::lock_guard lock(state->mtx);
        CHECK_FALSE(state->pub);
      }

      Server<std::string, std::string> server(SomeipTransport(0x2008, 0x0001, 0x0001));
      server.listen([](const std::string& req, std::string& resp) { resp = "rebind:" + req; });

      Client<std::string, std::string> client("someip://8200/1?method=1");
      REQUIRE(client.wait_for_connected(2s));

      const std::string payload = std::to_string(round);
      auto resp = client.invoke(payload, 2s);
      REQUIRE(resp.has_value());
      CHECK_EQ(*resp, "rebind:" + payload);
    }
  }

  TEST_CASE("udp datagram unpacks multiple concatenated someip requests and returns standard errors") {
    MESSAGE("[someip-method] udp datagram unpacks multiple concatenated someip requests and returns standard errors");

    const uint16_t port = static_cast<uint16_t>(23200U + (Utils::get_pid() % 1000U));

    std::atomic<int> call_count{0};
    std::atomic<int> ff_count{0};
    std::atomic<uint32_t> ff_last_val{0U};

    Server<uint32_t, uint32_t> server("someip://0x2088/0x0001/0x0001#udp", InitType::kWithoutInit);
    server.set_property("someip.local_ip", "127.0.0.1");
    server.set_property("someip.local_port", std::to_string(port));
    server.set_property("someip.interface_version", "1");
    REQUIRE(server.init());
    server.listen([&](const uint32_t& req, uint32_t& resp) {
      call_count.fetch_add(1, std::memory_order_relaxed);
      resp = req + 1U;
    });

    Server<uint32_t> ff_server("someip://0x2088/0x0001/0x0002#udp", InitType::kWithoutInit);
    ff_server.set_property("someip.local_ip", "127.0.0.1");
    ff_server.set_property("someip.local_port", std::to_string(port));
    ff_server.set_property("someip.interface_version", "1");
    REQUIRE(ff_server.init());
    ff_server.listen([&](const uint32_t& req) {
      ff_last_val.store(req, std::memory_order_relaxed);
      ff_count.fetch_add(1, std::memory_order_relaxed);
    });

    auto build_frame = [](uint16_t svc, uint16_t meth, uint16_t cid, uint16_t sid, uint8_t iv, uint8_t mt,
                          const uint8_t* payload, size_t payload_size) {
      std::vector<uint8_t> out(16U + payload_size, 0U);
      const uint32_t length = static_cast<uint32_t>(8U + payload_size);
      out[0] = static_cast<uint8_t>((svc >> 8U) & 0xFFU);
      out[1] = static_cast<uint8_t>(svc & 0xFFU);
      out[2] = static_cast<uint8_t>((meth >> 8U) & 0xFFU);
      out[3] = static_cast<uint8_t>(meth & 0xFFU);
      out[4] = static_cast<uint8_t>((length >> 24U) & 0xFFU);
      out[5] = static_cast<uint8_t>((length >> 16U) & 0xFFU);
      out[6] = static_cast<uint8_t>((length >> 8U) & 0xFFU);
      out[7] = static_cast<uint8_t>(length & 0xFFU);
      out[8] = static_cast<uint8_t>((cid >> 8U) & 0xFFU);
      out[9] = static_cast<uint8_t>(cid & 0xFFU);
      out[10] = static_cast<uint8_t>((sid >> 8U) & 0xFFU);
      out[11] = static_cast<uint8_t>(sid & 0xFFU);
      out[12] = 0x01U;
      out[13] = iv;
      out[14] = mt;
      out[15] = 0x00U;

      if (payload && payload_size > 0U) {
        std::memcpy(out.data() + 16U, payload, payload_size);
      }

      return out;
    };

#ifdef _WIN32
    using RawSocket = SOCKET;
    constexpr RawSocket kInvalidSocket = INVALID_SOCKET;
#else
    using RawSocket = int;
    constexpr RawSocket kInvalidSocket = -1;
#endif

    const RawSocket fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    REQUIRE_NE(fd, kInvalidSocket);

    struct ScopedSocket final {
      RawSocket handle{kInvalidSocket};
      ~ScopedSocket() {
        if (handle != kInvalidSocket) {
#ifdef _WIN32
          ::closesocket(handle);
#else
          ::close(handle);
#endif
        }
      }
    } fd_guard{fd};

#ifdef _WIN32
    const DWORD timeout_ms = 1000U;
    REQUIRE_EQ(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms),
                            static_cast<int>(sizeof(timeout_ms))),
               0);
#else
    struct timeval tv{};
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    REQUIRE_EQ(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)), 0);
#endif

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    REQUIRE_EQ(::inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr), 1);

    auto send_udp = [&](const std::vector<uint8_t>& buf) {
#ifdef _WIN32
      return ::sendto(fd, reinterpret_cast<const char*>(buf.data()), static_cast<int>(buf.size()), 0,
                      reinterpret_cast<const sockaddr*>(&dst),
                      static_cast<int>(sizeof(dst))) == static_cast<int>(buf.size());
#else
      return ::sendto(fd, buf.data(), buf.size(), 0, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) ==
             static_cast<ssize_t>(buf.size());
#endif
    };
    auto recv_udp = [&](std::array<uint8_t, 64>& buf) -> int {
#ifdef _WIN32
      return ::recvfrom(fd, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0, nullptr, nullptr);
#else
      return static_cast<int>(::recvfrom(fd, buf.data(), buf.size(), 0, nullptr, nullptr));
#endif
    };

    const uint32_t v1 = 10U;
    const uint32_t v2 = 20U;
    auto frame1 =
        build_frame(0x2088U, 0x0001U, 0x0401U, 0x0001U, 1U, 0x00U, reinterpret_cast<const uint8_t*>(&v1), sizeof(v1));
    auto frame2 =
        build_frame(0x2088U, 0x0001U, 0x0401U, 0x0002U, 1U, 0x00U, reinterpret_cast<const uint8_t*>(&v2), sizeof(v2));
    std::vector<uint8_t> combined = frame1;
    combined.insert(combined.end(), frame2.begin(), frame2.end());

    REQUIRE(send_udp(combined));

    std::array<uint8_t, 64> rx{};
    for (int i = 0; i < 2; ++i) {
      const int n = recv_udp(rx);
      REQUIRE_EQ(n, static_cast<int>(16U + sizeof(uint32_t)));
      CHECK_EQ(rx[8], 0x04U);
      CHECK_EQ(rx[9], 0x01U);
      CHECK_EQ(rx[10], 0x00U);
      CHECK_EQ(rx[11], static_cast<uint8_t>(i + 1));
      CHECK_EQ(rx[14], 0x80U);
      CHECK_EQ(rx[15], 0x00U);
      uint32_t got = 0U;
      std::memcpy(&got, rx.data() + 16U, sizeof(got));
      CHECK_EQ(got, (i == 0 ? 11U : 21U));
    }

    auto expect_error = [&](const std::vector<uint8_t>& req, uint8_t expected_rc, uint8_t expected_iv) {
      REQUIRE(send_udp(req));
      const int n = recv_udp(rx);
      REQUIRE_EQ(n, 16);
      CHECK_EQ(rx[0], req[0]);
      CHECK_EQ(rx[1], req[1]);
      CHECK_EQ(rx[2], req[2]);
      CHECK_EQ(rx[3], req[3]);
      CHECK_EQ(rx[8], req[8]);
      CHECK_EQ(rx[9], req[9]);
      CHECK_EQ(rx[10], req[10]);
      CHECK_EQ(rx[11], req[11]);
      CHECK_EQ(rx[13], expected_iv);
      CHECK_EQ(rx[14], 0x81U);
      CHECK_EQ(rx[15], expected_rc);
    };

    expect_error(build_frame(0x2099U, 0x0001U, 0x0401U, 0x0003U, 1U, 0x00U, nullptr, 0U), 0x02U, 1U);
    expect_error(build_frame(0x2088U, 0x0001U, 0x0401U, 0x0004U, 2U, 0x00U, nullptr, 0U), 0x08U, 2U);
    expect_error(build_frame(0x2088U, 0x0099U, 0x0401U, 0x0005U, 1U, 0x00U, nullptr, 0U), 0x03U, 1U);

    // REQUEST_NO_RETURN for an unknown method must not elicit an ERROR message.
    const auto no_return = build_frame(0x2088U, 0x0099U, 0x0401U, 0x0006U, 1U, 0x01U, nullptr, 0U);
    REQUIRE(send_udp(no_return));

    std::vector<uint8_t> rc_batch =
        build_frame(0x2088U, 0x0002U, 0x0401U, 0x0008U, 1U, 0x01U, reinterpret_cast<const uint8_t*>(&v1), sizeof(v1));
    auto bad_rc_ff =
        build_frame(0x2088U, 0x0002U, 0x0401U, 0x0009U, 1U, 0x01U, reinterpret_cast<const uint8_t*>(&v2), sizeof(v2));
    bad_rc_ff[15] = 0x01U;
    auto bad_rc_req =
        build_frame(0x2088U, 0x0001U, 0x0401U, 0x000AU, 1U, 0x00U, reinterpret_cast<const uint8_t*>(&v2), sizeof(v2));
    bad_rc_req[15] = 0x01U;
    const auto barrier_req =
        build_frame(0x2088U, 0x0001U, 0x0401U, 0x000BU, 1U, 0x00U, reinterpret_cast<const uint8_t*>(&v1), sizeof(v1));

    rc_batch.insert(rc_batch.end(), bad_rc_ff.begin(), bad_rc_ff.end());
    rc_batch.insert(rc_batch.end(), bad_rc_req.begin(), bad_rc_req.end());
    rc_batch.insert(rc_batch.end(), barrier_req.begin(), barrier_req.end());
    REQUIRE(send_udp(rc_batch));

    const int barrier_n = recv_udp(rx);
    REQUIRE_EQ(barrier_n, static_cast<int>(16U + sizeof(uint32_t)));
    CHECK_EQ(rx[10], 0x00U);
    CHECK_EQ(rx[11], 0x0BU);
    CHECK_EQ(rx[14], 0x80U);
    CHECK_EQ(rx[15], 0x00U);
    CHECK_EQ(ff_count.load(std::memory_order_relaxed), 1);
    CHECK_EQ(ff_last_val.load(std::memory_order_relaxed), v1);
    CHECK_EQ(call_count.load(std::memory_order_relaxed), 3);

    server.suspend();
    expect_error(build_frame(0x2088U, 0x0001U, 0x0401U, 0x0007U, 1U, 0x00U, nullptr, 0U), 0x04U, 1U);
  }

  TEST_CASE("tcp magic cookies property resolves and overrides service config") {
    MESSAGE("[someip-method] tcp magic cookies property resolves and overrides service config");

    const uint16_t port = static_cast<uint16_t>(23300U + (Utils::get_pid() % 1000U));
    const auto base_dir =
        std::filesystem::path(Utils::get_tmp_dir()) / ("vlink_someip_mc_prop_" + std::to_string(Utils::get_pid()));
    std::error_code ec;
    std::filesystem::remove_all(base_dir, ec);
    REQUIRE(std::filesystem::create_directories(base_dir, ec));

    struct TempCleanup final {
      std::filesystem::path dir;
      ~TempCleanup() {
        std::error_code remove_ec;
        std::filesystem::remove_all(dir, remove_ec);
      }
    } cleanup{base_dir};

    const auto cfg_on = base_dir / "mc_on.json";
    const auto cfg_off = base_dir / "mc_off.json";
    {
      std::ofstream out(cfg_on);
      REQUIRE(out.is_open());
      out << R"({"unicast":"127.0.0.1","services":[{"service":"0x2089","instance":"0x0001","reliable":{"port":)" << port
          << R"(,"enable-magic-cookies":true}}]})";
    }
    {
      std::ofstream out(cfg_off);
      REQUIRE(out.is_open());
      out << R"({"unicast":"127.0.0.1","services":[{"service":"0x2089","instance":"0x0001","reliable":{"port":)" << port
          << R"(,"enable-magic-cookies":false}}]})";
    }

    const std::string cfg_on_path = Helpers::path_to_string(cfg_on);
    const std::string cfg_off_path = Helpers::path_to_string(cfg_off);

    {
      Server<uint32_t, uint32_t> srv_cfg_on("someip://0x2089/0x0001/0x0001#tcp", InitType::kWithoutInit);
      srv_cfg_on.set_property("someip.cfg", cfg_on_path);
      REQUIRE(srv_cfg_on.init());

      Server<uint32_t, uint32_t> srv_prop_on("someip://0x2089/0x0001/0x0002#tcp", InitType::kWithoutInit);
      srv_prop_on.set_property("someip.cfg", cfg_off_path);
      srv_prop_on.set_property("someip.tcp.magic_cookies", "true");
      REQUIRE(srv_prop_on.init());

      Server<uint32_t, uint32_t> srv_alias_on("someip://0x2089/0x0001/0x0003#tcp", InitType::kWithoutInit);
      srv_alias_on.set_property("someip.cfg", cfg_off_path);
      srv_alias_on.set_property("osomeip.tcp.magic_cookies", "true");
      REQUIRE(srv_alias_on.init());

      CHECK_EQ(srv_cfg_on.get_abstract_node(), srv_prop_on.get_abstract_node());
      CHECK_EQ(srv_cfg_on.get_abstract_node(), srv_alias_on.get_abstract_node());

      Server<uint32_t, uint32_t> srv_conflict_off("someip://0x2089/0x0001/0x0004#tcp", InitType::kWithoutInit);
      srv_conflict_off.set_property("someip.cfg", cfg_on_path);
      srv_conflict_off.set_property("someip.tcp.magic_cookies", "false");
      const bool conflict_init = srv_conflict_off.init();
      CHECK((!conflict_init || srv_conflict_off.get_abstract_node() != srv_cfg_on.get_abstract_node()));
    }

    {
      Server<uint32_t, uint32_t> srv_cfg_off("someip://0x2089/0x0001/0x0001#tcp", InitType::kWithoutInit);
      srv_cfg_off.set_property("someip.cfg", cfg_off_path);
      REQUIRE(srv_cfg_off.init());

      Server<uint32_t, uint32_t> srv_override_off("someip://0x2089/0x0001/0x0002#tcp", InitType::kWithoutInit);
      srv_override_off.set_property("someip.cfg", cfg_on_path);
      srv_override_off.set_property("someip.tcp.magic_cookies", "false");
      REQUIRE(srv_override_off.init());

      CHECK_EQ(srv_cfg_off.get_abstract_node(), srv_override_off.get_abstract_node());
    }

    {
      Client<uint32_t, uint32_t> cli_cfg_on("someip://0x2089/0x0001/0x0001#tcp", InitType::kWithoutInit);
      cli_cfg_on.set_property("someip.cfg", cfg_on_path);
      REQUIRE(cli_cfg_on.init());

      Client<uint32_t, uint32_t> cli_prop_on("someip://0x2089/0x0001/0x0002#tcp", InitType::kWithoutInit);
      cli_prop_on.set_property("someip.cfg", cfg_off_path);
      cli_prop_on.set_property("someip.tcp.magic_cookies", "true");
      REQUIRE(cli_prop_on.init());

      Client<uint32_t, uint32_t> cli_alias_on("someip://0x2089/0x0001/0x0003#tcp", InitType::kWithoutInit);
      cli_alias_on.set_property("someip.cfg", cfg_off_path);
      cli_alias_on.set_property("osomeip.tcp.magic_cookies", "true");
      REQUIRE(cli_alias_on.init());

      Client<uint32_t, uint32_t> cli_cfg_off("someip://0x2089/0x0001/0x0004#tcp", InitType::kWithoutInit);
      cli_cfg_off.set_property("someip.cfg", cfg_off_path);
      REQUIRE(cli_cfg_off.init());

      Client<uint32_t, uint32_t> cli_override_off("someip://0x2089/0x0001/0x0005#tcp", InitType::kWithoutInit);
      cli_override_off.set_property("someip.cfg", cfg_on_path);
      cli_override_off.set_property("someip.tcp.magic_cookies", "false");
      REQUIRE(cli_override_off.init());

      CHECK_EQ(cli_cfg_on.get_abstract_node(), cli_prop_on.get_abstract_node());
      CHECK_EQ(cli_cfg_on.get_abstract_node(), cli_alias_on.get_abstract_node());
      CHECK_EQ(cli_cfg_off.get_abstract_node(), cli_override_off.get_abstract_node());
      CHECK_NE(cli_cfg_on.get_abstract_node(), cli_cfg_off.get_abstract_node());
    }
  }
}

TEST_SUITE("someip-field") {
  TEST_CASE("default value is not available before any set") {
    MESSAGE("[someip-field] default value is not available before any set");

    Getter<int> getter("someip://65535/1?groups=1&event=16&field=1");
    auto v = getter.get();
    CHECK_FALSE(v.has_value());
  }

  TEST_CASE("integer field round trips with correct value") {
    MESSAGE("[someip-field] integer field round trips with correct value");

    Setter<int> setter(SomeipTransport(0x3010, 0x0001, SomeipTransport::Groups{0x0001}, 0x0010, true));
    Getter<int> getter("someip://12304/1?groups=1&event=16&field=1");

    setter.set(8888);
    CHECK(getter.wait_for_value(1s));

    auto v = getter.get();
    REQUIRE(v.has_value());
    CHECK_EQ(*v, 8888);
  }

  TEST_CASE("late-joining second getter receives cached field value") {
    MESSAGE("[someip-field] late-joining second getter receives cached field value");

    Setter<int> setter(SomeipTransport(0x3011, 0x0001, SomeipTransport::Groups{0x0001}, 0x0011, true));
    Getter<int> getter_a("someip://12305/1?groups=1&event=17&field=1");

    setter.set(42);
    REQUIRE(getter_a.wait_for_value(2s));
    auto val_a = getter_a.get();
    REQUIRE(val_a.has_value());
    CHECK_EQ(*val_a, 42);

    Getter<int> getter_b("someip://12305/1?groups=1&event=17&field=1");
    REQUIRE(getter_b.wait_for_value(2s));
    auto val_b = getter_b.get();
    REQUIRE(val_b.has_value());
    CHECK_EQ(*val_b, 42);
  }

  TEST_CASE("getter joining during a field update replays the current value") {
    const std::string url = "someip://0x3016/1?groups=1&event=16&field=1#tcp";
    std::atomic<int> replayed{-1};
    Setter<int> setter(url);
    Getter<int> second(url, InitType::kWithoutInit);
    Getter<int> first(url);
    REQUIRE(first.listen([&second, &replayed](const int& value) {
      if (value == 2 && second.init()) {
        replayed.store(second.get().value_or(0));
      }
    }));

    setter.set(1);
    REQUIRE(first.wait_for_value(2s));
    setter.set(2);
    REQUIRE(common_test::wait_until([&replayed] { return replayed.load() >= 0; }, 2s));
    CHECK_EQ(replayed.load(), 2);
  }

  TEST_CASE("tcp field updates keep their order when a getter joins") {
    const std::string url = "someip://0x3015/1?groups=1&event=16&field=1#tcp";
    std::atomic<int> last{-1};
    std::atomic<bool> regressed{false};
    Setter<int> setter(url);
    Getter<int> getter(url, InitType::kWithoutInit);
    REQUIRE(getter.listen([&last, &regressed](const int& value) {
      if (last.exchange(value) > value) {
        regressed.store(true);
      }
    }));

    setter.set(0);
    auto writer = std::async(std::launch::async, [&setter, &last]() {
      const auto deadline = std::chrono::steady_clock::now() + 2s;
      int value = 0;

      do {
        setter.set(++value);
        std::this_thread::yield();
      } while (last.load() < 0 && std::chrono::steady_clock::now() < deadline);

      setter.set(++value);
      return value;
    });

    REQUIRE(getter.init());
    const auto final_value = writer.get();
    REQUIRE(common_test::wait_until([&getter, final_value] { return getter.get() == final_value; }, 2s));
    CHECK_FALSE(regressed.load());
  }

  TEST_CASE("recreated getter in shared eventgroup receives updated field value") {
    MESSAGE("[someip-field] recreated getter in shared eventgroup receives updated field value");

    Setter<int> setter_a(SomeipTransport(0x3012, 0x0001, SomeipTransport::Groups{0x0001}, 0x0012, true));
    Setter<int> setter_b(SomeipTransport(0x3012, 0x0001, SomeipTransport::Groups{0x0001}, 0x0013, true));
    Getter<int> getter_b("someip://12306/1?groups=1&event=19&field=1");

    {
      Getter<int> getter_a1("someip://12306/1?groups=1&event=18&field=1");
      setter_a.set(1);
      REQUIRE(getter_a1.wait_for_value(2s));
      auto val1 = getter_a1.get();
      REQUIRE(val1.has_value());
      CHECK_EQ(*val1, 1);
    }

    setter_a.set(2);
    setter_b.set(99);
    REQUIRE(getter_b.wait_for_value(2s));
    std::this_thread::sleep_for(50ms);

    Getter<int> getter_a2("someip://12306/1?groups=1&event=18&field=1");
    REQUIRE(getter_a2.wait_for_value(2s));
    auto val2 = getter_a2.get();
    REQUIRE(val2.has_value());
    CHECK_EQ(*val2, 2);
  }

  TEST_CASE("first-time sibling getter in shared eventgroup receives initial field value") {
    MESSAGE("[someip-field] first-time sibling getter in shared eventgroup receives initial field value");

    Setter<int> setter_a(SomeipTransport(0x3014, 0x0001, SomeipTransport::Groups{0x0001}, 0x0015, true));
    Setter<int> setter_b(SomeipTransport(0x3014, 0x0001, SomeipTransport::Groups{0x0001}, 0x0016, true));
    Getter<int> getter_a("someip://12308/1?groups=1&event=21&field=1");

    setter_a.set(11);
    REQUIRE(getter_a.wait_for_value(2s));
    setter_b.set(42);
    std::this_thread::sleep_for(50ms);

    Getter<int> getter_b("someip://12308/1?groups=1&event=22&field=1");
    REQUIRE(getter_b.wait_for_value(2s));
    auto val_b = getter_b.get();
    REQUIRE(val_b.has_value());
    CHECK_EQ(*val_b, 42);
  }

  TEST_CASE("delayed init setter syncs pre-set value to getter") {
    MESSAGE("[someip-field] delayed init setter syncs pre-set value to getter");

    Setter<int> setter(SomeipTransport(0x3013, 0x0001, SomeipTransport::Groups{0x0001}, 0x0014, true),
                       InitType::kWithoutInit);
    setter.set(777);
    REQUIRE(setter.init());

    Getter<int> getter("someip://12307/1?groups=1&event=20&field=1");
    REQUIRE(getter.wait_for_value(2s));
    auto val = getter.get();
    REQUIRE(val.has_value());
    CHECK_EQ(*val, 777);
  }

  TEST_CASE("default port conflict falls back to ephemeral port when sd is enabled") {
    MESSAGE("[someip-field] default port conflict falls back to ephemeral port when sd is enabled");

    Publisher<int> blocker(SomeipTransport(0x3021, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001),
                           InitType::kWithoutInit);
    blocker.set_property("someip.transport", "tcp");
    blocker.set_property("someip.local_port", "34412");
    REQUIRE(blocker.init());

    Setter<int> setter(SomeipTransport(0x3020, 0x0001, SomeipTransport::Groups{0x0001}, 0x0010, true),
                       InitType::kWithoutInit);
    setter.set_property("someip.transport", "tcp");
    setter.set_property("someip.sd.enabled", "true");
    REQUIRE(setter.init());

    Getter<int> getter("someip://12320/1?groups=1&event=16&field=1#tcp", InitType::kWithoutInit);
    getter.set_property("someip.sd.enabled", "true");
    REQUIRE(getter.init());

    setter.set(5566);
    REQUIRE(getter.wait_for_value(2s));

    auto val = getter.get();
    REQUIRE(val.has_value());
    CHECK_EQ(*val, 5566);
  }

  TEST_CASE("late getter receives non-empty replay after sibling eventgroup unsubscribes in callback") {
    MESSAGE("[someip-field] late getter receives non-empty replay after sibling eventgroup unsubscribes in callback");

    Setter<Bytes> setter(SomeipTransport(0x3022, 0x0001, SomeipTransport::Groups{0x0001, 0x0002}, 0x8022, true));

    std::atomic<bool> unsubscribed_first{false};
    std::atomic<int> surviving_group{0};
    auto getter_a = std::make_unique<Getter<Bytes>>("someip://0x3022/1/0x8022?groups=1");
    auto getter_b = std::make_unique<Getter<Bytes>>("someip://0x3022/1/0x8022?groups=2");

    auto on_value = [&](Getter<Bytes>* self, int group, const Bytes& data) {
      if (data.size() != 2u || data[0] != 0xCA || data[1] != 0xFE) {
        return;
      }

      bool expected = false;

      if (unsubscribed_first.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        self->deinit();
      } else {
        surviving_group.store(group, std::memory_order_release);
      }
    };

    getter_a->listen([&](const Bytes& data) { on_value(getter_a.get(), 1, data); });
    getter_b->listen([&](const Bytes& data) { on_value(getter_b.get(), 2, data); });

    std::this_thread::sleep_for(200ms);
    setter.set(Bytes{0xCA, 0xFE});

    REQUIRE(common_test::wait_until([&] { return surviving_group.load(std::memory_order_acquire) != 0; }, 3s));

    const std::string survivor_url =
        "someip://0x3022/1/0x8022?groups=" + std::to_string(surviving_group.load(std::memory_order_acquire));
    Getter<Bytes> late_getter(survivor_url);
    REQUIRE(late_getter.wait_for_value(2s));
    const auto replayed = late_getter.get();
    REQUIRE(replayed.has_value());
    REQUIRE_EQ(replayed->size(), 2u);
    CHECK_EQ((*replayed)[0], 0xCA);
    CHECK_EQ((*replayed)[1], 0xFE);
  }
}

TEST_SUITE("someip-init") {
  TEST_CASE("multi-service isolation prevents cross-service message delivery") {
    MESSAGE("[someip-init] multi-service isolation prevents cross-service message delivery");

    std::atomic<int> count_svc1{0};
    std::atomic<int> count_svc2{0};

    Publisher<int> pub1(SomeipTransport(0x6001, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));
    Publisher<int> pub2(SomeipTransport(0x6002, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));

    Subscriber<int> sub1("someip://24577/1?groups=1&event=1");
    Subscriber<int> sub2("someip://24578/1?groups=1&event=1");

    sub1.listen([&](const int& /*v*/) { count_svc1.fetch_add(1, std::memory_order_relaxed); });
    sub2.listen([&](const int& /*v*/) { count_svc2.fetch_add(1, std::memory_order_relaxed); });

    CHECK(pub1.wait_for_subscribers(1s));
    CHECK(pub2.wait_for_subscribers(1s));
    std::this_thread::sleep_for(10ms);

    for (int i = 0; i < 3; ++i) {
      pub1.publish(i);
      std::this_thread::sleep_for(30ms);
    }

    std::this_thread::sleep_for(200ms);
    CHECK(count_svc1.load() >= 3);
    CHECK_EQ(count_svc2.load(), 0);
  }

  TEST_CASE("each node has a distinct abstract node pointer") {
    MESSAGE("[someip-init] each node has a distinct abstract node pointer");

    Publisher<int> pub1(SomeipTransport(0x5001, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));
    Publisher<int> pub2(SomeipTransport(0x5002, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<int> sub("someip://20481/1?groups=1&event=1");

    CHECK(pub1.get_abstract_node() != nullptr);
    CHECK(pub2.get_abstract_node() != nullptr);
    CHECK(pub1.get_abstract_node() != pub2.get_abstract_node());
    CHECK(pub1.get_abstract_node() != sub.get_abstract_node());
  }
}

struct SomeipCustomMsg {
  int id{0};
  std::string label;

  void operator>>(vlink::Bytes& out) const {
    std::string s = std::to_string(id) + "|" + label;
    out = vlink::Bytes::deep_copy(reinterpret_cast<const uint8_t*>(s.data()), s.size());
  }

  void operator<<(const vlink::Bytes& in) {
    std::string s(reinterpret_cast<const char*>(in.data()), in.size());
    auto p = s.find('|');
    id = std::stoi(s.substr(0, p));
    label = s.substr(p + 1);
  }
};

TEST_SUITE("someip-custom") {
  TEST_CASE("custom type round trips id and label through someip") {
    MESSAGE("[someip-custom] custom type round trips id and label through someip");

    std::atomic<bool> received{false};
    SomeipCustomMsg captured{};

    Publisher<SomeipCustomMsg> pub(SomeipTransport(0x6001, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<SomeipCustomMsg> sub("someip://24577/1?groups=1&event=1");

    sub.listen([&](const SomeipCustomMsg& m) {
      captured = m;
      received.store(true, std::memory_order_release);
    });

    REQUIRE(pub.wait_for_subscribers(1s));
    std::this_thread::sleep_for(10ms);

    SomeipCustomMsg msg;
    msg.id = 41;
    msg.label = "someip_custom";
    REQUIRE(pub.publish(msg));

    REQUIRE(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
    CHECK_EQ(captured.id, 41);
    CHECK_EQ(captured.label, "someip_custom");
  }

  TEST_CASE("serializer detects custom type as kCustomType") {
    MESSAGE("[someip-custom] serializer detects custom type as kCustomType");

    static constexpr auto kType = Serializer::get_type_of<SomeipCustomMsg>();
    CHECK_EQ(kType, Serializer::kCustomType);
  }
}

#include "./zerocopy/raw_data.h"

TEST_SUITE("someip-dynamicdata") {
  TEST_CASE("dynamicdata round trip preserves type tag and value") {
    MESSAGE("[someip-dynamicdata] dynamicdata round trip preserves type tag and value");

    std::atomic<bool> received{false};
    DynamicData captured;

    Publisher<DynamicData> pub(SomeipTransport(0x1020, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<DynamicData> sub("someip://4128/1?groups=1&event=1");

    sub.listen([&](const DynamicData& d) {
      captured = d;
      received.store(true, std::memory_order_release);
    });

    REQUIRE(pub.wait_for_subscribers(1s));
    std::this_thread::sleep_for(10ms);

    DynamicData d;
    d.load("someip_int", 123);
    REQUIRE(pub.publish(d));

    REQUIRE(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    CHECK(captured.get_type() == "someip_int");
    CHECK(captured.as<int>() == 123);
  }

  TEST_CASE("dynamicdata type tag is preserved distinct from payload bytes") {
    MESSAGE("[someip-dynamicdata] dynamicdata type tag is preserved distinct from payload bytes");

    std::atomic<bool> received{false};
    DynamicData captured;

    Publisher<DynamicData> pub(SomeipTransport(0x1021, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<DynamicData> sub("someip://4129/1?groups=1&event=1");

    sub.listen([&](const DynamicData& d) {
      captured = d;
      received.store(true, std::memory_order_release);
    });

    REQUIRE(pub.wait_for_subscribers(1s));
    std::this_thread::sleep_for(10ms);

    DynamicData d;
    d.load("tag_check", std::string("payload_here"));
    REQUIRE(pub.publish(d));

    REQUIRE(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    CHECK(captured.get_type() == "tag_check");
    CHECK_FALSE(captured.is_empty());
    CHECK(captured.as<std::string>() == "payload_here");
  }
}

TEST_SUITE("someip-zerocopy") {
  TEST_CASE("rawdata round trip preserves header seq over someip") {
    MESSAGE("[someip-zerocopy] rawdata round trip preserves header seq over someip");

    std::atomic<bool> received{false};
    zerocopy::RawData captured;

    Publisher<zerocopy::RawData> pub(SomeipTransport(0x1022, 0x0001, SomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<zerocopy::RawData> sub("someip://4130/1?groups=1&event=1");

    sub.listen([&](const zerocopy::RawData& d) {
      captured.deep_copy(d);
      received.store(true, std::memory_order_release);
    });

    REQUIRE(pub.wait_for_subscribers(1s));
    std::this_thread::sleep_for(10ms);

    zerocopy::RawData rd;
    rd.header.seq = 3;
    rd.create(2);
    const_cast<uint8_t*>(rd.data())[0] = 0x55;
    const_cast<uint8_t*>(rd.data())[1] = 0x66;
    REQUIRE(pub.publish(rd));

    REQUIRE(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    REQUIRE_EQ(captured.size(), 2u);
    CHECK_EQ(captured.header.seq, 3u);
    CHECK_EQ(captured.data()[0], 0x55u);
  }
}

#if defined(VLINK_TEST_SUPPORT_SECURITY)
#include "./security_test_helpers.h"

TEST_SUITE("someip-security") {
  TEST_CASE("asymmetric rsa-oaep encrypted bytes round trip via someip") {
    MESSAGE("[someip-security] asymmetric rsa-oaep encrypted bytes round trip via someip");

    const auto kp = vlink_test_sec::generate_rsa_keypair(2048);

    REQUIRE_FALSE(kp.public_pem.empty());

    std::atomic<bool> received{false};
    Bytes captured;

    Security::Config pub_cfg;
    pub_cfg.public_key_pem = kp.public_pem;

    Security::Config sub_cfg;
    sub_cfg.private_key_pem = kp.private_pem;

    SecurityPublisher<Bytes> pub("someip://28673/1?groups=1&event=1", std::move(pub_cfg));
    SecuritySubscriber<Bytes> sub("someip://28673/1?groups=1&event=1", std::move(sub_cfg));

    sub.listen([&](const Bytes& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    REQUIRE(pub.wait_for_subscribers(1s));
    std::this_thread::sleep_for(10ms);
    REQUIRE(pub.publish(Bytes{0xAA, 0xBB, 0xCC}));

    REQUIRE(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 2s));
    REQUIRE_EQ(captured.size(), 3u);
    CHECK_EQ(captured[0], 0xAAu);
    CHECK_EQ(captured[2], 0xCCu);
  }

  TEST_CASE("asymmetric mismatched private key fails to decrypt over someip") {
    MESSAGE("[someip-security] asymmetric mismatched private key fails to decrypt over someip");

    const auto kp1 = vlink_test_sec::generate_rsa_keypair(2048);
    const auto kp2 = vlink_test_sec::generate_rsa_keypair(2048);

    REQUIRE_FALSE(kp1.public_pem.empty());
    REQUIRE_FALSE(kp2.private_pem.empty());

    std::atomic<bool> received{false};

    Security::Config pub_cfg;
    pub_cfg.public_key_pem = kp1.public_pem;

    Security::Config sub_cfg;
    sub_cfg.private_key_pem = kp2.private_pem;

    SecurityPublisher<Bytes> pub("someip://28674/1?groups=1&event=1", std::move(pub_cfg));
    SecuritySubscriber<Bytes> sub("someip://28674/1?groups=1&event=1", std::move(sub_cfg));

    sub.listen([&](const Bytes& /*data*/) { received.store(true, std::memory_order_release); });

    REQUIRE(pub.wait_for_subscribers(1s));
    std::this_thread::sleep_for(10ms);
    REQUIRE(pub.publish(Bytes{0x01, 0x02, 0x03}));

    std::this_thread::sleep_for(2s);

    CHECK_FALSE(received.load(std::memory_order_acquire));
  }
}
#endif

TEST_SUITE("someip-pubsub") {
  TEST_CASE("osomeip scheme alias round trips bytes payload end to end") {
    MESSAGE("[someip-pubsub] osomeip scheme alias round trips bytes payload end to end");

    std::promise<Bytes> promise;
    auto future = promise.get_future();
    std::atomic_bool delivered{false};

    Publisher<Bytes> pub("osomeip://29185/1?groups=1&event=1");
    Subscriber<Bytes> sub("osomeip://29185/1?groups=1&event=1");

    sub.listen([&](const Bytes& data) {
      if (!delivered.exchange(true, std::memory_order_acq_rel)) {
        promise.set_value(Bytes::deep_copy(data.data(), data.size()));
      }
    });

    REQUIRE(pub.wait_for_subscribers(1s));
    std::this_thread::sleep_for(10ms);

    const Bytes payload{0x11, 0x22, 0x33, 0x44};
    REQUIRE(pub.publish(payload));
    REQUIRE_EQ(future.wait_for(2s), std::future_status::ready);

    const Bytes received = future.get();
    CHECK_EQ(received.size(), payload.size());
    CHECK_EQ(received[0], 0x11);
    CHECK_EQ(received[3], 0x44);
  }
}

#if defined(VLINK_SUPPORT_VSOMEIP) && defined(__linux__)

#include <limits.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>

#include "./transports/vsomeip_transport.h"

template <typename NodeT>
static void apply_someip_sd_props(NodeT& node, const std::string& local_ip, uint16_t local_port, uint16_t sd_port) {
  node.set_property("someip.sd.enabled", "true");
  node.set_property("someip.sd.multicast_ip", "224.224.224.245");
  node.set_property("someip.sd.multicast_port", std::to_string(sd_port));
  node.set_property("someip.local_ip", local_ip);
  node.set_property("someip.local_port", std::to_string(local_port));
}

struct ScopedVSomeipInteropConfig {
  std::string path;
  std::string prev_cfg;
  bool had_prev{false};

  explicit ScopedVSomeipInteropConfig(uint16_t sd_port) {
    prev_cfg = Utils::get_env("VSOMEIP_CONFIGURATION");
    had_prev = !prev_cfg.empty();

    const std::string app_name = Utils::get_app_name();
    path = Utils::get_tmp_dir() + "/vlink_someip_vsomeip_interop_" + std::to_string(Utils::get_pid()) + ".json";

    std::ofstream out(path, std::ios::out | std::ios::trunc);
    out << "{\n"
        << "  \"unicast\": \"10.200.0.1\",\n"
        << "  \"logging\": {\n"
        << "    \"level\": \"warning\",\n"
        << "    \"console\": \"false\",\n"
        << "    \"file\": { \"enable\": \"false\" },\n"
        << "    \"dlt\": \"false\"\n"
        << "  },\n"
        << "  \"applications\": [\n"
        << "    { \"name\": \"" << app_name << "\", \"id\": \"0x4199\" }\n"
        << "  ],\n"
        << "  \"services\": [\n"
        << "    { \"service\": \"0x4102\", \"instance\": \"0x0001\", \"reliable\": \"31402\" },\n"
        << "    { \"service\": \"0x4104\", \"instance\": \"0x0001\", \"unreliable\": \"31404\" },\n"
        << "    { \"service\": \"0x4106\", \"instance\": \"0x0001\", \"reliable\": \"31406\" }\n"
        << "  ],\n"
        << "  \"routing\": \"" << app_name << "\",\n"
        << "  \"service-discovery\": {\n"
        << "    \"enable\": \"true\",\n"
        << "    \"multicast\": \"224.224.224.245\",\n"
        << "    \"port\": \"" << sd_port << "\",\n"
        << "    \"protocol\": \"udp\",\n"
        << "    \"initial_delay_min\": \"10\",\n"
        << "    \"initial_delay_max\": \"50\",\n"
        << "    \"repetitions_base_delay\": \"100\",\n"
        << "    \"repetitions_max\": \"3\",\n"
        << "    \"ttl\": \"3\",\n"
        << "    \"cyclic_offer_delay\": \"300\",\n"
        << "    \"request_response_delay\": \"50\"\n"
        << "  }\n"
        << "}\n";
    out.close();

    VSomeipTransport::load_global_config_file(path);
  }

  ~ScopedVSomeipInteropConfig() {
    if (had_prev) {
      Utils::set_env("VSOMEIP_CONFIGURATION", prev_cfg, true);
    } else {
      Utils::unset_env("VSOMEIP_CONFIGURATION");
    }

    std::remove(path.c_str());
  }
};

TEST_SUITE("someip-vsomeip-interop") {
  constexpr uint16_t kInteropSdPort = 30590;

  TEST_CASE("someip and vsomeip bidirectional rpc event and field interop over standard sd") {
    MESSAGE("[someip-vsomeip-interop] someip and vsomeip bidirectional rpc event and field interop over standard sd");

    const std::string role = Utils::get_env("VLINK_SOMEIP_INTEROP_ROLE");

    if (role == "vsomeip") {
      ScopedVSomeipInteropConfig vsomeip_cfg(kInteropSdPort);

      {
        Client<int, int> rpc_client("vsomeip://0x4101/1/1#tcp");
        REQUIRE(rpc_client.wait_for_connected(5s));
        int result = 0;
        REQUIRE(rpc_client.invoke(23, result, 3s));
        CHECK_EQ(result, 123);
        std::ofstream("/run/vlink_interop_p1_done").close();
      }

      {
        Server<int, int> rpc_server("vsomeip://0x4102/1?method=1#tcp");
        std::atomic<bool> handled{false};
        rpc_server.listen([&](const int& req, int& resp) {
          resp = req * 3;
          handled.store(true, std::memory_order_release);
        });
        REQUIRE(common_test::wait_until([&] { return handled.load(std::memory_order_acquire); }, 5s));
        REQUIRE(common_test::wait_until([&] { return std::ifstream("/run/vlink_interop_p2_done").good(); }, 5s));
      }

      {
        Subscriber<SomeipTransportMessage> evt_sub("vsomeip://0x4103/1?groups=1&event=0x8001#tcp");
        std::atomic<bool> received{false};
        SomeipTransportMessage captured;
        evt_sub.listen([&](const SomeipTransportMessage& value) {
          captured = value;
          received.store(true, std::memory_order_release);
        });
        REQUIRE(common_test::wait_until([&] { return received.load(std::memory_order_acquire); }, 5s));
        CHECK_EQ(captured.state, 7u);
        CHECK_EQ(captured.limits[0], 100u);
        CHECK_EQ(captured.limits[1], 200u);
        REQUIRE_EQ(captured.children.size(), 1u);
        CHECK_EQ(captured.children[0].delta, -12);
        CHECK_EQ(captured.children[0].label, "autosar-someip");
        std::ofstream("/run/vlink_interop_p3_done").close();
      }

      {
        Publisher<SomeipTransportMessage> evt_pub("vsomeip://0x4104/1?groups=1&event=0x8001#udp");
        REQUIRE(evt_pub.wait_for_subscribers(5s));
        std::this_thread::sleep_for(50ms);
        SomeipTransportMessage msg;
        msg.state = 9u;
        msg.limits = {300u, 400u};
        msg.children.push_back(SomeipTransportChild{34, "commonapi-vsomeip"});
        REQUIRE(evt_pub.publish(msg));
        REQUIRE(common_test::wait_until([&] { return std::ifstream("/run/vlink_interop_p4_done").good(); }, 5s));
      }

      {
        Getter<int> fld_getter("vsomeip://0x4105/1?groups=1&event=0x8002&field=1#udp");
        REQUIRE(common_test::wait_until(
            [&] {
              auto v = fld_getter.get();
              return v.has_value() && *v == 55;
            },
            5s));
        std::ofstream("/run/vlink_interop_p5_init").close();
        REQUIRE(common_test::wait_until(
            [&] {
              auto v = fld_getter.get();
              return v.has_value() && *v == 99;
            },
            5s));
        std::ofstream("/run/vlink_interop_p5_done").close();
      }

      {
        Setter<int> fld_setter("vsomeip://0x4106/1?groups=1&event=0x8002&field=1#tcp");
        fld_setter.set(66);
        REQUIRE(common_test::wait_until([&] { return std::ifstream("/run/vlink_interop_p6_init").good(); }, 5s));
        fld_setter.set(111);
        REQUIRE(common_test::wait_until([&] { return std::ifstream("/run/vlink_interop_p6_done").good(); }, 5s));
      }

      return;
    }

    if (role == "someip") {
      Server<int, int> rpc_server("someip://0x4101/1?method=1#tcp", InitType::kWithoutInit);
      apply_someip_sd_props(rpc_server, "10.200.0.2", 31401, kInteropSdPort);
      REQUIRE(rpc_server.init());
      rpc_server.listen([](const int& req, int& resp) { resp = req + 100; });

      Client<int, int> rpc_client("someip://0x4102/1?method=1#tcp", InitType::kWithoutInit);
      apply_someip_sd_props(rpc_client, "10.200.0.2", 0, kInteropSdPort);
      REQUIRE(rpc_client.init());

      Publisher<SomeipTransportMessage> evt_pub("someip://0x4103/1?groups=1&event=0x8001#tcp", InitType::kWithoutInit);
      apply_someip_sd_props(evt_pub, "10.200.0.2", 31403, kInteropSdPort);
      REQUIRE(evt_pub.init());

      Subscriber<SomeipTransportMessage> evt_sub("someip://0x4104/1?groups=1&event=0x8001#udp", InitType::kWithoutInit);
      apply_someip_sd_props(evt_sub, "10.200.0.2", 0, kInteropSdPort);
      REQUIRE(evt_sub.init());
      std::atomic<bool> received{false};
      SomeipTransportMessage captured;
      evt_sub.listen([&](const SomeipTransportMessage& value) {
        captured = value;
        received.store(true, std::memory_order_release);
      });

      Setter<int> fld_setter("someip://0x4105/1?groups=1&event=0x8002&field=1#udp", InitType::kWithoutInit);
      apply_someip_sd_props(fld_setter, "10.200.0.2", 31405, kInteropSdPort);
      REQUIRE(fld_setter.init());
      fld_setter.set(55);

      Getter<int> fld_getter("someip://0x4106/1?groups=1&event=0x8002&field=1#tcp", InitType::kWithoutInit);
      apply_someip_sd_props(fld_getter, "10.200.0.2", 0, kInteropSdPort);
      fld_getter.set_property("someip.sd.ttl", "3");
      REQUIRE(fld_getter.init());

      REQUIRE(common_test::wait_until([&] { return std::ifstream("/run/vlink_interop_p1_done").good(); }, 5s));

      int result = 0;
      REQUIRE(rpc_client.wait_for_connected(5s));
      REQUIRE(rpc_client.invoke(14, result, 3s));
      CHECK_EQ(result, 42);
      std::ofstream("/run/vlink_interop_p2_done").close();

      REQUIRE(evt_pub.wait_for_subscribers(5s));
      std::this_thread::sleep_for(50ms);
      SomeipTransportMessage outbound;
      outbound.state = 7u;
      outbound.limits = {100u, 200u};
      outbound.children.push_back(SomeipTransportChild{-12, "autosar-someip"});
      REQUIRE(evt_pub.publish(outbound));
      REQUIRE(common_test::wait_until([&] { return std::ifstream("/run/vlink_interop_p3_done").good(); }, 5s));

      REQUIRE(common_test::wait_until([&] { return received.load(std::memory_order_acquire); }, 5s));
      CHECK_EQ(captured.state, 9u);
      CHECK_EQ(captured.limits[0], 300u);
      CHECK_EQ(captured.limits[1], 400u);
      REQUIRE_EQ(captured.children.size(), 1u);
      CHECK_EQ(captured.children[0].delta, 34);
      CHECK_EQ(captured.children[0].label, "commonapi-vsomeip");
      std::ofstream("/run/vlink_interop_p4_done").close();

      REQUIRE(common_test::wait_until([&] { return std::ifstream("/run/vlink_interop_p5_init").good(); }, 5s));
      fld_setter.set(99);
      REQUIRE(common_test::wait_until([&] { return std::ifstream("/run/vlink_interop_p5_done").good(); }, 5s));

      REQUIRE(common_test::wait_until(
          [&] {
            auto v = fld_getter.get();
            return v.has_value() && *v == 66;
          },
          5s));
      std::ofstream("/run/vlink_interop_p6_init").close();
      REQUIRE(common_test::wait_until(
          [&] {
            auto v = fld_getter.get();
            return v.has_value() && *v == 111;
          },
          5s));
      std::ofstream("/run/vlink_interop_p6_done").close();

      return;
    }

    if (std::system("unshare -Urmn sh -c 'mount -t tmpfs tmpfs /run && mkdir -p /run/netns && ip netns add t' "
                    ">/dev/null 2>&1") != 0) {
      MESSAGE("[someip-vsomeip-interop] unshare -Urmn unavailable in this environment; skipping two-ECU interop test");
      return;
    }

    char exe_buf[PATH_MAX] = {};
    const ssize_t exe_len = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    REQUIRE_GT(exe_len, 0);
    exe_buf[exe_len] = '\0';
    const std::string exe_path(exe_buf);

    const std::string cmd =
        "unshare -Urmn sh -c '"
        "mount -t tmpfs tmpfs /run && "
        "mkdir -p /run/netns /run/vsomeip && "
        "ip netns add ns_vsomeip && "
        "ip netns add ns_someip && "
        "ip link add veth0 type veth peer name veth1 && "
        "ip link set veth0 netns ns_vsomeip && "
        "ip link set veth1 netns ns_someip && "
        "ip -n ns_vsomeip link set lo up && "
        "ip -n ns_vsomeip link set veth0 up && "
        "ip -n ns_vsomeip addr add 10.200.0.1/24 dev veth0 && "
        "ip -n ns_vsomeip route add 224.0.0.0/4 dev veth0 && "
        "ip -n ns_someip link set lo up && "
        "ip -n ns_someip link set veth1 up && "
        "ip -n ns_someip addr add 10.200.0.2/24 dev veth1 && "
        "ip -n ns_someip route add 224.0.0.0/4 dev veth1; "
        "VLINK_SOMEIP_INTEROP_ROLE=vsomeip VSOMEIP_BASE_PATH=/run/vsomeip/ "
        "ip netns exec ns_vsomeip \"" +
        exe_path +
        "\" -ts=someip-vsomeip-interop --no-intro --no-version & "
        "PID_V=$!; "
        "VLINK_SOMEIP_INTEROP_ROLE=someip "
        "ip netns exec ns_someip \"" +
        exe_path +
        "\" -ts=someip-vsomeip-interop --no-intro --no-version & "
        "PID_S=$!; "
        "wait $PID_V; RC_V=$?; "
        "wait $PID_S; RC_S=$?; "
        "test $RC_V -eq 0 -a $RC_S -eq 0'";

    const int status = std::system(cmd.c_str());
    REQUIRE_EQ(WIFEXITED(status), true);
    CHECK_EQ(WEXITSTATUS(status), 0);
  }
}

#endif  // VLINK_SUPPORT_VSOMEIP && __linux__

#endif  // VLINK_SUPPORT_SOMEIP

// NOLINTEND
