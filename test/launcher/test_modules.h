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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "vlink/base/utils.h"
#include "vlink/external/launcher_api.h"
#include "vlink/publisher.h"
#include "vlink/subscriber.h"

namespace vlink_launcher_test {

inline void append_trace(const std::string& path, const std::string& line) {
  if (path.empty()) {
    return;
  }

  static std::mutex trace_mtx;
  std::lock_guard lock(trace_mtx);
  std::ofstream ofs(path, std::ios::app);

  if (ofs.is_open()) {
    ofs << line << "\n";
    ofs.flush();
  }
}

inline std::string current_tid_str() { return std::to_string(vlink::Utils::get_native_thread_id()); }

class ProbeModule final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    const std::string tag = ctx.get_string("tag", "default");
    const int64_t num = ctx.get_int("num", 0);
    const bool flag = ctx.get_bool("flag", false);
    const double ratio = ctx.get_double("ratio", 0.0);
    const std::string url = ctx.resolve_url(ctx.get_string("url", "shm://probe/raw"));
    auto_stop_after_ = ctx.get_int("auto_stop_after", 0);
    send_heartbeat_ = ctx.get_bool("heartbeat", false);
    heartbeat_limit_ = ctx.get_int("heartbeat_limit", 0);
    status_text_ = ctx.get_string("status_text", "");
    tick_set_status_ = ctx.get_bool("tick_set_status", false);
    record_start_ts_ = ctx.get_bool("record_start_ts", false);
    notify_ready_ = ctx.get_bool("notify_ready", false);
    throw_on_tick_ = ctx.get_bool("throw_on_tick", false);
    throw_on_stop_ = ctx.get_bool("throw_on_stop", false);
    post_slow_ms_ = ctx.get_int("post_slow_ms", 0);
    exec_slow_ms_ = ctx.get_int("exec_slow_ms", 0);
    exec_delay_ms_ = ctx.get_int("exec_delay_ms", 0);
    timer_block_ms_ = ctx.get_int("timer_block_ms", 0);
    stop_delay_ms_ = ctx.get_int("stop_delay_ms", 0);

    append_trace(trace_file_, "init:" + ctx.name() + ":group=" + ctx.group() + ":tag=" + tag +
                                  ":num=" + std::to_string(num) + ":flag=" + (flag ? "1" : "0") +
                                  ":ratio=" + std::to_string(static_cast<int>(ratio * 10.0)) + ":url=" + url +
                                  ":pid=" + vlink::Utils::get_pid_str() + ":tid=" + current_tid_str());

    if (ctx.get_bool("dump_params", false)) {
      append_trace(trace_file_, "params:" + ctx.name() + ":" + ctx.params_json());
      append_trace(trace_file_, "fallback:" + ctx.name() + ":int=" + std::to_string(ctx.get_int("tag", 99)) +
                                    ":bool=" + (ctx.get_bool("num", true) ? "1" : "0") +
                                    ":double=" + std::to_string(static_cast<int>(ctx.get_double("tag", 7.0))) +
                                    ":str=" + ctx.get_string("num", "fb"));
    }

    if (ctx.get_bool("throw_on_init", false)) {
      throw std::runtime_error("injected init error");
    }

    if (ctx.get_bool("stop_on_init", false)) {
      ctx.request_stop();
    }

    const int64_t init_wait_ms = ctx.get_int("init_wait_ms", 0);

