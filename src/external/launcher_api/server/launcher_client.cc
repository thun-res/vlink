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
#include <vlink/base/helpers.h>
#include <vlink/base/thread_pool.h>
#include <vlink/base/utils.h>
#include <vlink/base/uuid.h>
#include <vlink/impl/url.h>
//
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "./launcher_server_impl.h"

namespace vlink {

static constexpr uint32_t kNumericTargetSettleMs = 300U;
static constexpr uint32_t kStopProbeTimeoutMs = 250U;
static constexpr int64_t kPollIntervalMs = 30;

// Launcher::TransportConfig
Launcher::TransportConfig::TransportConfig() {
  url_prefix = Helpers::trim_string(Utils::get_env("VLINK_LAUNCHER_URL_PREFIX"));
  announce_url = Helpers::trim_string(Utils::get_env("VLINK_LAUNCHER_ANNOUNCE_URL"));
  status_url = Helpers::trim_string(Utils::get_env("VLINK_LAUNCHER_STATUS_URL"));
  control_url = Helpers::trim_string(Utils::get_env("VLINK_LAUNCHER_CONTROL_URL"));
  notify_url = Helpers::trim_string(Utils::get_env("VLINK_LAUNCHER_NOTIFY_URL"));

  const int domain = Helpers::to_int(Helpers::trim_string(Utils::get_env("VLINK_LAUNCHER_DOMAIN")), -1);

  if (domain >= 0 && domain <= 255) {
    domain_id = domain;
  }

  native_mode = launcher_parse_bool_str(Utils::get_env("VLINK_LAUNCHER_NATIVE")).value_or(native_mode);
  security = launcher_parse_bool_str(Utils::get_env("VLINK_LAUNCHER_SECURITY")).value_or(security);
  security_key = Utils::get_env("VLINK_LAUNCHER_KEY");
  allow_ip = Utils::get_env("VLINK_LAUNCHER_ALLOW_IP");
  peer_ip = Utils::get_env("VLINK_LAUNCHER_PEER_IP");
}

static void wait_for_next_poll(const DeadlineTimer& deadline) {
  std::this_thread::sleep_for(std::chrono::milliseconds(std::min(deadline.remaining_time(), kPollIntervalMs)));
}

static std::vector<Launcher::InstanceInfo> list_instances_with_opts(
    const launcher::TransportOpts& tr_opts, std::optional<uint32_t> discover_ms, std::string* error_msg,
    std::string_view match_name = {}, int32_t match_pid = 0, bool* out_settled = nullptr) {
  if (out_settled != nullptr) {
    *out_settled = false;
  }

  const bool adaptive = !discover_ms.has_value();
  DeadlineTimer deadline(std::min<uint32_t>(discover_ms.value_or(0U), 10000U));
  const std::string url = launcher::make_announce_url(tr_opts);
  auto sub = std::make_shared<LauncherAnnounceSub>(url, tr_opts);

  if VUNLIKELY (!sub->init()) {
    launcher_set_error(error_msg, "Failed to initialize launcher instance discovery.");
    return {};
  }

  std::mutex map_mtx;
  ConditionVariable map_cv;
  bool matched = false;
  std::map<std::string, Launcher::InstanceInfo> found;

  const bool listening = sub->listen([&map_mtx, &map_cv, &matched, &found, adaptive, match_name,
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

      if (!matched && (adaptive || pkt.name == match_name || (match_pid > 0 && pkt.pid == match_pid))) {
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
    launcher_set_error(error_msg, "Failed to listen for launcher instance announcements.");
    return {};
  }

  if (!adaptive && match_name.empty() && match_pid <= 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(deadline.remaining_time()));
  } else {
    if (adaptive) {
      deadline.set_deadline(3500);
    }

    bool saw_match = false;

    {
      std::unique_lock wlock(map_mtx);
      saw_match = map_cv.wait_for(wlock, std::chrono::milliseconds(deadline.remaining_time()),
                                  [&matched]() { return matched; });
    }

    if (saw_match) {
      const int64_t rem_dl = deadline.remaining_time();

      if (out_settled != nullptr) {
        *out_settled = rem_dl >= kNumericTargetSettleMs;
      }

      const int64_t settle_ms = std::min<int64_t>(rem_dl, adaptive ? 550U : kNumericTargetSettleMs);

      if (settle_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(settle_ms));
      }
    }
  }

  sub.reset();

  std::vector<Launcher::InstanceInfo> result;
  std::lock_guard lock(map_mtx);
  std::vector<Launcher::InstanceInfo*> ordered;
  ordered.reserve(found.size());

  for (auto& kv : found) {
    ordered.push_back(&kv.second);
  }

  std::sort(ordered.begin(), ordered.end(),
            [](const Launcher::InstanceInfo* a, const Launcher::InstanceInfo* b) noexcept {
              if (a->name != b->name) {
                return a->name < b->name;
              }

              if (a->hostname != b->hostname) {
                return a->hostname < b->hostname;
              }

              return a->pid < b->pid;
            });

  result.reserve(ordered.size());

  for (auto* info : ordered) {
    result.push_back(std::move(*info));
  }

  return result;
}

// LauncherClient::Impl
struct LauncherClient::Impl final {
  struct InstanceProbe final {
    int32_t local_pid{0};
    uint64_t start_time{0U};
    bool stopping{false};
    bool shm_status{false};
    bool shm_stop{false};
    void (*on_shm)(){nullptr};

