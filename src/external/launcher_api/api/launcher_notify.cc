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

#include <vlink/external/launcher/module.h>
//
#include <vlink/base/condition_variable.h>
#include <vlink/base/deadline_timer.h>
#include <vlink/base/helpers.h>
#include <vlink/base/utils.h>
//
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "../launcher_channel.h"

namespace vlink {

using NotifyRpcClient = launcher::DualClient<launcher::NotifyReqPacket, launcher::NotifyRespPacket>;

struct NotifyClientState final {
  struct Identity final {
    std::shared_ptr<NotifyRpcClient> client;
    std::string runner_key;
    uint64_t generation{0};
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
  uint64_t generation{0};
  std::atomic<uint32_t> watchdog_ms{0};
  std::atomic<uint32_t> start_timeout_ms{0};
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
        watchdog_ms.store(static_cast<uint32_t>(std::min<int64_t>(parsed_wd, 86400000)), std::memory_order_relaxed);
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

  Identity acquire_client(const DeadlineTimer& total_dl) {
    Identity id;
    bool need_attach = false;

    {
      std::unique_lock lock(mtx);

      if (attaching) {
        const int64_t wait_ms = total_dl.remaining_time();

        if VUNLIKELY (wait_ms <= 0 ||
                      !cv.wait_for(lock, std::chrono::milliseconds(wait_ms), [this]() { return !attaching; })) {
          return id;
        }
      }

      if VLIKELY (attached && client != nullptr && client->has_inited()) {
        id.client = client;
        id.runner_key = runner_key;
        id.generation = generation;
        id.self_pid = self_pid;
        return id;
      }

      if (rejected_by_owner || !load_env_locked()) {
        return id;
      }

      if (!client) {
        auto created = std::make_shared<NotifyRpcClient>(url, transport_opts);
        (void)created->init();

        if VUNLIKELY (!created->has_inited()) {
          return id;
        }

        client = std::move(created);
      }

      id.client = client;
      id.runner_key = runner_key;
      id.generation = generation;
      id.self_pid = self_pid;
      need_attach = !attached;

      if (need_attach) {
        attaching = true;
      }
    }

    struct AttachGuard final {
      NotifyClientState& st;
      bool active{false};
      ~AttachGuard() {
        if (active) {
          std::lock_guard lock(st.mtx);
          st.attaching = false;
          st.cv.notify_all();
        }
      }
    } attach_guard{*this, need_attach};

    if (!id.client->is_connected()) {
      const int64_t conn_rem = total_dl.remaining_time();

      if (conn_rem <= 0 || !id.client->wait_for_connected(std::chrono::milliseconds(conn_rem))) {
        id.client.reset();
        return id;
      }
    }

    if (need_attach) {
      launcher::NotifyReqPacket attach_req;
      attach_req.runner_key = id.runner_key;
      attach_req.generation = id.generation;
      attach_req.pid = id.self_pid;
      attach_req.kind = launcher::kNotifyAttach;

      launcher::NotifyRespPacket attach_resp;
      bool attach_ok = false;

      while (!attach_ok) {
        const int64_t rem = total_dl.remaining_time();

        if (rem <= 0) {
          break;
        }

        const int64_t slice_ms = std::min<int64_t>(rem, 1500);
        attach_ok = id.client->invoke(attach_req, attach_resp, std::chrono::milliseconds(slice_ms));
      }

      if (!attach_ok) {
        id.client.reset();
        return id;
      }

      std::lock_guard lock(mtx);

      if VUNLIKELY (!attach_resp.ok) {
        rejected_by_owner = true;
        id.client.reset();
        return id;
      }

      if (attach_resp.watchdog_ms > 0U) {
        watchdog_ms.store(attach_resp.watchdog_ms, std::memory_order_relaxed);
      }

      attached = true;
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

    return std::clamp<uint32_t>(std::max<uint32_t>(env_ms, 2500U), 2500U, 300000U);
  }

  bool send(launcher::NotifyKind kind, std::string_view text, uint32_t timeout_ms, std::string_view unit_name = {},
            bool* out_permanent_reject = nullptr) {
    if (out_permanent_reject != nullptr) {
      *out_permanent_reject = false;
    }

    if (kind == launcher::kNotifyReady) {
      ready_pending.store(true, std::memory_order_release);
    }

    const uint32_t eff_ms = std::max<uint32_t>(timeout_ms, 15U);
    DeadlineTimer total_dl(static_cast<int64_t>(eff_ms));
    Identity id = acquire_client(total_dl);

    if VUNLIKELY (!id.client) {
      if (out_permanent_reject != nullptr) {
        std::lock_guard lock(mtx);
        *out_permanent_reject = rejected_by_owner || !configured;
      }

      return false;
    }

    if ((kind == launcher::kNotifyHeartbeat || kind == launcher::kNotifyStatus) &&
        ready_pending.load(std::memory_order_acquire)) {
      const int64_t ready_rem = total_dl.remaining_time();

      if (ready_rem > 0) {
        launcher::NotifyReqPacket ready_req;
        ready_req.runner_key = id.runner_key;
        ready_req.generation = id.generation;
        ready_req.pid = id.self_pid;
        ready_req.kind = launcher::kNotifyReady;

        launcher::NotifyRespPacket ready_resp;
        const int64_t ready_slice = std::min<int64_t>(ready_rem, 1500);

        if (id.client->invoke(ready_req, ready_resp, std::chrono::milliseconds(ready_slice))) {
          if VUNLIKELY (!ready_resp.ok) {
            std::lock_guard lock(mtx);
            rejected_by_owner = true;
            attached = false;
            ready_pending.store(false, std::memory_order_release);

            if (out_permanent_reject != nullptr) {
              *out_permanent_reject = true;
            }

            return false;
          }

          ready_pending.store(false, std::memory_order_release);
        }
      }
    }

    launcher::NotifyReqPacket req;
    req.runner_key = std::move(id.runner_key);
    req.generation = id.generation;
    req.pid = id.self_pid;
    req.kind = kind;

    if (!text.empty()) {
      req.text = (kind == launcher::kNotifyStatus) ? launcher_sanitize_status_text(text)
                                                   : launcher_truncate_utf8(text, launcher::kMaxDetailSize);
    }

    if (!unit_name.empty()) {
      req.unit_name = launcher_truncate_utf8(unit_name, launcher::kMaxNameSize);
    }

    launcher::NotifyRespPacket resp;
    const int64_t rem_after_attach = total_dl.remaining_time();

    if VUNLIKELY (rem_after_attach <= 0) {
      return false;
    }

    bool sent_ok = false;

    if (kind == launcher::kNotifyHeartbeat || kind == launcher::kNotifyStatus) {
      sent_ok = id.client->invoke(req, resp, std::chrono::milliseconds(rem_after_attach));
    } else {
      while (!sent_ok) {
        const int64_t rem = total_dl.remaining_time();

        if (rem <= 0) {
          break;
        }

        const int64_t slice_ms = std::min<int64_t>(rem, 1500);
        sent_ok = id.client->invoke(req, resp, std::chrono::milliseconds(slice_ms));
      }
    }

    if VUNLIKELY (!sent_ok) {
      return false;
    }

    if VUNLIKELY (!resp.ok) {
      std::lock_guard lock(mtx);
      rejected_by_owner = true;
      attached = false;
      ready_pending.store(false, std::memory_order_release);

      if (out_permanent_reject != nullptr) {
        *out_permanent_reject = true;
      }

      return false;
    }

    if (kind == launcher::kNotifyReady) {
      ready_pending.store(false, std::memory_order_release);
    }

    if (resp.watchdog_ms > 0U && watchdog_ms.load(std::memory_order_relaxed) != resp.watchdog_ms) {
      watchdog_ms.store(resp.watchdog_ms, std::memory_order_relaxed);
    }

    return true;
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

uint32_t LauncherNotify::watchdog_ms() noexcept {
  try {
    auto& st = notify_client();
    const uint32_t cached = st.watchdog_ms.load(std::memory_order_relaxed);

    if (cached > 0U) {
      return cached;
    }

    {
      std::lock_guard lock(st.mtx);

      if (st.load_env_locked()) {
        const uint32_t env_wd = st.watchdog_ms.load(std::memory_order_relaxed);

        if (env_wd > 0U) {
          return env_wd;
        }
      }
    }

    DeadlineTimer dl(800);
    (void)st.acquire_client(dl);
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

bool LauncherNotify::heartbeat() noexcept {
  try {
    return notify_client().send(launcher::kNotifyHeartbeat, {}, 1000U);
  } catch (const std::exception&) {
    return false;
  }
}

bool LauncherNotify::set_status(std::string_view text) noexcept {
  try {
    return notify_client().send(launcher::kNotifyStatus, text, 1000U);
  } catch (const std::exception&) {
    return false;
  }
}

bool LauncherNotify::stopping() noexcept {
  try {
    auto& st = notify_client();

    {
      std::lock_guard lock(st.mtx);

      if (!st.attached) {
        return false;
      }
    }

    return st.send(launcher::kNotifyStopping, {}, 1000U);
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

bool launcher_notify_host_unit_state(std::string_view unit_name, bool failed, std::string_view reason,
                                     uint32_t timeout_ms) noexcept {
  try {
    if VUNLIKELY (unit_name.empty()) {
      return false;
    }

    const launcher::NotifyKind kind = failed ? launcher::kNotifyUnitFailed : launcher::kNotifyUnitStopped;
    return notify_client().send(kind, reason, timeout_ms, unit_name);
  } catch (const std::exception&) {
    return false;
  }
}

bool launcher_notify_host_unit_status(std::string_view unit_name, std::string_view text, uint32_t timeout_ms) noexcept {
  try {
    return notify_client().send(launcher::kNotifyStatus, text, timeout_ms, unit_name);
  } catch (const std::exception&) {
    return false;
  }
}

bool launcher_notify_set_status_timed(std::string_view text, uint32_t timeout_ms) noexcept {
  try {
    bool permanent_reject = false;
    const bool ok = notify_client().send(launcher::kNotifyStatus, text, timeout_ms, {}, &permanent_reject);
    return ok || permanent_reject;
  } catch (const std::exception&) {
    return false;
  }
}

void launcher_notify_shutdown() noexcept {
  try {
    notify_client().shutdown();
  } catch (const std::exception&) {
    return;
  }
}

}  // namespace vlink