    if (init_wait_ms > 0) {
      const bool respect_cancel = ctx.get_bool("init_respect_cancel", true);
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(init_wait_ms);

      while (std::chrono::steady_clock::now() < deadline) {
        if (respect_cancel && ctx.cancellation_token().is_cancellation_requested()) {
          append_trace(trace_file_, "init_cancelled:" + ctx.name());
          return false;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    }

    if (ctx.get_bool("fail_init", false)) {
      return false;
    }

    return true;
  }

  bool on_start(vlink::LauncherContext& ctx) override {
    append_trace(trace_file_, "start:" + ctx.name());

    if (record_start_ts_) {
      append_trace(trace_file_,
                   "start_ts:" + ctx.name() + ":" + std::to_string(vlink::ElapsedTimer::get_cpu_timestamp()));
    }

    if (ctx.get_bool("throw_on_start", false)) {
      throw std::runtime_error("injected start error");
    }

    if (ctx.get_bool("fail_start", false)) {
      return false;
    }

    if (ctx.get_bool("stop_on_start", false)) {
      ctx.request_stop();
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    if (!status_text_.empty()) {
      (void)ctx.set_status(status_text_);
    }

    if (notify_ready_) {
      (void)vlink::LauncherNotify::ready();
    }

    if (post_slow_ms_ > 0) {
      const int64_t delay_ms = post_slow_ms_;
      (void)ctx.post([this, delay_ms]() {
        append_trace(trace_file_, "post_begin:" + std::to_string(delay_ms));
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        append_trace(trace_file_, "post_end:" + std::to_string(delay_ms));
      });
    }

    if (exec_slow_ms_ > 0) {
      const int64_t delay_ms = exec_slow_ms_;
      vlink::Schedule::Config scfg;
      (void)ctx.exec(scfg, [this, delay_ms]() {
        append_trace(trace_file_, "exec_begin:" + std::to_string(delay_ms));
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        append_trace(trace_file_, "exec_end:" + std::to_string(delay_ms));
      });
    }

    if (exec_delay_ms_ > 0) {
      const int64_t wait_ms = exec_delay_ms_;
      vlink::Schedule::Config scfg;
      scfg.delay_ms = static_cast<uint32_t>(wait_ms);
      (void)ctx.exec(scfg, [this, wait_ms]() { append_trace(trace_file_, "exec_delayed:" + std::to_string(wait_ms)); });
    }

    if (timer_block_ms_ > 0) {
      const int64_t delay_ms = timer_block_ms_;
      auto* quit_loop = ctx.get_bool("timer_wait_for_quit", false) ? &ctx.loop() : nullptr;

      (void)ctx.add_timer(
          5U,
          [this, delay_ms, quit_loop]() {
            append_trace(trace_file_, "timer_begin:" + std::to_string(delay_ms));

            if (quit_loop != nullptr) {
              const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms);

              while (!quit_loop->is_ready_to_quit() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
              }
            } else {
              std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
            }

            append_trace(trace_file_, "timer_end:" + std::to_string(delay_ms));
          },
          false);
    }

    if (ctx.get_bool("trace_scheduler", false)) {
      return ctx.post([this, &ctx]() {
        const auto& cfg = ctx.scheduler().config();
        append_trace(trace_file_, "post:" + ctx.name() + ":" + cfg.name +
                                      ":wheel=" + std::to_string(cfg.wheel_tick_ms) + ":tid=" + current_tid_str());
      });
    }

    return true;
  }

  void on_tick(vlink::LauncherContext& ctx) override {
    const int64_t count = ticks_.fetch_add(1, std::memory_order_relaxed) + 1;

    if (!trace_file_.empty()) {
      append_trace(trace_file_, "tick:" + ctx.name() + ":" + std::to_string(count) + ":tid=" + current_tid_str());
    }

    if (throw_on_tick_ && count == 1) {
      throw std::runtime_error("injected tick error");
    }

    if (tick_set_status_) {
      (void)ctx.set_status("tick-" + std::to_string(count));
    }

    if (send_heartbeat_ && (heartbeat_limit_ <= 0 || count <= heartbeat_limit_)) {
      (void)ctx.heartbeat();
    }

    if (auto_stop_after_ > 0 && count >= auto_stop_after_) {
      ctx.request_stop();
    }
  }

  void on_stop(vlink::LauncherContext& ctx) override {
    if (stop_delay_ms_ > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(stop_delay_ms_));
    }

    append_trace(trace_file_, "stop:" + ctx.name());

    if (throw_on_stop_) {
      throw std::runtime_error("injected stop error");
    }
  }

 private:
  std::string trace_file_;
  std::string status_text_;
  int64_t auto_stop_after_{0};
  int64_t heartbeat_limit_{0};
  int64_t post_slow_ms_{0};
  int64_t exec_slow_ms_{0};
  int64_t exec_delay_ms_{0};
  int64_t timer_block_ms_{0};
  int64_t stop_delay_ms_{0};
  bool send_heartbeat_{false};
  bool tick_set_status_{false};
  bool record_start_ts_{false};
  bool notify_ready_{false};
  bool throw_on_tick_{false};
  bool throw_on_stop_{false};
  std::atomic<int64_t> ticks_{0};
};

class ThrowingCtorModule final : public vlink::LauncherModule {
 public:
  ThrowingCtorModule() { throw std::runtime_error("injected constructor error"); }
};

