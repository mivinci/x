#libxpp — C++ bindings for libx
#
#Thin C++ wrappers around the C99 libx API.Provides RAII, type - safe
#handles, and optional convenience APIs.
#
#Consumes libx as a dependency:
#target_link_libraries(myapp xpp)
#pulls in both libxpp and libx automatically.

# ── Sub - modules ─────────────────────────────────────────────────────
add_subdirectory(xpp)

# Build an example explicitly with --target xpp_<name>.
foreach(example chat drop file_transfer framed_echo http_batch http_download process runtime stream_proxy tracing)
  add_executable(xpp_${example} EXCLUDE_FROM_ALL examples/${example}.cpp)
  target_link_libraries(xpp_${example} PRIVATE xpp)
endforeach()

if(MINGW)
  target_link_options(xpp_process PRIVATE -municode)
endif()

if(X_HTTP3)
  add_executable(xpp_http3 EXCLUDE_FROM_ALL examples/http3.cpp)
  target_link_libraries(xpp_http3 PRIVATE xpp)
endif()

if(TARGET xquic)
  # Keep the standalone echo independent of xpp's aggregate HTTP/P2P dependencies.
  add_executable(xpp_quic_echo EXCLUDE_FROM_ALL examples/quic_echo.cpp)
  target_include_directories(xpp_quic_echo PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_features(xpp_quic_echo PRIVATE cxx_std_11)
  target_link_libraries(xpp_quic_echo PRIVATE xquic xbase)
endif()

# ── End-to-end benchmark servers/clients (wrk/ab/hey) ────────────────
# Controlled by libx's X_BUILD_BENCHMARKS (defined in libx/CMakeLists.txt,
# added before this subdirectory).
if(X_BUILD_BENCHMARKS)
  add_subdirectory(bench)
endif()

# ── Aggregated target ───────────────────────────────────────────────
#xpp is defined in xpp / CMakeLists.txt as an INTERFACE library.
#No separate aggregated target needed — just include the subdirectory.
