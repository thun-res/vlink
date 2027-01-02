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

/**
 * @file logger.h
 * @brief Singleton logger with stream / format / printf / RAII-stream entry points.
 *
 * @details
 * @c vlink::Logger is the central logging facility.  A single instance is constructed via
 * @c Logger::init and reused for the rest of the process; each call routes through a console
 * sink and an optional file sink whose minimum levels are independently configurable.
 *
 * @par Entry point cheat sheet
 *
 * | Style           | Macro family    | Backing API                   | Argument shape                  |
 * | --------------- | --------------- | ----------------------------- | ------------------------------- |
 * | Stream          | @c VLOG_x       | @c FastStream operator<<      | @c VLOG_I("x=", x, " y=", y)    |
 * | Placeholder     | @c MLOG_x       | @c vlink::format::format_to_n | @c MLOG_W("x={} y={}", x, y)    |
 * | printf          | @c CLOG_x       | @c std::snprintf              | @c CLOG_E("errno=%d", err)      |
 * | RAII stream     | @c SLOG_x       | @c WrapperStream              | @c SLOG_D @c << "a=" @c << a    |
 *
 * @par Severity ladder
 *
 * | Value | Name      | Use case                                  |
 * | ----- | --------- | ----------------------------------------- |
 * | 0     | @c kTrace | Verbose internals                         |
 * | 1     | @c kDebug | Developer diagnostics                     |
 * | 2     | @c kInfo  | Normal operational messages               |
 * | 3     | @c kWarn  | Unusual but recoverable conditions        |
 * | 4     | @c kError | Errors that may affect operation          |
 * | 5     | @c kFatal | Unrecoverable; throws @c RuntimeError     |
 * | 6     | @c kOff   | Disables the corresponding sink           |
 *
 * @par ASCII priority diagram
 *
 * @verbatim
 *    higher severity  ->  kFatal  (throws)
 *                         kError
 *                         kWarn   <- kDetailLevel (default): adds {file:line}
 *                         kInfo
 *                         kDebug
 *                         kTrace
 *    lower severity   ->  kOff    (sink disabled)
 * @endverbatim
 *
 * @par Compile-time gating
 *  - @c VLINK_LOG_LEVEL @c =N strips levels below @c N at compile time (zero overhead).
 *  - @c VLINK_LOG_DETAIL_LEVEL @c =N changes the level at which file/line is appended.
 *  - @c VLINK_LOG_DISABLE_SHORT removes the @c VLOG_* / @c MLOG_* / @c CLOG_* / @c SLOG_* aliases.
 *
 * @par Runtime gating
 * The four macro families test the active sink levels before evaluating their message arguments.
 * Use @c VLINK_LOG_IF_x only when expensive preparation happens outside the macro arguments.
 *
 * @par Periodic call-site limiting
 * @c VLOG_x_EVERY_MS(interval_ms, ...) emits immediately, then at most once per interval at that
 * macro call site.  The state is shared by concurrent callers, and suppressed log arguments are
 * not evaluated.  A non-positive interval bypasses limiting without updating the saved timestamp.
 * Function-template specializations keep separate state.  Fatal logs intentionally have no
 * periodic variant.
 *
 * @par Formatting cheat sheet
 *
 * | Need                              | Snippet                                                |
 * | --------------------------------- | ------------------------------------------------------ |
 * | Hex with 4 digits                 | @c VLOG_I(VLINK_LOG_HEX(4), value)                     |
 * | Inline hex inside @c SLOG_*       | @c SLOG_I @c << VLINK_LOG_HEXSS(4) @c << value         |
 * | Gate around expensive log args    | @c if @c (VLINK_LOG_IF_D) @c { ... @c }                |
 *
 * @par Example
 * @code
 *   vlink::Logger::init("my_app", "/var/log/my_app");
 *   vlink::Logger::set_console_level(vlink::Logger::kInfo);
 *
 *   VLOG_I("node started, id=", node_id);
 *   MLOG_W("temperature is {} C", temp);
 *   CLOG_E("errno=%d", errno);
 *   SLOG_D << "values: " << a << " " << b;
 * @endcode
 *
 * @note @c kFatal messages call @c Logger::flush and then throw @c Exception::RuntimeError so
 *       the application can perform a controlled shutdown.  Build-time backends include
 *       @c LoggerBackend, Android logcat, QNX slog2 and kmsg.
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "./exception.h"
#include "./fast_stream.h"
#include "./format.h"
#include "./functional.h"
#include "./macros.h"
#include "./traits.h"

namespace vlink {

#if (defined(__GNUC__) || defined(__clang__)) && defined(__OPTIMIZE__)
#define VLINK_LOGGER_ALWAYS_INLINE __attribute__((always_inline)) inline
#else
#define VLINK_LOGGER_ALWAYS_INLINE inline
#endif

#if defined(__GNUC__) || defined(__clang__)
#define VLINK_LOGGER_NOINLINE __attribute__((noinline))
#define VLINK_LOGGER_UNREACHABLE() __builtin_unreachable()
#if defined(__MINGW32__) && !defined(__clang__) && defined(__MINGW_PRINTF_FORMAT)
#define VLINK_LOGGER_PRINTF_FMT(fmt_idx, arg_idx) __attribute__((format(__MINGW_PRINTF_FORMAT, fmt_idx, arg_idx)))
#else
#define VLINK_LOGGER_PRINTF_FMT(fmt_idx, arg_idx) __attribute__((format(printf, fmt_idx, arg_idx)))
#endif
#elif defined(_MSC_VER)
#define VLINK_LOGGER_NOINLINE __declspec(noinline)
#define VLINK_LOGGER_UNREACHABLE() __assume(0)
#define VLINK_LOGGER_PRINTF_FMT(fmt_idx, arg_idx)
#else
#define VLINK_LOGGER_NOINLINE
#define VLINK_LOGGER_UNREACHABLE() static_cast<void>(0)
#define VLINK_LOGGER_PRINTF_FMT(fmt_idx, arg_idx)
#endif

/**
 * @class Logger
 * @brief Global singleton logger with four formatting styles and independently configurable sinks.
 *
 * @details
 * Configure exactly once via @c Logger::init before the first @c get or logging call.  Calls after
 * singleton construction do not rebuild the active backend and must not be used for reconfiguration.
 * Console and file output are independently enabled by their level thresholds; an empty
 * @c log_path selects the configured or temporary default directory.  Logging entry points are
 * macros that wrap the public @c print_* templates and forward a compile-time @c Level so the
 * bodies disappear when the level is below @c kMinimumLevel.
 */
