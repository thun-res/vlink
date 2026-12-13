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

// NOLINTBEGIN

#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include "vlink/base/deadline_timer.h"
#include "vlink/external/launcher_api.h"

namespace vlink_launcher_test {

template <typename... ArgsT>
void append_trace(const std::string& path, const ArgsT&... args) {
  if (!path.empty()) {
    std::ofstream out(path, std::ios::app);
    (out << ... << args) << '\n';
  }
}

class ProbeModule final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    auto_stop_after_ = ctx.get_int("auto_stop_after");
    const auto url = ctx.resolve_url(ctx.get_string("url", "shm://probe/raw"));
    append_trace(trace_file_, "init:", ctx.name(), ":tag=", ctx.get_string("tag"), ":num=", ctx.get_int("num"),
                 ":flag=", ctx.get_bool("flag"), ":ratio=", static_cast<int>(ctx.get_double("ratio") * 10.0),
                 ":url=", url);

    if (ctx.get_bool("stop_on_init")) {
      ctx.request_stop();
    }

    if (ctx.get_bool("notify_stopping")) {
      (void)vlink::LauncherNotify::stopping();
    }

    const vlink::DeadlineTimer deadline(ctx.get_int("init_wait_ms"));

    while (deadline.remaining_time() > 0) {
      if (ctx.cancellation_token().is_cancellation_requested()) {
        return false;
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    return !ctx.get_bool("fail_init");
  }

  bool on_start(vlink::LauncherContext& ctx) override {
    append_trace(trace_file_, "start:", ctx.name());

    if (ctx.get_bool("stop_on_start")) {
      ctx.request_stop();
    }

    const auto status = ctx.get_string("status_text");

    if (!status.empty()) {
      (void)ctx.set_status(status);
    }

    const auto slow_ms = ctx.get_int("post_slow_ms");

    if (slow_ms > 0) {
      (void)ctx.post([slow_ms]() { std::this_thread::sleep_for(std::chrono::milliseconds(slow_ms)); });
    }

    const auto delay_ms = ctx.get_int("exec_delay_ms");

    if (delay_ms > 0) {
      const vlink::Schedule::Config cfg(static_cast<uint32_t>(delay_ms));
      return ctx.exec(cfg, [this, delay_ms]() { append_trace(trace_file_, "exec_delayed:", delay_ms); }).dispatch();
    }

    return true;
  }

  void on_tick(vlink::LauncherContext& ctx) override {
    const auto count = ticks_.fetch_add(1, std::memory_order_relaxed) + 1;

    if (count == 1) {
      append_trace(trace_file_, "tick:", ctx.name(), ":1");
    }

    if (auto_stop_after_ > 0 && count >= auto_stop_after_) {
      ctx.request_stop();
    }
  }

  void on_stop(vlink::LauncherContext& ctx) override {
    std::this_thread::sleep_for(std::chrono::milliseconds(ctx.get_int("stop_delay_ms")));
    append_trace(trace_file_, "stop:", ctx.name());

    if (ctx.get_bool("throw_on_stop")) {
      throw std::runtime_error("injected stop error");
    }
  }

 private:
  std::string trace_file_;
  int64_t auto_stop_after_{0};
  std::atomic<int64_t> ticks_{0};
};

class FusionComponent final : public vlink::LauncherComponent<std::string, int32_t> {
 protected:
  bool on_component_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    throw_first_ = ctx.get_bool("throw_first");
    append_trace(trace_file_, "fusion_init:", ctx.name(), ":ch0=", channel_url(0U), ":ch1=", channel_url(1U));
    return true;
  }

  void on_proc(vlink::LauncherContext& ctx, const std::string& primary, const int32_t& aux) override {
    append_trace(trace_file_, "fusion_proc:", ctx.name(), ":", primary, ":", aux,
                 ":same_loop=", ctx.loop().is_in_same_thread());

    if (std::exchange(throw_first_, false)) {
      throw std::runtime_error("injected component proc error");
    }
  }

  void on_component_stop(vlink::LauncherContext& ctx) override {
    append_trace(trace_file_, "fusion_stop:", ctx.name(), ":", ++stop_count_);
  }

 private:
  std::string trace_file_;
  bool throw_first_{false};
  int stop_count_{0};
};

}  // namespace vlink_launcher_test

// NOLINTEND
