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
#include <vlink/base/deadline_timer.h>
#include <vlink/base/elapsed_timer.h>
#include <vlink/base/helpers.h>
#include <vlink/base/logger.h>
#include <vlink/base/terminal_stream.h>
#include <vlink/base/thread_pool.h>
#include <vlink/base/utils.h>
//
#include <nlohmann/json.hpp>
//
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <numeric>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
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
  if (!::isatty(STDIN_FILENO)) {
    return false;
  }

  const pid_t fg_pgrp = ::tcgetpgrp(STDIN_FILENO);
  return fg_pgrp == -1 || fg_pgrp == ::getpgrp();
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

    if (sz.first <= 4) {
      active_ = false;
      return;
    }

    const auto max_w = static_cast<size_t>(sz.first - 1);
    VLINK_TERM_OUT << kCliAnsiYellow << cli_clip_plain(std::string(text) + "...", max_w) << kCliAnsiReset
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

static std::string cli_highlight_match(std::string text, std::string_view lower_needle, bool selected) {
  if (lower_needle.empty() || text.empty()) {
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
    out += selected ? "\033[24m" : "\033[22;24m";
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
  const size_t limit = with_ellipsis ? (max_cols - 3U) : max_cols;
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

  clean.resize(byte_pos);

  if (with_ellipsis) {
    clean += "...";
  }

  return clean;
}

static void cli_append_clipped_ansi(std::string& out, std::string_view text, size_t max_cols, bool pad = false) {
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

  if (pad) {
    if (i < text.size() && cols < max_cols && saw_ansi) {
      out += "\033[24m";
    }

    out.append(max_cols - cols, ' ');
  } else if (i < text.size() && saw_ansi) {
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

static std::string_view cli_state_color(const Launcher::UnitStatus& st) {
  if (st.next_restart_ms >= 0 && !st.manually_stopped) {
    return kCliAnsiYellow;
  }

  switch (st.state) {
    case Launcher::UnitState::kRunning:
      return kCliAnsiGreen;
    case Launcher::UnitState::kStarting:
    case Launcher::UnitState::kStopping:
      return kCliAnsiYellow;
    case Launcher::UnitState::kFailed:
      return kCliAnsiRed;
    case Launcher::UnitState::kStopped:
    case Launcher::UnitState::kPending:
      return kCliAnsiDim;
    case Launcher::UnitState::kStandby:
      return kCliAnsiCyan;
  }

  return {};
}

static std::string cli_format_state_label(const Launcher::UnitStatus& st, bool colorize) {
  const auto label = st.next_restart_ms >= 0 && !st.manually_stopped ? "backoff" : launcher_to_string(st.state);

  if (!colorize) {
    return std::string(label);
  }

  return std::string(cli_state_color(st)) + std::string(label) + std::string(kCliAnsiReset);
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
    return cli_sanitize_text(kind);
  }

  if (kind == "ready" || kind == "remote_group_ready" || kind == "started" || kind == "control_ok") {
    return std::string(kCliAnsiGreen) + cli_sanitize_text(kind) + std::string(kCliAnsiReset);
  }

  if (kind == "failed" || kind == "watchdog_timeout" || kind == "control_failed") {
    return std::string(kCliAnsiRed) + cli_sanitize_text(kind) + std::string(kCliAnsiReset);
  }

  if (kind == "backoff" || kind == "restart_scheduled" || kind == "restarting" || kind == "control_expired") {
    return std::string(kCliAnsiYellow) + cli_sanitize_text(kind) + std::string(kCliAnsiReset);
  }

  return std::string(kCliAnsiDim) + cli_sanitize_text(kind) + std::string(kCliAnsiReset);
}

void cli_print_box_header(std::string& out, std::string_view title, std::initializer_list<std::string_view> lines,
                          size_t width, bool colorize) {
  if (!colorize && VLINK_TERM_OUT.is_tty()) {
    width = std::min(width, cli_panel_width(true));
  }

  if (width <= 14U || (!colorize && width < cli_display_width(title) + 14U)) {
    out += colorize ? cli_clip_plain(title, width) : title;
    out += '\n';

    for (const auto& line : lines) {
      out += colorize ? cli_clip_ansi(line, width) : line;
      out += '\n';
    }

    return;
  }

  const auto accent = colorize ? kCliAnsiCyan : std::string_view{};
  const auto bold = colorize ? kCliAnsiBold : std::string_view{};
  const auto reset = colorize ? kCliAnsiReset : std::string_view{};
  const auto clean_title = cli_clip_plain(title, width - 14U);
  const auto prefix_w = 11U + cli_display_width(clean_title);
  out.append(accent).append("+-------- ").append(bold).append(clean_title).append(reset);
  out.append(accent).append(" ").append(width - prefix_w, '-').append(reset).push_back('\n');

  for (const auto& line : lines) {
    out.append(accent).append("| ").append(reset);

    if (!colorize || cli_display_width(line) <= width - 2U) {
      out += line;
    } else if (line.find('\033') == std::string_view::npos) {
      out += cli_clip_plain(line, width - 2U);
    } else {
      out += cli_clip_ansi(line, width - 2U);
    }

    out += '\n';
  }

  out.append(accent).append("+").append(width - 1U, '-').append(reset).push_back('\n');
}

void cli_write_stdout(std::string_view text) { VLINK_TERM_OUT << text << TerminalStream::flush_manip; }

void cli_write_json(const nlohmann::ordered_json& value, int indent) {
  auto text = value.dump(indent, ' ', false, nlohmann::ordered_json::error_handler_t::replace);
  text.push_back('\n');
  cli_write_stdout(text);
}

void cli_print_error(std::string_view msg, bool allow_color) {
  const std::string clean = cli_sanitize_text(msg);

  if (allow_color && cli_stderr_color_allowed()) {
    std::cerr << kCliAnsiRed << "[ERR] " << kCliAnsiReset << clean << "\n";
  } else {
    std::cerr << "Error: " << clean << "\n";
  }
}

std::string cli_render_graph(std::string_view name, const std::vector<LauncherDagNode>& nodes, bool schedulers,
                             bool colorize) {
  std::string out;
  const auto accent = colorize ? kCliAnsiCyan : std::string_view{};
  const auto bold = colorize ? kCliAnsiBold : std::string_view{};
  const auto reset = colorize ? kCliAnsiReset : std::string_view{};
  const size_t width = cli_panel_width(colorize);
  out.append(bold).append(schedulers ? "Scheduler DAGs" : "Startup DAG").append(reset);
  out += "  " + cli_sanitize_text(name) + "  (" + std::to_string(nodes.size()) +
         (nodes.size() == 1U ? " node)\n" : " nodes)\n");

  if (nodes.empty()) {
    out += schedulers ? "No DAG tasks in the selected schedulers.\n" : "No units selected.\n";
  }

  for (const auto& [key, members] : launcher_group_dag_nodes(nodes)) {
    const auto& [group, scheduler] = key;
    out += '\n';

    if (!group.empty()) {
      out.append(accent).append(cli_sanitize_text(group));

      if (!scheduler.empty()) {
        out.append(" / ").append(cli_sanitize_text(scheduler));
      }

      out.append(reset).push_back('\n');
    }

    for (const auto* node : members) {
      const auto label = cli_sanitize_text(node->name);
      out.append("  ").append(bold).append(label).append(reset);
      size_t used = 2U + cli_display_width(label);

      auto append_deps = [&out, &used, width, colorize](const std::vector<std::string>& deps, std::string_view prefix) {
        for (const auto& dep : deps) {
          const auto value = cli_sanitize_text(dep);
          const size_t cols = cli_display_width(value);
          out += prefix;
          used += cli_display_width(prefix);

          if (colorize && used + 1U + cols > width) {
            out += "\n   ";
            used = 3U;
          }

          out.append(" ").append(value);
          used += cols + 1U;
          prefix = ",";
        }
      };

      append_deps(node->deps, " <-");

      if (!node->soft_deps.empty()) {
        append_deps(node->soft_deps, "  (after");
        out += ')';
      }

      out += '\n';
    }
  }

  return out;
}

static const char* cli_ready_source(const Launcher::UnitStatus& st) noexcept {
  if (st.is_module) {
    return st.mode == Launcher::UnitMode::kPlugin ? "plugin" : "host_handshake";
  }

  return st.notify_ready ? "notify" : "process_started";
}

static nlohmann::ordered_json cli_unit_status_to_json(const Launcher::UnitStatus& st, bool detail) {
  nlohmann::ordered_json row;
  row.emplace("name", st.name);
  row.emplace("group", st.group);
  row.emplace("is_module", st.is_module);
  row.emplace("mode", launcher_to_string(st.mode));
  row.emplace("state", launcher_to_string(st.state));
  row.emplace("pid", st.pid);
  row.emplace("exit_code", st.exit_code);
  row.emplace("restart_count", st.restart_count);
  row.emplace("status_text", st.status_text);
  row.emplace("last_error", st.last_error);
  row.emplace("limit_status", st.limit_status);
  row.emplace("cgroup_path", st.cgroup_path);
  row.emplace("required", st.required);
  row.emplace("ready", st.ready);
  row.emplace("ready_source", cli_ready_source(st));
  row.emplace("ready_age_ms", st.ready_age_ms);
  row.emplace("notify_ready", st.notify_ready);
  row.emplace("manually_stopped", st.manually_stopped);
  row.emplace("watchdog_ms", st.watchdog_ms);
  row.emplace("max_restarts", st.max_restarts);
  row.emplace("heartbeat_age_ms", st.heartbeat_age_ms);
  row.emplace("next_restart_ms", st.next_restart_ms);
  row.emplace("host_key", st.host_key);
  row.emplace("colocated_count", st.colocated_count());

  if (detail) {
    row["colocated_units"] = st.colocated_units();
  }

  return row;
}

static nlohmann::ordered_json cli_lifecycle_event_to_json(const Launcher::LifecycleEvent& ev) {
  return nlohmann::ordered_json{{"seq", ev.seq},     {"timestamp_ns", ev.timestamp_ns},
                                {"unit", ev.unit},   {"group", ev.group},
                                {"event", ev.event}, {"detail", ev.detail}};
}

static nlohmann::ordered_json cli_dag_task_diag_to_json(const Launcher::DagTaskDiag& task, bool perf) {
  nlohmann::ordered_json row{{"scheduler", task.scheduler}, {"budget_ms", task.budget_ms}, {"name", task.name},
                             {"runs", task.runs},           {"failures", task.failures},   {"last_us", task.last_us},
                             {"max_us", task.max_us},       {"enabled", task.enabled}};

  if (perf) {
    row["sample_count"] = task.sample_count;
    row["p50_us"] = task.p50_us;
    row["p95_us"] = task.p95_us;
    row["p99_us"] = task.p99_us;
    row["rate_hz"] = task.rate_hz;
  }

  return row;
}

static bool cli_scheduler_matches(const Launcher::InstanceInfo& info, const Launcher::SchedulerDiag& diag,
                                  std::string_view unit_filter) {
  return unit_filter.empty() ||
         std::any_of(diag.unit_indices.begin(), diag.unit_indices.end(),
                     [&info, unit_filter](uint32_t i) { return info.units[i].name == unit_filter; });
}

static bool wait_for_refresh(uint32_t interval_ms, const std::atomic<bool>* stop_flag) {
  const DeadlineTimer deadline(interval_ms);

  while (stop_flag == nullptr || !stop_flag->load(std::memory_order_acquire)) {
    const auto rem = deadline.remaining_time();
    if (rem <= 0) {
      return true;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(std::min<int64_t>(rem, 100)));
  }

  return false;
}

bool cli_query_status(LauncherClient& client, CliStatusSnapshot& snapshot, uint32_t max_events, bool include_dag,
                      uint32_t timeout_ms, uint64_t& query_us, std::string& error_msg, const CliStatusOptions& options,
                      const std::atomic<bool>* stop_flag) {
  const bool brief = options.summary || options.failed || !options.group.empty() || options.processes;
  LauncherClient::QueryOptions query;
  query.max_events = brief ? 0U : max_events;
  query.include_dag = include_dag && !brief;
  query.processes = options.processes;
  query.perf = options.perf;
  query.include_hosts = options.schedulers && query.include_dag;

  if (!options.routines) {
    snapshot.status.routines.clear();
    snapshot.components.clear();
  }

  const auto& info = snapshot.status.info;
  const auto fetch = [&client, &snapshot, &query, &error_msg, &query_us, &options](uint32_t timeout) {
    ElapsedTimer timer(ElapsedTimer::kCpuTimestamp, ElapsedTimer::kMicro);
    timer.start();
    const bool ok = options.routines ? client.query(snapshot.status, snapshot.components, query, timeout, &error_msg)
                                     : client.query(snapshot.status.info, query, timeout, &error_msg);
    query_us = static_cast<uint64_t>(timer.get());
    return ok;
  };
  const DeadlineTimer deadline(timeout_ms);
  bool ok = fetch(timeout_ms);

  if (ok && options.warmup) {
    const bool need_cpu = options.processes && !info.processes.empty() &&
                          std::none_of(info.processes.begin(), info.processes.end(),
                                       [](const auto& process) { return process.cpu_percent >= 0.0; });
    const bool host_perf = options.perf && std::any_of(info.units.begin(), info.units.end(),
                                                       [](const auto& unit) { return unit.is_module && unit.pid > 0; });

    for (int i = host_perf ? 2 : 1; i > 0 && ok; --i) {
      const bool need_perf =
          options.perf && std::any_of(info.dag_tasks.begin(), info.dag_tasks.end(),
                                      [](const auto& task) { return task.enabled && task.sample_count == 0U; });

      const auto delay_ms = options.perf ? 500U : 250U;

      if ((!need_cpu && !need_perf && info.pending_hosts == 0U) || deadline.remaining_time() <= delay_ms ||
          !wait_for_refresh(delay_ms, stop_flag) || deadline.has_expired()) {
        break;
      }

      ok = fetch(static_cast<uint32_t>(std::min<int64_t>(2000, deadline.remaining_time())));
    }
  }

  if (ok && !options.group.empty() && !(info.phase == "starting" && info.units.empty()) &&
      std::none_of(info.units.begin(), info.units.end(),
                   [&options](const auto& unit) { return unit.group == options.group; })) {
    error_msg = "No active units in group '" + std::string(options.group) + "'.";
    return false;
  }

  return ok;
}

// CliUnitCounts
struct CliUnitCounts final {
  size_t running{0U};
  size_t starting{0U};
  size_t stopping{0U};
  size_t stopped{0U};
  size_t standby{0U};
  size_t backoff{0U};
  size_t failed{0U};

  void add(const Launcher::UnitStatus& st) noexcept {
    if (st.state == Launcher::UnitState::kRunning) {
      ++running;
    } else if (st.next_restart_ms >= 0 && !st.manually_stopped) {
      ++backoff;
    } else if (st.state == Launcher::UnitState::kStarting || st.state == Launcher::UnitState::kPending) {
      ++starting;
    } else if (st.state == Launcher::UnitState::kStopping) {
      ++stopping;
    } else if (st.state == Launcher::UnitState::kStandby) {
      ++standby;
    } else if (st.state == Launcher::UnitState::kFailed) {
      ++failed;
    } else {
      ++stopped;
    }
  }
};

static bool cli_matches_unit(const Launcher::UnitStatus& unit, std::string_view name, const CliStatusOptions& options) {
  return (name.empty() || unit.name == name) && (options.group.empty() || unit.group == options.group) &&
         (!options.failed || unit.state == Launcher::UnitState::kFailed);
}

static bool cli_contains_ci_lower(std::string_view haystack, std::string_view lower_needle) {
  if (lower_needle.empty()) {
    return true;
  }

  if (haystack.size() < lower_needle.size()) {
    return false;
  }

  std::array<char, launcher::kMaxDetailSize> lower;

  if VUNLIKELY (haystack.size() > lower.size()) {
    return launcher_to_lower_ascii(haystack).find(lower_needle) != std::string::npos;
  }

  std::transform(haystack.begin(), haystack.end(), lower.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return std::string_view(lower.data(), haystack.size()).find(lower_needle) != std::string_view::npos;
}

// CliProcessSort
enum class CliProcessSort : uint8_t {
  kCpu = 0,
  kMemory = 1,
  kPid = 2,
};

// CliProcessRow
struct CliProcessRow final {
  const Launcher::ProcessDiag* diag{nullptr};
  std::vector<std::string_view> units;

  [[nodiscard]] bool has_metrics() const noexcept {
    return diag->rss_bytes >= 0 || diag->cpu_percent >= 0.0 || diag->threads >= 0 || diag->uptime_ms >= 0;
  }
};

static std::vector<CliProcessRow> cli_process_rows(const Launcher::InstanceInfo& info, std::string_view unit_filter,
                                                   std::string_view lower_filter = {},
                                                   CliProcessSort sort = CliProcessSort::kPid) {
  std::vector<CliProcessRow> rows;
  rows.reserve(info.processes.size());
  std::unordered_map<int64_t, size_t> indices;
  indices.reserve(info.processes.size());

  for (const auto& diag : info.processes) {
    if (indices.emplace(diag.pid, rows.size()).second) {
      rows.emplace_back().diag = &diag;
    }
  }

  for (const auto& unit : info.units) {
    const auto pid = unit.is_module && unit.mode == Launcher::UnitMode::kPlugin ? info.pid : unit.pid;
    const auto it = indices.find(pid);

    if (it != indices.end()) {
      rows[it->second].units.push_back(unit.name);
    }
  }

  if (!unit_filter.empty() || !lower_filter.empty()) {
    const auto exclude = [unit_filter, lower_filter, &info](const CliProcessRow& row) {
      if (!unit_filter.empty() && std::find(row.units.begin(), row.units.end(), unit_filter) == row.units.end()) {
        return true;
      }

      if (lower_filter.empty() || (row.diag->pid == info.pid && cli_contains_ci_lower("launcher", lower_filter)) ||
          std::to_string(row.diag->pid).find(lower_filter) != std::string::npos) {
        return false;
      }

      return std::none_of(row.units.begin(), row.units.end(),
                          [lower_filter](std::string_view name) { return cli_contains_ci_lower(name, lower_filter); });
    };
    rows.erase(std::remove_if(rows.begin(), rows.end(), exclude), rows.end());
  }

  std::sort(rows.begin(), rows.end(), [sort](const auto& lhs, const auto& rhs) {
    if (sort == CliProcessSort::kCpu && lhs.diag->cpu_percent != rhs.diag->cpu_percent) {
      return lhs.diag->cpu_percent > rhs.diag->cpu_percent;
    }

    if (sort == CliProcessSort::kMemory && lhs.diag->rss_bytes != rhs.diag->rss_bytes) {
      return lhs.diag->rss_bytes > rhs.diag->rss_bytes;
    }

    return lhs.diag->pid < rhs.diag->pid;
  });
  return rows;
}

nlohmann::ordered_json cli_instance_info_to_json(const CliStatusSnapshot& snapshot, std::string_view unit_filter,
                                                 uint64_t query_us, bool include_events,
                                                 const CliStatusOptions& options) {
  const auto& info = snapshot.status.info;
  nlohmann::ordered_json dag_json = nlohmann::ordered_json::array();

  for (const auto& d : info.dag_tasks) {
    if (unit_filter.empty() || d.name == unit_filter) {
      dag_json.push_back(cli_dag_task_diag_to_json(d, options.perf));

      if (options.schedulers) {
        dag_json.back()["scheduler_index"] = unit_filter.empty() ? d.scheduler_index : 0U;
      }
    }
  }

  nlohmann::ordered_json doc{{"name", info.name},
                             {"pid", info.pid},
                             {"hostname", info.hostname},
                             {"running", info.running},
                             {"proxy_enabled", info.proxy_enabled},
                             {"proxy_use_iox", info.proxy_use_iox},
                             {"phase", info.phase},
                             {"uptime_ms", info.uptime_ms},
                             {"query_us", query_us},
                             {"config_path", info.config_path}};

  if (options.processes) {
    auto rows = nlohmann::ordered_json::array();

    for (const auto& row : cli_process_rows(info, unit_filter)) {
      const auto& p = *row.diag;
      rows.push_back({{"pid", p.pid},
                      {"units", row.units},
                      {"cpu_percent", p.cpu_percent},
                      {"rss_bytes", p.rss_bytes},
                      {"threads", p.threads},
                      {"uptime_ms", p.uptime_ms},
                      {"memory_limit_bytes", p.memory_limit_bytes},
                      {"cpu_quota_pct", p.cpu_quota_pct}});
    }

    doc["processes"] = std::move(rows);
    return doc;
  }

  if (options.schedulers || !dag_json.empty()) {
    doc["dag_tasks"] = std::move(dag_json);
  }

  if (options.schedulers) {
    nlohmann::ordered_json rows = nlohmann::ordered_json::array();

    for (const auto& diag : info.schedulers) {
      if (!cli_scheduler_matches(info, diag, unit_filter)) {
        continue;
      }

      auto units = nlohmann::ordered_json::array();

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

    if (options.routines) {
      auto routines = nlohmann::ordered_json::array();

      for (const auto& routine : snapshot.status.routines) {
        const auto& st = routine.stats;

        if (unit_filter.empty() || unit_filter == st.unit) {
          routines.push_back({{"scheduler_index", unit_filter.empty() ? routine.scheduler_index : 0U},
                              {"unit", st.unit},
                              {"name", st.name},
                              {"state", st.state},
                              {"priority", st.priority},
                              {"worker", st.worker},
                              {"resumes", st.resumes},
                              {"last_wait_us", st.last_wait_us},
                              {"max_wait_us", st.max_wait_us},
                              {"last_run_us", st.last_run_us},
                              {"max_run_us", st.max_run_us},
                              {"migrations", st.migrations}});
        }
      }

      doc["routines"] = std::move(routines);
      doc["routine_limit_reached"] = snapshot.status.routines.size() >= launcher::kMaxUnitListSize;

      auto components = nlohmann::ordered_json::array();

      for (const auto& component : snapshot.components) {
        const auto& name = info.units[component.unit_index].name;

        if (unit_filter.empty() || unit_filter == name) {
          components.push_back({{"unit", name}, {"processed", component.processed}, {"dropped", component.dropped}});
        }
      }

      doc["components"] = std::move(components);
    }

    doc["pending_hosts"] = info.pending_hosts;
    doc["schedulers"] = std::move(rows);
    return doc;
  }

  CliUnitCounts counts;
  nlohmann::ordered_json units = nlohmann::ordered_json::array();

  for (const auto& st : info.units) {
    if (!cli_matches_unit(st, unit_filter, options)) {
      continue;
    }

    if (options.summary) {
      counts.add(st);
    } else {
      units.push_back(cli_unit_status_to_json(st, !unit_filter.empty()));
    }
  }

  if (options.summary) {
    doc["summary"] = {{"running", counts.running}, {"starting", counts.starting}, {"stopping", counts.stopping},
                      {"stopped", counts.stopped}, {"standby", counts.standby},   {"backoff", counts.backoff},
                      {"failed", counts.failed}};
    return doc;
  }

  doc["units"] = std::move(units);

  if (include_events && !options.failed && options.group.empty()) {
    nlohmann::ordered_json events_json = nlohmann::ordered_json::array();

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
    VLINK_TERM_OUT << kCliAnsiGreen << "[OK]  " << kCliAnsiReset << clean << TerminalStream::endl;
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
    const std::string csv = cli_sanitize_text(launcher_join_strings(res.affected_units));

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

static std::string cli_process_header(size_t cols, bool interactive = false) {
  std::string header = interactive ? "[PID]      [CPU%]   [RSS MiB]   " : "  PID        CPU%    RSS MiB   ";

  if (cols >= 66U) {
    header += interactive ? "[THREADS]  [UPTIME]     " : "THREADS UPTIME      ";
  }

  return header + (interactive ? "[UNITS]" : "UNITS");
}

static std::string cli_process_line(const CliProcessRow& row, int64_t launcher_pid, size_t cols, bool selected,
                                    std::string_view lower_filter, bool interactive = false) {
  const auto& p = *row.diag;
  std::string line = interactive ? "" : "  ";
  line += cli_pad_right(std::to_string(p.pid), 11U);
  line += cli_pad_right(p.cpu_percent < 0 ? "-" : Helpers::double_to_string(p.cpu_percent, 1), interactive ? 9U : 8U);
  line += cli_pad_right(p.rss_bytes < 0 ? "-" : Helpers::double_to_string(p.rss_bytes / 1048576.0, 1),
                        interactive ? 12U : 10U);

  if (cols >= 66U) {
    line += cli_pad_right(p.threads < 0 ? "-" : std::to_string(p.threads), interactive ? 11U : 8U);
    line += cli_pad_right(cli_format_duration_compact(p.uptime_ms), interactive ? 13U : 12U);
  }

  if (p.pid == launcher_pid) {
    line += row.units.empty() ? "[launcher]" : "[launcher] ";
  }

  const auto units = launcher_join_strings(row.units);
  const size_t remaining = cols > line.size() ? cols - line.size() : 0U;
  line += cli_highlight_match(interactive ? cli_clip_plain(units, remaining) : cli_sanitize_text(units), lower_filter,
                              selected);
  return line;
}

static std::array<std::string, 2> cli_process_detail(const CliProcessRow& row) {
  const auto& p = *row.diag;
  const auto cpu = p.cpu_quota_pct == 0U ? "-" : std::to_string(p.cpu_quota_pct) + "%";
  const auto memory = p.memory_limit_bytes == 0U ? "-" : std::to_string(p.memory_limit_bytes / 1048576U) + " MiB";
  const auto threads = p.threads < 0 ? "-" : std::to_string(p.threads);

  std::array<std::string, 2> detail;
  detail[0].append("  PID ").append(std::to_string(p.pid)).append("  Configured limits: CPU=").append(cpu);
  detail[0].append("  memory=").append(memory);
  detail[1].append("  Units=").append(std::to_string(row.units.size())).append("  threads=").append(threads);
  detail[1].append("  uptime=").append(cli_format_duration_compact(p.uptime_ms));
  return detail;
}

static constexpr std::string_view kNoProcessData = "No process metrics available for this selection.";
static constexpr std::string_view kPerfWarmup = "Sampling... use --watch or query again within 5s.";

static std::string cli_perf_line(const Launcher::InstanceInfo& info, size_t scheduler_index,
                                 std::string_view unit_filter, size_t cols) {
  const Launcher::DagTaskDiag* slowest = nullptr;

  for (const auto& task : info.dag_tasks) {
    if (task.enabled && task.scheduler_index == scheduler_index && (unit_filter.empty() || unit_filter == task.name) &&
        (!slowest || task.p99_us > slowest->p99_us || (slowest->sample_count == 0U && task.sample_count > 0U))) {
      slowest = &task;
    }
  }

  if (!slowest) {
    return "  No active DAG tasks.";
  }

  if (slowest->sample_count == 0U) {
    return "  Waiting for task samples...";
  }

  if (cols < 74U) {
    return "  " + cli_clip_plain(slowest->name, 12U) + "  p99=" + cli_format_us_compact(slowest->p99_us) +
           "  n=" + std::to_string(slowest->sample_count) + "  " + Helpers::double_to_string(slowest->rate_hz, 1) +
           " Hz";
  }

  return "  " + cli_clip_plain(slowest->name, 18U) + "  p50=" + cli_format_us_compact(slowest->p50_us) +
         "  p95=" + cli_format_us_compact(slowest->p95_us) + "  p99=" + cli_format_us_compact(slowest->p99_us) +
         "  n=" + std::to_string(slowest->sample_count) + "  " + Helpers::double_to_string(slowest->rate_hz, 1) + " Hz";
}

static void cli_append_dag_table(std::string& out, const Launcher::InstanceInfo& info, std::string_view unit_filter,
                                 size_t panel_cols, bool colorize, bool perf) {
  std::vector<const Launcher::DagTaskDiag*> dag_rows;
  uint64_t max_runs = 0U;
  uint64_t max_failures = 0U;

  for (const auto& d : info.dag_tasks) {
    if (!unit_filter.empty() && d.name != unit_filter) {
      continue;
    }

    const bool timed = d.scheduler_index < info.schedulers.size() &&
                       info.schedulers[d.scheduler_index].config.mode == LauncherScheduler::Mode::kDeterministic;

    if (perf || !colorize || timed || d.budget_ms > 0U || d.runs > 0U || d.failures > 0U) {
      dag_rows.push_back(&d);
      max_runs = std::max(max_runs, d.runs);
      max_failures = std::max(max_failures, d.failures);
    }
  }

  if (!dag_rows.empty()) {
    out += '\n';
    out += colorize ? std::string(kCliAnsiBold) + cli_clip_plain("DAG Frame Diagnostics:", panel_cols) +
                          std::string(kCliAnsiReset) + "\n"
                    : "DAG Frame Diagnostics:\n";
    const size_t w_runs = std::max<size_t>(8U, std::to_string(max_runs).size() + 2U);
    const size_t w_fails = std::max<size_t>(7U, std::to_string(max_failures).size() + 2U);
    const size_t fixed = 2U + (perf ? 28U : 16U + w_runs + w_fails);
    const bool show_times = !colorize || panel_cols >= fixed + 28U;
    const size_t used = fixed + (show_times ? 20U : 0U);
    const size_t task_width =
        colorize ? std::clamp<size_t>(panel_cols > used ? panel_cols - used : 0U, 8U, panel_cols < 92U ? 12U : 18U)
                 : 18U;
    std::string dag_hdr = "  " + cli_pad_right("TASK", task_width);

    if (perf) {
      dag_hdr += cli_pad_right("N", 8U) + cli_pad_right("HZ", 10U);

      if (show_times) {
        dag_hdr += cli_pad_right("P50", 10U) + cli_pad_right("P95", 10U);
      }

      dag_hdr += cli_pad_right("P99", 10U);
    } else {
      dag_hdr += cli_pad_right("BUDGET", 16U) + cli_pad_right("RUNS", w_runs) + cli_pad_right("FAILS", w_fails);

      if (show_times) {
        dag_hdr += cli_pad_right("LAST", 10U) + cli_pad_right("MAX", 10U);
      }
    }

    const bool show_scheduler = !colorize || (show_times && panel_cols >= dag_hdr.size() + 9U);

    if (show_scheduler) {
      dag_hdr += "SCHEDULER";
    }

    out += colorize ? cli_clip_plain(dag_hdr, panel_cols) : dag_hdr;
    out += '\n';

    bool warming = false;

    for (const auto* d : dag_rows) {
      std::string row_line = "  ";
      row_line += cli_pad_right(cli_clip_plain(d->name, task_width - 2U), task_width);

      if (perf) {
        const bool sampled = d->sample_count != 0U;
        warming = warming || (!sampled && d->enabled);
        row_line += cli_pad_right(d->enabled ? std::to_string(d->sample_count) : "off", 8U);
        row_line += cli_pad_right(sampled ? Helpers::double_to_string(d->rate_hz, 1) : "-", 10U);

        if (show_times) {
          row_line += cli_pad_right(sampled ? cli_format_us_compact(d->p50_us) : "-", 10U);
          row_line += cli_pad_right(sampled ? cli_format_us_compact(d->p95_us) : "-", 10U);
        }

        row_line += cli_pad_right(sampled ? cli_format_us_compact(d->p99_us) : "-", 10U);
      } else {
        const uint64_t budget_us = static_cast<uint64_t>(d->budget_ms) * 1000U;
        const bool over = (budget_us > 0U && (d->last_us > budget_us || d->max_us > budget_us));
        std::string budget_str = (d->budget_ms > 0U) ? (std::to_string(d->budget_ms) + "ms") : "manual";

        if (over) {
          budget_str += colorize ? (" " + std::string(kCliAnsiRed) + "[OVER]" + std::string(kCliAnsiReset)) : " [OVER]";
        }

        row_line += cli_pad_right(budget_str, 16U);
        row_line += cli_pad_right(std::to_string(d->runs), w_runs);
        row_line += cli_pad_right(std::to_string(d->failures), w_fails);

        if (show_times) {
          row_line += cli_pad_right(cli_format_us_compact(d->last_us), 10U);
          row_line += cli_pad_right(cli_format_us_compact(d->max_us), 10U);
        }
      }

      if (show_scheduler) {
        const auto row_width = cli_display_width(row_line);
        row_line += colorize ? cli_clip_plain(d->scheduler, panel_cols > row_width ? panel_cols - row_width : 0U)
                             : cli_sanitize_text(d->scheduler);
      }

      out += colorize ? cli_clip_ansi(row_line, panel_cols) : row_line;
      out += '\n';
    }

    if (warming) {
      out += kPerfWarmup;
      out += '\n';
    }
  }
}

static constexpr std::string_view kNoSchedulerData = "No scheduler data available.";

static bool cli_scheduler_timed(const Launcher::SchedulerDiag& diag) {
  return diag.config.mode == LauncherScheduler::Mode::kDeterministic || diag.stats.stepping || diag.stats.steps > 0U;
}

// CliSchedulerColumns
struct CliSchedulerColumns final {
  size_t name{12U};
  size_t over{7U};
  bool interactive{false};
  bool pending{false};
  bool steps{false};
  bool mode{false};
  bool queue{false};

  void measure(const Launcher::SchedulerDiag& diag) {
    steps = steps || cli_scheduler_timed(diag);

    if (diag.stats.overruns >= 1000000U) {
      over = std::max(over, std::to_string(diag.stats.overruns).size() + 1U);
    }
  }

  void layout(size_t cols, bool tui) {
    interactive = tui;
    const bool timed = steps;
    size_t used = name + 15U + (tui ? 0U : 2U);

    steps = timed && cols >= used + 19U + over;

    if (steps) {
      used += 19U + over;
    }

    const size_t counts = tui ? 19U : 17U;

    if (cols >= used + counts + 6U) {
      pending = true;
      used += counts;
    }

    const size_t full_mode = timed ? 22U : 15U;

    if (cols >= used + full_mode + 8U) {
      mode = true;
      queue = true;
      used += full_mode;
    } else if (cols >= used + 6U) {
      mode = true;
      used += 6U;
    }

    if (cols > used) {
      name = std::min<size_t>(name + cols - used, 34U);
    }
  }
};

static std::string cli_scheduler_header(const CliSchedulerColumns& columns) {
  const bool interactive = columns.interactive;
  std::string header = interactive ? "[SCHEDULER]" : "  SCHEDULER";
  header.resize(columns.name + (interactive ? 0U : 2U), ' ');
  header += interactive ? "[STATE]        " : "STATE          ";

  if (columns.pending) {
    header += interactive ? "[QUEUED] [PENDING] " : "QUEUED  PENDING  ";
  }

  if (columns.steps) {
    header += interactive ? "[STEP/BUDGET]      " : "STEP/BUDGET        ";
    header += cli_pad_right(interactive ? "[OVER]" : "OVER", columns.over);
  }

  if (columns.queue) {
    header += interactive ? "[MODE/QUEUE]" : "MODE/QUEUE";
  } else if (columns.mode) {
    header += interactive ? "[MODE]" : "MODE";
  }

  return header;
}

static std::string cli_scheduler_row(const Launcher::SchedulerDiag& diag, const CliSchedulerColumns& columns,
                                     bool colorize, bool selected, std::string_view lower_filter) {
  const bool interactive = columns.interactive;
  const auto& cfg = diag.config;
  const auto& st = diag.stats;
  const uint64_t step_us = st.stepping ? st.current_step_us : st.last_step_us;
  const uint64_t budget_us = cfg.mode == LauncherScheduler::Mode::kDeterministic ? cfg.tick_ms * 1000ULL : 0U;
  const bool over = budget_us > 0U && step_us > budget_us;
  const size_t name_w = columns.name;
  std::string line = interactive ? "" : "  ";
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

  const auto state_color = warn ? kCliAnsiYellow : kCliAnsiGreen;
  const auto color = over ? kCliAnsiRed : state_color;

  if (colorize && selected) {
    line += color;
  }

  line += cli_pad_right(cli_highlight_match(cli_clip_plain(cfg.name, name_w - 1U), lower_filter, selected), name_w);

  if (colorize && !selected) {
    line += color;
  }

  line += cli_pad_right(state, 15U);

  if (columns.pending) {
    line += cli_pad_right(std::to_string(st.queued), interactive ? 9U : 8U);
    line += cli_pad_right(std::to_string(st.worker_pending), interactive ? 10U : 9U);
  }

  if (columns.steps) {
    std::string step = "-";

    if (cli_scheduler_timed(diag)) {
      step = cli_format_us_compact(step_us) + "/" + (budget_us > 0U ? std::to_string(cfg.tick_ms) + "ms" : "manual");
    }

    line += cli_pad_right(cli_clip_plain(step, 18U), 19U) + cli_pad_right(std::to_string(st.overruns), columns.over);
  }

  if (columns.mode) {
    line +=
        (!columns.queue && cfg.mode == LauncherScheduler::Mode::kDeterministic) ? "det" : launcher_to_string(cfg.mode);

    if (columns.queue) {
      line += '/';
      line += launcher_to_string(cfg.queue);
    }
  }

  if (colorize && !selected) {
    line += kCliAnsiReset;
  }

  return line;
}

static std::vector<std::string> cli_scheduler_detail(const Launcher::InstanceInfo& info,
                                                     const Launcher::SchedulerDiag& diag, size_t cols) {
  std::string units;

  for (const auto i : diag.unit_indices) {
    if (!units.empty()) {
      units += ", ";
    }

    units += info.units[i].name;
  }

  const auto& st = diag.stats;
  const auto applied = [](bool configured, bool ok) {
    if (!configured && ok) {
      return "inherit";
    }

    return ok ? "ok" : "NOT APPLIED";
  };
  const bool affinity = !diag.config.cpus.empty();
  const bool policy = diag.config.os_policy != LauncherScheduler::OsPolicy::kDefault || diag.config.os_priority != 0;

  std::vector<std::string> detail;
  detail.reserve(4U);
  const bool compact = cols < 64U;
  const auto* dispatcher = st.dispatcher_busy ? "  dispatcher=busy" : "  dispatcher=idle";
  detail.push_back("  " + cli_sanitize_text(diag.config.name) + (compact ? "" : dispatcher) +
                   "  units=" + cli_sanitize_text(units));
  detail.push_back("  " + launcher_format_scheduler_summary(diag.config));

  if (!compact) {
    detail.back() += "  strategy=";
    detail.back() += launcher_to_string(diag.config.strategy);
  }

  if (affinity || policy || !st.affinity_applied || !st.policy_applied) {
    detail.push_back("  affinity=" + std::string(applied(affinity, st.affinity_applied)) +
                     "  policy=" + applied(policy, st.policy_applied));
  }

  if (cli_scheduler_timed(diag)) {
    detail.push_back("  steps=" + std::to_string(st.steps) + "  last=" + cli_format_us_compact(st.last_step_us) +
                     "  max=" + cli_format_us_compact(st.max_step_us) + "  overruns=" + std::to_string(st.overruns) +
                     (st.stepping ? "  current=" + cli_format_us_compact(st.current_step_us) : ""));
  }

  return detail;
}

template <size_t N>
static size_t cli_recent_events(const Launcher::InstanceInfo& info, const CliEventFilter& filter,
                                std::array<const Launcher::LifecycleEvent*, N>& recent) {
  size_t count = 0U;

  for (auto it = info.events.rbegin(); it != info.events.rend() && count < N; ++it) {
    if ((filter.unit.empty() || it->unit == filter.unit) && (filter.group.empty() || it->group == filter.group)) {
      recent[count++] = &*it;
    }
  }

  return count;
}

static std::string cli_event_filter_label(const CliEventFilter& filter) {
  std::string label = cli_sanitize_text(filter.unit);

  if (!filter.group.empty()) {
    label += filter.unit.empty() ? "@" : " @";
    label += cli_sanitize_text(filter.group);
  }

  return label;
}

static std::string cli_event_target(const Launcher::LifecycleEvent& ev, size_t width) {
  if (!ev.unit.empty()) {
    return cli_pad_right(cli_clip_plain(ev.unit, width - 2U), width);
  }

  return cli_pad_right(ev.group.empty() ? "-" : "@" + cli_clip_plain(ev.group, width - 3U), width);
}

static std::string cli_recent_event_line(const Launcher::LifecycleEvent& ev, size_t cols, bool colorize,
                                         bool follow = false) {
  std::string line = "  ";

  if (!colorize || cols >= 84U) {
    line += cli_pad_right(ev.timestamp_ns > 0U ? Helpers::format_date(ev.timestamp_ns) : "-", 25U);
  }

  const bool narrow = colorize && cols < 64U;
  line += cli_event_target(ev, narrow ? 10U : 18U);
  const auto badge = cli_format_event_badge(ev.event, colorize);
  line += narrow ? badge + "  " : cli_pad_right(badge, 21U);

  if (colorize && !follow) {
    const size_t used = cli_display_width(line);
    line += cli_clip_plain(ev.detail, cols > used ? cols - used : 0U);
  } else {
    line += cli_sanitize_text(ev.detail);
  }

  return line;
}

static std::array<std::string, 2> cli_routine_detail(const LauncherScheduler::RoutineStats& st, size_t cols) {
  const bool compact = cols < 64U;
  const auto worker = st.worker < 0 ? "shared" : std::to_string(st.worker);
  const auto placement = "  " + cli_sanitize_text(st.state) +
                         (compact ? "" : "  priority=" + std::to_string(st.priority)) + "  worker=" + worker;
  static constexpr std::string_view kPrefix = "  routine=";
  const auto used = kPrefix.size() + cli_display_width(placement);
  const auto width = std::max<size_t>(cols > used ? cols - used : 0U, 8U);
  const auto name = st.unit.empty() ? cli_clip_plain(st.name, width) : cli_clip_plain(st.unit + "/" + st.name, width);
  std::string metrics =
      "  max_wait=" + cli_format_us_compact(st.max_wait_us) + "  max_run=" + cli_format_us_compact(st.max_run_us);

  if (!compact) {
    metrics += "  resumes=" + std::to_string(st.resumes);

    if (st.migrations > 0U || st.worker < 0 || cols == SIZE_MAX) {
      const auto migrations = "  migrations=" + std::to_string(st.migrations);

      if (metrics.size() + migrations.size() <= cols) {
        metrics += migrations;
      }
    }
  }

  return {std::string(kPrefix) + name + placement, std::move(metrics)};
}

static std::array<std::string, 3> cli_component_detail(std::string_view name, const Launcher::ComponentDiag& component,
                                                       size_t cols) {
  static constexpr std::string_view kPrefix = "  component=";
  auto processed = "  processed=" + std::to_string(component.processed);
  auto dropped = "  dropped=" + std::to_string(component.dropped);
  const auto used = kPrefix.size() + processed.size() + dropped.size();

  if (cols >= used + 8U) {
    return {std::string(kPrefix) + cli_clip_plain(name, cols - used) + processed + dropped, {}, {}};
  }

  if (processed.size() + dropped.size() <= cols) {
    processed += dropped;
    dropped.clear();
  }

  return {std::string(kPrefix) + cli_sanitize_text(name), std::move(processed), std::move(dropped)};
}

std::string cli_render_status_snapshot(const CliStatusSnapshot& snapshot, std::string_view unit_filter, bool colorize,
                                       const CliStatusOptions& options) {
  const auto& info = snapshot.status.info;
  std::string out;
  const size_t panel_cols = cli_panel_width(colorize);

  std::string state_badge;
  const bool is_starting_phase = (info.phase == "starting");

  if (is_starting_phase) {
    state_badge = colorize ? (std::string(kCliAnsiYellow) + "starting" + std::string(kCliAnsiReset)) : "starting";
  } else if (info.running) {
    state_badge = colorize ? (std::string(kCliAnsiGreen) + "running" + std::string(kCliAnsiReset)) : "running";
  } else {
    state_badge = colorize ? (std::string(kCliAnsiDim) + "stopping" + std::string(kCliAnsiReset)) : "stopping";
  }

  const std::string instance = "Instance: " + cli_sanitize_text(info.name) + " (pid=" + std::to_string(info.pid) + ")";
  std::string state = "State:    " + state_badge;

  if (info.uptime_ms > 0U) {
    state += "   Uptime: " + Helpers::format_milliseconds(static_cast<int64_t>(info.uptime_ms), false);
  }

  if (info.proxy_enabled) {
    state += info.proxy_use_iox ? "   Proxy: ON (RouDi)" : "   Proxy: ON";
  }

  const auto path_width = colorize && panel_cols > 12U ? panel_cols - 12U : SIZE_MAX;
  const std::string config = "Config:   " + (info.config_path.empty() ? std::string("<programmatic>")
                                                                      : cli_clip_plain(info.config_path, path_width));

  if (options.processes) {
    cli_print_box_header(out, "VLink Launcher Processes", {instance, state, config}, panel_cols, colorize);
    const auto rows = cli_process_rows(info, unit_filter);

    if (rows.empty()) {
      out += kNoProcessData;
      out += '\n';
      return out;
    }

    const auto header = cli_process_header(panel_cols);
    out += colorize ? cli_clip_plain(header, panel_cols) : header;
    out += '\n';

    for (const auto& row : rows) {
      const auto line = cli_process_line(row, info.pid, panel_cols, false, {});
      out += colorize ? cli_clip_plain(line, panel_cols) : line;
      out += '\n';
    }

    const auto has_metrics = [](const auto& row) { return row.has_metrics(); };
    const auto has_cpu = [](const auto& row) { return row.diag->cpu_percent >= 0.0; };

    if (std::none_of(rows.begin(), rows.end(), has_metrics)) {
      out += "OS process metrics are unavailable on this host.\n";
    } else if (std::none_of(rows.begin(), rows.end(), has_cpu)) {
      out += "CPU% requires two samples. Use --watch to refresh. A dash means unavailable.\n";
    }

    return out;
  }

  if (options.schedulers) {
    cli_print_box_header(out, "VLink Launcher Schedulers", {instance, state, config}, panel_cols, colorize);
    const auto matches = [&info, unit_filter](const Launcher::SchedulerDiag& diag) {
      return cli_scheduler_matches(info, diag, unit_filter);
    };
    CliSchedulerColumns columns;

    for (const auto& diag : info.schedulers) {
      if (matches(diag)) {
        columns.measure(diag);
      }
    }

    columns.layout(panel_cols, false);
    bool first = true;

    for (const auto& diag : info.schedulers) {
      if (!matches(diag)) {
        continue;
      }

      if (first) {
        const auto header = cli_scheduler_header(columns);
        out += colorize ? cli_clip_plain(header, panel_cols) : header;
        out += '\n';
        first = false;
      }

      const auto line = cli_scheduler_row(diag, columns, colorize, false, {});
      out += colorize ? cli_clip_ansi(line, panel_cols) : line;
      out += '\n';
    }

    std::vector<const Launcher::ComponentDiag*> components;

    if (options.routines && !snapshot.components.empty()) {
      components.resize(info.units.size());

      for (const auto& component : snapshot.components) {
        components[component.unit_index] = &component;
      }
    }

    auto routine = snapshot.status.routines.begin();

    for (size_t i = 0U; i < info.schedulers.size(); ++i) {
      const auto& diag = info.schedulers[i];

      if (!matches(diag)) {
        continue;
      }

      for (const auto& detail : cli_scheduler_detail(info, diag, panel_cols)) {
        out += colorize ? cli_clip_plain(detail, panel_cols) : detail;
        out += '\n';
      }

      for (; routine != snapshot.status.routines.end() && routine->scheduler_index <= i; ++routine) {
        if (routine->scheduler_index == i && (unit_filter.empty() || unit_filter == routine->stats.unit)) {
          const auto detail = cli_routine_detail(routine->stats, colorize ? panel_cols : SIZE_MAX);
          out += colorize ? cli_clip_plain(detail[0], panel_cols) : detail[0];

          if (colorize) {
            out += '\n';
            out += cli_clip_plain(detail[1], panel_cols);
          } else {
            out += detail[1];
          }

          out += '\n';
        }
      }

      if (components.empty()) {
        continue;
      }

      for (const auto index : diag.unit_indices) {
        const auto* component = components[index];
        const auto& name = info.units[index].name;

        if (!component || (!unit_filter.empty() && unit_filter != name)) {
          continue;
        }

        for (const auto& line : cli_component_detail(name, *component, colorize ? panel_cols : SIZE_MAX)) {
          if (!line.empty()) {
            out += colorize ? cli_clip_plain(line, panel_cols) : line;
            out += '\n';
          }
        }
      }
    }

    if (snapshot.status.routines.size() >= launcher::kMaxUnitListSize) {
      out += "Routine snapshot limit reached. Some routines may be omitted.\n";
    }

    if (info.pending_hosts > 0U) {
      out += "Pending hosts: " + std::to_string(info.pending_hosts) + ". Use --watch or query again.\n";
    } else if (first) {
      out += colorize ? cli_clip_plain(kNoSchedulerData, panel_cols) : kNoSchedulerData;
      out += '\n';
    }

    cli_append_dag_table(out, info, unit_filter, panel_cols, colorize, options.perf);
    return out;
  }

  std::vector<const Launcher::UnitStatus*> rows;
  CliUnitCounts counts;

  for (const auto& st : info.units) {
    if (cli_matches_unit(st, unit_filter, options)) {
      counts.add(st);

      if (!options.summary) {
        rows.push_back(&st);
      }
    }
  }

  std::string header3 = "Units:    ";

  if (!options.group.empty()) {
    header3 += "@" + cli_sanitize_text(options.group) + "  ";
  }

  header3 += std::to_string(counts.running) + " running";

  const auto add_count = [&header3](size_t count, std::string_view label) {
    if (count > 0U) {
      header3.append(", ").append(std::to_string(count)).append(" ").append(label);
    }
  };
  add_count(counts.failed, "failed");
  add_count(counts.backoff, "backoff");
  add_count(counts.starting, "starting");
  add_count(counts.stopping, "stopping");
  add_count(counts.standby, "standby");
  add_count(counts.stopped, "stopped");
  cli_print_box_header(out, "VLink Launcher Status", {instance, state, config, header3}, panel_cols, colorize);

  if (options.summary) {
    return out;
  }

  if (rows.empty()) {
    if (info.phase == "starting" && info.units.empty()) {
      out += "Initializing units...\n";
      return out;
    }

    if (options.failed || !options.group.empty()) {
      out += "No units match the current filter.\n";
      return out;
    }

    out += unit_filter.empty() ? "No active units.\n"
                               : ("No unit named '" + cli_sanitize_text(unit_filter) + "' found in instance.\n");
    return out;
  }

  size_t w_unit = 12U;
  const size_t w_mode = 9U;
  size_t w_grp = colorize ? 0U : 8U;
  const size_t w_state = 11U;
  size_t w_pid = 7U;
  size_t w_rst = 9U;
  size_t w_hb = colorize ? 0U : 11U;
  size_t w_lim = colorize ? 0U : 10U;

  for (const auto* st : rows) {
    const size_t name_w = cli_display_width(cli_sanitize_text(st->name));
    w_unit = std::max(w_unit, std::min<size_t>(27U, name_w + 2U));
    w_pid = std::max(w_pid, (st->pid > 0 ? std::to_string(st->pid).size() : 1U) + 2U);
    w_rst = std::max(w_rst, cli_format_restarts_cell(*st).size() + 2U);

    if (!st->group.empty()) {
      w_grp = std::max(w_grp, std::clamp<size_t>(cli_display_width(cli_sanitize_text(st->group)) + 2U, 8U, 16U));
    }

    if (st->watchdog_ms > 0U) {
      w_hb = std::max<size_t>({w_hb, 11U, cli_format_heartbeat_cell(*st).size() + 2U});
    }

    if (!st->limit_status.empty()) {
      const size_t width = cli_display_width(cli_sanitize_text(st->limit_status));
      w_lim = std::max(w_lim, std::clamp<size_t>(width + 2U, 10U, 22U));
    }
  }

  const size_t fixed = w_state + w_pid + 10U;

  if (colorize) {
    w_unit = std::clamp<size_t>(panel_cols > fixed ? panel_cols - fixed : 0U, 8U, w_unit);
  }

  const size_t used = fixed + w_unit + w_mode;
  const bool show_mode = !colorize || used <= panel_cols;
  const bool show_restarts = !colorize || used + w_rst <= panel_cols;
  const bool show_group = w_grp > 0U && (!colorize || used + w_rst + w_grp <= panel_cols);
  const bool show_heartbeat = w_hb > 0U && (!colorize || used + w_rst + w_grp + w_hb <= panel_cols);
  const bool show_limits = w_lim > 0U && (!colorize || used + w_rst + w_grp + w_hb + w_lim <= panel_cols);
  std::string hdr_row = cli_pad_right("UNIT", w_unit);

  if (show_mode) {
    hdr_row += cli_pad_right("MODE", w_mode);
  }

  if (show_group) {
    hdr_row += cli_pad_right("GROUP", w_grp);
  }

  hdr_row += cli_pad_right("STATE", w_state) + cli_pad_right("PID", w_pid);

  if (show_restarts) {
    hdr_row += cli_pad_right("RESTARTS", w_rst);
  }

  if (show_heartbeat) {
    hdr_row += cli_pad_right("HEARTBEAT", w_hb);
  }

  if (show_limits) {
    hdr_row += cli_pad_right("LIMITS", w_lim);
  }

  const size_t w_status = panel_cols > hdr_row.size() ? panel_cols - hdr_row.size() : 0U;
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

    if (show_mode) {
      row_line += cli_pad_right(launcher_to_string(st->mode), w_mode);
    }

    if (show_group) {
      const std::string grp_str = st->group.empty() ? "-" : cli_clip_plain(st->group, w_grp - 2U);
      row_line += cli_pad_right(grp_str, w_grp);
    }

    row_line += cli_pad_right(cli_format_state_label(*st, colorize), w_state);
    row_line += cli_pad_right(pid_str, w_pid);

    if (show_restarts) {
      row_line += cli_pad_right(cli_format_restarts_cell(*st), w_rst);
    }

    if (show_heartbeat) {
      row_line += cli_pad_right(cli_format_heartbeat_cell(*st), w_hb);
    }

    if (show_limits) {
      const std::string lim_str = st->limit_status.empty() ? "-" : cli_clip_plain(st->limit_status, w_lim - 2U);
      row_line += cli_pad_right(lim_str, w_lim);
    }

    row_line += colorize ? cli_clip_plain(status_str, w_status) : status_str;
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

    if (st.colocated_count() > 0U) {
      out += "  Co-located: " + cli_sanitize_text(launcher_join_strings(st.colocated_units())) +
             " (use *-group commands to control shared host)\n";
    }

    out += "  Required:   " + std::string(st.required ? "yes" : "no") +
           "   Notify Ready: " + std::string(st.notify_ready ? "yes" : "no") +
           "   Exit Code: " + std::to_string(st.exit_code) + "\n";

    out += "  Readiness:  " + std::string(cli_ready_source(st)) +
           "   Ready for: " + (st.ready ? cli_format_duration_compact(static_cast<int64_t>(st.ready_age_ms)) : "-") +
           "\n";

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
        mark = colorize ? (std::string(kCliAnsiRed) + "!" + std::string(kCliAnsiReset)) : "!";
      } else {
        mark = colorize ? (std::string(kCliAnsiYellow) + "~" + std::string(kCliAnsiReset)) : "~";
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

  cli_append_dag_table(out, info, unit_filter, panel_cols, colorize, false);

  std::array<const Launcher::LifecycleEvent*, kCliRecentEventCount> recent{};
  const size_t show = cli_recent_events(info, {unit_filter, {}}, recent);

  if (show > 0U) {
    out += '\n';
    out += colorize ? (std::string(kCliAnsiDim) + "Recent Events (last " + std::to_string(show) +
                       "):" + std::string(kCliAnsiReset) + "\n")
                    : ("Recent Events (last " + std::to_string(show) + "):\n");

    for (size_t i = show; i > 0U; --i) {
      const auto line = cli_recent_event_line(*recent[i - 1U], panel_cols, colorize);

      if (colorize) {
        cli_append_clipped_ansi(out, line, panel_cols);
      } else {
        out += line;
      }

      out += '\n';
    }
  }

  return out;
}

void cli_print_events(const Launcher::InstanceInfo& info, const CliEventFilter& filter, size_t last_n, bool json_mode,
                      bool colorize, bool follow) {
  std::array<const Launcher::LifecycleEvent*, kLauncherMaxLifecycleEvents> recent{};
  const size_t total = cli_recent_events(info, filter, recent);
  const size_t take = last_n == 0U ? total : std::min(last_n, total);

  if (follow) {
    const size_t cols = cli_panel_width(colorize);

    for (size_t i = take; i > 0U; --i) {
      const auto& ev = *recent[i - 1U];

      if (json_mode) {
        cli_write_json(cli_lifecycle_event_to_json(ev), -1);
      } else {
        cli_write_stdout(std::to_string(ev.seq) + cli_recent_event_line(ev, cols, colorize, true) + "\n");
      }
    }

    return;
  }

  if (json_mode) {
    nlohmann::ordered_json arr = nlohmann::ordered_json::array();

    for (size_t i = take; i > 0U; --i) {
      arr.push_back(cli_lifecycle_event_to_json(*recent[i - 1U]));
    }

    cli_write_json({{"name", info.name}, {"pid", info.pid}, {"events", std::move(arr)}});
    return;
  }

  std::string out;
  const size_t panel_cols = cli_panel_width(colorize);
  const auto label = cli_event_filter_label(filter);
  const auto instance = "Instance: " + cli_sanitize_text(info.name) + " (pid=" + std::to_string(info.pid) + ")";
  std::string showing = "Showing:  last " + std::to_string(take) + " of " + std::to_string(total) + " events";

  if (!label.empty()) {
    showing += " (filter: " + label + ")";
  }

  cli_print_box_header(out, "VLink Launcher Events", {instance, showing}, panel_cols, colorize);

  if (take == 0U) {
    out += info.oldest_event_seq == 0U ? "No lifecycle events recorded yet.\n" : "No matching lifecycle events.\n";
    cli_write_stdout(out);
    return;
  }

  const bool compact = colorize && panel_cols < 108U;
  const bool wrap_detail = colorize && panel_cols < 64U;
  size_t w_target = wrap_detail ? 10U : 18U;

  if (compact && panel_cols >= 90U) {
    w_target = 26U;
  }

  const size_t w_seq = std::max<size_t>(6U, std::to_string(recent[0]->seq).size() + 2U);
  const std::string hdr = cli_pad_right("SEQ", w_seq) + (compact ? "" : cli_pad_right("TIMESTAMP (UTC)", 25U)) +
                          cli_pad_right(compact ? "TARGET" : "UNIT", w_target) +
                          (compact ? "" : cli_pad_right("GROUP", 14U)) + cli_pad_right("EVENT", 21U) +
                          (wrap_detail ? "" : "DETAIL");

  if (colorize) {
    out += kCliAnsiHeaderBar;
    out += cli_pad_right(cli_clip_plain(hdr, panel_cols), panel_cols);
    out += kCliAnsiReset;
    out += '\n';
  } else {
    out += hdr;
    out += '\n';
  }

  for (size_t i = take; i > 0U; --i) {
    const auto& ev = *recent[i - 1U];
    std::string row_line = cli_pad_right(std::to_string(ev.seq), w_seq);

    if (compact) {
      row_line += cli_event_target(ev, w_target);
    } else {
      row_line += cli_pad_right((ev.timestamp_ns > 0U) ? Helpers::format_date(ev.timestamp_ns) : "-", 25U);
      row_line += cli_pad_right(ev.unit.empty() ? "-" : cli_clip_plain(ev.unit, w_target - 2U), w_target);
      row_line += cli_pad_right(ev.group.empty() ? "-" : cli_clip_plain(ev.group, 12U), 14U);
    }

    row_line += cli_pad_right(cli_format_event_badge(ev.event, colorize), 21U);

    const auto detail = cli_sanitize_text(ev.detail);

    if (colorize && !detail.empty() &&
        (wrap_detail || cli_display_width(row_line) + cli_display_width(detail) > panel_cols)) {
      out += cli_clip_ansi(row_line, panel_cols);
      out += '\n';
      row_line = "  ";
    }

    out += row_line;
    out += detail;
    out += '\n';
  }

  cli_write_stdout(out);
}

static int cli_run_noninteractive_watch(LauncherClient& client, std::string_view initial_unit_filter,
                                        uint32_t clamped_interval, uint32_t first_timeout_ms, bool plain_mode,
                                        bool json_mode, const std::atomic<bool>& stop_flag,
                                        const CliStatusOptions& options) {
  uint64_t snapshot_seq = 0U;

  while (!stop_flag.load(std::memory_order_acquire)) {
    CliStatusSnapshot snapshot;
    std::string err;

    uint64_t query_us = 0U;
    const uint32_t timeout_ms = snapshot_seq == 0U ? first_timeout_ms : 2000U;
    const bool ok = cli_query_status(client, snapshot, 0U, true, timeout_ms, query_us, err, options, &stop_flag);

    if (stop_flag.load(std::memory_order_acquire)) {
      break;
    }

    if (!ok || !cli_validate_unit_filter(snapshot.status.info, initial_unit_filter, err)) {
      if (json_mode) {
        cli_write_json({{"ok", false}, {"error", err}}, -1);
      } else {
        cli_print_error(err, !plain_mode);
      }

      return 1;
    }

    ++snapshot_seq;

    if (json_mode) {
      cli_write_json(cli_instance_info_to_json(snapshot, initial_unit_filter, query_us, false, options), -1);
    } else {
      const std::string ts = Helpers::format_date(ElapsedTimer::get_sys_timestamp(ElapsedTimer::kNano));
      std::string snap = "***** Update " + std::to_string(snapshot_seq) + " at " + ts + " (UTC) *****\n";
      snap += cli_render_status_snapshot(snapshot, initial_unit_filter, false, options);
      cli_write_stdout(snap);
    }

    (void)wait_for_refresh(clamped_interval, &stop_flag);
  }

  return 0;
}

// CliTuiGroupRow
struct CliTuiGroupRow final {
  std::string name;
  std::string host_key;
  int64_t pid{-1};
  CliUnitCounts counts;
  uint32_t max_restarts_seen{0U};
  bool member_match{false};
  std::string limit_status;
  std::vector<std::string_view> members;
};

static constexpr std::string_view kTuiHeaderBar = "\033[44;37;1m";
static constexpr int kTuiMinRows = 4;  // Instance, table header, one row and footer.
static constexpr int kTuiMinModalCols = 15;

static void cli_append_tui_ansi_line(std::string& frame, std::string_view line, size_t cols,
                                     std::string_view style = {}) {
  if (style.empty()) {
    cli_append_clipped_ansi(frame, line, cols);
  } else {
    frame += style;

    if (style == kCliAnsiSelectRow) {
      cli_append_clipped_ansi(frame, line, cols, true);
    } else {
      frame += cli_pad_right(cli_clip_plain(line, cols), cols);
    }

    frame += kCliAnsiReset;
  }

  frame += "\033[K\n";
}

static size_t cli_append_tui_unit_table(std::string& frame, const std::vector<const Launcher::UnitStatus*>& unit_rows,
                                        int start_idx, int end_idx, int selected_idx, std::string_view lower_filter,
                                        bool use_compact, size_t cols, bool emit_header) {
  size_t max_unit_cap = 27U;
  size_t max_grp_cap = 13U;

  if (cols >= 148U) {
    max_unit_cap = 34U;
    max_grp_cap = 22U;
  } else if (cols >= 127U) {
    max_grp_cap = 17U;
  }

  const bool narrow = cols < 71U;
  size_t w_unit = 10U;
  size_t w_grp = 0U;
  bool heartbeat = false;
  bool limits = false;

  for (const auto* st : unit_rows) {
    if (w_unit < max_unit_cap) {
      w_unit = std::max(w_unit, std::min(max_unit_cap, cli_display_width(cli_sanitize_text(st->name)) + 2U));
    }

    if (use_compact) {
      continue;
    }

    heartbeat = heartbeat || st->watchdog_ms > 0U;
    limits = limits || !st->limit_status.empty();

    if (!st->group.empty() && w_grp < max_grp_cap) {
      w_grp =
          std::clamp(cli_display_width(cli_sanitize_text(st->group)) + 2U, std::max<size_t>(w_grp, 9U), max_grp_cap);
    }
  }

  const size_t fixed = (narrow ? 12U : 43U) + w_grp + (heartbeat ? 13U : 0U) + (limits ? 18U : 0U) + 12U;
  w_unit = std::clamp<size_t>(cols > fixed ? cols - fixed : 0U, 8U, w_unit);

  if (emit_header) {
    std::string header = cli_pad_right("[UNIT]", w_unit) + cli_pad_right("[STATE]", 12U);

    if (!narrow) {
      header += cli_pad_right("[MODE]", 9U);
    }

    if (w_grp > 0U) {
      header += cli_pad_right("[GROUP]", w_grp);
    }

    if (!narrow) {
      header += cli_pad_right("[PID]", 11U) + cli_pad_right("[RESTARTS]", 11U);
    }

    if (heartbeat) {
      header += cli_pad_right("[HEARTBEAT]", 13U);
    }

    if (limits) {
      header += cli_pad_right("[LIMITS]", 18U);
    }

    header += "[STATUS]";
    cli_append_tui_ansi_line(frame, header, cols, kTuiHeaderBar);
  }

  for (int i = start_idx; i < end_idx; ++i) {
    const auto& st = *unit_rows[static_cast<size_t>(i)];
    const bool selected = (i == selected_idx);
    const std::string unit_cell = cli_highlight_match(cli_clip_plain(st.name, w_unit - 2U), lower_filter, selected);
    std::string line = cli_pad_right(unit_cell, w_unit);

    if (selected) {
      line.insert(0U, cli_state_color(st));
    }

    line += cli_pad_right(cli_format_state_label(st, !selected), 12U);

    if (!narrow) {
      line += cli_pad_right(launcher_to_string(st.mode), 9U);
    }

    if (w_grp > 0U) {
      const auto grp_cell =
          st.group.empty() ? "-" : cli_highlight_match(cli_clip_plain(st.group, w_grp - 2U), lower_filter, selected);
      line += cli_pad_right(grp_cell, w_grp);
    }

    if (!narrow) {
      line += cli_pad_right(st.pid > 0 ? std::to_string(st.pid) : "-", 11U);
      line += cli_pad_right(cli_clip_plain(cli_format_restarts_cell(st), 9U), 11U);
    }

    if (heartbeat) {
      line += cli_pad_right(cli_clip_plain(cli_format_heartbeat_cell(st), 11U), 13U);
    }

    if (limits) {
      line += cli_pad_right(cli_clip_plain(st.limit_status.empty() ? "-" : st.limit_status, 16U), 18U);
    }

    const size_t used_w = cli_display_width(line);

    if (cols > used_w + 1U) {
      line += cli_clip_plain(cli_format_status_cell(st), cols - used_w);
    }

    cli_append_tui_ansi_line(frame, line, cols, selected ? kCliAnsiSelectRow : std::string_view{});
  }

  return std::min(cols, w_unit - 2U);
}

static size_t cli_append_tui_group_table(std::string& frame, const std::vector<CliTuiGroupRow>& group_rows,
                                         int start_idx, int end_idx, int selected_idx, std::string_view lower_filter,
                                         bool use_compact, size_t cols, bool emit_header) {
  const size_t max_grp_cap = (cols >= 140U) ? 28U : 18U;
  const size_t max_host_cap = (cols >= 140U) ? 30U : 20U;
  const bool narrow = cols < 78U;
  const bool limits = !use_compact && std::any_of(group_rows.begin(), group_rows.end(),
                                                  [](const auto& group) { return !group.limit_status.empty(); });
  const size_t w_summary = std::clamp<size_t>(cols > 18U ? cols - 18U : 0U, 11U, 22U);
  size_t w_grp = 9U;
  size_t w_host = 20U;

  for (const auto& g : group_rows) {
    if (w_grp < max_grp_cap) {
      w_grp = std::max(w_grp, std::min(max_grp_cap, cli_display_width(cli_sanitize_text(g.name)) + 2U));
    }

    if (w_host < max_host_cap) {
      w_host = std::max(w_host, std::min(max_host_cap, cli_display_width(cli_sanitize_text(g.host_key)) + 2U));
    }
  }

  const size_t fixed = w_summary + (narrow ? 0U : w_host + 11U) + (limits ? 18U : 0U) + 9U;
  w_grp = std::clamp<size_t>(cols > fixed ? cols - fixed : 0U, 9U, w_grp);

  if (emit_header) {
    std::string header = cli_pad_right("[GROUP]", w_grp) + cli_pad_right("[SUMMARY]", w_summary);

    if (!narrow) {
      header += cli_pad_right("[HOST]", w_host) + cli_pad_right("[PID]", 11U);
    }

    if (limits) {
      header += cli_pad_right("[LIMITS]", 18U);
    }

    header += "[MEMBERS]";
    cli_append_tui_ansi_line(frame, header, cols, kTuiHeaderBar);
  }

  for (int i = start_idx; i < end_idx; ++i) {
    const auto& g = group_rows[static_cast<size_t>(i)];
    const bool selected = (i == selected_idx);
    const std::string summary = std::to_string(g.counts.running) + "/" + std::to_string(g.members.size()) + " run" +
                                (g.counts.failed > 0U ? (", " + std::to_string(g.counts.failed) + " fail") : "") +
                                (g.counts.backoff > 0U ? (", " + std::to_string(g.counts.backoff) + " backoff") : "") +
                                (g.counts.standby > 0U ? (", " + std::to_string(g.counts.standby) + " standby") : "");
    const std::string grp_cell = cli_highlight_match(cli_clip_plain(g.name, w_grp - 2U), lower_filter, selected);

    std::string line = cli_pad_right(grp_cell, w_grp);
    line += cli_pad_right(cli_clip_plain(summary, w_summary - 2U), w_summary);

    if (!narrow) {
      line += cli_pad_right(cli_clip_plain(g.host_key.empty() ? "-" : g.host_key, w_host - 2U), w_host);
      line += cli_pad_right(g.pid > 0 ? std::to_string(g.pid) : "-", 11U);
    }

    if (limits) {
      line += cli_pad_right(cli_clip_plain(g.limit_status.empty() ? "-" : g.limit_status, 16U), 18U);
    }

    const size_t used_w = cli_display_width(line);

    if (cols > used_w + 1U) {
      line += cli_clip_plain(launcher_join_strings(g.members), cols - used_w);
    }

    cli_append_tui_ansi_line(frame, line, cols, selected ? kCliAnsiSelectRow : std::string_view{});
  }

  return std::min(cols, w_grp - 2U);
}

static void cli_append_tui_detail_section(std::string& frame, const Launcher::InstanceInfo& info, bool group_view,
                                          int selected_idx, const std::vector<const Launcher::UnitStatus*>& unit_rows,
                                          const std::vector<CliTuiGroupRow>& group_rows, size_t cols) {
  if (!group_view && selected_idx >= 0 && selected_idx < static_cast<int>(unit_rows.size())) {
    const auto& st = *unit_rows[static_cast<size_t>(selected_idx)];
    std::string d1_plain = st.name + "  host=" + (st.host_key.empty() ? "-" : st.host_key) +
                           "  pid=" + (st.pid > 0 ? std::to_string(st.pid) : "-") +
                           "  exit=" + std::to_string(st.exit_code) + "  ready=" + cli_ready_source(st);

    if (st.ready) {
      d1_plain += " " + cli_format_duration_compact(static_cast<int64_t>(st.ready_age_ms));
    }

    if (st.colocated_count() > 0U) {
      d1_plain += "  co-located(" + std::to_string(st.colocated_count()) + " siblings)";
    }

    const size_t d1_avail = (cols > 8U) ? (cols - 8U) : 8U;
    cli_append_tui_ansi_line(
        frame, std::string(kCliAnsiCyan) + "Detail: " + std::string(kCliAnsiReset) + cli_clip_plain(d1_plain, d1_avail),
        cols);
    std::string d2;

    if (!st.last_error.empty()) {
      d2 = "  last_error=" + st.last_error;
    }

    if (st.next_restart_ms >= 0 && !st.manually_stopped) {
      d2 += "  retry in " + cli_format_duration_compact(st.next_restart_ms);
    } else if (st.watchdog_ms > 0U) {
      d2 += "  watchdog=" + cli_format_heartbeat_cell(st);
    }

    if (!st.limit_status.empty()) {
      d2 += "  limits=" + st.limit_status;
    }

    for (const auto& d : info.dag_tasks) {
      if (d.name == st.name) {
        d2 += "  dag=" + cli_format_us_compact(d.last_us) + "/" + cli_format_us_compact(d.max_us);

        if (d.budget_ms > 0U) {
          d2 += " (budget " + std::to_string(d.budget_ms) + "ms)";
        }

        break;
      }
    }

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
    cli_append_tui_ansi_line(frame, "Detail: (select a row with Up/Down)", cols);
    cli_append_tui_ansi_line(frame, "", cols);
  }
}

static constexpr uint32_t kTuiRecentEventCount = 3U;

static void cli_append_tui_events_section(std::string& frame, const Launcher::InstanceInfo& info,
                                          const CliEventFilter& filter, size_t cols) {
  std::array<const Launcher::LifecycleEvent*, kTuiRecentEventCount> recent{};
  const size_t show_ev = cli_recent_events(info, filter, recent);
  const auto label = cli_event_filter_label(filter);
  std::string hdr = std::string(kCliAnsiDim) + "Events";

  if (!label.empty()) {
    hdr.append(" (").append(label).append(")");
  }

  hdr.append(":").append(kCliAnsiReset);
  cli_append_tui_ansi_line(frame, hdr, cols);

  for (size_t i = show_ev; i > 0U; --i) {
    cli_append_tui_ansi_line(frame, cli_recent_event_line(*recent[i - 1U], cols, true), cols);
  }

  for (size_t pad = show_ev; pad < recent.size(); ++pad) {
    cli_append_tui_ansi_line(frame, "", cols);
  }
}

static std::string cli_format_tui_filter_row(std::string_view keyword, size_t item_count, size_t inner_w) {
  const std::string cnt = std::to_string(item_count);
  const std::string suffix =
      "\033[7m \033[27m\033[37m" + (inner_w >= 28U ? "   (" + cnt + " matched)" : " (" + cnt + ")");
  const std::string clean_kw = cli_sanitize_text(keyword);
  const size_t suffix_w = cli_display_width(suffix);

  if (inner_w <= 2U + suffix_w) {
    return cli_clip_plain("> " + clean_kw + "_", inner_w);
  }

  const size_t budget = inner_w - 2U - suffix_w;

  size_t remaining = cli_display_width(clean_kw);

  if (remaining <= budget) {
    return "> \033[93m" + clean_kw + suffix;
  }

  const std::string_view prefix = budget > 3U ? "..." : "";
  size_t off = 0U;

  while (off < clean_kw.size()) {
    size_t next = off;
    const size_t width = cli_utf8_step_width(clean_kw, next);

    if (width > 0U && remaining + prefix.size() <= budget) {
      break;
    }

    remaining -= width;
    off = next;
  }

  return std::string("> \033[93m").append(prefix).append(clean_kw, off).append(suffix);
}

static void cli_append_tui_modal_box(std::string& frame, std::string_view title, const std::vector<std::string>& rows,
                                     size_t cols, size_t box_w) {
  const std::string lead((cols - box_w) / 2U, ' ');
  const size_t inner_w = (box_w > 4U) ? (box_w - 4U) : 1U;
  const std::string clean_title = cli_clip_plain(title, box_w - 9U);
  const auto start = lead + std::string(kCliAnsiModal);
  const auto border = start + "+" + std::string(box_w - 2U, '-') + "+" + std::string(kCliAnsiReset);
  const auto top = "+--[ " + clean_title + " ]";
  const auto used = cli_display_width(top) + 1U;
  const auto fill = box_w > used ? box_w - used : 0U;
  cli_append_tui_ansi_line(frame, start + top + std::string(fill, '-') + "+" + std::string(kCliAnsiReset), cols);

  std::string line;

  for (const auto& row : rows) {
    if (row.empty()) {
      cli_append_tui_ansi_line(frame, border, cols);
      continue;
    }

    const auto text = cli_pad_right(cli_clip_ansi(row, inner_w), inner_w);
    line.assign(start).append("| ").append(text).append(" |").append(kCliAnsiReset);
    cli_append_tui_ansi_line(frame, line, cols);
  }

  cli_append_tui_ansi_line(frame, border, cols);
}

// CliTuiStateFilter
enum class CliTuiStateFilter : uint8_t {
  kAll = 0,
  kUnhealthy = 1,
  kRunning = 2,
  kStopped = 3,
};

// CliTuiSortMode
enum class CliTuiSortMode : uint8_t {
  kManifest = 0,
  kState = 1,
  kName = 2,
  kRestarts = 3,
};

static std::vector<const Launcher::UnitStatus*> cli_tui_unit_rows(const Launcher::InstanceInfo& info,
                                                                  CliTuiStateFilter state_filter,
                                                                  CliTuiSortMode sort_mode,
                                                                  std::string_view locked_unit,
                                                                  std::string_view lower_filter) {
  std::vector<const Launcher::UnitStatus*> unit_rows;
  unit_rows.reserve(locked_unit.empty() ? info.units.size() : 1U);

  for (const auto& st : info.units) {
    const bool is_backoff = (st.next_restart_ms >= 0 && !st.manually_stopped);
    bool state_ok = true;

    if (state_filter == CliTuiStateFilter::kUnhealthy) {
      state_ok = (st.state == Launcher::UnitState::kFailed || is_backoff);
    } else if (state_filter == CliTuiStateFilter::kRunning) {
      state_ok = (st.state == Launcher::UnitState::kRunning);
    } else if (state_filter == CliTuiStateFilter::kStopped) {
      state_ok =
          (st.state == Launcher::UnitState::kStopped || st.state == Launcher::UnitState::kStandby) && !is_backoff;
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

  if (unit_rows.size() > 1U && (sort_mode == CliTuiSortMode::kName || sort_mode == CliTuiSortMode::kRestarts ||
                                sort_mode == CliTuiSortMode::kState)) {
    const auto rank = [](const Launcher::UnitStatus* u) noexcept -> int {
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

    std::stable_sort(unit_rows.begin(), unit_rows.end(),
                     [sort_mode, &rank](const Launcher::UnitStatus* a, const Launcher::UnitStatus* b) {
                       if (sort_mode == CliTuiSortMode::kName) {
                         return a->name < b->name;
                       }

                       if (sort_mode == CliTuiSortMode::kRestarts) {
                         return a->restart_count > b->restart_count;
                       }

                       return rank(a) < rank(b);
                     });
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
        (state_filter == CliTuiStateFilter::kStopped && g.counts.stopped == 0U && g.counts.standby == 0U)) {
      return true;
    }

    if (!locked_unit.empty() && std::find(g.members.begin(), g.members.end(), locked_unit) == g.members.end()) {
      return true;
    }

    return !lower_filter.empty() && !g.member_match && !cli_contains_ci_lower(g.name, lower_filter) &&
           !cli_contains_ci_lower(g.host_key, lower_filter);
  };
  group_rows.erase(std::remove_if(group_rows.begin(), group_rows.end(), exclude), group_rows.end());

  if (group_rows.size() > 1U && (sort_mode == CliTuiSortMode::kName || sort_mode == CliTuiSortMode::kRestarts ||
                                 sort_mode == CliTuiSortMode::kState)) {
    const auto grank = [](const CliTuiGroupRow& g) noexcept -> int {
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

    std::vector<size_t> order(group_rows.size());
    std::iota(order.begin(), order.end(), static_cast<size_t>(0U));
    std::stable_sort(order.begin(), order.end(), [&group_rows, sort_mode, &grank](size_t lhs, size_t rhs) {
      const auto& a = group_rows[lhs];
      const auto& b = group_rows[rhs];

      if (sort_mode == CliTuiSortMode::kName) {
        return a.name < b.name;
      }

      if (sort_mode == CliTuiSortMode::kRestarts) {
        return a.max_restarts_seen > b.max_restarts_seen;
      }

      return grank(a) < grank(b);
    });

    std::vector<CliTuiGroupRow> sorted;
    sorted.reserve(group_rows.size());

    for (const size_t idx : order) {
      sorted.emplace_back(std::move(group_rows[idx]));
    }

    group_rows = std::move(sorted);
  }

  return group_rows;
}

// CliTuiBar
struct CliTuiBar final {
  explicit CliTuiBar(size_t cols) : remaining(cols) {}

  void add(std::string_view label, std::string_view value = {}, std::string_view style = kCliAnsiCyan) {
    const size_t gap = text.empty() ? 0U : 1U;
    const size_t width = gap + cli_display_width(label) + (value.empty() ? 0U : 1U + cli_display_width(value));

    if (width > remaining) {
      return;
    }

    remaining -= width;
    text.append(gap, ' ').append(style).append(label).append(kCliAnsiReset);

    if (!value.empty()) {
      text.append(" ").append(value);
    }
  }

  size_t remaining{0U};
  std::string text;
};

// CliTuiPanel
enum class CliTuiPanel : uint8_t {
  kNone = 0,
  kSchedulers = 1,
  kProcesses = 2,
};

// CliTuiModal
enum class CliTuiModal : uint8_t {
  kNone = 0,
  kConfirm = 1,
  kFilter = 2,
  kHelp = 3,
};

// CliTuiQuery
enum class CliTuiQuery : uint8_t {
  kIdle = 0,
  kPending = 1,
  kReady = 2,
  kFailed = 3,
};

// CliTuiRow
struct CliTuiRow final {
  std::string name;
  std::string group;
  size_t colocated_count{0U};
};

// CliTuiState
struct CliTuiState final {
  std::mutex mtx;
  ConditionVariable cv;
  bool dirty{true};
  bool force_refresh{false};
  bool paused{false};
  bool group_view{false};
  CliTuiPanel panel{CliTuiPanel::kNone};
  CliProcessSort process_sort{CliProcessSort::kCpu};
  bool perf{false};
  bool routines{false};
  bool show_detail{false};
  bool show_events{false};
  bool compact{false};
  CliTuiStateFilter state_filter{CliTuiStateFilter::kAll};
  CliTuiSortMode sort_mode{CliTuiSortMode::kManifest};
  CliTuiModal modal{CliTuiModal::kNone};
  Launcher::ControlOp confirm_op{Launcher::ControlOp::kStopUnit};
  std::string confirm_target;
  std::string confirm_prompt;
  std::pair<int, int> confirm_size;
  std::string locked_unit;
  std::string filter_keyword;
  std::string selected_name;
  bool unselect_manual{false};
  int selected_idx{0};
  int page{0};
  size_t name_width{0U};
  int last_page_size{10};
  int last_rows_total{0};
  uint32_t interval_ms{500U};
  CliTuiQuery query_state{CliTuiQuery::kIdle};
  CliStatusSnapshot snapshot;
  std::string query_error;
  bool action_in_flight{false};
  std::string toast_text;
  std::string toast_color;
  ElapsedTimer toast_timer;
  bool has_toast{false};
  std::vector<CliTuiRow> visible_rows;

  void reset_selection() {
    visible_rows.clear();
    selected_name.clear();
    unselect_manual = false;
    selected_idx = 0;
    page = 0;
  }

  [[nodiscard]] int drawer_height(size_t scheduler_lines = 0U) const noexcept {
    if (panel != CliTuiPanel::kNone) {
      if (!show_detail || selected_idx < 0) {
        return 0;
      }

      return panel == CliTuiPanel::kProcesses ? 3 : 1 + static_cast<int>(scheduler_lines);
    }

    return (show_detail || show_events) ? (1 + (show_detail ? 2 : 0) + (show_events ? 4 : 0)) : 0;
  }
};

static std::string cli_tui_header(const CliTuiState& tui, const Launcher::InstanceInfo& info, size_t cols, bool stale) {
  static constexpr std::string_view kStateFilters[] = {"all", "unhealthy", "running", "stopped+standby"};
  static constexpr std::string_view kSortModes[] = {"manifest", "state", "name", "restarts"};
  static constexpr std::string_view kProcessSorts[] = {"CPU", "RSS", "PID"};

  CliTuiBar top(cols);

  if (stale) {
    top.add("[STALE]", {}, kCliAnsiRed);
  } else if (info.phase == "starting") {
    top.add("(Starting)", {}, kCliAnsiYellow);
  } else if (!info.running) {
    top.add("(Stopping)", {}, kCliAnsiYellow);
  }

  if (tui.paused) {
    top.add("(Paused)", {}, kCliAnsiYellow);
  }

  if (tui.panel == CliTuiPanel::kNone && tui.state_filter != CliTuiStateFilter::kAll) {
    top.add("State:", kStateFilters[static_cast<size_t>(tui.state_filter)]);
  }

  if (!tui.locked_unit.empty()) {
    top.add("Unit:", cli_sanitize_text(tui.locked_unit));
  }

  if (!tui.filter_keyword.empty() && tui.modal != CliTuiModal::kFilter) {
    top.add("Filter:", cli_sanitize_text(tui.filter_keyword));
  }

  if (top.remaining > 2U) {
    top.add(cli_clip_plain(info.name, top.remaining - (top.text.empty() ? 0U : 1U)), {}, kCliAnsiBold);
  }

  if (tui.panel == CliTuiPanel::kNone) {
    if (tui.sort_mode != CliTuiSortMode::kManifest) {
      top.add("Sort:", kSortModes[static_cast<size_t>(tui.sort_mode)]);
    }
  } else {
    top.add("read-only", {}, kCliAnsiDim);

    if (tui.panel == CliTuiPanel::kProcesses) {
      top.add("Sort:", kProcessSorts[static_cast<size_t>(tui.process_sort)]);
    }
  }

  top.add("PID:", std::to_string(info.pid), kCliAnsiDim);
  return std::move(top.text);
}

static std::string cli_append_tui_modal(std::string& frame, CliTuiState& tui, size_t cols, int item_count,
                                        bool inline_modal) {
  std::string inline_modal_hint;

  if (tui.modal != CliTuiModal::kNone) {
    const bool process_view = tui.panel == CliTuiPanel::kProcesses;
    std::string m_title;
    std::vector<std::string> m_rows;
    size_t max_width = 60U;

    if (tui.modal == CliTuiModal::kHelp) {
      max_width = 100U;
    } else if (tui.modal == CliTuiModal::kConfirm) {
      max_width = std::max(max_width, cli_display_width(tui.confirm_target) + 4U);
    }

    const size_t box_w = std::min(cols > 4U ? cols - 4U : cols, max_width);
    const size_t inner_w = (box_w > 4U) ? (box_w - 4U) : 1U;

    if (tui.modal == CliTuiModal::kConfirm) {
      const auto& target = tui.confirm_target;
      bool fits = false;

      if (inline_modal) {
        inline_modal_hint = tui.confirm_prompt + " " + target + " (Y/N)";
        fits = !target.empty() && cli_display_width(inline_modal_hint) <= cols;

        if (!fits) {
          inline_modal_hint = "Esc Cancel  Widen terminal";
        }
      } else {
        m_title = tui.confirm_prompt;
        m_rows.push_back(cli_clip_plain(target, inner_w));
        fits = !target.empty() && box_w >= m_title.size() + 9U && m_rows.front() == target;

        if (fits) {
          m_rows.emplace_back(inner_w >= 38U ? "[y / Enter] Confirm   [n / Esc] Cancel" : "Y/N");
        } else {
          m_rows.emplace_back(inner_w >= 26U ? "Esc Cancel  Widen terminal" : "Esc Cancel");
        }
      }

      tui.confirm_size =
          fits ? std::make_pair(static_cast<int>(cols + 1U), tui.last_rows_total) : std::pair<int, int>{};
    } else if (tui.modal == CliTuiModal::kFilter) {
      if (inline_modal) {
        inline_modal_hint = cli_format_tui_filter_row(tui.filter_keyword, static_cast<size_t>(item_count), cols);
      } else {
        if (process_view) {
          m_title = "Filter Processes";
        } else if (tui.panel == CliTuiPanel::kSchedulers) {
          m_title = "Filter Schedulers";
        } else {
          m_title = tui.group_view ? "Filter Groups" : "Filter Units";
        }

        m_rows.push_back(cli_format_tui_filter_row(tui.filter_keyword, static_cast<size_t>(item_count), inner_w));
        m_rows.emplace_back();
        m_rows.emplace_back(inner_w >= 36U ? "Backspace: edit   Enter/Esc: close" : "Enter/Esc: close");
      }
    } else if (inline_modal) {
      inline_modal_hint = cols < kTuiMinModalCols ? "Esc Close" : "Esc Close  Help needs 10 rows";
    } else if (tui.panel == CliTuiPanel::kNone && inner_w >= 39U && inner_w < 70U) {
      m_title = "Controls";
      m_rows.emplace_back("1 Units  2 Groups  3 Sched  4 Processes");
      m_rows.emplace_back("s Start  x Stop  r Restart  d Detail");
      m_rows.emplace_back("Shared host actions affect the group.");
      m_rows.emplace_back("i Filter  f State  o Sort  e Events");
    } else if (inner_w < 39U || (tui.panel != CliTuiPanel::kNone && inner_w < 70U)) {
      m_title = "Views";
      m_rows.emplace_back("1 Units  2 Groups");
      m_rows.emplace_back("3 Schedulers  4 Processes");
      m_rows.emplace_back("Up/Down Row  Enter Detail  i Filter");
      m_rows.emplace_back(process_view ? "o Sort CPU/RSS/PID" : "Space Pause  . Refresh");
    } else if (process_view) {
      m_title = "Processes (read-only)";
      m_rows.emplace_back("1 Units   2 Groups   3 Schedulers   p Back  Up/Down Select  d Detail");
      m_rows.emplace_back("o Sort by CPU, RSS or PID   i Filter PID or unit   One row per process");
      m_rows.emplace_back("100% = one core. CPU needs two samples. RSS is resident memory in MiB.");
      m_rows.emplace_back("Space Pause   . Refresh   +/- Rate   q Quit   - Unavailable");
    } else if (tui.panel == CliTuiPanel::kSchedulers) {
      m_title = "Schedulers (read-only)";
      m_rows.emplace_back("1 Units   2 Groups   4 Processes   t Back  Up/Down Select  d Detail");
      m_rows.emplace_back("QUEUED waits for dispatch. PENDING includes running worker tasks.");
      m_rows.emplace_back("CPU! / OS! unapplied   OVER budget exceeded   STEP current or last");
      m_rows.emplace_back(tui.perf ? "Detail shows the task with highest p99. n = samples in the window."
                                   : "Space Pause   . Refresh   +/- Rate   i Filter name or unit   q Quit");
    } else {
      m_title = "VLink Launcher TUI Help";
      m_rows.emplace_back("1 Units  2/g Groups  3/t Schedulers  4/p Processes");
      m_rows.emplace_back("Up/Down Select  Left/Right Page  Enter/d Detail  e Events  q Quit");
      m_rows.emplace_back("s Start  x Stop  r Restart  (shared host affects the group)");
      m_rows.emplace_back("i Filter  f State  o Sort  c Compact  Space Pause  . Refresh  +/- Rate");
    }

    if (!inline_modal) {
      cli_append_tui_modal_box(frame, m_title, m_rows, cols, box_w);
    }
  }

  return inline_modal_hint;
}

static std::string cli_tui_summary(const CliTuiState& tui, const CliStatusSnapshot& snapshot,
                                   const CliUnitCounts& counts, const std::vector<CliProcessRow>& process_rows,
                                   size_t cols, int item_count, int total_pages) {
  CliTuiBar summary(cols);
  const auto& info = snapshot.status.info;
  const bool units = tui.panel == CliTuiPanel::kNone;
  summary.add("<" + std::to_string(tui.page + 1) + "/" + std::to_string(total_pages) + ">", {}, kTuiHeaderBar);

  if (tui.panel == CliTuiPanel::kSchedulers) {
    static constexpr std::string_view kLimit = "| Routine limit reached";
    static constexpr std::string_view kPending = "| Pending hosts:";
    const bool limited = snapshot.status.routines.size() >= launcher::kMaxUnitListSize;
    const auto pending = info.pending_hosts > 0U ? std::to_string(info.pending_hosts) : std::string{};

    if (limited && !pending.empty() && summary.remaining < kLimit.size() + kPending.size() + pending.size() + 3U) {
      summary.add("| Limit | Pending", {}, kCliAnsiYellow);
    } else {
      if (limited) {
        summary.add(summary.remaining > kLimit.size() ? kLimit : "| Routine limit", {}, kCliAnsiYellow);
      }

      if (!pending.empty()) {
        summary.add(kPending, pending, kCliAnsiYellow);
      }
    }
  }

  const bool filtered = units && !tui.group_view && static_cast<size_t>(item_count) != info.units.size();

  if (cols >= (filtered ? 72U : 60U)) {
    std::string keys = "[ ";
    const auto key = [&keys](char ch, bool active) {
      if (active) {
        keys += kCliAnsiUnderline;
      }

      keys += ch;

      if (active) {
        keys += kCliAnsiReset;
      }

      keys += ' ';
    };
    key('1', units && !tui.group_view);
    key('2', units && tui.group_view);
    key('3', tui.panel == CliTuiPanel::kSchedulers);
    key('4', tui.panel == CliTuiPanel::kProcesses);
    key('d', tui.show_detail);

    if (units) {
      key('e', tui.show_events);
    }

    key('i', !tui.filter_keyword.empty());
    keys += "? q ]";
    summary.add(keys, {}, {});
  }

  if (filtered) {
    summary.add("| Visible:", std::to_string(item_count) + "/" + std::to_string(info.units.size()), {});
  } else {
    summary.add("| Total:", std::to_string(item_count), {});
  }

  if (units && !tui.group_view) {
    const auto add_count = [&summary](size_t count, std::string_view label, std::string_view style) {
      if (count > 0U) {
        summary.add(label, std::to_string(count), style);
      }
    };
    add_count(counts.failed, "| Failed:", kCliAnsiRed);
    add_count(counts.backoff, "| Backoff:", kCliAnsiYellow);
    add_count(counts.starting, "| Starting:", kCliAnsiYellow);
    add_count(counts.stopping, "| Stopping:", kCliAnsiYellow);
    add_count(counts.running, "| Running:", kCliAnsiGreen);
    add_count(counts.standby, "| Standby:", kCliAnsiCyan);
    add_count(counts.stopped, "| Stopped:", kCliAnsiDim);
  } else if (!process_rows.empty()) {
    const bool available =
        std::any_of(process_rows.begin(), process_rows.end(), [](const auto& row) { return row.has_metrics(); });

    if (!available) {
      summary.add("| Metrics unavailable", {}, kCliAnsiYellow);
    }
  }

  return std::move(summary.text);
}

int cli_run_interactive_status_tui(const std::string& target, std::string_view initial_unit_filter,
                                   uint32_t initial_interval_ms, bool plain_mode, bool json_mode,
                                   const Launcher::TransportConfig& transport, const CliStatusOptions& options) {
  static std::atomic<bool> g_tui_stop{false};
  g_tui_stop.store(false, std::memory_order_release);

  Utils::register_terminate_signal(
      [](int sig) {
        (void)sig;
        g_tui_stop.store(true, std::memory_order_release);
      },
      false, false);

  const uint32_t clamped_interval = std::clamp(initial_interval_ms, 100U, 60000U);
  const uint32_t first_timeout_ms = launcher_query_timeout_ms(target);
  LauncherClient client(target, transport);
  launcher_watch_roudi(client, g_tui_stop);

  const bool interactive = !json_mode && !plain_mode && !options.summary && !options.failed && options.group.empty() &&
                           cli_use_color(false, false) && cli_stdin_is_tty();

  if (!interactive) {
    struct SignalCleanup final {
      ~SignalCleanup() { Utils::register_terminate_signal(nullptr, false, false); }
    };

    SignalCleanup sig_cleanup;

    return cli_run_noninteractive_watch(client, initial_unit_filter, clamped_interval, first_timeout_ms, plain_mode,
                                        json_mode, g_tui_stop, options);
  }

  CliTuiState tui;
  static constexpr uint32_t kIntervalSteps[] = {100U, 200U, 500U, 1000U, 2000U, 5000U, 10000U, 30000U, 60000U};
  tui.interval_ms = clamped_interval;
  tui.perf = options.perf;
  tui.routines = options.routines || !options.perf;

  if (options.processes) {
    tui.panel = CliTuiPanel::kProcesses;
  } else if (options.schedulers) {
    tui.panel = CliTuiPanel::kSchedulers;
  }

  tui.show_detail = tui.perf;

  if (!initial_unit_filter.empty()) {
    tui.locked_unit = std::string(initial_unit_filter);
    tui.show_detail = true;
  }

  ThreadPool rpc_pool(2U);

  auto dispatch_action = [&client, &tui, &rpc_pool](Launcher::ControlOp op, std::string name,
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
    tui.toast_text = label + " '" + name + "'...";

    if VUNLIKELY (!rpc_pool.post_task([&client, &tui, op, name = std::move(name)]() {
                    ElapsedTimer elapsed;
                    elapsed.start();
                    Launcher::ControlResult res;
                    bool ok = false;

                    try {
                      ok = client.control(op, name, res);
                    } catch (const std::exception& ex) {
                      res.message = ex.what();
                    }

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
                            tui.toast_text += "  " + res.hint;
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
    CliTuiState& state;
    ThreadPool& pool;
    bool cursor_hidden{true};

    TuiGuards(CliTuiState& tui_state, ThreadPool& rpc_pool) : state(tui_state), pool(rpc_pool) {
      VLINK_TERM_OUT << "\033[?1049h\033[?25l" << TerminalStream::flush_manip;
    }

    void restore_terminal() noexcept {
      if (!cursor_hidden) {
        return;
      }

      cursor_hidden = false;
      VLINK_TERM_OUT << "\033[0m\033[?25h\033[?1049l" << TerminalStream::flush_manip;
    }

    ~TuiGuards() {
      Utils::stop_detect_keyboard();
      restore_terminal();
      Utils::register_terminate_signal(nullptr, false, false);

      std::unique_lock lock(state.mtx);
      const bool pending = state.action_in_flight || state.query_state == CliTuiQuery::kPending;
      lock.unlock();

      CliProgressGuard progress("Waiting for pending requests", pending);
      (void)pool.shutdown();
    }

    VLINK_DISALLOW_COPY_AND_ASSIGN(TuiGuards)
  };

  TuiGuards guards(tui, rpc_pool);

  Utils::start_detect_keyboard(
      [&tui, &dispatch_action](const std::string& key) {
        const auto confirm_size = (key == "y" || key == "enter") ? Utils::get_terminal_size() : std::pair<int, int>{};

        {
          std::lock_guard lock(tui.mtx);

          if (g_tui_stop.load(std::memory_order_acquire) || (tui.last_rows_total == 0 && key != "q")) {
            return;
          }

          if (tui.modal == CliTuiModal::kFilter) {
            if (key == "enter" || key == "esc") {
              tui.modal = CliTuiModal::kNone;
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
          } else if (tui.modal == CliTuiModal::kConfirm) {
            if (confirm_size.first > 0 && tui.confirm_size == confirm_size) {
              const Launcher::ControlOp op = tui.confirm_op;
              tui.modal = CliTuiModal::kNone;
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
              tui.modal = CliTuiModal::kNone;
              tui.confirm_prompt.clear();
            }

            tui.dirty = true;
          } else if (tui.modal == CliTuiModal::kHelp) {
            if (key == "esc" || key == "?" || key == "h" || key == "q" || key == "enter") {
              tui.modal = CliTuiModal::kNone;
              tui.dirty = true;
            }
          } else {
            if (key == "q") {
              g_tui_stop.store(true, std::memory_order_release);
            } else if (key == "esc") {
              if (tui.drawer_height() > 0) {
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
                g_tui_stop.store(true, std::memory_order_release);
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
            } else if (key == "g" && tui.panel == CliTuiPanel::kNone) {
              tui.group_view = !tui.group_view;
              tui.reset_selection();
            } else if (key == "1" || key == "2" || key == "3" || key == "4" || key == "t" || key == "p") {
              if (key == "1" || key == "2") {
                tui.group_view = key == "2";
                tui.panel = CliTuiPanel::kNone;
              } else {
                const auto view = key == "t" || key == "3" ? CliTuiPanel::kSchedulers : CliTuiPanel::kProcesses;
                const bool back = (key == "t" || key == "p") && view == tui.panel;
                tui.panel = back ? CliTuiPanel::kNone : view;
              }

              tui.show_events = false;
              tui.show_detail = (tui.panel == CliTuiPanel::kSchedulers && tui.perf) || !tui.locked_unit.empty();
              tui.reset_selection();
            } else if (key == "enter" || key == "d" || (tui.panel == CliTuiPanel::kNone && key == "e")) {
              if (tui.panel == CliTuiPanel::kNone && key == "enter") {
                const bool next = !(tui.show_detail && tui.show_events);
                tui.show_detail = next;
                tui.show_events = next;
              } else if (key == "e") {
                tui.show_events = !tui.show_events;
              } else if (tui.panel == CliTuiPanel::kNone || tui.selected_idx >= 0) {
                tui.show_detail = !tui.show_detail;
              }
            } else if (key == "/" || key == "i") {
              tui.modal = CliTuiModal::kFilter;
            } else if (tui.panel == CliTuiPanel::kNone && key == "f") {
              tui.state_filter = static_cast<CliTuiStateFilter>((static_cast<uint8_t>(tui.state_filter) + 1U) % 4U);
              tui.reset_selection();
            } else if (tui.panel == CliTuiPanel::kProcesses && key == "o") {
              tui.process_sort = static_cast<CliProcessSort>((static_cast<uint8_t>(tui.process_sort) + 1U) % 3U);
              tui.reset_selection();
            } else if (tui.panel == CliTuiPanel::kNone && key == "o") {
              tui.sort_mode = static_cast<CliTuiSortMode>((static_cast<uint8_t>(tui.sort_mode) + 1U) % 4U);
            } else if (tui.panel == CliTuiPanel::kNone && key == "c") {
              tui.compact = !tui.compact;
            } else if (key == "+" || key == "=" || key == "-") {
              if (key == "-") {
                const auto* it =
                    std::upper_bound(std::begin(kIntervalSteps), std::end(kIntervalSteps), tui.interval_ms);

                if (it != std::end(kIntervalSteps)) {
                  tui.interval_ms = *it;
                }
              } else {
                const auto* it =
                    std::lower_bound(std::begin(kIntervalSteps), std::end(kIntervalSteps), tui.interval_ms);

                if (it != std::begin(kIntervalSteps)) {
                  tui.interval_ms = *(it - 1);
                }
              }

              tui.has_toast = true;
              (void)tui.toast_timer.restart();
              tui.toast_color = std::string(kCliAnsiCyan);
              tui.toast_text = "Refresh interval: " + std::to_string(tui.interval_ms) + " ms";
            } else if (key == " ") {
              tui.paused = !tui.paused;
            } else if (key == "." || key == "u") {
              tui.force_refresh = true;
            } else if (key == "?" || key == "h") {
              tui.modal = CliTuiModal::kHelp;
            } else if (tui.panel == CliTuiPanel::kNone && (key == "s" || key == "x" || key == "r")) {
              if (tui.selected_idx < 0 || tui.selected_idx >= static_cast<int>(tui.visible_rows.size())) {
                tui.has_toast = true;
                (void)tui.toast_timer.restart();
                tui.toast_color = std::string(kCliAnsiYellow);
                tui.toast_text = "Select a row with Up/Down first.";
              } else {
                const auto& sel = tui.visible_rows[static_cast<size_t>(tui.selected_idx)];
                const bool shared = !tui.group_view && sel.colocated_count > 0U && !sel.group.empty();
                const auto& target = shared ? sel.group : sel.name;

                if (cli_sanitize_text(target) != target) {
                  tui.has_toast = true;
                  (void)tui.toast_timer.restart();
                  tui.toast_color = std::string(kCliAnsiYellow);
                  tui.toast_text = "Cannot display the exact target name. Use the CLI.";
                } else if (key == "s" && !shared && cli_display_width(target) <= tui.name_width) {
                  const Launcher::ControlOp op =
                      tui.group_view ? Launcher::ControlOp::kStartGroup : Launcher::ControlOp::kStartUnit;
                  dispatch_action(op, sel.name, tui.group_view ? "Starting group" : "Starting unit");
                } else {
                  const bool group = tui.group_view || shared;
                  std::string verb = "Restart";

                  if (key == "s") {
                    tui.confirm_op = group ? Launcher::ControlOp::kStartGroup : Launcher::ControlOp::kStartUnit;
                    verb = "Start";
                  } else if (key == "x") {
                    tui.confirm_op = group ? Launcher::ControlOp::kStopGroup : Launcher::ControlOp::kStopUnit;
                    verb = "Stop";
                  } else {
                    tui.confirm_op = group ? Launcher::ControlOp::kRestartGroup : Launcher::ControlOp::kRestartUnit;
                  }

                  tui.confirm_target = target;
                  tui.confirm_prompt = verb + (group ? " group?" : " unit?");

                  if (shared) {
                    tui.confirm_prompt += " (shared host)";
                  }

                  tui.confirm_size = {};
                  tui.modal = CliTuiModal::kConfirm;
                }
              }
            }

            tui.dirty = true;
          }
        }

        tui.cv.notify_all();
      },
      20);

  CliStatusSnapshot snapshot;
  const auto& info = snapshot.status.info;
  std::string query_error;
  bool validated_initial_unit = initial_unit_filter.empty();
  bool first_frame = true;
  int last_cols = 0;
  int last_rows_total = 0;
  ElapsedTimer poll_timer;
  poll_timer.start();
  CliProgressGuard connect_progress("Connecting to '" + target + "'", true);

  const auto wait_for_update = [&tui, &poll_timer, &first_frame]() {
    std::unique_lock lock(tui.mtx);
    const int64_t wait_ms = tui.paused || tui.query_state == CliTuiQuery::kPending
                                ? 100
                                : std::clamp<int64_t>(tui.interval_ms - poll_timer.get(), 0, 100);
    tui.cv.wait_for(lock, std::chrono::milliseconds(wait_ms), [&tui, &first_frame]() {
      return tui.query_state == CliTuiQuery::kReady || tui.query_state == CliTuiQuery::kFailed ||
             (tui.query_state == CliTuiQuery::kIdle && tui.force_refresh) || (!first_frame && tui.dirty) ||
             g_tui_stop.load(std::memory_order_acquire);
    });
  };

  std::string frame_buf;
  std::string prev_frame;
  frame_buf.reserve(8192U);
  uint32_t requested_events = 0U;
  uint32_t snapshot_events = 0U;
  bool wanted_dag = false;
  CliTuiPanel requested_panel = CliTuiPanel::kNone;
  CliTuiPanel snapshot_panel = CliTuiPanel::kNone;
  bool has_dag_snapshot = false;

  try {
    while (true) {
      CliTuiQuery query = CliTuiQuery::kIdle;
      bool refresh = false;
      bool need_render = false;
      uint32_t max_events = 0U;
      bool want_dag = false;
      bool warmup = false;

      {
        std::lock_guard lock(tui.mtx);

        if (g_tui_stop.load(std::memory_order_acquire)) {
          break;
        }

        warmup = tui.interval_ms > 1000U;
        const int req_drawer = tui.drawer_height();
        const bool drawer_fits = (req_drawer > 0) && (tui.last_rows_total >= kTuiMinRows + req_drawer);

        if (tui.show_events && drawer_fits) {
          max_events =
              tui.selected_idx >= 0 || !tui.locked_unit.empty() ? kLauncherMaxLifecycleEvents : kTuiRecentEventCount;
        }

        want_dag = tui.panel == CliTuiPanel::kSchedulers || (tui.panel == CliTuiPanel::kNone && !tui.group_view &&
                                                             tui.show_detail && (first_frame || drawer_fits));
        query = tui.query_state;

        if (query == CliTuiQuery::kIdle) {
          const bool need_events = max_events > requested_events && max_events > snapshot_events;
          const bool need_dag = !has_dag_snapshot && want_dag && !wanted_dag;
          const bool need_panel =
              tui.panel != CliTuiPanel::kNone && requested_panel != tui.panel && snapshot_panel != tui.panel;
          requested_events = max_events;
          wanted_dag = want_dag;
          requested_panel = tui.panel;
          refresh = first_frame || tui.force_refresh || need_events || need_dag || need_panel ||
                    (!tui.paused && poll_timer.get() >= tui.interval_ms);

          if (refresh) {
            tui.query_state = CliTuiQuery::kPending;
            tui.force_refresh = false;
          }
        } else if (query != CliTuiQuery::kPending) {
          if (query == CliTuiQuery::kReady) {
            validated_initial_unit = validated_initial_unit || tui.locked_unit.empty();
            snapshot_events = requested_events;
            has_dag_snapshot = wanted_dag;
            snapshot_panel = requested_panel;
          }

          tui.query_state = CliTuiQuery::kIdle;
        }

        need_render = tui.dirty || query == CliTuiQuery::kReady || query == CliTuiQuery::kFailed;

        if (tui.has_toast && !tui.action_in_flight && tui.toast_timer.get() >= 6000) {
          tui.has_toast = false;
          need_render = true;
        }
      }

      if (refresh) {
        const uint32_t timeout_ms = first_frame ? first_timeout_ms : 2000U;
        const bool posted =
            rpc_pool.post_task([&tui, &client, max_events, want_dag, timeout_ms, requested_panel, warmup]() {
              CliStatusOptions request;
              request.schedulers = requested_panel == CliTuiPanel::kSchedulers;
              request.processes = requested_panel == CliTuiPanel::kProcesses;
              request.perf = request.schedulers && tui.perf;
              request.routines = request.schedulers && tui.routines;
              request.warmup = warmup;
              uint64_t query_us = 0U;
              bool ok = false;
              tui.query_error.clear();

              try {
                ok = cli_query_status(client, tui.snapshot, max_events, want_dag, timeout_ms, query_us, tui.query_error,
                                      request, &g_tui_stop);
              } catch (const std::exception& ex) {
                tui.query_error = ex.what();
              }

              {
                std::lock_guard lock(tui.mtx);
                tui.query_state = ok ? CliTuiQuery::kReady : CliTuiQuery::kFailed;
              }

              tui.cv.notify_all();
            });

        if VUNLIKELY (!posted) {
          connect_progress.clear();
          guards.restore_terminal();
          cli_print_error("Failed to dispatch status query.");
          return 1;
        }
      }

      if (query == CliTuiQuery::kReady || query == CliTuiQuery::kFailed) {
        connect_progress.clear();
        query_error = std::move(tui.query_error);

        if (query == CliTuiQuery::kReady) {
          snapshot = std::move(tui.snapshot);

          if (!validated_initial_unit) {
            if (!cli_validate_unit_filter(info, initial_unit_filter, query_error)) {
              guards.restore_terminal();
              cli_print_error(query_error);
              return 1;
            }

            validated_initial_unit = !info.units.empty();
          }
        } else if (first_frame) {
          guards.restore_terminal();
          cli_print_error(query_error);
          return 1;
        }

        (void)poll_timer.restart();
      } else if (first_frame) {
        wait_for_update();
        continue;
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

      std::unique_lock lock(tui.mtx);
      tui.last_rows_total = rows_total;

      const bool scheduler_view = tui.panel == CliTuiPanel::kSchedulers;
      const bool process_view = tui.panel == CliTuiPanel::kProcesses;
      const bool emit_top = (rows_total >= 3);

      if (emit_top) {
        emit_line(cli_tui_header(tui, info, static_cast<size_t>(cols), !query_error.empty()));
      }

      CliUnitCounts counts;
      std::vector<const Launcher::UnitStatus*> unit_rows;
      std::vector<CliTuiGroupRow> group_rows;
      std::vector<size_t> scheduler_rows;
      std::vector<CliProcessRow> process_rows;
      const std::string lower_filter = launcher_to_lower_ascii(tui.filter_keyword);

      if (process_view) {
        process_rows = cli_process_rows(info, tui.locked_unit, lower_filter, tui.process_sort);
        tui.visible_rows.clear();
        tui.visible_rows.reserve(process_rows.size());

        for (const auto& row : process_rows) {
          tui.visible_rows.push_back(CliTuiRow{std::to_string(row.diag->pid), {}, 0U});
        }
      } else if (scheduler_view) {
        tui.visible_rows.clear();
        const auto matches_unit = [&info, &lower_filter](uint32_t i) {
          return cli_contains_ci_lower(info.units[i].name, lower_filter);
        };

        for (size_t i = 0U; i < info.schedulers.size(); ++i) {
          const auto& diag = info.schedulers[i];

          if (!cli_scheduler_matches(info, diag, tui.locked_unit) ||
              (!cli_contains_ci_lower(diag.config.name, lower_filter) &&
               std::none_of(diag.unit_indices.begin(), diag.unit_indices.end(), matches_unit))) {
            continue;
          }

          scheduler_rows.push_back(i);
          tui.visible_rows.push_back(CliTuiRow{diag.config.name, {}, 0U});
        }
      } else if (!tui.group_view) {
        for (const auto& unit : info.units) {
          counts.add(unit);
        }

        unit_rows = cli_tui_unit_rows(info, tui.state_filter, tui.sort_mode, tui.locked_unit, lower_filter);
        tui.visible_rows.resize(unit_rows.size());

        for (size_t i = 0U; i < unit_rows.size(); ++i) {
          auto& row = tui.visible_rows[i];
          row.name = unit_rows[i]->name;
          row.group = unit_rows[i]->group;
          row.colocated_count = unit_rows[i]->colocated_count();
        }
      } else {
        group_rows = cli_tui_group_rows(info, tui.state_filter, tui.sort_mode, tui.locked_unit, lower_filter);
        tui.visible_rows.clear();
        tui.visible_rows.reserve(group_rows.size());

        for (const auto& g : group_rows) {
          tui.visible_rows.push_back(CliTuiRow{g.name, {}, 0U});
        }
      }

      const int item_count = static_cast<int>(tui.visible_rows.size());

      if (item_count == 0) {
        tui.selected_idx = -1;
        tui.page = 0;
      } else {
        if (!tui.selected_name.empty() &&
            (tui.selected_idx < 0 || tui.selected_idx >= item_count ||
             tui.visible_rows[static_cast<size_t>(tui.selected_idx)].name != tui.selected_name)) {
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

      if (tui.modal == CliTuiModal::kHelp) {
        raw_modal_lines = 6;
      } else if (tui.modal == CliTuiModal::kFilter) {
        raw_modal_lines = 5;
      } else if (tui.modal != CliTuiModal::kNone) {
        raw_modal_lines = 4;
      }

      const bool inline_modal =
          raw_modal_lines > 0 && (rows_total < kTuiMinRows + raw_modal_lines || cols < kTuiMinModalCols);
      const int modal_lines = inline_modal ? 0 : raw_modal_lines;
      std::vector<std::string> scheduler_detail;

      if (scheduler_view && tui.show_detail && tui.selected_idx >= 0) {
        const auto index = scheduler_rows[static_cast<size_t>(tui.selected_idx)];
        scheduler_detail = cli_scheduler_detail(info, info.schedulers[index], static_cast<size_t>(cols));

        if (tui.routines) {
          const LauncherScheduler::RoutineStats* slowest = nullptr;

          for (const auto& routine : snapshot.status.routines) {
            if (routine.scheduler_index == index &&
                (tui.locked_unit.empty() || tui.locked_unit == routine.stats.unit) &&
                (!slowest || routine.stats.max_wait_us > slowest->max_wait_us)) {
              slowest = &routine.stats;
            }
          }

          if (slowest) {
            for (auto& line : cli_routine_detail(*slowest, static_cast<size_t>(cols))) {
              scheduler_detail.push_back(std::move(line));
            }
          }

          const auto& indices = info.schedulers[index].unit_indices;
          const Launcher::ComponentDiag* selected = nullptr;

          for (const auto& component : snapshot.components) {
            if ((tui.locked_unit.empty() || tui.locked_unit == info.units[component.unit_index].name) &&
                std::find(indices.begin(), indices.end(), component.unit_index) != indices.end() &&
                (!selected || component.dropped > selected->dropped)) {
              selected = &component;
            }
          }

          if (selected) {
            const auto& name = info.units[selected->unit_index].name;

            for (auto& line : cli_component_detail(name, *selected, static_cast<size_t>(cols))) {
              if (!line.empty()) {
                scheduler_detail.push_back(std::move(line));
              }
            }
          }
        }

        if (tui.perf) {
          scheduler_detail.push_back(cli_perf_line(info, index, tui.locked_unit, static_cast<size_t>(cols)));
        }
      }

      const int cand_drawer = tui.drawer_height(scheduler_detail.size());
      const bool allow_drawer = (cand_drawer > 0) && (rows_total >= kTuiMinRows + cand_drawer + modal_lines);
      const int drawer_lines = allow_drawer ? cand_drawer : 0;
      const bool emit_tbl_hdr = (rows_total >= 4);
      const int chrome_lines = (emit_top ? 1 : 0) + (emit_tbl_hdr ? 1 : 0) + 1;
      const int reserved_lines = chrome_lines + drawer_lines + modal_lines;
      const int table_budget = std::max(0, rows_total - reserved_lines);

      if (table_budget == 0) {
        tui.visible_rows.clear();
      }

      const int page_size = std::max(1, table_budget);
      tui.last_page_size = page_size;
      const int total_pages = std::max(1, (item_count + page_size - 1) / page_size);
      const bool use_compact = tui.compact || cols < (tui.group_view ? 110 : 115);

      if (tui.selected_idx >= 0) {
        tui.page = tui.selected_idx / page_size;
      }

      tui.page = std::clamp(tui.page, 0, total_pages - 1);
      const int start_idx = tui.page * page_size;
      const int end_idx = (table_budget > 0) ? std::min(item_count, start_idx + page_size) : start_idx;

      if (emit_tbl_hdr || end_idx > start_idx) {
        if (scheduler_view || process_view) {
          const auto width = static_cast<size_t>(cols);
          CliSchedulerColumns columns;

          for (const auto index : scheduler_rows) {
            columns.measure(info.schedulers[index]);
          }

          columns.layout(width, true);

          if (emit_tbl_hdr) {
            const auto header = process_view ? cli_process_header(width, true) : cli_scheduler_header(columns);
            cli_append_tui_ansi_line(frame, header, width, kTuiHeaderBar);
          }

          for (int i = start_idx; i < end_idx; ++i) {
            const bool selected = (i == tui.selected_idx);
            const auto index = static_cast<size_t>(i);
            const auto line =
                process_view
                    ? cli_process_line(process_rows[index], info.pid, width, selected, lower_filter, true)
                    : cli_scheduler_row(info.schedulers[scheduler_rows[index]], columns, true, selected, lower_filter);
            cli_append_tui_ansi_line(frame, line, width, selected ? kCliAnsiSelectRow : std::string_view{});
          }
        } else if (!tui.group_view) {
          tui.name_width =
              cli_append_tui_unit_table(frame, unit_rows, start_idx, end_idx, tui.selected_idx, lower_filter,
                                        use_compact, static_cast<size_t>(cols), emit_tbl_hdr);
        } else {
          tui.name_width =
              cli_append_tui_group_table(frame, group_rows, start_idx, end_idx, tui.selected_idx, lower_filter,
                                         use_compact, static_cast<size_t>(cols), emit_tbl_hdr);
        }
      }

      if (item_count == 0 && table_budget > 0) {
        if (tui.panel != CliTuiPanel::kNone && snapshot_panel != tui.panel) {
          emit_line(query_error.empty() ? "Loading diagnostics..." : "Diagnostics unavailable.");
        } else if (process_view) {
          emit_line(lower_filter.empty() ? kNoProcessData : "No processes match the current filter.");
        } else if (scheduler_view && info.pending_hosts > 0U) {
          emit_line("Collecting host scheduler data...");
        } else if (scheduler_view) {
          emit_line(lower_filter.empty() ? kNoSchedulerData : "No schedulers match the current filter.");
        } else {
          emit_line(
              std::string(kCliAnsiDim) +
              (tui.group_view ? "  (No groups match the current filter)" : "  (No units match the current filter)") +
              std::string(kCliAnsiReset));
        }
      }

      if (allow_drawer) {
        emit_line(std::string(kCliAnsiDim) + std::string(static_cast<size_t>(cols), '-') + std::string(kCliAnsiReset));

        if (process_view) {
          for (const auto& line : cli_process_detail(process_rows[static_cast<size_t>(tui.selected_idx)])) {
            emit_line(cli_clip_plain(line, static_cast<size_t>(cols)));
          }
        } else if (scheduler_view) {
          for (const auto& line : scheduler_detail) {
            emit_line(cli_clip_plain(line, static_cast<size_t>(cols)));
          }
        } else if (tui.show_detail) {
          cli_append_tui_detail_section(frame, info, tui.group_view, tui.selected_idx, unit_rows, group_rows,
                                        static_cast<size_t>(cols));
        }

        if (tui.show_events) {
          CliEventFilter filter;

          if (tui.selected_idx < 0) {
            filter.unit = tui.locked_unit;
          } else if (tui.group_view) {
            filter.group = tui.selected_name;
          } else {
            filter.unit = tui.selected_name;
          }

          cli_append_tui_events_section(frame, info, filter, static_cast<size_t>(cols));
        }
      }

      const auto inline_modal_hint =
          cli_append_tui_modal(frame, tui, static_cast<size_t>(cols), item_count, inline_modal);

      frame += "\033[J\033[" + std::to_string(rows_total) + ";1H";
      std::string footer_bar;

      if (!inline_modal_hint.empty()) {
        footer_bar =
            std::string(kCliAnsiModal) +
            cli_pad_right(cli_clip_ansi(inline_modal_hint, static_cast<size_t>(cols)), static_cast<size_t>(cols)) +
            std::string(kCliAnsiReset);
      } else if (tui.modal == CliTuiModal::kHelp) {
        footer_bar.append(kCliAnsiDim).append("Esc Close Help").append(kCliAnsiReset);
      } else if (tui.has_toast && tui.modal == CliTuiModal::kNone) {
        footer_bar =
            tui.toast_color + cli_clip_plain(tui.toast_text, static_cast<size_t>(cols)) + std::string(kCliAnsiReset);
      } else if (!query_error.empty()) {
        footer_bar.append(kCliAnsiRed).append("[ERR] ").append(cli_sanitize_text(query_error));
        footer_bar += kCliAnsiReset;
      } else if (cand_drawer > 0 && !allow_drawer && tui.modal == CliTuiModal::kNone) {
        footer_bar.append(kCliAnsiYellow).append("Terminal too short. Need ");
        footer_bar.append(std::to_string(kTuiMinRows + cand_drawer)).append(" rows.").append(kCliAnsiReset);
      } else {
        footer_bar =
            cli_tui_summary(tui, snapshot, counts, process_rows, static_cast<size_t>(cols), item_count, total_pages);
      }

      cli_append_clipped_ansi(frame, footer_bar, static_cast<size_t>(cols));
      frame += "\033[K\033[J";

      const auto confirm_size = std::exchange(tui.confirm_size, {});
      tui.dirty = false;
      lock.unlock();

      if (frame != prev_frame) {
        std::string_view update(frame);

        if (emit_top && !prev_frame.empty()) {
          const auto end = update.find('\n');

          if (update.substr(end) == std::string_view(prev_frame).substr(prev_frame.find('\n'))) {
            update = update.substr(0U, end);
          }
        }

        cli_write_stdout(update);
        prev_frame.swap(frame);
      }

      if (confirm_size.first > 0) {
        std::lock_guard guard(tui.mtx);

        if (!tui.dirty && tui.modal == CliTuiModal::kConfirm) {
          tui.confirm_size = confirm_size;
        }
      }

      if (query == CliTuiQuery::kIdle || query == CliTuiQuery::kPending) {
        wait_for_update();
      }
    }
  } catch (const std::exception& ex) {
    connect_progress.clear();
    guards.restore_terminal();
    VLOG_E("Launcher TUI aborted with exception: ", ex.what());
    cli_print_error(std::string("Launcher TUI aborted: ") + ex.what(), true);
    return 1;
  }

  return 0;
}

}  // namespace vlink
