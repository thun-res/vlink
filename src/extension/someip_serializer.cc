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

#include "./extension/someip_serializer.h"

#include "./version.h"

#ifdef VLINK_ENABLE_SIMD
#include <xsimd/xsimd.hpp>
#endif

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <utility>

#include "./base/helpers.h"

namespace vlink {

namespace SomeipSerializer {  // NOLINT(readability-identifier-naming)

static constexpr uint8_t kUtf8Bom[] = {0xEF, 0xBB, 0xBF};
static constexpr uint8_t kUtf16BomBig[] = {0xFE, 0xFF};
static constexpr uint8_t kUtf16BomLittle[] = {0xFF, 0xFE};
static constexpr size_t kUtf16UnitSize = 2U;
static constexpr size_t kHeaderSize = 16U;

static uint16_t bswap16(uint16_t value) noexcept {
#if defined(__GNUC__) || defined(__clang__)
  return __builtin_bswap16(value);
#elif defined(_MSC_VER)
  return _byteswap_ushort(value);
#else
  return static_cast<uint16_t>((value >> 8U) | (value << 8U));
#endif
}

static uint32_t bswap32(uint32_t value) noexcept {
#if defined(__GNUC__) || defined(__clang__)
  return __builtin_bswap32(value);
#elif defined(_MSC_VER)
  return _byteswap_ulong(value);
#else
  return ((value & 0x000000FFU) << 24U) | ((value & 0x0000FF00U) << 8U) | ((value & 0x00FF0000U) >> 8U) |
         ((value & 0xFF000000U) >> 24U);
#endif
}

static uint64_t bswap64(uint64_t value) noexcept {
#if defined(__GNUC__) || defined(__clang__)
  return __builtin_bswap64(value);
#elif defined(_MSC_VER)
  return _byteswap_uint64(value);
#else
  return ((value & UINT64_C(0x00000000000000FF)) << 56U) | ((value & UINT64_C(0x000000000000FF00)) << 40U) |
         ((value & UINT64_C(0x0000000000FF0000)) << 24U) | ((value & UINT64_C(0x00000000FF000000)) << 8U) |
         ((value & UINT64_C(0x000000FF00000000)) >> 8U) | ((value & UINT64_C(0x0000FF0000000000)) >> 24U) |
         ((value & UINT64_C(0x00FF000000000000)) >> 40U) | ((value & UINT64_C(0xFF00000000000000)) >> 56U);
#endif
}

template <size_t WidthT>
static void swap_array(uint8_t* dest, const uint8_t* data, size_t size) noexcept {
  size_t i = 0U;

#if defined(VLINK_ENABLE_SIMD) && XSIMD_WITH_SSSE3
  using Batch = xsimd::batch<uint8_t>;

  struct Reverse {
    static constexpr uint8_t get(size_t index, size_t) noexcept { return static_cast<uint8_t>(index ^ (WidthT - 1U)); }
  };

#if defined(__clang__) && XSIMD_WITH_AVX2
  constexpr size_t kMinWidth = 4U;
#else
  constexpr size_t kMinWidth = 2U;
#endif
  constexpr auto kMask = xsimd::make_batch_constant<uint8_t, Reverse>();

  for (; WidthT >= kMinWidth && size - i >= Batch::size; i += Batch::size) {
    xsimd::swizzle(Batch::load_unaligned(data + i), kMask).store_unaligned(dest + i);
  }
#elif defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || (XSIMD_WITH_NEON && !XSIMD_WITH_NEON64))
  using Batch = xsimd::make_sized_batch_t<uint8_t, 16>;
#if defined(__GNUC__) && !defined(__clang__) && XSIMD_WITH_SSE2
  constexpr size_t kMaxWidth = 4U;
#else
  constexpr size_t kMaxWidth = 8U;
#endif

  for (; WidthT <= kMaxWidth && size - i >= Batch::size; i += Batch::size) {
    const auto words = xsimd::bitwise_cast<uint16_t>(Batch::load_unaligned(data + i));
    auto swapped = (words << 8) | (words >> 8);

#if defined(__GNUC__) && !defined(__clang__) && XSIMD_WITH_SSE2
    if constexpr (WidthT == 4U) {
      const auto pairs = xsimd::bitwise_cast<uint32_t>(swapped);
      swapped = xsimd::bitwise_cast<uint16_t>((pairs << 16) | (pairs >> 16));
    }
#else
    if constexpr (WidthT == 4U) {
      using Mask = xsimd::batch_constant<uint16_t, Batch::arch_type, 1, 0, 3, 2, 5, 4, 7, 6>;
      swapped = xsimd::swizzle(swapped, Mask{});
    } else if constexpr (WidthT == 8U) {
      using Mask = xsimd::batch_constant<uint16_t, Batch::arch_type, 3, 2, 1, 0, 7, 6, 5, 4>;
      swapped = xsimd::swizzle(swapped, Mask{});
    }
#endif

    xsimd::bitwise_cast<uint8_t>(swapped).store_unaligned(dest + i);
  }
#endif

  for (; i < size; i += WidthT) {
#if defined(__GNUC__) && (!defined(__clang__) || defined(__aarch64__))
    using Word = std::conditional_t<WidthT == 2U, uint16_t, std::conditional_t<WidthT == 4U, uint32_t, uint64_t>>;
    Word value = 0;
    std::memcpy(&value, data + i, WidthT);

    if constexpr (WidthT == 2U) {
      value = bswap16(value);
    } else if constexpr (WidthT == 4U) {
      value = bswap32(value);
    } else {
      value = bswap64(value);
    }

    std::memcpy(dest + i, &value, WidthT);
#else
    std::reverse_copy(data + i, data + i + WidthT, dest + i);
#endif
  }
}

static void copy_array(uint8_t* dest, const uint8_t* data, size_t size, size_t width, Endian endian) noexcept {
  if ((endian == Endian::kBig) == Bytes::is_big_endian()) {
    std::memcpy(dest, data, size);
  } else if (width == 2U) {
    swap_array<2U>(dest, data, size);
  } else if (width == 4U) {
    swap_array<4U>(dest, data, size);
  } else {
    swap_array<8U>(dest, data, size);
  }
}

// Writer
Writer::Writer(uint8_t* data, size_t capacity, size_t alignment, Endian endian) noexcept
    : data_(data), capacity_(std::min(capacity, kMaxPayloadSize)), alignment_(alignment), endian_(endian) {}

size_t Writer::position() const noexcept { return position_; }

bool Writer::is_size_only() const noexcept { return data_ == nullptr; }

Writer Writer::size_only() const noexcept {
  Writer result = *this;
  result.data_ = nullptr;

  return result;
}

bool Writer::append(const uint8_t* data, size_t size) noexcept {
  if VUNLIKELY (size > capacity_ - position_) {
    return false;
  }

  if (data_ && size > 0U) {
    std::memcpy(data_ + position_, data, size);
  }

  position_ += size;

  return true;
}

bool Writer::append_array(const void* data, size_t count, size_t width) noexcept {
  if VUNLIKELY ((width != 2U && width != 4U && width != 8U) || count > (capacity_ - position_) / width) {
    return false;
  }

  const size_t size = count * width;

  if (data_ && size > 0U) {
    copy_array(data_ + position_, static_cast<const uint8_t*>(data), size, width, endian_);
  }

  position_ += size;

  return true;
}

bool Writer::pad(size_t size) noexcept {
  if VUNLIKELY (size > capacity_ - position_) {
    return false;
  }

  if (data_ && size > 0U) {
    std::memset(data_ + position_, 0, size);
  }

  position_ += size;

  return true;
}

bool Writer::append_unsigned(uint64_t value, size_t width) noexcept { return append_unsigned(value, width, endian_); }

bool Writer::append_unsigned(uint64_t value, size_t width, Endian endian) noexcept {
  if VUNLIKELY (width == 0U || width > sizeof(value) || width > capacity_ - position_) {
    return false;
  }

  if (!data_) {
    position_ += width;
    return true;
  }

  const bool swap = (endian == Endian::kBig) != Bytes::is_big_endian();

  switch (width) {
    case 1U:
      data_[position_] = static_cast<uint8_t>(value);
      break;
    case 2U: {
      auto raw = static_cast<uint16_t>(value);

      if (swap) {
        raw = bswap16(raw);
      }

      std::memcpy(data_ + position_, &raw, sizeof(raw));
      break;
    }
    case 4U: {
      auto raw = static_cast<uint32_t>(value);

      if (swap) {
        raw = bswap32(raw);
      }

      std::memcpy(data_ + position_, &raw, sizeof(raw));
      break;
    }
    case 8U: {
      uint64_t raw = value;

      if (swap) {
        raw = bswap64(raw);
      }

      std::memcpy(data_ + position_, &raw, sizeof(raw));
      break;
    }
    default:
      for (size_t index = 0; index < width; ++index) {
        const size_t shift = (endian == Endian::kBig ? width - index - 1U : index) * 8U;
        data_[position_ + index] = static_cast<uint8_t>((value >> shift) & 0xFFU);
      }

      break;
  }

  position_ += width;

  return true;
}

bool Writer::begin_length_delimited(size_t& length_position, size_t& data_position, size_t width) noexcept {
  if VUNLIKELY (width != 1U && width != 2U && width != 4U) {
    return false;
  }

  length_position = position_;

  if VUNLIKELY (width > capacity_ - position_) {
    return false;
  }

  position_ += width;
  data_position = position_;

  return true;
}

bool Writer::end_length_delimited(size_t length_position, size_t data_position, size_t width) noexcept {
  if VUNLIKELY ((width != 1U && width != 2U && width != 4U) || position_ < data_position) {
    return false;
  }

  const size_t byte_length = position_ - data_position;
  const uint64_t max_length = (uint64_t{1U} << (width * 8U)) - 1U;

  if VUNLIKELY (byte_length > max_length || length_position > capacity_ || width > capacity_ - length_position) {
    return false;
  }

  if (data_) {
    if (width == 4U) {
      auto raw = static_cast<uint32_t>(byte_length);

      if (!Bytes::is_big_endian()) {
        raw = bswap32(raw);
      }

      std::memcpy(data_ + length_position, &raw, sizeof(raw));
    } else if (width == 2U) {
      auto raw = static_cast<uint16_t>(byte_length);

      if (!Bytes::is_big_endian()) {
        raw = bswap16(raw);
      }

      std::memcpy(data_ + length_position, &raw, sizeof(raw));
    } else {
      data_[length_position] = static_cast<uint8_t>(byte_length);
    }
  }

  return true;
}

bool Writer::align() noexcept {
  if VLIKELY (alignment_ == 1U) {
    return true;
  }

  const size_t mask = alignment_ - 1U;
  const size_t remainder = ((position_ & mask) + (kHeaderSize & mask)) & mask;
  return pad((alignment_ - remainder) & mask);
}

// Reader
Reader::Reader(const uint8_t* data, size_t size, size_t alignment, Endian endian) noexcept
    : data_(data), size_(size), alignment_(alignment), endian_(endian) {}

size_t Reader::position() const noexcept { return position_; }

size_t Reader::size() const noexcept { return size_; }

const uint8_t* Reader::current_data() const noexcept { return position_ < size_ ? data_ + position_ : nullptr; }

bool Reader::read(uint8_t* data, size_t size, size_t end) noexcept {
  if VUNLIKELY (end > size_ || position_ > end || size > end - position_) {
    return false;
  }

  if (size > 0U) {
    std::memcpy(data, data_ + position_, size);
  }

  position_ += size;

  return true;
}

bool Reader::read_array(void* data, size_t count, size_t width, size_t end) noexcept {
  if VUNLIKELY ((width != 2U && width != 4U && width != 8U) || end > size_ || position_ > end ||
                count > (end - position_) / width) {
    return false;
  }

  const size_t size = count * width;

  if (size > 0U) {
    copy_array(static_cast<uint8_t*>(data), data_ + position_, size, width, endian_);
  }

  position_ += size;

  return true;
}

bool Reader::skip(size_t size, size_t end) noexcept {
  if VUNLIKELY (end > size_ || position_ > end || size > end - position_) {
    return false;
  }

  position_ += size;

  return true;
}

bool Reader::read_unsigned(uint64_t& value, size_t width, size_t end) noexcept {
  return read_unsigned(value, width, endian_, end);
}

bool Reader::read_unsigned(uint64_t& value, size_t width, Endian endian, size_t end) noexcept {
  if VUNLIKELY (width == 0U || width > sizeof(value) || end > size_ || position_ > end || width > end - position_) {
    return false;
  }

  const bool swap = (endian == Endian::kBig) != Bytes::is_big_endian();

  switch (width) {
    case 1U:
      value = data_[position_];
      break;
    case 2U: {
      uint16_t raw = 0U;
      std::memcpy(&raw, data_ + position_, sizeof(raw));
      value = swap ? bswap16(raw) : raw;
      break;
    }
    case 4U: {
      uint32_t raw = 0U;
      std::memcpy(&raw, data_ + position_, sizeof(raw));
      value = swap ? bswap32(raw) : raw;
      break;
    }
    case 8U: {
      uint64_t raw = 0U;
      std::memcpy(&raw, data_ + position_, sizeof(raw));
      value = swap ? bswap64(raw) : raw;
      break;
    }
    default:
      value = 0U;

      for (size_t index = 0; index < width; ++index) {
        const size_t shift = (endian == Endian::kBig ? width - index - 1U : index) * 8U;
        value |= static_cast<uint64_t>(data_[position_ + index]) << shift;
      }

      break;
  }

  position_ += width;

  return true;
}

bool Reader::begin_length_delimited(size_t end, size_t& value_end, size_t width) noexcept {
  if VUNLIKELY ((width != 1U && width != 2U && width != 4U) || end > size_ || position_ > end ||
                width > end - position_) {
    return false;
  }

  uint32_t byte_length = 0U;

  if (width == 4U) {
    std::memcpy(&byte_length, data_ + position_, sizeof(byte_length));

    if (!Bytes::is_big_endian()) {
      byte_length = bswap32(byte_length);
    }
  } else if (width == 2U) {
    uint16_t raw = 0U;
    std::memcpy(&raw, data_ + position_, sizeof(raw));
    byte_length = Bytes::is_big_endian() ? raw : bswap16(raw);
  } else {
    byte_length = data_[position_];
  }

  position_ += width;

  if VUNLIKELY (byte_length > end - position_) {
    return false;
  }

  value_end = position_ + static_cast<size_t>(byte_length);

  return true;
}

bool Reader::align(size_t end) noexcept {
  if VLIKELY (alignment_ == 1U) {
    return true;
  }

  const size_t mask = alignment_ - 1U;
  const size_t remainder = ((position_ & mask) + (kHeaderSize & mask)) & mask;
  const size_t padding = (alignment_ - remainder) & mask;

  return skip(padding, end);
}

// detail
namespace detail {

#if defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON)
static size_t utf16_prefix(const uint8_t* data, size_t size, bool native) noexcept {
  using Batch = xsimd::batch<uint16_t>;
  const Batch mask(native ? 0xF800U : 0x00F8U);
  const Batch surrogate(native ? 0xD800U : 0x00D8U);
  size_t i = 0U;

  for (; size - i >= Batch::size; i += Batch::size) {
    const auto bytes = xsimd::batch<uint8_t>::load_unaligned(data + i * kUtf16UnitSize);

    if (xsimd::any((xsimd::bitwise_cast<uint16_t>(bytes) & mask) == surrogate)) {
      break;
    }
  }

  return i;
}
#endif

static bool is_valid_utf16(const char16_t* data, size_t size, size_t maximum) noexcept {
  size_t position = 0;
  size_t count = 0;

#if defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON)
  position = utf16_prefix(reinterpret_cast<const uint8_t*>(data), std::min(size, maximum), true);
  count = position;
#endif

  while (position < size) {
    const auto unit = static_cast<uint16_t>(data[position]);

    if VLIKELY (unit < 0xD800U || unit > 0xDFFFU) {
      ++position;

      if (maximum != std::numeric_limits<size_t>::max()) {
        ++count;

        if VUNLIKELY (count > maximum) {
          return false;
        }
      }

      continue;
    }

    if VUNLIKELY (unit > 0xDBFFU || position + 1U == size) {
      return false;
    }

    const auto low = static_cast<uint16_t>(data[position + 1U]);

    if VUNLIKELY (low < 0xDC00U || low > 0xDFFFU) {
      return false;
    }

    position += 2U;

    if (maximum != std::numeric_limits<size_t>::max()) {
      ++count;

      if VUNLIKELY (count > maximum) {
        return false;
      }
    }
  }

  return true;
}

static bool write_utf8_body(Writer& writer, const std::string& value, size_t maximum, bool strip_leading_bom) noexcept {
  const auto* data = reinterpret_cast<const uint8_t*>(value.data());
  const size_t offset =
      strip_leading_bom && value.size() >= sizeof(kUtf8Bom) && std::memcmp(data, kUtf8Bom, sizeof(kUtf8Bom)) == 0
          ? sizeof(kUtf8Bom)
          : 0U;

  if VUNLIKELY (!Helpers::is_valid_utf8(data + offset, value.size() - offset, maximum)) {
    return false;
  }

  const uint8_t terminator = 0U;

  return writer.append(kUtf8Bom, sizeof(kUtf8Bom)) && writer.append(data + offset, value.size() - offset) &&
         writer.append(&terminator, sizeof(terminator));
}

static bool write_utf16_body(Writer& writer, const std::u16string& value, Endian encoding, size_t maximum,
                             bool strip_leading_bom) noexcept {
  const size_t offset = strip_leading_bom && !value.empty() && value.front() == u'\uFEFF' ? 1U : 0U;

  if VUNLIKELY (!is_valid_utf16(value.data() + offset, value.size() - offset, maximum)) {
    return false;
  }

  const uint8_t* bom = encoding == Endian::kBig ? kUtf16BomBig : kUtf16BomLittle;

  if VUNLIKELY (!writer.append(bom, kUtf16UnitSize)) {
    return false;
  }

  size_t remaining = (value.size() - offset + 1U) * kUtf16UnitSize;

  if (writer.is_size_only()) {
    return writer.pad(remaining);
  }

  const auto* src = reinterpret_cast<const uint8_t*>(value.data() + offset);

  if ((encoding == Endian::kBig) == Bytes::is_big_endian()) {
    return writer.append(src, remaining);
  }

  uint8_t chunk[256];
  while (remaining > 0U) {
    const size_t size = std::min(remaining, sizeof(chunk));
    swap_array<kUtf16UnitSize>(chunk, src, size);

    if VUNLIKELY (!writer.append(chunk, size)) {
      return false;
    }

    src += size;
    remaining -= size;
  }

  return true;
}

bool write_value(Writer& writer, bool value) noexcept {
  return writer.append_unsigned(value ? 1U : 0U, sizeof(uint8_t));
}

bool write_value(Writer& writer, uint8_t value) noexcept { return writer.append_unsigned(value, sizeof(value)); }

bool write_value(Writer& writer, uint16_t value) noexcept { return writer.append_unsigned(value, sizeof(value)); }

bool write_value(Writer& writer, uint32_t value) noexcept { return writer.append_unsigned(value, sizeof(value)); }

bool write_value(Writer& writer, uint64_t value) noexcept { return writer.append_unsigned(value, sizeof(value)); }

bool write_value(Writer& writer, int8_t value) noexcept {
  return writer.append_unsigned(static_cast<uint8_t>(value), sizeof(value));
}

bool write_value(Writer& writer, int16_t value) noexcept {
  return writer.append_unsigned(static_cast<uint16_t>(value), sizeof(value));
}

bool write_value(Writer& writer, int32_t value) noexcept {
  return writer.append_unsigned(static_cast<uint32_t>(value), sizeof(value));
}

bool write_value(Writer& writer, int64_t value) noexcept {
  return writer.append_unsigned(static_cast<uint64_t>(value), sizeof(value));
}

bool write_value(Writer& writer, float value) noexcept {
  static_assert(sizeof(float) == sizeof(uint32_t), "SOME/IP float must use IEEE 754 binary32 storage.");
  static_assert(std::numeric_limits<float>::is_iec559, "SOME/IP float requires IEEE 754 semantics.");

  uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));

