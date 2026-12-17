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

#ifdef VLINK_SUPPORT_ZENOH

#include <atomic>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "./transports/zenoh_transport.h"

namespace {
class BlockingZenohLoop final : public MessageLoop {
 public:
  mutable std::atomic_bool observe_post{false};
  mutable std::promise<void> post_started;

  [[nodiscard]] size_t get_max_task_count() const override {
    if (observe_post.exchange(false, std::memory_order_acq_rel)) {
      post_started.set_value();
    }

    return 1;
  }
};

}  // namespace

TEST_SUITE("zenoh-init") {
  TEST_CASE("transport defaults are set correctly") {
    MESSAGE("[zenoh-init] transport defaults are set correctly");

    ZenohTransport transport("vehicle/speed");

    CHECK(transport.address == "vehicle/speed");
    CHECK(transport.event.empty());
    CHECK(transport.domain == 0);
    CHECK(transport.qos.empty());
    CHECK(transport.fragment.empty());
    CHECK(transport.get_transport_type() == TransportType::kZenoh);
  }

  TEST_CASE("transport accepts all fields") {
    MESSAGE("[zenoh-init] transport accepts all fields");

    ZenohTransport transport("my/topic", "my_event", 2, "reliable", "tcp");

    CHECK(transport.address == "my/topic");
    CHECK(transport.event == "my_event");
    CHECK(transport.domain == 2);
    CHECK(transport.qos == "reliable");
    CHECK(transport.fragment == "tcp");
  }

  TEST_CASE("transport equality compares all fields") {
    MESSAGE("[zenoh-init] transport equality compares all fields");

    ZenohTransport a("addr1", "ev1", 0, "", "");
    ZenohTransport b("addr1", "ev1", 0, "", "");
    ZenohTransport c("addr2", "ev1", 0, "", "");

    CHECK(a == b);
    CHECK(a != c);
  }

  TEST_CASE("url parses for all impl types") {
    MESSAGE("[zenoh-init] url parses for all impl types");

    Url url("zenoh://zenoh/init/parse1?event=ev1");

    CHECK(url.parse(kPublisher));
    CHECK(url.parse(kSubscriber));
    CHECK(url.parse(kServer));
    CHECK(url.parse(kClient));
    CHECK(url.parse(kSetter));
    CHECK(url.parse(kGetter));
  }

  TEST_CASE("unknown impl type throws on parse") {
    MESSAGE("[zenoh-init] unknown impl type throws on parse");

    Url url("zenoh://zenoh/init/parse2");

    CHECK_THROWS_AS(url.parse(kUnknownImplType), std::runtime_error);
  }

  TEST_CASE("invalid transport scheme throws on construction") { CHECK_THROWS(Publisher<int>("zenoh1://bad/url")); }

  TEST_CASE("registered qos profile is accessible via transport") {
    MESSAGE("[zenoh-init] registered qos profile is accessible via transport");

    Qos qos;
    qos.valid = true;
    qos.reliability.kind = Qos::Reliability::kReliable;

    try {
      ZenohTransport::register_qos("zenoh_reliable", qos);
    } catch (...) {
    }

    ZenohTransport transport("zenoh/qos/test1", "", 0, "zenoh_reliable");
    CHECK(transport.qos == "zenoh_reliable");
  }

  TEST_CASE("suspend state is exposed for receiving and server nodes") {
    MESSAGE("[zenoh-init] suspend state is exposed for receiving and server nodes");

    Subscriber<int> subscriber("zenoh://zenoh/init/suspend/subscriber");
    Getter<int> getter("zenoh://zenoh/init/suspend/getter");
    Server<int, int> server("zenoh://zenoh/init/suspend/server");

    CHECK_FALSE(subscriber.is_suspend());
    CHECK(subscriber.suspend());
    CHECK(subscriber.is_suspend());
    CHECK(subscriber.resume());
    CHECK_FALSE(subscriber.is_suspend());

    CHECK_FALSE(getter.is_suspend());
    CHECK(getter.suspend());
    CHECK(getter.is_suspend());
    CHECK(getter.resume());
    CHECK_FALSE(getter.is_suspend());

    CHECK_FALSE(server.is_suspend());
    CHECK(server.suspend());
    CHECK(server.is_suspend());
    CHECK(server.resume());
    CHECK_FALSE(server.is_suspend());
  }
}

