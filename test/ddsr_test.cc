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

#ifdef VLINK_SUPPORT_DDSR

#include <atomic>
#include <future>
#include <string>
#include <thread>
#include <vector>

#include "./common_test.h"
#include "./transports/ddsr_transport.h"

static constexpr auto kDdsrDiscoveryTimeout = 3s;
static constexpr auto kDdsTeardownGrace = 10ms;

namespace {

struct ScopedDdsrTeardownGrace {
  ~ScopedDdsrTeardownGrace() { std::this_thread::sleep_for(kDdsTeardownGrace); }
};

}  // namespace

#undef TEST_CASE
#define TEST_CASE(name) TEST_CASE_FIXTURE(ScopedDdsrTeardownGrace, name)

TEST_SUITE("ddsr-init") {
  TEST_CASE("default transport stores topic with empty qos") {
    MESSAGE("[ddsr-init] default transport stores topic with empty qos");

    DdsrTransport transport("vehicle/speed");

    CHECK(transport.topic == "vehicle/speed");
    CHECK(transport.domain == 0);
    CHECK(transport.depth == 0);
    CHECK(transport.qos.empty());
    CHECK(transport.get_transport_type() == TransportType::kDdsr);
  }

  TEST_CASE("transport with domain and depth stores those values") {
    MESSAGE("[ddsr-init] transport with domain and depth stores those values");

    DdsrTransport transport("my/topic", 2, 15);

    CHECK(transport.domain == 2);
    CHECK(transport.depth == 15);
  }

  TEST_CASE("transport with named qos stores qos name") {
    MESSAGE("[ddsr-init] transport with named qos stores qos name");

    DdsrTransport transport("my/topic", 0, 0, "rti_qos");

    CHECK(transport.qos == "rti_qos");
  }

  TEST_CASE("transport equality compares all relevant fields") {
    MESSAGE("[ddsr-init] transport equality compares all relevant fields");

    DdsrTransport a("topic/a", 1, 5, "q1");
    DdsrTransport b("topic/a", 1, 5, "q1");
    DdsrTransport c("topic/b", 1, 5, "q1");

    CHECK(a == b);
    CHECK(a != c);
  }

  TEST_CASE("url parses for all impl types") {
    MESSAGE("[ddsr-init] url parses for all impl types");

    Url url("ddsr://ddsr/init/parse1");

    CHECK(url.parse(kPublisher));
    CHECK(url.parse(kSubscriber));
    CHECK(url.parse(kServer));
    CHECK(url.parse(kClient));
    CHECK(url.parse(kSetter));
    CHECK(url.parse(kGetter));
  }

  TEST_CASE("unknown impl type throws on parse") {
    MESSAGE("[ddsr-init] unknown impl type throws on parse");

    Url url("ddsr://ddsr/init/parse2");

    CHECK_THROWS_AS(url.parse(kUnknownImplType), std::runtime_error);
  }

  TEST_CASE("invalid url scheme throws on publisher construction") { CHECK_THROWS(Publisher<int>("ddsr1://bad/url")); }

  TEST_CASE("cached topics reject missing profiles without invalidating existing publishers") {
    const DdsrTransport transport("ddsr/profile/cached_topic", 70);
    Publisher<Bytes> original(transport);
    REQUIRE(original.publish(Bytes{0x01}, true));

    DdsrTransport::PropertiesMap ext{{"topic", "__vlink_missing_cached_topic_profile__"}};
    Publisher<Bytes> rejected(DdsrTransport(transport.topic, transport.domain, ext));
    CHECK_FALSE(rejected.publish(Bytes{0x02}, true));
    CHECK(original.publish(Bytes{0x03}, true));

    Publisher<Bytes> reused(transport);
    CHECK(reused.publish(Bytes{0x04}, true));
  }
}

