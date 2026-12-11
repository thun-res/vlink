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
#include <vlink/base/elapsed_timer.h>
#include <vlink/base/logger.h>
#include <vlink/external/launcher_api.h>
#include <vlink/publisher.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

class CameraDriverModule final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    topic_ = ctx.resolve_url(ctx.get_string("camera_topic", "intra://ad/camera/front"));
    pub_ = std::make_unique<vlink::Publisher<vlink::Bytes>>(topic_);
    return pub_->has_inited();
  }

  bool on_start(vlink::LauncherContext& ctx) override {
    (void)ctx.set_status("camera:ready");
    return true;
  }

  void on_tick(vlink::LauncherContext& ctx) override {
    const uint64_t fid = frame_id_.fetch_add(1, std::memory_order_relaxed) + 1U;
    (void)ctx.heartbeat();
    payload_ = "cam_frame=" + std::to_string(fid) +
               ";ts_us=" + std::to_string(vlink::ElapsedTimer::get_sys_timestamp(vlink::ElapsedTimer::kMicro));
    (void)pub_->publish(vlink::Bytes::shallow_copy(reinterpret_cast<const uint8_t*>(payload_.data()), payload_.size()));
  }

  void on_stop(vlink::LauncherContext& ctx) override {
    VLOG_I("[Camera] stopped after frames=", frame_id_.load(std::memory_order_relaxed), " unit=", ctx.name());
    pub_.reset();
  }

 private:
  std::string topic_;
  std::string payload_;
  std::atomic<uint64_t> frame_id_{0};
  std::unique_ptr<vlink::Publisher<vlink::Bytes>> pub_;
};

class PerceptionModule final : public vlink::LauncherComponent<vlink::Bytes> {
 public:
  PerceptionModule() : LauncherComponent({"intra://ad/camera/front"}, vlink::MessageLoop::kNoPriority, true) {}

 protected:
  bool on_component_init(vlink::LauncherContext& ctx) override {
    out_topic_ = ctx.resolve_url(ctx.get_string("obstacles_topic", "intra://ad/perception/obstacles"));
    enable_coro_ = ctx.get_bool("enable_coro", false);
    pub_ = std::make_unique<vlink::Publisher<vlink::Bytes>>(out_topic_);
    return pub_->has_inited();
  }

  bool on_component_start(vlink::LauncherContext& ctx) override {
    (void)ctx.set_status("perception:ready");
    (void)ctx.add_timer(
        200U, [this]() { wheel_ticks_.fetch_add(1, std::memory_order_relaxed); }, true, vlink::MessageLoop::kNoPriority,
        vlink::LauncherScheduler::TimerBackend::kWheel);
    ctx.exec(vlink::Schedule::Config(0U, vlink::MessageLoop::kNoPriority, 0U, 50U),
             [this]() { budget_checks_.fetch_add(1, std::memory_order_relaxed); })
        .on_execution_timeout([]() { VLOG_W("[Perception] startup self-check exceeded 50ms budget!"); });

#ifdef VLINK_ENABLE_COROUTINE
    if (enable_coro_) {
      (void)ctx.co_spawn(run_health_coro(ctx));
    }
#endif
    return true;
  }

  void on_proc(vlink::LauncherContext& ctx, const vlink::Bytes& cam_frame) override {
    const uint64_t n = detected_.fetch_add(1, std::memory_order_relaxed) + 1U;
    (void)ctx.heartbeat();
    out_buf_.assign("obs(");
    out_buf_.append(cam_frame.to_string_view());
    out_buf_.append("):vehicles=2");
    (void)pub_->publish(vlink::Bytes::shallow_copy(reinterpret_cast<const uint8_t*>(out_buf_.data()), out_buf_.size()));
    VLOG_I_EVERY_MS(200, "[Perception] frame #", n, " -> ", out_buf_);
  }

  void on_component_stop(vlink::LauncherContext& ctx) override {
    VLOG_I("[Perception] stopped: processed=", processed_count(), " wheel_ticks=", wheel_ticks_.load(),
           " checks=", budget_checks_.load(), " unit=", ctx.name());
    pub_.reset();
  }

 private:
#ifdef VLINK_ENABLE_COROUTINE
  static vlink::Co::Task<void> run_health_coro(vlink::LauncherContext& ctx) {
    uint64_t beat = 0;

    while (!ctx.cancellation_token().is_cancellation_requested()) {
      ++beat;

      if (beat == 1U || (beat % 5U) == 0U) {
        co_await ctx.co_exec(vlink::Schedule::Config(0U, vlink::MessageLoop::kNoPriority, 0U, 50U),
                             [&ctx, beat]() { (void)ctx.set_status("perception:coro#" + std::to_string(beat)); });
      }

      co_await ctx.delay_ms(120);
    }
  }
#endif

