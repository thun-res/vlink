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

#include <vlink/external/launcher/launcher.h>
//
#include <vlink/base/condition_variable.h>
#include <vlink/base/deadline_timer.h>
#include <vlink/base/elapsed_timer.h>
#include <vlink/base/exception.h>
#include <vlink/base/uuid.h>
//
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "./launcher_internal.h"
#include "./launcher_protocol.h"

namespace vlink {

// Launcher::TransportConfig
Launcher::TransportConfig::TransportConfig() { launcher_apply_transport_env_defaults(*this); }

static void wait_for_next_poll(const DeadlineTimer& deadline) {
  std::this_thread::sleep_for(std::chrono::milliseconds(std::min<int64_t>(deadline.remaining_time(), 30)));
}

static std::vector<Launcher::InstanceInfo> list_instances_with_opts(const launcher::TransportOpts& tr_opts,
                                                                    uint32_t discover_ms,
                                                                    std::string_view match_name = {},
                                                                    int32_t match_pid = 0,
                                                                    bool* out_settled = nullptr) {
  if (out_settled != nullptr) {
    *out_settled = false;
  }

  DeadlineTimer deadline(std::min<uint32_t>(discover_ms, 10000U));
  const std::string url = launcher::make_announce_url(tr_opts);
  auto sub = std::make_shared<LauncherAnnounceSub>(url, tr_opts);
  (void)sub->init();

  if VUNLIKELY (!sub->has_inited()) {
    return {};
  }

  std::mutex map_mtx;
  ConditionVariable map_cv;
  bool matched = false;
  std::map<std::string, Launcher::InstanceInfo> found;

  const bool listening = sub->listen([&map_mtx, &map_cv, &matched, &found, match_name,
                                      match_pid](const launcher::InstanceAnnouncePacket& pkt) {
    if (pkt.name.empty()) {
      return;
    }

    const std::string key =
        pkt.hostname + "#" + pkt.name + "#" + std::to_string(pkt.pid) + "#" + std::to_string(pkt.start_time);

    if (pkt.phase == "stopping") {
      std::lock_guard lock(map_mtx);
      found.erase(key);
      return;
    }

    Launcher::InstanceInfo info;
    info.name = pkt.name;
    info.pid = pkt.pid;
    info.start_time = pkt.start_time;
    info.hostname = pkt.hostname;
    info.config_path = pkt.config_path;
    info.phase = pkt.phase;
    info.running = pkt.running;
    info.proxy_enabled = pkt.proxy_enabled;
    info.proxy_use_iox = pkt.proxy_use_iox;
    info.uptime_ms = pkt.uptime_ms;
    info.unit_count = pkt.unit_count;
    info.running_count = pkt.running_count;
    info.failed_count = pkt.failed_count;

    bool wake = false;

    {
      std::lock_guard lock(map_mtx);
      found[key] = std::move(info);

      if (!matched && ((!match_name.empty() && pkt.name == match_name) || (match_pid > 0 && pkt.pid == match_pid))) {
        matched = true;
        wake = true;
      }
    }

    if (wake) {
      map_cv.notify_all();
    }
  });

  if VUNLIKELY (!listening) {
    sub.reset();
    return {};
  }

  if (match_name.empty() && match_pid <= 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(deadline.remaining_time()));
  } else {
    bool saw_match = false;

    {
      std::unique_lock wlock(map_mtx);
      saw_match = map_cv.wait_for(wlock, std::chrono::milliseconds(deadline.remaining_time()),
                                  [&matched]() { return matched; });
    }

    if (saw_match) {
      const int64_t rem_dl = deadline.remaining_time();

      if (out_settled != nullptr) {
        *out_settled = rem_dl >= 300;
      }

      const int64_t settle_ms = std::min<int64_t>(rem_dl, 320);

      if (settle_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(settle_ms));
      }
    }
  }

  sub.reset();

  std::vector<Launcher::InstanceInfo> result;
  std::lock_guard lock(map_mtx);
  result.reserve(found.size());

  for (auto& kv : found) {
    result.push_back(std::move(kv.second));
  }

  std::sort(result.begin(), result.end(), [](const Launcher::InstanceInfo& a, const Launcher::InstanceInfo& b) {
    if (a.name != b.name) {
      return a.name < b.name;
    }

    if (a.hostname != b.hostname) {
      return a.hostname < b.hostname;
    }

    return a.pid < b.pid;
  });

  return result;
}

