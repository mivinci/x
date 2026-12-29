# QUIC uses OpenSSL's TLS 1.3 callbacks independently of xnet's TLS backend.
if(WIN32)
  message(FATAL_ERROR "X_QUIC requires POSIX datagram sockets")
endif()
find_package(OpenSSL 3.5 REQUIRED COMPONENTS SSL Crypto)
find_package(PkgConfig REQUIRED)
pkg_check_modules(XQUIC_NGTCP2 REQUIRED IMPORTED_TARGET
  libngtcp2_crypto_ossl>=1.24.0 libngtcp2>=1.24.0)

# Distributions may build OpenSSL without the QUIC TLS provider API or
# install a crypto adapter compiled against a different SSL implementation.
include(CheckCSourceCompiles)
include(CMakePushCheckState)
set(XQUIC_LIBRARIES PkgConfig::XQUIC_NGTCP2 OpenSSL::SSL OpenSSL::Crypto)
cmake_push_check_state(RESET)
set(CMAKE_REQUIRED_LIBRARIES ${XQUIC_LIBRARIES})
check_c_source_compiles([=[
  #include <ngtcp2/ngtcp2.h>
  #include <ngtcp2/ngtcp2_crypto_ossl.h>
  #include <openssl/ssl.h>
  int main(void) {
    ngtcp2_callbacks callbacks = {0};
    ngtcp2_settings settings;
    ngtcp2_settings_default(&settings);
    SSL_CTX *ctx = SSL_CTX_new(TLS_method());
    SSL *ssl = SSL_new(ctx);
    int ok = callbacks.recv_stop_sending == NULL && SSL_set_quic_tls_cbs(ssl, NULL, NULL) &&
             ngtcp2_crypto_ossl_configure_client_session(ssl) == 0 &&
             ngtcp2_crypto_ossl_configure_server_session(ssl) == 0;
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    return !ok;
  }
]=] XQUIC_BACKEND_LINKS)
cmake_pop_check_state()
if(NOT XQUIC_BACKEND_LINKS)
  message(FATAL_ERROR
    "X_QUIC needs compatible libngtcp2 and libngtcp2_crypto_ossl (1.24+) "
    "and OpenSSL 3.5+ with SSL_set_quic_tls_cbs. Check PKG_CONFIG_PATH and OPENSSL_ROOT_DIR.")
endif()

add_library(xquic ${X_LIB_TYPE} connection.c dispatcher.c endpoint.c stream.c tls.c quic.h quic_private.h)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  cmake_push_check_state(RESET)
  set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
  check_c_source_compiles([=[
    #include <sys/socket.h>
    int main(void) {
      struct mmsghdr msg = {0};
      return recvmmsg(-1, &msg, 1, MSG_DONTWAIT, 0) + sendmmsg(-1, &msg, 1, MSG_DONTWAIT);
    }
  ]=] XQUIC_HAS_MMSG)
  cmake_pop_check_state()
  if(XQUIC_HAS_MMSG)
    target_compile_definitions(xquic PRIVATE XQUIC_HAS_MMSG=1)
  endif()
endif()
target_compile_features(xquic PRIVATE c_std_99)
target_compile_definitions(xquic PUBLIC X_HAS_QUIC)
target_include_directories(xquic PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../..")
target_link_libraries(xquic PUBLIC xbase PRIVATE xbuf ${XQUIC_LIBRARIES})
set_target_properties(xquic PROPERTIES FOLDER "libx")
x_source_group(xquic "${CMAKE_CURRENT_SOURCE_DIR}")

option(XQUIC_BUILD_TESTS "Build xquic tests" ${X_BUILD_TESTS})
if(XQUIC_BUILD_TESTS)
  add_executable(xquic_test quic_test.cpp test_cert.h)
  target_link_libraries(xquic_test PRIVATE xquic GTest::gtest_main)
  set_target_properties(xquic_test PROPERTIES FOLDER "libx")
  add_test(NAME xquic_test COMMAND xquic_test)
  set_tests_properties(xquic_test PROPERTIES LABELS "libx")
endif()
