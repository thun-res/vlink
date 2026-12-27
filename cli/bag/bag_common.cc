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

#include "./bag_common.h"

#include <vlink/base/condition_variable.h>
#include <vlink/base/helpers.h>
#include <vlink/base/utils.h>
#include <vlink/vlink.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

std::atomic_bool has_intra_bind{false};
std::atomic_bool data_has_changed{false};
std::atomic_bool quit_flag{false};
std::atomic_bool is_paused{false};
std::atomic_bool is_broken{false};
std::atomic_bool is_play_mode{false};
std::atomic<int64_t> pause_total_time{0};
std::atomic_bool update_flag{false};
std::atomic<double> play_rate{1.0};
std::atomic_bool is_split_mode{false};
std::atomic<int> split_count{0};
std::atomic_bool pause_to_next_flag{false};
std::atomic<int> compress_level{1};
std::atomic<int64_t> max_task_depth{0};
std::atomic<double> max_memory_size{0};
std::atomic<size_t> total_size{0};
std::atomic<double> total_real_size{0};
std::atomic_bool skip_blank{false};
std::atomic<uint8_t> time_method{kUseUnknown};

[[maybe_unused]] std::atomic<int> play_loop_index{-1};
[[maybe_unused]] std::atomic<int> play_loop_times{1};

[[maybe_unused]] std::atomic_bool has_quit{false};
[[maybe_unused]] bool quiet_flag{false};
[[maybe_unused]] bool detail_flag{false};

vlink::ConditionVariable quit_cv;
std::mutex print_mtx;
std::thread print_thread;
bool print_stopping{false};
vlink::ElapsedTimer main_elapsed_timer{vlink::ElapsedTimer::kMicro};
vlink::ElapsedTimer pause_elapsed_timer{vlink::ElapsedTimer::kMicro};
vlink::Function<int64_t()> time_callback;
vlink::Function<int64_t()> split_index_callback;

vlink::ElapsedTimer total_size_timer;