// LauncherClient::Impl
struct LauncherClient::Impl final {
  std::string raw_target;
  int32_t target_pid{0};
  launcher::TransportOpts tr_opts;
  std::string init_error;

  std::mutex token_mtx;
  std::string resolved_token;
  std::string resolved_name;
  int32_t expected_pid{0};
  bool needs_settle{false};

  std::mutex status_mtx;
  std::shared_ptr<LauncherStatusCli> status_cli;

  std::mutex control_mtx;
  std::shared_ptr<LauncherControlCli> control_cli;

  bool ensure_token(std::string& out_token, std::string& out_name, int32_t& out_expected_pid, uint32_t budget_ms,
                    bool require_full_settle, std::string* error_msg) {
    std::lock_guard lock(token_mtx);

    if (!resolved_token.empty() && !(require_full_settle && needs_settle)) {
      out_token = resolved_token;
      out_name = resolved_name;
      out_expected_pid = expected_pid;
      return true;
    }

    if (target_pid == 0) {
      resolved_token = launcher_sanitize_token(raw_target);
      resolved_name = raw_target;
      out_token = resolved_token;
      out_name = resolved_name;
      out_expected_pid = 0;
      return true;
    }

    const uint32_t discover_ms = std::min<uint32_t>(budget_ms / 2U, 3300U);
    bool settled = false;
    const auto instances = list_instances_with_opts(tr_opts, discover_ms, raw_target, target_pid, &settled);
    const Launcher::InstanceInfo* name_matched = nullptr;
    const Launcher::InstanceInfo* pid_matched = nullptr;
    size_t name_match_count = 0U;
    size_t pid_match_count = 0U;

    for (const auto& inst : instances) {
      if (inst.name == raw_target) {
        name_matched = &inst;
        ++name_match_count;
      }

      if (inst.pid == target_pid) {
        pid_matched = &inst;
        ++pid_match_count;
      }
    }

    if VUNLIKELY (name_matched != nullptr && pid_matched != nullptr &&
                  (name_match_count > 1U || pid_match_count > 1U || name_matched != pid_matched)) {
      launcher_set_error(error_msg,
                         "Ambiguous target '" + raw_target + "': matches both an instance name and a different PID.");
      return false;
    }

    if VUNLIKELY (name_match_count > 1U) {
      launcher_set_error(
          error_msg, "Ambiguous instance name '" + raw_target + "': multiple launcher instances match across hosts.");
      return false;
    }

    if VUNLIKELY (pid_match_count > 1U) {
      launcher_set_error(error_msg, "Ambiguous PID '" + raw_target +
                                        "': multiple launcher instances match across hosts; target by instance name.");
      return false;
    }

    const auto* matched = (name_matched != nullptr) ? name_matched : pid_matched;

    if VUNLIKELY (matched == nullptr) {
      launcher_set_error(error_msg, "Launcher instance '" + raw_target + "' not found.");
      return false;
    }

    if VUNLIKELY (require_full_settle && !settled) {
      launcher_set_error(
          error_msg, "Insufficient timeout budget to disambiguate numeric target '" + raw_target + "' before control.");
      return false;
    }

    if VUNLIKELY (needs_settle && (resolved_name != matched->name || expected_pid != matched->pid)) {
      launcher_set_error(error_msg, "Launcher target '" + raw_target + "' changed before control.");
      return false;
    }

    if VUNLIKELY (!launcher::validate_transport_opts(tr_opts, matched->name, error_msg)) {
      return false;
    }

    needs_settle = !settled;
    resolved_token = launcher_sanitize_token(matched->name);
    resolved_name = matched->name;
    expected_pid = matched->pid;
    out_token = resolved_token;
    out_name = resolved_name;
    out_expected_pid = expected_pid;
    return true;
  }

