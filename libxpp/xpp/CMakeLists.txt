# xpp — C++ binding core + submodules (header-only)

option(XPP_FIBER "Enable fiber scheduling for Promise::await() (requires xbase fiber)" ON)

# ── Header-only library target ──────────────────────────────────────
# The smoke test needs the same headers and backends even when xpp opts into exceptions.
add_library(xpp_base INTERFACE)
target_include_directories(xpp_base INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}/.."
)
target_compile_features(xpp_base INTERFACE cxx_std_11)
# event.h / timer.h / promise.h / fs/file.h / net/tcp.h include libx headers; link for their users.
# serde/json.h includes x/json/json.h, so xjson is needed by any TU that pulls in the JSON backend.
# http/client.h includes x/http/client.h, so xhttp is needed when the HTTP client is used.
# p2p.h wraps the peer connection and DataChannel APIs from xp2p.
target_link_libraries(xpp_base INTERFACE xbase xlog xfs xnet xjson xhttp)
if(TARGET xp2p)
  target_link_libraries(xpp_base INTERFACE xp2p)
endif()
if(TARGET xquic)
  target_link_libraries(xpp_base INTERFACE xquic)
endif()
if(TARGET xtrace)
  target_link_libraries(xpp_base INTERFACE xtrace)
endif()
if(XPP_FIBER)
  target_compile_definitions(xpp_base INTERFACE XPP_FIBER=1)
endif()

add_library(xpp INTERFACE)
target_link_libraries(xpp INTERFACE xpp_base)
if(XPP_ENABLE_EXCEPTIONS)
  target_compile_definitions(xpp INTERFACE $<$<COMPILE_LANGUAGE:CXX>:XPP_ENABLE_EXCEPTIONS=1>)
endif()