class IntraPubModule final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    topic_ = ctx.resolve_url(ctx.get_string("topic", "intra://launcher/test"));
    pub_ = std::make_unique<vlink::Publisher<std::string>>(topic_);
    return pub_->has_inited();
  }

  void on_tick(vlink::LauncherContext& ctx) override {
    (void)ctx;
    const uint64_t seq = seq_.fetch_add(1, std::memory_order_relaxed) + 1U;

    if (pub_) {
      (void)pub_->publish("msg-" + std::to_string(seq));
    }
  }

  void on_stop(vlink::LauncherContext& ctx) override {
    pub_.reset();
    append_trace(trace_file_, "stop:" + ctx.name());
  }

 private:
  std::string trace_file_;
  std::string topic_;
  std::atomic<uint64_t> seq_{0};
  std::unique_ptr<vlink::Publisher<std::string>> pub_;
};

class IntraSubModule final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    topic_ = ctx.resolve_url(ctx.get_string("topic", "intra://launcher/test"));
    sub_ = std::make_unique<vlink::Subscriber<std::string>>(topic_);
    sub_->attach(&ctx.loop());

    if (!sub_->has_inited()) {
      return false;
    }

    const std::string name = ctx.name();
    sub_->listen([this, name](const std::string& payload) {
      const uint64_t n = recv_count_.fetch_add(1, std::memory_order_relaxed) + 1U;

      if (n <= 3U) {
        append_trace(trace_file_, "recv:" + name + ":" + payload + ":pid=" + vlink::Utils::get_pid_str());
      }
    });
    return true;
  }

  void on_stop(vlink::LauncherContext& ctx) override {
    sub_.reset();
    append_trace(trace_file_, "stop:" + ctx.name());
  }

 private:
  std::string trace_file_;
  std::string topic_;
  std::atomic<uint64_t> recv_count_{0};
  std::unique_ptr<vlink::Subscriber<std::string>> sub_;
};

class CoroutineProbeModule final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    coro_count_ = ctx.get_int("coro_count", 1);
    spawn_after_stop_ = ctx.get_bool("spawn_after_stop", false);
    append_trace(trace_file_, "coro_init:" + ctx.name());
    return true;
  }

  bool on_start(vlink::LauncherContext& ctx) override {
#ifdef VLINK_ENABLE_COROUTINE
    bool all_ok = true;

    for (int64_t i = 0; i < coro_count_; ++i) {
      const uint16_t prio = static_cast<uint16_t>(100 + i * 20);
      all_ok = all_ok && ctx.co_spawn(run_loop(ctx, trace_file_, i), prio);
    }

    const bool ok_throw = ctx.co_spawn(run_throwing(ctx, trace_file_));
    return all_ok && ok_throw;
#else
    append_trace(trace_file_, "coro_disabled:" + ctx.name());
    return true;
#endif
  }

  void on_stop(vlink::LauncherContext& ctx) override {
#ifdef VLINK_ENABLE_COROUTINE
    if (spawn_after_stop_) {
      const bool rejected = !ctx.co_spawn(run_throwing(ctx, trace_file_));
      append_trace(trace_file_, std::string("coro_post_stop_rejected:") + (rejected ? "1" : "0"));
    }
#endif
    append_trace(trace_file_, "coro_stop:" + ctx.name());
  }

 private:
#ifdef VLINK_ENABLE_COROUTINE
  static vlink::Co::Task<void> run_loop(vlink::LauncherContext& ctx, std::string trace_file, int64_t worker_id) {
    append_trace(trace_file, "coro_start:" + ctx.name() + ":" + std::to_string(worker_id));
    int step = 0;

    while (!ctx.cancellation_token().is_cancellation_requested()) {
      ++step;

      if (step == 1) {
        append_trace(trace_file, "coro_beat:" + ctx.name() + ":" + std::to_string(worker_id));
      }

      co_await vlink::Co::delay_ms(ctx.loop(), 15);
    }

    append_trace(trace_file, "coro_done:" + ctx.name() + ":" + std::to_string(worker_id));
  }

  static vlink::Co::Task<void> run_throwing(vlink::LauncherContext& ctx, std::string trace_file) {
    co_await vlink::Co::yield(ctx.loop());
    append_trace(trace_file, "coro_throw:" + ctx.name());
    throw std::runtime_error("expected coroutine test error");
  }
