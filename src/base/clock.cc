/*
 * Copyright (C) 2027 by Thun Lu. All rights reserved.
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

#include "./base/clock.h"

#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "./base/elapsed_timer.h"
#include "./base/logger.h"
#include "./base/memory_pool.h"
#include "./base/memory_resource.h"
#include "./base/utils.h"

namespace vlink {

std::atomic_bool Clock::initialized_{false};
std::atomic_bool Clock::loading_env_{false};
std::atomic_bool Clock::custom_active_{false};
std::atomic<uint64_t> Clock::epoch_{0U};
std::atomic<uint64_t> Clock::epoch_start_ns_{0U};

// ClockRuntimeState
struct ClockRuntimeState final {
  std::mutex state_mtx;
  std::mutex waiters_mtx;

  std::atomic<Clock::Mode> mode{Clock::kSystem};
  std::atomic<uint64_t> wake_seq{1U};

  uint64_t base_sim_ns{0U};
  uint64_t base_real_ns{0U};
  uint64_t callback_epoch{0U};
  double rate{1.0};
  bool paused{false};
  std::thread::id callback_owner;
  ConditionVariable callback_cv;

  std::shared_ptr<ClockPluginInterface> plugin;

  struct Waiter final {
    ConditionVariableAny& cv;
    std::unique_lock<std::mutex>& caller_lock;
    std::unique_lock<std::mutex>& registry_lock;
    Waiter*& head;
    Waiter* prev{nullptr};
    Waiter* next{nullptr};

    ~Waiter() {
      if (prev) {
        prev->next = next;
      } else {
        head = next;
      }

      if (next) {
        next->prev = prev;
      }
    }

    void unlock() {
      registry_lock.unlock();
      caller_lock.unlock();
    }

    void lock() {
      caller_lock.lock();
      registry_lock.lock();
    }
  };

  Waiter* waiters_head{nullptr};

  void broadcast_waiters() noexcept {
    std::lock_guard lock(waiters_mtx);
    wake_seq.fetch_add(1U, std::memory_order_release);

    for (auto* waiter = waiters_head; waiter != nullptr; waiter = waiter->next) {
      waiter->cv.notify_all();
    }
  }

  static void start_epoch(uint64_t timestamp_ns) noexcept {
    Clock::epoch_start_ns_.store(timestamp_ns, std::memory_order_release);
    Clock::epoch_.fetch_add(1U, std::memory_order_release);
  }

  [[nodiscard]] std::unique_lock<std::mutex> lock_for_change() {
    std::unique_lock lock(state_mtx);

    callback_cv.wait(
        lock, [this]() { return callback_owner == std::thread::id() || callback_owner == std::this_thread::get_id(); });

    return lock;
  }

  void publish(std::unique_lock<std::mutex>& lock, Clock::Mode target, uint64_t start_ns,
               const std::shared_ptr<ClockPluginInterface>& candidate = {}) noexcept;
};

static ClockRuntimeState& clock_state() noexcept {
  alignas(ClockRuntimeState) static unsigned char storage[sizeof(ClockRuntimeState)];
  static auto* state = new (storage) ClockRuntimeState;
  return *state;
}

static std::shared_ptr<ClockPluginInterface> load_clock_plugin(const std::string& lib_name) {
  try {
    Plugin loader;
    return loader.load<ClockPluginInterface>(lib_name, 1, 0);
  } catch (const std::exception& e) {
    VLOG_E("Clock: Failed to load plugin '", lib_name, "': ", e.what(), ".");
    return nullptr;
  }
}

static uint64_t raw_steady_ns() noexcept {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

static uint64_t scale_elapsed_ns(uint64_t real_delta_ns, double rate) noexcept {
  if (rate == 1.0) {
    return real_delta_ns;
  }

  static constexpr double kUint64UpperExclusive = 18446744073709551616.0;
  const double scaled = static_cast<double>(real_delta_ns) * rate;

  if VUNLIKELY (!std::isfinite(scaled) || scaled >= kUint64UpperExclusive) {
    return std::numeric_limits<uint64_t>::max();
  }

  return static_cast<uint64_t>(scaled);
}

static uint64_t saturating_add_ns(uint64_t lhs, uint64_t rhs) noexcept {
  const uint64_t limit = std::numeric_limits<uint64_t>::max();
  return (lhs > limit - rhs) ? limit : (lhs + rhs);
}

static uint64_t eval_sim_now_locked(const ClockRuntimeState& state, uint64_t real_now_ns) noexcept {
  if (state.paused || state.rate <= 0.0) {
    return state.base_sim_ns;
  }

  const uint64_t real_delta = real_now_ns > state.base_real_ns ? (real_now_ns - state.base_real_ns) : 0U;
  return saturating_add_ns(state.base_sim_ns, scale_elapsed_ns(real_delta, state.rate));
}

void ClockRuntimeState::publish(std::unique_lock<std::mutex>& lock, Clock::Mode target, uint64_t start_ns,
                                const std::shared_ptr<ClockPluginInterface>& candidate) noexcept {
  auto previous = std::exchange(plugin, candidate);

  if (target != Clock::kSystem) {
    Clock::custom_active_.store(true, std::memory_order_release);
  }

  start_epoch(start_ns);
  mode.store(target, std::memory_order_release);

  if (target == Clock::kSystem) {
    Clock::custom_active_.store(false, std::memory_order_release);
  }

  Clock::initialized_.store(true, std::memory_order_release);

  std::shared_ptr<ClockPluginInterface> retired;

  if (callback_owner == std::thread::id() && (previous || plugin)) {
    callback_owner = std::this_thread::get_id();

    do {
      auto current = plugin;
      const auto epoch = Clock::epoch_.load(std::memory_order_relaxed);
      callback_epoch = epoch;
      lock.unlock();

      if (previous && previous != current) {
        previous->set_notify_callback({});

        if (!retired) {
          retired = std::move(previous);
        }
      }

      uint64_t now_ns = 0U;

      if (current) {
        [[maybe_unused]] static const int kCleanup = []() {
#ifdef VLINK_ENABLE_BASE_MEMORY_RESOURCE
          (void)MemoryResource::global_instance();
#else
          (void)MemoryPool::global_instance();
#endif
          return std::atexit([]() {
#ifdef _WIN32
            if (Utils::is_terminating()) {
              return;
            }
#endif
            Clock::use_system_clock();
          });
        }();

        current->set_notify_callback([this, epoch, source = current.get()](uint64_t timestamp_ns, bool jumped_back) {
          if VUNLIKELY (jumped_back) {
            std::lock_guard guard(state_mtx);

            if (epoch != callback_epoch || plugin.get() != source) {
              return;
            }

            start_epoch(timestamp_ns);
          }

          broadcast_waiters();
        });
        now_ns = current->now_ns();
      }

      previous = std::move(current);
      lock.lock();

      if (previous && epoch == Clock::epoch_.load(std::memory_order_relaxed) &&
          now_ns < Clock::epoch_start_ns_.load(std::memory_order_relaxed)) {
        start_epoch(now_ns);
      }
    } while (previous != plugin);

    callback_owner = {};
    callback_cv.notify_all();
  }

  lock.unlock();
  broadcast_waiters();
}

// Clock
void Clock::use_system_clock() noexcept {
  auto& state = clock_state();
  auto lock = state.lock_for_change();

  if (state.mode.load(std::memory_order_relaxed) == kSystem) {
    initialized_.store(true, std::memory_order_release);
    return;
  }

  state.publish(lock, kSystem, raw_steady_ns());
}

void Clock::use_sim_clock(uint64_t initial_ns, double rate, bool paused) noexcept {
  auto& state = clock_state();
  auto lock = state.lock_for_change();
  state.base_sim_ns = initial_ns;
  state.base_real_ns = raw_steady_ns();
  state.rate = std::isfinite(rate) && rate >= 0.0 ? rate : 1.0;
  state.paused = paused;
  state.publish(lock, kSim, initial_ns);
}

bool Clock::set_plugin(const std::shared_ptr<ClockPluginInterface>& plugin, std::string_view config) noexcept {
  if (!plugin) {
    use_system_clock();
    return true;
  }

  if VUNLIKELY (!plugin->init(config)) {
    return false;
  }

  auto& state = clock_state();

  for (;;) {
    auto lock = state.lock_for_change();
    const auto callback_epoch = state.callback_epoch;
    lock.unlock();
    const auto start_ns = plugin->now_ns();
    lock.lock();

    if (callback_epoch == state.callback_epoch) {
      state.publish(lock, kPlugin, start_ns, plugin);
      return true;
    }
  }
}

bool Clock::load_plugin(const std::string& lib_name, std::string_view config) {
  if VUNLIKELY (lib_name.empty()) {
    return false;
  }

  auto loaded = load_clock_plugin(lib_name);

  if VUNLIKELY (!loaded) {
    return false;
  }

  if VUNLIKELY (!set_plugin(loaded, config)) {
    VLOG_E("Clock: Plugin '", lib_name, "' init() returned false.");
    return false;
  }

  return true;
}

Clock::Mode Clock::get_mode() noexcept {
  ensure_initialized();
  return clock_state().mode.load(std::memory_order_acquire);
}

uint64_t Clock::now_ns() noexcept {
  if VLIKELY (!is_sim_active()) {
    return raw_steady_ns();
  }

  uint64_t unused_epoch = 0U;
  return sample_now_ns(unused_epoch);
}

uint64_t Clock::system_now_ns() noexcept {
  if VLIKELY (!is_sim_active()) {
    return ElapsedTimer::get_sys_timestamp(ElapsedTimer::kNano);
  }

  auto& state = clock_state();
  std::unique_lock lock(state.state_mtx);

  if (state.mode.load(std::memory_order_relaxed) == kSim) {
    return eval_sim_now_locked(state, raw_steady_ns());
  }

  if VUNLIKELY (state.plugin && state.callback_owner != std::thread::id()) {
    return epoch_start_ns_.load(std::memory_order_relaxed);
  }

  auto plugin = state.plugin;
  lock.unlock();
  return plugin ? plugin->now_ns() : ElapsedTimer::get_sys_timestamp(ElapsedTimer::kNano);
}

uint64_t Clock::steady_now_ns() noexcept { return raw_steady_ns(); }

bool Clock::is_paused() noexcept {
  if VLIKELY (!is_sim_active()) {
    return false;
  }

  auto& state = clock_state();
  std::unique_lock lock(state.state_mtx);

  if (state.mode.load(std::memory_order_relaxed) == kSim) {
    return state.paused;
  }

  auto plugin = state.plugin;
  lock.unlock();
  return plugin && plugin->is_paused();
}

double Clock::get_rate() noexcept {
  if VLIKELY (!is_sim_active()) {
    return 1.0;
  }

  auto& state = clock_state();
  std::unique_lock lock(state.state_mtx);

  if (state.mode.load(std::memory_order_relaxed) == kSim) {
    return state.rate;
  }

  auto plugin = state.plugin;
  lock.unlock();
  return plugin ? plugin->get_rate() : 1.0;
}

uint64_t Clock::sample_now_ns(uint64_t& out_epoch, uint64_t* epoch_start_ns) noexcept {
  if VLIKELY (!is_sim_active()) {
    const uint64_t before = epoch_.load(std::memory_order_acquire);
    const uint64_t ts = raw_steady_ns();

    if (epoch_start_ns) {
      *epoch_start_ns = epoch_start_ns_.load(std::memory_order_acquire);
    }

    const bool active = custom_active_.load(std::memory_order_acquire);
    const uint64_t after = epoch_.load(std::memory_order_acquire);

    if VLIKELY (!active && before == after) {
      out_epoch = before;
      return ts;
    }
  }

  auto& state = clock_state();
  std::unique_lock lock(state.state_mtx);

  for (;;) {
    out_epoch = epoch_.load(std::memory_order_relaxed);

    if (epoch_start_ns) {
      *epoch_start_ns = epoch_start_ns_.load(std::memory_order_acquire);
    }

    const Mode mode = state.mode.load(std::memory_order_relaxed);

    if VUNLIKELY (mode == kSystem) {
      return raw_steady_ns();
    }

    if (mode == kSim) {
      return eval_sim_now_locked(state, raw_steady_ns());
    }

    if VUNLIKELY (state.callback_owner != std::thread::id()) {
      return epoch_start_ns_.load(std::memory_order_relaxed);
    }

    auto plugin = state.plugin;
    lock.unlock();
    const uint64_t current = plugin->now_ns();

    if VLIKELY (epoch_.load(std::memory_order_acquire) == out_epoch) {
      return current;
    }

    plugin.reset();
    lock.lock();
  }
}

bool Clock::pause() noexcept { return set_paused(true); }

bool Clock::resume() noexcept { return set_paused(false); }

bool Clock::set_rate(double rate) noexcept {
  if VUNLIKELY (!std::isfinite(rate) || rate < 0.0) {
    return false;
  }

  ensure_initialized();
  auto& state = clock_state();

  {
    std::lock_guard lock(state.state_mtx);

    if (state.mode.load(std::memory_order_relaxed) != kSim) {
      return false;
    }

    const uint64_t real_now = raw_steady_ns();
    state.base_sim_ns = eval_sim_now_locked(state, real_now);
    state.base_real_ns = real_now;
    state.rate = rate;
  }

  state.broadcast_waiters();
  return true;
}

bool Clock::advance_ns(uint64_t delta_ns) noexcept {
  ensure_initialized();
  auto& state = clock_state();

  {
    std::lock_guard lock(state.state_mtx);

    if (state.mode.load(std::memory_order_relaxed) != kSim) {
      return false;
    }

    const uint64_t real_now = raw_steady_ns();
    const uint64_t cur_sim = eval_sim_now_locked(state, real_now);
    state.base_sim_ns = saturating_add_ns(cur_sim, delta_ns);
    state.base_real_ns = real_now;
  }

  if (delta_ns > 0U) {
    state.broadcast_waiters();
  }

  return true;
}

bool Clock::set_now_ns(uint64_t timestamp_ns) noexcept { return set_sim_time(timestamp_ns, 0U); }

void Clock::notify_all() noexcept {
  ensure_initialized();
  clock_state().broadcast_waiters();
}

bool Clock::set_sim_time(uint64_t timestamp_ns, uint64_t expected_epoch) noexcept {
  ensure_initialized();
  auto& state = clock_state();

  {
    std::lock_guard lock(state.state_mtx);

    if (state.mode.load(std::memory_order_relaxed) != kSim) {
      return false;
    }

    const uint64_t real_now = raw_steady_ns();
    const uint64_t cur_sim = eval_sim_now_locked(state, real_now);

    if (expected_epoch != 0U) {
      if (epoch_.load(std::memory_order_relaxed) != expected_epoch || timestamp_ns <= cur_sim) {
        return false;
      }
    } else if (timestamp_ns < cur_sim) {
      ClockRuntimeState::start_epoch(timestamp_ns);
    }

    state.base_sim_ns = timestamp_ns;
    state.base_real_ns = real_now;
  }

  state.broadcast_waiters();
  return true;
}

bool Clock::set_paused(bool paused, uint64_t expected_epoch) noexcept {
  ensure_initialized();
  auto& state = clock_state();
  std::unique_lock lock(state.state_mtx);

  if (state.mode.load(std::memory_order_relaxed) != kSim ||
      (expected_epoch != 0U && epoch_.load(std::memory_order_relaxed) != expected_epoch)) {
    return false;
  }

  if (state.paused == paused) {
    return true;
  }

  const uint64_t now = raw_steady_ns();
  state.base_sim_ns = eval_sim_now_locked(state, now);
  state.base_real_ns = now;
  state.paused = paused;
  lock.unlock();
  state.broadcast_waiters();
  return true;
}

void Clock::ensure_initialized() noexcept {
  if VLIKELY (initialized_.load(std::memory_order_acquire)) {
    return;
  }

  auto& state = clock_state();
  std::unique_lock lock(state.state_mtx);

  if (loading_env_.load(std::memory_order_acquire) || initialized_.load(std::memory_order_relaxed)) {
    return;
  }

  const std::string plugin_env = Utils::get_env("VLINK_CLOCK_PLUGIN");

  if (plugin_env.empty() || plugin_env == "system") {
    custom_active_.store(false, std::memory_order_release);
    initialized_.store(true, std::memory_order_release);
    return;
  }

  if (plugin_env == "sim") {
    const auto start = Utils::get_env("VLINK_CLOCK_START_NS");
    uint64_t start_ns = 0U;
    const auto [ptr, ec] = std::from_chars(start.data(), start.data() + start.size(), start_ns);

    if (ec != std::errc() || ptr != start.data() + start.size()) {
      start_ns = 0U;
    }

    const auto rate = Utils::get_env("VLINK_CLOCK_RATE");
    const int saved_errno = errno;
    errno = 0;
    char* end = nullptr;
    double initial_rate = std::strtod(rate.c_str(), &end);
    const bool out_of_range = errno == ERANGE;
    errno = saved_errno;

    if (end == rate.c_str() || *end != '\0' || out_of_range || !std::isfinite(initial_rate) || initial_rate < 0.0) {
      initial_rate = 1.0;
    }

    const std::string paused_env = Utils::get_env("VLINK_CLOCK_PAUSED");

    state.base_sim_ns = start_ns;
    state.base_real_ns = raw_steady_ns();
    state.rate = initial_rate;
    state.paused = (paused_env == "1" || paused_env == "true" || paused_env == "TRUE");
    custom_active_.store(true, std::memory_order_release);
    ClockRuntimeState::start_epoch(state.base_sim_ns);
    state.mode.store(kSim, std::memory_order_release);
    initialized_.store(true, std::memory_order_release);
    return;
  }

  loading_env_.store(true, std::memory_order_release);
  lock.unlock();

  const std::string config_env = Utils::get_env("VLINK_CLOCK_CONFIG");
  auto loaded = load_clock_plugin(plugin_env);

  if (loaded && loaded->init(config_env)) {
    const auto initial_ns = loaded->now_ns();
    lock.lock();

    if (!initialized_.load(std::memory_order_relaxed)) {
      state.publish(lock, kPlugin, initial_ns, loaded);
    } else {
      lock.unlock();
    }
  } else if (!initialized_.exchange(true, std::memory_order_acq_rel)) {
    VLOG_E("Clock: Failed to initialize VLINK_CLOCK_PLUGIN='", plugin_env, "', falling back to system clock.");
  }

  loading_env_.store(false, std::memory_order_release);
}

void Clock::wait_once(ConditionVariableAny& cv, std::unique_lock<std::mutex>& lock, uint64_t wake_seq,
                      std::chrono::steady_clock::time_point deadline) {
  auto& state = clock_state();
  std::unique_lock registry_lock(state.waiters_mtx);

  if (state.wake_seq.load(std::memory_order_relaxed) != wake_seq) {
    return;
  }

  ClockRuntimeState::Waiter waiter{cv, lock, registry_lock, state.waiters_head, nullptr, state.waiters_head};

  if (waiter.next) {
    waiter.next->prev = &waiter;
  }

  state.waiters_head = &waiter;

  if (deadline == kNoDeadline) {
    cv.wait(waiter);
  } else {
    (void)cv.wait_until(waiter, deadline);
  }
}

Clock::WaitStep Clock::compute_wait_step(uint64_t target_ns, const uint64_t* anchor_epoch) noexcept {
  WaitStep step;
  uint64_t epoch = 0U;
  const uint64_t cur_ns = sample_now_ns(epoch);

  if (cur_ns >= target_ns || (anchor_epoch != nullptr && epoch != *anchor_epoch)) {
    step.expired = true;
    return step;
  }

  const uint64_t rem_ns = target_ns - cur_ns;
  static constexpr uint64_t kMaxWaitChunkNs = 3'600ULL * 1'000'000'000ULL;

  if VLIKELY (!is_sim_active()) {
    step.real_wait_ns = rem_ns < kMaxWaitChunkNs ? rem_ns : kMaxWaitChunkNs;
    return step;
  }

  const double rate = get_rate();

  if (is_paused() || !std::isfinite(rate) || rate <= 0.0) {
    step.indefinite = true;
    return step;
  }

  const double scaled_wait = static_cast<double>(rem_ns) / rate;

  if (!std::isfinite(scaled_wait) || scaled_wait >= static_cast<double>(kMaxWaitChunkNs)) {
    step.real_wait_ns = kMaxWaitChunkNs;
  } else {
    const auto rounded = static_cast<uint64_t>(std::ceil(scaled_wait));
    step.real_wait_ns = rounded == 0U ? 1U : rounded;
  }

  return step;
}

uint64_t Clock::current_wake_seq() noexcept { return clock_state().wake_seq.load(std::memory_order_acquire); }

}  // namespace vlink
