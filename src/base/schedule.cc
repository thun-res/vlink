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

#include "./base/schedule.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "./base/clock.h"
#include "./base/logger.h"
#include "./base/memory_resource.h"

namespace vlink {

static uint64_t sample_schedule_time(bool steady_clock, uint64_t& out_epoch) noexcept {
  if (steady_clock) {
    out_epoch = 0U;
    return Clock::steady_now_ns();
  }

  return Clock::sample_now_ns(out_epoch);
}

// Schedule::Config
Schedule::Config::Config() = default;

Schedule::Config::Config(uint32_t _delay_ms, uint16_t _priority, uint32_t _schedule_timeout_ms,
                         uint32_t _execution_timeout_ms)
    : delay_ms(_delay_ms),
      priority(_priority),
      schedule_timeout_ms(_schedule_timeout_ms),
      execution_timeout_ms(_execution_timeout_ms) {}

// Schedule::Status
Schedule::Status::Status() : impl_(MemoryResource::make_shared<Schedule::Status::Impl>()) {
  impl_->is_valid.store(true, std::memory_order_relaxed);
}

Schedule::Status::~Status() { commit(); }

Schedule::Status::Status(Status&& status) noexcept {
  if VUNLIKELY (this == &status) {
    return;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  impl_ = std::move(status.impl_);
  launcher_ = std::move(status.launcher_);
  committed_ = status.committed_;
}

Schedule::Status& Schedule::Status::operator=(Status&& status) noexcept {
  if VUNLIKELY (this == &status) {
    return *this;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  commit();

  impl_ = std::move(status.impl_);
  launcher_ = std::move(status.launcher_);
  committed_ = status.committed_;

  return *this;
}

void Schedule::Status::set_valid(bool valid) {
  if VLIKELY (impl_) {
    impl_->is_valid.store(valid, std::memory_order_relaxed);
  }
}

bool Schedule::Status::is_valid() const { return impl_ && impl_->is_valid.load(std::memory_order_relaxed); }

bool Schedule::Status::dispatch() {
  commit();

  return is_valid();
}

Schedule::Status& Schedule::Status::on_schedule_timeout(Callback&& callback) {
  if VLIKELY (is_valid()) {
    std::lock_guard lock(impl_->mtx);

    if VUNLIKELY (committed_ || impl_->dispatched.load(std::memory_order_acquire)) {
      VLOG_E("Schedule: on_schedule_timeout registered after dispatch; ignored.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return *this;                                                                 // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if VUNLIKELY (impl_->schedule_timeout_callback) {
      VLOG_E("Schedule: Schedule timeout callback is already set.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return *this;                                                   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    impl_->schedule_timeout_callback = std::move(callback);
  }

  return *this;
}

Schedule::Status& Schedule::Status::on_execution_timeout(Callback&& callback) {
  if VLIKELY (is_valid()) {
    std::lock_guard lock(impl_->mtx);

    if VUNLIKELY (committed_ || impl_->dispatched.load(std::memory_order_acquire)) {
      VLOG_E("Schedule: on_execution_timeout registered after dispatch; ignored.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return *this;                                                                  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if VUNLIKELY (impl_->execution_timeout_callback) {
      VLOG_E("Schedule: Execution timeout callback is already set.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return *this;                                                    // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    impl_->execution_timeout_callback = std::move(callback);
  }

  return *this;
}

Schedule::Status& Schedule::Status::on_catch(CatchCallback&& callback) {
  if VLIKELY (is_valid()) {
    std::lock_guard lock(impl_->mtx);

    if VUNLIKELY (committed_ || impl_->dispatched.load(std::memory_order_acquire)) {
      VLOG_E("Schedule: on_catch registered after dispatch; ignored.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return *this;                                                      // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if VUNLIKELY (impl_->catch_callback) {
      VLOG_E("Schedule: Catch callback is already set.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return *this;                                        // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    impl_->catch_callback = std::move(callback);
  }

  return *this;
}

void Schedule::Status::commit() noexcept {
  if (!impl_) {
    return;
  }

  Callback launcher;

  {
    std::lock_guard lock(impl_->mtx);

    if (committed_) {
      return;
    }

    committed_ = true;
    launcher = std::move(launcher_);
  }

  if VLIKELY (launcher) {
    launcher();
  }
}

// Schedule::RetStatus
Schedule::Status& Schedule::RetStatus::on_else(Callback&& callback) {
  if VLIKELY (is_valid()) {
    std::lock_guard lock(impl_->mtx);

    if VUNLIKELY (committed_ || impl_->dispatched.load(std::memory_order_acquire)) {
      VLOG_E("Schedule: on_else registered after dispatch; ignored.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return *this;                                                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    if VUNLIKELY (impl_->else_callback) {
      VLOG_E("Schedule: Else callback is already set.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return *this;                                       // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    impl_->else_callback = std::move(callback);
  }

  return *this;
}

Schedule::RetStatus& Schedule::RetStatus::on_then(RetCallback&& callback) {
  if VLIKELY (is_valid()) {
    std::lock_guard lock(impl_->mtx);

    if VUNLIKELY (committed_ || impl_->dispatched.load(std::memory_order_acquire)) {
      VLOG_E("Schedule: on_then registered after dispatch; ignored.");
      return *this;
    }

    impl_->then_callback_list.emplace_back(std::move(callback));
  }

  return *this;
}

// Schedule
Schedule::Status Schedule::process(const Config& config, Callback&& callback, Callback& wrapper_callback) {
  return process_with_ret(config, adapt(std::move(callback)), wrapper_callback);
}

Schedule::RetStatus Schedule::process_with_ret(const Config& config, RetCallback&& callback,
                                               Callback& wrapper_callback) {
  RetStatus status;
  wrapper_callback = make_wrapper(config, std::move(callback), status.impl_, true);
  return status;
}

Schedule::RetCallback Schedule::adapt(Callback&& callback) {
  return [callback = std::move(callback)]() mutable -> bool {
    if VLIKELY (callback) {
      callback();
    }

    return true;
  };
}

Schedule::Callback Schedule::make_wrapper(const Config& config, RetCallback&& callback,
                                          const std::shared_ptr<Status::Impl>& impl, bool steady_clock) {
  uint64_t submit_clock_epoch = 0U;
  uint64_t logical_submit_ns = 0U;

  if (config.schedule_timeout_ms > 0) {
    if (steady_clock) {
      impl->submit_time = std::chrono::steady_clock::now();
    } else {
      logical_submit_ns = Clock::sample_now_ns(submit_clock_epoch);
    }
  }

  return [callback = std::move(callback), config, impl = impl, steady_clock, submit_clock_epoch,
          logical_submit_ns]() mutable {
    Schedule::Callback schedule_timeout_cb;
    Schedule::Callback execution_timeout_cb;
    Schedule::CatchCallback catch_cb;
    Schedule::Callback else_cb;
    uint64_t submit_time_ns = logical_submit_ns;
    std::vector<Schedule::RetCallback> then_callbacks;

    {
      std::lock_guard lock(impl->mtx);

      if VUNLIKELY (!impl->is_valid.load(std::memory_order_relaxed)) {
        return;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      schedule_timeout_cb = std::move(impl->schedule_timeout_callback);
      execution_timeout_cb = std::move(impl->execution_timeout_callback);
      catch_cb = std::move(impl->catch_callback);
      else_cb = std::move(impl->else_callback);
      then_callbacks = std::move(impl->then_callback_list);

      if (steady_clock && config.schedule_timeout_ms > 0) {
        submit_time_ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(impl->submit_time.time_since_epoch()).count());
      }

      impl->dispatched.store(true, std::memory_order_release);
    }

    if VUNLIKELY (impl->cancellation_token.is_cancellation_requested()) {
      return;
    }

    if (config.schedule_timeout_ms > 0) {
      uint64_t cur_epoch = 0U;
      const uint64_t now_ns = sample_schedule_time(steady_clock, cur_epoch);
      const uint64_t timeout_ms = static_cast<uint64_t>(config.schedule_timeout_ms) + config.delay_ms;

      if VUNLIKELY (cur_epoch == submit_clock_epoch && now_ns > submit_time_ns &&
                    (now_ns - submit_time_ns) / 1'000'000ULL > timeout_ms) {
        if (schedule_timeout_cb) {
          schedule_timeout_cb();
        }

        return;
      }
    }

    auto run_with_timeout = [&catch_cb, &config, &execution_timeout_cb,
                             steady_clock](Schedule::RetCallback& exe_callback) -> std::optional<bool> {
      if VUNLIKELY (!exe_callback) {
        return std::nullopt;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }

      uint64_t exec_start_ns = 0U;
      uint64_t exec_start_epoch = 0U;

      if (config.execution_timeout_ms > 0) {
        exec_start_ns = sample_schedule_time(steady_clock, exec_start_epoch);
      }

      bool result = false;

      try {
        result = exe_callback();
      } catch (std::exception& e) {
        if (catch_cb) {
          catch_cb(e);
        } else {
          CLOG_E("Schedule: Task threw an exception and no on_catch handler is registered: %s.", e.what());
        }

        return std::nullopt;
      }

      if (config.execution_timeout_ms > 0) {
        uint64_t exec_end_epoch = 0U;
        const uint64_t exec_end_ns = sample_schedule_time(steady_clock, exec_end_epoch);

        if VUNLIKELY (exec_end_epoch == exec_start_epoch && exec_end_ns > exec_start_ns &&
                      (exec_end_ns - exec_start_ns) / 1'000'000ULL > config.execution_timeout_ms) {
          if (execution_timeout_cb) {
            execution_timeout_cb();
          }

          return std::nullopt;
        }
      }

      return result;
    };

    auto main_ret = run_with_timeout(callback);

    if (!main_ret.has_value()) {
      return;
    }

    if (!main_ret.value()) {
      if (else_cb) {
        else_cb();
      }

      return;
    }

    for (auto& then_callback : then_callbacks) {
      auto then_ret = run_with_timeout(then_callback);

      if (!then_ret.has_value()) {
        return;
      }

      if (!then_ret.value()) {
        if (else_cb) {
          else_cb();
        }

        return;
      }
    }
  };
}  // LCOV_EXCL_LINE GCOVR_EXCL_LINE

}  // namespace vlink
