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
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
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

CliProgressGuard::CliProgressGuard(std::string_view text, bool enabled) : active_(enabled) {
  if (active_) {
    VLINK_TERM_OUT << kCliAnsiYellow << "◐ " << kCliAnsiReset << cli_sanitize_text(text) << "..."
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

int cli_panel_width(bool colorize) noexcept {
  if (!colorize) {
    return 96;
  }

  const auto sz = Utils::get_terminal_size();
  return (sz.first > 0) ? std::clamp(sz.first, 76, 128) : 96;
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

static std::string cli_highlight_match(std::string_view text, std::string_view needle, bool enable) {
  if (!enable || needle.empty() || text.empty()) {
    return std::string(text);
  }

  const std::string lower_text = launcher_to_lower_ascii(text);
  const std::string lower_needle = launcher_to_lower_ascii(needle);

  if (lower_text.size() != text.size() || lower_needle.empty()) {
    return std::string(text);
  }

  size_t pos = lower_text.find(lower_needle);

  if (pos == std::string::npos) {
    return std::string(text);
  }

  std::vector<bool> mark(text.size(), false);

  while (pos != std::string::npos) {
    for (size_t i = pos; i < pos + lower_needle.size() && i < mark.size(); ++i) {
      mark[i] = true;
    }

    pos = lower_text.find(lower_needle, pos + 1U);
  }

  std::string out;
  out.reserve(text.size() + 16U);
  bool active = false;

  for (size_t i = 0U; i < text.size(); ++i) {
    if (mark[i] && !active) {
      out += "\033[1;4m";
      active = true;
    } else if (!mark[i] && active) {
      out += "\033[22;24m";
      active = false;
    }

    out.push_back(text[i]);
  }

  if (active) {
    out += "\033[22;24m";
  }

  return out;
}

static size_t cli_utf8_step_width(std::string_view text, size_t& i) noexcept {
  const auto b0 = static_cast<unsigned char>(text[i]);
  uint32_t cp = 0U;
  size_t len = 1U;

  if (b0 < 0x80U) {
    cp = b0;
  } else if ((b0 & 0xE0U) == 0xC0U && i + 1U < text.size()) {
    cp = ((static_cast<uint32_t>(b0 & 0x1FU) << 6U) | static_cast<uint32_t>(text[i + 1U] & 0x3FU));
    len = 2U;
  } else if ((b0 & 0xF0U) == 0xE0U && i + 2U < text.size()) {
    cp = ((static_cast<uint32_t>(b0 & 0x0FU) << 12U) | (static_cast<uint32_t>(text[i + 1U] & 0x3FU) << 6U) |
          static_cast<uint32_t>(text[i + 2U] & 0x3FU));
    len = 3U;
  } else if ((b0 & 0xF8U) == 0xF0U && i + 3U < text.size()) {
    cp = ((static_cast<uint32_t>(b0 & 0x07U) << 18U) | (static_cast<uint32_t>(text[i + 1U] & 0x3FU) << 12U) |
          (static_cast<uint32_t>(text[i + 2U] & 0x3FU) << 6U) | static_cast<uint32_t>(text[i + 3U] & 0x3FU));
    len = 4U;
  }

  i += len;

  while (len == 1U && i < text.size() && (static_cast<unsigned char>(text[i]) & 0xC0U) == 0x80U) {
    ++i;
  }

  const bool is_wide =
      (cp >= 0x1100U &&
       (cp <= 0x115FU || cp == 0x2329U || cp == 0x232AU || (cp >= 0x2E80U && cp <= 0xA4CFU && cp != 0x303FU) ||
        (cp >= 0xAC00U && cp <= 0xD7A3U) || (cp >= 0xF900U && cp <= 0xFAFFU) || (cp >= 0xFE10U && cp <= 0xFE19U) ||
        (cp >= 0xFE30U && cp <= 0xFE6FU) || (cp >= 0xFF00U && cp <= 0xFF60U) || (cp >= 0xFFE0U && cp <= 0xFFE6U) ||
        (cp >= 0x1F300U && cp <= 0x1FAFFU) || (cp >= 0x20000U && cp <= 0x3FFFDU)));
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

static size_t cli_display_width(std::string_view text) noexcept {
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

static std::string cli_clip_ansi(std::string_view text, size_t max_cols) {
  if (max_cols == 0U || cli_display_width(text) <= max_cols) {
    return std::string(text);
  }

  std::string out;
  out.reserve(text.size() + 8U);
  size_t cols = 0U;
  size_t i = 0U;
  bool saw_ansi = false;

  while (i < text.size()) {
    if (text[i] == '\033') {
      const size_t start = i;
      cli_skip_csi(text, i);
      out.append(text.substr(start, i - start));
      saw_ansi = true;
      continue;
    }

    size_t next_pos = i;
    const size_t w = cli_utf8_step_width(text, next_pos);

    if (cols + w > max_cols) {
      break;
    }

    out.append(text.substr(i, next_pos - i));
    i = next_pos;
    cols += w;
  }

  if (saw_ansi) {
    out.append(kCliAnsiReset);
  }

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
    return "0/" + cli_format_duration_compact(static_cast<int64_t>(st.watchdog_ms));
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

void cli_print_box_header(std::string& out, std::string_view title, const std::vector<std::string>& lines, int width,
                          bool colorize) {
  const size_t w = static_cast<size_t>(std::max(width, 60));
  const std::string lead = colorize ? "┌──────── " : "+-------- ";
  const size_t title_w = cli_display_width(title);
  const size_t prefix_w = 10U + title_w + 1U;
  const size_t tail_len = (w > prefix_w) ? (w - prefix_w) : 4U;

  if (colorize) {
    out += kCliAnsiCyan;
    out += lead;
    out += kCliAnsiBold;
    out += title;
    out += kCliAnsiReset;
    out += kCliAnsiCyan;
    out += ' ';
    out += cli_repeat_rule(tail_len, true);
    out += kCliAnsiReset;
    out += '\n';
  } else {
    out += lead;
    out += title;
    out += ' ';
    out += cli_repeat_rule(tail_len, false);
    out += '\n';
  }

  for (const auto& line : lines) {
    if (colorize) {
      out += kCliAnsiCyan;
      out += "│ ";
      out += kCliAnsiReset;
    } else {
      out += "| ";
    }

    out += line;
    out += '\n';
  }

  if (colorize) {
    out += kCliAnsiCyan;
    out += "└";
    out += cli_repeat_rule(w - 1U, true);
    out += kCliAnsiReset;
    out += '\n';
  } else {
    out += '+';
    out += cli_repeat_rule(w - 1U, false);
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

nlohmann::json cli_instance_info_to_json(const Launcher::InstanceInfo& info, std::string_view unit_filter,
                                         bool include_events) {
  nlohmann::json units_json = nlohmann::json::array();

  for (const auto& st : info.units) {
    if (unit_filter.empty() || st.name == unit_filter) {
      units_json.push_back(cli_unit_status_to_json(st));
    }
  }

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
                     {"config_path", info.config_path},
                     {"units", std::move(units_json)}};

  if (include_events) {
    nlohmann::json events_json = nlohmann::json::array();

    for (const auto& ev : info.events) {
      if (unit_filter.empty() || ev.unit == unit_filter) {
        events_json.push_back(cli_lifecycle_event_to_json(ev));
      }
    }

    doc["events"] = std::move(events_json);
  }

  if (!dag_json.empty()) {
    doc["dag_tasks"] = std::move(dag_json);
  }

  return doc;
}

void cli_print_action_ok(std::string_view msg, bool colorize) {
  if (colorize) {
    VLINK_TERM_OUT << kCliAnsiGreen << "[OK]  " << kCliAnsiReset << msg << TerminalStream::endl;
  } else {
    VLINK_TERM_OUT << "[OK]  " << msg << TerminalStream::endl;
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

std::string cli_render_status_snapshot(const Launcher::InstanceInfo& info, std::string_view unit_filter,
                                       bool colorize) {
  std::vector<const Launcher::UnitStatus*> rows;
  size_t n_run = 0U;
  size_t n_starting = 0U;
  size_t n_backoff = 0U;
  size_t n_fail = 0U;
  size_t n_stop = 0U;

  for (const auto& st : info.units) {
    if (st.state == Launcher::UnitState::kRunning) {
      ++n_run;
    } else if (st.next_restart_ms >= 0 && !st.manually_stopped) {
      ++n_backoff;
    } else if (st.state == Launcher::UnitState::kStarting || st.state == Launcher::UnitState::kPending) {
      ++n_starting;
    } else if (st.state == Launcher::UnitState::kFailed) {
      ++n_fail;
    } else {
      ++n_stop;
    }

    if (unit_filter.empty() || st.name == unit_filter) {
      rows.push_back(&st);
    }
  }

  std::string out;
  const int width = cli_panel_width(colorize);

  std::string state_badge;
  const bool is_starting_phase = (info.phase == "starting");

  if (is_starting_phase) {
    state_badge = colorize ? (std::string(kCliAnsiYellow) + "◐ starting" + std::string(kCliAnsiReset)) : "starting";
  } else if (info.running) {
    state_badge = colorize ? (std::string(kCliAnsiGreen) + "● running" + std::string(kCliAnsiReset)) : "running";
  } else {
    state_badge = colorize ? (std::string(kCliAnsiDim) + "○ stopping" + std::string(kCliAnsiReset)) : "stopping";
  }

  std::string header1 = "Instance: " + info.name + " (pid=" + std::to_string(info.pid) + ")   State: " + state_badge;

  if (info.uptime_ms > 0U) {
    header1 += " (uptime " + Helpers::format_milliseconds(static_cast<int64_t>(info.uptime_ms), false) + ")";
  }

  if (info.proxy_enabled) {
    header1 += info.proxy_use_iox ? "   Proxy: ON (RouDi)" : "   Proxy: ON";
  }

  std::string header2 = "Config:   " + (info.config_path.empty() ? std::string("<programmatic>") : info.config_path);
  std::string header3 = "Units:    " + std::to_string(n_run) + " running";

  if (n_starting > 0U) {
    header3 += ", " + std::to_string(n_starting) + " starting";
  }

  header3 += ", " + std::to_string(n_backoff) + " backoff, " + std::to_string(n_fail) + " failed, " +
             std::to_string(n_stop) + " stopped";
  cli_print_box_header(out, "VLink Launcher Status", {header1, header2, header3}, width, colorize);

  if (rows.empty()) {
    out += unit_filter.empty() ? "No active units.\n"
                               : ("No unit named '" + std::string(unit_filter) + "' found in instance.\n");
    return out;
  }

  size_t w_unit = 12U;
  size_t w_mode = 9U;
  size_t w_grp = 8U;
  size_t w_state = 11U;
  size_t w_pid = 7U;
  size_t w_rst = 9U;
  size_t w_hb = 11U;
  size_t w_lim = 10U;

  for (const auto* st : rows) {
    w_unit = std::max(w_unit, std::min<size_t>(26U, st->name.size() + 2U));
    w_grp = std::max(w_grp, std::min<size_t>(16U, (st->group.empty() ? 1U : st->group.size()) + 2U));
    w_pid = std::max(w_pid, (st->pid > 0 ? std::to_string(st->pid).size() : 1U) + 2U);
    w_rst = std::max(w_rst, cli_format_restarts_cell(*st).size() + 2U);
    w_hb = std::max(w_hb, cli_format_heartbeat_cell(*st).size() + 2U);
    w_lim = std::max(w_lim, std::min<size_t>(22U, (st->limit_status.empty() ? 1U : st->limit_status.size()) + 2U));
  }

  std::string hdr_row = cli_pad_right("UNIT", w_unit) + cli_pad_right("MODE", w_mode) + cli_pad_right("GROUP", w_grp) +
                        cli_pad_right("STATE", w_state) + cli_pad_right("PID", w_pid) +
                        cli_pad_right("RESTARTS", w_rst) + cli_pad_right("HEARTBEAT", w_hb) +
                        cli_pad_right("LIMITS", w_lim) + "STATUS";

  if (colorize) {
    out += kCliAnsiHeaderBar;
    out += cli_pad_right(hdr_row, static_cast<size_t>(width));
    out += kCliAnsiReset;
    out += '\n';
  } else {
    out += hdr_row;
    out += '\n';
  }

  std::vector<const Launcher::UnitStatus*> alerts;

  for (const auto* st : rows) {
    const std::string pid_str = (st->pid > 0) ? std::to_string(st->pid) : "-";
    const std::string grp_str = st->group.empty() ? "-" : cli_clip_plain(st->group, w_grp - 2U);
    const std::string lim_str = st->limit_status.empty() ? "-" : cli_clip_plain(st->limit_status, w_lim - 2U);
    const std::string status_str = cli_format_status_cell(*st);

    out += cli_pad_right(cli_clip_plain(st->name, w_unit - 2U), w_unit);
    out += cli_pad_right(launcher_to_string(st->mode), w_mode);
    out += cli_pad_right(grp_str, w_grp);
    out += cli_pad_right(cli_format_state_label(*st, colorize), w_state);
    out += cli_pad_right(pid_str, w_pid);
    out += cli_pad_right(cli_format_restarts_cell(*st), w_rst);
    out += cli_pad_right(cli_format_heartbeat_cell(*st), w_hb);
    out += cli_pad_right(lim_str, w_lim);
    out += status_str;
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
    out += "  Host:       " + (st.host_key.empty() ? "-" : st.host_key) + "\n";

    if (!st.colocated_units.empty()) {
      out += "  Co-located: " + launcher_join_strings(st.colocated_units) +
             " (use *-group commands to control shared host)\n";
    }

    out += "  Required:   " + std::string(st.required ? "yes" : "no") +
           "   Notify Ready: " + std::string(st.notify_ready ? "yes" : "no") +
           "   Exit Code: " + std::to_string(st.exit_code) + "\n";

    if (!st.cgroup_path.empty()) {
      out += "  Cgroup:     " + st.cgroup_path + "\n";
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

      out += "  " + mark + " [" + st->name + "] ";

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

  std::vector<const Launcher::DagTaskDiag*> dag_rows;

  for (const auto& d : info.dag_tasks) {
    if (unit_filter.empty() || d.name == unit_filter) {
      dag_rows.push_back(&d);
    }
  }

  if (!dag_rows.empty()) {
    out += '\n';
    out += colorize ? (std::string(kCliAnsiBold) + "DAG Frame Diagnostics:" + std::string(kCliAnsiReset) + "\n")
                    : "DAG Frame Diagnostics:\n";
    const std::string dag_hdr = "  " + cli_pad_right("TASK", 18U) + cli_pad_right("SCHEDULER", 16U) +
                                cli_pad_right("RUNS", 8U) + cli_pad_right("FAILS", 7U) + cli_pad_right("LAST", 10U) +
                                cli_pad_right("MAX", 10U) + "BUDGET";
    out += dag_hdr;
    out += '\n';

    for (const auto* d : dag_rows) {
      const uint64_t budget_us = static_cast<uint64_t>(d->budget_ms) * 1000U;
      const bool over = (budget_us > 0U && (d->last_us > budget_us || d->max_us > budget_us));
      std::string budget_str = (d->budget_ms > 0U) ? (std::to_string(d->budget_ms) + "ms") : "manual";

      if (over) {
        budget_str += colorize ? (" " + std::string(kCliAnsiRed) + "[OVER]" + std::string(kCliAnsiReset)) : " [OVER]";
      }

      out += "  ";
      out += cli_pad_right(cli_clip_plain(d->name, 16U), 18U);
      out += cli_pad_right(cli_clip_plain(d->scheduler, 14U), 16U);
      out += cli_pad_right(std::to_string(d->runs), 8U);
      out += cli_pad_right(std::to_string(d->failures), 7U);
      out += cli_pad_right(cli_format_us_compact(d->last_us), 10U);
      out += cli_pad_right(cli_format_us_compact(d->max_us), 10U);
      out += budget_str;
      out += '\n';
    }
  }

  std::vector<const Launcher::LifecycleEvent*> filtered_events;

  for (const auto& ev : info.events) {
    if (unit_filter.empty() || ev.unit == unit_filter) {
      filtered_events.push_back(&ev);
    }
  }

  if (!filtered_events.empty()) {
    const size_t show = std::min<size_t>(filtered_events.size(), 5U);
    out += '\n';
    out += colorize ? (std::string(kCliAnsiDim) + "Recent Events (last " + std::to_string(show) +
                       "):" + std::string(kCliAnsiReset) + "\n")
                    : ("Recent Events (last " + std::to_string(show) + "):\n");

    for (size_t i = filtered_events.size() - show; i < filtered_events.size(); ++i) {
      const auto& ev = *filtered_events[i];
      const std::string ts = (ev.timestamp_ns > 0U) ? Helpers::format_date(ev.timestamp_ns) : "-";
      out += "  " + cli_pad_right(ts, 25U) + cli_pad_right(ev.unit.empty() ? "-" : ev.unit, 18U) +
             cli_pad_right(cli_format_event_badge(ev.event, colorize), 19U) + cli_sanitize_text(ev.detail) + "\n";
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
  const int width = cli_panel_width(colorize);
  cli_print_box_header(out, "VLink Launcher Events",
                       {"Instance: " + info.name + " (pid=" + std::to_string(info.pid) + ")   Showing: last " +
                        std::to_string(take) + " of " + std::to_string(total) + " events (filter: " +
                        (unit_filter.empty() ? std::string("all") : std::string(unit_filter)) + ")"},
                       width, colorize);

  if (take == 0U) {
    out += "No lifecycle events recorded yet.\n";
    return out;
  }

  const std::string hdr = cli_pad_right("SEQ", 6U) + cli_pad_right("TIMESTAMP (UTC)", 25U) +
                          cli_pad_right("UNIT", 18U) + cli_pad_right("GROUP", 14U) + cli_pad_right("EVENT", 18U) +
                          "DETAIL";

  if (colorize) {
    out += kCliAnsiHeaderBar;
    out += cli_pad_right(hdr, static_cast<size_t>(width));
    out += kCliAnsiReset;
    out += '\n';
  } else {
    out += hdr;
    out += '\n';
  }

  for (size_t i = total - take; i < total; ++i) {
    const auto& ev = *matched[i];
    const std::string ts = (ev.timestamp_ns > 0U) ? Helpers::format_date(ev.timestamp_ns) : "-";
    out += cli_pad_right(std::to_string(ev.seq), 6U);
    out += cli_pad_right(ts, 25U);
    out += cli_pad_right(cli_clip_plain(ev.unit.empty() ? "-" : ev.unit, 16U), 18U);
    out += cli_pad_right(cli_clip_plain(ev.group.empty() ? "-" : ev.group, 12U), 14U);
    out += cli_pad_right(cli_format_event_badge(ev.event, colorize), 18U);
    out += cli_sanitize_text(ev.detail);
    out += '\n';
  }

  return out;
}

static int cli_run_noninteractive_watch(LauncherClient& client, std::string_view initial_unit_filter,
                                        uint32_t clamped_interval, bool plain_mode, bool json_mode,
                                        const std::atomic<bool>& stop_flag) {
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

    if (!client.query(info, 0U, true, (snapshot_seq == 0U) ? 4000U : 2000U, &err)) {
      if (json_mode) {
        nlohmann::json jerr{{"ok", false}, {"error", err}};
        cli_write_stdout(jerr.dump() + "\n");
      } else {
        cli_print_error(err, !plain_mode);
      }

      return 1;
    }

    if (!initial_unit_filter.empty() && !(info.phase == "starting" && info.units.empty())) {
      bool found = false;

      for (const auto& st : info.units) {
        if (st.name == initial_unit_filter) {
          found = true;
          break;
        }
      }

      if (!found) {
        const std::string uerr =
            "Unknown unit '" + std::string(initial_unit_filter) + "' in instance '" + info.name + "'.";

        if (json_mode) {
          nlohmann::json jerr{{"ok", false}, {"error", uerr}};
          cli_write_stdout(jerr.dump() + "\n");
        } else {
          cli_print_error(uerr, !plain_mode);
        }

        return 1;
      }
    }

    ++snapshot_seq;

    if (json_mode) {
      const nlohmann::json doc = cli_instance_info_to_json(info, initial_unit_filter, false);
      cli_write_stdout(doc.dump() + "\n");
    } else {
      const std::string ts = Helpers::format_date(ElapsedTimer::get_sys_timestamp(ElapsedTimer::kNano));
      std::string snap = "***** Update " + std::to_string(snapshot_seq) + " at " + ts + " (UTC) *****\n";
      snap += cli_render_status_snapshot(info, initial_unit_filter, false);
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
  size_t total{0};
  size_t running{0};
  size_t backoff{0};
  size_t failed{0};
  uint32_t max_restarts_seen{0};
  std::string limit_status;
  std::vector<std::string> members;
};

static void cli_append_tui_ansi_line(std::string& frame, std::string_view line, size_t cols) {
  frame += cli_clip_ansi(line, cols);
  frame += "\033[K\n";
}

static void cli_append_tui_unit_table(std::string& frame, const std::vector<const Launcher::UnitStatus*>& unit_rows,
                                      int start_idx, int end_idx, int selected_idx, std::string_view filter_keyword,
                                      bool use_compact, size_t cols) {
  std::string col_hdr = "  " + cli_pad_right("[UNIT]", 18U) + cli_pad_right("[MODE]", 9U);

  if (!use_compact) {
    col_hdr += cli_pad_right("[GROUP]", 13U);
  }

  col_hdr += cli_pad_right("[STATE]", 12U) + cli_pad_right("[PID]", 8U) + cli_pad_right("[RESTARTS]", 10U);

  if (!use_compact) {
    col_hdr += cli_pad_right("[HEARTBEAT]", 13U) + cli_pad_right("[LIMITS]", 18U);
  }

  col_hdr += "[STATUS]";
  cli_append_tui_ansi_line(
      frame,
      std::string(kCliAnsiHeaderBar) + cli_pad_right(cli_clip_plain(col_hdr, cols), cols) + std::string(kCliAnsiReset),
      cols);

  for (int i = start_idx; i < end_idx; ++i) {
    const auto& st = *unit_rows[static_cast<size_t>(i)];
    const bool selected = (i == selected_idx);
    const std::string pid_str = (st.pid > 0) ? std::to_string(st.pid) : "-";
    const std::string unit_cell = cli_highlight_match(cli_clip_plain(st.name, 16U), filter_keyword, !selected);
    std::string line = selected ? "▶ " : "  ";
    line += cli_pad_right(unit_cell, 18U);
    line += cli_pad_right(launcher_to_string(st.mode), 9U);

    if (!use_compact) {
      const std::string grp_cell = cli_highlight_match(cli_clip_plain(st.group.empty() ? "-" : st.group, 11U),
                                                       filter_keyword, !selected && !st.group.empty());
      line += cli_pad_right(grp_cell, 13U);
    }

    line += cli_pad_right(cli_format_state_label(st, !selected), 12U);
    line += cli_pad_right(pid_str, 8U);
    line += cli_pad_right(cli_format_restarts_cell(st), 10U);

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
                                       int end_idx, int selected_idx, std::string_view filter_keyword, bool use_compact,
                                       size_t cols) {
  std::string col_hdr = "  " + cli_pad_right("[GROUP]", 18U) + cli_pad_right("[HOST]", 20U) +
                        cli_pad_right("[PID]", 9U) + cli_pad_right("[SUMMARY]", 22U);

  if (!use_compact) {
    col_hdr += cli_pad_right("[LIMITS]", 18U);
  }

  col_hdr += "[MEMBERS]";
  cli_append_tui_ansi_line(
      frame,
      std::string(kCliAnsiHeaderBar) + cli_pad_right(cli_clip_plain(col_hdr, cols), cols) + std::string(kCliAnsiReset),
      cols);

  for (int i = start_idx; i < end_idx; ++i) {
    const auto& g = group_rows[static_cast<size_t>(i)];
    const bool selected = (i == selected_idx);
    const std::string pid_str = (g.pid > 0) ? std::to_string(g.pid) : "-";
    const std::string summary = std::to_string(g.running) + "/" + std::to_string(g.total) + " run" +
                                (g.failed > 0U ? (", " + std::to_string(g.failed) + " fail") : "") +
                                (g.backoff > 0U ? (", " + std::to_string(g.backoff) + " backoff") : "");
    const std::string members_csv = launcher_join_strings(g.members);
    const std::string grp_cell = cli_highlight_match(cli_clip_plain(g.name, 16U), filter_keyword, !selected);

    std::string line = selected ? "▶ " : "  ";
    line += cli_pad_right(grp_cell, 18U);
    line += cli_pad_right(cli_clip_plain(g.host_key.empty() ? "-" : g.host_key, 18U), 20U);
    line += cli_pad_right(pid_str, 9U);
    line += cli_pad_right(cli_clip_plain(summary, 20U), 22U);

    if (!use_compact) {
      line += cli_pad_right(cli_clip_plain(g.limit_status.empty() ? "-" : g.limit_status, 16U), 18U);
    }

    const size_t used_w = cli_display_width(line);

    if (cols > used_w + 1U) {
      line += cli_clip_plain(members_csv, cols - used_w);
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
        cli_clip_plain("Group Detail: " + g.name + "  host=" + (g.host_key.empty() ? "-" : g.host_key) +
                           "  members=" + std::to_string(g.total) + "  running=" + std::to_string(g.running),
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

static void cli_append_tui_events_section(std::string& frame, const Launcher::InstanceInfo& info,
                                          std::string_view sel_unit_name, size_t cols) {
  std::vector<const Launcher::LifecycleEvent*> evs;

  for (const auto& ev : info.events) {
    if (sel_unit_name.empty() || ev.unit == sel_unit_name) {
      evs.push_back(&ev);
    }
  }

  const size_t show_ev = std::min<size_t>(evs.size(), 3U);
  std::string hdr = std::string(kCliAnsiDim) + "Events";

  if (!sel_unit_name.empty()) {
    hdr.append(" (").append(sel_unit_name.data(), sel_unit_name.size()).append(")");
  }

  hdr.append(":").append(kCliAnsiReset);
  cli_append_tui_ansi_line(frame, hdr, cols);

  for (size_t i = evs.size() - show_ev; i < evs.size(); ++i) {
    const auto& ev = *evs[i];
    const std::string ts = (ev.timestamp_ns > 0U) ? Helpers::format_date(ev.timestamp_ns) : "-";
    const std::string ev_line = "  " + ts + "  " + cli_pad_right(ev.unit.empty() ? "-" : ev.unit, 16U) +
                                cli_pad_right(ev.event, 17U) + cli_sanitize_text(ev.detail);
    cli_append_tui_ansi_line(frame, cli_clip_plain(ev_line, cols), cols);
  }

  for (size_t pad = show_ev; pad < 3U; ++pad) {
    cli_append_tui_ansi_line(frame, "", cols);
  }
}

static void cli_append_tui_modal_box(std::string& frame, std::string_view title, const std::vector<std::string>& rows,
                                     size_t cols) {
  const size_t box_w = std::clamp<size_t>(cols > 4U ? (cols - 4U) : 20U, 20U, 86U);
  const std::string top_b = "┌──[ " + std::string(title) + " ]";
  const size_t fill_b = (box_w > cli_display_width(top_b) + 1U) ? (box_w - cli_display_width(top_b) - 1U) : 2U;
  cli_append_tui_ansi_line(
      frame,
      "  " + std::string(kCliAnsiModal) + top_b + cli_repeat_rule(fill_b, true) + "┐" + std::string(kCliAnsiReset),
      cols);

  for (const auto& m_row : rows) {
    cli_append_tui_ansi_line(frame,
                             "  " + std::string(kCliAnsiModal) + "│ " +
                                 cli_pad_right(cli_clip_plain(m_row, box_w - 4U), box_w - 4U) + " │" +
                                 std::string(kCliAnsiReset),
                             cols);
  }

  cli_append_tui_ansi_line(
      frame,
      "  " + std::string(kCliAnsiModal) + "└" + cli_repeat_rule(box_w - 2U, true) + "┘" + std::string(kCliAnsiReset),
      cols);
}

int cli_run_interactive_status_tui(const std::string& target, std::string_view initial_unit_filter,
                                   uint32_t initial_interval_ms, bool plain_mode, bool json_mode,
                                   const Launcher::TransportConfig& transport) {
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
                                        g_tui_stop);
  }

  enum class StateFilter : uint8_t { kAll = 0, kUnhealthy = 1, kRunning = 2, kStopped = 3 };
  enum class SortMode : uint8_t { kManifest = 0, kState = 1, kName = 2, kRestarts = 3 };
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
    bool show_detail{false};
    bool show_events{false};
    bool compact{false};
    StateFilter state_filter{StateFilter::kAll};
    SortMode sort_mode{SortMode::kManifest};
    ModalKind modal{ModalKind::kNone};
    Launcher::ControlOp confirm_op{Launcher::ControlOp::kStopUnit};
    std::string confirm_target;
    std::string confirm_prompt;
    std::string locked_unit;
    std::string filter_keyword;
    int selected_idx{0};
    int page{0};
    int last_page_size{10};
    int interval_idx{1};
    bool action_in_flight{false};
    std::string toast_text;
    std::string toast_color;
    ElapsedTimer toast_timer;
    bool has_toast{false};
    std::vector<VisibleRowMeta> visible_rows;
  } tui;

  static constexpr uint32_t kIntervalSteps[] = {200U, 500U, 1000U, 2000U, 5000U};

  for (int i = 0; i < 5; ++i) {
    if (clamped_interval <= kIntervalSteps[i]) {
      tui.interval_idx = i;
      break;
    }

    tui.interval_idx = 4;
  }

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

  auto dispatch_action = [&client, &tui, &act_loop](Launcher::ControlOp op, std::string name, std::string label) {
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
                    std::string err;
                    const bool ok = client.control(op, name, res, 15000U, &err);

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
                          tui.toast_text = "[ERR] " + (res.message.empty() ? err : res.message);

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
              tui.selected_idx = 0;
              tui.page = 0;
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

              tui.selected_idx = 0;
              tui.page = 0;
            } else if (((key.size() == 1U && static_cast<unsigned char>(key[0]) >= 0x20U &&
                         static_cast<unsigned char>(key[0]) < 0x7FU) ||
                        (!key.empty() && static_cast<unsigned char>(key[0]) >= 0x80U)) &&
                       tui.filter_keyword.size() + key.size() <= 64U) {
              tui.filter_keyword.append(key);
              tui.selected_idx = 0;
              tui.page = 0;
            }

            tui.dirty = true;
          } else if (tui.modal == ModalKind::kConfirm) {
            if (key == "y" || key == "enter") {
              const Launcher::ControlOp op = tui.confirm_op;
              const std::string cname = tui.confirm_target;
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
              dispatch_action(op, cname, label);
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
                tui.selected_idx = 0;
                tui.page = 0;
              } else if (!tui.locked_unit.empty()) {
                tui.locked_unit.clear();
                tui.selected_idx = 0;
                tui.page = 0;
              } else {
                tui.quit = true;
              }
            } else if (key == "up" || key == "k") {
              if (tui.selected_idx > 0) {
                --tui.selected_idx;
              } else if (!tui.visible_rows.empty()) {
                tui.selected_idx = 0;
              }
            } else if (key == "down" || key == "j") {
              if (tui.selected_idx + 1 < static_cast<int>(tui.visible_rows.size())) {
                ++tui.selected_idx;
              }
            } else if (key == "home") {
              tui.selected_idx = 0;
              tui.page = 0;
            } else if (key == "end") {
              if (!tui.visible_rows.empty()) {
                tui.selected_idx = static_cast<int>(tui.visible_rows.size()) - 1;
              }
            } else if (key == "left" || key == "pgup") {
              if (tui.selected_idx >= 0) {
                tui.selected_idx = std::max(0, tui.selected_idx - tui.last_page_size);
              } else if (tui.page > 0) {
                --tui.page;
              }
            } else if (key == "right" || key == "pgdown") {
              if (tui.selected_idx >= 0 && !tui.visible_rows.empty()) {
                const int max_idx = static_cast<int>(tui.visible_rows.size()) - 1;
                tui.selected_idx = std::min(max_idx, tui.selected_idx + tui.last_page_size);
              } else {
                ++tui.page;
              }
            } else if (key == "z") {
              tui.selected_idx = -1;
            } else if (key == "g") {
              tui.group_view = !tui.group_view;
              tui.visible_rows.clear();
              tui.selected_idx = 0;
              tui.page = 0;
            } else if (key == "enter") {
              const bool next = !(tui.show_detail && tui.show_events);
              tui.show_detail = next;
              tui.show_events = next;
            } else if (key == "d") {
              tui.show_detail = !tui.show_detail;
            } else if (key == "e") {
              tui.show_events = !tui.show_events;
            } else if (key == "/" || key == "i") {
              tui.modal = ModalKind::kFilter;
            } else if (key == "f") {
              tui.state_filter = static_cast<StateFilter>((static_cast<uint8_t>(tui.state_filter) + 1U) % 4U);
              tui.selected_idx = 0;
              tui.page = 0;
            } else if (key == "o") {
              tui.sort_mode = static_cast<SortMode>((static_cast<uint8_t>(tui.sort_mode) + 1U) % 4U);
            } else if (key == "c") {
              tui.compact = !tui.compact;
            } else if (key == "+" || key == "=") {
              if (tui.interval_idx > 0) {
                --tui.interval_idx;
              }
            } else if (key == "-") {
              if (tui.interval_idx < 4) {
                ++tui.interval_idx;
              }
            } else if (key == " ") {
              tui.paused = !tui.paused;
            } else if (key == "." || key == "u") {
              tui.force_refresh = true;
            } else if (key == "?" || key == "h") {
              tui.modal = ModalKind::kHelp;
            } else if (key == "s" || key == "x" || key == "r") {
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
                  tui.confirm_prompt = "Unit '" + sel.name + "' shares host (" +
                                       std::to_string(sel.colocated_count + 1U) + " units) -> " + verb + " group '" +
                                       sel.group + "'?";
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
  bool first_frame = true;
  int last_cols = 0;
  int last_rows_total = 0;
  ElapsedTimer poll_timer;
  poll_timer.start();
  CliProgressGuard connect_progress("Connecting to '" + target + "'", true);

  auto state_filter_name = [](StateFilter f) -> std::string_view {
    switch (f) {
      case StateFilter::kAll:
        return "all";
      case StateFilter::kUnhealthy:
        return "unhealthy";
      case StateFilter::kRunning:
        return "running";
      case StateFilter::kStopped:
        return "stopped";
    }

    return "all";
  };

  auto sort_mode_name = [](SortMode s) -> std::string_view {
    switch (s) {
      case SortMode::kManifest:
        return "manifest";
      case SortMode::kState:
        return "state";
      case SortMode::kName:
        return "name";
      case SortMode::kRestarts:
        return "restarts";
    }

    return "manifest";
  };

  auto contains_ci_lower = [](std::string_view haystack, std::string_view lower_needle) -> bool {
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
  };

  std::string frame_buf;
  std::string prev_frame;
  frame_buf.reserve(8192U);

  try {
    while (!g_tui_stop.load(std::memory_order_acquire)) {
      uint32_t cur_interval = 500U;
      bool paused = false;
      bool force_refresh = false;
      bool need_render = first_frame;
      bool want_events = false;
      bool want_dag = false;

      {
        std::lock_guard lock(tui.mtx);

        if (tui.quit) {
          break;
        }

        cur_interval = kIntervalSteps[tui.interval_idx];
        paused = tui.paused;
        force_refresh = tui.force_refresh;
        tui.force_refresh = false;
        want_events = tui.show_events;
        want_dag = tui.show_detail;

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

        if (client.query(fresh, want_events ? 16U : 0U, want_dag, have_info ? 2000U : 4000U, &qerr)) {
          connect_progress.clear();
          info = std::move(fresh);
          have_info = true;
          need_render = true;
        } else {
          connect_progress.clear();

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
      const int cols = (term.first > 0) ? std::max(term.first, 40) : 100;
      const int rows_total = (term.second > 0) ? std::max(term.second, 12) : 28;

      if (cols != last_cols || rows_total != last_rows_total) {
        last_cols = cols;
        last_rows_total = rows_total;
        need_render = true;
      }

      if (!need_render) {
        std::unique_lock wait_lock(tui.mtx);
        const uint32_t wait_ms = std::min<uint32_t>(cur_interval, 100U);
        tui.cv.wait_for(wait_lock, std::chrono::milliseconds(wait_ms),
                        [&tui]() { return tui.dirty || tui.quit || g_tui_stop.load(std::memory_order_acquire); });
        continue;
      }

      frame_buf.clear();

      if (first_frame) {
        prev_frame.clear();
      }

      std::string& frame = frame_buf;
      frame += first_frame ? "\033[H\033[J" : "\033[H";
      first_frame = false;

      auto emit_line = [&frame, cols](std::string_view line) {
        frame += cli_clip_ansi(line, static_cast<size_t>(cols));
        frame += "\033[K\n";
      };

      size_t n_run = 0U;
      size_t n_starting = 0U;
      size_t n_backoff = 0U;
      size_t n_fail = 0U;
      size_t n_stop = 0U;

      for (const auto& st : info.units) {
        if (st.state == Launcher::UnitState::kRunning) {
          ++n_run;
        } else if (st.next_restart_ms >= 0 && !st.manually_stopped) {
          ++n_backoff;
        } else if (st.state == Launcher::UnitState::kStarting || st.state == Launcher::UnitState::kPending) {
          ++n_starting;
        } else if (st.state == Launcher::UnitState::kFailed) {
          ++n_fail;
        } else {
          ++n_stop;
        }
      }

      std::unique_lock lock(tui.mtx);

      const std::string view_tag = tui.group_view ? "Groups" : "Units";
      std::string top = "vlink-launcher: " + cli_sanitize_text(info.name) + " (pid=" + std::to_string(info.pid) + ") ";

      if (info.phase == "starting") {
        top += std::string(kCliAnsiYellow) + "◐ starting" + std::string(kCliAnsiReset);
      } else if (info.running) {
        top += std::string(kCliAnsiGreen) + "●" + std::string(kCliAnsiReset);
      } else {
        top += std::string(kCliAnsiDim) + "○" + std::string(kCliAnsiReset);
      }

      top += " [" + view_tag + "]";

      if (cols >= 96 && info.uptime_ms > 0U) {
        top += " up " + Helpers::format_milliseconds(static_cast<int64_t>(info.uptime_ms), false);
      }

      top += " " + std::string(state_filter_name(tui.state_filter));

      if (!tui.locked_unit.empty()) {
        top += " unit=" + tui.locked_unit;
      }

      if (!tui.filter_keyword.empty()) {
        top += " /" + tui.filter_keyword;
      }

      top += " · " + std::string(sort_mode_name(tui.sort_mode)) + " · " + std::to_string(cur_interval) + "ms";

      if (tui.paused) {
        emit_line(std::string(kCliAnsiYellow) + top + " (Paused)" + std::string(kCliAnsiReset));
      } else {
        emit_line(top);
      }

      std::vector<const Launcher::UnitStatus*> unit_rows;
      std::vector<CliTuiGroupRow> group_rows;
      const std::string lower_filter = launcher_to_lower_ascii(tui.filter_keyword);

      if (!tui.group_view) {
        for (const auto& st : info.units) {
          const bool is_backoff = (st.next_restart_ms >= 0 && !st.manually_stopped);
          bool state_ok = true;

          if (tui.state_filter == StateFilter::kUnhealthy) {
            state_ok = (st.state == Launcher::UnitState::kFailed || is_backoff);
          } else if (tui.state_filter == StateFilter::kRunning) {
            state_ok = (st.state == Launcher::UnitState::kRunning);
          } else if (tui.state_filter == StateFilter::kStopped) {
            state_ok = (st.state == Launcher::UnitState::kStopped || st.state == Launcher::UnitState::kPending);
          }

          if (!state_ok) {
            continue;
          }

          if (!tui.locked_unit.empty() && st.name != tui.locked_unit) {
            continue;
          }

          if (!lower_filter.empty() && !contains_ci_lower(st.name, lower_filter) &&
              !contains_ci_lower(st.group, lower_filter) && !contains_ci_lower(st.host_key, lower_filter) &&
              !contains_ci_lower(st.last_error, lower_filter)) {
            continue;
          }

          unit_rows.push_back(&st);
        }

        if (tui.sort_mode == SortMode::kName) {
          std::sort(unit_rows.begin(), unit_rows.end(),
                    [](const Launcher::UnitStatus* a, const Launcher::UnitStatus* b) { return a->name < b->name; });
        } else if (tui.sort_mode == SortMode::kRestarts) {
          std::sort(unit_rows.begin(), unit_rows.end(),
                    [](const Launcher::UnitStatus* a, const Launcher::UnitStatus* b) {
                      return a->restart_count > b->restart_count;
                    });
        } else if (tui.sort_mode == SortMode::kState) {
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
          std::sort(
              unit_rows.begin(), unit_rows.end(),
              [&rank](const Launcher::UnitStatus* a, const Launcher::UnitStatus* b) { return rank(a) < rank(b); });
        }

        tui.visible_rows.clear();
        tui.visible_rows.reserve(unit_rows.size());

        for (const auto* u : unit_rows) {
          tui.visible_rows.push_back(VisibleRowMeta{u->name, u->group, u->colocated_units.size()});
        }
      } else {
        std::map<std::string, CliTuiGroupRow> grouped;

        for (const auto& st : info.units) {
          if (st.group.empty()) {
            continue;
          }

          auto& gr = grouped[st.group];
          gr.name = st.group;
          ++gr.total;
          gr.members.push_back(st.name);

          if (st.state == Launcher::UnitState::kRunning) {
            ++gr.running;
          } else if (st.next_restart_ms >= 0 && !st.manually_stopped) {
            ++gr.backoff;
          } else if (st.state == Launcher::UnitState::kFailed) {
            ++gr.failed;
          }

          gr.max_restarts_seen = std::max(gr.max_restarts_seen, st.restart_count);

          if (gr.host_key.empty() && !st.host_key.empty()) {
            gr.host_key = st.host_key;
          }

          if (gr.pid <= 0 && st.pid > 0) {
            gr.pid = st.pid;
          }

          if (gr.limit_status.empty() && !st.limit_status.empty()) {
            gr.limit_status = st.limit_status;
          }
        }

        for (auto& kv : grouped) {
          const auto& g = kv.second;
          bool state_ok = true;

          if (tui.state_filter == StateFilter::kUnhealthy) {
            state_ok = (g.failed > 0U || g.backoff > 0U);
          } else if (tui.state_filter == StateFilter::kRunning) {
            state_ok = (g.running > 0U);
          } else if (tui.state_filter == StateFilter::kStopped) {
            state_ok = (g.running == 0U && g.failed == 0U && g.backoff == 0U);
          }

          if (!state_ok) {
            continue;
          }

          if (!lower_filter.empty() && !contains_ci_lower(kv.first, lower_filter)) {
            continue;
          }

          group_rows.push_back(std::move(kv.second));
        }

        if (tui.sort_mode == SortMode::kName) {
          std::sort(group_rows.begin(), group_rows.end(),
                    [](const CliTuiGroupRow& a, const CliTuiGroupRow& b) { return a.name < b.name; });
        } else if (tui.sort_mode == SortMode::kRestarts) {
          std::sort(group_rows.begin(), group_rows.end(), [](const CliTuiGroupRow& a, const CliTuiGroupRow& b) {
            return a.max_restarts_seen > b.max_restarts_seen;
          });
        } else if (tui.sort_mode == SortMode::kState) {
          auto grank = [](const CliTuiGroupRow& g) -> int {
            if (g.failed > 0U) {
              return 0;
            }

            if (g.backoff > 0U) {
              return 1;
            }

            if (g.running > 0U) {
              return 2;
            }

            return 3;
          };
          std::sort(group_rows.begin(), group_rows.end(),
                    [&grank](const CliTuiGroupRow& a, const CliTuiGroupRow& b) { return grank(a) < grank(b); });
        }

        tui.visible_rows.clear();
        tui.visible_rows.reserve(group_rows.size());

        for (const auto& g : group_rows) {
          tui.visible_rows.push_back(VisibleRowMeta{g.name, g.name, 0U});
        }
      }

      const int item_count = static_cast<int>(tui.visible_rows.size());

      if (item_count == 0) {
        tui.selected_idx = -1;
        tui.page = 0;
      } else if (tui.selected_idx >= item_count) {
        tui.selected_idx = item_count - 1;
      }

      const bool allow_drawer = (rows_total >= 15) && (tui.show_detail || tui.show_events);
      const int drawer_lines = allow_drawer ? (1 + (tui.show_detail ? 2 : 0) + (tui.show_events ? 4 : 0)) : 0;
      int modal_lines = 0;

      if (tui.modal == ModalKind::kHelp) {
        modal_lines = 6;
      } else if (tui.modal != ModalKind::kNone) {
        modal_lines = 4;
      }

      const int reserved_lines = 5 + drawer_lines + modal_lines;
      const int page_size = std::max(3, rows_total - reserved_lines);
      tui.last_page_size = page_size;
      const int total_pages = std::max(1, (item_count + page_size - 1) / page_size);
      const bool use_compact = tui.compact || (cols < 108);

      if (tui.selected_idx >= 0) {
        tui.page = tui.selected_idx / page_size;
      }

      tui.page = std::clamp(tui.page, 0, total_pages - 1);
      const int start_idx = tui.page * page_size;
      const int end_idx = std::min(item_count, start_idx + page_size);

      if (!tui.group_view) {
        cli_append_tui_unit_table(frame, unit_rows, start_idx, end_idx, tui.selected_idx, tui.filter_keyword,
                                  use_compact, static_cast<size_t>(cols));
      } else {
        cli_append_tui_group_table(frame, group_rows, start_idx, end_idx, tui.selected_idx, tui.filter_keyword,
                                   use_compact, static_cast<size_t>(cols));
      }

      if (item_count == 0) {
        emit_line(
            std::string(kCliAnsiDim) +
            (tui.group_view ? "  (No declared groups in this instance)" : "  (No units match the current filter)") +
            std::string(kCliAnsiReset));
      }

      if (allow_drawer) {
        emit_line(std::string(kCliAnsiDim) + cli_repeat_rule(static_cast<size_t>(cols), true) +
                  std::string(kCliAnsiReset));
        std::string sel_unit_name;

        if (!tui.group_view && tui.selected_idx >= 0 && tui.selected_idx < static_cast<int>(unit_rows.size())) {
          sel_unit_name = unit_rows[static_cast<size_t>(tui.selected_idx)]->name;
        }

        if (tui.show_detail) {
          cli_append_tui_detail_section(frame, info, tui.group_view, tui.selected_idx, unit_rows, group_rows,
                                        static_cast<size_t>(cols));
        }

        if (tui.show_events) {
          cli_append_tui_events_section(frame, info, sel_unit_name, static_cast<size_t>(cols));
        }
      }

      if (tui.modal != ModalKind::kNone) {
        std::string m_title;
        std::vector<std::string> m_rows;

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

          if (!tui.confirm_prompt.empty()) {
            m_rows.push_back(tui.confirm_prompt);
          } else {
            m_rows.push_back(verb + " " + (is_grp ? "group '" : "unit '") + tui.confirm_target + "'?");
          }

          m_rows.emplace_back("[y / Enter] Confirm   [n / Esc] Cancel");
        } else if (tui.modal == ModalKind::kFilter) {
          m_title = "Live Filter";
          m_rows.push_back("> " + tui.filter_keyword + "_   (" + std::to_string(item_count) + " matched)");
          m_rows.emplace_back("[Enter] Keep Filter   [Backspace] Edit   [Esc] Clear");
        } else {
          m_title = "VLink Launcher TUI Help";
          m_rows.emplace_back("Nav:     ↑↓ / j k  Row      ←→ / PgUp PgDn  Page      Home / End / z");
          m_rows.emplace_back("Control: s Start   x Stop   r Restart  (co-located units escalate to group)");
          m_rows.emplace_back("View:    g Groups  Enter / d / e  Detail & Events Drawer   c Compact");
          m_rows.emplace_back("Filter:  / or i  Live Search   f State   o Sort   +/- Rate   Space/.   q/Esc");
        }

        cli_append_tui_modal_box(frame, m_title, m_rows, static_cast<size_t>(cols));
      }

      emit_line(std::string(kCliAnsiDim) + cli_repeat_rule(static_cast<size_t>(cols), true) +
                std::string(kCliAnsiReset));

      if (tui.has_toast) {
        emit_line(tui.toast_color + cli_clip_plain(tui.toast_text, static_cast<size_t>(cols)) +
                  std::string(kCliAnsiReset));
      } else {
        emit_line(
            std::string(kCliAnsiDim) +
            "Keys: ↑↓ Nav  s Start  x Stop  r Restart  g Groups  Enter Drawer  / Filter  f State  . Refresh  ? Help  "
            "q Quit" +
            std::string(kCliAnsiReset));
      }

      auto toggle_ch = [](char ch, bool on) -> std::string {
        if (!on) {
          return std::string(1U, ch);
        }

        return std::string(kCliAnsiUnderline) + std::string(1U, ch) + std::string(kCliAnsiReset);
      };

      const std::string page_badge = std::string(kCliAnsiHeaderBar) + "<" + std::to_string(tui.page + 1) + "/" +
                                     std::to_string(total_pages) + ">" + std::string(kCliAnsiReset);
      const std::string toggles =
          " [ " + toggle_ch('G', tui.group_view) + " " + toggle_ch('D', tui.show_detail) + " " +
          toggle_ch('E', tui.show_events) + " " + toggle_ch('F', tui.state_filter != StateFilter::kAll) + " " +
          toggle_ch('O', tui.sort_mode != SortMode::kManifest) + " " + toggle_ch('C', use_compact) + " " +
          toggle_ch('I', !tui.filter_keyword.empty()) + " ]";
      std::string counts = " | Units: " + std::to_string(info.units.size()) + " (" + std::to_string(n_run) + " run";

      if (n_starting > 0U) {
        counts += " · " + std::to_string(n_starting) + " start";
      }

      counts += " · " + std::to_string(n_backoff) + " backoff · " + std::to_string(n_fail) + " fail · " +
                std::to_string(n_stop) + " stop)";
      std::string footer_bar = page_badge;
      footer_bar += toggles;
      footer_bar += counts;
      frame += cli_clip_ansi(footer_bar, static_cast<size_t>(cols));
      frame += "\033[K\033[J";

      tui.dirty = false;
      lock.unlock();

      if (frame != prev_frame) {
        VLINK_TERM_OUT << frame << TerminalStream::flush_manip;
        prev_frame = frame;
      }

      lock.lock();

      const uint32_t wait_ms = std::min<uint32_t>(cur_interval, 100U);
      tui.cv.wait_for(lock, std::chrono::milliseconds(wait_ms),
                      [&tui]() { return tui.dirty || tui.quit || g_tui_stop.load(std::memory_order_acquire); });
    }
  } catch (const std::exception& ex) {
    connect_progress.clear();
    guards.restore_cursor(false);
    VLOG_E("Launcher TUI aborted with exception: ", ex.what());
    cli_print_error(std::string("Launcher TUI aborted: ") + ex.what(), true);
    return 1;
  }

  return 0;
}

}  // namespace vlink
