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
foreach(example chat drop file_transfer framed_echo http_batch http_download stream_proxy)
  add_executable(xpp_${example} EXCLUDE_FROM_ALL examples/${example}.cpp)
  target_link_libraries(xpp_${example} PRIVATE xpp)
endforeach()

# ── End-to-end benchmark servers/clients (wrk/ab/hey) ────────────────
# Controlled by libx's X_BUILD_BENCHMARKS (defined in libx/CMakeLists.txt,
# added before this subdirectory).
if(X_BUILD_BENCHMARKS)
  add_subdirectory(bench)
endif()

# ── Aggregated target ───────────────────────────────────────────────
#xpp is defined in xpp / CMakeLists.txt as an INTERFACE library.
#No separate aggregated target needed — just include the subdirectory.