  return writer.append_unsigned(bits, sizeof(bits));
}

bool write_value(Writer& writer, double value) noexcept {
  static_assert(sizeof(double) == sizeof(uint64_t), "SOME/IP double must use IEEE 754 binary64 storage.");
  static_assert(std::numeric_limits<double>::is_iec559, "SOME/IP double requires IEEE 754 semantics.");

  uint64_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));

  return writer.append_unsigned(bits, sizeof(bits));
}

bool write_value(Writer& writer, const std::string& value, size_t len, size_t maximum) noexcept {
  size_t length_position = 0;
  size_t data_position = 0;

  return writer.begin_length_delimited(length_position, data_position, len) &&
         write_value_body(writer, value, maximum) && writer.end_length_delimited(length_position, data_position, len);
}

bool write_value(Writer& writer, const Bytes& value, size_t len, size_t maximum) noexcept {
  size_t length_position = 0;
  size_t data_position = 0;

  return writer.begin_length_delimited(length_position, data_position, len) &&
         write_value_body(writer, value, maximum) && writer.end_length_delimited(length_position, data_position, len);
}

bool write_value(Writer& writer, const std::u16string& value, size_t len, Endian encoding, size_t maximum) noexcept {
  size_t length_position = 0;
  size_t data_position = 0;

  return writer.begin_length_delimited(length_position, data_position, len) &&
         write_value_body(writer, value, encoding, maximum) &&
         writer.end_length_delimited(length_position, data_position, len);
}

