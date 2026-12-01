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

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "./base/condition_variable.h"
#include "./impl/ack_manager.h"
#include "./impl/client_impl.h"
#include "./someip_factory.h"

namespace vlink {

class SomeipClientImpl final : public ClientImpl {
 public:
  using Object = SomeipClient;
  static constexpr uint8_t kImplType = kClient | kSubscriber | kGetter;

  explicit SomeipClientImpl(const SomeipTransport& transport);

 private:
  void init() override;

  void deinit() override;

  void interrupt() override;

  const Transport* get_transport() const override;

  const AbstractNode* get_abstract_node() const override;

  bool is_connected() const override;

  bool call(const Bytes& req_data, MsgCallback&& callback, std::chrono::milliseconds timeout) override;

  struct CallbackState final {
    std::mutex mtx;
    ConditionVariable cv;
    bool active{true};
    size_t in_flight{0};
    std::vector<std::pair<uint64_t, size_t>> thread_in_flight;
  };

  SomeipTransport transport_;
  std::shared_ptr<CallbackState> callback_state_;
  std::shared_ptr<Object> object_;
  AckManager ack_manager_;

  VLINK_DISALLOW_COPY_AND_ASSIGN(SomeipClientImpl)
};

}  // namespace vlink
