cmake_minimum_required(VERSION 3.20)
# Builds standalone, or as a subdirectory when the root sets XPP_BUILD_CHECK=ON.
project(xpp-check LANGUAGES C CXX)

find_package(Clang REQUIRED CONFIG)

add_executable(xpp-check checker.cpp)
set_target_properties(xpp-check PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
if(TARGET xpp::core)
  target_link_libraries(xpp-check PRIVATE xpp::core)
else()
  target_include_directories(xpp-check PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../libxpp")
endif()
target_include_directories(xpp-check SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS} ${CLANG_INCLUDE_DIRS})
separate_arguments(_llvm_definitions NATIVE_COMMAND "${LLVM_DEFINITIONS}")
target_compile_options(xpp-check PRIVATE ${_llvm_definitions})
if(NOT LLVM_ENABLE_RTTI)
  target_compile_options(xpp-check PRIVATE -fno-rtti)
endif()
if(TARGET clang-cpp)
  target_link_libraries(xpp-check PRIVATE clang-cpp LLVM)
else()
  target_link_libraries(xpp-check PRIVATE clangTooling clangFrontend clangDriver clangAST clangBasic)
endif()

# Parsing uses the headers that belong to this LLVM, not the target compiler's.
target_compile_definitions(xpp-check PRIVATE
  XPP_CHECK_RESOURCE_DIR="${LLVM_LIBRARY_DIRS}/clang/${LLVM_VERSION_MAJOR}"
  XPP_CHECK_TOOLCHAIN_INCLUDE="${LLVM_INSTALL_PREFIX}/include/c++")
# Standalone development builds can default to the adjacent checkout. The
# distributable tool gets its trusted headers from the consumer's SDK.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  target_compile_definitions(xpp-check PRIVATE
    XPP_CHECK_XPP_INCLUDE="${CMAKE_CURRENT_SOURCE_DIR}/../../libxpp")
endif()
if(APPLE)
  set(_sysroot "${CMAKE_OSX_SYSROOT}")
  if(NOT IS_DIRECTORY "${_sysroot}")
    execute_process(COMMAND xcrun --show-sdk-path OUTPUT_VARIABLE _sysroot
      OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
  endif()
  target_compile_definitions(xpp-check PRIVATE
    XPP_CHECK_SYSROOT="${_sysroot}"
    XPP_CHECK_LIBCXX="${LLVM_INSTALL_PREFIX}/include/c++/v1")
endif()

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/XppCheck.cmake)

option(XPP_CHECK_BUILD_TESTS "Build xpp-check tests" ${PROJECT_IS_TOP_LEVEL})
if(XPP_CHECK_BUILD_TESTS)
  enable_testing()
  add_test(NAME xpp_check
    COMMAND ${CMAKE_COMMAND}
      -DCHECKER=$<TARGET_FILE:xpp-check>
      -DTESTS=${CMAKE_CURRENT_SOURCE_DIR}/tests
      -DWORK=${CMAKE_CURRENT_BINARY_DIR}/check-cases
      -DGENERATOR=${CMAKE_GENERATOR}
      -DCXX=${CMAKE_CXX_COMPILER}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run.cmake)
  set_tests_properties(xpp_check PROPERTIES LABELS "xpp-check")

  if(TARGET xpp::net AND TARGET GTest::gtest_main AND
      (NOT DEFINED CMAKE_CXX_STANDARD OR CMAKE_CXX_STANDARD GREATER_EQUAL 20))
    add_executable(xpp_check_runtime_test tests/runtime_test.cpp)
    target_compile_features(xpp_check_runtime_test PRIVATE cxx_std_20)
    target_link_libraries(xpp_check_runtime_test PRIVATE xpp GTest::gtest_main)
    xpp_check_target(xpp_check_runtime_test)
    add_test(NAME xpp_check_runtime COMMAND xpp_check_runtime_test)
    set_tests_properties(xpp_check_runtime PROPERTIES LABELS "xpp-check;xpp;needs-cxx20")
  endif()
endif()