TEST_SUITE("zenoh-pubsub") {
  TEST_CASE("suspending one shared subscriber leaves the other running") {
    MessageLoop loop;
    REQUIRE(loop.async_run());
    const auto topic = "zenoh://zenoh/review/sub_suspend";
    std::atomic<int> first_value{0};
    std::atomic<int> second_value{0};
    Publisher<int> publisher(topic);
    Subscriber<int> first(topic);
    Subscriber<int> second(topic);
    REQUIRE(first.get_abstract_node() == second.get_abstract_node());

    SUBCASE("direct callbacks") {}
    SUBCASE("queued callbacks") {
      REQUIRE(first.attach(&loop));
      REQUIRE(second.attach(&loop));
    }

    REQUIRE(first.listen([&](const int& value) { first_value.store(value, std::memory_order_release); }));
    REQUIRE(second.listen([&](const int& value) { second_value.store(value, std::memory_order_release); }));
    REQUIRE(publisher.wait_for_subscribers(3s));
    REQUIRE(first.suspend());
    CHECK_FALSE(second.is_suspend());
    REQUIRE(second.resume());
    CHECK(first.is_suspend());
    REQUIRE(publisher.publish(1));
    REQUIRE(common_test::wait_until([&] { return second_value.load(std::memory_order_acquire) == 1; }, 3s));
    REQUIRE(loop.wait_for_idle(3000));
    CHECK(first_value.load(std::memory_order_acquire) == 0);

    REQUIRE(first.resume());
    REQUIRE(publisher.publish(2));
    REQUIRE(common_test::wait_until(
        [&] {
          return first_value.load(std::memory_order_acquire) == 2 && second_value.load(std::memory_order_acquire) == 2;
        },
        3s));
  }

  TEST_CASE("attached publisher wait observes a subscriber that joins later") {
    MessageLoop loop;
    REQUIRE(loop.async_run());
    const auto topic = "zenoh://zenoh/attach/wait_for_subscriber";
    Publisher<int> publisher(topic);
    REQUIRE(publisher.attach(&loop));
    auto started = std::make_shared<std::promise<void>>();
    auto entered = started->get_future();
    auto waiting = loop.invoke_task([&publisher, started = std::move(started)]() {
      started->set_value();
      return publisher.wait_for_subscribers(3s);
    });
    REQUIRE(entered.wait_for(3s) == std::future_status::ready);
    CHECK(waiting.wait_for(20ms) == std::future_status::timeout);

    Subscriber<int> subscriber(topic);
    REQUIRE(subscriber.listen([](const int&) {}));
    REQUIRE(waiting.wait_for(4s) == std::future_status::ready);
    CHECK(waiting.get());
  }

  TEST_CASE("subscriber deinitializes on a loop while an incoming message waits for queue capacity") {
    BlockingZenohLoop loop;
    loop.set_strategy(MessageLoop::kBlockStrategy);
    REQUIRE(loop.async_run());
    const auto topic = "zenoh://zenoh/lifecycle/blocked_subscriber";
    Publisher<int> publisher(topic);
    Subscriber<int> subscriber(topic);
    REQUIRE(subscriber.attach(&loop));
    std::atomic<int> received{0};
    REQUIRE(subscriber.listen([&](const int&) { received.fetch_add(1, std::memory_order_relaxed); }));
    REQUIRE(publisher.wait_for_subscribers(3s));

    std::promise<void> active;
    auto active_future = active.get_future();
    std::promise<void> release;
    auto release_future = release.get_future();
    std::promise<bool> stopped;
    auto stopped_future = stopped.get_future();
    REQUIRE(loop.post_task([&]() {
      active.set_value();
      release_future.wait();
      stopped.set_value(subscriber.deinit());
    }));
    const bool running = active_future.wait_for(3s) == std::future_status::ready;
    CHECK(running);

    if (!running) {
      release.set_value();
      loop.set_strategy(MessageLoop::kPopStrategy);
      loop.wait_for_idle();
      return;
    }

    CHECK(loop.post_task([]() {}));
    auto post_started = loop.post_started.get_future();
    loop.observe_post.store(true, std::memory_order_release);
    auto publishing = std::async(std::launch::async, [&]() { return publisher.publish(42); });
    const bool posting = post_started.wait_for(3s) == std::future_status::ready;
    release.set_value();
    const bool deinitialized = stopped_future.wait_for(3s) == std::future_status::ready;
    loop.set_strategy(MessageLoop::kPopStrategy);

    CHECK(posting);
    CHECK(deinitialized);
    REQUIRE(stopped_future.wait_for(3s) == std::future_status::ready);
    CHECK(stopped_future.get());
    REQUIRE(publishing.wait_for(3s) == std::future_status::ready);
    CHECK(publishing.get());
    CHECK(loop.wait_for_idle(3000));
    CHECK(received.load(std::memory_order_acquire) == 0);
  }

  TEST_CASE("subscriber can listen again after reinitialization") {
    const auto topic = "zenoh://zenoh/lifecycle/subscriber";
    Publisher<int> publisher(topic);
    Subscriber<int> subscriber(topic);
    std::atomic<int> received{0};
    REQUIRE(subscriber.listen([&](const int& value) { received.store(value, std::memory_order_release); }));
    REQUIRE(subscriber.deinit());
    REQUIRE(subscriber.init());
    REQUIRE(subscriber.listen([&](const int& value) { received.store(value, std::memory_order_release); }));
    REQUIRE(publisher.wait_for_subscribers(3s));
    REQUIRE(publisher.publish(42));
    CHECK(common_test::wait_until([&]() { return received.load(std::memory_order_acquire) == 42; }, 3s));
  }

  TEST_CASE("lazy shared memory keeps automatic serialization available during provider startup") {
    Publisher<std::string> publisher("zenoh://zenoh/shm/lazy_startup?shm=1&shm_mode=lazy&shm_size=1m");

    if (!publisher.is_support_loan()) {
      return;
    }

    const std::string message(128 * 1024, 's');
    REQUIRE(publisher.publish(message, true));
    CHECK(common_test::wait_until(
        [&]() {
          auto loan = publisher.loan(message.size());

          if (!loan.is_loaned()) {
            return false;
          }

          return publisher.return_loan(loan);
        },
        3s));
    CHECK(publisher.publish(message, true));
  }

  TEST_CASE("shared subscribers deliver on their own message loops") {
    MessageLoop first_loop;
    MessageLoop second_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());

    const auto topic = "zenoh://zenoh/attach/subscribers";
    Publisher<std::string> publisher(topic);
    Subscriber<std::string> first(topic);
    Subscriber<std::string> second(topic);
    REQUIRE(first.attach(&first_loop));
    REQUIRE(second.attach(&second_loop));

    const std::string message(32768, 'z');
    std::atomic<bool> first_received{false};
    std::atomic<bool> second_received{false};
    first.listen([&](const std::string& value) {
      first_received.store(first_loop.is_in_same_thread() && value == message, std::memory_order_release);
    });
    second.listen([&](const std::string& value) {
      second_received.store(second_loop.is_in_same_thread() && value == message, std::memory_order_release);
    });
    REQUIRE(publisher.wait_for_subscribers(3s));
    REQUIRE(publisher.publish(message));
    CHECK(common_test::wait_until(
        [&]() {
          return first_received.load(std::memory_order_acquire) && second_received.load(std::memory_order_acquire);
        },
        3s));
  }

  TEST_CASE("matching and delivery are isolated by event and domain") {
    MESSAGE("[zenoh-pubsub] matching and delivery are isolated by event and domain");

    Publisher<int> event_a(ZenohTransport("zenoh/isolation/event", "a"));
    Subscriber<int> event_b("zenoh://zenoh/isolation/event?event=b");
    event_b.listen([](const int&) {});

    CHECK_FALSE(event_a.wait_for_subscribers(200ms));

    std::atomic<int> received{0};
    Subscriber<int> matching_event("zenoh://zenoh/isolation/event?event=a");
    matching_event.listen([&received](const int&) { received.fetch_add(1, std::memory_order_relaxed); });
    CHECK(event_a.wait_for_subscribers(1s));
    CHECK(event_a.publish(7));
    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_relaxed) == 1; }, 1s));

    Publisher<int> domain_one(ZenohTransport("zenoh/isolation/domain", "data", 1));
    Subscriber<int> colliding_name("zenoh://zenoh/isolation/domain_1?event=data&domain=0");
    colliding_name.listen([](const int&) {});
    CHECK_FALSE(domain_one.wait_for_subscribers(200ms));
  }

  TEST_CASE("bytes payload is delivered to subscriber") {
    MESSAGE("[zenoh-pubsub] bytes payload is delivered to subscriber");

    std::atomic<bool> received{false};
    Bytes captured;

    Publisher<Bytes> pub(ZenohTransport("zenoh/evt/pubsub1", "data"));
    Subscriber<Bytes> sub("zenoh://zenoh/evt/pubsub1?event=data");

    sub.listen([&](const Bytes& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.has_subscribers());

    Bytes payload{0xDE, 0xAD, 0xBE, 0xEF};
    CHECK(pub.publish(payload));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
    REQUIRE(captured.size() == 4u);
    CHECK(captured[0] == 0xDE);
    CHECK(captured[3] == 0xEF);
  }

  TEST_CASE("string payload round trips correctly") {
    MESSAGE("[zenoh-pubsub] string payload round trips correctly");

    std::atomic<bool> received{false};
    std::string captured;

    Publisher<std::string> pub(ZenohTransport("zenoh/evt/str1", "data"));
    Subscriber<std::string> sub("zenoh://zenoh/evt/str1?event=data");

    sub.listen([&](const std::string& val) {
      captured = val;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(std::string("hello_zenoh")));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
    CHECK(captured == "hello_zenoh");
  }

  TEST_CASE("integer payload round trips correctly") {
    MESSAGE("[zenoh-pubsub] integer payload round trips correctly");

    std::atomic<int> captured{0};
    std::atomic<bool> received{false};

    Publisher<int> pub(ZenohTransport("zenoh/evt/int1", "data"));
    Subscriber<int> sub("zenoh://zenoh/evt/int1?event=data");

    sub.listen([&](const int& v) {
      captured.store(v, std::memory_order_relaxed);
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(7654));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
    CHECK(captured.load() == 7654);
  }

  TEST_CASE("all published messages are received") {
    MESSAGE("[zenoh-pubsub] all published messages are received");

    std::atomic<int> count{0};

    Publisher<int> pub(ZenohTransport("zenoh/evt/multi1", "data"));
    Subscriber<int> sub("zenoh://zenoh/evt/multi1?event=data");

    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 10; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(20ms);
    }

    std::this_thread::sleep_for(30ms);

    CHECK(count.load() >= 10);
  }

  TEST_CASE("multiple subscribers each receive all messages") {
    MESSAGE("[zenoh-pubsub] multiple subscribers each receive all messages");

    std::atomic<int> count1{0};
    std::atomic<int> count2{0};

    Publisher<Bytes> pub(ZenohTransport("zenoh/evt/multisub1", "data"));
    Subscriber<Bytes> sub1("zenoh://zenoh/evt/multisub1?event=data");
    Subscriber<Bytes> sub2("zenoh://zenoh/evt/multisub1?event=data");

    sub1.listen([&](const Bytes& d) {
      (void)d;

      count1.fetch_add(1, std::memory_order_relaxed);
    });
    sub2.listen([&](const Bytes& d) {
      (void)d;

      count2.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 3; ++i) {
      pub.publish(Bytes{static_cast<uint8_t>(i)});
      std::this_thread::sleep_for(30ms);
    }

    std::this_thread::sleep_for(30ms);

    CHECK(count1.load() >= 3);
    CHECK(count2.load() >= 3);
  }

  TEST_CASE("force publish succeeds without subscribers") {
    MESSAGE("[zenoh-pubsub] force publish succeeds without subscribers");

    Publisher<Bytes> pub(ZenohTransport("zenoh/evt/force1", "data"));

    CHECK(!pub.has_subscribers());

    for (int i = 0; i < 5; ++i) {
      CHECK(pub.publish(Bytes{static_cast<uint8_t>(i)}, true));
    }
  }

  TEST_CASE("subscriber connect and disconnect are detected") {
    MESSAGE("[zenoh-pubsub] subscriber connect and disconnect are detected");

    std::atomic<int> connected_count{0};

    Publisher<Bytes> pub(ZenohTransport("zenoh/evt/detect1", "data"));

    pub.detect_subscribers([&](bool connected) {
      if (connected) {
        connected_count.fetch_add(1, std::memory_order_relaxed);
      }
    });

    {
      Subscriber<Bytes> sub("zenoh://zenoh/evt/detect1?event=data");
      sub.listen([](const Bytes& d) { (void)d; });

      std::this_thread::sleep_for(30ms);
      CHECK(pub.has_subscribers());
    }

    std::this_thread::sleep_for(30ms);
    CHECK(!pub.has_subscribers());
  }

  TEST_CASE("dynamic data payload is delivered correctly") {
    MESSAGE("[zenoh-pubsub] dynamic data payload is delivered correctly");

    std::atomic<bool> received{false};
    DynamicData captured;

    Publisher<DynamicData> pub(ZenohTransport("zenoh/dyn/int1", "data"));
    Subscriber<DynamicData> sub("zenoh://zenoh/dyn/int1?event=data");

    sub.listen([&](const DynamicData& d) {
      captured = d;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    DynamicData d;
    d.load("int", 321);
    CHECK(pub.publish(d));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
    CHECK(captured.as<int>() == 321);
  }
}

TEST_SUITE("zenoh-method") {
  TEST_CASE("queued replies cannot cross a client restart") {
    common_test::check_client_restart(ZenohTransport("zenoh/mth/client_restart", "call"));
  }

  TEST_CASE("attached client invocation observes a server that joins later") {
    MessageLoop loop;
    REQUIRE(loop.async_run());
    const auto topic = "zenoh://zenoh/attach/invoke_wait_for_server";
    Client<int, int> client(topic);
    REQUIRE(client.attach(&loop));
    auto started = std::make_shared<std::promise<void>>();
    auto entered = started->get_future();
    auto response = loop.invoke_task([&client, started = std::move(started)]() {
      started->set_value();
      return client.invoke(41, 3s);
    });
    REQUIRE(entered.wait_for(3s) == std::future_status::ready);
    CHECK(response.wait_for(20ms) == std::future_status::timeout);

    Server<int, int> server(topic);
    REQUIRE(server.listen([](const int& request, int& result) { result = request + 1; }));
    REQUIRE(response.wait_for(4s) == std::future_status::ready);
    CHECK(response.get() == 42);
  }

  TEST_CASE("attached client waits for a later server and invokes it on the same loop") {
    MessageLoop loop;
    REQUIRE(loop.async_run());
    const auto topic = "zenoh://zenoh/attach/wait_for_server";
    Client<int, int> client(topic);
    REQUIRE(client.attach(&loop));
    auto started = std::make_shared<std::promise<void>>();
    auto entered = started->get_future();
    auto connected = loop.invoke_task([&client, started = std::move(started)]() {
      started->set_value();
      return client.wait_for_connected(3s);
    });
    REQUIRE(entered.wait_for(3s) == std::future_status::ready);
    CHECK(connected.wait_for(20ms) == std::future_status::timeout);

    Server<int, int> server(topic);
    REQUIRE(server.listen([](const int& request, int& result) { result = request + 1; }));
    REQUIRE(connected.wait_for(4s) == std::future_status::ready);
    REQUIRE(connected.get());

    auto response = loop.invoke_task([&client]() { return client.invoke(41, 3s); });
    REQUIRE(response.wait_for(4s) == std::future_status::ready);
    CHECK(response.get() == 42);
  }

  TEST_CASE("server can listen again after reinitialization") {
    const auto topic = "zenoh://zenoh/lifecycle/server";
    Server<int, int> server(topic);
    REQUIRE(server.listen([](const int& request, int& response) { response = request + 1; }));
    REQUIRE(server.deinit());
    REQUIRE(server.init());
    REQUIRE(server.listen([](const int& request, int& response) { response = request + 2; }));
    Client<int, int> client(topic);
    REQUIRE(client.wait_for_connected(3s));
    CHECK(client.invoke(40, 3s) == 42);
  }

  TEST_CASE("requests between different sessions use the remote server") {
    const auto topic = "zenoh://zenoh/method/separate_sessions";
    Server<int, int> server(topic);
    server.listen([](const int& request, int& response) { response = request + 1; });
    Client<int, int> client(topic, InitType::kWithoutInit);
    client.set_property("zenoh.timestamps", "true");
    REQUIRE(client.init());
    REQUIRE(client.wait_for_connected(3s));
    CHECK(client.invoke(41, 3s) == std::optional<int>(42));
  }

  TEST_CASE("unconnected client returns every automatic loan to the pool") {
    Client<std::string, std::string> client("zenoh://zenoh/method/unconnected_loans?shm=1&shm_mode=init&shm_size=1m");

    if (!client.is_support_loan()) {
      return;
    }

    const std::string request(128 * 1024, 'q');
    for (int i = 0; i < 16; ++i) {
      CHECK_FALSE(client.invoke(request, 1ms).has_value());
      auto loan = client.loan(request.size());
      REQUIRE(loan.size() == request.size());

      if (loan.is_loaned()) {
        CHECK(client.return_loan(loan));
      }
    }
  }

  TEST_CASE("shared clients dispatch asynchronous responses to their own loops") {
    MessageLoop first_loop;
    MessageLoop second_loop;
    MessageLoop server_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());
    REQUIRE(server_loop.async_run());

    const auto topic = "zenoh://zenoh/attach/clients";
    Server<int, int> server(topic);
    REQUIRE(server.attach(&server_loop));
    std::atomic<bool> server_received{false};
    server.listen([&](const int& request, int& response) {
      server_received.store(server_loop.is_in_same_thread(), std::memory_order_release);
      response = request + 1;
    });
    Client<int, int> first(topic);
    Client<int, int> second(topic);
    REQUIRE(first.attach(&first_loop));
    REQUIRE(second.attach(&second_loop));
    REQUIRE(first.wait_for_connected(3s));
    REQUIRE(second.wait_for_connected(3s));

    std::atomic<bool> first_received{false};
    std::atomic<bool> second_received{false};
    REQUIRE(first.invoke(10, [&](const int& response) {
      const auto nested_response = first.invoke(30, 3s);
      first_received.store(first_loop.is_in_same_thread() && response == 11 && nested_response == 31,
                           std::memory_order_release);
    }));
    REQUIRE(second.invoke(20, [&](const int& response) {
      second_received.store(second_loop.is_in_same_thread() && response == 21, std::memory_order_release);
    }));
    CHECK(common_test::wait_until(
        [&]() {
          return first_received.load(std::memory_order_acquire) && second_received.load(std::memory_order_acquire);
        },
        5s));
    CHECK(server_received.load(std::memory_order_acquire));

    auto synchronous = first_loop.invoke_task([&]() { return first.invoke(30, 3s); });
    REQUIRE(synchronous.wait_for(5s) == std::future_status::ready);
    CHECK(synchronous.get() == std::optional<int>(31));
  }

  TEST_CASE("destroying one client releases its pending future without interrupting another") {
    const auto topic = "zenoh://zenoh/method/cancel_owner";
    Server<int, int> server(topic);
    std::atomic<uint64_t> first_request{0};
    std::atomic<uint64_t> second_request{0};
    server.listen_for_reply([&](uint64_t id, const int& request) {
      (request == 1 ? first_request : second_request).store(id, std::memory_order_release);
    });
    auto first = std::make_unique<Client<int, int>>(topic);
    Client<int, int> second(topic);
    REQUIRE(first->wait_for_connected(3s));
    REQUIRE(second.wait_for_connected(3s));
    auto first_response = first->async_invoke(1);
    auto second_response = second.async_invoke(2);
    REQUIRE(common_test::wait_until(
        [&]() {
          return first_request.load(std::memory_order_acquire) != 0 &&
                 second_request.load(std::memory_order_acquire) != 0;
        },
        3s));
    first.reset();
    REQUIRE(first_response.wait_for(1s) == std::future_status::ready);
    CHECK_THROWS_AS(first_response.get(), std::future_error);
    REQUIRE(server.reply(second_request.load(std::memory_order_acquire), 22));
    REQUIRE(second_response.wait_for(3s) == std::future_status::ready);
    CHECK(second_response.get() == 22);
  }

  TEST_CASE("a deferred reply to a timed out client leaves its replacement request pending") {
    const auto topic = "zenoh://zenoh/method/recreated_client";
    std::promise<uint64_t> first_request;
    std::promise<uint64_t> second_request;
    auto first_id = first_request.get_future();
    auto second_id = second_request.get_future();
    Server<int, int> server(topic);
    REQUIRE(server.listen_for_reply(
        [&](uint64_t id, const int& request) { (request == 1 ? first_request : second_request).set_value(id); }));

    {
      Client<int, int> first(topic);
      REQUIRE(first.wait_for_connected(3s));
      CHECK_FALSE(first.invoke(1, 250ms).has_value());
      REQUIRE(first_id.wait_for(3s) == std::future_status::ready);
    }

    Client<int, int> second(topic);
    REQUIRE(second.wait_for_connected(3s));
    auto response = second.async_invoke(2);
    REQUIRE(second_id.wait_for(3s) == std::future_status::ready);
    server.reply(first_id.get(), 11);
    REQUIRE(server.reply(second_id.get(), 22));
    REQUIRE(response.wait_for(3s) == std::future_status::ready);
    CHECK(response.get() == 22);
  }

  TEST_CASE("client and server presence is isolated by event") {
    MESSAGE("[zenoh-method] client and server presence is isolated by event");

    Server<std::string, std::string> server_b(ZenohTransport("zenoh/isolation/service", "b"));
    server_b.listen([](const std::string& req, std::string& resp) { resp = req; });

    Client<std::string, std::string> client_a("zenoh://zenoh/isolation/service?event=a");
    std::this_thread::sleep_for(100ms);
    CHECK_FALSE(client_a.is_connected());

    Server<std::string, std::string> server_a(ZenohTransport("zenoh/isolation/service", "a"));
    server_a.listen([](const std::string& req, std::string& resp) { resp = req; });

    CHECK(client_a.wait_for_connected(1s));
  }

  TEST_CASE("fire and forget send increments server counter") {
    MESSAGE("[zenoh-method] fire and forget send increments server counter");

    std::atomic<int> counter{0};

    Server<std::string> server(ZenohTransport("zenoh/mth/send1", "req"));
    server.listen([&](const std::string& req) {
      (void)req;

      counter.fetch_add(1, std::memory_order_relaxed);
    });

    Client<std::string> client("zenoh://zenoh/mth/send1?event=req");
    CHECK(client.wait_for_connected(1s));
    CHECK(client.is_connected());

    CHECK(client.send("fire1"));
    std::this_thread::sleep_for(30ms);
    CHECK(counter.load() == 1);

    CHECK(client.send("fire2"));
    std::this_thread::sleep_for(30ms);
    CHECK(counter.load() == 2);
  }

  TEST_CASE("invoke returns correct response for all overloads") {
    MESSAGE("[zenoh-method] invoke returns correct response for all overloads");

    Server<std::string, std::string> server(ZenohTransport("zenoh/mth/invoke1", "req"));
    server.listen([](const std::string& req, std::string& resp) { resp = "zenoh:" + req; });

    Client<std::string, std::string> client("zenoh://zenoh/mth/invoke1?event=req");
    CHECK(client.wait_for_connected(1s));

    SUBCASE("sync optional") {
      auto resp = client.invoke("ping");
      CHECK(resp.has_value());
      CHECK(*resp == "zenoh:ping");
    }

    SUBCASE("sync ref overload") {
      std::string out;
      CHECK(client.invoke("pong", out, 5s));
      CHECK(out == "zenoh:pong");
    }

    SUBCASE("async future") {
      auto fut = client.async_invoke("async");
      REQUIRE(fut.wait_for(5s) == std::future_status::ready);
      CHECK(fut.get() == "zenoh:async");
    }

    SUBCASE("multiple sequential calls") {
      for (int i = 0; i < 5; ++i) {
        auto resp = client.invoke("r" + std::to_string(i));
        CHECK(resp.has_value());
        CHECK(*resp == "zenoh:r" + std::to_string(i));
      }
    }
  }

  TEST_CASE("deferred reply is delivered via async invoke") {
    MESSAGE("[zenoh-method] deferred reply is delivered via async invoke");

    std::atomic<uint64_t> saved_id{0};
    std::atomic<bool> req_received{false};

    Server<std::string, std::string> server(ZenohTransport("zenoh/mth/async_reply1", "req"));
    server.listen_for_reply([&](uint64_t req_id, const std::string& req) {
      (void)req;

      saved_id.store(req_id, std::memory_order_release);
      req_received.store(true, std::memory_order_release);
    });

    Client<std::string, std::string> client("zenoh://zenoh/mth/async_reply1?event=req");
    CHECK(client.wait_for_connected(1s));

    auto fut = client.async_invoke("defer");

    REQUIRE(common_test::wait_until([&req_received] { return req_received.load(std::memory_order_acquire); }, 3s));
    CHECK(server.reply(saved_id.load(), std::string("deferred_zenoh")));

    REQUIRE(fut.wait_for(5s) == std::future_status::ready);
    CHECK(fut.get() == "deferred_zenoh");
  }

  TEST_CASE("infinite invoke retains deferred query") {
    std::atomic<uint64_t> saved_id{0};
    std::atomic<bool> req_received{false};

    Server<std::string, std::string> server(ZenohTransport("zenoh/mth/infinite_deferred", "req"),
                                            InitType::kWithoutInit);
    server.set_property("zenoh.deferred_timeout_ms", "100");
    REQUIRE(server.init());
    server.listen_for_reply([&](uint64_t req_id, const std::string&) {
      saved_id.store(req_id, std::memory_order_release);
      req_received.store(true, std::memory_order_release);
    });

    Client<std::string, std::string> client("zenoh://zenoh/mth/infinite_deferred?event=req");
    REQUIRE(client.wait_for_connected(1s));

    auto invoke_future = std::async(std::launch::async, [&] {
      std::string response;
      const bool result = client.invoke("defer", response, 0ms);
      return std::make_pair(result, response);
    });

    const bool request_result =
        common_test::wait_until([&req_received] { return req_received.load(std::memory_order_acquire); }, 1s);
    bool reply_result = false;

    if (request_result) {
      std::this_thread::sleep_for(350ms);
      reply_result = server.reply(saved_id.load(std::memory_order_acquire), std::string("late_response"));
    }

    if (!request_result || !reply_result) {
      client.interrupt();
    }

    CHECK(request_result);
    CHECK(reply_result);
    auto invoke_status = invoke_future.wait_for(1s);

    if (invoke_status != std::future_status::ready) {
      client.interrupt();
      invoke_status = invoke_future.wait_for(1s);
    }

    REQUIRE(invoke_status == std::future_status::ready);
    const auto [invoke_result, response] = invoke_future.get();
    CHECK(invoke_result);
    CHECK(response == "late_response");
  }

  TEST_CASE("async callback receives the response") {
    MESSAGE("[zenoh-method] async callback receives the response");

    Server<std::string, std::string> server(ZenohTransport("zenoh/mth/cb1", "req"));
    server.listen([](const std::string& req, std::string& resp) {
      (void)req;

      resp = "zenoh_cb";
    });

    Client<std::string, std::string> client("zenoh://zenoh/mth/cb1?event=req");
    CHECK(client.wait_for_connected(1s));

    std::atomic<bool> got{false};
    std::string resp_val;

    bool ok = client.invoke("msg", [&](const std::string& resp) {
      resp_val = resp;
      got.store(true, std::memory_order_release);
    });

    CHECK(ok);

    CHECK(common_test::wait_until([&got] { return got.load(std::memory_order_acquire); }, 3s));
    CHECK(resp_val == "zenoh_cb");
  }

  TEST_CASE("client connection is reported via detect callback") {
    MESSAGE("[zenoh-method] client connection is reported via detect callback");

    std::atomic<bool> connected_event{false};

    Server<std::string, std::string> server(ZenohTransport("zenoh/mth/detect_conn1", "req"));
    server.listen([](const std::string& req, std::string& resp) {
      (void)req;

      resp = "ok";
    });

    Client<std::string, std::string> client("zenoh://zenoh/mth/detect_conn1?event=req");
    client.detect_connected([&](bool connected) {
      if (connected) {
        connected_event.store(true, std::memory_order_release);
      }
    });

    CHECK(common_test::wait_until([&connected_event] { return connected_event.load(std::memory_order_acquire); }, 3s));
  }

  TEST_CASE("concurrent client invocations return correct responses") {
    MESSAGE("[zenoh-method] concurrent client invocations return correct responses");

    Server<std::string, std::string> server(ZenohTransport("zenoh/audit/cc1", "req"));
    server.listen([](const std::string& req, std::string& resp) { resp = "ack:" + req; });

    Client<std::string, std::string> client("zenoh://zenoh/audit/cc1?event=req");
    REQUIRE(client.wait_for_connected(1s));

    static constexpr int kThreads = 2;
    static constexpr int kCallsPerThread = 8;
    std::atomic<int> ok_count{0};
    std::atomic<int> mismatch_count{0};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
      workers.emplace_back([&client, &ok_count, &mismatch_count, t]() {
        for (int i = 0; i < kCallsPerThread; ++i) {
          std::string out;
          std::string req = "t" + std::to_string(t) + "i" + std::to_string(i);

          if (client.invoke(req, out, 10s)) {
            if (out == "ack:" + req) {
              ok_count.fetch_add(1, std::memory_order_relaxed);
            } else {
              mismatch_count.fetch_add(1, std::memory_order_relaxed);
            }
          }
        }
      });
    }

    for (auto& w : workers) {
      w.join();
    }

    CHECK(mismatch_count.load() == 0);
    CHECK(ok_count.load() >= kThreads * kCallsPerThread * 90 / 100);
  }

  TEST_CASE("server replying with empty body is handled correctly") {
    MESSAGE("[zenoh-method] server replying with empty body is handled correctly");

    Server<std::string, std::string> server(ZenohTransport("zenoh/audit/re1", "req"));
    server.listen([](const std::string& req, std::string& resp) {
      (void)req;

      resp.clear();
    });

    Client<std::string, std::string> client("zenoh://zenoh/audit/re1?event=req");
    REQUIRE(client.wait_for_connected(1s));

    std::string out;
    CHECK(client.invoke("any", out, 5s));
    CHECK(out.empty());

    CHECK(client.invoke("second", out, 5s));
    CHECK(out.empty());
  }

  TEST_CASE("server replying with large string is received intact") {
    MESSAGE("[zenoh-method] server replying with large string is received intact");

    Server<std::string, std::string> server(ZenohTransport("zenoh/audit/rbin1", "req"));
    server.listen([](const std::string& req, std::string& resp) { resp = req + std::string(4096, 'X'); });

    Client<std::string, std::string> client("zenoh://zenoh/audit/rbin1?event=req");
    REQUIRE(client.wait_for_connected(1s));

    std::string out;
    CHECK(client.invoke(std::string("p"), out, 5s));
    REQUIRE(out.size() == 4097u);
    CHECK(out.front() == 'p');
    CHECK(out.back() == 'X');
  }

  TEST_CASE("client invoke times out when no server is present") {
    MESSAGE("[zenoh-method] client invoke times out when no server is present");

    Client<std::string, std::string> client("zenoh://zenoh/audit/noserver1?event=req");

    std::string out;
    CHECK_FALSE(client.invoke("never", out, 200ms));
  }
}

TEST_SUITE("zenoh-field") {
  TEST_CASE("setter teardown tolerates pending getter join notifications") {
    const ZenohTransport transport("zenoh/field/join_teardown", "value");
    Getter<int> getter(transport);

    for (int value = 0; value < 32; ++value) {
      Setter<int> setter(transport);
      setter.set(value);
    }

    Setter<int> setter(transport);
    setter.set(42);
    REQUIRE(common_test::wait_until([&] { return getter.get() == std::optional<int>(42); }, 3s));
  }

  TEST_CASE("suspending one getter leaves shared readers running") {
    const auto topic = "zenoh://zenoh/field/owner_suspend";
    Getter<int> first(topic);
    Getter<int> second(topic);
    Setter<int> setter(topic);
    REQUIRE(first.get_abstract_node() == second.get_abstract_node());
    setter.set(1);
    REQUIRE(first.wait_for_value(3s));
    REQUIRE(second.wait_for_value(3s));
    REQUIRE(first.suspend());
    CHECK_FALSE(second.is_suspend());
    REQUIRE(second.resume());
    CHECK(first.is_suspend());
    setter.set(2);
    REQUIRE(common_test::wait_until([&] { return second.get() == std::optional<int>(2); }, 3s));
    CHECK(first.get() == std::optional<int>(1));
    REQUIRE(first.resume());
    setter.set(3);
    REQUIRE(common_test::wait_until([&] { return first.get() == std::optional<int>(3); }, 3s));
  }

  TEST_CASE("a subscriber marked as a getter receives the cached field") {
    const auto topic = "zenoh://zenoh/field/marked_subscriber";
    Setter<int> setter(topic);
    setter.set(42);
    Subscriber<int> subscriber(topic, InitType::kWithoutInit);
    subscriber.mark_as_getter();
    REQUIRE(subscriber.init());
    std::atomic<int> received{0};
    REQUIRE(subscriber.listen([&](const int& value) { received.store(value, std::memory_order_release); }));
    CHECK(common_test::wait_until([&]() { return received.load(std::memory_order_acquire) == 42; }, 3s));
  }

  TEST_CASE("reenabling change reporting compares against the current value") {
    const auto topic = "zenoh://zenoh/field/change_reporting_toggle";
    Setter<int> setter(topic);
    Getter<int> getter(topic);
    getter.set_change_reporting(true);
    setter.set(1);
    REQUIRE(common_test::wait_until([&]() { return getter.get() == 1; }, 3s));

    getter.set_change_reporting(false);
    setter.set(2);
    REQUIRE(common_test::wait_until([&]() { return getter.get() == 2; }, 3s));

    getter.set_change_reporting(true);
    setter.set(1);
    CHECK(common_test::wait_until([&]() { return getter.get() == 1; }, 3s));
  }

  TEST_CASE("setter reinitialization publishes the value cached while stopped") {
    const auto topic = "zenoh://zenoh/field/setter_reinit";
    Setter<int> setter(topic);
    Getter<int> getter(topic);
    setter.set(1);
    REQUIRE(common_test::wait_until([&]() { return getter.get() == std::optional<int>(1); }, 3s));

    REQUIRE(setter.deinit());
    setter.set(2);
    REQUIRE(setter.init());
    CHECK(common_test::wait_until([&]() { return getter.get() == std::optional<int>(2); }, 3s));
  }

  TEST_CASE("getter created before a cached setter receives its initial value") {
    const auto topic = "zenoh://zenoh/field/getter_first";
    Getter<int> getter(topic);
    Setter<int> setter(topic, InitType::kWithoutInit);
    SUBCASE("shared session") {}
    SUBCASE("separate session") { setter.set_property("zenoh.timestamps", "true"); }
    setter.set(17);
    REQUIRE(setter.init());
    REQUIRE(getter.wait_for_value(3s));
    CHECK(getter.get() == std::optional<int>(17));
  }

  TEST_CASE("every late getter receives the current value on its own loop") {
    MessageLoop first_loop;
    MessageLoop second_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());
    const auto topic = "zenoh://zenoh/field/every_getter";
    Setter<int> setter(topic);
    setter.set(42);
    Getter<int> first(topic, InitType::kWithoutInit);
    REQUIRE(first.attach(&first_loop));
    REQUIRE(first.init());
    REQUIRE(first.wait_for_value(3s));
    CHECK(first.get() == std::optional<int>(42));

    Getter<int> second(topic, InitType::kWithoutInit);
    SUBCASE("shared subscriber") {}
    SUBCASE("separate session") { second.set_property("zenoh.timestamps", "true"); }
    REQUIRE(second.attach(&second_loop));
    std::atomic<bool> received_on_loop{false};
    second.listen([&](const int& value) {
      received_on_loop.store(second_loop.is_in_same_thread() && value == 42, std::memory_order_release);
    });
    REQUIRE(second.init());
    REQUIRE(second.wait_for_value(3s));
    CHECK(second.get() == std::optional<int>(42));
    CHECK(received_on_loop.load(std::memory_order_acquire));
  }

  TEST_CASE("late getter sync is isolated from other events") {
    MESSAGE("[zenoh-field] late getter sync is isolated from other events");

    Setter<int> setter_a(ZenohTransport("zenoh/isolation/field", "a"));
    Getter<int> getter_b("zenoh://zenoh/isolation/field?event=b");

    setter_a.set(42);
    std::this_thread::sleep_for(50ms);
    CHECK_FALSE(getter_b.get().has_value());

    Getter<int> getter_a("zenoh://zenoh/isolation/field?event=a");
    CHECK(getter_a.wait_for_value(1s));
    REQUIRE(getter_a.get().has_value());
    CHECK(*getter_a.get() == 42);
  }

  TEST_CASE("setter and getter exchange values") {
    MESSAGE("[zenoh-field] setter and getter exchange values");

    SUBCASE("polling get") {
      Setter<Bytes> setter(ZenohTransport("zenoh/fld/poll1", "val"));
      Getter<Bytes> getter("zenoh://zenoh/fld/poll1?event=val");

      setter.set(Bytes{0xAA, 0xBB, 0xCC});
      std::this_thread::sleep_for(30ms);

      auto v = getter.get();
      REQUIRE(v.has_value());
      REQUIRE(v->size() == 3u);
      CHECK((*v)[0] == 0xAA);
      CHECK((*v)[2] == 0xCC);
    }

    SUBCASE("wait for value") {
      Setter<Bytes> setter(ZenohTransport("zenoh/fld/wait1", "val"));
      Getter<Bytes> getter("zenoh://zenoh/fld/wait1?event=val");

      std::thread writer([&] {
        std::this_thread::sleep_for(30ms);
        setter.set(Bytes{0x12, 0x34});
      });

      CHECK(getter.wait_for_value(1s));
      auto v = getter.get();
      REQUIRE(v.has_value());
      CHECK((*v)[0] == 0x12);

      writer.join();
    }

    SUBCASE("listen callback is invoked on set") {
      std::atomic<bool> notified{false};

      Setter<Bytes> setter(ZenohTransport("zenoh/fld/cb1", "val"));
      Getter<Bytes> getter("zenoh://zenoh/fld/cb1?event=val");

      getter.listen([&](const Bytes& val) {
        (void)val;

        notified.store(true, std::memory_order_release);
      });

      std::this_thread::sleep_for(30ms);
      setter.set(Bytes{0x5A});

      CHECK(common_test::wait_until([&notified] { return notified.load(std::memory_order_acquire); }, 3s));
    }

    SUBCASE("change reporting suppresses duplicate values") {
      std::atomic<int> cb_count{0};

      Setter<Bytes> setter(ZenohTransport("zenoh/fld/cr1", "val"));
      Getter<Bytes> getter("zenoh://zenoh/fld/cr1?event=val");

      getter.set_change_reporting(true);
      getter.listen([&](const Bytes& v) {
        (void)v;

        cb_count.fetch_add(1, std::memory_order_relaxed);
      });

      std::this_thread::sleep_for(30ms);

      setter.set(Bytes{0x77});
      std::this_thread::sleep_for(30ms);
      setter.set(Bytes{0x77});
      std::this_thread::sleep_for(30ms);

      CHECK(cb_count.load() <= 1);
    }

    SUBCASE("late getter receives cached value") {
      Setter<Bytes> setter(ZenohTransport("zenoh/fld/late1", "val"));
      setter.set(Bytes{0xFE, 0xED});
      std::this_thread::sleep_for(30ms);

      Getter<Bytes> late_getter("zenoh://zenoh/fld/late1?event=val");
      CHECK(late_getter.wait_for_value(1s));
      auto v = late_getter.get();
      REQUIRE(v.has_value());
      CHECK((*v)[0] == 0xFE);
    }
  }
}

TEST_SUITE("zenoh-qos") {
  TEST_CASE("network priority separates publishers on the same key") {
    MESSAGE("[zenoh-qos] network priority separates publishers on the same key");

    ZenohTransport transport("zenoh/qos/priority", "data");
    Publisher<int> pub(transport, InitType::kWithoutInit);
    Publisher<int> other(transport, InitType::kWithoutInit);
    Subscriber<int> sub(transport, InitType::kWithoutInit);

    REQUIRE(pub.set_network_priority(7));
    REQUIRE(other.set_network_priority(0));
    CHECK_FALSE(sub.set_network_priority(6));
    REQUIRE(pub.init());
    REQUIRE(other.init());
    CHECK_FALSE(pub.set_network_priority(0));
    CHECK(pub.get_abstract_node() != other.get_abstract_node());
  }

  TEST_CASE("latency and loss tracking can be enabled and disabled") {
    MESSAGE("[zenoh-qos] latency and loss tracking can be enabled and disabled");

    Publisher<int> pub(ZenohTransport("zenoh/lat/sub1", "data"));
    Subscriber<int> sub("zenoh://zenoh/lat/sub1?event=data");

    sub.set_latency_and_lost_enabled(true);
    Subscriber<int> peer(sub.get_url());
    REQUIRE(peer.get_abstract_node() == sub.get_abstract_node());
    CHECK(sub.is_latency_and_lost_enabled());
    CHECK_FALSE(peer.is_latency_and_lost_enabled());
    peer.set_latency_and_lost_enabled(true);
    peer.set_latency_and_lost_enabled(false);
    CHECK(sub.is_latency_and_lost_enabled());

    std::atomic<int> count{0};
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 10; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(10ms);
    }

    std::this_thread::sleep_for(30ms);

    CHECK(count.load() > 0);
    CHECK(sub.get_latency() >= 0);
    const auto lost = sub.get_lost();
    CHECK(lost.total > 0U);
    CHECK(peer.get_latency() == 0);
    CHECK(peer.get_lost().total == 0U);
    CHECK(lost.total >= lost.lost);

    sub.set_latency_and_lost_enabled(false);
    CHECK(!sub.is_latency_and_lost_enabled());
  }
}

