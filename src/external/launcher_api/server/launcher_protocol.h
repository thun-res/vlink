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

#pragma once

#include <vlink/external/launcher/launcher.h>
//
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "../launcher_channel.h"

namespace vlink {

static_assert(sizeof(Launcher::UnitMode) == 1, "wire format: Launcher::UnitMode must remain 1 byte");
static_assert(sizeof(Launcher::UnitState) == 1, "wire format: Launcher::UnitState must remain 1 byte");
static_assert(sizeof(Launcher::ControlOp) == 1, "wire format: Launcher::ControlOp must remain 1 byte");
static_assert(sizeof(LauncherScheduler::Mode) == 1, "wire format: LauncherScheduler::Mode must remain 1 byte");
static_assert(sizeof(LauncherScheduler::QueueType) == 1,
              "wire format: LauncherScheduler::QueueType must remain 1 byte");
static_assert(sizeof(LauncherScheduler::QueueStrategy) == 1,
              "wire format: LauncherScheduler::QueueStrategy must remain 1 byte");
static_assert(sizeof(LauncherScheduler::OsPolicy) == 1, "wire format: LauncherScheduler::OsPolicy must remain 1 byte");

namespace launcher {

[[maybe_unused]] static constexpr uint8_t kPreviewControl = 0x80U;
[[maybe_unused]] static constexpr size_t kMaxEventListSize = 256U;
[[maybe_unused]] static constexpr size_t kMaxCpuListSize = 65536U;
[[maybe_unused]] static constexpr size_t kMaxAffectedListSize = 1024U;

}  // namespace launcher

template <typename SerializerT>
inline void serialize(SerializerT& s, Launcher::UnitStatus& u) {
  s(launcher::bounded(s, u.name, launcher::kMaxNameSize), launcher::bounded(s, u.group, launcher::kMaxNameSize),
    u.is_module, u.required, u.ready, u.notify_ready, u.manually_stopped, u.mode, u.state, u.pid, u.exit_code,
    u.restart_count, u.max_restarts, u.watchdog_ms, u.heartbeat_age_ms, u.next_restart_ms, u.ready_age_ms,
    launcher::bounded(s, u.host_key, launcher::kMaxTextSize),
    launcher::bounded(s, u.status_text, launcher::kMaxTextSize),
    launcher::bounded(s, u.last_error, launcher::kMaxDetailSize),
    launcher::bounded(s, u.limit_status, launcher::kMaxNameSize),
    launcher::bounded(s, u.cgroup_path, launcher::kMaxPathSize));
}

template <typename SerializerT>
inline void serialize(SerializerT& s, Launcher::LifecycleEvent& e) {
  s(e.seq, e.timestamp_ns, launcher::bounded(s, e.unit, launcher::kMaxNameSize),
    launcher::bounded(s, e.group, launcher::kMaxNameSize), launcher::bounded(s, e.event, launcher::kMaxShortSize),
    launcher::bounded(s, e.detail, launcher::kMaxDetailSize));
}

template <typename SerializerT>
inline void serialize(SerializerT& s, Launcher::RoutineDiag& d) {
  auto& st = d.stats;
  s(d.scheduler_index, launcher::bounded(s, st.unit, launcher::kMaxNameSize),
    launcher::bounded(s, st.name, launcher::kMaxNameSize), launcher::bounded(s, st.state, launcher::kMaxShortSize),
    st.priority, st.worker, st.resumes, st.last_wait_us, st.max_wait_us, st.last_run_us, st.max_run_us, st.migrations);
}

template <typename SerializerT>
inline void serialize(SerializerT& s, Launcher::ComponentDiag& d) {
  s(d.unit_index, d.processed, d.dropped);
}

template <typename SerializerT>
inline void serialize(SerializerT& s, Launcher::SchedulerDiag& d) {
  auto& cfg = d.config;
  auto& st = d.stats;
  s(launcher::bounded(s, cfg.name, launcher::kMaxNameSize), cfg.mode, cfg.queue, cfg.strategy, cfg.threads,
    cfg.os_policy, cfg.os_priority, launcher::bounded(s, cfg.cpus, launcher::kMaxCpuListSize), cfg.pin_workers,
    cfg.tick_ms, cfg.wheel_slots, cfg.wheel_tick_ms);
  s(st.running, st.policy_applied, st.affinity_applied, st.dispatcher_busy, st.stepping, st.queued, st.worker_pending,
    st.steps, st.last_step_us, st.max_step_us, st.current_step_us, st.overruns);
  s(launcher::bounded(s, d.unit_indices, launcher::kMaxUnitListSize));
}

template <typename SerializerT>
inline void serialize(SerializerT& s, Launcher::DagTaskDiag& d) {
  s(d.scheduler_index, d.budget_ms, launcher::bounded(s, d.name, launcher::kMaxNameSize), d.runs, d.failures, d.last_us,
    d.max_us, d.enabled, d.sample_count);

  if (d.sample_count > 0U) {
    s(d.p50_us, d.p95_us, d.p99_us, d.rate_hz);
  }
}

template <typename SerializerT>
inline void serialize(SerializerT& s, Launcher::ProcessDiag& d) {
  s(d.pid, d.cpu_percent, d.rss_bytes, d.threads, d.uptime_ms, d.memory_limit_bytes, d.cpu_quota_pct);
}

template <typename SerializerT>
inline void serialize(SerializerT& s, Launcher::ControlResult& r) {
  s(r.ok, launcher::bounded(s, r.request_id, launcher::kMaxShortSize),
    launcher::bounded(s, r.code, launcher::kMaxShortSize), launcher::bounded(s, r.message, launcher::kMaxDetailSize));
  bitsery_codec::serialize_str_list(s, r.affected_units, launcher::kMaxAffectedListSize, launcher::kMaxNameSize);
  s(launcher::bounded(s, r.hint, launcher::kMaxTextSize), r.dry_run);
  bitsery_codec::serialize_str_list(s, r.stop_order, launcher::kMaxAffectedListSize, launcher::kMaxNameSize);
  bitsery_codec::serialize_str_list(s, r.start_order, launcher::kMaxAffectedListSize, launcher::kMaxNameSize);
}

template <typename SerializerT>
inline void serialize(SerializerT& s, Launcher::InstanceInfo& info) {
  s(launcher::bounded(s, info.name, launcher::kMaxNameSize),
    launcher::bounded(s, info.hostname, launcher::kMaxNameSize), info.pid, info.start_time, info.uptime_ms,
    launcher::bounded(s, info.config_path, launcher::kMaxPathSize), info.running, info.proxy_enabled,
    info.proxy_use_iox, info.unit_count, info.running_count, info.failed_count,
    launcher::bounded(s, info.phase, launcher::kMaxShortSize),
    launcher::bounded(s, info.units, launcher::kMaxUnitListSize),
    launcher::bounded(s, info.events, launcher::kMaxEventListSize),
    launcher::bounded(s, info.dag_tasks, launcher::kMaxUnitListSize),
    launcher::bounded(s, info.schedulers, launcher::kMaxUnitListSize), info.oldest_event_seq, info.pending_hosts,
    launcher::bounded(s, info.processes, launcher::kMaxUnitListSize + 1U));
}

namespace launcher {

struct InstanceAnnouncePacket final {
  std::string name;
  std::string hostname;
  int32_t pid{0};
  uint64_t start_time{0U};
  uint64_t uptime_ms{0U};
  std::string config_path;
  std::string phase;
  bool running{false};
  bool proxy_enabled{false};
  bool proxy_use_iox{false};
  uint32_t unit_count{0U};
  uint32_t running_count{0U};
  uint32_t failed_count{0U};

