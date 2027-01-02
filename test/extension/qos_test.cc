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

#include "./extension/qos.h"

#include <doctest/doctest.h>

#include <type_traits>

#include "../common_test.h"

TEST_SUITE("extension-Qos") {
  TEST_CASE("default construction leaves the profile unnamed and invalid with standard policies") {
    Qos qos;
    CHECK_FALSE(qos.valid);
    CHECK_EQ(qos.name[0], '\0');
    CHECK_EQ(sizeof(qos.name), 20u);
    CHECK_EQ(qos.reliability.kind, Qos::Reliability::kReliable);
    CHECK_EQ(qos.reliability.block_time, 100);
    CHECK_EQ(qos.reliability.heartbeat_time, 3000);
    CHECK_EQ(qos.history.kind, Qos::History::kKeepLast);
    CHECK_EQ(qos.history.depth, 1);
    CHECK_EQ(qos.durability.kind, Qos::Durability::kVolatile);
    CHECK_EQ(qos.publish_mode.kind, Qos::PublishMode::kSync);
    CHECK_EQ(qos.liveliness.kind, Qos::Liveliness::kAutomatic);
    CHECK_EQ(qos.liveliness.duration, -1);
    CHECK_EQ(qos.destination_order.kind, Qos::DestinationOrder::kReceptionTimestamp);
    CHECK_EQ(qos.ownership.kind, Qos::Ownership::kShared);
    CHECK_EQ(qos.deadline.period, -1);
    CHECK_EQ(qos.lifespan.duration, -1);
    CHECK_EQ(qos.latency_budget.duration, 0);
    CHECK_EQ(qos.resource_limits.max_samples, 6000);
    CHECK_EQ(qos.resource_limits.max_instances, 10);
    CHECK_EQ(qos.resource_limits.max_samples_per_instance, 500);
    CHECK_EQ(qos.additions.priority, Qos::Additions::kPriorityNormal);
    CHECK_FALSE(qos.additions.is_express);
  }

  TEST_CASE("qos and its policies are final") {
    CHECK(std::is_final_v<Qos>);
    CHECK(std::is_final_v<Qos::Reliability>);
    CHECK(std::is_final_v<Qos::History>);
    CHECK(std::is_final_v<Qos::Durability>);
    CHECK(std::is_final_v<Qos::PublishMode>);
    CHECK(std::is_final_v<Qos::Liveliness>);
    CHECK(std::is_final_v<Qos::DestinationOrder>);
    CHECK(std::is_final_v<Qos::Ownership>);
    CHECK(std::is_final_v<Qos::Deadline>);
    CHECK(std::is_final_v<Qos::Lifespan>);
    CHECK(std::is_final_v<Qos::LatencyBudget>);
    CHECK(std::is_final_v<Qos::ResourceLimits>);
    CHECK(std::is_final_v<Qos::Additions>);
  }

  TEST_CASE("profiles copy their policy values") {
    Qos source;
    source.valid = true;
    source.reliability = {Qos::Reliability::kBestEffort, 0, 0};
    source.history = {Qos::History::kKeepAll, 100};
    source.liveliness = {Qos::Liveliness::kManualParticipant, 0};
    source.deadline.period = 0;
    source.resource_limits = {-1, -1, -1};
    source.additions.is_express = true;

    const Qos copy = source;
    Qos assigned;
    assigned = copy;
    CHECK(assigned.valid);
    CHECK_EQ(assigned.reliability.kind, Qos::Reliability::kBestEffort);
    CHECK_EQ(assigned.reliability.block_time, 0);
    CHECK_EQ(assigned.reliability.heartbeat_time, 0);
    CHECK_EQ(assigned.history.kind, Qos::History::kKeepAll);
    CHECK_EQ(assigned.history.depth, 100);
    CHECK_EQ(assigned.liveliness.kind, Qos::Liveliness::kManualParticipant);
    CHECK_EQ(assigned.liveliness.duration, 0);
    CHECK_EQ(assigned.deadline.period, 0);
    CHECK_EQ(assigned.resource_limits.max_samples, -1);
    CHECK_EQ(assigned.resource_limits.max_instances, -1);
    CHECK_EQ(assigned.resource_limits.max_samples_per_instance, -1);
    CHECK(assigned.additions.is_express);
  }

  TEST_CASE("reliability kinds are distinct") { CHECK_NE(Qos::Reliability::kBestEffort, Qos::Reliability::kReliable); }

  TEST_CASE("durability enum values are sequential 0-3") {
    CHECK_EQ(static_cast<int>(Qos::Durability::kVolatile), 0);
    CHECK_EQ(static_cast<int>(Qos::Durability::kTransientLocal), 1);
    CHECK_EQ(static_cast<int>(Qos::Durability::kTransient), 2);
    CHECK_EQ(static_cast<int>(Qos::Durability::kPersistent), 3);
  }

  TEST_CASE("additions priority numeric values match specification") {
    CHECK_EQ(static_cast<int>(Qos::Additions::kPriorityRealTime), 1);
    CHECK_EQ(static_cast<int>(Qos::Additions::kPriorityHigh), 2);
    CHECK_EQ(static_cast<int>(Qos::Additions::kPriorityNormal), 4);
    CHECK_EQ(static_cast<int>(Qos::Additions::kPriorityLow), 6);
    CHECK_EQ(static_cast<int>(Qos::Additions::kPriorityBackground), 7);
  }
}

// NOLINTEND
