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

#include "./base/plugin.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#if defined(_WIN32) || defined(_WIN64)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#define VLINK_PLUGIN_UNDEFINE_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#define VLINK_PLUGIN_UNDEFINE_NOMINMAX
#endif
#include <windows.h>
#ifdef VLINK_PLUGIN_UNDEFINE_LEAN_AND_MEAN
#undef WIN32_LEAN_AND_MEAN
#undef VLINK_PLUGIN_UNDEFINE_LEAN_AND_MEAN
#endif
#ifdef VLINK_PLUGIN_UNDEFINE_NOMINMAX
#undef NOMINMAX
#undef VLINK_PLUGIN_UNDEFINE_NOMINMAX
#endif
#else
#include <dlfcn.h>
#endif

#include "./base/helpers.h"
#include "./base/logger.h"
#include "./base/utils.h"

namespace vlink {

[[maybe_unused]] static std::string get_current_dir() {
  try {
    return Helpers::path_to_string(std::filesystem::current_path());
  } catch (std::filesystem::filesystem_error&) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return ".";                                   // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
}

[[maybe_unused]] static bool check_regular_file(const std::string& path) {
  try {
#if defined(_WIN32) || defined(_WIN64)
    const auto wide = Helpers::string_to_wstring(path);

    if (!wide.empty() && std::filesystem::is_regular_file(std::filesystem::path(wide))) {
      return true;
    }
#endif
    return std::filesystem::is_regular_file(path);
  } catch (std::filesystem::filesystem_error&) {  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    return false;                                 // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
}

// DynamicLibrary
class DynamicLibrary final {
 public:
#if defined(_WIN32) && !defined(__MINGW32__)
  static constexpr const char* kFilenamePrefix = "";
#else
  static constexpr const char* kFilenamePrefix = "lib";
#endif
#if defined(_WIN32) || defined(_WIN64)
  static constexpr const char* kFilenameSuffix = ".dll";
  using NativeHandle = HINSTANCE;
  using NativeSymbol = FARPROC;
#elif defined(__APPLE__)
  static constexpr const char* kFilenameSuffix = ".dylib";
  using NativeHandle = void*;
  using NativeSymbol = void*;
#else
  static constexpr const char* kFilenameSuffix = ".so";
  using NativeHandle = void*;
  using NativeSymbol = void*;
#endif

  static_assert(std::is_pointer_v<NativeHandle>, "Expecting native handle to be a pointer.");
  static_assert(std::is_pointer_v<NativeSymbol>, "Expecting native symbol to be a pointer.");

  class Exception : public std::runtime_error {
    using std::runtime_error::runtime_error;
  };

  class LoadError : public Exception {
    using Exception::Exception;
  };

  class SymbolError : public Exception {
    using Exception::Exception;
  };

  explicit DynamicLibrary(const std::string& path) {
    handle_ = open_library(path.c_str());

    if VUNLIKELY (!handle_) {
      throw LoadError("Could not load library \"" + path + "\"\n" + get_error_description());
    }
  }

  ~DynamicLibrary() {
    if VLIKELY (handle_) {
      close_library(handle_);
    }
  }

  DynamicLibrary(DynamicLibrary&& other) noexcept : handle_(other.handle_) { other.handle_ = nullptr; }

  DynamicLibrary& operator=(DynamicLibrary&& other) noexcept {
    if VLIKELY (this != &other) {
      std::swap(handle_, other.handle_);
    }

    return *this;
  }

  template <typename SignatureT>
  SignatureT* get_function(const std::string& name) const {
    if VUNLIKELY (!handle_) {
      throw std::logic_error("The dynamic library handle is null. This object may have been moved from.");
    }

    auto* symbol = locate_symbol(handle_, name.c_str());

    if VUNLIKELY (!symbol) {
      throw SymbolError("Could not get symbol \"" + name + "\"\n" + get_error_description());
    }

#if defined(__GNUC__) && __GNUC__ >= 8
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-function-type"
#endif

    return reinterpret_cast<SignatureT*>(symbol);

#if defined(__GNUC__) && __GNUC__ >= 8
#pragma GCC diagnostic pop
#endif
  }

  NativeHandle native_handle() const noexcept { return handle_; }

 private:
  static NativeHandle open_library(const char* path) noexcept {
#if defined(_WIN32) || defined(_WIN64)
    if (path != nullptr) {
      const auto wide = Helpers::string_to_wstring(path);

      if (!wide.empty()) {
        auto wide_handle = ::LoadLibraryW(wide.c_str());

        if (wide_handle) {
          return wide_handle;
        }

        const auto wide_err = ::GetLastError();

        if (wide_err == ERROR_MOD_NOT_FOUND || wide_err == ERROR_FILE_NOT_FOUND || wide_err == ERROR_PATH_NOT_FOUND) {
          auto handle = ::LoadLibraryA(path);

          if (handle) {
            return handle;
          }

          ::SetLastError(wide_err);
        }

        return nullptr;
      }
    }

    return ::LoadLibraryA(path);
#else
    return ::dlopen(path, RTLD_NOW | RTLD_LOCAL);
#endif
  }

  static NativeSymbol locate_symbol(NativeHandle lib, const char* name) noexcept {
#if defined(_WIN32) || defined(_WIN64)
    return ::GetProcAddress(lib, name);
#else
    return ::dlsym(lib, name);
#endif
  }

  static void close_library(NativeHandle lib) noexcept {
#if defined(_WIN32) || defined(_WIN64)
    ::FreeLibrary(lib);
#else
    ::dlclose(lib);
#endif
  }

  static std::string get_error_description() noexcept {
#if defined(_WIN32) || defined(_WIN64)
    static constexpr size_t kBufferSize = 512;
    const auto error_code = ::GetLastError();

    if (!error_code) {
      return "No error reported by GetLastError";
    }

    char description[kBufferSize];

    const auto language = MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US);
    const DWORD length =
        ::FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM, nullptr, error_code, language, description, kBufferSize, nullptr);

    return (length == 0) ? "Unknown error (FormatMessage failed)" : description;
#else
    const auto* description = ::dlerror();

    return (description == nullptr) ? "No error reported by dlerror" : description;
#endif
  }

