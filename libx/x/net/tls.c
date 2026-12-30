/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "tls_private.h"

#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)

#include <stdlib.h>

#include <x/base/atomic.h>
#include <x/base/thread.h>

/* Listeners retain this handle across reloads. A transport takes a reference
 * to just the configuration selected at initialization, even if its first
 * handshake step happens after a reload or listener teardown. */
XDEF_STRUCT(xTlsCtx_) {
  unsigned    refs;
  int         is_server;
  xMutex      mutex;
  xTlsConfig *current;
};

static xTlsCtx create_context(const xTlsConf *conf, int is_server) {
  if (!conf || !!conf->cert != !!conf->key) return NULL;

  xTlsCtx_ *ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;
  ctx->current = xTlsConfigCreate(conf, is_server, NULL);
  if (!ctx->current) {
    free(ctx);
    return NULL;
  }
  ctx->refs      = 1;
  ctx->is_server = is_server;
  xMutexInit(&ctx->mutex);
  return ctx;
}

xTlsCtx xTlsCtxCreate(const xTlsConf *conf) {
  return create_context(conf, conf && conf->cert && conf->key);
}

xTlsCtx xTlsClientCtxCreate(const xTlsConf *conf) {
  return create_context(conf, 0);
}

xTlsCtx xTlsCtxRetain(xTlsCtx raw) {
  xTlsCtx_ *ctx = raw;
  if (ctx) xAtomicAdd(&ctx->refs, 1, xAtomicRelaxed);
  return ctx;
}

void xTlsCtxDestroy(xTlsCtx raw) {
  xTlsCtx_ *ctx = raw;
  if (!ctx || xAtomicSub(&ctx->refs, 1, xAtomicAcqRel)) return;
  xTlsConfigRelease(ctx->current);
  xMutexDestroy(&ctx->mutex);
  free(ctx);
}

xTlsConfig *xTlsCtxAcquireConfig(xTlsCtx raw) {
  xTlsCtx_ *ctx = raw;
  /* Selection and retention must be indivisible with respect to replacement. */
  xMutexLock(&ctx->mutex);
  xTlsConfig *config = ctx->current;
  xAtomicAdd(&config->refs, 1, xAtomicRelaxed);
  xMutexUnlock(&ctx->mutex);
  return config;
}

void xTlsConfigRelease(xTlsConfig *config) {
  if (!xAtomicSub(&config->refs, 1, xAtomicAcqRel)) xTlsConfigFree(config);
}

int xTlsCtxReload(xTlsCtx raw, const xTlsConf *conf) {
  xTlsCtx_ *ctx = raw;
  if (!ctx || !conf || !conf->cert || !conf->key) return -1;

  for (;;) {
    /* Parse files and validate the complete replacement outside the lock.
     * A certificate-only reload inherits the current CA and ALPN settings. */
    xTlsConfig *previous = xTlsCtxAcquireConfig(ctx);
    xTlsConfig *next     = xTlsConfigCreate(conf, ctx->is_server, previous);
    if (!next) {
      xTlsConfigRelease(previous);
      return -1;
    }
    xMutexLock(&ctx->mutex);
    int publish = ctx->current == previous;
    if (publish) ctx->current = next;
    xMutexUnlock(&ctx->mutex);
    xTlsConfigRelease(previous); /* Drop the temporary pin. */
    if (publish) {
      xTlsConfigRelease(previous); /* Drop the handle's old reference. */
      return 0;
    }
    /* Another reload won. Rebuild with its inherited settings. */
    xTlsConfigRelease(next);
  }
}

void *xTlsCtxGetNative(xTlsCtx raw) {
  xTlsCtx_ *ctx = raw;
  if (!ctx) return NULL;
  xMutexLock(&ctx->mutex);
  void *native = ctx->current->native;
  xMutexUnlock(&ctx->mutex);
  return native;
}

int xTlsCtxIsServer(xTlsCtx raw) {
  xTlsCtx_ *ctx = raw;
  return ctx && ctx->is_server;
}

#endif