class VLINK_EXPORT Logger final {
 public:
  /**
   * @brief Internal output style tag used by the @c print_* family.
   *
   * @details
   * Callers normally interact with styles via macros; the enum is exposed for completeness.
   */
  enum Style : uint8_t {
    kStreamStyle = 0,  ///< Stream composition via @c FastStream operator<<.
    kFormatStyle = 1,  ///< Brace placeholders via @c vlink::format.
    kCStyle = 2,       ///< printf-style formatting via @c std::snprintf.
  };

  /**
   * @brief Message severity level.
   *
   * @details
   * Lower numerical values are less severe.  @c kOff is a sentinel that disables a sink.
   */
  enum Level : uint8_t {
    kTrace = 0,  ///< Verbose tracing.
    kDebug = 1,  ///< Developer diagnostics.
    kInfo = 2,   ///< Normal operational message.
    kWarn = 3,   ///< Recoverable but unusual condition.
    kError = 4,  ///< Recoverable error.
    kFatal = 5,  ///< Unrecoverable; throws @c Exception::RuntimeError.
    kOff = 6,    ///< Disable sink.
  };

  /**
   * @brief Compile-time minimum severity level; messages below this are stripped.
   *
   * @details
   * Override by defining @c VLINK_LOG_LEVEL before including this header.  Defaults to
   * @c kTrace so every level is emitted by default.
   */
#ifdef VLINK_LOG_LEVEL
  static constexpr uint8_t kMinimumLevel = VLINK_LOG_LEVEL;
#else
  static constexpr uint8_t kMinimumLevel = kTrace;
#endif

  /**
   * @brief Severity threshold at and above which @c {file:line} is prepended to messages.
   *
   * @details
   * Override by defining @c VLINK_LOG_DETAIL_LEVEL before including this header.  Defaults to
   * @c kWarn.
   */
#ifdef VLINK_LOG_DETAIL_LEVEL
  static constexpr uint8_t kDetailLevel = VLINK_LOG_DETAIL_LEVEL;
#else
  static constexpr uint8_t kDetailLevel = kWarn;
#endif

  /**
   * @brief Size of each C-style format buffer in bytes.
   *
   * @details
   * Messages longer than @c kLocalBufferSize @c - @c 1 characters are silently truncated.
   */
  static constexpr int kLocalBufferSize = 4096;

  /**
   * @brief Signature for custom console / file sink callbacks.
   *
   * @details
   * Invoked synchronously from the logging thread, or the backend worker during backtrace replay.
   * The view is valid only for the call.  Handlers must support concurrent invocation.  A handler
   * may replace or unregister itself; such a registration takes effect once that handler returns,
   * while registrations from other threads wait for handlers in progress and release the
   * previous handler afterwards.  Exceptions are reported to standard error and do not escape
   * the logging boundary.  Nested ordinary logging on the same thread is suppressed before
   * arguments are evaluated; Fatal still throws.
   */
  using Callback = MoveFunction<void(Level, std::string_view)>;

  /**
   * @brief Carries the source file name and line number for the detail prefix.
   *
   * @details
   * Built automatically by @c VLINK_LOG_GET_DETAIL when the message level reaches
   * @c kDetailLevel.
   */
  using DetailInfo = std::pair<std::string_view, int>;

  /**
   * @brief Sentinel type indicating no detail prefix is attached.
   *
   * @details
   * Used to avoid capturing @c __FILE__ / @c __LINE__ for messages below @c kDetailLevel.
   */
  struct NoDetail final {};

  /**
   * @brief Initialises the logger singleton.
   *
   * @details
   * Must be invoked before @c get or any logging macro.  Only values supplied before the file
   * channel is initialised configure the backend; later calls do not rebuild active sinks.  File
   * output is controlled by the file level.  An empty @p log_path selects @c VLINK_LOG_DIR or a temporary
   * default directory followed by @c app_name; @c VLINK_LOG_PID_ENABLE=1 appends the PID so concurrent
   * instances of one application never share a rotating file set.  An explicit directory must be
   * owned by one live process.
   *
   * @param app_name  Application name embedded in log output.  Default: empty (detect automatically).
   * @param log_path  Base directory for generated log files when @p app_name is non-empty.
   *                  Default: empty (select automatically).
   */
  static void init(const std::string& app_name = "", const std::string& log_path = "") noexcept;

