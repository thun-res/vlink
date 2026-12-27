#
# Copyright (C) 2026 by Thun Lu. All rights reserved.
#

set(VLINK_MODULE_NAME shm)
set(VLINK_MODULE_IMPORT_ALL FALSE)
set(VLINK_MODULE_PACKAGE iceoryx_posh)

project(vlink-${VLINK_MODULE_NAME} LANGUAGES CXX)

# options
option(SKIP_SHM "Skip shm transport" OFF)
option(ENABLE_IOX_ROUDI "Install iox-roudi" OFF)

if(SKIP_SHM)
  message(STATUS "Skip shm transport")
  return()
endif()

# requires
if(NOT TARGET iceoryx_posh::iceoryx_posh)
  find_package(iceoryx CONFIG QUIET)
  find_package(${VLINK_MODULE_PACKAGE} CONFIG QUIET)
endif()

if(ANDROID OR NOT TARGET iceoryx_posh::iceoryx_posh)
  message(STATUS "Ignore shm transport")
  return()
endif()

# vlink-libs
list(APPEND VLINK_LIBRARIES ${PROJECT_NAMESPACE}${VLINK_MODULE_NAME})
set(VLINK_LIBRARIES
    ${VLINK_LIBRARIES}
    PARENT_SCOPE
)

# src
file(GLOB PROJECT_HDRS CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/*.h)
file(GLOB PROJECT_SRCS CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/*.cc)
add_library(${PROJECT_NAME} ${PROJECT_HDRS} ${PROJECT_SRCS})
add_library(${PROJECT_NAMESPACE}${PROJECT_NAME} ALIAS ${PROJECT_NAME})
add_library(${PROJECT_NAMESPACE}${VLINK_MODULE_NAME} ALIAS ${PROJECT_NAME})
target_link_libraries(${PROJECT_NAME} PUBLIC vlink::vlink)
target_link_libraries(${PROJECT_NAME} PRIVATE iceoryx_posh::iceoryx_posh)
vlink_target_system_includes_from(${PROJECT_NAME} iceoryx_posh::iceoryx_posh)
vlink_target_system_includes_from(${PROJECT_NAME} iceoryx_hoofs::iceoryx_hoofs)
vlink_target_system_includes_from(${PROJECT_NAME} iceoryx_hoofs::iceoryx_platform)

if(TARGET iceoryx_posh::iceoryx_posh_roudi AND TARGET iceoryx_posh::iceoryx_posh_config)
  target_link_libraries(${PROJECT_NAME} PRIVATE iceoryx_posh::iceoryx_posh_roudi iceoryx_posh::iceoryx_posh_config)
  target_compile_definitions(${PROJECT_NAME} PRIVATE "VLINK_SUPPORT_SHM_ROUDI")
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_link_options(${PROJECT_NAME} PRIVATE "-Wl,--allow-multiple-definition")
  endif()
endif()

if(WIN32)
  target_link_libraries(${PROJECT_NAME} PRIVATE ws2_32)
endif()

target_compile_definitions(
  ${PROJECT_NAME}
  PRIVATE "${VLINK_LIB_DEFINES}"
  PUBLIC "VLINK_SUPPORT_SHM"
)

# export
vlink_export(${PROJECT_NAME} ${PROJECT_NAME} ${PROJECT_NAMESPACE} ${CMAKE_PROJECT_VERSION})

# iox-roudi
if(ENABLE_IOX_ROUDI)
  if(TARGET iceoryx_posh::iox-roudi)
    set(ROUDI_EXECUTABLE "$<TARGET_FILE:iceoryx_posh::iox-roudi>")
  elseif(iceoryx_PACKAGE_FOLDER_RELEASE)
    set(ROUDI_EXECUTABLE "${iceoryx_PACKAGE_FOLDER_RELEASE}/bin/iox-roudi${CMAKE_EXECUTABLE_SUFFIX}")
  endif()
  if(ROUDI_EXECUTABLE)
    add_custom_command(
      TARGET ${PROJECT_NAME}
      POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${ROUDI_EXECUTABLE}" "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    )
    install(
      PROGRAMS "${ROUDI_EXECUTABLE}"
      DESTINATION ${CMAKE_INSTALL_BINDIR}
      COMPONENT runtime
    )
  endif()
endif()
