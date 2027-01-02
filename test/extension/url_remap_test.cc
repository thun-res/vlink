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

#include "./extension/url_remap.h"

#include <doctest/doctest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include "../common_test.h"
#include "./base/utils.h"

namespace {

class ScopedRemapFile {
 public:
  explicit ScopedRemapFile(const std::string& content) {
    static std::uint32_t sequence = 0;
    path = std::filesystem::path(vlink::Utils::get_tmp_dir()) /
           ("vlink_url_remap_test_" + vlink::Utils::get_pid_str() + "_" + std::to_string(sequence++) + ".json");
    std::ofstream f(path, std::ios::trunc);
    f << content;
  }

  ScopedRemapFile(const ScopedRemapFile&) = delete;
  ScopedRemapFile& operator=(const ScopedRemapFile&) = delete;

  ~ScopedRemapFile() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }

  std::string string() const { return path.string(); }

 private:
  std::filesystem::path path;
};

}  // namespace

TEST_SUITE("extension-UrlRemap") {
  TEST_CASE("loading rules enables cached URL and substring matches until unload") {
    const ScopedRemapFile file(R"({
      "intra://sensor/lidar": "dds://vehicle/lidar",
      "shm://camera/front": "zenoh://camera/front",
      "sensor/radar": "vehicle/radar"
    })");
    UrlRemap remap;
    const std::string url = "intra://sensor/lidar";
    CHECK_FALSE(remap.is_valid());
    CHECK(remap.get_error_string().empty());
    CHECK_FALSE(remap.unload());
    CHECK_EQ(remap.convert(url), url);

    REQUIRE(remap.load(file.string()));
    CHECK(remap.is_valid());
    CHECK(remap.get_error_string().empty());
    CHECK_FALSE(remap.load(file.string()));
    CHECK_EQ(remap.convert(url), "dds://vehicle/lidar");
    CHECK_EQ(remap.convert(url), "dds://vehicle/lidar");
    CHECK_EQ(remap.convert("shm://camera/front"), "zenoh://camera/front");
    CHECK_EQ(remap.convert("intra://sensor/radar"), "vehicle/radar");
    CHECK_EQ(remap.convert("dds://no/match"), "dds://no/match");

    CHECK(remap.unload());
    CHECK_FALSE(remap.is_valid());
    CHECK_EQ(remap.convert(url), url);
  }

  TEST_CASE("reload replaces prior rules and failed loads leave the instance invalid") {
    const ScopedRemapFile first(R"({"intra://a": "dds://a"})");
    const ScopedRemapFile second(R"({"intra://b": "dds://b"})");
    const ScopedRemapFile malformed("{ not valid json !!!");
    const auto missing = first.string() + ".missing";
    UrlRemap remap;
    CHECK_FALSE(remap.load(missing));
    CHECK_FALSE(remap.is_valid());
    CHECK_FALSE(remap.get_error_string().empty());
    CHECK_FALSE(remap.load(malformed.string()));
    CHECK_FALSE(remap.is_valid());

    REQUIRE(remap.load(first.string()));
    CHECK_EQ(remap.convert("intra://a"), "dds://a");
    REQUIRE(remap.reload(second.string()));
    CHECK(remap.is_valid());
    CHECK_EQ(remap.convert("intra://a"), "intra://a");
    CHECK_EQ(remap.convert("intra://b"), "dds://b");
    CHECK_FALSE(remap.reload(missing));
    CHECK_FALSE(remap.is_valid());
  }

  TEST_CASE("convert honors an unchanged target before a broader rule") {
    const ScopedRemapFile file(R"({
      "dds://camera/front": "dds://camera/front",
      "dds://": "intra://fallback"
    })");
    UrlRemap remap;
    REQUIRE(remap.load(file.string()));
    CHECK_EQ(remap.convert("dds://camera/front"), "dds://camera/front");
    CHECK_EQ(remap.convert("dds://camera/front"), "dds://camera/front");
    CHECK_EQ(remap.convert("dds://camera/rear"), "intra://fallback");
  }

  TEST_CASE("set_enable_log toggles the log flag") {
    UrlRemap remap;
    CHECK_FALSE(remap.is_enable_log());
    remap.set_enable_log(true);
    CHECK(remap.is_enable_log());
    remap.set_enable_log(false);
    CHECK_FALSE(remap.is_enable_log());
  }
}

// NOLINTEND
