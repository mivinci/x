/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdio>
#include <cstdlib>

#include <gtest/gtest.h>

#include <x/crypto/provider.h>

int main(int argc, char **argv) {
  // The ordinary suite exercises lazy initialization. The I/O check also
  // measures the first protocol call after explicit host initialization.
  if (std::getenv("XRTC_TEST_PREPARE_PROVIDER") && xCryptoProviderInit() != xErrno_Ok) {
    std::fputs("Cannot initialize the test host's crypto provider\n", stderr);
    return 1;
  }
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
