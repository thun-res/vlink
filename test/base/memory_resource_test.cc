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

#include "./base/memory_resource.h"

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include "../common_test.h"
#include "./base/bytes.h"
#include "./base/memory_pool.h"

#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE

#include <memory_resource>

namespace {

struct PooledPair {
  int a{0};
  int b{0};

  PooledPair(int first, int second) : a(first), b(second) {}
};

struct ThrowingCtor {
  ThrowingCtor() { throw std::runtime_error("ThrowingCtor"); }
};

static uint64_t global_pool_alloc_total() {
  uint64_t total = MemoryPool::global_instance().get_oversized_stats().alloc_count;

  for (const auto& s : MemoryPool::global_instance().get_stats()) {
    total += s.hit_count;
  }

  return total;
}

static uint64_t global_pool_dealloc_total() {
  uint64_t total = MemoryPool::global_instance().get_oversized_stats().dealloc_count;

  for (const auto& s : MemoryPool::global_instance().get_stats()) {
    total += s.deallocate_count;
  }

  return total;
}

}  // namespace

TEST_SUITE("base-MemoryResource") {
  TEST_CASE("default and level zero resources own a bypass pool") {
    MemoryResource default_resource;
    MemoryResource level_zero(0);

    for (auto* resource : {&default_resource, &level_zero}) {
      MemoryPool& pool = resource->get_memory_pool();
      CHECK_EQ(pool.get_tier_count(), 0u);
      void* p = resource->allocate(64);
      REQUIRE(p != nullptr);
      auto stats = pool.get_oversized_stats();
      CHECK_EQ(stats.alloc_count, 1u);
      CHECK_EQ(stats.alloc_bytes, 64u);
      resource->deallocate(p, 64);
      CHECK_EQ(pool.get_oversized_stats().dealloc_count, 1u);
    }
  }

  TEST_CASE("level 3 construction owns the level-3 pyramid pool") {
    MemoryResource res(3);

    MemoryPool& pool = res.get_memory_pool();
    REQUIRE(pool.get_tier_count() >= 4u);

    auto stats_before = pool.get_stats();
    CHECK_EQ(stats_before.front().max_size, 32u);
    CHECK_EQ(stats_before.at(1).max_size, 64u);

    void* p = res.allocate(64);
    REQUIRE(p != nullptr);

    auto stats = pool.get_stats();
    CHECK_EQ(stats[0].hit_count, 0u);
    CHECK_EQ(stats[1].hit_count, 1u);
    CHECK_EQ(pool.get_oversized_stats().alloc_count, 0u);

    res.deallocate(p, 64);
    res.trim();
  }

  TEST_CASE("custom config construction routes allocations to the matching tier") {
    MemoryPool::Config cfg;
    cfg.tiers = {{64, 4}, {256, 4}, {1024, 2}};
    MemoryResource res(cfg);

    void* a = res.allocate(48);
    void* b = res.allocate(200);
    void* c = res.allocate(900);

    auto stats = res.get_memory_pool().get_stats();
    CHECK_EQ(stats[0].hit_count, 1u);
    CHECK_EQ(stats[1].hit_count, 1u);
    CHECK_EQ(stats[2].hit_count, 1u);

    res.deallocate(a, 48);
    res.deallocate(b, 200);
    res.deallocate(c, 900);
  }

  TEST_CASE("global_instance shares the pool used by Bytes::bytes_malloc") {
    MemoryResource& res = MemoryResource::global_instance();
    CHECK_EQ(&res, &MemoryResource::global_instance());
    CHECK_EQ(&res.get_memory_pool(), &MemoryPool::global_instance());

    auto over_before = MemoryPool::global_instance().get_oversized_stats();

    static constexpr size_t kHuge = 32u * 1024u * 1024u;
    uint8_t* via_bytes = vlink::Bytes::bytes_malloc(kHuge);
    REQUIRE(via_bytes != nullptr);

    auto over_after_bytes = MemoryPool::global_instance().get_oversized_stats();
    CHECK_EQ(over_after_bytes.alloc_count, over_before.alloc_count + 1u);

    vlink::Bytes::bytes_free(via_bytes, kHuge);

    void* via_res = res.allocate(kHuge);
    REQUIRE(via_res != nullptr);

    auto over_after_res = MemoryPool::global_instance().get_oversized_stats();
    CHECK_EQ(over_after_res.alloc_count, over_after_bytes.alloc_count + 1u);
    CHECK_GE(over_after_res.alloc_bytes, over_after_bytes.alloc_bytes + kHuge);

    res.deallocate(via_res, kHuge);
  }

  TEST_CASE("std::pmr::vector routes through the resource and deallocates on scope exit") {
    MemoryResource res(3);
    MemoryPool& pool = res.get_memory_pool();

    {
      std::pmr::vector<int> v(&res);
      v.reserve(256);

      for (int i = 0; i < 200; ++i) {
        v.push_back(i);
      }

      uint64_t hits = 0;
      for (const auto& s : pool.get_stats()) {
        hits += s.hit_count;
      }

      CHECK(hits >= 1u);
      CHECK_EQ(v.front(), 0);
      CHECK_EQ(v.back(), 199);
    }

    uint64_t hits = 0;
    uint64_t deallocs = 0;

    for (const auto& s : pool.get_stats()) {
      hits += s.hit_count;
      deallocs += s.deallocate_count;
    }

    CHECK_EQ(hits, deallocs);
  }

  TEST_CASE("polymorphic_allocator works with the resource") {
    MemoryResource res(3);

    std::pmr::polymorphic_allocator<char> alloc(&res);
    char* p = alloc.allocate(128);
    REQUIRE(p != nullptr);

    for (size_t i = 0; i < 128; ++i) {
      p[i] = static_cast<char>(i);
    }

    CHECK_EQ(p[0], 0);
    CHECK_EQ(p[127], 127);

    alloc.deallocate(p, 128);
  }

  TEST_CASE("memory resources compare by identity") {
    MemoryResource a(3);
    MemoryResource b(3);
    auto& global = MemoryResource::global_instance();
    CHECK(a.is_equal(a));
    CHECK(global.is_equal(MemoryResource::global_instance()));
    CHECK_FALSE(a.is_equal(b));
    CHECK_FALSE(b.is_equal(a));
    CHECK_FALSE(a.is_equal(global));
    CHECK_FALSE(a.is_equal(*std::pmr::new_delete_resource()));
  }

  TEST_CASE("make_shared constructs the object and owns a single allocation") {
    uint64_t before = global_pool_alloc_total();
    auto sp = MemoryResource::make_shared<PooledPair>(7, 9);

    REQUIRE(sp != nullptr);
    CHECK_EQ(sp->a, 7);
    CHECK_EQ(sp->b, 9);
    CHECK_EQ(sp.use_count(), 1L);

    CHECK(global_pool_alloc_total() > before);
  }

  TEST_CASE("make_unique constructs the object and returns storage to the pool on destruction") {
    uint64_t alloc_before = global_pool_alloc_total();
    uint64_t dealloc_before = global_pool_dealloc_total();

    {
      auto up = MemoryResource::make_unique<PooledPair>(3, 4);

      REQUIRE(up != nullptr);
      CHECK_EQ(up->a, 3);
      CHECK_EQ(up->b, 4);
      CHECK(global_pool_alloc_total() > alloc_before);
    }

    CHECK(global_pool_dealloc_total() > dealloc_before);
  }

  TEST_CASE("make_unique returns storage to the pool when the constructor throws") {
    uint64_t alloc_before = global_pool_alloc_total();
    uint64_t dealloc_before = global_pool_dealloc_total();

    CHECK_THROWS_AS(MemoryResource::make_unique<ThrowingCtor>(), std::runtime_error);

    CHECK_EQ(global_pool_alloc_total() - alloc_before, global_pool_dealloc_total() - dealloc_before);
  }
}

#endif  // VLINK_ENABLE_BASE_MEMORY_RESOURCE

// NOLINTEND
