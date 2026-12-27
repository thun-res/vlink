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

#include <vlink/base/helpers.h>
#include <vlink/base/logger.h>
#include <vlink/base/utils.h>
#include <vlink/version.h>

#include <algorithm>
#include <argparse/argparse.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

int main(int argc, char* argv[]) {
  vlink::Utils::set_console_utf8_output();

  // arg parser
  argparse::ArgumentParser program("vlink-info", VLINK_VERSION, argparse::default_arguments::all);
  program.set_usage_max_line_width(80);

  program.add_argument("-l", "--list_options").help("List options").default_value(false).implicit_value(true);
  program.add_epilog("Example:\n  vlink-info\n  vlink-info -l");

  try {
    program.parse_args(argc, argv);
  } catch (const std::exception& e) {
    std::cerr << e.what() << std::endl;
    std::cerr << program << std::endl;
    return 1;
  }

  const bool list_options = program.is_used("-l");
  const int columns = vlink::Utils::get_terminal_size().first;
  const bool compact = columns > 0 && columns < 80;
  const auto print_line = [columns, compact, list_options](std::string_view line) {
    if (compact) {
      static constexpr std::string_view kHeader = "┌──────── ";

      if (vlink::Helpers::has_startwith(line, kHeader)) {
        line.remove_prefix(kHeader.size());
        line = line.substr(0, line.find(" ─"));
      } else if (vlink::Helpers::has_startwith(line, "└")) {
        return;
      }
    }

    if (columns > 0 && vlink::Helpers::has_startwith(line, "│ ")) {
      const auto pad = line.find("  ");
      const auto value = line.find_first_not_of(' ', pad);

      if (value != std::string_view::npos) {
        const auto text = line.substr(value);
        const auto width = static_cast<size_t>(columns) + 2;
        const auto indent = compact && !list_options ? sizeof("│ Git commit-id: ") - 1 : value;

        if (pad + text.size() >= width) {
          std::cout << line.substr(0, pad) << "\n  ";
        } else {
          std::cout << line.substr(0, std::min(indent, width - text.size()));
        }

        line = text;
      }
    }

    std::cout << line << std::endl;
  };

  if (list_options) {
    const std::string app_dir = vlink::Utils::get_app_dir();

    const std::vector<std::string> candidates = {
        app_dir + "/vlink-options.txt",
        app_dir + "/../etc/vlink/vlink-options.txt",
        app_dir + "/../share/vlink/vlink-options.txt",
    };

    std::string options_path;

    for (const auto& candidate : candidates) {
      std::error_code ec;
      const bool is_file = std::filesystem::is_regular_file(candidate, ec);

      if (!ec && is_file) {
        const auto abs_path = std::filesystem::absolute(candidate, ec);

        if (!ec) {
          options_path = abs_path.string();
          break;
        }
      }
    }

    if VUNLIKELY (options_path.empty()) {
      std::cerr << "Cannot find vlink-options.txt. Searched:" << std::endl;

      for (const auto& candidate : candidates) {
        std::cerr << "  " << candidate << std::endl;
      }

      return 1;
    }

    std::ifstream file(options_path);

    if VUNLIKELY (!file.is_open()) {
      std::cerr << "Cannot open options for path [" << options_path << "]." << std::endl;
      return 1;
    }

    std::string line;

    while (std::getline(file, line)) {
      print_line(line);
    }

    if VUNLIKELY (!file.eof() && file.fail()) {
      std::cerr << "Failed to read options from path [" << options_path << "]." << std::endl;
      return 1;
    }
  } else {
    print_line("┌──────── VLink Information ────────────────────────────────────────────────────");
    print_line("│ Version:                     " VLINK_VERSION);
    print_line("│ Time stamp:                  " VLINK_VERSION_TIMESTAMP);
    print_line("│ Git tag:                     " VLINK_VERSION_TAG);
    print_line("│ Git commit-id:               " VLINK_VERSION_COMMIT_ID);
    print_line("└───────────────────────────────────────────────────────────────────────────────");
  }

  return 0;
}