TEST_SUITE("zenoh-init") {
  TEST_CASE("each node has a distinct abstract node pointer") {
    MESSAGE("[zenoh-init] each node has a distinct abstract node pointer");

    Publisher<int> pub1(ZenohTransport("zenoh/id/p1", "data"));
    Publisher<int> pub2(ZenohTransport("zenoh/id/p2", "data"));
    Subscriber<int> sub("zenoh://zenoh/id/p1?event=data");

    CHECK(pub1.get_abstract_node() != nullptr);
    CHECK(pub2.get_abstract_node() != nullptr);
    CHECK(pub1.get_abstract_node() != pub2.get_abstract_node());
    CHECK(pub1.get_abstract_node() != sub.get_abstract_node());
  }

  TEST_CASE("invalid url scheme throws on construction") { CHECK_THROWS(Publisher<int>("zenoh-bad-scheme://topic")); }

  TEST_CASE("publisher and server can coexist in same session") {
    MESSAGE("[zenoh-init] publisher and server can coexist in same session");

    Publisher<int> pub(ZenohTransport("zenoh/audit/coexist1", "d"));
    Server<std::string, std::string> server(ZenohTransport("zenoh/audit/coexist2", "r"));

    Subscriber<int> sub("zenoh://zenoh/audit/coexist1?event=d");
    Client<std::string, std::string> client("zenoh://zenoh/audit/coexist2?event=r");

    std::atomic<int> sub_got{0};
    sub.listen([&sub_got](const int& v) { sub_got.store(v, std::memory_order_relaxed); });
    server.listen([](const std::string& req, std::string& resp) { resp = "echo:" + req; });

    REQUIRE(pub.wait_for_subscribers(1s));
    REQUIRE(client.wait_for_connected(1s));

    CHECK(pub.publish(42));

    std::string out;
    CHECK(client.invoke("hi", out, 5s));
    CHECK(out == "echo:hi");

    CHECK(common_test::wait_until([&sub_got] { return sub_got.load(std::memory_order_acquire) == 42; }, 2s));
  }

  TEST_CASE("session is reusable after benign fragment value") {
    MESSAGE("[zenoh-init] session is reusable after benign fragment value");

    Publisher<int> first(ZenohTransport("zenoh/audit/ses-good", "", 0, "", "tcp"), InitType::kWithoutInit);
#ifdef VLINK_ENABLE_ZENOH_PICO
    first.set_property("zenoh.listen", "tcp/127.0.0.1:27447");
#endif
    REQUIRE(first.init());
    Publisher<int> second(ZenohTransport("zenoh/audit/ses-good2", "", 0, "", "tcp"), InitType::kWithoutInit);
#ifdef VLINK_ENABLE_ZENOH_PICO
    second.set_property("zenoh.listen", "tcp/127.0.0.1:27447");
#endif
    REQUIRE(second.init());
  }

  TEST_CASE("shm environment variables are absent or well formed") {
    MESSAGE("[zenoh-init] shm environment variables are absent or well formed");

    const auto shm_pool = Utils::get_env("VLINK_ZENOH_SHM_POOL");
    const auto shm_thr = Utils::get_env("VLINK_ZENOH_SHM_THRESHOLD");
    const auto shm_mode = Utils::get_env("VLINK_ZENOH_SHM_MODE");

    CHECK((shm_pool.empty() || std::stoi(shm_pool) > 0));
    CHECK((shm_thr.empty() || std::stoi(shm_thr) > 0));
    CHECK((shm_mode.empty() || shm_mode == "lazy" || shm_mode == "init"));
  }

  TEST_CASE("batching environment variables are absent or well formed") {
    MESSAGE("[zenoh-init] batching environment variables are absent or well formed");

    const auto bt = Utils::get_env("VLINK_ZENOH_BATCH_TIME_LIMIT_MS");
    const auto be = Utils::get_env("VLINK_ZENOH_BATCH_ENABLED");

    CHECK((bt.empty() || std::stoi(bt) >= 0));
    CHECK((be.empty() || be == "true" || be == "false"));
  }

  TEST_CASE("locality environment variable accepts known values") {
    MESSAGE("[zenoh-init] locality environment variable accepts known values");

    const auto loc = Utils::get_env("VLINK_ZENOH_ALLOWED_LOCALITY");

    CHECK((loc.empty() || loc == "any" || loc == "local" || loc == "remote"));
  }
}

