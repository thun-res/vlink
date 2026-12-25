#
# Copyright (C) 2026 by Thun Lu. All rights reserved.
#

project(vlink-launcher_log LANGUAGES CXX)

add_library(${PROJECT_NAME} SHARED launcher_log.cc ../launcher_log.h)
target_link_libraries(${PROJECT_NAME} PRIVATE vlink::vlink vlink::all thirdparty::bitsery)

install(
  TARGETS ${PROJECT_NAME}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT runtime
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT devel
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
          COMPONENT runtime
          NAMELINK_COMPONENT runtime
)
