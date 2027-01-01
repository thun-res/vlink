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

#include <vlink/external/launcher/module.h>
//
#include <vlink/base/condition_variable.h>
#include <vlink/base/deadline_timer.h>
#include <vlink/base/elapsed_timer.h>
#include <vlink/base/helpers.h>
#include <vlink/base/utils.h>
//
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#undef min
#undef max
#undef GetMessage
#else
#include <poll.h>
#include <unistd.h>
#endif

#ifdef __QNX__
#include <sys/ioctl.h>
#endif

#include "../launcher_channel.h"

namespace vlink {

using NotifyRpcClient = launcher::DualClient<launcher::NotifyReqPacket, launcher::NotifyRespPacket>;

static constexpr uint32_t kNotifyIntervalMs = 15U;

static bool invoke_until(NotifyRpcClient& client, const launcher::NotifyReqPacket& req,
                         launcher::NotifyRespPacket& resp, const DeadlineTimer& deadline) {
  if (req.kind == launcher::kNotifyHeartbeat || req.kind == launcher::kNotifyStatus) {
    const auto rem = deadline.remaining_time();
    return rem > 0 && client.invoke(req, resp, std::chrono::milliseconds(rem));
  }

  for (auto rem = deadline.remaining_time(); rem > 0; rem = deadline.remaining_time()) {
    const auto retry_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(kNotifyIntervalMs);

    if (client.invoke(req, resp, std::chrono::milliseconds(std::min<int64_t>(rem, 1500)))) {
      return true;
    }

    if (rem <= kNotifyIntervalMs) {
      break;
    }

    std::this_thread::sleep_until(retry_at);
  }

  return false;
}

// NotifyClientState
struct NotifyClientState final {
  struct Identity final {
    std::shared_ptr<NotifyRpcClient> client;
    std::string runner_key;
    uint64_t generation{0U};
    int32_t self_pid{0};
  };

  std::mutex mtx;
  ConditionVariable cv;
  bool env_checked{false};
  bool configured{false};
  bool attached{false};
  bool attaching{false};
  bool rejected_by_owner{false};
  std::string url;
  std::string runner_key;
  uint64_t generation{0U};
  std::atomic<uint32_t> watchdog_ms{0U};
  std::atomic<uint32_t> start_timeout_ms{0U};
  std::atomic<bool> ready_pending{false};
  int32_t self_pid{0};
  launcher::TransportOpts transport_opts;
  std::shared_ptr<NotifyRpcClient> client;

  bool load_env_locked() {
    if (env_checked) {
      return configured;
    }

    env_checked = true;
    url = Utils::get_env(std::string(launcher::kEnvNotifyUrl));
    runner_key = Utils::get_env(std::string(launcher::kEnvNotifyKey));
    const std::string gen_str = Utils::get_env(std::string(launcher::kEnvNotifyGen));

    if (url.empty() || runner_key.empty() || gen_str.empty()) {
      return false;
    }

    const int64_t parsed_gen = Helpers::to_long(gen_str, -1);

    if (parsed_gen < 0) {
      return false;
    }

    generation = static_cast<uint64_t>(parsed_gen);
    const std::string wd_str = Utils::get_env(std::string(launcher::kEnvWatchdogMs));

    if (!wd_str.empty()) {
      const int64_t parsed_wd = Helpers::to_long(wd_str, 0);

      if (parsed_wd > 0) {
        watchdog_ms.store(static_cast<uint32_t>(std::min<int64_t>(parsed_wd, std::numeric_limits<uint32_t>::max())),
                          std::memory_order_relaxed);
      }
    }

    const std::string start_str = Utils::get_env(std::string(launcher::kEnvNotifyStartMs));

    if (!start_str.empty()) {
      const int64_t parsed_start = Helpers::to_long(start_str, 0);

      if (parsed_start > 0) {
        start_timeout_ms.store(static_cast<uint32_t>(std::min<int64_t>(parsed_start, 86400000)),
                               std::memory_order_relaxed);
      }
    }

    self_pid = Utils::get_pid();
    transport_opts.scheme = launcher::extract_url_scheme(url);
    transport_opts.native_mode =
        launcher_parse_bool_str(Utils::get_env(std::string(launcher::kEnvNotifyNative))).value_or(true);
    transport_opts.security =
        launcher_parse_bool_str(Utils::get_env(std::string(launcher::kEnvNotifySecurity))).value_or(true);
    transport_opts.allow_ip = Utils::get_env(std::string(launcher::kEnvNotifyAllowIp));
    transport_opts.peer_ip = Utils::get_env(std::string(launcher::kEnvNotifyPeerIp));
    transport_opts.security_key = Utils::get_env(std::string(launcher::kEnvNotifySecKey));
    configured = true;
    return true;
  }