bool write_fixed_value(Writer& writer, const std::string& value, size_t size, size_t len, size_t maximum) noexcept {
  if VUNLIKELY (size < sizeof(kUtf8Bom) + 1U || value.size() > size - sizeof(kUtf8Bom) - 1U) {
    return false;
  }

  size_t length_position = 0U;
  size_t data_position = 0U;

  if VUNLIKELY (len > 0U && !writer.begin_length_delimited(length_position, data_position, len)) {
    return false;
  }

  if VUNLIKELY (!write_utf8_body(writer, value, maximum, false) ||
                !writer.pad(size - sizeof(kUtf8Bom) - value.size() - 1U)) {
    return false;
  }

  return len == 0U || writer.end_length_delimited(length_position, data_position, len);
}

bool write_fixed_value(Writer& writer, const std::u16string& value, size_t size, size_t len, Endian encoding,
                       size_t maximum) noexcept {
  if VUNLIKELY (size < kUtf16UnitSize * 2U || size % kUtf16UnitSize != 0U ||
                value.size() > size / kUtf16UnitSize - 2U) {
    return false;
  }

  size_t length_position = 0U;
  size_t data_position = 0U;

  if VUNLIKELY (len > 0U && !writer.begin_length_delimited(length_position, data_position, len)) {
    return false;
  }

  const size_t encoded_size = (value.size() + 2U) * kUtf16UnitSize;

  if VUNLIKELY (!write_utf16_body(writer, value, encoding, maximum, false) || !writer.pad(size - encoded_size)) {
    return false;
  }

  return len == 0U || writer.end_length_delimited(length_position, data_position, len);
}