[[maybe_unused]] void start_print(int64_t start_time, int64_t total_time, int64_t date_time, bool restart) {
  static bool has_start = false;

  std::unique_lock lock(print_mtx);

  if (print_stopping || print_thread.joinable()) {
    return;
  }

  quit_flag = false;

  if (!has_start) {
    has_start = true;
    main_elapsed_timer.start();
    total_size_timer.start();
  } else if (restart) {
    main_elapsed_timer.restart();
    pause_elapsed_timer.stop();
    pause_total_time = 0;
  }

  print_thread = std::thread([start_time, total_time, date_time]() {
    int64_t print_time = 0;
    int split_index = 0;

    double percent = 0;

    while (!quit_flag) {
      std::unique_lock lock(print_mtx);
      quit_cv.wait_for(lock, std::chrono::milliseconds(50),
                       []() -> bool { return quit_flag || is_paused || update_flag; });

      if VUNLIKELY (quit_flag) {
        break;
      }

      update_flag = false;
      const bool paused = is_paused.load();
      lock.unlock();

      std::cout << "\033[2K\r";

      if VUNLIKELY (paused) {
        std::cout << "\033[33m";
      } else {
        if (data_has_changed) {
          data_has_changed = false;
          std::cout << "\033[32m";
        } else {
          std::cout << "\033[31m";
        }
      }

      if (time_callback) {
        print_time = time_callback();
      } else {
        const int64_t elapsed_us = std::max<int64_t>(main_elapsed_timer.get() - pause_total_time.load(), 0);
        print_time = start_time + static_cast<int64_t>(static_cast<double>(elapsed_us) * play_rate / 1000.0);
      }

      if (split_index_callback) {
        split_index = split_index_callback();
      }

      const auto method = time_method.load(std::memory_order_relaxed);
      const bool clock_time = method == kUseLocalTime || method == kUseUtcTime;
      std::string status_text;
      status_text.reserve(96);
      status_text += vlink::Helpers::format_milliseconds(
          clock_time ? (print_time + date_time) % kDayMilliseconds : print_time, false);

      if (is_play_mode) {
        status_text += '/';
        status_text += vlink::Helpers::format_milliseconds(
            clock_time ? (total_time + date_time) % kDayMilliseconds : total_time, false);
      }

      if (clock_time) {
        status_text += method == kUseLocalTime ? " LOC" : " UTC";
      }

      status_text += " | ";
      status_text += vlink::Helpers::double_to_string(static_cast<double>(print_time) / 1000.0, 2);
      status_text += "s | ";
      status_text += vlink::Helpers::format_rate_size(total_real_size);
      status_text += ' ';

      if (is_play_mode) {
        if (play_loop_times != 1) {
          status_text += "| ";
          status_text += std::to_string(play_loop_index + 1) + "-" +
                         (play_loop_times <= 0 ? "~" : std::to_string(play_loop_times));
          status_text += ' ';
        }

        if (split_count > 0) {
          status_text += "| ";
          status_text += std::to_string(split_index + 1) + "/" + std::to_string(split_count);
          status_text += ' ';
        }
      } else {
        if (is_split_mode) {
          status_text += "| ";
          status_text += std::to_string(split_index + 1) + "/~";
          status_text += ' ';
        }
      }

      const int64_t duration = std::max(total_time, static_cast<int64_t>(1));
      percent = (static_cast<double>(print_time) / static_cast<double>(duration)) * 100.0;

      if VUNLIKELY (percent < 0) {
        percent = 0;
      }

      if VUNLIKELY (percent > 100) {
        percent = 100;
      }

      std::string badge_text;
      const char* badge_color = "\033[44;37;1m";

      if VUNLIKELY (paused) {
        total_real_size = 0;
        total_size = 0;
        badge_color = "\033[43;37;1m";
        badge_text = " || ";

        if (is_play_mode) {
          badge_text += vlink::Helpers::double_to_string(percent, 1) + "% ";
        }
      } else if (is_play_mode) {
        badge_text = " >> " + vlink::Helpers::double_to_string(percent, 1) + "% ";
      } else {
        badge_text = " << ";
      }

      const int term_cols = vlink::Utils::get_terminal_size().first;

      if (term_cols > 0) {
        const auto max_cols = static_cast<size_t>(term_cols);
        const size_t badge_with_colon = badge_text.size() + 1;

        if (badge_with_colon >= max_cols) {
          status_text.clear();

          if (badge_text.size() > max_cols) {
            badge_text.resize(max_cols);
          }
        } else if (status_text.size() + badge_with_colon > max_cols) {
          const size_t avail = max_cols - badge_with_colon;

          if (avail > 3) {
            status_text.resize(avail - 3);
            status_text += "...";
          } else {
            status_text.resize(avail);
          }
        }
      }

      std::cout << status_text << badge_color << badge_text << "\033[0m";

      if (term_cols <= 0 || status_text.size() + badge_text.size() + 1 <= static_cast<size_t>(term_cols)) {
        std::cout << ":";
      }

      std::cout.flush();

      if VUNLIKELY (paused) {
        lock.lock();
        quit_cv.wait(lock, []() -> bool { return quit_flag || update_flag || !is_paused; });
        lock.unlock();

        total_size_timer.restart();
      }

      if (total_size_timer.get() >= 1000) {
        total_real_size = total_size.exchange(0, std::memory_order_relaxed);
        total_size_timer.restart();
      }
    }
  });
}

[[maybe_unused]] void stop_print() {
  std::thread thread_to_join;

  {
    std::unique_lock lock(print_mtx);

    if (print_stopping) {
      quit_cv.wait(lock, []() { return !print_stopping; });
      return;
    }

    quit_flag = true;
    is_paused = false;
    print_stopping = true;
    thread_to_join = std::move(print_thread);
  }

  quit_cv.notify_all();

  if VLIKELY (thread_to_join.joinable()) {
    thread_to_join.join();
  }

  {
    std::unique_lock lock(print_mtx);
    print_stopping = false;
  }

  quit_cv.notify_all();
}

