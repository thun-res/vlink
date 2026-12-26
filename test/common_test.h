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

#pragma once

// NOLINTBEGIN

#ifndef DOCTEST_CONFIG_USE_STD_HEADERS
#define DOCTEST_CONFIG_USE_STD_HEADERS
#endif

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <thread>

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