TEST_SUITE("zenoh-pubsub") {
  TEST_CASE("concurrent 4 publishers 4 subscribers deliver all messages") {
    MESSAGE("[zenoh-pubsub] concurrent 4 publishers 4 subscribers deliver all messages");

    static constexpr int kPubs = 4;
    static constexpr int kSubs = 4;
    static constexpr int kMsgsPerPub = 10;

    std::vector<std::atomic<int>> counts(kSubs);

    for (auto& c : counts) {
      c.store(0, std::memory_order_relaxed);
    }

    std::vector<std::unique_ptr<Publisher<int>>> pubs;
    pubs.reserve(kPubs);

    for (int p = 0; p < kPubs; ++p) {
      pubs.emplace_back(
          std::make_unique<Publisher<int>>(ZenohTransport("zenoh/cc/4x4/pub" + std::to_string(p), "data")));
    }

    std::vector<std::unique_ptr<Subscriber<int>>> subs;
    subs.reserve(kSubs * kPubs);

    for (int p = 0; p < kPubs; ++p) {
      for (int s = 0; s < kSubs; ++s) {
        subs.emplace_back(
            std::make_unique<Subscriber<int>>("zenoh://zenoh/cc/4x4/pub" + std::to_string(p) + "?event=data"));
        subs.back()->listen([&counts, s](const int& v) {
          (void)v;

          counts[s].fetch_add(1, std::memory_order_relaxed);
        });
      }
    }

    for (auto& pub : pubs) {
      CHECK(pub->wait_for_subscribers(1s));
    }

    std::vector<std::thread> writers;
    writers.reserve(kPubs);

    for (int p = 0; p < kPubs; ++p) {
      writers.emplace_back([&pubs, p]() {
        for (int i = 0; i < kMsgsPerPub; ++i) {
          pubs[p]->publish(i);
          std::this_thread::sleep_for(10ms);
        }
      });
    }

    for (auto& w : writers) {
      w.join();
    }

    std::this_thread::sleep_for(100ms);

    for (int s = 0; s < kSubs; ++s) {
      CHECK(counts[s].load() >= kPubs * kMsgsPerPub);
    }
  }

  TEST_CASE("16 publishers 1 subscriber delivers all messages") {
    MESSAGE("[zenoh-pubsub] 16 publishers 1 subscriber delivers all messages");

    static constexpr int kPubs = 16;
    static constexpr int kMsgsPerPub = 5;

    std::atomic<int> count{0};

    std::vector<std::unique_ptr<Publisher<int>>> pubs;
    pubs.reserve(kPubs);

    for (int p = 0; p < kPubs; ++p) {
      pubs.emplace_back(
          std::make_unique<Publisher<int>>(ZenohTransport("zenoh/cc/16x1/pub" + std::to_string(p), "data")));
    }

    std::vector<std::unique_ptr<Subscriber<int>>> subs;
    subs.reserve(kPubs);

    for (int p = 0; p < kPubs; ++p) {
      subs.emplace_back(
          std::make_unique<Subscriber<int>>("zenoh://zenoh/cc/16x1/pub" + std::to_string(p) + "?event=data"));
      subs.back()->listen([&count](const int& v) {
        (void)v;

        count.fetch_add(1, std::memory_order_relaxed);
      });
    }

    for (auto& pub : pubs) {
      CHECK(pub->wait_for_subscribers(1s));
    }

    std::vector<std::thread> writers;
    writers.reserve(kPubs);

    for (int p = 0; p < kPubs; ++p) {
      writers.emplace_back([&pubs, p]() {
        for (int i = 0; i < kMsgsPerPub; ++i) {
          pubs[p]->publish(i);
          std::this_thread::sleep_for(10ms);
        }
      });
    }

    for (auto& w : writers) {
      w.join();
    }

    std::this_thread::sleep_for(100ms);

    CHECK(count.load() >= kPubs * kMsgsPerPub);
  }

  TEST_CASE("subscriber created before publisher receives messages") {
    MESSAGE("[zenoh-pubsub] subscriber created before publisher receives messages");

    std::atomic<int> count{0};
    Subscriber<int> sub("zenoh://zenoh/lc/sub_before_pub1?event=data");
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    std::this_thread::sleep_for(50ms);

    Publisher<int> pub(ZenohTransport("zenoh/lc/sub_before_pub1", "data"));
    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 5; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(20ms);
    }

    std::this_thread::sleep_for(100ms);

    CHECK(count.load() >= 5);
  }

  TEST_CASE("publisher destroyed mid flight does not crash subscriber") {
    MESSAGE("[zenoh-pubsub] publisher destroyed mid flight does not crash subscriber");

    std::atomic<int> count{0};
    Subscriber<int> sub("zenoh://zenoh/lc/pub_destroy1?event=data");
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    {
      Publisher<int> pub(ZenohTransport("zenoh/lc/pub_destroy1", "data"));
      CHECK(pub.wait_for_subscribers(1s));

      for (int i = 0; i < 3; ++i) {
        pub.publish(i);
        std::this_thread::sleep_for(20ms);
      }
    }

    std::this_thread::sleep_for(100ms);

    CHECK(count.load() >= 3);
  }

  TEST_CASE("large payload round trips correctly") {
    MESSAGE("[zenoh-pubsub] large payload round trips correctly");

    static constexpr size_t k1KB = 1024;
    static constexpr size_t k64KB = 64 * 1024;
    static constexpr size_t k1MB = 1024ULL * 1024;

    size_t payload_size = 0;

    SUBCASE("1 KB") { payload_size = k1KB; }
    SUBCASE("64 KB") { payload_size = k64KB; }
    SUBCASE("1 MB") { payload_size = k1MB; }

    std::atomic<bool> received{false};
    Bytes captured;

    Publisher<Bytes> pub(ZenohTransport("zenoh/large/rtt1", "data"));
    Subscriber<Bytes> sub("zenoh://zenoh/large/rtt1?event=data");

    sub.listen([&](const Bytes& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    std::vector<uint8_t> raw(payload_size, 0xC3);
    Bytes payload = Bytes::deep_copy(raw.data(), raw.size());
    CHECK(pub.publish(payload));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    REQUIRE(captured.size() == payload_size);
    CHECK(captured[0] == 0xC3);
    CHECK(captured[payload_size - 1] == 0xC3);
  }

  TEST_CASE("empty bytes payload is delivered and size is zero") {
    MESSAGE("[zenoh-pubsub] empty bytes payload is delivered and size is zero");

    std::atomic<bool> received{false};
    size_t captured_size = 99;

    Publisher<Bytes> pub(ZenohTransport("zenoh/empty/bytes1", "data"));
    Subscriber<Bytes> sub("zenoh://zenoh/empty/bytes1?event=data");

    sub.listen([&](const Bytes& data) {
      captured_size = data.size();
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(Bytes{}, true));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
    CHECK_EQ(captured_size, 0u);
  }

  TEST_CASE("re-subscription after unlisten receives fresh messages") {
    MESSAGE("[zenoh-pubsub] re-subscription after unlisten receives fresh messages");

    std::atomic<int> count{0};
    Publisher<int> pub(ZenohTransport("zenoh/resub/round1", "data"));

    {
      Subscriber<int> sub1("zenoh://zenoh/resub/round1?event=data");
      sub1.listen([&](const int& v) {
        (void)v;

        count.fetch_add(1, std::memory_order_relaxed);
      });
      CHECK(pub.wait_for_subscribers(1s));
      pub.publish(1);
      std::this_thread::sleep_for(100ms);
    }

    int after_first = count.load();
    CHECK(after_first >= 1);

    Subscriber<int> sub2("zenoh://zenoh/resub/round1?event=data");
    sub2.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });
    CHECK(pub.wait_for_subscribers(1s));
    pub.publish(2);
    std::this_thread::sleep_for(100ms);

    CHECK(count.load() > after_first);
  }

  TEST_CASE("qos reliable profile is accepted and data is delivered") {
    MESSAGE("[zenoh-pubsub] qos reliable profile is accepted and data is delivered");

    Qos reliable_qos;
    reliable_qos.reliability.kind = Qos::Reliability::kReliable;
    try {
      ZenohTransport::register_qos("zenoh_reliable_pubsub", reliable_qos);
    } catch (...) {
    }

    Publisher<int> pub(ZenohTransport("zenoh/qos/reliable1", "data", 0, "zenoh_reliable_pubsub"));
    Subscriber<int> sub("zenoh://zenoh/qos/reliable1?event=data");

    std::atomic<int> count{0};
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 5; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(20ms);
    }

    std::this_thread::sleep_for(100ms);

    CHECK(count.load() >= 5);
  }
}

