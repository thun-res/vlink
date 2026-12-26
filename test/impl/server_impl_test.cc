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

#include "./impl/server_impl.h"

#include <doctest/doctest.h>

#include "../common_test.h"

class TestServer : public ServerImpl {
 public:
  TestServer() = default;
  ~TestServer() override = default;

  void init() override {}
  void deinit() override {}

  bool listen(ReqRespCallback&&) override { return false; }
};

TEST_SUITE("impl-ServerImpl") {
  TEST_CASE("constructor sets kServer role") {
    TestServer srv;

    CHECK_EQ(srv.impl_type, kServer);
  }

  TEST_CASE("public flags default to false") {
    TestServer srv;

    CHECK_FALSE(srv.is_listened);
    CHECK_FALSE(srv.is_resp_type);
    CHECK_FALSE(srv.is_sync_type);
  }

  TEST_CASE("has_clients returns false by default") {
    TestServer srv;

    CHECK_FALSE(srv.has_clients());
  }

  TEST_CASE("reply always returns false in base implementation") {
    TestServer srv;
    Bytes resp;

    CHECK_FALSE(srv.reply(1, resp, true));
    CHECK_FALSE(srv.reply(1, resp, false));
  }
}

// NOLINTEND
