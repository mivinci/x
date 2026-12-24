/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise.h - Promise values, operations and coroutine support.
 */

#ifndef XPP_PROMISE_H
#define XPP_PROMISE_H

#include <xpp/compiler.h>
#include <xpp/promise/core.h>
#include <xpp/promise/operation.h>

#if XPP_HAS_COROUTINES
// C++20 callers have always had access to the combinators through this header.
#include <xpp/promise/combinators.h>
#include <xpp/promise/coroutine.h>
#endif

#endif // XPP_PROMISE_H
