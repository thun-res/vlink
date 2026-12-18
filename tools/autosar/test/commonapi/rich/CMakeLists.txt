set(AUTOSAR_CAPI_MODELS "" CACHE PATH "Directory with unmodified AUTOSAR/capi UCM model inputs")
set(gen "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(converter "${CMAKE_CURRENT_SOURCE_DIR}/../../../arxml_to_vlink_someip.py")
set(source_arxml "${CMAKE_CURRENT_SOURCE_DIR}/../../autosar_r25_11_someip_advanced.arxml")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source_arxml}")
file(READ "${source_arxml}" xml)
string(REPLACE "<SIZE-OF-ARRAY-LENGTH-FIELD>2" "<SIZE-OF-ARRAY-LENGTH-FIELD>4" xml "${xml}")
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/advanced.arxml" CONTENT "${xml}")
add_custom_command(
  OUTPUT "${gen}/advanced.h"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${gen}"
  COMMAND Python3::Interpreter "${converter}" "${CMAKE_CURRENT_BINARY_DIR}/advanced.arxml" --strict
          --prototype /Advanced/ServiceInterfaces/AdvancedService/Event --namespace rich -o "${gen}/advanced.h"
  DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/advanced.arxml" "${converter}"
  VERBATIM
)
set(binding "${gen}/v1/interop/ModelsSomeIP")
add_custom_command(
  OUTPUT "${binding}Deployment.cpp" "${binding}Proxy.cpp" "${binding}StubAdapter.cpp"
  COMMAND "${CORE_GENERATOR}" -data "${CMAKE_CURRENT_BINARY_DIR}/core-workspace" -sk -d "${gen}"
          "${CMAKE_CURRENT_SOURCE_DIR}/Models.fdepl"
  COMMAND "${SOMEIP_GENERATOR}" -data "${CMAKE_CURRENT_BINARY_DIR}/someip-workspace" -d "${gen}"
          "${CMAKE_CURRENT_SOURCE_DIR}/Models.fdepl"
  DEPENDS Models.fidl Models.fdepl
  JOB_POOL interop_generators
  VERBATIM
)
add_executable(vlink_models models_peer.cc "${gen}/advanced.h")
target_link_libraries(vlink_models PRIVATE vlink::someip)
add_executable(commonapi_models models_peer.cc "${binding}Deployment.cpp" "${binding}Proxy.cpp" "${binding}StubAdapter.cpp")
target_link_libraries(commonapi_models PRIVATE CommonAPI CommonAPI-SomeIP vsomeip3)
target_compile_definitions(commonapi_models PRIVATE INTEROP_COMMONAPI)

set(modes advanced)
if(AUTOSAR_CAPI_MODELS)
  set(inputs)
  foreach(model common AUTOSAR_MOD_StandardTypes shared_types base_type)
    list(APPEND inputs "${AUTOSAR_CAPI_MODELS}/${model}.arxml")
  endforeach()
  add_custom_command(
    OUTPUT "${gen}/ucm.h"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${gen}"
    COMMAND Python3::Interpreter "${converter}" ${inputs} --strict --namespace rich
            --type /ara/ucm/datatypes/ImplementationDataTypes/SwNameVersionType -o "${gen}/ucm.h"
    DEPENDS ${inputs} "${converter}"
    VERBATIM
  )
  target_sources(vlink_models PRIVATE "${gen}/ucm.h")
  target_compile_definitions(vlink_models PRIVATE INTEROP_UCM)
  list(APPEND modes ucm)
endif()
if(AUTOSAR_R25_11_XSD)
  add_test(NAME advanced_schema COMMAND xmllint --nonet --noout --schema "${AUTOSAR_R25_11_XSD}"
                "${CMAKE_CURRENT_BINARY_DIR}/advanced.arxml")
endif()
foreach(peer vlink commonapi)
  target_include_directories(${peer}_models PRIVATE "${gen}")
  set_target_properties(${peer}_models PROPERTIES OUTPUT_NAME "${peer}_peer" CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
  foreach(mode IN LISTS modes)
    add_test(NAME ${mode}_${peer}_server COMMAND unshare -Urn ${Python3_EXECUTABLE}
             "${CMAKE_CURRENT_SOURCE_DIR}/../run_case.py" ${peer} ${mode} "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(${mode}_${peer}_server PROPERTIES TIMEOUT 40)
  endforeach()
endforeach()
