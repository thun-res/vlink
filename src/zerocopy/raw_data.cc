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

#include "./zerocopy/raw_data.h"

namespace vlink {

namespace zerocopy {

// RawData
RawData::RawData() noexcept { static_assert(sizeof(RawData) == 64, "Sizeof must be 64 bytes."); }

RawData::~RawData() noexcept {
  if (is_owner_ && data_ && size_ != 0) {
    Bytes::bytes_free(data_, size_);
  }
}

RawData::RawData(const RawData& target) noexcept { deep_copy(target); }

RawData::RawData(RawData&& target) noexcept { move_copy(target); }

RawData& RawData::operator=(const RawData& target) noexcept {
  if VUNLIKELY (this == &target) {
    return *this;
  }

  deep_copy(target);

  return *this;
}

RawData& RawData::operator=(RawData&& target) noexcept {
  if VUNLIKELY (this == &target) {
    return *this;
  }

  move_copy(target);

  return *this;
}

bool RawData::operator<<(const Bytes& bytes) noexcept {
  static constexpr size_t kMagicNumberBeginSize = sizeof(kMagicNumberBegin);
  static constexpr size_t kVersionSize = sizeof(kWireVersion);
  static constexpr size_t kMagicNumberEndSize = sizeof(kMagicNumberEnd);
  static constexpr size_t kSerializedOverhead =
      kMagicNumberBeginSize + kVersionSize + sizeof(RawData) + kMagicNumberEndSize;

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

  std::memcpy(target_ptr, bytes.data() + kMagicNumberBeginSize + kVersionSize, sizeof(RawData));

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

  data_ = const_cast<uint8_t*>(bytes.data() + kMagicNumberBeginSize + kVersionSize + sizeof(RawData));
  is_owner_ = false;

  return true;
}

bool RawData::operator>>(Bytes& bytes) const noexcept {
  static constexpr size_t kMagicNumberBeginSize = sizeof(kMagicNumberBegin);
  static constexpr size_t kVersionSize = sizeof(kWireVersion);
  static constexpr size_t kMagicNumberEndSize = sizeof(kMagicNumberEnd);
  static constexpr size_t kPayloadOffset = kMagicNumberBeginSize + kVersionSize + sizeof(RawData);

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

  uint8_t* struct_base = bytes.data() + kMagicNumberBeginSize + kVersionSize;

  // NOLINTNEXTLINE(bugprone-undefined-memory-manipulation)
  std::memcpy(struct_base, this, sizeof(RawData));

  const auto data_offset = reinterpret_cast<const uint8_t*>(&data_) - reinterpret_cast<const uint8_t*>(this);
  const size_t data_pointer_size = sizeof(data_);
  std::memset(struct_base + data_offset, 0, data_pointer_size);

  const auto is_owner_end =
      static_cast<size_t>(reinterpret_cast<const uint8_t*>(&is_owner_) - reinterpret_cast<const uint8_t*>(this)) +
      sizeof(is_owner_);
  const auto reserved_offset =
      static_cast<size_t>(reinterpret_cast<const uint8_t*>(&reserved_buf_) - reinterpret_cast<const uint8_t*>(this));

  if (reserved_offset > is_owner_end) {
    std::memset(struct_base + is_owner_end, 0, reserved_offset - is_owner_end);
  }

  const size_t reserved_end = reserved_offset + sizeof(reserved_buf_);

  if (sizeof(RawData) > reserved_end) {
    std::memset(struct_base + reserved_end, 0, sizeof(RawData) - reserved_end);
  }

  std::memcpy(bytes.data() + kPayloadOffset + size_, &kMagicNumberEnd, kMagicNumberEndSize);

  return true;
}

bool RawData::check_valid(const Bytes& bytes) noexcept {
  static constexpr size_t kMagicNumberBeginSize = sizeof(kMagicNumberBegin);
  static constexpr size_t kVersionSize = sizeof(kWireVersion);
  static constexpr size_t kMagicNumberEndSize = sizeof(kMagicNumberEnd);

  if VUNLIKELY (bytes.size() < kMagicNumberBeginSize + kVersionSize + sizeof(RawData) + kMagicNumberEndSize) {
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

size_t RawData::get_serialized_size() const noexcept {
  static constexpr size_t kMagicNumberBeginSize = sizeof(kMagicNumberBegin);
  static constexpr size_t kVersionSize = sizeof(kWireVersion);
  static constexpr size_t kMagicNumberEndSize = sizeof(kMagicNumberEnd);

  return kMagicNumberBeginSize + kVersionSize + sizeof(RawData) + size_ + kMagicNumberEndSize;
}

bool RawData::is_valid() const noexcept { return data_ != nullptr && size_ != 0; }

bool RawData::shallow_copy(const RawData& target) noexcept {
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

  is_owner_ = false;
  reserved_buf_ = target.reserved_buf_;
  data_ = target.data_;
  size_ = target.size_;

  return true;
}

bool RawData::deep_copy(const RawData& target) noexcept {
  if VLIKELY (data_ && is_owner_ && target.data_ && size_ != 0 && size_ == target.size_) {
    const auto current = reinterpret_cast<uintptr_t>(data_);
    const auto source = reinterpret_cast<uintptr_t>(target.data_);

    if VUNLIKELY (source >= current && source - current < size_) {
      return false;
    }

    header = target.header;
    reserved_buf_ = target.reserved_buf_;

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

bool RawData::move_copy(RawData& target) noexcept {
  if VUNLIKELY (!shallow_copy(target)) {
    return false;
  }

  is_owner_ = target.is_owner_;

  target.is_owner_ = false;
  target.reserved_buf_ = 0;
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

bool RawData::create(size_t _size) noexcept {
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

void RawData::clear() noexcept {
  if (is_owner_ && data_ && size_ != 0) {
    Bytes::bytes_free(data_, size_);
  }

  is_owner_ = false;
  reserved_buf_ = 0;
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

bool RawData::shallow_copy(uint8_t* data, size_t size) noexcept {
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

bool RawData::deep_copy(uint8_t* data, size_t size) noexcept {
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

bool RawData::fill_data(uint8_t* data, size_t size) noexcept { return deep_copy(data, size); }

uint16_t& RawData::get_reserved() noexcept { return reserved_buf_; }

const uint8_t* RawData::data() const noexcept { return data_; }

size_t RawData::size() const noexcept { return size_; }

bool RawData::is_owner() const noexcept { return is_owner_; }

}  // namespace zerocopy

}  // namespace vlink