#endif

  std::string trace_file_;
  int64_t coro_count_{1};
  bool spawn_after_stop_{false};
};

class FusionComponent final : public vlink::LauncherComponent<std::string, int32_t> {
 public:
  FusionComponent() : LauncherComponent({"intra://launcher/fusion_primary", "intra://launcher/fusion_aux"}) {}

 protected:
  bool on_component_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    throw_first_ = ctx.get_bool("throw_first", false);
    append_trace(trace_file_, "fusion_init:" + ctx.name() + ":ch0=" + std::string(channel_url(0U)) +
                                  ":ch1=" + std::string(channel_url(1U)));
    return true;
  }

  void on_proc(vlink::LauncherContext& ctx, const std::string& primary, const int32_t& aux) override {
    const int64_t n = count_.fetch_add(1, std::memory_order_relaxed) + 1;
    append_trace(trace_file_, "fusion_proc:" + ctx.name() + ":" + primary + ":" + std::to_string(aux) +
                                  ":same_loop=" + (ctx.loop().is_in_same_thread() ? "1" : "0"));

    if (throw_first_ && n == 1) {
      throw std::runtime_error("injected component proc error");
    }
  }

  void on_component_stop(vlink::LauncherContext& ctx) override {
    const int64_t stops = stop_count_.fetch_add(1, std::memory_order_relaxed) + 1;
    append_trace(trace_file_, "fusion_stop:" + ctx.name() + ":" + std::to_string(stops));
  }

 private:
  std::string trace_file_;
  bool throw_first_{false};
  std::atomic<int64_t> count_{0};
  std::atomic<int64_t> stop_count_{0};
};

class TimerProbeModule final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    return true;
  }

  bool on_start(vlink::LauncherContext& ctx) override {
    const std::string name = ctx.name();
    self_cancel_id_ = ctx.add_timer(
        15U,
        [this, &ctx, name]() {
          const int64_t n = event_hits_.fetch_add(1, std::memory_order_relaxed) + 1;
          append_trace(trace_file_, "timer_event:" + name + ":" + std::to_string(n));

          if (n >= 2) {
            (void)ctx.cancel_timer(self_cancel_id_);
          }
        },
        true, vlink::MessageLoop::kNoPriority, vlink::LauncherScheduler::TimerBackend::kEvent);

    wheel_id_ = ctx.add_timer(
        20U,
        [this, &ctx, name]() {
          const int64_t n = wheel_hits_.fetch_add(1, std::memory_order_relaxed) + 1;

          if (n <= 2) {
            append_trace(trace_file_, "timer_wheel:" + name + ":" + std::to_string(n) +
                                          ":same_loop=" + (ctx.loop().is_in_same_thread() ? "1" : "0"));
          }
        },
        true, vlink::MessageLoop::kNoPriority, vlink::LauncherScheduler::TimerBackend::kWheel);

    delayed_id_ = ctx.post_delayed(
        25U, [this, name]() { append_trace(trace_file_, "timer_delayed:" + name); }, vlink::MessageLoop::kNoPriority,
        vlink::LauncherScheduler::TimerBackend::kWheel);

    return self_cancel_id_ > 0 && wheel_id_ > 0 && delayed_id_ > 0;
  }

  void on_stop(vlink::LauncherContext& ctx) override { append_trace(trace_file_, "timer_stop:" + ctx.name()); }

 private:
  std::string trace_file_;
  vlink::LauncherScheduler::TimerId self_cancel_id_{0};
  vlink::LauncherScheduler::TimerId wheel_id_{0};
  vlink::LauncherScheduler::TimerId delayed_id_{0};
  std::atomic<int64_t> event_hits_{0};
  std::atomic<int64_t> wheel_hits_{0};
};

#ifdef VLINK_ENABLE_COROUTINE
class DeclarativeCoroModule final : public vlink::LauncherCoroutineModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    return true;
  }

 protected:
  vlink::Co::Task<void> on_run(vlink::LauncherContext& ctx) override {
    append_trace(trace_file_, "dcoro_run:" + ctx.name());

    while (!ctx.cancellation_token().is_cancellation_requested()) {
      co_await ctx.delay_ms(15);
    }

    append_trace(trace_file_, "dcoro_exit:" + ctx.name());
  }

  void on_coro_stop(vlink::LauncherContext& ctx) override {
    const int64_t n = stop_calls_.fetch_add(1, std::memory_order_relaxed) + 1;
    append_trace(trace_file_, "dcoro_stop:" + ctx.name() + ":" + std::to_string(n));
  }

 private:
  std::string trace_file_;
  std::atomic<int64_t> stop_calls_{0};
};
#endif

