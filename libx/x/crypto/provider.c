/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "provider.h"

#include <time.h>

#if defined(XCRYPTO_OPENSSL)
#include <openssl/ssl.h>
#elif defined(XCRYPTO_MBEDTLS)
#include <mbedtls/version.h>
#if MBEDTLS_VERSION_MAJOR >= 4 || defined(MBEDTLS_USE_PSA_CRYPTO)
#include <psa/crypto.h>
#endif
#endif

#include <x/base/thread.h>

xErrno xCryptoProviderInit(void) {
#if defined(__GLIBC__) && (defined(XCRYPTO_OPENSSL) || defined(XCRYPTO_MBEDTLS))
  // glibc can lazily read zoneinfo even during UTC certificate conversion.
  static xOnce timezone_once = X_ONCE_INIT;
  xOnceCall(&timezone_once, tzset);
#endif
#if defined(XCRYPTO_OPENSSL)
  if (OPENSSL_init_ssl(0, NULL) != 1) return xErrno_SysError;
#elif defined(XCRYPTO_MBEDTLS) && (MBEDTLS_VERSION_MAJOR >= 4 || defined(MBEDTLS_USE_PSA_CRYPTO))
  if (psa_crypto_init() != PSA_SUCCESS) return xErrno_SysError;
#endif
  return xErrno_Ok;
}
