#
# Copyright (C) 2027 by Thun Lu. All rights reserved.
#

project(vlink-test)

# src
file(GLOB_RECURSE PROJECT_HDRS CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/*.h)
file(
  GLOB_RECURSE PROJECT_SRCS CONFIGURE_DEPENDS
  RELATIVE "${PROJECT_SOURCE_DIR}"
  "*.cc" "*.cxx"
)
list(FILTER PROJECT_SRCS EXCLUDE REGEX "^launcher/")
list(REMOVE_ITEM PROJECT_SRCS base/clock_plugin.cc)
if(ENABLE_LAUNCHER AND TARGET vlink::launcher_server)
  list(APPEND PROJECT_SRCS launcher/launcher_test.cc launcher/launcher_cli_test.cc launcher/launcher_manifest_test.cc)
endif()
add_executable(${PROJECT_NAME} ${PROJECT_HDRS} ${PROJECT_SRCS})
target_link_libraries(${PROJECT_NAME} PRIVATE vlink::vlink vlink::all)
target_link_libraries(${PROJECT_NAME} PRIVATE thirdparty::doctest thirdparty::json)
target_compile_definitions(${PROJECT_NAME} PRIVATE "DOCTEST_CONFIG_USE_STD_HEADERS")
set_target_properties(${PROJECT_NAME} PROPERTIES CXX_CLANG_TIDY "")

if(BUILD_SHARED_LIBS)
  add_library(vlink_test_clock SHARED base/clock_plugin.cc)
  target_link_libraries(vlink_test_clock PRIVATE vlink::vlink)
  add_dependencies(${PROJECT_NAME} vlink_test_clock)
  install(
    TARGETS vlink_test_clock
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  )
endif()

if(MSVC)
  target_compile_options(${PROJECT_NAME} PRIVATE /bigobj)
endif()

if(WIN32)
  target_link_libraries(${PROJECT_NAME} PRIVATE ws2_32)
  if(EXISTS ${CMAKE_SOURCE_DIR}/packup/ico/vlink-cmd.rc)
    target_sources(${PROJECT_NAME} PRIVATE ${CMAKE_SOURCE_DIR}/packup/ico/vlink-cmd.rc)
  endif()
endif()
if(QNX OR CMAKE_SYSTEM_NAME STREQUAL "QNX")
  target_link_libraries(${PROJECT_NAME} PRIVATE socket)
endif()

if(ENABLE_SQLITE)
  target_compile_definitions(${PROJECT_NAME} PRIVATE "VLINK_TEST_SUPPORT_SQLITE")
  if(TARGET SQLite3::SQLite3)
    target_link_libraries(${PROJECT_NAME} PRIVATE SQLite3::SQLite3)
  else()
    target_link_libraries(${PROJECT_NAME} PRIVATE SQLite::SQLite3)
  endif()
endif()

if(ENABLE_SECURITY)
  target_compile_definitions(${PROJECT_NAME} PRIVATE "VLINK_TEST_SUPPORT_SECURITY")
  if(TARGET OpenSSL::Crypto)
    target_link_libraries(${PROJECT_NAME} PRIVATE OpenSSL::Crypto)
  endif()
endif()

if(ENABLE_LAUNCHER AND TARGET vlink::launcher_server)
  add_dependencies(${PROJECT_NAME} vlink-launcher)
  target_link_libraries(${PROJECT_NAME} PRIVATE vlink::launcher_server thirdparty::bitsery)
  target_compile_definitions(${PROJECT_NAME} PRIVATE "VLINK_LAUNCHER_BIN=\"$<TARGET_FILE_NAME:vlink-launcher>\"")
  if(BUILD_SHARED_LIBS
     AND TARGET vlink::intra
     AND (TARGET vlink::dds
          OR TARGET vlink::ddsc
          OR TARGET vlink::ddsr
          OR TARGET vlink::zenoh
          OR TARGET vlink::shm2
         )
  )
    if(NOT TARGET launcher_switch_module)
      add_library(launcher_switch_module SHARED "${CMAKE_SOURCE_DIR}/examples/launcher/seamless_switch/plugin.cc")
      target_link_libraries(launcher_switch_module PRIVATE vlink::launcher_api vlink::all)
      install(
        TARGETS launcher_switch_module
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
      )
    endif()
    add_dependencies(${PROJECT_NAME} launcher_switch_module)
    target_compile_definitions(${PROJECT_NAME} PRIVATE "VLINK_TEST_LAUNCHER_MODULE")
  endif()
endif()

# test
set(_VLINK_TEST_SUITES "")
set(_VLINK_TRANSPORT_TEST_SUITES "")
foreach(_SRC IN LISTS PROJECT_SRCS)
  get_filename_component(_SRC_NAME "${_SRC}" NAME_WE)
  string(REGEX REPLACE "_test$" "" _SRC_NAME "${_SRC_NAME}")
  string(REGEX REPLACE "_transport$" "" _SRC_NAME "${_SRC_NAME}")
  if(_SRC_NAME STREQUAL "intra_data")
    set(_SRC_NAME intra)
  elseif(_SRC_NAME STREQUAL "coroutine" AND NOT ENABLE_CXX_STD_20)
    continue()
  endif()
  if(EXISTS "${CMAKE_SOURCE_DIR}/src/transports/${_SRC_NAME}/CMakeLists.txt")
    if(NOT "${PROJECT_NAMESPACE}${_SRC_NAME}" IN_LIST VLINK_LIBRARIES)
      continue()
    endif()
  endif()
  file(STRINGS ${_SRC} _SUITE_LINES REGEX "TEST_SUITE\\(\"[^\"]+\"\\)")
  foreach(_LINE IN LISTS _SUITE_LINES)
    string(REGEX REPLACE ".*TEST_SUITE\\(\"([^\"]+)\"\\).*" "\\1" _SUITE_NAME "${_LINE}")
    if(_SUITE_NAME AND NOT _SUITE_NAME MATCHES "^[ \t]*$")
      list(APPEND _VLINK_TEST_SUITES "${_SUITE_NAME}")
    endif()
  endforeach()
endforeach()
list(REMOVE_DUPLICATES _VLINK_TEST_SUITES)
list(SORT _VLINK_TEST_SUITES)
foreach(_SUITE IN LISTS _VLINK_TEST_SUITES)
  add_test(NAME "${_SUITE}" COMMAND ${PROJECT_NAME} "--test-suite=${_SUITE}" "--no-intro=1")
  if(_SUITE MATCHES "^([^-]+)-")
    set(_SUITE_TRANSPORT "${CMAKE_MATCH_1}")
    if("${PROJECT_NAMESPACE}${_SUITE_TRANSPORT}" IN_LIST VLINK_LIBRARIES)
      list(APPEND _VLINK_TRANSPORT_TEST_SUITES "${_SUITE}")
    endif()
  elseif(_SUITE STREQUAL "launcher")
    list(APPEND _VLINK_TRANSPORT_TEST_SUITES "${_SUITE}")
  endif()
endforeach()
if(NOT _VLINK_TEST_SUITES)
  add_test(NAME ${PROJECT_NAME} COMMAND ${PROJECT_NAME})
  set(_VLINK_TEST_SUITES ${PROJECT_NAME})
endif()

set(_VLINK_TEST_ENV "VLINK_DDS_IP=127.0.0.1")
if(UNIX AND NOT APPLE)
  set(_VLINK_TEST_LIBRARY_PATH LD_LIBRARY_PATH)
elseif(APPLE)
  set(_VLINK_TEST_LIBRARY_PATH DYLD_LIBRARY_PATH)
endif()
if(_VLINK_TEST_LIBRARY_PATH)
  if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.22)
    set_tests_properties(
      ${_VLINK_TEST_SUITES}
      PROPERTIES ENVIRONMENT_MODIFICATION
                 "${_VLINK_TEST_LIBRARY_PATH}=path_list_prepend:${CMAKE_LIBRARY_OUTPUT_DIRECTORY}"
    )
  else()
    list(APPEND _VLINK_TEST_ENV
         "${_VLINK_TEST_LIBRARY_PATH}=${CMAKE_LIBRARY_OUTPUT_DIRECTORY}:$ENV{${_VLINK_TEST_LIBRARY_PATH}}"
    )
  endif()
endif()
set_tests_properties(${_VLINK_TEST_SUITES} PROPERTIES ENVIRONMENT "${_VLINK_TEST_ENV}")

if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.16)
  set_tests_properties(
    ${_VLINK_TEST_SUITES} PROPERTIES SKIP_REGULAR_EXPRESSION
                                     "(^|\n)\\[doctest\\] test cases: +0 +\\| +0 passed +\\| +0 failed"
  )
endif()

if(TEST launcher)
  set_tests_properties(launcher PROPERTIES TIMEOUT 300)
endif()

if(TEST extension-Security AND CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
  set_tests_properties(extension-Security PROPERTIES TIMEOUT 360)
endif()

if(_VLINK_TRANSPORT_TEST_SUITES)
  set_tests_properties(${_VLINK_TRANSPORT_TEST_SUITES} PROPERTIES RESOURCE_LOCK vlink_transport)
endif()

# requires
if(TARGET vlink-dds)
  foreach(_CLI IN ITEMS eproto efbs)
    if(TARGET vlink-${_CLI})
      add_dependencies(${PROJECT_NAME} vlink-${_CLI})
      string(TOUPPER "${_CLI}" _CLI_NAME)
      set_property(
        SOURCE dds_test.cc
        APPEND
        PROPERTY COMPILE_DEFINITIONS "VLINK_${_CLI_NAME}_BIN=\"$<TARGET_FILE_NAME:vlink-${_CLI}>\""
      )
    endif()
  endforeach()

  if(NOT TARGET fastcdr)
    find_package(fastcdr CONFIG QUIET)
  endif()
  if(TARGET fastcdr)
    target_link_libraries(${PROJECT_NAME} PRIVATE fastcdr)
    target_compile_definitions(${PROJECT_NAME} PRIVATE "VLINK_SUPPORT_CDR")
  endif()
endif()

if(NOT Protobuf_FOUND)
  find_package(Protobuf CONFIG QUIET)
endif()

if(NOT flatbuffers_FOUND)
  find_package(flatbuffers CONFIG QUIET)
endif()

if(Protobuf_FOUND)
  file(GLOB IDL_SRCS CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/idl/*.proto)
  vlink_generate_cpp(TARGET sample_gen_protobuf PROTO ${IDL_SRCS})
  target_link_libraries(${PROJECT_NAME} PRIVATE sample_gen_protobuf)
  vlink_target_system_includes_from(${PROJECT_NAME} protobuf::libprotobuf)
  target_compile_definitions(${PROJECT_NAME} PRIVATE "VLINK_TEST_SUPPORT_PROTOBUF")
elseif(TARGET vlink-dds AND TARGET vlink-eproto)
  target_link_libraries(${PROJECT_NAME} PRIVATE protobuf::libprotobuf)
  vlink_target_system_includes_from(${PROJECT_NAME} protobuf::libprotobuf)
endif()

if(flatbuffers_FOUND)
  file(GLOB IDL_SRCS CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/idl/*.fbs)
  vlink_generate_cpp(TARGET sample_gen_flatbuffers FBS ${IDL_SRCS})
  target_link_libraries(${PROJECT_NAME} PRIVATE sample_gen_flatbuffers)
  vlink_target_system_includes_from(${PROJECT_NAME} flatbuffers::flatbuffers)
  vlink_target_system_includes_from(${PROJECT_NAME} flatbuffers::flatbuffers_shared)
  target_compile_definitions(${PROJECT_NAME} PRIVATE "VLINK_TEST_SUPPORT_FLATBUFFERS")
endif()

# install
install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
