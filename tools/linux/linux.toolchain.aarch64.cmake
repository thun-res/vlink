if(DEFINED ENV{OE_CMAKE_TOOLCHAIN_FILE})
  include($ENV{OE_CMAKE_TOOLCHAIN_FILE})
endif()

set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(_vkit_native_arm FALSE)
if("$ENV{VKIT_HOST_PLATFORM}" STREQUAL "$ENV{VKIT_PLATFORM}" AND "$ENV{VKIT_HOST_PLATFORM}" MATCHES
                                                                 "^(linux|freebsd)-aarch64$"
)
  set(_vkit_native_arm TRUE)
endif()
if(NOT "$ENV{CROSS_COMPILE_PREFIX}" STREQUAL "")
  set(CMAKE_C_COMPILER $ENV{CROSS_COMPILE_PREFIX}gcc)
  set(CMAKE_CXX_COMPILER $ENV{CROSS_COMPILE_PREFIX}g++)
elseif(
  NOT _vkit_native_arm
  AND NOT CMAKE_C_COMPILER
  AND NOT CMAKE_CXX_COMPILER
  AND "$ENV{CC}" STREQUAL ""
  AND "$ENV{CXX}" STREQUAL ""
)
  message(FATAL_ERROR "linux-aarch64 requires a cross compiler. Set CROSS_COMPILE_PREFIX or CC and CXX.")
endif()

if(_vkit_native_arm)
  set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM BOTH)
  set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY BOTH)
  set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE BOTH)
  set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE BOTH)
else()
  set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
  set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
  set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
  set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
endif()
unset(_vkit_native_arm)

include(${CMAKE_CURRENT_LIST_DIR}/linux.toolchain.common.cmake)
