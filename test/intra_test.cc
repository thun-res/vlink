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

#ifdef VLINK_SUPPORT_INTRA

#include <atomic>
#include <cstdint>
#include <cstring>
#include <future>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "./common_test.h"
#include "./transports/intra_transport.h"
#include "./zerocopy/audio_frame.h"
#include "./zerocopy/camera_frame.h"
#include "./zerocopy/object_array.h"
#include "./zerocopy/occupancy_grid.h"
#include "./zerocopy/point_cloud.h"
#include "./zerocopy/proxy_data.h"
#include "./zerocopy/raw_data.h"
#include "./zerocopy/tensor.h"

TEST_SUITE("intra-init") {
  TEST_CASE("valid url parses for all impl types") {
    MESSAGE("[intra-init] valid url parses for all impl types");

    Url url("intra://test1?event=hi");

    CHECK(url.parse(kPublisher));
    CHECK(url.parse(kSubscriber));
    CHECK(url.parse(kServer));
    CHECK(url.parse(kClient));
  }

  TEST_CASE("unknown impl type throws on parse") {
    MESSAGE("[intra-init] unknown impl type throws on parse");

    Url url("intra://test1?event=hi");

    CHECK_THROWS_AS(url.parse(kUnknownImplType), std::runtime_error);
  }

  TEST_CASE("transport parses successfully for all impl types") {
    MESSAGE("[intra-init] transport parses successfully for all impl types");

    IntraTransport transport("test1", "hi");

    CHECK(transport.parse(kPublisher));
    CHECK(transport.parse(kSubscriber));
    CHECK(transport.parse(kServer));
    CHECK(transport.parse(kClient));
  }

  TEST_CASE("transport parse accepts setter and getter impl types at runtime") {
    MESSAGE("[intra-init] transport parse accepts setter and getter impl types at runtime");

    IntraTransport transport("test1", "hi");

    CHECK(transport.parse(kSetter));
    CHECK(transport.parse(kGetter));
  }

  TEST_CASE("transport equality compares all fields") {
    MESSAGE("[intra-init] transport equality compares all fields");

    IntraTransport a("addr1", "ev1", 0, "queue");
    IntraTransport b("addr1", "ev1", 0, "queue");
    IntraTransport c("addr2", "ev1", 0, "queue");

    CHECK(a == b);
    CHECK(a != c);
  }

  TEST_CASE("transport type is intra") {
    MESSAGE("[intra-init] transport type is intra");

    IntraTransport transport("addr1");

    CHECK(transport.get_transport_type() == TransportType::kIntra);
  }

  TEST_CASE("invalid url scheme throws on every public role construction") {
    MESSAGE("[intra-init] invalid url scheme throws on every public role construction");

    CHECK_THROWS(Publisher<int>("intra1://test1/event=hi"));
    CHECK_THROWS(Subscriber<int>("intra1://test1/event=hi"));
    CHECK_THROWS(Setter<int>("intra1://test1/event=hi"));
    CHECK_THROWS(Getter<int>("intra1://test1/event=hi"));
    CHECK_THROWS(Server<int>("intra1://test1/event=hi"));
    CHECK_THROWS(Server<int, int>("intra1://test1/event=hi"));
    CHECK_THROWS(Client<int>("intra1://test1/event=hi"));
    CHECK_THROWS(Client<int, int>("intra1://test1/event=hi"));
  }

  TEST_CASE("malformed url scheme throws on subscriber construction") {
    MESSAGE("[intra-init] malformed url scheme throws on subscriber construction");

    CHECK_THROWS(Subscriber<int>("intra2:/event"));
  }

  TEST_CASE("direct fragment url parses for publisher and subscriber") {
    MESSAGE("[intra-init] direct fragment url parses for publisher and subscriber");

    Url url("intra://topic#direct");

    CHECK(url.parse(kPublisher));
    CHECK(url.parse(kSubscriber));
  }

  TEST_CASE("transport with pipeline and direct type stores all fields") {
    MESSAGE("[intra-init] transport with pipeline and direct type stores all fields");

    IntraTransport transport("pipeline_addr", "ev", 8, "direct");

    CHECK(transport.address == "pipeline_addr");
    CHECK(transport.event == "ev");
    CHECK(transport.pipeline == 8);
    CHECK(transport.type == "direct");
  }

  TEST_CASE("transport rejects invalid protocol state and preserves stream flags") {
    MESSAGE("[intra-init] transport rejects invalid protocol state and preserves stream flags");

    IntraTransport::global_init();

    IntraTransport empty_address;
    CHECK_FALSE(empty_address.is_valid());

    IntraTransport invalid_type("bad_type_addr", "ev", 0, "broadcast");
    CHECK_FALSE(invalid_type.is_valid());

    IntraTransport transport("stream_addr", "stream_event", 2, "direct");
    std::ostringstream out;
    out << std::hex << transport;

    const bool preserved_hex_flag = (out.flags() & std::ios_base::basefield) == std::ios_base::hex;
    CHECK(preserved_hex_flag);
    CHECK(out.str().find("stream_addr") != std::string::npos);
    CHECK(out.str().find("stream_event") != std::string::npos);
  }

  TEST_CASE("fire and forget server and client report matching ser and schema type") {
    MESSAGE("[intra-init] fire and forget server and client report matching ser and schema type");

    Server<std::string> server(IntraTransport("meta_send", "null"), InitType::kWithoutInit);
    Client<std::string> client("intra://meta_send?event=null", InitType::kWithoutInit);

    CHECK(server.get_ser_type() == "string");
    CHECK(client.get_ser_type() == "string");
    CHECK(server.get_schema_type() == SchemaType::kRaw);
    CHECK(client.get_schema_type() == SchemaType::kRaw);
  }

  TEST_CASE("request response server and client report matching paired ser type") {
    MESSAGE("[intra-init] request response server and client report matching paired ser type");

    Server<std::string, std::string> server(IntraTransport("meta_rpc", "null"), InitType::kWithoutInit);
    Client<std::string, std::string> client("intra://meta_rpc?event=null", InitType::kWithoutInit);

    CHECK(server.get_ser_type() == "string|string");
    CHECK(client.get_ser_type() == "string|string");
    CHECK(server.get_schema_type() == SchemaType::kRaw);
    CHECK(client.get_schema_type() == SchemaType::kRaw);
  }

  TEST_CASE("bytes request response reports empty ser type") {
    MESSAGE("[intra-init] bytes request response reports empty ser type");

    Server<Bytes, Bytes> server(IntraTransport("meta_bytes_rpc", "null"), InitType::kWithoutInit);
    Client<Bytes, Bytes> client("intra://meta_bytes_rpc?event=null", InitType::kWithoutInit);

    CHECK(server.get_ser_type().empty());
    CHECK(client.get_ser_type().empty());
    CHECK(server.get_schema_type() == SchemaType::kRaw);
    CHECK(client.get_schema_type() == SchemaType::kRaw);
  }

  TEST_CASE("node factory helpers support explicit init and deinit for every intra role") {
    MESSAGE("[intra-init] node factory helpers support explicit init and deinit for every intra role");

    auto pub = Publisher<int>::create_unique("intra://factory_pub", InitType::kWithoutInit);
    auto sub = Subscriber<int>::create_shared("intra://factory_pub", InitType::kWithoutInit);
    auto server =
        Server<std::string, std::string>::create_unique("intra://factory_rpc?event=null", InitType::kWithoutInit);
    auto client =
        Client<std::string, std::string>::create_shared("intra://factory_rpc?event=null", InitType::kWithoutInit);
    auto setter = Setter<int>::create_unique("intra://factory_field", InitType::kWithoutInit);
    auto getter = Getter<int>::create_shared("intra://factory_field", InitType::kWithoutInit);

    REQUIRE(pub != nullptr);
    REQUIRE(sub != nullptr);
    REQUIRE(server != nullptr);
    REQUIRE(client != nullptr);
    REQUIRE(setter != nullptr);
    REQUIRE(getter != nullptr);

    CHECK_FALSE(pub->has_inited());
    CHECK_FALSE(sub->has_inited());
    CHECK_FALSE(server->has_inited());
    CHECK_FALSE(client->has_inited());
    CHECK_FALSE(setter->has_inited());
    CHECK_FALSE(getter->has_inited());

    CHECK(pub->init());
    CHECK(sub->init());
    CHECK(server->init());
    CHECK(client->init());
    CHECK(setter->init());
    CHECK(getter->init());

    CHECK_FALSE(pub->init());
    CHECK_FALSE(sub->init());
    CHECK_FALSE(server->init());
    CHECK_FALSE(client->init());
    CHECK_FALSE(setter->init());
    CHECK_FALSE(getter->init());

    CHECK(pub->deinit());
    CHECK(sub->deinit());
    CHECK(server->deinit());
    CHECK(client->deinit());
    CHECK(setter->deinit());
    CHECK(getter->deinit());

    CHECK_FALSE(pub->deinit());
    CHECK_FALSE(sub->deinit());
    CHECK_FALSE(server->deinit());
    CHECK_FALSE(client->deinit());
    CHECK_FALSE(setter->deinit());
    CHECK_FALSE(getter->deinit());
  }

  TEST_CASE("inactive nodes reject sends and loans") {
    const std::string url = "intra://inactive_nodes#direct";
    Publisher<int> pub(url, InitType::kWithoutInit);
    Client<int> sender(url, InitType::kWithoutInit);
    Client<int, int> client(url, InitType::kWithoutInit);
    int reply = 0;
    for (int cycle = 0; cycle < 2; ++cycle) {
      CHECK_FALSE(pub.publish(1));
      CHECK_FALSE(pub.publish(1, true));
      CHECK_FALSE(pub.is_support_loan());
      CHECK(pub.loan(4).empty());
      CHECK_FALSE(pub.return_loan(Bytes{}));
      CHECK_FALSE(sender.send(1));
      CHECK_FALSE(client.invoke(1, reply, 1ms));
      CHECK_FALSE(client.invoke(1, [](const int&) {}));
      REQUIRE(pub.init());
      REQUIRE(sender.init());
      REQUIRE(client.init());
      REQUIRE(pub.deinit());
      REQUIRE(sender.deinit());
      REQUIRE(client.deinit());
    }
  }

  TEST_CASE("initial peer notifications see ready clients and publishers") {
    const std::string url = "intra://initial_peer";
    Server<int, int> server(url);
    Subscriber<int> sub(url);
    REQUIRE(server.listen([](const int& req, int& resp) { resp = req; }));
    REQUIRE(sub.listen([](const int&) {}));

    int connections = 0;
    int subscriptions = 0;
    Client<int, int> client(url, InitType::kWithoutInit);
    Publisher<int> pub(url, InitType::kWithoutInit);
    CHECK_FALSE(client.is_connected());
    CHECK_FALSE(client.wait_for_connected(1ms));
    CHECK_FALSE(pub.has_subscribers());
    CHECK_FALSE(pub.wait_for_subscribers(1ms));

    for (int cycle = 0; cycle < 2; ++cycle) {
      client.detect_connected([&](bool ready) {
        CHECK(ready);
        CHECK(client.is_connected());
        ++connections;
      });
      pub.detect_subscribers([&](bool ready) {
        CHECK(ready);
        CHECK(pub.has_subscribers());
        ++subscriptions;
      });
      CHECK_EQ(connections, cycle);
      CHECK_EQ(subscriptions, cycle);
      REQUIRE(client.init());
      REQUIRE(pub.init());
      CHECK_EQ(connections, cycle + 1);
      CHECK_EQ(subscriptions, cycle + 1);
      REQUIRE(client.deinit());
      REQUIRE(pub.deinit());
    }
  }

  TEST_CASE("public listeners reject calls before init and duplicate registrations") {
    MESSAGE("[intra-init] public listeners reject calls before init and duplicate registrations");

    Subscriber<int> sub(IntraTransport("guard_subscriber", "event"), InitType::kWithoutInit);
    CHECK_THROWS(sub.listen([](const int&) {}));
    REQUIRE(sub.init());
    CHECK(sub.listen([](const int&) {}));
    CHECK_THROWS(sub.listen([](const int&) {}));

    Server<std::string> fire_and_forget(IntraTransport("guard_fire_server", "null"), InitType::kWithoutInit);
    CHECK_THROWS(fire_and_forget.listen([](const std::string&) {}));
    REQUIRE(fire_and_forget.init());
    CHECK(fire_and_forget.listen([](const std::string&) {}));
    CHECK_THROWS(fire_and_forget.listen([](const std::string&) {}));

    Server<std::string, std::string> sync_server(IntraTransport("guard_sync_server", "null"), InitType::kWithoutInit);
    CHECK_THROWS(sync_server.listen([](const std::string&, std::string&) {}));
    REQUIRE(sync_server.init());
    CHECK(sync_server.listen([](const std::string& req, std::string& resp) { resp = req; }));
    CHECK_THROWS(sync_server.listen([](const std::string&, std::string&) {}));
    CHECK_THROWS(sync_server.listen_for_reply([](uint64_t, const std::string&) {}));
    CHECK_THROWS(sync_server.reply(1, std::string("wrong_mode")));

    Server<std::string, std::string> async_server(IntraTransport("guard_async_server", "null"), InitType::kWithoutInit);
    CHECK_THROWS(async_server.listen_for_reply([](uint64_t, const std::string&) {}));
    REQUIRE(async_server.init());
    CHECK(async_server.listen_for_reply([](uint64_t, const std::string&) {}));
    CHECK_THROWS(async_server.listen_for_reply([](uint64_t, const std::string&) {}));
    CHECK_THROWS(async_server.listen([](const std::string&, std::string&) {}));
    CHECK_FALSE(async_server.reply(777, std::string("no_request")));
  }

  TEST_CASE("client zero timeout branches remain usable when the intra server is connected") {
    MESSAGE("[intra-init] client zero timeout branches remain usable when the intra server is connected");

    Server<std::string, std::string> server(IntraTransport("factory_zero_timeout", "null"));
    Client<std::string, std::string> client("intra://factory_zero_timeout?event=null");

    REQUIRE(server.listen([](const std::string& req, std::string& resp) { resp = req + ":ok"; }));
    REQUIRE(client.wait_for_connected(1s));
    CHECK(client.wait_for_connected(0ms));

    std::string response;
    REQUIRE(client.invoke(std::string("ping"), response, 0ms));
    CHECK_EQ(response, "ping:ok");

    auto optional_response = client.invoke(std::string("pong"), 0ms);
    REQUIRE(optional_response.has_value());
    CHECK_EQ(optional_response.value(), "pong:ok");
  }

  TEST_CASE("safety quit finishes an active synchronous reply before deinit") {
    Server<std::string, std::string> server(IntraTransport("finish_reply", "null"));
    Client<std::string, std::string> client("intra://finish_reply?event=null");
    std::promise<void> entered;
    server.set_safety_quit(true);
    REQUIRE(server.listen([&server, &entered](const std::string& req, std::string& resp) {
      entered.set_value();
      CHECK(common_test::wait_until([&server] { return !server.has_inited(); }, 2s));
      resp = req;
    }));
    REQUIRE(client.wait_for_connected(1s));

    std::string response;
    std::thread caller([&client, &response] { CHECK(client.invoke(std::string("ping"), response, 3s)); });
    CHECK(entered.get_future().wait_for(2s) == std::future_status::ready);
    CHECK(server.deinit());
    caller.join();
    CHECK_EQ(response, "ping");
  }

  TEST_CASE("set ser type keeps schema family in sync") {
    MESSAGE("[intra-init] set ser type keeps schema family in sync");

    Publisher<Bytes> pub(IntraTransport("meta_override", "null"), InitType::kWithoutInit);

    pub.set_ser_type("demo.proto.Old", SchemaType::kProtobuf);
    CHECK(pub.get_schema_type() == SchemaType::kProtobuf);

    pub.set_ser_type("demo.proto.New");
    CHECK(pub.get_schema_type() == SchemaType::kProtobuf);

    pub.set_ser_type("vlink::zerocopy::RawData");
    CHECK(pub.get_schema_type() == SchemaType::kZeroCopy);

    pub.set_ser_type("demo.custom.Payload");
    CHECK(pub.get_schema_type() == SchemaType::kUnknown);

    pub.set_ser_type("string");
    CHECK(pub.get_schema_type() == SchemaType::kRaw);
  }
}

