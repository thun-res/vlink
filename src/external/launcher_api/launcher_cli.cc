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

#include "./launcher_cli.h"
//
#include <vlink/base/condition_variable.h>
#include <vlink/base/elapsed_timer.h>
#include <vlink/base/helpers.h>
#include <vlink/base/logger.h>
#include <vlink/base/message_loop.h>
#include <vlink/base/terminal_stream.h>
#include <vlink/base/timer.h>
#include <vlink/base/utils.h>
//
#include <nlohmann/json.hpp>
//
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#else
#include <io.h>
#endif

#include "./launcher_server_common.h"

namespace vlink {

static bool cli_stdin_is_tty() noexcept {
#ifdef _WIN32
  return ::_isatty(::_fileno(stdin)) != 0;
#else
  return ::isatty(STDIN_FILENO) != 0;
#endif
}

static bool cli_stderr_is_tty() noexcept {
#ifdef _WIN32
  return ::_isatty(::_fileno(stderr)) != 0;
#else
  return ::isatty(STDERR_FILENO) != 0;
#endif
}

static bool cli_stderr_color_allowed() noexcept {
  if (!cli_stderr_is_tty()) {
    return false;
  }

  return Utils::get_env("NO_COLOR").empty() && Utils::get_env("TERM") != "dumb";
}

// CliProgressGuard
CliProgressGuard::CliProgressGuard(std::string_view text, bool enabled) : active_(enabled) {
  if (active_) {
    const auto sz = Utils::get_terminal_size();

    if (sz.first <= 6) {
      active_ = false;
      return;
    }

    const auto max_w = static_cast<size_t>(sz.first - 6);
    VLINK_TERM_OUT << kCliAnsiYellow << "◐ " << kCliAnsiReset << cli_clip_plain(text, max_w) << "..."
                   << TerminalStream::flush_manip;
  }
}

CliProgressGuard::~CliProgressGuard() { clear(); }

void CliProgressGuard::clear() noexcept {
  if (!active_) {
    return;
  }

  active_ = false;
  VLINK_TERM_OUT << "\033[2K\r" << TerminalStream::flush_manip;
}

bool cli_use_color(bool json_mode, bool plain_mode) noexcept {
  if (json_mode || plain_mode || !VLINK_TERM_OUT.is_tty()) {
    return false;
  }

  const auto sz = Utils::get_terminal_size();

  if (sz.first <= 0 || sz.second <= 0) {
    return false;
  }

  if (!Utils::get_env("NO_COLOR").empty() || Utils::get_env("TERM") == "dumb") {
    return false;
  }

  return true;
}

size_t cli_panel_width(bool colorize) noexcept {
  if (!colorize) {
    return 96;
  }

  const auto sz = Utils::get_terminal_size();
  return (sz.first > 0) ? static_cast<size_t>(std::clamp(sz.first - 1, 1, 128)) : 96U;
}

std::string cli_sanitize_text(std::string_view input) {
  std::string out;
  out.reserve(input.size());

  for (size_t i = 0; i < input.size();) {
    const auto ch = static_cast<unsigned char>(input[i]);

    if (ch == 0x1BU) {
      ++i;

      if (i < input.size() && input[i] == '[') {
        ++i;

        while (i < input.size()) {
          const auto c = static_cast<unsigned char>(input[i++]);

          if (c >= 0x40U && c <= 0x7EU) {
            break;
          }
        }
      } else if (i < input.size() && input[i] == ']') {
        ++i;

        while (i < input.size()) {
          const auto c = static_cast<unsigned char>(input[i++]);

          if (c == 0x07U) {
            break;
          }

          if (c == 0x1BU && i < input.size() && input[i] == '\\') {
            ++i;
            break;
          }
        }
      }

      continue;
    }

    if (ch < 0x20U || ch == 0x7FU) {
      out.push_back(' ');
      ++i;
      continue;
    }

    if (ch == 0xC2U && i + 1U < input.size()) {
      const auto next = static_cast<unsigned char>(input[i + 1U]);

      if (next >= 0x80U && next <= 0x9FU) {
        out.push_back(' ');
        i += 2U;
        continue;
      }
    }

    out.push_back(static_cast<char>(ch));
    ++i;
  }

  return out;
}

static std::string cli_highlight_match(std::string text, std::string_view lower_needle, bool enable) {
  if (!enable || lower_needle.empty() || text.empty()) {
    return text;
  }

  const std::string lower_text = launcher_to_lower_ascii(text);
  size_t pos = lower_text.find(lower_needle);

  if (pos == std::string::npos) {
    return text;
  }

  std::string out;
  out.reserve(text.size() + 16U);
  size_t offset = 0U;

  while (pos != std::string::npos) {
    const size_t start = pos;
    size_t end = 0U;

    do {
      end = pos + lower_needle.size();
      pos = lower_text.find(lower_needle, pos + 1U);
    } while (pos <= end);

    out.append(text, offset, start - offset);
    out += "\033[1;4m";
    out.append(text, start, end - start);
    out += "\033[22;24m";
    offset = end;
  }

  out.append(text, offset);
  return out;
}

static size_t cli_utf8_step_width(std::string_view text, size_t& i) noexcept {
  const auto b0 = static_cast<unsigned char>(text[i]);
  uint32_t cp = b0;
  size_t len = 1U;

  auto is_cont = [&text](size_t idx) noexcept -> bool {
    return (static_cast<unsigned char>(text[idx]) & 0xC0U) == 0x80U;
  };

  if (b0 < 0x80U) {
    cp = b0;
  } else if ((b0 & 0xE0U) == 0xC0U && b0 >= 0xC2U && i + 1U < text.size() && is_cont(i + 1U)) {
    cp = ((static_cast<uint32_t>(b0 & 0x1FU) << 6U) | static_cast<uint32_t>(text[i + 1U] & 0x3FU));
    len = 2U;
  } else if ((b0 & 0xF0U) == 0xE0U && i + 2U < text.size() && is_cont(i + 1U) && is_cont(i + 2U)) {
    const auto b1 = static_cast<unsigned char>(text[i + 1U]);

    if (!((b0 == 0xE0U && b1 < 0xA0U) || (b0 == 0xEDU && b1 >= 0xA0U))) {
      cp = ((static_cast<uint32_t>(b0 & 0x0FU) << 12U) | (static_cast<uint32_t>(b1 & 0x3FU) << 6U) |
            static_cast<uint32_t>(text[i + 2U] & 0x3FU));
      len = 3U;
    }
  } else if ((b0 & 0xF8U) == 0xF0U && b0 <= 0xF4U && i + 3U < text.size() && is_cont(i + 1U) && is_cont(i + 2U) &&
             is_cont(i + 3U)) {
    const auto b1 = static_cast<unsigned char>(text[i + 1U]);

    if (!((b0 == 0xF0U && b1 < 0x90U) || (b0 == 0xF4U && b1 >= 0x90U))) {
      cp = ((static_cast<uint32_t>(b0 & 0x07U) << 18U) | (static_cast<uint32_t>(b1 & 0x3FU) << 12U) |
            (static_cast<uint32_t>(text[i + 2U] & 0x3FU) << 6U) | static_cast<uint32_t>(text[i + 3U] & 0x3FU));
      len = 4U;
    }
  }

  i += len;

  if (cp < 0x20U || cp == 0x7FU || (cp >= 0x0300U && cp <= 0x036FU) || (cp >= 0x200BU && cp <= 0x200DU) ||
      (cp >= 0xFE00U && cp <= 0xFE0FU) || cp == 0xFEFFU) {
    return 0U;
  }

  const bool is_wide =
      (cp >= 0x1100U &&
       (cp <= 0x115FU || (cp >= 0x231AU && cp <= 0x231BU) || cp == 0x2329U || cp == 0x232AU ||
        (cp >= 0x23E9U && cp <= 0x23FAU) || (cp >= 0x2614U && cp <= 0x2615U) || cp == 0x26A1U ||
        (cp >= 0x26AAU && cp <= 0x26ABU) || cp == 0x2705U || cp == 0x2728U || cp == 0x274CU || cp == 0x274EU ||
        (cp >= 0x2753U && cp <= 0x2757U) || cp == 0x2B50U || cp == 0x2B55U ||
        (cp >= 0x2E80U && cp <= 0xA4CFU && cp != 0x303FU) || (cp >= 0xAC00U && cp <= 0xD7A3U) ||
        (cp >= 0xF900U && cp <= 0xFAFFU) || (cp >= 0xFE10U && cp <= 0xFE19U) || (cp >= 0xFE30U && cp <= 0xFE6FU) ||
        (cp >= 0xFF00U && cp <= 0xFF60U) || (cp >= 0xFFE0U && cp <= 0xFFE6U) || (cp >= 0x1F300U && cp <= 0x1FAFFU) ||
        (cp >= 0x20000U && cp <= 0x3FFFDU)));
  return is_wide ? 2U : 1U;
}

static void cli_skip_csi(std::string_view text, size_t& i) noexcept {
  ++i;

  if (i < text.size() && text[i] == '[') {
    ++i;

    while (i < text.size() && !(text[i] >= '@' && text[i] <= '~')) {
      ++i;
    }

    if (i < text.size()) {
      ++i;
    }
  }
}

size_t cli_display_width(std::string_view text) noexcept {
  size_t cols = 0U;
  size_t i = 0U;

  while (i < text.size()) {
    if (text[i] == '\033') {
      cli_skip_csi(text, i);
      continue;
    }

    cols += cli_utf8_step_width(text, i);
  }

  return cols;
}

std::string cli_clip_plain(std::string_view input, size_t max_cols) {
  std::string clean = cli_sanitize_text(input);

  if (max_cols == 0U) {
    return "";
  }

  if (cli_display_width(clean) <= max_cols) {
    return clean;
  }

  const bool with_ellipsis = (max_cols > 3U);
  const size_t limit = with_ellipsis ? (max_cols - 1U) : max_cols;
  size_t cols = 0U;
  size_t byte_pos = 0U;

  while (byte_pos < clean.size()) {
    size_t next_pos = byte_pos;
    const size_t w = cli_utf8_step_width(clean, next_pos);

    if (cols + w > limit) {
      break;
    }

    cols += w;
    byte_pos = next_pos;
  }

  return with_ellipsis ? (clean.substr(0U, byte_pos) + "…") : clean.substr(0U, byte_pos);
}

static void cli_append_clipped_ansi(std::string& out, std::string_view text, size_t max_cols) {
  if (max_cols == 0U) {
    return;
  }

  size_t cols = 0U;
  size_t i = 0U;
  bool saw_ansi = false;

  while (i < text.size()) {
    if (text[i] == '\033') {
      cli_skip_csi(text, i);
      saw_ansi = true;
      continue;
    }

    size_t next_pos = i;
    const size_t w = cli_utf8_step_width(text, next_pos);

    if (cols + w > max_cols) {
      break;
    }

    i = next_pos;
    cols += w;
  }

  out.append(text.substr(0U, i));

  if (i < text.size() && saw_ansi) {
    out.append(kCliAnsiReset);
  }
}

std::string cli_clip_ansi(std::string_view text, size_t max_cols) {
  std::string out;
  cli_append_clipped_ansi(out, text, max_cols);
  return out;
}

std::string cli_pad_right(std::string_view text, size_t width) {
  const size_t vis = cli_display_width(text);
  std::string out(text);

  if (vis < width) {
    out.append(width - vis, ' ');
  }

  return out;
}

static std::string cli_repeat_rule(size_t count, bool unicode_box) {
  std::string out;
  const std::string_view ch = unicode_box ? std::string_view("─") : std::string_view("-");
  out.reserve(count * ch.size());

  for (size_t i = 0; i < count; ++i) {
    out.append(ch);
  }

  return out;
}

static std::string cli_format_duration_compact(int64_t ms) {
  if (ms < 0) {
    return "-";
  }

  if (ms < 1000) {
    return std::to_string(ms) + "ms";
  }

  if (ms < 60000) {
    const int64_t tenths = (ms + 50) / 100;
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + "s";
  }

  return Helpers::format_milliseconds(ms, false);
}

static std::string cli_format_heartbeat_cell(const Launcher::UnitStatus& st) {
  if (st.next_restart_ms >= 0) {
    return "next " + cli_format_duration_compact(st.next_restart_ms);
  }

  if (st.watchdog_ms == 0U) {
    return "-";
  }

  if (st.state == Launcher::UnitState::kFailed && Helpers::contains_substring(st.last_error, "Watchdog")) {
    return "timeout " + cli_format_duration_compact(static_cast<int64_t>(st.watchdog_ms));
  }

  if (st.heartbeat_age_ms < 0) {
    return "-/" + cli_format_duration_compact(static_cast<int64_t>(st.watchdog_ms));
  }

  return cli_format_duration_compact(st.heartbeat_age_ms) + "/" +
         cli_format_duration_compact(static_cast<int64_t>(st.watchdog_ms));
}

static std::string cli_format_state_label(const Launcher::UnitStatus& st, bool colorize) {
  const bool in_backoff = (st.next_restart_ms >= 0 && !st.manually_stopped);
  std::string_view raw = in_backoff ? std::string_view("backoff") : launcher_to_string(st.state);

  if (!colorize) {
    return std::string(raw);
  }

  if (in_backoff) {
    return std::string(kCliAnsiYellow) + "◐ backoff" + std::string(kCliAnsiReset);
  }

  switch (st.state) {
    case Launcher::UnitState::kRunning:
      return std::string(kCliAnsiGreen) + "● running" + std::string(kCliAnsiReset);
    case Launcher::UnitState::kStarting:
      return std::string(kCliAnsiYellow) + "◐ starting" + std::string(kCliAnsiReset);
    case Launcher::UnitState::kStopping:
      return std::string(kCliAnsiYellow) + "◐ stopping" + std::string(kCliAnsiReset);
    case Launcher::UnitState::kFailed:
      return std::string(kCliAnsiRed) + "✖ failed" + std::string(kCliAnsiReset);
    case Launcher::UnitState::kStopped:
      return std::string(kCliAnsiDim) + "○ stopped" + std::string(kCliAnsiReset);
    case Launcher::UnitState::kPending:
      return std::string(kCliAnsiDim) + "○ pending" + std::string(kCliAnsiReset);
  }

  return std::string(raw);
}

static std::string cli_format_restarts_cell(const Launcher::UnitStatus& st) {
  if (st.max_restarts > 0U && (st.restart_count > 0U || !st.is_module || st.mode == Launcher::UnitMode::kProcess)) {
    return std::to_string(st.restart_count) + "/" + std::to_string(st.max_restarts);
  }

  return std::to_string(st.restart_count);
}

static std::string cli_format_status_cell(const Launcher::UnitStatus& st) {
  if (st.next_restart_ms >= 0 && !st.manually_stopped) {
    std::string out =
        "exit=" + std::to_string(st.exit_code) + " (retry in " + cli_format_duration_compact(st.next_restart_ms) + ")";
    return out;
  }

  if (!st.last_error.empty() && st.state != Launcher::UnitState::kRunning) {
    return cli_sanitize_text(st.last_error);
  }

  if (st.manually_stopped && st.state == Launcher::UnitState::kStopped) {
    return "stopped (manual)";
  }

  if (!st.status_text.empty()) {
    return cli_sanitize_text(st.status_text);
  }

  if (st.state == Launcher::UnitState::kRunning && !st.is_module && !st.notify_ready) {
    return "running (no notify_ready)";
  }

  return "-";
}

static std::string cli_format_us_compact(uint64_t us) {
  if (us < 1000U) {
    return std::to_string(us) + "us";
  }

  const uint64_t tenths = (us + 50U) / 100U;
  return std::to_string(tenths / 10U) + "." + std::to_string(tenths % 10U) + "ms";
}

static std::string cli_format_event_badge(std::string_view kind, bool colorize) {
  if (!colorize) {
    return std::string(kind);
  }

  if (kind == "ready" || kind == "started" || kind == "control_ok") {
    return std::string(kCliAnsiGreen) + "● " + std::string(kind) + std::string(kCliAnsiReset);
  }

  if (kind == "failed" || kind == "watchdog_timeout" || kind == "control_failed") {
    return std::string(kCliAnsiRed) + "✖ " + std::string(kind) + std::string(kCliAnsiReset);
  }

  if (kind == "backoff" || kind == "restart_scheduled" || kind == "restarting" || kind == "control_expired") {
    return std::string(kCliAnsiYellow) + "◐ " + std::string(kind) + std::string(kCliAnsiReset);
  }

  return std::string(kCliAnsiDim) + "○ " + std::string(kind) + std::string(kCliAnsiReset);
}

void cli_print_box_header(std::string& out, std::string_view title, const std::vector<std::string>& lines, size_t width,
                          bool colorize) {
  if (width <= 14U) {
    out += cli_clip_plain(title, width) + "\n";

    for (const auto& line : lines) {
      out += cli_clip_ansi(line, width) + "\n";
    }

    return;
  }

  const std::string lead = colorize ? "┌──────── " : "+-------- ";
  const std::string clean_title = cli_clip_plain(title, width - 14U);
  const size_t title_w = cli_display_width(clean_title);
  const size_t prefix_w = 10U + title_w + 1U;
  const size_t tail_len = (width > prefix_w) ? (width - prefix_w) : 1U;
  const size_t body_w = width - 2U;

  if (colorize) {
    out += kCliAnsiCyan;
    out += lead;
    out += kCliAnsiBold;
    out += clean_title;
    out += kCliAnsiReset;
    out += kCliAnsiCyan;
    out += ' ';
    out += cli_repeat_rule(tail_len, true);
    out += kCliAnsiReset;
    out += '\n';
  } else {
    out += lead;
    out += clean_title;
    out += ' ';
    out += cli_repeat_rule(tail_len, false);
    out += '\n';
  }

  for (const auto& line : lines) {
    if (colorize) {
      out += kCliAnsiCyan;
      out += "│ ";
      out += kCliAnsiReset;
      out += cli_clip_ansi(line, body_w);
    } else {
      out += "| ";
      out += line;
    }

    out += '\n';
  }

  if (colorize) {
    out += kCliAnsiCyan;
    out += "└";
    out += cli_repeat_rule(width - 1U, true);
    out += kCliAnsiReset;
    out += '\n';
  } else {
    out += '+';
    out += cli_repeat_rule(width - 1U, false);
    out += '\n';
  }
}

void cli_write_stdout(std::string_view text) { VLINK_TERM_OUT << text << TerminalStream::flush_manip; }

void cli_print_error(std::string_view msg, bool allow_color) {
  const std::string clean = cli_sanitize_text(msg);

  if (allow_color && cli_stderr_color_allowed()) {
    std::cerr << kCliAnsiRed << "[ERR] " << kCliAnsiReset << clean << "\n";
  } else {
    std::cerr << "Error: " << clean << "\n";
  }
}

static nlohmann::json cli_unit_status_to_json(const Launcher::UnitStatus& st) {
  return nlohmann::json{{"name", st.name},
                        {"group", st.group},
                        {"is_module", st.is_module},
                        {"mode", launcher_to_string(st.mode)},
                        {"state", launcher_to_string(st.state)},
                        {"pid", st.pid},
                        {"exit_code", st.exit_code},
                        {"restart_count", st.restart_count},
                        {"status_text", st.status_text},
                        {"last_error", st.last_error},
                        {"limit_status", st.limit_status},
                        {"cgroup_path", st.cgroup_path},
                        {"required", st.required},
                        {"ready", st.ready},
                        {"notify_ready", st.notify_ready},
                        {"manually_stopped", st.manually_stopped},
                        {"watchdog_ms", st.watchdog_ms},
                        {"max_restarts", st.max_restarts},
                        {"heartbeat_age_ms", st.heartbeat_age_ms},
                        {"next_restart_ms", st.next_restart_ms},
                        {"host_key", st.host_key},
                        {"colocated_units", st.colocated_units}};
}

nlohmann::json cli_lifecycle_event_to_json(const Launcher::LifecycleEvent& ev) {
  return nlohmann::json{{"seq", ev.seq},     {"timestamp_ns", ev.timestamp_ns},
                        {"unit", ev.unit},   {"group", ev.group},
                        {"event", ev.event}, {"detail", ev.detail}};
}

static nlohmann::json cli_dag_task_diag_to_json(const Launcher::DagTaskDiag& task) {
  return nlohmann::json{{"scheduler", task.scheduler}, {"budget_ms", task.budget_ms}, {"name", task.name},
                        {"runs", task.runs},           {"failures", task.failures},   {"last_us", task.last_us},
                        {"max_us", task.max_us},       {"enabled", task.enabled}};
}

static bool cli_scheduler_matches(const Launcher::InstanceInfo& info, const Launcher::SchedulerDiag& diag,
                                  std::string_view unit_filter) {
  return unit_filter.empty() ||
         std::any_of(diag.unit_indices.begin(), diag.unit_indices.end(),
                     [&info, unit_filter](uint32_t i) { return info.units[i].name == unit_filter; });
}

nlohmann::json cli_instance_info_to_json(const Launcher::InstanceInfo& info, std::string_view unit_filter,
                                         bool include_events, bool schedulers) {
  nlohmann::json dag_json = nlohmann::json::array();

  for (const auto& d : info.dag_tasks) {
    if (unit_filter.empty() || d.name == unit_filter) {
      dag_json.push_back(cli_dag_task_diag_to_json(d));
    }
  }

  nlohmann::json doc{{"name", info.name},
                     {"pid", info.pid},
                     {"hostname", info.hostname},
                     {"running", info.running},
                     {"proxy_enabled", info.proxy_enabled},
                     {"proxy_use_iox", info.proxy_use_iox},
                     {"phase", info.phase},
                     {"uptime_ms", info.uptime_ms},
                     {"config_path", info.config_path}};

  if (schedulers || !dag_json.empty()) {
    doc["dag_tasks"] = std::move(dag_json);
  }

  if (schedulers) {
    nlohmann::json rows = nlohmann::json::array();

    for (const auto& diag : info.schedulers) {
      if (!cli_scheduler_matches(info, diag, unit_filter)) {
        continue;
      }

      auto units = nlohmann::json::array();

      for (const auto i : diag.unit_indices) {
        units.push_back(info.units[i].name);
      }

      const auto& st = diag.stats;
      rows.push_back({{"config", diag.config},
                      {"units", std::move(units)},
                      {"stats",
                       {{"running", st.running},
                        {"policy_applied", st.policy_applied},
                        {"affinity_applied", st.affinity_applied},
                        {"dispatcher_busy", st.dispatcher_busy},
                        {"queued", st.queued},
                        {"worker_pending", st.worker_pending},
                        {"stepping", st.stepping},
                        {"steps", st.steps},
                        {"current_step_us", st.current_step_us},
                        {"last_step_us", st.last_step_us},
                        {"max_step_us", st.max_step_us},
                        {"overruns", st.overruns}}}});
    }

    doc["schedulers"] = std::move(rows);
    return doc;
  }

  nlohmann::json units = nlohmann::json::array();

  for (const auto& st : info.units) {
    if (unit_filter.empty() || st.name == unit_filter) {
      units.push_back(cli_unit_status_to_json(st));
    }
  }

  doc["units"] = std::move(units);

  if (include_events) {
    nlohmann::json events_json = nlohmann::json::array();

    for (const auto& ev : info.events) {
      if (unit_filter.empty() || ev.unit == unit_filter) {
        events_json.push_back(cli_lifecycle_event_to_json(ev));
      }
    }

    doc["events"] = std::move(events_json);
  }

  return doc;
}

void cli_print_action_ok(std::string_view msg, bool colorize) {
  const std::string clean = cli_sanitize_text(msg);

  if (colorize) {
    const std::string line = std::string(kCliAnsiGreen) + "[OK]  " + std::string(kCliAnsiReset) + clean;
    VLINK_TERM_OUT << cli_clip_ansi(line, cli_panel_width(true)) << TerminalStream::endl;
  } else {
    VLINK_TERM_OUT << "[OK]  " << clean << TerminalStream::endl;
  }
}

void cli_print_action_err(const Launcher::ControlResult& res, bool colorize) {
  const bool err_color = colorize && cli_stderr_color_allowed();
  const std::string clean_msg = cli_sanitize_text(res.message);

  if (err_color) {
    std::cerr << kCliAnsiRed << "[ERR] " << kCliAnsiReset << clean_msg << "\n";
  } else {
    std::cerr << "Error: " << clean_msg << "\n";
  }

  if (!res.request_id.empty() && res.code == "TIMEOUT") {
    if (err_color) {
      std::cerr << "      " << kCliAnsiDim << "Request:  " << kCliAnsiReset << res.request_id << "\n";
    } else {
      std::cerr << "Request: " << res.request_id << "\n";
    }
  }

  if (!res.affected_units.empty()) {
    const std::string csv = launcher_join_strings(res.affected_units);

    if (err_color) {
      std::cerr << "      " << kCliAnsiDim << "Affected: " << kCliAnsiReset << csv << "\n";
    } else {
      std::cerr << "Affected: " << csv << "\n";
    }
  }

  if (!res.hint.empty()) {
    const std::string clean_hint = cli_sanitize_text(res.hint);

    if (err_color) {
      std::cerr << "      " << kCliAnsiYellow << "Hint: " << kCliAnsiReset << clean_hint << "\n";
    } else {
      std::cerr << "Hint: " << clean_hint << "\n";
    }
  }
}

bool cli_validate_unit_filter(const Launcher::InstanceInfo& info, std::string_view unit_filter,
                              std::string& error_msg) {
  if (unit_filter.empty() || (info.phase == "starting" && info.units.empty())) {
    return true;
  }

  for (const auto& st : info.units) {
    if (st.name == unit_filter) {
      return true;
    }
  }

  error_msg = "Unknown unit '" + std::string(unit_filter) + "' in instance '" + info.name + "'.";
  return false;
}

struct CliUnitCounts final {
  size_t running{0};
  size_t starting{0};
  size_t stopping{0};
  size_t stopped{0};
  size_t backoff{0};
  size_t failed{0};

