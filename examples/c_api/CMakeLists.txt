#
# Copyright (C) 2026 by Thun Lu. All rights reserved.
#

cmake_minimum_required(VERSION 3.15...3.31)

project(examples_c_api)

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/example_standalone.cmake")

if(NOT TARGET vlink)
  find_package(vlink QUIET COMPONENTS c_api)
endif()

if(TARGET vlink::c_api)
  add_subdirectory(c_pubsub)
else()
  message(STATUS "Skip C API examples (vlink::c_api not available).")
endif()