    [[nodiscard]] bool exited() const {
      if (local_pid <= 0) {
        return false;
      }

      const auto current = Utils::get_process_start_time(local_pid);
      return current != Utils::kUnknownProcessStartTime && current != start_time;
    }
  };

  std::string raw_target;
  int32_t target_pid{0};
  launcher::TransportOpts tr_opts;
  std::string init_error;

  std::timed_mutex target_mtx;
  std::string resolved_name;
  std::string instance_id;
  int32_t expected_pid{0};
  bool needs_settle{false};
  bool proxy_use_iox{false};
  std::atomic<bool>* watch_stop{nullptr};

  std::timed_mutex status_mtx;
  std::shared_ptr<LauncherStatusCli> status_cli;

  std::timed_mutex control_mtx;
  std::shared_ptr<LauncherControlCli> control_cli;

  std::timed_mutex stop_mtx;
  std::shared_ptr<LauncherControlCli> stop_cli;

  std::unique_lock<std::timed_mutex> lock_until(std::timed_mutex& mtx, const DeadlineTimer& deadline,
                                                std::string* error_msg, std::string* error_code) const {
    std::unique_lock lock(mtx, std::try_to_lock);

    if VUNLIKELY (!lock && !lock.try_lock_for(std::chrono::milliseconds(deadline.remaining_time()))) {
      launcher_set_error(error_code, "TIMEOUT");
      launcher_set_error(error_msg, "Timed out waiting to contact launcher instance '" + raw_target + "'.");
    }

    return lock;
  }

  bool resolve_target(std::string& out_name, int32_t& out_expected_pid, const DeadlineTimer& deadline,
                      bool require_full_settle, std::string* error_msg, std::string* error_code) {
    auto lock = lock_until(target_mtx, deadline, error_msg, error_code);

    if VUNLIKELY (!lock) {
      return false;
    }

    const int64_t rem = deadline.remaining_time();

    if VUNLIKELY (rem <= 0) {
      launcher_set_error(error_code, "TIMEOUT");
      launcher_set_error(error_msg, "Timed out before contacting launcher instance '" + raw_target + "'.");
      return false;
    }

    if (!resolved_name.empty() && !(require_full_settle && needs_settle)) {
      out_name = resolved_name;
      out_expected_pid = expected_pid;
      return true;
    }

    if (target_pid == 0) {
      resolved_name = raw_target;
      out_name = resolved_name;
      out_expected_pid = 0;
      return true;
    }

    const uint32_t discover_ms = std::min(static_cast<uint32_t>(rem) / 2U, 3300U);
    bool settled = false;
    std::string discovery_error;
    const auto instances =
        list_instances_with_opts(tr_opts, discover_ms, &discovery_error, raw_target, target_pid, &settled);

    if VUNLIKELY (!discovery_error.empty()) {
      launcher_set_error(error_msg, discovery_error);
      return false;
    }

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
      launcher_set_error(error_code, "AMBIGUOUS_TARGET");
      launcher_set_error(error_msg,
                         "Ambiguous target '" + raw_target + "': matches both an instance name and a different PID.");
      return false;
    }

    if VUNLIKELY (name_match_count > 1U) {
      launcher_set_error(error_code, "AMBIGUOUS_TARGET");
      launcher_set_error(
          error_msg, "Ambiguous instance name '" + raw_target + "': multiple launcher instances match across hosts.");
      return false;
    }

    if VUNLIKELY (pid_match_count > 1U) {
      launcher_set_error(error_code, "AMBIGUOUS_TARGET");
      launcher_set_error(error_msg, "Ambiguous PID '" + raw_target +
                                        "': multiple launcher instances match across hosts; target by instance name.");
      return false;
    }

    const auto* matched = (name_matched != nullptr) ? name_matched : pid_matched;

    if VUNLIKELY (require_full_settle && !settled && (matched != nullptr || discover_ms < kNumericTargetSettleMs)) {
      launcher_set_error(error_code, "TIMEOUT");
      launcher_set_error(
          error_msg, "Insufficient timeout budget to disambiguate numeric target '" + raw_target + "' before control.");
      return false;
    }

    if VUNLIKELY (matched == nullptr) {
      launcher_set_error(error_msg, "Launcher instance '" + raw_target + "' not found.");
      return false;
    }

    if VUNLIKELY (needs_settle && (resolved_name != matched->name || expected_pid != matched->pid)) {
      launcher_set_error(error_code, "INSTANCE_REPLACED");
      launcher_set_error(error_msg, "Launcher target '" + raw_target + "' changed before control.");
      return false;
    }

