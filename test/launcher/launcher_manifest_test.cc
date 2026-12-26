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

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <unordered_map>
#include <vector>
#ifdef __linux__
#include <unistd.h>
#endif

#include "../../src/external/launcher_api/launcher_server_common.h"
#include "./launcher_test_utils.h"
#include "vlink/base/helpers.h"
#include "vlink/external/launcher_server.h"

using namespace vlink;
using namespace vlink_launcher_test;

TEST_SUITE("launcher-manifest") {
  TEST_CASE("shared_includes_and_ordered_overlays_preserve_field_origins") {
    ScopedRemoveDir dir{make_temp_path("models", "")};
    REQUIRE(std::filesystem::create_directories(dir.path / "base"));
    const auto root = std::filesystem::canonical(dir.path);
    const auto path = Helpers::path_to_string(root);
    const ScopedEnvGuard model("VLINK_UT_MODEL", "pro");
    const ScopedEnvGuard label("VLINK_UT_LABEL", "A \\ \"B\" ${literal}");
    const ScopedEnvGuard unset_json("VLINK_UT_JSON", "");
    const ScopedEnvGuard set_json("VLINK_UT_JSON_SET", "override");
    const ScopedEnvGuard unset_dds("VLINK_UT_UNSET_DDS", "");
    std::ofstream(root / "base" / "sensor.toml") << R"(
group = [{name="vision"}]
scheduler_group = [{name="frames", mode="multi", threads=2}]
[launcher.start_groups]
domain-b = "preview"
[launcher.remaps]
"sensor://" = "intra://base/"
"calibration" = "intra://calibration?path=${this_dir}/lens"
[[module]]
name = "camera"
lib = "${this_dir}/driver"
group = "vision"
scheduler_group = "frames"
when = {VLINK_UT_MODEL="sim"}
remaps = {"sensor://raw"="intra://private"}
params = {lens={focal=8, roi=[1, 2]}, label="${VLINK_UT_REPLACED}"}
[[process]]
name = "log"
cmd = "recorder"
cwd = "${this_dir}"
args = ["old"]
env = {A="${this_dir}/logs", B="base"}
when = {VLINK_UT_MODEL="sim"}
)";
    std::ofstream(root / "common.toml") << "include=['base/sensor.toml']\nmodule=[]\n";
    std::ofstream(root / "pro.toml") << R"(
group = [{name="vision", autostart=false, delay_ms=10, required=true, restart="on_failure"}]
scheduler_group = [{name="frames", threads=4}]
[launcher.start_groups]
domain-b = "vision-${VLINK_UT_MODEL}"
[launcher.remaps]
"sensor://" = "shm2://${VLINK_UT_MODEL}/"
"sensor://raw" = "shm2://public"
[[module]]
name = "camera"
when = {}
required = false
restart = "no"
[module.params]
lens = {roi=[]}
label = "${VLINK_UT_LABEL}"
path = "${this_dir}/pro"
extra = "${VLINK_UT_JSON:-{\"fps\":30}}"
brace_str = "${VLINK_UT_JSON:-{\"prefix\":\"{\"}}"
arr_str = "${VLINK_UT_JSON:-[\"{\"]}"
arr_override = "${VLINK_UT_JSON_SET:-[\"{\"]}"
quote_txt = "${VLINK_UT_JSON:-12\" monitor}"
bracket_txt = '${VLINK_UT_JSON:-[12" monitor]}'
escaped = '${VLINK_UT_JSON:-[ "a", "\"{" ]}'
override = "${VLINK_UT_JSON_SET:-{\"fps\":30}}"
[[module]]
name = "extra"
lib = "m"
period_ms = 50
[[process]]
name = "log"
args = ["${VLINK_UT_LABEL}", "$${HOME}"]
env = {b="pro"}
when = {Vlink_UT_Model="pro"}
)";
    std::ofstream(root / "local.toml") << "module=[{name='camera', period_ms=20}, {name='extra', period_ms=25}]\n"
                                          "process=[{name='log', env={B='local'}}]\n";
    const std::string manifest = R"(
