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

#include <vlink/base/elapsed_timer.h>
#include <vlink/base/logger_plugin_interface.h>
#include <vlink/base/message_loop.h>
#include <vlink/base/utils.h>
//
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../launcher_log.h"

namespace vlink {

namespace launcher {

class LogLoop final : public MessageLoop {
 public:
  ~LogLoop() override {
    quit();
    wait_for_quit();
  }

  bool enqueue(Callback&& task) {
    return post_untracked_task(std::move(task), TaskOverflowPolicy::kReject, TaskDropPolicy::kProtected);
  }
};

class LauncherLog final : public LoggerPluginInterface {
  VLINK_PLUGIN_REGISTER(LoggerPluginInterface)

 public:
  bool init(std::string_view app_name) noexcept override {
    try {
      auto url = Helpers::trim_string(Utils::get_env("VLINK_LAUNCHER_LOG_URL"));

      if (url.empty()) {
#ifdef VLINK_SUPPORT_SHM
        url = "shm://launcher/log?depth=64";
#else
        url = std::string(default_transport_scheme()) + "://launcher/log";
#endif
      }

      TransportOpts opts;
      opts.native_mode = launcher_parse_bool_str(Utils::get_env("VLINK_LAUNCHER_NATIVE")).value_or(opts.native_mode);
      opts.allow_ip = Utils::get_env("VLINK_LAUNCHER_ALLOW_IP");
      opts.peer_ip = Utils::get_env("VLINK_LAUNCHER_PEER_IP");
      std::string error;

      if (!validate_full_channel_url(url, "VLINK_LAUNCHER_LOG_URL", &error) ||
          !open_log_channel(publisher_, url, normalize_transport_opts(opts), &error)) {
        CLOG_E("LauncherLog: %s", error.c_str());
        return false;
      }

      packet_.hostname = launcher_truncate_utf8(Utils::get_host_name(), kMaxNameSize);
      packet_.app = Utils::get_env(std::string(kEnvParentName));

      if (!packet_.app.empty()) {
        packet_.app.push_back('/');
      }

      packet_.app.append(app_name);
      packet_.app.resize(launcher_utf8_safe_prefix_len(packet_.app, kMaxNameSize));
      packet_.pid = Utils::get_pid();
      packet_.text.reserve(kSlotReserve);
      write_buf_.resize(kQueueCapacity);
      read_buf_.resize(kQueueCapacity);

      for (auto& slot : write_buf_) {
        slot.text.reserve(kSlotReserve);
      }

      for (auto& slot : read_buf_) {
        slot.text.reserve(kSlotReserve);
      }

      loop_.emplace().set_name("launcher_log");
      return loop_->async_run();
    } catch (const std::exception&) {
      return false;
    }
  }

  bool log(int level, std::string_view str) noexcept override {
    try {
      if VUNLIKELY (!loop_ || !loop_->is_running() || loop_->is_in_same_thread() || level < Logger::kTrace ||
                    level > Logger::kFatal) {
        return false;
      }

      const auto now = ElapsedTimer::get_sys_timestamp(ElapsedTimer::kNano);
      const std::string_view truncated = str.substr(0U, launcher_utf8_safe_prefix_len(str, kMaxLogTextSize));
      std::string large;

      if VUNLIKELY (truncated.size() > kSlotReserve) {
        large.assign(truncated);
      }

      bool need_post = false;

      {
        std::lock_guard lock(mtx_);

        if VUNLIKELY (write_count_ >= kQueueCapacity) {
          return false;
        }

        auto& slot = write_buf_[write_count_++];
        slot.timestamp_ns = now;
        slot.level = static_cast<uint8_t>(level);

        if VUNLIKELY (!large.empty()) {
          slot.text.swap(large);
        } else {
          slot.text.assign(truncated);
        }

        if (!drain_armed_) {
          drain_armed_ = true;
          need_post = true;
        }
      }

      const bool posted = !need_post || loop_->enqueue([this]() { drain(); });

      if VUNLIKELY (!posted) {
        std::lock_guard lock(mtx_);

        if (write_count_ == 1U) {
          --write_count_;
        }

        drain_armed_ = false;
        return false;
      }

      return true;
    } catch (const std::exception&) {
      return false;
    }
  }

  void flush() noexcept override {
    try {
      if (!loop_ || !loop_->is_running() || loop_->is_in_same_thread()) {
        return;
      }

      PostTaskOptions options;
      options.overflow_policy = TaskOverflowPolicy::kBlock;
      options.drop_policy = TaskDropPolicy::kProtected;
      (void)loop_->post_task_handle([this]() { drain(); }, options).wait();
    } catch (const std::exception&) {
      CLOG_E("LauncherLog: flush failed.");
    }
  }

 private:
  static constexpr size_t kQueueCapacity = 256U;
  static constexpr size_t kSlotReserve = 256U;
  static constexpr size_t kMaxRetainedCapacity = 1024U;

  struct LogEntry final {
    uint64_t timestamp_ns{0U};
    uint8_t level{0U};
    std::string text;
  };

  void drain() noexcept {
    try {
      while (true) {
        size_t batch = 0U;

        {
          std::lock_guard lock(mtx_);

          if (write_count_ == 0U) {
            drain_armed_ = false;
            return;
          }

          write_buf_.swap(read_buf_);
          batch = write_count_;
          write_count_ = 0U;
        }

        for (size_t i = 0U; i < batch; ++i) {
          auto& slot = read_buf_[i];
          packet_.timestamp_ns = slot.timestamp_ns;
          packet_.level = slot.level;
          packet_.text.swap(slot.text);
          publisher_->publish(packet_);

          if VUNLIKELY (packet_.text.capacity() > kMaxRetainedCapacity) {
            std::string shrunk;
            shrunk.reserve(kSlotReserve);
            packet_.text.swap(shrunk);
          }
        }
      }
    } catch (const std::exception&) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      std::lock_guard lock(mtx_);
      drain_armed_ = false;
    }
  }

  std::unique_ptr<Publisher<LogPacket>> publisher_;
  LogPacket packet_;
  std::mutex mtx_;
  std::vector<LogEntry> write_buf_;
  std::vector<LogEntry> read_buf_;
  size_t write_count_{0U};
  bool drain_armed_{false};
  std::optional<LogLoop> loop_;
};

}  // namespace launcher

}  // namespace vlink

VLINK_PLUGIN_DECLARE(vlink::launcher::LauncherLog, 1, 0)
