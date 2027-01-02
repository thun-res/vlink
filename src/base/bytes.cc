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

#include "./base/bytes.h"

#include <lzav/lzav.h>

#include "./version.h"

#ifdef VLINK_ENABLE_SIMD
#include <xsimd/xsimd.hpp>
#endif

#include <array>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "./base/logger.h"
#include "./base/memory_pool.h"

#ifndef VLINK_BYTES_MEM_RESET
#define VLINK_BYTES_MEM_RESET 0
#endif

namespace vlink {

static constexpr uint32_t kCrc32Polynomial = 0xEDB88320U;

static constexpr uint64_t kCrc64Polynomial = 0x42F0E1EBA9EA3693ULL;

static constexpr const char kBase64Table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
    "abcdefghijklmnopqrstuvwxyz"
    "0123456789+/";

static constexpr char kHexTable[256][4] = {
    "00 ", "01 ", "02 ", "03 ", "04 ", "05 ", "06 ", "07 ", "08 ", "09 ", "0A ", "0B ", "0C ", "0D ", "0E ", "0F ",
    "10 ", "11 ", "12 ", "13 ", "14 ", "15 ", "16 ", "17 ", "18 ", "19 ", "1A ", "1B ", "1C ", "1D ", "1E ", "1F ",
    "20 ", "21 ", "22 ", "23 ", "24 ", "25 ", "26 ", "27 ", "28 ", "29 ", "2A ", "2B ", "2C ", "2D ", "2E ", "2F ",
    "30 ", "31 ", "32 ", "33 ", "34 ", "35 ", "36 ", "37 ", "38 ", "39 ", "3A ", "3B ", "3C ", "3D ", "3E ", "3F ",
    "40 ", "41 ", "42 ", "43 ", "44 ", "45 ", "46 ", "47 ", "48 ", "49 ", "4A ", "4B ", "4C ", "4D ", "4E ", "4F ",
    "50 ", "51 ", "52 ", "53 ", "54 ", "55 ", "56 ", "57 ", "58 ", "59 ", "5A ", "5B ", "5C ", "5D ", "5E ", "5F ",
    "60 ", "61 ", "62 ", "63 ", "64 ", "65 ", "66 ", "67 ", "68 ", "69 ", "6A ", "6B ", "6C ", "6D ", "6E ", "6F ",
    "70 ", "71 ", "72 ", "73 ", "74 ", "75 ", "76 ", "77 ", "78 ", "79 ", "7A ", "7B ", "7C ", "7D ", "7E ", "7F ",
    "80 ", "81 ", "82 ", "83 ", "84 ", "85 ", "86 ", "87 ", "88 ", "89 ", "8A ", "8B ", "8C ", "8D ", "8E ", "8F ",
    "90 ", "91 ", "92 ", "93 ", "94 ", "95 ", "96 ", "97 ", "98 ", "99 ", "9A ", "9B ", "9C ", "9D ", "9E ", "9F ",
    "A0 ", "A1 ", "A2 ", "A3 ", "A4 ", "A5 ", "A6 ", "A7 ", "A8 ", "A9 ", "AA ", "AB ", "AC ", "AD ", "AE ", "AF ",
    "B0 ", "B1 ", "B2 ", "B3 ", "B4 ", "B5 ", "B6 ", "B7 ", "B8 ", "B9 ", "BA ", "BB ", "BC ", "BD ", "BE ", "BF ",
    "C0 ", "C1 ", "C2 ", "C3 ", "C4 ", "C5 ", "C6 ", "C7 ", "C8 ", "C9 ", "CA ", "CB ", "CC ", "CD ", "CE ", "CF ",
    "D0 ", "D1 ", "D2 ", "D3 ", "D4 ", "D5 ", "D6 ", "D7 ", "D8 ", "D9 ", "DA ", "DB ", "DC ", "DD ", "DE ", "DF ",
    "E0 ", "E1 ", "E2 ", "E3 ", "E4 ", "E5 ", "E6 ", "E7 ", "E8 ", "E9 ", "EA ", "EB ", "EC ", "ED ", "EE ", "EF ",
    "F0 ", "F1 ", "F2 ", "F3 ", "F4 ", "F5 ", "F6 ", "F7 ", "F8 ", "F9 ", "FA ", "FB ", "FC ", "FD ", "FE ", "FF "};

static constexpr uint8_t kCompressHeaderMagic[4] = {
    0x17,
    0x49,
    0xB2,
    0x6F,
};

static constexpr uint8_t kCompressFooterMagic[4] = {
    0xA7,
    0x05,
    0xED,
    0x71,
};

static constexpr size_t kCompressFrameOverhead = sizeof(kCompressHeaderMagic) + 4 + sizeof(kCompressFooterMagic);

static constexpr int kCompressCacheSize = 1024 * 1024;

static constexpr size_t kMaxStackCompressSize = 2048U;

static constexpr size_t kMaxCompressionDataSize = 256UL * 1024UL * 1024UL;

static bool check_magic(const uint8_t* data, size_t size) noexcept {
  const auto* footer = data + size - sizeof(kCompressFooterMagic);

  return std::memcmp(data, kCompressHeaderMagic, sizeof(kCompressHeaderMagic)) == 0 &&
         std::memcmp(footer, kCompressFooterMagic, sizeof(kCompressFooterMagic)) == 0;
}

// Bytes
void Bytes::init_memory_pool() noexcept {
  try {
    (void)MemoryPool::global_instance();
  } catch (const std::exception& e) {
    CLOG_E("Bytes: Failed to initialize the memory pool: %s.", e.what());
  }
}

void Bytes::release_memory_pool() noexcept { MemoryPool::global_instance().clear(); }

uint8_t* Bytes::bytes_malloc(size_t size) noexcept {
  return static_cast<uint8_t*>(MemoryPool::global_instance().allocate(size));
}

void Bytes::bytes_free(uint8_t* ptr, size_t size) noexcept { MemoryPool::global_instance().deallocate(ptr, size); }

Bytes Bytes::create(size_t size, uint8_t offset) noexcept {
  static_assert(sizeof(Bytes) == 128, "Sizeof must be 128 bytes.");

  Bytes out;

  if VUNLIKELY (size > std::numeric_limits<size_t>::max() - offset) {
    VLOG_E("Bytes: Cannot create due to size overflow.");
    return out;
  }

  const size_t total_size = size + offset;

  out.size_ = size;
  out.capacity_ = size;
  out.offset_ = offset;
  out.is_owner_ = true;

  if (total_size > kStackSize) {
    uint8_t* new_data = bytes_malloc(total_size);

    if VUNLIKELY (!new_data) {
      VLOG_E("Bytes: Failed to allocate memory.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      out.clear();                                  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return out;                                   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

#if VLINK_BYTES_MEM_RESET
    std::memset(new_data, 0, total_size);
#endif
    out.data_ = new_data;
  } else if VLIKELY (total_size != 0) {
    out.data_ = out.stack_data_;
#if VLINK_BYTES_MEM_RESET
    std::memset(out.data_, 0, total_size);
#endif
  }

  return out;
}

Bytes Bytes::deep_copy(uint8_t* data, size_t size, uint8_t offset) noexcept {
  return deep_copy(static_cast<const uint8_t*>(data), size, offset);
}

Bytes Bytes::deep_copy(const uint8_t* data, size_t size, uint8_t offset) noexcept {
  Bytes out;

  if VUNLIKELY (!data && size > 0) {
    VLOG_E("Bytes: Cannot deep copy null data with a non-zero size.");
    return out;
  }

  if VUNLIKELY (size > std::numeric_limits<size_t>::max() - offset) {
    VLOG_E("Bytes: Cannot deep copy due to size overflow.");
    return out;
  }

  const size_t total_size = size + offset;

  if VLIKELY (total_size != 0) {
    if (total_size > kStackSize) {
      out.data_ = bytes_malloc(total_size);

      if VUNLIKELY (!out.data_) {
        VLOG_E("Bytes: Failed to allocate memory.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        return out;                                   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }
    } else {
      out.data_ = out.stack_data_;
    }

#if VLINK_BYTES_MEM_RESET
    if (offset > 0) {
      std::memset(out.data_, 0, offset);
    }
#endif

    if VLIKELY (size > 0) {
      std::memcpy(out.data_ + offset, data, size);
    }

    out.size_ = size;
    out.capacity_ = size;
    out.offset_ = offset;
    out.is_owner_ = true;
  }

  return out;
}

Bytes Bytes::loan_internal(uint8_t* data, size_t size) noexcept {
  if VUNLIKELY (!data && size > 0) {
    VLOG_E("Bytes: Cannot loan null data with a non-zero size.");
    return {};
  }

  return Bytes(kShallowCopy, size == 0 ? nullptr : data, size, 0, true);
}

Bytes Bytes::loan_internal(const uint8_t* data, size_t size) noexcept {
  if VUNLIKELY (!data && size > 0) {
    VLOG_E("Bytes: Cannot loan null data with a non-zero size.");
    return {};
  }

  return Bytes(kShallowCopy, size == 0 ? nullptr : const_cast<uint8_t*>(data), size, 0, true);
}

Bytes Bytes::from_string(const std::string& str, uint8_t offset) noexcept {
  return deep_copy(reinterpret_cast<const uint8_t*>(str.data()), str.size(), offset);
}

Bytes Bytes::from_user_input(const std::string& str, bool* ok) noexcept {
  const auto fail = [ok]() noexcept {
    if (ok) {
      *ok = false;
    }

    return Bytes();
  };

  if (str.empty()) {
    return fail();
  }

  const auto nibble = [](uint8_t ch) noexcept -> uint8_t {
    const auto digit = static_cast<uint8_t>(ch - uint8_t{'0'});

    if (digit < 10U) {
      return digit;
    }

    const auto letter = static_cast<uint8_t>((ch | uint8_t{0x20}) - uint8_t{'a'});

    return (letter < 6U) ? static_cast<uint8_t>(letter + 10U) : uint8_t{0xFF};
  };

  const auto is_space = [](uint8_t ch) noexcept {
    return ch == uint8_t{' '} || (ch >= uint8_t{'\t'} && ch <= uint8_t{'\r'});
  };

  const auto* data = reinterpret_cast<const uint8_t*>(str.data());
  const size_t total = str.size();
  Bytes out = Bytes::create((total + 1U) / 2U);

  if VUNLIKELY (out.empty()) {
    return fail();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  uint8_t* const dst = out.data();
  size_t written = 0;
  size_t pos = 0;

  while (pos < total) {
    while (pos < total && is_space(data[pos])) {
      ++pos;
    }

    if (pos == total) {
      break;
    }

    const size_t start = pos;

    while (pos < total && !is_space(data[pos])) {
      ++pos;
    }

    size_t tok = start;
    size_t len = pos - start;

    if (len >= 2U && data[tok] == uint8_t{'0'} && (data[tok + 1U] == uint8_t{'x'} || data[tok + 1U] == uint8_t{'X'})) {
      tok += 2U;
      len -= 2U;
    }

    if VUNLIKELY (len == 0U || (len > 2U && (len & 1U) != 0U)) {
      return fail();
    }

    if (len == 1U) {
      const uint8_t value = nibble(data[tok]);

      if VUNLIKELY (value > 15U) {
        return fail();
      }

      dst[written++] = value;
      continue;
    }

    size_t k = 0;

#if defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON)
    if (is_little_endian()) {
      using ByteBatch = xsimd::make_sized_batch_t<uint8_t, 16>;
      using WordBatch = xsimd::make_sized_batch_t<uint16_t, 8>;
      using EvenWords = xsimd::batch_constant<uint16_t, WordBatch::arch_type, 0, 2, 4, 6, 0, 2, 4, 6>;

      const auto decode_nibbles = [](const ByteBatch& chars) noexcept {
        const auto digits = chars - ByteBatch(uint8_t{'0'});
        const auto letters = (chars | ByteBatch(uint8_t{0x20})) - ByteBatch(uint8_t{'a'});

        return xsimd::select(
            digits < ByteBatch(uint8_t{10}), digits,
            xsimd::select(letters < ByteBatch(uint8_t{6}), letters + ByteBatch(uint8_t{10}), ByteBatch(uint8_t{0xFF})));
      };

      for (; len - k >= 32U; k += 32U) {
        const auto n0 = decode_nibbles(ByteBatch::load_unaligned(data + tok + k));
        const auto n1 = decode_nibbles(ByteBatch::load_unaligned(data + tok + k + 16U));

        if VUNLIKELY (xsimd::any(((n0 | n1) & ByteBatch(uint8_t{0xF0})) != ByteBatch(uint8_t{0}))) {
          return fail();
        }

        const auto w0 = xsimd::bitwise_cast<uint16_t>(n0);
        const auto w1 = xsimd::bitwise_cast<uint16_t>(n1);
        const auto p0 = xsimd::bitwise_cast<uint32_t>(((w0 & WordBatch(0x00FFU)) << 4) | (w0 >> 8));
        const auto p1 = xsimd::bitwise_cast<uint32_t>(((w1 & WordBatch(0x00FFU)) << 4) | (w1 >> 8));
        const auto s0 = xsimd::swizzle(xsimd::bitwise_cast<uint16_t>(p0 | (p0 >> 8)), EvenWords{});
        const auto s1 = xsimd::swizzle(xsimd::bitwise_cast<uint16_t>(p1 | (p1 >> 8)), EvenWords{});
        const auto packed = xsimd::bitwise_cast<uint8_t>(
            xsimd::zip_lo(xsimd::bitwise_cast<uint64_t>(s0), xsimd::bitwise_cast<uint64_t>(s1)));
        packed.store_unaligned(dst + written);
        written += 16U;
      }
    }
#endif

    for (; k < len; k += 2U) {
      const uint8_t hi = nibble(data[tok + k]);
      const uint8_t lo = nibble(data[tok + k + 1U]);

      if VUNLIKELY ((hi | lo) > 15U) {
        return fail();
      }

      dst[written++] = static_cast<uint8_t>((hi << 4U) | lo);
    }
  }

  if (ok) {
    *ok = true;
  }

  if (written == 0U) {
    return Bytes();
  }

  (void)out.resize(written);

  // NOLINTNEXTLINE(clang-analyzer-core.StackAddressEscape)
  return out;
}

std::string Bytes::convert_to_hex_str(const uint8_t* value, size_t size) noexcept {
  std::string str;

  if (!value || size == 0) {
    str = "{}";
    return str;
  }

  static constexpr uint8_t kCount = 3;

  str.resize(size * kCount, ' ');

  size_t i = 0;

#if defined(VLINK_ENABLE_SIMD) && \
    (XSIMD_WITH_NEON64 || (XSIMD_WITH_SSSE3 && (!defined(__ANDROID__) || XSIMD_WITH_AVX2)))
#if XSIMD_WITH_NEON64
  using Batch = xsimd::batch<uint8_t, xsimd::neon64>;
#else
  using Batch = xsimd::make_sized_batch_t<uint8_t, 16>;
  using Arch = Batch::arch_type;
  using First = xsimd::batch_constant<uint8_t, Arch, 0, 1, 16, 2, 3, 16, 4, 5, 16, 6, 7, 16, 8, 9, 16, 10>;
  using Last = xsimd::batch_constant<uint8_t, Arch, 16, 6, 7, 16, 8, 9, 16, 10, 11, 16, 12, 13, 16, 14, 15, 16>;
#endif

  static constexpr uint8_t kDigits[] = "0123456789ABCDEF";
  const auto digits = Batch::load_unaligned(kDigits);

  for (; size - i >= Batch::size; i += Batch::size) {
    const auto bytes = Batch::load_unaligned(value + i);
    const auto high = xsimd::swizzle(digits, bytes >> 4);
    const auto low = xsimd::swizzle(digits, bytes & 15U);
    auto* output = reinterpret_cast<uint8_t*>(str.data() + i * kCount);

#if XSIMD_WITH_NEON64
    const uint8x16x3_t triplets = {{high, low, Batch(' ')}};
    vst3q_u8(output, triplets);
#else
    for (const auto& pairs : {xsimd::zip_lo(high, low), xsimd::zip_hi(high, low)}) {
      xsimd::shuffle(pairs, Batch(' '), First{}).store_unaligned(output);
      xsimd::shuffle(pairs, Batch(' '), Last{}).store_unaligned(output + 8);
      output += 24;
    }
#endif
  }
#endif

  for (; i < size; ++i) {
    std::memcpy(&str[i * kCount], kHexTable[value[i]], 2);
  }

  str.pop_back();

  return str;
}

Bytes Bytes::reverse_order(const Bytes& target) noexcept {
  if (target.empty()) {
    return Bytes();
  }

  size_t size = target.size();

  Bytes result = Bytes::create(size);

  if VUNLIKELY (result.empty()) {
    return result;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  size_t i = 0;

#if defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON)
  using Batch = xsimd::make_sized_batch_t<uint8_t, 16>;

  for (; size - i >= Batch::size; i += Batch::size) {
    const auto bytes = Batch::load_unaligned(target.data() + size - i - Batch::size);

#if XSIMD_WITH_SSSE3
    using Reverse =
        xsimd::batch_constant<uint8_t, Batch::arch_type, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0>;
    xsimd::swizzle(bytes, Reverse{}).store_unaligned(result.data() + i);
#else
    using Reverse = xsimd::batch_constant<uint16_t, Batch::arch_type, 7, 6, 5, 4, 3, 2, 1, 0>;
    const auto words = xsimd::bitwise_cast<uint16_t>(bytes);
    const auto reversed = xsimd::swizzle((words << 8) | (words >> 8), Reverse{});
    xsimd::bitwise_cast<uint8_t>(reversed).store_unaligned(result.data() + i);
#endif
  }
#endif

  for (; i < size; ++i) {
    result[i] = target[size - 1 - i];
  }

  return result;
}

std::string Bytes::encode_to_base64(const Bytes& target) noexcept {
  if (target.empty()) {
    return std::string();
  }

  std::string encoded(((target.size() + 2U) / 3U) * 4U, '=');
  auto* output = reinterpret_cast<uint8_t*>(encoded.data());

  const auto* data = target.begin();
  const auto* end = target.end();

#if defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON)
  using Batch = xsimd::make_sized_batch_t<uint8_t, 16>;
  using Expand = xsimd::batch_constant<uint8_t, Batch::arch_type, 2, 1, 0, 0, 5, 4, 3, 0, 8, 7, 6, 0, 11, 10, 9, 0>;

#if defined(__QNX__) && XSIMD_WITH_SSE2 && !XSIMD_WITH_SSSE3
  constexpr size_t kMinSize = 2U * Batch::size;
#else
  constexpr size_t kMinSize = Batch::size;
#endif

  if (is_little_endian() && target.size() >= kMinSize) {
    const size_t blocks = (target.size() - 4U) / 12U;

    for (size_t i = 0; i < blocks; ++i, data += 12U) {
      const auto bytes = Batch::load_unaligned(data);
      const auto words = xsimd::bitwise_cast<uint32_t>(xsimd::swizzle(bytes, Expand{}));
      const auto bits = ((words >> 18) & 0x3FU) | ((words >> 4) & 0x3F00U) | ((words << 10) & 0x3F0000U) |
                        ((words << 24) & 0x3F000000U);
      const auto index = xsimd::bitwise_cast<uint8_t>(bits);
      const auto letters = index + xsimd::select(index < 26U, Batch('A'), Batch('a' - 26));
      const auto symbols = xsimd::select(index == 62U, Batch('+'), Batch('/'));
      const auto rest = xsimd::select(index < 62U, index - 52U + '0', symbols);
      xsimd::select(index < 52U, letters, rest).store_unaligned(output + i * Batch::size);
    }

    output += blocks * Batch::size;
  }
#endif

  for (; end - data >= 3; data += 3, output += 4) {
    output[0] = kBase64Table[data[0] >> 2];
    output[1] = kBase64Table[((data[0] & 3U) << 4) | (data[1] >> 4)];
    output[2] = kBase64Table[((data[1] & 15U) << 2) | (data[2] >> 6)];
    output[3] = kBase64Table[data[2] & 63U];
  }

  if (data != end) {
    const uint8_t second = end - data == 2 ? data[1] : 0;
    output[0] = kBase64Table[data[0] >> 2];
    output[1] = kBase64Table[((data[0] & 3U) << 4) | (second >> 4)];

    if (end - data == 2) {
      output[2] = kBase64Table[(second & 15U) << 2];
    }
  }

  return encoded;
}

Bytes Bytes::decode_from_base64(const std::string& target) noexcept {
  if (target.size() % 4 != 0) {
    return Bytes();
  }

  size_t padding = 0;
  size_t first_padding = target.find('=');

  if (first_padding != std::string::npos) {
    padding = target.size() - first_padding;

    if VUNLIKELY (padding > 2) {
      return Bytes();
    }

    for (size_t i = first_padding; i < target.size(); ++i) {
      if VUNLIKELY (target[i] != '=') {
        return Bytes();
      }
    }
  }

  Bytes buffer = Bytes::create((target.size() / 4) * 3 - padding);

  if VUNLIKELY (buffer.empty()) {
    return buffer;
  }

  size_t output_index = 0;
  uint8_t* output = buffer.data();

  static const auto kTable = [] {
    std::array<int, 256> tbl{};
    tbl.fill(-1);

    for (size_t i = 0; i < sizeof(kBase64Table) - 1; ++i) {
      tbl[static_cast<unsigned char>(kBase64Table[i])] = i;
    }

    return tbl;
  }();

  uint32_t val = 0;
  int valb = -8;

  const size_t decode_size = first_padding == std::string::npos ? target.size() : first_padding;
  size_t i = 0;

#if defined(VLINK_ENABLE_SIMD) &&          \
    (XSIMD_WITH_NEON || XSIMD_WITH_AVX2 || \
     (XSIMD_WITH_SSE2 && !defined(__ANDROID__) && (XSIMD_WITH_SSSE3 || defined(__clang__) || !defined(__GNUC__))))
  using Batch = xsimd::make_sized_batch_t<uint8_t, 16>;
  using Pack = xsimd::batch_constant<uint8_t, Batch::arch_type, 2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, 0, 0, 0, 0>;

  if constexpr (is_little_endian()) {
    for (; decode_size - i >= Batch::size; i += Batch::size) {
      const auto bytes = Batch::load_unaligned(reinterpret_cast<const uint8_t*>(target.data() + i));
      auto index = xsimd::select(bytes == '+', Batch(62), xsimd::select(bytes == '/', Batch(63), Batch(255)));
      index = xsimd::select(bytes - '0' < 10U, bytes - '0' + 52U, index);
      index = xsimd::select(bytes - 'a' < 26U, bytes - 'a' + 26U, index);
      index = xsimd::select(bytes - 'A' < 26U, bytes - 'A', index);

      if VUNLIKELY (xsimd::any(index == 255U)) {
        return Bytes();
      }

      const auto words = xsimd::bitwise_cast<uint32_t>(index);
      const auto bits =
          ((words & 0x3FU) << 18) | ((words & 0x3F00U) << 4) | ((words & 0x3F0000U) >> 10) | (words >> 24);
      uint8_t decoded[Batch::size];
      xsimd::swizzle(xsimd::bitwise_cast<uint8_t>(bits), Pack{}).store_unaligned(decoded);
      std::memcpy(output + output_index, decoded, 12U);
      output_index += 12U;
    }
  }
#endif

  for (; decode_size - i >= 4U; i += 4U) {
    const int a = kTable[static_cast<uint8_t>(target[i])];
    const int b = kTable[static_cast<uint8_t>(target[i + 1U])];
    const int c = kTable[static_cast<uint8_t>(target[i + 2U])];
    const int d = kTable[static_cast<uint8_t>(target[i + 3U])];

    if VUNLIKELY ((a | b | c | d) < 0) {
      return Bytes();
    }

    output[output_index++] = static_cast<uint8_t>((a << 2) | (b >> 4));
    output[output_index++] = static_cast<uint8_t>((b << 4) | (c >> 2));
    output[output_index++] = static_cast<uint8_t>((c << 6) | d);
  }

  for (; i < decode_size; ++i) {
    auto c = target[i];

    int idx = kTable[static_cast<unsigned char>(c)];

    if VUNLIKELY (idx == -1) {
      return Bytes();
    }

    val = (val << 6) + idx;
    valb += 6;

    if (valb >= 0) {
      output[output_index++] = static_cast<uint8_t>((val >> valb) & 0xFF);
      valb -= 8;
    }
  }

  return buffer;
}

uint32_t Bytes::get_crc_32(const Bytes& target) noexcept {
  uint32_t crc = 0xFFFFFFFFU;

  static constexpr auto kCrc32Table = []() {
    std::array<uint32_t, 256> table{};

    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t crc = i;

      for (uint32_t bit = 0; bit < 8; ++bit) {
        crc = (crc & 1U) ? (kCrc32Polynomial ^ (crc >> 1U)) : (crc >> 1U);
      }

      table[i] = crc;
    }

    return table;
  }();

  for (auto u : target) {
    crc = kCrc32Table[(crc ^ u) & 0xFFU] ^ (crc >> 8U);
  }

  return crc ^ 0xFFFFFFFFU;
}

uint64_t Bytes::get_crc_64(const Bytes& target) noexcept {
  uint64_t crc = 0x0000000000000000ULL;

  static constexpr auto kCrc64Table = []() {
    std::array<uint64_t, 256> table{};

    for (uint64_t i = 0; i < 256; ++i) {
      uint64_t crc = i << 56U;

      for (uint64_t bit = 0; bit < 8; ++bit) {
        crc = (crc & 0x8000000000000000ULL) ? (kCrc64Polynomial ^ (crc << 1U)) : (crc << 1U);
      }

      table[i] = crc;
    }

    return table;
  }();

  for (auto u : target) {
    crc = kCrc64Table[((crc >> 56U) ^ u) & 0xFFU] ^ (crc << 8U);
  }

  return crc ^ 0x0000000000000000ULL;
}

Bytes::Bytes(const Bytes& target) noexcept { *this = target; }

Bytes::Bytes(Bytes&& target) noexcept {
  if VUNLIKELY (this == &target) {
    return;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  move_from(target);
}

Bytes::Bytes(const std::initializer_list<uint8_t>& list) noexcept {
  process_type(kCreate, nullptr, list.size(), 0, false);

  if VLIKELY (data_) {
    size_t index = 0;

    for (const auto& value : list) {
      data_[index] = value;
      ++index;
    }
  }
}

Bytes::Bytes(const std::vector<uint8_t>& data) noexcept {
  process_type(kDeepCopy, data.empty() ? nullptr : const_cast<uint8_t*>(data.data()), data.size(), 0, false);
}

Bytes& Bytes::operator=(const Bytes& target) noexcept {
  if VUNLIKELY (this == &target) {
    return *this;
  }

  if (target.offset_ > 0 && target.data_) {
    if (is_owner_ && offset_ == target.offset_ && capacity_ == target.size_) {
      size_ = target.size_;
    } else if (data_ != target.data_) {
      process_type(kCreate, nullptr, target.size_, target.offset_, false);
    } else {
      *this = Bytes(target);
      return *this;
    }

    if VLIKELY (data_) {
      std::memmove(data_, target.data_, target.real_size());
    }
  } else {
    auto* data = target.size_ == 0 && target.is_owner_ ? nullptr : target.data_;
    process_type(kDeepCopy, data, target.size_, target.offset_, false);
  }

  return *this;
}

Bytes& Bytes::operator=(Bytes&& target) noexcept {
  if VUNLIKELY (this == &target) {
    return *this;
  }

  if (is_owner_ && data_) {
    const auto owner_address = reinterpret_cast<uintptr_t>(data_);
    const auto source_address = reinterpret_cast<uintptr_t>(target.data_);

    if VUNLIKELY (source_address >= owner_address && source_address - owner_address < capacity_ + offset_) {
      VLOG_E("Bytes: Cannot move an alias into owned storage.");
      return *this;
    }

    if (data_ != stack_data_ && capacity_ + offset_ > kStackSize) {
      bytes_free(data_, capacity_ + offset_);
    }
  }

  move_from(target);

  return *this;
}

Bytes& Bytes::operator=(const std::vector<uint8_t>& data) noexcept {
  process_type(kDeepCopy, data.empty() ? nullptr : const_cast<uint8_t*>(data.data()), data.size(), 0, false);

  return *this;
}

bool Bytes::operator==(const Bytes& target) const noexcept {
  if VUNLIKELY (this == &target) {
    return true;
  }

  if (size_ != target.size_) {
    return false;
  }

  const uint8_t* this_data = data_ ? (data_ + offset_) : nullptr;
  const uint8_t* target_data = target.data_ ? (target.data_ + target.offset_) : nullptr;

  if (this_data == target_data) {
    return true;
  }

  if (!this_data || !target_data) {
    return size_ == 0;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  return std::memcmp(this_data, target_data, size_) == 0;
}

bool Bytes::operator!=(const Bytes& target) const noexcept { return !(*this == target); }

bool Bytes::operator==(const std::vector<uint8_t>& data) const noexcept {
  if (size_ != data.size()) {
    return false;
  }

  const uint8_t* this_data = data_ ? (data_ + offset_) : nullptr;

  if (!this_data) {
    return data.empty();
  }

  if (this_data == data.data()) {
    return true;
  }

  return std::memcmp(this_data, data.data(), size_) == 0;
}

bool Bytes::operator!=(const std::vector<uint8_t>& data) const noexcept { return !(*this == data); }

std::vector<uint8_t> Bytes::to_raw_data() const noexcept {
  if VUNLIKELY (empty() || is_ptr() || !data_) {
    return std::vector<uint8_t>();
  }

  return std::vector<uint8_t>(data_ + offset_, data_ + offset_ + size_);
}

std::string Bytes::to_string() const noexcept {
  if VUNLIKELY (empty() || is_ptr() || !data_) {
    return std::string();
  }

  return std::string(reinterpret_cast<const char*>(data_ + offset_), size_);
}

std::string_view Bytes::to_string_view() const noexcept {
  if VUNLIKELY (empty() || is_ptr() || !data_) {
    return std::string_view();
  }

  return std::string_view(reinterpret_cast<const char*>(data_ + offset_), size_);
}

bool Bytes::is_compress_data(const uint8_t* data, size_t size) noexcept {
  if VUNLIKELY (!data) {
    return false;
  }

  if (size <= kCompressFrameOverhead) {
    return false;
  }

  return check_magic(data, size);
}

Bytes Bytes::compress_data(const uint8_t* data, size_t size, bool high_ratio) noexcept {
  Bytes target_bytes;

  if VUNLIKELY (!data || size == 0 || size > kMaxCompressionDataSize) {
    return target_bytes;
  }

  const auto source_size = static_cast<int>(size);
  const int max_compressed_size =
      high_ratio ? lzav::lzav_compress_bound_hi(source_size) : lzav::lzav_compress_bound(source_size);

  if VUNLIKELY (max_compressed_size <= 0) {
    return target_bytes;
  }

  target_bytes.process_type(kCreate, nullptr, kCompressFrameOverhead + static_cast<size_t>(max_compressed_size), 0,
                            false);

  if VUNLIKELY (target_bytes.empty()) {
    return target_bytes;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  std::memcpy(target_bytes.data(), kCompressHeaderMagic, sizeof(kCompressHeaderMagic));

  target_bytes[4] = static_cast<uint8_t>((size >> 24) & 0xFF);
  target_bytes[5] = static_cast<uint8_t>((size >> 16) & 0xFF);
  target_bytes[6] = static_cast<uint8_t>((size >> 8) & 0xFF);
  target_bytes[7] = static_cast<uint8_t>((size) & 0xFF);  // NOLINT(readability-redundant-parentheses)

  int result = 0;

  if (high_ratio) {
    result = lzav::lzav_compress_hi(data, target_bytes.data() + sizeof(kCompressHeaderMagic) + 4, source_size,
                                    max_compressed_size);
  } else {
    uint32_t* cache_ptr = nullptr;

    if (size > kMaxStackCompressSize) {
      thread_local std::unique_ptr<uint32_t[]> compress_cache;

      if VUNLIKELY (!compress_cache) {
        compress_cache.reset(new (std::nothrow) uint32_t[kCompressCacheSize / sizeof(uint32_t)]);

        if VUNLIKELY (!compress_cache) {
          target_bytes.clear();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          return target_bytes;   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }
      }

      cache_ptr = compress_cache.get();
    }

    if (size < lzav::LZAV_MR5_THR) {
      result = lzav::lzav_compress_mref5(data, target_bytes.data() + sizeof(kCompressHeaderMagic) + 4, source_size,
                                         max_compressed_size, cache_ptr, kCompressCacheSize);
    } else {
      result = lzav::lzav_compress_mref6(data, target_bytes.data() + sizeof(kCompressHeaderMagic) + 4, source_size,
                                         max_compressed_size, cache_ptr, kCompressCacheSize);
    }
  }

  if VUNLIKELY (result <= 0) {
    target_bytes.clear();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return target_bytes;   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if VUNLIKELY (!target_bytes.resize(kCompressFrameOverhead + static_cast<size_t>(result))) {
    target_bytes.clear();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return target_bytes;   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  std::memcpy(&target_bytes[sizeof(kCompressHeaderMagic) + 4 + result], kCompressFooterMagic,
              sizeof(kCompressFooterMagic));

  return target_bytes;
}

Bytes Bytes::uncompress_data(const uint8_t* data, size_t size, bool check_valid) noexcept {
  Bytes target_bytes;

  if VUNLIKELY (!data || size <= kCompressFrameOverhead || (check_valid && !check_magic(data, size))) {
    return target_bytes;
  }

  uint32_t target_size = (static_cast<uint32_t>(data[4]) << 24) | (static_cast<uint32_t>(data[5]) << 16) |
                         (static_cast<uint32_t>(data[6]) << 8) | (static_cast<uint32_t>(data[7]));

  if VUNLIKELY (target_size == 0 || target_size > kMaxCompressionDataSize) {
    CLOG_E("Bytes: Invalid uncompressed size: %u.", target_size);

    return target_bytes;
  }

  const size_t compressed_size = size - kCompressFrameOverhead;

  if VUNLIKELY (compressed_size > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return target_bytes;
  }

  target_bytes.process_type(kCreate, nullptr, target_size, 0, false);

  if VUNLIKELY (target_bytes.empty()) {
    return target_bytes;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  int result = lzav::lzav_decompress(data + sizeof(kCompressHeaderMagic) + 4, target_bytes.data(),
                                     static_cast<int>(compressed_size), static_cast<int>(target_size));

  if VUNLIKELY (result != static_cast<int>(target_size)) {
    target_bytes.clear();
  }

  return target_bytes;
}

void Bytes::clear() noexcept {
  if (data_ && data_ != stack_data_ && is_owner_ && capacity_ + offset_ > kStackSize) {
    bytes_free(data_, capacity_ + offset_);
  }

#if VLINK_BYTES_MEM_RESET
  std::memset(stack_data_, 0, kStackSize);
#endif

  data_ = nullptr;
  size_ = 0;
  capacity_ = 0;
  offset_ = 0;
  is_owner_ = false;
  is_loaned_ = false;
}

bool Bytes::shrink_to(size_t size) noexcept {
  if VUNLIKELY (!is_owner_) {
    VLOG_E("Bytes: Cannot shrink_to on non-owned Bytes.");
    return false;
  }

  if VUNLIKELY (size > size_) {
    VLOG_E("Bytes: Cannot shrink_to a size larger than current size.");
    return false;
  }

  size_ = size;

  return true;
}

bool Bytes::reserve(size_t new_capacity) noexcept {
  if VUNLIKELY (!is_owner_) {
    VLOG_E("Bytes: Cannot reserve on non-owned Bytes.");
    return false;
  }

  if (new_capacity <= capacity_) {
    return true;
  }

  if VUNLIKELY (new_capacity > std::numeric_limits<size_t>::max() - offset_) {
    VLOG_E("Bytes: Cannot reserve due to size overflow.");
    return false;
  }

  size_t total_new_size = new_capacity + offset_;
  size_t total_old_size = capacity_ + offset_;

  uint8_t* new_data = nullptr;

  if (total_new_size > kStackSize) {
    new_data = bytes_malloc(total_new_size);

    if VUNLIKELY (!new_data) {
      VLOG_E("Bytes: Failed to reserve memory.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return false;                                // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

#if VLINK_BYTES_MEM_RESET
    std::memset(new_data, 0, total_new_size);
#endif
  } else {
    new_data = stack_data_;
#if VLINK_BYTES_MEM_RESET
    const size_t used_size = size_ + offset_;
    std::memset(new_data + used_size, 0, total_new_size - used_size);
#endif
  }

  if (new_data != data_ && data_ && (size_ + offset_) > 0) {
    std::memcpy(new_data, data_, size_ + offset_);
  }

  if (data_ && data_ != stack_data_ && total_old_size > kStackSize) {
    bytes_free(data_, total_old_size);
  }

  data_ = new_data;
  capacity_ = new_capacity;

  return true;
}

bool Bytes::resize(size_t size) noexcept {
  if VUNLIKELY (!is_owner_) {
    VLOG_E("Bytes: Cannot resize on non-owned Bytes.");
    return false;
  }

  if (size <= capacity_) {
#if VLINK_BYTES_MEM_RESET
    if (size > size_ && data_) {
      std::memset(data_ + offset_ + size_, 0, size - size_);
    }
#endif
    size_ = size;

    return true;
  }

  if VUNLIKELY (!reserve(size)) {
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  size_ = size;

  return true;
}

Bytes& Bytes::shallow_copy(const Bytes& bytes) noexcept {
  auto* data = bytes.real_size() == 0 && bytes.is_owner_ && this != &bytes ? nullptr : bytes.data_;

  if (is_owner_ && data_) {
    const auto owner_address = reinterpret_cast<uintptr_t>(data_);
    const auto source_address = reinterpret_cast<uintptr_t>(data);

    if VUNLIKELY (source_address >= owner_address && source_address - owner_address < capacity_ + offset_) {
      VLOG_E("Bytes: Cannot shallow copy an alias into owned storage.");
      return *this;
    }

    if (data_ != stack_data_ && capacity_ + offset_ > kStackSize) {
      bytes_free(data_, capacity_ + offset_);
    }
  }

  data_ = data;
  size_ = bytes.size_;
  capacity_ = 0;
  offset_ = bytes.offset_;
  is_owner_ = false;
  is_loaned_ = false;

  return *this;
}

Bytes& Bytes::deep_copy(const Bytes& bytes) noexcept {
  if VUNLIKELY (this == &bytes) {
    return deep_copy_self();
  }

  return operator=(bytes);
}

Bytes& Bytes::deep_copy_self() noexcept {
  if VUNLIKELY (is_owner_) {
    return *this;
  }

  if VUNLIKELY (!data_ || real_size() == 0) {
    clear();
    return *this;
  }

  if (offset_ > 0) {
    uint8_t* old_data = data_;
    size_t total_size = size_ + offset_;

    process_type(kCreate, nullptr, size_, offset_, false);

    if VLIKELY (data_) {
      std::memcpy(data_, old_data, total_size);
    }
  } else {
    process_type(kDeepCopy, data_ + offset_, size_, 0, false);
  }

  return *this;
}

Bytes::Bytes(Type type, uint8_t* data, size_t size, uint8_t offset, bool loaned) noexcept {
  process_type(type, data, size, offset, loaned);
}

void Bytes::report_shallow_copy_null() noexcept {
  VLOG_E("Bytes: Cannot shallow copy null data with a non-zero size.");
}

void Bytes::move_from(Bytes& target) noexcept {
  if (target.data_ == target.stack_data_ && target.is_owner_) {
    const size_t copy_size = target.size_ + target.offset_;

    if VLIKELY (copy_size > 0 && copy_size <= kStackSize) {
      std::memcpy(stack_data_, target.data_, copy_size);
    }

#if VLINK_BYTES_MEM_RESET
    const size_t cap_size = target.capacity_ + target.offset_;

    if (cap_size > copy_size) {
      std::memset(stack_data_ + copy_size, 0, cap_size - copy_size);
    }
#endif

    data_ = stack_data_;
  } else {
    data_ = target.data_;
  }

  size_ = target.size_;
  capacity_ = target.capacity_;
  offset_ = target.offset_;
  is_owner_ = target.is_owner_;
  is_loaned_ = target.is_loaned_;

  target.data_ = nullptr;
  target.size_ = 0;
  target.capacity_ = 0;
  target.offset_ = 0;
  target.is_owner_ = false;
  target.is_loaned_ = false;

#if VLINK_BYTES_MEM_RESET
  std::memset(target.stack_data_, 0, kStackSize);
#endif
}

void Bytes::process_type(Type type, uint8_t* data, size_t size, uint8_t offset, bool loaned, Bytes* tmp) noexcept {
  switch (type) {
    case kCreate: {
      // VLOG_W("kCreate");

      // LCOV_EXCL_START GCOVR_EXCL_START
      if VUNLIKELY (size > std::numeric_limits<size_t>::max() - offset) {
        VLOG_E("Bytes: Cannot create due to size overflow.");
        clear();
        return;
      }
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP

      size_t total_size = size + offset;
      uint8_t* new_data = nullptr;

      if (total_size > kStackSize) {
        new_data = bytes_malloc(total_size);

        if VUNLIKELY (!new_data) {
          VLOG_E("Bytes: Failed to allocate memory.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          clear();                                      // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          return;                                       // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }
#if VLINK_BYTES_MEM_RESET
        std::memset(new_data, 0, total_size);
#endif
      } else if (total_size != 0) {
        new_data = stack_data_;
#if VLINK_BYTES_MEM_RESET
        std::memset(new_data, 0, total_size);
#endif
      }

      if (is_owner_ && data_ && data_ != stack_data_ &&  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          capacity_ + offset_ > kStackSize) {            // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        bytes_free(data_, capacity_ + offset_);          // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        data_ = nullptr;                                 // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      data_ = new_data;

      size_ = size;
      capacity_ = size;
      offset_ = offset;
      is_owner_ = true;
      is_loaned_ = false;

      break;
    }

    case kShallowCopy: {
      // VLOG_W("kShallowCopy");

      data_ = data;
      size_ = size;
      capacity_ = 0;
      offset_ = offset;
      is_owner_ = false;
      is_loaned_ = loaned;

      break;
    }

    case kDeepCopy: {
      // VLOG_W("kDeepCopy");

      if VUNLIKELY (size > std::numeric_limits<size_t>::max() - offset) {
        VLOG_E("Bytes: Cannot deep copy due to size overflow.");
        clear();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        return;   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      size_t total_size = size + offset;

      uint8_t* deferred_free_buffer = nullptr;
      size_t deferred_free_size = 0;

      if (is_owner_ && data_) {
        if VUNLIKELY (data_ == data && size_ == size && offset_ == offset) {
          return;
        }

        if VUNLIKELY (total_size == 0) {
          const auto owner_address = reinterpret_cast<uintptr_t>(data_);
          const auto source_address = reinterpret_cast<uintptr_t>(data);

          if VUNLIKELY (source_address >= owner_address && source_address - owner_address < capacity_ + offset_) {
            clear();
            return;
          }
        }

        bool can_reuse =
            (data_ != stack_data_ && capacity_ + offset_ > kStackSize && capacity_ + offset_ == total_size);

        if (can_reuse && data) {
          uint8_t* dst_start = data_;
          uint8_t* dst_end = data_ + capacity_ + offset_;
          const uint8_t* src_start = data;
          const uint8_t* src_end = data + size;

          if (src_start < dst_end && dst_start < src_end) {
            can_reuse = false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }
        }

        if (data_ != stack_data_ && capacity_ + offset_ > kStackSize && !can_reuse) {
          deferred_free_buffer = data_;
          deferred_free_size = capacity_ + offset_;
          data_ = nullptr;
          capacity_ = 0;
          offset_ = 0;
        }
      }

      if VLIKELY (total_size != 0) {
        if (total_size > kStackSize) {
          if (!is_owner_ || capacity_ + offset_ != total_size || data_ == stack_data_) {
            data_ = bytes_malloc(total_size);

            if VUNLIKELY (!data_) {
              // LCOV_EXCL_START GCOVR_EXCL_START
              VLOG_E("Bytes: Failed to allocate memory.");

              if (deferred_free_buffer) {
                bytes_free(deferred_free_buffer, deferred_free_size);
              }

              clear();

              return;
              // LCOV_EXCL_STOP GCOVR_EXCL_STOP
            }

#if VLINK_BYTES_MEM_RESET
            std::memset(data_, 0, total_size);
#endif
          }
        } else {
          data_ = stack_data_;
        }

        if VLIKELY (data && data_) {
          if VLIKELY (size > 0) {
            std::memmove(data_ + offset, data, size);
          }
        }

#if VLINK_BYTES_MEM_RESET

        if (total_size <= kStackSize && offset > 0) {
          std::memset(data_, 0, offset);
        }
#endif

        size_ = size;
        capacity_ = size;
        offset_ = offset;
        is_owner_ = true;
        is_loaned_ = false;
      } else {
        data_ = data;
        size_ = 0;
        capacity_ = 0;
        offset_ = 0;
        is_owner_ = false;
        is_loaned_ = false;
      }

      if (deferred_free_buffer) {
        bytes_free(deferred_free_buffer, deferred_free_size);
      }

      break;
    }

    case kMove: {
      // LCOV_EXCL_START GCOVR_EXCL_START
      if VUNLIKELY (!tmp) {
        VLOG_E("Bytes: Reference tmp is empty.");
        break;
      }

      *this = std::move(*tmp);
      break;
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    }

    default:
      break;
  }
}

std::ostream& operator<<(std::ostream& ostream, const Bytes& target) noexcept {
  if (target.empty()) {
    ostream << "{}";
    return ostream;
  }

  if (target.is_ptr()) {
    ostream << "(ptr)" << static_cast<void*>(target.data_);
    return ostream;
  }

  if (target.offset_ > 0) {
    ostream << "(offset=" << +target.offset_ << ") ";
  }

  ostream << Bytes::convert_to_hex_str(target.data_ + target.offset_, target.size());

  return ostream;
}

}  // namespace vlink
