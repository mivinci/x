file(GLOB_RECURSE XHTTP_HEADERS "*.h")
file(GLOB_RECURSE XHTTP_SOURCES "*.c")
list(FILTER XHTTP_HEADERS EXCLUDE REGEX "_test")
# Exclude transport (now provided by xnet), WS crypto backend, and WS deflate
# sources from default GLOB; crypto/deflate are added conditionally below.
list(FILTER XHTTP_SOURCES EXCLUDE REGEX "transport_")
list(FILTER XHTTP_SOURCES EXCLUDE REGEX "ws_crypto_")
list(FILTER XHTTP_SOURCES EXCLUDE REGEX "ws_deflate")
list(FILTER XHTTP_SOURCES EXCLUDE REGEX "proto_h3[.]c$")
add_library(xhttp ${X_LIB_TYPE} ${XHTTP_SOURCES} ${XHTTP_HEADERS})
x_source_group(xhttp "${CMAKE_CURRENT_SOURCE_DIR}")
set_target_properties(xhttp PROPERTIES FOLDER "libx")

target_compile_definitions(xhttp PUBLIC X_HAS_CURL)
target_link_libraries(xhttp PUBLIC xbase xbuf xnet PRIVATE Libcurl::Libcurl)

message(STATUS "xhttp: libcurl integration enabled")

find_package(Llhttp REQUIRED)
target_compile_definitions(xhttp PUBLIC X_HAS_LLHTTP)
target_link_libraries(xhttp PRIVATE Llhttp::Llhttp)

message(STATUS "xhttp: llhttp integration enabled")

find_package(Nghttp2 REQUIRED)
target_compile_definitions(xhttp PUBLIC X_HAS_NGHTTP2)
target_link_libraries(xhttp PRIVATE Nghttp2::Nghttp2)

message(STATUS "xhttp: nghttp2 integration enabled")

if(X_HTTP3)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(XHTTP_NGHTTP3 REQUIRED IMPORTED_TARGET libnghttp3>=1.12.0)
  include(CheckCSourceCompiles)
  include(CMakePushCheckState)
  cmake_push_check_state(RESET)
  set(CMAKE_REQUIRED_LIBRARIES PkgConfig::XHTTP_NGHTTP3)
  check_c_source_compiles([=[
    #include <nghttp3/nghttp3.h>
    int main(void) {
      nghttp3_conn *conn;
      nghttp3_callbacks callbacks = {0};
      nghttp3_settings settings;
      nghttp3_settings_default(&settings);
      if (nghttp3_conn_server_new(&conn, &callbacks, &settings, NULL, NULL)) return 1;
      nghttp3_conn_read_stream2(conn, 0, NULL, 0, 0, 0);
      nghttp3_conn_update_ack_offset(conn, 0, 0);
      nghttp3_conn_del(conn);
      return 0;
    }
  ]=] XHTTP_NGHTTP3_LINKS)
  cmake_pop_check_state()
  if(NOT XHTTP_NGHTTP3_LINKS)
    message(FATAL_ERROR "X_HTTP3 needs matching nghttp3 headers and library (1.12+). Check PKG_CONFIG_PATH.")
  endif()
  target_sources(xhttp PRIVATE proto_h3.c)
  target_compile_definitions(xhttp PUBLIC X_HAS_HTTP3)
  target_link_libraries(xhttp PRIVATE xquic PkgConfig::XHTTP_NGHTTP3)
  message(STATUS "xhttp: HTTP/3 server enabled (xquic, nghttp3)")
endif()

# ── permessage-deflate (zlib) ──────────────────────────────────────────
option(X_WS_DEFLATE "Enable WebSocket permessage-deflate" ON)
if(X_WS_DEFLATE)
  find_package(ZLIB QUIET)
  if(ZLIB_FOUND)
    target_compile_definitions(xhttp PUBLIC XHTTP_WS_DEFLATE)
    target_sources(xhttp PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/ws_deflate.c)
    target_link_libraries(xhttp PRIVATE ZLIB::ZLIB)
    message(STATUS "xhttp: permessage-deflate enabled (zlib)")
  else()
    message(STATUS "xhttp: zlib not found, permessage-deflate disabled")
  endif()
else()
  message(STATUS "xhttp: permessage-deflate disabled by user")
endif()

# ── TLS backend detection ──────────────────────────────────────────────
set(X_TLS_BACKEND "auto" CACHE STRING "TLS backend: auto, openssl, mbedtls, none")

if(X_TLS_BACKEND STREQUAL "none")
  message(STATUS "xhttp: TLS support disabled by user")
  target_sources(xhttp PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/ws_crypto_builtin.c)
  message(STATUS "xhttp: WS crypto = builtin (TLS disabled)")