  /**
   * @brief Returns the global logger instance.
   *
   * @return Reference to the singleton.
   */
  static Logger& get() noexcept;

  /**
   * @brief Flushes stdout, stderr and the active built-in file backend or plugin.
   *
   * @details
   * Useful before abnormal termination.  Invoked automatically before a @c kFatal message
   * throws.  Custom handlers manage their own buffering and flushing.
   *
   * @warning Call during application runtime, before static object destruction begins.
   */
  static void flush() noexcept;

  /**
   * @brief Installs a custom console sink callback replacing the built-in console writer.
   *
   * @param callback  Handler called with @c (level, @c message_view) for each record.
   */
  static void register_console_handler(Callback&& callback) noexcept;

  /**
   * @brief Installs a custom file sink callback replacing the built-in file writer.
   *
   * @param callback  Handler called with @c (level, @c message_view) for each record.
   */
  static void register_file_handler(Callback&& callback) noexcept;

  /**
   * @brief Sets the minimum severity for the console sink; pass @c kOff to mute it.
   *
   * @param level  Minimum output level.
   */
  static void set_console_level(Level level) noexcept;

  /**
   * @brief Sets the minimum severity for the file sink; pass @c kOff to mute it.
   *
   * @param level  Minimum output level.
   */
  static void set_file_level(Level level) noexcept;

  /**
   * @brief Enables or disables the extended prefix on the console sink.
   *
   * @details
   * The extended prefix contains the timestamp, thread ID and severity.  ANSI level colours are
   * independent of this setting.
   *
   * @param enable  @c true to prepend the extended fields, @c false to omit them.
   */
  static void set_console_fmt_enable(bool enable) noexcept;

  /**
   * @brief Returns the current console sink severity threshold.
   *
   * @return Current level.
   */
  [[nodiscard]] static Level get_console_level() noexcept;

  /**
   * @brief Returns the current file sink severity threshold.
   *
   * @return Current level.
   */
  [[nodiscard]] static Level get_file_level() noexcept;

  /**
   * @brief Returns whether the extended console prefix is enabled.
   *
   * @return @c true when timestamp, thread ID and severity fields are prepended.
   */
  [[nodiscard]] static bool get_console_fmt_enable() noexcept;

  /**
   * @brief Sets @c std::ios_base format flags applied to stream-style records.
   *
   * @param flags  Stream format flags.
   */
  static void set_stream_flag(std::ios_base::fmtflags flags) noexcept;

  /**
   * @brief Sets the floating-point precision for stream-style records.
   *
   * @param precision  Precision passed to @c std::setprecision.
   */
  static void set_stream_precision(int precision) noexcept;

  /**
   * @brief Sets the minimum field width for stream-style records.
   *
   * @param width  Field width passed to @c std::setw.
   */
  static void set_stream_width(int width) noexcept;

  /**
   * @brief Returns the stream format flags currently applied to stream-style records.
   *
   * @return Format flags.
   */
  [[nodiscard]] static std::ios_base::fmtflags get_stream_flag() noexcept;

  /**
   * @brief Returns the floating-point precision used for stream-style records.
   *
   * @return Precision value.
   */
  [[nodiscard]] static int get_stream_precision() noexcept;

  /**
   * @brief Returns the field width used for stream-style records.
   *
   * @return Width value.
   */
  [[nodiscard]] static int get_stream_width() noexcept;

  /**
   * @brief Enables a file-backend ring buffer of the most recent @p size eligible records.
   *
   * @details
   * Console output keeps its threshold and handler.  The file backend keeps every record in the
   * ring and additionally writes Warn or higher immediately.  Calling again resets the ring to
   * the supplied capacity.
   *
   * @param size  Capacity of the backtrace ring buffer.
   *
   * @warning Call during application runtime, before static object destruction begins.
   */
  static void enable_backtrace(size_t size) noexcept;

  /**
   * @brief Disables backtrace capture and discards the ring buffer.
   *
   * @warning Call during application runtime, before static object destruction begins.
   */
  static void disable_backtrace() noexcept;

  /**
   * @brief Dumps a snapshot to the built-in file backend and configured console sink.
   *
   * @details
   * Console replay obeys its current threshold and handler, including Off.  Retained records
   * remain available for console replay after a permanent file error.
   *
   * @warning Call during application runtime, before static object destruction begins.
   */
  static void dump_backtrace() noexcept;

  /**
   * @brief Reports whether the logger backend is being initialised.
   *
   * @return @c true while backend initialisation is in progress.
   */
  [[nodiscard]] static bool is_busy() noexcept;

  /**
   * @brief Reports whether a record at @p level would currently be emitted.
   *
   * @details
   * Ordinary logging macros already use this gate before evaluating their arguments.  Call it
   * directly only to guard preparation performed outside a macro call.
   *
   * @param level  Severity level under test.
   * @return @c true when the logger is active and the level passes a sink threshold, or when
   *         @p level is @c kFatal.
   */
  [[nodiscard]] static bool is_writable(Level level) noexcept;

