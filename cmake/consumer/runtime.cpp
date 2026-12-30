/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <xpp/promise.h>
#include <xpp/runtime.h>

int main() {
  XPP_IF_OK(runtime, xpp::Runtime::builder().build()) {
    auto value =
      runtime->block_on([] { return xpp::resolve(21).then([](int n) { return n * 2; }); });
    return value == 42 ? 0 : 1;
  }
  return 2;
}
