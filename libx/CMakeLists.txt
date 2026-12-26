# ── Modules ───────────────────────────────────────────────────────────
add_subdirectory(x/base)
if(X_TRACING)
  add_subdirectory(x/trace)
endif()
add_subdirectory(x/log)
add_subdirectory(x/buf)
add_subdirectory(x/net)
if(X_QUIC)
  add_subdirectory(x/quic)
endif()
add_subdirectory(x/crypto)
if(NOT X_TLS_BACKEND STREQUAL "none")
  # WebRTC requires DTLS. Plain TCP and HTTP are usable without it.
  add_subdirectory(x/p2p)
endif()
add_subdirectory(x/http)
add_subdirectory(x/dns)
add_subdirectory(x/fs)
add_subdirectory(x/json)

# ── Aggregated target ─────────────────────────────────────────────────

# Aggregated INTERFACE target — convenience for callers:
#   target_link_libraries(myapp x)
# instead of linking each submodule individually.
#
# Fine-grained linking of individual submodules (xbase, xhttp, etc.)
# continues to work exactly as before.
add_library(x INTERFACE)
target_link_libraries(x INTERFACE xbase xlog xbuf xnet xcrypto xhttp xdns xfs xjson)
if(TARGET xp2p)
  target_link_libraries(x INTERFACE xp2p)
endif()
if(TARGET xquic)
  target_link_libraries(x INTERFACE xquic)
endif()
if(TARGET xtrace)
  target_link_libraries(x INTERFACE xtrace)
endif()
target_include_directories(x INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")

# ── Benchmarks ──────────────────────────────────────────────────────────
option(X_BUILD_BENCHMARKS "Build libx benchmarks" OFF)
if(X_BUILD_BENCHMARKS)
  add_subdirectory(bench)
endif()