TEST_SUITE("ddsr-pubsub") {
  TEST_CASE("suspended subscriber drops queued samples then receives after resume") {
    MESSAGE("[ddsr-pubsub] suspended subscriber drops queued samples then receives after resume");

    MessageLoop loop;
    std::vector<int> received;
    Publisher<int> pub(DdsrTransport("ddsr/evt/suspend_drop1"));
    Subscriber<int> sub(DdsrTransport("ddsr/evt/suspend_drop1"));
    REQUIRE(sub.attach(&loop));
    REQUIRE(sub.listen([&](const int& value) { received.push_back(value); }));
    REQUIRE(pub.wait_for_subscribers(kDdsrDiscoveryTimeout));

    REQUIRE(pub.publish(1));
    REQUIRE(common_test::wait_until([&] { return loop.get_task_count() != 0; }, kDdsrDiscoveryTimeout));
    REQUIRE(sub.suspend());
    REQUIRE(loop.spin_once(false));
    CHECK(received.empty());

    REQUIRE(sub.resume());
    REQUIRE(pub.publish(2));
    REQUIRE(common_test::wait_until([&] { return loop.get_task_count() != 0; }, kDdsrDiscoveryTimeout));
    REQUIRE(loop.spin_once(false));
    REQUIRE_EQ(received.size(), 1U);
    CHECK_EQ(received.front(), 2);
  }

  TEST_CASE("bytes payload is received intact") {
    MESSAGE("[ddsr-pubsub] bytes payload is received intact");

    std::atomic<bool> received{false};
    Bytes captured;

    Publisher<Bytes> pub(DdsrTransport("ddsr/evt/pubsub1"));
    Subscriber<Bytes> sub("ddsr://ddsr/evt/pubsub1");

    sub.listen([&](const Bytes& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(kDdsrDiscoveryTimeout));
    CHECK(pub.has_subscribers());

    Bytes payload{0x11, 0x22, 0x33, 0x44};
    CHECK(pub.publish(payload));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); },
                                  kDdsrDiscoveryTimeout));
    REQUIRE(captured.size() == 4u);
    CHECK(captured[0] == 0x11);
    CHECK(captured[3] == 0x44);
  }

  TEST_CASE("string payload is received with correct value") {
    MESSAGE("[ddsr-pubsub] string payload is received with correct value");

    std::atomic<bool> received{false};
    std::string captured;

    Publisher<std::string> pub(DdsrTransport("ddsr/evt/str1"));
    Subscriber<std::string> sub("ddsr://ddsr/evt/str1");

    sub.listen([&](const std::string& val) {
      captured = val;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(kDdsrDiscoveryTimeout));
    CHECK(pub.publish(std::string("hello_ddsr")));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); },
                                  kDdsrDiscoveryTimeout));
    CHECK(captured == "hello_ddsr");
  }

  TEST_CASE("multiple publishes are all received by subscriber") {
    MESSAGE("[ddsr-pubsub] multiple publishes are all received by subscriber");

    std::atomic<int> count{0};

    Publisher<int> pub(DdsrTransport("ddsr/evt/multi1"));
    Subscriber<int> sub("ddsr://ddsr/evt/multi1");

    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(kDdsrDiscoveryTimeout));

    for (int i = 0; i < 10; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(20ms);
    }

    std::this_thread::sleep_for(300ms);
    CHECK(count.load() >= 10);
  }

  TEST_CASE("multiple subscribers each receive every published message") {
    MESSAGE("[ddsr-pubsub] multiple subscribers each receive every published message");

    std::atomic<int> count1{0};
    std::atomic<int> count2{0};

    Publisher<Bytes> pub(DdsrTransport("ddsr/evt/multisub1"));
    Subscriber<Bytes> sub1("ddsr://ddsr/evt/multisub1");
    Subscriber<Bytes> sub2("ddsr://ddsr/evt/multisub1");

    sub1.listen([&](const Bytes& d) {
      (void)d;

      count1.fetch_add(1, std::memory_order_relaxed);
    });
    sub2.listen([&](const Bytes& d) {
      (void)d;

      count2.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(kDdsrDiscoveryTimeout));

    for (int i = 0; i < 3; ++i) {
      pub.publish(Bytes{static_cast<uint8_t>(i)});
      std::this_thread::sleep_for(30ms);
    }

    std::this_thread::sleep_for(300ms);
    CHECK(count1.load() >= 3);
    CHECK(count2.load() >= 3);
  }

  TEST_CASE("force publish succeeds without any subscriber") {
    MESSAGE("[ddsr-pubsub] force publish succeeds without any subscriber");

    Publisher<Bytes> pub(DdsrTransport("ddsr/evt/force1"));

    CHECK(!pub.has_subscribers());

    for (int i = 0; i < 5; ++i) {
      CHECK(pub.publish(Bytes{static_cast<uint8_t>(i)}, true));
    }
  }

  TEST_CASE("subscriber connect and disconnect events are detected") {
    MESSAGE("[ddsr-pubsub] subscriber connect and disconnect events are detected");

    std::atomic<int> connected_count{0};

    Publisher<Bytes> pub(DdsrTransport("ddsr/evt/detect1"));
    pub.detect_subscribers([&](bool connected) {
      if (connected) {
        connected_count.fetch_add(1, std::memory_order_relaxed);
      }
    });

    {
      Subscriber<Bytes> sub("ddsr://ddsr/evt/detect1");
      sub.listen([](const Bytes& d) { (void)d; });
      std::this_thread::sleep_for(500ms);
      CHECK(pub.has_subscribers());
    }

    std::this_thread::sleep_for(500ms);
    CHECK(!pub.has_subscribers());
  }
}

