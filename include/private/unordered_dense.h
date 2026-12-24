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
 * @file unordered_dense.h
 * @brief Internal dense hash maps and sets with optional VLink memory pooling.
 *
 * @details
 * This private, non-installed header keeps @c ankerl::unordered_dense out of public headers.
 * @c DenseMap and @c DenseSet select their allocators at compile time based on PMR support
 * in both libraries.
 *
 * @par Storage and allocation
 * @verbatim
 *   DenseMap<KeyT, ValueT>       DenseSet<KeyT>
 *   key / value pairs            unique keys
 *            |                         |
 *            +------------+------------+
 *                         |
 *                         +-- PMR ------> MemoryResource::global_instance() --> MemoryPool
 *                         +-- fallback -> std::allocator
 * @endverbatim
 *
 * @note Growth can invalidate iterators and references.  Erasing an entry can move the last
 *       entry into its slot.  Use the iterator returned by @c erase when removing keys in a loop.
 */

#pragma once

#include <vlink/base/memory_resource.h>

#ifndef VLINK_ENABLE_BASE_MEMORY_RESOURCE
#ifndef ANKERL_UNORDERED_DENSE_DISABLE_PMR
#define ANKERL_UNORDERED_DENSE_DISABLE_PMR
#endif
#endif

#include <ankerl/unordered_dense.h>

namespace vlink {

#if defined(VLINK_ENABLE_BASE_MEMORY_RESOURCE) && defined(ANKERL_UNORDERED_DENSE_PMR)

/**
 * @class DenseMap
 * @brief Binds the dense map to the global VLink memory resource on construction.
 *
 * @tparam KeyT   Type of each unique key.
 * @tparam ValueT Type of the mapped value.
 */
template <typename KeyT, typename ValueT>
class DenseMap final : public ankerl::unordered_dense::pmr::map<KeyT, ValueT> {
 public:
  using Base = ankerl::unordered_dense::pmr::map<KeyT, ValueT>;

  DenseMap() : Base(&MemoryResource::global_instance()) {}

  ~DenseMap() = default;

  DenseMap(const DenseMap& other) : Base(other, &MemoryResource::global_instance()) {}

  DenseMap(DenseMap&&) noexcept = default;

  DenseMap& operator=(const DenseMap&) = default;

  DenseMap& operator=(DenseMap&& other) noexcept {
    if (this != &other) {
      DenseMap empty;
      this->swap(empty);
      this->swap(other);
    }

    return *this;
  }

  friend void swap(DenseMap& lhs, DenseMap& rhs) noexcept { lhs.swap(rhs); }
};

/**
 * @class DenseSet
 * @brief Binds the dense set to the global VLink memory resource on construction.
 *
 * @tparam KeyT Type of each unique key.
 */
template <typename KeyT>
class DenseSet final : public ankerl::unordered_dense::pmr::set<KeyT> {
 public:
  using Base = ankerl::unordered_dense::pmr::set<KeyT>;

  DenseSet() : Base(&MemoryResource::global_instance()) {}

  ~DenseSet() = default;

  DenseSet(const DenseSet& other) : Base(other, &MemoryResource::global_instance()) {}

  DenseSet(DenseSet&&) noexcept = default;

  DenseSet& operator=(const DenseSet&) = default;

  DenseSet& operator=(DenseSet&& other) noexcept {
    if (this != &other) {
      DenseSet empty;
      this->swap(empty);
      this->swap(other);
    }

    return *this;
  }

  friend void swap(DenseSet& lhs, DenseSet& rhs) noexcept { lhs.swap(rhs); }
};

#else

template <typename KeyT, typename ValueT>
using DenseMap = ankerl::unordered_dense::map<KeyT, ValueT>;

template <typename KeyT>
using DenseSet = ankerl::unordered_dense::set<KeyT>;

#endif

}  // namespace vlink
