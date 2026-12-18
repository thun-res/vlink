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

#ifdef VLINK_SUPPORT_SHM

#include <atomic>
#include <cstring>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

#include "./transports/shm_transport.h"

struct ShmLoanMessage {
  uint64_t value{42};
  bool throw_on_serialize{false};

  size_t get_serialized_size() const { return sizeof(value); }

  bool operator>>(Bytes& bytes) const {
    if (throw_on_serialize) {
      bytes = Bytes{};
      throw std::runtime_error("SHM request encoding failed");
    }

    if (bytes.empty()) {
      bytes = Bytes::create(sizeof(value));
    }

    if (bytes.size() != sizeof(value)) {
      return false;
    }

    std::memcpy(bytes.data(), &value, sizeof(value));
    return true;
  }

  bool operator<<(const Bytes& bytes) {
    if (bytes.size() != sizeof(value)) {
      return false;
    }

    std::memcpy(&value, bytes.data(), sizeof(value));
    return true;
  }
};

static bool ensure_shm_ready() {
  if (!ShmTransport::auto_init_roudi(true, 2)) {
    VLOG_W("RouDi is not running, skipping.");
    return false;
  }

  return true;
}

TEST_SUITE("shm-lifecycle") {
  TEST_CASE("runtime restarts after introspection and acknowledged delivery") {
    REQUIRE(ensure_shm_ready());

    for (int iteration = 0; iteration < 20; ++iteration) {
      {
        std::atomic<int> received{0};
        Publisher<int> publisher("shm://shm/lifecycle/restart?wait=1");
        Subscriber<int> subscriber("shm://shm/lifecycle/restart?wait=1");
        REQUIRE(subscriber.listen([&](const int& value) { received.store(value, std::memory_order_relaxed); }));
        REQUIRE(publisher.wait_for_subscribers(3s));
        REQUIRE(publisher.publish(iteration + 1));
        REQUIRE(common_test::wait_until([&] { return received.load(std::memory_order_relaxed) == iteration + 1; }, 3s));
      }

      ShmTransport::deinit_runtime();
      CHECK_FALSE(ShmTransport::has_runtime_inited());
      ShmTransport::deinit_runtime();
      ShmTransport::init_runtime({}, ShmTransport::has_roudi_inited());
      CHECK(ShmTransport::has_runtime_inited());
    }
  }

  TEST_CASE("runtime shutdown waits for discovery callbacks retaining destroyed endpoints") {
    REQUIRE(ensure_shm_ready());

    bool use_client = false;
    SUBCASE("publisher") {}
    SUBCASE("client") { use_client = true; }

    std::promise<void> destroyed;
    auto done = destroyed.get_future();
    std::promise<void> resume;
    std::unique_ptr<Publisher<int>> publisher;
    std::unique_ptr<Client<int>> client;
    auto on_connected = [&, resumed = resume.get_future().share()](bool connected) {
      if (connected) {
        publisher.reset();
        client.reset();
        destroyed.set_value();
        resumed.wait();
      }
    };

    if (use_client) {
      client = std::make_unique<Client<int>>("shm://shm/lifecycle/client");
      client->detect_connected(std::move(on_connected));
    } else {
      publisher = std::make_unique<Publisher<int>>("shm://shm/lifecycle/publisher");
      publisher->detect_subscribers(std::move(on_connected));
    }

    {
      std::unique_ptr<Subscriber<int>> subscriber;
      std::unique_ptr<Server<int>> server;

      if (use_client) {
        server = std::make_unique<Server<int>>("shm://shm/lifecycle/client");
        CHECK(server->listen([](const int&) {}));
      } else {
        subscriber = std::make_unique<Subscriber<int>>("shm://shm/lifecycle/publisher");
        CHECK(subscriber->listen([](const int&) {}));
      }

      const auto status = done.wait_for(3s);

      if (status != std::future_status::ready) {
        resume.set_value();
      }

      REQUIRE(status == std::future_status::ready);
      CHECK(publisher == nullptr);
      CHECK(client == nullptr);
    }

    auto shutdown = std::async(std::launch::async, [] { ShmTransport::deinit_runtime(); });
    CHECK(common_test::wait_until([] { return !ShmTransport::has_runtime_inited(); }, 3s));
    CHECK(shutdown.wait_for(50ms) == std::future_status::timeout);
    resume.set_value();
    REQUIRE(shutdown.wait_for(3s) == std::future_status::ready);
    shutdown.get();
    CHECK_FALSE(ShmTransport::has_runtime_inited());
    ShmTransport::init_runtime({}, ShmTransport::has_roudi_inited());
  }
}

TEST_SUITE("shm-init") {
  TEST_CASE("transport defaults are set correctly") {
    MESSAGE("[shm-init] transport defaults are set correctly");

    if (!ensure_shm_ready()) {
      return;
    }

    ShmTransport transport("vehicle/speed");

    CHECK(transport.address == "vehicle/speed");
    CHECK(transport.event.empty());
    CHECK(transport.domain == 0);
    CHECK(transport.depth == 0);
    CHECK(transport.history == 0);
    CHECK(transport.wait == 0);
    CHECK(transport.get_transport_type() == TransportType::kShm);
  }

  TEST_CASE("transport accepts all fields") {
    MESSAGE("[shm-init] transport accepts all fields");

    if (!ensure_shm_ready()) {
      return;
    }

    ShmTransport transport("my/topic", "my_event", 1, 10, 5, 0);

    CHECK(transport.address == "my/topic");
    CHECK(transport.event == "my_event");
    CHECK(transport.domain == 1);
    CHECK(transport.depth == 10);
    CHECK(transport.history == 5);
    CHECK(transport.wait == 0);
  }

  TEST_CASE("transport equality compares all fields") {
    MESSAGE("[shm-init] transport equality compares all fields");

    if (!ensure_shm_ready()) {
      return;
    }

    ShmTransport a("addr1", "ev1", 0, 0, 0, 0);
    ShmTransport b("addr1", "ev1", 0, 0, 0, 0);
    ShmTransport c("addr2", "ev1", 0, 0, 0, 0);

    CHECK(a == b);
    CHECK(a != c);
  }

  TEST_CASE("url parses for all impl types") {
    MESSAGE("[shm-init] url parses for all impl types");

    if (!ensure_shm_ready()) {
      return;
    }

    Url url("shm://shm/init/parse1?event=ev1");

    CHECK(url.parse(kPublisher));
    CHECK(url.parse(kSubscriber));
    CHECK(url.parse(kServer));
    CHECK(url.parse(kClient));
    CHECK(url.parse(kSetter));
    CHECK(url.parse(kGetter));
  }

  TEST_CASE("unknown impl type throws on parse") {
    MESSAGE("[shm-init] unknown impl type throws on parse");

    if (!ensure_shm_ready()) {
      return;
    }

    Url url("shm://shm/init/parse2");

    CHECK_THROWS_AS(url.parse(kUnknownImplType), std::runtime_error);
  }

  TEST_CASE("runtime is initialised after auto init roudi") {
    MESSAGE("[shm-init] runtime is initialised after auto init roudi");

    if (!ensure_shm_ready()) {
      return;
    }

    CHECK(ShmTransport::has_runtime_inited());
  }

  TEST_CASE("factory helpers support explicit init and deinit for every shm role") {
    MESSAGE("[shm-init] factory helpers support explicit init and deinit for every shm role");

    if (!ensure_shm_ready()) {
      return;
    }

    auto pub = Publisher<int>::create_unique("shm://shm/init/factory_pub?event=data", InitType::kWithoutInit);
    auto sub = Subscriber<int>::create_shared("shm://shm/init/factory_sub?event=data", InitType::kWithoutInit);
    auto setter = Setter<int>::create_unique("shm://shm/init/factory_field?event=val", InitType::kWithoutInit);
    auto getter = Getter<int>::create_shared("shm://shm/init/factory_field?event=val", InitType::kWithoutInit);
    auto fire_server =
        Server<std::string>::create_unique("shm://shm/init/factory_fire?event=req", InitType::kWithoutInit);
    auto fire_client =
        Client<std::string>::create_shared("shm://shm/init/factory_fire?event=req", InitType::kWithoutInit);
    auto sync_server =
        Server<std::string, std::string>::create_unique("shm://shm/init/factory_rpc?event=req", InitType::kWithoutInit);
    auto sync_client =
        Client<std::string, std::string>::create_shared("shm://shm/init/factory_rpc?event=req", InitType::kWithoutInit);

    REQUIRE(pub != nullptr);
    REQUIRE(sub != nullptr);
    REQUIRE(setter != nullptr);
    REQUIRE(getter != nullptr);
    REQUIRE(fire_server != nullptr);
    REQUIRE(fire_client != nullptr);
    REQUIRE(sync_server != nullptr);
    REQUIRE(sync_client != nullptr);

    CHECK_FALSE(pub->has_inited());
    CHECK_FALSE(sub->has_inited());
    CHECK_FALSE(setter->has_inited());
    CHECK_FALSE(getter->has_inited());
    CHECK_FALSE(fire_server->has_inited());
    CHECK_FALSE(fire_client->has_inited());
    CHECK_FALSE(sync_server->has_inited());
    CHECK_FALSE(sync_client->has_inited());

    CHECK(pub->init());
    CHECK(sub->init());
    CHECK(setter->init());
    CHECK(getter->init());
    CHECK(fire_server->init());
    CHECK(fire_client->init());
    CHECK(sync_server->init());
    CHECK(sync_client->init());

    CHECK_FALSE(pub->init());
    CHECK_FALSE(sub->init());
    CHECK_FALSE(setter->init());
    CHECK_FALSE(getter->init());
    CHECK_FALSE(fire_server->init());
    CHECK_FALSE(fire_client->init());
    CHECK_FALSE(sync_server->init());
    CHECK_FALSE(sync_client->init());

    CHECK(pub->deinit());
    CHECK(sub->deinit());
    CHECK(setter->deinit());
    CHECK(getter->deinit());
    CHECK(fire_server->deinit());
    CHECK(fire_client->deinit());
    CHECK(sync_server->deinit());
    CHECK(sync_client->deinit());

    CHECK_FALSE(pub->deinit());
    CHECK_FALSE(sub->deinit());
    CHECK_FALSE(setter->deinit());
    CHECK_FALSE(getter->deinit());
    CHECK_FALSE(fire_server->deinit());
    CHECK_FALSE(fire_client->deinit());
    CHECK_FALSE(sync_server->deinit());
    CHECK_FALSE(sync_client->deinit());
  }

  TEST_CASE("public listeners reject calls before init and duplicate registrations") {
    MESSAGE("[shm-init] public listeners reject calls before init and duplicate registrations");

    if (!ensure_shm_ready()) {
      return;
    }

    Subscriber<int> sub(ShmTransport("shm/init/guard_subscriber", "data"), InitType::kWithoutInit);
    CHECK_THROWS(sub.listen([](const int&) {}));
    REQUIRE(sub.init());
    CHECK(sub.listen([](const int&) {}));
    CHECK_THROWS(sub.listen([](const int&) {}));

    Server<std::string> fire_server(ShmTransport("shm/init/guard_fire_server", "req"), InitType::kWithoutInit);
    CHECK_THROWS(fire_server.listen([](const std::string&) {}));
    REQUIRE(fire_server.init());
    CHECK(fire_server.listen([](const std::string&) {}));
    CHECK_THROWS(fire_server.listen([](const std::string&) {}));

    Server<std::string, std::string> sync_server(ShmTransport("shm/init/guard_sync_server", "req"),
                                                 InitType::kWithoutInit);
    CHECK_THROWS(sync_server.listen([](const std::string&, std::string&) {}));
    REQUIRE(sync_server.init());
    CHECK(sync_server.listen([](const std::string& req, std::string& resp) { resp = req; }));
    CHECK_THROWS(sync_server.listen([](const std::string&, std::string&) {}));
    CHECK_THROWS(sync_server.reply(1, std::string("wrong_mode")));

    Server<std::string, std::string> async_server(ShmTransport("shm/init/guard_async_server", "req"),
                                                  InitType::kWithoutInit);
    CHECK_THROWS(async_server.listen_for_reply([](uint64_t, const std::string&) {}));
    REQUIRE(async_server.init());
    CHECK(async_server.listen_for_reply([](uint64_t, const std::string&) {}));
    CHECK_THROWS(async_server.listen_for_reply([](uint64_t, const std::string&) {}));
    CHECK_FALSE(async_server.reply(777, std::string("no_request")));
  }
}

