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

// NOLINTBEGIN

#include <doctest/doctest.h>

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "vlink/base/helpers.h"
#include "vlink/base/process.h"
#include "vlink/base/utils.h"
#include "vlink/base/uuid.h"

namespace vlink_launcher_test {

inline std::string launcher_bin() {
  return vlink::Helpers::string_local_to_utf8(vlink::Utils::get_app_dir()) + "/" VLINK_LAUNCHER_BIN;
}

inline std::string make_temp_path(const std::string& tag, const std::string& ext) {
  return vlink::Utils::get_tmp_dir() + "/vlink_launcher_ut_" + tag + "_" + vlink::Utils::get_pid_str() + "_" +
         vlink::Uuid::random_hex(6) + ext;
}

inline std::string run_launcher_cli(const std::vector<std::string>& args, int expected_exit = 0,
                                    int timeout_ms = 5000) {
  CAPTURE(args.front());
  vlink::Process proc;
  proc.set_inherit_environment(true);
  proc.start(launcher_bin(), args);
  REQUIRE(proc.wait_for_finished(timeout_ms));

  std::string out;
  std::string err;
  (void)proc.read_all_output(out);
  (void)proc.read_all_error(err);
  REQUIRE_MESSAGE(proc.get_exit_code() == expected_exit, err, out);
  return out;
}

struct ScopedRemoveFile final {
  std::string path;

  explicit ScopedRemoveFile(std::string p) : path(std::move(p)) {}

  ~ScopedRemoveFile() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

struct ScopedRemoveDir final {
  std::filesystem::path path;

  ~ScopedRemoveDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

struct ScopedEnvGuard final {
  std::string key;
  std::string prev;

  ScopedEnvGuard(std::string env_key, const std::string& new_val)
      : key(std::move(env_key)), prev(vlink::Utils::get_env(key)) {
    (void)vlink::Utils::set_env(key, new_val, true);
  }

  ~ScopedEnvGuard() {
    if (!prev.empty()) {
      (void)vlink::Utils::set_env(key, prev, true);
    } else {
      (void)vlink::Utils::unset_env(key);
    }
  }
};

}  // namespace vlink_launcher_test

// NOLINTEND
