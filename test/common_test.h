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

#pragma once

// NOLINTBEGIN

#ifndef DOCTEST_CONFIG_USE_STD_HEADERS
#define DOCTEST_CONFIG_USE_STD_HEADERS
#endif

#include <doctest/doctest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "./extension/dynamic_data.h"
#include "./extension/qos_profile.h"
#include "./extension/status_detail.h"
#include "./vlink.h"

#ifdef VLINK_TEST_SUPPORT_PROTOBUF

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcpp"
#endif

#if defined(__ANDROID__) && __has_include("test/idl/test.pb.h")
#include "test/idl/test.pb.h"
#else
#include "test.pb.h"
#endif

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

#endif

#ifdef VLINK_TEST_SUPPORT_FLATBUFFERS
#if __has_include("test.fbs.hpp")
#include "test.fbs.hpp"
#else
#include "test_generated.h"
#endif
#endif

using namespace std::chrono_literals;
using namespace vlink;

namespace common_test {

#ifdef VLINK_TEST_SUPPORT_SQLITE
inline constexpr const char* kBagSuffixes[] = {".vdb", ".vcap"};
inline constexpr const char* kSplitBagSuffixes[] = {".vdbx", ".vcapx"};
#else
inline constexpr const char* kBagSuffixes[] = {".vcap"};
inline constexpr const char* kSplitBagSuffixes[] = {".vcapx"};
#endif

#ifdef VLINK_TEST_SUPPORT_FLATBUFFERS

struct FlatMessageBuilder {
  using Table = fbs::Message;

  explicit FlatMessageBuilder(const char* value) {
    auto str = fbb_.CreateString(value);
    root_ = fbs::CreateMessage(fbb_, 7, str);
  }

  flatbuffers::Offset<Table> Finish() { return root_; }

