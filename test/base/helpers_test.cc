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

#include "./base/helpers.h"

#include <doctest/doctest.h>

#include <charconv>
#include <filesystem>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "../common_test.h"

#if defined(_GLIBCXX_RELEASE) && _GLIBCXX_RELEASE < 11
enum class TestCharsFormat : uint8_t { scientific = 1U, fixed = 2U, hex = 4U, general = 3U };
#else
using TestCharsFormat = std::chars_format;
#endif

template <typename FloatT, typename = void>
struct TestHasFloatToChars final : std::false_type {};

template <typename FloatT>
struct TestHasFloatToChars<FloatT,
                           std::void_t<decltype(std::to_chars(std::declval<char*>(), std::declval<char*>(),
                                                              std::declval<FloatT>(), TestCharsFormat::general, 6))>>
    final : std::true_type {};

static constexpr bool kTestHasFloatToChars = TestHasFloatToChars<double>::value;

TEST_SUITE("base-Helpers") {
  TEST_CASE("integer conversions recognize bases, whitespace and complete input") {
    auto check = [](const char* text, int expected) {
      CHECK_EQ(Helpers::to_int(text, -1), expected);
      CHECK_EQ(Helpers::to_long(text, -1), expected);
    };

    check("42", 42);
    check("-7", -7);
    check("0", 0);
    check("0xff", 255);
    check("010", 8);
    check("  42", 42);
    for (const char* invalid : {"", "abc", "42abc", "42 ", "99999999999999999999"}) {
      CAPTURE(invalid);
      check(invalid, -1);
    }

    CHECK_EQ(Helpers::to_int("abc"), 0);
    CHECK_EQ(Helpers::to_long("123456789"), 123456789LL);
    CHECK_EQ(Helpers::to_long("1234", -1, 2), -1LL);
    CHECK_EQ(Helpers::to_long("-999", 0, 0), -999LL);
  }

  TEST_CASE("double_to_string preserves sign and requested precision") {
    CHECK_NE(Helpers::double_to_string(3.14).find('.'), std::string::npos);
    CHECK_FALSE(Helpers::double_to_string(0.0).empty());
    CHECK_NE(Helpers::double_to_string(-1.5).find('-'), std::string::npos);
    CHECK_EQ(Helpers::double_to_string(3.7, 0), "4");
    CHECK_EQ(Helpers::double_to_string(1.0 / 3.0, 10), "0.3333333333");
    CHECK_FALSE(Helpers::double_to_string(1e18).empty());
  }

  TEST_CASE("hash_combine is deterministic and depends on order") {
    const auto hash = Helpers::hash_combine(1ULL, 2ULL);
    CHECK_EQ(hash, Helpers::hash_combine(1ULL, 2ULL));
    CHECK_NE(hash, Helpers::hash_combine(2ULL, 1ULL));
  }

  TEST_CASE("replace_string handles repeated, missing, empty and aliased text") {
    std::string s = "aaa";
    Helpers::replace_string(s, "a", "bb");
    CHECK_EQ(s, "bbbbbb");
    Helpers::replace_string(s, "b", "");
    CHECK(s.empty());
    Helpers::replace_string(s, "a", "b");
    CHECK(s.empty());

    s = "hello world";
    Helpers::replace_string(s, "world", "VLink");
    CHECK_EQ(s, "hello VLink");
    Helpers::replace_string(s, "xyz", "abc");
    Helpers::replace_string(s, "", "X");
    Helpers::replace_string(s, "hello", "hello");
    CHECK_EQ(s, "hello VLink");

    s = "bab";
    Helpers::replace_string(s, "b", s);
    CHECK_EQ(s, "bababab");
  }

  TEST_CASE("trim_string and trim_string_view strip only surrounding whitespace") {
    auto check = [](const std::string& input, std::string_view expected) {
      CHECK_EQ(Helpers::trim_string(input), expected);
      CHECK_EQ(Helpers::trim_string_view(input), expected);
    };

    check("   hello", "hello");
    check("hello   ", "hello");
    check("hello", "hello");
    check("", "");
    check(" \t\r\n ", "");
    check("\t\nhello\t\n", "hello");
    check("x", "x");
    check("  a b  ", "a b");
    const std::string source = "  hello  ";
    CHECK_EQ(Helpers::trim_string_view(source).data(), source.data() + 2);
  }

  TEST_CASE("split and split_view skip empty tokens") {
    CHECK((Helpers::split("a,b,c") == std::vector<std::string>{"a", "b", "c"}));
    CHECK((Helpers::split(":a::b:", ':') == std::vector<std::string>{"a", "b"}));
    CHECK(Helpers::split("hello") == std::vector<std::string>{"hello"});
    CHECK(Helpers::split("").empty());
    CHECK(Helpers::split(",,,").empty());

    CHECK((Helpers::split_view("a,b,c") == std::vector<std::string_view>{"a", "b", "c"}));
    CHECK((Helpers::split_view(":a::b:", ':') == std::vector<std::string_view>{"a", "b"}));
    CHECK(Helpers::split_view("hello", '/') == std::vector<std::string_view>{"hello"});
    CHECK(Helpers::split_view("").empty());
  }

  TEST_CASE("split_any and split_any_view trim fields and respect the delimiter set") {
    CHECK((Helpers::split_any(" a, b  c ") == std::vector<std::string>{"a", "b", "c"}));
    CHECK((Helpers::split_any("a;b,c") == std::vector<std::string>{"a;b", "c"}));
    CHECK((Helpers::split_any(" a|b/c ", "|/") == std::vector<std::string>{"a", "b", "c"}));
    CHECK(Helpers::split_any(" a,b c ", "") == std::vector<std::string>{"a,b c"});

    CHECK((Helpers::split_any_view(" a, b  c ") == std::vector<std::string_view>{"a", "b", "c"}));
    CHECK((Helpers::split_any_view("a;b|c,d") == std::vector<std::string_view>{"a;b|c", "d"}));
    CHECK((Helpers::split_any_view(" a|b/c ", "|/") == std::vector<std::string_view>{"a", "b", "c"}));
    CHECK(Helpers::split_any_view(" a,b c ", "") == std::vector<std::string_view>{"a,b c"});
    CHECK(Helpers::split_any_view(" \t\r\n ").empty());
  }

  TEST_CASE("filter tokens match substrings regardless of case") {
    const auto filters = Helpers::split_filters(" , LiDar, FRONT  ");

    CHECK((filters == std::vector<std::string>{"lidar", "front"}));
    CHECK(Helpers::matches_filter("dds://sensor/LIDAR", filters));
    CHECK(Helpers::matches_filter("FrontCamera", filters));
    CHECK_FALSE(Helpers::matches_filter("rear", filters));
    CHECK_FALSE(Helpers::matches_filter("rear", Helpers::split_filters(" , ")));
    CHECK_FALSE(Helpers::matches_filter("rear", {"", "front"}));
    CHECK(Helpers::matches_filter("REAR", {"", "rear"}));
  }

  TEST_CASE("escape_field and unescape_field: round-trip") {
    SUBCASE("plain field unchanged") { CHECK_EQ(Helpers::escape_field("plain_text-123"), "plain_text-123"); }
    SUBCASE("escapes special characters") {
      CHECK_EQ(Helpers::escape_field("host name:app%\n\r"), "host%20name%3Aapp%25%0A%0D");
    }
    SUBCASE("unescapes valid sequences") {
      CHECK_EQ(Helpers::unescape_field("host%20name%3Aapp%25%0A%0D"), "host name:app%\n\r");
    }
    SUBCASE("invalid percent sequences kept literal") { CHECK_EQ(Helpers::unescape_field("a%ZZ%b%2"), "a%ZZ%b%2"); }
    SUBCASE("round trip for complex URL-like string") {
      const std::string input = "dds://topic with spaces:field%name";
      CHECK_EQ(Helpers::unescape_field(Helpers::escape_field(input)), input);
    }
  }

  TEST_CASE("get_hash_code distinguishes numeric strings from text") {
    const auto hash = Helpers::get_hash_code("hello");
    CHECK_EQ(hash, Helpers::get_hash_code("hello"));
    CHECK_NE(hash, Helpers::get_hash_code("world"));
    CHECK_NE(hash, 0u);
    CHECK_EQ(Helpers::get_hash_code(""), 0u);
    CHECK_EQ(Helpers::get_hash_code("42"), 42u);
    CHECK_EQ(Helpers::get_hash_code("1a"), static_cast<uint32_t>(std::hash<std::string>{}("1a")));
  }

  TEST_CASE("format_milliseconds wraps negative times and optionally includes milliseconds") {
    CHECK_EQ(Helpers::format_milliseconds(0, false), "00:00:00");
    CHECK_EQ(Helpers::format_milliseconds(125000, false), "00:02:05");
    CHECK_EQ(Helpers::format_milliseconds(3600000, false), "01:00:00");
    CHECK_EQ(Helpers::format_milliseconds(1500, true), "00:00:01:500");
    CHECK_EQ(Helpers::format_milliseconds(-86400001LL, true), "23:59:59:999");
  }

  TEST_CASE("format_date floors UTC timestamps to the preceding millisecond") {
    CHECK_EQ(Helpers::format_date(0LL), "1970-01-01 00:00:00.000");
    CHECK_EQ(Helpers::format_date(1577836800123000000LL), "2020-01-01 00:00:00.123");
    CHECK_EQ(Helpers::format_date(-1LL), "1969-12-31 23:59:59.999");
    CHECK_EQ(Helpers::format_date(-1'000'001LL), "1969-12-31 23:59:59.998");
    CHECK_EQ(Helpers::format_date(-1'000'000'000LL), "1969-12-31 23:59:59.000");
  }

  TEST_CASE("format_time_diff preserves the duration sign") {
    CHECK_EQ(Helpers::format_time_diff(0), "00:00:00:000");
    CHECK_EQ(Helpers::format_time_diff(250), "00:00:00:250");
    CHECK_EQ(Helpers::format_time_diff(5000000), "01:23:20:000");
    CHECK_EQ(Helpers::format_time_diff(-5000), "-00:00:05:000");
  }

  TEST_CASE("format_hex_number renders signed and unsigned bit patterns") {
    CHECK_EQ(Helpers::format_hex_number(int64_t{255}), "0xFF");
    CHECK_EQ(Helpers::format_hex_number(uint64_t{255}), "0xFF");
    CHECK_EQ(Helpers::format_hex_number(int64_t{0}), "0x0");
    CHECK_EQ(Helpers::format_hex_number(uint64_t{0xFFFF}), "0xFFFF");
    CHECK_EQ(Helpers::format_hex_number(int64_t{-1}), "0xFFFFFFFFFFFFFFFF");
  }

  TEST_CASE("file sizes and rates switch units at binary boundaries") {
    CHECK_NE(Helpers::format_file_size(0).find('B'), std::string::npos);
    CHECK_NE(Helpers::format_file_size(1536u).find("KB"), std::string::npos);
    CHECK_NE(Helpers::format_file_size(1024u * 1024u).find("MB"), std::string::npos);
    CHECK_NE(Helpers::format_file_size(2u * 1024 * 1024 * 1024).find("GB"), std::string::npos);
    CHECK_NE(Helpers::format_rate_size(0).find("B/s"), std::string::npos);
    CHECK_NE(Helpers::format_rate_size(2048u).find("KB/s"), std::string::npos);
    CHECK_NE(Helpers::format_rate_size(1024u * 1024u).find("MB/s"), std::string::npos);
    CHECK_NE(Helpers::format_rate_size(2u * 1024 * 1024 * 1024).find("GB/s"), std::string::npos);
  }

  TEST_CASE("date parsing accepts optional milliseconds and trailing whitespace") {
    for (const char* valid :
         {"2026/01/01 00:00:00", "2026/01/01 00:00:00:500", "2026/01/01 00:00:00   ", "2026/01/01 00:00:00:500   "}) {
      CAPTURE(valid);
      CHECK_GT(Helpers::convert_date_to_timestamp(valid), 0);
    }

    for (const char* invalid : {"", "not-a-date", "2026/01/01 00:00:00.500", "2026/01/01 00:00:00:1500",
                                "2026/01/01 00:00:00x", "2026/01/01 00:00:00:500x"}) {
      CAPTURE(invalid);
      CHECK_EQ(Helpers::convert_date_to_timestamp(invalid), -1);
    }
  }

  TEST_CASE("prefix, suffix and substring matching include empty and oversized needles") {
    const std::string text = "hello world";
    CHECK(Helpers::has_startwith(text, "hello"));
    CHECK(Helpers::has_endwith(text, "world"));
    CHECK_FALSE(Helpers::has_startwith(text, "world"));
    CHECK_FALSE(Helpers::has_endwith(text, "hello"));
    CHECK(Helpers::has_startwith(std::string("hi"), "hi"));
    CHECK(Helpers::has_endwith(std::string("hi"), "hi"));
    CHECK_FALSE(Helpers::has_startwith(std::string("hi"), "hello"));
    CHECK_FALSE(Helpers::has_endwith(std::string("hi"), "hello"));

    auto check = [](std::string_view input, std::string_view needle, bool starts, bool ends, bool contains) {
      CHECK_EQ(Helpers::has_startwith(input, needle), starts);
      CHECK_EQ(Helpers::has_endwith(input, needle), ends);
      CHECK_EQ(Helpers::contains_substring(input, needle), contains);
    };

    check("foobar", "foo", true, false, true);
    check("foobar", "bar", false, true, true);
    check("foobar", "xyz", false, false, false);
    check("hello", "", true, true, true);
    check("", "x", false, false, false);
    check("", "", true, true, true);
    check("hi", "hi", true, true, true);
    check("hi", "hello", false, false, false);
    check("abc", "b", false, false, true);
    check("abcabc", "cab", false, false, true);
  }

  TEST_CASE("is_valid_utf8 accepts a null pointer only for an empty range") {
    CHECK(Helpers::is_valid_utf8(nullptr, 0U));
    CHECK_FALSE(Helpers::is_valid_utf8(nullptr, 1U));
  }

  TEST_CASE("is_valid_utf8 counts code points and rejects incomplete sequences") {
    const uint8_t text[] = {'a', 0xE4, 0xB8, 0xAD};
    CHECK(Helpers::is_valid_utf8(text, sizeof(text), 2U));
    CHECK_FALSE(Helpers::is_valid_utf8(text, sizeof(text), 1U));
    CHECK_FALSE(Helpers::is_valid_utf8(text, sizeof(text) - 1U));
    CHECK_FALSE(Helpers::is_valid_utf8(text + 2, 1U));

    for (size_t len : {15u, 16u, 17u, 31u, 32u, 33u, 97u}) {
      std::vector<uint8_t> ascii(len, 'k');
      CHECK(Helpers::is_valid_utf8(ascii.data(), len, len));
      CHECK_FALSE(Helpers::is_valid_utf8(ascii.data(), len, len - 1u));

      for (size_t pos = 0; pos < len; ++pos) {
        ascii[pos] = 0xFFu;
        CHECK_FALSE(Helpers::is_valid_utf8(ascii.data(), len));
        ascii[pos] = 'k';

        if (pos + 2u < len) {
          ascii[pos] = 0xE4u;
          ascii[pos + 1u] = 0xB8u;
          ascii[pos + 2u] = 0xADu;
          CHECK(Helpers::is_valid_utf8(ascii.data(), len, len - 2u));
          CHECK_FALSE(Helpers::is_valid_utf8(ascii.data(), len, len - 3u));
          ascii[pos] = 'k';
          ascii[pos + 1u] = 'k';
          ascii[pos + 2u] = 'k';
        }
      }
    }
  }

  TEST_CASE("string_to_wstring and wstring_to_string: ASCII round-trip") {
    const std::string narrow("a\0b", 3);
    const std::wstring wide(L"a\0b", 3);
    CHECK_EQ(Helpers::string_to_wstring(narrow), wide);
    CHECK_EQ(Helpers::wstring_to_string(wide), narrow);
    CHECK_EQ(Helpers::wstring_to_string(Helpers::string_to_wstring("hello")), "hello");
    CHECK(Helpers::wstring_to_string(Helpers::string_to_wstring("")).empty());
  }

#ifndef _WIN32
  TEST_CASE("string_to_wstring and wstring_to_string: invalid Unicode yields empty") {
    SUBCASE("valid four-byte sequence converts") {
      CHECK_EQ(Helpers::string_to_wstring("\xF0\x9F\x98\x80"), std::wstring(1, static_cast<wchar_t>(0x1F600)));
    }
    SUBCASE("overlong encoding") { CHECK(Helpers::string_to_wstring("\xC0\xAF").empty()); }
    SUBCASE("surrogate") { CHECK(Helpers::string_to_wstring("\xED\xA0\x80").empty()); }
    SUBCASE("above U+10FFFF") { CHECK(Helpers::string_to_wstring("\xF4\x90\x80\x80").empty()); }
    SUBCASE("surrogate unit to UTF-8") {
      CHECK(Helpers::wstring_to_string(std::wstring(1, static_cast<wchar_t>(0xD800))).empty());
    }
  }
#endif

  TEST_CASE("string_local_to_utf8 and string_utf8_to_local: identity on POSIX") {
    for (const char* input : {"hello", ""}) {
      CHECK_EQ(Helpers::string_local_to_utf8(input), input);
      CHECK_EQ(Helpers::string_utf8_to_local(input), input);
    }
  }

  TEST_CASE("path_to_string preserves the last component and empty paths") {
    const auto path = std::filesystem::path(vlink::Utils::get_tmp_dir()) / "test";
    CHECK_NE(Helpers::path_to_string(path).find("test"), std::string::npos);
    CHECK(Helpers::path_to_string(std::filesystem::path{}).empty());
  }

  TEST_CASE("format_floating_spec_to covers presentation types and edge cases") {
    char buf[64];

    const auto spec = [&buf](double value, char type, int precision, bool alt) {
      size_t n = Helpers::format_floating_spec_to(buf, sizeof(buf), value, type, precision, alt);
      return std::string(buf, n);
    };

    CHECK_EQ(spec(1.5, 'f', -1, false), "1.500000");
    CHECK_EQ(spec(3.14159, 'f', 2, false), "3.14");
    CHECK_EQ(spec(314.15, 'e', 1, false), "3.1e+02");
    CHECK_EQ(spec(314.15, 'E', 1, false), "3.1E+02");
    CHECK_EQ(spec(0.00001, 'g', -1, false), "1e-05");
    CHECK_EQ(spec(0.00001, 'G', -1, false), "1E-05");

    if constexpr (kTestHasFloatToChars) {
      CHECK_EQ(spec(255.0, 'a', -1, false), "1.fep+7");
      CHECK_EQ(spec(255.0, 'A', -1, false), "1.FEP+7");
      CHECK_EQ(spec(0.5, '\0', 2, true), "0.5");
    }

    CHECK_EQ(spec(3.14159, '\0', 3, false), "3.14");
    CHECK_EQ(spec(3.0, 'f', 0, true), "3.");
    CHECK_EQ(spec(3.0, 'e', 0, true), "3.e+00");
    CHECK_EQ(spec(1.0, 'g', -1, true), "1.00000");
    CHECK_EQ(spec(std::numeric_limits<double>::infinity(), 'f', -1, false), "inf");
    CHECK_EQ(spec(std::numeric_limits<double>::infinity(), 'F', -1, true), "INF");
    CHECK_EQ(spec(std::numeric_limits<double>::quiet_NaN(), 'e', -1, false), "nan");
    CHECK_EQ(spec(-2.5, 'f', 1, false), "-2.5");
    CHECK_EQ(Helpers::format_floating_spec_to(buf, 0, 1.5, 'f', -1, false), 0U);

    char tiny[1];
    CHECK_EQ(Helpers::format_floating_spec_to(tiny, sizeof(tiny), 1.0, 'f', 0, true), 0U);

    char fallback[2];
    CHECK_EQ(Helpers::format_floating_spec_to(fallback, sizeof(fallback), 1.0, 'g', -1, true), 0U);

    const auto spec_l = [&buf](long double value, char type, int precision, bool alt) {
      size_t n = Helpers::format_floating_spec_to(buf, sizeof(buf), value, type, precision, alt);
      return std::string(buf, n);
    };

    CHECK_EQ(spec_l(3.14159L, 'f', 2, false), "3.14");
    CHECK_EQ(spec_l(1.5L, 'e', 1, false), "1.5e+00");
  }
}

// NOLINTEND
