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

#include "./base/helpers.h"

#ifdef VLINK_ENABLE_SIMD
#include <xsimd/xsimd.hpp>
#endif

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <codecvt>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#define VLINK_HELPERS_UNDEFINE_NOMINMAX
#endif
#include <Windows.h>
#ifdef VLINK_HELPERS_UNDEFINE_NOMINMAX
#undef NOMINMAX
#undef VLINK_HELPERS_UNDEFINE_NOMINMAX
#endif
#endif

namespace vlink {

namespace Helpers {

int to_int(const std::string& str, int dv) noexcept {
  if (str.empty()) {
    return dv;
  }

  try {
    size_t pos = 0;
    auto value = std::stoi(str, &pos, 0);

    if (pos != str.size()) {
      return dv;
    }

    return value;
  } catch (std::exception&) {
    return dv;
  }
}

int64_t to_long(const std::string& str, int64_t dv, int offset) noexcept {
  if (str.empty()) {
    return dv;
  }

  try {
    size_t pos = 0;
    auto value = std::stoll(str, &pos, 0);

    if (pos != str.size() - offset) {
      return dv;
    }

    return value;
  } catch (std::exception&) {
    return dv;
  }
}

std::string double_to_string(double value, int precision) noexcept {
  // char buffer[64];

  // auto [ptr, ec] = std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::fixed, precision);

  // if (ec == std::errc()) {
  //   return std::string(buffer, ptr);
  // }

  // return {};

  thread_local std::ostringstream ss;
  ss.clear();
  ss.str("");

  ss << std::fixed << std::setprecision(precision) << value;

  return ss.str();
}

#if defined(_GLIBCXX_RELEASE) && _GLIBCXX_RELEASE < 11
// CharsFormat
enum class CharsFormat : uint8_t {
  scientific = 1U,
  fixed = 2U,
  hex = 4U,
  general = 3U,
};
#else
using CharsFormat = std::chars_format;
#endif

// HasFloatToChars
template <typename FloatT, typename = void>
struct HasFloatToChars final : std::false_type {};

// HasFloatToChars
template <typename FloatT>
struct HasFloatToChars<FloatT, std::void_t<decltype(std::to_chars(std::declval<char*>(), std::declval<char*>(),
                                                                  std::declval<FloatT>(), CharsFormat::general, 6))>>
    final : std::true_type {};

#if defined(__QNX__) || defined(__ANDROID__)
template <typename FloatT>
constexpr bool kUseFloatToChars = HasFloatToChars<FloatT>::value && !std::is_same_v<FloatT, long double>;
#else
template <typename FloatT>
constexpr bool kUseFloatToChars = HasFloatToChars<FloatT>::value;
#endif

template <typename FloatT>
size_t format_floating_to_impl(char* buf, size_t buflen, FloatT value) noexcept {
  if constexpr (kUseFloatToChars<FloatT>) {
    auto result = std::to_chars(buf, buf + buflen, value, CharsFormat::general, 6);

    if VLIKELY (result.ec == std::errc()) {
      return static_cast<size_t>(result.ptr - buf);
    }

    return 0;
  } else {
    const char* spec = std::is_same_v<FloatT, long double> ? "%Lg" : "%g";  // NOLINT(google-runtime-float)
    int len = std::snprintf(buf, buflen, spec, value);

    if VLIKELY (len > 0 && static_cast<size_t>(len) < buflen) {
      return static_cast<size_t>(len);
    }

    return 0;
  }
}

size_t format_floating_to(char* buf, size_t buflen, float value) noexcept {
  return format_floating_to_impl(buf, buflen, value);
}

size_t format_floating_to(char* buf, size_t buflen, double value) noexcept {
  return format_floating_to_impl(buf, buflen, value);
}

size_t format_floating_to(char* buf, size_t buflen, long double value) noexcept {  // NOLINT(google-runtime-float)
  return format_floating_to_impl(buf, buflen, value);
}

template <typename FloatT>
size_t format_floating_spec_impl(char* buf, size_t buflen, FloatT value, char type, int precision, bool alt) noexcept {
  if VUNLIKELY (buflen == 0U) {
    return 0U;
  }

  if constexpr (kUseFloatToChars<FloatT>) {
    if VLIKELY (!alt || (type != 'g' && type != 'G')) {
      auto chars_fmt = CharsFormat::general;
      bool upper = false;

      switch (type) {
        case 'F':
          upper = true;
          [[fallthrough]];
        case 'f':
          chars_fmt = CharsFormat::fixed;

          if (precision < 0) {
            precision = 6;
          }

          break;
        case 'E':
          upper = true;
          [[fallthrough]];
        case 'e':
          chars_fmt = CharsFormat::scientific;

          if (precision < 0) {
            precision = 6;
          }

          break;
        case 'A':
          upper = true;
          [[fallthrough]];
        case 'a':
          chars_fmt = CharsFormat::hex;
          break;
        case 'G':
          upper = true;
          [[fallthrough]];
        default:
          if (precision < 0) {
            precision = 6;
          }

          break;
      }

      const auto result = precision >= 0 ? std::to_chars(buf, buf + buflen, value, chars_fmt, precision)
                                         : std::to_chars(buf, buf + buflen, value, chars_fmt);

      if VUNLIKELY (result.ec != std::errc()) {
        return 0U;
      }

      auto size = static_cast<size_t>(result.ptr - buf);

      if VUNLIKELY (alt) {
        const char exponent = chars_fmt == CharsFormat::hex ? 'p' : 'e';
        const size_t start = size > 0U && buf[0] == '-' ? 1U : 0U;

        if (start < size && buf[start] >= '0' && buf[start] <= '9') {
          size_t point = size;

          for (size_t i = start; i < size; ++i) {
            if (buf[i] == '.') {
              point = 0U;
              break;
            }

            if (buf[i] == exponent) {
              point = i;
              break;
            }
          }

          if (point != 0U) {
            if VUNLIKELY (size == buflen) {
              return 0U;
            }

            std::memmove(buf + point + 1U, buf + point, size - point);
            buf[point] = '.';
            ++size;
          }
        }
      }

      if VUNLIKELY (upper) {
        for (size_t i = 0U; i < size; ++i) {
          if (buf[i] >= 'a' && buf[i] <= 'z') {
            buf[i] = static_cast<char>(buf[i] - ('a' - 'A'));
          }
        }
      }

      return size;
    }
  }

  char spec[16];
  char print_type = 'g';

  switch (type) {
    case 'a':
    case 'A':
    case 'e':
    case 'E':
    case 'f':
    case 'F':
    case 'G':
      print_type = type;
      break;
    default:
      break;
  }

  const char* length_mod = std::is_same_v<FloatT, long double> ? "L" : "";  // NOLINT(google-runtime-float)

  if (precision >= 0) {
    std::snprintf(spec, sizeof(spec), alt ? "%%#.%d%s%c" : "%%.%d%s%c", precision, length_mod, print_type);
  } else {
    std::snprintf(spec, sizeof(spec), alt ? "%%#%s%c" : "%%%s%c", length_mod, print_type);
  }

  const int written = std::snprintf(buf, buflen, spec, value);

  if VUNLIKELY (written < 0 || static_cast<size_t>(written) >= buflen) {
    return 0U;
  }

  auto size = static_cast<size_t>(written);

  if (type == 'a' || type == 'A') {
    const size_t start = size > 0U && buf[0] == '-' ? 1U : 0U;

    if (size >= start + 2U && buf[start] == '0' && (buf[start + 1U] == 'x' || buf[start + 1U] == 'X')) {
      std::memmove(buf + start, buf + start + 2U, size - start - 2U);
      size -= 2U;
    }
  }

  return size;
}

size_t format_floating_spec_to(char* buf, size_t buflen, double value, char type, int precision, bool alt) noexcept {
  return format_floating_spec_impl(buf, buflen, value, type, precision, alt);
}

// NOLINTNEXTLINE(google-runtime-float)
size_t format_floating_spec_to(char* buf, size_t buflen, long double value, char type, int precision,
                               bool alt) noexcept {
  return format_floating_spec_impl(buf, buflen, value, type, precision, alt);
}

uint64_t hash_combine(uint64_t a, uint64_t b) noexcept {
  a ^= b + 0x9e3779b97f4a7c15ULL + (a << 6) + (a >> 2);
  return a;
}

void replace_string(std::string& str, const std::string& from, const std::string& to) noexcept {
  if (from.empty() || str.empty()) {
    return;
  }

  const bool from_aliased = &from == &str;
  const bool to_aliased = &to == &str;
  const std::string from_storage = from_aliased ? from : std::string();
  const std::string to_storage = to_aliased ? to : std::string();
  const std::string& from_ref = from_aliased ? from_storage : from;
  const std::string& to_ref = to_aliased ? to_storage : to;

  size_t pos = 0;

  while ((pos = str.find(from_ref, pos)) != std::string::npos) {
    str.replace(pos, from_ref.length(), to_ref);
    pos += to_ref.length();
  }
}

std::string trim_string(const std::string& str) noexcept { return std::string(trim_string_view(str)); }

std::string_view trim_string_view(std::string_view str) noexcept {
  if (str.empty()) {
    return {};
  }

  size_t start = 0;

  while (start < str.size() && std::isspace(static_cast<unsigned char>(str[start])) != 0) {
    ++start;
  }

  if VUNLIKELY (start == str.size()) {
    return {};
  }

  size_t end = str.size();

  while (end > start && std::isspace(static_cast<unsigned char>(str[end - 1])) != 0) {
    --end;
  }

  return str.substr(start, end - start);
}

static size_t skip_ascii(const uint8_t* data, size_t limit) noexcept {
  size_t count = 0;

#if defined(VLINK_ENABLE_SIMD) && !defined(XSIMD_NO_SUPPORTED_ARCHITECTURE)
  using Batch = xsimd::batch<uint8_t>;

  while (limit - count >= Batch::size) {
    if (xsimd::any(xsimd::bitwise_cast<int8_t>(Batch::load_unaligned(data + count)) < int8_t{0})) {
      while (data[count] < 0x80U) {
        ++count;
      }

      return count;
    }

    count += Batch::size;
  }
#endif

  while (count < limit && data[count] < 0x80U) {
    ++count;
  }

  return count;
}

static size_t decode_utf8_code_point(std::string_view input, size_t index, uint32_t& code_point) noexcept {
  const auto lead = static_cast<unsigned char>(input[index]);
  size_t extra = 0;

  if VLIKELY (lead < 0x80U) {
    code_point = lead;
    return 1U;
  }

  if ((lead & 0xE0U) == 0xC0U) {
    code_point = lead & 0x1FU;
    extra = 1;
  } else if ((lead & 0xF0U) == 0xE0U) {
    code_point = lead & 0x0FU;
    extra = 2;
  } else if ((lead & 0xF8U) == 0xF0U) {
    code_point = lead & 0x07U;
    extra = 3;
  } else {
    return 0;
  }

  if VUNLIKELY (extra >= input.size() - index) {
    return 0;
  }

  for (size_t offset = 1; offset <= extra; ++offset) {
    const auto unit = static_cast<unsigned char>(input[index + offset]);

    if VUNLIKELY ((unit & 0xC0U) != 0x80U) {
      return 0;
    }

    code_point = (code_point << 6U) | (unit & 0x3FU);
  }

  static constexpr uint32_t kMinCodePoint[] = {0U, 0x80U, 0x800U, 0x10000U};

  if VUNLIKELY (code_point < kMinCodePoint[extra] || code_point > 0x10FFFFU ||
                (code_point >= 0xD800U && code_point <= 0xDFFFU)) {
    return 0;
  }

  return extra + 1;
}

bool is_valid_utf8(const uint8_t* data, size_t size, size_t maximum) noexcept {
  if VUNLIKELY (!data) {
    return size == 0U;
  }

  const std::string_view input(reinterpret_cast<const char*>(data), size);
  size_t index = 0;

  while (index < size && maximum > 0U) {
    if (data[index] < 0x80U) {
      const size_t skipped = skip_ascii(data + index, std::min(size - index, maximum));
      index += skipped;
      maximum -= skipped;

      if (index == size || maximum == 0U) {
        break;
      }
    }

    uint32_t code_point = 0;
    const size_t consumed = decode_utf8_code_point(input, index, code_point);

    if VUNLIKELY (consumed == 0U) {
      return false;
    }

    index += consumed;
    --maximum;
  }

  return index == size;
}

[[maybe_unused]] static void encode_utf8_code_point(uint32_t code_point, std::string& dest) noexcept {
  if (code_point < 0x80U) {
    dest.push_back(static_cast<char>(code_point));
  } else if (code_point < 0x800U) {
    dest.push_back(static_cast<char>(0xC0U | (code_point >> 6U)));
    dest.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
  } else if (code_point < 0x10000U) {
    dest.push_back(static_cast<char>(0xE0U | (code_point >> 12U)));
    dest.push_back(static_cast<char>(0x80U | ((code_point >> 6U) & 0x3FU)));
    dest.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
  } else {
    dest.push_back(static_cast<char>(0xF0U | (code_point >> 18U)));
    dest.push_back(static_cast<char>(0x80U | ((code_point >> 12U) & 0x3FU)));
    dest.push_back(static_cast<char>(0x80U | ((code_point >> 6U) & 0x3FU)));
    dest.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
  }
}

std::wstring string_to_wstring(const std::string& input) noexcept {
#ifdef _WIN32
  const int length = ::MultiByteToWideChar(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), nullptr, 0);

