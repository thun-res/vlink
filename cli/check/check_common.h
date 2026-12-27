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

#include <vlink/base/helpers.h>
#include <vlink/base/message_loop.h>
#include <vlink/base/utils.h>
#include <vlink/extension/discovery_viewer.h>
#include <vlink/version.h>
#include <vlink/vlink.h>
#ifdef VLINK_SUPPORT_FDBUS
#include <vlink/transports/fdbus_transport.h>
#endif
#ifdef VLINK_SUPPORT_SHM
#include <vlink/transports/shm_transport.h>
#endif

#include <algorithm>
#include <argparse/argparse.hpp>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/resource.h>
#include <sys/wait.h>
#endif

#if defined(__linux__) || defined(__ANDROID__)
#include <net/if.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

[[maybe_unused]] static constexpr int kMulticastDiscovery[] = {239, 255, 0, 100};
[[maybe_unused]] static constexpr int kMulticastDds[] = {239, 255, 0, 1};

inline constexpr char kColorReset[] = "\033[0m";
inline constexpr char kColorPass[] = "\033[32m";
inline constexpr char kColorWarn[] = "\033[33m";
inline constexpr char kColorFail[] = "\033[31m";
inline constexpr char kColorInfo[] = "\033[36m";
inline constexpr char kColorHeader[] = "\033[44;37;1m";

inline int check_table_width() {
  const int columns = vlink::Utils::get_terminal_size().first;
  return columns > 0 ? std::min(columns, 106) : 106;
}

inline int check_title_width(int width = check_table_width()) {
  return width < 106 ? std::clamp(width - 8, 0, 40) : 50;
}

inline void print_check_row(const char* color, std::string_view title, std::string_view status,
                            std::string_view detail) {
  const int width = check_table_width();
  const int title_width = check_title_width(width);
  const bool wrap_title = static_cast<int>(title.size()) >= title_width;
  const int remaining = width - (wrap_title ? 0 : title_width) - static_cast<int>(status.size());
  std::cout << color << std::left << std::setw(title_width) << title << std::right;

  if (wrap_title) {
    std::cout << '\n';
  }

  std::cout << status;

  if (remaining < static_cast<int>(detail.size()) + 2) {
    std::cout << "\n  " << detail;
  } else {
    std::cout << std::setw(remaining) << detail;
  }

  std::cout << kColorReset << std::endl;
}

int check_test();

int check_env(bool available_case, const std::string& prefix);

int check_diag(bool all_case, bool show_summary, const std::string& filter);
