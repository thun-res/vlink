#
# Copyright (C) 2026 by Thun Lu. All rights reserved.
#

cmake_minimum_required(VERSION 3.15...3.31)

project(example_c_pubsub LANGUAGES C)

include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/example_standalone.cmake")

if(NOT TARGET vlink::c_api)
  find_package(vlink QUIET COMPONENTS c_api)
endif()
if(NOT TARGET vlink::c_api)
  message(FATAL_ERROR "Can not find_package for vlink c_api.")
endif()

add_executable(${PROJECT_NAME} c_pubsub.c)

if(TARGET vlink::vlink-c_api)
  get_target_property(_c_api_definitions vlink::vlink-c_api INTERFACE_COMPILE_DEFINITIONS)
else()
  get_target_property(_c_api_definitions vlink::c_api INTERFACE_COMPILE_DEFINITIONS)
endif()
if(_c_api_definitions MATCHES "VLINK_C_API_LIBRARY_STATIC")
  enable_language(CXX)
  set_target_properties(${PROJECT_NAME} PROPERTIES LINKER_LANGUAGE CXX)
endif()

target_link_libraries(${PROJECT_NAME} vlink::c_api)

install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