  bool accept_reply(const Identity& id, launcher::NotifyKind kind, const launcher::NotifyRespPacket& resp,
                    bool* out_permanent_reject = nullptr) {
    std::lock_guard lock(mtx);

    if VUNLIKELY (client != id.client || !resp.ok) {
      if (client == id.client) {
        rejected_by_owner = true;
        attached = false;
        ready_pending.store(false, std::memory_order_release);
      }

      if (out_permanent_reject != nullptr) {
        *out_permanent_reject = true;
      }

      return false;
    }

    if (kind == launcher::kNotifyAttach) {
      attached = true;
    } else if (kind == launcher::kNotifyReady || kind == launcher::kNotifyStopping) {
      ready_pending.store(false, std::memory_order_release);
    }

    if (resp.watchdog_ms > 0U && watchdog_ms.load(std::memory_order_relaxed) != resp.watchdog_ms) {
      watchdog_ms.store(resp.watchdog_ms, std::memory_order_relaxed);
    }

    return true;
  }

  Identity acquire_client(const DeadlineTimer& total_dl) {
    Identity id;

    {
      std::unique_lock lock(mtx);

      if (attaching) {
        const int64_t wait_ms = total_dl.remaining_time();

        if VUNLIKELY (wait_ms <= 0 ||
                      !cv.wait_for(lock, std::chrono::milliseconds(wait_ms), [this]() { return !attaching; })) {
          return id;
        }
      }

      if (rejected_by_owner || !load_env_locked()) {
        return id;
      }

      id.client = client;
      id.runner_key = runner_key;
      id.generation = generation;
      id.self_pid = self_pid;

      if VLIKELY (attached) {
        return id;
      }

      attaching = true;
    }

    struct AttachGuard final {
      NotifyClientState& st;

      ~AttachGuard() {
        std::lock_guard lock(st.mtx);
        st.attaching = false;
        st.cv.notify_all();
      }
    };

    AttachGuard attach_guard{*this};

    if (!id.client) {
      id.client = std::make_shared<NotifyRpcClient>(url, transport_opts);

      if VUNLIKELY (!id.client->init()) {
        return {};
      }

      std::lock_guard lock(mtx);
      client = id.client;
    }

    if (!id.client->is_connected()) {
      const int64_t conn_rem = total_dl.remaining_time();

      if (conn_rem <= 0 || !id.client->wait_for_connected(std::chrono::milliseconds(conn_rem))) {
        return {};
      }
    }

    launcher::NotifyReqPacket req;
    req.runner_key = id.runner_key;
    req.generation = id.generation;
    req.pid = id.self_pid;
    req.kind = launcher::kNotifyAttach;
    launcher::NotifyRespPacket resp;

    if (!invoke_until(*id.client, req, resp, total_dl) || !accept_reply(id, req.kind, resp)) {
      return {};
    }

    return id;
  }

  uint32_t ready_budget_ms() {
    uint32_t env_ms = start_timeout_ms.load(std::memory_order_relaxed);

    if (env_ms == 0U) {
      std::lock_guard lock(mtx);
      (void)load_env_locked();
      env_ms = start_timeout_ms.load(std::memory_order_relaxed);
    }

    return std::clamp<uint32_t>(env_ms, 2500U, 300000U);
  }