    auto resolved_opts = tr_opts;

    if VUNLIKELY (!launcher::validate_transport_opts(resolved_opts, matched->name, error_msg)) {
      return false;
    }

    needs_settle = !settled;
    resolved_name = matched->name;
    expected_pid = matched->pid;
    out_name = resolved_name;
    out_expected_pid = expected_pid;
    return true;
  }

  template <typename CliT, typename UrlFnT>
  bool ensure_rpc_client(std::shared_ptr<CliT>& slot, UrlFnT&& make_url, const DeadlineTimer& deadline,
                         bool require_full_settle, std::string& out_name, int32_t& out_expected_pid,
                         std::string* error_msg, std::string* error_code) {
    if VUNLIKELY (!init_error.empty()) {
      launcher_set_error(error_msg, init_error);
      return false;
    }

    try {
      if (!resolve_target(out_name, out_expected_pid, deadline, require_full_settle, error_msg, error_code)) {
        return false;
      }

      if (!slot) {
        const std::string target_url = make_url(tr_opts, out_name);
        auto cli = std::make_shared<CliT>(target_url, tr_opts);

        if VUNLIKELY (!cli->init()) {
          launcher_set_error(error_code, "INIT_FAILED");
          launcher_set_error(error_msg, "Failed to initialize VLink RPC client for '" + raw_target + "'.");
          return false;
        }

        auto lock = lock_until(target_mtx, deadline, error_msg, error_code);

        if VUNLIKELY (!lock) {
          return false;
        }

        slot = std::move(cli);
      }
    } catch (const Exception::RuntimeError& ex) {
      launcher_set_error(error_code, "INIT_FAILED");
      launcher_set_error(error_msg, ex.what());
      return false;
    }

    if (!slot->is_connected()) {
      const int64_t rem_connect = deadline.remaining_time();

      if VUNLIKELY (rem_connect <= 0) {
        launcher_set_error(error_code, "TIMEOUT");
        launcher_set_error(error_msg, "Timed out before connecting to launcher instance '" + raw_target + "'.");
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

  template <typename CliT>
  bool watch_roudi(const std::shared_ptr<CliT>& channel) const {
    if (!watch_stop || !proxy_use_iox) {
      return true;
    }

    return channel->visit([stop = watch_stop, &channel](auto& node) {
      if (node.get_transport_type() != TransportType::kShm) {
        return true;
      }

      node.detect_connected([stop, weak = std::weak_ptr<CliT>(channel)](bool connected) {
        if (!connected) {
          stop->store(true, std::memory_order_release);
          auto bound = weak.lock();

          if (bound) {
            bound->visit([](auto& cli) { cli.interrupt(); });
          }
        }
      });

      if (!node.is_connected()) {
        stop->store(true, std::memory_order_release);
        return false;
      }

      return true;
    });
  }

  bool query_internal(Launcher::InstanceInfo* out, const DeadlineTimer& deadline,
                      const LauncherClient::QueryOptions& options, std::string* error_msg,
                      std::string* error_code = nullptr, InstanceProbe* probe = nullptr,
                      std::vector<Launcher::RoutineDiag>* routines = nullptr,
                      std::vector<Launcher::ComponentDiag>* components = nullptr) {
    auto lock = lock_until(status_mtx, deadline, error_msg, error_code);
    std::string exp_name;
    int32_t exp_pid = 0;

    if VUNLIKELY (!lock || !ensure_rpc_client(status_cli, launcher::make_status_url, deadline, false, exp_name, exp_pid,
                                              error_msg, error_code)) {
      return false;
    }

    const int64_t rem = deadline.remaining_time();

    if VUNLIKELY (rem <= 0) {
      launcher_set_error(error_code, "TIMEOUT");
      launcher_set_error(error_msg, "Timed out querying launcher instance '" + raw_target + "'.");
      return false;
    }

    launcher::StatusReqPacket req;
    req.max_events = options.max_events;
    req.include_dag = options.include_dag || options.perf || options.include_hosts;
    req.processes = options.processes;
    req.perf = options.perf;
    req.include_hosts = options.include_hosts || options.perf;
    req.events_only = options.events_only;
    req.since_seq = options.since_seq;
    req.include_routines = routines != nullptr && req.include_dag;
    req.include_components = components != nullptr && req.include_dag;
    req.identity_only = out == nullptr;
    launcher::StatusRespPacket resp;

    const bool replied = status_cli->invoke(req, resp, std::chrono::milliseconds(rem));

    if VUNLIKELY (!replied || resp.info.name.empty() || resp.instance_id.empty()) {
      if (!replied && deadline.has_expired()) {
        launcher_set_error(error_code, "TIMEOUT");
        launcher_set_error(error_msg, "Timed out querying launcher instance '" + raw_target + "'.");
      } else {
        launcher_set_error(error_msg, "Failed to query launcher instance '" + raw_target + "'.");
      }

      return false;
    }

    if VUNLIKELY (!exp_name.empty() && resp.info.name != exp_name) {
      launcher_set_error(error_code, "INSTANCE_MISMATCH");
      launcher_set_error(
          error_msg, "Launcher instance name mismatch (expected '" + exp_name + "', got '" + resp.info.name + "').");
      return false;
    }

    if VUNLIKELY (!instance_id.empty() && instance_id != resp.instance_id) {
      launcher_set_error(error_code, "INSTANCE_REPLACED");
      launcher_set_error(error_msg, "Target launcher instance changed. Reconnect before sending control requests.");
      return false;
    }

    if VUNLIKELY (exp_pid > 0 && resp.info.pid != exp_pid) {
      launcher_set_error(error_code, "PID_MISMATCH");
      launcher_set_error(error_msg, "Launcher instance PID mismatch (expected " + std::to_string(exp_pid) + ", got " +
                                        std::to_string(resp.info.pid) + ").");
      return false;
    }

    if (instance_id.empty()) {
      auto target_lock = lock_until(target_mtx, deadline, error_msg, error_code);

      if VUNLIKELY (!target_lock) {
        return false;
      }

      instance_id = std::move(resp.instance_id);
      proxy_use_iox = resp.info.proxy_use_iox;
      target_lock.unlock();
      (void)watch_roudi(status_cli);

      if (probe != nullptr && tr_opts.native_mode && !resp.info.hostname.empty() && resp.info.start_time != 0U &&
          resp.info.start_time != Utils::kUnknownProcessStartTime && resp.info.hostname == Utils::get_host_name() &&
          Utils::get_process_start_time(resp.info.pid) == resp.info.start_time) {
        probe->local_pid = resp.info.pid;
        probe->start_time = resp.info.start_time;
      }
    }

    if (probe != nullptr) {
      probe->stopping = resp.info.phase == "stopping";
    }

    if (out != nullptr) {
      *out = std::move(resp.info);
    }

    if (routines) {
      *routines = std::move(resp.routines);
    }

    if (components) {
      *components = std::move(resp.components);
    }

    return true;
  }

  bool control_internal(Launcher::ControlOp op, std::string_view unit_or_group, Launcher::ControlResult& out,
                        const DeadlineTimer& deadline, InstanceProbe* probe = nullptr, bool dry_run = false) {
    out = Launcher::ControlResult{};

    const bool stop = op == Launcher::ControlOp::kStopInstance;

    if VUNLIKELY (dry_run && stop) {
      out.code = "UNSUPPORTED_OP";
      out.message = "Preview is only available for unit and group operations.";
      return false;
    }

    if (stop) {
      unit_or_group = {};
    }

    if VUNLIKELY (unit_or_group.size() > launcher::kMaxNameSize) {
      out.code = "INVALID_ARGUMENT";
      out.message =
          "Unit or group name exceeds maximum length of " + std::to_string(launcher::kMaxNameSize) + " bytes.";
      return false;
    }

    auto lock = lock_until(stop ? stop_mtx : control_mtx, deadline, &out.message, &out.code);
    auto& cli = stop ? stop_cli : control_cli;
    const auto make_url = stop ? launcher::make_stop_url : launcher::make_control_url;
    std::string exp_name;
    int32_t exp_pid = 0;

    if VUNLIKELY (!lock ||
                  !ensure_rpc_client(cli, make_url, deadline, true, exp_name, exp_pid, &out.message, &out.code)) {
      if (out.code.empty()) {
        out.code = init_error.empty() ? "INSTANCE_NOT_FOUND" : "INVALID_ARGUMENT";
      }

      return false;
    }

    launcher::ControlReqPacket req;

    {
      auto target_lock = lock_until(target_mtx, deadline, &out.message, &out.code);

      if VUNLIKELY (!target_lock) {
        return false;
      }

      req.instance_id = instance_id;
    }

    if (req.instance_id.empty()) {
      if (!query_internal(nullptr, deadline, {}, &out.message, &out.code, probe)) {
        if (out.code.empty()) {
          out.code = "INSTANCE_NOT_FOUND";
        }

        return false;
      }

      req.instance_id = instance_id;
    }

    if (stop && probe != nullptr && proxy_use_iox) {
      const auto uses_shm = [](const auto& node) { return node.get_transport_type() == TransportType::kShm; };
      probe->shm_status = status_cli->visit(uses_shm);
      probe->shm_stop = cli->visit(uses_shm);

      if (probe->on_shm != nullptr) {
        const bool shm_announce =
            target_pid > 0 &&
            Url::inspect_transport(launcher::make_announce_url(tr_opts), tr_opts.scheme).scheme == "shm";

        if (probe->shm_status || probe->shm_stop || shm_announce) {
          probe->on_shm();
        }
      }
    }

    if VUNLIKELY (!watch_roudi(cli)) {
      out.code = "INSTANCE_NOT_FOUND";
      out.message = "Launcher instance '" + raw_target + "' disconnected before control request.";
      return false;
    }

    const int64_t rem = deadline.remaining_time();

    if VUNLIKELY (rem <= 0) {
      out.code = "TIMEOUT";
      out.message = "Timed out before dispatching control request to '" + raw_target + "'.";
      return false;
    }

    req.request_id = Uuid::random_hex(12);
    req.op = static_cast<uint8_t>(op);

    if (dry_run) {
      req.op |= launcher::kPreviewControl;
    }

    req.target = unit_or_group;
    req.timeout_ms = static_cast<uint32_t>(probe ? std::min<int64_t>(rem - rem / 3, kStopProbeTimeoutMs) : rem);
    req.local_deadline_ms = deadline.deadline();
    req.expected_pid = exp_pid;
    req.target_name = std::move(exp_name);

    launcher::ControlRespPacket resp;
    const DeadlineTimer reply_deadline(req.timeout_ms);

    if VUNLIKELY (!cli->invoke(req, resp, std::chrono::milliseconds(req.timeout_ms))) {
      out.request_id = std::move(req.request_id);

      if (reply_deadline.has_expired()) {
        out.code = "TIMEOUT";
        out.message = "Timed out after " + std::to_string(req.timeout_ms) + "ms waiting for control reply from '" +
                      raw_target + "' (request_id=" + out.request_id + ").";
      } else {
        out.code = "RPC_FAILED";
        out.message = "Control RPC failed for '" + raw_target + "' (request_id=" + out.request_id + ").";
      }

      if (!dry_run) {
        out.hint = "Check final outcome with: vlink-launcher events " + raw_target +
                   " (look for [req=" + out.request_id + "])";
      }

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

  [[nodiscard]] bool has_resolved_target() {
    std::lock_guard lock(target_mtx);
    return !resolved_name.empty();
  }

  [[nodiscard]] bool is_status_connected() {
    std::lock_guard lock(status_mtx);
    return status_cli != nullptr && status_cli->is_connected();
  }

  [[nodiscard]] bool is_stop_connected() {
    std::lock_guard lock(stop_mtx);
    return stop_cli != nullptr && stop_cli->is_connected();
  }
};

bool Launcher::Impl::start_remote_groups(std::string* error_msg) {
  const DeadlineTimer deadline(config.start_timeout_ms);
  std::atomic<bool> preflight_failed{false};
  const auto cancelled = [this, &preflight_failed]() {
    return stop_requested() || preflight_failed.load(std::memory_order_acquire);
  };
  const auto start = [&cancelled, &deadline](LauncherClient& client, const std::string& group,
                                             bool preview) -> std::string {
    const auto remaining = [&deadline]() { return static_cast<uint32_t>(deadline.remaining_time()); };
    const auto query = [&cancelled, &client, &group, &deadline, &remaining, preview]() -> std::string {
      InstanceInfo info;
      std::string error;

      while (true) {
        if (cancelled() || deadline.has_expired()) {
          return error.empty() ? "Startup cancelled or timed out." : error;
        }

        std::string code;
        const DeadlineTimer slice(std::min(remaining(), 1200U));

        if (client.impl_->query_internal(&info, slice, {}, &error, &code)) {
          if (preview && info.phase == "starting") {
            error = "Controller is still starting.";
          } else {
            if (!info.running || info.phase != "running") {
              return "Controller is not running.";
            }

            bool found = false;
            bool pending = false;

            for (const auto& unit : info.units) {
              if (unit.group != group) {
                continue;
              }

              found = true;

              if (preview || unit.ready ||
                  (!unit.required && unit.state == Launcher::UnitState::kStopped && unit.exit_code == 0 &&
                   !unit.manually_stopped && unit.next_restart_ms < 0)) {
                continue;
              }

              if (unit.state == Launcher::UnitState::kStarting || unit.next_restart_ms >= 0) {
                if (!pending) {
                  error = "Unit '" + unit.name + "' is not ready.";
                  pending = true;
                }

                continue;
              }

              return "Unit '" + unit.name + "' is not ready.";
            }

            if (!found) {
              return "No selected units in this group.";
            }

            if (!pending) {
              return {};
            }
          }
        } else if (!client.impl_->init_error.empty() || (!code.empty() && code != "TIMEOUT")) {
          return error;
        }

        wait_for_next_poll(deadline);
      }
    };

    if (preview) {
      auto error = query();

      if (!error.empty()) {
        return error;
      }
    }

    if (cancelled() || deadline.has_expired()) {
      return "Startup cancelled or timed out.";
    }

    ControlResult result;

    if (!client.control(ControlOp::kStartGroup, group, result, remaining(), nullptr, preview)) {
      if (!result.hint.empty()) {
        result.message += " " + result.hint;
      }

      return result.message.empty() ? result.code : result.message;
    }

    return preview ? std::string{} : query();
  };

  struct Target final {
    Target(const std::string& instance, const std::string& group, const TransportConfig& transport)
        : name(instance + "/" + group), group_name(group), client(instance, transport) {}

    std::string name;
    const std::string& group_name;
    LauncherClient client;
    std::future<std::string> result;
  };

  std::deque<Target> targets;

  for (const auto& [instance, group] : config.start_groups) {
    targets.emplace_back(instance, group, config.transport);
  }

  try {
    ThreadPool pool(std::min<size_t>(targets.size(), 4U));

    for (const bool preview : {true, false}) {
      for (auto& target : targets) {
        target.result = pool.invoke_task([&start, &target, &preflight_failed, preview]() {
          auto error = start(target.client, target.group_name, preview);

          if (preview && !error.empty() && preflight_failed.exchange(true, std::memory_order_acq_rel)) {
            return std::string{};
          }

          return error;
        });
      }

      std::vector<std::string> failures;

      for (auto& target : targets) {
        while (target.result.wait_for(std::chrono::milliseconds(kPollIntervalMs)) != std::future_status::ready) {
          if (!cancelled()) {
            continue;
          }

          for (auto& pending : targets) {
            if (!pending.result.valid() ||
                pending.result.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
              continue;
            }

            auto& client = *pending.client.impl_;
            std::lock_guard lock(client.target_mtx);
            const auto interrupt = [](auto& node) { node.interrupt(); };

            if (client.status_cli) {
              client.status_cli->visit(interrupt);
            }

            if (client.control_cli) {
              client.control_cli->visit(interrupt);
            }
          }
        }

        const auto error = target.result.get();

        if (!error.empty()) {
          failures.push_back(target.name + ": " + error);
        } else if (!preview) {
          std::lock_guard lock(mtx);
          record_event_locked({}, {}, "remote_group_ready", target.name);
        }
      }

      if (stop_requested()) {
        launcher_set_error(error_msg, preview ? "Remote group preflight cancelled."
                                              : "Remote group startup cancelled. Check remote group status.");
        return false;
      }

      if (!failures.empty()) {
        launcher_set_error(error_msg,
                           std::string(preview ? "Remote group preflight failed: " : "Remote group startup failed: ") +
                               launcher_join_strings(failures, "; "));
        return false;
      }
    }
  } catch (const std::exception& ex) {
    launcher_set_error(error_msg, "Remote group startup failed: " + std::string(ex.what()));
    return false;
  }

  return true;
}

std::vector<Launcher::InstanceInfo> launcher_list_instances(const Launcher::TransportConfig& transport,
                                                            std::optional<uint32_t> discover_ms,
                                                            std::string* error_msg) {
  if (error_msg != nullptr) {
    error_msg->clear();
  }

  auto opts = launcher::to_raw_transport_opts(transport);

  if VUNLIKELY (!launcher::validate_transport_opts(opts, {}, error_msg)) {
    return {};
  }

  try {
    return list_instances_with_opts(opts, discover_ms, error_msg);
  } catch (const Exception::RuntimeError& ex) {
    launcher_set_error(error_msg, ex.what());
    return {};
  }
}

void launcher_watch_roudi(LauncherClient& client, std::atomic<bool>& stop) { client.impl_->watch_stop = &stop; }

// Launcher
std::vector<Launcher::InstanceInfo> Launcher::list_instances(const TransportConfig& transport, uint32_t discover_ms,
                                                             std::string* error_msg) {
  return launcher_list_instances(transport, discover_ms, error_msg);
}

bool Launcher::query_instance(std::string_view target, InstanceInfo& out, std::string* error_msg,
                              const TransportConfig& transport) {
  LauncherClient client(target, transport);
  return client.query(out, launcher_query_timeout_ms(target), error_msg);
}

bool Launcher::stop_instance(std::string_view target, uint32_t timeout_ms, std::string* error_msg,
                             const TransportConfig& transport) {
  return launcher_stop_instance(target, timeout_ms, error_msg, transport, nullptr);
}

bool launcher_stop_instance(std::string_view target, uint32_t timeout_ms, std::string* error_msg,
                            const Launcher::TransportConfig& transport, void (*on_shm)()) {
  DeadlineTimer total_deadline(static_cast<int64_t>(timeout_ms));
  LauncherClient client(target, transport);
  Launcher::ControlResult ctl_res;
  LauncherClient::Impl::InstanceProbe probe;
  probe.on_shm = on_shm;

  const bool sent =
      client.impl_->control_internal(Launcher::ControlOp::kStopInstance, "", ctl_res, total_deadline, &probe);

  if VUNLIKELY (!sent && (ctl_res.request_id.empty() || (ctl_res.code != "TIMEOUT" && ctl_res.code != "RPC_FAILED" &&
                                                         ctl_res.code != "INSTANCE_MISMATCH"))) {
    launcher_set_error(error_msg, ctl_res.message);
    return false;
  }

  const bool shm_status = probe.shm_status && ctl_res.code != "INSTANCE_MISMATCH";
  const bool shm_stop = probe.shm_stop && ctl_res.code != "INSTANCE_MISMATCH";

  while (true) {
    if (shm_status && !client.impl_->is_status_connected()) {
      return true;
    }

    if (shm_stop && !shm_status && client.impl_->stop_cli && !client.impl_->is_stop_connected()) {
      client.impl_->stop_cli.reset();
    }

    const int64_t rem = total_deadline.remaining_time();
    const auto probe_ms = shm_status || (shm_stop && client.impl_->stop_cli) ? kPollIntervalMs : kStopProbeTimeoutMs;
    const DeadlineTimer probe_deadline(std::min(rem, probe_ms));

    std::string code;

    if (rem <= 0 || !client.impl_->query_internal(nullptr, probe_deadline, {}, nullptr, &code, &probe)) {
      if (code == "INSTANCE_REPLACED" || probe.exited()) {
        return true;
      }

      if (!client.impl_->is_status_connected() && (shm_status || !client.impl_->is_stop_connected())) {
        if (ctl_res.ok || probe.stopping || shm_status || shm_stop) {
          return true;
        }

        if (probe.local_pid == 0) {
          break;
        }
      }
    } else if (ctl_res.code == "INSTANCE_MISMATCH" || (ctl_res.code == "RPC_FAILED" && !probe.stopping)) {
      launcher_set_error(error_msg, ctl_res.message);
      return false;
    }

    if (rem <= 0 || (!probe.stopping && probe.local_pid == 0 && ctl_res.code == "RPC_FAILED")) {
      break;
    }

    if (!probe_deadline.has_expired()) {
      wait_for_next_poll(total_deadline);
    }
  }

  if (!ctl_res.ok && !probe.stopping) {
    launcher_set_error(error_msg, ctl_res.message);
    return false;
  }

  launcher_set_error(error_msg, "Timed out waiting for '" + std::string(target) + "' to exit.");
  return false;
}

bool Launcher::control_instance(std::string_view target, ControlOp op, std::string_view unit_or_group,
                                ControlResult& out, uint32_t timeout_ms, std::string* error_msg,
                                const TransportConfig& transport, bool dry_run) {
  LauncherClient client(target, transport);
  return client.control(op, unit_or_group, out, timeout_ms, error_msg, dry_run);
}

Launcher::ReadyResult Launcher::wait_instance_ready(std::string_view target, std::string_view unit_filter,
                                                    uint32_t timeout_ms, const TransportConfig& transport,
                                                    std::string_view group_filter, uint32_t stable_ms) {
  if VUNLIKELY (!unit_filter.empty() && !group_filter.empty()) {
    return {false, false, "Cannot combine --unit and --group."};
  }

  DeadlineTimer deadline(static_cast<int64_t>(timeout_ms));
  ElapsedTimer elapsed;
  elapsed.start();
  LauncherClient client(target, transport);

  if VUNLIKELY (!client.impl_->init_error.empty()) {
    return {false, false, std::move(client.impl_->init_error)};
  }

  const int32_t target_pid = client.impl_->target_pid;
  LauncherClient::Impl::InstanceProbe probe;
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
      return {false, true, std::move(msg)};
    }

    InstanceInfo info;
    std::string qerr;
    int64_t slice_cap = 600;

    if (!client.impl_->has_resolved_target()) {
      slice_cap = target_pid > 0 ? 3600 : 1200;
    }

    const DeadlineTimer query_deadline(std::min<int64_t>(rem, slice_cap));

    std::string code;

    if (!client.impl_->query_internal(&info, query_deadline, {}, &qerr, &code, &probe)) {
      if VUNLIKELY (!code.empty() && code != "TIMEOUT") {
        return {false, false, std::move(qerr)};
      }

      if (probe.exited()) {
        return {false, false, "Launcher instance '" + std::string(target) + "' exited before ready."};
      }

      if (!qerr.empty()) {
        last_detail = std::move(qerr);
      }

      wait_for_next_poll(deadline);
      continue;
    }

    if VUNLIKELY (probe.stopping || (!info.running && info.phase != "starting")) {
      return {false, false, "Launcher instance '" + info.name + "' is stopping or failed during startup."};
    }

    if (info.phase == "starting" && info.units.empty()) {
      last_detail = "instance initializing";
      wait_for_next_poll(deadline);
      continue;
    }

    auto first = info.units.cbegin();
    auto last = info.units.cend();

    if (!unit_filter.empty()) {
      first = std::find_if(first, last, [unit_filter](const UnitStatus& st) { return st.name == unit_filter; });

      if VUNLIKELY (first == last) {
        return {false, false, "Unknown unit '" + std::string(unit_filter) + "' in instance '" + info.name + "'."};
      }

      last = first + 1;
    }

    size_t matched = 0U;
    uint64_t min_age_ms = stable_ms;
    bool any_without_handshake = false;
    last_detail.clear();

    for (auto st = first; st != last; ++st) {
      if (!group_filter.empty() && st->group != group_filter) {
        continue;
      }

      ++matched;
      min_age_ms = std::min(min_age_ms, st->ready_age_ms);

      if (st->state == UnitState::kFailed && st->next_restart_ms < 0) {
        std::string msg = "Unit '" + st->name + "' entered terminal state 'failed'";

        if (!st->last_error.empty()) {
          msg += ": " + st->last_error;
        }

        return {false, false, std::move(msg)};
      }

      if (st->state != UnitState::kRunning || !st->ready) {
        if (!last_detail.empty()) {
          last_detail += ", ";
        }

        last_detail += st->name;
        last_detail += '=';
        last_detail += launcher_to_string(st->state);

        if (st->state == UnitState::kStopped && st->manually_stopped) {
          last_detail += " (manually stopped)";
        } else if (!st->status_text.empty()) {
          last_detail += " (";
          last_detail += st->status_text;
          last_detail += ')';
        }
      } else if (!st->is_module && !st->notify_ready) {
        any_without_handshake = true;
      }
    }

    if (!group_filter.empty() && matched == 0U) {
      return {false, false, "No active units in group '" + std::string(group_filter) + "'."};
    }

    if (last_detail.empty()) {
      if (unit_filter.empty() && group_filter.empty() && info.phase != "running") {
        last_detail = "instance finalizing startup";
      } else if (min_age_ms < stable_ms) {
        last_detail = "ready for " + std::to_string(min_age_ms) + "/" + std::to_string(stable_ms) + "ms";
      }
    }

    if (!last_detail.empty()) {
      wait_for_next_poll(deadline);
      continue;
    }

    std::string note;

    if (!group_filter.empty()) {
      note = "All " + std::to_string(matched) + " units in group '" + std::string(group_filter) + "' are ready";
    } else if (info.units.empty()) {
      note = "Launcher instance '" + info.name + "' is running";
    } else if (unit_filter.empty()) {
      note = "All " + std::to_string(info.units.size()) + " units in '" + info.name + "' are ready";
    } else {
      note = "Unit '" + first->name + "' is ready";

      if (first->pid > 0) {
        note += " (pid=" + std::to_string(first->pid) + ")";
      }
    }

    note += " (elapsed " + std::to_string(elapsed.get()) + "ms)";

    if (any_without_handshake) {
      note += "; note: raw [[process]] without notify_ready=true confirms process started only";
    }

    return {true, false, std::move(note)};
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
  auto opts = launcher::to_raw_transport_opts(transport);

  if (launcher::validate_transport_opts(opts, numeric ? std::string_view{} : target, &impl_->init_error)) {
    impl_->tr_opts = std::move(opts);
    impl_->raw_target = target;
  }
}

LauncherClient::~LauncherClient() = default;

bool LauncherClient::query(Launcher::InstanceInfo& out, uint32_t timeout_ms, std::string* error_msg) {
  return query(out, kLauncherMaxLifecycleEvents, true, timeout_ms, error_msg);
}

bool LauncherClient::query(Launcher::InstanceInfo& out, const QueryOptions& options, uint32_t timeout_ms,
                           std::string* error_msg) {
  if (!impl_->query_internal(&out, DeadlineTimer(timeout_ms), options, error_msg)) {
    return false;
  }

  launcher_link_host_members(out.units);
  return true;
}

bool LauncherClient::query(Launcher::StatusSnapshot& out, const QueryOptions& options, uint32_t timeout_ms,
                           std::string* error_msg) {
  const DeadlineTimer deadline(timeout_ms);

  if (!impl_->query_internal(&out.info, deadline, options, error_msg, nullptr, nullptr, &out.routines)) {
    return false;
  }

  launcher_link_host_members(out.info.units);
  return true;
}

bool LauncherClient::query(Launcher::StatusSnapshot& out, std::vector<Launcher::ComponentDiag>& components,
                           const QueryOptions& options, uint32_t timeout_ms, std::string* error_msg) {
  const DeadlineTimer deadline(timeout_ms);

  if (!impl_->query_internal(&out.info, deadline, options, error_msg, nullptr, nullptr, &out.routines, &components)) {
    return false;
  }

  launcher_link_host_members(out.info.units);
  return true;
}

bool LauncherClient::query(Launcher::InstanceInfo& out, uint32_t max_events, bool include_dag, uint32_t timeout_ms,
                           std::string* error_msg) {
  return query(out, QueryOptions{max_events, include_dag}, timeout_ms, error_msg);
}

bool LauncherClient::control(Launcher::ControlOp op, std::string_view unit_or_group, Launcher::ControlResult& out,
                             uint32_t timeout_ms, std::string* error_msg, bool dry_run) {
  DeadlineTimer deadline(static_cast<int64_t>(timeout_ms));

  if (!impl_->control_internal(op, unit_or_group, out, deadline, nullptr, dry_run)) {
    launcher_set_error(error_msg, out.message);
    return false;
  }

  return true;
}

}  // namespace vlink
