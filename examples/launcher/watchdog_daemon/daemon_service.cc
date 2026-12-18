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

#include <vlink/base/helpers.h>
#include <vlink/base/logger.h>
#include <vlink/base/utils.h>
#include <vlink/external/launcher_api.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>

static std::atomic<bool> g_stop_service{false};

int main(int argc, char** argv) {
  vlink::Utils::set_console_utf8_output();

  int64_t hang_after = 0;

  for (int i = 1; i + 1 < argc; ++i) {
    if (std::string(argv[i]) == "--hang-after") {
      hang_after = vlink::Helpers::to_long(argv[++i], 0);
    }
  }

  vlink::Utils::register_terminate_signal(
      [](int sig) {
        (void)sig;
        g_stop_service.store(true, std::memory_order_release);
      },
      false, false);

  vlink::Logger::init("health_service");
  const bool supervised = vlink::LauncherNotify::is_active();
  const uint32_t wd_ms = vlink::LauncherNotify::watchdog_ms();
  const uint32_t interval_ms = (wd_ms > 0U) ? std::max<uint32_t>(30U, wd_ms / 3U) : 100U;

  CLOG_I("[Service pid=%d] supervised=%s watchdog_ms=%u hang_after=%jd", vlink::Utils::get_pid(),
         supervised ? "true" : "false", wd_ms, static_cast<intmax_t>(hang_after));

  std::this_thread::sleep_for(std::chrono::milliseconds(80));
  (void)vlink::LauncherNotify::set_status("initialized");
  (void)vlink::LauncherNotify::ready();

  int64_t beat = 0;

  while (!g_stop_service.load(std::memory_order_acquire) && !vlink::LauncherNotify::stop_requested()) {
    ++beat;

    if (hang_after <= 0 || beat <= hang_after) {
      if (beat == 1) {
        (void)vlink::LauncherNotify::set_status("healthy");
      }

      (void)vlink::LauncherNotify::heartbeat();
    } else if (beat == hang_after + 1) {
      CLOG_W("[Service pid=%d] simulating hang (stopping heartbeats)...", vlink::Utils::get_pid());
      (void)vlink::LauncherNotify::set_status("stalled");
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
  }

  CLOG_I("[Service pid=%d] stopping", vlink::Utils::get_pid());
  (void)vlink::LauncherNotify::stopping();
  vlink::Utils::register_terminate_signal(nullptr, false, false);
  return 0;
}