  /**
   * @brief Attempts to acquire the current period for one limited log call site.
   *
   * @param level             Severity from @c kTrace through @c kError; other values are rejected.
   * @param interval_ms       Minimum interval in milliseconds; non-positive values disable limiting.
   * @param last_log_time_ns  Per-call-site monotonic timestamp, initially @c 0.
   * @return @c true when the level is writable and the current period is acquired.
   */
  [[nodiscard]] static bool try_acquire_periodic_log(Level level, int64_t interval_ms,
                                                     std::atomic<uint64_t>& last_log_time_ns) noexcept;

  /**
   * @brief Strips a path down to its final filename component at compile time.
   *
   * @param path  Source path, typically @c __FILE__.
   * @return View covering the filename portion.
   */
  [[nodiscard]] static constexpr std::string_view extract_filename(std::string_view path) noexcept;

  /**
   * @brief Stream-style entry point (used by @c VLOG_* / @c print).
   *
   * @details
   * Returns immediately when @c should_log<LevelT>() is @c false.  Otherwise streams @p args
   * into a thread-local @c FastStream and hands the resulting view to the sinks.
   *
   * @tparam LevelT   Compile-time severity.
   * @tparam DetailT  Either @c DetailInfo or @c NoDetail.
   * @tparam ArgsT    Stream argument types.
   * @param detail    Source location info or @c NoDetail{}.
   * @param args      Values to stream.
   */
  template <Level LevelT, bool CheckLevelT = true, typename DetailT, typename... ArgsT>
  static void print_stream_style(DetailT&& detail, ArgsT&&... args);

  /**
   * @brief Placeholder-style entry point (used by @c MLOG_*).
   *
   * @tparam LevelT   Compile-time severity.
   * @tparam DetailT  Either @c DetailInfo or @c NoDetail.
   * @tparam ArgsT    Format argument types.
   * @param detail    Source location info or @c NoDetail{}.
   * @param format    Format string with @c {} placeholders.
   * @param args      Format arguments.
   */
  template <Level LevelT, bool CheckLevelT = true, typename DetailT, typename... ArgsT>
  static void print_format_style(DetailT&& detail, format::format_string<ArgsT...> format, ArgsT&&... args);

  /**
   * @brief printf-style entry point (used by @c CLOG_*).
   *
   * @tparam LevelT   Compile-time severity.
   * @tparam DetailT  Either @c DetailInfo or @c NoDetail.
   * @tparam FormatT  Format string type, typically @c const @c char*.
   * @tparam ArgsT    printf argument types.
   * @param detail    Source location info or @c NoDetail{}.
   * @param format    printf-style format string.
   * @param args      printf arguments.
   */
  template <Logger::Level LevelT, bool CheckLevelT = true, typename DetailT, typename FormatT, typename... ArgsT>
  static void print_c_style(DetailT&& detail, FormatT&& format, ArgsT&&... args);

  /**
   * @brief Convenience stream-style entry point without source location.
   *
   * @tparam LevelT  Compile-time severity.
   * @tparam ArgsT   Stream argument types.
   * @param args  Values to stream.
   */
  template <Level LevelT, typename... ArgsT>
  static void print(ArgsT&&... args);

 private:
  template <typename T, bool IsFuncT = std::is_function_v<T>>
  struct LogConstRef final {
    using Type = const T&;
  };

  template <typename T>
  struct LogConstRef<T, true> final {
    using Type = T&;
  };

  template <typename T, bool AsConstRefT = false>
  struct LogArgTrait final {
    using Bare = Traits::RemoveCvref<T>;
    using Decayed = std::decay_t<T>;
    using Fallback =
        std::conditional_t<AsConstRefT, typename LogConstRef<Bare>::Type,
                           std::conditional_t<std::is_same_v<Decayed, std::string>, const std::string&, T&&>>;
    using Type = std::conditional_t<
        std::is_same_v<Decayed, char*> || std::is_same_v<Decayed, const char*>, const char*,
        std::conditional_t<std::is_arithmetic_v<Decayed> || std::is_enum_v<Decayed> ||
                               (!std::is_array_v<Bare> && std::is_pointer_v<Decayed>) ||
                               std::is_same_v<Decayed, std::nullptr_t> || std::is_same_v<Decayed, std::string_view>,
                           Decayed, Fallback>>;
  };

  struct StreamGuard final {
    explicit StreamGuard(FastStream* stream = nullptr) noexcept : ptr(stream) {}

    StreamGuard(StreamGuard&& other) noexcept : ptr(std::exchange(other.ptr, nullptr)) {}

    ~StreamGuard() noexcept {
      if (ptr) {
        release_local_stream(ptr);
      }
    }

    FastStream* ptr{nullptr};

    VLINK_DISALLOW_COPY_AND_ASSIGN(StreamGuard)
  };

 public:
  /**
   * @struct WrapperStream
   * @brief RAII helper backing @c SLOG_*; collects tokens and flushes on destruction.
   *
   * @details
   * When @c kIsEnabled is @c false at the chosen level the type and its methods compile to
   * nothing, so disabled-level call sites have zero runtime overhead.
   *
   * @tparam LevelT  Compile-time severity level.
   */
  template <Logger::Level LevelT>
  struct WrapperStream final {
    static constexpr bool kIsEnabled = (LevelT >= kMinimumLevel && LevelT < Logger::kOff);

    VLINK_LOGGER_ALWAYS_INLINE explicit WrapperStream(Logger::NoDetail) noexcept {
      if constexpr (kIsEnabled) {
        if VLIKELY (should_log<LevelT>()) {
          stream_.ptr = acquire_stream(nullptr, 0U, 0);
        }
      }
    }

