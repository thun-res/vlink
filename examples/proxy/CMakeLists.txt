#
# Copyright (C) 2026 by Thun Lu. All rights reserved.
#

cmake_minimum_required(VERSION 3.15...3.31)

project(examples_proxy)

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/example_standalone.cmake")

if(NOT TARGET vlink)
  find_package(vlink QUIET COMPONENTS proxy_api)
endif()

if(TARGET vlink::proxy_api)
  add_subdirectory(proxy_api_basic)
endif()
