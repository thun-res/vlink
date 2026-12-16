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

#ifdef VLINK_TEST_SUPPORT_FASTDDS_GEN
#if __has_include("test.hpp")
#include "test.hpp"
#elif __has_include("test.h")
#include "test.h"
#endif
#if __has_include("testPubSubTypes.hpp")
#include "testPubSubTypes.hpp"
#elif __has_include("testPubSubTypes.h")
#include "testPubSubTypes.h"
#endif

#endif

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
