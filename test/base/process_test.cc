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

#include "./base/process.h"

#include <doctest/doctest.h>

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../common_test.h"
#include "./base/elapsed_timer.h"
#include "./base/utils.h"

#ifdef __linux__
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#endif

TEST_SUITE("base-Process") {
  TEST_CASE("initial state of freshly constructed process object") {
    Process proc;
    CHECK_EQ(proc.get_state(), Process::kNotRunningState);
    CHECK_EQ(proc.get_error(), Process::kNoError);
    CHECK_EQ(proc.get_exit_code(), -1);
    CHECK_FALSE(proc.is_running());
#ifndef _WIN32
    CHECK_EQ(proc.get_process_id(), -1);
#endif
  }

  TEST_CASE("process options are stored before launch") {
    Process proc;
    CHECK_FALSE(proc.get_inherit_environment());
    CHECK_FALSE(proc.get_create_group());
    proc.set_inherit_environment(true);
    proc.set_create_group(true);
    CHECK(proc.get_inherit_environment());
    CHECK(proc.get_create_group());

    for (auto mode : {Process::kSeparateMode, Process::kMergedMode, Process::kForwardedMode}) {
      proc.set_process_mode(mode);
      CHECK_EQ(proc.get_process_mode(), mode);
    }

    const Process::EnvironmentMap env{{"MY_VAR", "hello"}, {"OTHER", "42"}};
    proc.set_environment(env);
    CHECK(proc.get_environment() == env);

    const auto dir = Utils::get_tmp_dir();
    proc.set_working_directory(dir);
    CHECK_EQ(proc.get_working_directory(), dir);
    proc.set_max_buffer_size(65536);
    CHECK_EQ(proc.get_max_buffer_size(), 65536u);
    proc.set_max_buffer_size(0);
    CHECK_GE(proc.get_max_buffer_size(), 1024u * 1024u);
  }

#ifdef _WIN32
  TEST_CASE("inherited environment overrides match Windows variable names case insensitively") {
    REQUIRE(Utils::set_env("VLINK_PROCESS_INHERITED", "parent"));
    Process proc;
    proc.set_inherit_environment(true);
    proc.set_environment({{"Vlink_Process_Inherited", "child"}});
    proc.start("cmd.exe", {"/d", "/c", "set VLINK_PROCESS_INHERITED"});
    Utils::unset_env("VLINK_PROCESS_INHERITED");
    REQUIRE(proc.wait_for_finished(5000));
    REQUIRE_EQ(proc.get_exit_code(), 0);

    std::string output;
    REQUIRE(proc.read_all_output(output));
    CHECK_EQ(output.find("parent"), std::string::npos);
    CHECK_NE(output.find("=child"), std::string::npos);
  }
#endif

  TEST_CASE("idle process read APIs return empty results") {
    Process proc;
    std::string text = "unchanged";
    std::vector<uint8_t> data = {1, 2, 3};

    CHECK_EQ(proc.bytes_available_stdout(), 0u);
    CHECK_EQ(proc.bytes_available_stderr(), 0u);
    CHECK_FALSE(proc.can_read_line_stdout());
    CHECK_FALSE(proc.can_read_line_stderr());

    CHECK_FALSE(proc.read_line_stdout(text));
    CHECK(text.empty());
    text = "unchanged";
    CHECK_FALSE(proc.read_line_stderr(text));
    CHECK(text.empty());

    CHECK_EQ(proc.read_stdout(data, 10), 0u);
    CHECK(data.empty());
    data = {1, 2, 3};
    CHECK_EQ(proc.read_stderr(data, 10), 0u);
    CHECK(data.empty());

    data = {1, 2, 3};
    CHECK_FALSE(proc.read_all_output(data));
    CHECK(data.empty());
    data = {1, 2, 3};
    CHECK_FALSE(proc.read_all_error(data));
    CHECK(data.empty());
    data = {1, 2, 3};
    CHECK_FALSE(proc.read_all(data));
    CHECK(data.empty());

    text = "unchanged";
    CHECK_FALSE(proc.read_all_output(text));
    CHECK(text.empty());
    text = "unchanged";
    CHECK_FALSE(proc.read_all_error(text));
    CHECK(text.empty());
    text = "unchanged";
    CHECK_FALSE(proc.read_all(text));
    CHECK(text.empty());

    CHECK_EQ(proc.write(std::string("unused"), 0), 0u);
    CHECK_EQ(proc.write(std::vector<uint8_t>{1, 2, 3}, 0), 0u);
  }

  TEST_CASE("start current test binary with invalid working directory reports start error") {
    Process proc;
    proc.set_process_mode(Process::kForwardedMode);
    const auto missing_dir =
        (std::filesystem::path(Utils::get_tmp_dir()) / ("vlink_process_missing_" + Utils::get_pid_str())).string();
    proc.set_working_directory(missing_dir);

    proc.start(Utils::get_app_path(),
               {"--test-suite=base-Process", "--test-case=__vlink_no_such_process_case__", "--no-version"});
    REQUIRE(proc.wait_for_finished(Process::kDefaultWaitTimeoutMs));
    CHECK_EQ(proc.get_error(), Process::kStartError);
    CHECK_FALSE(proc.is_running());
  }

  TEST_CASE("ready-read wait drains full pipes and restart preserves each exit") {
    const auto child = Utils::get_env("VLINK_PROCESS_PIPE_CHILD");

    if (!child.empty()) {
      std::cout << "ready" << std::flush;
      std::cin.get();
      std::cout << std::string(256U * 1024U, 'x') << std::flush;
      std::_Exit(child == "first" ? 7 : 9);
    }

    const std::vector<std::string> args{"--test-suite=base-Process",
                                        "--test-case=ready-read wait drains full pipes and restart preserves each exit",
                                        "--no-version"};
    std::promise<void> done;
    std::vector<int> exits;
    std::vector<Process::State> states;
    std::vector<bool> drained;
    Process proc;
    proc.set_inherit_environment(true);
    proc.register_state_changed_callback([&states](Process::State state) { states.push_back(state); });
    proc.register_finished_callback([&](int code, Process::ExitStatus) {
      exits.push_back(code);

      if (exits.size() == 2U) {
        done.set_value();
      }
    });
    proc.register_ready_read_stdout_callback([&] {
      proc.write("go\n", 1000);
      const bool finished = proc.wait_for_finished(5000);
      std::string output;
      proc.read_all_output(output);
      const auto last = output.find_last_not_of('x');
      drained.push_back(finished && output.size() - (last + 1U) == 256U * 1024U);

      if (finished && drained.size() == 1U) {
        proc.set_environment({{"VLINK_PROCESS_PIPE_CHILD", "second"}});
        proc.start(Utils::get_app_path(), args);
      }
    });

    proc.set_environment({{"VLINK_PROCESS_PIPE_CHILD", "first"}});
    proc.start(Utils::get_app_path(), args);
    REQUIRE(done.get_future().wait_for(15s) == std::future_status::ready);
    proc.close();

    CHECK(exits == std::vector<int>{7, 9});
    CHECK(drained == std::vector<bool>{true, true});
    CHECK(states == std::vector<Process::State>{Process::kStartingState, Process::kRunningState,
                                                Process::kNotRunningState, Process::kStartingState,
                                                Process::kRunningState, Process::kNotRunningState});
  }

  TEST_CASE("close preserves a child started by the finished callback") {
    if (!Utils::get_env("VLINK_PROCESS_CLOSE_CHILD").empty()) {
      std::_Exit(std::cin.get() == 'g' ? 7 : 1);
    }

    const auto program = Utils::get_app_path();
    const std::vector<std::string> args{"--test-suite=base-Process",
                                        "--test-case=close preserves a child started by the finished callback",
                                        "--no-version"};

    for (const bool close_on_running : {true, false}) {
      std::promise<void> restarted;
      Process proc;
      proc.set_create_group(true);
      proc.set_inherit_environment(true);
      proc.set_environment({{"VLINK_PROCESS_CLOSE_CHILD", "1"}});
      proc.register_finished_callback([&](int, Process::ExitStatus) {
        proc.register_finished_callback({});
        proc.start(program, args);
        restarted.set_value();
      });

      if (close_on_running) {
        proc.register_state_changed_callback([&proc](Process::State state) {
          if (state == Process::kRunningState) {
            proc.register_state_changed_callback({});
            proc.close(true);
          }
        });
      }

      proc.start(program, args);

      if (!close_on_running) {
        proc.close(true);
      }

      REQUIRE(restarted.get_future().wait_for(3s) == std::future_status::ready);
      REQUIRE_EQ(proc.write("go\n", 1000), 3U);
      REQUIRE(proc.wait_for_finished(Process::kDefaultExecuteTimeoutMs));
      CHECK_EQ(proc.get_exit_code(), 7);
    }
  }

#ifndef _WIN32

  TEST_CASE("terminate and wait from running and ready-read callbacks") {
    for (const bool on_output : {false, true}) {
      std::atomic<bool> finished{false};
      Process proc;
      auto stop = [&proc, &finished] {
        proc.terminate();
        finished.store(proc.wait_for_finished(2000), std::memory_order_release);
      };

      if (on_output) {
        proc.register_ready_read_stdout_callback(stop);
      }

      proc.register_state_changed_callback([&proc, &stop, on_output](Process::State state) {
        if (state == Process::kRunningState) {
          REQUIRE_EQ(proc.write("x\n"), 2U);

          if (!on_output) {
            REQUIRE(proc.wait_for_ready_read(2000));
            stop();
          }
        }
      });

      proc.set_inherit_environment(true);
      proc.start("cat");

      REQUIRE(proc.wait_for_finished(3000));
      proc.close();
      CHECK(finished.load(std::memory_order_acquire));
    }
  }

#endif

#if defined(__linux__) && defined(__x86_64__)

  TEST_CASE("close waits for a monitor callback that already closed its child") {
    std::promise<void> closed;
    std::promise<void> release;
    Process proc;
    proc.register_finished_callback([&proc, &closed, &release](int, Process::ExitStatus) {
      proc.close();
      closed.set_value();
      (void)release.get_future().wait_for(3s);
    });
    proc.start("/bin/true");
    REQUIRE(closed.get_future().wait_for(3s) == std::future_status::ready);

    auto closing = std::async(std::launch::async, [&proc]() { proc.close(); });
    CHECK(closing.wait_for(50ms) == std::future_status::timeout);
    release.set_value();
    CHECK(closing.wait_for(3s) == std::future_status::ready);
  }

  TEST_CASE("execute returns the exit code or reports timeout and start failure") {
    CHECK_EQ(Process::execute("/bin/true", {}, 5000), 0);
    CHECK_EQ(Process::execute("/bin/sh", {"-c", "exit 42"}, 5000), 42);
    CHECK_EQ(Process::execute("/bin/sleep", {"1"}, 1), -1);
    CHECK_EQ(Process::execute("/nonexistent_program_xyz_vlink_test", {}, 100), -1);
  }

  TEST_CASE("ready-read restart reports overflow only for the truncated child") {
    std::promise<void> done;
    std::vector<Process::Error> errors;
    std::vector<Process::Error> exits;
    Process proc;
    proc.set_max_buffer_size(4U);
    proc.register_error_callback([&errors](Process::Error error) { errors.push_back(error); });
    proc.register_finished_callback([&proc, &done, &exits](int, Process::ExitStatus) {
      exits.push_back(proc.get_error());

      if (exits.size() == 2U) {
        done.set_value();
      }
    });
    proc.register_ready_read_stdout_callback([&proc] {
      if (proc.wait_for_finished(3000)) {
        proc.start("/bin/true", {});
      }
    });

    proc.start("/bin/sh", {"-c", "printf overflow"});
    REQUIRE(done.get_future().wait_for(5s) == std::future_status::ready);
    proc.close();

    CHECK(errors == std::vector<Process::Error>{Process::kBufferOverflowError});
    CHECK(exits == std::vector<Process::Error>{Process::kBufferOverflowError, Process::kNoError});
  }

  TEST_CASE("waiter preserves the old exit callbacks across a monitor callback restart") {
    std::promise<void> tail;
    std::promise<void> restarted;
    std::atomic<bool> next_read{false};
    std::atomic<int> exit_code{-2};
    std::atomic<int> next_code{-2};
    std::atomic<bool> stopped{false};
    std::atomic<bool> next_stopped{false};
    Process proc;
    proc.register_finished_callback(
        [&exit_code](int code, Process::ExitStatus) { exit_code.store(code, std::memory_order_release); });
    proc.register_state_changed_callback([&stopped](Process::State state) {
      if (state == Process::kNotRunningState) {
        stopped.store(true, std::memory_order_release);
      }
    });
    proc.register_ready_read_stdout_callback([&proc, &tail, &restarted, &next_code, &next_stopped, &next_read]() {
      proc.close_write_channel();

      if (tail.get_future().wait_for(5s) == std::future_status::ready) {
        proc.start("/bin/sh", {"-c", "read line; exit 19"});
        proc.register_ready_read_stderr_callback([&next_read]() { next_read.store(true, std::memory_order_release); });
        proc.register_finished_callback(
            [&next_code](int code, Process::ExitStatus) { next_code.store(code, std::memory_order_release); });
        proc.register_state_changed_callback([&next_stopped](Process::State state) {
          next_stopped.store(state == Process::kNotRunningState, std::memory_order_release);
        });
        restarted.set_value();
      }
    });
    proc.set_max_buffer_size(5);
    proc.register_error_callback([&tail, &restarted](Process::Error error) {
      if (error == Process::kBufferOverflowError) {
        tail.set_value();
        (void)restarted.get_future().wait_for(3s);
      }
    });

    proc.start("/bin/sh", {"-c", "printf ready; read line; printf tailtail >&2; exit 7"});
    bool finished = false;

    for (int i = 0; i < 150 && !finished; ++i) {
      finished = proc.wait_for_finished(20);
    }

    REQUIRE(finished);
    REQUIRE(proc.is_running());
    CHECK_EQ(exit_code.load(std::memory_order_acquire), 7);
    CHECK(stopped.load(std::memory_order_acquire));
    CHECK_EQ(next_code.load(std::memory_order_acquire), -2);
    CHECK_FALSE(next_stopped.load(std::memory_order_acquire));
    CHECK_FALSE(next_read.load(std::memory_order_acquire));

    proc.close_write_channel();
    REQUIRE(proc.wait_for_finished(3000));
    proc.close(true);
    CHECK_EQ(next_code.load(std::memory_order_acquire), 19);
    CHECK(next_stopped.load(std::memory_order_acquire));
  }

  TEST_CASE("ready-read wait reaps a silent child after pipe EOF") {
    std::promise<bool> done;
    Process proc;
    proc.register_ready_read_stdout_callback([&proc, &done] {
      std::string first;
      proc.read_all_output(first);
      proc.write("go\n");
      const bool ready = proc.wait_for_ready_read(5000);
      done.set_value(first == "R" && !ready && !proc.is_running());
    });

    proc.start("/bin/sh", {"-c", "printf R; read line"});
    auto completed = done.get_future();
    REQUIRE(completed.wait_for(3s) == std::future_status::ready);
    CHECK(completed.get());
    proc.close();
  }

  TEST_CASE("waiting in a ready-read callback defers the next notification") {
    for (const bool wait_for_exit : {true, false}) {
      std::string first;
      std::string second;
      int finished = 0;
      bool waiting = false;
      bool reentered = false;
      bool waited = false;
      bool delivered_before_exit = false;
      Process proc;

      proc.register_finished_callback([&](int, Process::ExitStatus) {
        delivered_before_exit = second == "B";
        ++finished;
      });
      proc.register_ready_read_stdout_callback([&]() {
        if (!first.empty()) {
          reentered = waiting;
          proc.read_all_output(second);
          return;
        }

        proc.read_all_output(first);
        proc.write("next\n", 1000);
        waiting = true;
        waited = wait_for_exit ? proc.wait_for_finished(1000) : proc.wait_for_ready_read(1000);
        waiting = false;
      });

      proc.start("/bin/sh", {"-c", "printf A; read line && printf B"});
      REQUIRE(proc.wait_for_finished(3000));
      proc.close();

      CHECK(waited);
      CHECK_FALSE(reentered);
      CHECK_EQ(first, "A");
      CHECK_EQ(second, "B");
      CHECK(delivered_before_exit);
      CHECK_EQ(finished, 1);
    }
  }

  TEST_CASE("create group kills lingering grandchild after leader exits") {
    const std::string pid_file = Utils::get_tmp_dir() + "/vlink_proc_group_gc_" + Utils::get_pid_str() + ".pid";
    struct ScopedRemove final {
      std::string path;
      ~ScopedRemove() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
      }
    } cleanup{pid_file};
    std::error_code remove_ec;
    std::filesystem::remove(pid_file, remove_ec);

    std::promise<void> restarted;
    Process proc;
    proc.set_inherit_environment(true);
    proc.set_create_group(true);
    proc.set_process_mode(Process::kForwardedMode);

    const std::string script = R"(sh -c 'trap "" TERM; echo $$ > "$1"; exec sleep 10' sh "$1" & read line)";
    proc.start("/bin/sh", {"-c", script, "sh", pid_file});
    REQUIRE(proc.wait_for_started(3000));

    pid_t gc_pid = -1;

    for (int i = 0; i < 100 && gc_pid <= 0; ++i) {
      std::ifstream ifs(pid_file);

      if (ifs.is_open()) {
        long parsed = 0;

        if (ifs >> parsed && parsed > 0) {
          gc_pid = static_cast<pid_t>(parsed);
          break;
        }
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    std::filesystem::remove(pid_file, remove_ec);
    REQUIRE(gc_pid > 0);
    CHECK_EQ(::kill(gc_pid, 0), 0);

    SUBCASE("explicit kill after leader exit") {
      proc.close_write_channel();
      REQUIRE(proc.wait_for_finished(3000));
      proc.kill();
    }

    SUBCASE("forced close with restart in finished callback") {
      proc.register_finished_callback([&proc, &restarted](int, Process::ExitStatus) {
        proc.register_finished_callback({});
        proc.start("/bin/sleep", {"10"});
        restarted.set_value();
      });
      proc.close(true);
      REQUIRE(restarted.get_future().wait_for(3s) == std::future_status::ready);
      CHECK(proc.is_running());
      proc.kill();
    }

    bool gone = false;

    for (int i = 0; i < 100; ++i) {
      if (::kill(gc_pid, 0) != 0 || Utils::get_process_start_time(static_cast<int32_t>(gc_pid)) == 0U) {
        gone = true;
        break;
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    CHECK(gone);
  }

  TEST_CASE("start_command rejects empty and blank commands") {
    for (const auto* command : {"", " \t  "}) {
      Process proc;
      proc.start_command(command);
      CHECK_EQ(proc.get_error(), Process::kStartError);
      CHECK_FALSE(proc.is_running());
    }
  }

  TEST_CASE("start_command preserves quoted empty positional arguments") {
    Process proc;
    proc.start_command(
        "/bin/sh -c 'printf \"%s|%s|%s|%s|%s\" \"$#\" \"$1\" \"$2\" \"$3\" \"$4\"' sh \"\" middle '' \"\"");
    REQUIRE(proc.wait_for_finished(3000));

    std::string output;
    REQUIRE(proc.read_all_output(output));
    CHECK_EQ(output, "4||middle||");
  }

  TEST_CASE("active reads report truncation and invoke the error callback outside the buffer lock") {
    for (int reader = 0; reader < 10; ++reader) {
      Process proc;
      proc.set_max_buffer_size(4);
      int error_count = 0;
      Process::Error reported_error = Process::kNoError;
      proc.register_error_callback([&](Process::Error error) {
        reported_error = error;
        ++error_count;
        CHECK(proc.bytes_available_stdout() <= 4u);
        CHECK(proc.bytes_available_stderr() <= 4u);
      });
      proc.register_state_changed_callback([&](Process::State state) {
        if (state != Process::kRunningState) {
          return;
        }

        siginfo_t info{};
        int ret;
        do {
          ret = ::waitid(P_PID, static_cast<id_t>(proc.get_process_id()), &info, WEXITED | WNOWAIT);
        } while (ret < 0 && errno == EINTR);
        REQUIRE_EQ(ret, 0);

        std::string text;
        std::vector<uint8_t> bytes;
        switch (reader) {
          case 0:
            CHECK(proc.read_line_stdout(text));
            break;
          case 1:
            CHECK(proc.read_line_stderr(text));
            break;
          case 2:
            CHECK_EQ(proc.read_stdout(bytes, 4), 4u);
            break;
          case 3:
            CHECK_EQ(proc.read_stderr(bytes, 4), 4u);
            break;
          case 4:
            CHECK(proc.read_all_output(bytes));
            break;
          case 5:
            CHECK(proc.read_all_error(bytes));
            break;
          case 6:
            CHECK(proc.read_all(bytes));
            break;
          case 7:
            CHECK(proc.read_all_output(text));
            break;
          case 8:
            CHECK(proc.read_all_error(text));
            break;
          case 9:
            CHECK(proc.read_all(text));
            break;
        }
        CHECK_EQ(proc.get_error(), Process::kBufferOverflowError);
        CHECK_EQ(reported_error, Process::kBufferOverflowError);
        CHECK_EQ(error_count, 1);
      });
      proc.start("/bin/sh", {"-c", "printf abcdefgh; printf 12345678 >&2"});
      REQUIRE(proc.wait_for_finished(3000));
      proc.close();
      CHECK_EQ(error_count, 1);
    }
  }

  TEST_CASE("partial output reads preserve unread prefixes across string and vector drains") {
    Process proc;
    proc.start("/bin/sh", {"-c", "printf 'a\\nb\\nc\\n'; printf '1\\n2\\n3\\n' >&2"});
    REQUIRE(proc.wait_for_finished(3000));
    std::string line;
    REQUIRE(proc.read_line_stdout(line));
    CHECK_EQ(line, "a\n");
    REQUIRE(proc.read_line_stderr(line));
    CHECK_EQ(line, "1\n");
    CHECK_EQ(proc.bytes_available_stdout(), 4u);
    CHECK_EQ(proc.bytes_available_stderr(), 4u);
    CHECK(proc.can_read_line_stdout());
    CHECK(proc.can_read_line_stderr());

    std::vector<uint8_t> part;
    CHECK_EQ(proc.read_stdout(part, 1), 1u);
    CHECK_EQ(part, std::vector<uint8_t>{'b'});
    CHECK_EQ(proc.read_stderr(part, 1), 1u);
    CHECK_EQ(part, std::vector<uint8_t>{'2'});

    SUBCASE("combined vector") {
      REQUIRE(proc.read_all(part));
      CHECK_EQ(std::string(part.begin(), part.end()), "\nc\n\n3\n");
    }
    SUBCASE("combined string") {
      REQUIRE(proc.read_all(line));
      CHECK_EQ(line, "\nc\n\n3\n");
    }
    SUBCASE("separate vectors") {
      REQUIRE(proc.read_all_output(part));
      CHECK_EQ(std::string(part.begin(), part.end()), "\nc\n");
      REQUIRE(proc.read_all_error(part));
      CHECK_EQ(std::string(part.begin(), part.end()), "\n3\n");
    }
    SUBCASE("separate strings") {
      REQUIRE(proc.read_all_output(line));
      CHECK_EQ(line, "\nc\n");
      REQUIRE(proc.read_all_error(line));
      CHECK_EQ(line, "\n3\n");
    }
    CHECK_EQ(proc.bytes_available_stdout(), 0u);
    CHECK_EQ(proc.bytes_available_stderr(), 0u);
  }

  TEST_CASE("consumed output capacity can hold later data without false truncation") {
    Process proc;
    proc.set_max_buffer_size(8);
    proc.start("/bin/cat");
    REQUIRE_EQ(proc.write("abcdef"), 6u);
    REQUIRE(common_test::wait_until([&] { return proc.bytes_available_stdout() == 6u; }, 1000ms));

    std::vector<uint8_t> part;
    REQUIRE_EQ(proc.read_stdout(part, 4), 4u);
    CHECK_EQ(std::string(part.begin(), part.end()), "abcd");
    REQUIRE_EQ(proc.write("ghijkl"), 6u);
    REQUIRE(common_test::wait_until([&] { return proc.bytes_available_stdout() == 8u; }, 1000ms));
    proc.close_write_channel();
    REQUIRE(proc.wait_for_finished(3000));

    std::string output;
    REQUIRE(proc.read_all_output(output));
    CHECK_EQ(output, "efghijkl");
    CHECK_EQ(proc.get_error(), Process::kNoError);
  }

  TEST_CASE("child descriptor cleanup closes unrelated inherited descriptors") {
    int original = ::open("/dev/null", O_RDONLY);
    REQUIRE(original >= 0);
    const int inherited = ::fcntl(original, F_DUPFD, 100);
    ::close(original);
    REQUIRE(inherited >= 100);

    Process proc;
    proc.start("/bin/sh", {"-c", "test ! -e /proc/self/fd/" + std::to_string(inherited)});
    ::close(inherited);
    REQUIRE(proc.wait_for_finished(3000));
    CHECK_EQ(proc.get_exit_code(), 0);
  }

  TEST_CASE("wait helpers return immediately for a process that was never started") {
    Process proc;

    CHECK_FALSE(proc.wait_for_started(0));
    CHECK(proc.wait_for_finished(0));
    CHECK_FALSE(proc.wait_for_ready_read(0));
  }

  TEST_CASE("start_command handles whitespace, quotes and escaped characters") {
    Process proc;
    proc.start_command("/bin/printf '%s|' \"two words\" escaped\\ value 'single quoted' trailing\\");
    REQUIRE(proc.wait_for_finished(3000));
    std::string output;
    REQUIRE(proc.read_all_output(output));
    CHECK_EQ(output, "two words|escaped value|single quoted|trailing\\|");

    proc.start_command("/bin/printf %s line\\nnext\\tvalue \"a\\rb\\\\c\\\"d\\'e\\q\"");
    REQUIRE(proc.wait_for_finished(3000));
    REQUIRE(proc.read_all_output(output));
    CHECK_EQ(output, "line\nnext\tvaluea\rb\\c\"d'e\\q");
  }

  TEST_CASE("stdout and stderr return their last lines without a newline") {
    Process proc;
    proc.start("/bin/sh", {"-c", "printf out; printf err >&2"});
    REQUIRE(proc.wait_for_finished(3000));
    std::string line;
    REQUIRE(proc.read_line_stdout(line));
    CHECK_EQ(line, "out");
    REQUIRE(proc.read_line_stderr(line));
    CHECK_EQ(line, "err");
  }

  TEST_CASE("process state and callbacks agree on a normal exit") {
    std::atomic<int> exit_code{-1};
    std::atomic<bool> running{false};
    Process proc;
    proc.set_process_mode(Process::kSeparateMode);
    proc.register_state_changed_callback([&running](Process::State state) {
      if (state == Process::kRunningState) {
        running = true;
      }
    });
    proc.register_finished_callback([&exit_code](int code, Process::ExitStatus status) {
      CHECK_EQ(status, Process::kNormalExitStatus);
      exit_code = code;
    });

    proc.start("/bin/cat");
    REQUIRE(proc.wait_for_started(3000));
    CHECK_GT(proc.get_process_id(), 0);
    proc.close_write_channel();
    REQUIRE(proc.wait_for_finished(3000));
    CHECK_EQ(proc.get_process_id(), -1);
    CHECK_EQ(proc.get_state(), Process::kNotRunningState);
    CHECK_EQ(proc.get_exit_status(), Process::kNormalExitStatus);
    CHECK_EQ(proc.get_exit_code(), 0);
    CHECK(running.load());
    CHECK(common_test::wait_until([&exit_code] { return exit_code.load() == 0; }, 500ms));
  }

  TEST_CASE("starting while already running reports a start error") {
    Process proc;
    proc.set_process_mode(Process::kSeparateMode);

    proc.start("/bin/sleep", {"1"});
    REQUIRE(proc.wait_for_started(3000));
    proc.start("/bin/true");
    CHECK_EQ(proc.get_error(), Process::kStartError);

    proc.kill();
    REQUIRE(proc.wait_for_finished(3000));
  }

  TEST_CASE("detached launch reports whether the program could start") {
    CHECK(Process::start_detached("/bin/sleep", {"0"}));
    CHECK_FALSE(Process::start_detached("/nonexistent_program_xyz_vlink_test"));
  }

  TEST_CASE("bare programs require a usable PATH in the child environment") {
    for (const auto& env : {Process::EnvironmentMap{}, Process::EnvironmentMap{{"PATH", ""}}}) {
      Process proc;
      proc.set_environment(env);
      proc.start("sh", {"-c", "exit 0"});
      REQUIRE(proc.wait_for_finished(3000));
      CHECK_EQ(proc.get_error(), Process::kStartError);
      CHECK_FALSE(proc.is_running());
    }

    for (const auto* path : {"/bin:/usr/bin", ":/usr/bin", "/no/such/vlink-process-test-dir:/bin"}) {
      Process proc;
      proc.set_environment({{"PATH", path}});
      proc.set_working_directory("/bin");
      proc.start("sh", {"-c", "exit 0"});
      REQUIRE(proc.wait_for_finished(3000));
      CHECK_EQ(proc.get_exit_code(), 0);
    }
  }

  TEST_CASE("inherited environment overrides do not add the working directory to PATH") {
    Process proc;
    proc.set_inherit_environment(true);
    proc.set_environment({{"PATH", "/no/such/vlink-process-test-dir"}});
    proc.set_working_directory("/bin");

    proc.start("sh", {"-c", "exit 0"});
    REQUIRE(proc.wait_for_finished(3000));
    CHECK_EQ(proc.get_error(), Process::kStartError);
  }

  TEST_CASE("start keeps explicit slash program path without PATH lookup") {
    Process proc;
    proc.set_process_mode(Process::kForwardedMode);
    proc.set_inherit_environment(false);
    proc.set_environment({{"PATH", "/path/that/must/not/be/used"}});

    proc.start("/bin/sh", {"-c", "exit 0"});
    REQUIRE(proc.wait_for_finished(3000));
    CHECK_EQ(proc.get_exit_code(), 0);
  }

  TEST_CASE("start with inherited environment applies explicit overrides") {
    const auto dir = std::filesystem::path(Utils::get_tmp_dir()) / ("vlink_process_path_" + Utils::get_pid_str());
    REQUIRE(std::filesystem::create_directory(dir));
    const auto script = dir / "sh";
    std::ofstream(script) << "#!/no/such/vlink-test-interpreter\n";
    std::filesystem::permissions(script, std::filesystem::perms::owner_exec, std::filesystem::perm_options::add);

    Process proc;
    proc.set_process_mode(Process::kForwardedMode);
    proc.set_inherit_environment(true);
    proc.set_environment({{"VLINK_PROCESS_TEST_ENV", "yes"}, {"PATH", dir.string() + ":/bin"}});

    proc.start("sh", {"-c", "test \"$VLINK_PROCESS_TEST_ENV\" = yes"});
    CHECK(proc.wait_for_finished(3000));
    CHECK_EQ(proc.get_error(), Process::kNoError);
    CHECK_EQ(proc.get_exit_code(), 0);
    std::filesystem::remove(script);
    std::filesystem::remove(dir);
  }

  TEST_CASE("invalid working directory reports a start error") {
    Process proc;
    proc.set_process_mode(Process::kForwardedMode);
    proc.set_working_directory("/path/that/does/not/exist/vlink_process_test");

    proc.start("/bin/true");
    REQUIRE(proc.wait_for_finished(3000));
    CHECK_EQ(proc.get_error(), Process::kStartError);
    CHECK_FALSE(proc.is_running());
  }

  TEST_CASE("kill terminates a running process") {
    Process proc;
    proc.set_process_mode(Process::kSeparateMode);

    proc.start("/bin/sleep", {"60"});
    REQUIRE(proc.wait_for_started(3000));
    CHECK(proc.is_running());

    proc.kill();
    bool finished = proc.wait_for_finished(3000);
    REQUIRE(finished);
    CHECK_FALSE(proc.is_running());
  }

  TEST_CASE("terminate stops a running process without forcing kill") {
    Process proc;
    proc.set_process_mode(Process::kSeparateMode);

    proc.start("/bin/sleep", {"60"});
    REQUIRE(proc.wait_for_started(Process::kInfinite));
    proc.terminate();
    REQUIRE(proc.wait_for_finished(3000));

    CHECK_FALSE(proc.is_running());
    CHECK_EQ(proc.get_exit_status(), Process::kCrashExitStatus);
  }

#ifdef __linux__
  TEST_CASE("restarting a finished process releases old pipe descriptors") {
    const auto count_fds = []() {
      return std::distance(std::filesystem::directory_iterator("/proc/self/fd"), std::filesystem::directory_iterator{});
    };
    const auto before = count_fds();

    {
      Process proc;
      proc.set_process_mode(Process::kSeparateMode);

      for (int i = 0; i < 4; ++i) {
        proc.start("/bin/true");
        REQUIRE(proc.wait_for_finished(3000));
        CHECK_EQ(proc.get_exit_code(), 0);
      }
    }

    CHECK_EQ(count_fds(), before);
  }
#endif

  TEST_CASE("start right after terminate runs the new child without waiting for it") {
    Process proc;
    proc.set_process_mode(Process::kForwardedMode);

    proc.start("/bin/sleep", {"60"});
    REQUIRE(proc.wait_for_started(3000));
    proc.terminate();
    REQUIRE(proc.wait_for_finished(3000));

    ElapsedTimer timer;
    timer.start();
    proc.start("/bin/sleep", {"60"});

    CHECK_LT(timer.get(), 3000);
    CHECK(proc.is_running());

    proc.kill();
    CHECK(proc.wait_for_finished(3000));
  }

  TEST_CASE("restart from the running state callback keeps the nested monitor") {
    Process proc;
    proc.set_process_mode(Process::kForwardedMode);

    std::atomic<bool> restarted{false};
    proc.register_state_changed_callback([&proc, &restarted](Process::State state) {
      if (state == Process::kRunningState && !restarted.exchange(true)) {
        proc.terminate();
        proc.wait_for_finished(3000);
        proc.start("/bin/sleep", {"1"});
      }
    });

    proc.start("/bin/sleep", {"60"});

    CHECK(restarted.load());
    CHECK(proc.wait_for_finished(5000));
    CHECK_EQ(proc.get_exit_code(), 0);
  }

  TEST_CASE("returning from an earlier running callback does not monitor the next child") {
    std::promise<void> first_finished;
    std::promise<void> next_running;
    std::promise<void> first_returned;
    std::promise<std::thread::id> finished;
    Process proc;
    proc.register_state_changed_callback([&proc, &first_finished, &next_running](Process::State state) {
      if (state == Process::kRunningState && proc.wait_for_finished(3000)) {
        first_finished.set_value();
        (void)next_running.get_future().wait_for(3s);
      }
    });
    std::thread first([&proc, &first_returned] {
      proc.start("/bin/true");
      first_returned.set_value();
    });

    if (first_finished.get_future().wait_for(3s) == std::future_status::ready) {
      proc.register_finished_callback(
          [&finished](int, Process::ExitStatus) { finished.set_value(std::this_thread::get_id()); });
      proc.register_state_changed_callback([&proc, &next_running, &first_returned](Process::State state) {
        if (state == Process::kRunningState) {
          next_running.set_value();
          (void)first_returned.get_future().wait_for(3s);
          proc.wait_for_finished(3000);
        }
      });
      proc.start("/bin/true");
    }

    first.join();
    auto result = finished.get_future();
    REQUIRE(result.wait_for(3s) == std::future_status::ready);
    CHECK(result.get() == std::this_thread::get_id());
  }

  TEST_CASE("restart from a failed start callback keeps the new child") {
    Process proc;
    proc.set_process_mode(Process::kForwardedMode);

    std::atomic<bool> restarted{false};
    int64_t restarted_pid = -1;
    proc.register_state_changed_callback([&](Process::State state) {
      if (state == Process::kNotRunningState && !restarted.exchange(true)) {
        proc.start("/bin/sleep", {"60"});
        restarted_pid = proc.get_process_id();
      }
    });

    proc.start("/path/that/does/not/exist/vlink-process");

    CHECK(restarted.load());
    CHECK_GT(restarted_pid, 0);
    CHECK_EQ(proc.get_process_id(), restarted_pid);
    CHECK(proc.is_running());

    if (restarted_pid > 0 && proc.get_process_id() != restarted_pid) {
      ::kill(static_cast<pid_t>(restarted_pid), SIGKILL);
      int status = 0;
      while (::waitpid(static_cast<pid_t>(restarted_pid), &status, 0) < 0 && errno == EINTR) {
      }
    } else {
      proc.kill();
      CHECK(proc.wait_for_finished(3000));
    }

    proc.close();
  }

  TEST_CASE("close force-terminates a running process") {
    Process proc;
    proc.set_process_mode(Process::kSeparateMode);

    proc.start("/bin/sleep", {"60"});
    REQUIRE(proc.wait_for_started(3000));

    proc.close(true);
    CHECK_FALSE(proc.is_running());
  }

  TEST_CASE("stdin accepts strings and vectors until the write channel closes") {
    Process proc;
    proc.start("/bin/cat");
    REQUIRE(proc.wait_for_started(3000));
    CHECK_EQ(proc.write(std::string(), 100), 0u);
    CHECK_EQ(proc.write(std::vector<uint8_t>{}, 100), 0u);

    const std::string text = "hello";
    const std::vector<uint8_t> data{'!', '\n'};

    for (auto timeout : {3000, Process::kInfinite}) {
      REQUIRE_EQ(proc.write(text, timeout), text.size());
      REQUIRE_EQ(proc.write(data, timeout), data.size());
    }

    proc.close_write_channel();
    CHECK_EQ(proc.write("ignored", 100), 0u);
    REQUIRE(proc.wait_for_finished(3000));
    std::string output;
    REQUIRE(proc.read_all_output(output));
    CHECK_EQ(output, "hello!\nhello!\n");
  }

  TEST_CASE("exit_status is kNormalExitStatus for a non-zero clean exit") {
    Process proc;
    proc.set_process_mode(Process::kForwardedMode);

    proc.start("/bin/sh", {"-c", "exit 2"});
    REQUIRE(proc.wait_for_finished(3000));

    CHECK_EQ(proc.get_exit_code(), 2);
    CHECK_EQ(proc.get_exit_status(), Process::kNormalExitStatus);
  }

  TEST_CASE("kMergedMode read_all contains merged output") {
    Process proc;
    proc.set_process_mode(Process::kMergedMode);

    proc.start("/bin/sh", {"-c", "echo merged_line; echo merged_err >&2"});
    REQUIRE(proc.wait_for_finished(3000));

    std::string output;
    proc.read_all(output);
    CHECK_FALSE(output.empty());
    CHECK(output.find("merged_line") != std::string::npos);
    CHECK(output.find("merged_err") != std::string::npos);
    CHECK_EQ(proc.get_error(), Process::kNoError);
  }

  TEST_CASE("reading stdout from its callback preserves the next stderr notification") {
    std::promise<std::string> received;
    auto error = received.get_future();
    Process proc;
    proc.set_process_mode(Process::kSeparateMode);
    proc.register_ready_read_stdout_callback([&proc]() {
      std::string text;

      if (proc.read_all_output(text) && text == "R") {
        (void)proc.write("ack\n");
        (void)common_test::wait_until([&proc, &text]() { return proc.read_all_output(text) && text == "D"; }, 1s);
      }
    });
    proc.register_ready_read_stderr_callback([&proc, &received]() {
      std::string text;

      if (proc.read_all_error(text)) {
        received.set_value(std::move(text));
      }
    });
    proc.start("/bin/sh", {"-c", "printf R; read ack; printf E >&2; printf D"});
    REQUIRE(proc.wait_for_finished(3000));
    REQUIRE(error.wait_for(500ms) == std::future_status::ready);
    CHECK(error.get() == "E");
  }

  TEST_CASE("error callback fires when start fails") {
    Process proc;
    proc.set_process_mode(Process::kForwardedMode);

    std::atomic<bool> error_called{false};
    proc.register_error_callback(
        [&error_called](Process::Error) { error_called.store(true, std::memory_order_relaxed); });

    std::filesystem::path missing_program =
        std::filesystem::path(vlink::Utils::get_tmp_dir()) / "nonexistent_binary_vlink_xyz_test";
    proc.start(missing_program.string());
    REQUIRE(proc.wait_for_finished(3000));
    REQUIRE(common_test::wait_until([&error_called] { return error_called.load(std::memory_order_relaxed); }, 500ms));

    CHECK_FALSE(proc.is_running());
  }

  TEST_CASE("kForwardedOutputMode buffers stderr while forwarding stdout") {
    Process proc;
    proc.set_process_mode(Process::kForwardedOutputMode);

    proc.start("/bin/sh", {"-c", "echo out; echo err >&2"});
    bool finished = proc.wait_for_finished(3000);
    REQUIRE(finished);
    CHECK_EQ(proc.get_exit_code(), 0);

    std::string err;
    proc.read_all_error(err);
    CHECK(err.find("err") != std::string::npos);
  }

  TEST_CASE("kForwardedErrorMode buffers stdout while forwarding stderr") {
    Process proc;
    proc.set_process_mode(Process::kForwardedErrorMode);

    proc.start("/bin/sh", {"-c", "echo out; echo err >&2"});
    bool finished = proc.wait_for_finished(3000);
    REQUIRE(finished);
    CHECK_EQ(proc.get_exit_code(), 0);

    std::string out;
    proc.read_all_output(out);
    CHECK(out.find("out") != std::string::npos);
  }

  TEST_CASE("lowering the buffer limit preserves buffered output and rejects further bytes") {
    Process proc;
    proc.start("/bin/sh", {"-c", "printf abcdef; read line; printf ghij"});
    REQUIRE(common_test::wait_until([&proc] { return proc.bytes_available_stdout() == 6U; }, 2000ms));

    proc.set_max_buffer_size(5U);
    CHECK_EQ(proc.get_error(), Process::kBufferOverflowError);
    proc.close_write_channel();
    REQUIRE(proc.wait_for_finished(3000));

    std::string output;
    REQUIRE(proc.read_all_output(output));
    CHECK_EQ(output, "abcdef");
    CHECK_EQ(proc.get_error(), Process::kBufferOverflowError);
  }

  TEST_CASE("exact max buffer fill is not reported as overflow") {
    Process proc;
    proc.set_process_mode(Process::kSeparateMode);
    proc.set_max_buffer_size(6);

    proc.start("/bin/sh", {"-c", "printf abcdef"});
    REQUIRE(proc.wait_for_finished(3000));

    std::string output;
    proc.read_all_output(output);
    CHECK_EQ(output, "abcdef");
    CHECK_NE(proc.get_error(), Process::kBufferOverflowError);
  }

  TEST_CASE("small max buffer truncates stdout and stderr without growing buffers") {
    Process proc;
    proc.set_process_mode(Process::kSeparateMode);
    proc.set_max_buffer_size(4);

    proc.start("/bin/sh", {"-c", "printf abcdefgh; printf 12345678 >&2"});
    REQUIRE(proc.wait_for_finished(3000));

    CHECK_EQ(proc.get_error(), Process::kBufferOverflowError);
    CHECK(proc.bytes_available_stdout() <= 4u);
    CHECK(proc.bytes_available_stderr() <= 4u);
  }

  TEST_CASE("writes time out when the child does not read stdin") {
    Process proc;
    proc.start("/bin/sleep", {"2"});
    REQUIRE(proc.wait_for_started(3000));
    const std::string text(1024 * 1024, 'x');
    CHECK_LT(proc.write(text, 10), text.size());
    CHECK_EQ(proc.get_error(), Process::kTimedOutError);
    const std::vector<uint8_t> data(text.size(), 'x');
    CHECK_LT(proc.write(data, 10), data.size());
    CHECK_EQ(proc.get_error(), Process::kTimedOutError);
    proc.kill();
    REQUIRE(proc.wait_for_finished(3000));
  }

  TEST_CASE("wait_for_ready_read times out while a silent process is running") {
    Process proc;
    proc.set_process_mode(Process::kSeparateMode);

    proc.start("/bin/sleep", {"1"});
    REQUIRE(proc.wait_for_started(3000));

    CHECK_FALSE(proc.wait_for_ready_read(20));

    proc.kill();
    REQUIRE(proc.wait_for_finished(3000));
  }

  TEST_CASE("forwarded mode has no captured descriptors for wait_for_ready_read") {
    Process proc;
    proc.set_process_mode(Process::kForwardedMode);

    proc.start("/bin/sleep", {"1"});
    REQUIRE(proc.wait_for_started(3000));

    CHECK_FALSE(proc.wait_for_ready_read(20));

    proc.kill();
    REQUIRE(proc.wait_for_finished(3000));
  }

  TEST_CASE("infinite wait_for_ready_read without pipes does not busy wait") {
    Process proc;

    SUBCASE("forwarded output") {
      proc.set_process_mode(Process::kForwardedMode);
      proc.start("/bin/sleep", {"0.2"});
    }

    SUBCASE("child closes both output pipes before exiting") {
      proc.start("/bin/sh", {"-c", "exec 1>&- 2>&-; sleep 0.2"});
    }

    REQUIRE(proc.wait_for_started(3000));

    rusage before{};
    rusage after{};
    REQUIRE_EQ(::getrusage(RUSAGE_THREAD, &before), 0);
    CHECK_FALSE(proc.wait_for_ready_read(Process::kInfinite));
    REQUIRE_EQ(::getrusage(RUSAGE_THREAD, &after), 0);

    const int64_t user_cpu_us = (after.ru_utime.tv_sec - before.ru_utime.tv_sec) * 1'000'000LL +
                                after.ru_utime.tv_usec - before.ru_utime.tv_usec;
    const int64_t system_cpu_us = (after.ru_stime.tv_sec - before.ru_stime.tv_sec) * 1'000'000LL +
                                  after.ru_stime.tv_usec - before.ru_stime.tv_usec;
    CHECK_LT(user_cpu_us + system_cpu_us, 100'000LL);
    CHECK_EQ(proc.get_state(), Process::kNotRunningState);
    CHECK_EQ(proc.get_exit_code(), 0);
    proc.close();
  }

  TEST_CASE("ready_read callback can read buffered output") {
    Process proc;
    proc.set_process_mode(Process::kSeparateMode);

    std::atomic<bool> read_in_callback{false};
    std::string output;
    std::mutex output_mtx;

    proc.register_ready_read_stdout_callback([&]() {
      std::string local;

      if (proc.read_all_output(local)) {
        std::lock_guard lock(output_mtx);
        output += local;
        read_in_callback.store(true, std::memory_order_release);
      }
    });

    proc.start("/bin/sh", {"-c", "echo callback_read"});
    REQUIRE(proc.wait_for_finished(3000));

    REQUIRE(common_test::wait_until([&read_in_callback] { return read_in_callback.load(std::memory_order_acquire); },
                                    500ms));

    std::lock_guard lock(output_mtx);
    CHECK(output.find("callback_read") != std::string::npos);
  }

  TEST_CASE("wait_for_ready_read supports an infinite timeout") {
    Process proc;
    proc.set_process_mode(Process::kSeparateMode);

    proc.start("/bin/sh", {"-c", "sleep 0.1; printf infinite_ready"});
    REQUIRE(proc.wait_for_started(3000));

    CHECK(proc.wait_for_ready_read(Process::kInfinite));

    REQUIRE(proc.wait_for_finished(3000));
    std::string output;
    CHECK(proc.read_all_output(output));
    CHECK(output.find("infinite_ready") != std::string::npos);
  }

  TEST_CASE("wait_for_ready_read pumps output inside the running state callback") {
    Process proc;
    std::string output;
    bool ready = false;
    proc.register_state_changed_callback([&](Process::State state) {
      if (state == Process::kRunningState) {
        ready = proc.wait_for_ready_read(2000);
        proc.read_all_output(output);
      }
    });

    proc.start("/bin/sh", {"-c", "printf R; read line"});

    CHECK(ready);
    CHECK_EQ(output, "R");
    CHECK(proc.is_running());

    proc.close_write_channel();
    CHECK(proc.wait_for_finished(3000));
    proc.close();
  }

  TEST_CASE("wait_for_ready_read ignores output from a callback restart") {
    bool ready = true;
    Process proc;
    proc.register_state_changed_callback([&](Process::State state) {
      if (state == Process::kRunningState) {
        proc.register_state_changed_callback({});
        ready = proc.wait_for_ready_read(3000);
      }
    });
    proc.register_ready_read_stdout_callback([&proc] {
      proc.register_ready_read_stdout_callback({});

      if (proc.wait_for_finished(3000)) {
        proc.start("/bin/echo", {"second"});
      }
    });

    proc.start("/bin/echo", {"first"});
    CHECK_FALSE(ready);
    REQUIRE(proc.wait_for_finished(3000));
    std::string output;
    proc.read_all_output(output);
    CHECK_EQ(output, "second\n");
  }

  TEST_CASE("wait_for_ready_read preserves old buffered data after pipe EOF") {
    Process proc;
    proc.start("/bin/sh", {"-c", "printf buffered_out; printf buffered_err >&2"});
    REQUIRE(proc.wait_for_finished(3000));

    CHECK_EQ(proc.bytes_available_stdout(), 12U);
    CHECK_EQ(proc.bytes_available_stderr(), 12U);
    CHECK_FALSE(proc.wait_for_ready_read(20));

    std::string output;
    std::string error;
    CHECK(proc.read_all_output(output));
    CHECK(proc.read_all_error(error));
    CHECK_EQ(output, "buffered_out");
    CHECK_EQ(error, "buffered_err");
    proc.close();
  }

  TEST_CASE("wait_for_ready_read pumps subsequent output inside the monitor callback") {
    Process proc;
    std::atomic<bool> entered{false};
    std::atomic<bool> completed{false};
    bool ready = false;
    std::string output;
    proc.register_ready_read_stdout_callback([&]() {
      if (entered.exchange(true)) {
        return;
      }

      std::string first;
      proc.read_all_output(first);
      proc.write("next\n");
      ready = proc.wait_for_ready_read(2000);
      proc.read_all_output(output);
      completed.store(true, std::memory_order_release);
    });

    proc.start("/bin/sh", {"-c", "printf A; read line; printf B; read line"});

    const bool callback_completed =
        common_test::wait_until([&]() { return completed.load(std::memory_order_acquire); }, 3000ms);
    CHECK(callback_completed);

    if (callback_completed) {
      CHECK(ready);
      CHECK_EQ(output, "B");
      CHECK(proc.is_running());
    }

    proc.close_write_channel();
    CHECK(proc.wait_for_finished(3000));
    proc.close();
  }

  TEST_CASE("wait_for_ready_read pumps output while the monitor callback is blocked") {
    Process proc;
    std::atomic<bool> entered{false};
    std::atomic<bool> blocked{false};
    std::atomic<bool> released{false};
    proc.register_ready_read_stdout_callback([&]() {
      if (entered.exchange(true)) {
        return;
      }

      std::string first;
      proc.read_all_output(first);
      blocked.store(true, std::memory_order_release);
      common_test::wait_until([&]() { return released.load(std::memory_order_acquire); }, 5000ms);
    });

    proc.start("/bin/sh", {"-c", "printf A; read line; printf B; read line"});

    const bool callback_blocked =
        common_test::wait_until([&]() { return blocked.load(std::memory_order_acquire); }, 3000ms);
    CHECK(callback_blocked);

    if (callback_blocked) {
      CHECK_EQ(proc.write("next\n"), 5U);
      CHECK(proc.wait_for_ready_read(2000));
      std::string output;
      CHECK(proc.read_all_output(output));
      CHECK_EQ(output, "B");
    }

    released.store(true, std::memory_order_release);
    proc.close_write_channel();
    CHECK(proc.wait_for_finished(3000));
    proc.close();
  }

  TEST_CASE("wait_for_started covers starting-state timeout and infinite wait") {
    Process proc;
    proc.set_process_mode(Process::kForwardedMode);

    std::thread infinite_waiter;
    std::atomic_bool infinite_wait_started{false};
    std::atomic_bool infinite_wait_result{false};
    bool timed_wait_result = true;

    proc.register_state_changed_callback([&](Process::State state) {
      if (state != Process::kStartingState) {
        return;
      }

      infinite_waiter = std::thread([&] {
        infinite_wait_started.store(true, std::memory_order_release);
        infinite_wait_result.store(proc.wait_for_started(Process::kInfinite), std::memory_order_release);
      });

      REQUIRE(common_test::wait_until([&] { return infinite_wait_started.load(std::memory_order_acquire); }, 500ms));
      timed_wait_result = proc.wait_for_started(1);
    });

    proc.start("/bin/true");
    REQUIRE(proc.wait_for_finished(3000));

    if (infinite_waiter.joinable()) {
      infinite_waiter.join();
    }

    CHECK_FALSE(timed_wait_result);
    CHECK(infinite_wait_result.load(std::memory_order_acquire));
  }

  TEST_CASE("child process ignores SIGTERM until killed") {
    if (Utils::get_env("VLINK_PROCESS_IGNORE_TERM_CHILD") != "1") {
      return;
    }

    std::signal(SIGTERM, [](int) {});
    std::cout << "ready" << std::endl;
    const auto deadline = std::chrono::steady_clock::now() + 30s;

    while (std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(50ms);
    }

    std::_Exit(0);
  }

  TEST_CASE("a child ignoring SIGTERM requires a forced close") {
    Process proc;
    proc.set_process_mode(Process::kSeparateMode);
    proc.set_inherit_environment(true);
    proc.set_environment({{"VLINK_PROCESS_IGNORE_TERM_CHILD", "1"}});

    proc.start(Utils::get_app_path(),
               {"--test-suite=base-Process", "--test-case=child process ignores SIGTERM until killed", "--no-version"});
    REQUIRE(proc.wait_for_started(3000));
    REQUIRE(proc.wait_for_ready_read(Process::kDefaultExecuteTimeoutMs));

    proc.close(false);
    CHECK(proc.is_running());
    proc.close(true);
    CHECK_FALSE(proc.is_running());
  }

  TEST_CASE("wait_for_ready_read detects new output even when existing buffered output is consumed") {
    Process proc;
    proc.set_process_mode(Process::kSeparateMode);
    bool second_ready = false;
    std::mutex consumed_mtx;
    std::string consumed;

    proc.register_state_changed_callback([&](Process::State state) {
      if (state == Process::kRunningState) {
        while (proc.bytes_available_stdout() < 21u) {
          REQUIRE(proc.wait_for_ready_read(2000));
        }

        proc.register_ready_read_stdout_callback([&]() {
          std::string chunk;
          (void)proc.read_all_output(chunk);
          std::lock_guard lock(consumed_mtx);
          consumed += chunk;
        });
        REQUIRE_EQ(proc.write("go\n", 2000), 3u);
        second_ready = proc.wait_for_ready_read(2000);
      }
    });

    proc.start("/bin/sh", {"-c", "printf 'initial_buffer_bytes\\n'; read line; printf 'x\\n'"});
    REQUIRE(proc.wait_for_finished(3000));
    proc.close();
    CHECK(second_ready);
    CHECK_EQ(consumed, "initial_buffer_bytes\nx\n");
  }

#endif
}

// NOLINTEND