    VLINK_LOGGER_ALWAYS_INLINE explicit WrapperStream([[maybe_unused]] DetailInfo&& detail) noexcept {
      if constexpr (kIsEnabled) {
        if VLIKELY (should_log<LevelT>()) {
          stream_.ptr =
              acquire_stream(detail.first.data() ? detail.first.data() : "", detail.first.size(), detail.second);
        }
      }
    }

    WrapperStream(WrapperStream&& other) noexcept = default;

    WrapperStream& operator=(WrapperStream&&) = delete;

    ~WrapperStream() noexcept(LevelT != Level::kFatal) {
      if constexpr (kIsEnabled) {
        if VLIKELY (stream_.ptr) {
          if constexpr (LevelT == Level::kFatal) {
            finalize_fatal(stream_.ptr->take_view());
          } else {
            write(LevelT, stream_.ptr->take_view());
          }
        }
      }
    }

    template <typename T>
    WrapperStream& operator<<([[maybe_unused]] T&& t) noexcept {
      if constexpr (kIsEnabled) {
        if VLIKELY (stream_.ptr) {
          stream_.ptr->push(std::forward<T>(t));
        }
      }

      return *this;
    }

    /**
     * @brief Reports whether this stream accepted the record.
     *
     * @return @c true when the runtime level gate passed.
     */
    explicit operator bool() const noexcept { return stream_.ptr != nullptr; }

   private:
    VLINK_DISALLOW_COPY_AND_ASSIGN(WrapperStream)

    StreamGuard stream_;
  };

 private:
  Logger() noexcept;

  ~Logger() noexcept;

  template <Level LevelT>
  static bool should_log() noexcept;

  static bool can_log(Level level) noexcept;

  static void write(Level level, std::string_view log) noexcept;

  VLINK_LOGGER_NOINLINE static void finalize_log(Level level, std::string_view log_view);

  [[noreturn]] VLINK_LOGGER_NOINLINE static void finalize_fatal(std::string_view log_view);

  VLINK_LOGGER_NOINLINE static void log_stream_text(Level level, const char* file, size_t file_len, int line,
                                                    const char* text, size_t text_len) noexcept;

  [[noreturn]] VLINK_LOGGER_NOINLINE static void log_stream_text_fatal(const char* file, size_t file_len, int line,
                                                                       const char* text, size_t text_len);

  template <typename... ArgsT>
  VLINK_LOGGER_NOINLINE static void log_stream_args(Level level, const char* file, size_t file_len, int line,
                                                    ArgsT... args);

  template <typename... ArgsT>
  VLINK_LOGGER_NOINLINE static void log_format_args(Level level, const char* file, size_t file_len, int line,
                                                    std::string_view format, ArgsT... args);

  VLINK_LOGGER_NOINLINE static void log_formatted_buffer(Level level, const char* file, size_t file_len, int line,
                                                         const char* msg, int len);

  // NOLINTNEXTLINE(modernize-avoid-variadic-functions)
  VLINK_LOGGER_NOINLINE VLINK_LOGGER_PRINTF_FMT(5, 6) static void log_c_args(Level level, const char* file,
                                                                             size_t file_len, int line,
                                                                             const char* format, ...) noexcept;

  // NOLINTNEXTLINE(modernize-avoid-variadic-functions)
  [[noreturn]] VLINK_LOGGER_NOINLINE VLINK_LOGGER_PRINTF_FMT(4,
                                                             5) static void log_c_args_fatal(const char* file,
                                                                                             size_t file_len, int line,
                                                                                             const char* format, ...);

  VLINK_LOGGER_NOINLINE static FastStream* acquire_stream(const char* file, size_t file_len, int line) noexcept;

  static void release_local_stream(FastStream* stream) noexcept;

  void initialize_file_channel() noexcept;

  void initialize_plugin() noexcept;

  static void write_to_console(Level level, std::string_view log, bool formatted = false) noexcept;

  static void write_to_console_line(Level level, std::string_view log) noexcept;

  void write_to_file(Level level, std::string_view log) noexcept;

  struct Impl;
  std::unique_ptr<Impl> impl_;

  template <Logger::Level LevelT>
  friend struct WrapperStream;

  VLINK_SINGLETON_CHECK(Logger)

  VLINK_DISALLOW_COPY_AND_ASSIGN(Logger)
};

////////////////////////////////////////////////////////////////
/// Details
////////////////////////////////////////////////////////////////

inline constexpr std::string_view Logger::extract_filename(std::string_view path) noexcept {
  auto pos = path.find_last_of("/\\");
  return (pos == std::string_view::npos) ? path : path.substr(pos + 1);
}