bool read_value(Reader& reader, bool& value, size_t end) noexcept {
  uint64_t raw = 0;

  if VUNLIKELY (!reader.read_unsigned(raw, sizeof(uint8_t), end)) {
    return false;
  }

  value = (raw & 0x01U) != 0U;

  return true;
}

bool read_value(Reader& reader, uint8_t& value, size_t end) noexcept {
  uint64_t raw = 0;

  if VUNLIKELY (!reader.read_unsigned(raw, sizeof(value), end)) {
    return false;
  }

  value = static_cast<uint8_t>(raw);

  return true;
}

bool read_value(Reader& reader, uint16_t& value, size_t end) noexcept {
  uint64_t raw = 0;

  if VUNLIKELY (!reader.read_unsigned(raw, sizeof(value), end)) {
    return false;
  }

  value = static_cast<uint16_t>(raw);

  return true;
}

bool read_value(Reader& reader, uint32_t& value, size_t end) noexcept {
  uint64_t raw = 0;

  if VUNLIKELY (!reader.read_unsigned(raw, sizeof(value), end)) {
    return false;
  }

  value = static_cast<uint32_t>(raw);

  return true;
}

bool read_value(Reader& reader, uint64_t& value, size_t end) noexcept {
  return reader.read_unsigned(value, sizeof(value), end);
}

