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

#include <vlink/vlink.h>

#include "matrix_payload.h"
#include "samples.h"
#include "vehicle_payload.h"

using Payload = interop::SimplePayload;

static bool matches(const Payload& value, bool full) {
  const auto expected = sample<Payload>(full);
  return value.sequence == expected.sequence && value.name == expected.name && value.values == expected.values &&
         value.tail == expected.tail;
}

using Vehicle = interop::VehicleState;

static bool same_vehicle(const Vehicle& a, const Vehicle& b) {
  auto same_position = [](const auto& p, const auto& q) { return p.x == q.x && p.y == q.y; };
  return a.sequence == b.sequence && a.valid == b.valid && a.mode == b.mode && a.temperature == b.temperature &&
         a.name == b.name && same_position(a.position, b.position) && a.samples == b.samples &&
         std::equal(a.objects.begin(), a.objects.end(), b.objects.begin(), b.objects.end(), same_position) &&
         a.payload == b.payload && a.matrix == b.matrix;
}

static int vehicle_rpc(bool server) {
  const vlink::SomeipTransport transport(0x5241, 1, 6);
  if (server) {
    vlink::Server<Vehicle, Vehicle> node(transport);
    if (!node.listen([](const Vehicle& request, Vehicle& response) {
          if (same_vehicle(request, Vehicle{})) {
            response = Vehicle::make_default();
          } else if (same_vehicle(request, Vehicle::make_default())) {
            response = Vehicle{};
          } else {
            response.sequence = 0xFFFFFFFF;
          }
        })) {
      return 1;
    }

    std::cin.get();
    return 0;
  }

  vlink::Client<Vehicle, Vehicle> node(transport);
  if (!node.wait_for_connected(8s)) {
    return 1;
  }

  for (bool full : {false, true}) {
    Vehicle response;
    if (!node.invoke(full ? Vehicle::make_default() : Vehicle{}, response, 3s) ||
        !same_vehicle(response, full ? Vehicle{} : Vehicle::make_default())) {
      return 1;
    }
  }

  return 0;
}

static int field_rw(bool server) {
  const vlink::SomeipTransport get_method(0x5241, 1, 4);
  const vlink::SomeipTransport set_method(0x5241, 1, 5);
  if (server) {
    std::mutex mutex;
    auto reading = sample<Payload>(false);
    vlink::Server<vlink::Bytes, Payload> getter(get_method);
    vlink::Server<Payload, Payload> setter(set_method);
    if (!getter.listen([&](const vlink::Bytes& request, Payload& response) {
          if (request.size() == 0) {
            std::lock_guard lock(mutex);
            response = reading;
          }
        }) || !setter.listen([&](const Payload& request, Payload& response) {
          std::lock_guard lock(mutex);
          reading = request;
          response = reading;
        })) {
      return 1;
    }

    std::cin.get();
    return 0;
  }

  vlink::Client<vlink::Bytes, Payload> getter(get_method);
  vlink::Client<Payload, Payload> setter(set_method);
  if (!getter.wait_for_connected(8s) || !setter.wait_for_connected(8s)) {
    return 1;
  }

  Payload value;
  for (bool full : {true, false}) {
    if (!setter.invoke(sample<Payload>(full), value, 3s) || !matches(value, full) ||
        !getter.invoke(vlink::Bytes{}, value, 3s) || !matches(value, full)) {
      return 1;
    }
  }

  return 0;
}

static int oneway(bool server) {
  const vlink::SomeipTransport transport(0x5241, 1, 3);
  if (server) {
    std::atomic<unsigned> seen{0};
    vlink::Server<Payload> node(transport);
    if (!node.listen([&](const Payload& value) {
          seen.fetch_or(matches(value, true) ? 1U : matches(value, false) ? 2U : 4U, std::memory_order_relaxed);
        })) {
      return 1;
    }

    return wait_until([&] { return seen.load() >= 3U; }) && seen.load() == 3U ? 0 : 1;
  }

  vlink::Client<Payload> node(transport);
  if (!node.wait_for_connected(8s) || !node.send(sample<Payload>(false)) || !node.send(sample<Payload>(true))) {
    return 1;
  }

  std::cin.get();
  return 0;
}