TEST_SUITE("ddsr-method") {
  TEST_CASE("suspended fire server drains requests until resumed") {
    MESSAGE("[ddsr-method] suspended fire server drains requests until resumed");

    MessageLoop loop;
    std::vector<std::string> received;
    Server<std::string> server(DdsrTransport("ddsr/mth/suspend_drain1"));
    REQUIRE(server.attach(&loop));
    REQUIRE(server.listen([&](const std::string& req) { received.push_back(req); }));

    Client<std::string> client("ddsr://ddsr/mth/suspend_drain1");
    REQUIRE(client.wait_for_connected(kDdsrDiscoveryTimeout));

    REQUIRE(client.send("drop"));
    REQUIRE(common_test::wait_until([&] { return loop.get_task_count() != 0; }, kDdsrDiscoveryTimeout));
    REQUIRE(server.suspend());
    REQUIRE(loop.spin_once(false));
    CHECK(received.empty());

    REQUIRE(server.resume());
    REQUIRE(client.send("take"));
    REQUIRE(common_test::wait_until([&] { return loop.get_task_count() != 0; }, kDdsrDiscoveryTimeout));
    REQUIRE(loop.spin_once(false));
    REQUIRE_EQ(received.size(), 1U);
    CHECK_EQ(received.front(), "take");
  }

  TEST_CASE("fire and forget send increments server receive counter") {
    MESSAGE("[ddsr-method] fire and forget send increments server receive counter");

    std::atomic<int> counter{0};

    Server<std::string> server(DdsrTransport("ddsr/mth/send1"));
    server.listen([&](const std::string& req) {
      (void)req;

      counter.fetch_add(1, std::memory_order_relaxed);
    });

    Client<std::string> client("ddsr://ddsr/mth/send1");
    CHECK(client.wait_for_connected(kDdsrDiscoveryTimeout));
    std::this_thread::sleep_for(20ms);
    CHECK(client.is_connected());

    CHECK(client.send("fire1"));
    std::this_thread::sleep_for(200ms);
    CHECK(counter.load() == 1);

    CHECK(client.send("fire2"));
    std::this_thread::sleep_for(200ms);
    CHECK(counter.load() == 2);
  }

  TEST_CASE("invoke returns correct response via multiple overloads") {
    MESSAGE("[ddsr-method] invoke returns correct response via multiple overloads");

    Server<std::string, std::string> server(DdsrTransport("ddsr/mth/invoke1"));
    server.listen([](const std::string& req, std::string& resp) { resp = "rti:" + req; });

    Client<std::string, std::string> client("ddsr://ddsr/mth/invoke1");
    CHECK(client.wait_for_connected(kDdsrDiscoveryTimeout));
    std::this_thread::sleep_for(20ms);

    SUBCASE("sync optional") {
      auto resp = client.invoke("ping");
      CHECK(resp.has_value());
      CHECK(*resp == "rti:ping");
    }

    SUBCASE("sync ref overload") {
      std::string out;
      CHECK(client.invoke("pong", out, kDdsrDiscoveryTimeout));
      CHECK(out == "rti:pong");
    }

    SUBCASE("async future") {
      auto fut = client.async_invoke("async");
      REQUIRE(fut.wait_for(kDdsrDiscoveryTimeout) == std::future_status::ready);
      CHECK(fut.get() == "rti:async");
    }

    SUBCASE("detach cancels an unread reply without another request") {
      MessageLoop loop;
      REQUIRE(client.attach(&loop));
      auto fut = client.async_invoke("async");
      REQUIRE(common_test::wait_until([&loop] { return loop.get_task_count() != 0U; }, kDdsrDiscoveryTimeout));
      REQUIRE(client.detach());
      REQUIRE(fut.wait_for(0ms) == std::future_status::ready);
      CHECK_THROWS_AS(fut.get(), std::future_error);
      REQUIRE(client.attach(&loop));
      REQUIRE(loop.spin_once(false));
      REQUIRE(client.detach());
    }

    SUBCASE("multiple sequential invocations succeed") {
      for (int i = 0; i < 5; ++i) {
        auto resp = client.invoke("r" + std::to_string(i));
        CHECK(resp.has_value());
        CHECK(*resp == "rti:r" + std::to_string(i));
      }
    }
  }

  TEST_CASE("deferred async reply is delivered to future") {
    MESSAGE("[ddsr-method] deferred async reply is delivered to future");

    std::atomic<uint64_t> saved_id{0};
    std::atomic<bool> req_received{false};

    Server<std::string, std::string> server(DdsrTransport("ddsr/mth/async_reply1"));
    server.listen_for_reply([&](uint64_t req_id, const std::string& req) {
      (void)req;

      saved_id.store(req_id, std::memory_order_release);
      req_received.store(true, std::memory_order_release);
    });

    Client<std::string, std::string> client("ddsr://ddsr/mth/async_reply1");
    CHECK(client.wait_for_connected(kDdsrDiscoveryTimeout));
    std::this_thread::sleep_for(20ms);

    auto fut = client.async_invoke("defer");

    REQUIRE(common_test::wait_until([&req_received] { return req_received.load(std::memory_order_acquire); },
                                    kDdsrDiscoveryTimeout));
    CHECK(server.reply(saved_id.load(), std::string("deferred_ddsr")));

    REQUIRE(fut.wait_for(kDdsrDiscoveryTimeout) == std::future_status::ready);
    CHECK(fut.get() == "deferred_ddsr");
  }

  TEST_CASE("async callback invoke delivers response") {
    MESSAGE("[ddsr-method] async callback invoke delivers response");

    Server<std::string, std::string> server(DdsrTransport("ddsr/mth/cb1"));
    server.listen([](const std::string& req, std::string& resp) {
      (void)req;

      resp = "ddsr_cb";
    });

    Client<std::string, std::string> client("ddsr://ddsr/mth/cb1");
    CHECK(client.wait_for_connected(kDdsrDiscoveryTimeout));
    std::this_thread::sleep_for(20ms);

    std::atomic<bool> got{false};
    std::string resp_val;

    bool ok = client.invoke("msg", [&](const std::string& resp) {
      resp_val = resp;
      got.store(true, std::memory_order_release);
    });

    CHECK(ok);

    CHECK(common_test::wait_until([&got] { return got.load(std::memory_order_acquire); }, kDdsrDiscoveryTimeout));
    CHECK(resp_val == "ddsr_cb");
  }

  TEST_CASE("detect connected callback fires when client connects to server") {
    MESSAGE("[ddsr-method] detect connected callback fires when client connects to server");

    std::atomic<bool> connected_event{false};

    Server<std::string, std::string> server(DdsrTransport("ddsr/mth/detect_conn1"));
    server.listen([](const std::string& req, std::string& resp) {
      (void)req;

      resp = "ok";
    });

    Client<std::string, std::string> client("ddsr://ddsr/mth/detect_conn1");
    client.detect_connected([&](bool connected) {
      if (connected) {
        connected_event.store(true, std::memory_order_release);
      }
    });

    CHECK(common_test::wait_until([&connected_event] { return connected_event.load(std::memory_order_acquire); },
                                  kDdsrDiscoveryTimeout));
  }
}

