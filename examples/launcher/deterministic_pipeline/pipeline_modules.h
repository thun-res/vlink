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
#include <vlink/base/format.h>
#include <vlink/base/logger.h>
#include <vlink/external/launcher_api.h>
#include <vlink/getter.h>
#include <vlink/publisher.h>
#include <vlink/setter.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <string>

using FrameSample = std::array<uint64_t, 2>;  // Frame ID and measurement.

class CameraDriverModule final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    camera_ = vlink::Setter<uint64_t>::create_unique(ctx.resolve_url("intra://ad/camera/front#direct"));

    if (ctx.get_bool("replay", false)) {
      input_ = vlink::Getter<uint64_t>::create_unique(ctx.resolve_url("intra://ad/replay#direct"));
      return camera_->has_inited() && input_->has_inited();
    }

    return camera_->has_inited();
  }

  void on_tick(vlink::LauncherContext& ctx) override {
    if (input_) {
      const auto frame = input_->get();

      if (!frame) {
        return;
      }

      camera_->set(*frame);
    } else {
      camera_->set(++frame_id_);
    }

    (void)ctx.heartbeat();
  }

 private:
  uint64_t frame_id_{0U};
  vlink::Getter<uint64_t>::UniquePtr input_;
  vlink::Setter<uint64_t>::UniquePtr camera_;
};

class PerceptionModule final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    camera_ = vlink::Getter<uint64_t>::create_unique(ctx.resolve_url("intra://ad/camera/front#direct"));
    obstacles_ = vlink::Setter<FrameSample>::create_unique(ctx.resolve_url("intra://ad/perception/obstacles#direct"));
    return camera_->has_inited() && obstacles_->has_inited();
  }

  bool on_start(vlink::LauncherContext& ctx) override {
    (void)ctx.set_status("perception:ready");
    (void)ctx.add_timer(
        200U, [this]() { wheel_ticks_.fetch_add(1, std::memory_order_relaxed); }, true, vlink::MessageLoop::kNoPriority,
        vlink::LauncherScheduler::TimerBackend::kWheel);
    ctx.exec(vlink::Schedule::Config(0U, vlink::MessageLoop::kNoPriority, 0U, 50U),
             [this]() { budget_checks_.fetch_add(1, std::memory_order_relaxed); })
        .on_execution_timeout([]() { VLOG_W("[Perception] startup self-check exceeded 50ms budget!"); });

#ifdef VLINK_ENABLE_COROUTINE
    if (ctx.get_bool("enable_coro", false)) {
      report_ = ctx.spawn_routine("report",
                                  [this, &ctx](const vlink::LauncherRoutine::Context& self) -> vlink::Co::Task<void> {
                                    while (co_await self.wait()) {
                                      const auto frame = latest_frame_.load(std::memory_order_acquire);
                                      (void)ctx.set_status("perception:frame#" + std::to_string(frame));
                                    }
                                  });
      return report_.state() != vlink::LauncherRoutine::State::kInvalid;
    }
#endif

    return true;
  }

  void on_tick(vlink::LauncherContext& ctx) override {
    const auto frame = camera_->get();

    if (frame) {
      obstacles_->set({*frame, *frame % 3U});
      (void)ctx.heartbeat();

#ifdef VLINK_ENABLE_COROUTINE
      latest_frame_.store(*frame, std::memory_order_release);
      (void)report_.notify();
#endif
    }
  }

  void on_stop(vlink::LauncherContext& ctx) override {
    CLOG_I("[Perception] stopped: wheel_ticks=%ju checks=%ju unit=%s",
           static_cast<uintmax_t>(wheel_ticks_.load(std::memory_order_relaxed)),
           static_cast<uintmax_t>(budget_checks_.load(std::memory_order_relaxed)), ctx.name().c_str());
  }

 private:
#ifdef VLINK_ENABLE_COROUTINE
  vlink::LauncherRoutine report_;
  std::atomic<uint64_t> latest_frame_{0U};
#endif

  vlink::Getter<uint64_t>::UniquePtr camera_;
  vlink::Setter<FrameSample>::UniquePtr obstacles_;
  std::atomic<uint64_t> wheel_ticks_{0U};
  std::atomic<uint64_t> budget_checks_{0U};
};

class LocalizationModule final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    camera_ = vlink::Getter<uint64_t>::create_unique(ctx.resolve_url("intra://ad/camera/front#direct"));
    pose_ = vlink::Setter<FrameSample>::create_unique(ctx.resolve_url("intra://ad/localization/pose#direct"));
    return camera_->has_inited() && pose_->has_inited();
  }

  void on_tick(vlink::LauncherContext& ctx) override {
    const auto frame = camera_->get();

    if (frame) {
      pose_->set({*frame, *frame * 2U});
      (void)ctx.heartbeat();
    }
  }

 private:
  vlink::Getter<uint64_t>::UniquePtr camera_;
  vlink::Setter<FrameSample>::UniquePtr pose_;
};

class PlannerModule final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    obstacles_ = vlink::Getter<FrameSample>::create_unique(ctx.resolve_url("intra://ad/perception/obstacles#direct"));
    pose_ = vlink::Getter<FrameSample>::create_unique(ctx.resolve_url("intra://ad/localization/pose#direct"));
    const auto topic = ctx.resolve_url(ctx.get_string("trajectory_topic", "intra://ad/planner/trajectory"));
    pub_ = vlink::Publisher<vlink::Bytes>::create_unique(topic);
    return obstacles_->has_inited() && pose_->has_inited() && pub_->has_inited();
  }

  void on_tick(vlink::LauncherContext& ctx) override {
    const auto obstacles = obstacles_->get();
    const auto pose = pose_->get();

    if (!obstacles || !pose || obstacles->front() != pose->front()) {
      (void)ctx.set_status("planner:waiting for matching inputs");
      return;
    }

    const auto& [frame, vehicles] = *obstacles;
    char trajectory[80];
    const auto result =
        vlink::format::format_to(trajectory, "frame={} x={} vehicles={}", frame, pose->back(), vehicles);
    const auto* data = reinterpret_cast<const uint8_t*>(trajectory);

    if (pub_->publish(vlink::Bytes::shallow_copy(data, result.size))) {
      (void)ctx.set_status("planner:frame#" + std::to_string(frame));
      (void)ctx.heartbeat();
    } else {
      (void)ctx.set_status("planner:publish failed");
    }
  }

 private:
  vlink::Getter<FrameSample>::UniquePtr obstacles_;
  vlink::Getter<FrameSample>::UniquePtr pose_;
  vlink::Publisher<vlink::Bytes>::UniquePtr pub_;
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
    const uint64_t n = processed_count() + 1U;
    (void)ctx.heartbeat();
    (void)ctx.set_status("control-rt:cmd#" + std::to_string(n));
    VLOG_I_EVERY_MS(200, "[ControlRT] dedicated lockfree cmd #", n, " bytes=", traj.size());
  }

  void on_component_stop(vlink::LauncherContext& ctx) override {
    CLOG_I("[ControlRT] stopped: cmds=%ju unit=%s", static_cast<uintmax_t>(processed_count()), ctx.name().c_str());
  }
};
