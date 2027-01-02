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

#pragma once

// NOLINTBEGIN

#include <cstring>
#include <utility>

#include "../common_test.h"
#include "./zerocopy/header.h"

namespace common_test {

template <typename Message>
void fill_pattern(Message& message) {
  auto* data = const_cast<uint8_t*>(message.data());
  for (size_t i = 0; i < message.size(); ++i) {
    data[i] = static_cast<uint8_t>(0xA5u + i);
  }
}

template <typename Message>
void check_buffer_storage() {
  Message owner;
  CHECK_EQ(owner.get_serialized_size(), sizeof(Message) + 3u * sizeof(uint32_t));
  CHECK_FALSE(owner.create(0));
  CHECK_FALSE(owner.is_valid());

  for (size_t size : {1u, 64u, 65536u}) {
    REQUIRE(owner.create(size));
    CHECK(owner.is_valid());
    CHECK(owner.is_owner());
    CHECK_EQ(owner.size(), size);
    CHECK_NE(owner.data(), nullptr);
    CHECK_EQ(owner.get_serialized_size(), sizeof(Message) + 3u * sizeof(uint32_t) + size);
  }

  owner.clear();
  REQUIRE(owner.create(16));
  auto* original = const_cast<uint8_t*>(owner.data());
  original[0] = 0xA5u;
  CHECK_FALSE(owner.shallow_copy(owner));
  CHECK_FALSE(owner.deep_copy(owner));
  CHECK_FALSE(owner.move_copy(owner));
  CHECK_FALSE(owner.shallow_copy(original + 1, owner.size() - 1));
  CHECK_FALSE(owner.deep_copy(original + 1, owner.size() - 1));
  CHECK_FALSE(owner.deep_copy(original, owner.size()));

  Message borrowed;
  CHECK_FALSE(borrowed.shallow_copy(nullptr, 64));
  CHECK_FALSE(borrowed.shallow_copy(original, 0));
  REQUIRE(borrowed.shallow_copy(original, owner.size()));
  CHECK_FALSE(borrowed.is_owner());
  CHECK_EQ(borrowed.data(), original);
  CHECK_EQ(borrowed.size(), owner.size());
  CHECK_FALSE(borrowed.shallow_copy(original, owner.size()));
  CHECK_FALSE(owner.shallow_copy(borrowed));
  CHECK_FALSE(owner.deep_copy(borrowed));
  REQUIRE(owner.is_owner());
  REQUIRE_EQ(owner.data(), original);
  CHECK_EQ(owner.data()[0], 0xA5u);

  uint8_t payload[64] = {1u, 2u, 3u};
  Message copy;
  CHECK_FALSE(copy.deep_copy(nullptr, sizeof(payload)));
  CHECK_FALSE(copy.deep_copy(payload, 0));
  CHECK_FALSE(copy.fill_data(nullptr, sizeof(payload)));
  CHECK_FALSE(copy.fill_data(payload, 0));
  REQUIRE(copy.fill_data(payload, sizeof(payload)));
  REQUIRE(owner.deep_copy(payload, sizeof(payload)));

  for (const auto* message : {&owner, &copy}) {
    CHECK(message->is_owner());
    REQUIRE_EQ(message->size(), sizeof(payload));
    CHECK_NE(message->data(), &payload[0]);
    CHECK_EQ(std::memcmp(message->data(), payload, sizeof(payload)), 0);
  }
}

template <typename Message, typename CheckMetadata>
void check_buffer_copies(Message& src, const CheckMetadata& check_metadata) {
  REQUIRE(src.is_owner());
  fill_pattern(src);
  const auto* original = src.data();
  const auto size = src.size();
  auto check_copy = [&](Message& dst) {
    REQUIRE(dst.is_valid());
    CHECK(dst.is_owner());
    REQUIRE_EQ(dst.size(), size);
    CHECK_NE(dst.data(), original);
    CHECK_EQ(std::memcmp(dst.data(), original, size), 0);
    check_metadata(dst);
  };

  Message alias;
  REQUIRE(alias.shallow_copy(src));
  CHECK_FALSE(alias.is_owner());
  CHECK_EQ(alias.data(), original);
  CHECK_EQ(alias.size(), size);
  check_metadata(alias);

  Message copy(src);
  check_copy(copy);
  Message assigned;
  assigned = src;
  check_copy(assigned);

  Message deep;
  REQUIRE(deep.deep_copy(src));
  check_copy(deep);
  const auto* storage = deep.data();
  const_cast<uint8_t*>(deep.data())[0] ^= 0xFFu;
  REQUIRE(deep.deep_copy(src));
  CHECK_EQ(deep.data(), storage);
  check_copy(deep);

  Message moved;
  REQUIRE(moved.move_copy(src));
  CHECK_FALSE(src.is_valid());
  CHECK_FALSE(src.is_owner());
  CHECK_EQ(src.data(), nullptr);
  CHECK_EQ(src.size(), 0u);
  CHECK(moved.is_owner());
  CHECK_EQ(moved.data(), original);
  check_metadata(moved);

  Message constructed(std::move(moved));
  CHECK_FALSE(moved.is_valid());
  CHECK(constructed.is_owner());
  CHECK_EQ(constructed.data(), original);
  CHECK_EQ(constructed.size(), size);
  check_metadata(constructed);

  Message transferred;
  transferred = std::move(constructed);
  CHECK_FALSE(constructed.is_valid());
  CHECK(transferred.is_owner());
  CHECK_EQ(transferred.data(), original);
  check_metadata(transferred);
}

template <typename Message>
void check_wire_errors(Bytes& wire) {
  REQUIRE(Message::check_valid(wire));
  CHECK_FALSE(Message::check_valid(Bytes()));
  Message dst;
  CHECK_FALSE((dst << Bytes::create(4)));

  for (size_t offset : {size_t{0}, wire.size() - 1u}) {
    wire[offset] ^= 0xFFu;
    CHECK_FALSE(Message::check_valid(wire));
    wire[offset] ^= 0xFFu;
  }

  const uint32_t foreign_version = (zerocopy::version_major(zerocopy::kWireVersion) + 1U) * 1000000U;
  std::memcpy(wire.data() + sizeof(uint32_t), &foreign_version, sizeof(foreign_version));
  CHECK_FALSE(Message::check_valid(wire));
  CHECK_FALSE((dst << wire));
}

}  // namespace common_test

// NOLINTEND
