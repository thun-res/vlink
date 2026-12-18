#
# Copyright (C) 2026 by Thun Lu. All rights reserved.
#

cmake_minimum_required(VERSION 3.15...3.31)

project(examples_launcher LANGUAGES CXX)

if(NOT TARGET vlink AND NOT TARGET vlink::launcher_server)
  find_package(vlink QUIET COMPONENTS ALL launcher_api launcher_server)
endif()

if(TARGET vlink::launcher_api)
  add_subdirectory(seamless_switch)

  if(ENABLE_CXX_STD_20)
    add_executable(example_launcher_routine_bench routine_bench.cc)
    target_link_libraries(example_launcher_routine_bench PRIVATE vlink::launcher_api vlink::all)
  endif()
endif()

if(TARGET vlink::launcher_server)
  add_subdirectory(deterministic_pipeline)
  add_subdirectory(watchdog_daemon)
  add_subdirectory(robot_stack)
endif()