include = ["common.toml", "base/sensor.toml"]
overlay = ["${VLINK_UT_MODEL:-sim}.toml"]
launcher = {name="rig-${VLINK_UT_MODEL}", url_prefix="dds://"}
proxy = {enabled=false, dds_impl="${VLINK_UT_UNSET_DDS}", security_key="${VLINK_UT_UNSET_PROXY_KEY}"}
)";
    const std::vector<std::string> layers{Helpers::path_to_string(root / "local.toml")};
    Launcher launcher;
    std::string err;
    REQUIRE_MESSAGE(launcher.load_toml(manifest, path, &err, layers), err);
    REQUIRE_MESSAGE(launcher.set_config(launcher.config_snapshot(), &err), err);

    const auto& cfg = launcher.config();
    CHECK(cfg.name == "rig-pro");
    CHECK_FALSE(cfg.groups.at(0).autostart);
    CHECK(cfg.start_groups.at("domain-b") == "vision-pro");
    CHECK(cfg.scheduler_groups.at(0).threads == 4U);
    const auto& camera = cfg.modules.at(0);
    CHECK(camera.enabled);
    CHECK(camera.delay_ms == 10U);
    CHECK(camera.period_ms == 20U);
    CHECK(cfg.modules.at(1).period_ms == 25U);
    CHECK_FALSE(camera.required);
    CHECK(camera.policy.restart == Launcher::RestartPolicy::kNo);
    CHECK(camera.lib == Helpers::path_to_string(root / "base") + "/driver");
    CHECK(camera.remaps.at("sensor://") == "shm2://pro/");
    CHECK(camera.remaps.at("sensor://raw") == "intra://private");
    CHECK(camera.remaps.at("calibration") ==
          "intra://calibration?path=" + Helpers::path_to_string(root / "base") + "/lens");
    const auto params = nlohmann::ordered_json::parse(camera.params_json);
    CHECK(params.at("lens").at("focal") == 8);
    CHECK(params.at("lens").at("roi").empty());
    CHECK(params.at("label") == Utils::get_env("VLINK_UT_LABEL"));
    CHECK(params.at("path") == path + "/pro");
    CHECK(params.at("extra") == R"({"fps":30})");
    CHECK(params.at("brace_str") == R"({"prefix":"{"})");
    CHECK(params.at("arr_str") == R"(["{"])");
    CHECK(params.at("arr_override") == "override");
    CHECK(params.at("quote_txt") == R"(12" monitor)");
    CHECK(params.at("bracket_txt") == R"([12" monitor])");
    CHECK(params.at("escaped") == "[ \"a\", \"\\\"{\" ]");
    CHECK(params.at("override") == "override");
    const auto& proc = cfg.processes.at(0);
    CHECK(proc.cwd == Helpers::path_to_string(root / "base"));
    CHECK(proc.args == std::vector<std::string>{Utils::get_env("VLINK_UT_LABEL"), "${HOME}"});
    CHECK(proc.env.at("A") == proc.cwd + "/logs");
    CHECK(proc.env.at("B") == "local");
#ifdef _WIN32
    CHECK(proc.enabled);
    CHECK(proc.env.count("b") == 0U);
#else
    CHECK_FALSE(proc.enabled);
    CHECK(proc.env.at("b") == "pro");
#endif
  }

  TEST_CASE("routine configuration uses the effective scheduler and rejects invalid placement") {
    Launcher::Config cfg;
    auto& mod = cfg.modules.emplace_back();
    mod.name = "vision";
    mod.lib = "m";
    mod.params_json = R"({"launcher_routines":{"on_proc":{"worker":1,"priority":350}}})";
    Launcher launcher;
    CHECK_FALSE(launcher.set_config(cfg));
    cfg.scheduler.mode = LauncherScheduler::Mode::kMulti;
    cfg.scheduler.threads = 2U;
#ifdef VLINK_ENABLE_COROUTINE
    CHECK(launcher.set_config(cfg));
    mod.params_json = R"({"launcher_routines":{"on_proc":{"worker":-1,"priority":350}}})";
    CHECK(launcher.set_config(cfg));
#else
    CHECK_FALSE(launcher.set_config(cfg));
#endif
    cfg.scheduler.queue = MessageLoop::kLockfreeType;
    CHECK_FALSE(launcher.set_config(cfg));
    mod.params_json = R"({"launcher_routines":{"on_proc":{}}})";
    CHECK_FALSE(launcher.set_config(cfg));
    cfg.scheduler.queue = MessageLoop::kPriorityType;
    mod.params_json = R"({"launcher_routines":{"on_proc":{"worker":2}}})";
    CHECK_FALSE(launcher.set_config(cfg));
    mod.params_json = R"({"launcher_routines":{"on_proc":{"priority":65536}}})";
    CHECK_FALSE(launcher.set_config(cfg));
    mod.params_json = "[]";
    CHECK_FALSE(launcher.set_config(cfg));
    mod.params_json = "{";
    CHECK_FALSE(launcher.set_config(cfg));
  }

  TEST_CASE("transport normalization trims channel URLs and bracketed IPv6 addresses") {
    launcher::TransportOpts opts;
    opts.url_prefix = "dds://test/";
    opts.status_url = "  dds://launcher/long_name/status  ";
    opts.notify_url = " \t ";
    opts.allow_ip = " [::1] ";

    launcher::normalize_transport_opts(opts, launcher::parse_url_prefix(opts.url_prefix));
    CHECK_EQ(opts.status_url, "dds://launcher/long_name/status");
    CHECK(opts.notify_url.empty());
    CHECK_EQ(opts.allow_ip, "::1");
  }

  TEST_CASE("programmatic module modes must be valid") {
    Launcher launcher;
    Launcher::Filter filter;
    filter.mode = static_cast<Launcher::UnitMode>(255);
    CHECK_FALSE(launcher.validate(filter));

    Launcher::Config cfg;
    auto& mod = cfg.modules.emplace_back();
    mod.name = "worker";
    mod.lib = "m";
    mod.mode = *filter.mode;
    CHECK_FALSE(launcher.set_config(std::move(cfg)));
  }

  TEST_CASE("disabled_units_and_soft_groups") {
    Launcher launcher;
    std::string err;
    const ScopedEnvGuard model("VLINK_UT_MODEL", "sim");
    const std::string inactive =
        "launcher.remaps={'sensor://'='intra://'}\n"
        "group=[{name='hardware',when={VLINK_UT_MODEL='pro'}}]\n"
        "process=[{name='driver',cmd='${VLINK_UT_INACTIVE_DRIVER}',group='hardware'}]\n"
        "[[module]]\nname='camera'\nlib='mock'\ngroup='hardware'\n"
        "[[module]]\nname='simulator'\nlib='mock'\nafter=['driver']\n";
    REQUIRE_MESSAGE(launcher.load_toml(inactive, {}, &err), err);
    CHECK(launcher.config().modules.front().remaps.empty());
    CHECK(launcher.config().modules.back().remaps.at("sensor://") == "intra://");
    CHECK_FALSE(launcher.load_toml(inactive + "depends_on=['driver']", {}, &err));
    CHECK(err.find("disabled") != std::string::npos);
    CHECK(launcher.startup_order() == std::vector<std::string>{"simulator"});

    const std::string cycle =
        "[[module]]\nname='consumer'\nlib='m'\nafter=['group:optional']\n"
        "[[group]]\nname='optional'\nafter=['consumer']\n"
        "[[module]]\nname='sensor'\nlib='m'\ngroup='optional'\n";
    REQUIRE_MESSAGE(launcher.load_toml(cycle + "enabled=false", {}, &err), err);
    CHECK(launcher.startup_order() == std::vector<std::string>{"consumer"});
    CHECK_FALSE(launcher.load_toml(cycle, {}, &err));
    CHECK(err.find("cycle") != std::string::npos);

    const std::string ordered = R"(
group = [{name="optional", after=["source"]}]
module = [
  {name="consumer", lib="m", after=["optional"], priority=300},
  {name="source", lib="m", priority=1},
  {name="sensor", lib="m", group="optional"},
]
)";
    REQUIRE_MESSAGE(launcher.load_toml(ordered, {}, &err), err);
    CHECK(launcher.config().start_groups.empty());
    CHECK(launcher.config().groups.at(0).autostart);
    CHECK(launcher.startup_order() == std::vector<std::string>{"source", "sensor", "consumer"});
    Launcher::Filter filter;
    filter.skip = {"sensor"};
    CHECK(launcher.startup_order(filter) == std::vector<std::string>{"consumer", "source"});
    filter.only = {"sensor"};
    CHECK_FALSE(launcher.validate(filter));

    const std::string groups =
        "group=[{name='a',after=['group:b']},{name='b',after=['group:a']}]\n"
        "module=[{name='one',lib='m',group='a'},{name='two',lib='m',group='b',enabled=";
    REQUIRE_MESSAGE(launcher.load_toml(groups + "false}]", {}, &err), err);
    CHECK(launcher.startup_order() == std::vector<std::string>{"one"});
    CHECK_FALSE(launcher.load_toml(groups + "true}]", {}, &err));
    CHECK(err.find("cycle") != std::string::npos);

    {
      const ScopedEnvGuard proxy_off("VLINK_LAUNCHER_PROXY", "0");
      const ScopedEnvGuard unset_dds("VLINK_UT_UNSET_DDS", "");
      REQUIRE_MESSAGE(launcher.load_toml("proxy={dds_impl='${VLINK_UT_UNSET_DDS}'}", {}, &err), err);
      CHECK_FALSE(launcher.config().proxy.enabled);
    }

    CHECK_FALSE(launcher.load_toml("proxy={enabled=false, dds_impl='typo'}", {}, &err));
    CHECK(err.find("dds_impl") != std::string::npos);
  }

  TEST_CASE("manifest_errors_identify_the_source_and_invalid_selectors") {
    ScopedRemoveDir dir{make_temp_path("errors", "")};
    REQUIRE(std::filesystem::create_directory(dir.path));
    std::ofstream(dir.path / "a.toml") << "include=['b.toml']\n";
    std::ofstream(dir.path / "b.toml") << "overlay=['a.toml']\n";
    std::ofstream(dir.path / "unit.toml") << "module=[{name='one',lib='m'}]\n";
    std::ofstream(dir.path / "dup.toml") << "module=[{name='one',lib='a'},{name='one',lib='b'}]\n";
    std::ofstream(dir.path / "bad.toml") << "[[module]]\nlib=42\nname='one'\n";
    Launcher launcher;
    std::string err;
    const auto reject = [&launcher, &err, base = Helpers::path_to_string(dir.path)](const char* text) {
      CAPTURE(text);
      CHECK_FALSE(launcher.load_toml(text, base, &err));
    };
    reject("include=['a.toml']");
    CHECK(err.find("cycle") != std::string::npos);
    reject("include=['unit.toml']\nmodule=[{name='one',lib='x'}]");
    CHECK(err.find("Duplicate") != std::string::npos);
    reject("include=['unit.toml']\noverlay=['dup.toml']");
    CHECK(err.find("Duplicate") != std::string::npos);
    reject("include=['unit.toml']\noverlay=['bad.toml']");
    CHECK(err.find("bad.toml:2") != std::string::npos);
    CHECK(err.find("module[0].lib") != std::string::npos);
    reject("overlay='unit.toml'");
    reject("include=['missing.toml']");
    reject("module=[{name='a',lib='x',when={MODEL=true}}]");
    reject("module=[{name='a',lib='${VLINK_UT_UNDEFINED_LIB}'}]");
    reject("module=[{name='a',lib='${DRIVER:-${this_dir}/lib}'}]");
    reject("launcher={name='-instance'}");
    reject("launcher={name='domain-a',start_groups={domain-a='vision'}}");
    reject("launcher.start_groups={'123'='vision'}");
    reject("launcher.start_groups={domain-b=true}");
    reject("launcher.log_center_url='invalid'");
    reject(
        "group=[{name='later',autostart=false}]\n"
        "module=[{name='a',lib='m',group='later'},{name='b',lib='m',depends_on=['a']}]");
    reject("group=[{name='vision',autostart='false'}]");
    reject("launcher.remaps={'sensor://'=42}");
    reject("module=[{name='a,b',lib='m'}]");
    reject("group=[{name='-group'}]");
    reject("module=[{name='x',lib='m',group='a,b'}]");
    reject("module=[{name='x',lib='m',process_name=42}]");
    reject("process=[{name='-tool',cmd='tool'}]");
    reject("process=[{name='x',cmd='tool',group='a '}]");
    REQUIRE(launcher.load_toml("module=[{name='front camera',lib='m',group='front-end'}]", {}, &err));
#ifndef _WIN32
    const ScopedEnvGuard invalid("VLINK_UT_LABEL", std::string(1, '\xff'));
    reject("module=[{name='a',lib='x',params={label='${VLINK_UT_LABEL}'}}]");
    CHECK(err.find("UTF-8") != std::string::npos);
#endif
  }

