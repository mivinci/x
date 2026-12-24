/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "tls_private.h"
#include "transport_private.h"

#if !defined(X_HAS_OPENSSL) && !defined(X_HAS_MBEDTLS)

/* Keep xnet linkable for plain transports and reject every TLS initializer. */
xTlsCtx xTlsCtxCreate(const xTlsConf *conf) {
  (void)conf;
  return NULL;
}

xTlsCtx xTlsClientCtxCreate(const xTlsConf *conf) {
  (void)conf;
  return NULL;
}

xTlsCtx xTlsCtxRetain(xTlsCtx ctx) {
  (void)ctx;
  return NULL;
}

void xTlsCtxDestroy(xTlsCtx ctx) {
  (void)ctx;
}

int xTlsCtxReload(xTlsCtx ctx, const xTlsConf *conf) {
  (void)ctx;
  (void)conf;
  return -1;
}

void *xTlsCtxGetNative(xTlsCtx ctx) {
  (void)ctx;
  return NULL;
}

int xTlsCtxIsServer(xTlsCtx ctx) {
  (void)ctx;
  return 0;
}

void xTransportTlsServerInit(xTransport *transport, xTlsCtx ctx, int fd) {
  (void)ctx;
  (void)fd;
  if (transport) *transport = (xTransport){0};
}

int xTransportTlsClientInit(xTransport *transport, xTlsCtx ctx, const char *hostname, int fd) {
  (void)transport;
  (void)ctx;
  (void)hostname;
  (void)fd;
  return -1;
}

#endif
