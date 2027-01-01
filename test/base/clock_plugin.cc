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

#include "./base/clock_plugin_interface.h"

class FrozenTestClock final : public vlink::ClockPluginInterface {
  VLINK_PLUGIN_REGISTER(vlink::ClockPluginInterface)

 public:
  bool init(std::string_view config) noexcept override { return config == "frozen"; }

  [[nodiscard]] uint64_t now_ns() const noexcept override { return 123'456'789ULL; }

  [[nodiscard]] bool is_paused() const noexcept override { return true; }

  [[nodiscard]] double get_rate() const noexcept override { return 0.0; }
};

VLINK_PLUGIN_DECLARE(FrozenTestClock, 1, 0)

// NOLINTEND