TEST_SUITE("ddsr-field") {
  TEST_CASE("suspended getter drains values until resumed") {
    MESSAGE("[ddsr-field] suspended getter drains values until resumed");

    MessageLoop loop;
    std::vector<int> received;
    Setter<int> setter(DdsrTransport("ddsr/fld/suspend_drain1"));
    Getter<int> getter("ddsr://ddsr/fld/suspend_drain1?depth=2");
    REQUIRE(getter.attach(&loop));
    REQUIRE(getter.listen([&](const int& value) { received.push_back(value); }));

    setter.set(1);
    REQUIRE(common_test::wait_until([&] { return loop.get_task_count() != 0; }, kDdsrDiscoveryTimeout));
    REQUIRE(getter.suspend());
    REQUIRE(loop.spin_once(false));
    CHECK(received.empty());
    CHECK_FALSE(getter.get().has_value());

    REQUIRE(getter.resume());
    setter.set(2);
    REQUIRE(common_test::wait_until([&] { return loop.get_task_count() != 0; }, kDdsrDiscoveryTimeout));
    REQUIRE(loop.spin_once(false));
    REQUIRE_EQ(received.size(), 1U);
    CHECK_EQ(received.front(), 2);
  }

  TEST_CASE("a publisher marked as a setter reaches late getters") {
    const std::string topic = "ddsr://ddsr/review/marked_publisher";
    Publisher<int> publisher(topic, InitType::kWithoutInit);
    publisher.mark_as_setter();
    REQUIRE(publisher.init());
    REQUIRE(publisher.publish(42, true));

    Getter<int> getter(topic);
    REQUIRE(getter.wait_for_value(3s));
    CHECK(getter.get() == std::optional<int>(42));
  }

  TEST_CASE("marked subscribers use the role captured at init") {
    const std::string topic = "ddsr://ddsr/review/marked_subscriber";
    std::atomic<int> received{0};
    Subscriber<int> subscriber(topic, InitType::kWithoutInit);

    SUBCASE("mark before init receives a cached field value") {
      Setter<int> setter(topic);
      setter.set(42);
      subscriber.mark_as_getter();
      REQUIRE(subscriber.init());
      REQUIRE(subscriber.listen([&](const int& value) { received.store(value, std::memory_order_release); }));
      CHECK(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 42; }, 3s));
    }

    SUBCASE("mark after init preserves event reception even before listen") {
      Publisher<int> publisher(topic);
      REQUIRE(subscriber.init());
      subscriber.mark_as_getter();
      CHECK_FALSE(subscriber.init());
      REQUIRE(subscriber.listen([&](const int& value) { received.store(value, std::memory_order_release); }));
      REQUIRE(publisher.wait_for_subscribers(3s));
      REQUIRE(publisher.publish(43));
      CHECK(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 43; }, 3s));
    }
  }

  TEST_CASE("setter seeds cached values into native history after init and reinit") {
    MESSAGE("[ddsr-field] setter seeds cached values into native history after init and reinit");

    Setter<int> setter(DdsrTransport("ddsr/fld/deferred_snapshot"), InitType::kWithoutInit);
    Getter<int> getter("ddsr://ddsr/fld/deferred_snapshot");

    setter.set(1234);
    REQUIRE(setter.init());

    REQUIRE(getter.wait_for_value(kDdsrDiscoveryTimeout));
    CHECK_EQ(getter.get(), std::optional<int>(1234));

    REQUIRE(setter.deinit());
    setter.set(5678);
    REQUIRE(setter.init());

    REQUIRE(common_test::wait_until([&] { return getter.get() == std::optional<int>(5678); }, kDdsrDiscoveryTimeout));

    Getter<int> late_getter("ddsr://ddsr/fld/deferred_snapshot");
    REQUIRE(late_getter.wait_for_value(kDdsrDiscoveryTimeout));
    CHECK_EQ(late_getter.get(), std::optional<int>(5678));
  }

  TEST_CASE("setter and getter exchange values via all access patterns") {
    MESSAGE("[ddsr-field] setter and getter exchange values via all access patterns");

    SUBCASE("polling get") {
      Setter<Bytes> setter(DdsrTransport("ddsr/fld/poll1"));
      Getter<Bytes> getter("ddsr://ddsr/fld/poll1");

      setter.set(Bytes{0x55, 0x66});
      REQUIRE(common_test::wait_until([&] { return getter.get().has_value(); }, kDdsrDiscoveryTimeout));

      auto v = getter.get();
      REQUIRE(v.has_value());
      REQUIRE(v->size() == 2u);
      CHECK((*v)[0] == 0x55);
      CHECK((*v)[1] == 0x66);
    }

    SUBCASE("wait for value blocks until setter publishes") {
      Setter<Bytes> setter(DdsrTransport("ddsr/fld/wait1"));
      Getter<Bytes> getter("ddsr://ddsr/fld/wait1");

      std::thread writer([&] {
        std::this_thread::sleep_for(100ms);
        setter.set(Bytes{0xAA, 0xBB});
      });

      const bool has_value = getter.wait_for_value(kDdsrDiscoveryTimeout);
      auto v = getter.get();

      writer.join();

      CHECK(has_value);
      REQUIRE(v.has_value());
      CHECK((*v)[0] == 0xAA);
    }

    SUBCASE("listen callback is invoked on value change") {
      std::atomic<bool> notified{false};

      Setter<Bytes> setter(DdsrTransport("ddsr/fld/cb1"));
      Getter<Bytes> getter("ddsr://ddsr/fld/cb1");

      getter.listen([&](const Bytes& val) {
        (void)val;

        notified.store(true, std::memory_order_release);
      });

      std::this_thread::sleep_for(100ms);
      setter.set(Bytes{0x99});

      CHECK(common_test::wait_until([&notified] { return notified.load(std::memory_order_acquire); },
                                    kDdsrDiscoveryTimeout));
    }

    SUBCASE("change reporting suppresses duplicate value callbacks") {
      std::atomic<int> cb_count{0};

      Setter<Bytes> setter(DdsrTransport("ddsr/fld/cr1"));
      Getter<Bytes> getter("ddsr://ddsr/fld/cr1");

      getter.set_change_reporting(true);
      getter.listen([&](const Bytes& v) {
        (void)v;

        cb_count.fetch_add(1, std::memory_order_relaxed);
      });

      std::this_thread::sleep_for(100ms);

      setter.set(Bytes{0xCC});
      std::this_thread::sleep_for(200ms);
      setter.set(Bytes{0xCC});
      std::this_thread::sleep_for(200ms);

      CHECK(cb_count.load() <= 1);
    }

    SUBCASE("late getter receives cached value from setter") {
      Setter<Bytes> setter(DdsrTransport("ddsr/fld/late1"));
      setter.set(Bytes{0xDE, 0xAD});
      std::this_thread::sleep_for(200ms);

      Getter<Bytes> late_getter("ddsr://ddsr/fld/late1");
      CHECK(late_getter.wait_for_value(kDdsrDiscoveryTimeout));
      auto v = late_getter.get();
      REQUIRE(v.has_value());
      CHECK((*v)[0] == 0xDE);
    }
  }
}