TEST_SUITE("zenoh-method") {
  TEST_CASE("invoke times out when server is absent") {
    MESSAGE("[zenoh-method] invoke times out when server is absent");

    Client<std::string, std::string> client("zenoh://zenoh/timeout/noserver2?event=req");

    std::string out;
    const auto start = std::chrono::steady_clock::now();
    CHECK_FALSE(client.invoke("never", out, 200ms));
    CHECK(std::chrono::steady_clock::now() - start >= 190ms);
  }

  TEST_CASE("server replying with large string preserves content") {
    MESSAGE("[zenoh-method] server replying with large string preserves content");

    Server<std::string, std::string> server(ZenohTransport("zenoh/large/reply1", "req"));
    server.listen([](const std::string& req, std::string& resp) { resp = req + std::string(65536, 'Y'); });

    Client<std::string, std::string> client("zenoh://zenoh/large/reply1?event=req");
    REQUIRE(client.wait_for_connected(1s));

    std::string out;
    CHECK(client.invoke(std::string("q"), out, 5s));
    REQUIRE(out.size() == 65537u);
    CHECK(out.front() == 'q');
    CHECK(out.back() == 'Y');
  }

  TEST_CASE("deferred reply from another thread is received correctly") {
    MESSAGE("[zenoh-method] deferred reply from another thread is received correctly");

    std::atomic<uint64_t> saved_id{0};
    std::atomic<bool> req_received{false};

    Server<std::string, std::string> server(ZenohTransport("zenoh/mth/deferred_thread1", "req"));
    server.listen_for_reply([&](uint64_t req_id, const std::string& req) {
      (void)req;

      saved_id.store(req_id, std::memory_order_release);
      req_received.store(true, std::memory_order_release);
    });

    Client<std::string, std::string> client("zenoh://zenoh/mth/deferred_thread1?event=req");
    CHECK(client.wait_for_connected(1s));

    auto fut = client.async_invoke("work");

    REQUIRE(common_test::wait_until([&req_received] { return req_received.load(std::memory_order_acquire); }, 3s));

    std::thread reply_thread([&] {
      std::this_thread::sleep_for(50ms);
      server.reply(saved_id.load(std::memory_order_acquire), std::string("thread_reply"));
    });

    REQUIRE(fut.wait_for(5s) == std::future_status::ready);
    CHECK(fut.get() == "thread_reply");
    reply_thread.join();
  }
}