template <Logger::Level LevelT, bool CheckLevelT, typename DetailT, typename... ArgsT>
VLINK_LOGGER_ALWAYS_INLINE void Logger::print_stream_style([[maybe_unused]] DetailT&& detail,
                                                           [[maybe_unused]] ArgsT&&... args) {
  if constexpr (LevelT < Logger::kMinimumLevel || LevelT >= Logger::kOff) {
    return;
  } else {
    if constexpr (CheckLevelT) {
      if VUNLIKELY (!should_log<LevelT>()) {
        return;
      }
    }

    const char* file = nullptr;
    size_t file_len = 0U;
    int line = 0;

    if constexpr (std::is_same_v<std::decay_t<DetailT>, DetailInfo>) {
      file = detail.first.data() ? detail.first.data() : "";
      file_len = detail.first.size();
      line = detail.second;
    }

    if constexpr (sizeof...(ArgsT) == 0) {
      if constexpr (LevelT == Level::kFatal) {
        log_stream_text_fatal(file, file_len, line, nullptr, 0U);
      } else {
        log_stream_text(LevelT, file, file_len, line, nullptr, 0U);
      }
    } else if constexpr (sizeof...(ArgsT) == 1 && ((std::is_same_v<std::decay_t<ArgsT>, char*> ||
                                                    std::is_same_v<std::decay_t<ArgsT>, const char*> ||
                                                    std::is_same_v<std::decay_t<ArgsT>, std::string>) &&
                                                   ...)) {
      auto&& arg = (args, ...);
      using BareT = Traits::RemoveCvref<decltype(arg)>;
      const char* text = nullptr;
      size_t text_len = 0U;

      if constexpr (std::is_same_v<BareT, std::string>) {
        text = arg.c_str();
        text_len = arg.size();
      } else if constexpr (std::is_array_v<BareT>) {
        text = arg;
        text_len = std::char_traits<char>::length(arg);
      } else {
        text = arg;
        text_len = text ? std::char_traits<char>::length(text) : 0U;
      }

      if constexpr (LevelT == Level::kFatal) {
        log_stream_text_fatal(file, file_len, line, text, text_len);
      } else {
        log_stream_text(LevelT, file, file_len, line, text, text_len);
      }
    } else {
      log_stream_args<typename LogArgTrait<ArgsT>::Type...>(LevelT, file, file_len, line, std::forward<ArgsT>(args)...);

      if constexpr (LevelT == Level::kFatal) {
        VLINK_LOGGER_UNREACHABLE();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
      }
    }
  }
}

template <Logger::Level LevelT, bool CheckLevelT, typename DetailT, typename... ArgsT>
VLINK_LOGGER_ALWAYS_INLINE void Logger::print_format_style([[maybe_unused]] DetailT&& detail,
                                                           [[maybe_unused]] format::format_string<ArgsT...> format,
                                                           [[maybe_unused]] ArgsT&&... args) {
  if constexpr (LevelT < Logger::kMinimumLevel || LevelT >= Logger::kOff) {
    return;
  } else {
    if constexpr (CheckLevelT) {
      if VUNLIKELY (!should_log<LevelT>()) {
        return;
      }
    }

    const char* file = nullptr;
    size_t file_len = 0U;
    int line = 0;

    if constexpr (std::is_same_v<std::decay_t<DetailT>, DetailInfo>) {
      file = detail.first.data() ? detail.first.data() : "";
      file_len = detail.first.size();
      line = detail.second;
    }

    log_format_args<typename LogArgTrait<ArgsT, true>::Type...>(LevelT, file, file_len, line, format.get(),
                                                                std::forward<ArgsT>(args)...);

    if constexpr (LevelT == Level::kFatal) {
      VLINK_LOGGER_UNREACHABLE();  // LCOV_EXCL_LINE GCOVR_EXCL_LINE
    }
  }
}

template <Logger::Level LevelT, bool CheckLevelT, typename DetailT, typename FormatT, typename... ArgsT>
VLINK_LOGGER_ALWAYS_INLINE void Logger::print_c_style([[maybe_unused]] DetailT&& detail,
                                                      [[maybe_unused]] FormatT&& format,
                                                      [[maybe_unused]] ArgsT&&... args) {
  if constexpr (LevelT < Logger::kMinimumLevel || LevelT >= Logger::kOff) {
    return;
  } else {
    if constexpr (CheckLevelT) {
      if VUNLIKELY (!should_log<LevelT>()) {
        return;
      }
    }

    if constexpr (sizeof...(ArgsT) == 0) {
      print_stream_style<LevelT, false>(std::forward<DetailT>(detail), std::forward<FormatT>(format));
    } else {
      const char* file = nullptr;
      size_t file_len = 0U;
      int line = 0;

      if constexpr (std::is_same_v<std::decay_t<DetailT>, DetailInfo>) {
        file = detail.first.data() ? detail.first.data() : "";
        file_len = detail.first.size();
        line = detail.second;
      }

      if constexpr (LevelT == Level::kFatal) {
        log_c_args_fatal(file, file_len, line, format, args...);
      } else {
        log_c_args(LevelT, file, file_len, line, format, args...);
      }
    }
  }
}

template <Logger::Level LevelT, typename... ArgsT>
inline void Logger::print([[maybe_unused]] ArgsT&&... args) {
  print_stream_style<LevelT>(NoDetail{}, std::forward<ArgsT>(args)...);
}

template <Logger::Level LevelT>
inline bool Logger::should_log() noexcept {
  if constexpr (LevelT < Logger::kMinimumLevel || LevelT >= Logger::kOff) {
    return false;
  } else if constexpr (LevelT == Logger::kFatal) {
    return true;
  } else {
    return Logger::can_log(LevelT);
  }
}

template <typename... ArgsT>
void Logger::log_stream_args(Level level, const char* file, size_t file_len, int line, ArgsT... args) {
  StreamGuard guard(acquire_stream(file, file_len, line));
  (guard.ptr->push(args), ...);
  finalize_log(level, guard.ptr->take_view());
}

