#
# Copyright (C) 2026 by Thun Lu. All rights reserved.
#

cmake_minimum_required(VERSION 3.15...3.31)

project(example_launcher_watchdog_daemon LANGUAGES CXX)

include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/example_standalone.cmake")

if(NOT TARGET vlink::launcher_server)
  find_package(vlink QUIET COMPONENTS launcher_api launcher_server)
endif()
if(NOT TARGET vlink::launcher_server)
  message(FATAL_ERROR "Can not find_package for vlink (launcher_server).")
endif()

add_executable(example_launcher_watchdog_service daemon_service.cc)
target_link_libraries(example_launcher_watchdog_service PRIVATE vlink::launcher_api vlink::vlink)

add_executable(example_launcher_watchdog_demo supervisor_demo.cc)
target_link_libraries(example_launcher_watchdog_demo PRIVATE vlink::launcher_server vlink::vlink)
add_dependencies(example_launcher_watchdog_demo example_launcher_watchdog_service)

include(GNUInstallDirs)
install(TARGETS example_launcher_watchdog_service example_launcher_watchdog_demo
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