bool read_value(Reader& reader, int8_t& value, size_t end) noexcept {
  uint8_t raw = 0;

  if VUNLIKELY (!read_value(reader, raw, end)) {
    return false;
  }

  std::memcpy(&value, &raw, sizeof(value));

  return true;
}

bool read_value(Reader& reader, int16_t& value, size_t end) noexcept {
  uint16_t raw = 0;

  if VUNLIKELY (!read_value(reader, raw, end)) {
    return false;
  }

  std::memcpy(&value, &raw, sizeof(value));

  return true;
}

bool read_value(Reader& reader, int32_t& value, size_t end) noexcept {
  uint32_t raw = 0;

  if VUNLIKELY (!read_value(reader, raw, end)) {
    return false;
  }

  std::memcpy(&value, &raw, sizeof(value));

  return true;
}

bool read_value(Reader& reader, int64_t& value, size_t end) noexcept {
  uint64_t raw = 0;

  if VUNLIKELY (!read_value(reader, raw, end)) {
    return false;
  }

  std::memcpy(&value, &raw, sizeof(value));

  return true;
}

bool read_value(Reader& reader, float& value, size_t end) noexcept {
  uint32_t bits = 0;

  if VUNLIKELY (!read_value(reader, bits, end)) {
    return false;
  }

  std::memcpy(&value, &bits, sizeof(value));

  return true;
}

