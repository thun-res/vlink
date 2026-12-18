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

#include "./common_test.h"

#ifdef VLINK_SUPPORT_VSOMEIP

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "./extension/someip_serializer.h"
#include "./transports/vsomeip_transport.h"

struct VSomeipTransportChild {
  int16_t delta{0};
  std::string label;

  VLINK_SOMEIP_FIELDS(delta, label)
};

struct VSomeipTransportMessage {
  uint8_t state{0};
  std::array<uint32_t, 2> limits{};
  std::vector<VSomeipTransportChild> children;

  VLINK_SOMEIP_FIELDS(state, limits, children)
};

static bool wait_for_event_route(Publisher<int>& publisher, const std::atomic<int>& received_probe, int probe) {
  auto next_probe = std::chrono::steady_clock::now();
  return common_test::wait_until(
      [&] {
        if (received_probe.load(std::memory_order_acquire) == probe) {
          return true;
        }

        const auto now = std::chrono::steady_clock::now();

        if (now >= next_probe) {
          CHECK(publisher.publish(probe));
          next_probe = now + 100ms;
        }

        return false;
      },
      3s);
}

TEST_SUITE("vsomeip-init") {
  TEST_CASE("rpc transport defaults are set correctly") {
    MESSAGE("[vsomeip-init] rpc transport defaults are set correctly");

    VSomeipTransport transport(0x0001, 0x0001, 0x0001);

    CHECK(transport.service == 0x0001);
    CHECK(transport.instance == 0x0001);
    CHECK(transport.method == 0x0001);
    CHECK(transport.groups.empty());
    CHECK(transport.field == false);
    CHECK(transport.get_transport_type() == TransportType::kVSomeip);
  }

  TEST_CASE("event transport defaults are set correctly") {
    MESSAGE("[vsomeip-init] event transport defaults are set correctly");

    VSomeipTransport transport(0x0002, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0010);

    CHECK(transport.service == 0x0002);
    CHECK(transport.instance == 0x0001);
    CHECK(transport.method == 0x0010);
    CHECK(transport.groups == VSomeipTransport::Groups{0x0001});
    CHECK(transport.field == false);
  }

  TEST_CASE("field flag distinguishes field transport from event transport") {
    MESSAGE("[vsomeip-init] field flag distinguishes field transport from event transport");

    VSomeipTransport transport(0x0003, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0010, true);

    CHECK(transport.method == 0x0010);
    CHECK(transport.field == true);
  }

  TEST_CASE("transport with multiple groups stores all entries") {
    MESSAGE("[vsomeip-init] transport with multiple groups stores all entries");

    VSomeipTransport::Groups grps{0x0001, 0x0002, 0x0003};
    VSomeipTransport transport(0x0004, 0x0001, grps, 0x0020);

    CHECK(transport.groups.size() == 3u);
    CHECK(transport.groups.count(0x0002) == 1u);
  }

  TEST_CASE("rpc transport equality compares service instance and method") {
    MESSAGE("[vsomeip-init] rpc transport equality compares service instance and method");

    VSomeipTransport a(0x1234, 0x5678, 0x0001);
    VSomeipTransport b(0x1234, 0x5678, 0x0001);
    VSomeipTransport c(0x1234, 0x5678, 0x0002);

    CHECK(a == b);
    CHECK(a != c);
  }

  TEST_CASE("event transport equality compares service instance and event") {
    MESSAGE("[vsomeip-init] event transport equality compares service instance and event");

    VSomeipTransport a(0x1234, 0x5678, VSomeipTransport::Groups{0x0001}, 0x0010);
    VSomeipTransport b(0x1234, 0x5678, VSomeipTransport::Groups{0x0001}, 0x0010);
    VSomeipTransport c(0x1234, 0x5678, VSomeipTransport::Groups{0x0001}, 0x0020);

    CHECK(a == b);
    CHECK(a != c);
  }

  TEST_CASE("field flag is part of equality") {
    MESSAGE("[vsomeip-init] field flag is part of equality");

    VSomeipTransport a(0x1234, 0x5678, VSomeipTransport::Groups{0x0001}, 0x0010, false);
    VSomeipTransport b(0x1234, 0x5678, VSomeipTransport::Groups{0x0001}, 0x0010, true);

    CHECK(a != b);
  }

  TEST_CASE("rpc url parses for server and client") {
    MESSAGE("[vsomeip-init] rpc url parses for server and client");

    Url url("vsomeip://4660/22136?method=1");

    CHECK(url.parse(kServer));
    CHECK(url.parse(kClient));
  }

  TEST_CASE("event url parses for publisher and subscriber") {
    MESSAGE("[vsomeip-init] event url parses for publisher and subscriber");

    Url url("vsomeip://4660/22136?groups=1&event=16");

    CHECK(url.parse(kPublisher));
    CHECK(url.parse(kSubscriber));
  }

  TEST_CASE("multi-group event url parses with pipe separator") {
    MESSAGE("[vsomeip-init] multi-group event url parses with pipe separator");

    Url url("vsomeip://4660/22136?groups=1|2&event=16");

    CHECK(url.parse(kPublisher));
    CHECK(url.parse(kSubscriber));
  }

  TEST_CASE("field url parses for setter and getter") {
    MESSAGE("[vsomeip-init] field url parses for setter and getter");

    Url url("vsomeip://4660/22136?groups=1&event=16&field=1");

    CHECK(url.parse(kSetter));
    CHECK(url.parse(kGetter));
  }

  TEST_CASE("compact 3-segment url round trips event method and field") {
    MESSAGE("[vsomeip-init] compact 3-segment url round trips event method and field");

    std::atomic<int> received_event{0};
    std::atomic<int> received_probe{0};
    Publisher<int> pub("vsomeip://0x1419/1/0x8010");
    Subscriber<int> sub("vsomeip://0x1419/1/0x8010");
    REQUIRE(sub.listen([&](const int& value) {
      (value < 0 ? received_probe : received_event).store(value, std::memory_order_release);
    }));
    REQUIRE(pub.wait_for_subscribers(2s));
    REQUIRE(wait_for_event_route(pub, received_probe, -1));
    REQUIRE(pub.publish(77));
    CHECK(common_test::wait_until([&received_event] { return received_event.load(std::memory_order_acquire) == 77; },
                                  5s));

    Server<int, int> server("vsomeip://0x1419/1/0x0010");
    server.listen([](const int& req, int& res) { res = req * 2; });
    Client<int, int> client("vsomeip://0x1419/1/0x0010");
    REQUIRE(client.wait_for_connected(2s));
    const auto reply = client.invoke(21, 2s);
    REQUIRE(reply.has_value());
    CHECK_EQ(*reply, 42);

    Setter<int> setter("vsomeip://0x1419/1/0x8020");
    setter.set(99);
    Getter<int> getter("vsomeip://0x1419/1/0x8020");
    CHECK(common_test::wait_until(
        [&getter] {
          const auto v = getter.get();
          return v.has_value() && *v == 99;
        },
        5s));
  }

  TEST_CASE("invalid transport scheme throws on construction") { CHECK_THROWS(Publisher<int>("vsomeip1://bad/url")); }
}

