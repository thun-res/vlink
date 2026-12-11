#
# Copyright (C) 2026 by Thun Lu. All rights reserved.
#

cmake_minimum_required(VERSION 3.15...3.31)

project(examples_launcher LANGUAGES CXX)

if(NOT TARGET vlink)
  include(GNUInstallDirs)
  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/output/bin)
  set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/output/lib)
  set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/output/lib)
  if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Release")
  endif()
endif()

if(NOT TARGET vlink::launcher_api)
  find_package(vlink QUIET COMPONENTS ALL launcher_api launcher_server)
endif()

if(TARGET vlink::launcher_api)
  add_subdirectory(seamless_switch)
endif()

if(TARGET vlink::launcher_server)
  add_subdirectory(deterministic_pipeline)
  add_subdirectory(watchdog_daemon)
  add_subdirectory(robot_stack)
endif()
