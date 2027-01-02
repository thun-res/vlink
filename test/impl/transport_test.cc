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

// NOLINTBEGIN

#include "./impl/transport.h"

#include <doctest/doctest.h>

#include <map>
#include <string>
#include <type_traits>

#include "../common_test.h"

namespace {

struct TrivialTransport final : public Transport {
  TrivialTransport() = default;
};

}  // namespace

TEST_SUITE("impl-Transport") {
  TEST_CASE("default transport state and role changes on successive parses") {
    TrivialTransport transport;
    CHECK_FALSE(transport.is_valid());
    CHECK_EQ(transport.get_transport_type(), TransportType::kUnknown);
    CHECK_EQ(transport.get_impl_type(), kUnknownImplType);
    CHECK_EQ(transport.hash_code, 0u);

    for (auto role : {kPublisher, kSubscriber, kSetter, kGetter, kServer, kClient}) {
      REQUIRE(transport.parse(role));
      CHECK_EQ(transport.get_impl_type(), role);
    }
  }

  TEST_CASE("PropertiesMap is std::map of string to string") {
    CHECK((std::is_same_v<Transport::PropertiesMap, std::map<std::string, std::string>>));
  }

  TEST_CASE("Transport is copy-constructible as a value-type config") {
    CHECK(std::is_copy_constructible_v<TrivialTransport>);
  }
}

// NOLINTEND