class BytesPerceptionNode final : public vlink::LauncherComponent<vlink::Bytes, std::string> {
 protected:
  bool on_component_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    proc_delay_ms_ = static_cast<int>(ctx.get_int("proc_delay_ms", 0));
    const std::string raw_out = ctx.get_string("out_topic");

    if (!raw_out.empty()) {
      out_topic_ = ctx.resolve_url(raw_out);
      pub_ = std::make_unique<vlink::Publisher<std::string>>(out_topic_);

      if (!pub_->has_inited()) {
        return false;
      }
    }

    append_trace(trace_file_, "bperc_init:" + ctx.name() + ":pid=" + vlink::Utils::get_pid_str() +
                                  ":ch0=" + std::string(channel_url(0)) + ":ch1=" + std::string(channel_url(1)));
    return true;
  }

  void on_proc(vlink::LauncherContext& ctx, const vlink::Bytes& lidar_bytes, const std::string& imu) override {
    const int cur = active_entries_.fetch_add(1, std::memory_order_acq_rel) + 1;

    if (cur > 1) {
      overlap_detected_.store(true, std::memory_order_release);
    }

    if (proc_delay_ms_ > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(proc_delay_ms_));
    }

    const std::string payload(reinterpret_cast<const char*>(lidar_bytes.data()), lidar_bytes.size());
    const std::string fused = payload + "+" + imu;
    append_trace(trace_file_, "bperc_proc:" + ctx.name() + ":" + fused + ":pid=" + vlink::Utils::get_pid_str());

    if (pub_) {
      (void)pub_->publish(fused);
    }

    active_entries_.fetch_sub(1, std::memory_order_acq_rel);
  }

  void on_component_stop(vlink::LauncherContext& ctx) override {
    append_trace(trace_file_, "bperc_stop:" + ctx.name() + ":overlap=" + (overlap_detected_.load() ? "1" : "0") +
                                  ":proc=" + std::to_string(processed_count()) +
                                  ":drop=" + std::to_string(dropped_count()) +
                                  ":active=" + std::to_string(active_entries_.load()));
    pub_.reset();
  }

 private:
  std::string trace_file_;
  std::string out_topic_;
  int proc_delay_ms_{0};
  std::unique_ptr<vlink::Publisher<std::string>> pub_;
  std::atomic<int> active_entries_{0};
  std::atomic<bool> overlap_detected_{false};
};

class PlannerSinkNode final : public vlink::LauncherComponent<std::string> {
 protected:
  bool on_component_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    append_trace(trace_file_, "plan_init:" + ctx.name() + ":pid=" + vlink::Utils::get_pid_str() +
                                  ":ch0=" + std::string(channel_url(0)));
    return true;
  }

  void on_proc(vlink::LauncherContext& ctx, const std::string& fused) override {
    append_trace(trace_file_, "plan_proc:" + ctx.name() + ":" + fused + ":pid=" + vlink::Utils::get_pid_str());
  }

  void on_component_stop(vlink::LauncherContext& ctx) override {
    append_trace(trace_file_, "plan_stop:" + ctx.name() + ":proc=" + std::to_string(processed_count()));
  }

 private:
  std::string trace_file_;
};

struct AlgoPointCloudHeader final {
  uint32_t magic{0x564C4944U};
  uint32_t seq{0U};
  uint32_t payload_len{0U};
  uint32_t checksum{0U};
};

inline uint32_t compute_algo_checksum(const uint8_t* data, size_t len) noexcept {
  uint32_t acc = 2166136261U;

  for (size_t i = 0; i < len; ++i) {
    acc ^= static_cast<uint32_t>(data[i]);
    acc *= 16777619U;
  }

  return acc;
}

