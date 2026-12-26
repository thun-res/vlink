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

// NOLINTBEGIN

#include "./extension/trigger_plugin_interface.h"

#include <doctest/doctest.h>

#include <string>

#include "../common_test.h"

TEST_SUITE("extension-TriggerPluginInterface") {
  TEST_CASE("default hook implementations are no-ops and never throw") {
    struct MinimalPlugin final : public TriggerPluginInterface {
      bool init(const std::string&) override { return true; }

      void on_dump_finished(const DumpResult&) override {}
    };

    MinimalPlugin plugin;
    TriggerPluginInterface::TriggerContext trigger_context;
    TriggerPluginInterface::DumpContext dump_context;
    TriggerPluginInterface::DumpResult dump_result;
    Frame frame;

    CHECK_NOTHROW(plugin.on_start());
    CHECK_NOTHROW(plugin.on_trigger(trigger_context));
    CHECK_NOTHROW(plugin.on_dump_started(dump_context));
    CHECK_NOTHROW(plugin.on_frame(frame, dump_context));
    CHECK_NOTHROW(plugin.on_dump_failed(dump_result));
    CHECK_NOTHROW(plugin.on_file_rotated("/tmp/x.vdb"));
    CHECK_NOTHROW(plugin.flush());
    CHECK_NOTHROW(plugin.on_stop());
  }

  TEST_CASE("plugin id resolves to a non-empty interface type name") {
    CHECK_FALSE(TriggerPluginInterface::get_plugin_id().empty());
  }
}

// NOLINTEND
