#
# Copyright (C) 2027 by Thun Lu. All rights reserved.
#

cmake_minimum_required(VERSION 3.15...3.31)

project(examples_base LANGUAGES CXX)

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/example_standalone.cmake")

add_subdirectory(bytes_basic)
add_subdirectory(logger_basic)
add_subdirectory(message_loop_basic)
add_subdirectory(time_synchronizer)
add_subdirectory(timer)
