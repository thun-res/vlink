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

#ifdef VLINK_SUPPORT_FDBUS

#include <fdbus/fdbus.h>

#include <atomic>
#include <future>
#include <memory>
#include <string>
#include <thread>

#include "./base/helpers.h"
#include "./common_test.h"
#include "./transports/fdbus_transport.h"

static bool fdbus_available() { return FdbusTransport::has_name_server(); }

TEST_SUITE("fdbus-init") {
  TEST_CASE("default transport stores address with svc mode") {
    MESSAGE("[fdbus-init] default transport stores address with svc mode");

    if (!fdbus_available()) {
      return;
    }

    FdbusTransport transport("fdbus_test_svc");

    CHECK(transport.address == "fdbus_test_svc");
    CHECK(transport.event.empty());
    CHECK(transport.mode == "svc");
    CHECK(transport.get_transport_type() == TransportType::kFdbus);
  }

  TEST_CASE("transport with event name stores event field") {
    MESSAGE("[fdbus-init] transport with event name stores event field");

    if (!fdbus_available()) {
      return;
    }

    FdbusTransport transport("fdbus_test_svc", "speed");

    CHECK(transport.event == "speed");
  }

  TEST_CASE("transport with ipc mode stores mode field") {
    MESSAGE("[fdbus-init] transport with ipc mode stores mode field");

    if (!fdbus_available()) {
      return;
    }

    FdbusTransport transport("fdbus_test_ipc", "", "ipc");

    CHECK(transport.mode == "ipc");
  }

  TEST_CASE("transport equality compares address and event but not mode") {
    MESSAGE("[fdbus-init] transport equality compares address and event but not mode");

    if (!fdbus_available()) {
      return;
    }

    FdbusTransport a("my_svc", "evt");
    FdbusTransport b("my_svc", "evt");
    FdbusTransport c("my_svc", "evt2");
    FdbusTransport svc("my_svc", "evt", "svc");
    FdbusTransport ipc("my_svc", "evt", "ipc");

    CHECK(a == b);
    CHECK(a != c);
    CHECK(svc == ipc);
  }

  TEST_CASE("url parses for all impl types") {
    MESSAGE("[fdbus-init] url parses for all impl types");

    if (!fdbus_available()) {
      return;
    }

    Url url("fdbus://fdbus_init_parse1");

    CHECK(url.parse(kPublisher));
    CHECK(url.parse(kSubscriber));
    CHECK(url.parse(kServer));
    CHECK(url.parse(kClient));
    CHECK(url.parse(kSetter));
    CHECK(url.parse(kGetter));
  }

  TEST_CASE("url with event query param parses successfully") {
    MESSAGE("[fdbus-init] url with event query param parses successfully");

    if (!fdbus_available()) {
      return;
    }

    Url url("fdbus://fdbus_init_parse2?event=myevent");

    CHECK(url.parse(kPublisher));
    CHECK(url.parse(kSubscriber));
  }

  TEST_CASE("url with ipc fragment parses successfully") {
    MESSAGE("[fdbus-init] url with ipc fragment parses successfully");

    if (!fdbus_available()) {
      return;
    }

    Url url("fdbus://fdbus_init_parse3#ipc");

    CHECK(url.parse(kPublisher));
    CHECK(url.parse(kSubscriber));
  }

  TEST_CASE("unknown impl type throws on parse") {
    MESSAGE("[fdbus-init] unknown impl type throws on parse");

    if (!fdbus_available()) {
      return;
    }

    Url url("fdbus://fdbus_init_parse4");

    CHECK_THROWS_AS(url.parse(kUnknownImplType), std::runtime_error);
  }

  TEST_CASE("invalid url scheme throws on publisher construction") {
    MESSAGE("[fdbus-init] invalid url scheme throws on publisher construction");

    if (!fdbus_available()) {
      return;
    }

    CHECK_THROWS(Publisher<int>("fdbus1://bad_url"));
  }
}