  template <typename CliT, typename UrlFnT>
  bool ensure_rpc_client(std::shared_ptr<CliT>& slot, UrlFnT&& make_url, const DeadlineTimer& deadline,
                         bool require_full_settle, std::string& out_name, int32_t& out_expected_pid,
                         std::string* error_msg) {
    if VUNLIKELY (!init_error.empty()) {
      launcher_set_error(error_msg, init_error);
      return false;
    }

    const int64_t rem_before = deadline.remaining_time();

    if VUNLIKELY (rem_before <= 0) {
      launcher_set_error(error_msg, "Timed out before contacting launcher instance '" + raw_target + "'.");
      return false;
    }

    try {
      std::string tok;

      if (!ensure_token(tok, out_name, out_expected_pid, static_cast<uint32_t>(rem_before), require_full_settle,
                        error_msg)) {
        return false;
      }

      if (!slot) {
        const std::string target_url = make_url(tr_opts, tok);
        auto cli = std::make_shared<CliT>(target_url, tr_opts);
        (void)cli->init();

        if VUNLIKELY (!cli->has_inited()) {
          launcher_set_error(error_msg, "Failed to initialize VLink RPC client for '" + raw_target + "'.");
          return false;
        }

        slot = std::move(cli);
      }
    } catch (const Exception::RuntimeError& ex) {
      launcher_set_error(error_msg, ex.what());
      return false;
    }

    if (!slot->is_connected()) {
      const int64_t rem_connect = deadline.remaining_time();

      if VUNLIKELY (rem_connect <= 0) {
        launcher_set_error(error_msg, "Launcher instance '" + raw_target + "' not found.");
        return false;
      }

      const int64_t connect_ms = std::min(rem_connect, std::clamp<int64_t>(rem_connect - 250, 300, 4000));

      if (!slot->wait_for_connected(std::chrono::milliseconds(connect_ms))) {
        launcher_set_error(error_msg, "Launcher instance '" + raw_target + "' not found.");
        return false;
      }
    }

    return true;
  }

  bool query_internal(Launcher::InstanceInfo& out, uint32_t timeout_ms, uint32_t max_events, bool include_dag,
                      std::string* error_msg) {
    std::lock_guard lock(status_mtx);
    DeadlineTimer deadline(static_cast<int64_t>(timeout_ms));
    std::string exp_name;
    int32_t exp_pid = 0;

    if VUNLIKELY (!ensure_rpc_client(status_cli, launcher::make_status_url, deadline, false, exp_name, exp_pid,
                                     error_msg)) {
      return false;
    }

    const int64_t rem = deadline.remaining_time();

    if VUNLIKELY (rem <= 0) {
      launcher_set_error(error_msg, "Timed out querying launcher instance '" + raw_target + "'.");
      return false;
    }

    launcher::StatusReqPacket req;
    req.max_events = max_events;
    req.include_dag = include_dag;
    launcher::StatusRespPacket resp;

    if VUNLIKELY (!status_cli->invoke(req, resp, std::chrono::milliseconds(rem)) || resp.info.name.empty()) {
      launcher_set_error(error_msg, "Failed to query launcher instance '" + raw_target + "'.");
      return false;
    }

    if VUNLIKELY (!exp_name.empty() && resp.info.name != exp_name) {
      launcher_set_error(
          error_msg, "Launcher instance name mismatch (expected '" + exp_name + "', got '" + resp.info.name + "').");
      return false;
    }

    if VUNLIKELY (exp_pid > 0 && resp.info.pid != exp_pid) {
      launcher_set_error(error_msg, "Launcher instance PID mismatch (expected " + std::to_string(exp_pid) + ", got " +
                                        std::to_string(resp.info.pid) + ").");
      return false;
    }

    out = std::move(resp.info);
    return true;
  }