bool read_value(Reader& reader, double& value, size_t end) noexcept {
  uint64_t bits = 0;

  if VUNLIKELY (!read_value(reader, bits, end)) {
    return false;
  }

  std::memcpy(&value, &bits, sizeof(value));

  return true;
}

bool read_value(Reader& reader, std::string& value, size_t end, size_t len, size_t maximum) noexcept {
  size_t value_end = 0;

  return reader.begin_length_delimited(end, value_end, len) && read_value_body(reader, value, value_end, maximum);
}

bool read_value(Reader& reader, Bytes& value, size_t end, size_t len, size_t maximum) noexcept {
  size_t value_end = 0;

  return reader.begin_length_delimited(end, value_end, len) && read_value_body(reader, value, value_end, maximum);
}

bool read_value(Reader& reader, std::u16string& value, size_t end, size_t len, Endian encoding,
                size_t maximum) noexcept {
  size_t value_end = 0;

  return reader.begin_length_delimited(end, value_end, len) &&
         read_value_body(reader, value, value_end, encoding, maximum);
}

bool read_fixed_value(Reader& reader, std::string& value, size_t end, size_t size, size_t len,
                      size_t maximum) noexcept {
  size_t value_end = 0U;

  if (len == 0U) {
    if VUNLIKELY (reader.position() > end || size > end - reader.position()) {
      return false;
    }

    value_end = reader.position() + size;
  } else if VUNLIKELY (!reader.begin_length_delimited(end, value_end, len) || value_end - reader.position() > size) {
    return false;
  }

  if VUNLIKELY (!read_value_body(reader, value, value_end)) {
    return false;
  }

  while (!value.empty() && value.back() == '\0') {
    value.pop_back();
  }

  return maximum == std::numeric_limits<size_t>::max() ||
         Helpers::is_valid_utf8(reinterpret_cast<const uint8_t*>(value.data()), value.size(), maximum);
}

bool read_fixed_value(Reader& reader, std::u16string& value, size_t end, size_t size, size_t len, Endian encoding,
                      size_t maximum) noexcept {
  size_t value_end = 0U;

  if (len == 0U) {
    if VUNLIKELY (reader.position() > end || size > end - reader.position()) {
      return false;
    }

    value_end = reader.position() + size;
  } else if VUNLIKELY (!reader.begin_length_delimited(end, value_end, len) || value_end - reader.position() > size) {
    return false;
  }

  if VUNLIKELY (!read_value_body(reader, value, value_end, encoding)) {
    return false;
  }

  while (!value.empty() && value.back() == u'\0') {
    value.pop_back();
  }

  return maximum == std::numeric_limits<size_t>::max() || is_valid_utf16(value.data(), value.size(), maximum);
}

