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

#pragma once

#include <vlink/base/macros.h>
#include <vlink/external/launcher/launcher.h>
//
#include <nlohmann/json_fwd.hpp>
//
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace vlink {

static constexpr uint32_t kCliRecentEventCount = 5U;

[[maybe_unused]] static constexpr std::string_view kCliAnsiReset = "\033[0m";
[[maybe_unused]] static constexpr std::string_view kCliAnsiBold = "\033[1m";
[[maybe_unused]] static constexpr std::string_view kCliAnsiUnderline = "\033[4m";
[[maybe_unused]] static constexpr std::string_view kCliAnsiDim = "\033[38;5;245m";
[[maybe_unused]] static constexpr std::string_view kCliAnsiGreen = "\033[32m";
[[maybe_unused]] static constexpr std::string_view kCliAnsiYellow = "\033[33m";
[[maybe_unused]] static constexpr std::string_view kCliAnsiRed = "\033[31m";
[[maybe_unused]] static constexpr std::string_view kCliAnsiCyan = "\033[36m";
[[maybe_unused]] static constexpr std::string_view kCliAnsiHeaderBar = "\033[44;97;1m";
[[maybe_unused]] static constexpr std::string_view kCliAnsiSelectRow = "\033[7;1m";
[[maybe_unused]] static constexpr std::string_view kCliAnsiModal = "\033[44;1;37m";

class CliProgressGuard final {
 public:
  CliProgressGuard(std::string_view text, bool enabled);

  ~CliProgressGuard();

  void clear() noexcept;

 private:
  bool active_{false};

  VLINK_DISALLOW_COPY_AND_ASSIGN(CliProgressGuard)
};

[[nodiscard]] bool cli_use_color(bool json_mode, bool plain_mode) noexcept;

[[nodiscard]] size_t cli_panel_width(bool colorize) noexcept;

[[nodiscard]] std::string cli_sanitize_text(std::string_view input);

[[nodiscard]] size_t cli_display_width(std::string_view text) noexcept;

[[nodiscard]] std::string cli_clip_plain(std::string_view input, size_t max_cols);

[[nodiscard]] std::string cli_clip_ansi(std::string_view text, size_t max_cols);

[[nodiscard]] std::string cli_pad_right(std::string_view text, size_t width);

void cli_print_box_header(std::string& out, std::string_view title, std::initializer_list<std::string_view> lines,
                          size_t width, bool colorize);

void cli_write_stdout(std::string_view text);

void cli_write_json(const nlohmann::ordered_json& value, int indent = 2);

void cli_print_error(std::string_view msg, bool allow_color = true);

[[nodiscard]] std::string cli_render_graph(std::string_view name, const std::vector<struct LauncherDagNode>& nodes,
                                           bool schedulers, bool colorize);

struct CliStatusSnapshot final {
  Launcher::StatusSnapshot status;
  std::vector<Launcher::ComponentDiag> components;
};

struct CliStatusOptions final {
  bool schedulers{false};
  bool routines{false};
  bool processes{false};
  bool perf{false};
  std::string_view group;
  bool failed{false};
  bool summary{false};
  bool warmup{false};
};

[[nodiscard]] bool cli_query_status(LauncherClient& client, CliStatusSnapshot& snapshot, uint32_t max_events,
                                    bool include_dag, uint32_t timeout_ms, uint64_t& query_us, std::string& error_msg,
                                    const CliStatusOptions& options = {}, const std::atomic<bool>* stop_flag = nullptr);

[[nodiscard]] nlohmann::ordered_json cli_instance_info_to_json(const CliStatusSnapshot& snapshot,
                                                               std::string_view unit_filter, uint64_t query_us,
                                                               bool include_events, const CliStatusOptions& options);

void cli_print_action_ok(std::string_view msg, bool colorize);

void cli_print_action_err(const Launcher::ControlResult& res, bool colorize);

[[nodiscard]] bool cli_validate_unit_filter(const Launcher::InstanceInfo& info, std::string_view unit_filter,
                                            std::string& error_msg);

[[nodiscard]] std::string cli_render_status_snapshot(const CliStatusSnapshot& snapshot, std::string_view unit_filter,
                                                     bool colorize, const CliStatusOptions& options);

struct CliEventFilter final {
  std::string_view unit;
  std::string_view group;
};

void cli_print_events(const Launcher::InstanceInfo& info, const CliEventFilter& filter, size_t last_n, bool json_mode,
                      bool colorize, bool follow = false);

[[nodiscard]] int cli_run_interactive_status_tui(const std::string& target, std::string_view initial_unit_filter,
                                                 uint32_t initial_interval_ms, bool plain_mode, bool json_mode,
                                                 const Launcher::TransportConfig& transport,
                                                 const CliStatusOptions& options);

}  // namespace vlink