[[maybe_unused]] void update_print() {
  {
    std::unique_lock lock(print_mtx);
    update_flag = true;
  }

  quit_cv.notify_all();
}

[[maybe_unused]] void reset_print() {
  {
    std::unique_lock lock(print_mtx);
  }

  quit_cv.notify_all();
}

[[maybe_unused]] void print_progress(double progress) {
  static constexpr int kProgressTotalCount = 50;

  progress = std::max(0.0, std::min(1.0, progress));

  int filled = static_cast<int>(std::lround(progress * kProgressTotalCount));

  if (filled > kProgressTotalCount) {
    filled = kProgressTotalCount;
  }

  int empty = kProgressTotalCount - filled;

  std::cout << "\033[2K\r";

  std::cout << "Progress: ["
            << "\033[32m" << std::string(filled, '#') << "\033[0m"  // 绿色
            << "\033[90m" << std::string(empty, '-') << "\033[0m"   // 灰色
            << "] ";

  std::cout << vlink::Helpers::double_to_string(progress * 100, 2) << " % ";

  std::cout.flush();
}

bool clone_paths_overlap(const std::filesystem::path& source, const std::filesystem::path& target,
                         bool split_name_by_time) {
  const auto source_files = bag_source_paths(source);
  const auto target_files = bag_member_paths(target, true);

  for (const auto& output : target_files) {
    if (bag_paths_contain(source_files, output)) {
      return true;
    }
  }

  std::string suffix = vlink::Helpers::path_to_string(target.extension());
  std::transform(suffix.begin(), suffix.end(), suffix.begin(), [](unsigned char c) { return std::tolower(c); });

  if (suffix != ".vdbx" && suffix != ".vcapx") {
    return false;
  }

  suffix.pop_back();
  const std::string target_stem = vlink::Helpers::path_to_string(target.stem());
  const auto output_dir = std::filesystem::absolute(target).parent_path();

  if (!std::filesystem::exists(output_dir)) {
    return false;
  }

  for (const auto& entry : std::filesystem::directory_iterator(output_dir)) {
    std::string extension = vlink::Helpers::path_to_string(entry.path().extension());
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return std::tolower(c); });

    if (extension != suffix) {
      continue;
    }

    const std::string name = vlink::Helpers::path_to_string(entry.path().stem());
    std::string output_name;
    bool matches = false;

    if (split_name_by_time) {
      static constexpr std::string_view kTimePattern = "0000-00-00_00-00-00-000";
      matches = name.size() >= kTimePattern.size();

      for (size_t i = 0; matches && i < kTimePattern.size(); ++i) {
        matches = kTimePattern[i] == '0' ? name[i] >= '0' && name[i] <= '9' : name[i] == kTimePattern[i];
      }

      if (matches && name.size() > kTimePattern.size()) {
        const auto begin = name.begin() + static_cast<std::string::difference_type>(kTimePattern.size() + 1);
        matches = name[kTimePattern.size()] == '.' && begin != name.end() && *begin != '0' &&
                  std::all_of(begin, name.end(), [](char c) { return c >= '0' && c <= '9'; });
      }

      output_name = name + suffix;
    } else {
      const auto dot = name.find_last_of('.');

      if (dot != std::string::npos && dot + 1 < name.size()) {
        const auto begin = name.begin() + static_cast<std::string::difference_type>(dot + 1);
        matches = *begin != '0' && std::all_of(begin, name.end(), [](char c) { return c >= '0' && c <= '9'; });
        output_name = target_stem;
        output_name.append(name, dot);
        output_name += suffix;
      }
    }

    if (matches && bag_paths_contain(source_files, output_dir / bag_path_from_utf8(output_name))) {
      return true;
    }
  }

  return false;
}