bool read_value_body(Reader& reader, std::string& value, size_t end, size_t maximum) noexcept {
  const size_t length = end - reader.position();

  if VUNLIKELY (length < sizeof(kUtf8Bom) + 1U) {
    return false;
  }

  const auto* data = reader.current_data();
  const size_t value_size = length - sizeof(kUtf8Bom) - 1U;

  if VUNLIKELY (!data || std::memcmp(data, kUtf8Bom, sizeof(kUtf8Bom)) != 0 || data[length - 1U] != 0U ||
                !Helpers::is_valid_utf8(data + sizeof(kUtf8Bom), value_size, maximum)) {
    return false;
  }

  value.assign(reinterpret_cast<const char*>(data + sizeof(kUtf8Bom)), value_size);

  return reader.skip(length, end);
}

bool read_value_body(Reader& reader, std::u16string& value, size_t end, Endian encoding, size_t maximum) noexcept {
  const size_t length = end - reader.position();
  const size_t encoded_length = length & ~size_t{1U};

  if VUNLIKELY (encoded_length < kUtf16UnitSize * 2U || encoded_length > kMaxPayloadSize) {
    return false;
  }

  const auto* data = reader.current_data();
  const uint8_t* bom = encoding == Endian::kBig ? kUtf16BomBig : kUtf16BomLittle;

  if VUNLIKELY (!data || std::memcmp(data, bom, kUtf16UnitSize) != 0 || data[encoded_length - 2U] != 0U ||
                data[encoded_length - 1U] != 0U) {
    return false;
  }

  const uint8_t* units = data + kUtf16UnitSize;
  const size_t unit_count = encoded_length / kUtf16UnitSize - 2U;
  const bool native = (encoding == Endian::kBig) == Bytes::is_big_endian();
  size_t code_point_count = 0U;

#if defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON)
  code_point_count = utf16_prefix(units, std::min(unit_count, maximum), native);
#endif

  for (size_t index = code_point_count; index < unit_count; ++index) {
    const uint8_t first = units[index * kUtf16UnitSize];
    const uint8_t second = units[index * kUtf16UnitSize + 1U];
    const auto high = static_cast<uint16_t>(encoding == Endian::kBig ? first : second);
    const auto low = static_cast<uint16_t>(encoding == Endian::kBig ? second : first);
    const auto unit = static_cast<uint16_t>(static_cast<uint16_t>(high << 8U) | low);

    if (unit >= 0xD800U && unit <= 0xDFFFU) {
      if VUNLIKELY (unit > 0xDBFFU || index + 1U == unit_count) {
        return false;
      }

      const uint8_t next_first = units[(index + 1U) * kUtf16UnitSize];
      const uint8_t next_second = units[(index + 1U) * kUtf16UnitSize + 1U];
      const auto next_high = static_cast<uint16_t>(encoding == Endian::kBig ? next_first : next_second);
      const auto next_low = static_cast<uint16_t>(encoding == Endian::kBig ? next_second : next_first);
      const auto next = static_cast<uint16_t>(static_cast<uint16_t>(next_high << 8U) | next_low);

      if VUNLIKELY (next < 0xDC00U || next > 0xDFFFU) {
        return false;
      }

      ++index;
    }

    if (maximum != std::numeric_limits<size_t>::max()) {
      ++code_point_count;

      if VUNLIKELY (code_point_count > maximum) {
        return false;
      }
    }
  }

  if (unit_count > value.size()) {
    value.assign(unit_count, u'\0');
  } else {
    value.erase(unit_count);
  }

  if (native) {
    std::memcpy(value.data(), units, unit_count * kUtf16UnitSize);
  } else {
    swap_array<kUtf16UnitSize>(reinterpret_cast<uint8_t*>(value.data()), units, unit_count * kUtf16UnitSize);
  }

  return reader.skip(length, end);
}

bool read_value_body(Reader& reader, Bytes& value, size_t end, size_t maximum) noexcept {
  const size_t length = end - reader.position();
  const size_t kept = length < maximum ? length : maximum;

  if (kept == 0U) {
    value.clear();

    return reader.skip(length, end);
  }

  if (value.is_owner() && value.offset() == 0U && kept <= value.capacity()) {
    if VUNLIKELY (!value.resize(kept) || !reader.read(value.data(), kept, end)) {
      return false;
    }

    return reader.skip(length - kept, end);
  }

  Bytes target = Bytes::create(kept);

  if VUNLIKELY (target.empty()) {
    return false;
  }

  if VUNLIKELY (!reader.read(target.data(), kept, end)) {
    return false;
  }

  value = std::move(target);

  return reader.skip(length - kept, end);
}

