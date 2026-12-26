#
# Copyright (C) 2026 by Thun Lu. All rights reserved.
#

cmake_minimum_required(VERSION 3.15...3.31)

project(vlink-samples)

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/example_standalone.cmake")

add_subdirectory(helloworld)
add_subdirectory(dds_dynamic)
# add_subdirectory(dds_idl)
add_subdirectory(ddsc_proto)
add_subdirectory(pub_sub_fbs)
add_subdirectory(someip_flat)
add_subdirectory(shm_raw)
add_subdirectory(fdbus_proto)
add_subdirectory(ping_pong)