#ifdef __linux__
  TEST_CASE("read_a_manifest_from_a_pipe") {
    int fds[2];
    REQUIRE(::pipe(fds) == 0);
    const std::string manifest = "[[module]]\nname='camera'\nlib='sensor'\n";
    CHECK(::write(fds[1], manifest.data(), manifest.size()) == static_cast<ssize_t>(manifest.size()));
    ::close(fds[1]);
    Launcher launcher;
    std::string err;
    const bool loaded = launcher.load_file("/proc/self/fd/" + std::to_string(fds[0]), &err);
    ::close(fds[0]);
    REQUIRE_MESSAGE(loaded, err);
    CHECK(launcher.startup_order() == std::vector<std::string>{"camera"});
  }
#endif

#ifdef _WIN32
  TEST_CASE("deployment_resolves_windows_commands_using_the_parent_search_path") {
    ScopedRemoveDir dir{make_temp_path("win_cmd", "")};
    REQUIRE(std::filesystem::create_directories(dir.path / "child"));
    const std::string tool = "launcher_test_" + Uuid::random_hex(6);
    REQUIRE(std::filesystem::copy_file(Helpers::string_to_wstring(launcher_bin()), dir.path / (tool + ".com")));
    const ScopedEnvGuard path("PATH", Helpers::path_to_string(dir.path));
    Launcher::Config cfg;
    cfg.transport.url_prefix = "dds://";
    auto& proc = cfg.processes.emplace_back();
    proc.name = "worker";
    proc.cwd = Helpers::path_to_string(dir.path / "child");
    proc.env["PATH"] = proc.cwd;
    Launcher launcher;
    std::vector<Launcher::DeploymentCheckItem> items;
    std::string err;
    auto check = [&launcher, &proc, &cfg, &items, &err](const std::string& command) {
      proc.cmd = command;
      REQUIRE_MESSAGE(launcher.set_config(cfg, &err), err);
      return launcher.validate_deployment({}, items, &err);
    };

    CHECK_FALSE(check(tool));
    CHECK_FALSE(check(Helpers::path_to_string(dir.path / tool)));
    CHECK(check(tool + ".com"));
    CHECK(check("cmd"));
    std::filesystem::rename(dir.path / (tool + ".com"), dir.path / (tool + ".exe"));
    REQUIRE_MESSAGE(check(tool), err);
    REQUIRE_FALSE(items.empty());
    CHECK(std::filesystem::equivalent(items.front().resolved_path, dir.path / (tool + ".exe")));
  }
