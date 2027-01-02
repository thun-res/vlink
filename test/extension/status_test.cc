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

#include <doctest/doctest.h>

#include <memory>
#include <sstream>
#include <string>

#include "../common_test.h"
#include "./extension/status_detail.h"

namespace {

class InvalidStatus final : public Status::Base {
 public:
  [[nodiscard]] Status::Type get_type() const override { return static_cast<Status::Type>(255); }

  [[nodiscard]] std::string get_string() const override { return "InvalidStatus"; }
};

}  // namespace

TEST_SUITE("extension-Status") {
  TEST_CASE("status codes identify the reader or writer and dispatch the correct fields") {
    const auto check = [](const Status::BasePtr& status, Status::Type type, int code, const char* name,
                          const char* field) {
      CAPTURE(name);
      CHECK_EQ(status->get_type(), type);
      CHECK_EQ(static_cast<int>(type), code);
      CHECK_EQ(Status::is_for_writer(type), (code >= 1 && code <= 4));
      CHECK_EQ(Status::is_for_reader(type), (code >= 5 && code <= 10));
      CHECK_EQ(status->get_string(), name);

      std::ostringstream by_value;
      std::ostringstream by_pointer;
      by_value << *status;
      by_pointer << status;
      CHECK_EQ(by_pointer.str(), by_value.str());
      CHECK_EQ(by_value.str().find(name), 0u);
      CHECK_NE(by_value.str().find(field), std::string::npos);
    };

    check(std::make_shared<Status::Unknown>(), Status::kUnknown, 0, "Unknown", "Unknown");
    check(std::make_shared<Status::PublicationMatched>(), Status::kPublicationMatched, 1, "PublicationMatched",
          "[current_count]0");
    check(std::make_shared<Status::OfferedDeadlineMissed>(), Status::kOfferedDeadlineMissed, 2, "OfferedDeadlineMissed",
          "[total_count]0");
    check(std::make_shared<Status::OfferedIncompatibleQos>(), Status::kOfferedIncompatibleQos, 3,
          "OfferedIncompatibleQos", "[last_policy_id]0");
    check(std::make_shared<Status::LivelinessLost>(), Status::kLivelinessLost, 4, "LivelinessLost", "[total_count]0");
    check(std::make_shared<Status::SubscriptionMatched>(), Status::kSubscriptionMatched, 5, "SubscriptionMatched",
          "[current_count]0");
    check(std::make_shared<Status::RequestedDeadlineMissed>(), Status::kRequestedDeadlineMissed, 6,
          "RequestedDeadlineMissed", "[total_count]0");
    check(std::make_shared<Status::LivelinessChanged>(), Status::kLivelinessChanged, 7, "LivelinessChanged",
          "[alive_count]0");
    check(std::make_shared<Status::SampleRejected>(), Status::kSampleRejected, 8, "SampleRejected", "[last_reason]0");
    check(std::make_shared<Status::RequestedIncompatibleQos>(), Status::kRequestedIncompatibleQos, 9,
          "RequestedIncompatibleQos", "[last_policy_id]0");
    check(std::make_shared<Status::SampleLost>(), Status::kSampleLost, 10, "SampleLost", "[total_count]0");

    CHECK_FALSE(Status::is_for_reader(static_cast<Status::Type>(11)));
    CHECK_FALSE(Status::is_for_reader(static_cast<Status::Type>(255)));
  }

  TEST_CASE("as() exposes the matched counters and rejects unknown statuses") {
    auto publication = std::make_shared<Status::PublicationMatched>();
    CHECK_EQ(publication->last_subscription_handle, nullptr);
    publication->total_count = 5;
    publication->current_count = 2;
    auto writer = publication->as<Status::PublicationMatched>();
    REQUIRE_NE(writer, nullptr);
    CHECK_EQ(writer->total_count, 5);
    CHECK_EQ(writer->current_count, 2);

    auto subscription = std::make_shared<Status::SubscriptionMatched>();
    CHECK_EQ(subscription->last_publication_handle, nullptr);
    subscription->current_count = 3;
    auto reader = subscription->as<Status::SubscriptionMatched>();
    REQUIRE_NE(reader, nullptr);
    CHECK_EQ(reader->current_count, 3);

    auto unknown = std::make_shared<Status::Unknown>();
    CHECK_THROWS_AS((void)unknown->as<Status::PublicationMatched>(), Exception::RuntimeError);
    std::ostringstream oss;
    oss << *unknown;
    CHECK_EQ(oss.str(), "Unknown");
  }

  TEST_CASE("sample rejection reports its reason and counter") {
    CHECK_EQ(static_cast<int>(Status::SampleRejected::kNotRejected), 0);
    CHECK_EQ(static_cast<int>(Status::SampleRejected::kRejectedByInstancesLimit), 1);
    CHECK_EQ(static_cast<int>(Status::SampleRejected::kRejectedBySamplesLimit), 2);
    CHECK_EQ(static_cast<int>(Status::SampleRejected::kRejectedBySamplesPerInstanceLimit), 3);

    Status::SampleRejected status;
    CHECK_EQ(status.last_instance_handle, nullptr);
    status.last_reason = Status::SampleRejected::kRejectedBySamplesLimit;
    status.total_count = 6;
    std::ostringstream oss;
    oss << status;
    CHECK_NE(oss.str().find("[last_reason]2"), std::string::npos);
    CHECK_NE(oss.str().find("[total_count]6"), std::string::npos);
  }

  TEST_CASE("Base ostream handles invalid and null statuses") {
    InvalidStatus invalid;
    std::ostringstream invalid_oss;
    invalid_oss << invalid;
    CHECK_EQ(invalid_oss.str(), "Unknown");

    Status::BasePtr null_status;
    std::ostringstream null_oss;
    null_oss << null_status;
    CHECK_EQ(null_oss.str(), "null");
  }
}

// NOLINTEND