  template <typename SerializerT>
  void serialize(SerializerT& s) {
    s.ext(*this, bitsery::ext::Growable{}, [](SerializerT& sub, InstanceAnnouncePacket& obj) {
      sub(bounded(sub, obj.name, kMaxNameSize), bounded(sub, obj.hostname, kMaxNameSize), obj.pid, obj.start_time,
          obj.uptime_ms, bounded(sub, obj.config_path, kMaxPathSize), bounded(sub, obj.phase, kMaxShortSize),
          obj.running, obj.proxy_enabled, obj.proxy_use_iox, obj.unit_count, obj.running_count, obj.failed_count);
    });
  }

  bool operator>>(Bytes& des) const noexcept { return encode_to_bytes(*this, des, 256U); }
  bool operator<<(const Bytes& src) noexcept { return decode_from_bytes(src, *this); }
};

struct StatusReqPacket final {
  uint32_t max_events{64U};
  bool include_dag{true};
  bool identity_only{false};
  bool processes{false};
  bool perf{false};
  bool include_hosts{false};
  bool events_only{false};
  uint64_t since_seq{0U};
  bool include_routines{false};
  bool include_components{false};

  template <typename SerializerT>
  void serialize(SerializerT& s) {
    s.ext(*this, bitsery::ext::Growable{}, [](SerializerT& sub, StatusReqPacket& obj) {
      sub(obj.max_events, obj.include_dag, obj.identity_only, obj.processes, obj.perf, obj.include_hosts,
          obj.events_only, obj.since_seq, obj.include_routines, obj.include_components);
    });
  }

  bool operator>>(Bytes& des) const noexcept { return encode_to_bytes(*this, des, 64U); }
  bool operator<<(const Bytes& src) noexcept { return decode_from_bytes(src, *this); }
};

struct StatusRespPacket final {
  Launcher::InstanceInfo info;
  std::string instance_id;
  std::vector<Launcher::RoutineDiag> routines;
  bool routines_sampled{false};
  std::vector<Launcher::ComponentDiag> components;

  template <typename SerializerT>
  void serialize(SerializerT& s) {
    s.ext(*this, bitsery::ext::Growable{}, [](SerializerT& sub, StatusRespPacket& obj) {
      sub(obj.info, bounded(sub, obj.instance_id, kMaxShortSize), bounded(sub, obj.routines, kMaxUnitListSize),
          obj.routines_sampled, bounded(sub, obj.components, kMaxUnitListSize));
    });
  }

