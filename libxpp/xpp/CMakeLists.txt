# xpp — C++ binding core + submodules (header-only)

option(XPP_FIBER "Enable fiber scheduling for Promise::await() (requires xbase fiber)" ON)

# xpp_base supports the exception-free smoke test even in exception-enabled builds.
# Only xpp_core and the public component targets are exported.
foreach(target IN ITEMS xpp_base xpp_core)
  add_library(${target} INTERFACE)
  target_include_directories(${target} INTERFACE
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/..>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
  target_compile_features(${target} INTERFACE cxx_std_11)
endforeach()
add_library(xpp::core ALIAS xpp_core)
set_target_properties(xpp_core PROPERTIES EXPORT_NAME core)
if(XPP_ENABLE_EXCEPTIONS)
  target_compile_definitions(xpp_core INTERFACE XPP_ENABLE_EXCEPTIONS=1)
endif()

foreach(lib IN ITEMS xbase xlog xfs xnet xjson xhttp xice xrtc xbt xutp xquic xtrace)
  if(TARGET ${lib})
    target_link_libraries(xpp_base INTERFACE ${lib})
  endif()
endforeach()
add_library(xpp INTERFACE)
add_library(xpp::all ALIAS xpp)
set_target_properties(xpp PROPERTIES EXPORT_NAME all)
target_link_libraries(xpp INTERFACE xpp_core)

# Keep the existing SQL targets and reserve example names for executables.
foreach(name IN LISTS _x_selected)
  if(name MATCHES "^(core|base|buf|log|trace|crypto|dns)$")
    continue()
  endif()
  if(name MATCHES "^(ice|rtc)$" AND NOT TARGET xpp::net)
    continue()
  endif()
  if(name STREQUAL "bt" AND (NOT TARGET xpp::fs OR NOT TARGET xpp::http))
    continue()
  endif()
  if(name STREQUAL "utp" AND NOT TARGET xpp::bt)
    continue()
  endif()
  set(target xpp_${name})
  if(name MATCHES "^(runtime|tracing|http3)$")
    string(APPEND target "_headers")
  endif()
  add_library(${target} INTERFACE)
  add_library(xpp::${name} ALIAS ${target})
  set_target_properties(${target} PROPERTIES EXPORT_NAME ${name})
  foreach(dep IN LISTS _x_requires_${name})
    if(TARGET xpp::${dep})
      target_link_libraries(${target} INTERFACE xpp::${dep})
    elseif(TARGET x${dep})
      target_link_libraries(${target} INTERFACE x${dep})
    endif()
  endforeach()
  if(TARGET x${name})
    target_link_libraries(${target} INTERFACE x${name})
  endif()
  if(name STREQUAL "bt")
    target_link_libraries(${target} INTERFACE xpp::fs xpp::http)
  elseif(name STREQUAL "utp")
    target_link_libraries(${target} INTERFACE xpp::bt)
  elseif(name STREQUAL "ice")
    target_link_libraries(${target} INTERFACE xpp::net)
  endif()
  if(name MATCHES "^(pg|sqlite|mysql)$")
    string(TOUPPER "${name}" driver)
    target_compile_definitions(${target} INTERFACE XPP_SQL_${driver}=1)
  else()
    target_link_libraries(xpp INTERFACE ${target})
  endif()
endforeach()

if(TARGET xpp::runtime)
  target_compile_definitions(xpp_runtime_headers INTERFACE XPP_HAS_RUNTIME=1)
  foreach(target IN ITEMS xpp_base xpp_runtime_headers)
    target_compile_definitions(${target} INTERFACE XPP_USE_XLOG=1)
    if(XPP_FIBER)
      target_compile_definitions(${target} INTERFACE XPP_FIBER=1)
    endif()
  endforeach()
  if(TARGET xtrace)
    target_link_libraries(xpp_runtime_headers INTERFACE xtrace)
  endif()
endif()
if(TARGET xpp::tracing)
  target_compile_definitions(xpp_tracing_headers INTERFACE XPP_TRACING_ONLY=1)
endif()
if(TARGET xpp::otlp)
  target_compile_definitions(xpp_otlp INTERFACE XPP_HAS_OTLP=1)
elseif(TARGET xpp::tracing)
  target_compile_definitions(xpp_base INTERFACE XPP_TRACING_ONLY=1)
endif()

# ── Tests ────────────────────────────────────────────────────────────
if(XPP_BUILD_TESTS)
  # Build the C++ tests and their library dependencies with any generator.
  add_custom_target(xpp_tests)
  add_test(NAME xpp_module_headers
    COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/../check-module-headers.cmake")
  set_tests_properties(xpp_module_headers PROPERTIES LABELS "xpp")

  if(TARGET xpp::runtime)
    add_executable(xpp_no_exceptions_test ../tests/no_exceptions.cpp)
    target_link_libraries(xpp_no_exceptions_test PRIVATE xpp_base)
    xpp_disable_exceptions(xpp_no_exceptions_test)
    add_dependencies(xpp_tests xpp_no_exceptions_test)
    set_target_properties(xpp_no_exceptions_test PROPERTIES FOLDER "libxpp")
    add_test(NAME xpp_no_exceptions_test COMMAND xpp_no_exceptions_test)
    add_test(NAME xpp_no_exceptions_handler COMMAND xpp_no_exceptions_test --fatal)
    set_tests_properties(xpp_no_exceptions_test xpp_no_exceptions_handler
      PROPERTIES LABELS "xpp" TIMEOUT 30)
  endif()

  # Recheck when a build directory is reconfigured with different C++ flags.
  include(CheckCXXSourceCompiles)
  unset(XPP_COMPILER_HAS_EXCEPTIONS CACHE)
  check_cxx_source_compiles("
    #define XPP_ENABLE_EXCEPTIONS 1
    #include \"${CMAKE_CURRENT_SOURCE_DIR}/compiler.h\"
    int main() { return 0; }
  " XPP_COMPILER_HAS_EXCEPTIONS)

  # These executables contain intentional failures. The driver verifies
  # their exit status, diagnostics, registration and cleanup from outside.
  function(xpp_framework_check name component)
    add_executable(${name} ${ARGN})
    target_link_libraries(${name} PRIVATE ${component} xpp::test_main)
    if(NOT XPP_ENABLE_EXCEPTIONS)
      xpp_disable_exceptions(${name})
    endif()
    add_dependencies(xpp_tests ${name})
    add_test(NAME ${name} COMMAND "${CMAKE_COMMAND}"
      -DRUNNER=$<TARGET_FILE:${name}> -DCOMPONENT=${component}
      -P "${CMAKE_CURRENT_SOURCE_DIR}/../tests/check_framework.cmake")
    set_tests_properties(${name} PROPERTIES LABELS "xpp" TIMEOUT 60)
  endfunction()
  xpp_framework_check(xpp_framework_core xpp::core ../tests/framework.cpp ../tests/prefixed.cpp)
  if(TARGET xpp::runtime)
    xpp_framework_check(xpp_framework_async xpp::runtime ../tests/framework_async.cpp)
  endif()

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
    bt/file_store_test.cpp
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

  if(NOT TARGET xpp::runtime)
    list(FILTER XPP_TEST_SOURCES INCLUDE REGEX "^serde/")
    list(APPEND XPP_TEST_SOURCES match_test.cpp)
    foreach(header IN LISTS _x_core_headers)
      string(REPLACE ".h" "_test.cpp" test_src "${header}")
      if(NOT header STREQUAL "panic.h" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${test_src}")
        list(APPEND XPP_TEST_SOURCES "${test_src}")
      endif()
    endforeach()
  endif()

  # A cross-component test needs every component it exercises.
  function(xpp_tests_require component pattern)
    if(NOT TARGET xpp::${component})
      list(FILTER XPP_TEST_SOURCES EXCLUDE REGEX "^(${pattern})")
      set(XPP_TEST_SOURCES "${XPP_TEST_SOURCES}" PARENT_SCOPE)
    endif()
  endfunction()
  xpp_tests_require(serde "serde/")
  xpp_tests_require(json "serde/serde_|grpc/tracing_|tracing/(perfetto|flight_recorder)_|test/simulation/explore_")
  xpp_tests_require(fs "fs/|grpc/tracing_|io/utils_|test/drop_files_")
  xpp_tests_require(net "net/|io/(buf_reader|buf_writer|length_delimited|sink|split|take|utils)_")
  xpp_tests_require(net "test/simulation/(dns|explore|scope|tcp|udp)_")
  xpp_tests_require(http "(http|ws|sse)/|tracing/(http|network|flight_recorder)|test/drop_files_")
  xpp_tests_require(http "test/simulation/(lifecycle|proxy)_|sql/tracing_")
  xpp_tests_require(grpc "grpc/|test/simulation/grpc_")
  xpp_tests_require(tracing "tracing/|grpc/(tracing|distributed)_")
  xpp_tests_require(otlp "tracing/otlp")
  xpp_tests_require(sql "sql/")
  xpp_tests_require(sqlite "sql/(sqlite|coroutine|tracing)_")
  xpp_tests_require(pg "sql/postgres_")
  xpp_tests_require(quic "quic/")
  xpp_tests_require(ice "rtc/")
  xpp_tests_require(bt "bt/|test/simulation/bt_")
  xpp_tests_require(utp "bt/utp_|utp/")
  xpp_tests_require(rtc "bt/webtorrent_")
  xpp_tests_require(json "bt/webtorrent_")
  xpp_tests_require(rtc "rtc/(peer_connection|data_channel|signal|message|peer|rtc)_")
  xpp_tests_require(webtransport "webtransport/")

  # The runner diagnoses empty selections. Match the feature guards of
  # translation units whose entire suite depends on a backend.
  if(NOT X_TRACING)
    list(FILTER XPP_TEST_SOURCES EXCLUDE REGEX
      "^tracing/(fiber|http|http_server_propagation|network|sync)_test[.]cpp$")
  endif()
  if(NOT XPP_FIBER)
    list(REMOVE_ITEM XPP_TEST_SOURCES fiber_test.cpp tracing/fiber_test.cpp)
  endif()
  if(WIN32)
    list(REMOVE_ITEM XPP_TEST_SOURCES test/drop_files_test.cpp tracing/network_test.cpp
      process/child_test.cpp process/coroutine_test.cpp)
  endif()
  if(TARGET xnet)
    get_target_property(net_features xnet INTERFACE_COMPILE_DEFINITIONS)
    if(NOT net_features MATCHES "X_HAS_(OPENSSL|MBEDTLS)")
      list(REMOVE_ITEM XPP_TEST_SOURCES net/tls_io_test.cpp ws/tls_test.cpp)
    endif()
  endif()

  foreach(test_src IN LISTS XPP_TEST_SOURCES)
    if(test_src STREQUAL "sql/tracing_test.cpp" AND NOT X_TRACING)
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
    if(test_src STREQUAL "test/drop_files_test.cpp")
      target_include_directories(${target_name} PRIVATE "${PROJECT_SOURCE_DIR}")
    endif()
    if(test_src MATCHES "^sql/")
      target_link_libraries(${target_name} PRIVATE xpp_sql xpp::test_main)
      if(test_src STREQUAL "sql/tracing_test.cpp")
        target_link_libraries(${target_name} PRIVATE xpp)
      endif()
      foreach(driver IN ITEMS pg sqlite mysql)
        if(TARGET xpp_${driver})
          target_link_libraries(${target_name} PRIVATE xpp_${driver})
        endif()
      endforeach()
    elseif(WIN32 AND test_src STREQUAL "process/command_test.cpp")
      target_link_libraries(${target_name} PRIVATE xpp xpp::test)
    else()
      target_link_libraries(${target_name} PRIVATE xpp xpp::test_main)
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
endif()