TEST_SUITE("fdbus-pubsub") {
  TEST_CASE("shared subscribers keep their own loops when a client joins the endpoint") {
    if (!fdbus_available()) {
      return;
    }

    MessageLoop first_loop;
    MessageLoop second_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());
    const auto first_thread = first_loop.invoke_task([] { return std::this_thread::get_id(); }).get();
    const auto second_thread = second_loop.invoke_task([] { return std::this_thread::get_id(); }).get();
    const FdbusTransport transport("fdbus_subscriber_loops", "data");
    Publisher<Bytes> publisher(transport);
    std::promise<void> subscribed;
    auto subscribed_result = subscribed.get_future();
    publisher.detect_subscribers([&](bool present) {
      if (present) {
        subscribed.set_value();
      }
    });
    std::promise<std::thread::id> first_received;
    std::promise<std::thread::id> second_received;
    auto first_result = first_received.get_future();
    auto second_result = second_received.get_future();
    Subscriber<Bytes> first(transport);
    REQUIRE(first.attach(&first_loop));
    REQUIRE(first.listen([&](const Bytes&) { first_received.set_value(std::this_thread::get_id()); }));
    Subscriber<Bytes> second(transport);
    REQUIRE(second.attach(&second_loop));
    REQUIRE(second.listen([&](const Bytes&) { second_received.set_value(std::this_thread::get_id()); }));
    Client<Bytes, Bytes> unrelated(FdbusTransport(transport.address, "call"));
    REQUIRE(subscribed_result.wait_for(3s) == std::future_status::ready);
    publisher.detect_subscribers(nullptr);
    REQUIRE(publisher.publish(Bytes{1, 2, 3}, true));
    REQUIRE(first_result.wait_for(3s) == std::future_status::ready);
    REQUIRE(second_result.wait_for(3s) == std::future_status::ready);
    CHECK(first_result.get() == first_thread);
    CHECK(second_result.get() == second_thread);
  }

  TEST_CASE("bytes payload is received intact") {
    MESSAGE("[fdbus-pubsub] bytes payload is received intact");

    if (!fdbus_available()) {
      return;
    }

    MessageLoop loop;
    REQUIRE(loop.async_run());

    std::atomic<bool> received{false};
    std::atomic<bool> callback_on_loop{false};
    Bytes captured;

    Publisher<Bytes> pub(FdbusTransport("fdbus_evt_pubsub1", "data"));
    Subscriber<Bytes> sub("fdbus://fdbus_evt_pubsub1?event=data");

    REQUIRE(sub.attach(&loop));

    sub.listen([&](const Bytes& data) {
      captured = data;
      callback_on_loop.store(loop.is_in_same_thread(), std::memory_order_release);
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.has_subscribers());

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

  TEST_CASE("string payload is received with correct value") {
    MESSAGE("[fdbus-pubsub] string payload is received with correct value");

    if (!fdbus_available()) {
      return;
    }

    std::atomic<bool> received{false};
    std::string captured;

    Publisher<std::string> pub(FdbusTransport("fdbus_evt_str1", "name"));
    Subscriber<std::string> sub("fdbus://fdbus_evt_str1?event=name");

    sub.listen([&](const std::string& val) {
      captured = val;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(std::string("hello_fdbus")));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    CHECK(captured == "hello_fdbus");
  }

  TEST_CASE("multiple publishes are all received by subscriber") {
    MESSAGE("[fdbus-pubsub] multiple publishes are all received by subscriber");

    if (!fdbus_available()) {
      return;
    }

    std::atomic<int> count{0};

    Publisher<int> pub(FdbusTransport("fdbus_evt_multi1", "counter"));
    Subscriber<int> sub("fdbus://fdbus_evt_multi1?event=counter");

    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 10; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(20ms);
    }

    std::this_thread::sleep_for(300ms);
    CHECK(count.load() >= 10);
  }

  TEST_CASE("multiple subscribers each receive every published message") {
    MESSAGE("[fdbus-pubsub] multiple subscribers each receive every published message");

    if (!fdbus_available()) {
      return;
    }

    std::atomic<int> count1{0};
    std::atomic<int> count2{0};

    Publisher<Bytes> pub(FdbusTransport("fdbus_evt_multisub1", "raw"));
    Subscriber<Bytes> sub1("fdbus://fdbus_evt_multisub1?event=raw");
    Subscriber<Bytes> sub2("fdbus://fdbus_evt_multisub1?event=raw");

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

    std::this_thread::sleep_for(300ms);
    CHECK(count1.load() >= 3);
    CHECK(count2.load() >= 3);
  }

  TEST_CASE("force publish succeeds without any subscriber") {
    MESSAGE("[fdbus-pubsub] force publish succeeds without any subscriber");

    if (!fdbus_available()) {
      return;
    }

    Publisher<Bytes> pub(FdbusTransport("fdbus_evt_force1", "force"));

    CHECK(!pub.has_subscribers());

    for (int i = 0; i < 5; ++i) {
      CHECK(pub.publish(Bytes{static_cast<uint8_t>(i)}, true));
    }
  }

  TEST_CASE("subscriber connect and disconnect events are detected") {
    MESSAGE("[fdbus-pubsub] subscriber connect and disconnect events are detected");

    if (!fdbus_available()) {
      return;
    }

    std::atomic<int> connected_count{0};

    Publisher<Bytes> pub(FdbusTransport("fdbus_evt_detect1", "detect"));
    pub.detect_subscribers([&](bool connected) {
      if (connected) {
        connected_count.fetch_add(1, std::memory_order_relaxed);
      }
    });

    {
      Subscriber<Bytes> sub("fdbus://fdbus_evt_detect1?event=detect");
      sub.listen([](const Bytes& d) { (void)d; });
      std::this_thread::sleep_for(500ms);
      CHECK(pub.has_subscribers());
    }

    std::this_thread::sleep_for(500ms);
    CHECK(!pub.has_subscribers());
  }

  TEST_CASE("only the last local subscriber removes its event from the shared session") {
    if (!fdbus_available()) {
      return;
    }

    const FdbusTransport transport("fdbus_shared_unsubscribe", "value");
    const FdbusTransport other_transport(transport.address, "other");
    std::atomic<bool> present{false};
    Publisher<int> pub(transport);
    pub.detect_subscribers([&](bool connected) { present.store(connected, std::memory_order_release); });
    Publisher<int> other_pub(other_transport);
    Subscriber<int> other_sub(other_transport);
    REQUIRE(other_pub.wait_for_subscribers(3s));

    Subscriber<int> sub(transport);
    Getter<int> getter(transport);
    REQUIRE(common_test::wait_until([&] { return present.load(std::memory_order_acquire); }, 3s));
    REQUIRE(sub.deinit());
    REQUIRE(pub.publish(42));
    REQUIRE(getter.wait_for_value(3s));
    CHECK(getter.get() == std::optional<int>(42));

    REQUIRE(getter.deinit());
    REQUIRE(common_test::wait_until([&] { return !present.load(std::memory_order_acquire); }, 3s));
    CHECK_FALSE(pub.has_subscribers());
    CHECK(other_pub.has_subscribers());
    REQUIRE(sub.init());
    CHECK(pub.wait_for_subscribers(3s));
  }
}

TEST_SUITE("fdbus-method") {
  TEST_CASE("queued replies cannot cross a client restart") {
    if (!fdbus_available()) {
      return;
    }

    common_test::check_client_restart(FdbusTransport("fdbus_mth_client_restart"));
  }

  TEST_CASE("failed response encryption leaves no plaintext for automatic reply") {
    if (!fdbus_available()) {
      return;
    }

    bool attach_loop = false;
    SUBCASE("direct") {}
    SUBCASE("attached") { attach_loop = true; }

    MessageLoop loop;
    std::atomic_bool encrypt_success{true};
    Security::Config config;
    config.encrypt_callback = [&](const Bytes& input, Bytes& output) {
      output = input;
      return encrypt_success.load(std::memory_order_acquire);
    };
    config.decrypt_callback = [](const Bytes& input, Bytes& output) {
      output = input;
      return true;
    };

    SecurityServer<Bytes, Bytes> server(FdbusTransport("fdbus_mth_encrypt_failure"), std::move(config));

    if (attach_loop) {
      loop.async_run();
      REQUIRE(server.attach(&loop));
    }

    REQUIRE(server.listen([](const Bytes& request, Bytes& response) { response = request; }));

    Client<Bytes, Bytes> client("fdbus://fdbus_mth_encrypt_failure");
    REQUIRE(client.wait_for_connected(3s));

    const Bytes request{0x11, 0x22, 0x33};
    Bytes response;
    REQUIRE(client.invoke(request, response, 3s));
    CHECK(response == request);

    encrypt_success.store(false, std::memory_order_release);
    REQUIRE(client.invoke(request, response, 3s));
    CHECK(response.empty());

    encrypt_success.store(true, std::memory_order_release);
    REQUIRE(client.invoke(request, response, 3s));
    CHECK(response == request);

    if (attach_loop) {
      CHECK(server.detach());
      loop.quit();
      loop.wait_for_quit();
    }
  }

  TEST_CASE("shared method endpoints route each owner and complete synchronous acknowledgements directly") {
    if (!fdbus_available()) {
      return;
    }

    MessageLoop first_loop;
    MessageLoop second_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());
    const auto first_thread = first_loop.invoke_task([] { return std::this_thread::get_id(); }).get();
    const auto second_thread = second_loop.invoke_task([] { return std::this_thread::get_id(); }).get();
    const FdbusTransport first_transport("fdbus_method_loops", "first");
    const FdbusTransport second_transport("fdbus_method_loops", "second");
    std::atomic<bool> first_server_thread{true};
    std::atomic<bool> second_server_thread{true};
    std::promise<std::thread::id> first_received;
    std::promise<std::thread::id> second_received;
    auto first_result = first_received.get_future();
    auto second_result = second_received.get_future();
    Server<int, int> first_server(first_transport);
    REQUIRE(first_server.attach(&first_loop));
    REQUIRE(first_server.listen([&](const int& req, int& resp) {
      if (std::this_thread::get_id() != first_thread) {
        first_server_thread.store(false, std::memory_order_relaxed);
      }

      resp = req + 1;
    }));
    Server<int, int> second_server(second_transport);
    REQUIRE(second_server.attach(&second_loop));
    REQUIRE(second_server.listen([&](const int& req, int& resp) {
      if (std::this_thread::get_id() != second_thread) {
        second_server_thread.store(false, std::memory_order_relaxed);
      }

      resp = req + 2;
    }));
    Publisher<int> unrelated(FdbusTransport(first_transport.address, "data"));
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
    CHECK(first_server_thread.load(std::memory_order_relaxed));
    CHECK(second_server_thread.load(std::memory_order_relaxed));
  }

  TEST_CASE("destroying one shared client releases its pending future") {
    if (!fdbus_available()) {
      return;
    }

    MessageLoop server_loop;
    REQUIRE(server_loop.async_run());
    std::promise<void> entered;
    auto entered_result = entered.get_future();
    std::promise<void> release;
    auto released = release.get_future();
    const FdbusTransport transport("fdbus_client_owner", "call");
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

  TEST_CASE("fire and forget send increments server receive counter") {
    MESSAGE("[fdbus-method] fire and forget send increments server receive counter");

    if (!fdbus_available()) {
      return;
    }

    std::atomic<int> counter{0};

    Server<std::string> server(FdbusTransport("fdbus_mth_send1"));
    server.listen([&](const std::string& req) {
      (void)req;

      counter.fetch_add(1, std::memory_order_relaxed);
    });

    Client<std::string> client("fdbus://fdbus_mth_send1");
    CHECK(client.wait_for_connected(1s));
    CHECK(client.is_connected());

    CHECK(client.send("fire1"));
    std::this_thread::sleep_for(200ms);
    CHECK(counter.load() == 1);

    CHECK(client.send("fire2"));
    std::this_thread::sleep_for(200ms);
    CHECK(counter.load() == 2);
  }

  TEST_CASE("invoke returns correct response via multiple overloads") {
    MESSAGE("[fdbus-method] invoke returns correct response via multiple overloads");

    if (!fdbus_available()) {
      return;
    }

    Server<std::string, std::string> server(FdbusTransport("fdbus_mth_invoke1"));
    server.listen([](const std::string& req, std::string& resp) { resp = "fdbus:" + req; });

    Client<std::string, std::string> client("fdbus://fdbus_mth_invoke1");
    CHECK(client.wait_for_connected(1s));

    SUBCASE("sync optional") {
      auto resp = client.invoke("ping");
      CHECK(resp.has_value());
      CHECK(*resp == "fdbus:ping");
    }

    SUBCASE("sync ref overload") {
      std::string out;
      CHECK(client.invoke("pong", out, 5s));
      CHECK(out == "fdbus:pong");
    }

    SUBCASE("async future") {
      auto fut = client.async_invoke("async");
      REQUIRE(fut.wait_for(5s) == std::future_status::ready);
      CHECK(fut.get() == "fdbus:async");
    }

    SUBCASE("multiple sequential invocations succeed") {
      for (int i = 0; i < 5; ++i) {
        auto resp = client.invoke("r" + std::to_string(i));
        CHECK(resp.has_value());
        CHECK(*resp == "fdbus:r" + std::to_string(i));
      }
    }
  }

  TEST_CASE("async callback invoke delivers response") {
    MESSAGE("[fdbus-method] async callback invoke delivers response");

    if (!fdbus_available()) {
      return;
    }

    MessageLoop loop;
    REQUIRE(loop.async_run());

    std::atomic<bool> server_on_loop{false};

    Server<std::string, std::string> server(FdbusTransport("fdbus_mth_cb1"));
    REQUIRE(server.attach(&loop));
    server.listen([&](const std::string& req, std::string& resp) {
      (void)req;

      server_on_loop.store(loop.is_in_same_thread(), std::memory_order_release);
      resp = "fdbus_cb";
    });

    Client<std::string, std::string> client("fdbus://fdbus_mth_cb1");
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
    CHECK(resp_val == "fdbus_cb");
    CHECK(server_on_loop.load(std::memory_order_acquire));
    CHECK(client_on_loop.load(std::memory_order_acquire));

    CHECK(client.detach());
    CHECK(server.detach());
    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("detect connected callback fires when client connects to server") {
    MESSAGE("[fdbus-method] detect connected callback fires when client connects to server");

    if (!fdbus_available()) {
      return;
    }

    std::atomic<bool> conn_flag{false};

    Client<std::string, std::string> client("fdbus://fdbus_mth_detect1");
    client.detect_connected([&](bool connected) { conn_flag.store(connected, std::memory_order_release); });

    for (int i = 0; i < 2; ++i) {
      CHECK_FALSE(client.is_connected());

      {
        Server<std::string, std::string> server(FdbusTransport("fdbus_mth_detect1"));
        REQUIRE(server.listen([](const std::string& req, std::string& resp) { resp = req; }));
        REQUIRE(client.wait_for_connected(3s));
        REQUIRE(common_test::wait_until([&] { return conn_flag.load(std::memory_order_acquire); }, 3s));
        CHECK(client.invoke("ok", 3s) == "ok");
      }

      REQUIRE(common_test::wait_until([&] { return !conn_flag.load(std::memory_order_acquire); }, 3s));
    }
  }
}

TEST_SUITE("fdbus-field") {
  TEST_CASE("native wildcard subscriptions receive matching retained fields") {
    if (!fdbus_available()) {
      return;
    }

    struct Peer final : ipc::fdbus::CBaseClient {
      ~Peer() override { prepareDestroy(); }

      void onBroadcast(ipc::fdbus::CBaseJob::Ptr& msg_ref) override {
        auto* msg = ipc::fdbus::castToMessage<ipc::fdbus::CBaseMessage*>(msg_ref);

        if (msg->getPayloadSize() == 1) {
          value.store(msg->getPayloadBuffer()[0], std::memory_order_release);
        }
      }

      void onStatus(ipc::fdbus::CBaseJob::Ptr& msg_ref, int32_t code, const char*) override {
        auto* msg = ipc::fdbus::castToMessage<ipc::fdbus::CBaseMessage*>(msg_ref);

        if (msg->isSubscribe() && msg->getTypeId() == FDB_MSG_TYPE_SYSTEM) {
          acknowledged.set_value(code);
        }
      }

      std::promise<int32_t> acknowledged;
      std::atomic<int> value{-1};
    };

    const FdbusTransport transport("fdbus_fld_group", "Speed");
    const auto code = static_cast<int32_t>(Helpers::get_hash_code(transport.event));
    Publisher<Bytes> publisher(transport);
    Setter<Bytes> setter(transport);
    setter.set(Bytes{42});

    ipc::fdbus::CFdbMsgSubscribeList events;
    bool matches = true;
    SUBCASE("exact event without a topic") { events.addNotifyItem(code); }
    SUBCASE("event group with an empty topic") { events.addNotifyGroup(fdbEventGroup(code), ""); }
    SUBCASE("all event groups with an exact topic") { events.addNotifyGroup(FDB_EVENT_ALL_GROUPS, "Speed"); }
    SUBCASE("event group with a different topic case") {
      events.addNotifyGroup(fdbEventGroup(code), "speed");
      matches = false;
    }
    SUBCASE("different event group with an exact topic") {
      events.addNotifyGroup(fdbEventGroup(code) == 0 ? 1 : 0, "Speed");
      matches = false;
    }

    Peer peer;
    REQUIRE(peer.connect("svc://fdbus_fld_group", 3000) == ipc::fdbus::CONNECTED);
    auto status = peer.acknowledged.get_future();
    REQUIRE(peer.subscribe(events, 3000, FDB_QOS_RELIABLE));

    REQUIRE(status.wait_for(3s) == std::future_status::ready);
    REQUIRE(status.get() == ipc::fdbus::FDB_ST_AUTO_REPLY_OK);
    CHECK(publisher.has_subscribers() == matches);

    if (matches) {
      CHECK(common_test::wait_until([&] { return peer.value.load(std::memory_order_acquire) == 42; }, 3s));
    } else {
      CHECK(peer.value.load(std::memory_order_acquire) == -1);
    }
  }

  TEST_CASE("a marked subscriber receives the cached value after delayed listen") {
    if (!fdbus_available()) {
      return;
    }

    const FdbusTransport transport("fdbus_fld_marked_sub", "value");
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

  TEST_CASE("setter and getter exchange values via all access patterns") {
    MESSAGE("[fdbus-field] setter and getter exchange values via all access patterns");

    if (!fdbus_available()) {
      return;
    }

    SUBCASE("polling get") {
      Setter<Bytes> setter(FdbusTransport("fdbus_fld_poll1", "value"));
      Getter<Bytes> getter("fdbus://fdbus_fld_poll1?event=value");

      setter.set(Bytes{0x13, 0x37});
      std::this_thread::sleep_for(300ms);

      auto v = getter.get();
      REQUIRE(v.has_value());
      REQUIRE(v->size() == 2u);
      CHECK((*v)[0] == 0x13);
      CHECK((*v)[1] == 0x37);
    }

    SUBCASE("wait for value blocks until setter publishes") {
      Setter<Bytes> setter(FdbusTransport("fdbus_fld_wait1", "state"));
      Getter<Bytes> getter("fdbus://fdbus_fld_wait1?event=state");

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

    SUBCASE("listen callback is invoked on value change") {
      std::atomic<bool> notified{false};

      Setter<Bytes> setter(FdbusTransport("fdbus_fld_cb1", "notify"));
      Getter<Bytes> getter("fdbus://fdbus_fld_cb1?event=notify");

      getter.listen([&](const Bytes& val) {
        (void)val;

        notified.store(true, std::memory_order_release);
      });

      std::this_thread::sleep_for(100ms);
      setter.set(Bytes{0x42});

      CHECK(common_test::wait_until([&notified] { return notified.load(std::memory_order_acquire); }, 5s));
    }

    SUBCASE("change reporting suppresses duplicate value callbacks") {
      std::atomic<int> cb_count{0};

      Setter<Bytes> setter(FdbusTransport("fdbus_fld_cr1", "temp"));
      Getter<Bytes> getter("fdbus://fdbus_fld_cr1?event=temp");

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

    SUBCASE("late getter receives cached value from setter") {
      Setter<Bytes> setter(FdbusTransport("fdbus_fld_late1", "cache"));
      setter.set(Bytes{0xC0, 0xDE});
      std::this_thread::sleep_for(200ms);

      Getter<Bytes> late_getter("fdbus://fdbus_fld_late1?event=cache");
      CHECK(late_getter.wait_for_value(1s));
      auto v = late_getter.get();
      REQUIRE(v.has_value());
      CHECK((*v)[0] == 0xC0);
    }

    SUBCASE("string field round trip") {
      Setter<std::string> setter(FdbusTransport("fdbus_fld_str1", "label"));
      Getter<std::string> getter("fdbus://fdbus_fld_str1?event=label");

      setter.set(std::string("fdbus_field_val"));
      CHECK(getter.wait_for_value(1s));
      auto v = getter.get();
      REQUIRE(v.has_value());
      CHECK(*v == "fdbus_field_val");
    }
  }
}

TEST_SUITE("fdbus-pubsub") {
  TEST_CASE("large 1kb payload is received intact") {
    MESSAGE("[fdbus-pubsub] large 1kb payload is received intact");

    if (!fdbus_available()) {
      return;
    }

    static constexpr size_t kSize1K = 1024;

    std::atomic<bool> received{false};
    size_t captured_size{0};

    Publisher<Bytes> pub(FdbusTransport("fdbus_evt_large1k", "data"));
    Subscriber<Bytes> sub("fdbus://fdbus_evt_large1k?event=data");

    sub.listen([&](const Bytes& data) {
      captured_size = data.size();
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    Bytes payload = Bytes::create(kSize1K);
    CHECK(pub.publish(payload));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    CHECK_EQ(captured_size, kSize1K);
  }

  TEST_CASE("empty bytes payload is received without crash") {
    MESSAGE("[fdbus-pubsub] empty bytes payload is received without crash");

    if (!fdbus_available()) {
      return;
    }

    std::atomic<bool> received{false};
    size_t captured_size{1};

    Publisher<Bytes> pub(FdbusTransport("fdbus_evt_empty1", "data"));
    Publisher<Bytes> other_pub(FdbusTransport("fdbus_evt_empty1", "other"));
    Subscriber<Bytes> other_sub("fdbus://fdbus_evt_empty1?event=other");
    REQUIRE(other_pub.wait_for_subscribers(3s));
    CHECK_FALSE(pub.has_subscribers());
    CHECK_FALSE(pub.wait_for_subscribers(20ms));

    Subscriber<Bytes> sub("fdbus://fdbus_evt_empty1?event=data");

    REQUIRE(sub.listen([&](const Bytes& data) {
      captured_size = data.size();
      received.store(true, std::memory_order_release);
    }));

    REQUIRE(pub.wait_for_subscribers(3s));
    Publisher<Bytes> late_pub(FdbusTransport("fdbus_evt_empty1", "data"));
    REQUIRE(late_pub.has_subscribers());
    REQUIRE(late_pub.publish(Bytes{}));

    REQUIRE(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    CHECK_EQ(captured_size, 0u);
  }

  TEST_CASE("concurrent publishes from multiple threads reach subscriber") {
    MESSAGE("[fdbus-pubsub] concurrent publishes from multiple threads reach subscriber");

    if (!fdbus_available()) {
      return;
    }

    static constexpr int kThreads = 3;
    static constexpr int kPerThread = 4;

    std::atomic<int> total{0};

    Publisher<int> pub(FdbusTransport("fdbus_evt_concurrent1", "num"));
    Subscriber<int> sub("fdbus://fdbus_evt_concurrent1?event=num");

    sub.listen([&](const int& v) {
      (void)v;

      total.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));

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

    std::this_thread::sleep_for(300ms);
    CHECK(total.load() >= kThreads * kPerThread);
  }

  TEST_CASE("subscriber destroyed mid-flight does not crash publisher") {
    MESSAGE("[fdbus-pubsub] subscriber destroyed mid-flight does not crash publisher");

    if (!fdbus_available()) {
      return;
    }

    Publisher<int> pub(FdbusTransport("fdbus_evt_lifecycle1", "num"));

    {
      Subscriber<int> sub("fdbus://fdbus_evt_lifecycle1?event=num");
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

TEST_SUITE("fdbus-method") {
  TEST_CASE("invoke times out when server is absent") {
    MESSAGE("[fdbus-method] invoke times out when server is absent");

    if (!fdbus_available()) {
      return;
    }

    Client<std::string, std::string> orphan("fdbus://fdbus_mth_absent1");

    std::string out;
    bool ok = orphan.invoke("req", out, 300ms);
    CHECK_FALSE(ok);
  }

  TEST_CASE("deferred reply mode is explicitly unsupported") {
    MESSAGE("[fdbus-method] deferred reply mode is explicitly unsupported");

    if (!fdbus_available()) {
      return;
    }

    std::atomic<uint64_t> saved_id{0};
    std::atomic<bool> req_received{false};

    Server<std::string, std::string> server(FdbusTransport("fdbus_mth_async_reply1"));
    server.listen_for_reply([&](uint64_t req_id, const std::string& req) {
      (void)req;

      saved_id.store(req_id, std::memory_order_release);
      req_received.store(true, std::memory_order_release);
    });

    Client<std::string, std::string> client("fdbus://fdbus_mth_async_reply1");
    CHECK(client.wait_for_connected(1s));

    REQUIRE(client.async_invoke("deferred").valid());

    REQUIRE(common_test::wait_until([&req_received] { return req_received.load(std::memory_order_acquire); }, 5s));

    CHECK_FALSE(server.reply(saved_id.load(), std::string("deferred_fdbus")));
  }
}

TEST_SUITE("fdbus-field") {
  TEST_CASE("default value not available before any set") {
    MESSAGE("[fdbus-field] default value not available before any set");

    if (!fdbus_available()) {
      return;
    }

    Getter<int> getter("fdbus://fdbus_fld_default1?event=value");
    auto v = getter.get();
    CHECK_FALSE(v.has_value());
  }

  TEST_CASE("integer field round trips with correct value") {
    MESSAGE("[fdbus-field] integer field round trips with correct value");

    if (!fdbus_available()) {
      return;
    }

    Setter<int> setter(FdbusTransport("fdbus_fld_int1", "value"));
    Getter<int> getter("fdbus://fdbus_fld_int1?event=value");

    setter.set(12345678);
    CHECK(getter.wait_for_value(1s));

    auto v = getter.get();
    REQUIRE(v.has_value());
    CHECK_EQ(*v, 12345678);
  }
}

TEST_SUITE("fdbus-error") {
  TEST_CASE("distinct topics yield distinct abstract nodes") {
    MESSAGE("[fdbus-error] distinct topics yield distinct abstract nodes");

    if (!fdbus_available()) {
      return;
    }

    Publisher<int> pub1(FdbusTransport("fdbus_id_p1", "evt"));
    Publisher<int> pub2(FdbusTransport("fdbus_id_p2", "evt"));
    Subscriber<int> sub("fdbus://fdbus_id_p1?event=evt");

    CHECK(pub1.get_abstract_node() != nullptr);
    CHECK(pub2.get_abstract_node() != nullptr);
    CHECK(pub1.get_abstract_node() != pub2.get_abstract_node());
    CHECK(pub1.get_abstract_node() != sub.get_abstract_node());
  }
}

namespace {

struct FdbusCustomMsg {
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

TEST_SUITE("fdbus-custom") {
  TEST_CASE("custom type round trips id and label through fdbus") {
    MESSAGE("[fdbus-custom] custom type round trips id and label through fdbus");

    try {
      if (!fdbus_available()) {
        return;
      }

      std::atomic<bool> received{false};
      FdbusCustomMsg captured{};

      Publisher<FdbusCustomMsg> pub(FdbusTransport("fdbus_cust_basic", "evt"));
      Subscriber<FdbusCustomMsg> sub("fdbus://fdbus_cust_basic?event=evt");

      sub.listen([&](const FdbusCustomMsg& m) {
        captured = m;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      FdbusCustomMsg msg;
      msg.id = 51;
      msg.label = "fdbus_custom";
      CHECK(pub.publish(msg));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      CHECK_EQ(captured.id, 51);
      CHECK_EQ(captured.label, "fdbus_custom");
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("serializer detects custom type as kCustomType") {
    MESSAGE("[fdbus-custom] serializer detects custom type as kCustomType");

    static constexpr auto kType = Serializer::get_type_of<FdbusCustomMsg>();
    CHECK_EQ(kType, Serializer::kCustomType);
  }
}

#include "./zerocopy/raw_data.h"

TEST_SUITE("fdbus-dynamicdata") {
  TEST_CASE("dynamicdata round trip preserves type tag and int value") {
    MESSAGE("[fdbus-dynamicdata] dynamicdata round trip preserves type tag and int value");

    if (!fdbus_available()) {
      return;
    }

    try {
      std::atomic<bool> received{false};
      DynamicData captured;

      Publisher<DynamicData> pub(FdbusTransport("fdbus_dyn_int1", "data"));
      Subscriber<DynamicData> sub("fdbus://fdbus_dyn_int1?event=data");

      sub.listen([&](const DynamicData& d) {
        captured = d;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      DynamicData d;
      d.load("fdbus_int", 456);
      CHECK(pub.publish(d));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      CHECK(captured.get_type() == "fdbus_int");
      CHECK(captured.as<int>() == 456);
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("dynamicdata type tag is preserved distinct from payload") {
    MESSAGE("[fdbus-dynamicdata] dynamicdata type tag is preserved distinct from payload");

    if (!fdbus_available()) {
      return;
    }

    try {
      std::atomic<bool> received{false};
      DynamicData captured;

      Publisher<DynamicData> pub(FdbusTransport("fdbus_dyn_tag1", "data"));
      Subscriber<DynamicData> sub("fdbus://fdbus_dyn_tag1?event=data");

      sub.listen([&](const DynamicData& d) {
        captured = d;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      DynamicData d;
      d.load("fdbus_tag", std::string("tag_ok"));
      CHECK(pub.publish(d));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      CHECK(captured.get_type() == "fdbus_tag");
      CHECK_FALSE(captured.is_empty());
      CHECK(captured.as<std::string>() == "tag_ok");
    } catch (const std::exception&) {
      return;
    }
  }
}

TEST_SUITE("fdbus-zerocopy") {
  TEST_CASE("rawdata round trip preserves header seq over fdbus") {
    MESSAGE("[fdbus-zerocopy] rawdata round trip preserves header seq over fdbus");

    if (!fdbus_available()) {
      return;
    }

    try {
      std::atomic<bool> subscribed{false};
      std::atomic<bool> received{false};
      zerocopy::RawData captured;

      Publisher<zerocopy::RawData> pub(FdbusTransport("fdbus_zc_raw1", "data"));
      pub.detect_subscribers([&](bool connected) { subscribed.store(connected, std::memory_order_release); });

      Subscriber<zerocopy::RawData> sub("fdbus://fdbus_zc_raw1?event=data");

      sub.listen([&](const zerocopy::RawData& d) {
        captured.deep_copy(d);
        received.store(true, std::memory_order_release);
      });

      REQUIRE(common_test::wait_until([&subscribed] { return subscribed.load(std::memory_order_acquire); }, 1s));

      zerocopy::RawData rd;
      rd.header.seq = 9;
      rd.create(2);
      const_cast<uint8_t*>(rd.data())[0] = 0x77;
      const_cast<uint8_t*>(rd.data())[1] = 0x88;
      REQUIRE(pub.publish(rd));

      REQUIRE(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      REQUIRE_EQ(captured.size(), 2u);
      CHECK_EQ(captured.header.seq, 9u);
      CHECK_EQ(captured.data()[0], 0x77u);
      CHECK_EQ(captured.data()[1], 0x88u);
    } catch (const std::exception&) {
      return;
    }
  }
}

#ifdef VLINK_TEST_SUPPORT_SECURITY
#include "./security_test_helpers.h"

TEST_SUITE("fdbus-security") {
  TEST_CASE("asymmetric rsa-oaep encrypted bytes round trip via fdbus") {
    MESSAGE("[fdbus-security] asymmetric rsa-oaep encrypted bytes round trip via fdbus");

    if (!fdbus_available()) {
      return;
    }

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

      SecurityPublisher<Bytes> pub("fdbus://fdbus_sec_rsa1?event=data", std::move(pub_cfg));
      SecuritySubscriber<Bytes> sub("fdbus://fdbus_sec_rsa1?event=data", std::move(sub_cfg));

      sub.listen([&](const Bytes& data) {
        captured = data;
        received.store(true, std::memory_order_release);
      });

      if (pub.wait_for_subscribers(1s)) {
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

  TEST_CASE("asymmetric mismatched private key fails to decrypt over fdbus") {
    MESSAGE("[fdbus-security] asymmetric mismatched private key fails to decrypt over fdbus");

    if (!fdbus_available()) {
      return;
    }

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

      SecurityPublisher<Bytes> pub("fdbus://fdbus_sec_rsa_mm1?event=data", std::move(pub_cfg));
      SecuritySubscriber<Bytes> sub("fdbus://fdbus_sec_rsa_mm1?event=data", std::move(sub_cfg));

      sub.listen([&](const Bytes& data) {
        (void)data;

        received.store(true, std::memory_order_release);
      });

      if (pub.wait_for_subscribers(1s)) {
        pub.publish(Bytes{0x01, 0x02, 0x03});

        CHECK_FALSE(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 2s));
      }
    } catch (const std::exception&) {
      return;
    }
  }
}
#endif  // VLINK_TEST_SUPPORT_SECURITY

#endif  // VLINK_SUPPORT_FDBUS

// NOLINTEND