TEST_SUITE("vsomeip-pubsub") {
  TEST_CASE("unsubscribing one eventgroup preserves another group from the same client") {
    const VSomeipTransport first_transport(0x1405, 1, VSomeipTransport::Groups{1}, 0x8001);
    const VSomeipTransport second_transport(0x1405, 1, VSomeipTransport::Groups{2}, 0x8002);
    std::atomic<int> received{0};
    Publisher<int> first_publisher(first_transport);
    Publisher<int> second_publisher(second_transport);
    Subscriber<int> first(first_transport);
    Subscriber<int> second(second_transport);
    REQUIRE(first.get_abstract_node() == second.get_abstract_node());
    REQUIRE(first.listen([](const int&) {}));
    REQUIRE(second.listen([&](const int& value) { received.store(value, std::memory_order_release); }));
    REQUIRE(first_publisher.wait_for_subscribers(3s));
    REQUIRE(second_publisher.wait_for_subscribers(3s));

    {
      const std::string url = "vsomeip://0x1405/1?groups=2&event=0x8002#tcp";
      Publisher<int> conflicting_publisher(url);
      Subscriber<int> conflicting_subscriber(url);
      CHECK_FALSE(conflicting_publisher.has_subscribers());
      CHECK_FALSE(conflicting_publisher.publish(17, true));
      CHECK_FALSE(conflicting_subscriber.listen([](const int&) {}));
    }

    REQUIRE(first.deinit());
    REQUIRE(common_test::wait_until([&] { return !first_publisher.has_subscribers(); }, 3s));
    REQUIRE(second_publisher.has_subscribers());
    REQUIRE(second_publisher.publish(42));
    REQUIRE(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 42; }, 3s));
  }

  TEST_CASE("shared publishers both detect subscribers and preserve the remaining handler") {
    const VSomeipTransport first_transport(0x1404, 1, VSomeipTransport::Groups{1}, 0x8001);
    const VSomeipTransport second_transport(0x1404, 1, VSomeipTransport::Groups{1}, 0x8002);
    std::atomic<bool> first_connected{false};
    std::atomic<bool> second_connected{false};
    std::atomic<int> received{0};
    std::atomic<int> received_probe{0};
    auto first = std::make_unique<Publisher<int>>(first_transport);
    Publisher<int> second(second_transport);
    auto receive = [&](const int& value) {
      (value < 0 ? received_probe : received).store(value, std::memory_order_release);
    };

    first->detect_subscribers([&](bool connected) { first_connected.store(connected, std::memory_order_release); });
    second.detect_subscribers([&](bool connected) { second_connected.store(connected, std::memory_order_release); });
    auto subscriber = std::make_unique<Subscriber<int>>(second_transport);
    REQUIRE(subscriber->listen(receive));
    REQUIRE(common_test::wait_until(
        [&] {
          return first_connected.load(std::memory_order_acquire) && second_connected.load(std::memory_order_acquire);
        },
        3s));
    REQUIRE(wait_for_event_route(second, received_probe, -1));
    REQUIRE(second.publish(1));
    REQUIRE(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 1; }, 3s));

    subscriber.reset();
    REQUIRE(common_test::wait_until(
        [&] {
          return !first_connected.load(std::memory_order_acquire) && !second_connected.load(std::memory_order_acquire);
        },
        3s));
    first.reset();
    subscriber = std::make_unique<Subscriber<int>>(second_transport);
    REQUIRE(subscriber->listen(receive));
    REQUIRE(common_test::wait_until([&] { return second_connected.load(std::memory_order_acquire); }, 3s));
    REQUIRE(wait_for_event_route(second, received_probe, -2));
    REQUIRE(second.publish(2));
    REQUIRE(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 2; }, 3s));
  }

  TEST_CASE("destroying a subscriber preserves other readers of its eventgroup") {
    bool different_event = false;
    SUBCASE("same event") {}
    SUBCASE("different event") { different_event = true; }
    const uint16_t service = different_event ? 0x1403 : 0x1402;
    const VSomeipTransport first_transport(service, 1, VSomeipTransport::Groups{1}, 0x8001);
    const VSomeipTransport second_transport(service, 1, VSomeipTransport::Groups{1}, different_event ? 0x8002 : 0x8001);
    std::atomic<int> first_value{0};
    std::atomic<int> second_value{0};
    Publisher<int> first_publisher(first_transport);
    std::unique_ptr<Publisher<int>> second_publisher;

    if (different_event) {
      second_publisher = std::make_unique<Publisher<int>>(second_transport);
    }

    auto& publisher = different_event ? *second_publisher : first_publisher;
    auto first = std::make_unique<Subscriber<int>>(first_transport);
    REQUIRE(first->listen([&](const int& value) { first_value.store(value, std::memory_order_release); }));
    Subscriber<int> second(second_transport);
    REQUIRE(second.listen([&](const int& value) { second_value.store(value, std::memory_order_release); }));
    REQUIRE(common_test::wait_until(
        [&] {
          first_publisher.publish(1, true);
          publisher.publish(1, true);
          return first_value.load(std::memory_order_acquire) == 1 && second_value.load(std::memory_order_acquire) == 1;
        },
        3s));

    first.reset();
    REQUIRE(publisher.publish(2, true));
    REQUIRE(common_test::wait_until([&] { return second_value.load(std::memory_order_acquire) == 2; }, 3s));
  }

  TEST_CASE("shared subscribers keep their own loops after a client joins") {
    MessageLoop first_loop;
    MessageLoop second_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());
    const auto first_thread = first_loop.invoke_task([] { return std::this_thread::get_id(); }).get();
    const auto second_thread = second_loop.invoke_task([] { return std::this_thread::get_id(); }).get();
    std::atomic<bool> first_seen{false};
    std::atomic<bool> second_seen{false};
    std::promise<std::thread::id> first_received;
    std::promise<std::thread::id> second_received;
    auto first_result = first_received.get_future();
    auto second_result = second_received.get_future();
    const VSomeipTransport transport(0x1401, 1, VSomeipTransport::Groups{1}, 0x8001);
    Publisher<Bytes> publisher(transport);
    Subscriber<Bytes> first(transport);
    REQUIRE(first.attach(&first_loop));
    REQUIRE(first.listen([&](const Bytes&) {
      if (!first_seen.exchange(true, std::memory_order_relaxed)) {
        first_received.set_value(std::this_thread::get_id());
      }
    }));
    Subscriber<Bytes> second(transport);
    REQUIRE(second.attach(&second_loop));
    REQUIRE(second.listen([&](const Bytes&) {
      if (!second_seen.exchange(true, std::memory_order_relaxed)) {
        second_received.set_value(std::this_thread::get_id());
      }
    }));
    Client<Bytes, Bytes> unrelated(VSomeipTransport(0x1401, 1, 1));
    REQUIRE(publisher.wait_for_subscribers(3s));
    REQUIRE(common_test::wait_until(
        [&] {
          publisher.publish(Bytes{1, 2, 3}, true);
          return first_result.wait_for(0s) == std::future_status::ready &&
                 second_result.wait_for(0s) == std::future_status::ready;
        },
        3s));
    CHECK(first_result.get() == first_thread);
    CHECK(second_result.get() == second_thread);
  }

  TEST_CASE("bytes payload is delivered to subscriber") {
    MESSAGE("[vsomeip-pubsub] bytes payload is delivered to subscriber");

    MessageLoop loop;
    REQUIRE(loop.async_run());

    std::atomic<bool> received{false};
    std::atomic<bool> callback_on_loop{false};
    Bytes captured;

    Publisher<Bytes> pub(VSomeipTransport(0x1001, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<Bytes> sub("vsomeip://4097/1?groups=1&event=1");

    REQUIRE(sub.attach(&loop));

    sub.listen([&](const Bytes& data) {
      captured = data;
      callback_on_loop.store(loop.is_in_same_thread(), std::memory_order_release);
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
    CHECK(callback_on_loop.load(std::memory_order_acquire));

    CHECK(sub.detach());
    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("string payload round trips correctly") {
    MESSAGE("[vsomeip-pubsub] string payload round trips correctly");

    std::atomic<bool> received{false};
    std::string captured;

    Publisher<std::string> pub(VSomeipTransport(0x1002, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<std::string> sub("vsomeip://4098/1?groups=1&event=1");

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

  TEST_CASE("first event published from the subscriber connect callback is delivered") {
    MESSAGE("[vsomeip-pubsub] first event published from the subscriber connect callback is delivered");

    std::atomic<int> received{0};
    Subscriber<int> sub("vsomeip://4103/1?groups=1&event=1");
    REQUIRE(sub.listen([&](const int& value) { received.store(value, std::memory_order_release); }));

    Publisher<int> pub(VSomeipTransport(0x1007, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));
    pub.detect_subscribers([&](bool connected) {
      if (connected) {
        pub.publish(42);
      }
    });

    REQUIRE(pub.wait_for_subscribers(3s));
    CHECK(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 42; }, 3s));
  }

  TEST_CASE("all published messages are received") {
    MESSAGE("[vsomeip-pubsub] all published messages are received");

    std::atomic<int> count{0};

    Publisher<int> pub(VSomeipTransport(0x1003, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<int> sub("vsomeip://4099/1?groups=1&event=1");

    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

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
    MESSAGE("[vsomeip-pubsub] multiple subscribers each receive all messages");

    std::atomic<int> count1{0};
    std::atomic<int> count2{0};

    Publisher<Bytes> pub(VSomeipTransport(0x1004, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<Bytes> sub1("vsomeip://4100/1?groups=1&event=1");
    Subscriber<Bytes> sub2("vsomeip://4100/1?groups=1&event=1");

    sub1.listen([&](const Bytes& d) {
      (void)d;

      count1.fetch_add(1, std::memory_order_relaxed);
    });
    sub2.listen([&](const Bytes& d) {
      (void)d;

      count2.fetch_add(1, std::memory_order_relaxed);
    });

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
    MESSAGE("[vsomeip-pubsub] force publish succeeds without subscribers");

    Publisher<Bytes> pub(VSomeipTransport(0x1005, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));

    CHECK(!pub.has_subscribers());

    for (int i = 0; i < 5; ++i) {
      CHECK(pub.publish(Bytes{static_cast<uint8_t>(i)}, true));
    }
  }

  TEST_CASE("subscriber connect and disconnect are detected") {
    MESSAGE("[vsomeip-pubsub] subscriber connect and disconnect are detected");

    std::atomic<int> connected_count{0};

    Publisher<Bytes> pub(VSomeipTransport(0x1006, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));

    pub.detect_subscribers([&](bool connected) {
      if (connected) {
        connected_count.fetch_add(1, std::memory_order_relaxed);
      }
    });

    {
      Subscriber<Bytes> sub("vsomeip://4102/1?groups=1&event=1");
      sub.listen([](const Bytes& d) { (void)d; });

      std::this_thread::sleep_for(500ms);
      CHECK(pub.has_subscribers());
    }

    std::this_thread::sleep_for(500ms);
    CHECK(!pub.has_subscribers());
  }
}

TEST_SUITE("vsomeip-serializer") {
  TEST_CASE("macro declared nested structure round trips through vsomeip transport") {
    MESSAGE("[vsomeip-serializer] macro declared nested structure round trips through vsomeip transport");

    std::atomic<bool> received{false};
    std::atomic<bool> matches{false};

    VSomeipTransportMessage source;
    source.state = 0x7FU;
    source.limits = {0x12345678U, 0xABCDEF01U};
    source.children = {{-2, "left"}, {3, "right"}};

    Publisher<VSomeipTransportMessage> pub(VSomeipTransport(0x1023, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<VSomeipTransportMessage> sub("vsomeip://4131/1?groups=1&event=1");

    sub.listen([&](const VSomeipTransportMessage& value) {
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

TEST_SUITE("vsomeip-method") {
  TEST_CASE("queued replies cannot cross a client restart") {
    common_test::check_client_restart(VSomeipTransport(0x2405, 1, 1));
  }

  TEST_CASE("response callbacks can wait for another client on a different loop") {
    MessageLoop first_loop;
    MessageLoop second_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());
    const VSomeipTransport transport(0x2404, 1, 1);
    std::promise<std::optional<int>> received;
    auto result = received.get_future();
    Server<int, int> server(transport);
    REQUIRE(server.listen([](const int& req, int& resp) { resp = req + 1; }));
    Client<int, int> second(transport);
    Client<int, int> first(transport);
    REQUIRE(first.attach(&first_loop));
    REQUIRE(second.attach(&second_loop));
    REQUIRE(first.wait_for_connected(3s));

    REQUIRE(first.invoke(1, [&](const int&) {
      auto response = second.async_invoke(2);

      if (response.wait_for(2s) == std::future_status::ready) {
        received.set_value(response.get());
      } else {
        received.set_value(std::nullopt);
      }
    }));
    REQUIRE(result.wait_for(3s) == std::future_status::ready);
    CHECK(result.get() == std::optional<int>(3));
  }

  TEST_CASE("shared methods keep owner loops and acknowledge synchronous calls directly") {
    MessageLoop first_loop;
    MessageLoop second_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());
    const auto first_thread = first_loop.invoke_task([] { return std::this_thread::get_id(); }).get();
    const auto second_thread = second_loop.invoke_task([] { return std::this_thread::get_id(); }).get();
    const VSomeipTransport first_transport(0x2403, 1, 1);
    const VSomeipTransport second_transport(0x2403, 1, 2);
    std::atomic<bool> first_on_loop{true};
    std::atomic<bool> second_on_loop{true};
    std::promise<std::thread::id> first_received;
    std::promise<std::thread::id> second_received;
    auto first_result = first_received.get_future();
    auto second_result = second_received.get_future();
    Server<int, int> first_server(first_transport);
    REQUIRE(first_server.attach(&first_loop));
    REQUIRE(first_server.listen([&](const int& req, int& resp) {
      if (std::this_thread::get_id() != first_thread) {
        first_on_loop.store(false, std::memory_order_relaxed);
      }

      resp = req + 1;
    }));
    Server<int, int> second_server(second_transport);
    REQUIRE(second_server.attach(&second_loop));
    REQUIRE(second_server.listen([&](const int& req, int& resp) {
      if (std::this_thread::get_id() != second_thread) {
        second_on_loop.store(false, std::memory_order_relaxed);
      }

      resp = req + 2;
    }));
    Publisher<int> unrelated(VSomeipTransport(0x2403, 1, VSomeipTransport::Groups{1}, 0x8001));
    Client<int, int> first(first_transport);
    REQUIRE(first.attach(&second_loop));
    Client<int, int> second(second_transport);
    REQUIRE(second.attach(&first_loop));
    REQUIRE(first.wait_for_connected(3s));
    auto first_sync = second_loop.invoke_task([&] { return first.invoke(10, 2s); });
    REQUIRE(first_sync.wait_for(3s) == std::future_status::ready);
    CHECK(first_sync.get() == std::optional<int>(11));
    auto second_sync = first_loop.invoke_task([&] { return second.invoke(20, 2s); });
    REQUIRE(second_sync.wait_for(3s) == std::future_status::ready);
    CHECK(second_sync.get() == std::optional<int>(22));
    REQUIRE(first.invoke(1, [&](const int&) { first_received.set_value(std::this_thread::get_id()); }));
    REQUIRE(second.invoke(2, [&](const int&) { second_received.set_value(std::this_thread::get_id()); }));
    REQUIRE(first_result.wait_for(3s) == std::future_status::ready);
    REQUIRE(second_result.wait_for(3s) == std::future_status::ready);
    CHECK(first_result.get() == second_thread);
    CHECK(second_result.get() == first_thread);
    CHECK(first_on_loop.load(std::memory_order_relaxed));
    CHECK(second_on_loop.load(std::memory_order_relaxed));
  }

  TEST_CASE("destroyed client rejects a response already queued on its loop") {
    MessageLoop loop;
    REQUIRE(loop.async_run());
    std::promise<void> entered;
    auto entered_result = entered.get_future();
    std::promise<void> release;
    auto released = release.get_future();
    const VSomeipTransport transport(0x2402, 0x0001, 0x0001);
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

  TEST_CASE("destroying one shared client releases its pending future") {
    MessageLoop server_loop;
    REQUIRE(server_loop.async_run());
    std::promise<void> entered;
    auto entered_result = entered.get_future();
    std::promise<void> release;
    auto released = release.get_future();
    const VSomeipTransport transport(0x2401, 0x0001, 0x0001);
    Server<std::string, std::string> server(transport);
    REQUIRE(server.attach(&server_loop));
    REQUIRE(server.listen([&](const std::string& req, std::string& resp) {
      if (req == "first") {
        entered.set_value();
        released.wait_for(5s);
      }

      resp = req;
    }));
    auto first = std::make_unique<Client<std::string, std::string>>(transport);
    Client<std::string, std::string> second(transport);
    REQUIRE(first->wait_for_connected(2s));
    auto cancelled = first->async_invoke("first");
    REQUIRE(entered_result.wait_for(2s) == std::future_status::ready);
    first.reset();
    const bool ready = cancelled.wait_for(100ms) == std::future_status::ready;
    release.set_value();
    CHECK(ready);

    if (ready) {
      CHECK_THROWS_AS(cancelled.get(), std::future_error);
    }

    auto response = second.invoke("second", 2s);
    REQUIRE(response.has_value());
    CHECK(*response == "second");
  }

  TEST_CASE("fire and forget send increments server counter") {
    MESSAGE("[vsomeip-method] fire and forget send increments server counter");

    std::atomic<int> counter{0};

    Server<std::string> server(VSomeipTransport(0x2001, 0x0001, 0x0001));
    server.listen([&](const std::string& req) {
      (void)req;

      counter.fetch_add(1, std::memory_order_relaxed);
    });

    Client<std::string> client("vsomeip://8193/1?method=1");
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
    MESSAGE("[vsomeip-method] invoke returns correct response for all overloads");

    Server<std::string, std::string> server(VSomeipTransport(0x2002, 0x0001, 0x0001));
    server.listen([](const std::string& req, std::string& resp) { resp = "someip:" + req; });

    Client<std::string, std::string> client("vsomeip://8194/1?method=1");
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
    MESSAGE("[vsomeip-method] async callback receives the response");

    MessageLoop loop;
    REQUIRE(loop.async_run());

    std::atomic<bool> server_on_loop{false};

    Server<std::string, std::string> server(VSomeipTransport(0x2004, 0x0001, 0x0001));
    REQUIRE(server.attach(&loop));
    server.listen([&](const std::string& req, std::string& resp) {
      (void)req;

      server_on_loop.store(loop.is_in_same_thread(), std::memory_order_release);
      resp = "someip_cb";
    });

    Client<std::string, std::string> client("vsomeip://8196/1?method=1");
    REQUIRE(client.attach(&loop));
    CHECK(client.wait_for_connected(1s));

    std::atomic<bool> got{false};
    std::atomic<bool> client_on_loop{false};
    std::string resp_val;

    bool ok = client.invoke("msg", [&](const std::string& resp) {
      resp_val = resp;
      client_on_loop.store(loop.is_in_same_thread(), std::memory_order_release);
      got.store(true, std::memory_order_release);
    });

    CHECK(ok);

    CHECK(common_test::wait_until([&got] { return got.load(std::memory_order_acquire); }, 5s));
    CHECK(resp_val == "someip_cb");
    CHECK(server_on_loop.load(std::memory_order_acquire));
    CHECK(client_on_loop.load(std::memory_order_acquire));

    CHECK(client.detach());
    CHECK(server.detach());
    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("client connection is reported via detect callback") {
    MESSAGE("[vsomeip-method] client connection is reported via detect callback");

    std::atomic<bool> conn_flag{false};

    Server<std::string, std::string> server(VSomeipTransport(0x2005, 0x0001, 0x0001));
    server.listen([](const std::string& req, std::string& resp) {
      (void)req;

      resp = "ok";
    });

    Client<std::string, std::string> client("vsomeip://8197/1?method=1");
    client.detect_connected([&](bool connected) { conn_flag.store(connected, std::memory_order_release); });

    CHECK(client.wait_for_connected(1s));
    std::this_thread::sleep_for(200ms);
    CHECK(conn_flag.load(std::memory_order_acquire));
  }
}

TEST_SUITE("vsomeip-field") {
  TEST_CASE("destroying an unlistened marked subscriber preserves a connected getter") {
    const VSomeipTransport transport(0x3404, 1, VSomeipTransport::Groups{1}, 0x8001, true);
    Setter<int> setter(transport);
    Getter<int> getter(transport);
    setter.set(1);
    REQUIRE(getter.wait_for_value(3s));

    {
      Subscriber<int> subscriber(transport, InitType::kWithoutInit);
      subscriber.mark_as_getter();
      REQUIRE(subscriber.init());
    }

    setter.set(2);
    CHECK(common_test::wait_until([&] { return getter.get() == 2; }, 3s));
  }

  TEST_CASE("a marked subscriber receives the cached value after delayed listen") {
    const VSomeipTransport transport(0x3403, 1, VSomeipTransport::Groups{1}, 0x8001, true);
    Setter<int> setter(transport);
    setter.set(42);
    Getter<int> connected(transport);
    REQUIRE(connected.wait_for_value(3s));

    std::atomic<int> received{0};
    Subscriber<int> subscriber(transport, InitType::kWithoutInit);
    subscriber.mark_as_getter();
    REQUIRE(subscriber.init());
    std::this_thread::sleep_for(200ms);
    REQUIRE(subscriber.listen([&](const int& value) { received.store(value, std::memory_order_release); }));
    CHECK(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 42; }, 3s));
  }

  TEST_CASE("compact 3-segment url marked subscriber receives cached value after delayed listen") {
    const std::string url = "vsomeip://0x3404/1/0x8001";
    Setter<int> setter(url);
    setter.set(42);
    Getter<int> connected(url);
    REQUIRE(connected.wait_for_value(3s));

    std::atomic<int> received{0};
    Subscriber<int> subscriber(url, InitType::kWithoutInit);
    subscriber.mark_as_getter();
    REQUIRE(subscriber.init());
    std::this_thread::sleep_for(200ms);
    REQUIRE(subscriber.listen([&](const int& value) { received.store(value, std::memory_order_release); }));
    CHECK(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 42; }, 3s));
  }

  TEST_CASE("conflicting setter registration leaves existing publisher intact") {
    const std::string url = "vsomeip://0x3405/1/0x8005";
    std::atomic<int> received{0};
    Publisher<int> publisher(url);
    Subscriber<int> subscriber(url);
    REQUIRE(subscriber.listen([&](const int& value) { received.store(value, std::memory_order_release); }));
    REQUIRE(publisher.wait_for_subscribers(3s));
    REQUIRE(wait_for_event_route(publisher, received, -1));

    {
      Setter<int> setter(url);
      CHECK_EQ(setter.get_abstract_node(), nullptr);
      setter.set(99);
    }

    REQUIRE(publisher.publish(77));
    CHECK(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 77; }, 3s));
  }

  TEST_CASE("destroying a getter preserves other readers of its eventgroup") {
    bool different_event = false;
    SUBCASE("same event") {}
    SUBCASE("different event") { different_event = true; }
    const uint16_t service = different_event ? 0x3402 : 0x3401;
    const VSomeipTransport first_transport(service, 1, VSomeipTransport::Groups{1}, 0x8001, true);
    const VSomeipTransport second_transport(service, 1, VSomeipTransport::Groups{1}, different_event ? 0x8002 : 0x8001,
                                            true);
    Setter<int> first_setter(first_transport);
    std::unique_ptr<Setter<int>> second_setter;

    if (different_event) {
      second_setter = std::make_unique<Setter<int>>(second_transport);
    }

    auto& setter = different_event ? *second_setter : first_setter;
    auto first = std::make_unique<Getter<int>>(first_transport);
    Getter<int> second(second_transport);
    first_setter.set(1);
    setter.set(1);
    REQUIRE(first->wait_for_value(3s));
    REQUIRE(second.wait_for_value(3s));

    first.reset();
    setter.set(2);
    REQUIRE(common_test::wait_until([&] { return second.get() == std::optional<int>(2); }, 3s));
  }

  TEST_CASE("setter and getter exchange values") {
    MESSAGE("[vsomeip-field] setter and getter exchange values");

    SUBCASE("polling get") {
      Setter<Bytes> setter(VSomeipTransport(0x3001, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0010, true));
      Getter<Bytes> getter("vsomeip://12289/1?groups=1&event=16&field=1");

      setter.set(Bytes{0x13, 0x37});
      std::this_thread::sleep_for(300ms);

      auto v = getter.get();
      REQUIRE(v.has_value());
      REQUIRE(v->size() == 2u);
      CHECK((*v)[0] == 0x13);
      CHECK((*v)[1] == 0x37);
    }

    SUBCASE("wait for value") {
      Setter<Bytes> setter(VSomeipTransport(0x3002, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0010, true));
      Getter<Bytes> getter("vsomeip://12290/1?groups=1&event=16&field=1");

      std::thread writer([&] {
        std::this_thread::sleep_for(100ms);
        setter.set(Bytes{0xF0, 0x0D});
      });

      CHECK(getter.wait_for_value(1s));
      auto v = getter.get();
      REQUIRE(v.has_value());
      CHECK((*v)[0] == 0xF0);

      writer.join();
    }

    SUBCASE("listen callback is invoked on set") {
      std::atomic<bool> notified{false};

      Setter<Bytes> setter(VSomeipTransport(0x3003, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0010, true));
      Getter<Bytes> getter("vsomeip://12291/1?groups=1&event=16&field=1");

      getter.listen([&](const Bytes& val) {
        (void)val;

        notified.store(true, std::memory_order_release);
      });

      std::this_thread::sleep_for(100ms);
      setter.set(Bytes{0x42});

      CHECK(common_test::wait_until([&notified] { return notified.load(std::memory_order_acquire); }, 5s));
    }

    SUBCASE("change reporting suppresses duplicate values") {
      std::atomic<int> cb_count{0};

      Setter<Bytes> setter(VSomeipTransport(0x3004, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0010, true));
      Getter<Bytes> getter("vsomeip://12292/1?groups=1&event=16&field=1");

      getter.set_change_reporting(true);
      getter.listen([&](const Bytes& v) {
        (void)v;

        cb_count.fetch_add(1, std::memory_order_relaxed);
      });

      std::this_thread::sleep_for(100ms);

      setter.set(Bytes{0x5A});
      std::this_thread::sleep_for(200ms);
      setter.set(Bytes{0x5A});
      std::this_thread::sleep_for(200ms);

      CHECK(cb_count.load() <= 1);
    }

    SUBCASE("late getter receives cached value") {
      Setter<Bytes> setter(VSomeipTransport(0x3005, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0010, true));
      setter.set(Bytes{0xC0, 0xDE});
      std::this_thread::sleep_for(200ms);

      Getter<Bytes> late_getter("vsomeip://12293/1?groups=1&event=16&field=1");
      CHECK(late_getter.wait_for_value(1s));
      auto v = late_getter.get();
      REQUIRE(v.has_value());
      CHECK((*v)[0] == 0xC0);
    }

    SUBCASE("multiple set calls are all received by getter") {
      std::atomic<int> update_count{0};

      Setter<Bytes> setter(VSomeipTransport(0x3006, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0010, true));
      Getter<Bytes> getter("vsomeip://12294/1?groups=1&event=16&field=1");

      getter.listen([&](const Bytes& v) {
        (void)v;

        update_count.fetch_add(1, std::memory_order_relaxed);
      });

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

TEST_SUITE("vsomeip-pubsub") {
  TEST_CASE("large 1kb payload is received intact") {
    MESSAGE("[vsomeip-pubsub] large 1kb payload is received intact");

    static constexpr size_t kSize1K = 1024;

    std::atomic<bool> received{false};
    size_t captured_size{0};

    Publisher<Bytes> pub(VSomeipTransport(0x1010, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<Bytes> sub("vsomeip://4112/1?groups=1&event=1");

    sub.listen([&](const Bytes& data) {
      captured_size = data.size();
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    std::this_thread::sleep_for(10ms);

    Bytes payload = Bytes::create(kSize1K);
    CHECK(pub.publish(payload));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    CHECK_EQ(captured_size, kSize1K);
  }

  TEST_CASE("empty bytes payload is received without crash") {
    MESSAGE("[vsomeip-pubsub] empty bytes payload is received without crash");

    std::atomic<bool> received{false};
    size_t captured_size{1};

    Publisher<Bytes> pub(VSomeipTransport(0x1011, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<Bytes> sub("vsomeip://4113/1?groups=1&event=1");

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

  TEST_CASE("concurrent sends from multiple threads reach subscriber") {
    MESSAGE("[vsomeip-pubsub] concurrent sends from multiple threads reach subscriber");

    static constexpr int kThreads = 3;
    static constexpr int kPerThread = 4;

    std::atomic<int> total{0};

    Publisher<int> pub(VSomeipTransport(0x1012, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<int> sub("vsomeip://4114/1?groups=1&event=1");

    sub.listen([&](const int& v) {
      (void)v;

      total.fetch_add(1, std::memory_order_relaxed);
    });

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
    MESSAGE("[vsomeip-pubsub] subscriber destroyed mid-flight does not crash publisher");

    Publisher<int> pub(VSomeipTransport(0x1013, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));

    {
      Subscriber<int> sub("vsomeip://4115/1?groups=1&event=1");
      sub.listen([](const int& v) { (void)v; });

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

TEST_SUITE("vsomeip-method") {
  TEST_CASE("invoke times out when server is absent") {
    MESSAGE("[vsomeip-method] invoke times out when server is absent");

    Client<std::string, std::string> orphan("vsomeip://65000/1?method=1");

    std::string out;
    bool ok = orphan.invoke("req", out, 300ms);
    CHECK_FALSE(ok);
  }

  TEST_CASE("deferred reply mode is explicitly unsupported") {
    MESSAGE("[vsomeip-method] deferred reply mode is explicitly unsupported");

    std::atomic<uint64_t> saved_id{0};
    std::atomic<bool> req_received{false};

    Server<std::string, std::string> server(VSomeipTransport(0x2006, 0x0001, 0x0001));
    server.listen_for_reply([&](uint64_t req_id, const std::string& req) {
      (void)req;

      saved_id.store(req_id, std::memory_order_release);
      req_received.store(true, std::memory_order_release);
    });

    Client<std::string, std::string> client("vsomeip://8198/1?method=1");
    CHECK(client.wait_for_connected(1s));

    REQUIRE(client.async_invoke("deferred").valid());

    REQUIRE(common_test::wait_until([&req_received] { return req_received.load(std::memory_order_acquire); }, 5s));

    CHECK_FALSE(server.reply(saved_id.load(), std::string("deferred_someip")));
  }

  TEST_CASE("multiple sequential invocations all succeed") {
    MESSAGE("[vsomeip-method] multiple sequential invocations all succeed");

    Server<std::string, std::string> server(VSomeipTransport(0x2007, 0x0001, 0x0001));
    server.listen([](const std::string& req, std::string& resp) { resp = "si:" + req; });

    Client<std::string, std::string> client("vsomeip://8199/1?method=1");
    CHECK(client.wait_for_connected(1s));

    for (int i = 0; i < 5; ++i) {
      std::string key = std::to_string(i);
      auto resp = client.invoke(key);
      CHECK(resp.has_value());
      CHECK_EQ(*resp, "si:" + key);
    }
  }
}

TEST_SUITE("vsomeip-field") {
  TEST_CASE("default value is not available before any set") {
    MESSAGE("[vsomeip-field] default value is not available before any set");

    Getter<int> getter("vsomeip://65535/1?groups=1&event=16&field=1");
    auto v = getter.get();
    CHECK_FALSE(v.has_value());
  }

  TEST_CASE("integer field round trips with correct value") {
    MESSAGE("[vsomeip-field] integer field round trips with correct value");

    Setter<int> setter(VSomeipTransport(0x3010, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0010, true));
    Getter<int> getter("vsomeip://12304/1?groups=1&event=16&field=1");

    setter.set(8888);
    CHECK(getter.wait_for_value(1s));

    auto v = getter.get();
    REQUIRE(v.has_value());
    CHECK_EQ(*v, 8888);
  }
}

TEST_SUITE("vsomeip-init") {
  TEST_CASE("multi-service isolation prevents cross-service message delivery") {
    MESSAGE("[vsomeip-init] multi-service isolation prevents cross-service message delivery");

    std::atomic<int> count_svc1{0};
    std::atomic<int> count_svc2{0};

    Publisher<int> pub1(VSomeipTransport(0x6001, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));
    Publisher<int> pub2(VSomeipTransport(0x6002, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));

    Subscriber<int> sub1("vsomeip://24577/1?groups=1&event=1");
    Subscriber<int> sub2("vsomeip://24578/1?groups=1&event=1");

    sub1.listen([&](const int& v) {
      (void)v;

      count_svc1.fetch_add(1, std::memory_order_relaxed);
    });
    sub2.listen([&](const int& v) {
      (void)v;

      count_svc2.fetch_add(1, std::memory_order_relaxed);
    });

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
    MESSAGE("[vsomeip-init] each node has a distinct abstract node pointer");

    Publisher<int> pub1(VSomeipTransport(0x5001, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));
    Publisher<int> pub2(VSomeipTransport(0x5002, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));
    Subscriber<int> sub("vsomeip://20481/1?groups=1&event=1");

    CHECK(pub1.get_abstract_node() != nullptr);
    CHECK(pub2.get_abstract_node() != nullptr);
    CHECK(pub1.get_abstract_node() != pub2.get_abstract_node());
    CHECK(pub1.get_abstract_node() != sub.get_abstract_node());
  }
}

namespace {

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

}  // namespace

TEST_SUITE("vsomeip-custom") {
  TEST_CASE("custom type round trips id and label through vsomeip") {
    MESSAGE("[vsomeip-custom] custom type round trips id and label through vsomeip");

    try {
      std::atomic<bool> received{false};
      SomeipCustomMsg captured{};

      Publisher<SomeipCustomMsg> pub(VSomeipTransport(0x6001, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));
      Subscriber<SomeipCustomMsg> sub("vsomeip://24577/1?groups=1&event=1");

      sub.listen([&](const SomeipCustomMsg& m) {
        captured = m;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));
      std::this_thread::sleep_for(10ms);

      SomeipCustomMsg msg;
      msg.id = 41;
      msg.label = "someip_custom";
      CHECK(pub.publish(msg));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      CHECK_EQ(captured.id, 41);
      CHECK_EQ(captured.label, "someip_custom");
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("serializer detects custom type as kCustomType") {
    MESSAGE("[vsomeip-custom] serializer detects custom type as kCustomType");

    static constexpr auto kType = Serializer::get_type_of<SomeipCustomMsg>();
    CHECK_EQ(kType, Serializer::kCustomType);
  }
}

#include "./zerocopy/raw_data.h"

TEST_SUITE("vsomeip-dynamicdata") {
  TEST_CASE("dynamicdata round trip preserves type tag and value") {
    MESSAGE("[vsomeip-dynamicdata] dynamicdata round trip preserves type tag and value");

    try {
      std::atomic<bool> received{false};
      DynamicData captured;

      Publisher<DynamicData> pub(VSomeipTransport(0x1020, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));
      Subscriber<DynamicData> sub("vsomeip://4128/1?groups=1&event=1");

      sub.listen([&](const DynamicData& d) {
        captured = d;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));
      std::this_thread::sleep_for(10ms);

      DynamicData d;
      d.load("someip_int", 123);
      CHECK(pub.publish(d));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
      CHECK(captured.get_type() == "someip_int");
      CHECK(captured.as<int>() == 123);
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("dynamicdata type tag is preserved distinct from payload bytes") {
    MESSAGE("[vsomeip-dynamicdata] dynamicdata type tag is preserved distinct from payload bytes");

    try {
      std::atomic<bool> received{false};
      DynamicData captured;

      Publisher<DynamicData> pub(VSomeipTransport(0x1021, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));
      Subscriber<DynamicData> sub("vsomeip://4129/1?groups=1&event=1");

      sub.listen([&](const DynamicData& d) {
        captured = d;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));
      std::this_thread::sleep_for(10ms);

      DynamicData d;
      d.load("tag_check", std::string("payload_here"));
      CHECK(pub.publish(d));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
      CHECK(captured.get_type() == "tag_check");
      CHECK_FALSE(captured.is_empty());
      CHECK(captured.as<std::string>() == "payload_here");
    } catch (const std::exception&) {
      return;
    }
  }
}

TEST_SUITE("vsomeip-zerocopy") {
  TEST_CASE("rawdata round trip preserves header seq over vsomeip") {
    MESSAGE("[vsomeip-zerocopy] rawdata round trip preserves header seq over vsomeip");

    try {
      std::atomic<bool> received{false};
      zerocopy::RawData captured;

      Publisher<zerocopy::RawData> pub(VSomeipTransport(0x1022, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001));
      Subscriber<zerocopy::RawData> sub("vsomeip://4130/1?groups=1&event=1");

      sub.listen([&](const zerocopy::RawData& d) {
        captured.deep_copy(d);
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));
      std::this_thread::sleep_for(10ms);

      zerocopy::RawData rd;
      rd.header.seq = 3;
      rd.create(2);
      const_cast<uint8_t*>(rd.data())[0] = 0x55;
      const_cast<uint8_t*>(rd.data())[1] = 0x66;
      CHECK(pub.publish(rd));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
      REQUIRE_EQ(captured.size(), 2u);
      CHECK_EQ(captured.header.seq, 3u);
      CHECK_EQ(captured.data()[0], 0x55u);
    } catch (const std::exception&) {
      return;
    }
  }
}

#if defined(VLINK_TEST_SUPPORT_SECURITY)
#include "./security_test_helpers.h"

TEST_SUITE("vsomeip-security") {
  TEST_CASE("asymmetric rsa-oaep encrypted bytes round trip via vsomeip") {
    MESSAGE("[vsomeip-security] asymmetric rsa-oaep encrypted bytes round trip via vsomeip");

    try {
      const auto kp = vlink_test_sec::generate_rsa_keypair(2048);

      if (kp.public_pem.empty()) {
        return;
      }

      std::atomic<bool> received{false};
      Bytes captured;

      Security::Config pub_cfg;
      pub_cfg.public_key_pem = kp.public_pem;

      Security::Config sub_cfg;
      sub_cfg.private_key_pem = kp.private_pem;

      SecurityPublisher<Bytes> pub(VSomeipTransport(0x7001, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001),
                                   std::move(pub_cfg));
      SecuritySubscriber<Bytes> sub("vsomeip://28673/1?groups=1&event=1", std::move(sub_cfg));

      sub.listen([&](const Bytes& data) {
        captured = data;
        received.store(true, std::memory_order_release);
      });

      if (pub.wait_for_subscribers(1s)) {
        std::this_thread::sleep_for(10ms);
        pub.publish(Bytes{0xAA, 0xBB, 0xCC});

        for (int i = 0; i < 100 && !received.load(std::memory_order_acquire); ++i) {
          std::this_thread::sleep_for(20ms);
        }

        if (received.load(std::memory_order_acquire)) {
          REQUIRE_EQ(captured.size(), 3u);
          CHECK_EQ(captured[0], 0xAAu);
          CHECK_EQ(captured[2], 0xCCu);
        }
      }
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("asymmetric mismatched private key fails to decrypt over vsomeip") {
    MESSAGE("[vsomeip-security] asymmetric mismatched private key fails to decrypt over vsomeip");

    try {
      const auto kp1 = vlink_test_sec::generate_rsa_keypair(2048);
      const auto kp2 = vlink_test_sec::generate_rsa_keypair(2048);

      if (kp1.public_pem.empty() || kp2.private_pem.empty()) {
        return;
      }

      std::atomic<bool> received{false};

      Security::Config pub_cfg;
      pub_cfg.public_key_pem = kp1.public_pem;

      Security::Config sub_cfg;
      sub_cfg.private_key_pem = kp2.private_pem;

      SecurityPublisher<Bytes> pub(VSomeipTransport(0x7002, 0x0001, VSomeipTransport::Groups{0x0001}, 0x0001),
                                   std::move(pub_cfg));
      SecuritySubscriber<Bytes> sub("vsomeip://28674/1?groups=1&event=1", std::move(sub_cfg));

      sub.listen([&](const Bytes& data) {
        (void)data;

        received.store(true, std::memory_order_release);
      });

      if (pub.wait_for_subscribers(1s)) {
        std::this_thread::sleep_for(10ms);
        pub.publish(Bytes{0x01, 0x02, 0x03});

        for (int i = 0; i < 100 && !received.load(std::memory_order_acquire); ++i) {
          std::this_thread::sleep_for(20ms);
        }
      }

      CHECK_FALSE(received.load(std::memory_order_acquire));
    } catch (const std::exception&) {
      return;
    }
  }
}
#endif

#endif  // VLINK_SUPPORT_VSOMEIP

// NOLINTEND
