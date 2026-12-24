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

#include <doctest/doctest.h>

#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

#include "./launcher_test_utils.h"

using namespace vlink_launcher_test;
using json = nlohmann::ordered_json;

TEST_SUITE("launcher-cli") {
  TEST_CASE("FIFO and priority queues are independent of OS scheduling") {
    const ScopedRemoveFile manifest(make_temp_path("cli_routines", ".toml"));
    std::ofstream(manifest.path) << R"(
launcher = {url_prefix="dds://"}
scheduler = {queue="fifo"}
scheduler_group = [{name="fusion", queue="priority"}]
module = [
  {name="sensor", lib="m", priority=120},
  {name="consumer", lib="m", mode="process", scheduler_group="fusion", priority=350}
]
)";
    const auto plan = json::parse(run_launcher_cli({"inspect", manifest.path, "--json"}));
    CHECK(plan.at("scheduler").at("queue") == "normal");
    CHECK(plan.at("scheduler").at("os_policy") == "default");
    CHECK(plan.at("scheduler_groups").at(0).at("queue") == "priority");
    CHECK(plan.at("units").at(1).at("priority") == 350);
    const auto text = run_launcher_cli({"inspect", manifest.path});
    CHECK(text.find("priority=120") != std::string::npos);
    CHECK(text.find("priority=350") != std::string::npos);
  }

#ifdef VLINK_ENABLE_COROUTINE
  TEST_CASE("inspect shows routine placement without exposing application parameters") {
    const ScopedRemoveFile manifest(make_temp_path("cli_placement", ".toml"));
    std::ofstream(manifest.path) << R"(
scheduler = {mode="multi", threads=2, queue="priority"}
[[module]]
name = "fusion"
lib = "m"
params = {private_value=17, launcher_routines={on_proc={worker=1, priority=350}, "log\u007Fre\u009Bport"={priority=5}}}
)";
    const auto plan = json::parse(run_launcher_cli({"inspect", manifest.path, "--json"}));
    const auto& routines = plan.at("units").at(0).at("launcher_routines");
    CHECK(routines.at("on_proc").at("worker") == 1);
    CHECK(routines.at("on_proc").at("priority") == 350);
    CHECK(routines.at("log\x7Fre\xC2\x9Bport").at("priority") == 5);
    CHECK(plan.dump().find("private_value") == std::string::npos);
    const auto text = run_launcher_cli({"inspect", manifest.path});
    CHECK(text.find("fusion launcher_routines=") != std::string::npos);
    CHECK(text.find("log re port") != std::string::npos);
    CHECK(text.find("private_value") == std::string::npos);
  }
#endif

  TEST_CASE("manifest_overrides_and_scheduler_graph") {
    const ScopedRemoveFile manifest(make_temp_path("cli_graph", ".toml"));
    const ScopedRemoveFile overlay(make_temp_path("cli_overlay", ".toml"));
    std::ofstream(manifest.path) << R"(
launcher = {name="base", url_prefix="dds://"}
group = [{name="agg", depends_on=["src"]}, {name="A", colocate=true}, {name="B", colocate=true}]
scheduler_group = [{name='p"\x', mode="multi"}]
module = [
  {name="fuse", lib="m", mode="process", group="A", scheduler_group='p"\x', depends_on=["src","agg"], after=["src"]},
  {name="src", lib="m", mode="process", process_name="camera", group="A", scheduler_group='p"\x'},
  {name="peer", lib="m", mode="process", group="B", scheduler_group='p"\x', depends_on=["fuse"]},
  {name="sink", lib="m", mode="process", group="B", scheduler_group='p"\x', after=["peer"]},
  {name="solo", lib="m", mode="process", scheduler_group='p"\x', depends_on=["sink"]},
  {name="ded", lib="m", scheduler={dedicated=true, mode="deterministic"}, depends_on=["solo"]},
]
)";
    std::ofstream(overlay.path) << R"(
launcher = {name="${VLINK_LAUNCHER_TEST_NAME}"}
[[process]]
name = "child"
cmd = "tool"
depends_on = ["ded"]
after = ["ded"]
env = { VLINK_LAUNCHER_TEST_NAME = "${VLINK_LAUNCHER_TEST_MISSING_ROOT}/child" }
)";
#ifdef _WIN32
    const char* assignment = "Vlink_Launcher_Test_Name=merged";
#else
    const char* assignment = "VLINK_LAUNCHER_TEST_NAME=merged";
