#
# Copyright (C) 2026 by Thun Lu. All rights reserved.
#

cmake_minimum_required(VERSION 3.15...3.31)

project(example_launcher_robot_stack LANGUAGES CXX)

include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/example_standalone.cmake")

if(NOT TARGET vlink::launcher_server)
  find_package(vlink QUIET COMPONENTS launcher_server)
endif()
if(NOT TARGET vlink::launcher_server)
  message(FATAL_ERROR "Can not find_package for vlink (launcher_server).")
endif()

add_executable(example_launcher_ops_client ops_client.cc)
target_link_libraries(example_launcher_ops_client PRIVATE vlink::launcher_server)

include(GNUInstallDirs)
install(TARGETS example_launcher_ops_client RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
