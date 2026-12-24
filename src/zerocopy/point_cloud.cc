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

#include "./zerocopy/point_cloud.h"

#ifdef VLINK_ENABLE_SIMD
#include <xsimd/xsimd.hpp>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vlink {

namespace zerocopy {

#if defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON)
template <bool ToVerticalT, typename T, size_t FieldsT, size_t PackT>
static void pc_transpose(uint8_t* dst, const uint8_t* src, size_t count) noexcept {
  static constexpr size_t kBlock = 16 / sizeof(T);
  static constexpr size_t kRows = std::max(kBlock, FieldsT);
  static constexpr size_t kStride = std::min<size_t>(PackT, 16);
  static constexpr size_t kWidth = FieldsT * sizeof(T);
  static constexpr size_t kExtra = 15 / PackT;
  using Batch = xsimd::make_sized_batch_t<T, kBlock>;
  using ByteBatch = xsimd::make_sized_batch_t<uint8_t, 16>;

  size_t p = 0;

  if constexpr (ToVerticalT && PackT == 24) {
    if (reinterpret_cast<uintptr_t>(dst) % 16 == sizeof(T)) {
      for (size_t f = 0; f < FieldsT; ++f) {
        std::memcpy(dst + f * count * sizeof(T), src + f * sizeof(T), sizeof(T));
      }

      ++p;
    }
  }

  for (; count - p >= kBlock + kExtra; p += kBlock) {
    Batch rows[kRows]{};

    for (size_t i = 0; i < (ToVerticalT ? kRows : FieldsT); ++i) {
      const size_t offset = ToVerticalT ? p * PackT + i * kStride : (i * count + p) * sizeof(T);
      rows[i] = xsimd::bitwise_cast<T>(ByteBatch::load_unaligned(src + offset));
    }

    if constexpr (PackT == 24) {
      using Outer = xsimd::batch_constant<uint64_t, typename Batch::arch_type, 0, 3>;
      using Inner = xsimd::batch_constant<uint64_t, typename Batch::arch_type, 1, 2>;
      const auto a = rows[0];
      const auto b = rows[1];
      const auto c = rows[2];

      if constexpr (ToVerticalT) {
        rows[0] = xsimd::shuffle(a, b, Outer{});
        rows[1] = xsimd::shuffle(a, c, Inner{});
        rows[2] = xsimd::shuffle(b, c, Outer{});
      } else {
        rows[0] = xsimd::zip_lo(a, b);
        rows[1] = xsimd::shuffle(c, a, Outer{});
        rows[2] = xsimd::zip_hi(b, c);
      }
    } else {
      xsimd::transpose(rows, rows + kBlock);
    }

    if constexpr (ToVerticalT && PackT > kWidth) {
      auto* extra = dst + kWidth * count + p * (PackT - kWidth);
      const auto low = xsimd::zip_lo(rows[FieldsT], rows[FieldsT + 1]);
      const auto high = xsimd::zip_hi(rows[FieldsT], rows[FieldsT + 1]);
      xsimd::bitwise_cast<uint8_t>(low).store_unaligned(extra);
      xsimd::bitwise_cast<uint8_t>(high).store_unaligned(extra + ByteBatch::size);
    }

    for (size_t i = 0; i < (ToVerticalT ? FieldsT : kRows); ++i) {
      const size_t offset = ToVerticalT ? (i * count + p) * sizeof(T) : p * PackT + i * kStride;
      xsimd::bitwise_cast<uint8_t>(rows[i]).store_unaligned(dst + offset);
    }
  }

  const size_t extra_begin = ToVerticalT ? p : 0;

  for (; p < count; ++p) {
    for (size_t f = 0; f < FieldsT; ++f) {
      const size_t row = p * PackT + f * sizeof(T);
      const size_t column = (f * count + p) * sizeof(T);
      std::memcpy(dst + (ToVerticalT ? column : row), src + (ToVerticalT ? row : column), sizeof(T));
    }
  }

  if constexpr (PackT > kWidth) {
    for (size_t i = extra_begin; i < count; ++i) {
      const size_t row = i * PackT + kWidth;
      const size_t column = kWidth * count + i * (PackT - kWidth);
      std::memcpy(dst + (ToVerticalT ? column : row), src + (ToVerticalT ? row : column), PackT - kWidth);
    }
  }
}
#endif

template <bool ToVerticalT>
static void pc_convert_vertical(uint8_t* dst, const uint8_t* src, size_t count, uint16_t pack, const uint16_t* offsets,
                                const uint8_t* sizes, size_t field_count, [[maybe_unused]] uint64_t size_num) noexcept {
  if VUNLIKELY (count == 1) {
    std::memcpy(dst, src, pack);

    return;
  }

#if defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON)
#if defined(__ANDROID__) && XSIMD_WITH_SSE2 && !XSIMD_WITH_AVX2
  if (size_num == 0x888 || (!ToVerticalT && (size_num == 0x222 || size_num == 0x2224))) {
    size_num = 0;
  }
#elif defined(__QNX__) && XSIMD_WITH_SSE2 && !XSIMD_WITH_AVX2
  if (ToVerticalT && size_num == 0x888) {
    size_num = 0;
  }
#endif

  switch (size_num) {
#if XSIMD_WITH_SSE2 || XSIMD_WITH_NEON64
    case 0x888:
      return pc_transpose<ToVerticalT, double, 3, 24>(dst, src, count);
#endif
    case 0x4444:
      return pc_transpose<ToVerticalT, float, 4, 16>(dst, src, count);
    case 0x444:
      return pc_transpose<ToVerticalT, float, 3, 12>(dst, src, count);
#if XSIMD_WITH_SSE2 || XSIMD_WITH_NEON64
    case 0x222:
      return pc_transpose<ToVerticalT, int16_t, 3, 6>(dst, src, count);
    case 0x2222:
      return pc_transpose<ToVerticalT, int16_t, 4, 8>(dst, src, count);
    case 0x2224:
      return pc_transpose<ToVerticalT, int16_t, 3, 10>(dst, src, count);
#endif
    default:
      break;
  }
#endif

  for (size_t f = 0; f < field_count; ++f) {
    const size_t row = offsets[f];
    const size_t column = count * row;
    auto* target = dst + (ToVerticalT ? column : row);
    const auto* source = src + (ToVerticalT ? row : column);
    const auto copy = [target, source, count, pack](size_t width) {
      for (size_t i = 0; i < count; ++i) {
        std::memcpy(target + i * (ToVerticalT ? width : pack), source + i * (ToVerticalT ? pack : width), width);
      }
    };

    switch (sizes[f]) {
      case 1:
        copy(1);
        break;
      case 2:
        copy(2);
        break;
      case 3:
        copy(3);
        break;
      case 4:
        copy(4);
        break;
      case 8:
        copy(8);
        break;
      default:
        copy(sizes[f]);
        break;
    }
  }
}

#if defined(__GNUC__) || defined(__clang__)
#define VLINK_POINT_CLOUD_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define VLINK_POINT_CLOUD_NOINLINE __declspec(noinline)
#else
#define VLINK_POINT_CLOUD_NOINLINE
#endif

namespace {

// PcVoxelSet
struct PcVoxelSet final {
  static constexpr uint64_t kEmptyKey = UINT64_MAX;
  static constexpr size_t kMinCapacity = 64U;
  static constexpr size_t kMinShrinkCapacity = 2048U;

  std::unique_ptr<uint64_t[]> slots;
  size_t capacity{0U};
  size_t mask{0U};
  size_t count{0U};
  size_t grow_at{0U};