#endif

  TEST_CASE("shared_host_timeouts_distinguish_defaults_from_aggregate_budgets") {
    const std::string toml = R"(
launcher = {url_prefix="dds://", start_timeout_ms=9000, stop_timeout_ms=3000}
group = [{name="host", colocate=true, start_timeout_ms=500, stop_timeout_ms=200}]
module = [
  {name="a", lib="m", mode="process", group="host", start_timeout_ms=0, stop_timeout_ms=0},
  {name="b", lib="m", mode="process", group="host", start_timeout_ms=800, stop_timeout_ms=100},
]
)";
    Launcher launcher;
    LauncherSharedHosts hosts;
    std::unordered_map<std::string, std::string> specs;
    LauncherPlan plan;
    plan.shared_hosts = &hosts;
    plan.host_specs = &specs;
    std::string err;
    REQUIRE_MESSAGE(launcher_load_manifest(launcher, {{}, {}, toml, {}, {}}, {}, {}, &err, plan), err);
    const auto& policy = hosts.at("host").policy;
    CHECK_EQ(policy.start_timeout_ms, 800U);
    CHECK_EQ(policy.stop_timeout_ms, 300U);
    const auto spec = nlohmann::ordered_json::parse(specs.at("group:host"));
    CHECK(spec.at("start_timeout_ms") == 500U);
    CHECK(spec.at("stop_timeout_ms") == 200U);
  }

  TEST_CASE("shared_host_process_names_must_agree") {
    const std::string host = R"(
launcher = {url_prefix="dds://"}
group = [{name="host", colocate=true}]
module = [
  {name="a", lib="m", mode="process", group="host"},
  {name="b", lib="m", mode="process", group="host", process_name="camera"},
]
)";
    Launcher launcher;
    std::string err;
    REQUIRE_MESSAGE(launcher.load_toml(host, {}, &err), err);
    auto cfg = launcher.config();
    CHECK(cfg.modules.at(0).process_name.empty());
    CHECK(cfg.modules.at(1).process_name == "camera");
    cfg.modules.at(0).process_name = "camera";
    REQUIRE_MESSAGE(launcher.set_config(cfg, &err), err);
    cfg.modules.at(0).process_name = "other";
    CHECK_FALSE(launcher.set_config(cfg, &err));
    CHECK(err.find("process_name") != std::string::npos);
    cfg.modules.at(0).process_name = std::string("a\0b", 3U);
    CHECK_FALSE(launcher.set_config(cfg, &err));
    CHECK(err.find("null byte") != std::string::npos);
  }

  TEST_CASE("shared_host_policy_is_independent_of_member_priority") {
    const std::string host = R"(
launcher = {url_prefix="dds://"}
module = [
  {name="a", lib="m", mode="process", group="host"},
  {name="b", lib="m", mode="process", group="host", restart="on_failure", limits={memory_mb=128}},
]
)";
    Launcher launcher;
    std::string err;
    REQUIRE_MESSAGE(launcher.load_toml(host, {}, &err), err);
    auto cfg = launcher.config();
    auto& a = cfg.modules.at(0);
    a.policy.restart = Launcher::RestartPolicy::kOnFailure;

    SUBCASE("restart_limit") { a.policy.max_restarts = 0U; }
    SUBCASE("restart_delay") { a.policy.restart_delay_ms = 0U; }
    SUBCASE("memory_limit") { a.policy.limits.memory_mb = 100U; }

    auto& group = cfg.groups.emplace_back();
    group.name = "host";
    REQUIRE_MESSAGE(launcher.set_config(cfg, &err), err);

    group.colocate = true;
    CHECK_FALSE(launcher.set_config(cfg, &err));
    CHECK(err.find("Conflicting") != std::string::npos);
    a.priority = 1U;
    CHECK_FALSE(launcher.set_config(cfg, &err));
    group.policy = a.policy;
    REQUIRE_MESSAGE(launcher.set_config(cfg, &err), err);
  }
}

// NOLINTEND
