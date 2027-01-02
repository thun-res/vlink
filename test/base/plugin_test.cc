/*
 * Copyright (C) 2027 by Thun Lu. All rights reserved.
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

#include "./base/plugin.h"

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include "../common_test.h"
#include "./base/utils.h"
#include "./impl/transport_plugin_interface.h"

namespace {

std::string plugin_library_filename(const std::string& lib_name) {
#if defined(_WIN32) || defined(_WIN64)
#ifdef __MINGW32__
  return "lib" + lib_name + ".dll";
#else
  return lib_name + ".dll";
#endif
#elif defined(__APPLE__)
  return "lib" + lib_name + ".dylib";
#else
  return "lib" + lib_name + ".so";
#endif
}

class ScopedPluginTmpFile {
 public:
  ScopedPluginTmpFile(const std::string& filename, const std::string& content) {
    dir_ = std::filesystem::path(Utils::get_tmp_dir()) / "vlink-plugin-tests" /
           (Utils::get_pid_str() + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir_);
    path_ = dir_ / filename;

    std::ofstream stream(path_, std::ios::out | std::ios::trunc);
    stream << content;
  }

  ScopedPluginTmpFile(const ScopedPluginTmpFile&) = delete;
  ScopedPluginTmpFile& operator=(const ScopedPluginTmpFile&) = delete;

  ~ScopedPluginTmpFile() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  std::string directory_string() const { return dir_.string(); }

 private:
  std::filesystem::path dir_;
  std::filesystem::path path_;
};

class ScopedPluginTmpDir {
 public:
  explicit ScopedPluginTmpDir(const std::string& prefix) {
    path_ = std::filesystem::path(Utils::get_tmp_dir()) / prefix /
            (Utils::get_pid_str() + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(path_);
  }

  ScopedPluginTmpDir(const ScopedPluginTmpDir&) = delete;
  ScopedPluginTmpDir& operator=(const ScopedPluginTmpDir&) = delete;

  ~ScopedPluginTmpDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  [[nodiscard]] const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

class ScopedPluginEnv {
 public:
  ScopedPluginEnv(std::string key, std::string value) : key_(std::move(key)) {
    const char* old_value = std::getenv(key_.c_str());

    if (old_value != nullptr) {
      had_old_value_ = true;
      old_value_ = old_value;
    }

    Utils::set_env(key_, value, true);
  }

  ScopedPluginEnv(const ScopedPluginEnv&) = delete;
  ScopedPluginEnv& operator=(const ScopedPluginEnv&) = delete;

  ~ScopedPluginEnv() {
    if (had_old_value_) {
      Utils::set_env(key_, old_value_, true);
    } else {
      Utils::unset_env(key_);
    }
  }

 private:
  std::string key_;
  std::string old_value_;
  bool had_old_value_{false};
};

}  // namespace

class MyTestInterface {
  VLINK_PLUGIN_REGISTER_BY_ID(MyTestInterface, "test.my_interface")

 public:
  virtual ~MyTestInterface() = default;

  virtual int compute(int x) = 0;
};

class AnotherInterface {
  VLINK_PLUGIN_REGISTER_BY_ID(AnotherInterface, "test.another_interface")

 public:
  virtual ~AnotherInterface() = default;

  virtual void run() = 0;
};

static int interface_destroyed = 0;
static int other_destroyed = 0;
static int implementation_destroyed = 0;
static void* expected_interface = nullptr;

class OffsetInterface {
  VLINK_PLUGIN_REGISTER(OffsetInterface)

 public:
  virtual int compute() const = 0;

 protected:
  virtual ~OffsetInterface() { ++interface_destroyed; }
};

struct OtherBase {
  virtual ~OtherBase() { ++other_destroyed; }
};

class OffsetImplementation final : public OtherBase, public virtual OffsetInterface {
  VLINK_PLUGIN_REGISTER(OffsetInterface)

 public:
  OffsetImplementation() { expected_interface = static_cast<OffsetInterface*>(this); }
  ~OffsetImplementation() override { ++implementation_destroyed; }
  int compute() const override { return 42; }
};

#undef VLINK_PLUGIN_CREATE_FUNC_NAME
#undef VLINK_PLUGIN_DESTROY_FUNC_NAME
#define VLINK_PLUGIN_CREATE_FUNC_NAME test_offset_plugin_create
#define VLINK_PLUGIN_DESTROY_FUNC_NAME test_offset_plugin_destroy
VLINK_PLUGIN_DECLARE(OffsetImplementation, 1, 0)
#undef VLINK_PLUGIN_CREATE_FUNC_NAME
#undef VLINK_PLUGIN_DESTROY_FUNC_NAME
#define VLINK_PLUGIN_CREATE_FUNC_NAME vlink_plugin_create
#define VLINK_PLUGIN_DESTROY_FUNC_NAME vlink_plugin_destroy

TEST_SUITE("base-Plugin") {
  TEST_CASE("plugin factory and destroy preserve a virtual interface at a nonzero offset") {
    interface_destroyed = 0;
    other_destroyed = 0;
    implementation_destroyed = 0;
    auto* handle = test_offset_plugin_create("offset", OffsetInterface::get_plugin_id().data(), 1, 0, Logger::kError);
    REQUIRE(handle != nullptr);
    CHECK_EQ(handle, expected_interface);

    if (handle == expected_interface) {
      CHECK_EQ(static_cast<OffsetInterface*>(handle)->compute(), 42);
    }

    CHECK(test_offset_plugin_destroy(handle));
    CHECK_EQ(interface_destroyed, 1);
    CHECK_EQ(other_destroyed, 1);
    CHECK_EQ(implementation_destroyed, 1);
  }

  TEST_CASE("set_log_level and get_log_level are consistent") {
    Plugin plugin;
    plugin.set_log_level(Logger::Level::kWarn);
    CHECK_EQ(plugin.get_log_level(), Logger::Level::kWarn);

    plugin.set_log_level(Logger::Level::kDebug);
    CHECK_EQ(plugin.get_log_level(), Logger::Level::kDebug);
  }

  TEST_CASE("clear on an empty plugin does not crash") {
    Plugin plugin;
    plugin.clear();
    CHECK_FALSE(plugin.has_loaded<MyTestInterface>("anything"));
  }

  TEST_CASE("default_search_path returns non-empty paths") {
    const auto paths = Plugin::default_search_path();
    CHECK_FALSE(paths.empty());

    for (const auto& path : paths) {
      CHECK_FALSE(path.empty());
    }
  }

  TEST_CASE("default_search_path prepends VLINK_PLUGIN_DIR entries in order") {
    const ScopedPluginTmpDir temp_dir("vlink-plugin-dir-tests");
    const auto& base_dir = temp_dir.path();
    const auto first_dir = base_dir / "first";
    const auto second_dir = base_dir / "second";
    const auto third_dir = base_dir / "third";
    const std::string first = first_dir.generic_string();
    const std::string second = second_dir.generic_string();
    const std::string third = third_dir.generic_string();
    std::filesystem::create_directories(first_dir);
    std::filesystem::create_directories(second_dir);
    std::filesystem::create_directories(third_dir);
    const ScopedPluginEnv env("VLINK_PLUGIN_DIR", " " + first + ", " + second + " " + third + " ");

    const auto app_dir = base_dir.generic_string();
    const auto paths = Plugin::default_search_path(app_dir);

    REQUIRE(paths.size() >= 9u);
    CHECK_EQ(paths[0], first);
    CHECK_EQ(paths[1], second);
    CHECK_EQ(paths[2], third);
    CHECK_EQ(paths[4], app_dir);
    CHECK_EQ(paths[5], app_dir + "/../lib64");
    CHECK_EQ(paths[6], app_dir + "/../lib");
    CHECK_EQ(paths[7], app_dir + "/lib64");
    CHECK_EQ(paths[8], app_dir + "/lib");
  }

  TEST_CASE("get_plugin_complex_id format is lib_name at plugin_id") {
    Plugin plugin;
    std::string id = plugin.get_plugin_complex_id<MyTestInterface>("my_lib");
    CHECK_EQ(id, "my_lib@test.my_interface");
  }

  TEST_CASE("different interface types produce different complex ids") {
    Plugin plugin;
    std::string id1 = plugin.get_plugin_complex_id<MyTestInterface>("lib");
    std::string id2 = plugin.get_plugin_complex_id<AnotherInterface>("lib");
    CHECK_NE(id1, id2);
  }

  TEST_CASE("has_loaded and unload reject an unknown library") {
    Plugin plugin;
    CHECK_FALSE(plugin.has_loaded<MyTestInterface>("nonexistent_lib"));
    CHECK_FALSE(plugin.unload<MyTestInterface>("nonexistent_lib"));
  }

  TEST_CASE("a failed load leaves the library unloaded") {
    Plugin plugin;
    const char* name = "__definitely_does_not_exist__";
    CHECK_EQ(plugin.load<MyTestInterface>(name, 1, 0), nullptr);
    CHECK_FALSE(plugin.has_loaded<MyTestInterface>(name));
  }

  TEST_CASE("load returns nullptr for empty library name") {
    Plugin plugin;
    auto result = plugin.load<MyTestInterface>("", 1, 0, "", {});
    CHECK_EQ(result, nullptr);
  }

  TEST_CASE("load scans explicit directory name before failing") {
    Plugin plugin;
    auto result =
        plugin.load<MyTestInterface>("__definitely_does_not_exist__", 1, 0, "plugins", {vlink::Utils::get_tmp_dir()});
    CHECK_EQ(result, nullptr);
  }

  TEST_CASE("load returns nullptr when the create symbol name is missing") {
    Plugin plugin;
    auto result = plugin.load<MyTestInterface>("__definitely_does_not_exist__", 1, 0, "", {vlink::Utils::get_tmp_dir()},
                                               nullptr, "missing_create");
    CHECK_EQ(result, nullptr);
  }

  TEST_CASE("load returns nullptr when an existing candidate is not a dynamic library") {
    const ScopedPluginTmpFile file(plugin_library_filename("not_a_library"), "not a shared library");

    Plugin plugin;
    auto result = plugin.load<MyTestInterface>("not_a_library", 1, 0, "", {file.directory_string()});
    CHECK_EQ(result, nullptr);
  }

  TEST_CASE("load returns nullptr when a real library lacks the requested create symbol") {
    const auto lib_dir = std::filesystem::path(Utils::get_app_dir()) / ".." / "lib";
    const auto vlink_lib = lib_dir / plugin_library_filename("vlink");

    if (!std::filesystem::exists(vlink_lib)) {
      return;
    }

    Plugin plugin;
    auto result = plugin.load<MyTestInterface>("vlink", 1, 0, "", {lib_dir.string()});
    CHECK_EQ(result, nullptr);
  }

#if defined(VLINK_SUPPORT_INTRA) && !defined(VLINK_LIBRARY_STATIC)
  TEST_CASE("load unload and destroy succeed for an installed transport plugin") {
    const auto search_paths = Plugin::default_search_path();

    Plugin plugin;
    plugin.set_log_level(Logger::Level::kWarn);

    std::string resolved_path;
    auto first = plugin.load<TransportPluginInterface>("vlink-intra", 1, 0, "", search_paths, &resolved_path);
    REQUIRE(first != nullptr);
    CHECK(std::filesystem::is_regular_file(resolved_path));
    CHECK_EQ(std::filesystem::path(resolved_path).filename().string(), plugin_library_filename("vlink-intra"));
    CHECK(plugin.has_loaded<TransportPluginInterface>("vlink-intra"));
    CHECK_EQ(first->get_transport_type(), TransportType::kIntra);

    auto duplicate = plugin.load<TransportPluginInterface>("vlink-intra", 1, 0, "", search_paths);
    CHECK_EQ(duplicate, nullptr);

    auto transport = first->create();
    REQUIRE(transport != nullptr);
    CHECK_EQ(transport->get_transport_type(), TransportType::kIntra);

    CHECK(plugin.unload<TransportPluginInterface>("vlink-intra"));
    CHECK_FALSE(plugin.has_loaded<TransportPluginInterface>("vlink-intra"));

    transport.reset();
    first.reset();
  }

  TEST_CASE("load returns nullptr when the plugin factory rejects the requested interface") {
    const auto search_paths = Plugin::default_search_path();

    Plugin plugin;
    auto wrong_interface = plugin.load<MyTestInterface>("vlink-intra", 1, 0, "", search_paths);
    CHECK_EQ(wrong_interface, nullptr);
    CHECK_FALSE(plugin.has_loaded<MyTestInterface>("vlink-intra"));
  }

  TEST_CASE("concurrent unload reports exactly one removal") {
    const auto search_paths = Plugin::default_search_path();

    Plugin plugin;
    plugin.set_log_level(Logger::Level::kOff);

    auto loaded = plugin.load<TransportPluginInterface>("vlink-intra", 1, 0, "", search_paths);
    REQUIRE(loaded != nullptr);

    std::atomic<int> success_count{0};
    auto unload = [&]() {
      if (plugin.unload<TransportPluginInterface>("vlink-intra")) {
        success_count.fetch_add(1, std::memory_order_relaxed);
      }
    };

    std::thread first(unload);
    std::thread second(unload);
    first.join();
    second.join();

    CHECK_EQ(success_count.load(std::memory_order_relaxed), 1);
  }
#endif

  TEST_CASE("process_plugin_internal checks the interface id and version compatibility") {
    const auto warn = static_cast<uint8_t>(Logger::Level::kWarn);
    const auto info = static_cast<uint8_t>(Logger::Level::kInfo);
    const char* id = "test.my_interface";

    CHECK(Plugin::process_plugin_internal("my_lib", id, 1, 0, id, 1, 0, warn));
    CHECK(Plugin::process_plugin_internal("my_lib", id, 1, 0, id, 1, 0, info));
    CHECK(Plugin::process_plugin_internal("", id, 1, 0, id, 1, 0, warn));
    CHECK(Plugin::process_plugin_internal("my_lib", id, 1, 2, id, 1, 1, warn));

    CHECK_FALSE(Plugin::process_plugin_internal("my_lib", id, 1, 0, "test.other_interface", 1, 0, warn));
    CHECK_FALSE(Plugin::process_plugin_internal("my_lib", id, 1, 0, "", 1, 0, warn));
    CHECK_FALSE(Plugin::process_plugin_internal("my_lib", id, 2, 0, id, 1, 0, warn));
    CHECK_FALSE(Plugin::process_plugin_internal("my_lib", id, 1, 0, id, 1, 1, warn));
  }

  TEST_CASE("VLINK_PLUGIN_REGISTER_BY_ID macro sets expected plugin id") {
    static constexpr std::string_view kId = MyTestInterface::get_plugin_id();
    CHECK_EQ(kId, "test.my_interface");
  }

  TEST_CASE("two interfaces registered by id have distinct plugin ids") {
    static constexpr std::string_view kId1 = MyTestInterface::get_plugin_id();
    static constexpr std::string_view kId2 = AnotherInterface::get_plugin_id();
    CHECK_NE(kId1, kId2);
  }
}

// NOLINTEND