  if VUNLIKELY (length <= 0) {
    return {};
  }

  std::wstring dest(static_cast<size_t>(length), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), dest.data(), length);
  return dest;
#else
  std::wstring dest(input.size(), L'\0');
  size_t written = 0;
  size_t index = 0;

  while (index < input.size()) {
    uint32_t code_point = 0;
    const size_t consumed = decode_utf8_code_point(input, index, code_point);

    if VUNLIKELY (consumed == 0) {
      return std::wstring();
    }

    dest[written++] = static_cast<wchar_t>(code_point);
    index += consumed;
  }

  dest.erase(written);
  return dest;
#endif
}

std::string wstring_to_string(const std::wstring& input) noexcept {
#ifdef _WIN32
  const int length =
      ::WideCharToMultiByte(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), nullptr, 0, nullptr, nullptr);

  if VUNLIKELY (length <= 0) {
    return {};
  }

  std::string dest(static_cast<size_t>(length), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), dest.data(), length, nullptr,
                        nullptr);
  return dest;
#else
  std::string dest;

  dest.reserve(input.size());

  for (const wchar_t unit : input) {
    const auto code_point = static_cast<uint32_t>(static_cast<std::make_unsigned_t<wchar_t>>(unit));

    if VUNLIKELY (code_point > 0x10FFFFU || (code_point >= 0xD800U && code_point <= 0xDFFFU)) {
      return std::string();
    }

    encode_utf8_code_point(code_point, dest);
  }

  return dest;