int main(int argc, char** argv) {
  if (argc != 3) {
    return 2;
  }

  const bool server = std::string_view(argv[1]) == "server";
  const std::string_view mode(argv[2]);
  if (mode == "vehicle") {
    return vehicle_rpc(server);
  }
  if (mode == "field_rw") {
    return field_rw(server);
  }
  if (mode == "oneway") {
    return oneway(server);
  }
  if (mode == "field_initial") {
    const vlink::SomeipTransport transport(0x5241, 1, {2}, 0x8002, true);
    if (server) {
      vlink::Setter<Payload> setter(transport);
      setter.set(sample<Payload>(true));
      std::cout << "FIELD_READY" << std::endl;
      std::cin.get();
      return 0;
    }

    vlink::Getter<Payload> getter(transport);
    if (!getter.wait_for_value(8s)) {
      return 1;
    }
    const auto value = getter.get();
    return value && matches(*value, true) ? 0 : 1;
  }
  if (mode == "event" || mode == "event_tcp") {
    const vlink::SomeipTransport transport(0x5241, 1, {static_cast<uint16_t>(mode == "event" ? 1 : 3)}, mode == "event" ? 0x8001 : 0x8003);
    if (server) {
      vlink::Publisher<Payload> pub(transport);
      serve_events([&](bool full) { pub.publish(sample<Payload>(full)); });
      return 0;
    }

    std::atomic<unsigned> received{0};
    vlink::Subscriber<Payload> sub(transport);
    if (!sub.listen([&](const Payload& value) {
          received.fetch_or(matches(value, true) ? 1U : matches(value, false) ? 2U : 4U, std::memory_order_relaxed);
        })) {
      return 1;
    }

    const bool ok = wait_until([&] { return received.load(std::memory_order_relaxed) >= 3U; });
    std::cout << "event sample mask=" << received.load() << std::endl;
    return ok && received.load() == 3U ? 0 : 1;
  }

  const vlink::SomeipTransport transport(0x5241, mode == "instance_mismatch" ? 2 : 1, mode == "tcp" || mode == "burst" ? 2 : 1);
  if (server) {
    vlink::Server<Payload, Payload> node(transport);
    if (!node.listen([mode](const Payload& request, Payload& response) {
          if (mode == "burst") {
            response = request;
            response.sequence ^= 0x8000;
          } else if (matches(request, false)) {
            response = sample<Payload>(true);
          } else if (matches(request, true)) {
            response = sample<Payload>(false);
          }
        })) {
      return 1;
    }

    std::cin.get();
    return 0;
  }

  vlink::Client<Payload, Payload> node(transport);
  if (mode == "instance_mismatch") {
    return node.wait_for_connected(4s) ? 1 : 0;
  }
  if (!node.wait_for_connected(8s)) {
    std::cerr << "service discovery timeout\n";
    return 1;
  }

  if (mode == "burst") {
    std::vector<std::future<Payload>> pending;
    for (uint16_t i = 0; i < 32; ++i) {
      auto request = sample<Payload>(i % 2 != 0);
      request.sequence = i;
      pending.push_back(node.async_invoke(request));
    }

    for (uint16_t i = 0; i < pending.size(); ++i) {
      if (pending[i].wait_for(3s) != std::future_status::ready) {
        return 1;
      }
      auto response = pending[i].get();
      if (response.sequence != (0x8000U | i)) {
        return 1;
      }
      response.sequence = i % 2 ? 0x12A5 : 0xFE01;
      if (!matches(response, i % 2 != 0)) {
        return 1;
      }
    }
    return 0;
  }

  for (bool full : {false, true}) {
    Payload response;
    if (!node.invoke(sample<Payload>(full), response, 3s) || !matches(response, !full)) {
      std::cerr << "RPC response mismatch or timeout, full=" << full << '\n';
      return 1;
    }
    if (mode == "rediscover" && !full) {
      std::cout << "FIRST_REPLY" << std::endl;
      if (!wait_until([&] { return !node.is_connected(); })) {
        return 1;
      }
      std::cout << "SERVICE_LOST" << std::endl;
      if (!node.wait_for_connected(8s)) {
        return 1;
      }
    }
  }

  std::cout << "validated 2 RPC responses\n";
  return 0;
}
