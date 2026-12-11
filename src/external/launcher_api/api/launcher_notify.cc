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
  bool env_checked{false};
  bool configured{false};
  bool attached{false};
  bool rejected_by_owner{false};
  std::string url;
  std::string runner_key;
  uint64_t generation{0};
  std::atomic<uint32_t> watchdog_ms{0};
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

  Identity acquire_client(uint32_t connect_timeout_ms) {
    Identity id;
    bool need_attach = false;

    {
      std::lock_guard lock(mtx);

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
    }

    if (!id.client->is_connected() &&
        !id.client->wait_for_connected(std::chrono::milliseconds(std::max<uint32_t>(connect_timeout_ms, 50U)))) {
      id.client.reset();
      return id;
    }

    if (need_attach) {
      launcher::NotifyReqPacket attach_req;
      attach_req.runner_key = id.runner_key;
      attach_req.generation = id.generation;
      attach_req.pid = id.self_pid;
      attach_req.kind = launcher::kNotifyAttach;

      launcher::NotifyRespPacket attach_resp;

      if (!id.client->invoke(attach_req, attach_resp,
                             std::chrono::milliseconds(std::max<uint32_t>(connect_timeout_ms, 500U)))) {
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

  bool send(launcher::NotifyKind kind, std::string_view text, uint32_t timeout_ms, std::string_view unit_name = {}) {
    Identity id = acquire_client(timeout_ms);

    if VUNLIKELY (!id.client) {
      return false;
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
    const uint32_t eff_ms = std::max<uint32_t>(timeout_ms, 200U);

    if VUNLIKELY (!id.client->invoke(req, resp, std::chrono::milliseconds(eff_ms))) {
      return false;
    }

    if VUNLIKELY (!resp.ok) {
      std::lock_guard lock(mtx);
      rejected_by_owner = true;
      attached = false;
      return false;
    }

    if (resp.watchdog_ms > 0U && watchdog_ms.load(std::memory_order_relaxed) != resp.watchdog_ms) {
      watchdog_ms.store(resp.watchdog_ms, std::memory_order_relaxed);
    }

    return true;
  }

  void shutdown() {
    std::shared_ptr<NotifyRpcClient> old;

    {
      std::lock_guard lock(mtx);
      old = std::move(client);
      attached = false;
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
    auto id = st.acquire_client(800U);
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

    (void)st.acquire_client(800U);
    return st.watchdog_ms.load(std::memory_order_relaxed);
  } catch (const std::exception&) {
    return 0U;
  }
}

bool LauncherNotify::ready() noexcept {
  try {
    return notify_client().send(launcher::kNotifyReady, {}, 2000U);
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
    const launcher::NotifyKind kind = ok ? launcher::kNotifyHostOk : launcher::kNotifyHostErr;
    return notify_client().send(kind, err_msg, timeout_ms);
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

    std::string payload(unit_name);

    if (!reason.empty()) {
      payload.push_back('\n');
      payload.append(reason);
    }

    if (payload.size() > launcher::kMaxDetailSize) {
      payload.resize(launcher_utf8_safe_prefix_len(payload, launcher::kMaxDetailSize));
    }

    const launcher::NotifyKind kind = failed ? launcher::kNotifyUnitFailed : launcher::kNotifyUnitStopped;
    return notify_client().send(kind, payload, timeout_ms);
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

void launcher_notify_shutdown() noexcept {
  try {
    notify_client().shutdown();
  } catch (const std::exception&) {
    return;
  }
}

}  // namespace vlink