#endif
}

std::string string_local_to_utf8(const std::string& local_str) noexcept {
#ifdef _WIN32

  if VUNLIKELY (local_str.empty()) {
    return {};
  }

  int wide_size = MultiByteToWideChar(CP_ACP, 0, local_str.c_str(), -1, nullptr, 0);

  if VUNLIKELY (wide_size <= 0) {
    return {};
  }

  std::wstring wide_str(wide_size, L'\0');
  MultiByteToWideChar(CP_ACP, 0, local_str.c_str(), -1, wide_str.data(), wide_size);

  int utf8_size = WideCharToMultiByte(CP_UTF8, 0, wide_str.c_str(), -1, nullptr, 0, nullptr, nullptr);

  if VUNLIKELY (utf8_size <= 0) {
    return {};
  }

  std::string utf8_str(utf8_size - 1, '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide_str.c_str(), -1, utf8_str.data(), utf8_size, nullptr, nullptr);

  return utf8_str;
#else
  return local_str;
#endif
}

std::string string_utf8_to_local(const std::string& utf8_str) noexcept {
#ifdef _WIN32

  if VUNLIKELY (utf8_str.empty()) {
    return {};
  }

  int wide_size = MultiByteToWideChar(CP_UTF8, 0, utf8_str.c_str(), -1, nullptr, 0);

  if VUNLIKELY (wide_size <= 0) {
    return {};
  }

  std::wstring wide_str(wide_size, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8_str.c_str(), -1, wide_str.data(), wide_size);

  int local_size = WideCharToMultiByte(CP_ACP, 0, wide_str.c_str(), -1, nullptr, 0, nullptr, nullptr);

  if VUNLIKELY (local_size <= 0) {
    return {};
  }

  std::string local_str(local_size - 1, '\0');
  WideCharToMultiByte(CP_ACP, 0, wide_str.c_str(), -1, local_str.data(), local_size, nullptr, nullptr);

  return local_str;
#else
  return utf8_str;
#endif
}

std::string path_to_string(const std::filesystem::path& path) noexcept {
  try {
#ifdef _WIN32
#if __cplusplus >= 202002L
    auto u8str = path.u8string();
    return std::string(u8str.begin(), u8str.end());
#else
    return path.u8string();
#endif
#else
    return path.string();
#endif
  } catch (std::filesystem::filesystem_error&) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return std::string();                         // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
}

std::vector<std::string> split(const std::string& str, char f) noexcept {
  if (str.empty()) {
    return {};
  }

  std::vector<std::string> result;

  size_t start = 0;
  size_t end = 0;

  while ((end = str.find(f, start)) != std::string::npos) {
    if (end > start) {
      result.emplace_back(str.substr(start, end - start));
    }

    start = end + 1;
  }

  if (start < str.size()) {
    result.emplace_back(str.substr(start));
  }

  return result;
}

std::vector<std::string_view> split_view(std::string_view str, char f) noexcept {
  if (str.empty()) {
    return {};
  }

  std::vector<std::string_view> result;

  size_t start = 0;
  size_t end = 0;

  while ((end = str.find(f, start)) != std::string_view::npos) {
    if (end > start) {
      result.emplace_back(str.substr(start, end - start));
    }

    start = end + 1;
  }

  if (start < str.size()) {
    result.emplace_back(str.substr(start));
  }

  return result;
}

std::vector<std::string> split_any(const std::string& str, std::string_view delimiters) noexcept {
  const auto views = split_any_view(str, delimiters);

  std::vector<std::string> result;
  result.reserve(views.size());

  for (const auto item : views) {
    result.emplace_back(item);
  }

  return result;
}

std::vector<std::string_view> split_any_view(std::string_view str, std::string_view delimiters) noexcept {
  if (str.empty()) {
    return {};
  }

  if (delimiters.empty()) {
    auto token = trim_string_view(str);

    if (token.empty()) {
      return {};
    }

    return {token};
  }

  std::vector<std::string_view> result;

  size_t start = 0;
  size_t end = 0;

  while ((end = str.find_first_of(delimiters, start)) != std::string_view::npos) {
    if (end > start) {
      auto token = trim_string_view(str.substr(start, end - start));

      if (!token.empty()) {
        result.emplace_back(token);
      }
    }

    start = end + 1;
  }

  if (start < str.size()) {
    auto token = trim_string_view(str.substr(start));

    if (!token.empty()) {
      result.emplace_back(token);
    }
  }

  return result;
}

std::vector<std::string> split_filters(const std::string& filter_str) noexcept {
  auto filters = split_any(filter_str);

  for (auto& filter : filters) {
    for (auto& c : filter) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
  }

  return filters;
}

bool matches_filter(std::string_view text, const std::vector<std::string>& filters) noexcept {
  return std::any_of(filters.begin(), filters.end(), [text](const std::string& filter) {
    if VUNLIKELY (filter.empty()) {
      return false;
    }

    return std::search(text.begin(), text.end(), filter.begin(), filter.end(),
                       [](unsigned char lhs, unsigned char rhs) { return std::tolower(lhs) == rhs; }) != text.end();
  });
}

std::string escape_field(std::string_view value) noexcept {
  static constexpr char kHex[] = "0123456789ABCDEF";

  std::string out;
  out.reserve(value.size());

  for (const unsigned char ch : value) {
    if (ch == '%' || ch == ' ' || ch == ':' || ch == '\n' || ch == '\r') {
      out.push_back('%');
      out.push_back(kHex[(ch >> 4U) & 0x0FU]);
      out.push_back(kHex[ch & 0x0FU]);
    } else {
      out.push_back(static_cast<char>(ch));
    }
  }

  return out;
}

std::string unescape_field(std::string_view value) noexcept {
  auto from_hex = [](char ch) noexcept -> int {
    if (ch >= '0' && ch <= '9') {
      return ch - '0';
    }

    if (ch >= 'A' && ch <= 'F') {
      return ch - 'A' + 10;
    }

    if (ch >= 'a' && ch <= 'f') {
      return ch - 'a' + 10;
    }

    return -1;
  };

  std::string out;
  out.reserve(value.size());

  for (size_t i = 0; i < value.size(); ++i) {
    if (value[i] == '%' && i + 2U < value.size()) {
      const int hi = from_hex(value[i + 1U]);
      const int lo = from_hex(value[i + 2U]);

      if VLIKELY (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4U) | lo));
        i += 2U;

        continue;
      }
    }

    out.push_back(value[i]);
  }

  return out;
}