template <typename... ArgsT>
void Logger::log_format_args(Level level, const char* file, size_t file_len, int line, std::string_view format,
                             ArgsT... args) {
  char local_buffer[kLocalBufferSize];
  auto result = format::format_to_n(local_buffer, kLocalBufferSize - 1,
                                    format::format_string<Traits::RemoveCvref<ArgsT>...>(format), args...);
  auto written = static_cast<int>(result.out - local_buffer);

  local_buffer[written] = '\0';

  log_formatted_buffer(level, file, file_len, line, local_buffer, written);
}

#undef VLINK_LOGGER_ALWAYS_INLINE
#undef VLINK_LOGGER_NOINLINE
#undef VLINK_LOGGER_UNREACHABLE
#undef VLINK_LOGGER_PRINTF_FMT

}  // namespace vlink

using VLinkLogger = vlink::Logger;

////////////////////////////////////////////////////////////////
/// Macro Definitions
////////////////////////////////////////////////////////////////

#define VLINK_LOG_GET_DETAIL(level)                                           \
  ([]() noexcept {                                                            \
    if constexpr ((level) >= VLinkLogger::kDetailLevel) {                     \
      constexpr auto kVlinkLogFile = VLinkLogger::extract_filename(__FILE__); \
      return VLinkLogger::DetailInfo{kVlinkLogFile, __LINE__};                \
    } else {                                                                  \
      return VLinkLogger::NoDetail{};                                         \
    }                                                                         \
  })()

#define VLINK_LOG_HEX(offset) std::hex, std::uppercase, std::setw(offset), std::setfill('0')

#define VLINK_LOG_HEXSS(offset) std::hex << std::uppercase << std::setw(offset) << std::setfill('0')

#define VLINK_LOG_IF_T VLinkLogger::is_writable(VLinkLogger::kTrace)

#define VLINK_LOG_IF_D VLinkLogger::is_writable(VLinkLogger::kDebug)

#define VLINK_LOG_IF_I VLinkLogger::is_writable(VLinkLogger::kInfo)

#define VLINK_LOG_IF_W VLinkLogger::is_writable(VLinkLogger::kWarn)

#define VLINK_LOG_IF_E VLinkLogger::is_writable(VLinkLogger::kError)

#define VLINK_LOG_IF_F VLinkLogger::is_writable(VLinkLogger::kFatal)

#define VLINK_LOG_IS_WRITABLE(level)                                                        \
  static_cast<bool>((level) >= VLinkLogger::kMinimumLevel && (level) < VLinkLogger::kOff && \
                    ((level) == VLinkLogger::kFatal || VLinkLogger::is_writable(level)))

#define VLINK_LOG_CALL(level, function, ...)                                                                    \
  (VLINK_LOG_IS_WRITABLE(level) ? VLinkLogger::function<level, false>(VLINK_LOG_GET_DETAIL(level), __VA_ARGS__) \
                                : static_cast<void>(0))

#define VLINK_LOG_T(...) VLINK_LOG_CALL(VLinkLogger::kTrace, print_stream_style, __VA_ARGS__)

#define VLINK_LOG_D(...) VLINK_LOG_CALL(VLinkLogger::kDebug, print_stream_style, __VA_ARGS__)

#define VLINK_LOG_I(...) VLINK_LOG_CALL(VLinkLogger::kInfo, print_stream_style, __VA_ARGS__)

#define VLINK_LOG_W(...) VLINK_LOG_CALL(VLinkLogger::kWarn, print_stream_style, __VA_ARGS__)

#define VLINK_LOG_E(...) VLINK_LOG_CALL(VLinkLogger::kError, print_stream_style, __VA_ARGS__)

#define VLINK_LOG_F(...) VLINK_LOG_CALL(VLinkLogger::kFatal, print_stream_style, __VA_ARGS__)

#define VLINK_MLOG_T(...) VLINK_LOG_CALL(VLinkLogger::kTrace, print_format_style, __VA_ARGS__)

#define VLINK_MLOG_D(...) VLINK_LOG_CALL(VLinkLogger::kDebug, print_format_style, __VA_ARGS__)

#define VLINK_MLOG_I(...) VLINK_LOG_CALL(VLinkLogger::kInfo, print_format_style, __VA_ARGS__)

#define VLINK_MLOG_W(...) VLINK_LOG_CALL(VLinkLogger::kWarn, print_format_style, __VA_ARGS__)

#define VLINK_MLOG_E(...) VLINK_LOG_CALL(VLinkLogger::kError, print_format_style, __VA_ARGS__)

#define VLINK_MLOG_F(...) VLINK_LOG_CALL(VLinkLogger::kFatal, print_format_style, __VA_ARGS__)

#define VLINK_CLOG_T(...) VLINK_LOG_CALL(VLinkLogger::kTrace, print_c_style, __VA_ARGS__)

#define VLINK_CLOG_D(...) VLINK_LOG_CALL(VLinkLogger::kDebug, print_c_style, __VA_ARGS__)

#define VLINK_CLOG_I(...) VLINK_LOG_CALL(VLinkLogger::kInfo, print_c_style, __VA_ARGS__)

#define VLINK_CLOG_W(...) VLINK_LOG_CALL(VLinkLogger::kWarn, print_c_style, __VA_ARGS__)

#define VLINK_CLOG_E(...) VLINK_LOG_CALL(VLinkLogger::kError, print_c_style, __VA_ARGS__)

#define VLINK_CLOG_F(...) VLINK_LOG_CALL(VLinkLogger::kFatal, print_c_style, __VA_ARGS__)

