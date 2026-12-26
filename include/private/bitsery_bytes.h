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

/**
 * @file bitsery_bytes.h
 * @brief Internal Bitsery traits and bounded codec helpers for @c vlink::Bytes.
 *
 * @details
 * Private, non-installed header shared by internal control/data-plane wire codecs
 * (such as @c proxy_api and @c launcher_api). Must not be included from public headers.
 */

#pragma once

#include <vlink/base/bytes.h>
#include <vlink/base/logger.h>
//
#include <bitsery/adapter/buffer.h>
#include <bitsery/bitsery.h>
#include <bitsery/brief_syntax.h>
#include <bitsery/brief_syntax/string.h>
#include <bitsery/brief_syntax/vector.h>
#include <bitsery/ext/growable.h>
#include <bitsery/traits/vector.h>
//
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <new>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace bitsery {

namespace traits {

template <>
struct ContainerTraits<vlink::Bytes> {
  using TValue = uint8_t;
  static constexpr bool isResizable = true;   // NOLINT(readability-identifier-naming)
  static constexpr bool isContiguous = true;  // NOLINT(readability-identifier-naming)

  static size_t size(const vlink::Bytes& c) noexcept { return c.size(); }
};

template <>
struct BufferAdapterTraits<vlink::Bytes> {
  using TIterator = uint8_t*;
  using TConstIterator = const uint8_t*;
  using TValue = uint8_t;

  // NOLINTNEXTLINE(readability-identifier-naming)
  static void increaseBufferSize(vlink::Bytes& c, size_t curr_size, size_t min_size) {
    static constexpr size_t kMaxTarget = std::numeric_limits<size_t>::max() - 63U;

    if VUNLIKELY (min_size > kMaxTarget) {
      throw std::bad_alloc{};
    }

    const size_t cap = c.capacity();
    size_t target = 0U;

    if (cap == 0U) {
      target = std::max<size_t>(min_size, vlink::Bytes::stack_size());
    } else if (cap > (kMaxTarget - 64U) / 2U) {
      target = (min_size + 63U) & ~size_t{63U};
    } else {
      target = cap + (cap >> 1U) + 64U;
      target -= target % 64U;

      if (target < min_size) {
        target = (min_size + 63U) & ~size_t{63U};
      }
    }

    if VUNLIKELY (!c.is_owner()) {
      auto new_buf = vlink::Bytes::create(target);

      if VUNLIKELY (!new_buf.is_owner()) {
        throw std::bad_alloc{};
      }

      if (curr_size > 0 && c.data() != nullptr) {
        std::memcpy(new_buf.data(), c.data(), curr_size);
      }

      c = std::move(new_buf);
    } else if VUNLIKELY (!c.resize(target)) {
      throw std::bad_alloc{};
    }
  }
};

}  // namespace traits

}  // namespace bitsery

namespace vlink {

namespace bitsery_codec {

using OutputAdapter = bitsery::OutputBufferAdapter<Bytes>;

struct InputAdapter final : bitsery::InputBufferAdapter<const uint8_t*> {
  using InputBufferAdapter::InputBufferAdapter;

  size_t container_end{0U};

  template <size_t SizeT, typename T>
  void readBytes(T& value) {
    if constexpr (SizeT > 1U) {
      const size_t end = currentReadEndPos();
      const size_t pos = currentReadPos();

      if VUNLIKELY (pos < end && end - pos < SizeT) {
        error(bitsery::ReaderError::DataOverflow);
      }
    }

    InputBufferAdapter::readBytes<SizeT>(value);
  }
};

template <typename T>
struct BoundedRead final : bitsery::brief_syntax::ModFnc {
  T& value;
  size_t limit{0U};
  size_t string_limit{0U};

