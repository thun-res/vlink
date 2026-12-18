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

#include "../samples.h"

#ifdef INTEROP_COMMONAPI
#include <CommonAPI/CommonAPI.hpp>
#include <v1/cmtest/HelloProxy.hpp>
#include <v1/cmtest/HelloStubDefault.hpp>

class HelloService final : public v1::cmtest::HelloStubDefault {
 public:
  void echoMethod(const std::shared_ptr<CommonAPI::ClientId>, std::string message, echoMethodReply_t reply) override {
    reply(message);
  }
};
#else
#include <vlink/vlink.h>

#include "hello_types.h"
#endif

int main(int argc, char** argv) {
  if (argc != 3) {
    return 2;
  }

  const bool server = std::string_view(argv[1]) == "server";
  const bool event = std::string_view(argv[2]) == "hello_event";
  const std::vector<uint8_t> bytes{0x00, 0x80, 0xFF};
  std::atomic<unsigned> seen{0};
  auto receive = [&](const std::vector<uint8_t>& data) {
    seen.fetch_or(data.empty() ? 1U : data == bytes ? 2U : 4U, std::memory_order_relaxed);
  };
#ifdef INTEROP_COMMONAPI
  auto runtime = CommonAPI::Runtime::get();
  if (server) {
    auto stub = std::make_shared<HelloService>();
    if (!runtime->registerService("local", "cmtest.Hello", stub, "matrix-peer")) {
      return 1;
    }

    if (event) {
      serve_events([&](bool full) { stub->fireTestEventEvent(full ? bytes : std::vector<uint8_t>{}); });
    } else {
      std::cin.get();
    }
    return 0;
  }

  auto proxy = runtime->buildProxy<v1::cmtest::HelloProxy>("local", "cmtest.Hello", "matrix-peer");
  if (!proxy || !wait_until([&] { return proxy->isAvailable(); })) {
    return 1;
  }
  if (event) {
    auto& changed = proxy->getTestEventEvent();
    const auto id = changed.subscribe(receive);
    const bool ok = wait_until([&] { return seen.load() >= 3U; });
    changed.unsubscribe(id);
    return ok && seen.load() == 3U ? 0 : 1;
  }
  const CommonAPI::CallInfo timeout(3000);
  for (const auto* text : {"", u8"你好, SOME/IP"}) {
    std::string response;
    CommonAPI::CallStatus status{};
    proxy->echoMethod(text, status, response, &timeout);
    if (status != CommonAPI::CallStatus::SUCCESS || response != text) {
      return 1;
    }
  }
#else
  if (event) {
    const vlink::SomeipTransport transport(101, 29, {1}, 0x8001);
    if (server) {
      vlink::Publisher<cm_sample::ServiceHelloWorld_testEvent> pub(transport);
      serve_events([&](bool full) {
        pub.publish(cm_sample::ServiceHelloWorld_testEvent{full ? bytes : cm_sample::ByteArray{}});
      });
      return 0;
    }

    vlink::Subscriber<cm_sample::ServiceHelloWorld_testEvent> sub(transport);
    if (!sub.listen([&](const cm_sample::ServiceHelloWorld_testEvent& update) { receive(update.value); })) {
      return 1;
    }
    return wait_until([&] { return seen.load() >= 3U; }) && seen.load() == 3U ? 0 : 1;
  }

  const vlink::SomeipTransport transport(101, 29, 32000);
  if (server) {
    vlink::Server<cm_sample::EchoMethod_msg, cm_sample::EchoMethod_echo> node(transport);
    if (!node.listen([](const cm_sample::EchoMethod_msg& request, cm_sample::EchoMethod_echo& response) {
          response.value = request.value;
        })) {
      return 1;
    }

    std::cin.get();
    return 0;
  }

  vlink::Client<cm_sample::EchoMethod_msg, cm_sample::EchoMethod_echo> node(transport);
  if (!node.wait_for_connected(8s)) {
    return 1;
  }
  for (const auto* text : {"", u8"你好, SOME/IP"}) {
    cm_sample::EchoMethod_echo response;
    if (!node.invoke(cm_sample::EchoMethod_msg{text}, response, 3s) || response.value != text) {
      return 1;
    }
  }
#endif
  return 0;
}