#endif
    const auto plan = [&manifest, &overlay, assignment](const std::string& command) {
      std::vector<std::string> args{
          command,     manifest.path, "--env", "VLINK_LAUNCHER_TEST_EMPTY=", "--env", assignment,
          "--overlay", overlay.path,  "--json"};

      if (command == "run") {
        args.emplace_back("--dry-run");
      } else if (command == "graph") {
        args.emplace_back("--schedulers");
      }

      auto result = json::parse(run_launcher_cli(args));
      CHECK(result.at("name") == "merged");
      return result;
    };

    const auto explained =
        json::parse(run_launcher_cli({"inspect", manifest.path, "--only", "fuse", "--explain", "--json"}));
    const auto& selection = explained.at("selection");
    CHECK(selection.at(0).at("reason") == "only");
    CHECK(selection.at(1).at("reason") == "dependency");
    CHECK(selection.at(1).at("source") == "fuse");
    CHECK(selection.at(2).at("reason") == "filtered");

    const auto inspect = plan("inspect");
    CHECK(inspect.at("order") == json::array({"src", "fuse", "peer", "sink", "solo", "ded", "child"}));

    for (const auto* command : {"run", "validate"}) {
      CHECK(plan(command).at("order") == inspect.at("order"));
    }

    const auto startup = json::parse(run_launcher_cli({"graph", manifest.path, "--json"}));
    const auto& fuse = startup.at("nodes").at(0);
    CHECK(fuse.at("depends_on") == json::array({"src"}));
    CHECK(fuse.at("after").empty());
    const auto& units = inspect.at("units");
    CHECK(units.at(0).at("depends_on") == fuse.at("depends_on"));
    CHECK(units.at(0).at("after").empty());
    CHECK(units.at(1).at("process_name") == "camera");
    CHECK(units.back().at("after").empty());

    constexpr char kSchedulerName[] = "p\"\\x";
    const auto graph = plan("graph");
    CHECK(graph.at("graph") == "schedulers");
    const auto& tasks = graph.at("nodes");
    REQUIRE(tasks.size() == 6U);
    CHECK(tasks[0].at("name") == "src");
    CHECK(tasks[0].at("host") != tasks[2].at("host"));
    CHECK(tasks[0].at("scheduler") == tasks[2].at("scheduler"));
    CHECK(tasks[0].at("scheduler").get_ref<const std::string&>().find(kSchedulerName) != std::string::npos);
    CHECK(tasks[1].at("depends_on") == json::array({"src"}));
    CHECK(tasks[2].at("depends_on").empty());
    CHECK(tasks[3].at("depends_on") == json::array({"peer"}));
    CHECK(tasks[3].at("after").empty());
    CHECK(tasks[4].at("depends_on").empty());
    CHECK(tasks[5].at("depends_on").empty());

    const auto dot = run_launcher_cli({"graph", manifest.path, "--schedulers"});
    CHECK(dot == run_launcher_cli({"graph", manifest.path, "--schedulers", "--dot"}));
    CHECK(dot.find(R"("peer" -> "sink";)") != std::string::npos);
    CHECK(dot.find(R"("fuse" -> "peer")") == std::string::npos);
    CHECK(dot.find(R"(p\"\\x)") != std::string::npos);
    const auto text = run_launcher_cli({"graph", manifest.path, "--schedulers", "--text", "--only", "fuse,sink"});
    CHECK(text.find(kSchedulerName) != std::string::npos);
    CHECK(text.find("fuse <- src") != std::string::npos);
    CHECK(text.find("peer") == std::string::npos);
    CHECK_FALSE(json::parse(run_launcher_cli({"graph", manifest.path, "--json", "--dot"}, 1)).at("ok").get<bool>());
  }

  TEST_CASE("argument_errors_and_json_diagnostics") {
    const ScopedRemoveFile manifest(make_temp_path("cli_args", ".toml"));
    std::ofstream(manifest.path) << "module = [{name='camera', lib='m'}]\n";
    const auto error = [](const std::vector<std::string>& args, std::string_view detail) {
      CAPTURE(detail);
      auto result = json::parse(run_launcher_cli(args, 1));
      CHECK(result.at("error").get_ref<const std::string&>().find(detail) != std::string::npos);
      return result;
    };
    error({"validate", "--plain=" + manifest.path, "--json"}, "--plain");
    error({"run", manifest.path, "--dry-run", "--plain=--no-state", "--json"}, "--plain");
    CHECK(json::parse(run_launcher_cli({"validate", manifest.path, "--env=K=V", "--json"})).at("valid") == true);
    error({"validate", manifest.path, "--env", "K=ok", "--env", "--json"}, "--env");
    error({"graph", manifest.path, "--json", "--overlay", "--overlay", manifest.path}, "--overlay");
    error({"--server", "graph", manifest.path, "--json"}, "--server");
    CHECK(error({"--server", "host", "--bad", "--json"}, "--bad").at("ok") == false);
    error({"--cli", "run", manifest.path, "--dry-run", "--json"}, "--cli");
    error({"validate", manifest.path, "--group", ", ,", "--json"}, "--group");
    error({"status", "--json", "--unit"}, "--unit");
    error({"status", "demo", "--unit=", "--json"}, "--unit");
    error({"events", "demo", "--unit", "camera", "--group=", "--json"}, "--group");
    error({"events", "demo", "--unit", "", "--group", "vision", "--json"}, "--unit");
    error({"wait-ready", "demo", "--unit", "", "--timeout-ms", "0", "--json"}, "--unit");
    error({"wait-ready", "--timeout-ms", "--json"}, "--timeout-ms");
    error({"ps", "--domain-id", "256", "--json"}, "domain_id");
    error({"validate", manifest.path, "--unit-mode", "", "--json"}, "--unit-mode");
    CHECK(run_launcher_cli({"validate", "--plain", "--env", "K=--json", "--unknown"}, 1).empty());
    const auto preview = json::parse(run_launcher_cli({"--server", manifest.path, "--dry-run", "--json"}));
    CHECK(preview.at("order") == json::array({"camera"}));
    const auto result = error({"run", manifest.path, "--dry-run", "--domain-id", "-1", "--json"}, "domain_id");
    CHECK(result.at("ok") == false);
    CHECK(result.at("dry_run") == true);
#ifndef _WIN32
    error({"validate", manifest.path, "--only", "bad\xff-name", "--json"}, "bad\uFFFD-name");
#endif
  }

  TEST_CASE("discover_instances") {
    CHECK(json::parse(run_launcher_cli({"doctor", "--instance", "demo", "--only", "unit", "--json"}, 1)).at("ok") ==
          false);
    CHECK(json::parse(run_launcher_cli({"ps", "-u", "intra://", "--timeout-ms", "0", "--json"})) == json::array());
  }

  TEST_CASE("startup_order_aligns_standby_and_numbered_units") {
    const ScopedRemoveFile manifest(make_temp_path("cli_order", ".toml"));
    std::ofstream file(manifest.path);
    file << "launcher = {url_prefix='dds://'}\n"
            "group = [{name='later', autostart=false}]\n";

    for (int i = 0; i < 10; ++i) {
      file << "[[module]]\nname='sensor" << i << "'\nlib='m'\n";
    }

    file << "[[module]]\nname='backup'\nlib='m'\ngroup='later'\nmode='process'\n";
    file.close();

    const auto text = run_launcher_cli({"inspect", manifest.path});
    CHECK(text.find("  1.  sensor") != std::string::npos);
    CHECK(text.find("  10. sensor") != std::string::npos);
    CHECK(text.find("  -   backup  [standby group: later]") != std::string::npos);
  }

  TEST_CASE("plain_tables_align_wide_names_and_graph_text_preserves_full_labels") {
    const ScopedRemoveFile manifest(make_temp_path("cli_width", ".toml"));
    const ScopedEnvGuard cmd("VLINK_LAUNCHER_TEST_CMD", launcher_bin());
    std::ofstream(manifest.path) << R"(
[launcher]
url_prefix = "dds://"
[[process]]
name = "相\u001b[31m机\u001b[0m"
cmd = "${VLINK_LAUNCHER_TEST_CMD}"
[[process]]
name = "视觉感知数据预处理与融合模块"
cmd = "${VLINK_LAUNCHER_TEST_CMD}"
depends_on = ["相\u001b[31m机\u001b[0m"]
)";
    const auto table = run_launcher_cli({"validate", manifest.path, "--deployment", "--plain"});
    CHECK(table.find('\033') == std::string::npos);
    const auto header = table.find("UNIT");
    const auto kind = table.find("KIND", header);
    REQUIRE(kind != std::string::npos);
    const auto check_row = [&table, width = kind - header](std::string_view label, size_t cols) {
      const auto pos = table.find(label);
      REQUIRE(pos != std::string::npos);
      CHECK(table.find("command", pos) == pos + label.size() + width - cols);
    };
    check_row("相机", 4U);
    check_row("视觉感知数据预处理与融...", 25U);

    const auto text = run_launcher_cli({"graph", manifest.path, "--text"});
    CHECK(text.find('\033') == std::string::npos);
    CHECK(text.find("视觉感知数据预处理与融合模块 <- 相机") != std::string::npos);
    const auto graph = json::parse(run_launcher_cli({"graph", manifest.path, "--json"}));
    CHECK(graph.at("nodes").at(0).at("name") == "相\033[31m机\033[0m");
  }
}

// NOLINTEND
