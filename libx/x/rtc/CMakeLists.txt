# Both the stand-alone ICE component and the WebRTC stack live under x/rtc.
add_library(xice ${X_LIB_TYPE}
  ice.h
  ice/candidate_private.h
  ice/ice_private.h
  ice/session.c
  ice/birthday.c
  ice/checklist.c
  ice/ports.c
  ice/relay.c
  ice/transport.c
  turn/turn_private.h
  turn/turn_client.c
  stun/stun_private.h
  stun/message.c)
target_compile_features(xice PRIVATE c_std_99)
target_link_libraries(xice PUBLIC xbase PRIVATE xcrypto)
set_target_properties(xice PROPERTIES FOLDER "libx" C_STANDARD 99 C_EXTENSIONS OFF)
x_source_group(xice "${CMAKE_CURRENT_SOURCE_DIR}")

option(XICE_BUILD_TESTS "Build ICE protocol tests" ${X_BUILD_TESTS})
if(XICE_BUILD_TESTS)
  # Exercise private codecs without exposing them in the shared library ABI.
  add_executable(xice_test test_host.cpp ice_test.cpp turn/turn_test.cpp turn/turn_client.c
    stun/message.c)
  target_link_libraries(xice_test PRIVATE xice xcrypto GTest::gtest)
  set_target_properties(xice_test PROPERTIES FOLDER "libx")
  add_test(NAME xice_test COMMAND xice_test)
  set_tests_properties(xice_test PROPERTIES LABELS "libx")
endif()

if(NOT "rtc" IN_LIST _x_selected)
  return()
endif()

set(rtc_backend "${X_TLS_BACKEND}")
if(rtc_backend STREQUAL "auto")
  find_package(OpenSSL QUIET)
  if(OpenSSL_FOUND)
    set(rtc_backend openssl)
  else()
    set(rtc_backend mbedtls)
  endif()
endif()
if(rtc_backend STREQUAL "openssl")
  find_package(OpenSSL REQUIRED)
  set(rtc_tls OpenSSL::SSL OpenSSL::Crypto)
  set(rtc_define XRTC_TLS_OPENSSL)
elseif(rtc_backend STREQUAL "mbedtls")
  find_package(MbedTLS REQUIRED)
  set(rtc_tls MbedTLS::MbedTLS)
  set(rtc_define XRTC_TLS_MBEDTLS)
else()
  message(FATAL_ERROR "Unsupported RTC DTLS backend: ${rtc_backend}")
endif()
message(STATUS "xrtc: DTLS backend = ${rtc_backend}")

# Reuse the same C99 protocol objects in the private tests and in xrtc.
add_library(xrtc_protocol OBJECT
  sdp.c
  datachannel/datachannel.c
  datachannel/dcep.c
  dtls/backend.c
  dtls/dtls.c
  dtls/${rtc_backend}.c
  sctp/association.c
  sctp/chunk.c
  sctp/congestion.c
  sctp/handshake.c
  sctp/packet.c
  sctp/reassembly.c
  sctp/reconfig.c
  sctp/reliability.c
  sctp/retransmit.c
  sctp/stream.c)
target_link_libraries(xrtc_protocol PRIVATE xcrypto ${rtc_tls})
target_compile_definitions(xrtc_protocol PRIVATE ${rtc_define})
set_target_properties(xrtc_protocol PROPERTIES FOLDER "libx" C_STANDARD 99 C_EXTENSIONS OFF
  POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)

add_library(xrtc ${X_LIB_TYPE} peer_connection.h peer_private.h peer_connection.c peer_inbox.c
  peer_signaling.c peer_transport.c
  $<TARGET_OBJECTS:xrtc_protocol>)
target_compile_features(xrtc PRIVATE c_std_99)
target_link_libraries(xrtc PUBLIC xice PRIVATE xcrypto ${rtc_tls})
set_target_properties(xrtc PROPERTIES FOLDER "libx" C_STANDARD 99 C_EXTENSIONS OFF)
x_source_group(xrtc "${CMAKE_CURRENT_SOURCE_DIR}")

option(XRTC_BUILD_TESTS "Build WebRTC protocol tests" ${X_BUILD_TESTS})
if(XRTC_BUILD_TESTS)
  add_executable(xrtc_protocol_test sdp_test.cpp datachannel/datachannel_test.cpp
    dtls/dtls_test.cpp sctp/sctp_test.cpp)
  target_link_libraries(xrtc_protocol_test PRIVATE xrtc_protocol xcrypto GTest::gtest_main)
  target_compile_definitions(xrtc_protocol_test PRIVATE ${rtc_define})
  set_target_properties(xrtc_protocol_test PROPERTIES FOLDER "libx")
  add_test(NAME xrtc_protocol_test COMMAND xrtc_protocol_test)
  set_tests_properties(xrtc_protocol_test PROPERTIES LABELS "libx")
  add_executable(xrtc_test test_host.cpp peer_connection_test.cpp)
  target_link_libraries(xrtc_test PRIVATE xrtc xice xcrypto GTest::gtest)
  target_compile_definitions(xrtc_test PRIVATE ${rtc_define})
  set_target_properties(xrtc_test PROPERTIES FOLDER "libx")
  add_test(NAME xrtc_test COMMAND xrtc_test)
  set_tests_properties(xrtc_test PROPERTIES LABELS "libx" TIMEOUT 60)
endif()
