#
# Copyright (C) 2026 by Thun Lu. All rights reserved.
#

set(VLINK_MODULE_NAME python_api)
set(VLINK_MODULE_IMPORT_ALL TRUE)

project(vlink-${VLINK_MODULE_NAME} LANGUAGES CXX)

if(SKBUILD OR CMAKE_VERSION VERSION_GREATER_EQUAL "3.18")
  find_package(
    Python
    COMPONENTS Interpreter Development.Module
    REQUIRED
  )
else()
  find_package(
    Python
    COMPONENTS Interpreter Development
    REQUIRED
  )
endif()

execute_process(
  COMMAND "${Python_EXECUTABLE}" -m nanobind --cmake_dir
  OUTPUT_VARIABLE nanobind_DIR
  OUTPUT_STRIP_TRAILING_WHITESPACE
  RESULT_VARIABLE nanobind_dir_result
)
if(NOT nanobind_dir_result EQUAL 0 OR nanobind_DIR STREQUAL "")
  message(FATAL_ERROR "Failed to locate nanobind CMake package directory.")
endif()

set(nanobind_DIR
    "${nanobind_DIR}"
    CACHE PATH "Path to the nanobind CMake package" FORCE
)
find_package(nanobind CONFIG REQUIRED PATHS "${nanobind_DIR}" NO_DEFAULT_PATH)

nanobind_add_module(
  _vlink_nanobind
  NB_SUPPRESS_WARNINGS
  vlink_python.cc
  buffer.cc
  ownership.cc
  callbacks.cc
  types.cc
  zerocopy.cc
  logging.cc
  runtime.cc
  process.cc
  utils.cc
  qos.cc
  security.cc
  communication.cc
  discovery.cc
  bag.cc
)

target_link_libraries(_vlink_nanobind PRIVATE vlink::vlink vlink::all)
if(ENABLE_PROXY)
  target_sources(_vlink_nanobind PRIVATE proxy.cc)
  target_link_libraries(_vlink_nanobind PRIVATE vlink::proxy_api vlink::proxy_server)
endif()
if(ENABLE_LAUNCHER)
  target_sources(_vlink_nanobind PRIVATE launcher.cc)
  target_link_libraries(_vlink_nanobind PRIVATE vlink::launcher_api vlink::launcher_server)
endif()

if(SKBUILD)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set_target_properties(_vlink_nanobind PROPERTIES INSTALL_RPATH "$ORIGIN/lib")
  elseif(APPLE)
    set_target_properties(_vlink_nanobind PROPERTIES INSTALL_RPATH "@loader_path/lib")
  endif()
endif()

set(_vlink_python_output_dir "${CMAKE_LIBRARY_OUTPUT_DIRECTORY}/vlink")
set_target_properties(
  _vlink_nanobind
  PROPERTIES CXX_CLANG_TIDY ""
             INTERPROCEDURAL_OPTIMIZATION FALSE
             LIBRARY_OUTPUT_DIRECTORY "${_vlink_python_output_dir}"
             RUNTIME_OUTPUT_DIRECTORY "${_vlink_python_output_dir}"
)
foreach(_vlink_output_cfg Debug Release RelWithDebInfo MinSizeRel)
  string(TOUPPER "${_vlink_output_cfg}" _vlink_output_cfg_u)
  set_target_properties(
    _vlink_nanobind PROPERTIES LIBRARY_OUTPUT_DIRECTORY_${_vlink_output_cfg_u} "${_vlink_python_output_dir}"
                               RUNTIME_OUTPUT_DIRECTORY_${_vlink_output_cfg_u} "${_vlink_python_output_dir}"
  )
endforeach()

configure_file(vlink/__init__.py "${_vlink_python_output_dir}/__init__.py" COPYONLY)

if(SKBUILD)
  set(_vlink_python_install_dir "vlink")
else()
  set(_vlink_python_install_dir "${CMAKE_INSTALL_LIBDIR}/python/vlink")
endif()

install(
  TARGETS _vlink_nanobind
  LIBRARY DESTINATION "${_vlink_python_install_dir}" COMPONENT runtime
  RUNTIME DESTINATION "${_vlink_python_install_dir}" COMPONENT runtime
)

install(
  FILES vlink/__init__.py
  DESTINATION "${_vlink_python_install_dir}"
  COMPONENT runtime
)

if(SKBUILD)
  install(
    FILES _vlink_cli.py
    DESTINATION "."
    COMPONENT runtime
  )
endif()

file(GLOB _vlink_nanobind_licenses "${nanobind_DIR}/../LICENSE" "${nanobind_DIR}/../../nanobind-*.dist-info/LICENSE"
     "${nanobind_DIR}/../../nanobind-*.dist-info/licenses/LICENSE"
)
if(_vlink_nanobind_licenses)
  list(GET _vlink_nanobind_licenses 0 _vlink_nanobind_license)
  install(
    FILES "${_vlink_nanobind_license}"
    DESTINATION "${INSTALL_CONFIG_DIR}/licenses/nanobind"
    COMPONENT runtime
  )
endif()