  std::string out_topic_;
  std::string out_buf_;
  bool enable_coro_{false};
  std::atomic<uint64_t> detected_{0};
  std::atomic<uint64_t> wheel_ticks_{0};
  std::atomic<uint64_t> budget_checks_{0};
  std::unique_ptr<vlink::Publisher<vlink::Bytes>> pub_;
};

class LocalizationModule final : public vlink::LauncherComponent<vlink::Bytes> {
 public:
  LocalizationModule() : LauncherComponent({"intra://ad/camera/front"}, vlink::MessageLoop::kNoPriority, true) {}

 protected:
  bool on_component_init(vlink::LauncherContext& ctx) override {
    out_topic_ = ctx.resolve_url(ctx.get_string("pose_topic", "intra://ad/localization/pose"));
    pub_ = std::make_unique<vlink::Publisher<std::string>>(out_topic_);
    return pub_->has_inited();
  }

  bool on_component_start(vlink::LauncherContext& ctx) override {
    (void)ctx.set_status("localization:ready");
    return true;
  }

  void on_proc(vlink::LauncherContext& ctx, const vlink::Bytes& cam_frame) override {
    const uint64_t n = poses_.fetch_add(1, std::memory_order_relaxed) + 1U;
    (void)ctx.heartbeat();
    (void)cam_frame;
    pose_buf_ = "pose(x=" + std::to_string(n * 2U) + ".0,y=0.1,yaw=0.02)";
    (void)pub_->publish(pose_buf_);
  }

  void on_component_stop(vlink::LauncherContext& ctx) override {
    VLOG_I("[Localization] stopped: poses=", poses_.load(std::memory_order_relaxed), " unit=", ctx.name());
    pub_.reset();
  }

 private:
  std::string out_topic_;
  std::string pose_buf_;
  std::atomic<uint64_t> poses_{0};
  std::unique_ptr<vlink::Publisher<std::string>> pub_;
};

class PlannerModule final : public vlink::LauncherComponent<vlink::Bytes, std::string> {
 public:
  PlannerModule()
      : LauncherComponent({"intra://ad/perception/obstacles", "intra://ad/localization/pose"},
                          vlink::MessageLoop::kNoPriority, true) {}

 protected:
  bool on_component_init(vlink::LauncherContext& ctx) override {
    out_topic_ = ctx.resolve_url(ctx.get_string("trajectory_topic", "intra://ad/planner/trajectory"));
    pub_ = std::make_unique<vlink::Publisher<vlink::Bytes>>(out_topic_);
    return pub_->has_inited();
  }

  bool on_component_start(vlink::LauncherContext& ctx) override {
    (void)ctx.set_status("planner:ready");
    return true;
  }

  void on_proc(vlink::LauncherContext& ctx, const vlink::Bytes& obs, const std::string& pose) override {
    const uint64_t n = plans_.fetch_add(1, std::memory_order_relaxed) + 1U;
    (void)ctx.heartbeat();
    traj_buf_.assign("traj#");
    traj_buf_.append(std::to_string(n)).append("|").append(pose).append("|").append(obs.to_string_view());
    (void)pub_->publish(
        vlink::Bytes::shallow_copy(reinterpret_cast<const uint8_t*>(traj_buf_.data()), traj_buf_.size()));
    VLOG_I_EVERY_MS(200, "[Planner] fused trajectory #", n, " pose=", pose);
  }

  void on_component_stop(vlink::LauncherContext& ctx) override {
    VLOG_I("[Planner] stopped: plans=", plans_.load(std::memory_order_relaxed), " unit=", ctx.name());
    pub_.reset();
  }

 private:
  std::string out_topic_;
  std::string traj_buf_;
  std::atomic<uint64_t> plans_{0};
  std::unique_ptr<vlink::Publisher<vlink::Bytes>> pub_;
};

class ControlRtModule final : public vlink::LauncherComponent<vlink::Bytes> {
 public:
  ControlRtModule() : LauncherComponent({"intra://ad/planner/trajectory"}, vlink::MessageLoop::kNoPriority, true) {}

 protected:
  bool on_component_start(vlink::LauncherContext& ctx) override {
    (void)ctx.set_status("control-rt:armed");
    return true;
  }

  void on_proc(vlink::LauncherContext& ctx, const vlink::Bytes& traj) override {
    const uint64_t n = cmds_.fetch_add(1, std::memory_order_relaxed) + 1U;
    (void)ctx.heartbeat();
    (void)ctx.set_status("control-rt:cmd#" + std::to_string(n));
    VLOG_I_EVERY_MS(200, "[ControlRT] dedicated lockfree cmd #", n, " bytes=", traj.size());
  }

  void on_component_stop(vlink::LauncherContext& ctx) override {
    VLOG_I("[ControlRT] stopped: cmds=", cmds_.load(std::memory_order_relaxed), " unit=", ctx.name());
  }

 private:
  std::atomic<uint64_t> cmds_{0};
};
