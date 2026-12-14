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
#include <vlink/base/helpers.h>
//
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "./launcher_server_impl.h"

namespace vlink {

// Launcher::Impl
bool Launcher::Impl::check_empty_group_locked(std::string_view group, ControlResult* res,
                                              std::string* error_msg) const {
  for (const auto& unit : units) {
    if (unit->group == group) {
      return fail_control(res, error_msg, "EXCLUDED",
                          "All members of group '" + std::string(group) + "' are excluded by the active filter.");
    }
  }

  const auto* spec = find_group_spec(group);

  if (spec == nullptr) {
    return fail_control(res, error_msg, "NOT_FOUND", "Unknown group: " + std::string(group));
  }

  if (!spec->enabled) {
    return fail_control(res, error_msg, "EXCLUDED", "Group '" + std::string(group) + "' is disabled.");
  }

  return true;
}

void Launcher::Impl::fill_control_result(ControlResult* res, bool ok, std::string_view code, std::string message,
                                         std::string hint, std::vector<std::string> affected) {
  if (res != nullptr) {
    res->ok = ok;
    res->code = launcher_truncate_utf8(code, launcher::kMaxShortSize);
    message.resize(launcher_utf8_safe_prefix_len(message, launcher::kMaxDetailSize));
    hint.resize(launcher_utf8_safe_prefix_len(hint, launcher::kMaxTextSize));
    res->message = std::move(message);
    res->hint = std::move(hint);

    for (auto& item : affected) {
      if VUNLIKELY (item.size() > launcher::kMaxNameSize) {
        item.resize(launcher_utf8_safe_prefix_len(item, launcher::kMaxNameSize));
      }
    }

    res->affected_units = std::move(affected);
  }
}

bool Launcher::Impl::fail_control(ControlResult* res, std::string* error_msg, std::string_view code,
                                  std::string message, std::string hint, std::vector<std::string> affected) {
  launcher_set_error(error_msg, hint.empty() ? message : (message + " " + hint));
  fill_control_result(res, false, code, std::move(message), std::move(hint), std::move(affected));
  return false;
}

bool Launcher::Impl::check_start_allowed(ControlResult* res, std::string* error_msg) const {
  if VUNLIKELY (!running.load(std::memory_order_acquire)) {
    return fail_control(res, error_msg, "NOT_RUNNING", "Launcher is not running.");
  }

  if VUNLIKELY (stop_requested()) {
    return fail_control(res, error_msg, "SHUTTING_DOWN", "Launcher is shutting down.");
  }

  return true;
}

bool Launcher::Impl::check_colocated_refusal_locked(const UnitRuntime& unit, std::string_view action,
                                                    ControlResult* res, std::string* error_msg) const {
  if (unit.runner_index == kLauncherInvalidIndex || unit.runner_index >= runners.size()) {
    return false;
  }

  const ProcessRunner& runner = *runners[unit.runner_index];

  if (runner.member_indices.size() <= 1U) {
    return false;
  }

  std::vector<std::string> members;
  members.reserve(runner.member_indices.size());

  for (const size_t midx : runner.member_indices) {
    members.push_back(units[midx]->name);
  }

  const std::string group_hint = unit.group.empty() ? runner.key : unit.group;
  const std::string msg = "Refused to " + std::string(action) + " unit '" + unit.name +
                          "': co-located in shared process host '" + runner.key +
                          "' (members: " + launcher_join_strings(members) + ").";
  const std::string hint = "Use " + std::string(action) + "-group for group '" + group_hint + "'.";
  launcher_set_error(error_msg, msg + " " + hint);
  fill_control_result(res, false, "COLOCATED_UNIT", msg, hint, std::move(members));
  return true;
}

bool Launcher::Impl::check_start_targets_locked(const std::unordered_set<std::string>& starting_set,
                                                std::string_view target, ControlResult* res,
                                                std::string* error_msg) const {
  std::vector<std::string> missing_names;
  std::vector<std::string> missing_display;
  std::unordered_set<std::string> seen;

  for (const auto& uname : starting_set) {
    auto uit = unit_index_by_name.find(uname);

    if (uit == unit_index_by_name.end()) {
      continue;
    }

    const UnitRuntime& unit = *units[uit->second];

    if VUNLIKELY (unit.orphaned) {
      return fail_control(res, error_msg, "ORPHANED",
                          "Unit '" + unit.name + "' is orphaned after a stop timeout and cannot be restarted.");
    }

    for (const auto& dep : unit.hard_deps) {
      if (starting_set.find(dep) != starting_set.end()) {
        continue;
      }

      const auto dit = unit_index_by_name.find(dep);

      if (dit == unit_index_by_name.end()) {
        continue;
      }

      const UnitState state = units[dit->second]->effective_state();

      if (state != UnitState::kRunning && seen.insert(dep).second) {
        missing_names.push_back(dep);
        missing_display.push_back(dep + " (" + std::string(launcher_to_string(state)) + ")");
      }
    }
  }

  if (missing_names.empty()) {
    return true;
  }

  const std::string msg =
      "Refused to start '" + std::string(target) +
      "': required upstream hard dependencies are not running: " + launcher_join_strings(missing_display) + ".";
  const std::string hint = "Start the missing upstream dependencies first.";
  launcher_set_error(error_msg, msg);
  fill_control_result(res, false, "DEPENDENCY_NOT_READY", msg, hint, std::move(missing_names));
  return false;
}

bool Launcher::Impl::check_stop_targets_locked(const std::unordered_set<std::string>& stopping_set,
                                               std::string_view target, ControlResult* res,
                                               std::string* error_msg) const {
  std::vector<std::string> blocking_names;
  std::vector<std::string> blocking_display;

  for (const auto& other : units) {
    if (!other->selected) {
      continue;
    }

    if (stopping_set.find(other->name) != stopping_set.end()) {
      if VUNLIKELY (other->orphaned) {
        return fail_control(res, error_msg, "ORPHANED", "Cannot stop orphaned module '" + other->name + "'.", {},
                            {other->name});
      }

      continue;
    }

    const bool pending_restart =
        (other->runner_index != kLauncherInvalidIndex && other->runner_index < runners.size() &&
         runners[other->runner_index]->pending_restart && !other->manually_stopped);

    if (other->state != UnitState::kRunning && other->state != UnitState::kStarting && !pending_restart) {
      continue;
    }

    for (const auto& dep : other->hard_deps) {
      if (stopping_set.find(dep) != stopping_set.end()) {
        blocking_names.push_back(other->name);
        const std::string state_desc =
            pending_restart ? std::string("backoff") : std::string(launcher_to_string(other->state));
        blocking_display.push_back(other->name + " (" + state_desc + ")");
        break;
      }
    }
  }

  if (blocking_names.empty()) {
    return true;
  }

  const std::string msg =
      "Refused to stop '" + std::string(target) +
      "': active downstream units declare a hard dependency (depends_on): " + launcher_join_strings(blocking_display) +
      ".";
  const std::string hint = "Stop the dependent units first, or stop the full instance.";
  launcher_set_error(error_msg, msg);
  fill_control_result(res, false, "DEPENDENCY_BLOCKED", msg, hint, std::move(blocking_names));
  return false;
}

std::vector<std::string> Launcher::Impl::collect_group_container_targets_locked(std::string_view group,
                                                                                bool reverse) const {
  std::vector<std::string> targets;
  const std::string group_key = std::string(kLauncherGroupPrefix) + std::string(group);
  const size_t total = container_order.size();

  for (size_t idx = 0U; idx < total; ++idx) {
    const std::string_view ckey_view(container_order[reverse ? (total - 1U - idx) : idx]);

    if (ckey_view == group_key) {
      auto rit = runner_index_by_key.find(group_key);

      if (rit != runner_index_by_key.end() && !runners[rit->second]->member_indices.empty()) {
        targets.push_back(units[runners[rit->second]->member_indices.front()]->name);
      }
    } else if (Helpers::has_startwith(ckey_view, kLauncherUnitPrefix)) {
      const std::string_view uname = ckey_view.substr(kLauncherUnitPrefix.size());
      auto uit = unit_index_by_name.find(uname);

      if (uit != unit_index_by_name.end() && units[uit->second]->selected && units[uit->second]->group == group) {
        targets.push_back(units[uit->second]->name);
      }
    }
  }

  return targets;
}

bool Launcher::Impl::start_group_locked(std::string_view group, std::string* error_msg, ControlResult* res) {
  if VUNLIKELY (!check_start_allowed(res, error_msg)) {
    return false;
  }

  if VUNLIKELY (group.empty()) {
    return fail_control(res, error_msg, "INVALID_ARGUMENT", "Group name must not be empty.");
  }

  const bool preview_restart = res != nullptr && res->dry_run && !res->stop_order.empty();
  std::vector<std::string> targets;
  std::vector<std::string> member_names;
  std::unordered_set<std::string> group_member_set;

  {
    std::lock_guard lock(mtx);

    for (const auto& uname : active_unit_order) {
      auto it = unit_index_by_name.find(uname);

      if (it == unit_index_by_name.end()) {
        continue;
      }

      const auto& unit = *units[it->second];

      if (!unit.selected || unit.group != group) {
        continue;
      }

      if VUNLIKELY (!preview_restart && unit.effective_state() == UnitState::kStopping) {
        return fail_control(res, error_msg, "START_FAILED", "Unit '" + unit.name + "' is stopping.");
      }

      member_names.push_back(unit.name);
      group_member_set.insert(unit.name);
    }

    if VUNLIKELY (member_names.empty() && !check_empty_group_locked(group, res, error_msg)) {
      return false;
    }

    if (!check_start_targets_locked(group_member_set, "group:" + std::string(group), res, error_msg)) {
      return false;
    }

    targets = collect_group_container_targets_locked(group, false);

    if (res != nullptr && res->dry_run) {
      std::vector<std::string> affected;

      for (const auto& target : targets) {
        const auto& unit = *units[unit_index_by_name.at(target)];

        if (unit.runner_index != kLauncherInvalidIndex) {
          const auto& runner = *runners[unit.runner_index];
          const auto& members = runner.member_indices;
          const auto ready = std::count_if(members.begin(), members.end(), [this](size_t idx) {
            return units[idx]->effective_state() == UnitState::kRunning;
          });

          if (!preview_restart && static_cast<size_t>(ready) == members.size()) {
            continue;
          }

          if (!preview_restart && runner.process && runner.process->is_running()) {
            res->stop_order.push_back(runner.key);
          }

          for (const size_t idx : members) {
            affected.push_back(units[idx]->name);
          }

          res->start_order.push_back(runner.key);
        } else if (preview_restart || unit.effective_state() != UnitState::kRunning) {
          affected.push_back(target);
          res->start_order.push_back(target);
        }
      }

      fill_control_result(res, true, "OK", "Group start preview.", {}, std::move(affected));
      return true;
    }
  }

  for (const auto& uname : targets) {
    if VUNLIKELY (!start_unit_locked(uname, error_msg, true, true, res)) {
      return false;
    }
  }

  fill_control_result(res, true, "OK", "Started group '" + std::string(group) + "'.", {}, std::move(member_names));
  return true;
}

bool Launcher::Impl::stop_group_locked(std::string_view group, std::string* error_msg, bool skip_dep_check,
                                       ControlResult* res) {
  if VUNLIKELY (!running.load(std::memory_order_acquire)) {
    return fail_control(res, error_msg, "NOT_RUNNING", "Launcher is not running.");
  }

  if VUNLIKELY (group.empty()) {
    return fail_control(res, error_msg, "INVALID_ARGUMENT", "Group name must not be empty.");
  }

  std::vector<std::string> targets;
  std::vector<std::string> member_names;
  std::unordered_set<std::string> group_member_set;

  {
    std::lock_guard lock(mtx);

    for (const auto& unit : units) {
      if (unit->selected && unit->group == group) {
        member_names.push_back(unit->name);

        if (!skip_dep_check) {
          group_member_set.insert(unit->name);
        }
      }
    }

    if VUNLIKELY (member_names.empty() && !check_empty_group_locked(group, res, error_msg)) {
      return false;
    }

    if (!skip_dep_check &&
        !check_stop_targets_locked(group_member_set, "group:" + std::string(group), res, error_msg)) {
      return false;
    }

    targets = collect_group_container_targets_locked(group, true);

    if (res != nullptr && res->dry_run) {
      for (const auto& target : targets) {
        const auto& unit = *units[unit_index_by_name.at(target)];
        res->stop_order.push_back(unit.control_target());
      }

      fill_control_result(res, true, "OK", "Group stop preview.", {}, std::move(member_names));
      return true;
    }
  }

  bool all_ok = true;

  for (const auto& uname : targets) {
    if VUNLIKELY (!stop_unit_locked(uname, all_ok ? error_msg : nullptr, true, true, all_ok ? res : nullptr)) {
      all_ok = false;
    }
  }

  if (all_ok) {
    fill_control_result(res, true, "OK", "Stopped group '" + std::string(group) + "'.", {}, std::move(member_names));
  }

  return all_ok;
}

bool Launcher::Impl::start_unit_locked(std::string_view name, std::string* error_msg, bool allow_colocated,
                                       bool skip_dep_check, ControlResult* res) {
  if VUNLIKELY (!check_start_allowed(res, error_msg)) {
    return false;
  }

  size_t uidx = 0;

  {
    std::lock_guard lock(mtx);
    auto it = unit_index_by_name.find(name);

    if VUNLIKELY (it == unit_index_by_name.end()) {
      return fail_control(res, error_msg, "NOT_FOUND", "Unknown unit: " + std::string(name));
    }

    uidx = it->second;

    if VUNLIKELY (!units[uidx]->selected) {
      return fail_control(res, error_msg, "EXCLUDED",
                          "Unit '" + std::string(name) + "' is disabled or excluded by the active filter.");
    }

    if (!allow_colocated && check_colocated_refusal_locked(*units[uidx], "start", res, error_msg)) {
      return false;
    }

    const UnitState state = units[uidx]->effective_state();

    if VUNLIKELY (state == UnitState::kStopping) {
      return fail_control(res, error_msg, "START_FAILED", "Unit '" + std::string(name) + "' is stopping.");
    }

    bool already_running = (state == UnitState::kRunning);

    if (allow_colocated && units[uidx]->runner_index != kLauncherInvalidIndex) {
      const auto& shared_runner = *runners[units[uidx]->runner_index];

      if (shared_runner.member_indices.size() > 1U) {
        already_running = true;

        for (const size_t midx : shared_runner.member_indices) {
          if (units[midx]->state != UnitState::kRunning) {
            already_running = false;
            break;
          }
        }
      }
    }

    if (already_running) {
      fill_control_result(
          res, true, "OK", "Unit '" + std::string(name) + "' is already running.", {},
          res != nullptr && res->dry_run ? std::vector<std::string>{} : std::vector<std::string>{std::string(name)});
      return true;
    }

    if (!skip_dep_check) {
      std::unordered_set<std::string> starting_set{units[uidx]->name};

      if (!check_start_targets_locked(starting_set, units[uidx]->name, res, error_msg)) {
        return false;
      }
    }
  }

  if (res != nullptr && res->dry_run) {
    res->start_order.push_back(units[uidx]->control_target());
    fill_control_result(res, true, "OK", "Unit start preview.", {}, {std::string(name)});
    return true;
  }

  auto unit_sp = units[uidx];
  UnitRuntime& unit = *unit_sp;

  if (unit.is_module && unit.mode == UnitMode::kPlugin) {
    if (unit.module) {
      release_plugin_unit(unit_sp);
    }

    if (!start_plugin_unit(uidx, error_msg)) {
      fill_control_result(
          res, false, "START_FAILED",
          (error_msg != nullptr && !error_msg->empty()) ? *error_msg : ("Failed to start unit '" + unit.name + "'."));
      return false;
    }

    fill_control_result(res, true, "OK", "Started unit '" + unit.name + "'.", {}, {unit.name});
    return true;
  }

  if (unit.runner_index != kLauncherInvalidIndex) {
    bool needs_graceful_stop = false;

    {
      std::lock_guard lock(mtx);
      const auto& runner = *runners[unit.runner_index];
      needs_graceful_stop = (runner.process && runner.process->is_running());
    }

    if (needs_graceful_stop && !stop_unit_locked(name, error_msg, true, true, res)) {
      return false;
    }

    if (!start_process_runner(unit.runner_index, false, error_msg)) {
      fill_control_result(
          res, false, "START_FAILED",
          (error_msg != nullptr && !error_msg->empty()) ? *error_msg : ("Failed to start unit '" + unit.name + "'."));
      return false;
    }

    std::lock_guard lock(mtx);

    if VUNLIKELY (unit.state == UnitState::kFailed && !runners[unit.runner_index]->pending_restart) {
      const std::string msg =
          unit.last_error.empty() ? ("Unit '" + unit.name + "' exited immediately after launch.") : unit.last_error;
      launcher_set_error(error_msg, msg);
      fill_control_result(res, false, "START_FAILED", msg, {}, {unit.name});
      return false;
    }

    fill_control_result(res, true, "OK", "Started unit '" + unit.name + "'.", {}, {unit.name});
    return true;
  }

  return fail_control(res, error_msg, "INTERNAL_ERROR",
                      "No process runner associated with unit '" + std::string(name) + "'.");
}

bool Launcher::Impl::stop_unit_locked(std::string_view name, std::string* error_msg, bool allow_colocated,
                                      bool skip_dep_check, ControlResult* res, StopReason reason) {
  if VUNLIKELY (!running.load(std::memory_order_acquire)) {
    return fail_control(res, error_msg, "NOT_RUNNING", "Launcher is not running.");
  }

  size_t uidx = 0;

  {
    std::lock_guard lock(mtx);
    auto it = unit_index_by_name.find(name);

    if VUNLIKELY (it == unit_index_by_name.end()) {
      return fail_control(res, error_msg, "NOT_FOUND", "Unknown unit: " + std::string(name));
    }

    uidx = it->second;

    if VUNLIKELY (!units[uidx]->selected) {
      return fail_control(res, error_msg, "EXCLUDED",
                          "Unit '" + std::string(name) + "' is disabled or excluded by the active filter.");
    }

    if VUNLIKELY (!allow_colocated && check_colocated_refusal_locked(*units[uidx], "stop", res, error_msg)) {
      return false;
    }

    if (!skip_dep_check) {
      std::unordered_set<std::string> stopping_set{units[uidx]->name};

      if VUNLIKELY (!check_stop_targets_locked(stopping_set, units[uidx]->name, res, error_msg)) {
        return false;
      }
    }
  }

  if (res != nullptr && res->dry_run) {
    res->stop_order.push_back(units[uidx]->control_target());
    fill_control_result(res, true, "OK", "Unit stop preview.", {}, {std::string(name)});
    return true;
  }

  auto unit_sp = units[uidx];
  UnitRuntime& unit = *unit_sp;
  bool stopped_ok = false;

  if (unit.is_module && unit.mode == UnitMode::kPlugin) {
    stopped_ok = stop_plugin_unit_phase1(uidx, error_msg, reason);

    if (unit.is_dedicated && unit.scheduler) {
      if VLIKELY (!unit.orphaned) {
        unit.scheduler->stop();
      } else {
        unit.scheduler->loop().quit(true);
      }
    }

    if (unit.module) {
      release_plugin_unit(unit_sp);
    }

    if (stopped_ok && reason == StopReason::kManual) {
      std::lock_guard lock(mtx);
      unit.manually_stopped = true;
      record_event_locked(unit.name, unit.group, "manual_stop", "stopped by operator");
    }
  } else if (unit.runner_index != kLauncherInvalidIndex) {
    stopped_ok = stop_process_runner(unit.runner_index, reason, error_msg);
  } else {
    return fail_control(res, error_msg, "INTERNAL_ERROR",
                        "No process runner associated with unit '" + std::string(name) + "'.");
  }

  if (stopped_ok) {
    fill_control_result(res, true, "OK", "Stopped unit '" + unit.name + "'.", {}, {unit.name});
  } else {
    fill_control_result(
        res, false, "STOP_FAILED",
        (error_msg != nullptr && !error_msg->empty()) ? *error_msg : ("Failed to stop unit '" + unit.name + "'."));
  }

  return stopped_ok;
}

bool Launcher::Impl::restart_unit_locked(std::string_view name, std::string* error_msg, ControlResult* res) {
  if VUNLIKELY (!check_start_allowed(res, error_msg)) {
    return false;
  }

  {
    std::lock_guard lock(mtx);
    auto it = unit_index_by_name.find(name);

    if VUNLIKELY (it == unit_index_by_name.end()) {
      return fail_control(res, error_msg, "NOT_FOUND", "Unknown unit: " + std::string(name));
    }

    const UnitRuntime& unit = *units[it->second];

    if VUNLIKELY (!unit.selected) {
      return fail_control(res, error_msg, "EXCLUDED",
                          "Unit '" + std::string(name) + "' is disabled or excluded by the active filter.");
    }

    if VUNLIKELY (check_colocated_refusal_locked(unit, "restart", res, error_msg)) {
      return false;
    }

    std::unordered_set<std::string> starting_set{unit.name};

    if VUNLIKELY (!check_start_targets_locked(starting_set, unit.name, res, error_msg)) {
      return false;
    }

    if (res != nullptr && res->dry_run) {
      res->stop_order.push_back(unit.control_target());
      res->start_order.push_back(unit.control_target());
      fill_control_result(res, true, "OK", "Unit restart preview.", {}, {unit.name});
      return true;
    }
  }

  if (!stop_unit_locked(name, error_msg, false, true, res)) {
    return false;
  }

  if (!start_unit_locked(name, error_msg, false, true, res)) {
    return false;
  }

  fill_control_result(res, true, "OK", "Restarted unit '" + std::string(name) + "'.", {}, {std::string(name)});
  return true;
}

bool Launcher::Impl::restart_group_locked(std::string_view group, std::string* error_msg, ControlResult* res) {
  if VUNLIKELY (!check_start_allowed(res, error_msg)) {
    return false;
  }

  if VUNLIKELY (group.empty()) {
    return fail_control(res, error_msg, "INVALID_ARGUMENT", "Group name must not be empty.");
  }

  {
    std::lock_guard lock(mtx);

    std::unordered_set<std::string> group_member_set;

    for (const auto& unit : units) {
      if (unit->selected && unit->group == group) {
        group_member_set.insert(unit->name);
      }
    }

    if VUNLIKELY (!check_start_targets_locked(group_member_set, "group:" + std::string(group), res, error_msg)) {
      return false;
    }
  }

  if (!stop_group_locked(group, error_msg, true, res)) {
    return false;
  }

  if (!start_group_locked(group, error_msg, res)) {
    return false;
  }

  if (res != nullptr) {
    res->message = res->dry_run ? "Group restart preview." : "Restarted group '" + std::string(group) + "'.";
  }

  return true;
}

// Launcher
bool Launcher::start_unit(std::string_view name, std::string* error_msg) {
  std::lock_guard ctrl_lock(impl_->control_mtx);
  return impl_->start_unit_locked(name, error_msg);
}

bool Launcher::stop_unit(std::string_view name, std::string* error_msg) {
  std::lock_guard ctrl_lock(impl_->control_mtx);
  return impl_->stop_unit_locked(name, error_msg);
}

bool Launcher::restart_unit(std::string_view name, std::string* error_msg) {
  std::lock_guard ctrl_lock(impl_->control_mtx);
  return impl_->restart_unit_locked(name, error_msg);
}

bool Launcher::start_group(std::string_view group, std::string* error_msg) {
  std::lock_guard ctrl_lock(impl_->control_mtx);
  return impl_->start_group_locked(group, error_msg);
}

bool Launcher::stop_group(std::string_view group, std::string* error_msg) {
  std::lock_guard ctrl_lock(impl_->control_mtx);
  return impl_->stop_group_locked(group, error_msg);
}

bool Launcher::restart_group(std::string_view group, std::string* error_msg) {
  std::lock_guard ctrl_lock(impl_->control_mtx);
  return impl_->restart_group_locked(group, error_msg);
}

}  // namespace vlink
