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

#include <CommonAPI/CommonAPI.hpp>
#include <v1/interop/MatrixProxy.hpp>
#include <v1/interop/MatrixStubDefault.hpp>

#include "samples.h"

using Payload = v1::interop::Matrix::SimplePayload;

using Matrix = v1::interop::Matrix;
using Vehicle = Matrix::Vehicle;

static Vehicle vehicle_sample(bool full) {
  if (full) {
    return Vehicle{7, true, Matrix::Gear::DRIVE, 20.5F, "parked", {-5, 8}, {10, 20, 30, 40},
                   {{1, 2}, {-3, 4}}, {222, 173, 190, 239}, {{1, 2, 3}, {4, 5, 6}}};
  }

  return Vehicle{0, false, Matrix::Gear::PARK, 0.F, "", {0, 0}, {0, 0, 0, 0}, {}, {}, {{0, 0, 0}, {0, 0, 0}}};
}

class MatrixService final : public v1::interop::MatrixStubDefault {
 public:
  explicit MatrixService(std::string_view mode) : mode_(mode) {}

  std::atomic<unsigned> submitted{0};
  void submit(const std::shared_ptr<CommonAPI::ClientId>, Payload request) override {
    submitted.fetch_or(request == sample<Payload>(false) ? 1U : request == sample<Payload>(true) ? 2U : 4U,
                       std::memory_order_relaxed);
  }

  void vehicle(const std::shared_ptr<CommonAPI::ClientId>, Vehicle request, vehicleReply_t reply) override {
    if (request == vehicle_sample(false)) {
      reply(vehicle_sample(true));
    } else if (request == vehicle_sample(true)) {
      reply(vehicle_sample(false));
    } else {
      reply(Vehicle{});
    }
  }

  void exchange(const std::shared_ptr<CommonAPI::ClientId>, Payload request, exchangeReply_t reply) override {
    if (request == sample<Payload>(false)) {
      reply(sample<Payload>(true));
    } else if (request == sample<Payload>(true)) {
      reply(sample<Payload>(false));
    } else {
      reply(Payload{});
    }
  }

  void exchangeReliable(const std::shared_ptr<CommonAPI::ClientId> client, Payload request,
                        exchangeReliableReply_t reply) override {
    if (mode_ == "burst") {
      request.setSequence(request.getSequence() ^ 0x8000);
      reply(request);
    } else {
      exchange(client, std::move(request), std::move(reply));
    }
  }

 private:
  std::string_view mode_;
};

