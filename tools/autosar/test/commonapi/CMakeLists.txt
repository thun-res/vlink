cmake_minimum_required(VERSION 3.16)
project(vlink_commonapi_interop LANGUAGES CXX)

find_package(Python3 COMPONENTS Interpreter REQUIRED)
find_package(vlink-someip CONFIG REQUIRED)
find_package(CommonAPI 3.2 CONFIG REQUIRED)
find_package(CommonAPI-SomeIP 3.2 CONFIG REQUIRED)
find_package(vsomeip3 CONFIG REQUIRED)

find_program(CORE_GENERATOR commonapi-core-generator-linux-x86_64)
find_program(SOMEIP_GENERATOR commonapi-someip-generator-linux-x86_64)
if(NOT CORE_GENERATOR OR NOT SOMEIP_GENERATOR)
  message(FATAL_ERROR "Set CORE_GENERATOR and SOMEIP_GENERATOR to the CommonAPI generator executables")
endif()

set(AUTOSAR_R25_11_XSD "" CACHE FILEPATH "Official AUTOSAR_00054.xsd for input validation")
set(INTEROP_PROFILES
    "baseline;mixed;le8;lewide;utf16be;utf16le;bulk;aligned;bewide;packed"
    CACHE STRING "Deployment profiles"
)
set_property(GLOBAL APPEND PROPERTY JOB_POOLS interop_generators=1)
enable_testing()
foreach(profile IN LISTS INTEROP_PROFILES)
  set(out "${CMAKE_CURRENT_BINARY_DIR}/${profile}")
  set(gen "${out}/generated")
  set(model "${out}/model")
  set(binding "${gen}/v1/interop/MatrixSomeIP")
  set(converter "${CMAKE_CURRENT_SOURCE_DIR}/../../arxml_to_vlink_someip.py")
  set(schema_args)
  if(AUTOSAR_R25_11_XSD)
    list(APPEND schema_args --schema "${AUTOSAR_R25_11_XSD}")
  endif()
  add_custom_command(
    OUTPUT "${gen}/matrix_payload.h" "${gen}/vehicle_payload.h" "${binding}Deployment.cpp"
           "${binding}Proxy.cpp" "${binding}StubAdapter.cpp" "${gen}/v1/interop/MatrixStubDefault.hpp"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${gen}"
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/profiles.py" "${profile}" "${model}" ${schema_args}
    COMMAND Python3::Interpreter "${converter}" "${model}/matrix.arxml" --prototype
            /Matrix/ServiceInterfaces/MatrixService/SimpleEvent --namespace interop --strict -o "${gen}/matrix_payload.h"
    COMMAND Python3::Interpreter "${converter}" "${model}/vehicle.arxml" --prototype
            /VLink/ServiceInterfaces/VehicleStateService/VehicleStateEvent --namespace interop --strict
            --byte-arrays-as-bytes -o "${gen}/vehicle_payload.h"
    COMMAND "${CORE_GENERATOR}" -data "${out}/core-workspace" -sk -d "${gen}" "${model}/Matrix.fdepl"
    COMMAND "${SOMEIP_GENERATOR}" -data "${out}/someip-workspace" -d "${gen}" "${model}/Matrix.fdepl"
    DEPENDS profiles.py Matrix.fidl Matrix.fdepl ../autosar_r25_11_someip_matrix.arxml ../autosar_r25_11_someip_types.arxml
            "${converter}" ${AUTOSAR_R25_11_XSD}
    JOB_POOL interop_generators
    VERBATIM
  )
  add_executable(vlink_${profile} vlink_peer.cc "${gen}/matrix_payload.h" "${gen}/vehicle_payload.h")
  target_link_libraries(vlink_${profile} PRIVATE vlink::someip)
  if(profile MATCHES "^utf16")
    target_compile_definitions(vlink_${profile} PRIVATE INTEROP_UTF16)
  endif()
  add_executable(commonapi_${profile} commonapi_peer.cc "${binding}Deployment.cpp" "${binding}Proxy.cpp"
                 "${binding}StubAdapter.cpp")
  target_link_libraries(commonapi_${profile} PRIVATE CommonAPI CommonAPI-SomeIP vsomeip3)
  foreach(peer vlink commonapi)
    target_include_directories(${peer}_${profile} PRIVATE "${gen}")
    set_target_properties(${peer}_${profile} PROPERTIES OUTPUT_NAME "${peer}_peer" RUNTIME_OUTPUT_DIRECTORY "${out}"
                          CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    if(profile STREQUAL "bulk")
      target_compile_definitions(${peer}_${profile} PRIVATE INTEROP_BULK)
    endif()
  endforeach()

  set(modes udp tcp event)
  if(profile STREQUAL "baseline")
    list(APPEND modes event_tcp field_rw field_initial oneway vehicle burst rediscover instance_mismatch)
  elseif(profile STREQUAL "lewide" OR profile STREQUAL "bewide")
    list(APPEND modes vehicle)
  elseif(profile STREQUAL "bulk")
    set(modes tcp event_tcp)
  endif()
  foreach(peer vlink commonapi)
    foreach(mode IN LISTS modes)
      add_test(NAME ${profile}_${peer}_server_${mode}
               COMMAND unshare -Urn ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/run_case.py" ${peer} ${mode}
                       "${out}" --profile ${profile})
      set_tests_properties(${profile}_${peer}_server_${mode} PROPERTIES TIMEOUT 40)
    endforeach()
  endforeach()
endforeach()

add_subdirectory(rich)
if(AUTOSAR_CAPI_MODELS)
  add_subdirectory(hello)
endif()
