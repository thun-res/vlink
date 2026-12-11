#
# Copyright (C) 2026 by Thun Lu. All rights reserved.
#

cmake_minimum_required(VERSION 3.15...3.31)

project(example_launcher_seamless_switch LANGUAGES CXX)

include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/example_standalone.cmake")

if(NOT TARGET vlink::launcher_api)
  find_package(vlink QUIET COMPONENTS ALL launcher_api)
endif()
if(NOT TARGET vlink::launcher_api)
  message(FATAL_ERROR "Can not find_package for vlink (launcher_api).")
endif()

add_library(launcher_switch_module SHARED plugin.cc)
target_link_libraries(launcher_switch_module PRIVATE vlink::launcher_api vlink::all)

add_executable(example_launcher_switch_standalone standalone.cc)
target_link_libraries(example_launcher_switch_standalone PRIVATE vlink::launcher_api vlink::all)

include(GNUInstallDirs)
install(
  TARGETS launcher_switch_module
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(TARGETS example_launcher_switch_standalone RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
