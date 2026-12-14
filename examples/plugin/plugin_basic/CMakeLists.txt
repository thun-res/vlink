#
# Copyright (C) 2026 by Thun Lu. All rights reserved.
#

cmake_minimum_required(VERSION 3.15...3.31)

project(example_plugin_basic LANGUAGES CXX)

include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/example_standalone.cmake")

include(GNUInstallDirs)

if(NOT TARGET vlink::all)
  find_package(vlink QUIET COMPONENTS all)
endif()
if(NOT TARGET vlink::all)
  message(FATAL_ERROR "Can not find_package for vlink.")
endif()

# --- Plugin shared library (greeter_plugin.so) ---
add_library(greeter_plugin SHARED greeter_plugin.cc)
target_link_libraries(greeter_plugin vlink::all)
# Place .so alongside the executable so the default search path finds it. LIBRARY_OUTPUT_DIRECTORY controls .so on
# Linux; RUNTIME_OUTPUT_DIRECTORY controls .dll on Windows.
set_target_properties(
  greeter_plugin PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}
                            RUNTIME_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}
)
foreach(OUTPUTCONFIG DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
  if(DEFINED CMAKE_RUNTIME_OUTPUT_DIRECTORY_${OUTPUTCONFIG})
    set(_plugin_runtime_output_dir ${CMAKE_RUNTIME_OUTPUT_DIRECTORY_${OUTPUTCONFIG}})
  else()
    set(_plugin_runtime_output_dir ${CMAKE_RUNTIME_OUTPUT_DIRECTORY})
  endif()
  set_target_properties(
    greeter_plugin PROPERTIES LIBRARY_OUTPUT_DIRECTORY_${OUTPUTCONFIG} ${_plugin_runtime_output_dir}
                              RUNTIME_OUTPUT_DIRECTORY_${OUTPUTCONFIG} ${_plugin_runtime_output_dir}
  )
endforeach()

# --- Host executable ---
add_executable(${PROJECT_NAME} plugin_basic.cc)
target_link_libraries(${PROJECT_NAME} vlink::all)

install(
  TARGETS ${PROJECT_NAME} greeter_plugin
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