# Drivers are opt-in even when several are built. A SQL-only consumer does
# not have to link the aggregate networking, P2P or HTTP libraries.
add_library(xpp_sql INTERFACE)
add_library(xpp::sql ALIAS xpp_sql)
target_include_directories(xpp_sql INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_compile_features(xpp_sql INTERFACE cxx_std_11)
target_link_libraries(xpp_sql INTERFACE xbase)
if(TARGET xtrace)
  target_link_libraries(xpp_sql INTERFACE xtrace)
endif()
if(XPP_FIBER)
  target_compile_definitions(xpp_sql INTERFACE XPP_FIBER=1)
endif()
if(XPP_ENABLE_EXCEPTIONS)
  target_compile_definitions(xpp_sql INTERFACE XPP_ENABLE_EXCEPTIONS=1)
endif()
foreach(driver IN ITEMS pg sqlite mysql)
  if(TARGET x${driver})
    add_library(xpp_${driver} INTERFACE)
    add_library(xpp::${driver} ALIAS xpp_${driver})
    target_link_libraries(xpp_${driver} INTERFACE xpp_sql x${driver})
    string(TOUPPER "${driver}" driver_upper)
    target_compile_definitions(xpp_${driver} INTERFACE XPP_SQL_${driver_upper}=1)
  endif()
endforeach()

# ── Tests ────────────────────────────────────────────────────────────
if(XPP_BUILD_TESTS)
  # Build the C++ tests and their library dependencies with any generator.
  add_custom_target(xpp_tests)
  add_test(NAME xpp_module_headers
    COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/../check-module-headers.cmake")
  set_tests_properties(xpp_module_headers PROPERTIES LABELS "xpp")

  add_executable(xpp_no_exceptions_test ../tests/no_exceptions.cpp)
  target_link_libraries(xpp_no_exceptions_test PRIVATE xpp_base)
  xpp_disable_exceptions(xpp_no_exceptions_test)
  add_dependencies(xpp_tests xpp_no_exceptions_test)
  set_target_properties(xpp_no_exceptions_test PROPERTIES FOLDER "libxpp")
  add_test(NAME xpp_no_exceptions_test COMMAND xpp_no_exceptions_test)
  add_test(NAME xpp_no_exceptions_handler COMMAND xpp_no_exceptions_test --fatal)
  set_tests_properties(xpp_no_exceptions_test xpp_no_exceptions_handler
    PROPERTIES LABELS "xpp" TIMEOUT 30)

  # Recheck when a build directory is reconfigured with different C++ flags.
  include(CheckCXXSourceCompiles)
  unset(XPP_COMPILER_HAS_EXCEPTIONS CACHE)
  check_cxx_source_compiles("
    #define XPP_ENABLE_EXCEPTIONS 1
    #include \"${CMAKE_CURRENT_SOURCE_DIR}/compiler.h\"
    int main() { return 0; }
  " XPP_COMPILER_HAS_EXCEPTIONS)
endif()

if(XPP_BUILD_TESTS AND TARGET GTest::gtest_main)
  # These sources exercise exception propagation or inject a throwing callback.
  # All other tests build with the application's selected error policy.
  set(xpp_exception_tests
    arc_test.cpp
    executor_test.cpp
    fiber_test.cpp
    for_each_concurrent_test.cpp
    fs/file_test.cpp
    http/callback_test.cpp
    http/client_runtime_test.cpp
    http/serve_test.cpp
    http/serve_workers_test.cpp
    http/server_test.cpp
    http/test/server_test.cpp
    io/async_fd_test.cpp
    io/length_delimited_test.cpp
    io/transfer_test.cpp
    match_test.cpp
    net/dns_test.cpp
    net/incoming_test.cpp
    net/runtime_service_test.cpp
    net/socket_migration_test.cpp
    net/tcp_test.cpp
    net/tls_test.cpp
    net/udp_test.cpp
    operation_test.cpp
    p2p/channel_test.cpp
    p2p/coroutine_test.cpp
    p2p/lifetime_test.cpp
    panic_test.cpp
    process/child_test.cpp
    process/command_test.cpp
    process/coroutine_test.cpp
    promise/adapter/timer_test.cpp
    promise/adapter/work_lifecycle_test.cpp
    promise/adapter_test.cpp
    promise/combinators_test.cpp
    promise/coroutine_test.cpp
    promise/result_test.cpp
    promise/sched_test.cpp
    promise/utils_test.cpp
    promise_test.cpp
    quic/async_test.cpp
    quic/migration_test.cpp
    rc_test.cpp
    runtime_test.cpp
    select_test.cpp
    sse/coroutine_test.cpp
    sse/sender_test.cpp
    sse/subscribe_test.cpp
    stream/combine_test.cpp
    stream/consume_test.cpp
    stream/core_test.cpp
    sync/list_storage_test.cpp
    sync/mpsc_reserve_test.cpp
    sync/mpsc_test.cpp
    sync/mutex_test.cpp
    sync/once_test.cpp
    sync/rwlock_test.cpp
    sync/semaphore_test.cpp
    task/deadline_test.cpp
    task/join_set_test.cpp
    task/join_test.cpp
    task/scope_test.cpp
    task/service_test.cpp
    task/spawn_test.cpp
    task/state_test.cpp
    task/work_pool_cancel_test.cpp
    task/work_pool_test.cpp
    task_test.cpp
    test/runtime_test.cpp
    tracing/coroutine_test.cpp
    tracing/fiber_test.cpp
    tracing/format_test.cpp
    tracing/global_test.cpp
    tracing/layer_test.cpp
    tracing/runtime_test.cpp
    tracing/span_test.cpp
    vec_test.cpp
    ws/coroutine_test.cpp
    ws/socket_test.cpp
  )

  # Keep language requirements local to a source. For example, task/join_test.cpp
  # and io/join_test.cpp exercise unrelated APIs with different minimum standards.
  set(xpp_cxx17_tests
    io/join_test.cpp
    sync/list_test.cpp
  )
  set(xpp_cxx20_tests
    fs/file_coroutine_test.cpp
    grpc/coroutine_test.cpp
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
    sql/coroutine_test.cpp
    sse/coroutine_test.cpp
    sync/broadcast_test.cpp
    sync/mpsc_test.cpp
    sync/notify_test.cpp
    sync/oneshot_test.cpp
    sync/watch_test.cpp
    tracing/coroutine_test.cpp
    webtransport/coroutine_test.cpp
    ws/coroutine_test.cpp
  )

  file(GLOB_RECURSE XPP_TEST_SOURCES CONFIGURE_DEPENDS
    RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" "*_test.cpp")
  foreach(test_src IN LISTS XPP_TEST_SOURCES)
    if(test_src MATCHES "^sql/(sqlite|coroutine|tracing)_test" AND NOT TARGET xsqlite)
      continue()
    endif()
    if(test_src STREQUAL "sql/tracing_test.cpp" AND NOT X_TRACING)
      continue()
    endif()
    if(test_src STREQUAL "sql/postgres_test.cpp" AND NOT TARGET xpg)
      continue()
    endif()
    if(test_src STREQUAL "sql/driver_test.cpp" AND NOT (TARGET xpg OR TARGET xmysql OR TARGET xsqlite))
      continue()
    endif()
    if(test_src MATCHES "^test/simulation/" AND NOT X_SIMULATION)
      continue()
    endif()
    if(test_src IN_LIST xpp_exception_tests AND NOT XPP_COMPILER_HAS_EXCEPTIONS)
      continue()
    endif()
    if(NOT XPP_FIBER AND test_src STREQUAL "fiber_test.cpp")
      continue()
    endif()
    if(test_src MATCHES "^quic/" AND NOT TARGET xquic)
      continue()
    endif()
    if(test_src MATCHES "^webtransport/" AND NOT X_WEBTRANSPORT)
      continue()
    endif()
    if(test_src STREQUAL "test/drop_files_test.cpp" AND (WIN32 OR NOT TARGET xp2p))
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
    if(test_src MATCHES "^sql/")
      target_link_libraries(${target_name} PRIVATE xpp_sql GTest::gtest_main)
      if(test_src STREQUAL "sql/tracing_test.cpp")
        target_link_libraries(${target_name} PRIVATE xpp)
      endif()
      foreach(driver IN ITEMS pg sqlite mysql)
        if(TARGET xpp_${driver})
          target_link_libraries(${target_name} PRIVATE xpp_${driver})
        endif()
      endforeach()
    else()
      target_link_libraries(${target_name} PRIVATE xpp GTest::gtest_main)
    endif()
    if(test_src IN_LIST xpp_exception_tests)
      target_compile_definitions(${target_name} PRIVATE XPP_ENABLE_EXCEPTIONS=1)
    elseif(NOT XPP_ENABLE_EXCEPTIONS)
      xpp_disable_exceptions(${target_name})
    endif()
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
  if(MINGW AND TARGET process_command_test)
    # The command test launches itself and checks the child's native argv.
    target_link_options(process_command_test PRIVATE -municode)
  endif()
elseif(XPP_BUILD_TESTS)
  message(STATUS "xpp: standalone tests only (GoogleTest unavailable)")
endif()