  bool operator>>(Bytes& des) const noexcept {
    const size_t est = 256U + (info.units.size() * 256U) + (info.events.size() * 128U) + (info.dag_tasks.size() * 96U) +
                       (info.schedulers.size() * 128U) + (info.processes.size() * 48U) + routines.size() * 128U +
                       components.size() * 20U;
    return encode_to_bytes(*this, des, est);
  }
  bool operator<<(const Bytes& src) noexcept {
    if VUNLIKELY (!decode_from_bytes(src, *this)) {
      return false;
    }

    for (auto& task : info.dag_tasks) {
      if VUNLIKELY (task.scheduler_index >= info.schedulers.size() || !std::isfinite(task.rate_hz) ||
                    task.rate_hz < 0.0) {
        *this = {};
        return false;
      }

      task.scheduler = info.schedulers[task.scheduler_index].config.name;
    }

    for (const auto& process : info.processes) {
      if VUNLIKELY (process.pid <= 0 || !std::isfinite(process.cpu_percent)) {
        *this = {};
        return false;
      }
    }

    for (const auto& unit : info.units) {
      if VUNLIKELY (unit.mode > Launcher::UnitMode::kProcess || unit.state > Launcher::UnitState::kStandby) {
        *this = {};
        return false;
      }
    }

    for (const auto& diag : info.schedulers) {
      if VUNLIKELY (!launcher_valid_scheduler_enums(diag.config) ||
                    std::any_of(diag.unit_indices.begin(), diag.unit_indices.end(),
                                [this](uint32_t index) { return index >= info.units.size(); })) {
        *this = {};
        return false;
      }
    }

    for (const auto& routine : routines) {
      if VUNLIKELY (routine.scheduler_index >= info.schedulers.size()) {
        *this = {};
        return false;
      }

      const auto& diag = info.schedulers[routine.scheduler_index];
      const auto& st = routine.stats;
      const auto owns = [this, &st](uint32_t i) { return info.units[i].name == st.unit; };

      if VUNLIKELY (!launcher_valid_routine_worker(diag.config, st.worker) ||
                    (!st.unit.empty() && std::none_of(diag.unit_indices.begin(), diag.unit_indices.end(), owns))) {
        *this = {};
        return false;
      }
    }

    for (const auto& component : components) {
      if VUNLIKELY (component.unit_index >= info.units.size() || !info.units[component.unit_index].is_module) {
        *this = {};
        return false;
      }
    }

    return true;
  }
};

struct ControlReqPacket final {
  std::string request_id;
  uint8_t op{0U};
  std::string target;
  uint32_t timeout_ms{0U};
  uint64_t local_deadline_ms{0U};
  int32_t expected_pid{0};
  std::string target_name;
  std::string instance_id;

  template <typename SerializerT>
  void serialize(SerializerT& s) {
    s.ext(*this, bitsery::ext::Growable{}, [](SerializerT& sub, ControlReqPacket& obj) {
      sub(bounded(sub, obj.request_id, kMaxShortSize), obj.op, bounded(sub, obj.target, kMaxNameSize), obj.timeout_ms,
          obj.local_deadline_ms, obj.expected_pid, bounded(sub, obj.target_name, kMaxNameSize),
          bounded(sub, obj.instance_id, kMaxShortSize));
    });
  }

  bool operator>>(Bytes& des) const noexcept { return encode_to_bytes(*this, des, 192U); }
  bool operator<<(const Bytes& src) noexcept { return decode_from_bytes(src, *this); }
};

struct ControlRespPacket final {
  Launcher::ControlResult result;

  template <typename SerializerT>
  void serialize(SerializerT& s) {
    s.ext(*this, bitsery::ext::Growable{}, [](SerializerT& sub, ControlRespPacket& obj) { sub(obj.result); });
  }

  bool operator>>(Bytes& des) const noexcept { return encode_to_bytes(*this, des, 256U); }
  bool operator<<(const Bytes& src) noexcept { return decode_from_bytes(src, *this); }
};

}  // namespace launcher

using LauncherNotifySrv = launcher::DualServer<launcher::NotifyReqPacket, launcher::NotifyRespPacket>;

using LauncherAnnouncePub = launcher::DualPublisher<launcher::InstanceAnnouncePacket>;

using LauncherAnnounceSub = launcher::DualSubscriber<launcher::InstanceAnnouncePacket>;

using LauncherStatusSrv = launcher::DualServer<launcher::StatusReqPacket, launcher::StatusRespPacket>;

using LauncherStatusCli = launcher::DualClient<launcher::StatusReqPacket, launcher::StatusRespPacket>;

using LauncherControlSrv = launcher::DualServer<launcher::ControlReqPacket, launcher::ControlRespPacket>;

using LauncherControlCli = launcher::DualClient<launcher::ControlReqPacket, launcher::ControlRespPacket>;

}  // namespace vlink
