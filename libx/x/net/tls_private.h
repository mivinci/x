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

/** Hold the reloadable handle for a listener or an asynchronous request. */
XCAPI_LOCAL(xTlsCtx) xTlsCtxRetain(xTlsCtx ctx);

#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)
/* Each backend embeds this in its immutable configuration. Native pointers
 * and callback data stay valid until the last transport releases its pin. */
XDEF_STRUCT(xTlsConfig) {
  unsigned refs;
  void    *native;
};

XCAPI_LOCAL(xTlsConfig *)
xTlsConfigCreate(const xTlsConf *conf, int is_server, const xTlsConfig *previous);
XCAPI_LOCAL(void) xTlsConfigFree(xTlsConfig *config);

/** Pin the current configuration before setting up a transport. */
XCAPI_LOCAL(xTlsConfig *) xTlsCtxAcquireConfig(xTlsCtx ctx);
XCAPI_LOCAL(void) xTlsConfigRelease(xTlsConfig *config);
#endif

/**
 * @brief Get the native TLS context pointer.
 *
 * Returns the underlying SSL_CTX* (OpenSSL) or mbedtls_ssl_config*
 * (mbedTLS). This borrowed pointer requires external exclusion of reload
 * and destruction. Transports use xTlsCtxAcquireConfig() instead.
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
