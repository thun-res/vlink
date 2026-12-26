#
# Copyright (C) 2026 by Thun Lu. All rights reserved.
#

cmake_minimum_required(VERSION 3.15...3.31)

project(examples_plugin)

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/example_standalone.cmake")

add_subdirectory(plugin_basic)
