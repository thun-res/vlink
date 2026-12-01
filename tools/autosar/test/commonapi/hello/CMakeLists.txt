set(gen "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(inputs)
foreach(model base_type AUTOSAR_MOD_StandardTypes shared_types service_interfaces service_interfaces_someip_deployments)
  list(APPEND inputs "${AUTOSAR_CAPI_MODELS}/${model}.arxml")
endforeach()
set(converter "${CMAKE_CURRENT_SOURCE_DIR}/../../../arxml_to_vlink_someip.py")
add_custom_command(
  OUTPUT "${gen}/hello_types.h"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${gen}"
  COMMAND Python3::Interpreter "${converter}" ${inputs} --strict --namespace cm_sample
          --prototype /HelloWorldServiceInterfaces/ServiceHelloWorld/EchoMethod/msg
          --prototype /HelloWorldServiceInterfaces/ServiceHelloWorld/EchoMethod/echo
          --prototype /HelloWorldServiceInterfaces/ServiceHelloWorld/testEvent -o "${gen}/hello_types.h"
  DEPENDS ${inputs} "${converter}"
  VERBATIM
)
set(binding "${gen}/v1/cmtest/HelloSomeIP")
add_custom_command(
  OUTPUT "${binding}Deployment.cpp" "${binding}Proxy.cpp" "${binding}StubAdapter.cpp"
  COMMAND "${CORE_GENERATOR}" -data "${CMAKE_CURRENT_BINARY_DIR}/core-workspace" -sk -d "${gen}"
          "${CMAKE_CURRENT_SOURCE_DIR}/Hello.fdepl"
  COMMAND "${SOMEIP_GENERATOR}" -data "${CMAKE_CURRENT_BINARY_DIR}/someip-workspace" -d "${gen}"
          "${CMAKE_CURRENT_SOURCE_DIR}/Hello.fdepl"
  DEPENDS Hello.fidl Hello.fdepl
  JOB_POOL interop_generators
  VERBATIM
)
add_executable(vlink_hello hello_peer.cc "${gen}/hello_types.h")
target_link_libraries(vlink_hello PRIVATE vlink::someip)
add_executable(commonapi_hello hello_peer.cc "${binding}Deployment.cpp" "${binding}Proxy.cpp" "${binding}StubAdapter.cpp")
target_link_libraries(commonapi_hello PRIVATE CommonAPI CommonAPI-SomeIP vsomeip3)
target_compile_options(commonapi_hello PRIVATE -include string)
target_compile_definitions(commonapi_hello PRIVATE INTEROP_COMMONAPI)
foreach(peer vlink commonapi)
  target_include_directories(${peer}_hello PRIVATE "${gen}")
  set_target_properties(${peer}_hello PROPERTIES OUTPUT_NAME "${peer}_peer" CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
  foreach(mode hello_echo hello_event)
    add_test(NAME ${mode}_${peer}_server COMMAND unshare -Urn ${Python3_EXECUTABLE}
             "${CMAKE_CURRENT_SOURCE_DIR}/../run_case.py" ${peer} ${mode} "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(${mode}_${peer}_server PROPERTIES TIMEOUT 40)
  endforeach()
endforeach()