class AlgoPointCloudSensor final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    topic_ = ctx.resolve_url(ctx.get_string("topic", "shm://algo/lidar"));
    payload_bytes_ = static_cast<size_t>(std::max<int64_t>(64, ctx.get_int("payload_bytes", 16384)));
    pub_ = std::make_unique<vlink::Publisher<vlink::Bytes>>(topic_);
    return pub_->has_inited();
  }

  bool on_start(vlink::LauncherContext& ctx) override {
    (void)ctx.set_status("lidar-streaming");
    append_trace(trace_file_,
                 "algo_lidar_start:" + ctx.name() + ":pid=" + vlink::Utils::get_pid_str() + ":url=" + topic_);
    return true;
  }

  void on_tick(vlink::LauncherContext& ctx) override {
    (void)ctx.heartbeat();
    ++seq_;
    std::vector<uint8_t> buf(sizeof(AlgoPointCloudHeader) + payload_bytes_);
    uint8_t* body = buf.data() + sizeof(AlgoPointCloudHeader);

    for (size_t i = 0; i < payload_bytes_; ++i) {
      body[i] = static_cast<uint8_t>((seq_ * 31U + i * 17U) & 0xFFU);
    }

    AlgoPointCloudHeader hdr;
    hdr.seq = seq_;
    hdr.payload_len = static_cast<uint32_t>(payload_bytes_);
    hdr.checksum = compute_algo_checksum(body, payload_bytes_);
    std::memcpy(buf.data(), &hdr, sizeof(hdr));

    auto msg = vlink::Bytes::deep_copy(buf.data(), buf.size());
    (void)pub_->publish(std::move(msg));
  }

  void on_stop(vlink::LauncherContext& ctx) override {
    append_trace(trace_file_, "algo_lidar_stop:" + ctx.name() + ":sent=" + std::to_string(seq_) +
                                  ":pid=" + vlink::Utils::get_pid_str());
    pub_.reset();
  }

 private:
  std::string trace_file_;
  std::string topic_;
  size_t payload_bytes_{16384U};
  uint32_t seq_{0U};
  std::unique_ptr<vlink::Publisher<vlink::Bytes>> pub_;
};

class AlgoImuSensor final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    topic_ = ctx.resolve_url(ctx.get_string("topic", "shm://algo/imu"));
    pub_ = std::make_unique<vlink::Publisher<std::string>>(topic_);
    return pub_->has_inited();
  }

  bool on_start(vlink::LauncherContext& ctx) override {
    (void)ctx.set_status("imu-streaming");
    return true;
  }

  void on_tick(vlink::LauncherContext& ctx) override {
    (void)ctx.heartbeat();
    ++seq_;
    (void)pub_->publish("imu#" + std::to_string(seq_));
  }

  void on_stop(vlink::LauncherContext& ctx) override {
    append_trace(trace_file_, "algo_imu_stop:" + ctx.name() + ":sent=" + std::to_string(seq_));
    pub_.reset();
  }

 private:
  std::string trace_file_;
  std::string topic_;
  uint32_t seq_{0U};
  std::unique_ptr<vlink::Publisher<std::string>> pub_;
};

class AlgoFusionInference final : public vlink::LauncherComponent<vlink::Bytes, std::string> {
 public:
  AlgoFusionInference()
      : LauncherComponent({"shm://algo/lidar", "shm://algo/imu"}, vlink::MessageLoop::kNoPriority, true) {}