  flatbuffers::FlatBufferBuilder fbb_;
  flatbuffers::Offset<Table> root_;
};

#endif

template <typename PredicateT>
bool wait_until(PredicateT&& predicate, std::chrono::milliseconds timeout = std::chrono::milliseconds(1000)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;

  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  return predicate();
}

template <typename NodeT>
void check_node_lifecycle(const NodeT& node) {
  REQUIRE(node != nullptr);
  CHECK_FALSE(node->has_inited());
  CHECK(node->init());
  CHECK_FALSE(node->init());
  CHECK(node->deinit());
  CHECK_FALSE(node->deinit());
}

template <typename NodeT>
void check_deferred_latency(NodeT& node) {
  CHECK_FALSE(node.is_latency_and_lost_enabled());
  CHECK_EQ(node.get_latency(), 0);
  CHECK_EQ(node.get_lost().total, 0u);
  CHECK_EQ(node.get_lost().lost, 0u);

  node.set_latency_and_lost_enabled(true);
  CHECK(node.is_latency_and_lost_enabled());
  CHECK_EQ(node.get_latency(), 0);
  CHECK_EQ(node.get_lost().total, 0u);
  CHECK_EQ(node.get_lost().lost, 0u);

  node.set_latency_and_lost_enabled(false);
  CHECK_FALSE(node.is_latency_and_lost_enabled());
}

template <typename TransportT>
void check_publisher_lifetime(const TransportT& transport, const std::string& url, std::chrono::milliseconds interval,
                              std::chrono::milliseconds timeout) {
  std::atomic<int> received{0};
  Subscriber<int> sub(url);
  REQUIRE(sub.listen([&](const int&) { ++received; }));

  {
    Publisher<int> pub(transport);
    REQUIRE(pub.wait_for_subscribers(1s));

    for (int i = 0; i < 5; ++i) {
      pub.publish(i);
      std::this_thread::sleep_for(interval);
    }
  }

  CHECK(wait_until([&] { return received.load() >= 5; }, timeout));
}

template <typename FactoryT>
void check_concurrent_publishers(const FactoryT& make_transport, const std::string& prefix,
                                 std::chrono::milliseconds interval, std::chrono::milliseconds timeout) {
  static constexpr int kPublishers = 4;
  static constexpr int kSubscribers = 4;
  static constexpr int kMessages = 10;
  std::array<std::atomic<int>, kSubscribers> counts{{0, 0, 0, 0}};
  std::vector<std::unique_ptr<Publisher<int>>> pubs;
  std::vector<std::unique_ptr<Subscriber<int>>> subs;

  pubs.reserve(kPublishers);
  subs.reserve(kPublishers * kSubscribers);

  for (int i = 0; i < kPublishers; ++i) {
    pubs.push_back(std::make_unique<Publisher<int>>(make_transport(i)));
  }

  for (int i = 0; i < kPublishers; ++i) {
    const auto url = prefix + std::to_string(i) + "?event=data";
    for (auto& count : counts) {
      subs.push_back(std::make_unique<Subscriber<int>>(url));
      REQUIRE(subs.back()->listen([&count](const int&) { ++count; }));
    }
  }

  for (const auto& pub : pubs) {
    REQUIRE(pub->wait_for_subscribers(1s));
  }

  std::vector<std::thread> writers;
  writers.reserve(kPublishers);

  for (const auto& pub : pubs) {
    writers.emplace_back([&pub, interval]() {
      for (int i = 0; i < kMessages; ++i) {
        pub->publish(i);
        std::this_thread::sleep_for(interval);
      }
    });
  }

  for (auto& writer : writers) {
    writer.join();
  }

  for (const auto& count : counts) {
    CHECK(wait_until([&] { return count.load() >= kPublishers * kMessages; }, timeout));
  }
}

template <typename TransportT, typename MessageT>
void check_delivery(const TransportT& transport, const std::string& url, const MessageT& payload,
                    std::chrono::milliseconds timeout, bool force = false) {
  CAPTURE(url);
  std::atomic<bool> received{false};
  Publisher<MessageT> pub(transport);
  Subscriber<MessageT> sub(url);
  REQUIRE(sub.listen([&](const MessageT& value) {
    CHECK(value == payload);
    received.store(true, std::memory_order_release);
  }));

  REQUIRE(pub.wait_for_subscribers(timeout));
  CHECK(pub.has_subscribers());
  REQUIRE(pub.publish(payload, force));
  CHECK(wait_until([&] { return received.load(std::memory_order_acquire); }, timeout));
}

template <typename TransportT>
void check_fanout(const TransportT& transport, const std::string& url, std::chrono::milliseconds timeout,
                  std::chrono::milliseconds interval = 30ms) {
  std::atomic<int> first{0};
  std::atomic<int> second{0};
  Publisher<Bytes> pub(transport);
  Subscriber<Bytes> sub1(url);
  Subscriber<Bytes> sub2(url);
  REQUIRE(sub1.listen([&](const Bytes&) { ++first; }));
  REQUIRE(sub2.listen([&](const Bytes&) { ++second; }));
  REQUIRE(pub.wait_for_subscribers(timeout));

  for (int i = 0; i < 3; ++i) {
    pub.publish(Bytes{static_cast<uint8_t>(i)});
    std::this_thread::sleep_for(interval);
  }

  CHECK(wait_until([&] { return first.load() >= 3 && second.load() >= 3; }, timeout));
}

template <typename TransportT>
void check_fire_and_forget(const TransportT& transport, const std::string& url, std::chrono::milliseconds timeout) {
  std::atomic<int> received{0};
  Server<std::string> server(transport);
  REQUIRE(server.listen([&](const std::string&) { ++received; }));
  Client<std::string> client(url);
  REQUIRE(client.wait_for_connected(timeout));

  for (int i = 1; i <= 2; ++i) {
    REQUIRE(client.send("fire" + std::to_string(i)));
    REQUIRE(wait_until([&] { return received.load() == i; }, timeout));
  }
}

inline void check_marked_publisher(const std::string& topic) {
  Publisher<int> publisher(topic, InitType::kWithoutInit);
  publisher.mark_as_setter();
  REQUIRE(publisher.init());
  REQUIRE(publisher.publish(42, true));

  Getter<int> getter(topic);
  REQUIRE(getter.wait_for_value(3s));
  CHECK(getter.get() == std::optional<int>(42));
}

inline void check_marked_subscriber(const std::string& topic) {
  std::atomic<int> received{0};
  Subscriber<int> subscriber(topic, InitType::kWithoutInit);
  auto listen = [&](const int& value) { received.store(value, std::memory_order_release); };

  SUBCASE("mark before init receives a cached field value") {
    Setter<int> setter(topic);
    setter.set(42);
    subscriber.mark_as_getter();
    REQUIRE(subscriber.init());
    REQUIRE(subscriber.listen(listen));
    CHECK(wait_until([&] { return received.load(std::memory_order_acquire) == 42; }, 3s));
  }

  SUBCASE("mark after init preserves event reception even before listen") {
    Publisher<int> publisher(topic);
    REQUIRE(subscriber.init());
    subscriber.mark_as_getter();
    CHECK_FALSE(subscriber.init());
    REQUIRE(subscriber.listen(listen));
    REQUIRE(publisher.wait_for_subscribers(3s));
    REQUIRE(publisher.publish(43));
    CHECK(wait_until([&] { return received.load(std::memory_order_acquire) == 43; }, 3s));
  }
}

template <typename TransportT>
void check_server_restart(const TransportT& transport) {
  MessageLoop loop;
  int handled = 0;
  Server<int, int> server(transport);
  Client<int, int> client(transport);
  auto handler = [&handled](const int& request, int& response) {
    handled += request;
    response = request;
  };
  REQUIRE(server.attach(&loop));
  REQUIRE(server.listen(handler));
  REQUIRE(client.wait_for_connected(3s));
  REQUIRE(client.invoke(1, [](const int&) {}));
  REQUIRE(wait_until([&loop] { return loop.get_task_count() != 0U; }, 3s));

  REQUIRE(server.deinit());
  REQUIRE(server.init());
  if (!server.get_message_loop()) {
    REQUIRE(server.attach(&loop));
  }
  REQUIRE(server.listen(handler));
  REQUIRE(loop.spin_once(false));
  CHECK_EQ(handled, 0);

  REQUIRE(client.wait_for_connected(3s));
  REQUIRE(client.invoke(2, [](const int&) {}));
  REQUIRE(wait_until([&loop] { return loop.get_task_count() != 0U; }, 3s));
  REQUIRE(loop.spin_once(false));
  CHECK_EQ(handled, 2);
}

template <typename TransportT>
void check_publisher_loan_sequence(const TransportT& transport) {
  std::atomic<int> received{0};
  Publisher<Bytes> publisher(transport);
  Subscriber<Bytes> subscriber(transport);
  subscriber.set_latency_and_lost_enabled(true);
  REQUIRE(subscriber.listen([&received](const Bytes& bytes) {
    received.store(bytes.size() == 1U ? bytes[0] : -1, std::memory_order_release);
  }));
  REQUIRE(publisher.wait_for_subscribers(3s));
  REQUIRE(publisher.publish(Bytes{1}));
  REQUIRE(wait_until([&received] { return received.load(std::memory_order_acquire) == 1; }, 3s));

  auto unused = publisher.loan(1);
  REQUIRE(unused.is_loaned());
  REQUIRE(publisher.return_loan(unused));
  auto pending = publisher.loan(1);
  REQUIRE(pending.is_loaned());
  pending[0] = 3;
  REQUIRE(publisher.publish(Bytes{2}));
  REQUIRE(wait_until([&received] { return received.load(std::memory_order_acquire) == 2; }, 3s));
  REQUIRE(publisher.publish(pending));
  REQUIRE(wait_until([&received] { return received.load(std::memory_order_acquire) == 3; }, 3s));
  const auto lost = subscriber.get_lost();
  CHECK_EQ(lost.total, 3U);
  CHECK_EQ(lost.lost, 0U);
}

template <typename TransportT>
void check_client_restart(const TransportT& transport) {
  MessageLoop loop;
  int received = 0;
  Server<int, int> server(transport);
  Client<int, int> client(transport);
  REQUIRE(server.listen([](const int& request, int& response) { response = request; }));
  REQUIRE(client.attach(&loop));
  REQUIRE(client.wait_for_connected(3s));
  REQUIRE(client.invoke(1, [&](const int& value) { received += value; }));
  REQUIRE(wait_until([&]() { return loop.get_task_count() != 0U; }, 3s));

  REQUIRE(client.deinit());
  REQUIRE(client.init());
  REQUIRE(client.attach(&loop));
  REQUIRE(loop.spin_once(false));
  CHECK_EQ(received, 0);

  REQUIRE(client.wait_for_connected(3s));
  REQUIRE(client.invoke(2, [&](const int& value) { received += value; }));
  REQUIRE(wait_until([&]() { return loop.get_task_count() != 0U; }, 3s));
  REQUIRE(loop.spin_once(false));
  CHECK_EQ(received, 2);
}

}  // namespace common_test

// NOLINTEND
