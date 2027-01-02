# Header-only C++ bindings for libx.

option(XPP_ENABLE_EXCEPTIONS "Enable C++ exception propagation in xpp" OFF)

# Only repository executables opt into compiler flags. Applications choose their own.
function(xpp_disable_exceptions target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /EHs-c-)
    target_compile_definitions(${target} PRIVATE _HAS_EXCEPTIONS=0)
  else()
    target_compile_options(${target} PRIVATE -fno-exceptions)
  endif()
endfunction()

# ── Sub - modules ─────────────────────────────────────────────────────
add_subdirectory(xpp)

# Compile each example against the same components a downstream app uses.
function(xpp_example name)
  set(libs)
  foreach(component IN LISTS ARGN)
    if(NOT TARGET xpp::${component})
      return()
    endif()
    list(APPEND libs xpp::${component})
  endforeach()
  set(target xpp_${name})
  if(TARGET ${target})
    # xpp_sql already names the SQL interface library.
    string(APPEND target "_example")
  endif()
  add_executable(${target} EXCLUDE_FROM_ALL examples/${name}.cpp)
  target_link_libraries(${target} PRIVATE ${libs})
  if(NOT XPP_ENABLE_EXCEPTIONS)
    xpp_disable_exceptions(${target})
  endif()
endfunction()

xpp_example(runtime runtime)
xpp_example(process runtime)
xpp_example(service runtime)
xpp_example(framed_echo net)
xpp_example(file_transfer fs net)
xpp_example(chat http)
xpp_example(http_batch http)
xpp_example(stream_proxy http)
xpp_example(http_download http fs)
xpp_example(bt_download bt)
if(TARGET xpp_bt_download AND TARGET xpp::utp)
  target_link_libraries(xpp_bt_download PRIVATE xpp::utp)
  target_compile_definitions(xpp_bt_download PRIVATE XPP_BT_EXAMPLE_UTP=1)
endif()
if(TARGET xpp_bt_download AND TARGET xpp::rtc AND TARGET xpp::json)
  target_link_libraries(xpp_bt_download PRIVATE xpp::rtc xpp::json)
  target_compile_definitions(xpp_bt_download PRIVATE XPP_BT_EXAMPLE_WEBTORRENT=1)
endif()
xpp_example(drop http fs rtc json)
xpp_example(rtc_echo rtc)
xpp_example(quic_echo quic)
xpp_example(http3 http3)
xpp_example(webtransport_echo webtransport)
xpp_example(sql sqlite)
xpp_example(tracing tracing)
if(X_TRACING)
  xpp_example(flight_recorder tracing)
  xpp_example(distributed_tracing grpc otlp)
  xpp_example(trace_capture grpc tracing)
endif()

if(X_SIMULATION)
  xpp_example(trace_repro grpc)
endif()

if(TARGET xpp_distributed_tracing AND XPP_BUILD_TESTS)
  find_package(Python3 3.9 QUIET COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_test(NAME flight_recorder_report
      COMMAND "${Python3_EXECUTABLE}" -B
              "${CMAKE_CURRENT_SOURCE_DIR}/../tools/flight-recorder/test_report.py")
    set_tests_properties(flight_recorder_report PROPERTIES LABELS "xpp")

    # The interop test launches three copies of the same public example.
    set_property(TARGET xpp_distributed_tracing PROPERTY EXCLUDE_FROM_ALL FALSE)
    add_dependencies(xpp_tests xpp_distributed_tracing)
    add_test(NAME distributed_tracing_interop
      COMMAND "${Python3_EXECUTABLE}" -B
              "${CMAKE_CURRENT_SOURCE_DIR}/bench/tracing/test_distributed.py"
              --xpp "$<TARGET_FILE:xpp_distributed_tracing>")
    set_tests_properties(distributed_tracing_interop PROPERTIES LABELS "xpp" TIMEOUT 90)
  endif()
endif()

if(MINGW)
  foreach(example IN ITEMS process distributed_tracing flight_recorder trace_capture)
    if(TARGET xpp_${example})
      target_link_options(xpp_${example} PRIVATE -municode)
    endif()
  endforeach()
endif()

# ── Benchmarks ────────────────────────────────────────────────────────
option(XPP_BUILD_BENCHMARKS "Build libxpp microbenchmarks with Google Benchmark" OFF)
if(XPP_BUILD_BENCHMARKS OR X_BUILD_BENCHMARKS)
  add_subdirectory(bench)
endif()

option(XPP_BUILD_GRPC_INTEROP "Build generated gRPC interoperability and benchmark programs" OFF)
if(XPP_BUILD_GRPC_INTEROP AND TARGET xpp::grpc)
  add_subdirectory(bench/grpc)
endif()
