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
#include <vlink/base/uuid.h>
//
#include <algorithm>
#include <charconv>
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

[[maybe_unused]] static constexpr uint32_t kClientMaxLifecycleEvents = 128U;

Launcher::TransportConfig::TransportConfig() { launcher_apply_transport_env_defaults(*this); }

static bool parse_decimal_pid(std::string_view text, int32_t& out_pid) noexcept {
  if (text.empty() || text.size() > 10U || text.front() < '0' || text.front() > '9') {
    return false;
  }

  int32_t val = 0;
  const char* begin = text.data();
  const char* end = text.data() + text.size();
  const auto res = std::from_chars(begin, end, val);

  if (res.ec != std::errc() || res.ptr != end || val <= 0) {
    return false;
  }

  out_pid = val;
  return true;
}

static std::vector<Launcher::InstanceInfo> list_instances_with_opts(const launcher::TransportOpts& tr_opts,
                                                                    uint32_t discover_ms,
                                                                    std::string_view match_name = {},
                                                                    int32_t match_pid = 0,
                                                                    bool* out_settled = nullptr) {
  if (out_settled != nullptr) {
    *out_settled = true;
  }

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

  const uint32_t wait_ms = std::clamp<uint32_t>(discover_ms, 100U, 10000U);

  if (match_name.empty() && match_pid <= 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
  } else {
    DeadlineTimer dl(static_cast<int64_t>(wait_ms));
    bool saw_match = false;

    {
      std::unique_lock wlock(map_mtx);
      saw_match = map_cv.wait_for(wlock, std::chrono::milliseconds(wait_ms), [&matched]() { return matched; });
    }

    if (saw_match) {
      const int64_t rem_dl = std::max<int64_t>(dl.remaining_time(), 0);

      if (out_settled != nullptr && rem_dl < 300) {
        *out_settled = false;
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

struct LauncherClient::Impl final {
  std::string raw_target;
  launcher::TransportOpts tr_opts;
  bool transport_valid{true};
  std::string transport_error;

  std::mutex token_mtx;
  std::string resolved_token;
  std::string resolved_name;
  int32_t expected_pid{0};

  std::mutex status_mtx;
  std::shared_ptr<LauncherStatusCli> status_cli;

  std::mutex control_mtx;
  std::shared_ptr<LauncherControlCli> control_cli;

  bool ensure_token(std::string& out_token, std::string& out_name, int32_t& out_expected_pid, uint32_t budget_ms,
                    bool require_full_settle, std::string* error_msg) {
    std::lock_guard lock(token_mtx);

    if VUNLIKELY (!transport_valid) {
      launcher_set_error(error_msg, transport_error);
      return false;
    }

    if (!resolved_token.empty()) {
      out_token = resolved_token;
      out_name = resolved_name;
      out_expected_pid = expected_pid;
      return true;
    }

    if VUNLIKELY (raw_target.empty()) {
      launcher_set_error(error_msg, "Target instance name or PID cannot be empty.");
      return false;
    }

    int32_t parsed_pid = 0;

    if (!parse_decimal_pid(raw_target, parsed_pid)) {
      if VUNLIKELY (!launcher::validate_transport_opts(tr_opts, raw_target, error_msg)) {
        return false;
      }

      resolved_token = launcher_sanitize_token(raw_target);
      resolved_name = raw_target;
      out_token = resolved_token;
      out_name = resolved_name;
      out_expected_pid = 0;
      return true;
    }

    const uint32_t discover_ms = std::clamp<uint32_t>(budget_ms / 2U, 150U, 3300U);
    bool settled = true;
    const auto instances = list_instances_with_opts(tr_opts, discover_ms, raw_target, parsed_pid, &settled);
    const Launcher::InstanceInfo* name_matched = nullptr;
    const Launcher::InstanceInfo* pid_matched = nullptr;
    size_t name_match_count = 0U;
    size_t pid_match_count = 0U;

    for (const auto& inst : instances) {
      if (inst.name == raw_target) {
        name_matched = &inst;
        ++name_match_count;
      }

      if (inst.pid == parsed_pid) {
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

    if VUNLIKELY (require_full_settle && !settled && (name_matched != nullptr || pid_matched != nullptr) &&
                  name_matched != pid_matched) {
      launcher_set_error(
          error_msg, "Insufficient timeout budget to disambiguate numeric target '" + raw_target + "' before control.");
      return false;
    }

    if (name_matched != nullptr) {
      if VUNLIKELY (name_match_count > 1U) {
        launcher_set_error(
            error_msg, "Ambiguous instance name '" + raw_target + "': multiple launcher instances match across hosts.");
        return false;
      }

      if VUNLIKELY (!launcher::validate_transport_opts(tr_opts, name_matched->name, error_msg)) {
        return false;
      }

      resolved_token = launcher_sanitize_token(name_matched->name);
      resolved_name = name_matched->name;
      expected_pid = name_matched->pid;
      out_token = resolved_token;
      out_name = resolved_name;
      out_expected_pid = expected_pid;
      return true;
    }

    if VUNLIKELY (pid_match_count > 1U) {
      launcher_set_error(error_msg, "Ambiguous PID '" + raw_target +
                                        "': multiple launcher instances match across hosts; target by instance name.");
      return false;
    }

    if (pid_matched != nullptr) {
      if VUNLIKELY (!launcher::validate_transport_opts(tr_opts, pid_matched->name, error_msg)) {
        return false;
      }

      resolved_token = launcher_sanitize_token(pid_matched->name);
      resolved_name = pid_matched->name;
      expected_pid = parsed_pid;
      out_token = resolved_token;
      out_name = resolved_name;
      out_expected_pid = expected_pid;
      return true;
    }

    launcher_set_error(error_msg, "Launcher instance '" + raw_target + "' not found.");
    return false;
  }

  template <typename CliT, typename UrlFnT>
  bool ensure_rpc_client(std::shared_ptr<CliT>& slot, UrlFnT&& make_url, const DeadlineTimer& deadline,
                         uint32_t max_connect_ms, bool require_full_settle, std::string& out_name,
                         int32_t& out_expected_pid, std::string* error_msg) {
    const int64_t rem_before = deadline.remaining_time();

    if VUNLIKELY (rem_before <= 0) {
      launcher_set_error(error_msg, "Timed out before contacting launcher instance '" + raw_target + "'.");
      return false;
    }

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

    if (!slot->is_connected()) {
      const int64_t rem_connect = deadline.remaining_time();

      if VUNLIKELY (rem_connect <= 0) {
        launcher_set_error(error_msg, "Launcher instance '" + raw_target + "' not found.");
        return false;
      }

      const uint32_t connect_ms = static_cast<uint32_t>(std::min<int64_t>(rem_connect, max_connect_ms));

      if (!slot->wait_for_connected(std::chrono::milliseconds(std::max<uint32_t>(connect_ms, 50U)))) {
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

    const uint32_t max_conn =
        (timeout_ms > 550U) ? std::min<uint32_t>(timeout_ms - 250U, 4000U) : std::min<uint32_t>(timeout_ms, 300U);

    if VUNLIKELY (!ensure_rpc_client(status_cli, launcher::make_status_url, deadline, max_conn, false, exp_name,
                                     exp_pid, error_msg)) {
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

std::vector<Launcher::InstanceInfo> Launcher::list_instances(const TransportConfig& transport, uint32_t discover_ms) {
  const launcher::TransportOpts raw_opts = launcher::to_raw_transport_opts(transport);

  if VUNLIKELY (!launcher::validate_transport_opts(raw_opts, "", nullptr)) {
    return {};
  }

  return list_instances_with_opts(launcher::to_transport_opts(transport), discover_ms);
}

bool Launcher::query_instance(std::string_view target, InstanceInfo& out, std::string* error_msg,
                              const TransportConfig& transport) {
  LauncherClient client(target, transport);
  int32_t parsed_pid = 0;
  const uint32_t budget_ms = parse_decimal_pid(target, parsed_pid) ? 6800U : 4000U;
  return client.query(out, budget_ms, error_msg);
}

bool Launcher::stop_instance(std::string_view target, uint32_t timeout_ms, std::string* error_msg,
                             const TransportConfig& transport) {
  DeadlineTimer total_deadline(static_cast<int64_t>(timeout_ms));
  LauncherClient client(target, transport);
  ControlResult ctl_res;
  std::string ctl_err;
  const uint32_t ctl_timeout = std::min<uint32_t>(
      timeout_ms, (timeout_ms > 2000U) ? std::max<uint32_t>(2000U, (timeout_ms * 2U) / 3U) : timeout_ms);
  bool stopped_disconnected = false;

  if VUNLIKELY (!client.control(ControlOp::kStopInstance, "", ctl_res, ctl_timeout, &ctl_err)) {
    if (ctl_res.code != "TIMEOUT" || client.impl_->is_control_connected()) {
      launcher_set_error(error_msg, ctl_err.empty() ? ctl_res.message : ctl_err);
      return false;
    }

    stopped_disconnected = true;
  }

  bool saw_status = false;

  while (total_deadline.remaining_time() > 0) {
    const int64_t rem = total_deadline.remaining_time();

    if (rem <= 0) {
      break;
    }

    InstanceInfo probe;
    const uint32_t probe_ms = static_cast<uint32_t>(std::min<int64_t>(rem, 250));

    if (!client.query(probe, 0U, false, probe_ms, nullptr)) {
      if (!client.impl_->is_status_connected() && !client.impl_->is_control_connected()) {
        return true;
      }
    } else {
      saw_status = true;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }

  if (saw_status && !client.impl_->is_status_connected() && !client.impl_->is_control_connected()) {
    return true;
  }

  if (stopped_disconnected && !client.impl_->is_status_connected() && !client.impl_->is_control_connected()) {
    InstanceInfo probe;

    if (!client.query(probe, 0U, false, 150U, nullptr) && !client.impl_->is_status_connected() &&
        !client.impl_->is_control_connected()) {
      return true;
    }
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

  if VUNLIKELY (!client.impl_->transport_valid) {
    launcher_set_error(error_msg, client.impl_->transport_error);
    return false;
  }

  bool ever_seen = false;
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
    int32_t target_pid = 0;
    const bool numeric_target = parse_decimal_pid(target, target_pid);
    int64_t slice_cap = 600;

    if (!client.impl_->has_resolved_token()) {
      slice_cap = numeric_target ? 3600 : 1200;
    }

    const auto q_timeout = static_cast<uint32_t>(std::min<int64_t>(rem, slice_cap));

    if (!client.query(info, 0U, false, q_timeout, &qerr)) {
      if (!qerr.empty()) {
        last_detail = qerr;
      }

      ++consecutive_query_fails;

      if (ever_seen && consecutive_query_fails >= 3) {
        bool still_present = false;
        const int64_t check_rem = deadline.remaining_time();
        const uint32_t probe_ms = static_cast<uint32_t>(std::min<int64_t>(std::max<int64_t>(check_rem, 1), 350));
        const auto live = list_instances(transport, probe_ms);

        for (const auto& inst : live) {
          if (inst.name == target || std::to_string(inst.pid) == target) {
            still_present = true;
            break;
          }
        }

        if (!still_present) {
          launcher_set_error(error_msg, "Launcher instance '" + std::string(target) + "' exited before ready.");
          return false;
        }
      }

      if (deadline.remaining_time() <= 0) {
        launcher_set_error(error_msg, "Timed out after " + std::to_string(timeout_ms) + "ms waiting for '" +
                                          std::string(target) + "' readiness (" + qerr + ").");
        return false;
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(30));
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

      if (deadline.remaining_time() <= 0) {
        launcher_set_error(error_msg, "Timed out after " + std::to_string(timeout_ms) + "ms while instance '" +
                                          info.name + "' is still initializing.");
        return false;
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(30));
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

    if (deadline.remaining_time() <= 0) {
      launcher_set_error(error_msg, "Timed out after " + std::to_string(timeout_ms) + "ms waiting for readiness (" +
                                        last_detail + ").");
      return false;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }
}

LauncherClient::LauncherClient(std::string_view target, const Launcher::TransportConfig& transport)
    : impl_(std::make_unique<Impl>()) {
  impl_->raw_target.assign(target.data(), target.size());
  const launcher::TransportOpts raw_opts = launcher::to_raw_transport_opts(transport);
  impl_->transport_valid = launcher::validate_transport_opts(raw_opts, "", &impl_->transport_error);

  if (impl_->transport_valid) {
    impl_->tr_opts = launcher::to_transport_opts(transport);
  }
}

LauncherClient::~LauncherClient() = default;

bool LauncherClient::query(Launcher::InstanceInfo& out, uint32_t timeout_ms, std::string* error_msg) {
  return impl_->query_internal(out, timeout_ms, kClientMaxLifecycleEvents, true, error_msg);
}

bool LauncherClient::query(Launcher::InstanceInfo& out, uint32_t max_events, bool include_dag, uint32_t timeout_ms,
                           std::string* error_msg) {
  return impl_->query_internal(out, timeout_ms, max_events, include_dag, error_msg);
}

bool LauncherClient::control(Launcher::ControlOp op, std::string_view unit_or_group, Launcher::ControlResult& out,
                             uint32_t timeout_ms, std::string* error_msg) {
  out = Launcher::ControlResult{};
  const std::string req_id = Uuid::random_hex(12);
  out.request_id = req_id;

  std::lock_guard lock(impl_->control_mtx);
  DeadlineTimer deadline(static_cast<int64_t>(timeout_ms));
  std::string exp_name;
  int32_t exp_pid = 0;

  const uint32_t max_conn = std::clamp<uint32_t>(timeout_ms / 2U, 1500U, 4000U);

  if VUNLIKELY (!impl_->ensure_rpc_client(impl_->control_cli, launcher::make_control_url, deadline, max_conn, true,
                                          exp_name, exp_pid, error_msg)) {
    out.code = "INSTANCE_NOT_FOUND";
    out.message = (error_msg != nullptr) ? *error_msg : "Launcher instance not found.";
    return false;
  }

  const int64_t rem = deadline.remaining_time();

  if VUNLIKELY (rem <= 0) {
    out.code = "TIMEOUT";
    out.message = "Timed out before dispatching control request to '" + impl_->raw_target + "'.";
    launcher_set_error(error_msg, out.message);
    return false;
  }

  launcher::ControlReqPacket req;
  req.request_id = req_id;
  req.op = static_cast<uint8_t>(op);
  req.target.assign(unit_or_group.data(), unit_or_group.size());
  req.timeout_ms = static_cast<uint32_t>(rem);
  req.expected_pid = exp_pid;
  req.target_name = std::move(exp_name);

  launcher::ControlRespPacket resp;

  if VUNLIKELY (!impl_->control_cli->invoke(req, resp, std::chrono::milliseconds(rem))) {
    out.code = "TIMEOUT";
    out.message = "Timed out after " + std::to_string(timeout_ms) + "ms waiting for control reply from '" +
                  impl_->raw_target + "' (request_id=" + req_id + ").";
    out.hint =
        "Check final outcome with: vlink-launcher events " + impl_->raw_target + " (look for [req=" + req_id + "])";
    launcher_set_error(error_msg, out.message);
    return false;
  }

  out = std::move(resp.result);

  if (out.request_id.empty()) {
    out.request_id = req_id;
  }

  if (out.code.empty()) {
    out.code = out.ok ? "OK" : "ERROR";
  }

  if (!out.ok) {
    launcher_set_error(error_msg, out.message);
  }

  return out.ok;
}

}  // namespace vlink