TEST_SUITE("intra-pubsub") {
  TEST_CASE("publisher restart during subscriber destruction fails until the callback returns") {
    const std::string url = "intra://publisher_pending_removal#direct";
    Publisher<int> first(url);
    Publisher<int> second(url);
    bool disconnected = false;
    first.detect_subscribers([&](bool connected) {
      if (!connected) {
        disconnected = true;
        CHECK(second.deinit());
        CHECK_FALSE(second.init());
        CHECK_FALSE(second.has_inited());
      }
    });

    {
      Subscriber<int> sub(url);
      REQUIRE(sub.listen([](const int&) {}));
    }

    CHECK(disconnected);
    REQUIRE(second.init());
    CHECK(second.has_inited());
  }

  TEST_CASE("queued byte fanout preserves the source on each subscriber loop") {
    MessageLoop first_loop;
    MessageLoop second_loop;
    MessageLoop* second_target = &first_loop;
    SUBCASE("one queued snapshot for both subscribers") {}
    SUBCASE("one snapshot shared by two queued tasks") { second_target = &second_loop; }
    Bytes first_value;
    Bytes second_value;
    Subscriber<Bytes> first("intra://event_bytes_fanout#direct");
    Subscriber<Bytes> second("intra://event_bytes_fanout#direct");
    REQUIRE(first.attach(&first_loop));
    REQUIRE(second.attach(second_target));
    REQUIRE(first.listen([&first_value](const Bytes& value) { first_value = value; }));
    REQUIRE(second.listen([&second_value](const Bytes& value) { second_value = value; }));

    Publisher<Bytes> publisher("intra://event_bytes_fanout#direct");
    std::vector<uint8_t> source(4096, 0x5A);
    const Bytes expected(source);
    REQUIRE(publisher.publish(Bytes::shallow_copy(source.data(), source.size())));
    std::memset(source.data(), 0xA5, source.size());

    REQUIRE(first_loop.spin_once(false));

    if (second_target == &second_loop) {
      REQUIRE(second_loop.spin_once(false));
    }

    CHECK(first_value == expected);
    CHECK(second_value == expected);
  }

  TEST_CASE("queued subscribers receive a snapshot when a direct callback rebinds the source") {
    MessageLoop first_loop;
    MessageLoop second_loop;
    MessageLoop* second_target = &first_loop;
    SUBCASE("both subscribers on one loop") {}
    SUBCASE("subscribers on separate loops") { second_target = &second_loop; }

    Bytes data{1};
    uint8_t source = 42;
    Subscriber<Bytes> direct("intra://event_rebound_bytes#direct");
    REQUIRE(direct.listen([&](const Bytes& value) {
      CHECK(value == Bytes{1});
      data = Bytes::shallow_copy(&source, 1);
    }));

    int received = 0;
    auto check = [&received](const Bytes& value) {
      CHECK(value == Bytes{42});
      ++received;
    };
    Subscriber<Bytes> first("intra://event_rebound_bytes#direct");
    Subscriber<Bytes> second("intra://event_rebound_bytes#direct");
    REQUIRE(first.attach(&first_loop));
    REQUIRE(second.attach(second_target));
    REQUIRE(first.listen(check));
    REQUIRE(second.listen(check));

    Publisher<Bytes> publisher("intra://event_rebound_bytes#direct");
    REQUIRE(publisher.publish(std::move(data)));
    source = 7;
    REQUIRE(first_loop.spin_once(false));

    if (second_target == &second_loop) {
      REQUIRE(second_loop.spin_once(false));
    }

    CHECK(received == 2);
  }

  TEST_CASE("queued subscribers receive the owned byte buffer") {
    MessageLoop first_loop;
    MessageLoop second_loop;
    MessageLoop* second_target = &first_loop;
    SUBCASE("both subscribers on one loop") {}
    SUBCASE("subscribers on separate loops") { second_target = &second_loop; }

    Bytes data = Bytes::create(4096);
    const auto* original = data.data();
    data.data()[4095] = 42;
    int received = 0;
    auto check = [&](const Bytes& value) {
      REQUIRE(value.size() == 4096U);
      CHECK(value.data() == original);
      CHECK(value.data()[4095] == 42);
      ++received;
    };

    Subscriber<Bytes> first("intra://event_owned_bytes");
    Subscriber<Bytes> second("intra://event_owned_bytes");
    REQUIRE(first.attach(&first_loop));
    REQUIRE(second.attach(second_target));
    REQUIRE(first.listen(check));
    REQUIRE(second.listen(check));

    Publisher<Bytes> publisher("intra://event_owned_bytes");
    REQUIRE(publisher.publish(std::move(data)));
    CHECK(data.empty());
    REQUIRE(first_loop.spin_once(false));

    if (second_target == &second_loop) {
      REQUIRE(second_loop.spin_once(false));
    }

    CHECK(received == 2);
  }

  TEST_CASE("subscribers keep their own loops when another role joins the topic") {
    MESSAGE("[intra-pubsub] subscribers keep their own loops when another role joins the topic");

    MessageLoop first_loop;
    MessageLoop second_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());

    std::atomic<int> received{0};
    std::atomic<bool> first_on_loop{false};
    std::atomic<bool> second_on_loop{false};
    Subscriber<int> first("intra://event_distinct_loops#direct");
    Subscriber<int> second("intra://event_distinct_loops#direct");
    REQUIRE(first.attach(&first_loop));
    REQUIRE(second.attach(&second_loop));
    REQUIRE(first.listen([&](const int& value) {
      first_on_loop.store(first_loop.is_in_same_thread() && value == 42, std::memory_order_relaxed);
      received.fetch_add(1, std::memory_order_release);
    }));
    REQUIRE(second.listen([&](const int& value) {
      second_on_loop.store(second_loop.is_in_same_thread() && value == 42, std::memory_order_relaxed);
      received.fetch_add(1, std::memory_order_release);
    }));

    Publisher<int> pub("intra://event_distinct_loops#direct");
    CHECK(pub.publish(42));
    CHECK(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 2; }, 1s));
    CHECK(first_on_loop.load(std::memory_order_relaxed));
    CHECK(second_on_loop.load(std::memory_order_relaxed));

    first.detach();
    second.detach();
    first_loop.quit();
    second_loop.quit();
    first_loop.wait_for_quit();
    second_loop.wait_for_quit();
  }

  TEST_CASE("queue mode delivers message to single subscriber") {
    MESSAGE("[intra-pubsub] queue mode delivers message to single subscriber");

    std::atomic<int> count{0};

    Publisher<std::string> pub(IntraTransport("event_q", "", 0, "queue"));
    Subscriber<std::string> sub("intra://event_q");

    sub.listen([&](const std::string& msg) {
      (void)msg;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.has_subscribers());
    CHECK(pub.publish("msg1"));

    std::this_thread::sleep_for(20ms);
    CHECK(count.load() == 1);

    pub.publish("msg2");
    pub.publish("msg3");
    std::this_thread::sleep_for(20ms);

    CHECK(count.load() == 3);
  }

  TEST_CASE("attached queue subscriber bypasses the intra pipeline") {
    MESSAGE("[intra-pubsub] attached queue subscriber bypasses the intra pipeline");

    MessageLoop loop;
    REQUIRE(loop.async_run());

    std::promise<void> release_blocker;
    auto release_future = release_blocker.get_future().share();
    std::promise<void> blocker_started;
    auto blocker_started_future = blocker_started.get_future();
    std::promise<void> blocker_done;
    auto blocker_done_future = blocker_done.get_future();

    Publisher<int> blocker_pub(IntraTransport("event_attached_bypass_blocker", "", 17, "queue"));
    Subscriber<int> blocker_sub(IntraTransport("event_attached_bypass_blocker", "", 17, "queue"));

    REQUIRE(blocker_sub.listen([&](const int&) {
      blocker_started.set_value();
      release_future.wait();
      blocker_done.set_value();
    }));

    Publisher<int> target_pub(IntraTransport("event_attached_bypass_target", "", 17, "queue"));
    Subscriber<int> target_sub(IntraTransport("event_attached_bypass_target", "", 17, "queue"), InitType::kWithoutInit);

    REQUIRE(target_sub.attach(&loop));
    REQUIRE(target_sub.init());

    std::promise<void> target_received;
    auto target_received_future = target_received.get_future();
    std::atomic<bool> callback_on_loop{false};

    REQUIRE(target_sub.listen([&](const int&) {
      callback_on_loop.store(loop.is_in_same_thread(), std::memory_order_release);
      target_received.set_value();
    }));

    REQUIRE(blocker_pub.publish(1));
    CHECK(blocker_started_future.wait_for(1s) == std::future_status::ready);

    REQUIRE(target_pub.publish(2));
    const bool target_ready = target_received_future.wait_for(1s) == std::future_status::ready;

    release_blocker.set_value();

    CHECK(blocker_done_future.wait_for(1s) == std::future_status::ready);
    CHECK(target_ready);
    CHECK(callback_on_loop.load(std::memory_order_acquire));

    CHECK(target_sub.detach());
    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("direct mode delivers message to subscriber") {
    MESSAGE("[intra-pubsub] direct mode delivers message to subscriber");

    std::atomic<int> count{0};

    Publisher<std::string> pub(IntraTransport("event_d", "", 0, "direct"));
    Subscriber<std::string> sub("intra://event_d#direct");

    sub.listen([&](const std::string& msg) {
      (void)msg;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish("direct_msg"));

    std::this_thread::sleep_for(20ms);
    CHECK(count.load() == 1);
  }

  TEST_CASE("direct callback may deinitialize its subscriber") {
    MESSAGE("[intra-pubsub] direct callback may deinitialize its subscriber");

    Publisher<int> pub(IntraTransport("event_direct_reentrant_deinit", "", 0, "direct"));
    Subscriber<int> deinit_sub("intra://event_direct_reentrant_deinit#direct");
    Subscriber<int> remaining_sub("intra://event_direct_reentrant_deinit#direct");
    bool deinit_callback_called = false;
    bool deinit_succeeded = false;
    int remaining_callback_count = 0;

    deinit_sub.listen([&](const int&) {
      deinit_callback_called = true;
      deinit_succeeded = deinit_sub.deinit();
    });
    remaining_sub.listen([&](const int&) { ++remaining_callback_count; });

    CHECK(pub.publish(1));
    CHECK(deinit_callback_called);
    CHECK(deinit_succeeded);
    CHECK(remaining_callback_count == 1);

    CHECK(pub.publish(2));
    CHECK(remaining_callback_count == 2);
  }

  TEST_CASE("stateful direct callback keeps its stored state") {
    MESSAGE("[intra-pubsub] stateful direct callback keeps its stored state");

    Publisher<int> pub(IntraTransport("event_direct_stateful_callback", "", 0, "direct"));
    Subscriber<int> sub("intra://event_direct_stateful_callback#direct");
    int observed_count = 0;

    sub.listen([count = 0, &observed_count](const int&) mutable { observed_count = ++count; });

    CHECK(pub.publish(1));
    CHECK_EQ(observed_count, 1);
    CHECK(pub.publish(2));
    CHECK_EQ(observed_count, 2);
  }

  TEST_CASE("nested direct delivery preserves the outer callback value") {
    MESSAGE("[intra-pubsub] nested direct delivery preserves the outer callback value");

    Publisher<int> outer_pub(IntraTransport("event_direct_nested_outer", "", 0, "direct"));
    Publisher<int> inner_pub(IntraTransport("event_direct_nested_inner", "", 0, "direct"));
    Subscriber<int> outer_sub("intra://event_direct_nested_outer#direct");
    Subscriber<int> inner_sub("intra://event_direct_nested_inner#direct");
    int outer_value_after_nested_delivery = 0;
    int inner_value = 0;

    inner_sub.listen([&](const int& value) { inner_value = value; });
    outer_sub.listen([&](const int& value) {
      CHECK(inner_pub.publish(22));
      outer_value_after_nested_delivery = value;
    });

    CHECK(outer_pub.publish(11));
    CHECK(inner_value == 22);
    CHECK(outer_value_after_nested_delivery == 11);
  }

  TEST_CASE("multiple subscribers each receive the published message") {
    MESSAGE("[intra-pubsub] multiple subscribers each receive the published message");

    std::atomic<int> count1{0};
    std::atomic<int> count2{0};

    Publisher<std::string> pub(IntraTransport("event_multi", "", 0, "queue"));
    Subscriber<std::string> sub1("intra://event_multi");
    Subscriber<std::string> sub2("intra://event_multi");

    sub1.listen([&](const std::string& msg) {
      (void)msg;

      count1.fetch_add(1, std::memory_order_relaxed);
    });
    sub2.listen([&](const std::string& msg) {
      (void)msg;

      count2.fetch_add(1, std::memory_order_relaxed);
    });

    for (int i = 0; i < 50; ++i) {
      if (pub.has_subscribers()) {
        break;
      }

      std::this_thread::sleep_for(20ms);
    }

    CHECK(pub.publish("broadcast"));
    std::this_thread::sleep_for(20ms);

    CHECK(count1.load() == 1);
    CHECK(count2.load() == 1);
  }

  TEST_CASE("force publish succeeds without any subscriber") {
    MESSAGE("[intra-pubsub] force publish succeeds without any subscriber");

    Publisher<std::string> pub(IntraTransport("event_force", "", 0, "queue"));

    for (int i = 0; i < 5; ++i) {
      CHECK(pub.publish("force_" + std::to_string(i), true));
    }
  }

  TEST_CASE("direct publish without subscriber reports no delivery") {
    MESSAGE("[intra-pubsub] direct publish without subscriber reports no delivery");

    Publisher<int> pub(IntraTransport("event_no_subscriber", "", 0, "direct"));

    CHECK_FALSE(pub.has_subscribers());
    CHECK_FALSE(pub.wait_for_subscribers(5ms));
    CHECK_FALSE(pub.publish(7));
    CHECK_FALSE(pub.publish(7, true));
  }

  TEST_CASE("pipeline mode delivers messages to subscriber") {
    MESSAGE("[intra-pubsub] pipeline mode delivers messages to subscriber");

    std::atomic<int> count{0};

    Publisher<int> pub(IntraTransport("event_pipeline1", "", 4, "queue"));
    Subscriber<int> sub("intra://event_pipeline1?pipeline=4");

    sub.listen([&](const int& val) {
      (void)val;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 8; ++i) {
      pub.publish(i);
    }

    std::this_thread::sleep_for(20ms);
    CHECK(count.load() > 0);
  }

  TEST_CASE("bytes payload is received intact") {
    MESSAGE("[intra-pubsub] bytes payload is received intact");

    std::atomic<bool> received{false};
    Bytes captured;

    Publisher<Bytes> pub(IntraTransport("event_bytes1", "", 0, "queue"));
    Subscriber<Bytes> sub("intra://event_bytes1");

    sub.listen([&](const Bytes& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(Bytes{1, 2, 3}));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    REQUIRE(captured.size() == 3u);
    CHECK(captured[0] == 1);
    CHECK(captured[1] == 2);
    CHECK(captured[2] == 3);
  }

  TEST_CASE("integer payload is received with correct value") {
    MESSAGE("[intra-pubsub] integer payload is received with correct value");

    std::atomic<bool> received{false};
    std::atomic<int> captured{0};

    Publisher<int> pub(IntraTransport("event_int1", "", 0, "queue"));
    Subscriber<int> sub("intra://event_int1");

    sub.listen([&](const int& val) {
      captured.store(val, std::memory_order_relaxed);
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(42));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK(captured.load() == 42);

    SUBCASE("subsequent publishes deliver updated values") {
      for (int v : {100, 200, 300}) {
        received.store(false, std::memory_order_release);
        pub.publish(v);

        CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
        CHECK(captured.load() == v);
      }
    }
  }

  TEST_CASE("string payload is received with correct value") {
    MESSAGE("[intra-pubsub] string payload is received with correct value");

    std::atomic<bool> received{false};
    std::string captured;

    Publisher<std::string> pub(IntraTransport("event_str1", "", 0, "queue"));
    Subscriber<std::string> sub("intra://event_str1");

    sub.listen([&](const std::string& val) {
      captured = val;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(std::string("hello_world")));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK(captured == "hello_world");
  }

  TEST_CASE("subscriber connect and disconnect events are detected") {
    MESSAGE("[intra-pubsub] subscriber connect and disconnect events are detected");

    std::atomic<int> detected_count{0};

    Publisher<int> pub(IntraTransport("event_detect1", "", 0, "queue"));

    pub.detect_subscribers([&](bool connected) {
      if (connected) {
        detected_count.fetch_add(1, std::memory_order_relaxed);
      }
    });

    {
      Subscriber<int> sub("intra://event_detect1");
      sub.listen([](const int& v) { (void)v; });
      std::this_thread::sleep_for(20ms);
      CHECK(pub.has_subscribers());
    }

    std::this_thread::sleep_for(20ms);
    CHECK(!pub.has_subscribers());
  }

  TEST_CASE("subscriber unlisten stops later callbacks") {
    MESSAGE("[intra-pubsub] subscriber unlisten stops later callbacks");

    std::atomic<int> count{0};

    Publisher<int> pub(IntraTransport("event_unlisten1", "", 0, "queue"));
    Subscriber<int> sub("intra://event_unlisten1");

    CHECK(sub.listen([&](const int&) { count.fetch_add(1, std::memory_order_relaxed); }));
    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(1));
    CHECK(common_test::wait_until([&count] { return count.load(std::memory_order_relaxed) == 1; }, 1s));

    CHECK(sub.deinit());
    CHECK_FALSE(sub.has_inited());
    CHECK(pub.publish(2, true));
    std::this_thread::sleep_for(20ms);
    CHECK_EQ(count.load(std::memory_order_relaxed), 1);
  }

  TEST_CASE("node metadata and loan fallbacks are stable for intra pubsub") {
    MESSAGE("[intra-pubsub] node metadata and loan fallbacks are stable for intra pubsub");

    Publisher<Bytes> pub(IntraTransport("event_meta_loan", "", 0, "queue"));
    Subscriber<Bytes> sub("intra://event_meta_loan");

    CHECK(pub.get_transport_type() == TransportType::kIntra);
    CHECK(sub.get_transport_type() == TransportType::kIntra);
    CHECK(pub.get_abstract_node() != nullptr);
    CHECK(sub.get_abstract_node() != nullptr);
    CHECK_FALSE(pub.is_support_loan());
    CHECK_FALSE(sub.is_support_loan());
    CHECK(pub.loan(16).empty());
    CHECK_FALSE(pub.return_loan(Bytes{1, 2, 3}));
    CHECK_FALSE(sub.return_loan(Bytes{1, 2, 3}));
    CHECK_FALSE(pub.attach(nullptr));
    CHECK_FALSE(pub.detach());
    CHECK_FALSE(sub.attach(nullptr));
    CHECK_FALSE(sub.detach());
  }

  TEST_CASE("direct subscriber suspend filters delivery until resume") {
    MESSAGE("[intra-pubsub] direct subscriber suspend filters delivery until resume");

    std::atomic<int> count{0};

    Publisher<int> pub(IntraTransport("event_direct_suspend", "", 0, "direct"));
    Subscriber<int> sub("intra://event_direct_suspend#direct");

    CHECK(sub.listen([&](const int&) { count.fetch_add(1, std::memory_order_relaxed); }));
    CHECK(pub.wait_for_subscribers(1s));

    CHECK(sub.suspend());
    CHECK(sub.is_suspend());
    CHECK_FALSE(pub.publish(1));
    CHECK_EQ(count.load(std::memory_order_relaxed), 0);

    CHECK(sub.resume());
    CHECK_FALSE(sub.is_suspend());
    CHECK(pub.publish(2));
    CHECK_EQ(count.load(std::memory_order_relaxed), 1);
  }

  TEST_CASE("queue subscriber suspend filters delivery until resume") {
    MESSAGE("[intra-pubsub] queue subscriber suspend filters delivery until resume");

    std::atomic<int> suspended_count{0};
    std::atomic<int> active_count{0};

    Publisher<int> pub(IntraTransport("event_queue_suspend", "", 0, "queue"));
    Subscriber<int> suspended("intra://event_queue_suspend");
    Subscriber<int> active("intra://event_queue_suspend");

    CHECK(suspended.listen([&](const int&) { suspended_count.fetch_add(1, std::memory_order_release); }));
    CHECK(active.listen([&](const int&) { active_count.fetch_add(1, std::memory_order_release); }));
    CHECK(pub.wait_for_subscribers(1s));

    CHECK(suspended.suspend());
    CHECK(suspended.is_suspend());
    CHECK(pub.publish(1));
    CHECK(common_test::wait_until([&active_count] { return active_count.load(std::memory_order_acquire) == 1; }, 1s));
    CHECK_EQ(suspended_count.load(std::memory_order_acquire), 0);

    CHECK(suspended.resume());
    CHECK_FALSE(suspended.is_suspend());
    CHECK(pub.publish(2));
    CHECK(common_test::wait_until(
        [&] {
          return active_count.load(std::memory_order_acquire) == 2 &&
                 suspended_count.load(std::memory_order_acquire) == 1;
        },
        1s));
  }

  TEST_CASE("queue publish task is discarded safely after publisher destruction") {
    MESSAGE("[intra-pubsub] queue publish task is discarded safely after publisher destruction");

    std::atomic<bool> blocker_entered{false};
    std::atomic<bool> release_blocker{false};
    std::atomic<bool> sentinel_received{false};

    Publisher<int> blocker_pub(IntraTransport("event_queue_destroy_blocker", "", 0, "queue"));
    Subscriber<int> blocker_sub("intra://event_queue_destroy_blocker");
    CHECK(blocker_sub.listen([&](const int&) {
      blocker_entered.store(true, std::memory_order_release);
      while (!release_blocker.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(1ms);
      }
    }));
    CHECK(blocker_pub.wait_for_subscribers(1s));
    CHECK(blocker_pub.publish(1));
    CHECK(common_test::wait_until([&blocker_entered] { return blocker_entered.load(std::memory_order_acquire); }, 1s));

    {
      Publisher<int> transient_pub(IntraTransport("event_queue_destroy_transient", "", 0, "queue"));
      CHECK(transient_pub.publish(42, true));
    }

    Publisher<int> sentinel_pub(IntraTransport("event_queue_destroy_sentinel", "", 0, "queue"));
    Subscriber<int> sentinel_sub("intra://event_queue_destroy_sentinel");
    CHECK(sentinel_sub.listen([&](const int&) { sentinel_received.store(true, std::memory_order_release); }));
    CHECK(sentinel_pub.wait_for_subscribers(1s));

    release_blocker.store(true, std::memory_order_release);
    CHECK(sentinel_pub.publish(7));
    CHECK(common_test::wait_until([&sentinel_received] { return sentinel_received.load(std::memory_order_acquire); },
                                  1s));
  }

  TEST_CASE("same address different events are isolated in direct pubsub") {
    MESSAGE("[intra-pubsub] same address different events are isolated in direct pubsub");

    std::atomic<int> a_count{0};
    std::atomic<int> b_count{0};
    std::atomic<int> a_last{0};
    std::atomic<int> b_last{0};

    Publisher<int> pub_a(IntraTransport("event_filter_direct", "a", 0, "direct"));
    Publisher<int> pub_b(IntraTransport("event_filter_direct", "b", 0, "direct"));
    Subscriber<int> sub_a("intra://event_filter_direct?event=a#direct");
    Subscriber<int> sub_b("intra://event_filter_direct?event=b#direct");

    CHECK(sub_a.listen([&](const int& value) {
      a_last.store(value, std::memory_order_relaxed);
      a_count.fetch_add(1, std::memory_order_relaxed);
    }));
    CHECK(sub_b.listen([&](const int& value) {
      b_last.store(value, std::memory_order_relaxed);
      b_count.fetch_add(1, std::memory_order_relaxed);
    }));

    CHECK(pub_a.wait_for_subscribers(1s));
    CHECK(pub_b.wait_for_subscribers(1s));
    CHECK(pub_a.publish(11));
    CHECK(pub_b.publish(22));

    CHECK_EQ(a_count.load(std::memory_order_relaxed), 1);
    CHECK_EQ(b_count.load(std::memory_order_relaxed), 1);
    CHECK_EQ(a_last.load(std::memory_order_relaxed), 11);
    CHECK_EQ(b_last.load(std::memory_order_relaxed), 22);
  }

  TEST_CASE("same address different events are isolated in queued pubsub") {
    MESSAGE("[intra-pubsub] same address different events are isolated in queued pubsub");

    std::atomic<int> a_count{0};
    std::atomic<int> b_count{0};

    Publisher<int> pub_a(IntraTransport("event_filter_queue", "a", 0, "queue"));
    Publisher<int> pub_b(IntraTransport("event_filter_queue", "b", 0, "queue"));
    Subscriber<int> sub_a("intra://event_filter_queue?event=a");
    Subscriber<int> sub_b("intra://event_filter_queue?event=b");

    CHECK(sub_a.listen([&](const int&) { a_count.fetch_add(1, std::memory_order_release); }));
    CHECK(sub_b.listen([&](const int&) { b_count.fetch_add(1, std::memory_order_release); }));
    CHECK(pub_a.wait_for_subscribers(1s));
    CHECK(pub_b.wait_for_subscribers(1s));

    CHECK(pub_a.publish(1));
    CHECK(pub_b.publish(2));

    CHECK(common_test::wait_until(
        [&] { return a_count.load(std::memory_order_acquire) == 1 && b_count.load(std::memory_order_acquire) == 1; },
        1s));
  }

  TEST_CASE("invalid raw bytes are dropped before typed subscriber callback") {
    MESSAGE("[intra-pubsub] invalid raw bytes are dropped before typed subscriber callback");

    std::atomic<int> delivered{0};

    Publisher<Bytes> pub(IntraTransport("event_bad_typed_bytes", "", 0, "direct"));
    Subscriber<int> sub("intra://event_bad_typed_bytes#direct");

    CHECK(sub.listen([&](const int&) { delivered.fetch_add(1, std::memory_order_relaxed); }));
    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(Bytes{0x01}));

    CHECK_EQ(delivered.load(std::memory_order_relaxed), 0);
  }

  TEST_CASE("string receive reuse defaults on and can be disabled before listen") {
    static_assert(Serializer::is_reuse_supported<std::string>());
    static_assert(Serializer::is_reuse_supported<int>());
    static_assert(!Serializer::is_reuse_supported<Bytes>());
    static_assert(!Serializer::is_reuse_supported<std::shared_ptr<std::string>>());

    Publisher<std::string> pub("intra://string_receive_reuse#direct");
    Subscriber<std::string> reused("intra://string_receive_reuse#direct");
    Subscriber<std::string> fresh("intra://string_receive_reuse#direct");
    fresh.set_reuse_enabled(false);

    const std::string large(512, 's');
    size_t reused_capacity = 0;
    size_t fresh_capacity = 0;

    REQUIRE(reused.listen([&reused_capacity](const std::string& value) { reused_capacity = value.capacity(); }));
    REQUIRE(fresh.listen([&fresh_capacity](const std::string& value) { fresh_capacity = value.capacity(); }));
    REQUIRE(pub.publish(large));
    REQUIRE(pub.publish(""));
    CHECK_GE(reused_capacity, large.size());
    CHECK_EQ(fresh_capacity, std::string{}.capacity());
  }

#ifdef VLINK_TEST_SUPPORT_FLATBUFFERS
  TEST_CASE("reusing flatbuffers subscriber clears a field omitted by the next table") {
    static_assert(Serializer::is_reuse_supported<fbs::MessageT>());
    static_assert(!Serializer::is_reuse_supported<const fbs::Message*>());
    static_assert(!Serializer::is_reuse_supported<common_test::FlatMessageBuilder>());
    static_assert(!Serializer::is_reuse_supported<std::shared_ptr<fbs::MessageT>>());

    Publisher<Bytes> pub("intra://flat_table_reuse#direct");
    Subscriber<fbs::MessageT> sub("intra://flat_table_reuse#direct");
    int deliveries = 0;
    REQUIRE(sub.listen([&deliveries](const fbs::MessageT& msg) {
      ++deliveries;
      CHECK_EQ(msg.type, deliveries);
      CHECK_EQ(msg.value, deliveries == 1 ? "first" : "");
    }));

    for (uint32_t type : {1U, 2U}) {
      flatbuffers::FlatBufferBuilder builder;
      const auto text = type == 1U ? builder.CreateString("first") : flatbuffers::Offset<flatbuffers::String>{};
      builder.Finish(fbs::CreateMessage(builder, type, text));
      REQUIRE(pub.publish(Bytes::shallow_copy(builder.GetBufferPointer(), builder.GetSize())));

      if (type == 1U) {
        REQUIRE(pub.publish(Bytes{0x01}));
        CHECK_EQ(deliveries, 1);
      }
    }

    CHECK_EQ(deliveries, 2);
  }
#endif

#ifdef VLINK_TEST_SUPPORT_PROTOBUF
  TEST_CASE("reusing protobuf subscriber isolates nested deliveries and clears omitted fields") {
    using Msg = pb::MessageBatch;
    static_assert(Serializer::is_reuse_supported<Msg>());
    static_assert(!Serializer::is_reuse_supported<Msg*>());
    static_assert(!Serializer::is_reuse_supported<std::shared_ptr<Msg>>());

    Publisher<Msg> pub("intra://proto_reuse_sub#direct");
    Subscriber<Msg> sub("intra://proto_reuse_sub#direct");
    const Msg empty;
    const int warm_size = empty.messages().Capacity() + 2;
    Msg outer;
    for (int i = 0; i < warm_size; ++i) {
      outer.add_messages()->set_value("outer");
    }

    Msg nested;
    nested.add_messages()->set_value("nested");
    int deliveries = 0;

    REQUIRE(sub.listen([&deliveries, &pub, &nested, warm_size](const Msg& msg) {
      ++deliveries;

      if (deliveries == 1) {
        CHECK(pub.publish(nested));
        REQUIRE_EQ(msg.messages_size(), warm_size);
        CHECK_EQ(msg.messages(0).value(), "outer");
      } else if (deliveries == 2) {
        REQUIRE_EQ(msg.messages_size(), 1);
        CHECK_EQ(msg.messages(0).value(), "nested");
      } else {
        CHECK_EQ(msg.messages_size(), 0);
        CHECK_GE(msg.messages().Capacity(), warm_size);
      }
    }));

    CHECK(pub.publish(outer));
    CHECK(pub.publish(empty));
    CHECK_EQ(deliveries, 3);
  }

  TEST_CASE("protobuf subscriber handles a direct publish from a thread-local destructor") {
    using Msg = pb::MessageBatch;
    Publisher<Msg> pub("intra://proto_reuse_thread_exit#direct");
    Subscriber<Msg> sub("intra://proto_reuse_thread_exit#direct");
    Msg warm;
    warm.add_messages()->set_value("warm");
    Msg last;
    last.add_messages()->set_value("last");
    std::vector<uintptr_t> addresses;
    std::string last_value;

    sub.set_reuse_enabled(true);
    REQUIRE(sub.listen([&addresses, &last_value](const Msg& msg) {
      addresses.push_back(reinterpret_cast<uintptr_t>(&msg));
      last_value = msg.messages_size() == 1 ? msg.messages(0).value() : "";
    }));

    std::thread worker([&pub, &last, &warm]() {
      struct FinalPublish final {
        Publisher<Msg>& pub;
        const Msg& msg;

        ~FinalPublish() { (void)pub.publish(msg); }
      };

      thread_local FinalPublish on_exit{pub, last};
      (void)pub.publish(warm);
    });
    worker.join();

    REQUIRE_EQ(addresses.size(), 2);
    CHECK_NE(addresses.front(), addresses.back());
    CHECK_EQ(last_value, "last");
  }
#endif

  TEST_CASE("serialization round trip succeeds for available message types") {
    MESSAGE("[intra-pubsub] serialization round trip succeeds for available message types");

#if defined(VLINK_TEST_SUPPORT_PROTOBUF)
    SUBCASE("protobuf message round trip") {
      std::atomic<bool> received{false};
      pb::Message captured;

      Publisher<pb::Message> pub(IntraTransport("event_pb_msg", "", 0, "queue"));
      Subscriber<pb::Message> sub("intra://event_pb_msg");

      sub.listen([&](const pb::Message& msg) {
        captured = msg;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      pb::Message msg;
      msg.set_value("proto_test");
      CHECK(pub.publish(msg));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
      CHECK(captured.value() == "proto_test");
    }
#endif

#if defined(VLINK_TEST_SUPPORT_FLATBUFFERS)
    SUBCASE("flatbuffers message round trip") {
      std::atomic<bool> received{false};

      Publisher<fbs::MessageT> pub(IntraTransport("event_fbs_msg", "", 0, "queue"));
      Subscriber<fbs::MessageT> sub("intra://event_fbs_msg");

      sub.listen([&](const fbs::MessageT& msg) {
        (void)msg;

        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      fbs::MessageT msg;
      msg.value = "flatbuffers_test";
      CHECK(pub.publish(msg));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    }
#endif

    SUBCASE("plain int always works") {
      std::atomic<bool> received{false};
      std::atomic<int> val{0};

      Publisher<int> pub(IntraTransport("event_ser_int1", "", 0, "queue"));
      Subscriber<int> sub("intra://event_ser_int1");

      sub.listen([&](const int& v) {
        val.store(v, std::memory_order_relaxed);
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));
      pub.publish(99);

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
      CHECK(val.load() == 99);
    }
  }
}

TEST_SUITE("intra-method") {
  TEST_CASE("attached response callbacks can invoke the same client synchronously") {
    MessageLoop client_loop;
    MessageLoop server_loop;
    REQUIRE(client_loop.async_run());
    REQUIRE(server_loop.async_run());
    Server<std::string, std::string> server("intra://method_nested_response#queue");
    Client<std::string, std::string> client("intra://method_nested_response#queue");
    REQUIRE(server.attach(&server_loop));
    REQUIRE(client.attach(&client_loop));
    REQUIRE(server.listen([](const std::string& req, std::string& resp) { resp = req; }));
    REQUIRE(client.wait_for_connected(1s));
    std::promise<std::optional<std::string>> response;
    auto result = response.get_future();
    REQUIRE(client.invoke("outer", [&](const std::string&) { response.set_value(client.invoke("inner", 2s)); }));
    REQUIRE(result.wait_for(3s) == std::future_status::ready);
    CHECK(result.get() == std::optional<std::string>("inner"));
  }

  TEST_CASE("a client cannot restart until its pending removal completes") {
    const std::string url = "intra://method_client_remove#direct";
    Server<int, int> server(url);
    Client<int, int> first(url);
    Client<int, int> second(url);
    REQUIRE(server.listen([&](const int& request, int& response) {
      if (request == 1) {
        CHECK(second.deinit());
        CHECK_FALSE(second.init());
        CHECK_FALSE(second.has_inited());
      }
      response = request;
    }));

    REQUIRE(first.invoke(1, 1s) == 1);
    REQUIRE(second.init());
    CHECK(second.invoke(2, 1s) == 2);
  }

  TEST_CASE("queued requests cannot cross a server restart") {
    MessageLoop loop;
    const std::string url = "intra://method_server_restart#direct";
    Server<int, int> server(url);
    Client<int, int> client(url);
    int handled = 0;
    int received = 0;
    auto handler = [&](const int& request, int& response) {
      handled += request;
      response = request;
    };
    REQUIRE(server.attach(&loop));
    REQUIRE(server.listen(handler));
    auto pending = client.async_invoke(1);
    REQUIRE(client.invoke(1, [&](const int& value) { received += value; }));
    REQUIRE_EQ(loop.get_task_count(), 2U);
    REQUIRE(server.deinit());
    REQUIRE(server.init());
    REQUIRE(server.listen(handler));
    REQUIRE(loop.spin_once(false));
    CHECK_EQ(handled, 0);
    CHECK_EQ(received, 0);
    REQUIRE(pending.wait_for(0ms) == std::future_status::ready);
    CHECK_THROWS_AS(pending.get(), std::future_error);
    REQUIRE(client.invoke(2, [&](const int& value) { received += value; }));
    REQUIRE(loop.spin_once(false));
    CHECK_EQ(handled, 2);
    CHECK_EQ(received, 2);
  }

  TEST_CASE("queued replies cannot cross a client restart") {
    MessageLoop loop;
    const std::string url = "intra://method_client_restart#direct";
    int received = 0;
    Server<int, int> server(url);
    Client<int, int> client(url);
    SUBCASE("request is queued on the server") { REQUIRE(server.attach(&loop)); }
    SUBCASE("response is queued on the client") { REQUIRE(client.attach(&loop)); }
    REQUIRE(server.listen([](const int& request, int& response) { response = request; }));

    REQUIRE(client.invoke(1, [&](const int& value) { received += value; }));
    REQUIRE(loop.get_task_count() == 1U);
    const bool attached = client.get_message_loop() == &loop;
    REQUIRE(client.deinit());
    REQUIRE(client.init());
    if (attached) {
      REQUIRE(client.attach(&loop));
    }
    REQUIRE(loop.spin_once(false));
    CHECK(received == 0);

    REQUIRE(client.invoke(2, [&](const int& value) { received += value; }));
    REQUIRE(loop.spin_once(false));
    CHECK(received == 2);
  }

  TEST_CASE("server and asynchronous client retain different attached loops") {
    MESSAGE("[intra-method] server and asynchronous client retain different attached loops");

    MessageLoop server_loop;
    MessageLoop client_loop;
    REQUIRE(server_loop.async_run());
    REQUIRE(client_loop.async_run());
    std::atomic<bool> server_on_loop{false};
    std::atomic<bool> client_on_loop{false};
    std::atomic<bool> received{false};

    Server<int, int> server("intra://method_distinct_loops");
    REQUIRE(server.attach(&server_loop));
    REQUIRE(server.listen([&](const int& request, int& response) {
      server_on_loop.store(server_loop.is_in_same_thread(), std::memory_order_relaxed);
      response = request + 1;
    }));
    Client<int, int> client("intra://method_distinct_loops");
    REQUIRE(client.attach(&client_loop));
    CHECK(client.invoke(41, [&](const int& response) {
      client_on_loop.store(client_loop.is_in_same_thread() && response == 42, std::memory_order_relaxed);
      received.store(true, std::memory_order_release);
    }));
    CHECK(common_test::wait_until([&] { return received.load(std::memory_order_acquire); }, 1s));
    server.detach();
    client.detach();
    server_loop.quit();
    client_loop.quit();
    server_loop.wait_for_quit();
    client_loop.wait_for_quit();
    CHECK(server_on_loop.load(std::memory_order_relaxed));
    CHECK(client_on_loop.load(std::memory_order_relaxed));
  }

  TEST_CASE("synchronous calls complete from either attached endpoint loop") {
    MESSAGE("[intra-method] synchronous calls complete from either attached endpoint loop");

    MessageLoop server_loop;
    MessageLoop client_loop;
    REQUIRE(server_loop.async_run());
    REQUIRE(client_loop.async_run());
    Server<int, int> server("intra://method_sync_attached_loops");
    Client<int, int> client("intra://method_sync_attached_loops");
    REQUIRE(server.attach(&server_loop));
    REQUIRE(client.attach(&client_loop));
    REQUIRE(server.listen([](const int& request, int& response) { response = request + 1; }));

    MessageLoop* caller_loop = &client_loop;
    SUBCASE("client loop receives the synchronous acknowledgement while blocked") {}
    SUBCASE("server loop executes its own synchronous request inline") { caller_loop = &server_loop; }

    std::promise<bool> completed;
    auto future = completed.get_future();
    CHECK(caller_loop->post_task([&] {
      int response = 0;
      completed.set_value(client.invoke(41, response, 1s) && response == 42);
    }));
    const bool ready = future.wait_for(2s) == std::future_status::ready;
    server.detach();
    client.detach();
    server_loop.quit();
    client_loop.quit();
    server_loop.wait_for_quit();
    client_loop.wait_for_quit();
    CHECK(ready);

    if (ready) {
      CHECK(future.get());
    }
  }

  TEST_CASE("fire and forget send increments server receive counter") {
    MESSAGE("[intra-method] fire and forget send increments server receive counter");

    std::atomic<int> counter{0};

    Server<std::string> server(IntraTransport("test_send1", "null"));
    server.listen([&](const std::string& req) {
      (void)req;

      counter.fetch_add(1, std::memory_order_relaxed);
    });

    Client<std::string> client("intra://test_send1?event=null");

    CHECK(client.wait_for_connected(1s));
    CHECK(client.is_connected());
    CHECK(client.send("send"));

    std::this_thread::sleep_for(20ms);
    CHECK(counter.load() == 1);

    CHECK(client.send("send2"));
    std::this_thread::sleep_for(20ms);
    CHECK(counter.load() == 2);
  }

  TEST_CASE("invoke returns correct response via multiple overloads") {
    MESSAGE("[intra-method] invoke returns correct response via multiple overloads");

    Server<std::string, std::string> server(IntraTransport("test_invoke2", "null"));
    server.listen([](const std::string& req, std::string& resp) {
      (void)req;

      resp = "response";
    });

    Client<std::string, std::string> client("intra://test_invoke2?event=null");
    CHECK(client.wait_for_connected(1s));

    SUBCASE("future based async") {
      auto fut = client.async_invoke("invoke");

      REQUIRE(fut.wait_for(5s) == std::future_status::ready);
      CHECK(fut.get() == "response");
    }

    SUBCASE("optional synchronous") {
      auto resp = client.invoke("invoke");

      CHECK(resp.has_value());
      CHECK(*resp == "response");
    }

    SUBCASE("synchronous with ref out param") {
      std::string out;
      bool ok = client.invoke("invoke", out, 5s);

      CHECK(ok);
      CHECK(out == "response");
    }

    SUBCASE("multiple sequential invocations succeed") {
      for (int i = 0; i < 5; ++i) {
        auto resp = client.invoke("invoke");

        CHECK(resp.has_value());
        CHECK(*resp == "response");
      }
    }
  }

  TEST_CASE("invoke returns empty when response type is mismatched") {
    MESSAGE("[intra-method] invoke returns empty when response type is mismatched");

    Server<Bytes, Bytes> server(IntraTransport("test_bad_resp", "null"));
    server.listen([](const Bytes& req, Bytes& resp) {
      (void)req;

      resp = Bytes{0x01};
    });

    Client<int, int> client("intra://test_bad_resp?event=null");
    CHECK(client.wait_for_connected(1s));

    int out = 1234;
    CHECK_FALSE(client.invoke(7, out, 5s));
    CHECK(out == 1234);

    auto resp = client.invoke(7, 5s);
    CHECK_FALSE(resp.has_value());
  }

  TEST_CASE("deferred reply is not supported for intra server") {
    MESSAGE("[intra-method] deferred reply is not supported for intra server");

    Server<std::string, std::string> server(IntraTransport("test_async_reply3", "null"));
    server.listen([](const std::string& req, std::string& resp) {
      (void)req;

      resp = "sync_response";
    });

    Client<std::string, std::string> client("intra://test_async_reply3?event=null");
    CHECK(client.wait_for_connected(1s));

    auto resp = client.invoke("request");
    CHECK(resp.has_value());
    CHECK(*resp == "sync_response");

    Server<std::string, std::string> server2(IntraTransport("test_async_reply3b", "null"));
    server2.listen_for_reply([](uint64_t, const std::string&) {});
    CHECK_FALSE(server2.reply(1, std::string("x")));
  }

  TEST_CASE("async callback invoke delivers response") {
    MESSAGE("[intra-method] async callback invoke delivers response");

    MessageLoop loop;
    REQUIRE(loop.async_run());

    std::atomic<bool> server_on_loop{false};

    Server<std::string, std::string> server(IntraTransport("test_async_cb4", "null"));
    REQUIRE(server.attach(&loop));
    server.listen([&](const std::string& req, std::string& resp) {
      (void)req;

      server_on_loop.store(loop.is_in_same_thread(), std::memory_order_release);
      resp = "cb_response";
    });

    Client<std::string, std::string> client("intra://test_async_cb4?event=null");
    REQUIRE(client.attach(&loop));
    CHECK(client.wait_for_connected(1s));

    std::atomic<bool> got_response{false};
    std::atomic<bool> client_on_loop{false};
    std::string received_resp;

    bool ok = client.invoke("msg", [&](const std::string& resp) {
      received_resp = resp;
      client_on_loop.store(loop.is_in_same_thread(), std::memory_order_release);
      got_response.store(true, std::memory_order_release);
    });

    CHECK(ok);

    CHECK(common_test::wait_until([&got_response] { return got_response.load(std::memory_order_acquire); }, 1s));
    CHECK(received_resp == "cb_response");
    CHECK(server_on_loop.load(std::memory_order_acquire));
    CHECK(client_on_loop.load(std::memory_order_acquire));

    CHECK(client.detach());
    CHECK(server.detach());
    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("detect connected callback fires when client connects to server") {
    MESSAGE("[intra-method] detect connected callback fires when client connects to server");

    std::atomic<bool> connected_event{false};

    Server<std::string, std::string> server(IntraTransport("test_detect_conn", "null"));
    server.listen([](const std::string& req, std::string& resp) {
      (void)req;

      resp = "ok";
    });

    Client<std::string, std::string> client("intra://test_detect_conn?event=null");
    client.detect_connected([&](bool connected) {
      if (connected) {
        connected_event.store(true, std::memory_order_release);
      }
    });

    CHECK(common_test::wait_until([&connected_event] { return connected_event.load(std::memory_order_acquire); }, 1s));
  }

  TEST_CASE("server listen retries with a new handler after a connection callback throws") {
    const std::string url = "intra://server_listen_retry?event=e#direct";
    int connections = 0;
    int disconnections = 0;
    auto on_connection = [&connections, &disconnections](bool connected) {
      if (connected) {
        if (++connections == 2) {
          throw std::runtime_error("reject connection");
        }
      } else if (++disconnections == 1) {
        throw std::logic_error("reject disconnection");
      }
    };
    Client<int, int> client(url);
    Client<int, int> peer(url);
    client.detect_connected(on_connection);
    peer.detect_connected(on_connection);

    Server<int, int> server(url);
    Subscriber<int> subscriber(url);
    REQUIRE(subscriber.listen([&server](const int&) {
      CHECK_THROWS_AS(server.listen([](const int&, int& reply) { reply = 1; }), std::runtime_error);
    }));
    REQUIRE(Publisher<int>(url).publish(1));
    CHECK_FALSE(client.is_connected());
    CHECK_EQ(disconnections, 2);
    REQUIRE(server.listen([](const int&, int& reply) { reply = 2; }));
    CHECK_EQ(connections, 4);

    int reply = 0;
    REQUIRE(client.invoke(0, reply, 1s));
    CHECK_EQ(reply, 2);
    REQUIRE(server.deinit());
    CHECK_FALSE(client.is_connected());
    CHECK_EQ(disconnections, 4);
  }

  TEST_CASE("client without a server reports connection state and rpc failure") {
    MESSAGE("[intra-method] client without a server reports connection state and rpc failure");

    Client<std::string> fire_and_forget("intra://missing_fire_and_forget?event=null");
    CHECK_FALSE(fire_and_forget.is_connected());
    CHECK_FALSE(fire_and_forget.wait_for_connected(5ms));
    CHECK(fire_and_forget.send("drop"));

    Client<std::string, std::string> client("intra://missing_rpc?event=null");
    std::string out = "unchanged";
    CHECK_FALSE(client.is_connected());
    CHECK_FALSE(client.invoke("req", out, 5ms));
    CHECK_EQ(out, "unchanged");
    CHECK_FALSE(client.invoke("req", 5ms).has_value());
  }

  TEST_CASE("server and client lifecycle deinit updates connection state") {
    MESSAGE("[intra-method] server and client lifecycle deinit updates connection state");

    Server<std::string, std::string> server(IntraTransport("test_lifecycle_deinit", "null"));
    server.listen([](const std::string& req, std::string& resp) { resp = req; });

    Client<std::string, std::string> client("intra://test_lifecycle_deinit?event=null");
    CHECK(client.wait_for_connected(1s));
    CHECK(client.is_connected());
    CHECK(server.get_abstract_node() != nullptr);
    CHECK(client.get_abstract_node() != nullptr);
    CHECK_FALSE(server.return_loan(Bytes{1}));
    CHECK_FALSE(client.return_loan(Bytes{1}));

    CHECK(server.deinit());
    CHECK_FALSE(server.has_inited());
    CHECK_FALSE(client.wait_for_connected(5ms));
  }

  TEST_CASE("direct server suspend blocks rpc until resume") {
    MESSAGE("[intra-method] direct server suspend blocks rpc until resume");

    Server<std::string, std::string> server(IntraTransport("test_direct_rpc_suspend", "null", 0, "direct"));
    server.listen([](const std::string& req, std::string& resp) { resp = req + "_resp"; });

    Client<std::string, std::string> client(IntraTransport("test_direct_rpc_suspend", "null", 0, "direct"));
    CHECK(client.wait_for_connected(1s));
    CHECK(client.is_connected());
    CHECK_FALSE(server.attach(nullptr));
    CHECK_FALSE(server.detach());
    CHECK_FALSE(client.attach(nullptr));
    CHECK_FALSE(client.detach());

    CHECK(server.suspend());
    CHECK(server.is_suspend());
    std::string out = "unchanged";
    CHECK_FALSE(client.invoke("blocked", out, 20ms));
    CHECK_EQ(out, "unchanged");

    CHECK(server.resume());
    CHECK_FALSE(server.is_suspend());
    CHECK(client.invoke("ok", out, 1s));
    CHECK_EQ(out, "ok_resp");
  }

  TEST_CASE("nested direct client callback preserves the outer response") {
    MESSAGE("[intra-method] nested direct client callback preserves the outer response");

    Server<int, int> outer_server(IntraTransport("test_direct_nested_client_outer", "null", 0, "direct"));
    Server<int, int> inner_server(IntraTransport("test_direct_nested_client_inner", "null", 0, "direct"));
    Client<int, int> outer_client(IntraTransport("test_direct_nested_client_outer", "null", 0, "direct"));
    Client<int, int> inner_client(IntraTransport("test_direct_nested_client_inner", "null", 0, "direct"));
    int outer_response_after_nested_call = 0;
    int inner_response = 0;

    CHECK(outer_server.listen([](const int& request, int& response) { response = request + 1; }));
    CHECK(inner_server.listen([](const int& request, int& response) { response = request + 1; }));
    CHECK(outer_client.wait_for_connected(1s));
    CHECK(inner_client.wait_for_connected(1s));

    CHECK(outer_client.invoke(10, [&](const int& response) {
      CHECK(inner_client.invoke(20, [&](const int& nested_response) { inner_response = nested_response; }));
      outer_response_after_nested_call = response;
    }));
    CHECK(inner_response == 21);
    CHECK(outer_response_after_nested_call == 11);
  }

  TEST_CASE("nested queue rpc on the same pipeline does not deadlock") {
    MESSAGE("[intra-method] nested queue rpc on the same pipeline does not deadlock");

    Server<int, int> inner_server(IntraTransport("test_queue_nested_inner", "null", 17, "queue"));
    Client<int, int> inner_client(IntraTransport("test_queue_nested_inner", "null", 17, "queue"));
    Server<int, int> outer_server(IntraTransport("test_queue_nested_outer", "null", 17, "queue"));
    Client<int, int> outer_client(IntraTransport("test_queue_nested_outer", "null", 17, "queue"));

    CHECK(inner_server.listen([](const int& request, int& response) { response = request + 1; }));
    CHECK(outer_server.listen([&](const int& request, int& response) {
      int inner_response = 0;

      if (inner_client.invoke(request, inner_response, 1s)) {
        response = inner_response + 1;
      }
    }));
    REQUIRE(inner_client.wait_for_connected(1s));
    REQUIRE(outer_client.wait_for_connected(1s));

    int response = 0;
    CHECK(outer_client.invoke(10, response, 1s));
    CHECK_EQ(response, 12);
  }

  TEST_CASE("direct fire and forget calls server without response callback") {
    MESSAGE("[intra-method] direct fire and forget calls server without response callback");

    std::atomic<int> count{0};

    Server<std::string> server(IntraTransport("test_direct_send", "null", 0, "direct"));
    server.listen([&](const std::string& req) {
      if (req == "payload") {
        count.fetch_add(1, std::memory_order_relaxed);
      }
    });

    Client<std::string> client(IntraTransport("test_direct_send", "null", 0, "direct"));
    CHECK(client.wait_for_connected(1s));
    CHECK(client.send("payload"));
    CHECK_EQ(count.load(std::memory_order_relaxed), 1);
  }

  TEST_CASE("queue fire and forget skips a suspended server and preserves later tasks") {
    MESSAGE("[intra-method] queue fire and forget skips a suspended server and preserves later tasks");

    std::atomic<int> suspended_count{0};
    std::atomic<int> sentinel_count{0};
    std::atomic<int> other_event_count{0};

    Server<std::string> suspended_server(IntraTransport("test_queue_fire_suspend", "null", 0, "queue"));
    Server<std::string> other_event_server(IntraTransport("test_queue_fire_suspend", "other", 0, "queue"));
    Client<std::string> client(IntraTransport("test_queue_fire_suspend", "null", 0, "queue"));
    Server<std::string> sentinel_server(IntraTransport("test_queue_fire_sentinel", "null", 0, "queue"));
    Client<std::string> sentinel_client(IntraTransport("test_queue_fire_sentinel", "null", 0, "queue"));

    CHECK(
        suspended_server.listen([&](const std::string&) { suspended_count.fetch_add(1, std::memory_order_release); }));
    CHECK(other_event_server.listen(
        [&](const std::string&) { other_event_count.fetch_add(1, std::memory_order_release); }));
    CHECK(sentinel_server.listen([&](const std::string&) { sentinel_count.fetch_add(1, std::memory_order_release); }));
    CHECK(client.wait_for_connected(1s));
    CHECK(sentinel_client.wait_for_connected(1s));

    CHECK(suspended_server.suspend());
    CHECK(client.send("blocked"));
    CHECK(sentinel_client.send("after_blocked"));
    CHECK(
        common_test::wait_until([&sentinel_count] { return sentinel_count.load(std::memory_order_acquire) == 1; }, 1s));
    CHECK_EQ(suspended_count.load(std::memory_order_acquire), 0);
    CHECK_EQ(other_event_count.load(std::memory_order_acquire), 0);

    CHECK(suspended_server.resume());
    CHECK(client.send("resumed"));
    CHECK(sentinel_client.send("after_resumed"));
    CHECK(common_test::wait_until(
        [&] {
          return sentinel_count.load(std::memory_order_acquire) == 2 &&
                 suspended_count.load(std::memory_order_acquire) == 1;
        },
        1s));
    CHECK_EQ(other_event_count.load(std::memory_order_acquire), 0);
  }

#if defined(VLINK_TEST_SUPPORT_PROTOBUF)
  TEST_CASE("protobuf request response invoke returns correct computed value") {
    MESSAGE("[intra-method] protobuf request response invoke returns correct computed value");

    Server<pb::Request, pb::Response> server(IntraTransport("test_pb_rpc", "null"));
    server.listen([](const pb::Request& req, pb::Response& resp) { resp.set_value(std::to_string(req.type() * 2)); });

    Client<pb::Request, pb::Response> client("intra://test_pb_rpc?event=null");
    CHECK(client.wait_for_connected(1s));

    pb::Request req;
    req.set_type(21);
    auto resp = client.invoke(req);

    CHECK(resp.has_value());
    CHECK(resp->value() == "42");
  }
#endif
}

TEST_SUITE("intra-field") {
  TEST_CASE("dynamic data string payload round trip") {
    MESSAGE("[intra-field] dynamic data string payload round trip");

    std::atomic<bool> received{false};
    DynamicData captured;

    Publisher<DynamicData> pub(IntraTransport("event_dyn_str", "", 0, "queue"));
    Subscriber<DynamicData> sub("intra://event_dyn_str");

    sub.listen([&](const DynamicData& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    DynamicData data;
    data.load("type_str", std::string("hello"));
    CHECK(pub.publish(data));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK(captured.get_type() == "type_str");
    CHECK(!captured.is_empty());
    CHECK(captured.as<std::string>() == "hello");
  }

  TEST_CASE("dynamic data int payload round trip") {
    MESSAGE("[intra-field] dynamic data int payload round trip");

    std::atomic<bool> received{false};
    DynamicData captured;

    Publisher<DynamicData> pub(IntraTransport("event_dyn_int", "", 0, "queue"));
    Subscriber<DynamicData> sub("intra://event_dyn_int");

    sub.listen([&](const DynamicData& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    DynamicData data;
    data.load("type_int", 42);
    CHECK(pub.publish(data));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK(captured.get_type() == "type_int");
    CHECK(captured.as<int>() == 42);
  }

  TEST_CASE("dynamic data bytes payload is received intact") {
    MESSAGE("[intra-field] dynamic data bytes payload is received intact");

    std::atomic<bool> received{false};
    DynamicData captured;

    Publisher<DynamicData> pub(IntraTransport("event_dyn_bytes", "", 0, "queue"));
    Subscriber<DynamicData> sub("intra://event_dyn_bytes");

    sub.listen([&](const DynamicData& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    DynamicData data;
    Bytes payload{0xAA, 0xBB, 0xCC};
    data.load("type_bytes", payload);
    CHECK(pub.publish(data));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK(captured.get_type() == "type_bytes");

    Bytes out = captured.as<Bytes>();
    REQUIRE(out.size() == 3u);
    CHECK(out[0] == 0xAA);
    CHECK(out[1] == 0xBB);
    CHECK(out[2] == 0xCC);
  }

  TEST_CASE("default constructed dynamic data is empty") {
    MESSAGE("[intra-field] default constructed dynamic data is empty");

    DynamicData dd;

    CHECK(dd.is_empty());
    CHECK(dd.get_type().empty());
  }

  TEST_CASE("direct getter suspend and resume preserve latest cached value") {
    MESSAGE("[intra-field] direct getter suspend and resume preserve latest cached value");

    std::atomic<int> getter1_count{0};
    std::atomic<int> getter2_count{0};
    std::atomic<int> getter1_value{0};
    std::atomic<int> getter2_value{0};

    Getter<int> getter1("intra://field_direct_suspend#direct");
    Getter<int> getter2("intra://field_direct_suspend#direct");
    Setter<int> setter(IntraTransport("field_direct_suspend", "", 0, "direct"));

    CHECK(getter1.get_abstract_node() != nullptr);
    CHECK(getter2.get_abstract_node() != nullptr);
    CHECK(setter.get_abstract_node() != nullptr);
    CHECK_FALSE(getter1.attach(nullptr));
    CHECK_FALSE(getter1.detach());
    CHECK_FALSE(setter.attach(nullptr));
    CHECK_FALSE(setter.detach());

    CHECK(getter1.listen([&](const int& value) {
      getter1_value.store(value, std::memory_order_relaxed);
      getter1_count.fetch_add(1, std::memory_order_release);
    }));
    CHECK(getter2.listen([&](const int& value) {
      getter2_value.store(value, std::memory_order_relaxed);
      getter2_count.fetch_add(1, std::memory_order_release);
    }));

    setter.set(1);
    CHECK(common_test::wait_until(
        [&getter1_count, &getter2_count] {
          return getter1_count.load(std::memory_order_acquire) == 1 &&
                 getter2_count.load(std::memory_order_acquire) == 1;
        },
        1s));
    REQUIRE(getter1.get().has_value());
    REQUIRE(getter2.get().has_value());
    CHECK_EQ(*getter1.get(), 1);
    CHECK_EQ(*getter2.get(), 1);

    CHECK(getter1.suspend());
    CHECK(getter1.is_suspend());
    setter.set(2);
    CHECK(common_test::wait_until([&getter2_count] { return getter2_count.load(std::memory_order_acquire) == 2; }, 1s));
    CHECK_EQ(getter1_count.load(std::memory_order_acquire), 1);
    CHECK_EQ(getter1_value.load(std::memory_order_relaxed), 1);
    CHECK_EQ(getter2_value.load(std::memory_order_relaxed), 2);
    REQUIRE(getter1.get().has_value());
    CHECK_EQ(*getter1.get(), 1);

    CHECK(getter1.resume());
    CHECK_FALSE(getter1.is_suspend());
    setter.set(3);
    CHECK(common_test::wait_until(
        [&getter1_count, &getter2_count] {
          return getter1_count.load(std::memory_order_acquire) == 2 &&
                 getter2_count.load(std::memory_order_acquire) == 3;
        },
        1s));
    REQUIRE(getter1.get().has_value());
    REQUIRE(getter2.get().has_value());
    CHECK_EQ(*getter1.get(), 3);
    CHECK_EQ(*getter2.get(), 3);
  }

  TEST_CASE("nested direct getter update preserves the outer cached value") {
    MESSAGE("[intra-field] nested direct getter update preserves the outer cached value");

    Getter<int> outer_getter("intra://field_direct_nested_outer#direct");
    Getter<int> inner_getter("intra://field_direct_nested_inner#direct");
    Setter<int> outer_setter(IntraTransport("field_direct_nested_outer", "", 0, "direct"));
    Setter<int> inner_setter(IntraTransport("field_direct_nested_inner", "", 0, "direct"));
    int outer_callback_value_after_nested_update = 0;

    CHECK(outer_getter.listen([&](const int& value) {
      inner_setter.set(22);
      outer_callback_value_after_nested_update = value;
    }));

    outer_setter.set(11);

    REQUIRE(outer_getter.get().has_value());
    REQUIRE(inner_getter.get().has_value());
    CHECK(*outer_getter.get() == 11);
    CHECK(*inner_getter.get() == 22);
    CHECK(outer_callback_value_after_nested_update == 11);
  }
}

TEST_SUITE("intra-qos") {
  TEST_CASE("latency and lost tracking is disabled for intra transport") {
    MESSAGE("[intra-qos] latency and lost tracking is disabled for intra transport");

    Publisher<int> pub(IntraTransport("event_latency1", "", 0, "queue"));
    Subscriber<int> sub("intra://event_latency1");

    sub.set_latency_and_lost_enabled(true);
    CHECK(sub.is_latency_and_lost_enabled() == false);

    std::atomic<int> count{0};
    sub.listen([&](const int& val) {
      (void)val;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 10; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(5ms);
    }

    std::this_thread::sleep_for(20ms);
    CHECK(count.load() > 0);
    CHECK(sub.get_latency() == 0);
    CHECK(sub.get_lost().total == 0u);

    sub.set_latency_and_lost_enabled(false);
    CHECK(sub.is_latency_and_lost_enabled() == false);
  }
}

TEST_SUITE("intra-error") {
  // TEST_CASE("distinct topics yield distinct abstract nodes") {
  //   MESSAGE("[intra-error] distinct topics yield distinct abstract nodes");
  //
  //   Publisher<int> pub1(IntraTransport("event_node_id1", "", 0, "queue"));
  //   Publisher<int> pub2(IntraTransport("event_node_id2", "", 0, "queue"));
  //   Subscriber<int> sub1("intra://event_node_id1");
  //
  //   auto node1 = pub1.get_abstract_node();
  //   auto node2 = pub2.get_abstract_node();
  //   auto node3 = sub1.get_abstract_node();
  //
  //   CHECK(node1 != nullptr);
  //   CHECK(node2 != nullptr);
  //   CHECK(node3 != nullptr);
  //   CHECK(node1 != node2);
  //   CHECK(node1 == node3);
  // }

  TEST_CASE("unknown scheme throws on publisher construction") { CHECK_THROWS(Publisher<int>("badscheme://topic")); }

  TEST_CASE("unknown scheme throws on subscriber construction") { CHECK_THROWS(Subscriber<int>("badscheme://topic")); }

  TEST_CASE("unknown scheme throws on server construction") { CHECK_THROWS(Server<int>("badscheme://topic?event=ev")); }

  TEST_CASE("unknown scheme throws on client construction") { CHECK_THROWS(Client<int>("badscheme://topic?event=ev")); }

  TEST_CASE("empty address throws on publisher construction") { CHECK_THROWS(Publisher<int>("intra://")); }

  TEST_CASE("malformed url with no scheme delimiter throws") { CHECK_THROWS(Publisher<int>("intra_topic")); }
}

TEST_SUITE("intra-pubsub") {
  TEST_CASE("4 publishers 4 subscribers all messages delivered") {
    MESSAGE("[intra-pubsub] 4 publishers 4 subscribers all messages delivered");

    static constexpr int kPubCount = 4;
    static constexpr int kSubCount = 4;
    static constexpr int kMsgsPerPub = 10;

    std::vector<std::atomic<int>> counts(kSubCount);

    for (auto& c : counts) {
      c.store(0);
    }

    std::vector<std::unique_ptr<Publisher<int>>> pubs;
    pubs.reserve(kPubCount);

    for (int i = 0; i < kPubCount; ++i) {
      pubs.emplace_back(std::make_unique<Publisher<int>>(IntraTransport("ev_n4m4", "", 0, "queue")));
    }

    std::vector<std::unique_ptr<Subscriber<int>>> subs;
    subs.reserve(kSubCount);

    for (int i = 0; i < kSubCount; ++i) {
      subs.emplace_back(std::make_unique<Subscriber<int>>("intra://ev_n4m4"));
      subs.back()->listen([&counts, i](const int& v) {
        (void)v;

        counts[i].fetch_add(1, std::memory_order_relaxed);
      });
    }

    for (auto& pub : pubs) {
      for (int i = 0; i < 50 && !pub->has_subscribers(); ++i) {
        std::this_thread::sleep_for(20ms);
      }
    }

    for (int m = 0; m < kMsgsPerPub; ++m) {
      for (auto& pub : pubs) {
        pub->publish(m, true);
      }
    }

    std::this_thread::sleep_for(100ms);

    for (int i = 0; i < kSubCount; ++i) {
      CHECK(counts[i].load() >= kMsgsPerPub * kPubCount / kSubCount);
    }
  }

  TEST_CASE("subscriber created before publisher receives messages") {
    MESSAGE("[intra-pubsub] subscriber created before publisher receives messages");

    std::atomic<int> count{0};

    Subscriber<int> sub("intra://ev_sub_first");
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    Publisher<int> pub(IntraTransport("ev_sub_first", "", 0, "queue"));
    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 5; ++i) {
      pub.publish(i);
    }

    std::this_thread::sleep_for(50ms);
    CHECK(count.load() == 5);
  }

  TEST_CASE("publisher destroyed mid-flight does not crash subscriber") {
    MESSAGE("[intra-pubsub] publisher destroyed mid-flight does not crash subscriber");

    std::atomic<int> count{0};
    Subscriber<int> sub("intra://ev_pub_destroy");
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    {
      Publisher<int> pub(IntraTransport("ev_pub_destroy", "", 0, "queue"));
      CHECK(pub.wait_for_subscribers(1s));

      for (int i = 0; i < 5; ++i) {
        pub.publish(i);
      }
    }

    std::this_thread::sleep_for(50ms);
    CHECK(count.load() >= 0);
  }

  TEST_CASE("rapid create destroy subscriber churn does not crash") {
    MESSAGE("[intra-pubsub] rapid create destroy subscriber churn does not crash");

    Publisher<int> pub(IntraTransport("ev_churn", "", 0, "queue"));

    for (int i = 0; i < 20; ++i) {
      Subscriber<int> sub("intra://ev_churn");
      sub.listen([](const int& v) { (void)v; });
      pub.publish(i, true);
    }

    CHECK(true);
  }

  TEST_CASE("large payload 1 kib is received intact") {
    MESSAGE("[intra-pubsub] large payload 1 kib is received intact");

    static constexpr size_t kSize = 1024u;
    std::atomic<bool> received{false};
    size_t recv_size = 0;

    Publisher<Bytes> pub(IntraTransport("ev_large_1k", "", 0, "queue"));
    Subscriber<Bytes> sub("intra://ev_large_1k");

    sub.listen([&](const Bytes& data) {
      recv_size = data.size();
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    Bytes payload = Bytes::create(kSize);

    for (size_t i = 0; i < kSize; ++i) {
      payload[i] = static_cast<uint8_t>(i & 0xFFu);
    }

    CHECK(pub.publish(payload));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK_EQ(recv_size, kSize);
  }

  TEST_CASE("large payload 64 kib is received intact") {
    MESSAGE("[intra-pubsub] large payload 64 kib is received intact");

    static constexpr size_t kSize = 65536u;
    std::atomic<bool> received{false};
    size_t recv_size = 0;

    Publisher<Bytes> pub(IntraTransport("ev_large_64k", "", 0, "queue"));
    Subscriber<Bytes> sub("intra://ev_large_64k");

    sub.listen([&](const Bytes& data) {
      recv_size = data.size();
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(Bytes::create(kSize)));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 2s));
    CHECK_EQ(recv_size, kSize);
  }

  TEST_CASE("large payload 1 mib is received intact") {
    MESSAGE("[intra-pubsub] large payload 1 mib is received intact");

    static constexpr size_t kSize = 1048576u;
    std::atomic<bool> received{false};
    size_t recv_size = 0;

    Publisher<Bytes> pub(IntraTransport("ev_large_1m", "", 0, "queue"));
    Subscriber<Bytes> sub("intra://ev_large_1m");

    sub.listen([&](const Bytes& data) {
      recv_size = data.size();
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(Bytes::create(kSize)));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 4s));
    CHECK_EQ(recv_size, kSize);
  }

  TEST_CASE("empty bytes payload is received with zero size") {
    MESSAGE("[intra-pubsub] empty bytes payload is received with zero size");

    std::atomic<bool> received{false};
    size_t recv_size = 1;

    Publisher<Bytes> pub(IntraTransport("ev_empty_bytes", "", 0, "queue"));
    Subscriber<Bytes> sub("intra://ev_empty_bytes");

    sub.listen([&](const Bytes& data) {
      recv_size = data.size();
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(Bytes{}));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK_EQ(recv_size, 0u);
  }

  TEST_CASE("empty string payload is received correctly") {
    MESSAGE("[intra-pubsub] empty string payload is received correctly");

    std::atomic<bool> received{false};
    std::string captured = "notempty";

    Publisher<std::string> pub(IntraTransport("ev_empty_str", "", 0, "queue"));
    Subscriber<std::string> sub("intra://ev_empty_str");

    sub.listen([&](const std::string& val) {
      captured = val;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(std::string{}));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK(captured.empty());
  }

  TEST_CASE("re-subscribe after destroy delivers subsequent messages") {
    MESSAGE("[intra-pubsub] re-subscribe after destroy delivers subsequent messages");

    std::atomic<int> count{0};

    Publisher<int> pub(IntraTransport("ev_resub", "", 0, "queue"));

    {
      Subscriber<int> sub1("intra://ev_resub");
      sub1.listen([&](const int& v) {
        (void)v;

        count.fetch_add(1, std::memory_order_relaxed);
      });
      CHECK(pub.wait_for_subscribers(1s));
      pub.publish(1);
      std::this_thread::sleep_for(30ms);
    }

    int after_first = count.load();
    CHECK(after_first >= 1);

    Subscriber<int> sub2("intra://ev_resub");
    sub2.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });
    CHECK(pub.wait_for_subscribers(1s));
    pub.publish(2);
    std::this_thread::sleep_for(30ms);

    CHECK(count.load() > after_first);
  }

  TEST_CASE("multiple topics single pub each subscriber only gets own topic") {
    MESSAGE("[intra-pubsub] multiple topics single pub each subscriber only gets own topic");

    std::atomic<int> count_a{0};
    std::atomic<int> count_b{0};

    Publisher<int> pub_a(IntraTransport("ev_multi_topic_a", "", 0, "queue"));
    Publisher<int> pub_b(IntraTransport("ev_multi_topic_b", "", 0, "queue"));
    Subscriber<int> sub_a("intra://ev_multi_topic_a");
    Subscriber<int> sub_b("intra://ev_multi_topic_b");

    sub_a.listen([&](const int& v) {
      (void)v;

      count_a.fetch_add(1, std::memory_order_relaxed);
    });
    sub_b.listen([&](const int& v) {
      (void)v;

      count_b.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub_a.wait_for_subscribers(1s));
    CHECK(pub_b.wait_for_subscribers(1s));

    pub_a.publish(1);
    pub_b.publish(2);
    std::this_thread::sleep_for(50ms);

    CHECK(count_a.load() == 1);
    CHECK(count_b.load() == 1);
  }

  TEST_CASE("concurrent publish from multiple threads all messages received") {
    MESSAGE("[intra-pubsub] concurrent publish from multiple threads all messages received");

    static constexpr int kThreads = 4;
    static constexpr int kPerThread = 25;

    std::atomic<int> count{0};

    Publisher<int> pub(IntraTransport("ev_concurrent_pub", "", 0, "queue"));
    Subscriber<int> sub("intra://ev_concurrent_pub");

    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });
    CHECK(pub.wait_for_subscribers(1s));

    std::vector<std::thread> threads;
    threads.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&] {
        for (int i = 0; i < kPerThread; ++i) {
          pub.publish(i, true);
        }
      });
    }

    for (auto& th : threads) {
      th.join();
    }

    std::this_thread::sleep_for(100ms);
    CHECK(count.load() >= kThreads * kPerThread / 2);
  }
}

TEST_SUITE("intra-method") {
  TEST_CASE("client timeout returns false without blocking") {
    MESSAGE("[intra-method] client timeout returns false without blocking");

    Client<std::string, std::string> client("intra://ev_timeout_srv?event=noserver");

    CHECK_FALSE(client.wait_for_connected(50ms));
  }

  TEST_CASE("server destroyed before reply does not deadlock client") {
    MESSAGE("[intra-method] server destroyed before reply does not deadlock client");

    std::optional<Client<std::string, std::string>> client;

    {
      Server<std::string, std::string> server(IntraTransport("ev_srv_destroy", "null"));
      server.listen([](const std::string& req, std::string& resp) {
        (void)req;

        resp = "ok";
      });
      client.emplace("intra://ev_srv_destroy?event=null");
      CHECK(client->wait_for_connected(1s));
    }

    auto resp = client->invoke("request", 100ms);
    CHECK_FALSE(resp.has_value());
  }

  TEST_CASE("handler is invoked synchronously by intra invoke and side effects are observable") {
    MESSAGE("[intra-method] handler is invoked synchronously by intra invoke and side effects are observable");

    std::atomic<bool> handler_ran{false};

    Server<std::string, std::string> server(IntraTransport("ev_srv_sideeffect", "null"));
    server.listen([&](const std::string& req, std::string& resp) {
      (void)req;

      handler_ran.store(true, std::memory_order_release);
      resp = "ok";
    });

    Client<std::string, std::string> client("intra://ev_srv_sideeffect?event=null");
    CHECK(client.wait_for_connected(1s));

    auto resp = client.invoke("request", 500ms);
    CHECK(handler_ran.load(std::memory_order_acquire));
    REQUIRE(resp.has_value());
    CHECK_EQ(*resp, "ok");
  }

  TEST_CASE("fire and forget with multiple concurrent clients all reach server") {
    MESSAGE("[intra-method] fire and forget with multiple concurrent clients all reach server");

    static constexpr int kClients = 4;
    std::atomic<int> counter{0};

    Server<std::string> server(IntraTransport("ev_multi_client", "null"));
    server.listen([&](const std::string& req) {
      (void)req;

      counter.fetch_add(1, std::memory_order_relaxed);
    });

    std::vector<std::unique_ptr<Client<std::string>>> clients;
    clients.reserve(kClients);

    for (int i = 0; i < kClients; ++i) {
      clients.emplace_back(std::make_unique<Client<std::string>>("intra://ev_multi_client?event=null"));
    }

    for (auto& c : clients) {
      CHECK(c->wait_for_connected(1s));
    }

    for (auto& c : clients) {
      c->send("ping");
    }

    std::this_thread::sleep_for(100ms);
    CHECK(counter.load() == kClients);
  }

  TEST_CASE("synchronous invoke with short timeout reports timeout") {
    MESSAGE("[intra-method] synchronous invoke with short timeout reports timeout");

    Server<std::string, std::string> server(IntraTransport("ev_invoke_short_to", "null"));
    server.listen([](const std::string& req, std::string& resp) {
      (void)req;

      std::this_thread::sleep_for(200ms);
      resp = "late";
    });

    Client<std::string, std::string> client("intra://ev_invoke_short_to?event=null");
    CHECK(client.wait_for_connected(1s));

    auto resp = client.invoke("req", 50ms);
    CHECK_FALSE(resp.has_value());
  }

  TEST_CASE("listen_for_reply on intra server always returns false on reply") {
    MESSAGE("[intra-method] listen_for_reply on intra server always returns false on reply");

    Server<std::string, std::string> server(IntraTransport("ev_async_reply_check", "null"));
    server.listen_for_reply([](uint64_t, const std::string&) {});

    CHECK_FALSE(server.reply(999, std::string("data")));
  }

  TEST_CASE("bytes request response and fire-and-forget paths are exercised directly") {
    MESSAGE("[intra-method] bytes request response and fire-and-forget paths are exercised directly");

    Server<Bytes, Bytes> server(IntraTransport("ev_bytes_rpc_direct", "null", 0, "direct"));
    CHECK(server.listen([](const Bytes& req, Bytes& resp) {
      resp = Bytes::create(req.size() + 1);

      if (!req.empty()) {
        resp[0] = req[0];
      }

      resp[resp.size() - 1] = 0xEF;
    }));

    Client<Bytes, Bytes> client(IntraTransport("ev_bytes_rpc_direct", "null", 0, "direct"));
    CHECK(client.wait_for_connected(1s));

    Bytes response;
    CHECK(client.invoke(Bytes{0xAB, 0xCD}, response, 1s));
    REQUIRE_EQ(response.size(), 3u);
    CHECK_EQ(response[0], 0xABu);
    CHECK_EQ(response[2], 0xEFu);

    std::atomic<int> fire_count{0};
    Server<Bytes> fire_server(IntraTransport("ev_bytes_fire_direct", "null", 0, "direct"));
    CHECK(fire_server.listen([&](const Bytes& req) {
      if (req.size() == 2 && req[0] == 0x10) {
        fire_count.fetch_add(1, std::memory_order_relaxed);
      }
    }));

    Client<Bytes> fire_client(IntraTransport("ev_bytes_fire_direct", "null", 0, "direct"));
    CHECK(fire_client.wait_for_connected(1s));
    CHECK(fire_client.send(Bytes{0x10, 0x20}));
    CHECK_EQ(fire_count.load(std::memory_order_relaxed), 1);
  }

  TEST_CASE("mixed bytes requests reach the direct server without payload copies") {
    const Bytes request = Bytes::create(4096);
    int handled = 0;
    Server<Bytes, int> server(IntraTransport("ev_mixed_bytes_rpc_direct", "null", 0, "direct"));
    REQUIRE(server.listen([&](const Bytes& req, int& resp) {
      CHECK_EQ(req.data(), request.data());
      CHECK_EQ(req.size(), request.size());
      ++handled;
      resp = static_cast<int>(req.size());
    }));

    Client<Bytes, int> client(IntraTransport("ev_mixed_bytes_rpc_direct", "null", 0, "direct"));
    REQUIRE(client.wait_for_connected(1s));

    int response = 0;
    REQUIRE(client.invoke(request, response, 1s));
    CHECK_EQ(response, 4096);

    response = 0;
    REQUIRE(client.invoke(request, [&](const int& value) { response = value; }));
    CHECK_EQ(response, 4096);

    auto future = client.async_invoke(request);
    REQUIRE(future.wait_for(1s) == std::future_status::ready);
    CHECK_EQ(future.get(), 4096);
    CHECK_EQ(handled, 3);
  }

  TEST_CASE("fire-and-forget client does not enter request-response callback") {
    MESSAGE("[intra-method] fire-and-forget client does not enter request-response callback");

    std::atomic<int> handled{0};
    Server<std::string, std::string> server(IntraTransport("ev_sync_server_fire_client", "null", 0, "direct"));
    CHECK(server.listen([&](const std::string&, std::string& resp) {
      handled.fetch_add(1, std::memory_order_relaxed);
      resp = "unexpected";
    }));

    Client<std::string> client(IntraTransport("ev_sync_server_fire_client", "null", 0, "direct"));
    CHECK(client.wait_for_connected(1s));
    CHECK(client.send("fire"));

    CHECK_EQ(handled.load(std::memory_order_acquire), 0);
  }

  TEST_CASE("same address different events are isolated for method calls") {
    MESSAGE("[intra-method] same address different events are isolated for method calls");

    Server<std::string, std::string> server_a(IntraTransport("ev_method_filter", "a", 0, "direct"));
    Server<std::string, std::string> server_b(IntraTransport("ev_method_filter", "b", 0, "direct"));

    CHECK(server_a.listen([](const std::string& req, std::string& resp) { resp = "a:" + req; }));
    CHECK(server_b.listen([](const std::string& req, std::string& resp) { resp = "b:" + req; }));

    Client<std::string, std::string> client_a(IntraTransport("ev_method_filter", "a", 0, "direct"));
    Client<std::string, std::string> client_b(IntraTransport("ev_method_filter", "b", 0, "direct"));
    Client<std::string, std::string> client_c(IntraTransport("ev_method_filter", "c", 0, "direct"));

    CHECK(client_a.wait_for_connected(1s));
    CHECK(client_b.wait_for_connected(1s));
    CHECK_FALSE(client_c.wait_for_connected(20ms));

    std::string out;
    CHECK(client_a.invoke("one", out, 1s));
    CHECK_EQ(out, "a:one");
    CHECK(client_b.invoke("two", out, 1s));
    CHECK_EQ(out, "b:two");
    CHECK_FALSE(client_c.invoke("miss", out, 20ms));
  }

  TEST_CASE("server drops malformed request bytes before invoking typed handlers") {
    MESSAGE("[intra-method] server drops malformed request bytes before invoking typed handlers");

    std::atomic<int> fire_count{0};
    Server<int> fire_server(IntraTransport("ev_bad_req_fire", "null", 0, "direct"));
    CHECK(fire_server.listen([&](const int&) { fire_count.fetch_add(1, std::memory_order_relaxed); }));

    Client<Bytes> fire_client(IntraTransport("ev_bad_req_fire", "null", 0, "direct"));
    CHECK(fire_client.wait_for_connected(1s));
    CHECK(fire_client.send(Bytes{0x01}));
    CHECK_EQ(fire_count.load(std::memory_order_relaxed), 0);

    std::atomic<int> sync_count{0};
    Server<int, int> sync_server(IntraTransport("ev_bad_req_sync", "null", 0, "direct"));
    CHECK(sync_server.listen([&](const int&, int& resp) {
      sync_count.fetch_add(1, std::memory_order_relaxed);
      resp = 1;
    }));

    Client<Bytes, Bytes> sync_client(IntraTransport("ev_bad_req_sync", "null", 0, "direct"));
    CHECK(sync_client.wait_for_connected(1s));
    Bytes sync_resp;
    CHECK(sync_client.invoke(Bytes{0x02}, sync_resp, 1s));
    CHECK(sync_resp.empty());
    CHECK_EQ(sync_count.load(std::memory_order_relaxed), 0);

    std::atomic<int> async_count{0};
    Server<int, int> async_server(IntraTransport("ev_bad_req_async", "null", 0, "direct"));
    CHECK(async_server.listen_for_reply(
        [&](uint64_t, const int&) { async_count.fetch_add(1, std::memory_order_relaxed); }));

    Client<Bytes, Bytes> async_client(IntraTransport("ev_bad_req_async", "null", 0, "direct"));
    CHECK(async_client.wait_for_connected(1s));
    Bytes async_resp;
    CHECK(async_client.invoke(Bytes{0x03}, async_resp, 1s));
    CHECK(async_resp.empty());
    CHECK_EQ(async_count.load(std::memory_order_relaxed), 0);
  }

  TEST_CASE("client async paths report transport and response decode failures") {
    MESSAGE("[intra-method] client async paths report transport and response decode failures");

    Client<std::string, std::string> missing("intra://ev_async_missing?event=null#direct");
    auto missing_future = missing.async_invoke(std::string("request"));
    REQUIRE(missing_future.wait_for(1s) == std::future_status::ready);
    CHECK_THROWS(missing_future.get());

    Server<int, Bytes> bad_resp_server(IntraTransport("ev_async_bad_response", "null", 0, "direct"));
    CHECK(bad_resp_server.listen([](const int&, Bytes& resp) { resp = Bytes{0x01}; }));

    Client<int, int> client(IntraTransport("ev_async_bad_response", "null", 0, "direct"));
    CHECK(client.wait_for_connected(1s));

    std::atomic<int> callback_count{0};
    CHECK(client.invoke(7, [&](const int&) { callback_count.fetch_add(1, std::memory_order_relaxed); }));
    CHECK_EQ(callback_count.load(std::memory_order_relaxed), 0);

    auto future = client.async_invoke(8);
    REQUIRE(future.wait_for(1s) == std::future_status::ready);
    CHECK_THROWS(future.get());
  }
}

struct IntraBorrowedFieldMsg {
  static inline bool fail_next_copy{false};
  uint8_t value{0};
  const uint8_t* borrowed{nullptr};

  IntraBorrowedFieldMsg() = default;

  IntraBorrowedFieldMsg(const IntraBorrowedFieldMsg&) = default;

  IntraBorrowedFieldMsg& operator=(const IntraBorrowedFieldMsg& other) {
    borrowed = other.is_owner() ? &other.value : other.borrowed;
    return *this;
  }

  IntraBorrowedFieldMsg& operator=(IntraBorrowedFieldMsg&&) noexcept = default;

  bool operator<<(const Bytes& data) {
    if (data.size() != 1U) {
      return false;
    }

    if (data[0] >= 128U) {
      value = data[0];
      borrowed = nullptr;
    } else {
      borrowed = data.data();
    }

    return true;
  }

  void operator>>(Bytes& data) const { data = Bytes{is_owner() ? value : *borrowed}; }

  bool is_owner() const { return borrowed == nullptr; }

  bool deep_copy(const IntraBorrowedFieldMsg& other) {
    if (std::exchange(fail_next_copy, false)) {
      return false;
    }

    value = other.is_owner() ? other.value : *other.borrowed;
    borrowed = nullptr;
    return true;
  }

  VLINK_ZEROCOPY_TYPE(IntraBorrowedFieldMsg, false, true)
};

TEST_SUITE("intra-field") {
  struct ConcurrentFieldTransport final : Transport {
    mutable NodeImpl::MsgCallback receive;
    mutable NodeImpl::SyncCallback sync;
    NodeImpl::MsgCallback write;

    VLINK_ALLOW_IMPL_TYPE(kGetter | kSetter)

    bool is_valid() const override { return true; }

    TransportType get_transport_type() const override { return TransportType::kIntra; }

    std::unique_ptr<GetterImpl> create_getter() const override { return std::make_unique<Reader>(receive); }

    std::unique_ptr<SetterImpl> create_setter() const override { return std::make_unique<Writer>(*this); }

    friend std::ostream& operator<<(std::ostream& out, const ConcurrentFieldTransport&) {
      return out << "concurrent field";
    }

   private:
    class Reader final : public GetterImpl {
     public:
      explicit Reader(MsgCallback& receive) : receive_(receive) {}

      void init() override {}

      void deinit() override {}

      bool listen(MsgCallback&& callback) override {
        receive_ = std::move(callback);
        return true;
      }

     private:
      MsgCallback& receive_;
    };

    class Writer final : public SetterImpl {
     public:
      explicit Writer(const ConcurrentFieldTransport& transport) : transport_(transport) {}

      void init() override {}

      void deinit() override {}

      void write(const Bytes& frame) override { transport_.write(frame); }

      void sync(SyncCallback&& callback) override { transport_.sync = std::move(callback); }

     private:
      const ConcurrentFieldTransport& transport_;
    };
  };

  TEST_CASE_TEMPLATE("direct callbacks can modify and resend the sender's frame", T, Bytes, std::string) {
    const Bytes original = Bytes::from_string(std::string(256, 'a'));
    Bytes wire = original;
    Setter<Bytes> setter("intra://field_reentrant_wire#direct");
    Getter<T> getter("intra://field_reentrant_wire#direct");
    bool filter = false;
    SUBCASE("all writes") {}
    SUBCASE("changed frames") { filter = true; }
    getter.set_change_reporting(filter);
    std::string seen;
    REQUIRE(getter.listen([&](const T& frame) {
      seen.push_back(static_cast<char>(frame[frame.size() - 1]));

      if (seen.size() == 1) {
        wire[wire.size() - 1] = 'b';
        setter.set(wire);
        wire.clear();
        REQUIRE_EQ(frame.size(), original.size());
        CHECK_EQ(frame[frame.size() - 1], 'a');
      }
    }));
    setter.set(wire);
    CHECK_EQ(seen, "ab");
    const auto result = getter.get();
    REQUIRE(result.has_value());
    REQUIRE_EQ(result->size(), original.size());
    CHECK_EQ((*result)[result->size() - 1], 'a');
    setter.set(original);
    CHECK_EQ(seen, filter ? "ab" : "aba");
  }

  TEST_CASE_TEMPLATE("overlapping filter generations track only the new generation's frames", T, int, Bytes) {
    Setter<T> setter("intra://field_filter_generation#direct");
    Getter<T> getter("intra://field_filter_generation#direct");
    getter.set_change_reporting(true);
    const T first{1};
    std::optional<T> nested;
    bool reject_outer = false;

    SUBCASE("same frame") { nested.emplace(first); }
    SUBCASE("different frame") { nested.emplace(T{2}); }
    SUBCASE("no new frame") {}
    SUBCASE("outer callback throws") {
      nested.emplace(T{2});
      reject_outer = true;
    }

    int calls = 0;
    REQUIRE(getter.listen([&](const T&) {
      if (++calls == 1) {
        getter.set_change_reporting(false);
        getter.set_change_reporting(true);

        if (nested) {
          setter.set(*nested);
        }

        if (reject_outer) {
          throw std::runtime_error("reject outer generation");
        }
      }
    }));

    if (reject_outer) {
      CHECK_THROWS_AS(setter.set(first), std::runtime_error);
      CHECK(getter.get() == nested);
    } else {
      setter.set(first);
      CHECK(getter.get() == first);
    }

    if (nested) {
      setter.set(*nested);
    } else {
      setter.set(first);
      setter.set(first);
    }

    CHECK_EQ(calls, 2);
    CHECK(getter.get() == (reject_outer ? *nested : first));
  }

  TEST_CASE("overlapping getter deliveries commit or roll back without losing the newer frame") {
    ConcurrentFieldTransport transport;
    Getter<Bytes> getter(transport);
    getter.set_change_reporting(true);
    std::promise<void> entered;
    auto started = entered.get_future();
    std::promise<void> release;
    auto resume = release.get_future();
    std::atomic<int> calls{0};
    bool reject_older = false;
    bool reject_newer = false;
    bool older_first = false;
    const Bytes first{1};
    const Bytes second{2};
    std::future<void> outer;

    SUBCASE("older delivery commits last") {}
    SUBCASE("older delivery throws after the newer commit") { reject_older = true; }
    SUBCASE("newer delivery rolls back to the pending older frame") { reject_newer = true; }
    SUBCASE("newer delivery throws after the older commit") {
      reject_newer = true;
      older_first = true;
    }

    REQUIRE(getter.listen([&](const Bytes&) {
      const auto index = calls.fetch_add(1, std::memory_order_relaxed);

      if (index == 0) {
        entered.set_value();

        if (resume.wait_for(5s) != std::future_status::ready || reject_older) {
          throw std::runtime_error("reject overlapping delivery");
        }
      } else if (index == 1 && reject_newer) {
        if (older_first) {
          release.set_value();
          CHECK(outer.wait_for(2s) == std::future_status::ready);
        }

        throw std::runtime_error("reject newer delivery");
      }
    }));

    outer = std::async(std::launch::async, [&] { transport.receive(first); });
    REQUIRE(started.wait_for(2s) == std::future_status::ready);
    CHECK_FALSE(getter.wait_for_value(1ms));
    auto waiter = std::async(std::launch::async, [&] { return getter.wait_for_value(2s); });
    transport.receive(first);

    if (reject_newer) {
      CHECK_THROWS_AS(transport.receive(second), std::runtime_error);

      if (older_first) {
        outer.get();
        CHECK(waiter.get());
        CHECK(getter.get() == first);
        transport.receive(first);
        CHECK_EQ(calls.load(std::memory_order_relaxed), 2);
        transport.receive(second);
        CHECK(getter.get() == second);
        CHECK_EQ(calls.load(std::memory_order_relaxed), 3);
        return;
      }

      CHECK_FALSE(getter.get().has_value());
      transport.receive(first);
    }

    CHECK(waiter.wait_for(10ms) == std::future_status::timeout);
    transport.receive(second);
    CHECK(waiter.get());
    CHECK(getter.get() == second);
    transport.receive(second);
    release.set_value();

    if (reject_older) {
      CHECK_THROWS_AS(outer.get(), std::runtime_error);
    } else {
      outer.get();
    }

    const auto& last = reject_older ? second : first;
    CHECK(getter.get() == last);
    transport.receive(last);
    CHECK_EQ(calls.load(std::memory_order_relaxed), reject_newer ? 3 : 2);
    transport.receive(reject_older ? first : second);
    CHECK_EQ(calls.load(std::memory_order_relaxed), reject_newer ? 4 : 3);
  }

  TEST_CASE("getter retains the previous frame when cached value construction throws") {
    struct Message {
      Message() = default;

      Message(const Message&) = default;

      Message(Message&) = delete;

      static void* operator new(size_t) = delete;

      static void operator delete(void*) = delete;

      Message(Message&& other) : value(other.value) {
        if (value == 2) {
          throw std::runtime_error("reject cached value");
        }
      }

      void operator>>(Bytes& data) const { data = Bytes{value}; }

      bool operator<<(const Bytes& data) {
        if (data.size() != 1) {
          return false;
        }

        value = data[0];
        return true;
      }

      uint8_t value{0};
    };

    Setter<Bytes> setter("intra://field_cache_move_failure#direct");
    Getter<Message> getter("intra://field_cache_move_failure#direct");
    getter.set_change_reporting(true);
    setter.set(Bytes{1});
    CHECK_THROWS_AS(setter.set(Bytes{2}), std::runtime_error);
    const auto result = getter.get();
    REQUIRE(result.has_value());
    CHECK_EQ(result->value, 1);
    CHECK(getter.wait_for_value(1ms));
    setter.set(Bytes{3});
    REQUIRE(getter.get().has_value());
    CHECK_EQ(getter.get()->value, 3);
  }

  TEST_CASE("retained field and method results bypass shallow message assignment") {
    Bytes wire{0x80};
    Setter<Bytes> setter("intra://owned_field_assignment#direct");
    Getter<IntraBorrowedFieldMsg> getter("intra://owned_field_assignment#direct");
    setter.set(wire);
    const auto cached = getter.get();
    REQUIRE(cached.has_value());
    REQUIRE(cached->is_owner());

    Server<int, Bytes> server(IntraTransport("owned_response_assignment", "null", 0, "direct"));
    REQUIRE(server.listen([&](const int&, Bytes& response) { response.shallow_copy(wire); }));
    Client<int, IntraBorrowedFieldMsg> client(IntraTransport("owned_response_assignment", "null", 0, "direct"));
    REQUIRE(client.wait_for_connected(1s));
    IntraBorrowedFieldMsg output;
    IntraBorrowedFieldMsg::fail_next_copy = true;
    CHECK_FALSE(client.invoke(1, output, 1s));
    REQUIRE(client.invoke(1, output, 1s));
    REQUIRE(output.is_owner());
    const auto optional = client.invoke(1, 1s);
    REQUIRE(optional.has_value());
    REQUIRE(optional->is_owner());
    auto future = client.async_invoke(1);
    REQUIRE(future.wait_for(1s) == std::future_status::ready);
    const auto async = future.get();
    REQUIRE(async.is_owner());
    wire.clear();
    CHECK_EQ(cached->value, 0x80);
    CHECK_EQ(output.value, 0x80);
    CHECK_EQ(optional->value, 0x80);
    CHECK_EQ(async.value, 0x80);

    Setter<IntraBorrowedFieldMsg> cached_setter("intra://owned_setter_snapshot#direct");
    IntraBorrowedFieldMsg source;
    source.value = 128U;
    cached_setter.set(source);
    source.value = 129U;
    cached_setter.set(source);
    source.value = 130U;
    Getter<IntraBorrowedFieldMsg> late_getter("intra://owned_setter_snapshot#direct");
    const auto synced = late_getter.get();
    REQUIRE(synced.has_value());
    CHECK_EQ(synced->value, 129U);
  }

  TEST_CASE("change reporting retries the same frame after a payload copy failure") {
    static_assert(IntraBorrowedFieldMsg::kMayBorrowWireData);
    static_assert(!Serializer::is_reuse_supported<IntraBorrowedFieldMsg>());

    Setter<Bytes> setter("intra://field_retry_copy#direct");
    Getter<IntraBorrowedFieldMsg> getter("intra://field_retry_copy#direct");
    getter.set_change_reporting(true);
    std::vector<uint8_t> seen;
    REQUIRE(getter.listen([&getter, &setter, &seen](const IntraBorrowedFieldMsg& msg) {
      seen.push_back(msg.value);

      if (seen.size() == 1U) {
        CHECK_FALSE(getter.get().has_value());
        setter.set(Bytes{msg.value});
      } else if (seen.size() == 2U) {
        const auto previous = getter.get();
        REQUIRE(previous.has_value());
        CHECK_EQ(previous->value, 1U);
      }
    }));

    setter.set(Bytes{1});
    IntraBorrowedFieldMsg::fail_next_copy = true;
    setter.set(Bytes{2});

    const auto first = getter.get();
    REQUIRE(first.has_value());
    CHECK_EQ(first->value, 1U);

    setter.set(Bytes{1});
    CHECK((seen == std::vector<uint8_t>{1}));

    setter.set(Bytes{2});
    setter.set(Bytes{2});
    CHECK((seen == std::vector<uint8_t>{1, 2}));

    const auto second = getter.get();
    REQUIRE(second.has_value());
    CHECK_EQ(second->value, 2U);

    getter.set_change_reporting(false);
    getter.set_change_reporting(true);
    setter.set(Bytes{2});
    CHECK((seen == std::vector<uint8_t>{1, 2, 2}));
  }

  TEST_CASE("change reporting retries a byte snapshot after its callback throws") {
    Setter<Bytes> setter("intra://field_retry_callback#direct");
    Getter<Bytes> getter("intra://field_retry_callback#direct");
    getter.set_change_reporting(true);
    std::vector<uint8_t> seen;
    bool reject = true;
    REQUIRE(getter.listen([&seen, &reject](const Bytes& value) {
      seen.push_back(value[0]);

      if (std::exchange(reject, false)) {
        throw std::runtime_error("reject field update");
      }
    }));

    CHECK_THROWS_AS(setter.set(Bytes{1}), std::runtime_error);
    CHECK_FALSE(getter.get().has_value());
    setter.set(Bytes{1});
    setter.set(Bytes{1});
    REQUIRE(getter.get().has_value());
    CHECK(getter.get().value() == Bytes{1});

    reject = true;
    CHECK_THROWS_AS(setter.set(Bytes{2}), std::runtime_error);
    setter.set(Bytes{1});
    CHECK(getter.get().value() == Bytes{1});
    setter.set(Bytes{2});
    CHECK(getter.get().value() == Bytes{2});
    CHECK((seen == std::vector<uint8_t>{1, 1, 2, 2}));
  }

  TEST_CASE("reentrant getter updates retain the last successfully completed value") {
    Setter<int> setter("intra://field_reentrant_commit#direct");
    Getter<int> getter("intra://field_reentrant_commit#direct");
    getter.set_change_reporting(true);
    std::vector<int> seen;
    bool nest = true;
    bool reject_outer = false;
    REQUIRE(getter.listen([&getter, &setter, &seen, &nest, &reject_outer](const int& value) {
      seen.push_back(value);

      if (value == 2 && std::exchange(nest, false)) {
        setter.set(3);
        CHECK(getter.get() == 3);

        if (reject_outer) {
          throw std::runtime_error("reject outer field update");
        }
      }
    }));

    setter.set(1);

    SUBCASE("outer callback succeeds") {
      setter.set(2);
      CHECK(getter.get() == 2);
      setter.set(2);
      setter.set(3);
      CHECK((seen == std::vector<int>{1, 2, 3, 3}));
    }

    SUBCASE("outer callback throws") {
      reject_outer = true;
      CHECK_THROWS_AS(setter.set(2), std::runtime_error);
      CHECK(getter.get() == 3);
      setter.set(3);
      setter.set(2);
      CHECK(getter.get() == 2);
      CHECK((seen == std::vector<int>{1, 2, 3, 2}));
    }
  }

  TEST_CASE("setter get returns value after set") {
    MESSAGE("[intra-field] setter get returns value after set");

    Setter<int> setter(IntraTransport("field_get_basic", "", 0, "queue"));
    Getter<int> getter("intra://field_get_basic");

    setter.set(42);

    CHECK(getter.wait_for_value(1s));

    auto val = getter.get();
    REQUIRE(val.has_value());
    CHECK_EQ(*val, 42);
  }

  TEST_CASE("getter get returns nullopt before any setter write") {
    MESSAGE("[intra-field] getter get returns nullopt before any setter write");

    Getter<int> getter(IntraTransport("field_no_write", "", 0, "queue"));

    auto val = getter.get();
    CHECK_FALSE(val.has_value());
  }

  TEST_CASE("getter retains CPU zero-copy payloads after delivery") {
    Setter<Bytes> setter("intra://field_raw_snapshot#direct");
    Getter<zerocopy::RawData> getter("intra://field_raw_snapshot#direct");
    Getter<std::shared_ptr<zerocopy::RawData>> shared_getter("intra://field_raw_snapshot#direct");
    std::vector<uint8_t> payload(256, 0xA5);
    zerocopy::RawData raw;
    Bytes wire;
    REQUIRE(raw.deep_copy(payload.data(), payload.size()));
    REQUIRE((raw >> wire));

    setter.set(wire);
    std::memset(wire.data(), 0, wire.size());

    auto value = getter.get();
    auto shared = shared_getter.get();
    REQUIRE(value.has_value());
    REQUIRE(shared.has_value());
    REQUIRE(*shared);
    CHECK((*shared)->is_owner());
    REQUIRE_EQ(value->size(), payload.size());
    REQUIRE_EQ((*shared)->size(), payload.size());
    CHECK_EQ(std::memcmp(value->data(), payload.data(), payload.size()), 0);
    CHECK_EQ(std::memcmp((*shared)->data(), payload.data(), payload.size()), 0);

    raw.clear();
    REQUIRE((raw >> wire));
    setter.set(wire);
    shared = shared_getter.get();
    REQUIRE(shared.has_value());
    REQUIRE(*shared);
    CHECK_EQ((*shared)->size(), 0U);
    CHECK((*shared)->data() == nullptr);
  }

  TEST_CASE("late getter receives the setter's last owned byte snapshot") {
    Setter<Bytes> setter("intra://field_bytes_late_snapshot#direct");
    std::vector<uint8_t> payload(256, 1);
    const auto view = Bytes::shallow_copy(payload.data(), payload.size());
    setter.set(view);
    payload.front() = 2;
    setter.set(view);
    payload.front() = 3;

    Getter<Bytes> getter("intra://field_bytes_late_snapshot#direct");
    auto value = getter.get();
    REQUIRE(value.has_value());
    REQUIRE_EQ(value->size(), payload.size());
    CHECK_EQ(value->data()[0], 2);
  }

  TEST_CASE("a late getter sync keeps its entire byte frame across an equal-sized setter update") {
    const Bytes first(std::vector<uint8_t>(4096, 0x5A));
    const Bytes second(std::vector<uint8_t>(4096, 0xA5));
    ConcurrentFieldTransport transport;
    Setter<Bytes> setter(transport, InitType::kWithoutInit);
    setter.set(first);
    REQUIRE(setter.init());
    std::promise<void> entered;
    auto started = entered.get_future();
    std::promise<void> release;
    auto resume = release.get_future();
    Bytes replayed;
    Bytes updated;
    transport.write = [&](const Bytes& frame) {
      if (frame == first) {
        entered.set_value();

        if (resume.wait_for(5s) == std::future_status::ready) {
          replayed = frame;
        }
      } else {
        updated = frame;
      }
    };

    auto late = std::async(std::launch::async, [&] { transport.sync(); });
    REQUIRE(started.wait_for(2s) == std::future_status::ready);
    setter.set(second);
    release.set_value();
    late.get();
    CHECK(replayed == first);
    CHECK(updated == second);
  }

  TEST_CASE("setter set before init is cached without breaking later writes") {
    MESSAGE("[intra-field] setter set before init is cached without breaking later writes");

    Setter<int> setter(IntraTransport("field_deferred_snapshot", "", 0, "queue"), InitType::kWithoutInit);
    Getter<int> getter("intra://field_deferred_snapshot");

    setter.set(1234);
    REQUIRE(setter.init());
    setter.set(5678);

    CHECK(getter.wait_for_value(1s));
    auto val = getter.get();
    REQUIRE(val.has_value());
    CHECK_EQ(*val, 5678);
  }

  TEST_CASE("getter init retries with the same listener after the initial callback throws") {
    int calls = 0;
    Setter<Bytes> setter("intra://getter_init_retry#direct");
    setter.set(Bytes{1});
    Getter<Bytes> getter("intra://getter_init_retry#direct", InitType::kWithoutInit);
    REQUIRE(getter.listen([&calls](const Bytes&) {
      if (++calls == 1) {
        throw std::runtime_error("reject initial value");
      }
    }));

    CHECK_THROWS_AS(getter.init(), std::runtime_error);
    CHECK_FALSE(getter.has_inited());
    REQUIRE(getter.init());
    CHECK_EQ(calls, 2);
  }

  TEST_CASE("getter listen callback fires on setter write") {
    MESSAGE("[intra-field] getter listen callback fires on setter write");

    std::atomic<bool> received{false};
    std::atomic<int> captured{0};

    Setter<int> setter(IntraTransport("field_listen_cb", "", 0, "queue"));
    Getter<int> getter("intra://field_listen_cb");

    getter.listen([&](const int& v) {
      captured.store(v, std::memory_order_relaxed);
      received.store(true, std::memory_order_release);
    });

    setter.set(77);

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK_EQ(captured.load(), 77);
  }

  TEST_CASE("getter invokes the installed callback object without holding its value mutex") {
    MESSAGE("[intra-field] getter invokes the installed callback object without holding its value mutex");

    int observed_state = 0;
    bool called_get = false;
    Setter<int> setter(IntraTransport("field_stateful_callback", "", 0, "direct"));
    Getter<int> getter(IntraTransport("field_stateful_callback", "", 0, "direct"));

    REQUIRE(getter.listen([&getter, &observed_state, &called_get, state = 0](const int&) mutable {
      observed_state = ++state;
      called_get = true;
      (void)getter.get();
    }));

    setter.set(1);
    setter.set(2);

    CHECK(called_get);
    CHECK_EQ(observed_state, 2);
  }

  TEST_CASE("late getter receives cached value after setter write") {
    MESSAGE("[intra-field] late getter receives cached value after setter write");

    Setter<int> setter(IntraTransport("field_late_getter", "", 0, "queue"));
    setter.set(99);

    std::this_thread::sleep_for(100ms);

    Getter<int> getter("intra://field_late_getter");
    REQUIRE(getter.wait_for_value(2s));
    auto val = getter.get();
    REQUIRE(val.has_value());
    CHECK_EQ(*val, 99);
  }

  TEST_CASE("direct field synchronizes every late getter after registering its receiver") {
    MESSAGE("[intra-field] direct field synchronizes every late getter after registering its receiver");

    Setter<int> setter("intra://field_direct_late_getters#direct");
    setter.set(99);

    Getter<int> first("intra://field_direct_late_getters#direct");
    REQUIRE(first.get().has_value());
    CHECK_EQ(first.get().value(), 99);

    Getter<int> second("intra://field_direct_late_getters#direct");
    REQUIRE(second.get().has_value());
    CHECK_EQ(second.get().value(), 99);

    int received = 0;
    Subscriber<int> subscriber("intra://field_direct_late_getters#direct", InitType::kWithoutInit);
    subscriber.mark_as_getter();
    REQUIRE(subscriber.init());
    REQUIRE(subscriber.listen([&](const int& value) { received = value; }));
    CHECK_EQ(received, 99);
  }

  TEST_CASE("multiple sets deliver only latest value to getter") {
    MESSAGE("[intra-field] multiple sets deliver only latest value to getter");

    std::atomic<int> last_val{0};
    std::atomic<int> call_count{0};

    Setter<int> setter(IntraTransport("field_multi_set", "", 0, "queue"));
    Getter<int> getter("intra://field_multi_set");

    getter.listen([&](const int& v) {
      last_val.store(v, std::memory_order_relaxed);
      call_count.fetch_add(1, std::memory_order_relaxed);
    });

    for (int i = 1; i <= 5; ++i) {
      setter.set(i);
      std::this_thread::sleep_for(10ms);
    }

    std::this_thread::sleep_for(50ms);
    CHECK(call_count.load() >= 1);
    CHECK_EQ(last_val.load(), 5);
  }

  TEST_CASE("setter set on bytes payload delivers correct content") {
    MESSAGE("[intra-field] setter set on bytes payload delivers correct content");

    std::atomic<bool> received{false};
    Bytes captured;

    Setter<Bytes> setter(IntraTransport("field_bytes_payload", "", 0, "queue"));
    Getter<Bytes> getter("intra://field_bytes_payload");

    getter.listen([&](const Bytes& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    Bytes payload{0x10, 0x20, 0x30};
    setter.set(payload);

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    REQUIRE_EQ(captured.size(), 3u);
    CHECK_EQ(captured[0], 0x10u);
    CHECK_EQ(captured[1], 0x20u);
    CHECK_EQ(captured[2], 0x30u);
  }

  TEST_CASE("change reporting suppresses duplicate values") {
    MESSAGE("[intra-field] change reporting suppresses duplicate values");

    std::atomic<int> call_count{0};

    Setter<int> setter(IntraTransport("field_change_rep", "", 0, "queue"));
    Getter<int> getter("intra://field_change_rep");

    getter.set_change_reporting(true);
    getter.listen([&](const int& v) {
      (void)v;

      call_count.fetch_add(1, std::memory_order_relaxed);
    });

    setter.set(10);
    std::this_thread::sleep_for(30ms);
    int after_first = call_count.load();
    CHECK_EQ(after_first, 1);

    setter.set(10);
    std::this_thread::sleep_for(30ms);
    CHECK_EQ(call_count.load(), 1);

    setter.set(20);
    std::this_thread::sleep_for(30ms);
    CHECK_EQ(call_count.load(), 2);
  }

  TEST_CASE("getter interrupt unblocks wait_for_value") {
    MESSAGE("[intra-field] getter interrupt unblocks wait_for_value");

    Getter<int> getter(IntraTransport("field_interrupt_wait", "", 0, "queue"));

    std::atomic<bool> returned{false};
    std::thread t([&] {
      getter.wait_for_value(10s);
      returned.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(30ms);
    getter.interrupt();
    t.join();

    CHECK(returned.load(std::memory_order_acquire));
  }

  TEST_CASE("a getter wait remembers an interrupt across a later wait and delivery") {
    struct TestGetter : Getter<int> {
      using Getter<int>::Getter;
      using Getter<int>::impl_;
    };

    const IntraTransport transport("field_wait_interrupt_generation", "", 0, "queue");
    TestGetter getter(transport);
    Setter<int> setter(transport);
    getter.interrupt();
    auto first = std::async(std::launch::async, [&]() { return getter.wait_for_value(3s); });
    REQUIRE(common_test::wait_until([&]() { return !getter.impl_->is_interrupted(); }, 1s));

    getter.impl_->interrupt();
    CHECK_FALSE(getter.wait_for_value(5ms));
    setter.set(42);

    REQUIRE(first.wait_for(1s) == std::future_status::ready);
    CHECK_FALSE(first.get());
    CHECK(getter.wait_for_value(1s));
    CHECK(getter.get() == 42);
  }
}

namespace {

struct IntraCustomMsg {
  int id{0};
  std::string label;
  std::vector<int> values;

  void operator>>(vlink::Bytes& out) const {
    std::string encoded = std::to_string(id) + "|" + label + "|";
    for (size_t k = 0; k < values.size(); ++k) {
      if (k > 0) {
        encoded += ",";
      }

      encoded += std::to_string(values[k]);
    }

    out = vlink::Bytes::deep_copy(reinterpret_cast<const uint8_t*>(encoded.data()), encoded.size());
  }

  void operator<<(const vlink::Bytes& in) {
    std::string s(reinterpret_cast<const char*>(in.data()), in.size());
    auto p1 = s.find('|');
    auto p2 = s.find('|', p1 + 1);

    id = std::stoi(s.substr(0, p1));
    label = s.substr(p1 + 1, p2 - p1 - 1);

    values.clear();

    std::string rest = s.substr(p2 + 1);
    size_t pos = 0;

    while (pos < rest.size()) {
      auto comma = rest.find(',', pos);

      if (comma == std::string::npos) {
        values.push_back(std::stoi(rest.substr(pos)));
        break;
      }

      values.push_back(std::stoi(rest.substr(pos, comma - pos)));
      pos = comma + 1;
    }
  }
};

}  // namespace

struct IntraSensorReading {
  uint32_t id{0};
  uint64_t timestamp_ns{0};
  double temperature{0};
  int32_t status{0};

  bool operator==(const IntraSensorReading& o) const noexcept {
    return id == o.id && timestamp_ns == o.timestamp_ns && temperature == o.temperature && status == o.status;
  }

  bool operator>>(Bytes& bytes) const noexcept {
    bytes = Bytes::deep_copy(reinterpret_cast<const uint8_t*>(this), sizeof(IntraSensorReading));
    return true;
  }

  bool operator<<(const Bytes& bytes) noexcept {
    if (bytes.size() != sizeof(IntraSensorReading)) {
      return false;
    }

    std::memcpy(this, bytes.data(), sizeof(IntraSensorReading));
    return true;
  }
};

static_assert(std::is_standard_layout_v<IntraSensorReading>);

VLINK_INTRA_DATA_DECLARE(int, IntraIntData)
VLINK_INTRA_DATA_DECLARE(std::string, IntraStringData)
VLINK_INTRA_DATA_DECLARE(IntraSensorReading, IntraSensorData)

TEST_SUITE("intra-intradata") {
  TEST_CASE("typed fanout keeps one payload alive across distinct subscriber loops") {
    MESSAGE("[intra-intradata] typed fanout keeps one payload alive across distinct subscriber loops");

    MessageLoop first_loop;
    MessageLoop second_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());

    auto data = IntraStringData::create();
    data->value.assign(65536, 'x');
    const auto* original = data.get();
    IntraStringData first_value;
    IntraStringData second_value;
    std::atomic<int> received{0};
    std::atomic<bool> first_on_loop{false};
    std::atomic<bool> second_on_loop{false};
    Subscriber<IntraStringData> first("intra://typed_distinct_loops");
    Subscriber<IntraStringData> second("intra://typed_distinct_loops");
    REQUIRE(first.attach(&first_loop));
    REQUIRE(second.attach(&second_loop));
    REQUIRE(first.listen([&](const IntraStringData& value) {
      first_value = value;
      first_on_loop.store(first_loop.is_in_same_thread(), std::memory_order_relaxed);
      received.fetch_add(1, std::memory_order_release);
    }));
    REQUIRE(second.listen([&](const IntraStringData& value) {
      second_value = value;
      second_on_loop.store(second_loop.is_in_same_thread(), std::memory_order_relaxed);
      received.fetch_add(1, std::memory_order_release);
    }));

    Publisher<IntraStringData> publisher("intra://typed_distinct_loops");
    CHECK(publisher.publish(data));
    data.reset();
    CHECK(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 2; }, 1s));
    first.detach();
    second.detach();
    first_loop.quit();
    second_loop.quit();
    first_loop.wait_for_quit();
    second_loop.wait_for_quit();

    CHECK(first_value.get() == original);
    CHECK(second_value.get() == original);
    CHECK(first_on_loop.load(std::memory_order_relaxed));
    CHECK(second_on_loop.load(std::memory_order_relaxed));
  }

  TEST_CASE("basic round trip via VLINK_INTRA_DATA_DECLARE") {
    MESSAGE("[intra-intradata] basic round trip via VLINK_INTRA_DATA_DECLARE");

    std::atomic<bool> received{false};
    std::atomic<int> captured{0};

    Publisher<IntraIntData> pub(IntraTransport("intra_id_basic", "", 0, "queue"));
    Subscriber<IntraIntData> sub("intra://intra_id_basic");

    sub.listen([&](const IntraIntData& d) {
      captured.store((*d).value, std::memory_order_relaxed);
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    auto data = IntraIntData::create();
    data->value = 42;
    CHECK(pub.publish(data));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK_EQ(captured.load(), 42);
  }

  TEST_CASE("declared type reports non-empty serialized type name") {
    MESSAGE("[intra-intradata] declared type reports non-empty serialized type name");

    auto name = IntraStringDataType::get_serialized_type();
    CHECK_FALSE(name.empty());
  }

  TEST_CASE("bytes payload is ignored by typed intra subscriber") {
    MESSAGE("[intra-intradata] bytes payload is ignored by typed intra subscriber");

    std::atomic<int> delivered{0};

    Publisher<Bytes> pub(IntraTransport("event_bad_intra_type", "", 0, "direct"));
    Subscriber<IntraIntData> sub("intra://event_bad_intra_type#direct");

    CHECK(sub.listen([&](const IntraIntData&) { delivered.fetch_add(1, std::memory_order_relaxed); }));
    CHECK(pub.wait_for_subscribers(1s));

    CHECK_FALSE(pub.publish(Bytes::from_string("not_an_int_wrapper")));

    CHECK_EQ(delivered.load(std::memory_order_relaxed), 0);
  }

  TEST_CASE("two distinct declared types coexist without interference") {
    MESSAGE("[intra-intradata] two distinct declared types coexist without interference");

    std::atomic<bool> got_int{false};
    std::atomic<bool> got_str{false};

    Publisher<IntraIntData> pub_i(IntraTransport("intra_id_coexist_i", "", 0, "queue"));
    Publisher<IntraStringData> pub_s(IntraTransport("intra_id_coexist_s", "", 0, "queue"));
    Subscriber<IntraIntData> sub_i("intra://intra_id_coexist_i");
    Subscriber<IntraStringData> sub_s("intra://intra_id_coexist_s");

    sub_i.listen([&](const IntraIntData& d) {
      (void)d;

      got_int.store(true, std::memory_order_release);
    });
    sub_s.listen([&](const IntraStringData& d) {
      (void)d;

      got_str.store(true, std::memory_order_release);
    });

    CHECK(pub_i.wait_for_subscribers(1s));
    CHECK(pub_s.wait_for_subscribers(1s));

    auto di = IntraIntData::create();
    di->value = 1;
    pub_i.publish(di);

    auto ds = IntraStringData::create();
    ds->value = "hello";
    pub_s.publish(ds);

    CHECK(common_test::wait_until(
        [&got_int, &got_str] {
          return got_int.load(std::memory_order_acquire) && got_str.load(std::memory_order_acquire);
        },
        1s));
  }

  TEST_CASE("string payload round trips correctly via declared intra type") {
    MESSAGE("[intra-intradata] string payload round trips correctly via declared intra type");

    std::atomic<bool> received{false};
    std::string captured;

    Publisher<IntraStringData> pub(IntraTransport("intra_id_string", "", 0, "queue"));
    Subscriber<IntraStringData> sub("intra://intra_id_string");

    sub.listen([&](const IntraStringData& d) {
      captured = (*d).value;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    auto data = IntraStringData::create();
    data->value = "vlink_intra_test";
    CHECK(pub.publish(data));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK_EQ(captured, "vlink_intra_test");
  }

  TEST_CASE("qos default behavior is unchanged with declared intra type") {
    MESSAGE("[intra-intradata] qos default behavior is unchanged with declared intra type");

    std::atomic<int> call_count{0};

    Publisher<IntraIntData> pub(IntraTransport("intra_id_qos", "", 0, "queue"));
    Subscriber<IntraIntData> sub("intra://intra_id_qos");

    sub.listen([&](const IntraIntData& d) {
      (void)d;

      call_count.fetch_add(1, std::memory_order_relaxed);
    });
    CHECK(pub.wait_for_subscribers(1s));

    for (int k = 0; k < 5; ++k) {
      auto d = IntraIntData::create();
      d->value = k;
      pub.publish(d);
    }

    std::this_thread::sleep_for(100ms);
    CHECK(call_count.load() >= 5);
  }

  TEST_CASE("schema type is reported consistently") {
    MESSAGE("[intra-intradata] schema type is reported consistently");

    static constexpr auto kSchemaInt = IntraIntDataType::get_schema_type();
    static constexpr auto kSchemaStr = IntraStringDataType::get_schema_type();

    CHECK_EQ(static_cast<int>(kSchemaInt), static_cast<int>(kSchemaStr));
  }

  TEST_CASE("custom struct round trips with all fields preserved") {
    MESSAGE("[intra-intradata] custom struct round trips with all fields preserved");

    std::atomic<bool> received{false};
    IntraSensorReading captured{};

    Publisher<IntraSensorData> pub(IntraTransport("intra_id_struct_basic", "", 0, "queue"));
    Subscriber<IntraSensorData> sub("intra://intra_id_struct_basic");

    sub.listen([&](const IntraSensorData& d) {
      captured = (*d).value;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    auto data = IntraSensorData::create();
    data->value = IntraSensorReading{17u, 1729000000000ull, 23.75, -1};
    CHECK(pub.publish(data));

    REQUIRE(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK_EQ(captured.id, 17u);
    CHECK_EQ(captured.timestamp_ns, 1729000000000ull);
    CHECK_EQ(captured.temperature, doctest::Approx(23.75));
    CHECK_EQ(captured.status, -1);
  }

  TEST_CASE("custom struct sequence preserves order and per-field integrity") {
    MESSAGE("[intra-intradata] custom struct sequence preserves order and per-field integrity");

    static constexpr int kCount = 8;
    std::vector<IntraSensorReading> captured;
    captured.reserve(kCount);
    std::mutex captured_mtx;
    std::atomic<int> count{0};

    Publisher<IntraSensorData> pub(IntraTransport("intra_id_struct_seq", "", 0, "queue"));
    Subscriber<IntraSensorData> sub("intra://intra_id_struct_seq");

    sub.listen([&](const IntraSensorData& d) {
      std::lock_guard lock(captured_mtx);
      captured.push_back((*d).value);
      count.fetch_add(1, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < kCount; ++i) {
      auto data = IntraSensorData::create();
      data->value = IntraSensorReading{static_cast<uint32_t>(i), static_cast<uint64_t>(i) * 1000ull, 1.5 * i,
                                       static_cast<int32_t>(-i)};
      pub.publish(data);
    }

    REQUIRE(common_test::wait_until([&count] { return count.load(std::memory_order_acquire) >= kCount; }, 1s));

    std::lock_guard lock(captured_mtx);
    REQUIRE_EQ(captured.size(), static_cast<size_t>(kCount));

    for (int i = 0; i < kCount; ++i) {
      CHECK_EQ(captured[i].id, static_cast<uint32_t>(i));
      CHECK_EQ(captured[i].timestamp_ns, static_cast<uint64_t>(i) * 1000ull);
      CHECK_EQ(captured[i].temperature, doctest::Approx(1.5 * i));
      CHECK_EQ(captured[i].status, static_cast<int32_t>(-i));
    }
  }

  TEST_CASE("custom struct declared type reports stable serialized name") {
    MESSAGE("[intra-intradata] custom struct declared type reports stable serialized name");

    const std::string a = IntraSensorDataType::get_serialized_type();
    const std::string b = IntraSensorDataType::get_serialized_type();
    CHECK_EQ(a, b);
  }
}

TEST_SUITE("intra-custom") {
  TEST_CASE("custom type round trips id label and values") {
    MESSAGE("[intra-custom] custom type round trips id label and values");

    const IntraCustomMsg msg{7, "hello", {1, 2, 3}};
    std::atomic<bool> received{false};

    Publisher<IntraCustomMsg> pub(IntraTransport("intra_cust_basic", "", 0, "queue"));
    Subscriber<IntraCustomMsg> sub("intra://intra_cust_basic");

    sub.listen([&](const IntraCustomMsg& m) {
      CHECK_EQ(m.id, msg.id);
      CHECK_EQ(m.label, msg.label);
      CHECK_EQ(m.values, msg.values);
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(msg));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
  }

  TEST_CASE("custom type with nested fields survives encode decode") {
    MESSAGE("[intra-custom] custom type with nested fields survives encode decode");

    const IntraCustomMsg msg{99, "deep_nested_label_value", {10, 20, 30, 40, 50}};
    std::atomic<bool> received{false};

    Publisher<IntraCustomMsg> pub(IntraTransport("intra_cust_nested", "", 0, "queue"));
    Subscriber<IntraCustomMsg> sub("intra://intra_cust_nested");

    sub.listen([&](const IntraCustomMsg& m) {
      CHECK_EQ(m.id, msg.id);
      CHECK_EQ(m.label, msg.label);
      CHECK_EQ(m.values, msg.values);
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(msg));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
  }

  TEST_CASE("multiple subscribers all receive custom type message") {
    MESSAGE("[intra-custom] multiple subscribers all receive custom type message");

    std::atomic<int> count{0};

    Publisher<IntraCustomMsg> pub(IntraTransport("intra_cust_multi", "", 0, "queue"));
    Subscriber<IntraCustomMsg> sub1("intra://intra_cust_multi");
    Subscriber<IntraCustomMsg> sub2("intra://intra_cust_multi");

    auto cb = [&](const IntraCustomMsg& m) {
      (void)m;

      count.fetch_add(1, std::memory_order_relaxed);
    };
    sub1.listen(cb);
    sub2.listen(cb);

    CHECK(pub.wait_for_subscribers(1s));

    IntraCustomMsg msg;
    msg.id = 1;
    msg.label = "multi";
    pub.publish(msg);

    std::this_thread::sleep_for(100ms);
    CHECK(count.load() >= 2);
  }

  TEST_CASE("large custom value vector survives round trip") {
    MESSAGE("[intra-custom] large custom value vector survives round trip");

    IntraCustomMsg msg{5, "large", {}};
    for (int k = 0; k < 100; ++k) {
      msg.values.push_back(k);
    }

    std::atomic<bool> received{false};

    Publisher<IntraCustomMsg> pub(IntraTransport("intra_cust_large", "", 0, "queue"));
    Subscriber<IntraCustomMsg> sub("intra://intra_cust_large");

    sub.listen([&](const IntraCustomMsg& m) {
      CHECK_EQ(m.values, msg.values);
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(msg));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
  }

  TEST_CASE("serializer detects custom type correctly") {
    MESSAGE("[intra-custom] serializer detects custom type correctly");

    static constexpr auto kType = Serializer::get_type_of<IntraCustomMsg>();
    CHECK_EQ(kType, Serializer::kCustomType);
  }
}

#include "./zerocopy/camera_frame.h"
#include "./zerocopy/point_cloud.h"
#include "./zerocopy/proxy_data.h"
#include "./zerocopy/raw_data.h"

TEST_SUITE("intra-dynamicdata") {
  TEST_CASE("double and float payloads round trip via dynamicdata") {
    MESSAGE("[intra-dynamicdata] double and float payloads round trip via dynamicdata");

    std::atomic<bool> received{false};
    DynamicData captured;

    Publisher<DynamicData> pub(IntraTransport("dyn_numeric_type", "", 0, "queue"));
    Subscriber<DynamicData> sub("intra://dyn_numeric_type");

    sub.listen([&](const DynamicData& d) {
      captured = d;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    SUBCASE("double payload") {
      DynamicData d;
      d.load("my_dbl", 3.14);
      CHECK(pub.publish(d));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
      double val = 0.0;
      CHECK(captured.convert(val));
      CHECK(val == 3.14);
    }

    SUBCASE("float payload") {
      DynamicData d;
      d.load("my_flt", 2.718f);
      CHECK(pub.publish(d));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
      float val = 0.0f;
      CHECK(captured.convert(val));
      CHECK(val == 2.718f);
    }
  }

  TEST_CASE("type name is preserved after load and round trip") {
    MESSAGE("[intra-dynamicdata] type name is preserved after load and round trip");

    std::atomic<bool> received{false};
    DynamicData captured;

    Publisher<DynamicData> pub(IntraTransport("dyn_typename", "", 0, "queue"));
    Subscriber<DynamicData> sub("intra://dyn_typename");

    sub.listen([&](const DynamicData& d) {
      captured = d;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    DynamicData d;
    d.load("sensor_data", 42);
    CHECK(pub.publish(d));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK(captured.get_type() == "sensor_data");
    CHECK_FALSE(captured.is_empty());
  }

  TEST_CASE("multiple subscribers each receive the same dynamicdata") {
    MESSAGE("[intra-dynamicdata] multiple subscribers each receive the same dynamicdata");

    std::atomic<int> count{0};
    std::atomic<bool> type_ok{true};

    Publisher<DynamicData> pub(IntraTransport("dyn_multisub", "", 0, "queue"));
    Subscriber<DynamicData> sub1("intra://dyn_multisub");
    Subscriber<DynamicData> sub2("intra://dyn_multisub");

    auto cb = [&](const DynamicData& d) {
      if (d.get_type() != "ping") {
        type_ok.store(false, std::memory_order_relaxed);
      }

      count.fetch_add(1, std::memory_order_relaxed);
    };

    sub1.listen(cb);
    sub2.listen(cb);

    CHECK(pub.wait_for_subscribers(1s));
    std::this_thread::sleep_for(30ms);

    DynamicData d;
    d.load("ping", 1);
    CHECK(pub.publish(d));

    std::this_thread::sleep_for(50ms);
    CHECK(count.load() >= 2);
    CHECK(type_ok.load(std::memory_order_acquire));
  }

  TEST_CASE("serializer detects dynamicdata via kDynamicType") {
    MESSAGE("[intra-dynamicdata] serializer detects dynamicdata via kDynamicType");

    static constexpr auto kType = Serializer::get_type_of<DynamicData>();
    CHECK_EQ(kType, Serializer::kDynamicType);
  }

  TEST_CASE("get data returns non-empty bytes after load") {
    MESSAGE("[intra-dynamicdata] get data returns non-empty bytes after load");

    DynamicData d;
    d.load("chk_data", 123);

    CHECK_FALSE(d.is_empty());
    CHECK_FALSE(d.get_data().empty());
    CHECK_FALSE(d.get_type().empty());
  }
}

TEST_SUITE("intra-zerocopy") {
  TEST_CASE("mixed server snapshots a response borrowed from its decoded request") {
    const std::string payload(4096, 'x');
    Server<std::string, Bytes> server(IntraTransport("zc_borrowed_response", "null", 0, "direct"));
    REQUIRE(server.listen([](const std::string& request, Bytes& response) {
      response = Bytes::shallow_copy(reinterpret_cast<const uint8_t*>(request.data()), request.size());
    }));
    Client<Bytes, Bytes> client(IntraTransport("zc_borrowed_response", "null", 0, "direct"));
    REQUIRE(client.wait_for_connected(1s));
    bool received = false;
    REQUIRE(client.invoke(Bytes::from_string(payload), [&](const Bytes& response) {
      REQUIRE(response.is_owner());
      CHECK_EQ(response.to_string(), payload);
      received = true;
    }));
    REQUIRE(received);
  }

  TEST_CASE_TEMPLATE("retained CPU responses own their payload", T, zerocopy::RawData, zerocopy::CameraFrame,
                     zerocopy::AudioFrame, zerocopy::Tensor, zerocopy::OccupancyGrid, zerocopy::ObjectArray,
                     zerocopy::PointCloud, zerocopy::ProxyData) {
    T source;
    bool callback_owns = false;

    if constexpr (std::is_same_v<T, zerocopy::PointCloud>) {
      REQUIRE(source.template create_v3f<>(2));
      REQUIRE(source.push_value_v3f(1.0f, 2.0f, 3.0f));
      REQUIRE(source.push_value_v3f(4.0f, 5.0f, 6.0f));
      SUBCASE("row layout") {}
      SUBCASE("vertical layout already decodes into owned storage") {
        source.set_vertical(true);
        callback_owns = true;
      }
    } else if constexpr (std::is_same_v<T, zerocopy::ObjectArray>) {
      REQUIRE(source.create(1));
      zerocopy::ObjectArray::Object object{};
      REQUIRE(source.push_value(object));
    } else if constexpr (std::is_same_v<T, zerocopy::ProxyData>) {
      source.create(Bytes{1, 2, 3}, "topic", "raw", 0, "host");
    } else {
      REQUIRE(source.create(16));
      std::memset(const_cast<uint8_t*>(source.data()), 0x5a, source.size());
    }

    Bytes wire;
    REQUIRE((source >> wire));
    const Bytes expected = wire;
    Server<int, Bytes> server(IntraTransport("zc_retained_rpc", "null", 0, "direct"));
    REQUIRE(server.listen([&](const int&, Bytes& response) { response.shallow_copy(wire); }));
    Client<int, T> client(IntraTransport("zc_retained_rpc", "null", 0, "direct"));
    REQUIRE(client.wait_for_connected(1s));

    T output;
    REQUIRE(client.invoke(1, output, 1s));
    REQUIRE(output.is_owner());
    auto optional = client.invoke(1, 1s);
    REQUIRE(optional.has_value());
    REQUIRE(optional->is_owner());
    auto future = client.async_invoke(1);
    REQUIRE(future.wait_for(1s) == std::future_status::ready);
    auto result = future.get();
    REQUIRE(result.is_owner());
    bool called = false;
    REQUIRE(client.invoke(1, [&](const T& response) {
      CHECK_EQ(response.is_owner(), callback_owns);
      called = true;
    }));
    REQUIRE(called);

    wire.clear();
    const size_t payload_offset = 2 * sizeof(uint32_t) + sizeof(T);
    for (const T* response : {&output, &*optional, &result}) {
      Bytes actual;
      REQUIRE((*response >> actual));
      REQUIRE_EQ(actual.size(), expected.size());
      CHECK_EQ(std::memcmp(actual.data() + payload_offset, expected.data() + payload_offset,
                           expected.size() - payload_offset),
               0);
    }
  }

  TEST_CASE("shared CPU response preserves output identity and reuses owned storage") {
    Bytes payload{1, 2, 3, 4};
    Server<int, zerocopy::RawData> server(IntraTransport("zc_shared_rpc", "null", 0, "direct"));
    REQUIRE(server.listen(
        [&](const int&, zerocopy::RawData& response) { REQUIRE(response.deep_copy(payload.data(), payload.size())); }));
    Client<int, std::shared_ptr<zerocopy::RawData>> client(IntraTransport("zc_shared_rpc", "null", 0, "direct"));
    REQUIRE(client.wait_for_connected(1s));
    auto response = std::make_shared<zerocopy::RawData>();
    const auto* identity = response.get();
    REQUIRE(client.invoke(1, response, 1s));
    REQUIRE(response->is_owner());
    const auto* storage = response->data();
    REQUIRE(client.invoke(1, response, 1s));
    CHECK_EQ(response.get(), identity);
    CHECK_EQ(response->data(), storage);
    REQUIRE_EQ(response->size(), payload.size());
    CHECK_EQ(std::memcmp(response->data(), payload.data(), payload.size()), 0);

    std::shared_ptr<zerocopy::RawData> empty;
    CHECK_FALSE(client.invoke(1, empty, 1s));
    CHECK_FALSE(empty);
    auto future = client.async_invoke(1);
    REQUIRE(future.wait_for(1s) == std::future_status::ready);
    auto result = future.get();
    REQUIRE(result);
    REQUIRE(result->is_owner());
    REQUIRE_EQ(result->size(), payload.size());
    CHECK_EQ(std::memcmp(result->data(), payload.data(), payload.size()), 0);
  }

  TEST_CASE("rawdata round trip preserves payload bytes and header seq") {
    MESSAGE("[intra-zerocopy] rawdata round trip preserves payload bytes and header seq");

    std::atomic<bool> received{false};
    zerocopy::RawData captured;

    Publisher<zerocopy::RawData> pub(IntraTransport("zc_raw1", "", 0, "queue"));
    Subscriber<zerocopy::RawData> sub("intra://zc_raw1");

    sub.listen([&](const zerocopy::RawData& d) {
      captured.deep_copy(d);
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    zerocopy::RawData rd;
    rd.header.seq = 7;
    rd.create(4);
    const_cast<uint8_t*>(rd.data())[0] = 0xDE;
    const_cast<uint8_t*>(rd.data())[1] = 0xAD;
    const_cast<uint8_t*>(rd.data())[2] = 0xBE;
    const_cast<uint8_t*>(rd.data())[3] = 0xEF;
    CHECK(pub.publish(rd));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    REQUIRE_EQ(captured.size(), 4u);
    CHECK_EQ(captured.header.seq, 7u);
    CHECK_EQ(captured.data()[0], 0xDEu);
    CHECK_EQ(captured.data()[3], 0xEFu);
  }

  TEST_CASE("cameraframe round trip with width height and format preserved") {
    MESSAGE("[intra-zerocopy] cameraframe round trip with width height and format preserved");

    std::atomic<bool> received{false};
    zerocopy::CameraFrame captured;

    Publisher<zerocopy::CameraFrame> pub(IntraTransport("zc_cam1", "", 0, "queue"));
    Subscriber<zerocopy::CameraFrame> sub("intra://zc_cam1");

    sub.listen([&](const zerocopy::CameraFrame& f) {
      captured.deep_copy(f);
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    zerocopy::CameraFrame frame;
    frame.set_width(640);
    frame.set_height(480);
    frame.set_format(zerocopy::CameraFrame::kFormatNv12);
    frame.set_channel(2);
    frame.create(640 * 480);
    CHECK(pub.publish(frame));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK_EQ(captured.width(), 640u);
    CHECK_EQ(captured.height(), 480u);
    CHECK_EQ(captured.format(), zerocopy::CameraFrame::kFormatNv12);
    CHECK_EQ(captured.channel(), 2u);
    CHECK_EQ(captured.size(), 640u * 480u);
  }

  TEST_CASE("pointcloud round trip preserves point count and xyz values") {
    MESSAGE("[intra-zerocopy] pointcloud round trip preserves point count and xyz values");

    std::atomic<bool> received{false};
    zerocopy::PointCloud captured;

    Publisher<zerocopy::PointCloud> pub(IntraTransport("zc_pc1", "", 0, "queue"));
    Subscriber<zerocopy::PointCloud> sub("intra://zc_pc1");

    sub.listen([&](const zerocopy::PointCloud& pc) {
      captured.deep_copy(pc);
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    zerocopy::PointCloud pc;
    REQUIRE(pc.create_v3f<float>(10, {"intensity"}));
    REQUIRE(pc.push_value_v3f(1.0f, 2.0f, 3.0f, 0.5f));
    REQUIRE(pc.push_value_v3f(4.0f, 5.0f, 6.0f, 0.8f));
    CHECK(pub.publish(pc));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK_EQ(captured.size(), 2u);

    auto km = captured.get_key_map();
    float x = captured.get_value<float>(0, km, "x");
    float z = captured.get_value<float>(1, km, "z");
    CHECK(x == 1.0f);
    CHECK(z == 6.0f);
  }

  TEST_CASE("proxydata round trip preserves url and hostname") {
    MESSAGE("[intra-zerocopy] proxydata round trip preserves url and hostname");

    std::atomic<bool> received{false};
    zerocopy::ProxyData captured;

    Publisher<zerocopy::ProxyData> pub(IntraTransport("zc_proxy1", "", 0, "queue"));
    Subscriber<zerocopy::ProxyData> sub("intra://zc_proxy1");

    sub.listen([&](const zerocopy::ProxyData& pd) {
      captured.deep_copy(pd);
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    Bytes raw_payload{0x01, 0x02, 0x03};
    zerocopy::ProxyData pd;
    pd.set_control_id(42);
    pd.create(raw_payload, "dds://my/topic", "demo.proto.Msg", 1, "host01");
    CHECK(pub.publish(pd));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK(captured.url() == "dds://my/topic");
    CHECK(captured.hostname() == "host01");
    CHECK_EQ(captured.control_id(), 42u);
  }
}

#if defined(VLINK_TEST_SUPPORT_FLATBUFFERS)

TEST_SUITE("intra-flatbuffers") {
  TEST_CASE("queued publication preserves the FlatBuffer after the builder is modified") {
    MessageLoop loop;
    Publisher<common_test::FlatMessageBuilder> pub("intra://queued_flat_builder");
    Subscriber<fbs::MessageT> sub("intra://queued_flat_builder");
    std::string received;

    REQUIRE(sub.attach(&loop));
    REQUIRE(sub.listen([&received](const fbs::MessageT& msg) { received = msg.value; }));

    common_test::FlatMessageBuilder builder("snapshot");
    REQUIRE(pub.publish(builder));
    std::memset(builder.fbb_.GetBufferPointer(), 0, builder.fbb_.GetSize());
    REQUIRE(loop.spin_once(false));
    CHECK_EQ(received, "snapshot");
  }

  TEST_CASE("flatbuffers message round trips type and value fields") {
    MESSAGE("[intra-flatbuffers] flatbuffers message round trips type and value fields");

    std::atomic<bool> received{false};
    uint32_t captured_type = 0;
    std::string captured_value;

    Publisher<fbs::MessageT> pub(IntraTransport("intra_fbs_rt", "", 0, "queue"));
    Subscriber<fbs::MessageT> sub("intra://intra_fbs_rt");

    sub.listen([&](const fbs::MessageT& m) {
      captured_type = m.type;
      captured_value = m.value;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    fbs::MessageT msg;
    msg.type = 7u;
    msg.value = "flatbuf_round_trip";
    CHECK(pub.publish(msg));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK_EQ(captured_type, 7u);
    CHECK_EQ(captured_value, "flatbuf_round_trip");
  }

  TEST_CASE("multiple subscribers all receive flatbuffers message") {
    MESSAGE("[intra-flatbuffers] multiple subscribers all receive flatbuffers message");

    std::atomic<int> count{0};

    Publisher<fbs::MessageT> pub(IntraTransport("intra_fbs_multi", "", 0, "queue"));
    Subscriber<fbs::MessageT> sub1("intra://intra_fbs_multi");
    Subscriber<fbs::MessageT> sub2("intra://intra_fbs_multi");

    auto cb = [&](const fbs::MessageT& m) {
      (void)m;

      count.fetch_add(1, std::memory_order_relaxed);
    };
    sub1.listen(cb);
    sub2.listen(cb);

    CHECK(pub.wait_for_subscribers(1s));

    fbs::MessageT msg;
    msg.type = 1u;
    msg.value = "multi_sub";
    pub.publish(msg);

    std::this_thread::sleep_for(100ms);
    CHECK(count.load() >= 2);
  }

  TEST_CASE("large flatbuffers string value survives round trip") {
    MESSAGE("[intra-flatbuffers] large flatbuffers string value survives round trip");

    std::atomic<bool> received{false};
    std::string captured;

    Publisher<fbs::MessageT> pub(IntraTransport("intra_fbs_large", "", 0, "queue"));
    Subscriber<fbs::MessageT> sub("intra://intra_fbs_large");

    sub.listen([&](const fbs::MessageT& m) {
      captured = m.value;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    fbs::MessageT msg;
    msg.type = 2u;
    msg.value = std::string(4096, 'X');
    pub.publish(msg);

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK_EQ(captured.size(), 4096u);
    CHECK_EQ(captured[0], 'X');
  }

  TEST_CASE("flatbuffers message with empty string field delivers correctly") {
    MESSAGE("[intra-flatbuffers] flatbuffers message with empty string field delivers correctly");

    std::atomic<bool> received{false};
    std::string captured = "not_empty";

    Publisher<fbs::MessageT> pub(IntraTransport("intra_fbs_empty", "", 0, "queue"));
    Subscriber<fbs::MessageT> sub("intra://intra_fbs_empty");

    sub.listen([&](const fbs::MessageT& m) {
      captured = m.value;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    fbs::MessageT msg;
    msg.type = 0u;
    msg.value = "";
    pub.publish(msg);

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK(captured.empty());
  }
}

#endif  // VLINK_TEST_SUPPORT_FLATBUFFERS

#if defined(VLINK_TEST_SUPPORT_SECURITY)

namespace {}  // namespace

TEST_SUITE("intra-security") {
  TEST_CASE("security publisher is rejected") {
    MESSAGE("[intra-security] security publisher is rejected");

    CHECK_THROWS(SecurityPublisher<int>(IntraTransport("ev_sec_pub", "", 0, "queue")));
  }

  TEST_CASE("security subscriber is rejected") {
    MESSAGE("[intra-security] security subscriber is rejected");

    CHECK_THROWS(SecuritySubscriber<int>("intra://ev_sec_sub"));
  }

  TEST_CASE("asymmetric security config is rejected") {
    MESSAGE("[intra-security] asymmetric security config is rejected");

    Security::Config config;
    config.public_key_pem = "unsupported";

    CHECK_THROWS(SecurityPublisher<Bytes>(IntraTransport("ev_sec_asymmetric", "", 0, "queue"), std::move(config)));
  }
}

#endif  // VLINK_TEST_SUPPORT_SECURITY

namespace {

struct IntraPodMsg {
  int32_t a;
  int32_t b;
  uint64_t c;
};

static_assert(std::is_trivial_v<IntraPodMsg>);
static_assert(std::is_standard_layout_v<IntraPodMsg>);

}  // namespace

TEST_SUITE("intra-serializers") {
  struct PodWithIntMarker {
    static constexpr int kMayBorrowWireData = 1;
    int value;
  };

  struct PodWithBoolMarker {
    static constexpr bool kMayBorrowWireData = true;
    int value;
  };

  struct PodWithEnumMarker {
    enum { kMayBorrowWireData = 1 };
    int value;
  };

  struct PodWithMemberMarker {
    bool kMayBorrowWireData;
    int value;
  };

  TEST_CASE_TEMPLATE("ordinary POD fields and constants do not select retained message decoding", T, PodWithIntMarker,
                     PodWithBoolMarker, PodWithEnumMarker, PodWithMemberMarker) {
    T source{};
    source.value = 17;

    Setter<T> setter("intra://pod_marker_field#direct");
    Getter<T> getter("intra://pod_marker_field#direct");
    setter.set(source);
    const auto field = getter.get();
    REQUIRE(field.has_value());
    CHECK_EQ(field->value, 17);

    Server<int, T> server(IntraTransport("pod_marker_method", "null", 0, "direct"));
    REQUIRE(server.listen([&](const int&, T& response) { response = source; }));
    Client<int, T> client(IntraTransport("pod_marker_method", "null", 0, "direct"));
    REQUIRE(client.wait_for_connected(1s));
    T response{};
    REQUIRE(client.invoke(1, response, 1s));
    CHECK_EQ(response.value, 17);
  }

  TEST_CASE("pod struct with multiple fields round trips via intra") {
    MESSAGE("[intra-serializers] pod struct with multiple fields round trips via intra");

    std::atomic<bool> received{false};
    IntraPodMsg captured{};

    Publisher<IntraPodMsg> pub(IntraTransport("ser_pod_rt", "", 0, "queue"));
    Subscriber<IntraPodMsg> sub("intra://ser_pod_rt");

    sub.listen([&](const IntraPodMsg& m) {
      captured = m;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    IntraPodMsg msg;
    msg.a = -42;
    msg.b = 1337;
    msg.c = 0xDEADBEEFCAFEBABEULL;
    CHECK(pub.publish(msg));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 1s));
    CHECK_EQ(captured.a, -42);
    CHECK_EQ(captured.b, 1337);
    CHECK_EQ(captured.c, 0xDEADBEEFCAFEBABEULL);
  }

  TEST_CASE("pod struct serializer type is kStandardType") {
    MESSAGE("[intra-serializers] pod struct serializer type is kStandardType");

    static constexpr auto kType = Serializer::get_type_of<IntraPodMsg>();
    CHECK_EQ(kType, Serializer::kStandardType);
    CHECK(Serializer::is_supported(kType));
  }

  TEST_CASE("const char pointer serializer trait is kCharsType") {
    MESSAGE("[intra-serializers] const char pointer serializer trait is kCharsType");

    static constexpr auto kType = Serializer::get_type_of<const char*>();
    CHECK_EQ(kType, Serializer::kCharsType);
    CHECK(Serializer::is_supported(kType));
  }

#if defined(VLINK_TEST_SUPPORT_PROTOBUF)
  TEST_CASE("proto pointer serializer trait is kProtoPtrType") {
    MESSAGE("[intra-serializers] proto pointer serializer trait is kProtoPtrType");

    static constexpr auto kType = Serializer::get_type_of<pb::Message*>();
    CHECK_EQ(kType, Serializer::kProtoPtrType);
    CHECK(Serializer::is_supported(kType));
    CHECK_EQ(Serializer::get_schema_type<pb::Message*>(), SchemaType::kProtobuf);
  }
#endif

#if defined(VLINK_TEST_SUPPORT_FLATBUFFERS)
  TEST_CASE("flat ptr serializer trait is kFlatPtrType") {
    MESSAGE("[intra-serializers] flat ptr serializer trait is kFlatPtrType");

    static constexpr auto kType = Serializer::get_type_of<fbs::Message*>();
    CHECK_EQ(kType, Serializer::kFlatPtrType);
    CHECK(Serializer::is_supported(kType));
    CHECK_EQ(Serializer::get_schema_type<fbs::Message*>(), SchemaType::kFlatbuffers);
  }
#endif
}

TEST_SUITE("intra-lifecycle") {
  TEST_CASE("getter wait_for_value times out when no setter writes") {
    MESSAGE("[intra-lifecycle] getter wait_for_value times out when no setter writes");

    Getter<int> getter(IntraTransport("lc_getter_timeout", "", 0, "queue"));
    CHECK_FALSE(getter.wait_for_value(30ms));
  }

  TEST_CASE("wait_for_subscribers with short timeout returns false when no subscriber") {
    MESSAGE("[intra-lifecycle] wait_for_subscribers with short timeout returns false when no subscriber");

    Publisher<int> pub(IntraTransport("lc_no_sub_timeout", "", 0, "queue"));
    CHECK_FALSE(pub.wait_for_subscribers(30ms));
  }

  TEST_CASE("rapid create destroy publisher subscriber pairs over 50 iterations completes without crash") {
    MESSAGE(
        "[intra-lifecycle] rapid create destroy publisher subscriber pairs over 50 iterations completes without crash");

    for (int i = 0; i < 50; ++i) {
      Publisher<int> pub(IntraTransport("lc_churn50", "", 0, "queue"));
      Subscriber<int> sub("intra://lc_churn50");

      REQUIRE(sub.listen([](const int& v) { (void)v; }));
      REQUIRE(pub.publish(i, true));
    }
  }

  TEST_CASE("publisher constructed with kWithoutInit destructs safely without use") {
    MESSAGE("[intra-lifecycle] publisher constructed with kWithoutInit destructs safely without use");

    Publisher<int> pub(IntraTransport("lc_no_init", "", 0, "queue"), InitType::kWithoutInit);
    (void)pub;
  }

  TEST_CASE("subscriber constructed with kWithoutInit destructs safely without use") {
    MESSAGE("[intra-lifecycle] subscriber constructed with kWithoutInit destructs safely without use");

    Subscriber<int> sub(IntraTransport("lc_sub_no_init", "", 0, "queue"), InitType::kWithoutInit);
    (void)sub;
  }
}

TEST_SUITE("intra-qos") {
  TEST_CASE("Qos struct can be constructed and customised for intra usage") {
    MESSAGE("[intra-qos] Qos struct can be constructed and customised for intra usage");

    Qos qos;
    qos.reliability.kind = Qos::Reliability::kBestEffort;
    qos.history.kind = Qos::History::kKeepLast;
    qos.history.depth = 8;

    CHECK_EQ(qos.reliability.kind, Qos::Reliability::kBestEffort);
    CHECK_EQ(qos.history.kind, Qos::History::kKeepLast);
    CHECK_EQ(qos.history.depth, 8);
  }

  TEST_CASE("IntraTransport carries pipeline depth as an integer field") {
    MESSAGE("[intra-qos] IntraTransport carries pipeline depth as an integer field");

    IntraTransport transport("intra_pipeline_test", "event", 16, "queue");

    CHECK_EQ(transport.pipeline, 16);
    CHECK_EQ(transport.get_transport_type(), TransportType::kIntra);
  }

  TEST_CASE("rapid publishes with small pipeline still deliver at least one sample") {
    MESSAGE("[intra-qos] rapid publishes with small pipeline still deliver at least one sample");

    std::atomic<int> count{0};

    Publisher<int> pub(IntraTransport("intra_qos_smoke", "", 0, "queue"));
    Subscriber<int> sub("intra://intra_qos_smoke");

    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });
    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 4; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(10ms);
    }

    std::this_thread::sleep_for(50ms);
    CHECK(count.load() >= 1);
  }
}

#endif  // VLINK_SUPPORT_INTRA

// NOLINTEND
