/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tls_openssl.c - Native OpenSSL configuration and credential validation
 */

#ifdef X_HAS_OPENSSL

#include "tls_private.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/ssl.h>
#include <openssl/x509_vfy.h>

#include <x/base/atomic.h>
#include <x/base/log.h>
#include <x/base/thread.h>

/* ═══════════════════════════════════════════════════════════════════
 *  ALPN callback (server-side, parameterized)
 * ═══════════════════════════════════════════════════════════════════
 */

/**
 * Internal state that wraps SSL_CTX and the wire-encoded ALPN list.
 */
XDEF_STRUCT(xTlsCtxOpenSSL_) {
  xTlsConfig     base;
  int            has_ca;
  unsigned char *alpn_wire; /**< Wire-encoded ALPN list, or NULL */
  unsigned int   alpn_wire_len;
};

static int alpn_select_cb(SSL *ssl, const unsigned char **out, unsigned char *outlen,
                          const unsigned char *in, unsigned int inlen, void *arg) {
  (void)ssl;
  xTlsCtxOpenSSL_ *ctx = (xTlsCtxOpenSSL_ *)arg;

  if (SSL_select_next_proto((unsigned char **)out, outlen, ctx->alpn_wire, ctx->alpn_wire_len, in,
                            inlen) != OPENSSL_NPN_NEGOTIATED) {
    return SSL_TLSEXT_ERR_NOACK;
  }
  return SSL_TLSEXT_ERR_OK;
}

/* ═══════════════════════════════════════════════════════════════════
 *  TLS context management (server + client)
 * ═══════════════════════════════════════════════════════════════════
 */

/* TSan reports overlapping accesses in libcrypto during concurrent first
 * SSL_CTX_new calls, even after OPENSSL_init_ssl. Let one call finish first.
 * Certificate loading and handshakes stay outside this startup gate. */
static xOnce  ctx_once = X_ONCE_INIT;
static xMutex ctx_mutex;
static int    ctx_ready;

static void init_ctx_mutex(void) {
  xMutexInit(&ctx_mutex);
}

static SSL_CTX *new_ssl_ctx(const SSL_METHOD *method) {
  if (!xAtomicLoad(&ctx_ready, xAtomicAcquire)) {
    xOnceCall(&ctx_once, init_ctx_mutex);
    xMutexLock(&ctx_mutex);
    if (!xAtomicLoad(&ctx_ready, xAtomicRelaxed)) {
      SSL_CTX *ctx = SSL_CTX_new(method);
      if (ctx) xAtomicStore(&ctx_ready, 1, xAtomicRelease);
      xMutexUnlock(&ctx_mutex);
      return ctx;
    }
    xMutexUnlock(&ctx_mutex);
  }
  return SSL_CTX_new(method);
}

static int copy_password(char *buf, int size, int writing, void *arg) {
  (void)writing;
  if (!arg || size <= 0) return 0;
  const char *password = arg;
  size_t      len      = strlen(password);
  if (len >= (size_t)size) return 0;
  memcpy(buf, password, len + 1);
  return (int)len;
}

static int configure_alpn(xTlsCtxOpenSSL_ *ctx, const char **alpn, int is_server,
                          const xTlsCtxOpenSSL_ *old) {
  if (alpn) {
    for (const char **p = alpn; *p; ++p) {
      size_t len = strlen(*p);
      /* The 16-bit extension length includes a two-byte list length. */
      if (!len || len > UINT8_MAX || ctx->alpn_wire_len + 1 + len > UINT16_MAX - 2) return -1;
      ctx->alpn_wire_len += 1 + (unsigned int)len;
    }
  } else if (old) {
    ctx->alpn_wire_len = old->alpn_wire_len;
  }
  if (!ctx->alpn_wire_len) return 0;
  ctx->alpn_wire = malloc(ctx->alpn_wire_len);
  if (!ctx->alpn_wire) return -1;
  if (alpn) {
    unsigned char *dst = ctx->alpn_wire;
    for (const char **p = alpn; *p; ++p) {
      size_t len = strlen(*p);
      *dst++     = (unsigned char)len;
      memcpy(dst, *p, len);
      dst += len;
    }
  } else {
    memcpy(ctx->alpn_wire, old->alpn_wire, ctx->alpn_wire_len);
  }

  if (is_server) {
    SSL_CTX_set_alpn_select_cb(ctx->base.native, alpn_select_cb, ctx);
    return 0;
  }
  return SSL_CTX_set_alpn_protos(ctx->base.native, ctx->alpn_wire, ctx->alpn_wire_len);
}