  bool send(launcher::NotifyKind kind, std::string_view text, uint32_t timeout_ms, std::string_view unit_name = {},
            bool* out_permanent_reject = nullptr) {
    if (out_permanent_reject != nullptr) {
      *out_permanent_reject = false;
    }

    if (kind == launcher::kNotifyReady) {
      ready_pending.store(true, std::memory_order_release);
    }

    DeadlineTimer total_dl(timeout_ms);
    Identity id = acquire_client(total_dl);

    if VUNLIKELY (!id.client) {
      if (out_permanent_reject != nullptr) {
        std::lock_guard lock(mtx);
        *out_permanent_reject = rejected_by_owner || !configured;
      }

      return false;
    }

    launcher::NotifyReqPacket req;
    req.runner_key = std::move(id.runner_key);
    req.generation = id.generation;
    req.pid = id.self_pid;

    if ((kind == launcher::kNotifyHeartbeat || kind == launcher::kNotifyStatus) &&
        ready_pending.load(std::memory_order_acquire)) {
      const int64_t ready_slice = total_dl.remaining_time() / 2;
      req.kind = launcher::kNotifyReady;
      launcher::NotifyRespPacket ready_resp;

      if (ready_slice > 0 && id.client->invoke(req, ready_resp, std::chrono::milliseconds(ready_slice)) &&
          !accept_reply(id, req.kind, ready_resp, out_permanent_reject)) {
        return false;
      }
    }

    req.kind = kind;

    if (kind == launcher::kNotifyDiagnostics) {
      req.text.assign(text);
      launcher::NotifyRespPacket reply;
      const auto remaining = total_dl.remaining_time();
      return remaining > 0 && id.client->invoke(req, reply, std::chrono::milliseconds(remaining)) && reply.ok;
    }

    if (!text.empty()) {
      req.text = (kind == launcher::kNotifyStatus) ? launcher_sanitize_status_text(text)
                                                   : launcher_truncate_utf8(text, launcher::kMaxDetailSize);
    }

    if (!unit_name.empty()) {
      req.unit_name = launcher_truncate_utf8(unit_name, launcher::kMaxNameSize);
    }

    launcher::NotifyRespPacket resp;

    return invoke_until(*id.client, req, resp, total_dl) && accept_reply(id, kind, resp, out_permanent_reject);
  }

