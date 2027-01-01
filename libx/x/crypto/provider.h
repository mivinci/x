/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XCRYPTO_PROVIDER_H
#define XCRYPTO_PROVIDER_H

#include <x/base/base.h>
#include <x/base/error.h>

/**
 * Initialize the configured provider at host startup, after setting process
 * policy and before starting protocol work. This can load system configuration,
 * certificate time-zone data and entropy. Repeated calls are supported.
 * The built-in hash backend needs no initialization.
 */
XCAPI(xErrno) xCryptoProviderInit(void);

#endif /* XCRYPTO_PROVIDER_H */
