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

#include "./impl/ssl_options.h"

#include <doctest/doctest.h>

#include <string>

#include "../common_test.h"

TEST_SUITE("impl-SslOptions") {
  TEST_CASE("default construction leaves all strings empty and verify_peer true") {
    SslOptions opts;

    CHECK(opts.verify_peer);
    CHECK(opts.ca_file.empty());
    CHECK(opts.cert_file.empty());
    CHECK(opts.key_file.empty());
    CHECK(opts.key_password.empty());
    CHECK(opts.server_name.empty());
    CHECK(opts.ciphers.empty());
    CHECK_FALSE(opts.is_valid());
  }

  TEST_CASE("is_valid requires a CA file or certificate") {
    SslOptions opts;
    opts.key_file = "/key.pem";
    opts.verify_peer = false;
    opts.server_name = "broker.example.com";
    opts.ciphers = "ECDHE-RSA-AES256-GCM-SHA384";
    CHECK_FALSE(opts.is_valid());

    opts.ca_file = "/ca.pem";
    CHECK(opts.is_valid());
    opts.ca_file.clear();
    opts.cert_file = "/cert.pem";
    CHECK(opts.is_valid());
  }

  TEST_CASE("parse_from with empty property map yields default-equivalent result") {
    Transport::PropertiesMap props;
    auto opts = SslOptions::parse_from(props);

    CHECK_FALSE(opts.is_valid());
    CHECK(opts.verify_peer);
    CHECK(opts.ca_file.empty());
  }

  TEST_CASE("all seven ssl.* properties round-trip") {
    Transport::PropertiesMap props;
    props["ssl.ca"] = "/ca.pem";
    props["ssl.cert"] = "/cert.pem";
    props["ssl.key"] = "/key.pem";
    props["ssl.key_password"] = "s3cr3t";
    props["ssl.verify"] = "0";
    props["ssl.server_name"] = "broker.test";
    props["ssl.ciphers"] = "ECDHE-RSA-AES256-GCM-SHA384";

    auto opts = SslOptions::parse_from(props);

    CHECK(opts.is_valid());
    CHECK_EQ(opts.ca_file, "/ca.pem");
    CHECK_EQ(opts.cert_file, "/cert.pem");
    CHECK_EQ(opts.key_file, "/key.pem");
    CHECK_EQ(opts.key_password, "s3cr3t");
    CHECK_FALSE(opts.verify_peer);
    CHECK_EQ(opts.server_name, "broker.test");
    CHECK_EQ(opts.ciphers, "ECDHE-RSA-AES256-GCM-SHA384");

    Transport::PropertiesMap restored;
    opts.parse_to(restored);
    CHECK(restored == props);
  }

  TEST_CASE("verification stays enabled by default and for an explicit 1") {
    Transport::PropertiesMap props;
    props["dds.tcp"] = "1";
    CHECK_FALSE(SslOptions::parse_from(props).is_valid());

    props["ssl.ca"] = "/ca.pem";
    const auto opts = SslOptions::parse_from(props);
    CHECK(opts.is_valid());
    CHECK(opts.verify_peer);
    CHECK_EQ(opts.ca_file, "/ca.pem");
    CHECK(opts.cert_file.empty());

    props["ssl.verify"] = "1";
    CHECK(SslOptions::parse_from(props).verify_peer);
  }

  TEST_CASE("parse_to writes nothing for default-constructed options") {
    SslOptions opts;
    Transport::PropertiesMap props;
    opts.parse_to(props);

    CHECK(props.empty());
  }

  TEST_CASE("parse_to skips defaults and preserves unrelated properties") {
    SslOptions opts;
    opts.ca_file = "/ca.pem";
    opts.server_name = "example.com";
    Transport::PropertiesMap props;
    props["dds.tcp"] = "1";
    opts.parse_to(props);

    CHECK_EQ(props.size(), 3u);
    CHECK_EQ(props.at("dds.tcp"), "1");
    CHECK_EQ(props.at("ssl.ca"), "/ca.pem");
    CHECK_EQ(props.at("ssl.server_name"), "example.com");
    CHECK_EQ(props.count("ssl.verify"), 0u);
    CHECK(SslOptions::parse_from(props).verify_peer);
  }
}

// NOLINTEND
