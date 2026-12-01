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
#include <v1/interop/ModelsProxy.hpp>
#include <v1/interop/ModelsStubDefault.hpp>

using Advanced = v1::interop::Models::Advanced;
using Metadata = v1::interop::Models::SwNameVersion;
#else
#include <vlink/vlink.h>

#include "advanced.h"
using Advanced = rich::AdvancedPayload;
#ifdef INTEROP_UCM
#include "ucm.h"
using Metadata = rich::ImplementationDataTypes_SwNameVersionType;
#endif
#endif

static Advanced advanced_sample(bool full) {
#ifdef INTEROP_COMMONAPI
  const auto text = full ? u8"车𐐷" : "";
#else
  const auto text = full ? u"车𐐷" : u"";
#endif
  if (full) {
    return Advanced{text, {{0x1234, 0x01020304}}, {0x1122, 0x3344}, uint32_t{0xDEADBEEF}};
  }

  return Advanced{text, {}, {}, uint16_t{0x5678}};
}

#if defined(INTEROP_COMMONAPI) || defined(INTEROP_UCM)
static Metadata metadata_sample(bool full) {
  return full ? Metadata{u8"定位", "2.5.0-rc1"} : Metadata{"", "0"};
}
#endif

#ifdef INTEROP_COMMONAPI
class ModelsService final : public v1::interop::ModelsStubDefault {
 public:
  void transform(const std::shared_ptr<CommonAPI::ClientId>, Advanced request, transformReply_t reply) override {
    reply(request == advanced_sample(false) ? advanced_sample(true) :
          request == advanced_sample(true) ? advanced_sample(false) : Advanced{});
  }

  void metadata(const std::shared_ptr<CommonAPI::ClientId>, Metadata request, metadataReply_t reply) override {
    reply(request == metadata_sample(false) ? metadata_sample(true) :
          request == metadata_sample(true) ? metadata_sample(false) : Metadata{});
  }
};
#else
static bool equal(const Advanced& a, const Advanced& b) {
  return a.title == b.title && a.lookup == b.lookup && a.samples == b.samples && a.choice == b.choice;
}

#ifdef INTEROP_UCM
static bool equal(const Metadata& a, const Metadata& b) { return a.Name == b.Name && a.Version == b.Version; }
#endif

template <typename PayloadT>
static int rpc(bool server, uint16_t method, PayloadT (*make_sample)(bool)) {
  const vlink::SomeipTransport transport(0x5241, 1, method);
  if (server) {
    vlink::Server<PayloadT, PayloadT> node(transport);
    if (!node.listen([&](const PayloadT& request, PayloadT& response) {
          if (equal(request, make_sample(false))) {
            response = make_sample(true);
          } else if (equal(request, make_sample(true))) {
            response = make_sample(false);
          }
        })) {
      return 1;
    }

    std::cin.get();
    return 0;
  }

  vlink::Client<PayloadT, PayloadT> node(transport);
  if (!node.wait_for_connected(8s)) {
    return 1;
  }
  for (bool full : {false, true}) {
    PayloadT response;
    if (!node.invoke(make_sample(full), response, 3s) || !equal(response, make_sample(!full))) {
      return 1;
    }
  }
  return 0;
}
#endif

int main(int argc, char** argv) {
  if (argc != 3) {
    return 2;
  }

  const bool server = std::string_view(argv[1]) == "server";
  const bool advanced = std::string_view(argv[2]) == "advanced";
#ifdef INTEROP_COMMONAPI
  auto runtime = CommonAPI::Runtime::get();
  if (server) {
    auto stub = std::make_shared<ModelsService>();
    if (!runtime->registerService("local", "interop.Models", stub, "matrix-peer")) {
      return 1;
    }

    std::cin.get();
    return 0;
  }

  auto proxy = runtime->buildProxy<v1::interop::ModelsProxy>("local", "interop.Models", "matrix-peer");
  if (!proxy || !wait_until([&] { return proxy->isAvailable(); })) {
    return 1;
  }
  const CommonAPI::CallInfo timeout(3000);
  for (bool full : {false, true}) {
    CommonAPI::CallStatus status{};
    if (advanced) {
      Advanced response;
      proxy->transform(advanced_sample(full), status, response, &timeout);
      if (status != CommonAPI::CallStatus::SUCCESS || !(response == advanced_sample(!full))) {
        return 1;
      }
    } else {
      Metadata response;
      proxy->metadata(metadata_sample(full), status, response, &timeout);
      if (status != CommonAPI::CallStatus::SUCCESS || !(response == metadata_sample(!full))) {
        return 1;
      }
    }
  }
  return 0;
#else
  if (advanced) {
    return rpc(server, 7, advanced_sample);
  }
#ifdef INTEROP_UCM
  return rpc(server, 8, metadata_sample);
#else
  return 2;
#endif
#endif
}