  template <typename SerializerT>
  void serialize(SerializerT& s) {
    auto& reader = s.adapter();
    const size_t frame_end = reader.currentReadEndPos();
    const size_t pos = reader.currentReadPos();
    const size_t parent_end = reader.container_end;

    if (frame_end != 0U) {
      if (pos == frame_end) {
        value.clear();
        return;
      }

      reader.container_end = frame_end;
      reader.currentReadEndPos(0U);
    }

    if (reader.container_end != 0U) {
      using ItemT = typename T::value_type;
      static constexpr size_t kItemBytes = std::is_integral_v<ItemT> ? sizeof(ItemT) : 1U;
      const size_t remaining = pos < reader.container_end ? reader.container_end - pos - 1U : 0U;
      limit = std::min(limit, remaining / kItemBytes);
    }

    if constexpr (std::is_same_v<T, std::vector<std::string>>) {
      s.container(value, limit,
                  [this](auto& item, auto& str) { item(BoundedRead<std::string>{{}, str, string_limit}); });
    } else {
      s(bitsery::maxSize(value, limit));
    }

    if (frame_end != 0U) {
      if VUNLIKELY (reader.currentReadPos() > frame_end) {
        reader.error(bitsery::ReaderError::DataOverflow);
      }

      reader.currentReadEndPos(frame_end);
      reader.container_end = parent_end;
    }
  }
};

template <typename SerializerT, typename T>
inline auto bounded(SerializerT& s, T& value, size_t limit) {
  if constexpr (std::is_same_v<SerializerT, bitsery::Serializer<OutputAdapter, bool>>) {
    if VUNLIKELY (value.size() > limit) {
      s.template context<bool>() = false;
      static const T kEmpty;
      return bitsery::maxSize(kEmpty, limit);
    }

    return bitsery::maxSize(std::as_const(value), limit);
  } else {
    return BoundedRead<T>{{}, value, limit};
  }
}

template <typename SerializerT>
inline void serialize_str_list(SerializerT& s, std::vector<std::string>& items, size_t max_items, size_t max_str) {
  if constexpr (std::is_same_v<SerializerT, bitsery::Serializer<OutputAdapter, bool>>) {
    const auto list = bounded(s, items, max_items);
    s.container(list.data, list.maxSize, [max_str](auto& item, auto& str) { item(bounded(item, str, max_str)); });
  } else {
    s(BoundedRead<std::vector<std::string>>{{}, items, max_items, max_str});
  }
}

template <typename T>
inline bool encode_to_bytes(const T& src, Bytes& des, const char* log_tag = "BitseryCodec",
                            size_t initial_capacity = 0U) noexcept {
  try {
    const size_t reserve_cap = std::max<size_t>(initial_capacity, Bytes::stack_size());

    if (des.is_owner() && des.offset() == 0U && des.capacity() >= reserve_cap) {
      if VUNLIKELY (!des.resize(des.capacity())) {
        des.clear();
        return false;
      }
    } else {
      des = Bytes::create(reserve_cap);

      if VUNLIKELY (!des.is_owner()) {
        des.clear();
        return false;
      }
    }

    bool valid = true;
    const size_t written = bitsery::quickSerialization(valid, OutputAdapter{des}, src);

    if VUNLIKELY (!valid) {
      des.clear();
      VLOG_T(log_tag, ": Bitsery payload exceeds field size limit.");
      return false;
    }

    (void)des.shrink_to(written);

    return true;
  } catch (const std::exception& e) {
    des.clear();
    VLOG_T(log_tag, ": Bitsery serialize failed: ", e.what(), ".");
    return false;
  }
}

template <typename T>
inline bool decode_from_bytes(const Bytes& src, T& des, const char* log_tag = "BitseryCodec") noexcept {
  const size_t size = src.size();

  if VUNLIKELY (size == 0U || src.data() == nullptr) {
    des = T{};
    VLOG_T(log_tag, ": Empty payload, returning default-constructed value.");
    return true;
  }

  try {
    const auto state = bitsery::quickDeserialization<InputAdapter>(InputAdapter{src.data(), size}, des);

    if VUNLIKELY (state.first != bitsery::ReaderError::NoError || !state.second) {
      des = T{};
      VLOG_T(log_tag, ": Bitsery deserialize failed: error=", static_cast<int>(state.first),
             ", completed=", state.second, ".");
      return false;
    }

    return true;
  } catch (const std::exception& e) {
    des = T{};
    VLOG_T(log_tag, ": Bitsery deserialize failed: ", e.what(), ".");
    return false;
  }
}

}  // namespace bitsery_codec

}  // namespace vlink