  void shutdown() {
    std::shared_ptr<NotifyRpcClient> old;

    {
      std::unique_lock lock(mtx);
      cv.wait(lock, [this]() { return !attaching; });
      old = std::move(client);
      env_checked = false;
      configured = false;
      attached = false;
      rejected_by_owner = false;
      url.clear();
      runner_key.clear();
      generation = 0U;
      watchdog_ms.store(0U, std::memory_order_relaxed);
      start_timeout_ms.store(0U, std::memory_order_relaxed);
      ready_pending.store(false, std::memory_order_relaxed);
      self_pid = 0;
      transport_opts = launcher::TransportOpts{};
    }

    old.reset();
  }
};

static NotifyClientState& notify_client() {
  static auto* state = new NotifyClientState();
  return *state;
}

// LauncherNotify
bool LauncherNotify::is_active() noexcept {
  try {
    auto& st = notify_client();
    DeadlineTimer dl(800);
    auto id = st.acquire_client(dl);
    return id.client != nullptr && id.client->has_inited() && id.client->is_connected();
  } catch (const std::exception&) {
    return false;
  }
}

bool LauncherNotify::stop_requested() noexcept {
  try {
    auto& st = notify_client();
    std::lock_guard lock(st.mtx);

    if (!st.load_env_locked()) {
      return false;
    }
  } catch (const std::exception&) {
    return false;
  }

#ifdef _WIN32
  const HANDLE input = ::GetStdHandle(STD_INPUT_HANDLE);

  if (input == nullptr || input == INVALID_HANDLE_VALUE ||
      ::PeekNamedPipe(input, nullptr, 0, nullptr, nullptr, nullptr)) {
    return false;
  }

  const DWORD error = ::GetLastError();
  return error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED;
#elif defined(__QNX__)
  struct pollfd input{STDIN_FILENO, POLLIN, 0};

  if VLIKELY (::poll(&input, 1, 0) <= 0) {
    return false;
  }

  int available = 0;
  return (input.revents & POLLHUP) != 0 ||
         ((input.revents & POLLIN) != 0 && ::ioctl(input.fd, FIONREAD, &available) == 0 && available == 0);
#else
  struct pollfd input{STDIN_FILENO, POLLIN, 0};
  return ::poll(&input, 1, 0) > 0 && (input.revents & POLLHUP) != 0;
#endif
}

uint32_t LauncherNotify::watchdog_ms() noexcept {
  try {
    auto& st = notify_client();
    const uint32_t cached = st.watchdog_ms.load(std::memory_order_relaxed);

    if (cached > 0U) {
      return cached;
    }

    std::lock_guard lock(st.mtx);
    (void)st.load_env_locked();
    return st.watchdog_ms.load(std::memory_order_relaxed);
  } catch (const std::exception&) {
    return 0U;
  }
}

bool LauncherNotify::ready() noexcept {
  try {
    auto& st = notify_client();
    return st.send(launcher::kNotifyReady, {}, st.ready_budget_ms());
  } catch (const std::exception&) {
    return false;
  }
}

bool LauncherNotify::heartbeat() noexcept { return launcher_notify_heartbeat_timed(1000U); }

bool LauncherNotify::set_status(std::string_view text) noexcept {
  try {
    return notify_client().send(launcher::kNotifyStatus, text, 1000U);
  } catch (const std::exception&) {
    return false;
  }
}

bool LauncherNotify::stopping() noexcept {
  try {
    return notify_client().send(launcher::kNotifyStopping, {}, 1000U);
  } catch (const std::exception&) {
    return false;
  }
}

bool launcher_notify_startup_stop(std::string_view unit_name) noexcept {
  try {
    auto& st = notify_client();
    const uint32_t budget_ms = st.ready_budget_ms();
    DeadlineTimer deadline(budget_ms);

    if (!st.send(launcher::kNotifyStopping, {}, budget_ms, unit_name)) {
      return false;
    }

    if (!unit_name.empty()) {
      return true;
    }

    const int64_t rem = deadline.remaining_time();
    return rem > 0 && st.send(launcher::kNotifyReady, {}, static_cast<uint32_t>(rem));
  } catch (const std::exception&) {
    return false;
  }
}

bool launcher_notify_host_handshake(bool ok, std::string_view err_msg, uint32_t timeout_ms) noexcept {
  try {
    auto& st = notify_client();
    const uint32_t budget_ms = (timeout_ms > 0U) ? timeout_ms : std::max<uint32_t>(st.ready_budget_ms(), 5000U);
    const launcher::NotifyKind kind = ok ? launcher::kNotifyHostOk : launcher::kNotifyHostErr;
    return st.send(kind, err_msg, budget_ms);
  } catch (const std::exception&) {
    return false;
  }
}

bool launcher_notify_host_unit(std::string_view unit_name, launcher::NotifyKind kind, std::string_view text,
                               uint32_t timeout_ms) noexcept {
  try {
    return (!unit_name.empty() || kind == launcher::kNotifyDiagnostics) &&
           notify_client().send(kind, text, timeout_ms, unit_name);
  } catch (const std::exception&) {
    return false;
  }
}

bool launcher_notify_heartbeat_timed(uint32_t timeout_ms) noexcept {
  try {
    return notify_client().send(launcher::kNotifyHeartbeat, {}, timeout_ms);
  } catch (const std::exception&) {
    return false;
  }
}

bool launcher_forward_status(std::string_view unit_name, std::string_view text, uint32_t watchdog_ms,
                             uint64_t last_heartbeat_ms) noexcept {
  uint32_t budget_ms = 1000U;

  if (watchdog_ms > 0U) {
    const uint64_t now = ElapsedTimer::get_cpu_timestamp();
    const uint64_t elapsed = now > last_heartbeat_ms ? now - last_heartbeat_ms : 0U;
    const uint64_t half = watchdog_ms / 2U;
    budget_ms = static_cast<uint32_t>(std::clamp<uint64_t>(half > elapsed ? half - elapsed : 0U, 1U, 1000U));
  }

  const auto retry_at =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(std::min(kNotifyIntervalMs, budget_ms));

  try {
    bool rejected = false;

    if (notify_client().send(launcher::kNotifyStatus, text, budget_ms, unit_name, &rejected) || rejected) {
      return true;
    }
  } catch (const std::exception& ex) {
    VLOG_W("Launcher: Failed to forward status: ", ex.what());
  }

  std::this_thread::sleep_until(retry_at);
  return false;
}

void launcher_notify_shutdown() noexcept {
  try {
    notify_client().shutdown();
  } catch (const std::exception&) {
    return;
  }
}

}  // namespace vlink