  NativeHandle handle_{nullptr};

  VLINK_DISALLOW_COPY_AND_ASSIGN(DynamicLibrary)
};

// PluginEntry
struct PluginEntry final {
  std::unique_ptr<DynamicLibrary> loader;
  std::string plugin_complex_id;
  Logger::Level log_level{Logger::kTrace};
};

// Plugin::Impl
struct Plugin::Impl final {
  std::atomic<Logger::Level> log_level{Logger::kTrace};
  std::shared_mutex mtx;
  std::unordered_map<std::string, std::shared_ptr<PluginEntry>> plugin_map;
};

// Plugin
Plugin::Plugin() : impl_(std::make_unique<Impl>()) {}

Plugin::~Plugin() = default;

void Plugin::set_log_level(Logger::Level level) { impl_->log_level.store(level, std::memory_order_release); }

Logger::Level Plugin::get_log_level() const { return impl_->log_level.load(std::memory_order_acquire); }

std::deque<std::string> Plugin::default_search_path(const std::string& local_app_dir) {
  std::deque<std::string> search_path;

  for (auto& dir : Helpers::split_any(Utils::get_env("VLINK_PLUGIN_DIR"))) {
    search_path.emplace_back(std::move(dir));
  }

  search_path.emplace_back(get_current_dir());
  const auto& app_dir = search_path.emplace_back(local_app_dir.empty() ? Utils::get_app_dir() : local_app_dir);
  search_path.emplace_back(app_dir + "/../lib64");
  search_path.emplace_back(app_dir + "/../lib");
  search_path.emplace_back(app_dir + "/lib64");
  search_path.emplace_back(app_dir + "/lib");
  search_path.emplace_back("/lib64");
  search_path.emplace_back("/lib");

  return search_path;
}

void Plugin::clear() {
  std::lock_guard lock(impl_->mtx);
  impl_->plugin_map.clear();
}

