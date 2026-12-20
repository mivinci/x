/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tls_private.h - Internal TLS helpers (not part of the public API)
 */

#ifndef XNET_TLS_PRIVATE_H
#define XNET_TLS_PRIVATE_H

#include <x/net/tls.h>

/** Hold a reference for an asynchronous request or an active transport. */
XCAPI_LOCAL(xTlsCtx) xTlsCtxRetain(xTlsCtx ctx);

/**
 * @brief Get the native TLS context pointer.
 *
 * Returns the underlying SSL_CTX* (OpenSSL) or mbedtls_ssl_config*
 * (mbedTLS) from the opaque xTlsCtx handle. Used internally by
 * transport layers to create per-connection SSL objects.
 *
 * @param ctx  TLS context handle (must not be NULL).
 * @return     Native TLS context pointer, or NULL.
 */
XCAPI(void *) xTlsCtxGetNative(xTlsCtx ctx);

/**
 * @brief Check if the TLS context is in server mode.
 *
 * @param ctx  TLS context handle (must not be NULL).
 * @return     Non-zero if server mode, 0 if client mode.
 */
XCAPI(int) xTlsCtxIsServer(xTlsCtx ctx);

#endif /* XNET_TLS_PRIVATE_H */
