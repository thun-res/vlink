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

#include <vlink/external/launcher/launcher.h>
//
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace vlink {

class LauncherProcessSampler final {
 public:
  void sample(std::vector<Launcher::ProcessDiag>& processes);

 private:
  struct Sample final {
    Launcher::ProcessDiag diag;
    uint64_t started{0U};
    double active_us{0.0};
  };

  std::mutex mtx_;
  uint64_t next_refresh_us_{0U};
  uint64_t sampled_us_{0U};
  std::unordered_map<int64_t, Sample> samples_;
};

}  // namespace vlink
