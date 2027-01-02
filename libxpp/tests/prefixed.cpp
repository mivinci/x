/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <xpp/test/prefixed.h>

#if defined(TEST) || defined(TEST_F) || defined(EXPECT) || defined(EXPECT_EQ) || defined(REQUIRE)
#error "The prefixed entry point exported short names"
#endif

XPP_TEST(Prefixed, Standalone) {
  XPP_REQUIRE(true);
  XPP_EXPECT_EQ(1, 1);
}