int main(int argc, char** argv) {
  if (argc != 3) {
    return 2;
  }

  const auto runtime = CommonAPI::Runtime::get();
  const std::string_view mode(argv[2]);
  if (std::string_view(argv[1]) == "server") {
    auto stub = std::make_shared<MatrixService>(mode);
    if (!runtime->registerService("local", "interop.Matrix", stub, "matrix-peer")) {
      std::cerr << "registerService failed\n";
      return 1;
    }

    if (mode == "oneway") {
      return wait_until([&] { return stub->submitted.load() >= 3U; }) && stub->submitted.load() == 3U ? 0 : 1;
    }
    if (mode == "field_initial") {
      stub->setReadingAttribute(sample<Payload>(true));
      std::cout << "FIELD_READY" << std::endl;
    }

    if (mode == "event_tcp") {
      serve_events([&](bool full) { stub->fireChangedReliableEvent(sample<Payload>(full)); });
    } else if (mode == "event") {
      serve_events([&](bool full) { stub->fireChangedEvent(sample<Payload>(full)); });
    } else {
      std::cin.get();
    }

    if (mode == "rediscover" && !runtime->unregisterService("local", Matrix::getInterface(), "interop.Matrix")) {
      return 1;
    }
    return 0;
  }

  std::atomic<unsigned> received{0};
  auto proxy = runtime->buildProxy<v1::interop::MatrixProxy>("local", "interop.Matrix", "matrix-peer");
  if (mode == "instance_mismatch") {
    return proxy && !wait_until([&] { return proxy->isAvailable(); }) ? 0 : 1;
  }
  if (!proxy || !wait_until([&] { return proxy->isAvailable(); })) {
    std::cerr << "service discovery timeout\n";
    return 1;
  }

  if (mode == "event" || mode == "event_tcp" || mode == "field_initial") {
    auto receive = [&](const Payload& value) {
      received.fetch_or(value == sample<Payload>(true) ? 1U : value == sample<Payload>(false) ? 2U : 4U,
                        std::memory_order_relaxed);
    };
    auto check = [&](auto& event, unsigned expected) {
      const auto subscription = event.subscribe(receive);
      const bool ok = wait_until([&] { return received.load() >= expected; });
      event.unsubscribe(subscription);
      std::cout << "event sample mask=" << received.load() << std::endl;
      return ok && received.load() == expected ? 0 : 1;
    };
    if (mode == "field_initial") {
      return check(proxy->getReadingAttribute().getChangedEvent(), 1);
    }
    if (mode == "event_tcp") {
      return check(proxy->getChangedReliableEvent(), 3);
    }
    return check(proxy->getChangedEvent(), 3);
  }

  const CommonAPI::CallInfo timeout(3000);
  if (mode == "field_rw") {
    auto& attr = proxy->getReadingAttribute();
    for (bool full : {true, false}) {
      Payload result;
      CommonAPI::CallStatus status{};
      attr.setValue(sample<Payload>(full), status, result, &timeout);
      if (status != CommonAPI::CallStatus::SUCCESS || !(result == sample<Payload>(full))) {
        return 1;
      }
      attr.getValue(status, result, &timeout);
      if (status != CommonAPI::CallStatus::SUCCESS || !(result == sample<Payload>(full))) {
        return 1;
      }
    }
    return 0;
  }
  if (mode == "oneway") {
    for (bool full : {false, true}) {
      CommonAPI::CallStatus status{};
      proxy->submit(sample<Payload>(full), status);
      if (status != CommonAPI::CallStatus::SUCCESS) {
        return 1;
      }
    }
    std::cin.get();
    return 0;
  }
  if (mode == "vehicle") {
    for (bool full : {false, true}) {
      CommonAPI::CallStatus status{};
      Vehicle result;
      proxy->vehicle(vehicle_sample(full), status, result, &timeout);
      if (status != CommonAPI::CallStatus::SUCCESS || !(result == vehicle_sample(!full))) {
        return 1;
      }
    }
    return 0;
  }
  if (mode == "burst") {
    std::array<std::promise<bool>, 32> results;
    std::vector<std::future<CommonAPI::CallStatus>> pending;
    for (uint16_t i = 0; i < results.size(); ++i) {
      auto request = sample<Payload>(i % 2 != 0);
      request.setSequence(i);
      pending.push_back(proxy->exchangeReliableAsync(request, [&, i](const auto& status, const Payload& response) {
        auto expected = sample<Payload>(i % 2 != 0);
        expected.setSequence(0x8000U | i);
        results[i].set_value(status == CommonAPI::CallStatus::SUCCESS && response == expected);
      }, &timeout));
    }
    bool ok = true;
    for (size_t i = 0; i < results.size(); ++i) {
      const auto status = pending[i].get();
      const bool matches = results[i].get_future().get();
      ok = ok && status == CommonAPI::CallStatus::SUCCESS && matches;
    }
    return ok ? 0 : 1;
  }

  for (bool full : {false, true}) {
    CommonAPI::CallStatus status{};
    Payload response;
    if (mode == "tcp") {
      proxy->exchangeReliable(sample<Payload>(full), status, response, &timeout);
    } else {
      proxy->exchange(sample<Payload>(full), status, response, &timeout);
    }

    if (status != CommonAPI::CallStatus::SUCCESS || !(response == sample<Payload>(!full))) {
      std::cerr << "RPC response mismatch or timeout, full=" << full << " status=" << int(status) << '\n';
      return 1;
    }
    if (mode == "rediscover" && !full) {
      std::cout << "FIRST_REPLY" << std::endl;
      if (!wait_until([&] { return !proxy->isAvailable(); })) {
        return 1;
      }
      std::cout << "SERVICE_LOST" << std::endl;
      if (!wait_until([&] { return proxy->isAvailable(); })) {
        return 1;
      }
    }
  }

  std::cout << "validated 2 RPC responses\n";
  return 0;
}
