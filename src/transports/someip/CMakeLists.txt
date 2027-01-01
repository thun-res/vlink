#
# Copyright (C) 2027 by Thun Lu. All rights reserved.
#

set(VLINK_MODULE_NAME someip)
set(VLINK_MODULE_IMPORT_ALL FALSE)
set(VLINK_MODULE_PACKAGE opensomeip)

project(vlink-${VLINK_MODULE_NAME} LANGUAGES CXX)

# options
option(SKIP_SOMEIP "Skip someip transport" OFF)

if(SKIP_SOMEIP)
  message(STATUS "Skip someip transport")
  return()
endif()

# requires
if(NOT TARGET opensomeip::opensomeip)
  find_package(${VLINK_MODULE_PACKAGE} 0.2.2 CONFIG QUIET)
endif()

if(NOT TARGET opensomeip::opensomeip)
  message(STATUS "Ignore someip transport")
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
target_link_libraries(${PROJECT_NAME} PRIVATE opensomeip::opensomeip)
target_link_libraries(${PROJECT_NAME} PRIVATE $<BUILD_INTERFACE:thirdparty::json>)
vlink_target_system_includes_from(${PROJECT_NAME} opensomeip::opensomeip)
target_compile_definitions(
  ${PROJECT_NAME}
  PRIVATE "${VLINK_LIB_DEFINES}"
  PUBLIC "VLINK_SUPPORT_SOMEIP"
)
if(WIN32)
  target_compile_definitions(${PROJECT_NAME} PRIVATE "NOMINMAX" "WIN32_LEAN_AND_MEAN" "NOGDI")
  target_link_libraries(${PROJECT_NAME} PRIVATE ws2_32)
endif()
if(QNX OR CMAKE_SYSTEM_NAME STREQUAL "QNX")
  target_link_libraries(${PROJECT_NAME} PRIVATE socket)
endif()

# etc
if(EXISTS ${PROJECT_SOURCE_DIR}/etc)
  add_custom_command(
    TARGET ${PROJECT_NAME}
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${PROJECT_SOURCE_DIR}/etc/
            ${CMAKE_BINARY_DIR}/output/${BUILD_CONFIG_DIR}/${PROJECT_NAME}/
  )
  install(DIRECTORY ${PROJECT_SOURCE_DIR}/etc/ DESTINATION ${INSTALL_CONFIG_DIR}/${PROJECT_NAME}/)
endif()

# export
vlink_export(${PROJECT_NAME} ${PROJECT_NAME} ${PROJECT_NAMESPACE} ${CMAKE_PROJECT_VERSION})
