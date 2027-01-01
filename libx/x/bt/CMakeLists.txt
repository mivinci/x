add_library(xbt ${X_LIB_TYPE}
  bt.h metainfo.h metainfo.c verify.c bencode.c magnet.c
  session.c job.c read.c storage.c picker.c transport.c peer.c
  extension.c proofs.c discovery.c tracker.c dht.c)
target_compile_features(xbt PRIVATE c_std_99)
target_link_libraries(xbt PUBLIC xbase PRIVATE xcrypto)
if(WIN32)
  target_link_libraries(xbt PRIVATE ws2_32)
endif()
set_target_properties(xbt PROPERTIES FOLDER "libx" C_STANDARD 99 C_EXTENSIONS OFF)
x_source_group(xbt "${CMAKE_CURRENT_SOURCE_DIR}")

option(XBT_BUILD_TESTS "Build BitTorrent protocol tests" ${X_BUILD_TESTS})
if(XBT_BUILD_TESTS)
  # The internal codecs are deliberately absent from the shared ABI.
  add_executable(xbt_test metainfo_test.cpp layout_test.cpp bencode_test.cpp magnet_test.cpp
    session_test.cpp discovery_test.cpp bencode.c magnet.c)
  target_link_libraries(xbt_test PRIVATE xbt xcrypto GTest::gtest_main)
  add_executable(xbt_host_test host_test.c)
  target_link_libraries(xbt_host_test PRIVATE xbt xcrypto)
  set_target_properties(xbt_host_test PROPERTIES C_STANDARD 99 C_EXTENSIONS OFF)
  add_test(NAME xbt_host_test COMMAND xbt_host_test)
  add_test(NAME xbt_test COMMAND xbt_test)
  set_tests_properties(xbt_test xbt_host_test PROPERTIES LABELS "libx" TIMEOUT 60)
endif()
