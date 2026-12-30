#libxpp — C++ bindings for libx
#
#Thin C++ wrappers around the C99 libx API.Provides RAII, type - safe
#handles, and optional convenience APIs.
#
#Consumes libx as a dependency:
#target_link_libraries(myapp xpp)
#pulls in both libxpp and libx automatically.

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

if(TARGET xpp_sqlite)
  add_executable(xpp_sql_example EXCLUDE_FROM_ALL examples/sql.cpp)
  target_link_libraries(xpp_sql_example PRIVATE xpp::sqlite)
  if(NOT XPP_ENABLE_EXCEPTIONS)
    xpp_disable_exceptions(xpp_sql_example)
  endif()
endif()

# Build an example explicitly with --target xpp_<name>.
set(xpp_examples chat file_transfer framed_echo http_batch http_download process runtime service
    stream_proxy tracing)
if(X_TRACING)
  list(APPEND xpp_examples distributed_tracing flight_recorder)
  if(XPP_BUILD_TESTS)
    find_package(Python3 3.9 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
      add_test(NAME flight_recorder_report
        COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../tools/flight-recorder/test_report.py")
      set_tests_properties(flight_recorder_report PROPERTIES LABELS "xpp")
    endif()
  endif()
endif()
if(TARGET xp2p)
  list(APPEND xpp_examples drop)
endif()
if(X_HTTP3)
  list(APPEND xpp_examples http3)
endif()
if(X_WEBTRANSPORT)
  list(APPEND xpp_examples webtransport_echo)
endif()
foreach(example IN LISTS xpp_examples)
  add_executable(xpp_${example} EXCLUDE_FROM_ALL examples/${example}.cpp)
  target_link_libraries(xpp_${example} PRIVATE xpp)
  if(NOT XPP_ENABLE_EXCEPTIONS)
    xpp_disable_exceptions(xpp_${example})
  endif()
endforeach()

if(X_TRACING AND XPP_BUILD_TESTS AND Python3_Interpreter_FOUND)
  # The interop test launches three copies of the same public example.
  set_property(TARGET xpp_distributed_tracing PROPERTY EXCLUDE_FROM_ALL FALSE)
  add_dependencies(xpp_tests xpp_distributed_tracing)
  add_test(NAME distributed_tracing_interop
    COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/bench/tracing/test_distributed.py"
            --xpp "$<TARGET_FILE:xpp_distributed_tracing>")
  set_tests_properties(distributed_tracing_interop PROPERTIES LABELS "xpp" TIMEOUT 90)
endif()

if(MINGW)
  target_link_options(xpp_process PRIVATE -municode)
  if(TARGET xpp_flight_recorder)
    target_link_options(xpp_distributed_tracing PRIVATE -municode)
    target_link_options(xpp_flight_recorder PRIVATE -municode)
  endif()
endif()

if(TARGET xquic)
  # Keep the standalone echo independent of xpp's aggregate HTTP/P2P dependencies.
  add_executable(xpp_quic_echo EXCLUDE_FROM_ALL examples/quic_echo.cpp)
  target_include_directories(xpp_quic_echo PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_features(xpp_quic_echo PRIVATE cxx_std_11)
  target_link_libraries(xpp_quic_echo PRIVATE xquic xbase)
  if(TARGET xtrace)
    target_link_libraries(xpp_quic_echo PRIVATE xtrace)
  endif()
  if(XPP_ENABLE_EXCEPTIONS)
    target_compile_definitions(xpp_quic_echo PRIVATE XPP_ENABLE_EXCEPTIONS=1)
  else()
    xpp_disable_exceptions(xpp_quic_echo)
  endif()
endif()

# ── Benchmarks ────────────────────────────────────────────────────────
option(XPP_BUILD_BENCHMARKS "Build libxpp microbenchmarks with Google Benchmark" OFF)
if(XPP_BUILD_BENCHMARKS OR X_BUILD_BENCHMARKS)
  add_subdirectory(bench)
endif()

option(XPP_BUILD_GRPC_INTEROP "Build generated gRPC interoperability and benchmark programs" OFF)
if(XPP_BUILD_GRPC_INTEROP)
  add_subdirectory(bench/grpc)
endif()

# ── Aggregated target ───────────────────────────────────────────────
#xpp is defined in xpp / CMakeLists.txt as an INTERFACE library.
#No separate aggregated target needed — just include the subdirectory.
