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

#include <vlink/base/bytes.h>
#include <vlink/base/logger.h>
#include <vlink/base/utils.h>
#include <vlink/external/launcher_api.h>
#include <vlink/publisher.h>

#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>

class SensorModule final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    lidar_topic_ = ctx.resolve_url(ctx.get_string("lidar_topic", "intra://launcher/lidar"));
    imu_topic_ = ctx.resolve_url(ctx.get_string("imu_topic", "intra://launcher/imu"));
    step_ = ctx.get_int("step", 1);
    max_samples_ = ctx.get_int("max_samples", 0);
    lidar_pub_ = std::make_unique<vlink::Publisher<vlink::Bytes>>(lidar_topic_);
    imu_pub_ = std::make_unique<vlink::Publisher<std::string>>(imu_topic_);
    return lidar_pub_->has_inited() && imu_pub_->has_inited();
  }

  bool on_start(vlink::LauncherContext& ctx) override {
    (void)ctx.set_status("streaming");
    VLOG_I("SensorModule[", ctx.name(), "] started in pid=", vlink::Utils::get_pid(), " lidar=", lidar_topic_,
           " imu=", imu_topic_);
    return true;
  }

  void on_tick(vlink::LauncherContext& ctx) override {
    counter_ += step_;
    (void)ctx.heartbeat();

    if (imu_pub_) {
      imu_buf_.assign("imu-pose-");
      append_i64(imu_buf_, counter_);
      (void)imu_pub_->publish(imu_buf_);
    }

    if (lidar_pub_) {
      lidar_buf_.assign("lidar-frame-");
      append_i64(lidar_buf_, counter_);
      (void)lidar_pub_->publish(
          vlink::Bytes::shallow_copy(reinterpret_cast<const uint8_t*>(lidar_buf_.data()), lidar_buf_.size()));
    }

    if (max_samples_ > 0 && counter_ >= max_samples_) {
      ctx.request_stop();
    }
  }

  void on_stop(vlink::LauncherContext& ctx) override {
    (void)ctx;
    lidar_pub_.reset();
    imu_pub_.reset();
  }

 private:
  static void append_i64(std::string& dst, int64_t val) {
    char tmp[32];
    const auto res = std::to_chars(tmp, tmp + sizeof(tmp), val);

    if (res.ec == std::errc()) {
      dst.append(tmp, static_cast<size_t>(res.ptr - tmp));
    }
  }

  std::string lidar_topic_;
  std::string imu_topic_;
  std::string imu_buf_;
  std::string lidar_buf_;
  int64_t step_{1};
  int64_t max_samples_{0};
  int64_t counter_{0};
  std::unique_ptr<vlink::Publisher<vlink::Bytes>> lidar_pub_;
  std::unique_ptr<vlink::Publisher<std::string>> imu_pub_;
};

class ConsumerModule final : public vlink::LauncherComponent<vlink::Bytes, std::string> {
 public:
  ConsumerModule()
      : LauncherComponent({"intra://launcher/lidar", "intra://launcher/imu"}, vlink::MessageLoop::kNoPriority, true) {}

 protected:
  bool on_component_start(vlink::LauncherContext& ctx) override {
    pid_ = vlink::Utils::get_pid();
    (void)ctx.set_status("fusing");
    return true;
  }

  void on_proc(vlink::LauncherContext& ctx, const vlink::Bytes& lidar_bytes, const std::string& imu) override {
    const uint64_t n = received_.fetch_add(1, std::memory_order_relaxed) + 1U;
    const std::string_view lidar_text = lidar_bytes.to_string_view();
    (void)ctx.heartbeat();
    VLOG_I_EVERY_MS(200, "ConsumerModule[", ctx.name(), "] pid=", pid_, " fused #", n, ": ", lidar_text, " + ", imu,
                    " (processed=", processed_count(), ", dropped=", dropped_count(), ")");
  }

  void on_component_stop(vlink::LauncherContext& ctx) override {
    VLOG_I("ConsumerModule[", ctx.name(), "] stopped: processed=", processed_count(), " dropped=", dropped_count());
  }

 private:
  int32_t pid_{0};
  std::atomic<uint64_t> received_{0};
};