  [[nodiscard]] static constexpr size_t max_load(size_t cap) noexcept { return (cap >> 1U) + (cap >> 3U); }

  [[nodiscard]] static size_t hash_key(uint64_t key) noexcept {
    key ^= key >> 33U;
    key *= UINT64_C(0xFF51AFD7ED558CCD);
    key ^= key >> 33U;

    return static_cast<size_t>(key);
  }

  [[nodiscard]] bool prepare(size_t reserve_n, size_t max_n) noexcept {
    if VUNLIKELY (capacity > kMinShrinkCapacity && (capacity >> 2U) > max_n) {
      slots.reset();
      capacity = 0U;
      mask = 0U;
      count = 0U;
      grow_at = 0U;
    }

    size_t need = kMinCapacity;

    while (need < (std::numeric_limits<size_t>::max() >> 1U) && max_load(need) < reserve_n) {
      need <<= 1U;
    }

    if (capacity < need) {
      auto next = std::unique_ptr<uint64_t[]>(new (std::nothrow) uint64_t[need]);

      if VUNLIKELY (!next) {
        return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      std::memset(next.get(), 0xFF, need * sizeof(uint64_t));
      slots = std::move(next);
      capacity = need;
      mask = need - 1U;
      grow_at = max_load(need);
    } else if (count > 0U) {
      std::memset(slots.get(), 0xFF, capacity * sizeof(uint64_t));
    }

    count = 0U;

    return true;
  }

  [[nodiscard]] VLINK_POINT_CLOUD_NOINLINE bool rehash() noexcept {
    if VUNLIKELY (capacity >= (std::numeric_limits<size_t>::max() >> 1U)) {
      return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    const size_t next_cap = capacity << 1U;
    auto next = std::unique_ptr<uint64_t[]>(new (std::nothrow) uint64_t[next_cap]);

    if VUNLIKELY (!next) {
      return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    std::memset(next.get(), 0xFF, next_cap * sizeof(uint64_t));

    const size_t next_mask = next_cap - 1U;
    uint64_t* const next_slots = next.get();
    const uint64_t* const old_slots = slots.get();

    for (size_t i = 0U; i < capacity; ++i) {
      const uint64_t key = old_slots[i];

      if (key == kEmptyKey) {
        continue;
      }

      size_t idx = hash_key(key) & next_mask;

      while (next_slots[idx] != kEmptyKey) {
        idx = (idx + 1U) & next_mask;
      }

      next_slots[idx] = key;
    }

    slots = std::move(next);
    capacity = next_cap;
    mask = next_mask;
    grow_at = max_load(next_cap);

    return true;
  }

  [[nodiscard]] int insert(uint64_t key) noexcept {
    if VUNLIKELY (count >= grow_at) {
      if VUNLIKELY (!rehash()) {
        return -1;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }
    }

    uint64_t* const table = slots.get();
    size_t idx = hash_key(key) & mask;

    for (;;) {
      const uint64_t current = table[idx];

      if (current == kEmptyKey) {
        table[idx] = key;
        ++count;
        return 1;
      }

      if (current == key) {
        return 0;
      }

      idx = (idx + 1U) & mask;
    }
  }
};

}  // namespace

#undef VLINK_POINT_CLOUD_NOINLINE

// PointCloud::Vector3f
PointCloud::Vector3f::Vector3f() noexcept { static_assert(sizeof(Vector3f) == 12, "Sizeof must be 12 bytes."); }

PointCloud::Vector3f::Vector3f(float _x, float _y, float _z) noexcept : x(_x), y(_y), z(_z) {}

std::ostream& operator<<(std::ostream& ostream, const PointCloud::Vector3f& v3f) noexcept {
  ostream << "(" << v3f.x << ", " << v3f.y << ", " << v3f.z << ")";

  return ostream;
}

// PointCloud::Vector3d
PointCloud::Vector3d::Vector3d() noexcept { static_assert(sizeof(Vector3d) == 24, "Sizeof must be 24 bytes."); }

PointCloud::Vector3d::Vector3d(double _x, double _y, double _z) noexcept : x(_x), y(_y), z(_z) {}

std::ostream& operator<<(std::ostream& ostream, const PointCloud::Vector3d& v3d) noexcept {
  ostream << "(" << v3d.x << ", " << v3d.y << ", " << v3d.z << ")";

  return ostream;
}

// PointCloud
PointCloud::PointCloud() noexcept { static_assert(sizeof(PointCloud) == 256, "Sizeof must be 256 bytes."); }

PointCloud::~PointCloud() noexcept {
  if (is_owner_ && data_ && capacity_ != 0) {
    Bytes::bytes_free(data_, capacity_);
  }
}

PointCloud::PointCloud(const PointCloud& target) noexcept { deep_copy(target); }

PointCloud::PointCloud(PointCloud&& target) noexcept { move_copy(target); }

PointCloud& PointCloud::operator=(const PointCloud& target) noexcept {
  if VUNLIKELY (this == &target) {
    return *this;
  }

  deep_copy(target);

  return *this;
}

PointCloud& PointCloud::operator=(PointCloud&& target) noexcept {
  if VUNLIKELY (this == &target) {
    return *this;
  }

  move_copy(target);

  return *this;
}

bool PointCloud::operator<<(const Bytes& bytes) noexcept {
  static constexpr size_t kMagicNumberBeginSize = sizeof(kMagicNumberBegin);
  static constexpr size_t kVersionSize = sizeof(kWireVersion);
  // static constexpr size_t kMagicNumberEndSize = sizeof(kMagicNumberEnd);

  if VUNLIKELY (!check_valid(bytes)) {
    return false;
  }

  if (is_owner_ && data_ && capacity_ != 0) {
    const auto current = reinterpret_cast<uintptr_t>(data_);
    const auto source = reinterpret_cast<uintptr_t>(bytes.data());

    if VUNLIKELY (source >= current && source - current < capacity_) {
      return false;
    }

    Bytes::bytes_free(data_, capacity_);
  }

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wclass-memaccess"
#if __GNUC__ >= 11
#pragma GCC diagnostic ignored "-Wstringop-overread"
#endif
#endif

  auto* target_ptr = reinterpret_cast<uint8_t*>(this);

  std::memcpy(target_ptr, bytes.data() + kMagicNumberBeginSize + kVersionSize, sizeof(PointCloud));

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

  is_owner_ = false;
  index_ = 0;
  data_ = const_cast<uint8_t*>(bytes.data() + kMagicNumberBeginSize + kVersionSize + sizeof(PointCloud));
  capacity_ = 0;

  uint8_t vertical_raw = 0;
  std::memcpy(&vertical_raw, &vertical_, sizeof(vertical_raw));

  if VUNLIKELY (vertical_raw > 1) {
    clear(true);

    return false;
  }

  vertical_ = (vertical_raw != 0);

  if (extent_ == 0) {
    downsample_ = 0;
  }

  static constexpr size_t kSerializedOverhead =
      kMagicNumberBeginSize + kVersionSize + sizeof(PointCloud) + sizeof(kMagicNumberEnd);

  if VUNLIKELY (pack_size_ == 0 && size_ != 0) {
    clear(true);

    return false;
  }

  if VUNLIKELY (pack_size_ != 0 && size_ > (std::numeric_limits<size_t>::max() - kSerializedOverhead) / pack_size_) {
    clear(true);

    return false;
  }

  if VUNLIKELY (bytes.size() != get_serialized_size()) {
    clear(true);

    return false;
  }

  std::array<uint16_t, 16> field_offsets{};
  std::array<uint8_t, 16> field_sizes{};
  std::array<uint8_t, 16> field_types{};
  size_t field_count = 0;

  if VLIKELY (pack_size_ != 0) {
    uint16_t field_offset = 0;
    bool leading_zero = true;

    for (int i = 15; i >= 0; --i) {
      uint8_t field_size = (protocol_.size_num >> (i * 4)) & 0xF;

      if (leading_zero && field_size == 0) {
        continue;
      }

      leading_zero = false;
      field_offsets[field_count] = field_offset;
      field_sizes[field_count] = field_size;
      field_types[field_count] = static_cast<uint8_t>((protocol_.type_num >> (i * 4)) & 0xF);
      ++field_count;
      field_offset += field_size;
    }

    if VUNLIKELY (field_offset != pack_size_) {
      clear(true);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

      return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }
  }

  if VUNLIKELY (extent_ != 0 &&
                (field_count < 3 || field_sizes[0] != sizeof(int16_t) || field_sizes[1] != sizeof(int16_t) ||
                 field_sizes[2] != sizeof(int16_t) || field_types[0] != kInt16Type || field_types[1] != kInt16Type ||
                 field_types[2] != kInt16Type)) {
    clear(true);

    return false;
  }

  if (vertical_ && size_ != 0 && pack_size_ != 0) {
    const uint8_t* payload = data_;

    capacity_ = size_ * pack_size_;
    data_ = Bytes::bytes_malloc(capacity_);

    if VUNLIKELY (!data_) {
      clear(true);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

      return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    is_owner_ = true;
    index_ = capacity_;

    pc_convert_vertical<false>(data_, payload, size_, pack_size_, field_offsets.data(), field_sizes.data(), field_count,
                               protocol_.size_num);
  }

  return true;
}

bool PointCloud::operator>>(Bytes& bytes) const noexcept {
  static constexpr size_t kMagicNumberBeginSize = sizeof(kMagicNumberBegin);
  static constexpr size_t kVersionSize = sizeof(kWireVersion);
  static constexpr size_t kMagicNumberEndSize = sizeof(kMagicNumberEnd);
  static constexpr size_t kPayloadOffset = kMagicNumberBeginSize + kVersionSize + sizeof(PointCloud);

  const size_t payload_size = size_ * pack_size_;
  const size_t serialized_size = get_serialized_size();

  if VUNLIKELY (serialized_size < payload_size) {
    return false;
  }

  const bool resize = bytes.size() != serialized_size;

  if (data_ && payload_size != 0 && (resize ? bytes.is_owner() : vertical_)) {
    const auto source = reinterpret_cast<uintptr_t>(data_);
    const auto output = reinterpret_cast<uintptr_t>(resize ? bytes.real_data() : bytes.data());
    const size_t output_size = resize ? bytes.capacity() + bytes.offset() : bytes.size();

    if VUNLIKELY ((source >= output && source - output < output_size) ||
                  (vertical_ && output > source && output - source < payload_size)) {
      return false;
    }
  }

  if (resize) {
    if VUNLIKELY (bytes.is_loaned()) {
      return false;
    }

    if (bytes.is_owner() && bytes.offset() == 0U && bytes.capacity() >= serialized_size) {
      if VUNLIKELY (!bytes.resize(serialized_size)) {
        return false;
      }
    } else {
      bytes = Bytes::create(serialized_size);

      if VUNLIKELY (bytes.empty()) {
        return false;
      }
    }
  }

  if (!vertical_ && data_ && payload_size != 0 && data_ != bytes.data() + kPayloadOffset) {
    std::memmove(bytes.data() + kPayloadOffset, data_, payload_size);
  }

  std::memcpy(bytes.data(), &kMagicNumberBegin, kMagicNumberBeginSize);

  std::memcpy(bytes.data() + kMagicNumberBeginSize, &kWireVersion, kVersionSize);

  // NOLINTNEXTLINE(bugprone-undefined-memory-manipulation)
  std::memcpy(bytes.data() + kMagicNumberBeginSize + kVersionSize, this, sizeof(PointCloud));

  const auto data_offset = reinterpret_cast<const uint8_t*>(&data_) - reinterpret_cast<const uint8_t*>(this);
  const size_t data_pointer_size = sizeof(data_);
  std::memset(bytes.data() + kMagicNumberBeginSize + kVersionSize + data_offset, 0, data_pointer_size);

  if (vertical_ && data_ != nullptr && size_ != 0 && pack_size_ != 0) {
    std::array<uint16_t, 16> field_offsets{};
    std::array<uint8_t, 16> field_sizes{};
    size_t field_count = 0;
    uint16_t field_offset = 0;
    bool leading_zero = true;

    for (int i = 15; i >= 0; --i) {
      uint8_t field_size = (protocol_.size_num >> (i * 4)) & 0xF;

      if (leading_zero && field_size == 0) {
        continue;
      }

      leading_zero = false;
      field_offsets[field_count] = field_offset;
      field_sizes[field_count] = field_size;
      ++field_count;

      field_offset += field_size;
    }

    pc_convert_vertical<true>(bytes.data() + kPayloadOffset, data_, size_, pack_size_, field_offsets.data(),
                              field_sizes.data(), field_count, protocol_.size_num);
  }

  std::memcpy(bytes.data() + kPayloadOffset + payload_size, &kMagicNumberEnd, kMagicNumberEndSize);

  return true;
}

bool PointCloud::check_valid(const Bytes& bytes) noexcept {
  static constexpr size_t kMagicNumberBeginSize = sizeof(kMagicNumberBegin);
  static constexpr size_t kVersionSize = sizeof(kWireVersion);
  static constexpr size_t kMagicNumberEndSize = sizeof(kMagicNumberEnd);

  if VUNLIKELY (bytes.size() < kMagicNumberBeginSize + kVersionSize + sizeof(PointCloud) + kMagicNumberEndSize) {
    return false;
  }

  uint32_t check_magic = 0;

  std::memcpy(&check_magic, bytes.begin(), kMagicNumberBeginSize);

  if VUNLIKELY (check_magic != kMagicNumberBegin) {
    return false;
  }

  uint32_t wire_version = 0;
  std::memcpy(&wire_version, bytes.data() + kMagicNumberBeginSize, kVersionSize);

  if VUNLIKELY (version_major(wire_version) != version_major(kWireVersion)) {
    return false;
  }

  std::memcpy(&check_magic, bytes.end() - kMagicNumberEndSize, kMagicNumberEndSize);

  if VUNLIKELY (check_magic != kMagicNumberEnd) {
    return false;
  }

  return true;
}

bool PointCloud::is_valid() const noexcept { return data_ != nullptr && size_ != 0 && pack_size_ != 0; }

bool PointCloud::shallow_copy(const PointCloud& target) noexcept {
  if VUNLIKELY (this == &target) {
    return false;
  }

  if (is_owner_ && data_ && capacity_ != 0) {
    const auto current = reinterpret_cast<uintptr_t>(data_);
    const auto source = reinterpret_cast<uintptr_t>(target.data_);

    if VUNLIKELY (source >= current && source - current < capacity_) {
      return false;
    }

    Bytes::bytes_free(data_, capacity_);
  }

  header = target.header;
  capacity_ = 0;
  size_ = target.size_;
  reserved_buf_ = target.reserved_buf_;
  reserved_buf2_ = target.reserved_buf2_;
  reserved_buf3_ = target.reserved_buf3_;
  downsample_ = target.downsample_;
  extent_ = target.extent_;
  vertical_ = target.vertical_;
  pack_size_ = target.pack_size_;
  is_owner_ = false;
  index_ = target.index_;
  data_ = target.data_;

  protocol_.size_num = target.protocol_.size_num;
  protocol_.type_num = target.protocol_.type_num;
  std::memcpy(protocol_.names, target.protocol_.names, sizeof(protocol_.names));

  return true;
}

bool PointCloud::deep_copy(const PointCloud& target) noexcept {
  if VUNLIKELY (target.pack_size_ != 0 && target.size_ > std::numeric_limits<size_t>::max() / target.pack_size_) {
    return false;
  }

  const size_t target_size = target.size_ * target.pack_size_;

  if (data_ && is_owner_ && target.data_ && capacity_ != 0 && capacity_ >= target_size) {
    const auto current = reinterpret_cast<uintptr_t>(data_);
    const auto source = reinterpret_cast<uintptr_t>(target.data_);

    if VUNLIKELY (source >= current && source - current < capacity_) {
      return false;
    }

    header = target.header;
    size_ = target.size_;
    reserved_buf_ = target.reserved_buf_;
    reserved_buf2_ = target.reserved_buf2_;
    reserved_buf3_ = target.reserved_buf3_;
    downsample_ = target.downsample_;
    extent_ = target.extent_;
    vertical_ = target.vertical_;
    pack_size_ = target.pack_size_;
    index_ = target_size;

    protocol_.size_num = target.protocol_.size_num;
    protocol_.type_num = target.protocol_.type_num;
    std::memcpy(protocol_.names, target.protocol_.names, sizeof(protocol_.names));

    if (target_size != 0) {
      std::memcpy(data_, target.data_, target_size);
    }

    return true;
  }

  if VUNLIKELY (!shallow_copy(target)) {
    return false;
  }

  if VLIKELY (data_ != nullptr && target_size != 0) {
    auto* target_data = data_;
    capacity_ = target_size;
    data_ = Bytes::bytes_malloc(capacity_);

    if VUNLIKELY (!data_) {
      capacity_ = 0;
      size_ = 0;
      index_ = 0;
      return false;
    }

    std::memcpy(data_, target_data, capacity_);
    index_ = target_size;
    is_owner_ = true;
  } else {
    data_ = nullptr;
  }

  return true;
}

bool PointCloud::move_copy(PointCloud& target) noexcept {
  if VUNLIKELY (!shallow_copy(target)) {
    return false;
  }

  is_owner_ = target.is_owner_;
  capacity_ = target.capacity_;

  target.capacity_ = 0;
  target.size_ = 0;
  target.reserved_buf_ = 0;
  target.reserved_buf2_ = 0;
  target.reserved_buf3_ = 0;
  target.downsample_ = 0;
  target.extent_ = 0;
  target.vertical_ = false;
  target.pack_size_ = 0;
  target.is_owner_ = false;
  target.index_ = 0;
  target.data_ = nullptr;

  target.protocol_.size_num = 0;
  target.protocol_.type_num = 0;
  std::memset(&target.protocol_.names, 0, sizeof(protocol_.names));

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wclass-memaccess"
#if __GNUC__ >= 11
#pragma GCC diagnostic ignored "-Wstringop-overread"
#endif
#endif

  std::memset(&target.header, 0, sizeof(header));

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

  return true;
}

size_t PointCloud::get_serialized_size() const noexcept {
  static constexpr size_t kMagicNumberBeginSize = sizeof(kMagicNumberBegin);
  static constexpr size_t kVersionSize = sizeof(kWireVersion);
  static constexpr size_t kMagicNumberEndSize = sizeof(kMagicNumberEnd);

  return kMagicNumberBeginSize + kVersionSize + sizeof(PointCloud) + (size_ * pack_size_) + kMagicNumberEndSize;
}

PointCloud::KeyMap PointCloud::get_key_map(KeyList* key_list) const noexcept {
  auto target_key_list = protocol_.get_key_list();

  KeyMap map;
  map.reserve(target_key_list.size());

  uint16_t index = 0;

  for (const auto& key : target_key_list) {
    map.try_emplace(key.name, index);

    index += key.size;
  }

  if (key_list) {
    if (extent_ != 0) {
      for (size_t i = 0; i < target_key_list.size() && i < 3; ++i) {
        if (target_key_list[i].type == kInt16Type && target_key_list[i].size == sizeof(int16_t)) {
          target_key_list[i].type = kFloatType;
        }
      }
    }

    *key_list = std::move(target_key_list);
  }

  return map;
}

PointCloud::KeyList PointCloud::get_key_list() const noexcept {
  auto key_list = protocol_.get_key_list();

  if (extent_ != 0) {
    for (size_t i = 0; i < key_list.size() && i < 3; ++i) {
      if (key_list[i].type == kInt16Type && key_list[i].size == sizeof(int16_t)) {
        key_list[i].type = kFloatType;
      }
    }
  }

  return key_list;
}

size_t PointCloud::size() const noexcept { return size_; }

size_t PointCloud::pack_size() const noexcept { return pack_size_; }

bool PointCloud::is_owner() const noexcept { return is_owner_; }

uint16_t PointCloud::get_extent() const noexcept { return extent_; }

bool PointCloud::get_vertical() const noexcept { return vertical_; }

void PointCloud::set_vertical(bool vertical) noexcept { vertical_ = vertical; }

uint8_t PointCloud::get_downsample() const noexcept { return downsample_; }

bool PointCloud::downsample(uint8_t level) noexcept {
  if (level == 0) {
    downsample_ = 0;

    return true;
  }

  if VUNLIKELY (extent_ == 0) {
    return false;
  }

  if VUNLIKELY (!is_owner_ || !data_ || pack_size_ < (sizeof(int16_t) * 3)) {
    return false;
  }

  if VUNLIKELY (size_ <= 1U) {
    downsample_ = level;

    return true;
  }

  const uint32_t v_q = (static_cast<uint32_t>(level) * 128U + 127U) / 255U;
  const size_t reserve_n =
      (v_q == 1U) ? size_ : std::max(std::min<size_t>(size_, 1024U), size_ / std::min<size_t>(v_q, 8U));
  const uint16_t ps = pack_size_;

  thread_local PcVoxelSet seen;
  PcVoxelSet* const voxels = &seen;

  if VUNLIKELY (!voxels->prepare(reserve_n, size_)) {
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  uint8_t* const data = data_;
  size_t w = 0;
  size_t r = 0;
  uint64_t last = UINT64_MAX;

  const auto keep = [data, voxels, &w](const uint8_t* src, size_t index, uint64_t key, size_t stride) noexcept {
    const int inserted = voxels->insert(key);

    if VUNLIKELY (inserted < 0) {
      return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if (inserted > 0) {
      if (w != index) {
        std::memcpy(data + w * stride, src, stride);
      }

      ++w;
    }

    return true;
  };

  if (Bytes::is_little_endian() && (v_q & (v_q - 1U)) == 0) {
    const uint64_t mask = UINT64_C(0x100010001) * (65536U - v_q);

    if (ps == 8) {
      for (; r < size_; ++r) {
        const auto* src = data + r * 8;
        uint64_t key = 0;
        std::memcpy(&key, src, sizeof(key));
        key &= mask;

        if (key == last) {
#if defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON64)
          using Batch = xsimd::batch<uint64_t>;

          while (r + Batch::size < size_) {
            uint64_t keys[Batch::size];
            std::memcpy(keys, data + (r + 1) * 8, sizeof(keys));

            if (!xsimd::all((Batch::load_unaligned(keys) & mask) == key)) {
              break;
            }

            r += Batch::size;
          }
#endif

          continue;
        }

        last = key;

        if VUNLIKELY (!keep(src, r, key, 8)) {
          return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }
      }
    } else if (ps == 6) {
      for (; r < size_ - 1; ++r) {
        const auto* src = data + r * 6;
        uint64_t key = 0;
        std::memcpy(&key, src, sizeof(key));
        key &= mask;

        if (key == last) {
#if defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON64)
          using ByteBatch = xsimd::make_sized_batch_t<uint8_t, 16>;

          while (r + 3 < size_) {
            const auto raw = ByteBatch::load_unaligned(data + (r + 1) * 6);
            const auto shifted = xsimd::slide_right<6>(raw);
            const auto pair = xsimd::zip_lo(xsimd::bitwise_cast<uint64_t>(raw), xsimd::bitwise_cast<uint64_t>(shifted));

            if (!xsimd::all((pair & mask) == key)) {
              break;
            }

            r += 2;
          }
#endif

          continue;
        }

        last = key;

        if VUNLIKELY (!keep(src, r, key, 6)) {
          return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }
      }
    } else {
      for (; r < size_ - 1; ++r) {
        const auto* src = data + r * ps;
        uint64_t key = 0;
        std::memcpy(&key, src, sizeof(key));
        key &= mask;

        if (std::exchange(last, key) != key) {
          if VUNLIKELY (!keep(src, r, key, ps)) {
            return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
          }
        }
      }
    }

    for (; r < size_; ++r) {
      const auto* src = data + r * ps;
      uint64_t key = 0;
      std::memcpy(&key, src, 6);
      key &= mask;

      if (std::exchange(last, key) != key) {
        if VUNLIKELY (!keep(src, r, key, ps)) {
          return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
        }
      }
    }
  }

  const uint32_t bias = ((32768U + v_q - 1U) / v_q) * v_q;
  const uint64_t inv = ((UINT64_C(1) << 32) + v_q - 1U) / v_q;

  for (; r < size_; ++r) {
    const uint8_t* src = data + (r * ps);

    int16_t qx = 0;
    int16_t qy = 0;
    int16_t qz = 0;

    std::memcpy(&qx, src, sizeof(int16_t));
    std::memcpy(&qy, src + sizeof(int16_t), sizeof(int16_t));
    std::memcpy(&qz, src + (sizeof(int16_t) * 2), sizeof(int16_t));

    const uint64_t kx = (static_cast<uint64_t>(static_cast<int32_t>(qx) + static_cast<int32_t>(bias)) * inv) >> 32;
    const uint64_t ky = (static_cast<uint64_t>(static_cast<int32_t>(qy) + static_cast<int32_t>(bias)) * inv) >> 32;
    const uint64_t kz = (static_cast<uint64_t>(static_cast<int32_t>(qz) + static_cast<int32_t>(bias)) * inv) >> 32;
    const uint64_t key = (kx << 42) | (ky << 21) | kz;

    if (std::exchange(last, key) != key) {
      if VUNLIKELY (!keep(src, r, key, ps)) {
        return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }
    }
  }

  size_ = w;
  index_ = w * ps;
  downsample_ = level;

  return true;
}

uint64_t PointCloud::get_protocol_size_num() const noexcept { return protocol_.size_num; }

uint64_t PointCloud::get_protocol_type_num() const noexcept { return protocol_.type_num; }

std::string PointCloud::get_protocol_size_str() const noexcept { return protocol_.get_size_for_print(); }

std::string PointCloud::get_protocol_name_str() const noexcept {
  return std::string(protocol_.names, ::strnlen(protocol_.names, sizeof(protocol_.names)));
}

std::string PointCloud::get_protocol_type_str() const noexcept {
  if (extent_ == 0) {
    return protocol_.get_type_for_print();
  }

  auto key_list = protocol_.get_key_list();

  std::string print_str;

  for (size_t i = 0; i < key_list.size(); ++i) {
    const auto& key = key_list[i];
    uint8_t type = key.type;

    if (i < 3 && key.type == kInt16Type && key.size == sizeof(int16_t)) {
      type = kFloatType;
    }

    if (!print_str.empty()) {
      print_str += ',';
    }

    switch (type) {
      case kBoolType:
        print_str += "bool";
        break;
      case kInt8Type:
        print_str += "int8";
        break;
      case kUint8Type:
        print_str += "uint8";
        break;
      case kInt16Type:
        print_str += "int16";
        break;
      case kUint16Type:
        print_str += "uint16";
        break;
      case kInt32Type:
        print_str += "int32";
        break;
      case kUint32Type:
        print_str += "uint32";
        break;
      case kInt64Type:
        print_str += "int64";
        break;
      case kUint64Type:
        print_str += "uint64";
        break;
      case kFloatType:
        print_str += "float";
        break;
      case kDoubleType:
        print_str += "double";
        break;
      default:
        break;
    }
  }

  return print_str;
}

const uint8_t* PointCloud::get_internal_data() const noexcept { return data_; }

size_t PointCloud::get_reserved_size() const noexcept {
  if (pack_size_ == 0) {
    return 0;
  }

  return capacity_ / pack_size_;
}

bool PointCloud::unpack_xyz(uint8_t* dst, size_t offset, size_t count) const noexcept {
  static constexpr size_t kPacked = 3 * sizeof(int16_t);
  static constexpr size_t kUnpacked = 3 * sizeof(float);

  if VUNLIKELY (!dst || !data_ || extent_ == 0 || pack_size_ < kPacked || offset > size_ || count > size_ - offset) {
    return false;
  }

  const auto* src = data_ + offset * pack_size_;
  const double scale = static_cast<double>(extent_) * (1.0 / 32767.0);
  const auto decode = [scale](uint8_t* output, const uint8_t* input) {
    int16_t packed = 0;
    std::memcpy(&packed, input, sizeof(packed));
    const auto value = static_cast<float>(static_cast<double>(packed) * scale);
    std::memcpy(output, &value, sizeof(value));
  };

  if (pack_size_ != kPacked) {
    const auto unpack = [src, dst, count, &decode](size_t extra) {
      for (size_t i = 0; i < count; ++i) {
        const auto* input = src + i * (kPacked + extra);
        auto* output = dst + i * (kUnpacked + extra);

        for (size_t axis = 0; axis < 3; ++axis) {
          decode(output + axis * sizeof(float), input + axis * sizeof(int16_t));
        }

        std::memcpy(output + kUnpacked, input + kPacked, extra);
      }
    };

    const size_t extra = pack_size_ - kPacked;

    if (extra == 2) {
      unpack(2);
    } else if (extra == 4) {
      unpack(4);
    } else {
      unpack(extra);
    }

    return true;
  }

  const size_t coordinates = count * 3;
  size_t i = 0;

#if defined(VLINK_ENABLE_SIMD) && XSIMD_WITH_AVX2
  using Batch = xsimd::batch<double>;

  for (; coordinates - i >= Batch::size; i += Batch::size) {
    int16_t packed[Batch::size];
    float values[Batch::size];
    std::memcpy(packed, src + i * sizeof(int16_t), sizeof(packed));
    (Batch::load_unaligned(packed) * scale).store_unaligned(values);
    std::memcpy(dst + i * sizeof(float), values, sizeof(values));
  }
#endif

  for (; i < coordinates; ++i) {
    decode(dst + i * sizeof(float), src + i * sizeof(int16_t));
  }

  return true;
}

bool PointCloud::get_value_v3f(float& x, float& y, float& z, size_t loop_index) const noexcept {
  if (extent_ != 0) {
    if VUNLIKELY (!data_ || loop_index >= size_ || pack_size_ < sizeof(int16_t) * 3) {
      return false;
    }

    const uint8_t* base = data_ + (loop_index * pack_size_);

    int16_t qx = 0;
    int16_t qy = 0;
    int16_t qz = 0;

    std::memcpy(&qx, base, sizeof(int16_t));
    std::memcpy(&qy, base + sizeof(int16_t), sizeof(int16_t));
    std::memcpy(&qz, base + (sizeof(int16_t) * 2), sizeof(int16_t));

    static constexpr double kInvQuantMax = 1.0 / 32767.0;
    const double scale = static_cast<double>(extent_) * kInvQuantMax;

    x = static_cast<float>(static_cast<double>(qx) * scale);
    y = static_cast<float>(static_cast<double>(qy) * scale);
    z = static_cast<float>(static_cast<double>(qz) * scale);

    return true;
  }

  if VUNLIKELY (!data_ || loop_index >= size_ || pack_size_ < sizeof(float) * 3) {
    return false;
  }

  std::memcpy(&x, data_ + (loop_index * pack_size_), sizeof(float));
  std::memcpy(&y, data_ + (loop_index * pack_size_) + sizeof(float), sizeof(float));
  std::memcpy(&z, data_ + (loop_index * pack_size_) + sizeof(float) + sizeof(float), sizeof(float));

  return true;
}

bool PointCloud::get_value_v3f(Vector3f& v3f, size_t loop_index) const noexcept {
  if (extent_ != 0) {
    return get_value_v3f(v3f.x, v3f.y, v3f.z, loop_index);
  }

  if VUNLIKELY (!data_ || loop_index >= size_ || pack_size_ < sizeof(float) * 3) {
    return false;
  }

  std::memcpy(&v3f, data_ + (loop_index * pack_size_), sizeof(float) * 3);

  return true;
}

PointCloud::Vector3f PointCloud::get_value_v3f(size_t loop_index) const noexcept {
  PointCloud::Vector3f v3f;

  get_value_v3f(v3f, loop_index);

  return v3f;
}

bool PointCloud::get_value_v3d(double& x, double& y, double& z, size_t loop_index) const noexcept {
  if (extent_ != 0) {
    if VUNLIKELY (!data_ || loop_index >= size_ || pack_size_ < sizeof(int16_t) * 3) {
      return false;
    }

    const uint8_t* base = data_ + (loop_index * pack_size_);

    int16_t qx = 0;
    int16_t qy = 0;
    int16_t qz = 0;

    std::memcpy(&qx, base, sizeof(int16_t));
    std::memcpy(&qy, base + sizeof(int16_t), sizeof(int16_t));
    std::memcpy(&qz, base + (sizeof(int16_t) * 2), sizeof(int16_t));

    const auto extent = static_cast<double>(extent_);

    x = static_cast<double>(qx) * extent / 32767.0;
    y = static_cast<double>(qy) * extent / 32767.0;
    z = static_cast<double>(qz) * extent / 32767.0;

    return true;
  }

  if VUNLIKELY (!data_ || loop_index >= size_ || pack_size_ < sizeof(double) * 3) {
    return false;
  }

  std::memcpy(&x, data_ + (loop_index * pack_size_), sizeof(double));
  std::memcpy(&y, data_ + (loop_index * pack_size_) + sizeof(double), sizeof(double));
  std::memcpy(&z, data_ + (loop_index * pack_size_) + sizeof(double) + sizeof(double), sizeof(double));

  return true;
}

bool PointCloud::get_value_v3d(Vector3d& v3d, size_t loop_index) const noexcept {
  if (extent_ != 0) {
    return get_value_v3d(v3d.x, v3d.y, v3d.z, loop_index);
  }

  if VUNLIKELY (!data_ || loop_index >= size_ || pack_size_ < sizeof(double) * 3) {
    return false;
  }

  std::memcpy(&v3d, data_ + (loop_index * pack_size_), sizeof(double) * 3);

  return true;
}

PointCloud::Vector3d PointCloud::get_value_v3d(size_t loop_index) const noexcept {
  PointCloud::Vector3d v3d;

  get_value_v3d(v3d, loop_index);

  return v3d;
}

double PointCloud::get_value_for_double_float(size_t loop_index, uint16_t offset, uint8_t type) const noexcept {
  switch (type) {
    case kBoolType:
      return get_value<bool>(loop_index, offset) ? 1.0 : 0.0;
    case kInt8Type:
      return get_value<int8_t>(loop_index, offset);
    case kUint8Type:
      return get_value<uint8_t>(loop_index, offset);
    case kInt16Type:
      return get_value<int16_t>(loop_index, offset);
    case kUint16Type:
      return get_value<uint16_t>(loop_index, offset);
    case kInt32Type:
      return get_value<int32_t>(loop_index, offset);
    case kUint32Type:
      return get_value<uint32_t>(loop_index, offset);
    case kInt64Type:
      return get_value<int64_t>(loop_index, offset);
    case kUint64Type:
      return get_value<uint64_t>(loop_index, offset);
    case kFloatType:
      return get_value<float>(loop_index, offset);
    case kDoubleType:
      return get_value<double>(loop_index, offset);
    default:
      return 0;
  }
}

double PointCloud::get_value_for_double_float(size_t loop_index, KeyMap& key_map, std::string_view key,
                                              uint8_t type) const noexcept {
  switch (type) {
    case kBoolType:
      return get_value<bool>(loop_index, key_map, key) ? 1.0 : 0.0;
    case kInt8Type:
      return get_value<int8_t>(loop_index, key_map, key);
    case kUint8Type:
      return get_value<uint8_t>(loop_index, key_map, key);
    case kInt16Type:
      return get_value<int16_t>(loop_index, key_map, key);
    case kUint16Type:
      return get_value<uint16_t>(loop_index, key_map, key);
    case kInt32Type:
      return get_value<int32_t>(loop_index, key_map, key);
    case kUint32Type:
      return get_value<uint32_t>(loop_index, key_map, key);
    case kInt64Type:
      return get_value<int64_t>(loop_index, key_map, key);
    case kUint64Type:
      return get_value<uint64_t>(loop_index, key_map, key);
    case kFloatType:
      return get_value<float>(loop_index, key_map, key);
    case kDoubleType:
      return get_value<double>(loop_index, key_map, key);
    default:
      return 0;
  }
}

std::string PointCloud::get_value_for_print(size_t loop_index, uint16_t offset, uint8_t type) const noexcept {
  switch (type) {
    case kBoolType:
      return get_value<bool>(loop_index, offset) ? "true" : "false";
    case kInt8Type:
      return std::to_string(get_value<int8_t>(loop_index, offset));
    case kUint8Type:
      return std::to_string(get_value<uint8_t>(loop_index, offset));
    case kInt16Type:
      return std::to_string(get_value<int16_t>(loop_index, offset));
    case kUint16Type:
      return std::to_string(get_value<uint16_t>(loop_index, offset));
    case kInt32Type:
      return std::to_string(get_value<int32_t>(loop_index, offset));
    case kUint32Type:
      return std::to_string(get_value<uint32_t>(loop_index, offset));
    case kInt64Type:
      return std::to_string(get_value<int64_t>(loop_index, offset));
    case kUint64Type:
      return std::to_string(get_value<uint64_t>(loop_index, offset));
    case kFloatType:
      return std::to_string(get_value<float>(loop_index, offset));
    case kDoubleType:
      return std::to_string(get_value<double>(loop_index, offset));
    default:
      return std::string();
  }
}

std::string PointCloud::get_value_for_print(size_t loop_index, KeyMap& key_map, std::string_view key,
                                            uint8_t type) const noexcept {
  switch (type) {
    case kBoolType:
      return get_value<bool>(loop_index, key_map, key) ? "true" : "false";
    case kInt8Type:
      return std::to_string(get_value<int8_t>(loop_index, key_map, key));
    case kUint8Type:
      return std::to_string(get_value<uint8_t>(loop_index, key_map, key));
    case kInt16Type:
      return std::to_string(get_value<int16_t>(loop_index, key_map, key));
    case kUint16Type:
      return std::to_string(get_value<uint16_t>(loop_index, key_map, key));
    case kInt32Type:
      return std::to_string(get_value<int32_t>(loop_index, key_map, key));
    case kUint32Type:
      return std::to_string(get_value<uint32_t>(loop_index, key_map, key));
    case kInt64Type:
      return std::to_string(get_value<int64_t>(loop_index, key_map, key));
    case kUint64Type:
      return std::to_string(get_value<uint64_t>(loop_index, key_map, key));
    case kFloatType:
      return std::to_string(get_value<float>(loop_index, key_map, key));
    case kDoubleType:
      return std::to_string(get_value<double>(loop_index, key_map, key));
    default:
      return std::string();
  }
}

bool PointCloud::create(size_t size, uint64_t size_num, uint64_t type_num, std::string_view key_str, uint16_t extent,
                        bool vertical) noexcept {
  if VUNLIKELY (!Protocol::check_valid(size_num, key_str)) {
    return false;
  }

  Protocol new_protocol{};
  new_protocol.size_num = size_num;
  std::memset(new_protocol.names, 0, sizeof(new_protocol.names));
  std::memcpy(new_protocol.names, key_str.data(), key_str.size());
  new_protocol.type_num = type_num;

  if (extent != 0) {
    PointCloud protocol_probe;
    protocol_probe.protocol_ = new_protocol;

    if VUNLIKELY (!protocol_probe.compress_protocol_xyz()) {
      return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    new_protocol = protocol_probe.protocol_;
  }

  const size_t new_pack_size = new_protocol.get_pack_size();

  if VUNLIKELY (new_pack_size != 0 && size > std::numeric_limits<size_t>::max() / new_pack_size) {
    return false;
  }

  size_ = 0;
  index_ = 0;

  protocol_ = new_protocol;
  extent_ = extent;
  vertical_ = vertical;
  downsample_ = 0;
  pack_size_ = new_pack_size;

  const size_t new_capacity = size * pack_size_;

  if (is_owner_ && data_ && capacity_ != 0) {
    if VLIKELY (capacity_ == new_capacity) {
      return true;
    }

    Bytes::bytes_free(data_, capacity_);
  }

  data_ = nullptr;
  is_owner_ = false;
  capacity_ = new_capacity;

  if VLIKELY (capacity_ != 0) {
    data_ = Bytes::bytes_malloc(capacity_);

    if VUNLIKELY (!data_) {
      capacity_ = 0;
      return false;
    }

    is_owner_ = true;
  }

  return true;
}

bool PointCloud::fill_v3f(const Vector3f* points, size_t _size) noexcept { return fill_xyz(points, _size); }

bool PointCloud::fill_v3d(const Vector3d* points, size_t _size) noexcept { return fill_xyz(points, _size); }

void PointCloud::clear(bool force) noexcept {
  if (force) {
    if (is_owner_ && data_ && capacity_ != 0) {
      Bytes::bytes_free(data_, capacity_);
    }

    pack_size_ = 0;
    capacity_ = 0;
    data_ = nullptr;
    reserved_buf_ = 0;
    reserved_buf2_ = 0;
    reserved_buf3_ = 0;
    extent_ = 0;
    vertical_ = false;
    is_owner_ = false;

    protocol_.size_num = 0;
    std::memset(protocol_.names, 0, sizeof(protocol_.names));
    protocol_.type_num = 0;

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wclass-memaccess"
#if __GNUC__ >= 11
#pragma GCC diagnostic ignored "-Wstringop-overread"
#endif
#endif

    std::memset(&header, 0, sizeof(header));

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
  }

  size_ = 0;
  index_ = 0;
  downsample_ = 0;
}

// PointCloud::Protocol
bool PointCloud::Protocol::check_valid(uint64_t _size_num, std::string_view _names) noexcept {
  if VUNLIKELY (_size_num == 0 || _names.empty() || _names.size() > sizeof(names)) {
    return false;
  }

  uint16_t num_count = 0;
  uint16_t key_count = 0;

  do {
    num_count++;
    _size_num >>= 4;
  } while (_size_num != 0);

  for (auto c : _names) {
    if (c == ',') {
      ++key_count;
    }
  }

  if (!_names.empty()) {
    ++key_count;
  }

  if VUNLIKELY (key_count != num_count || key_count < 3 || key_count > 16) {
    return false;
  }

  return true;
}

std::string PointCloud::Protocol::get_names(const std::vector<std::string>& keys) noexcept {
  size_t total_size = 0U;

  for (const auto& key : keys) {
    if VUNLIKELY (key.empty() || key.find(',') != std::string::npos) {
      return std::string();
    }

    total_size += key.size();
  }

  if (keys.size() > 1U) {
    total_size += keys.size() - 1U;
  }

  if VUNLIKELY (total_size > sizeof(names)) {
    return std::string();
  }

  std::string key_str;
  key_str.reserve(total_size);

  for (const auto& key : keys) {
    if (!key_str.empty()) {
      key_str += ',';
    }

    key_str += key;
  }

  return key_str;
}

PointCloud::KeyList PointCloud::Protocol::get_key_list() const noexcept {
  KeyList key_list;
  key_list.reserve(16);

  uint64_t temp_size_num = size_num;
  uint64_t temp_type_num = type_num;

  const std::string_view name_view(names, ::strnlen(names, sizeof(names)));
  size_t name_pos = 0;
  bool has_more_names = !name_view.empty();

  bool leading_zero = true;

  for (int i = 15; i >= 0; --i) {
    uint8_t size_nibble = (temp_size_num >> (i * 4)) & 0xF;
    uint8_t type_nibble = (temp_type_num >> (i * 4)) & 0xF;

    if (leading_zero && size_nibble == 0) {
      continue;
    }

    leading_zero = false;

    if VUNLIKELY (!has_more_names) {
      break;
    }

    const size_t comma_pos = name_view.find(',', name_pos);
    const std::string_view token = (comma_pos == std::string_view::npos)
                                       ? name_view.substr(name_pos)
                                       : name_view.substr(name_pos, comma_pos - name_pos);

    if (comma_pos == std::string_view::npos) {
      has_more_names = false;
    } else {
      name_pos = comma_pos + 1;
      has_more_names = name_pos < name_view.size();
    }

    Key key;
    key.size = size_nibble;
    key.type = type_nibble;
    key.name.assign(token.data(), token.size());

    key_list.emplace_back(std::move(key));
  }

  return key_list;
}

std::string PointCloud::Protocol::get_size_for_print() const noexcept {
  bool leading_zero = true;

  uint64_t temp_size_num = size_num;

  std::string print_str;

  for (int i = 15; i >= 0; --i) {
    uint8_t size_nibble = (temp_size_num >> (i * 4)) & 0xF;

    if (leading_zero && size_nibble == 0) {
      continue;
    }

    leading_zero = false;

    if (!print_str.empty()) {
      print_str += ',';
    }

    print_str += std::to_string(size_nibble);
  }

  return print_str;
}

std::string PointCloud::Protocol::get_type_for_print() const noexcept {
  bool leading_zero = true;

  uint64_t temp_type_num = type_num;

  std::string print_str;

  for (int i = 15; i >= 0; --i) {
    uint8_t type_nibble = (temp_type_num >> (i * 4)) & 0xF;

    if (leading_zero && type_nibble == 0) {
      continue;
    }

    leading_zero = false;

    if (!print_str.empty()) {
      print_str += ',';
    }

    switch (type_nibble) {
      case kBoolType:
        print_str += "bool";
        break;
      case kInt8Type:
        print_str += "int8";
        break;
      case kUint8Type:
        print_str += "uint8";
        break;
      case kInt16Type:
        print_str += "int16";
        break;
      case kUint16Type:
        print_str += "uint16";
        break;
      case kInt32Type:
        print_str += "int32";
        break;
      case kUint32Type:
        print_str += "uint32";
        break;
      case kInt64Type:
        print_str += "int64";
        break;
      case kUint64Type:
        print_str += "uint64";
        break;
      case kFloatType:
        print_str += "float";
        break;
      case kDoubleType:
        print_str += "double";
        break;
      default:
        break;
    }
  }

  return print_str;
}

// PointCloud
template <typename VectorT>
bool PointCloud::fill_xyz(const VectorT* points, size_t _size) noexcept {
  using T = decltype(points->x);

  if (extent_ == 0) {
    return protocol_.size_num == Protocol::get_size_num<T, T, T>() &&
           protocol_.type_num == Protocol::get_type_num<T, T, T>() &&
           fill_packed_data(reinterpret_cast<const uint8_t*>(points), _size);
  }

  static constexpr size_t kStride = 3 * sizeof(int16_t);
  static constexpr T kQuantMax = std::numeric_limits<int16_t>::max();

  if VUNLIKELY (!points || _size == 0 || !is_owner_ || !data_ || protocol_.size_num != 0x222 ||
                _size > capacity_ / kStride) {
    return false;
  }

  const auto limit = static_cast<T>(extent_);
  size_t written = 0;

  const auto push = [this, limit, &written](const VectorT& point) {
    if VUNLIKELY (!(std::abs(point.x) < limit && std::abs(point.y) < limit && std::abs(point.z) < limit)) {
      return;
    }

#if defined(VLINK_ENABLE_SIMD) && XSIMD_WITH_AVX2
    using PointBatch = xsimd::make_sized_batch_t<T, 4>;
    const PointBatch coords(point.x, point.y, point.z, T{0});
    const auto scaled = coords * kQuantMax / limit;
    T values[PointBatch::size];
    (scaled + xsimd::copysign(PointBatch(0.5F), coords)).store_unaligned(values);
#else
    T values[] = {point.x, point.y, point.z};

    for (auto& value : values) {
      value = value * kQuantMax / limit + std::copysign(T{0.5}, value);
    }
#endif

    auto* dst = data_ + written * kStride;

    for (size_t axis = 0; axis < 3; ++axis) {
      const auto packed = static_cast<int16_t>(values[axis]);
      std::memcpy(dst + axis * sizeof(packed), &packed, sizeof(packed));
    }

    ++written;
  };

  size_t i = 0;

#if defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON64)
#if XSIMD_WITH_NEON64
  using Batch = xsimd::batch<T, xsimd::neon64>;
#else
  using Batch = xsimd::batch<T>;
#endif
  const Batch extent(limit);
  static constexpr bool kVectorize = !XSIMD_WITH_NEON64 || std::is_same_v<T, float>;
  const size_t end = kVectorize ? _size - _size % Batch::size : 0;

  for (; i < end; i += Batch::size) {
    T values[3 * Batch::size];
    std::memcpy(values, points + i, sizeof(values));
    const auto a = Batch::load_unaligned(values);
    const auto b = Batch::load_unaligned(values + Batch::size);
    const auto c = Batch::load_unaligned(values + 2 * Batch::size);

    if VUNLIKELY (!xsimd::all((xsimd::abs(a) < extent) & (xsimd::abs(b) < extent) & (xsimd::abs(c) < extent))) {
      for (size_t j = 0; j < Batch::size; ++j) {
        push(points[i + j]);
      }

#if XSIMD_WITH_NEON64
      if (written <= (i + Batch::size) / 2) {
        i += Batch::size;
        break;
      }
#endif

      continue;
    }

    const auto encode = [extent](const Batch& value, uint8_t* dst) {
      auto scaled = value * kQuantMax;
#if XSIMD_WITH_NEON64
      if constexpr (std::is_same_v<T, float>) {
        // Avoid reciprocal approximation at quantization boundaries.
        scaled = vdivq_f32(scaled, extent);
      } else
#endif
      {
        scaled /= extent;
      }

      const auto rounded = scaled + xsimd::copysign(Batch(0.5F), value);

      std::conditional_t<std::is_same_v<T, float>, int32_t, double> lanes[Batch::size];

      if constexpr (std::is_same_v<T, float>) {
        xsimd::to_int(rounded).store_unaligned(lanes);
      } else {
        rounded.store_unaligned(lanes);
      }

      for (size_t j = 0; j < Batch::size; ++j) {
        const auto packed = static_cast<int16_t>(lanes[j]);
        std::memcpy(dst + j * sizeof(packed), &packed, sizeof(packed));
      }
    };

    static constexpr size_t kBytes = Batch::size * sizeof(int16_t);
    auto* dst = data_ + written * kStride;
    encode(a, dst);
    encode(b, dst + kBytes);
    encode(c, dst + 2 * kBytes);
    written += Batch::size;
  }
#endif

  for (; i < _size; ++i) {
    push(points[i]);
  }

  size_ = written;
  index_ = written * kStride;

  return true;
}

bool PointCloud::compress_protocol_xyz() noexcept {
  uint16_t num_fields = 0;
  uint64_t temp_size_num = protocol_.size_num;

  do {
    ++num_fields;
    temp_size_num >>= 4;
  } while (temp_size_num != 0);

  if VUNLIKELY (num_fields < 3) {
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  for (uint16_t i = 0; i < 3; ++i) {
    uint64_t shift = static_cast<uint64_t>(num_fields - 1 - i) * 4;
    uint8_t cur_type = (protocol_.type_num >> shift) & 0xF;

    if VUNLIKELY (cur_type != kFloatType && cur_type != kDoubleType && cur_type != kInt16Type) {
      return false;
    }
  }

  for (uint16_t i = 0; i < 3; ++i) {
    uint64_t shift = static_cast<uint64_t>(num_fields - 1 - i) * 4;

    protocol_.size_num &= ~(static_cast<uint64_t>(0xF) << shift);
    protocol_.size_num |= (static_cast<uint64_t>(sizeof(int16_t)) << shift);
    protocol_.type_num &= ~(static_cast<uint64_t>(0xF) << shift);
    protocol_.type_num |= (static_cast<uint64_t>(kInt16Type) << shift);
  }

  return true;
}

}  // namespace zerocopy

}  // namespace vlink
