/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise.h - Promise values, operations, combinators, utilities and
 * coroutine support.
 */

#ifndef XPP_PROMISE_H
#define XPP_PROMISE_H

#include <xpp/compiler.h>

// IWYU pragma: begin_exports
#include <xpp/event.h>
#include <xpp/promise/adapter.h>
#include <xpp/promise/combinators.h>
#include <xpp/promise/core.h>
#include <xpp/promise/error.h>
#include <xpp/promise/operation.h>
#include <xpp/promise/utils.h>

#if XPP_HAS_COROUTINES
#include <xpp/promise/coroutine.h>
#endif

// IWYU pragma: end_exports

#endif // XPP_PROMISE_H
