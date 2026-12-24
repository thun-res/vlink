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

#include "./zerocopy/occupancy_grid.h"

#ifdef VLINK_ENABLE_SIMD
#include <xsimd/xsimd.hpp>
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

namespace vlink {

namespace zerocopy {

// OccupancyGrid
OccupancyGrid::OccupancyGrid() noexcept { static_assert(sizeof(OccupancyGrid) == 152, "Sizeof must be 152 bytes."); }

OccupancyGrid::~OccupancyGrid() noexcept {
  if (is_owner_ && data_ && size_ != 0) {
    Bytes::bytes_free(data_, size_);
  }
}

OccupancyGrid::OccupancyGrid(const OccupancyGrid& target) noexcept { deep_copy(target); }

OccupancyGrid::OccupancyGrid(OccupancyGrid&& target) noexcept { move_copy(target); }

OccupancyGrid& OccupancyGrid::operator=(const OccupancyGrid& target) noexcept {
  if VUNLIKELY (this == &target) {
    return *this;
  }

  deep_copy(target);

  return *this;
}

OccupancyGrid& OccupancyGrid::operator=(OccupancyGrid&& target) noexcept {
  if VUNLIKELY (this == &target) {
    return *this;
  }

  move_copy(target);

  return *this;
}

bool OccupancyGrid::operator<<(const Bytes& bytes) noexcept {
  static constexpr size_t kMagicNumberBeginSize = sizeof(kMagicNumberBegin);
  static constexpr size_t kVersionSize = sizeof(kWireVersion);
  static constexpr size_t kMagicNumberEndSize = sizeof(kMagicNumberEnd);
  static constexpr size_t kSerializedOverhead =
      kMagicNumberBeginSize + kVersionSize + sizeof(OccupancyGrid) + kMagicNumberEndSize;

  if VUNLIKELY (!check_valid(bytes)) {
    return false;
  }

  if (is_owner_ && data_ && size_ != 0) {
    const auto current = reinterpret_cast<uintptr_t>(data_);
    const auto source = reinterpret_cast<uintptr_t>(bytes.data());

    if VUNLIKELY (source >= current && source - current < size_) {
      return false;
    }
  }

  const auto size_offset = reinterpret_cast<const uint8_t*>(&size_) - reinterpret_cast<const uint8_t*>(this);
  size_t wire_size = 0;
  std::memcpy(&wire_size, bytes.data() + kMagicNumberBeginSize + kVersionSize + size_offset, sizeof(wire_size));

  if VUNLIKELY (bytes.size() - kSerializedOverhead != wire_size) {
    clear();
    return false;
  }

  if (is_owner_ && data_ && size_ != 0) {
    Bytes::bytes_free(data_, size_);
  }

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wclass-memaccess"
#if __GNUC__ >= 11
#pragma GCC diagnostic ignored "-Wstringop-overread"
#endif
#endif

  auto* target_ptr = reinterpret_cast<uint8_t*>(this);

  std::memcpy(target_ptr, bytes.data() + kMagicNumberBeginSize + kVersionSize, sizeof(OccupancyGrid));

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

  data_ = const_cast<uint8_t*>(bytes.data() + kMagicNumberBeginSize + kVersionSize + sizeof(OccupancyGrid));
  is_owner_ = false;

  return true;
}

bool OccupancyGrid::operator>>(Bytes& bytes) const noexcept {
  static constexpr size_t kMagicNumberBeginSize = sizeof(kMagicNumberBegin);
  static constexpr size_t kVersionSize = sizeof(kWireVersion);
  static constexpr size_t kMagicNumberEndSize = sizeof(kMagicNumberEnd);
  static constexpr size_t kPayloadOffset = kMagicNumberBeginSize + kVersionSize + sizeof(OccupancyGrid);

  const size_t serialized_size = get_serialized_size();

  if VUNLIKELY (serialized_size < size_) {
    return false;
  }

  if (bytes.size() != serialized_size) {
    if VUNLIKELY (bytes.is_loaned()) {
      return false;
    }

    if (bytes.is_owner() && data_ && size_ != 0) {
      const auto current = reinterpret_cast<uintptr_t>(bytes.real_data());
      const auto source = reinterpret_cast<uintptr_t>(data_);

      if VUNLIKELY (source >= current && source - current < bytes.capacity() + bytes.offset()) {
        return false;
      }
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

  if (data_ && size_ != 0 && data_ != bytes.data() + kPayloadOffset) {
    std::memmove(bytes.data() + kPayloadOffset, data_, size_);
  }

  std::memcpy(bytes.data(), &kMagicNumberBegin, kMagicNumberBeginSize);

  std::memcpy(bytes.data() + kMagicNumberBeginSize, &kWireVersion, kVersionSize);

  // NOLINTNEXTLINE(bugprone-undefined-memory-manipulation)
  std::memcpy(bytes.data() + kMagicNumberBeginSize + kVersionSize, this, sizeof(OccupancyGrid));

  const auto data_offset = reinterpret_cast<const uint8_t*>(&data_) - reinterpret_cast<const uint8_t*>(this);
  const size_t data_pointer_size = sizeof(data_);
  std::memset(bytes.data() + kMagicNumberBeginSize + kVersionSize + data_offset, 0, data_pointer_size);

  std::memcpy(bytes.data() + kPayloadOffset + size_, &kMagicNumberEnd, kMagicNumberEndSize);

  return true;
}

bool OccupancyGrid::check_valid(const Bytes& bytes) noexcept {
  static constexpr size_t kMagicNumberBeginSize = sizeof(kMagicNumberBegin);
  static constexpr size_t kVersionSize = sizeof(kWireVersion);
  static constexpr size_t kMagicNumberEndSize = sizeof(kMagicNumberEnd);

  if VUNLIKELY (bytes.size() < kMagicNumberBeginSize + kVersionSize + sizeof(OccupancyGrid) + kMagicNumberEndSize) {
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

size_t OccupancyGrid::get_serialized_size() const noexcept {
  static constexpr size_t kMagicNumberBeginSize = sizeof(kMagicNumberBegin);
  static constexpr size_t kVersionSize = sizeof(kWireVersion);
  static constexpr size_t kMagicNumberEndSize = sizeof(kMagicNumberEnd);

  return kMagicNumberBeginSize + kVersionSize + sizeof(OccupancyGrid) + size_ + kMagicNumberEndSize;
}

bool OccupancyGrid::is_valid() const noexcept { return data_ != nullptr && size_ != 0; }

bool OccupancyGrid::shallow_copy(const OccupancyGrid& target) noexcept {
  if VUNLIKELY (this == &target) {
    return false;
  }

  if (is_owner_ && data_ && size_ != 0) {
    const auto current = reinterpret_cast<uintptr_t>(data_);
    const auto source = reinterpret_cast<uintptr_t>(target.data_);

    if VUNLIKELY (source >= current && source - current < size_) {
      return false;
    }

    Bytes::bytes_free(data_, size_);
  }

  header = target.header;

  update_time_ns_ = target.update_time_ns_;
  std::memcpy(map_id_, target.map_id_, sizeof(map_id_));
  channel_ = target.channel_;
  freq_ = target.freq_;
  width_ = target.width_;
  height_ = target.height_;
  valid_cell_count_ = target.valid_cell_count_;
  resolution_ = target.resolution_;
  origin_x_ = target.origin_x_;
  origin_y_ = target.origin_y_;
  origin_z_ = target.origin_z_;
  origin_yaw_ = target.origin_yaw_;
  value_min_ = target.value_min_;
  value_max_ = target.value_max_;
  default_value_ = target.default_value_;
  occupied_threshold_ = target.occupied_threshold_;
  free_threshold_ = target.free_threshold_;
  cell_type_ = target.cell_type_;
  reserved_buf_ = target.reserved_buf_;
  reserved_buf2_ = target.reserved_buf2_;
  reserved_buf3_ = target.reserved_buf3_;
  is_owner_ = false;
  data_ = target.data_;
  size_ = target.size_;

  return true;
}

bool OccupancyGrid::deep_copy(const OccupancyGrid& target) noexcept {
  if VLIKELY (data_ && is_owner_ && target.data_ && size_ != 0 && size_ == target.size_) {
    const auto current = reinterpret_cast<uintptr_t>(data_);
    const auto source = reinterpret_cast<uintptr_t>(target.data_);

    if VUNLIKELY (source >= current && source - current < size_) {
      return false;
    }

    header = target.header;

    update_time_ns_ = target.update_time_ns_;
    std::memcpy(map_id_, target.map_id_, sizeof(map_id_));
    channel_ = target.channel_;
    freq_ = target.freq_;
    width_ = target.width_;
    height_ = target.height_;
    valid_cell_count_ = target.valid_cell_count_;
    resolution_ = target.resolution_;
    origin_x_ = target.origin_x_;
    origin_y_ = target.origin_y_;
    origin_z_ = target.origin_z_;
    origin_yaw_ = target.origin_yaw_;
    value_min_ = target.value_min_;
    value_max_ = target.value_max_;
    default_value_ = target.default_value_;
    occupied_threshold_ = target.occupied_threshold_;
    free_threshold_ = target.free_threshold_;
    cell_type_ = target.cell_type_;
    reserved_buf_ = target.reserved_buf_;
    reserved_buf2_ = target.reserved_buf2_;
    reserved_buf3_ = target.reserved_buf3_;

    std::memcpy(data_, target.data_, size_);

    return true;
  }

  if VUNLIKELY (!shallow_copy(target)) {
    return false;
  }

  if (data_ && size_ != 0) {
    auto* target_data = data_;
    data_ = Bytes::bytes_malloc(size_);

    if VUNLIKELY (!data_) {
      size_ = 0;
      return false;
    }

    std::memcpy(data_, target_data, size_);
    is_owner_ = true;
  } else {
    data_ = nullptr;
  }

  return true;
}

bool OccupancyGrid::move_copy(OccupancyGrid& target) noexcept {
  if VUNLIKELY (!shallow_copy(target)) {
    return false;
  }

  is_owner_ = target.is_owner_;

  target.update_time_ns_ = 0;
  std::memset(target.map_id_, 0, sizeof(target.map_id_));
  target.channel_ = 0;
  target.freq_ = 0;
  target.width_ = 0;
  target.height_ = 0;
  target.valid_cell_count_ = 0;
  target.resolution_ = 0;
  target.origin_x_ = 0;
  target.origin_y_ = 0;
  target.origin_z_ = 0;
  target.origin_yaw_ = 0;
  target.value_min_ = 0;
  target.value_max_ = 0;
  target.default_value_ = 0;
  target.occupied_threshold_ = 0;
  target.free_threshold_ = 0;
  target.cell_type_ = kCellUnknown;
  target.reserved_buf_ = 0;
  target.reserved_buf2_ = 0;
  target.reserved_buf3_ = 0;
  target.is_owner_ = false;
  target.data_ = nullptr;
  target.size_ = 0;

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

bool OccupancyGrid::create(size_t _size) noexcept {
  if VUNLIKELY (_size == 0) {
    return false;
  }

  if (is_owner_ && data_ && size_ != 0) {
    if VLIKELY (size_ == _size) {
      return true;
    }

    Bytes::bytes_free(data_, size_);
  }

  data_ = Bytes::bytes_malloc(_size);

  if VUNLIKELY (!data_) {
    size_ = 0;
    is_owner_ = false;
    return false;
  }

  size_ = _size;
  is_owner_ = true;

  return true;
}

void OccupancyGrid::clear() noexcept {
  if (is_owner_ && data_ && size_ != 0) {
    Bytes::bytes_free(data_, size_);
  }

  update_time_ns_ = 0;
  std::memset(map_id_, 0, sizeof(map_id_));
  channel_ = 0;
  freq_ = 0;
  width_ = 0;
  height_ = 0;
  valid_cell_count_ = 0;
  resolution_ = 0;
  origin_x_ = 0;
  origin_y_ = 0;
  origin_z_ = 0;
  origin_yaw_ = 0;
  value_min_ = 0;
  value_max_ = 0;
  default_value_ = 0;
  occupied_threshold_ = 0;
  free_threshold_ = 0;
  cell_type_ = kCellUnknown;
  is_owner_ = false;
  data_ = nullptr;
  size_ = 0;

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

bool OccupancyGrid::shallow_copy(uint8_t* data, size_t size) noexcept {
  if VUNLIKELY (!data || size == 0) {
    return false;
  }

  if VUNLIKELY (data_ == data) {
    return false;
  }

  if (is_owner_ && data_ && size_ != 0) {
    const auto current = reinterpret_cast<uintptr_t>(data_);
    const auto source = reinterpret_cast<uintptr_t>(data);

    if VUNLIKELY (source >= current && source - current < size_) {
      return false;
    }

    Bytes::bytes_free(data_, size_);
  }

  is_owner_ = false;

  data_ = data;
  size_ = size;

  return true;
}

bool OccupancyGrid::deep_copy(uint8_t* data, size_t size) noexcept {
  if VUNLIKELY (!data || size == 0) {
    return false;
  }

  if (is_owner_) {
    if VUNLIKELY (!data_) {
      return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    const auto current = reinterpret_cast<uintptr_t>(data_);
    const auto source = reinterpret_cast<uintptr_t>(data);

    if VUNLIKELY (source >= current && source - current < size_) {
      return false;
    }

    if VUNLIKELY (size_ != size && !create(size)) {
      return false;
    }
  } else if VUNLIKELY (!create(size)) {
    return false;
  }

  std::memcpy(data_, data, size);

  return true;
}

bool OccupancyGrid::fill_data(uint8_t* data, size_t size) noexcept { return deep_copy(data, size); }

uint64_t OccupancyGrid::update_time_ns() const noexcept { return update_time_ns_; }

std::string_view OccupancyGrid::map_id() const noexcept { return {map_id_, ::strnlen(map_id_, sizeof(map_id_))}; }

uint32_t OccupancyGrid::channel() const noexcept { return channel_; }

uint32_t OccupancyGrid::freq() const noexcept { return freq_; }

uint32_t OccupancyGrid::width() const noexcept { return width_; }

uint32_t OccupancyGrid::height() const noexcept { return height_; }

uint32_t OccupancyGrid::valid_cell_count() const noexcept { return valid_cell_count_; }

float OccupancyGrid::resolution() const noexcept { return resolution_; }

float OccupancyGrid::origin_x() const noexcept { return origin_x_; }

float OccupancyGrid::origin_y() const noexcept { return origin_y_; }

float OccupancyGrid::origin_z() const noexcept { return origin_z_; }

float OccupancyGrid::origin_yaw() const noexcept { return origin_yaw_; }

float OccupancyGrid::value_min() const noexcept { return value_min_; }

float OccupancyGrid::value_max() const noexcept { return value_max_; }

int32_t OccupancyGrid::default_value() const noexcept { return default_value_; }

float OccupancyGrid::occupied_threshold() const noexcept { return occupied_threshold_; }

float OccupancyGrid::free_threshold() const noexcept { return free_threshold_; }

OccupancyGrid::CellType OccupancyGrid::cell_type() const noexcept { return cell_type_; }

uint8_t OccupancyGrid::cell_size() const noexcept { return cell_size_of(cell_type_); }

const uint8_t* OccupancyGrid::data() const noexcept { return data_; }

size_t OccupancyGrid::size() const noexcept { return size_; }

bool OccupancyGrid::is_owner() const noexcept { return is_owner_; }

void OccupancyGrid::set_update_time_ns(uint64_t update_time_ns) noexcept { update_time_ns_ = update_time_ns; }

void OccupancyGrid::set_map_id(std::string_view map_id) noexcept {
  size_t copy_size = map_id.size();

  if (copy_size >= sizeof(map_id_)) {
    copy_size = sizeof(map_id_) - 1;
  }

  if VLIKELY (copy_size != 0) {
    std::memmove(map_id_, map_id.data(), copy_size);
  }

  std::memset(map_id_ + copy_size, 0, sizeof(map_id_) - copy_size);
}

void OccupancyGrid::set_channel(uint32_t channel) noexcept { channel_ = channel; }

void OccupancyGrid::set_freq(uint32_t freq) noexcept { freq_ = freq; }

void OccupancyGrid::set_width(uint32_t width) noexcept { width_ = width; }

void OccupancyGrid::set_height(uint32_t height) noexcept { height_ = height; }

void OccupancyGrid::set_valid_cell_count(uint32_t valid_cell_count) noexcept { valid_cell_count_ = valid_cell_count; }

void OccupancyGrid::set_resolution(float resolution) noexcept { resolution_ = resolution; }

void OccupancyGrid::set_origin_x(float origin_x) noexcept { origin_x_ = origin_x; }

void OccupancyGrid::set_origin_y(float origin_y) noexcept { origin_y_ = origin_y; }

void OccupancyGrid::set_origin_z(float origin_z) noexcept { origin_z_ = origin_z; }

void OccupancyGrid::set_origin_yaw(float origin_yaw) noexcept { origin_yaw_ = origin_yaw; }

void OccupancyGrid::set_value_min(float value_min) noexcept { value_min_ = value_min; }

void OccupancyGrid::set_value_max(float value_max) noexcept { value_max_ = value_max; }

void OccupancyGrid::set_default_value(int32_t default_value) noexcept { default_value_ = default_value; }

void OccupancyGrid::set_occupied_threshold(float occupied_threshold) noexcept {
  occupied_threshold_ = occupied_threshold;
}

void OccupancyGrid::set_free_threshold(float free_threshold) noexcept { free_threshold_ = free_threshold; }

void OccupancyGrid::set_cell_type(CellType cell_type) noexcept { cell_type_ = cell_type; }

uint8_t OccupancyGrid::cell_size_of(CellType type) noexcept {
  uint8_t target_size = 0;

  if (type == kCellInt8 || type == kCellUint8) {
    target_size = 1;
  } else if (type == kCellUint16) {
    target_size = 2;
  } else if (type == kCellFloat32) {
    target_size = 4;
  }

  return target_size;
}

template <typename T>
static void unsigned_occupancy(const uint8_t* data, int8_t* output, size_t count) noexcept {
  constexpr uint32_t kUnknown = std::numeric_limits<T>::max();

  for (size_t i = 0; i < count; ++i) {
    T value{};
    std::memcpy(&value, data + i * sizeof(T), sizeof(T));
    const auto percentage = (value * 100U + (kUnknown - 1) / 2) / (kUnknown - 1);
    output[i] = value == kUnknown ? -1 : static_cast<int8_t>(percentage);
  }
}

bool OccupancyGrid::to_occupancy(const uint8_t* data, int8_t* output, size_t count, CellType type) noexcept {
  if VUNLIKELY (count != 0 && (!data || !output)) {
    return false;
  }

  if (type == kCellInt8) {
    if (count > 0) {
      std::memcpy(output, data, count);
    }
  } else if (type == kCellUint8) {
    unsigned_occupancy<uint8_t>(data, output, count);
  } else if (type == kCellUint16) {
    unsigned_occupancy<uint16_t>(data, output, count);
  } else if (type == kCellFloat32) {
    size_t i = 0;

#if defined(VLINK_ENABLE_SIMD) && !defined(__clang__) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON64)
    using Batch = xsimd::batch<double>;

    for (; count - i >= Batch::size; i += Batch::size) {
      float values[Batch::size];
      std::memcpy(values, data + i * sizeof(float), sizeof(values));
      const auto value = Batch::load_unaligned(values);
      const auto scaled = xsimd::clip(value * 100.0, Batch(-128.0), Batch(127.0));
      xsimd::select(xsimd::isfinite(value), scaled, Batch(-1.0)).store_unaligned(output + i);
    }
#endif

    for (; i < count; ++i) {
      float value = 0.0F;
      std::memcpy(&value, data + i * sizeof(float), sizeof(value));
      output[i] = std::isfinite(value) ? static_cast<int8_t>(std::clamp(value * 100.0, -128.0, 127.0)) : -1;
    }
  } else {
    return false;
  }

  return true;
}

void OccupancyGrid::to_grayscale(const uint8_t* data, uint8_t* output, size_t count, double minimum,
                                 double maximum) noexcept {
  double range = maximum - minimum;

  if VUNLIKELY (!std::isfinite(range) || range <= 0.0) {
    minimum = 0.0;
    range = 1.0;
  }

  size_t i = 0;

#if defined(VLINK_ENABLE_SIMD) && !defined(__clang__) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON64)
  using Batch = xsimd::batch<double>;

  for (; count - i >= Batch::size; i += Batch::size) {
    float values[Batch::size];
    std::memcpy(values, data + i * sizeof(float), sizeof(values));
    const auto value = Batch::load_unaligned(values);
    const auto ratio = xsimd::clip((value - minimum) / range, Batch(0.0), Batch(1.0));
    xsimd::select(xsimd::isfinite(value), ratio * 255.0, Batch(127.0)).store_unaligned(output + i);
  }
#endif

  for (; i < count; ++i) {
    float value = 0.0F;
    std::memcpy(&value, data + i * sizeof(float), sizeof(value));
    output[i] = std::isfinite(value) ? static_cast<uint8_t>(255.0 * std::clamp((value - minimum) / range, 0.0, 1.0))
                                     : uint8_t{127};
  }
}

std::pair<size_t, size_t> OccupancyGrid::count_above(const int8_t* data, size_t count, int8_t first,
                                                     int8_t second) noexcept {
  size_t first_count = 0;
  size_t second_count = 0;
  size_t i = 0;

#if defined(VLINK_ENABLE_SIMD) && (XSIMD_WITH_SSE2 || XSIMD_WITH_NEON)
  using Batch = xsimd::batch<int8_t>;
  using ByteBatch = xsimd::batch<uint8_t>;
  using WordBatch = xsimd::batch<uint16_t>;
  const Batch zero(int8_t{0});
  const Batch one(int8_t{1});
  const auto sum_bytes = [](const ByteBatch& acc) noexcept {
    const auto pairs = xsimd::bitwise_cast<uint16_t>(acc);
    const auto words = (pairs & WordBatch(0x00FFU)) + (pairs >> 8);

    return static_cast<size_t>(xsimd::reduce_add(words));
  };

  while (count - i >= 4U * Batch::size) {
    const size_t blocks = std::min<size_t>((count - i) / Batch::size, 255U);
    ByteBatch first_acc(uint8_t{0});
    ByteBatch second_acc(uint8_t{0});

    for (size_t block = 0; block < blocks; ++block, i += Batch::size) {
      const auto values = Batch::load_unaligned(data + i);
      first_acc += xsimd::bitwise_cast<uint8_t>(xsimd::select(values > first, one, zero));
      second_acc += xsimd::bitwise_cast<uint8_t>(xsimd::select(values > second, one, zero));
    }

    first_count += sum_bytes(first_acc);
    second_count += sum_bytes(second_acc);
  }

  for (; count - i >= Batch::size; i += Batch::size) {
    const auto values = Batch::load_unaligned(data + i);
    first_count += xsimd::count(values > first);
    second_count += xsimd::count(values > second);
  }
#endif

  for (; i < count; ++i) {
    first_count += static_cast<size_t>(data[i] > first);
    second_count += static_cast<size_t>(data[i] > second);
  }

  return {first_count, second_count};
}

}  // namespace zerocopy

}  // namespace vlink