 protected:
  bool on_component_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    out_topic_ = ctx.resolve_url(ctx.get_string("out_topic", "shm://algo/fused"));
    infer_ms_ = static_cast<int>(ctx.get_int("infer_ms", 0));
    crash_after_ = static_cast<int>(ctx.get_int("crash_after", 0));
    hang_after_ = static_cast<int>(ctx.get_int("hang_after", 0));
    fault_marker_ = ctx.get_string("fault_marker");
    pub_ = std::make_unique<vlink::Publisher<std::string>>(out_topic_);
    return pub_->has_inited();
  }

  bool on_component_start(vlink::LauncherContext& ctx) override {
    (void)ctx.heartbeat();
    (void)ctx.set_status("fusion-active");
    append_trace(trace_file_, "algo_fusion_start:" + ctx.name() + ":pid=" + vlink::Utils::get_pid_str());
    return true;
  }

  void on_proc(vlink::LauncherContext& ctx, const vlink::Bytes& cloud, const std::string& imu) override {
    const int cur = active_entries_.fetch_add(1, std::memory_order_acq_rel) + 1;

    if (cur > 1) {
      overlap_detected_.store(true, std::memory_order_release);
    }

    if (cloud.size() < sizeof(AlgoPointCloudHeader)) {
      corrupt_count_.fetch_add(1, std::memory_order_relaxed);
      active_entries_.fetch_sub(1, std::memory_order_acq_rel);
      return;
    }

    AlgoPointCloudHeader hdr{};
    std::memcpy(&hdr, cloud.data(), sizeof(hdr));
    const size_t body_len = cloud.size() - sizeof(AlgoPointCloudHeader);
    const uint32_t actual_csum = compute_algo_checksum(cloud.data() + sizeof(AlgoPointCloudHeader), body_len);

    if (hdr.magic != 0x564C4944U || hdr.payload_len != body_len || actual_csum != hdr.checksum) {
      corrupt_count_.fetch_add(1, std::memory_order_relaxed);
      active_entries_.fetch_sub(1, std::memory_order_acq_rel);
      return;
    }

    if (hdr.seq <= last_seq_) {
      non_monotonic_.store(true, std::memory_order_release);
    }

    last_seq_ = hdr.seq;

    if (infer_ms_ > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(infer_ms_));
    }

    ++local_frames_;

    auto should_inject_once = [this]() -> bool {
      if (fault_marker_.empty()) {
        return true;
      }

      std::error_code ec;

      if (std::filesystem::exists(fault_marker_, ec)) {
        return false;
      }

      std::ofstream ofs(fault_marker_, std::ios::binary | std::ios::trunc);
      ofs << "injected\n";
      return true;
    };

    if (crash_after_ > 0 && local_frames_ >= crash_after_ && should_inject_once()) {
      append_trace(trace_file_, "algo_fusion_crash:" + ctx.name() + ":pid=" + vlink::Utils::get_pid_str());
      std::_Exit(42);
    }

    if (hang_after_ > 0 && local_frames_ >= hang_after_ && should_inject_once()) {
      stalled_.store(true, std::memory_order_release);
      append_trace(trace_file_, "algo_fusion_hang:" + ctx.name() + ":pid=" + vlink::Utils::get_pid_str());
      (void)ctx.set_status("stalled");
      active_entries_.fetch_sub(1, std::memory_order_acq_rel);
      return;
    }

    if (!stalled_.load(std::memory_order_acquire)) {
      (void)ctx.heartbeat();
      (void)ctx.set_status("fused#" + std::to_string(hdr.seq));
      (void)pub_->publish("fused:" + std::to_string(hdr.seq) + ":" + imu + ":pid=" + vlink::Utils::get_pid_str());
    }

    active_entries_.fetch_sub(1, std::memory_order_acq_rel);
  }

  void on_component_stop(vlink::LauncherContext& ctx) override {
    append_trace(trace_file_, "algo_fusion_stop:" + ctx.name() + ":pid=" + vlink::Utils::get_pid_str() + ":proc=" +
                                  std::to_string(processed_count()) + ":drop=" + std::to_string(dropped_count()) +
                                  ":corrupt=" + std::to_string(corrupt_count_.load()) +
                                  ":overlap=" + (overlap_detected_.load() ? "1" : "0") +
                                  ":nonmono=" + (non_monotonic_.load() ? "1" : "0"));
    pub_.reset();
  }

 private:
  std::string trace_file_;
  std::string out_topic_;
  std::string fault_marker_;
  int infer_ms_{0};
  int crash_after_{0};
  int hang_after_{0};
  int local_frames_{0};
  uint32_t last_seq_{0U};
  std::atomic<int> active_entries_{0};
  std::atomic<uint64_t> corrupt_count_{0};
  std::atomic<bool> overlap_detected_{false};
  std::atomic<bool> non_monotonic_{false};
  std::atomic<bool> stalled_{false};
  std::unique_ptr<vlink::Publisher<std::string>> pub_;
};

class AlgoControlLoop final : public vlink::LauncherModule {
 public:
  bool on_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    return true;
  }

  bool on_start(vlink::LauncherContext& ctx) override {
    (void)ctx.set_status("control-rt");
    append_trace(trace_file_, "algo_ctrl_start:" + ctx.name() + ":tid=" + current_tid_str());
    return true;
  }

  void on_tick(vlink::LauncherContext& ctx) override {
    (void)ctx.heartbeat();
    ticks_.fetch_add(1, std::memory_order_relaxed);
  }

  void on_stop(vlink::LauncherContext& ctx) override {
    append_trace(trace_file_, "algo_ctrl_stop:" + ctx.name() + ":ticks=" + std::to_string(ticks_.load()));
  }

 private:
  std::string trace_file_;
  std::atomic<uint64_t> ticks_{0};
};