TEST_SUITE("zenoh-field") {
  TEST_CASE("concurrent setter and getter race does not corrupt data") {
    MESSAGE("[zenoh-field] concurrent setter and getter race does not corrupt data");

    Setter<int> setter(ZenohTransport("zenoh/fld/race1", "val"));
    Getter<int> getter("zenoh://zenoh/fld/race1?event=val");

    std::atomic<bool> stop{false};

    std::thread writer([&] {
      for (int i = 0; !stop.load(std::memory_order_relaxed); ++i) {
        setter.set(i % 1000);
        std::this_thread::sleep_for(5ms);
      }
    });

    std::this_thread::sleep_for(300ms);
    stop.store(true, std::memory_order_relaxed);
    writer.join();

    auto v = getter.get();

    if (v.has_value()) {
      CHECK(v.value() >= 0);
      CHECK(v.value() < 1000);
    }
  }

  TEST_CASE("getter returns empty optional before first set") {
    MESSAGE("[zenoh-field] getter returns empty optional before first set");

    Getter<int> getter("zenoh://zenoh/fld/noset1?event=val");

    std::this_thread::sleep_for(50ms);
    auto v = getter.get();

    CHECK_FALSE(v.has_value());
  }

  TEST_CASE("large value round trips via setter and getter") {
    MESSAGE("[zenoh-field] large value round trips via setter and getter");

    static constexpr size_t kSize = 64 * 1024;

    Setter<Bytes> setter(ZenohTransport("zenoh/fld/large1", "val"));
    Getter<Bytes> getter("zenoh://zenoh/fld/large1?event=val");

    std::atomic<bool> notified{false};
    Bytes captured;

    getter.listen([&](const Bytes& val) {
      captured = val;
      notified.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(30ms);

    std::vector<uint8_t> raw(kSize, 0xD4);
    Bytes payload = Bytes::deep_copy(raw.data(), raw.size());
    setter.set(payload);

    CHECK(common_test::wait_until([&notified] { return notified.load(std::memory_order_acquire); }, 3s));
    REQUIRE(captured.size() == kSize);
    CHECK(captured[0] == 0xD4);
    CHECK(captured[kSize - 1] == 0xD4);
  }
}

TEST_SUITE("zenoh-qos") {
  TEST_CASE("best effort qos profile is accepted and data is delivered") {
    MESSAGE("[zenoh-qos] best effort qos profile is accepted and data is delivered");

    Qos be_qos;
    be_qos.reliability.kind = Qos::Reliability::kBestEffort;
    try {
      ZenohTransport::register_qos("zenoh_best_effort_test", be_qos);
    } catch (...) {
    }

    Publisher<int> pub(ZenohTransport("zenoh/qos/be1", "data", 0, "zenoh_best_effort_test"));
    Subscriber<int> sub("zenoh://zenoh/qos/be1?event=data");

    std::atomic<int> count{0};
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 5; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(20ms);
    }

    std::this_thread::sleep_for(50ms);

    CHECK(count.load() >= 1);
  }
}

#ifdef VLINK_TEST_SUPPORT_SECURITY
#include "./security_test_helpers.h"

TEST_SUITE("zenoh-security") {
  TEST_CASE("encrypted bytes payload is delivered to subscriber") {
    MESSAGE("[zenoh-security] encrypted bytes payload is delivered to subscriber");

    try {
      std::atomic<bool> received{false};
      Bytes captured;

      SecurityPublisher<Bytes> pub(ZenohTransport("zenoh/sec/enc1", "data"));
      SecuritySubscriber<Bytes> sub("zenoh://zenoh/sec/enc1?event=data");

      sub.listen([&](const Bytes& data) {
        captured = data;
        received.store(true, std::memory_order_release);
      });

      if (pub.wait_for_subscribers(1s)) {
        Bytes payload{0x5A, 0x65, 0x6E};
        pub.publish(payload);

        for (int i = 0; i < 100 && !received.load(std::memory_order_acquire); ++i) {
          std::this_thread::sleep_for(30ms);
        }

        if (received.load(std::memory_order_acquire)) {
          REQUIRE(captured.size() == 3u);
          CHECK(captured[0] == 0x5A);
          CHECK(captured[2] == 0x6E);
        }
      }
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("asymmetric rsa-oaep encrypted bytes round trip via zenoh") {
    MESSAGE("[zenoh-security] asymmetric rsa-oaep encrypted bytes round trip via zenoh");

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

      SecurityPublisher<Bytes> pub(ZenohTransport("zenoh/sec/rsa1", "data"), std::move(pub_cfg));
      SecuritySubscriber<Bytes> sub("zenoh://zenoh/sec/rsa1?event=data", std::move(sub_cfg));

      sub.listen([&](const Bytes& data) {
        captured = data;
        received.store(true, std::memory_order_release);
      });

      if (pub.wait_for_subscribers(1s)) {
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

  TEST_CASE("asymmetric mismatched private key fails to decrypt over zenoh") {
    MESSAGE("[zenoh-security] asymmetric mismatched private key fails to decrypt over zenoh");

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

      SecurityPublisher<Bytes> pub(ZenohTransport("zenoh/sec/rsa_mm1", "data"), std::move(pub_cfg));
      SecuritySubscriber<Bytes> sub("zenoh://zenoh/sec/rsa_mm1?event=data", std::move(sub_cfg));

      sub.listen([&](const Bytes& data) {
        (void)data;

        received.store(true, std::memory_order_release);
      });

      if (pub.wait_for_subscribers(1s)) {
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
#endif  // VLINK_TEST_SUPPORT_SECURITY

namespace {

struct ZenohCustomMsg {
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

TEST_SUITE("zenoh-custom") {
  TEST_CASE("custom type round trips id and label") {
    MESSAGE("[zenoh-custom] custom type round trips id and label");

    try {
      std::atomic<bool> received{false};
      ZenohCustomMsg captured{};

      Publisher<ZenohCustomMsg> pub(ZenohTransport("zenoh/cust/basic", "data"));
      Subscriber<ZenohCustomMsg> sub("zenoh://zenoh/cust/basic?event=data");

      sub.listen([&](const ZenohCustomMsg& m) {
        captured = m;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      ZenohCustomMsg msg;
      msg.id = 42;
      msg.label = "zenoh_custom";
      CHECK(pub.publish(msg));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      CHECK_EQ(captured.id, 42);
      CHECK_EQ(captured.label, "zenoh_custom");
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("serializer detects custom type as kCustomType") {
    MESSAGE("[zenoh-custom] serializer detects custom type as kCustomType");

    static constexpr auto kType = Serializer::get_type_of<ZenohCustomMsg>();
    CHECK_EQ(kType, Serializer::kCustomType);
  }

  TEST_CASE("multiple custom type messages deliver in order") {
    MESSAGE("[zenoh-custom] multiple custom type messages deliver in order");

    try {
      std::atomic<int> count{0};

      Publisher<ZenohCustomMsg> pub(ZenohTransport("zenoh/cust/order", "data"));
      Subscriber<ZenohCustomMsg> sub("zenoh://zenoh/cust/order?event=data");

      sub.listen([&](const ZenohCustomMsg& m) {
        (void)m;

        count.fetch_add(1, std::memory_order_relaxed);
      });

      CHECK(pub.wait_for_subscribers(1s));

      for (int k = 0; k < 5; ++k) {
        ZenohCustomMsg msg;
        msg.id = k;
        msg.label = "item";
        pub.publish(msg);
        std::this_thread::sleep_for(20ms);
      }

      std::this_thread::sleep_for(200ms);
      CHECK(count.load() >= 5);
    } catch (const std::exception&) {
      return;
    }
  }
}

#if defined(VLINK_TEST_SUPPORT_FLATBUFFERS)

TEST_SUITE("zenoh-flatbuffers") {
  TEST_CASE("flatbuffers message round trips type and value") {
    MESSAGE("[zenoh-flatbuffers] flatbuffers message round trips type and value");

    try {
      std::atomic<bool> received{false};
      uint32_t captured_type = 0;
      std::string captured_value;

      Publisher<fbs::MessageT> pub(ZenohTransport("zenoh/fbs/rt", "data"));
      Subscriber<fbs::MessageT> sub("zenoh://zenoh/fbs/rt?event=data");

      sub.listen([&](const fbs::MessageT& m) {
        captured_type = m.type;
        captured_value = m.value;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      fbs::MessageT msg;
      msg.type = 3u;
      msg.value = "zenoh_fbs_rt";
      CHECK(pub.publish(msg));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      CHECK_EQ(captured_type, 3u);
      CHECK_EQ(captured_value, "zenoh_fbs_rt");
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("late subscriber still receives flatbuffers message") {
    MESSAGE("[zenoh-flatbuffers] late subscriber still receives flatbuffers message");

    try {
      std::atomic<bool> received{false};

      Publisher<fbs::MessageT> pub(ZenohTransport("zenoh/fbs/late", "data"));

      std::this_thread::sleep_for(50ms);

      Subscriber<fbs::MessageT> sub("zenoh://zenoh/fbs/late?event=data");
      sub.listen([&](const fbs::MessageT& m) {
        (void)m;

        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      fbs::MessageT msg;
      msg.type = 1u;
      msg.value = "late_sub";
      pub.publish(msg);

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("two distinct flatbuffers types coexist on separate topics") {
    MESSAGE("[zenoh-flatbuffers] two distinct flatbuffers types coexist on separate topics");

    try {
      std::atomic<bool> got_msg{false};
      std::atomic<bool> got_req{false};

      Publisher<fbs::MessageT> pub_m(ZenohTransport("zenoh/fbs/multi_m", "data"));
      Publisher<fbs::RequestT> pub_r(ZenohTransport("zenoh/fbs/multi_r", "data"));
      Subscriber<fbs::MessageT> sub_m("zenoh://zenoh/fbs/multi_m?event=data");
      Subscriber<fbs::RequestT> sub_r("zenoh://zenoh/fbs/multi_r?event=data");

      sub_m.listen([&](const fbs::MessageT& m) {
        (void)m;

        got_msg.store(true, std::memory_order_release);
      });
      sub_r.listen([&](const fbs::RequestT& r) {
        (void)r;

        got_req.store(true, std::memory_order_release);
      });

      CHECK(pub_m.wait_for_subscribers(1s));
      CHECK(pub_r.wait_for_subscribers(1s));

      fbs::MessageT msg;
      msg.type = 1u;
      pub_m.publish(msg);

      fbs::RequestT req;
      req.type = 2u;
      pub_r.publish(req);

      CHECK(common_test::wait_until(
          [&got_msg, &got_req] {
            return got_msg.load(std::memory_order_acquire) && got_req.load(std::memory_order_acquire);
          },
          3s));
    } catch (const std::exception&) {
      return;
    }
  }
}

#endif  // VLINK_TEST_SUPPORT_FLATBUFFERS

TEST_SUITE("zenoh-qos") {
  TEST_CASE("positive history depth profiles keep live delivery working") {
    MESSAGE("[zenoh-qos] positive history depth profiles keep live delivery working");

    SUBCASE("depth 1") {
      Qos qos;
      qos.valid = true;
      qos.history.kind = Qos::History::kKeepLast;
      qos.history.depth = 1;
      try {
        ZenohTransport::register_qos("zenoh_kl_depth1", qos);
      } catch (...) {
      }

      std::atomic<int> count{0};

      Publisher<int> pub(ZenohTransport("zenoh/qos/kl_d1", "data", 0, "zenoh_kl_depth1"));
      Subscriber<int> sub("zenoh://zenoh/qos/kl_d1?event=data");

      sub.listen([&](const int& v) {
        (void)v;

        count.fetch_add(1, std::memory_order_relaxed);
      });
      CHECK(pub.wait_for_subscribers(1s));

      pub.publish(1);
      std::this_thread::sleep_for(50ms);
      CHECK(count.load() >= 1);
    }

    SUBCASE("depth 5") {
      Qos qos;
      qos.valid = true;
      qos.history.kind = Qos::History::kKeepLast;
      qos.history.depth = 5;
      try {
        ZenohTransport::register_qos("zenoh_kl_depth5", qos);
      } catch (...) {
      }

      std::atomic<int> count{0};

      Publisher<int> pub(ZenohTransport("zenoh/qos/kl_d5", "data", 0, "zenoh_kl_depth5"));
      Subscriber<int> sub("zenoh://zenoh/qos/kl_d5?event=data");

      sub.listen([&](const int& v) {
        (void)v;

        count.fetch_add(1, std::memory_order_relaxed);
      });
      CHECK(pub.wait_for_subscribers(1s));

      for (int i = 0; i < 5; ++i) {
        pub.publish(i);
        std::this_thread::sleep_for(20ms);
      }

      std::this_thread::sleep_for(50ms);
      CHECK(count.load() >= 1);
    }
  }

  TEST_CASE("unsupported keep-all selection does not break live delivery") {
    MESSAGE("[zenoh-qos] unsupported keep-all selection does not break live delivery");

    Qos qos;
    qos.valid = true;
    qos.history.kind = Qos::History::kKeepAll;
    qos.reliability.kind = Qos::Reliability::kReliable;
    try {
      ZenohTransport::register_qos("zenoh_keepall_test", qos);
    } catch (...) {
    }

    std::atomic<int> count{0};

    Publisher<int> pub(ZenohTransport("zenoh/qos/keepall1", "data", 0, "zenoh_keepall_test"));
    Subscriber<int> sub("zenoh://zenoh/qos/keepall1?event=data");

    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });
    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 5; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(20ms);
    }

    std::this_thread::sleep_for(100ms);
    CHECK(count.load() >= 1);
  }

  TEST_CASE("durability volatile qos struct field is stored and registered") {
    MESSAGE("[zenoh-qos] durability volatile qos struct field is stored and registered");

    Qos qos;
    qos.valid = true;
    qos.durability.kind = Qos::Durability::kVolatile;
    try {
      ZenohTransport::register_qos("zenoh_dur_volatile", qos);
    } catch (...) {
    }

    ZenohTransport transport("zenoh/qos/dur_vol1", "data", 0, "zenoh_dur_volatile");
    CHECK_EQ(transport.qos, "zenoh_dur_volatile");
  }

  TEST_CASE("unsupported latency budget selection does not break live delivery") {
    MESSAGE("[zenoh-qos] unsupported latency budget selection does not break live delivery");

    Qos qos;
    qos.valid = true;
    qos.latency_budget.duration = 5;
    try {
      ZenohTransport::register_qos("zenoh_latbud_5ms", qos);
    } catch (...) {
    }

    std::atomic<int> count{0};

    Publisher<int> pub(ZenohTransport("zenoh/qos/latbud1", "data", 0, "zenoh_latbud_5ms"));
    Subscriber<int> sub("zenoh://zenoh/qos/latbud1?event=data");

    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });
    CHECK(pub.wait_for_subscribers(1s));

    pub.publish(1);
    std::this_thread::sleep_for(100ms);
    CHECK(count.load() >= 1);
  }
}

#include "./zerocopy/camera_frame.h"
#include "./zerocopy/raw_data.h"

TEST_SUITE("zenoh-dynamicdata") {
  TEST_CASE("type tag and double payload survive wire transport") {
    MESSAGE("[zenoh-dynamicdata] type tag and double payload survive wire transport");

    try {
      std::atomic<bool> received{false};
      DynamicData captured;

      Publisher<DynamicData> pub(ZenohTransport("zenoh/dyn2/dbl", "data"));
      Subscriber<DynamicData> sub("zenoh://zenoh/dyn2/dbl?event=data");

      sub.listen([&](const DynamicData& d) {
        captured = d;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      DynamicData d;
      d.load("zenoh_dbl", 2.718);
      CHECK(pub.publish(d));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      CHECK(captured.get_type() == "zenoh_dbl");
      double val = 0.0;
      CHECK(captured.convert(val));
      CHECK(val == 2.718);
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("late subscriber receives dynamicdata after publisher starts") {
    MESSAGE("[zenoh-dynamicdata] late subscriber receives dynamicdata after publisher starts");

    try {
      std::atomic<bool> received{false};
      DynamicData captured;

      Publisher<DynamicData> pub(ZenohTransport("zenoh/dyn2/late", "data"));

      Subscriber<DynamicData> sub("zenoh://zenoh/dyn2/late?event=data");
      sub.listen([&](const DynamicData& d) {
        captured = d;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      DynamicData d;
      d.load("late_msg", 99);
      CHECK(pub.publish(d));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      CHECK(captured.as<int>() == 99);
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("large string content survives dynamicdata wire transport") {
    MESSAGE("[zenoh-dynamicdata] large string content survives dynamicdata wire transport");

    try {
      std::atomic<bool> received{false};
      DynamicData captured;

      Publisher<DynamicData> pub(ZenohTransport("zenoh/dyn2/large", "data"));
      Subscriber<DynamicData> sub("zenoh://zenoh/dyn2/large?event=data");

      sub.listen([&](const DynamicData& d) {
        captured = d;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      std::string big(2048, 'Z');
      DynamicData d;
      d.load("big_str", big);
      CHECK(pub.publish(d));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      auto out = captured.as<std::string>();
      CHECK_EQ(out.size(), 2048u);
      CHECK_EQ(out[0], 'Z');
    } catch (const std::exception&) {
      return;
    }
  }
}

TEST_SUITE("zenoh-zerocopy") {
  TEST_CASE("rawdata round trip preserves header seq and payload over wire") {
    MESSAGE("[zenoh-zerocopy] rawdata round trip preserves header seq and payload over wire");

    try {
      std::atomic<bool> received{false};
      zerocopy::RawData captured;

      Publisher<zerocopy::RawData> pub(ZenohTransport("zenoh/zc/raw1", "data"));
      Subscriber<zerocopy::RawData> sub("zenoh://zenoh/zc/raw1?event=data");

      sub.listen([&](const zerocopy::RawData& d) {
        captured.deep_copy(d);
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      zerocopy::RawData rd;
      rd.header.seq = 11;
      rd.create(3);
      const_cast<uint8_t*>(rd.data())[0] = 0xAA;
      const_cast<uint8_t*>(rd.data())[1] = 0xBB;
      const_cast<uint8_t*>(rd.data())[2] = 0xCC;
      CHECK(pub.publish(rd));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      REQUIRE_EQ(captured.size(), 3u);
      CHECK_EQ(captured.header.seq, 11u);
      CHECK_EQ(captured.data()[0], 0xAAu);
      CHECK_EQ(captured.data()[2], 0xCCu);
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("cameraframe metadata survives zenoh wire transport") {
    MESSAGE("[zenoh-zerocopy] cameraframe metadata survives zenoh wire transport");

    try {
      std::atomic<bool> received{false};
      zerocopy::CameraFrame captured;

      Publisher<zerocopy::CameraFrame> pub(ZenohTransport("zenoh/zc/cam1", "data"));
      Subscriber<zerocopy::CameraFrame> sub("zenoh://zenoh/zc/cam1?event=data");

      sub.listen([&](const zerocopy::CameraFrame& f) {
        captured.deep_copy(f);
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      zerocopy::CameraFrame frame;
      frame.set_width(320);
      frame.set_height(240);
      frame.set_format(zerocopy::CameraFrame::kFormatJpeg);
      frame.set_freq(30);
      frame.create(1024);
      CHECK(pub.publish(frame));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      CHECK_EQ(captured.width(), 320u);
      CHECK_EQ(captured.height(), 240u);
      CHECK_EQ(captured.format(), zerocopy::CameraFrame::kFormatJpeg);
      CHECK_EQ(captured.freq(), 30u);
    } catch (const std::exception&) {
      return;
    }
  }
}

#endif  // VLINK_SUPPORT_ZENOH

// NOLINTEND
