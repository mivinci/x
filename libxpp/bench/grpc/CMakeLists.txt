find_program(XPP_PROTOC protoc)
if(NOT XPP_PROTOC)
  message(FATAL_ERROR "XPP_BUILD_GRPC_INTEROP needs protoc on PATH")
endif()

set(plugin "${CMAKE_CURRENT_SOURCE_DIR}/../../../tools/protoc-gen-xpp")
set(generated "${CMAKE_CURRENT_BINARY_DIR}/echo.xpp.h" "${CMAKE_CURRENT_BINARY_DIR}/echo.grpc.h")
add_custom_command(OUTPUT ${generated}
  COMMAND "${XPP_PROTOC}" "-I${CMAKE_CURRENT_SOURCE_DIR}"
          "--plugin=protoc-gen-xpp=${plugin}/protoc-gen-xpp"
          "--xpp_out=${CMAKE_CURRENT_BINARY_DIR}" echo.proto
  DEPENDS echo.proto "${plugin}/protoc-gen-xpp" "${plugin}/messages.py" "${plugin}/services.py"
  VERBATIM)
add_custom_target(xpp_grpc_bindings DEPENDS ${generated})

foreach(program echo_server echo_client)
  add_executable(xpp_grpc_${program} ${program}.cpp)
  add_dependencies(xpp_grpc_${program} xpp_grpc_bindings)
  target_include_directories(xpp_grpc_${program} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
  target_link_libraries(xpp_grpc_${program} PRIVATE xpp)
  if(NOT XPP_ENABLE_EXCEPTIONS)
    xpp_disable_exceptions(xpp_grpc_${program})
  endif()
endforeach()

# compare.py uses select on the server pipe and wait4 to reap the process.
if(XPP_BUILD_TESTS AND UNIX)
  # Match protoc-gen-xpp's /usr/bin/env python3 even when other tests found a system Python.
  find_program(XPP_GRPC_PYTHON python3 HINTS ENV PATH)
  set(Python3_EXECUTABLE "${XPP_GRPC_PYTHON}")
  find_package(Python3 3.9 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_dependencies(xpp_tests xpp_grpc_echo_server xpp_grpc_echo_client)
    add_test(NAME xpp_grpc_loopback
      COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/compare.py"
              --check-only --workers 1 --xpp "$<TARGET_FILE:xpp_grpc_echo_server>"
              --xpp-client "$<TARGET_FILE:xpp_grpc_echo_client>")
    set_tests_properties(xpp_grpc_loopback PROPERTIES LABELS "xpp" TIMEOUT 60)

    # Keep the plugin's python3 ahead of any system Python installed alongside protoc.
    get_filename_component(python_dir "${Python3_EXECUTABLE}" DIRECTORY)
    get_filename_component(protoc_dir "${XPP_PROTOC}" DIRECTORY)
    add_test(NAME xpp_protoc_gen_test
      COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover -s "${plugin}/tests")
    set_tests_properties(xpp_protoc_gen_test PROPERTIES LABELS "xpp" TIMEOUT 120)
    set_property(TEST xpp_protoc_gen_test PROPERTY ENVIRONMENT
      "CC=${CMAKE_C_COMPILER}" "CXX=${CMAKE_CXX_COMPILER}"
      "PATH=${python_dir}:${protoc_dir}:$ENV{PATH}")
  endif()
endif()
