#
# Copyright (C) 2026 by Thun Lu. All rights reserved.
#

cmake_minimum_required(VERSION 3.15...3.31)

project(example_launcher_deterministic_pipeline LANGUAGES CXX)

include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/example_standalone.cmake")

if(NOT TARGET vlink::launcher_server)
  find_package(vlink QUIET COMPONENTS ALL launcher_api launcher_server)
endif()
if(NOT TARGET vlink::launcher_server)
  message(FATAL_ERROR "Can not find_package for vlink (launcher_server).")
endif()

add_library(launcher_pipeline_module SHARED plugin.cc)
target_link_libraries(launcher_pipeline_module PRIVATE vlink::launcher_api vlink::all)

add_executable(example_launcher_pipeline main.cc)
add_dependencies(example_launcher_pipeline launcher_pipeline_module)
target_link_libraries(example_launcher_pipeline PRIVATE vlink::launcher_server vlink::all)

include(GNUInstallDirs)
install(
  TARGETS launcher_pipeline_module example_launcher_pipeline
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