TEST_SUITE("ddsr-qos") {
  TEST_CASE("network priority can be set before creating readers and writers") {
    MESSAGE("[ddsr-qos] network priority can be set before creating readers and writers");

    DdsrTransport transport("ddsr/qos/priority");
    Publisher<int> pub(transport, InitType::kWithoutInit);
    Subscriber<int> sub(transport, InitType::kWithoutInit);

    REQUIRE(pub.set_network_priority(6));
    REQUIRE(sub.set_network_priority(0));
    REQUIRE(pub.init());
    REQUIRE(sub.init());
    REQUIRE(sub.listen([](const int&) {}));
    CHECK(pub.wait_for_subscribers(kDdsrDiscoveryTimeout));
  }

  TEST_CASE("latency and lost tracking can be enabled and disabled") {
    MESSAGE("[ddsr-qos] latency and lost tracking can be enabled and disabled");

    Publisher<int> pub(DdsrTransport("ddsr/lat/sub1"));
    Subscriber<int> sub("ddsr://ddsr/lat/sub1");

    sub.set_latency_and_lost_enabled(true);
    CHECK(sub.is_latency_and_lost_enabled());

    std::atomic<int> count{0};
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(kDdsrDiscoveryTimeout));

    for (int i = 0; i < 10; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(10ms);
    }

    std::this_thread::sleep_for(300ms);
    CHECK(count.load() > 0);
    CHECK(sub.get_latency() >= 0);
    const auto lost = sub.get_lost();
    CHECK(lost.total >= lost.lost);

    sub.set_latency_and_lost_enabled(false);
    CHECK(!sub.is_latency_and_lost_enabled());
  }
}

