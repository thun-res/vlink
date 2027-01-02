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

#include "./base/terminal_stream.h"

#if defined(__unix__) && !defined(__CYGWIN__)

#include <doctest/doctest.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <ostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "../common_test.h"

TEST_SUITE("base-TerminalStream") {
  TEST_CASE("init is idempotent and sets is_initialized") {
    TerminalStream& ts = TerminalStream::get();
    CHECK_EQ(&ts, &VLINK_TERM_OUT);
    CHECK_EQ(TerminalStream::kDefaultBufferSize, 1024u * 1024u);

    std::vector<std::thread> threads;
    threads.reserve(8);

    for (int i = 0; i < 8; ++i) {
      threads.emplace_back([&ts]() { ts.init(); });
    }

    for (auto& thread : threads) {
      thread.join();
    }

    CHECK(ts.is_initialized());
    (void)ts.is_tty();
  }

  TEST_CASE("formatted output supports chaining, numeric boundaries and explicit flushing") {
    auto& ts = TerminalStream::get();
    ts.flush();
    const char* null_str = nullptr;
    auto& result = ts << 'X' << null_str << "text" << std::string("string") << std::string_view("view");
    CHECK_EQ(&result, &ts);
    ts << true << false;
    ts << int16_t{-7} << uint16_t{7} << 42 << -999 << 0 << 100u << 123456L << 123456UL;
    ts << std::numeric_limits<int>::min() << std::numeric_limits<int>::max();
    ts << 9876543210LL << 18446744073709551615ULL;
    ts << std::numeric_limits<long long>::min() << std::numeric_limits<long long>::max();
    ts << 3.14f << 2.718281828 << 1.41421356237L;
    ts << static_cast<void*>(&ts) << static_cast<const void*>(nullptr) << TerminalStream::endl;
    ts.write_raw("ignored", 0);
    ts.write_raw("raw", 3);
    ts << TerminalStream::flush_manip << std::endl;
    ts.flush();
  }

  TEST_CASE("std flush does not append a newline while other standard manipulators retain old behavior") {
    TerminalStream& ts = TerminalStream::get();
    ts.flush();

    int pipe_fds[2] = {-1, -1};

    if (::pipe(pipe_fds) != 0) {
      FAIL("pipe failed");
      return;
    }

    pid_t child = ::fork();

    if (child < 0) {
      ::close(pipe_fds[0]);
      ::close(pipe_fds[1]);
      FAIL("fork failed");
      return;
    }

    if (child == 0) {
      ::close(pipe_fds[0]);

      if (::dup2(pipe_fds[1], STDOUT_FILENO) != STDOUT_FILENO) {
        std::_Exit(2);
      }

      ::close(pipe_fds[1]);

      ts << "flush" << std::flush;
      ts << "ends" << std::ends;
      std::_Exit(0);
    }

    ::close(pipe_fds[1]);

    std::string output;
    char buffer[32] = {};

    while (true) {
      const ssize_t size = ::read(pipe_fds[0], buffer, sizeof(buffer));

      if (size > 0) {
        output.append(buffer, static_cast<size_t>(size));
      } else if (size == 0) {
        break;
      } else if (errno != EINTR) {
        FAIL("read failed");
        break;
      }
    }

    ::close(pipe_fds[0]);

    int status = 0;
    REQUIRE_EQ(::waitpid(child, &status, 0), child);
    REQUIRE(WIFEXITED(status));
    REQUIRE_EQ(WEXITSTATUS(status), 0);
    CHECK_EQ(output, "flushends\n");
  }

  TEST_CASE("a large write retains new bytes when flushing old bytes would block") {
    const pid_t child = ::fork();
    REQUIRE(child >= 0);

    if (child == 0) {
      int pipe_fds[2];

      if (::pipe(pipe_fds) != 0 || ::fcntl(pipe_fds[1], F_SETFL, O_NONBLOCK) < 0) {
        std::_Exit(2);
      }

      if (::dup2(pipe_fds[1], STDOUT_FILENO) != STDOUT_FILENO) {
        std::_Exit(3);
      }

      ::close(pipe_fds[1]);

      char fill[4096] = {};
      while (::write(STDOUT_FILENO, fill, sizeof(fill)) > 0) {
      }

      if (errno != EAGAIN && errno != EWOULDBLOCK) {
        std::_Exit(4);
      }

      TerminalStream stream;
      const std::string large(TerminalStream::kDefaultBufferSize, 'x');
      stream << "prefix" << large;

      std::FILE* output = std::tmpfile();

      if (output == nullptr || ::dup2(::fileno(output), STDOUT_FILENO) != STDOUT_FILENO) {
        std::_Exit(5);
      }

      ::close(pipe_fds[0]);
      stream.flush();
      std::rewind(output);

      std::string actual(large.size() + 6, '\0');
      const auto size = std::fread(actual.data(), 1, actual.size(), output);
      const bool matches = size == actual.size() && actual == "prefix" + large && std::fgetc(output) == EOF;
      std::fclose(output);
      std::_Exit(matches ? 0 : 6);
    }

    int status = 0;
    REQUIRE_EQ(::waitpid(child, &status, 0), child);
    REQUIRE(WIFEXITED(status));
    CHECK_EQ(WEXITSTATUS(status), 0);
  }
}

#endif  // __unix__ && !__CYGWIN__

// NOLINTEND
