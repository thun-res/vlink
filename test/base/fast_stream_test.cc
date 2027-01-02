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

#include "./base/fast_stream.h"

#include <doctest/doctest.h>

#include <iomanip>
#include <limits>
#include <string>
#include <string_view>

#include "../common_test.h"

TEST_SUITE("base-FastStream") {
  TEST_CASE("take_view preserves content and reset keeps capacity for reuse") {
    FastStream s;

    CHECK_EQ(s.size(), 0u);
    CHECK(s.capacity() >= 256u);
    CHECK(s.take_view().empty());

    s << "hello" << " " << "world";

    CHECK_EQ(s.take_view(), "hello world");
    CHECK_EQ(s.size(), 11u);
    const auto cap = s.capacity();
    CHECK_EQ(s.take_view(), "hello world");
    s.reset();

    CHECK_EQ(s.size(), 0u);
    CHECK_EQ(s.capacity(), cap);
    CHECK(s.take_view().empty());

    s << 42 << " " << -7;

    CHECK_EQ(s.take_view(), "42 -7");
  }

  TEST_CASE("push formats integer extremes and preserves stream flags") {
    FastStream s;
    s.push(std::numeric_limits<int64_t>::min()).push("/").push(std::numeric_limits<uint64_t>::max());

    CHECK_EQ(s.take_view(), "-9223372036854775808/18446744073709551615");

    s.reset();
    s.setf(std::ios_base::hex, std::ios_base::basefield);
    s.push(255);

    CHECK_EQ(s.take_view(), "ff");
  }

  TEST_CASE("push preserves function manipulators and formatting state") {
    FastStream s;
    s.push(std::hex).push(255).push('/').push(std::dec).push(255);
    s.push('/').push(&std::boolalpha).push(true);
    s.push('/').push(std::setfill('0')).push(std::setw(5)).push(42);
    s.push(std::endl<char, std::char_traits<char>>);

    CHECK_EQ(s.take_view(), "ff/255/true/00042\n");

    s.reset();
    s.push(255).push('/').push(false);

    CHECK_EQ(s.take_view(), "255/false");
  }

  TEST_CASE("operator<< honors numeric and stream manipulators") {
    FastStream s;
    s << 3.14 << "/" << true << "/" << false << "/" << std::hex << 255;
    s << "/" << std::boolalpha << true << "/" << false;
    s << "/" << std::dec << std::setw(5) << std::setfill('0') << 42 << std::endl;
    CHECK_EQ(s.take_view(), "3.14/1/0/ff/true/false/00042\n");
  }

  TEST_CASE("append_to preserves existing content across resets") {
    FastStream s;
    std::string target = "prefix-";
    s.append_to(target);
    CHECK_EQ(target, "prefix-");

    for (const auto* part : {"part1", "part2"}) {
      s << part;
      s.append_to(target);
      CHECK_EQ(s.size(), 5u);
      s.reset();
    }

    CHECK_EQ(target, "prefix-part1part2");
  }

  TEST_CASE("write_raw interleaves with formatted output and ignores empty writes") {
    FastStream s;
    s << "before";
    s.write_raw("ignored", 0);
    CHECK_EQ(s.size(), 6u);
    s.write_raw("rawbytes", 8);
    s << "after";
    CHECK_EQ(s.take_view(), "beforerawbytesafter");
  }

  TEST_CASE("buffer grows beyond 256 for large content") {
    FastStream s;
    std::string large(1000, 'X');
    s << large;

    CHECK_EQ(s.size(), 1000u);
    CHECK(s.capacity() >= 1000u);

    std::string_view sv = s.take_view();
    CHECK_EQ(sv.size(), 1000u);
    CHECK_EQ(sv.front(), 'X');
    CHECK_EQ(sv.back(), 'X');
  }

  TEST_CASE("shrink_to_fit does not corrupt stream") {
    FastStream s;
    std::string large(8000, 'Y');
    s << large;

    s.reset();
    s.shrink_to_fit();

    CHECK_EQ(s.size(), 0u);

    s << "ok";
    CHECK_EQ(s.take_view(), "ok");
  }

  TEST_CASE("shrink_to_fit keeps content already written") {
    FastStream s;
    s << "abc";

    s.shrink_to_fit();

    CHECK_EQ(s.size(), 3u);

    s << "d";
    CHECK_EQ(s.take_view(), "abcd");
  }

  TEST_CASE("stream is not copyable") {
    CHECK_FALSE(std::is_copy_constructible_v<FastStream>);
    CHECK_FALSE(std::is_copy_assignable_v<FastStream>);
  }

  TEST_CASE("single-character puts overflow and grow the buffer") {
    FastStream s;
    std::string big(8200, 'Z');

    for (char c : big) {
      s.put(c);
    }

    CHECK_EQ(s.take_view().size(), 8200u);
  }

  TEST_CASE("two large writes grow through the linear increment path") {
    FastStream s;
    s << std::string(9000, 'A');
    s << std::string(9000, 'B');

    CHECK_EQ(s.size(), 18000u);
  }

  TEST_CASE("push handles string types with width, nullptr, and embedded NUL") {
    FastStream s;

    const char* null_ptr = nullptr;
    s.width(5);
    s.push(null_ptr);
    CHECK_EQ(s.take_view(), "");
    CHECK_EQ(s.width(), 5);

    s.reset();
    s.width(5);
    s.push("ab");
    CHECK_EQ(s.take_view(), "   ab");

    s.reset();
    s.width(5);
    s.push(std::string("cd"));
    CHECK_EQ(s.take_view(), "   cd");

    s.reset();
    s.width(5);
    s.push(std::string_view("ef"));
    CHECK_EQ(s.take_view(), "   ef");

    s.reset();
    const char arr[] = {'x', '\0', 'y'};
    s.push(arr);
    CHECK_EQ(s.take_view(), "x");

    s.reset();
    s.push(std::string("x\0y", 3U));
    CHECK_EQ(s.take_view().size(), 3U);
  }
}

// NOLINTEND