  bool control_internal(Launcher::ControlOp op, std::string_view unit_or_group, Launcher::ControlResult& out,
                        const DeadlineTimer& deadline, uint32_t probe_ms) {
    out = Launcher::ControlResult{};
    out.request_id = Uuid::random_hex(12);

    if (op == Launcher::ControlOp::kStopInstance) {
      unit_or_group = {};
    }

    if VUNLIKELY (unit_or_group.size() > launcher::kMaxNameSize) {
      out.code = "INVALID_ARGUMENT";
      out.message =
          "Unit or group name exceeds maximum length of " + std::to_string(launcher::kMaxNameSize) + " bytes.";
      return false;
    }

    std::lock_guard lock(control_mtx);
    std::string exp_name;
    int32_t exp_pid = 0;

    if VUNLIKELY (!ensure_rpc_client(control_cli, launcher::make_control_url, deadline, true, exp_name, exp_pid,
                                     &out.message)) {
      out.code = init_error.empty() ? "INSTANCE_NOT_FOUND" : "INVALID_ARGUMENT";
      return false;
    }

    const int64_t rem = deadline.remaining_time();

    if VUNLIKELY (rem <= 0) {
      out.code = "TIMEOUT";
      out.message = "Timed out before dispatching control request to '" + raw_target + "'.";
      return false;
    }

    launcher::ControlReqPacket req;
    req.request_id = out.request_id;
    req.op = static_cast<uint8_t>(op);
    req.target = unit_or_group;
    req.timeout_ms = static_cast<uint32_t>(probe_ms == 0U ? rem : std::min<int64_t>(rem - rem / 3, probe_ms));
    req.expected_pid = exp_pid;
    req.target_name = std::move(exp_name);

    launcher::ControlRespPacket resp;

    if VUNLIKELY (!control_cli->invoke(req, resp, std::chrono::milliseconds(req.timeout_ms))) {
      out.code = "TIMEOUT";
      out.message = "Timed out after " + std::to_string(req.timeout_ms) + "ms waiting for control reply from '" +
                    raw_target + "' (request_id=" + out.request_id + ").";
      out.hint =
          "Check final outcome with: vlink-launcher events " + raw_target + " (look for [req=" + out.request_id + "])";
      return false;
    }

    out = std::move(resp.result);

    if (out.request_id.empty()) {
      out.request_id = std::move(req.request_id);
    }

    if (out.code.empty()) {
      out.code = out.ok ? "OK" : "ERROR";
    }

    return out.ok;
  }

  [[nodiscard]] bool has_resolved_token() {
    std::lock_guard lock(token_mtx);
    return !resolved_token.empty();
  }

  [[nodiscard]] bool is_status_connected() {
    std::lock_guard lock(status_mtx);
    return status_cli != nullptr && status_cli->is_connected();
  }

  [[nodiscard]] bool is_control_connected() {
    std::lock_guard lock(control_mtx);
    return control_cli != nullptr && control_cli->is_connected();
  }
};

// Launcher
std::vector<Launcher::InstanceInfo> Launcher::list_instances(const TransportConfig& transport, uint32_t discover_ms) {
  const launcher::TransportOpts raw_opts = launcher::to_raw_transport_opts(transport);

  if VUNLIKELY (!launcher::validate_transport_opts(raw_opts, "", nullptr)) {
    return {};
  }

  return list_instances_with_opts(launcher::normalize_transport_opts(raw_opts), discover_ms);
}

bool Launcher::query_instance(std::string_view target, InstanceInfo& out, std::string* error_msg,
                              const TransportConfig& transport) {
  LauncherClient client(target, transport);
  return client.query(out, launcher_query_timeout_ms(target), error_msg);
}

bool Launcher::stop_instance(std::string_view target, uint32_t timeout_ms, std::string* error_msg,
                             const TransportConfig& transport) {
  DeadlineTimer total_deadline(static_cast<int64_t>(timeout_ms));
  LauncherClient client(target, transport);
  ControlResult ctl_res;
  constexpr uint32_t kProbeTimeoutMs = 250U;

  if VUNLIKELY (!client.impl_->control_internal(ControlOp::kStopInstance, "", ctl_res, total_deadline,
                                                kProbeTimeoutMs) &&
                ctl_res.code != "TIMEOUT") {
    launcher_set_error(error_msg, ctl_res.message);
    return false;
  }

  bool saw_status = false;

  while (true) {
    const int64_t rem = total_deadline.remaining_time();

    if (rem <= 0) {
      break;
    }

    InstanceInfo probe;
    const uint32_t probe_ms = static_cast<uint32_t>(std::min<int64_t>(rem, kProbeTimeoutMs));

    if (!client.impl_->query_internal(probe, probe_ms, 0U, false, nullptr)) {
      if (!client.impl_->is_status_connected() && !client.impl_->is_control_connected()) {
        return true;
      }
    } else {
      saw_status = true;
    }

    wait_for_next_poll(total_deadline);
  }

  if ((ctl_res.ok || saw_status) && !client.impl_->is_status_connected() && !client.impl_->is_control_connected()) {
    return true;
  }

  launcher_set_error(error_msg, "Timed out waiting for '" + std::string(target) + "' to exit.");
  return false;
}

