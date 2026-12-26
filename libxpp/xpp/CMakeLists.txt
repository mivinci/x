# xpp — C++ binding core + submodules (header-only)

option(XPP_FIBER "Enable fiber scheduling for Promise::await() (requires xbase fiber)" ON)

# ── Header-only library target ──────────────────────────────────────
add_library(xpp INTERFACE)
target_include_directories(xpp INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}/.."
)
target_compile_features(xpp INTERFACE cxx_std_11)
# event.h / timer.h / promise.h / fs/file.h / net/tcp.h include libx headers; link for their users.
# serde/json.h includes x/json/json.h, so xjson is needed by any TU that pulls in the JSON backend.
# http/client.h includes x/http/client.h, so xhttp is needed when the HTTP client is used.
# p2p.h wraps the peer connection and DataChannel APIs from xp2p.
target_link_libraries(xpp INTERFACE xbase xlog xfs xnet xjson xhttp)
if(TARGET xp2p)
  target_link_libraries(xpp INTERFACE xp2p)
endif()
if(TARGET xquic)
  target_link_libraries(xpp INTERFACE xquic)
endif()
if(TARGET xtrace)
  target_link_libraries(xpp INTERFACE xtrace)
endif()
if(XPP_FIBER)
  target_compile_definitions(xpp INTERFACE XPP_FIBER=1)
endif()

# ── Tests ────────────────────────────────────────────────────────────
option(XPP_BUILD_TESTS "Build libxpp tests" ${X_BUILD_TESTS})
if(XPP_BUILD_TESTS)
  # Build the C++ tests and their library dependencies with any generator.
  add_custom_target(xpp_tests)
  add_test(NAME xpp_module_headers
    COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/../check-module-headers.cmake")
  set_tests_properties(xpp_module_headers PROPERTIES LABELS "xpp")

  # Keep language requirements local to a source. For example, task/join_test.cpp
  # and io/join_test.cpp exercise unrelated APIs with different minimum standards.
  set(xpp_cxx17_tests
    io/join_test.cpp
    sync/list_test.cpp
  )
  set(xpp_cxx20_tests
    fs/file_coroutine_test.cpp
    http/body_test.cpp
    io/buf_reader_test.cpp
    io/buf_writer_test.cpp
    io/duplex_test.cpp
    io/simplex_test.cpp
    io/sink_test.cpp
    io/split_test.cpp
    io/take_test.cpp
    io/utils_test.cpp
    p2p/coroutine_test.cpp
    process/coroutine_test.cpp
    promise/coroutine_test.cpp
    sse/coroutine_test.cpp
    sync/broadcast_test.cpp
    sync/mpsc_test.cpp
    sync/notify_test.cpp
    sync/oneshot_test.cpp
    sync/watch_test.cpp
    tracing/coroutine_test.cpp
    ws/coroutine_test.cpp
  )

  file(GLOB_RECURSE XPP_TEST_SOURCES CONFIGURE_DEPENDS
    RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" "*_test.cpp")
  foreach(test_src IN LISTS XPP_TEST_SOURCES)
    if(NOT XPP_FIBER AND test_src STREQUAL "fiber_test.cpp")
      continue()
    endif()
    if(test_src MATCHES "^quic/" AND NOT TARGET xquic)
      continue()
    endif()
    if(test_src MATCHES "^p2p/" AND NOT TARGET xp2p)
      continue()
    endif()

    set(test_standard 11)
    if(test_src IN_LIST xpp_cxx20_tests)
      set(test_standard 20)
    elseif(test_src IN_LIST xpp_cxx17_tests)
      set(test_standard 17)
    endif()
    if(DEFINED CMAKE_CXX_STANDARD AND CMAKE_CXX_STANDARD LESS test_standard)
      continue()
    endif()

    # Include the module path to distinguish names such as io/error and http/error.
    string(REGEX REPLACE "[.]cpp$" "" target_name "${test_src}")
    string(REPLACE "/" "_" target_name "${target_name}")
    add_executable(${target_name} "${test_src}")
    add_dependencies(xpp_tests ${target_name})
    target_link_libraries(${target_name} PRIVATE xpp GTest::gtest_main)
    target_compile_features(${target_name} PRIVATE cxx_std_${test_standard})
    set_target_properties(${target_name} PROPERTIES FOLDER "libxpp")
    add_test(NAME ${target_name} COMMAND ${target_name})
    set_tests_properties(${target_name} PROPERTIES LABELS "xpp")
    if(test_standard GREATER 11)
      set_property(TEST ${target_name} APPEND PROPERTY LABELS "needs-cxx${test_standard}")
    endif()
    if(test_standard EQUAL 20 AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
       AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 12)
      target_compile_options(${target_name} PRIVATE -fcoroutines)
    endif()
  endforeach()
  if(MINGW)
    # The command test launches itself and checks the child's native argv.
    target_link_options(process_command_test PRIVATE -municode)
  endif()
endif()

# ── Benchmarks ────────────────────────────────────────────────────────

option(XPP_BUILD_BENCHMARKS "Build libxpp benchmarks" OFF)

if(XPP_BUILD_BENCHMARKS)
  find_package(benchmark REQUIRED)

  file(GLOB_RECURSE bench_files CONFIGURE_DEPENDS "*_bench.cpp")
  foreach(bench_file ${bench_files})
    get_filename_component(bench_name ${bench_file} NAME_WE)
    # xbase also provides mpsc_bench. Keep the existing standalone names.
    if(TARGET ${bench_name})
      set(bench_name "xpp_${bench_name}")
    endif()
    x_add_benchmark(${bench_name}
      SOURCES ${bench_file}
      LIBS    xpp
    )
    target_compile_features(${bench_name} PRIVATE cxx_std_20)
  endforeach()
endif()
