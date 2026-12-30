/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <x/base/event.h>

#ifdef X_BUILDING_LIB
#error "X_BUILDING_LIB is private to the producer"
#endif

int main(void) {
  xEventLoop loop = xEventLoopCreate();
  if (!loop) return 1;
  xEventLoopDestroy(loop);
  return 0;
}
