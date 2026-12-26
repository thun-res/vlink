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

#ifdef VLINK_SUPPORT_SHM

#include "./transports/shm_transport.h"

#include <doctest/doctest.h>

#include <sstream>
#include <string>

#include "../common_test.h"

TEST_SUITE("transports-ShmTransport") {
  TEST_CASE("all integer fields default to zero when only address supplied") {
    ShmTransport transport("my_service");

    CHECK_EQ(transport.address, "my_service");
    CHECK(transport.event.empty());
    CHECK_EQ(transport.domain, 0);
    CHECK_EQ(transport.depth, 0);
    CHECK_EQ(transport.history, 0);
    CHECK_EQ(transport.wait, 0);
  }

  TEST_CASE("all parameters are stored") {
    ShmTransport transport("addr", "evt", 1, 10, 5, 100);

    CHECK_EQ(transport.address, "addr");
    CHECK_EQ(transport.event, "evt");
    CHECK_EQ(transport.domain, 1);
    CHECK_EQ(transport.depth, 10);
    CHECK_EQ(transport.history, 5);
    CHECK_EQ(transport.wait, 100);
  }

  TEST_CASE("transport equality distinguishes individual configuration fields") {
    ShmTransport a("addr", "evt", 1, 5, 2, 0);
    ShmTransport b("addr", "evt", 1, 5, 2, 0);

    CHECK(a == b);
    CHECK_FALSE(a != b);

    CHECK(a != ShmTransport("other", "evt", 1, 5, 2, 0));
    CHECK(a != ShmTransport("addr", "data", 1, 5, 2, 0));
    CHECK(a != ShmTransport("addr", "evt", 2, 5, 2, 0));
    CHECK(a != ShmTransport("addr", "evt", 1, 6, 2, 0));
    CHECK(a != ShmTransport("addr", "evt", 1, 5, 3, 0));
    CHECK(a != ShmTransport("addr", "evt", 1, 5, 2, 10));
  }

  TEST_CASE("get_transport_type returns kShm") {
    ShmTransport transport("topic");

    CHECK(transport.get_transport_type() == TransportType::kShm);
  }

  TEST_CASE("has_roudi_running returns a stable bool without side effects") {
    bool first = ShmTransport::has_roudi_running();
    bool second = ShmTransport::has_roudi_running();

    CHECK_EQ(first, second);
  }

  TEST_CASE("invalid values stream output and url wait rules cover branches") {
    ShmTransport transport("addr", "evt", 1, 2, 3, 4);
    std::ostringstream oss;
    oss << transport;
    CHECK(oss.str().find("ShmTransport:") != std::string::npos);
    CHECK(oss.str().find("[wait]4") != std::string::npos);

    CHECK_FALSE(ShmTransport("").is_valid());
    CHECK_FALSE(ShmTransport(std::string(81, 'a')).is_valid());

    ShmTransport invalid_event("addr", std::string(81, 'e'));
    CHECK_FALSE(invalid_event.is_valid());

    ShmTransport invalid_numbers("addr");
    invalid_numbers.domain = -1;
    CHECK_FALSE(invalid_numbers.is_valid());
    invalid_numbers.domain = 0;
    invalid_numbers.depth = -1;
    CHECK_FALSE(invalid_numbers.is_valid());
    invalid_numbers.depth = 0;
    invalid_numbers.history = -1;
    CHECK_FALSE(invalid_numbers.is_valid());

    Url pub_wait("shm://wait/pub?event=data&wait=1");
    CHECK(pub_wait.parse(kPublisher));
    Url client_wait("shm://wait/client?event=req&wait=1");
    CHECK_FALSE(client_wait.parse(kClient));

    Url setter_default_history("shm://wait/field?event=value");
    CHECK(setter_default_history.parse(kSetter));
    const auto* parsed = static_cast<const ShmTransport*>(setter_default_history.get_target());
    REQUIRE(parsed != nullptr);
    CHECK_EQ(parsed->history, 1);
  }

  TEST_CASE("runtime helpers reject oversized runtime names") {
    const bool inited = ShmTransport::has_runtime_inited();
    CHECK_THROWS(ShmTransport::init_runtime(std::string(81, 'r')));
    CHECK_EQ(ShmTransport::has_runtime_inited(), inited);
  }

  TEST_CASE("has_roudi_inited is a stable side-effect-free query") {
    bool first = ShmTransport::has_roudi_inited();

    CHECK_NOTHROW((void)ShmTransport::has_roudi_inited());
    CHECK_EQ(first, ShmTransport::has_roudi_inited());
  }

  TEST_CASE("wait mode is rejected for server setter and getter roles") {
    Url server_wait("shm://wait/server?event=req&wait=1");
    CHECK_FALSE(server_wait.parse(kServer));

    Url setter_wait("shm://wait/setter?event=value&wait=1");
    CHECK_FALSE(setter_wait.parse(kSetter));

    Url getter_wait("shm://wait/getter?event=value&wait=1");
    CHECK_FALSE(getter_wait.parse(kGetter));
  }

  TEST_CASE("parse rejects a url with an empty host") {
    Url empty_host("shm://?event=data");
    CHECK_FALSE(empty_host.parse(kPublisher));
  }

  TEST_CASE("explicit history query is parsed for a non-field role") {
    Url with_history("shm://hist/topic?event=data&history=7");
    REQUIRE(with_history.parse(kPublisher));

    const auto* parsed = static_cast<const ShmTransport*>(with_history.get_target());
    REQUIRE(parsed != nullptr);
    CHECK_EQ(parsed->history, 7);
  }
}

#endif  // VLINK_SUPPORT_SHM

// NOLINTEND