bool Launcher::control_instance(std::string_view target, ControlOp op, std::string_view unit_or_group,
                                ControlResult& out, uint32_t timeout_ms, std::string* error_msg,
                                const TransportConfig& transport) {
  LauncherClient client(target, transport);
  return client.control(op, unit_or_group, out, timeout_ms, error_msg);
}

bool Launcher::wait_instance_ready(std::string_view target, std::string_view unit_filter, uint32_t timeout_ms,
                                   std::string* detail_msg, std::string* error_msg, const TransportConfig& transport) {
  DeadlineTimer deadline(static_cast<int64_t>(timeout_ms));
  ElapsedTimer elapsed;
  elapsed.start();
  LauncherClient client(target, transport);

  if VUNLIKELY (!client.impl_->init_error.empty()) {
    launcher_set_error(error_msg, client.impl_->init_error);
    return false;
  }

  bool ever_seen = false;
  const int32_t target_pid = client.impl_->target_pid;
  int consecutive_query_fails = 0;
  std::string last_detail;

  while (true) {
    const int64_t rem = deadline.remaining_time();

    if VUNLIKELY (rem <= 0) {
      std::string msg =
          "Timed out after " + std::to_string(timeout_ms) + "ms waiting for '" + std::string(target) + "' readiness";

      if (!last_detail.empty()) {
        msg += " (" + last_detail + ")";
      }

      msg += '.';
      launcher_set_error(error_msg, msg);
      return false;
    }

    InstanceInfo info;
    std::string qerr;
    int64_t slice_cap = 600;

    if (!client.impl_->has_resolved_token()) {
      slice_cap = target_pid > 0 ? 3600 : 1200;
    }

    const auto q_timeout = static_cast<uint32_t>(std::min<int64_t>(rem, slice_cap));

    if (!client.impl_->query_internal(info, q_timeout, 0U, false, &qerr)) {
      if (!qerr.empty()) {
        last_detail = std::move(qerr);
      }

      ++consecutive_query_fails;

      constexpr uint32_t kProbeMs = 350U;

      if (ever_seen && consecutive_query_fails >= 3 && deadline.remaining_time() >= kProbeMs) {
        bool still_present = false;

        try {
          const auto live = list_instances_with_opts(client.impl_->tr_opts, kProbeMs);
          still_present = std::any_of(live.begin(), live.end(), [target, target_pid](const InstanceInfo& inst) {
            return inst.name == target || (target_pid > 0 && inst.pid == target_pid);
          });
        } catch (const Exception::RuntimeError& ex) {
          launcher_set_error(error_msg, ex.what());
          return false;
        }

        if (!still_present && deadline.remaining_time() > 0) {
          launcher_set_error(error_msg, "Launcher instance '" + std::string(target) + "' exited before ready.");
          return false;
        }
      }

      wait_for_next_poll(deadline);
      continue;
    }

    ever_seen = true;
    consecutive_query_fails = 0;

    if VUNLIKELY (info.phase == "stopping" || (!info.running && info.phase != "starting")) {
      launcher_set_error(error_msg, "Launcher instance '" + info.name + "' is stopping or failed during startup.");
      return false;
    }

    if (info.phase == "starting" && info.units.empty()) {
      last_detail = "instance initializing";
      wait_for_next_poll(deadline);
      continue;
    }

    std::vector<const UnitStatus*> watched;

    if (!unit_filter.empty()) {
      for (const auto& st : info.units) {
        if (st.name == unit_filter) {
          watched.push_back(&st);
          break;
        }
      }

      if VUNLIKELY (watched.empty()) {
        launcher_set_error(error_msg,
                           "Unknown unit '" + std::string(unit_filter) + "' in instance '" + info.name + "'.");
        return false;
      }
    } else {
      watched.reserve(info.units.size());

      for (const auto& st : info.units) {
        watched.push_back(&st);
      }
    }

    bool all_ready = true;
    bool any_without_handshake = false;
    std::vector<std::string> pending_desc;

    for (const UnitStatus* st : watched) {
      if (st->state == UnitState::kFailed && st->next_restart_ms < 0) {
        std::string msg = "Unit '" + st->name + "' entered terminal state 'failed'";

        if (!st->last_error.empty()) {
          msg += ": " + st->last_error;
        }

        launcher_set_error(error_msg, msg);
        return false;
      }

      if (st->state == UnitState::kStopped && st->manually_stopped) {
        launcher_set_error(error_msg, "Unit '" + st->name + "' is manually stopped and will not become ready.");
        return false;
      }

      if (st->state != UnitState::kRunning || !st->ready) {
        all_ready = false;
        std::string desc = st->name + "=" + std::string(launcher_to_string(st->state));

        if (!st->status_text.empty()) {
          desc += " (" + st->status_text + ")";
        }

        pending_desc.push_back(std::move(desc));
      } else if (!st->is_module && !st->notify_ready) {
        any_without_handshake = true;
      }
    }

    if (all_ready && (!unit_filter.empty() || info.phase == "running")) {
      if (detail_msg != nullptr) {
        std::string note;

        if (!unit_filter.empty()) {
          const UnitStatus& st = *watched[0];
          note = "Unit '" + st.name + "' is ready";

          if (st.pid > 0) {
            note += " (pid=" + std::to_string(st.pid) + ")";
          }
        } else {
          note = "All " + std::to_string(watched.size()) + " units in '" + info.name + "' are ready";
        }

        note += " (elapsed " + std::to_string(elapsed.get()) + "ms)";

        if (any_without_handshake) {
          note += "; note: raw [[process]] without notify_ready=true confirms process started only";
        }

        *detail_msg = std::move(note);
      }

      return true;
    }

    last_detail = pending_desc.empty() ? "instance finalizing startup" : launcher_join_strings(pending_desc);
    wait_for_next_poll(deadline);
  }
}