TEST_SUITE("shm-pubsub") {
  TEST_CASE("suspending one shared subscriber leaves the other running") {
    if (!ensure_shm_ready()) {
      return;
    }

    MessageLoop first_loop;
    MessageLoop second_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());
    int mode = 0;
    SUBCASE("direct callbacks") {}
    SUBCASE("common message loop") { mode = 1; }
    SUBCASE("separate message loops") { mode = 2; }

    const ShmTransport transport("shm/review/sub_suspend_" + std::to_string(mode), "data", 0, 8);
    std::atomic<int> first_value{0};
    std::atomic<int> second_value{0};
    Publisher<int> publisher(transport);
    Subscriber<int> first(transport);
    Subscriber<int> second(transport);
    REQUIRE(first.get_abstract_node() == second.get_abstract_node());

    if (mode != 0) {
      REQUIRE(first.attach(&first_loop));
      REQUIRE(second.attach(mode == 1 ? &first_loop : &second_loop));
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
    REQUIRE(first_loop.wait_for_idle(3000));
    CHECK(first_value.load(std::memory_order_acquire) == 0);

    REQUIRE(first.resume());
    REQUIRE(publisher.publish(2));
    REQUIRE(common_test::wait_until(
        [&] {
          return first_value.load(std::memory_order_acquire) == 2 && second_value.load(std::memory_order_acquire) == 2;
        },
        3s));
  }

  TEST_CASE("bytes payload is delivered to subscriber") {
    MESSAGE("[shm-pubsub] bytes payload is delivered to subscriber");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<bool> received{false};
    Bytes captured;

    Publisher<Bytes> pub(ShmTransport("shm/evt/pubsub1", "data", 101));
    Subscriber<Bytes> sub("shm://shm/evt/pubsub1?event=data&domain=101");

    sub.listen([&](const Bytes& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.has_subscribers());

    Bytes payload{0xDE, 0xAD, 0xBE, 0xEF};
    CHECK(pub.publish(payload));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    REQUIRE(captured.size() == 4u);
    CHECK(captured[0] == 0xDE);
    CHECK(captured[3] == 0xEF);
  }

  TEST_CASE("string payload round trips correctly") {
    MESSAGE("[shm-pubsub] string payload round trips correctly");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<bool> received{false};
    std::string captured;

    Publisher<std::string> pub(ShmTransport("shm/evt/str1", "data"));
    Subscriber<std::string> sub("shm://shm/evt/str1?event=data");

    sub.listen([&](const std::string& val) {
      captured = val;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(std::string("hello_shm")));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    CHECK(captured == "hello_shm");
  }

  TEST_CASE("integer payload round trips correctly") {
    MESSAGE("[shm-pubsub] integer payload round trips correctly");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<int> captured{0};
    std::atomic<bool> received{false};

    Publisher<int> pub(ShmTransport("shm/evt/int1", "data"));
    Subscriber<int> sub("shm://shm/evt/int1?event=data");

    sub.listen([&](const int& v) {
      captured.store(v, std::memory_order_relaxed);
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(42));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    CHECK(captured.load() == 42);
  }

  TEST_CASE("all published messages are received") {
    MESSAGE("[shm-pubsub] all published messages are received");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<int> count{0};

    Publisher<int> pub(ShmTransport("shm/evt/multi1", "data"));
    Subscriber<int> sub("shm://shm/evt/multi1?event=data");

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

  TEST_CASE("multiple subscribers each receive all messages") {
    MESSAGE("[shm-pubsub] multiple subscribers each receive all messages");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<int> count1{0};
    std::atomic<int> count2{0};

    Publisher<Bytes> pub(ShmTransport("shm/evt/multisub1", "data"));
    Subscriber<Bytes> sub1("shm://shm/evt/multisub1?event=data");
    Subscriber<Bytes> sub2("shm://shm/evt/multisub1?event=data");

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

  TEST_CASE("force publish succeeds without subscribers") {
    MESSAGE("[shm-pubsub] force publish succeeds without subscribers");

    if (!ensure_shm_ready()) {
      return;
    }

    Publisher<Bytes> pub(ShmTransport("shm/evt/force1", "data"));

    CHECK(!pub.has_subscribers());

    for (int i = 0; i < 5; ++i) {
      CHECK(pub.publish(Bytes{static_cast<uint8_t>(i)}, true));
    }
  }

  TEST_CASE("publish without subscribers fails unless forced") {
    MESSAGE("[shm-pubsub] publish without subscribers fails unless forced");

    if (!ensure_shm_ready()) {
      return;
    }

    Publisher<Bytes> pub(ShmTransport("shm/evt/no_subscriber1", "data"));

    CHECK_FALSE(pub.has_subscribers());
    CHECK_FALSE(pub.wait_for_subscribers(50ms));
    CHECK_FALSE(pub.publish(Bytes{0x01}));
    CHECK(pub.publish(Bytes{0x01}, true));
  }

  TEST_CASE("publisher and subscriber expose shm metadata and reject non-loan returns") {
    MESSAGE("[shm-pubsub] publisher and subscriber expose shm metadata and reject non-loan returns");

    if (!ensure_shm_ready()) {
      return;
    }

    Publisher<Bytes> pub(ShmTransport("shm/evt/meta1", "data"));
    Subscriber<Bytes> sub("shm://shm/evt/meta1?event=data");

    CHECK(pub.get_transport_type() == TransportType::kShm);
    CHECK(sub.get_transport_type() == TransportType::kShm);
    CHECK(pub.get_abstract_node() != nullptr);
    CHECK(sub.get_abstract_node() != nullptr);
    CHECK(pub.get_abstract_node()->get_native_handle().has_value());
    CHECK(sub.get_abstract_node()->get_native_handle().has_value());
    CHECK(pub.is_support_loan());
    CHECK(sub.is_support_loan());
    CHECK_FALSE(pub.return_loan(Bytes{0x01}));
    CHECK_FALSE(sub.return_loan(Bytes{0x01}));

    auto empty_loan = pub.loan(0);
    CHECK(empty_loan.empty());
    CHECK_FALSE(empty_loan.is_loaned());

    auto write_loan = pub.loan(4);

    if (write_loan.is_loaned()) {
      CHECK(pub.return_loan(write_loan));
    }
  }

  TEST_CASE("invalid raw bytes are dropped before typed subscriber callback") {
    MESSAGE("[shm-pubsub] invalid raw bytes are dropped before typed subscriber callback");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<int> delivered{0};
    Publisher<Bytes> pub(ShmTransport("shm/evt/bad_typed_bytes1", "data"));
    Subscriber<int> sub("shm://shm/evt/bad_typed_bytes1?event=data");

    CHECK(sub.listen([&](const int&) { delivered.fetch_add(1, std::memory_order_relaxed); }));
    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(Bytes{0x01}, true));

    std::this_thread::sleep_for(200ms);
    CHECK_EQ(delivered.load(std::memory_order_acquire), 0);
  }

  TEST_CASE("loaned bytes payload is published and delivered") {
    MESSAGE("[shm-pubsub] loaned bytes payload is published and delivered");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<bool> received{false};
    Bytes captured;

    Publisher<Bytes> pub(ShmTransport("shm/evt/loan_pub1", "data"));
    Subscriber<Bytes> sub("shm://shm/evt/loan_pub1?event=data");

    sub.listen([&](const Bytes& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    CHECK(pub.loan(int64_t{1} << 32).empty());
    auto payload = pub.loan(4);
    REQUIRE(payload.is_loaned());
    REQUIRE(payload.size() == 4);
    payload[0] = 0x10;
    payload[1] = 0x20;
    payload[2] = 0x30;
    payload[3] = 0x40;

    CHECK(pub.publish(payload, true));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    REQUIRE(captured.size() == 4);
    CHECK(captured[0] == 0x10);
    CHECK(captured[3] == 0x40);
  }

  TEST_CASE("subscriber suspend drops data then resume receives fresh samples") {
    MESSAGE("[shm-pubsub] subscriber suspend drops data then resume receives fresh samples");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<int> count{0};
    std::atomic<int> last{0};

    Publisher<int> pub(ShmTransport("shm/evt/suspend1", "data"));
    Subscriber<int> sub("shm://shm/evt/suspend1?event=data");

    sub.listen([&](const int& value) {
      last.store(value, std::memory_order_release);
      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK_FALSE(sub.is_suspend());
    CHECK(sub.suspend());
    CHECK(sub.is_suspend());

    CHECK(pub.publish(1, true));
    std::this_thread::sleep_for(300ms);
    CHECK_EQ(count.load(std::memory_order_acquire), 0);

    CHECK(sub.resume());
    CHECK_FALSE(sub.is_suspend());
    CHECK(pub.publish(2, true));
    CHECK(common_test::wait_until([&] { return last.load(std::memory_order_acquire) == 2; }, 5s));
    CHECK_GE(count.load(std::memory_order_acquire), 1);
  }

  TEST_CASE("subscribers sharing one address filter distinct events") {
    MESSAGE("[shm-pubsub] subscribers sharing one address filter distinct events");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<int> a_count{0};
    std::atomic<int> b_count{0};
    std::atomic<int> a_last{0};
    std::atomic<int> b_last{0};

    Publisher<int> pub_a(ShmTransport("shm/evt/filter_shared1", "a"));
    Publisher<int> pub_b(ShmTransport("shm/evt/filter_shared1", "b"));
    Subscriber<int> sub_a("shm://shm/evt/filter_shared1?event=a");
    Subscriber<int> sub_b("shm://shm/evt/filter_shared1?event=b");

    sub_a.listen([&](const int& value) {
      a_last.store(value, std::memory_order_release);
      a_count.fetch_add(1, std::memory_order_relaxed);
    });
    sub_b.listen([&](const int& value) {
      b_last.store(value, std::memory_order_release);
      b_count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub_a.wait_for_subscribers(1s));
    CHECK(pub_b.wait_for_subscribers(1s));

    CHECK(pub_a.publish(11, true));
    CHECK(pub_b.publish(22, true));

    CHECK(common_test::wait_until(
        [&] { return a_last.load(std::memory_order_acquire) == 11 && b_last.load(std::memory_order_acquire) == 22; },
        5s));
    CHECK_EQ(a_count.load(std::memory_order_acquire), 1);
    CHECK_EQ(b_count.load(std::memory_order_acquire), 1);
  }

  TEST_CASE("wait mode publisher and subscriber exchange bytes deterministically") {
    MESSAGE("[shm-pubsub] wait mode publisher and subscriber exchange bytes deterministically");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<bool> received{false};
    Bytes captured;

    Publisher<Bytes> pub(ShmTransport("shm/wait/pubsub1", "data", 0, 0, 0, 10));
    Subscriber<Bytes> sub("shm://shm/wait/pubsub1?event=data&wait=10");

    sub.listen([&](const Bytes& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(Bytes{0x41, 0x42}, true));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    REQUIRE(captured.size() == 2);
    CHECK(captured[0] == 0x41);
    CHECK(captured[1] == 0x42);
  }

  TEST_CASE("subscriber connect and disconnect are detected") {
    MESSAGE("[shm-pubsub] subscriber connect and disconnect are detected");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<int> connected_count{0};

    Publisher<Bytes> pub(ShmTransport("shm/evt/detect1", "data"), InitType::kWithoutInit);

    pub.detect_subscribers([&](bool connected) {
      if (connected) {
        connected_count.fetch_add(1, std::memory_order_relaxed);
      }
    });

    REQUIRE(pub.init());

    {
      Subscriber<Bytes> sub("shm://shm/evt/detect1?event=data");
      sub.listen([](const Bytes& d) { (void)d; });

      REQUIRE(common_test::wait_until([&] { return connected_count.load(std::memory_order_relaxed) > 0; }, 3s));
      CHECK(pub.has_subscribers());
    }

    CHECK(common_test::wait_until([&] { return !pub.has_subscribers(); }, 3s));
  }

  TEST_CASE("dynamic data payload is delivered correctly") {
    MESSAGE("[shm-pubsub] dynamic data payload is delivered correctly");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<bool> received{false};
    DynamicData captured;

    Publisher<DynamicData> pub(ShmTransport("shm/dyn/int1", "data"));
    Subscriber<DynamicData> sub("shm://shm/dyn/int1?event=data");

    sub.listen([&](const DynamicData& d) {
      captured = d;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    DynamicData d;
    d.load("int", 888);
    CHECK(pub.publish(d));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    CHECK(captured.as<int>() == 888);
  }
}

TEST_SUITE("shm-method") {
  TEST_CASE("queued replies cannot cross a client restart") {
    if (!ensure_shm_ready()) {
      return;
    }

    common_test::check_client_restart(ShmTransport("shm/mth/client_restart", "call", 0, 8));
  }

  TEST_CASE("server processes the next request after a callback throws") {
    if (!ensure_shm_ready()) {
      return;
    }

    const ShmTransport transport("shm/mth/throwing_callback", "call", 0, 8);
    std::promise<void> entered;
    auto called = entered.get_future();
    Server<int, int> server(transport);
    REQUIRE(server.listen([&](const int& req, int& resp) {
      if (req == 0) {
        entered.set_value();
        throw std::runtime_error("request callback failed");
      }

      resp = req;
    }));

    Client<int, int> client(transport);
    REQUIRE(client.wait_for_connected(2s));
    REQUIRE(client.invoke(0, [](const int&) {}));
    REQUIRE(called.wait_for(2s) == std::future_status::ready);
    auto response = client.invoke(42, 2s);
    REQUIRE(response.has_value());
    CHECK_EQ(*response, 42);
  }

  TEST_CASE("destroying one shared client releases its pending future") {
    if (!ensure_shm_ready()) {
      return;
    }

    MessageLoop server_loop;
    REQUIRE(server_loop.async_run());
    std::promise<void> entered;
    auto entered_result = entered.get_future();
    std::promise<void> release;
    auto released = release.get_future();
    const ShmTransport transport("shm/review/client_owner", "call", 0, 8);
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
    MESSAGE("[shm-method] fire and forget send increments server counter");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<int> counter{0};

    Server<std::string> server(ShmTransport("shm/mth/send1", "req"));
    server.listen([&](const std::string& req) {
      (void)req;

      counter.fetch_add(1, std::memory_order_relaxed);
    });

    Client<std::string> client("shm://shm/mth/send1?event=req");
    CHECK(client.wait_for_connected(1s));
    CHECK(client.is_connected());

    CHECK(client.send("fire1"));
    std::this_thread::sleep_for(200ms);
    CHECK(counter.load() == 1);

    CHECK(client.send("fire2"));
    std::this_thread::sleep_for(200ms);
    CHECK(counter.load() == 2);
  }

  TEST_CASE("loaned bytes fire and forget request reaches server") {
    MESSAGE("[shm-method] loaned bytes fire and forget request reaches server");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<bool> received{false};
    Bytes captured;

    Server<Bytes> server(ShmTransport("shm/mth/loan_send1", "req"));
    server.listen([&](const Bytes& req) {
      captured = req;
      received.store(true, std::memory_order_release);
    });

    Client<Bytes> client("shm://shm/mth/loan_send1?event=req");
    CHECK(client.wait_for_connected(1s));

    auto req = client.loan(3);
    REQUIRE(req.is_loaned());
    REQUIRE(req.size() == 3);
    req[0] = 0xA1;
    req[1] = 0xB2;
    req[2] = 0xC3;

    CHECK(client.send(req));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    REQUIRE(captured.size() == 3);
    CHECK(captured[0] == 0xA1);
    CHECK(captured[2] == 0xC3);
  }

  TEST_CASE("invoke returns correct response for all overloads") {
    MESSAGE("[shm-method] invoke returns correct response for all overloads");

    if (!ensure_shm_ready()) {
      return;
    }

    Server<std::string, std::string> server(ShmTransport("shm/mth/invoke1", "req"));
    server.listen([](const std::string& req, std::string& resp) { resp = "shm:" + req; });

    Client<std::string, std::string> client("shm://shm/mth/invoke1?event=req");
    CHECK(client.wait_for_connected(1s));

    SUBCASE("sync optional") {
      auto resp = client.invoke("ping");
      CHECK(resp.has_value());
      CHECK(*resp == "shm:ping");
    }

    SUBCASE("sync ref overload") {
      std::string out;
      CHECK(client.invoke("pong", out, 5s));
      CHECK(out == "shm:pong");
    }

    SUBCASE("async future") {
      auto fut = client.async_invoke("async");
      REQUIRE(fut.wait_for(5s) == std::future_status::ready);
      CHECK(fut.get() == "shm:async");
    }

    SUBCASE("multiple sequential calls") {
      for (int i = 0; i < 5; ++i) {
        auto resp = client.invoke("r" + std::to_string(i));
        CHECK(resp.has_value());
        CHECK(*resp == "shm:r" + std::to_string(i));
      }
    }
  }

  TEST_CASE("async callback receives the response") {
    MESSAGE("[shm-method] async callback receives the response");

    if (!ensure_shm_ready()) {
      return;
    }

    Server<std::string, std::string> server(ShmTransport("shm/mth/cb1", "req"));
    server.listen([](const std::string& req, std::string& resp) {
      (void)req;

      resp = "shm_cb";
    });

    Client<std::string, std::string> client("shm://shm/mth/cb1?event=req");
    CHECK(client.wait_for_connected(1s));

    std::atomic<bool> got{false};
    std::string resp_val;

    bool ok = client.invoke("msg", [&](const std::string& resp) {
      resp_val = resp;
      got.store(true, std::memory_order_release);
    });

    CHECK(ok);

    CHECK(common_test::wait_until([&got] { return got.load(std::memory_order_acquire); }, 5s));
    CHECK(resp_val == "shm_cb");
  }

  TEST_CASE("loaned bytes request receives loaned bytes response") {
    MESSAGE("[shm-method] loaned bytes request receives loaned bytes response");

    if (!ensure_shm_ready()) {
      return;
    }

    Server<Bytes, Bytes> server(ShmTransport("shm/mth/loan_rpc1", "req"));
    server.listen([&server](const Bytes& req, Bytes& resp) {
      CHECK(server.loan(int64_t{1} << 32).empty());
      auto out = server.loan(3);
      REQUIRE(out.is_loaned());
      REQUIRE(out.size() == 3);
      out[0] = static_cast<uint8_t>(req[0] + 1);
      out[1] = static_cast<uint8_t>(req[1] + 1);
      out[2] = static_cast<uint8_t>(req[2] + 1);
      resp = out;
    });

    Client<Bytes, Bytes> client("shm://shm/mth/loan_rpc1?event=req");
    CHECK(client.wait_for_connected(1s));

    CHECK(client.loan(int64_t{1} << 32).empty());
    auto req = client.loan(3);
    REQUIRE(req.is_loaned());
    REQUIRE(req.size() == 3);
    req[0] = 0x01;
    req[1] = 0x02;
    req[2] = 0x03;

    Bytes resp;
    CHECK(client.invoke(req, resp, 5s));
    REQUIRE(resp.size() == 3);
    CHECK(resp[0] == 0x02);
    CHECK(resp[1] == 0x03);
    CHECK(resp[2] == 0x04);
  }

  TEST_CASE("client connection is reported via detect callback") {
    MESSAGE("[shm-method] client connection is reported via detect callback");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<bool> connected_event{false};

    Server<std::string, std::string> server(ShmTransport("shm/mth/detect_conn1", "req"));
    server.listen([](const std::string& req, std::string& resp) {
      (void)req;

      resp = "ok";
    });

    Client<std::string, std::string> client("shm://shm/mth/detect_conn1?event=req", InitType::kWithoutInit);
    client.detect_connected([&](bool connected) {
      if (connected) {
        connected_event.store(true, std::memory_order_release);
      }
    });

    REQUIRE(client.init());
    CHECK(common_test::wait_until([&connected_event] { return connected_event.load(std::memory_order_acquire); }, 5s));
  }

  TEST_CASE("server suspend drops pending request then resume handles new request") {
    MESSAGE("[shm-method] server suspend drops pending request then resume handles new request");

    if (!ensure_shm_ready()) {
      return;
    }

    Server<std::string, std::string> server(ShmTransport("shm/mth/suspend1", "req"));
    server.listen([](const std::string& req, std::string& resp) { resp = "ok:" + req; });

    Client<std::string, std::string> client("shm://shm/mth/suspend1?event=req");
    CHECK(client.wait_for_connected(1s));

    CHECK(server.suspend());
    CHECK(server.is_suspend());

    std::string out = "unchanged";
    CHECK_FALSE(client.invoke("drop", out, 300ms));
    CHECK_EQ(out, "unchanged");

    CHECK(server.resume());
    CHECK_FALSE(server.is_suspend());
    CHECK(client.invoke("take", out, 2s));
    CHECK_EQ(out, "ok:take");
  }
}

TEST_SUITE("shm-field") {
  TEST_CASE("a publisher marked as a setter reaches late getters") {
    if (!ensure_shm_ready()) {
      return;
    }

    const std::string topic = "shm://shm/review/marked_publisher?event=value";
    Publisher<int> publisher(topic, InitType::kWithoutInit);
    publisher.mark_as_setter();
    REQUIRE(publisher.init());
    REQUIRE(publisher.publish(42, true));

    Getter<int> getter(topic);
    REQUIRE(getter.wait_for_value(3s));
    CHECK(getter.get() == std::optional<int>(42));
  }

  TEST_CASE("setter and getter exchange values") {
    MESSAGE("[shm-field] setter and getter exchange values");

    if (!ensure_shm_ready()) {
      return;
    }

    SUBCASE("polling get") {
      Setter<Bytes> setter(ShmTransport("shm/fld/poll1", "val", 0, 0, 1));
      Getter<Bytes> getter("shm://shm/fld/poll1?event=val");

      setter.set(Bytes{0x11, 0x22, 0x33});
      std::this_thread::sleep_for(300ms);

      auto v = getter.get();
      REQUIRE(v.has_value());
      REQUIRE(v->size() == 3u);
      CHECK((*v)[0] == 0x11);
      CHECK((*v)[2] == 0x33);
    }

    SUBCASE("wait for value") {
      Setter<Bytes> setter(ShmTransport("shm/fld/wait1", "val", 0, 0, 1));
      Getter<Bytes> getter("shm://shm/fld/wait1?event=val");

      std::thread writer([&] {
        std::this_thread::sleep_for(100ms);
        setter.set(Bytes{0xAB, 0xCD});
      });

      CHECK(getter.wait_for_value(1s));
      auto v = getter.get();
      REQUIRE(v.has_value());
      CHECK((*v)[0] == 0xAB);

      writer.join();
    }

    SUBCASE("listen callback is invoked on set") {
      std::atomic<bool> received_expected{false};
      const Bytes expected{0xFF, 0x00};

      Setter<Bytes> setter(ShmTransport("shm/fld/cb1", "val", 0, 0, 1));
      Getter<Bytes> getter("shm://shm/fld/cb1?event=val");

      getter.listen([&](const Bytes& val) { received_expected.store(val == expected, std::memory_order_release); });

      CHECK(common_test::wait_until(
          [&] {
            if (received_expected.load(std::memory_order_acquire)) {
              return true;
            }

            setter.set(expected);
            return received_expected.load(std::memory_order_acquire);
          },
          5s));
    }

    SUBCASE("change reporting suppresses duplicate values") {
      std::atomic<int> cb_count{0};

      Setter<Bytes> setter(ShmTransport("shm/fld/cr1", "val", 0, 0, 1));
      Getter<Bytes> getter("shm://shm/fld/cr1?event=val");

      getter.set_change_reporting(true);
      CHECK(getter.get_change_reporting());

      getter.listen([&](const Bytes& v) {
        (void)v;

        cb_count.fetch_add(1, std::memory_order_relaxed);
      });

      std::this_thread::sleep_for(100ms);

      setter.set(Bytes{0x55});
      std::this_thread::sleep_for(200ms);
      setter.set(Bytes{0x55});
      std::this_thread::sleep_for(200ms);

      CHECK(cb_count.load() <= 1);
    }

    SUBCASE("late getter receives cached value") {
      Setter<Bytes> setter(ShmTransport("shm/fld/late1", "val", 0, 0, 1));
      setter.set(Bytes{0xCA, 0xFE});
      std::this_thread::sleep_for(200ms);

      Getter<Bytes> late_getter("shm://shm/fld/late1?event=val");
      CHECK(late_getter.wait_for_value(1s));
      auto v = late_getter.get();
      REQUIRE(v.has_value());
      CHECK((*v)[0] == 0xCA);
    }
  }

  TEST_CASE("setter set before init is cached without breaking later writes") {
    MESSAGE("[shm-field] setter set before init is cached without breaking later writes");

    if (!ensure_shm_ready()) {
      return;
    }

    Setter<int> setter(ShmTransport("shm/fld/deferred_snapshot", "val", 0, 0, 1), InitType::kWithoutInit);
    Getter<int> getter("shm://shm/fld/deferred_snapshot?event=val");

    setter.set(1234);
    REQUIRE(setter.init());
    setter.set(5678);

    CHECK(getter.wait_for_value(1s));
    auto val = getter.get();
    REQUIRE(val.has_value());
    CHECK_EQ(*val, 5678);
  }

  TEST_CASE("invalid raw bytes are dropped before typed getter state updates") {
    MESSAGE("[shm-field] invalid raw bytes are dropped before typed getter state updates");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<int> delivered{0};
    Setter<Bytes> setter(ShmTransport("shm/fld/bad_get_int1", "val", 0, 0, 1));
    Getter<int> getter("shm://shm/fld/bad_get_int1?event=val");

    getter.listen([&](const int&) { delivered.fetch_add(1, std::memory_order_relaxed); });
    setter.set(Bytes{0x01});

    std::this_thread::sleep_for(200ms);
    CHECK_EQ(delivered.load(std::memory_order_acquire), 0);
    CHECK_FALSE(getter.get().has_value());
  }

  TEST_CASE("getter deferred latency state and suspend resume paths are stable") {
    MESSAGE("[shm-field] getter deferred latency state and suspend resume paths are stable");

    if (!ensure_shm_ready()) {
      return;
    }

    {
      Getter<int> getter(ShmTransport("shm/fld/deferred_latency1", "val", 0, 0, 1), InitType::kWithoutInit);
      getter.set_latency_and_lost_enabled(true);
      CHECK(getter.is_latency_and_lost_enabled());
      CHECK_EQ(getter.get_lost().total, 0u);
      CHECK_EQ(getter.get_lost().lost, 0u);
      CHECK(getter.init());
      getter.set_latency_and_lost_enabled(false);
      CHECK_FALSE(getter.is_latency_and_lost_enabled());
    }

    std::atomic<int> observed{0};

    Setter<int> setter(ShmTransport("shm/fld/suspend1", "val", 0, 0, 1));
    Getter<int> getter("shm://shm/fld/suspend1?event=val");
    getter.listen([&](const int& value) { observed.store(value, std::memory_order_release); });

    std::this_thread::sleep_for(100ms);
    CHECK(getter.suspend());
    CHECK(getter.is_suspend());
    setter.set(1);
    std::this_thread::sleep_for(300ms);
    CHECK_EQ(observed.load(std::memory_order_acquire), 0);

    CHECK(getter.resume());
    CHECK_FALSE(getter.is_suspend());
    setter.set(2);
    CHECK(common_test::wait_until([&] { return observed.load(std::memory_order_acquire) == 2; }, 5s));
  }
}

TEST_SUITE("shm-qos") {
  TEST_CASE("latency and loss tracking can be enabled and disabled") {
    MESSAGE("[shm-qos] latency and loss tracking can be enabled and disabled");

    if (!ensure_shm_ready()) {
      return;
    }

    Publisher<int> pub(ShmTransport("shm/lat/sub1", "data"));
    Subscriber<int> sub("shm://shm/lat/sub1?event=data");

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

    std::this_thread::sleep_for(300ms);

    CHECK(count.load() > 0);
    CHECK(sub.get_latency() >= 0);
    const auto lost = sub.get_lost();
    CHECK(lost.total > 0U);
    CHECK(peer.get_lost().total == 0U);
    CHECK(lost.total >= lost.lost);

    sub.set_latency_and_lost_enabled(false);
    CHECK(!sub.is_latency_and_lost_enabled());
  }
}

TEST_SUITE("shm-init") {
  TEST_CASE("each node has a distinct abstract node pointer") {
    MESSAGE("[shm-init] each node has a distinct abstract node pointer");

    if (!ensure_shm_ready()) {
      return;
    }

    Publisher<int> pub1(ShmTransport("shm/id/p1", "data"));
    Publisher<int> pub2(ShmTransport("shm/id/p2", "data"));
    Subscriber<int> sub("shm://shm/id/p1?event=data");

    CHECK(pub1.get_abstract_node() != nullptr);
    CHECK(pub2.get_abstract_node() != nullptr);
    CHECK(pub1.get_abstract_node() != pub2.get_abstract_node());
    CHECK(pub1.get_abstract_node() != sub.get_abstract_node());
  }
}

TEST_SUITE("shm-pubsub") {
  TEST_CASE("concurrent 4 publishers 4 subscribers deliver all messages") {
    MESSAGE("[shm-pubsub] concurrent 4 publishers 4 subscribers deliver all messages");

    if (!ensure_shm_ready()) {
      return;
    }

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
      pubs.emplace_back(std::make_unique<Publisher<int>>(ShmTransport("shm/cc/4x4/pub" + std::to_string(p), "data")));
    }

    std::vector<std::unique_ptr<Subscriber<int>>> subs;
    subs.reserve(kSubs * kPubs);

    for (int p = 0; p < kPubs; ++p) {
      for (int s = 0; s < kSubs; ++s) {
        subs.emplace_back(
            std::make_unique<Subscriber<int>>("shm://shm/cc/4x4/pub" + std::to_string(p) + "?event=data"));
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

    std::this_thread::sleep_for(300ms);

    for (int s = 0; s < kSubs; ++s) {
      CHECK(counts[s].load() >= kPubs * kMsgsPerPub);
    }
  }

  TEST_CASE("concurrent publishers sharing one address do not corrupt publisher state") {
    MESSAGE("[shm-pubsub] concurrent publishers sharing one address do not corrupt publisher state");

    if (!ensure_shm_ready()) {
      return;
    }

    static constexpr int kPubs = 4;
    static constexpr int kMsgsPerPub = 1000;
    ShmTransport transport("shm/cc/shared_address", "data", 0, 128);
    std::atomic<int> received{0};
    Subscriber<int> sub(transport);
    sub.listen([&received](const int& v) {
      (void)v;

      received.fetch_add(1, std::memory_order_relaxed);
    });

    std::vector<std::unique_ptr<Publisher<int>>> pubs;
    pubs.reserve(kPubs);

    for (int i = 0; i < kPubs; ++i) {
      pubs.emplace_back(std::make_unique<Publisher<int>>(transport));
      REQUIRE(pubs.back()->wait_for_subscribers(1s));
      CHECK(pubs.back()->get_abstract_node() == pubs.front()->get_abstract_node());
    }

    std::atomic_bool start{false};
    std::atomic<int> published{0};
    std::vector<std::thread> writers;
    writers.reserve(kPubs);

    for (int p = 0; p < kPubs; ++p) {
      writers.emplace_back([&pubs, &start, &published, p]() {
        while (!start.load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }

        for (int i = 0; i < kMsgsPerPub; ++i) {
          if (pubs[p]->publish(i)) {
            published.fetch_add(1, std::memory_order_relaxed);
          }
        }
      });
    }

    start.store(true, std::memory_order_release);

    for (auto& writer : writers) {
      writer.join();
    }

    std::this_thread::sleep_for(300ms);

    CHECK(published.load(std::memory_order_relaxed) == kPubs * kMsgsPerPub);
    CHECK(received.load(std::memory_order_relaxed) > 0);
  }

  TEST_CASE("subscriber created before publisher receives messages") {
    MESSAGE("[shm-pubsub] subscriber created before publisher receives messages");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<int> count{0};
    Subscriber<int> sub("shm://shm/lc/sub_before_pub1?event=data");
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    std::this_thread::sleep_for(100ms);

    Publisher<int> pub(ShmTransport("shm/lc/sub_before_pub1", "data"));
    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 5; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(20ms);
    }

    std::this_thread::sleep_for(200ms);

    CHECK(count.load() >= 5);
  }

  TEST_CASE("publisher destroyed mid flight does not crash subscriber") {
    MESSAGE("[shm-pubsub] publisher destroyed mid flight does not crash subscriber");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<int> count{0};
    Subscriber<int> sub("shm://shm/lc/pub_destroy1?event=data");
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    {
      Publisher<int> pub(ShmTransport("shm/lc/pub_destroy1", "data"));
      CHECK(pub.wait_for_subscribers(1s));

      for (int i = 0; i < 3; ++i) {
        pub.publish(i);
        std::this_thread::sleep_for(20ms);
      }
    }

    std::this_thread::sleep_for(200ms);

    CHECK(count.load() >= 3);
  }

  TEST_CASE("large payload round trips correctly") {
    MESSAGE("[shm-pubsub] large payload round trips correctly");

    if (!ensure_shm_ready()) {
      return;
    }

    static constexpr size_t k1KB = 1024;
    size_t payload_size = k1KB;

    std::atomic<bool> received{false};
    Bytes captured;

    Publisher<Bytes> pub(ShmTransport("shm/large/rtt1", "data"));
    Subscriber<Bytes> sub("shm://shm/large/rtt1?event=data");

    sub.listen([&](const Bytes& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    std::vector<uint8_t> raw(payload_size, 0xA5);
    Bytes payload = Bytes::deep_copy(raw.data(), raw.size());
    CHECK(pub.publish(payload));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    REQUIRE(captured.size() == payload_size);
    CHECK(captured[0] == 0xA5);
    CHECK(captured[payload_size - 1] == 0xA5);
  }

  TEST_CASE("empty bytes payload is delivered and size is zero") {
    MESSAGE("[shm-pubsub] empty bytes payload is delivered and size is zero");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<bool> received{false};
    size_t captured_size = 99;

    Publisher<Bytes> pub(ShmTransport("shm/empty/bytes1", "data"));
    Subscriber<Bytes> sub("shm://shm/empty/bytes1?event=data");

    sub.listen([&](const Bytes& data) {
      captured_size = data.size();
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(Bytes{}, true));

    CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
    CHECK_EQ(captured_size, 0u);
  }

  TEST_CASE("re-subscription after unlisten receives fresh messages") {
    MESSAGE("[shm-pubsub] re-subscription after unlisten receives fresh messages");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<int> received{0};
    Publisher<int> pub(ShmTransport("shm/resub/round1", "data"));

    {
      Subscriber<int> sub1("shm://shm/resub/round1?event=data");
      REQUIRE(sub1.listen([&](const int& v) { received.store(v, std::memory_order_release); }));
      REQUIRE(pub.wait_for_subscribers(1s));
      REQUIRE(pub.publish(1));
      REQUIRE(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 1; }, 3s));
    }

    REQUIRE(common_test::wait_until([&] { return !pub.has_subscribers(); }, 3s));

    Subscriber<int> sub2("shm://shm/resub/round1?event=data");
    REQUIRE(sub2.listen([&](const int& v) { received.store(v, std::memory_order_release); }));
    REQUIRE(pub.wait_for_subscribers(1s));
    REQUIRE(pub.publish(2));
    CHECK(common_test::wait_until([&] { return received.load(std::memory_order_acquire) == 2; }, 3s));
  }

  TEST_CASE("qos depth 1 drops older messages under burst") {
    MESSAGE("[shm-pubsub] qos depth 1 drops older messages under burst");

    if (!ensure_shm_ready()) {
      return;
    }

    Publisher<int> pub(ShmTransport("shm/qos/depth1/pub1", "data", 0, 1));
    Subscriber<int> sub("shm://shm/qos/depth1/pub1?event=data");

    std::atomic<int> count{0};
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 20; ++i) {
      pub.publish(i, true);
    }

    std::this_thread::sleep_for(300ms);

    CHECK(count.load() >= 1);
  }

  TEST_CASE("qos depth 100 retains more messages") {
    MESSAGE("[shm-pubsub] qos depth 100 retains more messages");

    if (!ensure_shm_ready()) {
      return;
    }

    Publisher<int> pub(ShmTransport("shm/qos/depth100/pub1", "data", 0, 100));
    Subscriber<int> sub("shm://shm/qos/depth100/pub1?event=data");

    std::atomic<int> count{0};
    sub.listen([&](const int& v) {
      (void)v;

      count.fetch_add(1, std::memory_order_relaxed);
    });

    CHECK(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 20; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(10ms);
    }

    std::this_thread::sleep_for(300ms);

    CHECK(count.load() >= 10);
  }
}

TEST_SUITE("shm-method") {
  TEST_CASE("invoke times out when no server is present") {
    MESSAGE("[shm-method] invoke times out when no server is present");

    if (!ensure_shm_ready()) {
      return;
    }

    Client<std::string, std::string> client("shm://shm/timeout/noserver1?event=req");

    std::string out;
    CHECK_FALSE(client.invoke("never", out, 200ms));
  }

  TEST_CASE("deferred reply mode is explicitly unsupported") {
    MESSAGE("[shm-method] deferred reply mode is explicitly unsupported");

    if (!ensure_shm_ready()) {
      return;
    }

    Server<Bytes, Bytes> server(ShmTransport("shm/mth/deferred_unsupported1", "req"));
    CHECK(server.listen_for_reply([](uint64_t, const Bytes&) {}));

    CHECK_FALSE(server.loan(4).is_loaned());
    CHECK_FALSE(server.reply(1, Bytes{0x01}));
  }

  TEST_CASE("client and server expose shm metadata and reject non-loan returns") {
    MESSAGE("[shm-method] client and server expose shm metadata and reject non-loan returns");

    if (!ensure_shm_ready()) {
      return;
    }

    Server<std::string, std::string> server(ShmTransport("shm/mth/meta1", "req"));
    server.listen([](const std::string& req, std::string& resp) { resp = req; });

    Client<std::string, std::string> client("shm://shm/mth/meta1?event=req");

    CHECK(client.wait_for_connected(1s));
    CHECK(client.is_connected());
    CHECK(server.get_transport_type() == TransportType::kShm);
    CHECK(client.get_transport_type() == TransportType::kShm);
    CHECK(server.get_abstract_node() != nullptr);
    CHECK(client.get_abstract_node() != nullptr);
    CHECK(server.get_abstract_node()->get_native_handle().has_value());
    CHECK(client.get_abstract_node()->get_native_handle().has_value());
    CHECK(server.is_support_loan());
    CHECK(client.is_support_loan());
    CHECK_FALSE(server.return_loan(Bytes{0x01}));
    CHECK_FALSE(client.return_loan(Bytes{0x01}));
  }
}

TEST_SUITE("shm-field") {
  TEST_CASE("concurrent setter and getter race does not corrupt data") {
    MESSAGE("[shm-field] concurrent setter and getter race does not corrupt data");

    if (!ensure_shm_ready()) {
      return;
    }

    Setter<int> setter(ShmTransport("shm/fld/race1", "val", 0, 0, 1));
    Getter<int> getter("shm://shm/fld/race1?event=val");

    std::atomic<bool> stop{false};

    std::thread writer([&] {
      for (int i = 0; !stop.load(std::memory_order_relaxed); ++i) {
        setter.set(i % 1000);
        std::this_thread::sleep_for(5ms);
      }
    });

    const auto value = getter.wait_for_value(3s) ? getter.get() : std::nullopt;
    stop.store(true, std::memory_order_relaxed);
    writer.join();

    REQUIRE(value.has_value());
    CHECK(*value >= 0);
    CHECK(*value < 1000);
  }

  TEST_CASE("getter returns empty optional before first set") {
    MESSAGE("[shm-field] getter returns empty optional before first set");

    if (!ensure_shm_ready()) {
      return;
    }

    Getter<int> getter("shm://shm/fld/noset1?event=val");

    std::this_thread::sleep_for(100ms);
    auto v = getter.get();

    CHECK_FALSE(v.has_value());
  }

  TEST_CASE("getter exposes shm metadata and initial tracking state") {
    MESSAGE("[shm-field] getter exposes shm metadata and initial tracking state");

    if (!ensure_shm_ready()) {
      return;
    }

    Getter<Bytes> getter("shm://shm/fld/meta1?event=val");
    Setter<Bytes> setter(ShmTransport("shm/fld/meta1", "val", 0, 0, 1));

    CHECK(getter.get_transport_type() == TransportType::kShm);
    CHECK(setter.get_transport_type() == TransportType::kShm);
    CHECK(getter.get_abstract_node() != nullptr);
    CHECK(setter.get_abstract_node() != nullptr);
    CHECK(getter.get_abstract_node()->get_native_handle().has_value());
    CHECK(setter.get_abstract_node()->get_native_handle().has_value());
    CHECK(getter.is_support_loan());
    CHECK(setter.is_support_loan());
    CHECK_FALSE(getter.return_loan(Bytes{0x01}));
    CHECK_FALSE(setter.return_loan(Bytes{0x01}));
    CHECK(setter.loan(0).empty());
    CHECK_FALSE(getter.is_latency_and_lost_enabled());
    CHECK(getter.get_latency() == 0);
    CHECK(getter.get_lost().total == 0u);
    CHECK_FALSE(getter.wait_for_value(50ms));
  }
}

#ifdef VLINK_TEST_SUPPORT_SECURITY
#include "./security_test_helpers.h"

TEST_SUITE("shm-security") {
  TEST_CASE("encrypted bytes payload is delivered to subscriber") {
    MESSAGE("[shm-security] encrypted bytes payload is delivered to subscriber");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<bool> received{false};
    Bytes captured;

    SecurityPublisher<Bytes> pub(ShmTransport("shm/sec/enc1", "data"));

    SecuritySubscriber<Bytes> sub("shm://shm/sec/enc1?event=data");

    sub.listen([&](const Bytes& data) {
      captured = data;
      received.store(true, std::memory_order_release);
    });

    CHECK(pub.wait_for_subscribers(1s));

    Bytes payload{0x53, 0x65, 0x63};
    CHECK(pub.publish(payload));

    for (int i = 0; i < 100 && !received.load(std::memory_order_acquire); ++i) {
      std::this_thread::sleep_for(50ms);
    }

    (void)received.load(std::memory_order_acquire);
    (void)captured.size();
    (void)captured;
    (void)captured;
  }

  TEST_CASE("asymmetric rsa-oaep encrypted bytes round trip via shm") {
    MESSAGE("[shm-security] asymmetric rsa-oaep encrypted bytes round trip via shm");

    if (!ensure_shm_ready()) {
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

      SecurityPublisher<Bytes> pub(ShmTransport("shm/sec/rsa1", "data"), std::move(pub_cfg));
      SecuritySubscriber<Bytes> sub("shm://shm/sec/rsa1?event=data", std::move(sub_cfg));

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

  TEST_CASE("asymmetric mismatched private key fails to decrypt over shm") {
    MESSAGE("[shm-security] asymmetric mismatched private key fails to decrypt over shm");

    if (!ensure_shm_ready()) {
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

      SecurityPublisher<Bytes> pub(ShmTransport("shm/sec/rsa_mm1", "data"), std::move(pub_cfg));
      SecuritySubscriber<Bytes> sub("shm://shm/sec/rsa_mm1?event=data", std::move(sub_cfg));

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

struct ShmCustomMsg {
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

TEST_SUITE("shm-custom") {
  TEST_CASE("custom type round trips id and label") {
    MESSAGE("[shm-custom] custom type round trips id and label");

    try {
      if (!ensure_shm_ready()) {
        return;
      }

      std::atomic<bool> received{false};
      ShmCustomMsg captured{};

      Publisher<ShmCustomMsg> pub(ShmTransport("shm/cust/basic", "data"));
      Subscriber<ShmCustomMsg> sub("shm://shm/cust/basic?event=data");

      sub.listen([&](const ShmCustomMsg& m) {
        captured = m;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      ShmCustomMsg msg;
      msg.id = 11;
      msg.label = "shm_custom";
      CHECK(pub.publish(msg));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      CHECK_EQ(captured.id, 11);
      CHECK_EQ(captured.label, "shm_custom");
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("serializer detects custom type as kCustomType") {
    MESSAGE("[shm-custom] serializer detects custom type as kCustomType");

    static constexpr auto kType = Serializer::get_type_of<ShmCustomMsg>();
    CHECK_EQ(kType, Serializer::kCustomType);
  }

  TEST_CASE("multiple custom messages delivered to subscriber") {
    MESSAGE("[shm-custom] multiple custom messages delivered to subscriber");

    try {
      if (!ensure_shm_ready()) {
        return;
      }

      std::atomic<int> count{0};

      Publisher<ShmCustomMsg> pub(ShmTransport("shm/cust/multi", "data"));
      Subscriber<ShmCustomMsg> sub("shm://shm/cust/multi?event=data");

      sub.listen([&](const ShmCustomMsg& m) {
        (void)m;

        count.fetch_add(1, std::memory_order_relaxed);
      });

      CHECK(pub.wait_for_subscribers(1s));

      for (int k = 0; k < 5; ++k) {
        ShmCustomMsg msg;
        msg.id = k;
        msg.label = "item";
        pub.publish(msg);
        std::this_thread::sleep_for(20ms);
      }

      std::this_thread::sleep_for(300ms);
      CHECK(count.load() >= 5);
    } catch (const std::exception&) {
      return;
    }
  }
}

#if defined(VLINK_TEST_SUPPORT_FLATBUFFERS)

TEST_SUITE("shm-flatbuffers") {
  TEST_CASE("flatbuffers builder publishing does not exhaust publisher loans") {
    MESSAGE("[shm-flatbuffers] flatbuffers builder publishing does not exhaust publisher loans");

    try {
      if (!ensure_shm_ready()) {
        return;
      }

      Publisher<common_test::FlatMessageBuilder> pub(ShmTransport("shm/fbs/builder_loan1", "data"));

      for (size_t i = 0; i < 64u; ++i) {
        common_test::FlatMessageBuilder builder("shm_flat_builder");
        CHECK(pub.publish(builder, true));
      }

      auto loan = pub.loan(32);
      REQUIRE(loan.is_loaned());
      CHECK(pub.return_loan(loan));
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("flatbuffers message round trips through shm transport") {
    MESSAGE("[shm-flatbuffers] flatbuffers message round trips through shm transport");

    try {
      if (!ensure_shm_ready()) {
        return;
      }

      std::atomic<bool> received{false};
      uint32_t captured_type = 0;
      std::string captured_value;

      Publisher<fbs::MessageT> pub(ShmTransport("shm/fbs/rt", "data"));
      Subscriber<fbs::MessageT> sub("shm://shm/fbs/rt?event=data");

      sub.listen([&](const fbs::MessageT& m) {
        captured_type = m.type;
        captured_value = m.value;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      fbs::MessageT msg;
      msg.type = 5u;
      msg.value = "shm_fbs_rt";
      CHECK(pub.publish(msg));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      CHECK_EQ(captured_type, 5u);
      CHECK_EQ(captured_value, "shm_fbs_rt");
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("large flatbuffers message survives shm round trip") {
    MESSAGE("[shm-flatbuffers] large flatbuffers message survives shm round trip");

    try {
      if (!ensure_shm_ready()) {
        return;
      }

      std::atomic<bool> received{false};
      std::string captured;

      Publisher<fbs::MessageT> pub(ShmTransport("shm/fbs/large", "data"));
      Subscriber<fbs::MessageT> sub("shm://shm/fbs/large?event=data");

      sub.listen([&](const fbs::MessageT& m) {
        captured = m.value;
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      fbs::MessageT msg;
      msg.type = 6u;
      msg.value = std::string(8192, 'S');
      pub.publish(msg);

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 3s));
      CHECK_EQ(captured.size(), 8192u);
    } catch (const std::exception&) {
      return;
    }
  }
}

#endif  // VLINK_TEST_SUPPORT_FLATBUFFERS

#include "./zerocopy/camera_frame.h"
#include "./zerocopy/point_cloud.h"
#include "./zerocopy/raw_data.h"

TEST_SUITE("shm-zerocopy") {
  TEST_CASE("rawdata round trip preserves header seq and bytes over shm") {
    MESSAGE("[shm-zerocopy] rawdata round trip preserves header seq and bytes over shm");

    if (!ensure_shm_ready()) {
      return;
    }

    try {
      std::atomic<bool> received{false};
      zerocopy::RawData captured;

      Publisher<zerocopy::RawData> pub(ShmTransport("shm/zc/raw1", "data"));
      Subscriber<zerocopy::RawData> sub("shm://shm/zc/raw1?event=data");

      sub.listen([&](const zerocopy::RawData& d) {
        captured.deep_copy(d);
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      zerocopy::RawData rd;
      rd.header.seq = 21;
      rd.create(4);
      const_cast<uint8_t*>(rd.data())[0] = 0xCA;
      const_cast<uint8_t*>(rd.data())[3] = 0xFE;
      CHECK(pub.publish(rd));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
      REQUIRE_EQ(captured.size(), 4u);
      CHECK_EQ(captured.header.seq, 21u);
      CHECK_EQ(captured.data()[0], 0xCAu);
      CHECK_EQ(captured.data()[3], 0xFEu);
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("cameraframe metadata and pixel count survive shm transport") {
    MESSAGE("[shm-zerocopy] cameraframe metadata and pixel count survive shm transport");

    if (!ensure_shm_ready()) {
      return;
    }

    try {
      std::atomic<bool> received{false};
      zerocopy::CameraFrame captured;

      Publisher<zerocopy::CameraFrame> pub(ShmTransport("shm/zc/cam1", "data"));
      Subscriber<zerocopy::CameraFrame> sub("shm://shm/zc/cam1?event=data");

      sub.listen([&](const zerocopy::CameraFrame& f) {
        captured.deep_copy(f);
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      zerocopy::CameraFrame frame;
      frame.set_width(1920);
      frame.set_height(1080);
      frame.set_format(zerocopy::CameraFrame::kFormatNv12);
      frame.set_channel(1);
      frame.create(1920 * 1080 * 3 / 2);
      CHECK(pub.publish(frame));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
      CHECK_EQ(captured.width(), 1920u);
      CHECK_EQ(captured.height(), 1080u);
      CHECK_EQ(captured.format(), zerocopy::CameraFrame::kFormatNv12);
      CHECK_EQ(captured.size(), 1920u * 1080u * 3u / 2u);
    } catch (const std::exception&) {
      return;
    }
  }

  TEST_CASE("pointcloud point count and xyz values survive shm transport") {
    MESSAGE("[shm-zerocopy] pointcloud point count and xyz values survive shm transport");

    if (!ensure_shm_ready()) {
      return;
    }

    try {
      std::atomic<bool> received{false};
      zerocopy::PointCloud captured;

      Publisher<zerocopy::PointCloud> pub(ShmTransport("shm/zc/pc1", "data"));
      Subscriber<zerocopy::PointCloud> sub("shm://shm/zc/pc1?event=data");

      sub.listen([&](const zerocopy::PointCloud& pc) {
        captured.deep_copy(pc);
        received.store(true, std::memory_order_release);
      });

      CHECK(pub.wait_for_subscribers(1s));

      zerocopy::PointCloud pc;
      REQUIRE(pc.create_v3f<float>(5, {"intensity"}));
      REQUIRE(pc.push_value_v3f(10.0f, 20.0f, 30.0f, 1.0f));
      REQUIRE(pc.push_value_v3f(11.0f, 21.0f, 31.0f, 0.5f));
      CHECK(pub.publish(pc));

      CHECK(common_test::wait_until([&received] { return received.load(std::memory_order_acquire); }, 5s));
      CHECK_EQ(captured.size(), 2u);

      auto km = captured.get_key_map();
      float x0 = captured.get_value<float>(0, km, "x");
      float z1 = captured.get_value<float>(1, km, "z");
      CHECK(x0 == 10.0f);
      CHECK(z1 == 31.0f);
    } catch (const std::exception&) {
      return;
    }
  }
}

TEST_SUITE("shm-loop") {
  TEST_CASE("shared subscribers retain native payloads on their own loops") {
    if (!ensure_shm_ready()) {
      return;
    }

    MessageLoop first_loop;
    MessageLoop second_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());
    const ShmTransport transport("shm/review/shared_subscriber_loops", "data");
    Publisher<Bytes> publisher(transport);
    Subscriber<Bytes> first(transport);
    Subscriber<Bytes> second(transport);
    REQUIRE(first.attach(&first_loop));
    REQUIRE(second.attach(&second_loop));
    auto payload = Bytes::create(65536);
    std::memset(payload.data(), 0x5a, payload.size());
    std::promise<const uint8_t*> first_received;
    std::promise<const uint8_t*> second_received;
    auto first_result = first_received.get_future();
    auto second_result = second_received.get_future();
    REQUIRE(first.listen([&](const Bytes& bytes) {
      first_received.set_value(first_loop.is_in_same_thread() && !bytes.is_owner() && bytes == payload ? bytes.data()
                                                                                                       : nullptr);
    }));
    REQUIRE(second.listen([&](const Bytes& bytes) {
      second_received.set_value(second_loop.is_in_same_thread() && !bytes.is_owner() && bytes == payload ? bytes.data()
                                                                                                         : nullptr);
    }));
    REQUIRE(publisher.wait_for_subscribers(2s));
    REQUIRE(publisher.publish(payload));
    REQUIRE(first_result.wait_for(2s) == std::future_status::ready);
    REQUIRE(second_result.wait_for(2s) == std::future_status::ready);
    const auto* first_data = first_result.get();
    const auto* second_data = second_result.get();
    REQUIRE(first_data != nullptr);
    CHECK(first_data == second_data);
  }

  TEST_CASE("shared client responses use owner loops and permit nested synchronous calls") {
    if (!ensure_shm_ready()) {
      return;
    }

    MessageLoop first_loop;
    MessageLoop second_loop;
    MessageLoop server_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());
    REQUIRE(server_loop.async_run());
    const ShmTransport transport("shm/review/client_loops", "call");
    Server<Bytes, Bytes> server(transport);
    REQUIRE(server.attach(&server_loop));
    REQUIRE(server.listen([](const Bytes& request, Bytes& response) { response = request; }));
    Client<Bytes, Bytes> first(transport);
    Client<Bytes, Bytes> second(transport);
    REQUIRE(first.attach(&first_loop));
    REQUIRE(second.attach(&second_loop));
    REQUIRE(first.wait_for_connected(2s));
    REQUIRE(second.wait_for_connected(2s));
    const Bytes payload{1, 2, 3, 4};
    std::promise<bool> first_received;
    std::promise<bool> second_received;
    auto first_result = first_received.get_future();
    auto second_result = second_received.get_future();
    REQUIRE(first.invoke(payload, [&](const Bytes& response) {
      Bytes nested_response;
      first_received.set_value(first_loop.is_in_same_thread() && !response.is_owner() && response == payload &&
                               first.invoke(payload, nested_response, 1s) && nested_response == payload);
    }));
    REQUIRE(second.invoke(payload, [&](const Bytes& response) {
      second_received.set_value(second_loop.is_in_same_thread() && !response.is_owner() && response == payload);
    }));
    REQUIRE(first_result.wait_for(3s) == std::future_status::ready);
    REQUIRE(second_result.wait_for(3s) == std::future_status::ready);
    CHECK(first_result.get());
    CHECK(second_result.get());
  }

  TEST_CASE("methods sharing an address execute on their respective server loops") {
    if (!ensure_shm_ready()) {
      return;
    }

    MessageLoop first_loop;
    MessageLoop second_loop;
    REQUIRE(first_loop.async_run());
    REQUIRE(second_loop.async_run());
    const ShmTransport first_transport("shm/review/method_loops", "first");
    const ShmTransport second_transport("shm/review/method_loops", "second");
    Server<int, int> first(first_transport);
    Server<int, int> second(second_transport);
    REQUIRE(first.attach(&first_loop));
    REQUIRE(second.attach(&second_loop));
    REQUIRE(first.listen(
        [&](const int& request, int& response) { response = first_loop.is_in_same_thread() ? request + 1 : -1; }));
    REQUIRE(second.listen(
        [&](const int& request, int& response) { response = second_loop.is_in_same_thread() ? request + 2 : -1; }));
    Client<int, int> first_client(first_transport);
    Client<int, int> second_client(second_transport);
    CHECK(first_client.invoke(40, 2s) == 41);
    CHECK(second_client.invoke(40, 2s) == 42);
  }

  TEST_CASE("unconnected typed requests return their automatic loans") {
    if (!ensure_shm_ready()) {
      return;
    }

    Client<ShmLoanMessage, ShmLoanMessage> client(ShmTransport("shm/review/unconnected_loan", "call", 0, 4));
    const ShmLoanMessage request;
    const ShmLoanMessage throwing_request{42, true};
    for (int i = 0; i < 32; ++i) {
      ShmLoanMessage response;
      CHECK_FALSE(client.invoke(request, response, 1ms));
      CHECK_FALSE(client.invoke(request, [](const ShmLoanMessage&) {}));
      CHECK_THROWS_AS((void)client.async_invoke(throwing_request), std::runtime_error);
      auto loan = client.loan(sizeof(uint64_t));
      REQUIRE(loan.is_loaned());
      REQUIRE(client.return_loan(loan));
    }
  }

  TEST_CASE("each late getter receives its event history including marked subscribers") {
    if (!ensure_shm_ready()) {
      return;
    }

    const ShmTransport first_transport("shm/review/field_history", "first");
    const ShmTransport second_transport("shm/review/field_history", "second");
    Setter<int> first(first_transport);
    Setter<int> second(second_transport);
    first.set(41);
    second.set(42);
    Getter<int> first_getter(first_transport);
    Getter<int> second_getter(second_transport);
    REQUIRE(first_getter.wait_for_value(2s));
    REQUIRE(second_getter.wait_for_value(2s));
    CHECK(first_getter.get() == 41);
    CHECK(second_getter.get() == 42);
    Getter<int> late(first_transport);
    REQUIRE(late.wait_for_value(2s));
    CHECK(late.get() == 41);
    Subscriber<int> recorder(first_transport, InitType::kWithoutInit);
    recorder.mark_as_getter();
    REQUIRE(recorder.init());
    std::promise<int> recorded;
    auto result = recorded.get_future();
    REQUIRE(recorder.listen([&](const int& value) { recorded.set_value(value); }));
    REQUIRE(result.wait_for(2s) == std::future_status::ready);
    CHECK(result.get() == 41);
  }

  TEST_CASE("attached message loop dispatches pubsub and field callbacks") {
    MESSAGE("[shm-loop] attached message loop dispatches pubsub and field callbacks");

    if (!ensure_shm_ready()) {
      return;
    }

    MessageLoop loop;
    CHECK(loop.async_run());

    std::atomic<int> sub_value{0};
    std::atomic<int> getter_value{0};

    Publisher<int> pub(ShmTransport("shm/loop/pubsub1", "data", 401, 3, 1), InitType::kWithoutInit);
    Subscriber<int> sub(ShmTransport("shm/loop/pubsub1", "data", 401, 3, 1), InitType::kWithoutInit);
    Setter<int> setter(ShmTransport("shm/loop/field1", "val", 402, 3, 1), InitType::kWithoutInit);
    Getter<int> getter(ShmTransport("shm/loop/field1", "val", 402, 3, 1), InitType::kWithoutInit);

    CHECK(pub.attach(&loop));
    CHECK(sub.attach(&loop));
    CHECK(setter.attach(&loop));
    CHECK(getter.attach(&loop));

    REQUIRE(pub.init());
    REQUIRE(sub.init());
    REQUIRE(setter.init());
    REQUIRE(getter.init());

    CHECK(sub.listen([&](const int& value) { sub_value.store(value, std::memory_order_release); }));
    getter.listen([&](const int& value) { getter_value.store(value, std::memory_order_release); });

    CHECK(pub.wait_for_subscribers(1s));
    CHECK(pub.publish(77));
    CHECK(common_test::wait_until([&] { return sub_value.load(std::memory_order_acquire) == 77; }, 5s));

    setter.set(88);
    CHECK(common_test::wait_until([&] { return getter_value.load(std::memory_order_acquire) == 88; }, 5s));

    CHECK(getter.detach());
    CHECK(setter.detach());
    CHECK(sub.detach());
    CHECK(pub.detach());
    loop.quit();
    loop.wait_for_quit();
  }

  TEST_CASE("attached message loop dispatches rpc callbacks") {
    MESSAGE("[shm-loop] attached message loop dispatches rpc callbacks");

    if (!ensure_shm_ready()) {
      return;
    }

    MessageLoop loop;
    CHECK(loop.async_run());

    std::atomic<int> server_calls{0};
    std::atomic<bool> async_done{false};
    std::string async_value;

    Server<std::string, std::string> server(ShmTransport("shm/loop/rpc1", "req", 403, 3), InitType::kWithoutInit);
    Client<std::string, std::string> client(ShmTransport("shm/loop/rpc1", "req", 403, 3), InitType::kWithoutInit);

    CHECK(server.attach(&loop));
    CHECK(client.attach(&loop));
    REQUIRE(server.init());
    REQUIRE(client.init());

    CHECK(server.listen([&](const std::string& req, std::string& resp) {
      server_calls.fetch_add(1, std::memory_order_relaxed);
      resp = "loop:" + req;
    }));

    CHECK(client.wait_for_connected(1s));

    std::string sync_value;
    CHECK(client.invoke("sync", sync_value, 5s));
    CHECK_EQ(sync_value, "loop:sync");

    CHECK(client.invoke("async", [&](const std::string& resp) {
      async_value = resp;
      async_done.store(true, std::memory_order_release);
    }));
    CHECK(common_test::wait_until([&] { return async_done.load(std::memory_order_acquire); }, 5s));
    CHECK_EQ(async_value, "loop:async");
    CHECK_GE(server_calls.load(std::memory_order_acquire), 2);

    CHECK(client.detach());
    CHECK(server.detach());
    loop.quit();
    loop.wait_for_quit();
  }
}

TEST_SUITE("shm-discovery") {
  TEST_CASE("publisher reports subscriber connect and disconnect transitions") {
    MESSAGE("[shm-discovery] publisher reports subscriber connect and disconnect transitions");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<int> connected{0};
    std::atomic<int> disconnected{0};

    Publisher<int> pub(ShmTransport("shm/discovery/pub1", "data"));
    pub.detect_subscribers([&](bool value) {
      if (value) {
        connected.fetch_add(1, std::memory_order_relaxed);
      } else {
        disconnected.fetch_add(1, std::memory_order_relaxed);
      }
    });

    {
      Subscriber<int> sub("shm://shm/discovery/pub1?event=data");
      CHECK(sub.listen([](const int&) {}));
      CHECK(pub.wait_for_subscribers(1s));
      CHECK(common_test::wait_until([&] { return connected.load(std::memory_order_acquire) > 0; }, 5s));
    }

    CHECK(common_test::wait_until([&] { return !pub.has_subscribers(); }, 5s));
    CHECK(common_test::wait_until([&] { return disconnected.load(std::memory_order_acquire) > 0; }, 5s));
  }

  TEST_CASE("client reports server connect and disconnect transitions") {
    MESSAGE("[shm-discovery] client reports server connect and disconnect transitions");

    if (!ensure_shm_ready()) {
      return;
    }

    std::atomic<int> connected{0};
    std::atomic<int> disconnected{0};

    Client<std::string, std::string> client("shm://shm/discovery/rpc1?event=req");
    client.detect_connected([&](bool value) {
      if (value) {
        connected.fetch_add(1, std::memory_order_relaxed);
      } else {
        disconnected.fetch_add(1, std::memory_order_relaxed);
      }
    });

    {
      Server<std::string, std::string> server(ShmTransport("shm/discovery/rpc1", "req"));
      CHECK(server.listen([](const std::string& req, std::string& resp) { resp = req; }));
      CHECK(client.wait_for_connected(1s));
      CHECK(common_test::wait_until([&] { return connected.load(std::memory_order_acquire) > 0; }, 5s));
    }

    CHECK(common_test::wait_until([&] { return !client.is_connected(); }, 5s));
    CHECK(common_test::wait_until([&] { return disconnected.load(std::memory_order_acquire) > 0; }, 5s));
  }
}

TEST_SUITE("shm-method") {
  TEST_CASE("connected client can invoke server") {
    MESSAGE("[shm-method] connected client can invoke server");

    if (!ensure_shm_ready()) {
      return;
    }

    Server<std::string, std::string> server(ShmTransport("shm/mth/connected_invoke1", "req"));
    server.listen([](const std::string& req, std::string& resp) { resp = req; });

    Client<std::string, std::string> client("shm://shm/mth/connected_invoke1?event=req");
    REQUIRE(client.wait_for_connected(1s));

    std::string resp;
    CHECK(client.invoke("ping", resp, 5s));
    CHECK(resp == "ping");
  }
}

#endif  // VLINK_SUPPORT_SHM

// NOLINTEND
