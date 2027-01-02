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

#include "./extension/qos_profile.h"

#include <doctest/doctest.h>

#include <string>

TEST_SUITE("extension-QosProfile") {
  TEST_CASE("built-in profiles match their delivery policies") {
    using vlink::Qos;
    using Reliability = Qos::Reliability;
    using Durability = Qos::Durability;
    using Mode = Qos::PublishMode;
    using Additions = Qos::Additions;
    namespace profiles = vlink::QosProfile;

    const auto& available = profiles::get_available_qos_map();
    const auto check = [&available](const Qos& qos, const char* name, Reliability::Kind reliability, int depth,
                                    Durability::Kind durability, Mode::Kind mode, Additions::Priority priority,
                                    bool express = false) {
      CAPTURE(name);
      CHECK_EQ(std::string(qos.name), name);
      CHECK_EQ(available.count(name), 1u);
      CHECK(qos.valid);
      CHECK_EQ(qos.liveliness.kind, Qos::Liveliness::kAutomatic);
      CHECK_EQ(qos.liveliness.duration, -1);
      CHECK_EQ(qos.deadline.period, -1);
      CHECK_EQ(qos.lifespan.duration, -1);
      CHECK_EQ(qos.reliability.kind, reliability);
      CHECK_EQ(qos.history.kind, depth ? Qos::History::kKeepLast : Qos::History::kKeepAll);
      if (depth) {
        CHECK_EQ(qos.history.depth, depth);
        CHECK_LE(qos.history.depth, qos.resource_limits.max_samples_per_instance);
      }

      CHECK_EQ(qos.durability.kind, durability);
      CHECK_EQ(qos.publish_mode.kind, mode);
      CHECK_EQ(qos.additions.priority, priority);
      CHECK_EQ(qos.additions.is_express, express);
    };

    check(profiles::kEvent, "event", Reliability::kReliable, 5, Durability::kVolatile, Mode::kSync,
          Additions::kPriorityRealTime);
    check(profiles::kMethod, "method", Reliability::kReliable, 0, Durability::kVolatile, Mode::kSync,
          Additions::kPriorityHigh);
    check(profiles::kField, "field", Reliability::kReliable, 1, Durability::kTransientLocal, Mode::kSync,
          Additions::kPriorityHigh);
    check(profiles::kSensor, "sensor", Reliability::kBestEffort, 10, Durability::kVolatile, Mode::kASync,
          Additions::kPriorityNormal, true);
    check(profiles::kParameter, "parameter", Reliability::kReliable, 500, Durability::kTransientLocal, Mode::kSync,
          Additions::kPriorityNormal);
    check(profiles::kService, "service", Reliability::kReliable, 10, Durability::kTransientLocal, Mode::kSync,
          Additions::kPriorityNormal);
    check(profiles::kClock, "clock", Reliability::kBestEffort, 1, Durability::kVolatile, Mode::kSync,
          Additions::kPriorityLow, true);
    check(profiles::kStatic, "static", Reliability::kReliable, 0, Durability::kTransientLocal, Mode::kSync,
          Additions::kPriorityNormal);
    check(profiles::kLight, "light", Reliability::kReliable, 1, Durability::kVolatile, Mode::kASync,
          Additions::kPriorityHigh);
    check(profiles::kPoor, "poor", Reliability::kBestEffort, 5, Durability::kVolatile, Mode::kASync,
          Additions::kPriorityBackground);
    check(profiles::kBetter, "better", Reliability::kBestEffort, 50, Durability::kVolatile, Mode::kSync,
          Additions::kPriorityRealTime);
    check(profiles::kBest, "best", Reliability::kReliable, 10, Durability::kVolatile, Mode::kSync,
          Additions::kPriorityRealTime);
    check(profiles::kStream, "stream", Reliability::kReliable, 100, Durability::kVolatile, Mode::kSync,
          Additions::kPriorityLow);
    check(profiles::kAlarm, "alarm", Reliability::kReliable, 0, Durability::kTransientLocal, Mode::kSync,
          Additions::kPriorityRealTime, true);
    check(profiles::kCommand, "command", Reliability::kReliable, 1, Durability::kVolatile, Mode::kSync,
          Additions::kPriorityRealTime);
    check(profiles::kLog, "log", Reliability::kReliable, 100, Durability::kVolatile, Mode::kASync,
          Additions::kPriorityBackground);
    CHECK_EQ(profiles::kStream.reliability.block_time, 100);
    CHECK_EQ(profiles::kStream.reliability.heartbeat_time, 500);
  }

  TEST_CASE("available profiles have stable storage and preserve policy settings") {
    const auto& profiles = vlink::QosProfile::get_available_qos_map();
    CHECK_EQ(&profiles, &vlink::QosProfile::get_available_qos_map());

    for (const auto& entry : profiles) {
      CHECK(entry.second.valid);
    }

    CHECK_EQ(profiles.at("sensor").reliability.kind, vlink::Qos::Reliability::kBestEffort);
    CHECK_EQ(profiles.at("sensor").publish_mode.kind, vlink::Qos::PublishMode::kASync);
    CHECK_EQ(profiles.at("field").durability.kind, vlink::Qos::Durability::kTransientLocal);
  }
}

// NOLINTEND