class TriSensorFusionComponent final : public vlink::LauncherComponent<vlink::Bytes, vlink::Bytes, std::string> {
 public:
  TriSensorFusionComponent()
      : LauncherComponent({"intra://tri/cam", "intra://tri/lidar", "intra://tri/imu"}, vlink::MessageLoop::kNoPriority,
                          false, 3U) {}

 protected:
  bool on_component_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    proc_delay_ms_ = static_cast<int>(ctx.get_int("proc_delay_ms", 0));
    throw_first_ = ctx.get_bool("throw_first", false);
    fail_start_ = ctx.get_bool("fail_start", false);
    const std::string raw_out = ctx.get_string("out_topic");

    if (!raw_out.empty()) {
      pub_ = std::make_unique<vlink::Publisher<std::string>>(ctx.resolve_url(raw_out));

      if (!pub_->has_inited()) {
        return false;
      }
    }

    append_trace(trace_file_, "tri_init:" + ctx.name() + ":pid=" + vlink::Utils::get_pid_str());
    return true;
  }

  bool on_component_start(vlink::LauncherContext& ctx) override {
    append_trace(trace_file_, "tri_start:" + ctx.name() + ":pid=" + vlink::Utils::get_pid_str());

    if (fail_start_) {
      return false;
    }

    (void)ctx.heartbeat();
    return true;
  }

  void on_proc(vlink::LauncherContext& ctx, const vlink::Bytes& cam, const vlink::Bytes& lidar,
               const std::string& imu) override {
    const int cur = active_.fetch_add(1, std::memory_order_acq_rel) + 1;

    if (cur > 1) {
      overlap_.store(true, std::memory_order_release);
    }

    const uint64_t call_idx = calls_.fetch_add(1, std::memory_order_relaxed) + 1U;
    const std::string cam_s(cam.to_string_view());
    const std::string lidar_s(lidar.to_string_view());

    if (proc_delay_ms_ > 0 && call_idx == 1U) {
      append_trace(trace_file_, "tri_enter:" + cam_s);
      std::this_thread::sleep_for(std::chrono::milliseconds(proc_delay_ms_));
    }

    if (throw_first_ && call_idx == 1U) {
      active_.fetch_sub(1, std::memory_order_acq_rel);
      throw std::runtime_error("injected tri proc error");
    }

    const std::string fused = cam_s + "|" + lidar_s + "|" + imu;
    append_trace(trace_file_, "tri_proc:" + ctx.name() + ":" + fused + ":pid=" + vlink::Utils::get_pid_str());

    if (pub_) {
      (void)pub_->publish(fused + ":pid=" + vlink::Utils::get_pid_str());
    }

    (void)ctx.heartbeat();
    active_.fetch_sub(1, std::memory_order_acq_rel);
  }

  void on_component_stop(vlink::LauncherContext& ctx) override {
    append_trace(trace_file_, "tri_stop:" + ctx.name() + ":proc=" + std::to_string(processed_count()) +
                                  ":drop=" + std::to_string(dropped_count()) +
                                  ":overlap=" + (overlap_.load(std::memory_order_acquire) ? "1" : "0"));
    pub_.reset();
  }

 private:
  std::string trace_file_;
  int proc_delay_ms_{0};
  bool throw_first_{false};
  bool fail_start_{false};
  std::atomic<int> active_{0};
  std::atomic<uint64_t> calls_{0};
  std::atomic<bool> overlap_{false};
  std::unique_ptr<vlink::Publisher<std::string>> pub_;
};

class AlgoPlannerModule final : public vlink::LauncherComponent<std::string> {
 public:
  AlgoPlannerModule() : LauncherComponent({"shm://algo/fused"}, vlink::MessageLoop::kNoPriority, false) {}

 protected:
  bool on_component_init(vlink::LauncherContext& ctx) override {
    trace_file_ = ctx.get_string("trace_file");
    return true;
  }

  void on_proc(vlink::LauncherContext& ctx, const std::string& fused) override {
    (void)ctx.heartbeat();
    append_trace(trace_file_, "algo_plan_rx:" + ctx.name() + ":" + fused);
  }

  void on_component_stop(vlink::LauncherContext& ctx) override {
    append_trace(trace_file_, "algo_plan_stop:" + ctx.name() + ":proc=" + std::to_string(processed_count()));
  }

 private:
  std::string trace_file_;
};

}  // namespace vlink_launcher_test

// NOLINTEND