// LauncherClient
LauncherClient::LauncherClient(std::string_view target, const Launcher::TransportConfig& transport)
    : impl_(std::make_unique<Impl>()) {
  if VUNLIKELY (target.empty()) {
    impl_->init_error = "Target instance name or PID cannot be empty.";
    return;
  }

  if VUNLIKELY (target.size() > launcher::kMaxNameSize) {
    impl_->init_error =
        "Launcher instance name exceeds maximum length of " + std::to_string(launcher::kMaxNameSize) + " bytes.";
    return;
  }

  const bool numeric = launcher_parse_decimal_pid(target, impl_->target_pid);
  const launcher::TransportOpts raw_opts = launcher::to_raw_transport_opts(transport);

  if (launcher::validate_transport_opts(raw_opts, numeric ? std::string_view{} : target, &impl_->init_error)) {
    impl_->raw_target = target;
    impl_->tr_opts = launcher::normalize_transport_opts(raw_opts);
  }
}

LauncherClient::~LauncherClient() = default;

bool LauncherClient::query(Launcher::InstanceInfo& out, uint32_t timeout_ms, std::string* error_msg) {
  return query(out, kLauncherMaxLifecycleEvents, true, timeout_ms, error_msg);
}

bool LauncherClient::query(Launcher::InstanceInfo& out, uint32_t max_events, bool include_dag, uint32_t timeout_ms,
                           std::string* error_msg) {
  if (!impl_->query_internal(out, timeout_ms, max_events, include_dag, error_msg)) {
    return false;
  }

  launcher_fill_colocated_units(out.units);
  return true;
}

bool LauncherClient::control(Launcher::ControlOp op, std::string_view unit_or_group, Launcher::ControlResult& out,
                             uint32_t timeout_ms, std::string* error_msg) {
  DeadlineTimer deadline(static_cast<int64_t>(timeout_ms));

  if (!impl_->control_internal(op, unit_or_group, out, deadline, 0U)) {
    launcher_set_error(error_msg, out.message);
    return false;
  }

  return true;
}

}  // namespace vlink