bool Plugin::process_plugin_internal(const std::string& lib_name, const std::string& local_plugin_id,
                                     uint16_t local_version_major, uint16_t local_version_minor,
                                     const std::string& target_plugin_id, uint16_t target_version_major,
                                     uint16_t target_version_minor, uint8_t log_level) {
  if (log_level <= Logger::kInfo) {
    VLOG_I("Plugin: ", lib_name, "@", local_plugin_id, "#", local_version_major, ".", local_version_minor, ".");
  }

  if VUNLIKELY (target_plugin_id.empty() || target_plugin_id != local_plugin_id) {
    if (log_level <= Logger::kError) {
      VLOG_E("Plugin: Plugin id mismatch: expected '", local_plugin_id, "', got '", target_plugin_id, "'.");
    }

    return false;
  }

  if VUNLIKELY (target_version_major != local_version_major || target_version_minor > local_version_minor) {
    if (log_level <= Logger::kError) {
      VLOG_E("Plugin: Version mismatch: local ", local_version_major, ".", local_version_minor, ", required ",
             target_version_major, ".", target_version_minor, ".");
    }

    return false;
  }

  return true;
}

Plugin::Handle Plugin::load_and_create(const std::string& plugin_id, const std::string& lib_name,
                                       uint16_t version_major, uint16_t version_minor, const std::string& dir_name,
                                       const std::deque<std::string>& search_paths, const std::string& function_name,
                                       std::shared_ptr<PluginEntry>& plugin_entry, std::string* resolved_path) {
  const auto log_level = impl_->log_level.load(std::memory_order_acquire);

  if VUNLIKELY (plugin_id.empty()) {
    if (log_level <= Logger::kError) {        // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      VLOG_E("Plugin: Plugin id is empty.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    return nullptr;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  if VUNLIKELY (lib_name.empty()) {
    if (log_level <= Logger::kError) {
      VLOG_E("Plugin: Lib name is empty.");
    }

    return nullptr;
  }

  std::string plugin_complex_id = lib_name + "@" + plugin_id;

  {
    std::unique_lock load_lock(impl_->mtx);

    if VUNLIKELY (impl_->plugin_map.count(plugin_complex_id) != 0U) {
      if (log_level <= Logger::kError) {
        VLOG_E("Plugin: Already loaded (", plugin_complex_id, ").");
      }

      return nullptr;
    }
  }

  std::string plugin_path;

  {
    bool has_filename_suffix = vlink::Helpers::has_endwith(lib_name, DynamicLibrary::kFilenameSuffix);
#if defined(_WIN32) || defined(_WIN64)
    const std::string_view filename_suffix = DynamicLibrary::kFilenameSuffix;

    if (!has_filename_suffix && lib_name.size() >= filename_suffix.size()) {
      has_filename_suffix =
          std::equal(filename_suffix.begin(), filename_suffix.end(), lib_name.end() - filename_suffix.size(),
                     [](unsigned char lhs, unsigned char rhs) { return std::tolower(lhs) == std::tolower(rhs); });
    }
#endif
    const bool has_path_separator = lib_name.find_first_of("/\\") != std::string::npos;
    const bool path_like = has_path_separator || has_filename_suffix;

    if (path_like) {
      if (check_regular_file(lib_name)) {
        plugin_path = has_path_separator ? lib_name : get_current_dir() + "/" + lib_name;
      }
    } else {
      std::string plugin_name = DynamicLibrary::kFilenamePrefix + lib_name + DynamicLibrary::kFilenameSuffix;
      std::string check_path;

      for (const auto& path : search_paths) {
        check_path = path;
        check_path += '/';

        if (!dir_name.empty()) {
          check_path += dir_name;
          check_path += '/';
        }

        check_path += plugin_name;

        if (check_regular_file(check_path)) {
          plugin_path = std::move(check_path);
          break;
        }
      }
    }
  }

  Handle handle = nullptr;

  if VUNLIKELY (plugin_path.empty()) {
    if (log_level <= Logger::kError) {
      VLOG_E("Plugin: Cannot find plugin (", plugin_complex_id, ").");
    }

    return handle;
  }

  if (log_level <= Logger::kTrace) {
    VLOG_T("Plugin: Loading plugin: ", plugin_path, ".");
  }

  try {
    auto entry = std::make_shared<PluginEntry>();
    entry->loader = std::make_unique<DynamicLibrary>(plugin_path);
    entry->plugin_complex_id = plugin_complex_id;
    entry->log_level = log_level;

    auto create_function =
        entry->loader->get_function<Handle(const char*, const char*, uint16_t, uint16_t, uint8_t)>(function_name);

    if VUNLIKELY (!create_function) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      if (log_level <= Logger::kError) {
        VLOG_E("Plugin: Cannot find symbol function to create (", plugin_complex_id, ").");
      }

      return handle;
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    }

    handle = create_function(lib_name.c_str(), plugin_id.c_str(), version_major, version_minor, log_level);

    if VUNLIKELY (!handle) {
      if (log_level <= Logger::kError) {
        VLOG_E("Plugin: Failed to create handle (", plugin_complex_id, ").");
      }

      return handle;
    }

    if (log_level <= Logger::kTrace) {
      VLOG_T("Plugin: Loaded successfully (", plugin_complex_id, ").");
    }

    bool inserted = false;

    {
      std::unique_lock load_lock(impl_->mtx);
      inserted = impl_->plugin_map.emplace(std::move(plugin_complex_id), entry).second;
    }

    if VUNLIKELY (!inserted) {
      destroy(std::move(entry), handle);  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      return nullptr;                     // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    plugin_entry = std::move(entry);

    if (resolved_path) {
      *resolved_path = std::move(plugin_path);
    }

    return handle;
  } catch (const DynamicLibrary::Exception& e) {
    if (log_level <= Logger::kError) {
      VLOG_E("Plugin: Failed to load plugin (", plugin_complex_id, "): ", e.what(), ".");
    }

    return handle;
  }
}

bool Plugin::unload(const std::string& plugin_complex_id) {
  const auto log_level = impl_->log_level.load(std::memory_order_acquire);

  if VUNLIKELY (plugin_complex_id.empty()) {
    if (log_level <= Logger::kError) {        // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      VLOG_E("Plugin: Plugin id is empty.");  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }

    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  bool erased = false;

  {
    std::lock_guard lock(impl_->mtx);
    erased = impl_->plugin_map.erase(plugin_complex_id) != 0U;
  }

  if VUNLIKELY (!erased) {
    if (log_level <= Logger::kError) {
      VLOG_E("Plugin: Not loaded (", plugin_complex_id, ").");
    }

    return false;
  }

  return true;
}

bool Plugin::has_loaded(const std::string& plugin_complex_id) {
  std::shared_lock lock(impl_->mtx);
  return impl_->plugin_map.count(plugin_complex_id) != 0;
}

bool Plugin::destroy(std::shared_ptr<PluginEntry> plugin_entry, Handle handle, const std::string& function_name) {
  if VUNLIKELY (!plugin_entry || !plugin_entry->loader || !handle) {
    return false;  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
  }

  try {
    auto destroy_function = plugin_entry->loader->get_function<bool(Handle)>(function_name);

    if VUNLIKELY (!destroy_function) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      if (plugin_entry->log_level <= Logger::kError) {
        VLOG_E("Plugin: Cannot find symbol function to destroy (", plugin_entry->plugin_complex_id, ").");
      }

      return false;
      // LCOV_EXCL_STOP GCOVR_EXCL_STOP
    }

    if VUNLIKELY (!destroy_function(handle)) {
      // LCOV_EXCL_START GCOVR_EXCL_START
      if (plugin_entry->log_level <= Logger::kError) {
        VLOG_E("Plugin: Failed to destroy handle (", plugin_entry->plugin_complex_id, ").");
      }

      return false;
    }
  } catch (const std::exception& e) {
    if (plugin_entry->log_level <= Logger::kError) {
      VLOG_E("Plugin: Failed to destroy handle (", plugin_entry->plugin_complex_id, "): ", e.what(), ".");
    }

    return false;
  } catch (...) {
    if (plugin_entry->log_level <= Logger::kError) {
      VLOG_E("Plugin: Failed to destroy handle (", plugin_entry->plugin_complex_id, "): non-std exception.");
    }

    return false;
  }
  // LCOV_EXCL_STOP GCOVR_EXCL_STOP

  return true;
}

}  // namespace vlink