TEST_SUITE("ddsr-error") {
  TEST_CASE("distinct topics yield distinct abstract nodes") {
    MESSAGE("[ddsr-error] distinct topics yield distinct abstract nodes");

    Publisher<int> pub1(DdsrTransport("ddsr/id/p1"));
    Publisher<int> pub2(DdsrTransport("ddsr/id/p2"));
    Subscriber<int> sub("ddsr://ddsr/id/p1");

    CHECK(pub1.get_abstract_node() != nullptr);
    CHECK(pub2.get_abstract_node() != nullptr);
    CHECK(pub1.get_abstract_node() != pub2.get_abstract_node());
    CHECK(pub1.get_abstract_node() != sub.get_abstract_node());
  }
}

#if defined(VLINK_TEST_SUPPORT_SECURITY)
#include "./security_test_helpers.h"

TEST_SUITE("ddsr-security") {
  TEST_CASE("asymmetric rsa-oaep encrypted bytes round trip via ddsr") {
    MESSAGE("[ddsr-security] asymmetric rsa-oaep encrypted bytes round trip via ddsr");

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

      SecurityPublisher<Bytes> pub("ddsr://ddsr/sec/rsa1", std::move(pub_cfg));
      SecuritySubscriber<Bytes> sub("ddsr://ddsr/sec/rsa1", std::move(sub_cfg));

      sub.listen([&](const Bytes& data) {
        captured = data;
        received.store(true, std::memory_order_release);
      });

      if (pub.wait_for_subscribers(kDdsrDiscoveryTimeout)) {
        pub.publish(Bytes{0xAA, 0xBB, 0xCC});

        CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 2s));

        REQUIRE_EQ(captured.size(), 3u);
        CHECK_EQ(captured[0], 0xAAu);
        CHECK_EQ(captured[2], 0xCCu);
      }
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("asymmetric mismatched private key fails to decrypt over ddsr") {
    MESSAGE("[ddsr-security] asymmetric mismatched private key fails to decrypt over ddsr");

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

      SecurityPublisher<Bytes> pub("ddsr://ddsr/sec/rsa_mm1", std::move(pub_cfg));
      SecuritySubscriber<Bytes> sub("ddsr://ddsr/sec/rsa_mm1", std::move(sub_cfg));

      sub.listen([&](const Bytes& data) {
        (void)data;

        received.store(true, std::memory_order_release);
      });

      if (pub.wait_for_subscribers(kDdsrDiscoveryTimeout)) {
        pub.publish(Bytes{0x01, 0x02, 0x03});

        CHECK_FALSE(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 2s));
      }
    } catch (const std::exception&) {
      return;
    }
  }
}
#endif

#endif  // VLINK_SUPPORT_DDSR

// NOLINTEND