elseif(X_TLS_BACKEND STREQUAL "openssl")
  find_package(OpenSSL REQUIRED)
  target_compile_definitions(xhttp PUBLIC X_HAS_OPENSSL)
  target_sources(xhttp PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/ws_crypto_openssl.c)
  target_link_libraries(xhttp PRIVATE OpenSSL::SSL OpenSSL::Crypto)
  message(STATUS "xhttp: TLS backend = OpenSSL (forced)")
elseif(X_TLS_BACKEND STREQUAL "mbedtls")
  find_package(MbedTLS REQUIRED)
  target_compile_definitions(xhttp PUBLIC X_HAS_MBEDTLS)
  target_sources(xhttp PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/ws_crypto_mbedtls.c)
  target_include_directories(xhttp BEFORE PRIVATE ${MbedTLS_INCLUDE_DIRS})
  target_link_libraries(xhttp PRIVATE MbedTLS::MbedTLS)
  message(STATUS "xhttp: TLS backend = mbedTLS (forced)")
elseif(X_TLS_BACKEND STREQUAL "auto")
  find_package(OpenSSL QUIET)
  if(OpenSSL_FOUND)
    target_compile_definitions(xhttp PUBLIC X_HAS_OPENSSL)
    target_sources(xhttp PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/ws_crypto_openssl.c)
    target_link_libraries(xhttp PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    message(STATUS "xhttp: TLS backend = OpenSSL (auto-detected)")
  else()
    find_package(MbedTLS QUIET)
    if(MbedTLS_FOUND)
      target_compile_definitions(xhttp PUBLIC X_HAS_MBEDTLS)
      target_sources(xhttp PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/ws_crypto_mbedtls.c)
      target_include_directories(xhttp BEFORE PRIVATE ${MbedTLS_INCLUDE_DIRS})
      target_link_libraries(xhttp PRIVATE MbedTLS::MbedTLS)
      message(STATUS "xhttp: TLS backend = mbedTLS (auto-detected)")
    else()
      message(STATUS "xhttp: No TLS library found, TLS support disabled")
      target_sources(xhttp PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/ws_crypto_builtin.c)
      message(STATUS "xhttp: WS crypto = builtin (no TLS library)")
    endif()
  endif()
else()
  message(WARNING "xhttp: Unknown X_TLS_BACKEND '${X_TLS_BACKEND}', TLS support disabled")
  target_sources(xhttp PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/ws_crypto_builtin.c)
  message(STATUS "xhttp: WS crypto = builtin (unknown TLS backend)")
endif()

option(XHTTP_BUILD_TESTS "Build xhttp tests" ${X_BUILD_TESTS})
if(XHTTP_BUILD_TESTS)
  file(GLOB_RECURSE XHTTP_TEST_SOURCES "*_test.cpp")
  # Exclude tests that use OpenSSL APIs directly; they require an
  # OpenSSL-backed TLS backend (cert generation, SSL_CTX, etc.).
  if(X_TLS_BACKEND STREQUAL "mbedtls")
    list(FILTER XHTTP_TEST_SOURCES EXCLUDE REGEX "server_tls_test")
    list(FILTER XHTTP_TEST_SOURCES EXCLUDE REGEX "https_test")
  endif()
  if(XHTTP_TEST_SOURCES)
    add_executable(xhttp_test ${XHTTP_TEST_SOURCES})
    target_link_libraries(xhttp_test PRIVATE xhttp Nghttp2::Nghttp2 GTest::gtest_main)
    if(X_HTTP3)
      target_link_libraries(xhttp_test PRIVATE xquic)
    endif()
    x_source_group(xhttp_test "${CMAKE_CURRENT_SOURCE_DIR}")
set_target_properties(xhttp_test PROPERTIES FOLDER "libx")
    # Link TLS library for integration tests (client-side TLS)
    if(TARGET OpenSSL::SSL)
      target_link_libraries(xhttp_test PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    elseif(TARGET MbedTLS::MbedTLS)
      target_include_directories(xhttp_test BEFORE PRIVATE ${MbedTLS_INCLUDE_DIRS})
      target_link_libraries(xhttp_test PRIVATE MbedTLS::MbedTLS)
      # libcurl may be linked against OpenSSL, so pull it in regardless
      find_package(OpenSSL QUIET)
      if(OpenSSL_FOUND AND TARGET OpenSSL::SSL)
        target_link_libraries(xhttp_test PRIVATE OpenSSL::SSL OpenSSL::Crypto)
      endif()
    endif()
    add_test(NAME xhttp_test COMMAND xhttp_test)
    set_tests_properties(xhttp_test PROPERTIES LABELS "libx")
  endif()
endif()