bool read_tag(Reader& reader, uint8_t& wire_type, uint16_t& data_id, size_t end) noexcept {
  uint64_t raw = 0;

  if VUNLIKELY (!reader.read_unsigned(raw, sizeof(uint16_t), Endian::kBig, end) || (raw & 0x8000U) != 0U) {
    return false;
  }

  wire_type = static_cast<uint8_t>((raw >> 12U) & 0x07U);
  data_id = static_cast<uint16_t>(raw & 0x0FFFU);

  return true;
}

bool read_union_frame(Reader& reader, size_t len, size_t type_width, size_t end, uint64_t& selector,
                      size_t& data_end) noexcept {
  if VUNLIKELY ((len != 1U && len != 2U && len != 4U) || (type_width != 1U && type_width != 2U && type_width != 4U)) {
    return false;
  }

  uint64_t byte_length = 0;

  if VUNLIKELY (!reader.read_unsigned(byte_length, len, Endian::kBig, end) ||
                !reader.read_unsigned(selector, type_width, Endian::kBig, end) ||
                byte_length > end - reader.position()) {
    return false;
  }

  data_end = reader.position() + static_cast<size_t>(byte_length);

  return true;
}

bool write_value_body(Writer& writer, const std::string& value, size_t maximum) noexcept {
  return write_utf8_body(writer, value, maximum, true);
}

bool write_value_body(Writer& writer, const std::u16string& value, Endian encoding, size_t maximum) noexcept {
  return write_utf16_body(writer, value, encoding, maximum, true);
}

bool write_value_body(Writer& writer, const Bytes& value, size_t maximum) noexcept {
  return value.size() <= maximum && writer.append(value.data(), value.size());
}

bool write_tag(Writer& writer, uint8_t wire_type, uint16_t data_id) noexcept {
  const auto tag = static_cast<uint16_t>((static_cast<uint16_t>(wire_type) << 12U) | data_id);

  return writer.append_unsigned(tag, sizeof(uint16_t), Endian::kBig);
}

bool write_union_frame(Writer& writer, uint64_t selector, size_t len, size_t type_width, size_t& length_position,
                       size_t& content_position) noexcept {
  if VUNLIKELY (type_width != 1U && type_width != 2U && type_width != 4U) {
    return false;
  }

  if VUNLIKELY (selector > (uint64_t{1U} << (type_width * 8U)) - 1U) {
    return false;
  }

  size_t data_position = 0;

  if VUNLIKELY (!writer.begin_length_delimited(length_position, data_position, len) ||
                !writer.append_unsigned(selector, type_width, Endian::kBig)) {
    return false;
  }

  content_position = writer.position();

  return true;
}

bool begin_tlv_body(Reader& reader, uint8_t wire_type, size_t configured_len, size_t end, size_t& body_end) noexcept {
  size_t width = 0;

  if (wire_type == 4U) {
    width = configured_len;
  } else if (wire_type >= 5U && wire_type <= 7U) {
    width = size_t{1U} << (wire_type - 5U);
  } else {
    return false;
  }

  return reader.begin_length_delimited(end, body_end, width);
}

bool begin_tlv_complex(Writer& writer, uint16_t data_id, size_t len, bool dynamic, size_t& length_position,
                       size_t& data_position) noexcept {
  uint8_t wire_type = 7U;

  if (!dynamic) {
    wire_type = 4U;
  } else if (len == 1U) {
    wire_type = 5U;
  } else if (len == 2U) {
    wire_type = 6U;
  }

  return write_tag(writer, wire_type, data_id) && writer.begin_length_delimited(length_position, data_position, len);
}

bool skip_tlv_value(Reader& reader, uint8_t wire_type, size_t configured_len, size_t end) noexcept {
  switch (wire_type) {
    case 0U:
      return reader.skip(sizeof(uint8_t), end);
    case 1U:
      return reader.skip(sizeof(uint16_t), end);
    case 2U:
      return reader.skip(sizeof(uint32_t), end);
    case 3U:
      return reader.skip(sizeof(uint64_t), end);
    case 4U: {
      size_t value_end = 0U;

      return reader.begin_length_delimited(end, value_end, configured_len) &&
             reader.skip(value_end - reader.position(), value_end);
    }
    case 5U:
    case 6U:
    case 7U: {
      const size_t width = size_t{1U} << (wire_type - 5U);

      size_t value_end = 0;

      return reader.begin_length_delimited(end, value_end, width) &&
             reader.skip(value_end - reader.position(), value_end);
    }
    default:
      return false;
  }
}

void report_check_available_failure() noexcept {
  std::cerr << "SOME/IP serialization rejected by check_available().\n";
}

bool prepare_destination(Bytes& des, size_t size, uint8_t offset) noexcept {
  if (des.is_owner() && des.offset() == offset && size <= des.capacity()) {
    if VUNLIKELY (!des.resize(size)) {
      return false;
    }
  } else {
    des = Bytes::create(size, offset);
  }

  return size == 0U || des.data() != nullptr;
}

}  // namespace detail

}  // namespace SomeipSerializer

}  // namespace vlink
