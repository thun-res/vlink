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

#include <atomic>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

template <typename PayloadT>
static PayloadT sample(bool full) {
#ifdef INTEROP_UTF16
  const auto text = full ? u"车éAZ" : u"";
#else
  const auto text = full ? u8"车éAZ" : u8"";
#endif
  std::vector<uint8_t> values;
  if (full) {
#ifdef INTEROP_BULK
    values.reserve(8192);
    for (size_t i = 0; i < 2048; ++i) {
      values.insert(values.end(), {0, 128, 255, 55});
    }
#else
    values = {0, 128, 255, 55};
#endif
  }

  return PayloadT{static_cast<uint16_t>(full ? 0x12A5 : 0xFE01), text, std::move(values),
                  static_cast<uint16_t>(full ? 0xBEEF : 0x0080)};
}

template <typename PredicateT>
static bool wait_until(PredicateT&& ready) {
  const auto deadline = std::chrono::steady_clock::now() + 8s;
  while (!ready() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(20ms);
  }

  return ready();
}

template <typename PublishT>
static void serve_events(PublishT&& publish) {
  std::string command;
  while (std::getline(std::cin, command)) {
    publish(false);
    publish(true);
  }
}