void xTlsConfigFree(xTlsConfig *config) {
  xTlsCtxOpenSSL_ *ctx = xContainerOf(config, xTlsCtxOpenSSL_, base);
  SSL_CTX_free(config->native);
  free(ctx->alpn_wire);
  free(ctx);
}

xTlsConfig *xTlsConfigCreate(const xTlsConf *conf, int is_server, const xTlsConfig *previous) {
  const xTlsCtxOpenSSL_ *old = previous ? xContainerOf(previous, xTlsCtxOpenSSL_, base) : NULL;
  xTlsCtxOpenSSL_       *ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;
  SSL_CTX *ssl_ctx = new_ssl_ctx(is_server ? TLS_server_method() : TLS_client_method());
  if (!ssl_ctx) {
    xLog(false, "xnet: SSL_CTX_new failed");
    free(ctx);
    return NULL;
  }
  ctx->base.refs   = 1;
  ctx->base.native = ssl_ctx;
  if (SSL_CTX_set_min_proto_version(ssl_ctx, TLS1_2_VERSION) != 1) goto fail;

  if (conf->cert) {
    if (SSL_CTX_use_certificate_chain_file(ssl_ctx, conf->cert) != 1) goto fail;
    /* Load keys without interactive password prompts. The configuration
     * and passphrase are borrowed only during context creation. */
    SSL_CTX_set_default_passwd_cb(ssl_ctx, copy_password);
    SSL_CTX_set_default_passwd_cb_userdata(ssl_ctx, (void *)conf->key_password);
    int ok = SSL_CTX_use_PrivateKey_file(ssl_ctx, conf->key, SSL_FILETYPE_PEM);
    SSL_CTX_set_default_passwd_cb_userdata(ssl_ctx, NULL);
    if (ok != 1 || SSL_CTX_check_private_key(ssl_ctx) != 1) goto fail;
  }
  if (conf->ca && (is_server || !conf->skip_verify || previous)) {
    if (SSL_CTX_load_verify_locations(ssl_ctx, conf->ca, NULL) != 1) goto fail;
    ctx->has_ca = 1;
  } else if (old && old->has_ca) {
    /* Share only when the caller omitted a replacement. Loading new roots
     * into an inherited store would change trust for existing connections. */
    X509_STORE *store = SSL_CTX_get_cert_store(old->base.native);
    if (!store || X509_STORE_up_ref(store) != 1) goto fail;
    SSL_CTX_set_cert_store(ssl_ctx, store);
    ctx->has_ca = 1;
  } else if (!is_server && !conf->skip_verify) {
    if (SSL_CTX_set_default_verify_paths(ssl_ctx) != 1) goto fail;
    ctx->has_ca = 1;
  }
  int verify = SSL_VERIFY_NONE;
  if (!conf->skip_verify)
    verify = SSL_VERIFY_PEER | (is_server ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0);
  SSL_CTX_set_verify(ssl_ctx, verify, NULL);
  if (configure_alpn(ctx, conf->alpn, is_server, old) != 0) goto fail;
  return &ctx->base;

fail:
  xTlsConfigFree(&ctx->base);
  return NULL;
}

#endif /* X_HAS_OPENSSL */