#define VLINK_SLOG_IMPL(level) \
  VLINK_LOG_IS_WRITABLE(level) && VLinkLogger::WrapperStream<level>(VLINK_LOG_GET_DETAIL(level))

#define VLINK_SLOG_T VLINK_SLOG_IMPL(VLinkLogger::kTrace)

#define VLINK_SLOG_D VLINK_SLOG_IMPL(VLinkLogger::kDebug)

#define VLINK_SLOG_I VLINK_SLOG_IMPL(VLinkLogger::kInfo)

#define VLINK_SLOG_W VLINK_SLOG_IMPL(VLinkLogger::kWarn)

#define VLINK_SLOG_E VLINK_SLOG_IMPL(VLinkLogger::kError)

#define VLINK_SLOG_F VLINK_SLOG_IMPL(VLinkLogger::kFatal)

#define VLINK_LOG_EVERY_MS_IMPL(level, interval_ms, ...)                                                              \
  do {                                                                                                                \
    if constexpr ((level) >= VLinkLogger::kMinimumLevel && (level) < VLinkLogger::kFatal) {                           \
      if VUNLIKELY ([](int64_t vlink_interval_ms) noexcept {                                                          \
                      static std::atomic<uint64_t> vlink_last_log_time_ns{0};                                         \
                      return VLinkLogger::try_acquire_periodic_log(level, vlink_interval_ms, vlink_last_log_time_ns); \
                    }(static_cast<int64_t>(interval_ms))) {                                                           \
        VLinkLogger::print_stream_style<level, false>(VLINK_LOG_GET_DETAIL(level), __VA_ARGS__);                      \
      }                                                                                                               \
    }                                                                                                                 \
  } while (false)

#define VLINK_LOG_T_EVERY_MS(interval_ms, ...) VLINK_LOG_EVERY_MS_IMPL(VLinkLogger::kTrace, interval_ms, __VA_ARGS__)

#define VLINK_LOG_D_EVERY_MS(interval_ms, ...) VLINK_LOG_EVERY_MS_IMPL(VLinkLogger::kDebug, interval_ms, __VA_ARGS__)

#define VLINK_LOG_I_EVERY_MS(interval_ms, ...) VLINK_LOG_EVERY_MS_IMPL(VLinkLogger::kInfo, interval_ms, __VA_ARGS__)

#define VLINK_LOG_W_EVERY_MS(interval_ms, ...) VLINK_LOG_EVERY_MS_IMPL(VLinkLogger::kWarn, interval_ms, __VA_ARGS__)

#define VLINK_LOG_E_EVERY_MS(interval_ms, ...) VLINK_LOG_EVERY_MS_IMPL(VLinkLogger::kError, interval_ms, __VA_ARGS__)

#ifndef VLINK_LOG_DISABLE_SHORT

#define VLOG_T_EVERY_MS(interval_ms, ...) VLINK_LOG_T_EVERY_MS(interval_ms, __VA_ARGS__)

#define VLOG_D_EVERY_MS(interval_ms, ...) VLINK_LOG_D_EVERY_MS(interval_ms, __VA_ARGS__)

#define VLOG_I_EVERY_MS(interval_ms, ...) VLINK_LOG_I_EVERY_MS(interval_ms, __VA_ARGS__)

#define VLOG_W_EVERY_MS(interval_ms, ...) VLINK_LOG_W_EVERY_MS(interval_ms, __VA_ARGS__)

#define VLOG_E_EVERY_MS(interval_ms, ...) VLINK_LOG_E_EVERY_MS(interval_ms, __VA_ARGS__)

#define VLOG_T(...) VLINK_LOG_T(__VA_ARGS__)

#define VLOG_D(...) VLINK_LOG_D(__VA_ARGS__)

#define VLOG_I(...) VLINK_LOG_I(__VA_ARGS__)

#define VLOG_W(...) VLINK_LOG_W(__VA_ARGS__)

#define VLOG_E(...) VLINK_LOG_E(__VA_ARGS__)

#define VLOG_F(...) VLINK_LOG_F(__VA_ARGS__)

#define CLOG_T(...) VLINK_CLOG_T(__VA_ARGS__)

#define CLOG_D(...) VLINK_CLOG_D(__VA_ARGS__)

#define CLOG_I(...) VLINK_CLOG_I(__VA_ARGS__)

#define CLOG_W(...) VLINK_CLOG_W(__VA_ARGS__)

#define CLOG_E(...) VLINK_CLOG_E(__VA_ARGS__)

#define CLOG_F(...) VLINK_CLOG_F(__VA_ARGS__)

#define MLOG_T(...) VLINK_MLOG_T(__VA_ARGS__)

#define MLOG_D(...) VLINK_MLOG_D(__VA_ARGS__)

#define MLOG_I(...) VLINK_MLOG_I(__VA_ARGS__)

#define MLOG_W(...) VLINK_MLOG_W(__VA_ARGS__)

#define MLOG_E(...) VLINK_MLOG_E(__VA_ARGS__)

#define MLOG_F(...) VLINK_MLOG_F(__VA_ARGS__)

#define SLOG_T VLINK_SLOG_T

#define SLOG_D VLINK_SLOG_D

#define SLOG_I VLINK_SLOG_I

#define SLOG_W VLINK_SLOG_W

#define SLOG_E VLINK_SLOG_E

#define SLOG_F VLINK_SLOG_F

#endif