uint32_t get_hash_code(const std::string& str) noexcept {
  if (str.empty()) {
    return 0;
  }

  uint32_t value = 0;

  auto [p, error] = std::from_chars(str.data(), str.data() + str.size(), value);

  if (error == std::errc() && p == str.data() + str.size()) {
    return value;
  }

  value = static_cast<uint32_t>(std::hash<std::string>{}(str));

  return value;
}

std::string format_milliseconds(int64_t milliseconds, bool show_millis) noexcept {
  char buffer[32];

  if (milliseconds < 0) {
    constexpr int64_t kMillisecondsPerDay = 24LL * 60LL * 60LL * 1000LL;

    milliseconds %= kMillisecondsPerDay;

    if (milliseconds < 0) {
      milliseconds += kMillisecondsPerDay;
    }
  }

  int64_t hours = milliseconds / (1000 * 60 * 60);
  int64_t minutes = (milliseconds % (1000 * 60 * 60)) / (1000 * 60);
  int64_t seconds = ((milliseconds % (1000 * 60 * 60)) % (1000 * 60)) / 1000;

  // NOLINTBEGIN

  if (show_millis) {
    int64_t millis = ((milliseconds % (1000 * 60 * 60)) % (1000 * 60)) % 1000;

    std::snprintf(buffer, sizeof(buffer), "%02lld:%02lld:%02lld:%03lld", static_cast<long long>(hours),
                  static_cast<long long>(minutes), static_cast<long long>(seconds), static_cast<long long>(millis));
  } else {
    std::snprintf(buffer, sizeof(buffer), "%02lld:%02lld:%02lld", static_cast<long long>(hours),
                  static_cast<long long>(minutes), static_cast<long long>(seconds));
  }

  // NOLINTEND

  return buffer;
}