  void add(const Launcher::UnitStatus& st) noexcept {
    if (st.state == Launcher::UnitState::kRunning) {
      ++running;
    } else if (st.next_restart_ms >= 0 && !st.manually_stopped) {
      ++backoff;
    } else if (st.state == Launcher::UnitState::kStarting || st.state == Launcher::UnitState::kPending) {
      ++starting;
    } else if (st.state == Launcher::UnitState::kStopping) {
      ++stopping;
    } else if (st.state == Launcher::UnitState::kFailed) {
      ++failed;
    } else {
      ++stopped;
    }
  }
};

static void cli_append_dag_table(std::string& out, const Launcher::InstanceInfo& info, std::string_view unit_filter,
                                 size_t panel_cols, bool colorize) {
  std::vector<const Launcher::DagTaskDiag*> dag_rows;

  for (const auto& d : info.dag_tasks) {
    if (unit_filter.empty() || d.name == unit_filter) {
      dag_rows.push_back(&d);
    }
  }

  if (!dag_rows.empty()) {
    out += '\n';
    out += colorize ? std::string(kCliAnsiBold) + cli_clip_plain("DAG Frame Diagnostics:", panel_cols) +
                          std::string(kCliAnsiReset) + "\n"
                    : "DAG Frame Diagnostics:\n";
    const std::string dag_hdr = "  " + cli_pad_right("TASK", 18U) + cli_pad_right("BUDGET", 16U) +
                                cli_pad_right("RUNS", 8U) + cli_pad_right("FAILS", 7U) + cli_pad_right("LAST", 10U) +
                                cli_pad_right("MAX", 10U) + "SCHEDULER";
    out += colorize ? cli_clip_plain(dag_hdr, panel_cols) : dag_hdr;
    out += '\n';

    for (const auto* d : dag_rows) {
      const uint64_t budget_us = static_cast<uint64_t>(d->budget_ms) * 1000U;
      const bool over = (budget_us > 0U && (d->last_us > budget_us || d->max_us > budget_us));
      std::string budget_str = (d->budget_ms > 0U) ? (std::to_string(d->budget_ms) + "ms") : "manual";

      if (over) {
        budget_str += colorize ? (" " + std::string(kCliAnsiRed) + "[OVER]" + std::string(kCliAnsiReset)) : " [OVER]";
      }

      std::string row_line = "  ";
      row_line += cli_pad_right(cli_clip_plain(d->name, 16U), 18U);
      row_line += cli_pad_right(budget_str, 16U);
      row_line += cli_pad_right(std::to_string(d->runs), 8U);
      row_line += cli_pad_right(std::to_string(d->failures), 7U);
      row_line += cli_pad_right(cli_format_us_compact(d->last_us), 10U);
      row_line += cli_pad_right(cli_format_us_compact(d->max_us), 10U);
      row_line += cli_sanitize_text(d->scheduler);
      out += colorize ? cli_clip_ansi(row_line, panel_cols) : row_line;
      out += '\n';
    }
  }
}

static constexpr std::string_view kNoSchedulerData = "No local scheduler data. Process hosts are excluded.";

static size_t cli_scheduler_name_width(size_t cols) noexcept { return cols < 92U ? 12U : 18U; }

static std::string cli_scheduler_header(size_t cols) {
  static constexpr std::string_view kColumns = "STATE          QUEUED  PENDING  STEP/BUDGET        OVER   MODE";
  const size_t prefix_width = 2U + cli_scheduler_name_width(cols);
  std::string header = "  SCHEDULER";
  header.reserve(prefix_width + kColumns.size());
  header.resize(prefix_width, ' ');
  header += kColumns;
  return header;
}

static std::string cli_scheduler_row(const Launcher::SchedulerDiag& diag, size_t cols, bool colorize, bool selected,
                                     std::string_view lower_filter) {
  const auto& cfg = diag.config;
  const auto& st = diag.stats;
  const uint64_t step_us = st.stepping ? st.current_step_us : st.last_step_us;
  const uint64_t budget_us = cfg.mode == LauncherScheduler::Mode::kDeterministic ? cfg.tick_ms * 1000ULL : 0U;
  const bool over = budget_us > 0U && step_us > budget_us;
  const size_t name_w = cli_scheduler_name_width(cols);
  std::string line = selected ? "▶ " : "  ";
  line += cli_pad_right(cli_highlight_match(cli_clip_plain(cfg.name, name_w - 1U), lower_filter, !selected), name_w);
  std::string state;

  if (!st.affinity_applied) {
    state += "CPU! ";
  }

  if (!st.policy_applied) {
    state += "OS! ";
  }

  if (over) {
    state += "OVER";
  }

  const bool warn = !st.running || !state.empty() || st.queued > 0U || st.overruns > 0U;

  if (!st.running) {
    state = "stopped";
  } else if (state.empty()) {
    const auto* activity = st.dispatcher_busy ? "busy" : "running";
    state = st.stepping ? "stepping" : activity;
  }

  if (colorize && !selected) {
    const auto color = warn ? kCliAnsiYellow : kCliAnsiGreen;
    line += over ? kCliAnsiRed : color;
  }

  line += cli_pad_right(state, 15U) + cli_pad_right(std::to_string(st.queued), 7U) + " " +
          cli_pad_right(std::to_string(st.worker_pending), 8U) + " ";
  std::string step = "-";

  if (budget_us > 0U || st.stepping || st.steps > 0U) {
    step = cli_format_us_compact(step_us) + "/" + (budget_us > 0U ? std::to_string(cfg.tick_ms) + "ms" : "manual");
  }

  line += cli_pad_right(step, 18U) + " " + cli_pad_right(std::to_string(st.overruns), 6U) + " ";
  line += (cols < 92U && cfg.mode == LauncherScheduler::Mode::kDeterministic) ? "det" : launcher_to_string(cfg.mode);

  if (budget_us > 0U && cols >= 104U) {
    const auto filled = static_cast<size_t>(std::min(step_us, budget_us) * 8U / budget_us);
    line += " [" + std::string(filled, '#') + std::string(8U - filled, '-') + "]";
  }

  if (colorize && !selected) {
    line += kCliAnsiReset;
  }

  return line;
}

static std::array<std::string, 4> cli_scheduler_detail(const Launcher::InstanceInfo& info,
                                                       const Launcher::SchedulerDiag& diag) {
  std::string units;

  for (const auto i : diag.unit_indices) {
    if (!units.empty()) {
      units += ", ";
    }

    units += info.units[i].name;
  }

  const auto& st = diag.stats;
  const auto applied = [](bool configured, bool ok) {
    if (!configured) {
      return "inherit";
    }

    return ok ? "ok" : "NOT APPLIED";
  };
  const auto* affinity = applied(!diag.config.cpus.empty(), st.affinity_applied);
  const auto* policy =
      applied(diag.config.os_policy != LauncherScheduler::OsPolicy::kDefault || diag.config.os_priority != 0,
              st.policy_applied);

  return {"  " + cli_sanitize_text(diag.config.name) + "  dispatcher=" + (st.dispatcher_busy ? "busy" : "idle") +
              "  units=" + cli_sanitize_text(units),
          "  " + launcher_format_scheduler_summary(diag.config) +
              "  strategy=" + std::string(launcher_to_string(diag.config.strategy)),
          "  affinity=" + std::string(affinity) + "  policy=" + policy + "  queued=" + std::to_string(st.queued) +
              "  worker_pending=" + std::to_string(st.worker_pending),
          "  steps=" + std::to_string(st.steps) + "  last=" + cli_format_us_compact(st.last_step_us) +
              "  max=" + cli_format_us_compact(st.max_step_us) + "  overruns=" + std::to_string(st.overruns) +
              (st.stepping ? "  current=" + cli_format_us_compact(st.current_step_us) : "")};
}

template <size_t N>
static size_t cli_recent_events(const Launcher::InstanceInfo& info, std::string_view unit_filter,
                                std::array<const Launcher::LifecycleEvent*, N>& recent) {
  size_t count = 0U;

  for (auto it = info.events.rbegin(); it != info.events.rend() && count < N; ++it) {
    if (unit_filter.empty() || it->unit == unit_filter) {
      recent[count++] = &*it;
    }
  }

  return count;
}

std::string cli_render_status_snapshot(const Launcher::InstanceInfo& info, std::string_view unit_filter, bool colorize,
                                       bool schedulers) {
  std::string out;
  const size_t panel_cols = cli_panel_width(colorize);

  std::string state_badge;
  const bool is_starting_phase = (info.phase == "starting");

  if (is_starting_phase) {
    state_badge = colorize ? (std::string(kCliAnsiYellow) + "◐ starting" + std::string(kCliAnsiReset)) : "starting";
  } else if (info.running) {
    state_badge = colorize ? (std::string(kCliAnsiGreen) + "● running" + std::string(kCliAnsiReset)) : "running";
  } else {
    state_badge = colorize ? (std::string(kCliAnsiDim) + "○ stopping" + std::string(kCliAnsiReset)) : "stopping";
  }

  std::string header1 =
      "Instance: " + cli_sanitize_text(info.name) + " (pid=" + std::to_string(info.pid) + ")   State: " + state_badge;

  if (info.uptime_ms > 0U) {
    header1 += " (uptime " + Helpers::format_milliseconds(static_cast<int64_t>(info.uptime_ms), false) + ")";
  }

  if (info.proxy_enabled) {
    header1 += info.proxy_use_iox ? "   Proxy: ON (RouDi)" : "   Proxy: ON";
  }

  std::string header2 =
      "Config:   " + (info.config_path.empty() ? std::string("<programmatic>") : cli_sanitize_text(info.config_path));

  if (schedulers) {
    cli_print_box_header(out, "VLink Launcher Schedulers (local only)", {header1, header2}, panel_cols, colorize);
    bool first = true;

    for (const auto& diag : info.schedulers) {
      if (!cli_scheduler_matches(info, diag, unit_filter)) {
        continue;
      }

      if (first) {
        const auto header = cli_scheduler_header(panel_cols);
        out += colorize ? cli_clip_plain(header, panel_cols) : header;
        out += '\n';
        first = false;
      }

      const auto line = cli_scheduler_row(diag, panel_cols, colorize, false, {});
      out += colorize ? cli_clip_ansi(line, panel_cols) : line;
      out += '\n';

      for (const auto& detail : cli_scheduler_detail(info, diag)) {
        out += colorize ? cli_clip_plain(detail, panel_cols) : detail;
        out += '\n';
      }
    }

    if (first) {
      out += colorize ? cli_clip_plain(kNoSchedulerData, panel_cols) : kNoSchedulerData;
      out += '\n';
    }

    cli_append_dag_table(out, info, unit_filter, panel_cols, colorize);
    return out;
  }

  std::vector<const Launcher::UnitStatus*> rows;
  CliUnitCounts counts;

  for (const auto& st : info.units) {
    counts.add(st);

    if (unit_filter.empty() || st.name == unit_filter) {
      rows.push_back(&st);
    }
  }

  std::string header3 = "Units:    " + std::to_string(counts.running) + " running";

  if (counts.starting > 0U) {
    header3 += ", " + std::to_string(counts.starting) + " starting";
  }

  if (counts.stopping > 0U) {
    header3 += ", " + std::to_string(counts.stopping) + " stopping";
  }

  header3 += ", " + std::to_string(counts.backoff) + " backoff, " + std::to_string(counts.failed) + " failed, " +
             std::to_string(counts.stopped) + " stopped";
  cli_print_box_header(out, "VLink Launcher Status", {header1, header2, header3}, panel_cols, colorize);

  if (rows.empty()) {
    if (info.phase == "starting" && info.units.empty()) {
      out += "Initializing units...\n";
      return out;
    }

    out += unit_filter.empty() ? "No active units.\n"
                               : ("No unit named '" + cli_sanitize_text(unit_filter) + "' found in instance.\n");
    return out;
  }

  const bool compact_cols = colorize && (panel_cols < 104U);
  size_t w_unit = 12U;
  size_t w_mode = 9U;
  size_t w_grp = 8U;
  size_t w_state = 11U;
  size_t w_pid = 7U;
  size_t w_rst = 9U;
  size_t w_hb = 11U;
  size_t w_lim = 10U;

  for (const auto* st : rows) {
    const size_t name_w = cli_display_width(cli_sanitize_text(st->name));
    const size_t grp_w = st->group.empty() ? 1U : cli_display_width(cli_sanitize_text(st->group));
    const size_t lim_w = st->limit_status.empty() ? 1U : cli_display_width(cli_sanitize_text(st->limit_status));
    w_unit = std::max(w_unit, std::min<size_t>(compact_cols ? 20U : 26U, name_w + 2U));
    w_grp = std::max(w_grp, std::min<size_t>(16U, grp_w + 2U));
    w_pid = std::max(w_pid, (st->pid > 0 ? std::to_string(st->pid).size() : 1U) + 2U);
    w_rst = std::max(w_rst, cli_format_restarts_cell(*st).size() + 2U);
    w_hb = std::max(w_hb, cli_format_heartbeat_cell(*st).size() + 2U);
    w_lim = std::max(w_lim, std::min<size_t>(22U, lim_w + 2U));
  }

  std::string hdr_row = cli_pad_right("UNIT", w_unit) + cli_pad_right("MODE", w_mode);

  if (!compact_cols) {
    hdr_row += cli_pad_right("GROUP", w_grp);
  }

  hdr_row += cli_pad_right("STATE", w_state) + cli_pad_right("PID", w_pid) + cli_pad_right("RESTARTS", w_rst);

  if (!compact_cols) {
    hdr_row += cli_pad_right("HEARTBEAT", w_hb) + cli_pad_right("LIMITS", w_lim);
  }

  hdr_row += "STATUS";

  if (colorize) {
    out += kCliAnsiHeaderBar;
    out += cli_pad_right(cli_clip_plain(hdr_row, panel_cols), panel_cols);
    out += kCliAnsiReset;
    out += '\n';
  } else {
    out += hdr_row;
    out += '\n';
  }

  std::vector<const Launcher::UnitStatus*> alerts;

  for (const auto* st : rows) {
    const std::string pid_str = (st->pid > 0) ? std::to_string(st->pid) : "-";
    const std::string status_str = cli_format_status_cell(*st);
    std::string row_line = cli_pad_right(cli_clip_plain(st->name, w_unit - 2U), w_unit);
    row_line += cli_pad_right(launcher_to_string(st->mode), w_mode);

    if (!compact_cols) {
      const std::string grp_str = st->group.empty() ? "-" : cli_clip_plain(st->group, w_grp - 2U);
      row_line += cli_pad_right(grp_str, w_grp);
    }

    row_line += cli_pad_right(cli_format_state_label(*st, colorize), w_state);
    row_line += cli_pad_right(pid_str, w_pid);
    row_line += cli_pad_right(cli_format_restarts_cell(*st), w_rst);

    if (!compact_cols) {
      const std::string lim_str = st->limit_status.empty() ? "-" : cli_clip_plain(st->limit_status, w_lim - 2U);
      row_line += cli_pad_right(cli_format_heartbeat_cell(*st), w_hb);
      row_line += cli_pad_right(lim_str, w_lim);
    }

    row_line += status_str;
    out += colorize ? cli_clip_ansi(row_line, panel_cols) : row_line;
    out += '\n';

    if (st->state == Launcher::UnitState::kFailed || (st->next_restart_ms >= 0 && !st->manually_stopped) ||
        (!st->last_error.empty() && st->state != Launcher::UnitState::kRunning)) {
      alerts.push_back(st);
    }
  }

  if (!unit_filter.empty() && rows.size() == 1U) {
    const auto& st = *rows[0];
    out += '\n';
    out +=
        colorize ? (std::string(kCliAnsiBold) + "Unit Detail:" + std::string(kCliAnsiReset) + "\n") : "Unit Detail:\n";
    out += "  Host:       " + (st.host_key.empty() ? "-" : cli_sanitize_text(st.host_key)) + "\n";

    if (!st.colocated_units.empty()) {
      out += "  Co-located: " + cli_sanitize_text(launcher_join_strings(st.colocated_units)) +
             " (use *-group commands to control shared host)\n";
    }

    out += "  Required:   " + std::string(st.required ? "yes" : "no") +
           "   Notify Ready: " + std::string(st.notify_ready ? "yes" : "no") +
           "   Exit Code: " + std::to_string(st.exit_code) + "\n";

    if (!st.cgroup_path.empty()) {
      out += "  Cgroup:     " + cli_sanitize_text(st.cgroup_path) + "\n";
    }

    if (!st.last_error.empty()) {
      out += "  Last Error: " + cli_sanitize_text(st.last_error) + "\n";
    }
  }

  if (!alerts.empty()) {
    out += '\n';
    out += colorize ? (std::string(kCliAnsiYellow) + "Alerts / Failures:" + std::string(kCliAnsiReset) + "\n")
                    : "Alerts / Failures:\n";

    for (const auto* st : alerts) {
      std::string mark;

      if (st->state == Launcher::UnitState::kFailed) {
        mark = colorize ? (std::string(kCliAnsiRed) + "✖" + std::string(kCliAnsiReset)) : "!";
      } else {
        mark = colorize ? (std::string(kCliAnsiYellow) + "◐" + std::string(kCliAnsiReset)) : "~";
      }

      out += "  " + mark + " [" + cli_sanitize_text(st->name) + "] ";

      if (!st->last_error.empty()) {
        out += cli_sanitize_text(st->last_error);
      } else {
        out += "state=" + std::string(launcher_to_string(st->state));
      }

      if (st->exit_code != 0) {
        out += " (exit_code=" + std::to_string(st->exit_code) + ")";
      }

      if (st->next_restart_ms >= 0 && !st->manually_stopped) {
        out += " [retry in " + cli_format_duration_compact(st->next_restart_ms) + "]";
      }

      out += '\n';
    }
  }

  cli_append_dag_table(out, info, unit_filter, panel_cols, colorize);

  std::array<const Launcher::LifecycleEvent*, kCliRecentEventCount> recent{};
  const size_t show = cli_recent_events(info, unit_filter, recent);

  if (show > 0U) {
    out += '\n';
    out += colorize ? (std::string(kCliAnsiDim) + "Recent Events (last " + std::to_string(show) +
                       "):" + std::string(kCliAnsiReset) + "\n")
                    : ("Recent Events (last " + std::to_string(show) + "):\n");

    for (size_t i = show; i > 0U; --i) {
      const auto& ev = *recent[i - 1U];
      const std::string ts = (ev.timestamp_ns > 0U) ? Helpers::format_date(ev.timestamp_ns) : "-";
      std::string ev_row = "  " + cli_pad_right(ts, 25U);
      ev_row += cli_pad_right(cli_clip_plain(ev.unit.empty() ? "-" : ev.unit, 16U), 18U);
      ev_row += cli_pad_right(cli_format_event_badge(ev.event, colorize), 21U);
      ev_row += cli_sanitize_text(ev.detail);
      out += colorize ? cli_clip_ansi(ev_row, panel_cols) : ev_row;
      out += '\n';
    }
  }

  return out;
}

std::string cli_render_events_table(const Launcher::InstanceInfo& info, std::string_view unit_filter, size_t last_n,
                                    bool colorize) {
  std::vector<const Launcher::LifecycleEvent*> matched;

  for (const auto& ev : info.events) {
    if (unit_filter.empty() || ev.unit == unit_filter) {
      matched.push_back(&ev);
    }
  }

  const size_t total = matched.size();
  const size_t take = (last_n == 0U || last_n >= total) ? total : last_n;
  std::string out;
  const size_t panel_cols = cli_panel_width(colorize);
  cli_print_box_header(
      out, "VLink Launcher Events",
      {"Instance: " + cli_sanitize_text(info.name) + " (pid=" + std::to_string(info.pid) + ")   Showing: last " +
       std::to_string(take) + " of " + std::to_string(total) +
       " events (filter: " + (unit_filter.empty() ? std::string("all") : cli_sanitize_text(unit_filter)) + ")"},
      panel_cols, colorize);

  if (take == 0U) {
    out += "No lifecycle events recorded yet.\n";
    return out;
  }

  const bool compact = colorize && panel_cols < 108U;
  const bool wrap_detail = colorize && panel_cols < 64U;
  const size_t w_unit = wrap_detail ? 10U : 18U;
  const std::string hdr = cli_pad_right("SEQ", 6U) + (compact ? "" : cli_pad_right("TIMESTAMP (UTC)", 25U)) +
                          cli_pad_right("UNIT", w_unit) + (compact ? "" : cli_pad_right("GROUP", 14U)) +
                          cli_pad_right("EVENT", 21U) + (wrap_detail ? "" : "DETAIL");

  if (colorize) {
    out += kCliAnsiHeaderBar;
    out += cli_pad_right(cli_clip_plain(hdr, panel_cols), panel_cols);
    out += kCliAnsiReset;
    out += '\n';
  } else {
    out += hdr;
    out += '\n';
  }

  for (size_t i = total - take; i < total; ++i) {
    const auto& ev = *matched[i];
    std::string row_line = cli_pad_right(std::to_string(ev.seq), 6U);

    if (!compact) {
      row_line += cli_pad_right((ev.timestamp_ns > 0U) ? Helpers::format_date(ev.timestamp_ns) : "-", 25U);
    }

    row_line += cli_pad_right(cli_clip_plain(ev.unit.empty() ? "-" : ev.unit, w_unit - 2U), w_unit);

    if (!compact) {
      row_line += cli_pad_right(cli_clip_plain(ev.group.empty() ? "-" : ev.group, 12U), 14U);
    }

    row_line += cli_pad_right(cli_format_event_badge(ev.event, colorize), 21U);

    if (wrap_detail && !ev.detail.empty()) {
      out += cli_clip_ansi(row_line, panel_cols);
      out += '\n';
      row_line = "  ";
    }

    row_line += cli_sanitize_text(ev.detail);
    out += colorize ? cli_clip_ansi(row_line, panel_cols) : row_line;
    out += '\n';
  }

  return out;
}

static int cli_run_noninteractive_watch(LauncherClient& client, std::string_view initial_unit_filter,
                                        uint32_t clamped_interval, bool plain_mode, bool json_mode,
                                        const std::atomic<bool>& stop_flag, bool schedulers) {
  MessageLoop watch_loop(MessageLoop::kNormalType);
  (void)watch_loop.async_run();
  Timer watch_sig_timer(40U, Timer::kInfinite);
  watch_sig_timer.attach(&watch_loop);
  watch_sig_timer.start([&watch_loop, &stop_flag]() {
    if VUNLIKELY (stop_flag.load(std::memory_order_acquire)) {
      watch_loop.quit(true);
    }
  });

  struct WatchLoopGuard final {
    MessageLoop& loop;
    Timer& timer;

    ~WatchLoopGuard() {
      timer.stop();
      loop.quit(true);
      loop.wait_for_quit();
    }
  } watch_guard{watch_loop, watch_sig_timer};

  uint64_t snapshot_seq = 0U;

  while (!stop_flag.load(std::memory_order_acquire)) {
    Launcher::InstanceInfo info;
    std::string err;

    const bool ok = client.query(info, 0U, true, (snapshot_seq == 0U) ? 4000U : 2000U, &err);

    if (stop_flag.load(std::memory_order_acquire)) {
      break;
    }

    if (!ok || !cli_validate_unit_filter(info, initial_unit_filter, err)) {
      if (json_mode) {
        nlohmann::json jerr{{"ok", false}, {"error", err}};
        cli_write_stdout(jerr.dump() + "\n");
      } else {
        cli_print_error(err, !plain_mode);
      }

      return 1;
    }

    ++snapshot_seq;

    if (json_mode) {
      const nlohmann::json doc = cli_instance_info_to_json(info, initial_unit_filter, false, schedulers);
      cli_write_stdout(doc.dump() + "\n");
    } else {
      const std::string ts = Helpers::format_date(ElapsedTimer::get_sys_timestamp(ElapsedTimer::kNano));
      std::string snap = "***** Update " + std::to_string(snapshot_seq) + " at " + ts + " (UTC) *****\n";
      snap += cli_render_status_snapshot(info, initial_unit_filter, false, schedulers);
      cli_write_stdout(snap);
    }

    if (watch_loop.wait_for_quit(static_cast<int>(clamped_interval))) {
      break;
    }
  }

  return 0;
}

struct CliTuiGroupRow final {
  std::string name;
  std::string host_key;
  int64_t pid{-1};
  CliUnitCounts counts;
  uint32_t max_restarts_seen{0};
  bool member_match{false};
  std::string limit_status;
  std::vector<std::string_view> members;
};

static void cli_append_tui_ansi_line(std::string& frame, std::string_view line, size_t cols) {
  cli_append_clipped_ansi(frame, line, cols);
  frame += "\033[K\n";
}

static void cli_append_tui_unit_table(std::string& frame, const std::vector<const Launcher::UnitStatus*>& unit_rows,
                                      int start_idx, int end_idx, int selected_idx, std::string_view lower_filter,
                                      bool use_compact, size_t cols, bool emit_header) {
  size_t max_unit_cap = 18U;
  size_t max_grp_cap = 13U;

  if (cols >= 148U) {
    max_unit_cap = 34U;
    max_grp_cap = 22U;
  } else if (cols >= 120U) {
    max_unit_cap = 26U;
    max_grp_cap = 17U;
  }

  size_t w_unit = 18U;
  size_t w_grp = 13U;

  if (max_unit_cap > 18U) {
    for (const auto* st : unit_rows) {
      w_unit = std::max(w_unit, std::min(max_unit_cap, cli_display_width(cli_sanitize_text(st->name)) + 2U));

      if (!use_compact && !st->group.empty()) {
        w_grp = std::max(w_grp, std::min(max_grp_cap, cli_display_width(cli_sanitize_text(st->group)) + 2U));
      }
    }
  }

  if (emit_header) {
    std::string col_hdr = "  " + cli_pad_right("[UNIT]", w_unit) + cli_pad_right("[MODE]", 9U);

    if (!use_compact) {
      col_hdr += cli_pad_right("[GROUP]", w_grp);
    }

    col_hdr += cli_pad_right("[STATE]", 12U) + cli_pad_right("[PID]", 9U) + cli_pad_right("[RESTARTS]", 10U);

    if (!use_compact) {
      col_hdr += cli_pad_right("[HEARTBEAT]", 13U) + cli_pad_right("[LIMITS]", 18U);
    }

    col_hdr += "[STATUS]";
    const std::string hdr_bar = std::string(kCliAnsiHeaderBar) + cli_pad_right(cli_clip_plain(col_hdr, cols), cols) +
                                std::string(kCliAnsiReset);
    cli_append_tui_ansi_line(frame, hdr_bar, cols);
  }

  for (int i = start_idx; i < end_idx; ++i) {
    const auto& st = *unit_rows[static_cast<size_t>(i)];
    const bool selected = (i == selected_idx);
    const std::string pid_str = (st.pid > 0) ? cli_clip_plain(std::to_string(st.pid), 7U) : "-";
    const std::string rst_str = cli_clip_plain(cli_format_restarts_cell(st), 8U);
    const std::string unit_cell = cli_highlight_match(cli_clip_plain(st.name, w_unit - 2U), lower_filter, !selected);
    std::string line = selected ? "▶ " : "  ";
    line += cli_pad_right(unit_cell, w_unit);
    line += cli_pad_right(launcher_to_string(st.mode), 9U);

    if (!use_compact) {
      const std::string grp_cell = cli_highlight_match(cli_clip_plain(st.group.empty() ? "-" : st.group, w_grp - 2U),
                                                       lower_filter, !selected && !st.group.empty());
      line += cli_pad_right(grp_cell, w_grp);
    }

    line += cli_pad_right(cli_format_state_label(st, !selected), 12U);
    line += cli_pad_right(pid_str, 9U);
    line += cli_pad_right(rst_str, 10U);

    if (!use_compact) {
      line += cli_pad_right(cli_clip_plain(cli_format_heartbeat_cell(st), 11U), 13U);
      line += cli_pad_right(cli_clip_plain(st.limit_status.empty() ? "-" : st.limit_status, 16U), 18U);
    }

    const size_t used_w = cli_display_width(line);

    if (cols > used_w + 1U) {
      line += cli_clip_plain(cli_format_status_cell(st), cols - used_w);
    }

    if (selected) {
      cli_append_tui_ansi_line(
          frame,
          std::string(kCliAnsiSelectRow) + cli_pad_right(cli_clip_plain(line, cols), cols) + std::string(kCliAnsiReset),
          cols);
    } else {
      cli_append_tui_ansi_line(frame, line, cols);
    }
  }
}

static void cli_append_tui_group_table(std::string& frame, const std::vector<CliTuiGroupRow>& group_rows, int start_idx,
                                       int end_idx, int selected_idx, std::string_view lower_filter, bool use_compact,
                                       size_t cols, bool emit_header) {
  const size_t max_grp_cap = (cols >= 140U) ? 28U : 18U;
  const size_t max_host_cap = (cols >= 140U) ? 30U : 20U;
  size_t w_grp = 18U;
  size_t w_host = 20U;

  if (cols >= 140U) {
    for (const auto& g : group_rows) {
      w_grp = std::max(w_grp, std::min(max_grp_cap, cli_display_width(cli_sanitize_text(g.name)) + 2U));
      w_host = std::max(w_host, std::min(max_host_cap, cli_display_width(cli_sanitize_text(g.host_key)) + 2U));
    }
  }

  if (emit_header) {
    std::string col_hdr = "  " + cli_pad_right("[GROUP]", w_grp) + cli_pad_right("[HOST]", w_host) +
                          cli_pad_right("[PID]", 9U) + cli_pad_right("[SUMMARY]", 22U);

    if (!use_compact) {
      col_hdr += cli_pad_right("[LIMITS]", 18U);
    }

    col_hdr += "[MEMBERS]";
    const std::string hdr_bar = std::string(kCliAnsiHeaderBar) + cli_pad_right(cli_clip_plain(col_hdr, cols), cols) +
                                std::string(kCliAnsiReset);
    cli_append_tui_ansi_line(frame, hdr_bar, cols);
  }

  for (int i = start_idx; i < end_idx; ++i) {
    const auto& g = group_rows[static_cast<size_t>(i)];
    const bool selected = (i == selected_idx);
    const std::string pid_str = (g.pid > 0) ? cli_clip_plain(std::to_string(g.pid), 7U) : "-";
    const std::string summary = std::to_string(g.counts.running) + "/" + std::to_string(g.members.size()) + " run" +
                                (g.counts.failed > 0U ? (", " + std::to_string(g.counts.failed) + " fail") : "") +
                                (g.counts.backoff > 0U ? (", " + std::to_string(g.counts.backoff) + " backoff") : "");
    const std::string grp_cell = cli_highlight_match(cli_clip_plain(g.name, w_grp - 2U), lower_filter, !selected);

    std::string line = selected ? "▶ " : "  ";
    line += cli_pad_right(grp_cell, w_grp);
    line += cli_pad_right(cli_clip_plain(g.host_key.empty() ? "-" : g.host_key, w_host - 2U), w_host);
    line += cli_pad_right(pid_str, 9U);
    line += cli_pad_right(cli_clip_plain(summary, 20U), 22U);

    if (!use_compact) {
      line += cli_pad_right(cli_clip_plain(g.limit_status.empty() ? "-" : g.limit_status, 16U), 18U);
    }

    const size_t used_w = cli_display_width(line);

    if (cols > used_w + 1U) {
      line += cli_clip_plain(launcher_join_strings(g.members), cols - used_w);
    }

    if (selected) {
      cli_append_tui_ansi_line(
          frame,
          std::string(kCliAnsiSelectRow) + cli_pad_right(cli_clip_plain(line, cols), cols) + std::string(kCliAnsiReset),
          cols);
    } else {
      cli_append_tui_ansi_line(frame, line, cols);
    }
  }
}

static void cli_append_tui_detail_section(std::string& frame, const Launcher::InstanceInfo& info, bool group_view,
                                          int selected_idx, const std::vector<const Launcher::UnitStatus*>& unit_rows,
                                          const std::vector<CliTuiGroupRow>& group_rows, size_t cols) {
  if (!group_view && selected_idx >= 0 && selected_idx < static_cast<int>(unit_rows.size())) {
    const auto& st = *unit_rows[static_cast<size_t>(selected_idx)];
    std::string d1_plain = st.name + "  host=" + (st.host_key.empty() ? "-" : st.host_key) +
                           "  pid=" + (st.pid > 0 ? std::to_string(st.pid) : "-") +
                           "  exit=" + std::to_string(st.exit_code);

    if (!st.colocated_units.empty()) {
      d1_plain += "  co-located(" + std::to_string(st.colocated_units.size()) + " siblings)";
    }

    const size_t d1_avail = (cols > 8U) ? (cols - 8U) : 8U;
    cli_append_tui_ansi_line(
        frame, std::string(kCliAnsiCyan) + "Detail: " + std::string(kCliAnsiReset) + cli_clip_plain(d1_plain, d1_avail),
        cols);
    std::string d2 =
        "  watchdog=" + cli_format_heartbeat_cell(st) + "  limits=" + (st.limit_status.empty() ? "-" : st.limit_status);

    for (const auto& d : info.dag_tasks) {
      if (d.name == st.name) {
        d2 += "  dag=" + cli_format_us_compact(d.last_us) + "/" + cli_format_us_compact(d.max_us);

        if (d.budget_ms > 0U) {
          d2 += " (budget " + std::to_string(d.budget_ms) + "ms)";
        }

        break;
      }
    }

    d2 += "  last_error=" + (st.last_error.empty() ? "-" : cli_sanitize_text(st.last_error));
    cli_append_tui_ansi_line(frame, cli_clip_plain(d2, cols), cols);
  } else if (group_view && selected_idx >= 0 && selected_idx < static_cast<int>(group_rows.size())) {
    const auto& g = group_rows[static_cast<size_t>(selected_idx)];
    cli_append_tui_ansi_line(
        frame,
        cli_clip_plain("Group Detail: " + g.name + "  host=" + (g.host_key.empty() ? "-" : g.host_key) + "  members=" +
                           std::to_string(g.members.size()) + "  running=" + std::to_string(g.counts.running),
                       cols),
        cols);
    cli_append_tui_ansi_line(
        frame, cli_clip_plain("  Press [s] Start Group  [x] Stop Group  [r] Restart Group  [g] Back to Units", cols),
        cols);
  } else {
    cli_append_tui_ansi_line(frame, "Detail: (select a row with ↑/↓)", cols);
    cli_append_tui_ansi_line(frame, "", cols);
  }
}

static constexpr uint32_t kTuiRecentEventCount = 3U;

static void cli_append_tui_events_section(std::string& frame, const Launcher::InstanceInfo& info,
                                          std::string_view sel_unit_name, size_t cols) {
  std::array<const Launcher::LifecycleEvent*, kTuiRecentEventCount> recent{};
  const size_t show_ev = cli_recent_events(info, sel_unit_name, recent);
  std::string hdr = std::string(kCliAnsiDim) + "Events";

  if (!sel_unit_name.empty()) {
    hdr.append(" (").append(cli_sanitize_text(sel_unit_name)).append(")");
  }

  hdr.append(":").append(kCliAnsiReset);
  cli_append_tui_ansi_line(frame, hdr, cols);

  for (size_t i = show_ev; i > 0U; --i) {
    const auto& ev = *recent[i - 1U];
    const std::string ts = (ev.timestamp_ns > 0U) ? Helpers::format_date(ev.timestamp_ns) : "-";
    const std::string ev_line = "  " + ts + "  " +
                                cli_pad_right(cli_clip_plain(ev.unit.empty() ? "-" : ev.unit, 14U), 16U) +
                                cli_pad_right(cli_clip_plain(ev.event, 17U), 19U) + cli_sanitize_text(ev.detail);
    cli_append_tui_ansi_line(frame, cli_clip_plain(ev_line, cols), cols);
  }

  for (size_t pad = show_ev; pad < recent.size(); ++pad) {
    cli_append_tui_ansi_line(frame, "", cols);
  }
}

static std::string cli_format_tui_filter_row(std::string_view keyword, size_t item_count, size_t inner_w) {
  const std::string cnt = std::to_string(item_count);
  const std::string suffix = (inner_w >= 28U) ? ("_   (" + cnt + " matched)") : ("_ (" + cnt + ")");
  const std::string clean_kw = cli_sanitize_text(keyword);
  const size_t suffix_w = cli_display_width(suffix);

  if (inner_w <= 2U + suffix_w) {
    return cli_clip_plain("> " + clean_kw + "_", inner_w);
  }

  const size_t budget = inner_w - 2U - suffix_w;

  size_t remaining = cli_display_width(clean_kw);

  if (remaining <= budget) {
    return "> " + clean_kw + suffix;
  }

  size_t off = 0U;

  while (off < clean_kw.size()) {
    size_t next = off;
    const size_t width = cli_utf8_step_width(clean_kw, next);

    if (width > 0U && remaining < budget) {
      break;
    }

    remaining -= width;
    off = next;
  }

  return "> …" + clean_kw.substr(off) + suffix;
}

static size_t cli_tui_modal_box_width(size_t cols) noexcept {
  return (cols > 8U) ? std::min<size_t>(cols - 2U, 100U) : std::min<size_t>(cols, 6U);
}

static void cli_append_tui_modal_box(std::string& frame, std::string_view title, const std::vector<std::string>& rows,
                                     size_t cols) {
  const size_t box_w = cli_tui_modal_box_width(cols);
  const std::string lead = (cols > box_w + 1U) ? "  " : "";
  const size_t inner_w = (box_w > 4U) ? (box_w - 4U) : 1U;
  const std::string clean_title = (box_w > 10U) ? cli_clip_plain(title, box_w - 9U) : cli_clip_plain(title, inner_w);
  const std::string top_b = "┌──[ " + clean_title + " ]";
  const size_t top_w = cli_display_width(top_b);
  const size_t fill_b = (box_w > top_w + 1U) ? (box_w - top_w - 1U) : 1U;
  cli_append_tui_ansi_line(
      frame,
      lead + std::string(kCliAnsiModal) + top_b + cli_repeat_rule(fill_b, true) + "┐" + std::string(kCliAnsiReset),
      cols);

  for (const auto& m_row : rows) {
    cli_append_tui_ansi_line(frame,
                             lead + std::string(kCliAnsiModal) + "│ " +
                                 cli_pad_right(cli_clip_plain(m_row, inner_w), inner_w) + " │" +
                                 std::string(kCliAnsiReset),
                             cols);
  }

  cli_append_tui_ansi_line(frame,
                           lead + std::string(kCliAnsiModal) + "└" +
                               cli_repeat_rule(box_w > 2U ? (box_w - 2U) : 1U, true) + "┘" + std::string(kCliAnsiReset),
                           cols);
}

enum class CliTuiStateFilter : uint8_t { kAll = 0, kUnhealthy = 1, kRunning = 2, kStopped = 3 };
enum class CliTuiSortMode : uint8_t { kManifest = 0, kState = 1, kName = 2, kRestarts = 3 };

static bool cli_contains_ci_lower(std::string_view haystack, std::string_view lower_needle) {
  if (lower_needle.empty()) {
    return true;
  }

  if (haystack.size() < lower_needle.size()) {
    return false;
  }

  const size_t limit = haystack.size() - lower_needle.size();

  for (size_t i = 0U; i <= limit; ++i) {
    bool matched = true;

    for (size_t j = 0U; j < lower_needle.size(); ++j) {
      const auto ch = static_cast<char>(std::tolower(static_cast<unsigned char>(haystack[i + j])));

      if (ch != lower_needle[j]) {
        matched = false;
        break;
      }
    }

    if (matched) {
      return true;
    }
  }

  return false;
}

static std::vector<const Launcher::UnitStatus*> cli_tui_unit_rows(const Launcher::InstanceInfo& info,
                                                                  CliTuiStateFilter state_filter,
                                                                  CliTuiSortMode sort_mode,
                                                                  std::string_view locked_unit,
                                                                  std::string_view lower_filter) {
  std::vector<const Launcher::UnitStatus*> unit_rows;

  for (const auto& st : info.units) {
    const bool is_backoff = (st.next_restart_ms >= 0 && !st.manually_stopped);
    bool state_ok = true;

    if (state_filter == CliTuiStateFilter::kUnhealthy) {
      state_ok = (st.state == Launcher::UnitState::kFailed || is_backoff);
    } else if (state_filter == CliTuiStateFilter::kRunning) {
      state_ok = (st.state == Launcher::UnitState::kRunning);
    } else if (state_filter == CliTuiStateFilter::kStopped) {
      state_ok = (st.state == Launcher::UnitState::kStopped && !is_backoff);
    }

    if (!state_ok) {
      continue;
    }

    if (!locked_unit.empty() && st.name != locked_unit) {
      continue;
    }

    if (!lower_filter.empty() && !cli_contains_ci_lower(st.name, lower_filter) &&
        !cli_contains_ci_lower(st.group, lower_filter) && !cli_contains_ci_lower(st.host_key, lower_filter) &&
        !cli_contains_ci_lower(st.last_error, lower_filter)) {
      continue;
    }

    unit_rows.push_back(&st);
  }

  if (sort_mode == CliTuiSortMode::kName) {
    std::stable_sort(unit_rows.begin(), unit_rows.end(),
                     [](const Launcher::UnitStatus* a, const Launcher::UnitStatus* b) { return a->name < b->name; });
  } else if (sort_mode == CliTuiSortMode::kRestarts) {
    std::stable_sort(unit_rows.begin(), unit_rows.end(),
                     [](const Launcher::UnitStatus* a, const Launcher::UnitStatus* b) {
                       return a->restart_count > b->restart_count;
                     });
  } else if (sort_mode == CliTuiSortMode::kState) {
    auto rank = [](const Launcher::UnitStatus* u) -> int {
      if (u->state == Launcher::UnitState::kFailed) {
        return 0;
      }

      if (u->next_restart_ms >= 0 && !u->manually_stopped) {
        return 1;
      }

      if (u->state == Launcher::UnitState::kRunning) {
        return 2;
      }

      return 3;
    };
    std::stable_sort(
        unit_rows.begin(), unit_rows.end(),
        [&rank](const Launcher::UnitStatus* a, const Launcher::UnitStatus* b) { return rank(a) < rank(b); });
  }

  return unit_rows;
}

static std::vector<CliTuiGroupRow> cli_tui_group_rows(const Launcher::InstanceInfo& info,
                                                      CliTuiStateFilter state_filter, CliTuiSortMode sort_mode,
                                                      std::string_view locked_unit, std::string_view lower_filter) {
  std::vector<CliTuiGroupRow> group_rows;
  std::map<std::string_view, size_t> group_indices;

  for (const auto& st : info.units) {
    if (st.group.empty()) {
      continue;
    }

    const auto [it, inserted] = group_indices.try_emplace(st.group, group_rows.size());

    if (inserted) {
      group_rows.emplace_back().name = st.group;
    }

    auto& gr = group_rows[it->second];
    gr.counts.add(st);
    gr.members.push_back(st.name);

    if (!lower_filter.empty() && !gr.member_match) {
      gr.member_match =
          cli_contains_ci_lower(st.name, lower_filter) || cli_contains_ci_lower(st.host_key, lower_filter);
    }

    gr.max_restarts_seen = std::max(gr.max_restarts_seen, st.restart_count);

    if (gr.members.size() == 1U) {
      gr.host_key = st.host_key;
    }

    if (gr.host_key != st.host_key || (gr.pid > 0 && st.pid > 0 && gr.pid != st.pid)) {
      gr.host_key = "mixed";
      gr.pid = -1;
      gr.limit_status.clear();
    } else if (gr.pid <= 0 && st.pid > 0) {
      gr.pid = st.pid;
      gr.limit_status = st.limit_status;
    }
  }

  const auto exclude = [state_filter, locked_unit, lower_filter](const CliTuiGroupRow& g) {
    if ((state_filter == CliTuiStateFilter::kUnhealthy && g.counts.failed == 0U && g.counts.backoff == 0U) ||
        (state_filter == CliTuiStateFilter::kRunning && g.counts.running == 0U) ||
        (state_filter == CliTuiStateFilter::kStopped && g.counts.stopped != g.members.size())) {
      return true;
    }

    if (!locked_unit.empty() && std::find(g.members.begin(), g.members.end(), locked_unit) == g.members.end()) {
      return true;
    }

    return !lower_filter.empty() && !g.member_match && !cli_contains_ci_lower(g.name, lower_filter) &&
           !cli_contains_ci_lower(g.host_key, lower_filter);
  };
  group_rows.erase(std::remove_if(group_rows.begin(), group_rows.end(), exclude), group_rows.end());

  if (sort_mode == CliTuiSortMode::kName) {
    std::stable_sort(group_rows.begin(), group_rows.end(),
                     [](const CliTuiGroupRow& a, const CliTuiGroupRow& b) { return a.name < b.name; });
  } else if (sort_mode == CliTuiSortMode::kRestarts) {
    std::stable_sort(group_rows.begin(), group_rows.end(), [](const CliTuiGroupRow& a, const CliTuiGroupRow& b) {
      return a.max_restarts_seen > b.max_restarts_seen;
    });
  } else if (sort_mode == CliTuiSortMode::kState) {
    auto grank = [](const CliTuiGroupRow& g) -> int {
      if (g.counts.failed > 0U) {
        return 0;
      }

      if (g.counts.backoff > 0U) {
        return 1;
      }

      if (g.counts.running > 0U) {
        return 2;
      }

      return 3;
    };
    std::stable_sort(group_rows.begin(), group_rows.end(),
                     [&grank](const CliTuiGroupRow& a, const CliTuiGroupRow& b) { return grank(a) < grank(b); });
  }

  return group_rows;
}

int cli_run_interactive_status_tui(const std::string& target, std::string_view initial_unit_filter,
                                   uint32_t initial_interval_ms, bool plain_mode, bool json_mode,
                                   const Launcher::TransportConfig& transport, bool schedulers) {
  static std::atomic<bool> g_tui_stop{false};
  g_tui_stop.store(false, std::memory_order_release);

  Utils::register_terminate_signal(
      [](int sig) {
        (void)sig;
        g_tui_stop.store(true, std::memory_order_release);
      },
      false, false);

  struct SignalCleanup final {
    ~SignalCleanup() { Utils::register_terminate_signal(nullptr, false, false); }
  } sig_cleanup;

  const uint32_t clamped_interval = std::clamp(initial_interval_ms, 100U, 60000U);
  LauncherClient client(target, transport);

  const bool interactive = !json_mode && !plain_mode && cli_use_color(false, false) && cli_stdin_is_tty();

  if (!interactive) {
    return cli_run_noninteractive_watch(client, initial_unit_filter, clamped_interval, plain_mode, json_mode,
                                        g_tui_stop, schedulers);
  }

  enum class ModalKind : uint8_t { kNone = 0, kConfirm = 1, kFilter = 2, kHelp = 3 };

  struct VisibleRowMeta final {
    std::string name;
    std::string group;
    size_t colocated_count{0U};
  };

  struct TuiState final {
    std::mutex mtx;
    ConditionVariable cv;
    bool quit{false};
    bool dirty{true};
    bool force_refresh{false};
    bool paused{false};
    bool group_view{false};
    bool scheduler_view{false};
    bool show_detail{false};
    bool show_events{false};
    bool compact{false};
    CliTuiStateFilter state_filter{CliTuiStateFilter::kAll};
    CliTuiSortMode sort_mode{CliTuiSortMode::kManifest};
    ModalKind modal{ModalKind::kNone};
    Launcher::ControlOp confirm_op{Launcher::ControlOp::kStopUnit};
    std::string confirm_target;
    std::string confirm_prompt;
    std::string locked_unit;
    std::string filter_keyword;
    std::string selected_name;
    bool unselect_manual{false};
    int selected_idx{0};
    int page{0};
    int last_page_size{10};
    int last_rows_total{28};
    uint32_t interval_ms{500U};
    bool action_in_flight{false};
    std::string toast_text;
    std::string toast_color;
    ElapsedTimer toast_timer;
    bool has_toast{false};
    std::vector<VisibleRowMeta> visible_rows;

    void reset_selection() {
      visible_rows.clear();
      selected_name.clear();
      unselect_manual = false;
      selected_idx = 0;
      page = 0;
    }

    [[nodiscard]] int drawer_height() const noexcept {
      if (scheduler_view) {
        return show_detail && selected_idx >= 0 ? 5 : 0;
      }

      return (show_detail || show_events) ? (1 + (show_detail ? 2 : 0) + (show_events ? 4 : 0)) : 0;
    }
  } tui;

  static constexpr uint32_t kIntervalSteps[] = {200U, 500U, 1000U, 2000U, 5000U};
  tui.interval_ms = clamped_interval;
  tui.scheduler_view = schedulers;
  tui.show_detail = schedulers;

  if (!initial_unit_filter.empty()) {
    tui.locked_unit = std::string(initial_unit_filter);
    tui.show_detail = true;
  }

  MessageLoop act_loop(MessageLoop::kNormalType);
  (void)act_loop.async_run();
  Timer sig_timer(40U, Timer::kInfinite);
  sig_timer.attach(&act_loop);
  sig_timer.start([&tui]() {
    if VUNLIKELY (g_tui_stop.load(std::memory_order_acquire)) {
      {
        std::lock_guard lock(tui.mtx);
        tui.quit = true;
        tui.dirty = true;
      }

      tui.cv.notify_all();
    }
  });

  auto dispatch_action = [&client, &tui, &act_loop](Launcher::ControlOp op, std::string name,
                                                    const std::string& label) {
    if (tui.action_in_flight) {
      tui.has_toast = true;
      (void)tui.toast_timer.restart();
      tui.toast_color = std::string(kCliAnsiYellow);
      tui.toast_text = "[WAIT] Another control operation is already running...";
      return;
    }

    tui.action_in_flight = true;
    tui.has_toast = true;
    (void)tui.toast_timer.restart();
    tui.toast_color = std::string(kCliAnsiYellow);
    tui.toast_text = "◐ " + label + " '" + name + "'...";

    if VUNLIKELY (!act_loop.post_task([&client, &tui, op, name = std::move(name)]() {
                    ElapsedTimer elapsed;
                    elapsed.start();
                    Launcher::ControlResult res;
                    const bool ok = client.control(op, name, res);

                    {
                      std::lock_guard lock(tui.mtx);
                      tui.action_in_flight = false;
                      tui.has_toast = true;
                      (void)tui.toast_timer.restart();

                      if (ok) {
                        tui.toast_color = std::string(kCliAnsiGreen);
                        tui.toast_text = "[OK]  " + res.message + " (" + std::to_string(elapsed.get()) + "ms)";
                      } else {
                        tui.toast_color = std::string(kCliAnsiRed);

                        if (res.code == "COLOCATED_UNIT") {
                          tui.toast_text = "[ERR] Co-located unit (press [g] for Group view): " + res.message;
                        } else {
                          tui.toast_text = "[ERR] " + res.message;

                          if (!res.hint.empty()) {
                            tui.toast_text += " · " + res.hint;
                          }
                        }
                      }

                      tui.dirty = true;
                      tui.force_refresh = true;
                    }

                    tui.cv.notify_all();
                  })) {
      tui.action_in_flight = false;
      tui.toast_color = std::string(kCliAnsiRed);
      tui.toast_text = "[ERR] Failed to dispatch control action.";
    }
  };

  struct TuiGuards final {
    MessageLoop& act_loop_ref;
    Timer& sig_timer_ref;
    bool cursor_hidden{true};

    TuiGuards(MessageLoop& loop_ref, Timer& timer_ref) : act_loop_ref(loop_ref), sig_timer_ref(timer_ref) {
      VLINK_TERM_OUT << "\033[?25l" << TerminalStream::flush_manip;
    }

    void restore_cursor(bool trailing_newline) noexcept {
      if (!cursor_hidden) {
        return;
      }

      cursor_hidden = false;
      VLINK_TERM_OUT << (trailing_newline ? "\033[0m\033[?25h\n" : "\033[0m\033[?25h") << TerminalStream::flush_manip;
    }

    ~TuiGuards() {
      Utils::stop_detect_keyboard();
      sig_timer_ref.stop();
      act_loop_ref.quit();
      act_loop_ref.wait_for_quit();
      restore_cursor(true);
    }

    VLINK_DISALLOW_COPY_AND_ASSIGN(TuiGuards)
  } guards(act_loop, sig_timer);

  Utils::start_detect_keyboard(
      [&tui, &dispatch_action](const std::string& key) {
        {
          std::lock_guard lock(tui.mtx);

          if (tui.modal == ModalKind::kFilter) {
            if (key == "esc") {
              tui.filter_keyword.clear();
              tui.reset_selection();
              tui.modal = ModalKind::kNone;
            } else if (key == "enter") {
              tui.modal = ModalKind::kNone;
            } else if (key == "backspace") {
              while (!tui.filter_keyword.empty() &&
                     (static_cast<unsigned char>(tui.filter_keyword.back()) & 0xC0U) == 0x80U) {
                tui.filter_keyword.pop_back();
              }

              if (!tui.filter_keyword.empty()) {
                tui.filter_keyword.pop_back();
              }

              tui.reset_selection();
            } else if (((key.size() == 1U && static_cast<unsigned char>(key[0]) >= 0x20U &&
                         static_cast<unsigned char>(key[0]) < 0x7FU) ||
                        (!key.empty() && static_cast<unsigned char>(key[0]) >= 0x80U)) &&
                       tui.filter_keyword.size() + key.size() <= 64U) {
              tui.filter_keyword.append(key);
              tui.reset_selection();
            }

            tui.dirty = true;
          } else if (tui.modal == ModalKind::kConfirm) {
            if (key == "y" || key == "enter") {
              const Launcher::ControlOp op = tui.confirm_op;
              tui.modal = ModalKind::kNone;
              tui.confirm_prompt.clear();
              const bool is_start = (op == Launcher::ControlOp::kStartUnit || op == Launcher::ControlOp::kStartGroup);
              const bool is_stop = (op == Launcher::ControlOp::kStopUnit || op == Launcher::ControlOp::kStopGroup);
              const bool is_grp = (op == Launcher::ControlOp::kStartGroup || op == Launcher::ControlOp::kStopGroup ||
                                   op == Launcher::ControlOp::kRestartGroup);
              std::string label = "Restarting ";

              if (is_start) {
                label = "Starting ";
              } else if (is_stop) {
                label = "Stopping ";
              }

              label += is_grp ? "group" : "unit";
              dispatch_action(op, std::move(tui.confirm_target), label);
            } else if (key == "n" || key == "esc" || key == "q") {
              tui.modal = ModalKind::kNone;
              tui.confirm_prompt.clear();
            }

            tui.dirty = true;
          } else if (tui.modal == ModalKind::kHelp) {
            if (key == "esc" || key == "?" || key == "h" || key == "q" || key == "enter") {
              tui.modal = ModalKind::kNone;
              tui.dirty = true;
            }
          } else {
            if (key == "q") {
              tui.quit = true;
            } else if (key == "esc") {
              if (tui.show_detail || tui.show_events) {
                tui.show_detail = false;
                tui.show_events = false;
              } else if (tui.has_toast) {
                tui.has_toast = false;
              } else if (!tui.filter_keyword.empty()) {
                tui.filter_keyword.clear();
                tui.reset_selection();
              } else if (!tui.locked_unit.empty()) {
                tui.locked_unit.clear();
                tui.reset_selection();
              } else {
                tui.quit = true;
              }
            } else if (key == "up" || key == "k") {
              tui.unselect_manual = false;
              const int vis_n = static_cast<int>(tui.visible_rows.size());

              if (tui.selected_idx > 0 && tui.selected_idx < vis_n) {
                --tui.selected_idx;
              } else if (tui.selected_idx < 0 && vis_n > 0) {
                const int page_end = std::min(vis_n, (tui.page + 1) * std::max(1, tui.last_page_size)) - 1;
                tui.selected_idx = std::clamp(page_end, 0, vis_n - 1);
              } else if (vis_n > 0) {
                tui.selected_idx = 0;
              }

              if (tui.selected_idx >= 0 && tui.selected_idx < vis_n) {
                tui.selected_name = tui.visible_rows[static_cast<size_t>(tui.selected_idx)].name;
              }
            } else if (key == "down" || key == "j") {
              tui.unselect_manual = false;
              const int vis_n = static_cast<int>(tui.visible_rows.size());

              if (tui.selected_idx < 0 && vis_n > 0) {
                const int page_start = tui.page * std::max(1, tui.last_page_size);
                tui.selected_idx = std::clamp(page_start, 0, vis_n - 1);
              } else if (tui.selected_idx + 1 < vis_n) {
                ++tui.selected_idx;
              }

              if (tui.selected_idx >= 0 && tui.selected_idx < vis_n) {
                tui.selected_name = tui.visible_rows[static_cast<size_t>(tui.selected_idx)].name;
              }
            } else if (key == "home") {
              tui.unselect_manual = false;
              tui.selected_idx = 0;
              tui.page = 0;

              if (!tui.visible_rows.empty()) {
                tui.selected_name = tui.visible_rows.front().name;
              }
            } else if (key == "end") {
              tui.unselect_manual = false;

              if (!tui.visible_rows.empty()) {
                tui.selected_idx = static_cast<int>(tui.visible_rows.size()) - 1;
                tui.selected_name = tui.visible_rows.back().name;
              }
            } else if (key == "left" || key == "pgup") {
              if (tui.selected_idx >= 0 && !tui.visible_rows.empty()) {
                tui.selected_idx = std::max(0, tui.selected_idx - tui.last_page_size);
                tui.selected_name = tui.visible_rows[static_cast<size_t>(tui.selected_idx)].name;
              } else if (tui.page > 0) {
                --tui.page;
              }
            } else if (key == "right" || key == "pgdown") {
              if (tui.selected_idx >= 0 && !tui.visible_rows.empty()) {
                const int max_idx = static_cast<int>(tui.visible_rows.size()) - 1;
                tui.selected_idx = std::min(max_idx, tui.selected_idx + tui.last_page_size);
                tui.selected_name = tui.visible_rows[static_cast<size_t>(tui.selected_idx)].name;
              } else {
                ++tui.page;
              }
            } else if (key == "z") {
              tui.selected_idx = -1;
              tui.selected_name.clear();
              tui.unselect_manual = true;
            } else if (key == "t") {
              tui.scheduler_view = !tui.scheduler_view;
              tui.show_events = false;
              tui.show_detail = tui.scheduler_view || !tui.locked_unit.empty();
              tui.reset_selection();
            } else if (!tui.scheduler_view && key == "g") {
              tui.group_view = !tui.group_view;
              tui.reset_selection();
            } else if (key == "enter" || key == "d" || (!tui.scheduler_view && key == "e")) {
              if (!tui.scheduler_view && key == "enter") {
                const bool next = !(tui.show_detail && tui.show_events);
                tui.show_detail = next;
                tui.show_events = next;
              } else if (key != "e") {
                tui.show_detail = !tui.show_detail;
              } else {
                tui.show_events = !tui.show_events;
              }

              const int req_drawer = tui.drawer_height();

              if (req_drawer > 0 && tui.last_rows_total < 8 + req_drawer) {
                tui.has_toast = true;
                (void)tui.toast_timer.restart();
                tui.toast_color = std::string(kCliAnsiYellow);
                tui.toast_text = "Terminal too short for drawer (need >= " + std::to_string(8 + req_drawer) + " rows).";
              }
            } else if (key == "/" || key == "i") {
              tui.modal = ModalKind::kFilter;
            } else if (!tui.scheduler_view && key == "f") {
              tui.state_filter = static_cast<CliTuiStateFilter>((static_cast<uint8_t>(tui.state_filter) + 1U) % 4U);
              tui.reset_selection();
            } else if (!tui.scheduler_view && key == "o") {
              tui.sort_mode = static_cast<CliTuiSortMode>((static_cast<uint8_t>(tui.sort_mode) + 1U) % 4U);
            } else if (!tui.scheduler_view && key == "c") {
              tui.compact = !tui.compact;
            } else if (key == "+" || key == "=") {
              const auto* it = std::lower_bound(std::begin(kIntervalSteps), std::end(kIntervalSteps), tui.interval_ms);

              if (it != std::begin(kIntervalSteps)) {
                tui.interval_ms = *(it - 1);
              }
            } else if (key == "-") {
              const auto* it = std::upper_bound(std::begin(kIntervalSteps), std::end(kIntervalSteps), tui.interval_ms);

              if (it != std::end(kIntervalSteps)) {
                tui.interval_ms = *it;
              }
            } else if (key == " ") {
              tui.paused = !tui.paused;
            } else if (key == "." || key == "u") {
              tui.force_refresh = true;
            } else if (key == "?" || key == "h") {
              tui.modal = ModalKind::kHelp;
            } else if (!tui.scheduler_view && (key == "s" || key == "x" || key == "r")) {
              if (tui.selected_idx < 0 || tui.selected_idx >= static_cast<int>(tui.visible_rows.size())) {
                tui.has_toast = true;
                (void)tui.toast_timer.restart();
                tui.toast_color = std::string(kCliAnsiYellow);
                tui.toast_text = "Select a row with ↑/↓ first.";
              } else {
                const auto& sel = tui.visible_rows[static_cast<size_t>(tui.selected_idx)];

                if (!tui.group_view && sel.colocated_count > 0U && !sel.group.empty()) {
                  std::string verb = "Restart";

                  if (key == "s") {
                    tui.confirm_op = Launcher::ControlOp::kStartGroup;
                    verb = "Start";
                  } else if (key == "x") {
                    tui.confirm_op = Launcher::ControlOp::kStopGroup;
                    verb = "Stop";
                  } else {
                    tui.confirm_op = Launcher::ControlOp::kRestartGroup;
                  }

                  tui.confirm_target = sel.group;
                  tui.confirm_prompt = verb + " group '" + cli_clip_plain(sel.group, 24U) + "'? Unit '" +
                                       cli_clip_plain(sel.name, 24U) + "' shares its host.";
                  tui.modal = ModalKind::kConfirm;
                } else if (key == "s") {
                  const Launcher::ControlOp op =
                      tui.group_view ? Launcher::ControlOp::kStartGroup : Launcher::ControlOp::kStartUnit;
                  dispatch_action(op, sel.name, tui.group_view ? "Starting group" : "Starting unit");
                } else {
                  const bool is_stop = (key == "x");

                  if (tui.group_view) {
                    tui.confirm_op = is_stop ? Launcher::ControlOp::kStopGroup : Launcher::ControlOp::kRestartGroup;
                  } else {
                    tui.confirm_op = is_stop ? Launcher::ControlOp::kStopUnit : Launcher::ControlOp::kRestartUnit;
                  }

                  tui.confirm_target = sel.name;
                  tui.confirm_prompt.clear();
                  tui.modal = ModalKind::kConfirm;
                }
              }
            }

            tui.dirty = true;
          }
        }

        tui.cv.notify_all();
      },
      20);

  Launcher::InstanceInfo info;
  bool have_info = false;
  bool validated_initial_unit = initial_unit_filter.empty();
  bool first_frame = true;
  int last_cols = 0;
  int last_rows_total = 0;
  ElapsedTimer poll_timer;
  poll_timer.start();
  CliProgressGuard connect_progress("Connecting to '" + target + "'", true);

  const auto wait_for_update = [&tui, &poll_timer]() {
    std::unique_lock lock(tui.mtx);
    const int64_t wait_ms = tui.paused ? 100 : std::clamp<int64_t>(tui.interval_ms - poll_timer.get(), 0, 100);
    tui.cv.wait_for(lock, std::chrono::milliseconds(wait_ms),
                    [&tui]() { return tui.dirty || tui.quit || g_tui_stop.load(std::memory_order_acquire); });
  };

  auto state_filter_name = [](CliTuiStateFilter f) -> std::string_view {
    switch (f) {
      case CliTuiStateFilter::kAll:
        return "all";
      case CliTuiStateFilter::kUnhealthy:
        return "unhealthy";
      case CliTuiStateFilter::kRunning:
        return "running";
      case CliTuiStateFilter::kStopped:
        return "stopped";
    }

    return "all";
  };

  auto sort_mode_name = [](CliTuiSortMode s) -> std::string_view {
    switch (s) {
      case CliTuiSortMode::kManifest:
        return "manifest";
      case CliTuiSortMode::kState:
        return "state";
      case CliTuiSortMode::kName:
        return "name";
      case CliTuiSortMode::kRestarts:
        return "restarts";
    }

    return "manifest";
  };

  std::string frame_buf;
  std::string prev_frame;
  frame_buf.reserve(8192U);
  uint32_t requested_events = 0U;
  bool wanted_dag = false;

  try {
    while (!g_tui_stop.load(std::memory_order_acquire)) {
      uint32_t cur_interval = 500U;
      bool paused = false;
      bool force_refresh = false;
      bool need_render = first_frame;
      uint32_t max_events = 0U;
      bool want_dag = false;

      {
        std::lock_guard lock(tui.mtx);

        if (tui.quit) {
          break;
        }

        cur_interval = tui.interval_ms;
        paused = tui.paused;
        const int req_drawer = tui.drawer_height();
        const bool drawer_fits = (req_drawer > 0) && (tui.last_rows_total >= 8 + req_drawer);

        if (tui.show_events && drawer_fits) {
          max_events = !tui.group_view && tui.selected_idx >= 0 ? kLauncherMaxLifecycleEvents : kTuiRecentEventCount;
        }

        want_dag = tui.scheduler_view || (!tui.group_view && tui.show_detail && drawer_fits);
        force_refresh = tui.force_refresh || max_events > requested_events || (want_dag && !wanted_dag);
        requested_events = max_events;
        wanted_dag = want_dag;
        tui.force_refresh = false;

        if (tui.dirty) {
          need_render = true;
        }

        if (tui.has_toast && !tui.action_in_flight && tui.toast_timer.get() >= 6000) {
          tui.has_toast = false;
          need_render = true;
        }
      }

      if (!have_info || force_refresh || (!paused && poll_timer.get() >= cur_interval)) {
        Launcher::InstanceInfo fresh;
        std::string qerr;

        const bool queried = client.query(fresh, max_events, want_dag, have_info ? 2000U : 4000U, &qerr);
        connect_progress.clear();

        {
          std::lock_guard lock(tui.mtx);

          if (tui.quit || g_tui_stop.load(std::memory_order_acquire)) {
            break;
          }
        }

        if (queried) {
          if (!validated_initial_unit) {
            if (!cli_validate_unit_filter(fresh, initial_unit_filter, qerr)) {
              guards.restore_cursor(!first_frame);
              cli_print_error(qerr);
              return 1;
            }

            validated_initial_unit = !fresh.units.empty();
          }

          info = std::move(fresh);
          have_info = true;
          need_render = true;
        } else {
          if (!have_info) {
            guards.restore_cursor(false);
            cli_print_error(qerr, true);
            return 1;
          }

          std::lock_guard lock(tui.mtx);
          tui.has_toast = true;
          (void)tui.toast_timer.restart();
          tui.toast_color = std::string(kCliAnsiRed);
          tui.toast_text = "[ERR] " + qerr;
          need_render = true;
        }

        (void)poll_timer.restart();
      }

      const auto term = Utils::get_terminal_size();
      const int raw_cols = (term.first > 0) ? term.first : 100;
      const int cols = std::max(1, raw_cols - 1);
      const int rows_total = (term.second > 0) ? term.second : 28;
      const bool resized = (raw_cols != last_cols || rows_total != last_rows_total);

      if (resized) {
        last_cols = raw_cols;
        last_rows_total = rows_total;
        prev_frame.clear();
        need_render = true;
      }

      if (!need_render) {
        wait_for_update();
        continue;
      }

      frame_buf.clear();

      if (first_frame) {
        prev_frame.clear();
      }

      std::string& frame = frame_buf;
      frame += (first_frame || resized) ? "\033[H\033[J" : "\033[H";
      first_frame = false;

      auto emit_line = [&frame, cols](std::string_view line) {
        cli_append_tui_ansi_line(frame, line, static_cast<size_t>(cols));
      };

      CliUnitCounts counts;

      for (const auto& st : info.units) {
        counts.add(st);
      }

      std::unique_lock lock(tui.mtx);
      tui.last_rows_total = rows_total;

      std::string top = "vlink-launcher: " + cli_sanitize_text(info.name) + " (pid=" + std::to_string(info.pid) + ") ";

      if (info.phase == "starting") {
        top += std::string(kCliAnsiYellow) + "◐ starting" + std::string(kCliAnsiReset);
      } else if (info.running) {
        top += std::string(kCliAnsiGreen) + "●" + std::string(kCliAnsiReset);
      } else {
        top += std::string(kCliAnsiDim) + "○" + std::string(kCliAnsiReset);
      }

      const auto* view_tag = tui.group_view ? "Groups" : "Units";
      top.append(" [").append(tui.scheduler_view ? "Local schedulers" : view_tag).append("]");

      if (cols >= 95 && info.uptime_ms > 0U) {
        top += " up " + Helpers::format_milliseconds(static_cast<int64_t>(info.uptime_ms), false);
      }

      if (!tui.scheduler_view) {
        top += " " + std::string(state_filter_name(tui.state_filter));
      }

      if (!tui.locked_unit.empty()) {
        top += " unit=" + cli_sanitize_text(tui.locked_unit);
      }

      if (!tui.filter_keyword.empty()) {
        top += " /" + cli_sanitize_text(tui.filter_keyword);
      }

      if (!tui.scheduler_view) {
        top += " · " + std::string(sort_mode_name(tui.sort_mode));
      }

      top += " · " + std::to_string(cur_interval) + "ms";

      const bool emit_top = (rows_total >= 3);

      if (emit_top) {
        if (tui.paused) {
          emit_line(std::string(kCliAnsiYellow) + top + " (Paused)" + std::string(kCliAnsiReset));
        } else {
          emit_line(top);
        }
      }

      std::vector<const Launcher::UnitStatus*> unit_rows;
      std::vector<CliTuiGroupRow> group_rows;
      std::vector<const Launcher::SchedulerDiag*> scheduler_rows;
      const std::string lower_filter = launcher_to_lower_ascii(tui.filter_keyword);

      tui.visible_rows.clear();

      if (tui.scheduler_view) {
        const auto matches_unit = [&info, &lower_filter](uint32_t i) {
          return cli_contains_ci_lower(info.units[i].name, lower_filter);
        };

        for (const auto& diag : info.schedulers) {
          if (!cli_scheduler_matches(info, diag, tui.locked_unit) ||
              (!cli_contains_ci_lower(diag.config.name, lower_filter) &&
               std::none_of(diag.unit_indices.begin(), diag.unit_indices.end(), matches_unit))) {
            continue;
          }

          scheduler_rows.push_back(&diag);
          const auto& id = diag.unit_indices.empty() ? diag.config.name : info.units[diag.unit_indices.front()].name;
          tui.visible_rows.push_back(VisibleRowMeta{id, {}, 0U});
        }
      } else if (!tui.group_view) {
        unit_rows = cli_tui_unit_rows(info, tui.state_filter, tui.sort_mode, tui.locked_unit, lower_filter);
        tui.visible_rows.reserve(unit_rows.size());

        for (const auto* u : unit_rows) {
          tui.visible_rows.push_back(VisibleRowMeta{u->name, u->group, u->colocated_units.size()});
        }
      } else {
        group_rows = cli_tui_group_rows(info, tui.state_filter, tui.sort_mode, tui.locked_unit, lower_filter);
        tui.visible_rows.reserve(group_rows.size());

        for (const auto& g : group_rows) {
          tui.visible_rows.push_back(VisibleRowMeta{g.name, {}, 0U});
        }
      }

      const int item_count = static_cast<int>(tui.visible_rows.size());

      if (item_count == 0) {
        tui.selected_idx = -1;
        tui.page = 0;
      } else {
        if (!tui.selected_name.empty()) {
          for (int idx = 0; idx < item_count; ++idx) {
            if (tui.visible_rows[static_cast<size_t>(idx)].name == tui.selected_name) {
              tui.selected_idx = idx;
              break;
            }
          }
        }

        if (tui.selected_idx < 0 && !tui.unselect_manual) {
          tui.selected_idx = 0;
        } else if (tui.selected_idx >= item_count) {
          tui.selected_idx = item_count - 1;
        }

        if (tui.selected_idx >= 0) {
          tui.selected_name = tui.visible_rows[static_cast<size_t>(tui.selected_idx)].name;
        }
      }

      int raw_modal_lines = 0;

      if (tui.modal == ModalKind::kHelp) {
        raw_modal_lines = 6;
      } else if (tui.modal != ModalKind::kNone) {
        raw_modal_lines = 4;
      }

      const bool inline_modal = (raw_modal_lines > 0) && (rows_total < 6 + raw_modal_lines);
      const int modal_lines = inline_modal ? 0 : raw_modal_lines;
      const int cand_drawer = tui.drawer_height();
      const bool allow_drawer = (cand_drawer > 0) && (rows_total >= 8 + cand_drawer + modal_lines);
      const int drawer_lines = allow_drawer ? cand_drawer : 0;
      const bool emit_tbl_hdr = (rows_total >= 4);
      const bool emit_bot_rule = (rows_total >= 6);
      const bool emit_hint_line = (rows_total >= 5);
      const int chrome_lines =
          (emit_top ? 1 : 0) + (emit_tbl_hdr ? 1 : 0) + (emit_bot_rule ? 1 : 0) + (emit_hint_line ? 1 : 0) + 1;
      const int reserved_lines = chrome_lines + drawer_lines + modal_lines;
      const int table_budget = std::max(0, rows_total - reserved_lines);

      if (table_budget == 0) {
        tui.visible_rows.clear();
      }

      const int page_size = std::max(1, table_budget);
      tui.last_page_size = page_size;
      const int total_pages = std::max(1, (item_count + page_size - 1) / page_size);
      const bool use_compact = tui.compact || (cols < 107);

      if (tui.selected_idx >= 0) {
        tui.page = tui.selected_idx / page_size;
      }

      tui.page = std::clamp(tui.page, 0, total_pages - 1);
      const int start_idx = tui.page * page_size;
      const int end_idx = (table_budget > 0) ? std::min(item_count, start_idx + page_size) : start_idx;

      if (emit_tbl_hdr || end_idx > start_idx) {
        if (tui.scheduler_view) {
          const auto width = static_cast<size_t>(cols);

          if (emit_tbl_hdr) {
            emit_line(std::string(kCliAnsiHeaderBar) + cli_pad_right(cli_scheduler_header(width), width) +
                      std::string(kCliAnsiReset));
          }

          for (int i = start_idx; i < end_idx; ++i) {
            const bool selected = (i == tui.selected_idx);
            const auto& diag = *scheduler_rows[static_cast<size_t>(i)];
            const auto line = cli_scheduler_row(diag, width, true, selected, lower_filter);

            if (selected) {
              emit_line(std::string(kCliAnsiSelectRow) + cli_pad_right(line, width) + std::string(kCliAnsiReset));
            } else {
              emit_line(line);
            }
          }
        } else if (!tui.group_view) {
          cli_append_tui_unit_table(frame, unit_rows, start_idx, end_idx, tui.selected_idx, lower_filter, use_compact,
                                    static_cast<size_t>(cols), emit_tbl_hdr);
        } else {
          cli_append_tui_group_table(frame, group_rows, start_idx, end_idx, tui.selected_idx, lower_filter, use_compact,
                                     static_cast<size_t>(cols), emit_tbl_hdr);
        }
      }

      if (item_count == 0 && table_budget > 0) {
        if (tui.scheduler_view) {
          emit_line(lower_filter.empty() ? kNoSchedulerData : "No local schedulers match the current filter.");
        } else {
          emit_line(
              std::string(kCliAnsiDim) +
              (tui.group_view ? "  (No groups match the current filter)" : "  (No units match the current filter)") +
              std::string(kCliAnsiReset));
        }
      }

      if (allow_drawer) {
        emit_line(std::string(kCliAnsiDim) + cli_repeat_rule(static_cast<size_t>(cols), true) +
                  std::string(kCliAnsiReset));

        if (tui.scheduler_view) {
          for (const auto& line : cli_scheduler_detail(info, *scheduler_rows[static_cast<size_t>(tui.selected_idx)])) {
            emit_line(line);
          }
        } else if (tui.show_detail) {
          cli_append_tui_detail_section(frame, info, tui.group_view, tui.selected_idx, unit_rows, group_rows,
                                        static_cast<size_t>(cols));
        }

        if (tui.show_events) {
          std::string_view sel_unit_name;

          if (!tui.group_view && tui.selected_idx >= 0) {
            sel_unit_name = unit_rows[static_cast<size_t>(tui.selected_idx)]->name;
          }

          cli_append_tui_events_section(frame, info, sel_unit_name, static_cast<size_t>(cols));
        }
      }

      std::string inline_modal_hint;

      if (tui.modal != ModalKind::kNone) {
        std::string m_title;
        std::vector<std::string> m_rows;
        const size_t box_w = cli_tui_modal_box_width(static_cast<size_t>(cols));
        const size_t inner_w = (box_w > 4U) ? (box_w - 4U) : 1U;

        if (tui.modal == ModalKind::kConfirm) {
          const bool is_start =
              (tui.confirm_op == Launcher::ControlOp::kStartUnit || tui.confirm_op == Launcher::ControlOp::kStartGroup);
          const bool is_stop =
              (tui.confirm_op == Launcher::ControlOp::kStopUnit || tui.confirm_op == Launcher::ControlOp::kStopGroup);
          const bool is_grp = (tui.confirm_op == Launcher::ControlOp::kStartGroup ||
                               tui.confirm_op == Launcher::ControlOp::kStopGroup ||
                               tui.confirm_op == Launcher::ControlOp::kRestartGroup);
          std::string verb = "Restart";

          if (is_start) {
            verb = "Start";
          } else if (is_stop) {
            verb = "Stop";
          }

          m_title = "Confirm " + verb;
          const std::string prompt =
              !tui.confirm_prompt.empty()
                  ? tui.confirm_prompt
                  : (verb + " " + (is_grp ? "group '" : "unit '") + cli_clip_plain(tui.confirm_target, 28U) + "'?");
          m_rows.push_back(prompt);
          m_rows.emplace_back("[y / Enter] Confirm   [n / Esc] Cancel");

          if (inline_modal) {
            inline_modal_hint = prompt + " [y/n]";
          }
        } else if (tui.modal == ModalKind::kFilter) {
          m_title = "Live Filter";
          const std::string flt_row =
              cli_format_tui_filter_row(tui.filter_keyword, static_cast<size_t>(item_count), inner_w);
          m_rows.push_back(flt_row);
          m_rows.emplace_back("[Enter] Keep Filter   [Backspace] Edit   [Esc] Clear");

          if (inline_modal) {
            inline_modal_hint = cli_format_tui_filter_row(tui.filter_keyword, static_cast<size_t>(item_count),
                                                          static_cast<size_t>(cols));
          }
        } else if (tui.scheduler_view) {
          m_title = "Local schedulers (read-only)";
          m_rows.emplace_back("t Back   ↑↓ Select   ←→ Page   Enter/d Detail   / Search name or unit");
          m_rows.emplace_back("QUEUED waits for dispatch. PENDING includes running worker tasks.");
          m_rows.emplace_back("CPU! / OS! unapplied   OVER budget exceeded   STEP current or last");
          m_rows.emplace_back("Space Pause   . Refresh   +/- Rate   q Quit   Process hosts excluded");

          if (inline_modal) {
            inline_modal_hint = "Esc Close  t Back  Enter Detail  / Search  Space Pause  . Refresh  q Quit";
          }
        } else {
          m_title = "VLink Launcher TUI Help";
          m_rows.emplace_back("Nav:     ↑↓ / j k  Row      ←→ / PgUp PgDn  Page      Home / End / z");
          m_rows.emplace_back("Control: s Start   x Stop   r Restart  (co-located units escalate to group)");
          m_rows.emplace_back("View:    t Schedulers  g Groups  Enter / d / e  Detail & Events  c Compact");
          m_rows.emplace_back("Filter:  / or i  Live Search   f State   o Sort   +/- Rate   Space/.   q/Esc");

          if (inline_modal) {
            inline_modal_hint = "Help: t Schedulers  g Groups  ↑↓/jk Nav  s/x/r Ctl  d/e Drawer  / Search  Esc Close";
          }
        }

        if (!inline_modal) {
          cli_append_tui_modal_box(frame, m_title, m_rows, static_cast<size_t>(cols));
        }
      }

      if (emit_bot_rule) {
        emit_line(std::string(kCliAnsiDim) + cli_repeat_rule(static_cast<size_t>(cols), true) +
                  std::string(kCliAnsiReset));
      }

      std::string footer_bar;

      if (!inline_modal_hint.empty()) {
        footer_bar =
            std::string(kCliAnsiModal) +
            cli_pad_right(cli_clip_plain(inline_modal_hint, static_cast<size_t>(cols)), static_cast<size_t>(cols)) +
            std::string(kCliAnsiReset);
      } else if (tui.has_toast) {
        footer_bar =
            tui.toast_color + cli_clip_plain(tui.toast_text, static_cast<size_t>(cols)) + std::string(kCliAnsiReset);
      } else if (emit_hint_line && tui.scheduler_view) {
        footer_bar = std::string(kCliAnsiDim) +
                     "t Back  Enter Detail  / Search  ? Help  q Quit  Space Pause  . Refresh  +/- Rate" +
                     std::string(kCliAnsiReset);
      } else if (emit_hint_line) {
        footer_bar = std::string(kCliAnsiDim) +
                     "Keys: t Schedulers  g Groups  ↑↓ Nav  s Start  x Stop  r Restart  Enter Drawer  / Filter  "
                     "f State  . Refresh  ? Help  q Quit" +
                     std::string(kCliAnsiReset);
      }

      if (emit_hint_line) {
        emit_line(footer_bar);
        footer_bar.clear();
      }

      if (footer_bar.empty() && tui.scheduler_view) {
        footer_bar = std::string(kCliAnsiHeaderBar) + "<" + std::to_string(tui.page + 1) + "/" +
                     std::to_string(total_pages) + ">" + std::string(kCliAnsiReset) +
                     " Local schedulers: " + std::to_string(item_count) + " | read-only | process hosts excluded";
      } else if (footer_bar.empty()) {
        auto toggle_ch = [](char ch, bool on) -> std::string {
          if (!on) {
            return std::string(1U, ch);
          }

          return std::string(kCliAnsiUnderline) + std::string(1U, ch) + std::string(kCliAnsiReset);
        };

        footer_bar = std::string(kCliAnsiHeaderBar) + "<" + std::to_string(tui.page + 1) + "/" +
                     std::to_string(total_pages) + ">" + std::string(kCliAnsiReset);
        footer_bar += " [ " + toggle_ch('G', tui.group_view) + " " + toggle_ch('D', tui.show_detail) + " " +
                      toggle_ch('E', tui.show_events) + " " +
                      toggle_ch('F', tui.state_filter != CliTuiStateFilter::kAll) + " " +
                      toggle_ch('O', tui.sort_mode != CliTuiSortMode::kManifest) + " " + toggle_ch('C', use_compact) +
                      " " + toggle_ch('I', !tui.filter_keyword.empty()) + " ]";
        footer_bar += " | Units: " + std::to_string(info.units.size()) + " (" + std::to_string(counts.running) + " run";

        if (counts.starting > 0U) {
          footer_bar += " · " + std::to_string(counts.starting) + " start";
        }

        if (counts.stopping > 0U) {
          footer_bar += " · " + std::to_string(counts.stopping) + " stopping";
        }

        footer_bar += " · " + std::to_string(counts.backoff) + " backoff · " + std::to_string(counts.failed) +
                      " fail · " + std::to_string(counts.stopped) + " stop)";
      }

      cli_append_clipped_ansi(frame, footer_bar, static_cast<size_t>(cols));
      frame += "\033[K\033[J";

      tui.dirty = false;
      lock.unlock();

      if (frame != prev_frame) {
        VLINK_TERM_OUT << frame << TerminalStream::flush_manip;
        prev_frame.swap(frame);
      }

      wait_for_update();
    }
  } catch (const std::exception& ex) {
    connect_progress.clear();
    guards.restore_cursor(!first_frame);
    VLOG_E("Launcher TUI aborted with exception: ", ex.what());
    cli_print_error(std::string("Launcher TUI aborted: ") + ex.what(), true);
    return 1;
  }

  return 0;
}

}  // namespace vlink