std::string format_date(int64_t nanoseconds_since_epoch) noexcept {
  auto time_point = std::chrono::time_point<std::chrono::system_clock, std::chrono::nanoseconds>(
      std::chrono::nanoseconds(nanoseconds_since_epoch));

  auto system_time = std::chrono::floor<std::chrono::milliseconds>(time_point);
  auto seconds = std::chrono::floor<std::chrono::seconds>(system_time);
  auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(system_time - seconds).count();

  std::time_t time_t_seconds = seconds.time_since_epoch().count();
  std::tm tm_result{};
  std::tm* tm_ptr = nullptr;

#if defined(_WIN32) || defined(_WIN64)

  if (gmtime_s(&tm_result, &time_t_seconds) == 0) {
    tm_ptr = &tm_result;
  }
#else

  if (gmtime_r(&time_t_seconds, &tm_result) != nullptr) {
    tm_ptr = &tm_result;
  }
#endif

  if VUNLIKELY (!tm_ptr) {
    return {};  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  char buffer[32];
  std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", tm_ptr);

  char full_buffer[64];
  std::snprintf(full_buffer, sizeof(full_buffer), "%s.%03d", buffer, static_cast<int>(milliseconds));

  return full_buffer;
}

std::string format_time_diff(int32_t milliseconds) noexcept {
  bool negative = milliseconds < 0;

  int64_t abs_milliseconds = negative ? -static_cast<int64_t>(milliseconds) : static_cast<int64_t>(milliseconds);

  int hours = static_cast<int>(abs_milliseconds / (1000 * 60 * 60));
  int minutes = static_cast<int>((abs_milliseconds % (1000 * 60 * 60)) / (1000 * 60));
  int seconds = static_cast<int>((abs_milliseconds % (1000 * 60)) / 1000);
  int millis = static_cast<int>(abs_milliseconds % 1000);

  char buffer[32];

  if (negative) {
    std::snprintf(buffer, sizeof(buffer), "-%02d:%02d:%02d:%03d", hours, minutes, seconds, millis);
  } else {
    std::snprintf(buffer, sizeof(buffer), "%02d:%02d:%02d:%03d", hours, minutes, seconds, millis);
  }

  return buffer;
}

std::string format_hex_number(int64_t hex_number) noexcept {
  return format_hex_number(static_cast<uint64_t>(hex_number));
}

std::string format_hex_number(uint64_t hex_number) noexcept {
  char buffer[32];
  auto [ptr, ec] = std::to_chars(buffer, buffer + sizeof(buffer), hex_number, 16);

  if (ec == std::errc()) {
    std::string result;
    result.reserve(2U + static_cast<size_t>(ptr - buffer));
    result.append("0x", 2U);

    for (char* p = buffer; p < ptr; ++p) {
      result += static_cast<char>(std::toupper(*p));  // NOLINT(clang-analyzer-core.CallAndMessage)
    }

    return result;
  }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

  return "0x0";  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
}

std::string format_file_size(size_t size) noexcept {
  char buffer[32];

  if (size < 1024LL * 1024) {
    std::snprintf(buffer, sizeof(buffer), "%.2fKB", size / 1024.0);
  } else if (size < 1024LL * 1024 * 1024) {
    std::snprintf(buffer, sizeof(buffer), "%.2fMB", size / 1024.0 / 1024.0);
  } else {
    std::snprintf(buffer, sizeof(buffer), "%.2fGB", size / 1024.0 / 1024.0 / 1024.0);
  }

  return buffer;
}

std::string format_rate_size(size_t size) noexcept {
  char buffer[32];

  if (size < 1024) {
    std::snprintf(buffer, sizeof(buffer), "%.2fB/s", static_cast<double>(size));
  } else if (size < 1024LL * 1024) {
    std::snprintf(buffer, sizeof(buffer), "%.2fKB/s", size / 1024.0);
  } else if (size < 1024LL * 1024 * 1024) {
    std::snprintf(buffer, sizeof(buffer), "%.2fMB/s", size / 1024.0 / 1024.0);
  } else {
    std::snprintf(buffer, sizeof(buffer), "%.2fGB/s", size / 1024.0 / 1024.0 / 1024.0);
  }

  return buffer;
}

int64_t convert_date_to_timestamp(const std::string& date) noexcept {
  std::tm tm = {};
  char delimiter_ms;
  int milliseconds = 0;

  thread_local std::istringstream ss;
  ss.clear();
  ss.str(date);

  ss >> std::get_time(&tm, "%Y/%m/%d %H:%M:%S");

  if (ss.fail()) {
    return -1;
  }

  ss >> std::ws;

  if (!ss.eof()) {
    if (!(ss >> delimiter_ms >> milliseconds) || delimiter_ms != ':' || milliseconds < 0 || milliseconds >= 1000) {
      return -1;
    }

    ss >> std::ws;

    if (!ss.eof()) {
      return -1;
    }
  }

  tm.tm_isdst = -1;

  auto tp = std::chrono::system_clock::from_time_t(std::mktime(&tm));
  auto ns = std::chrono::time_point_cast<std::chrono::nanoseconds>(tp).time_since_epoch().count();

  return ns + (static_cast<int64_t>(milliseconds) * 1'000'000LL);
}

}  // namespace Helpers

}  // namespace vlink
