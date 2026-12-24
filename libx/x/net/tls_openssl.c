/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tls_openssl.c - OpenSSL TLS context management
 *
 * Implements xTlsCtxCreate / xTlsCtxDestroy / xTlsCtxReload /
 * xTlsCtxGetNative for the OpenSSL backend.
 */

#ifdef X_HAS_OPENSSL

#include "tls_private.h"

#include <stdlib.h>
#include <string.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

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
  unsigned       refs;
  SSL_CTX       *ssl_ctx;
  unsigned char *alpn_wire; /**< Wire-encoded ALPN list, or NULL */
  size_t         alpn_wire_len;
  int            is_server; /**< Non-zero if server mode */
};

static int alpn_select_cb(SSL *ssl, const unsigned char **out, unsigned char *outlen,
                          const unsigned char *in, unsigned int inlen, void *arg) {
  (void)ssl;
  xTlsCtxOpenSSL_ *ctx = (xTlsCtxOpenSSL_ *)arg;

  if (!ctx->alpn_wire || ctx->alpn_wire_len == 0) return SSL_TLSEXT_ERR_NOACK;

  if (SSL_select_next_proto((unsigned char **)out, outlen, ctx->alpn_wire,
                            (unsigned int)ctx->alpn_wire_len, in,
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

static xTlsCtx create_context(const xTlsConf *conf, int is_server) {
  if (!conf || !!conf->cert != !!conf->key) return NULL;

  SSL_CTX *ssl_ctx = new_ssl_ctx(is_server ? TLS_server_method() : TLS_client_method());
  if (!ssl_ctx) {
    xLog(false, "xnet: SSL_CTX_new failed");
    return NULL;
  }

  /* Set minimum TLS version to 1.2 */
  SSL_CTX_set_min_proto_version(ssl_ctx, TLS1_2_VERSION);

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
  if (conf->ca && (is_server || !conf->skip_verify)) {
    if (SSL_CTX_load_verify_locations(ssl_ctx, conf->ca, NULL) != 1) goto fail;
  } else if (!is_server && !conf->skip_verify) {
    if (SSL_CTX_set_default_verify_paths(ssl_ctx) != 1) goto fail;
  }
  int verify = SSL_VERIFY_NONE;
  if (!conf->skip_verify)
    verify = SSL_VERIFY_PEER | (is_server ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0);
  SSL_CTX_set_verify(ssl_ctx, verify, NULL);

  /* Allocate wrapper */
  xTlsCtxOpenSSL_ *ctx = (xTlsCtxOpenSSL_ *)calloc(1, sizeof(xTlsCtxOpenSSL_));
  if (!ctx) goto fail;
  ctx->refs          = 1;
  ctx->ssl_ctx       = ssl_ctx;
  ctx->alpn_wire     = NULL;
  ctx->alpn_wire_len = 0;
  ctx->is_server     = is_server;

  /* Configure ALPN (parameterized) */
  if (conf->alpn) {
    /* Calculate wire-encoded length */
    size_t total = 0;
    for (const char **p = conf->alpn; *p; p++) {
      size_t slen = strlen(*p);
      if (slen > 255) continue; /* Skip invalid entries */
      total += 1 + slen;
    }
    if (total > 0) {
      ctx->alpn_wire = (unsigned char *)malloc(total);
      if (ctx->alpn_wire) {
        ctx->alpn_wire_len = total;
        unsigned char *dst = ctx->alpn_wire;
        for (const char **p = conf->alpn; *p; p++) {
          size_t slen = strlen(*p);
          if (slen > 255) continue;
          *dst++ = (unsigned char)slen;
          memcpy(dst, *p, slen);
          dst += slen;
        }
      }
    }
    if (is_server) {
      /* Server: register ALPN selection callback */
      SSL_CTX_set_alpn_select_cb(ssl_ctx, alpn_select_cb, ctx);
    } else {
      /* Client: advertise ALPN protocols */
      SSL_CTX_set_alpn_protos(ssl_ctx, ctx->alpn_wire, (unsigned int)ctx->alpn_wire_len);
    }
  }

  return (xTlsCtx)ctx;

fail:
  SSL_CTX_free(ssl_ctx);
  return NULL;
}

xTlsCtx xTlsCtxCreate(const xTlsConf *conf) {
  return create_context(conf, conf && conf->cert && conf->key);
}

xTlsCtx xTlsClientCtxCreate(const xTlsConf *conf) {
  return create_context(conf, 0);
}

xTlsCtx xTlsCtxRetain(xTlsCtx raw) {
  if (raw) xAtomicAdd(&((xTlsCtxOpenSSL_ *)raw)->refs, 1, xAtomicRelaxed);
  return raw;
}

void xTlsCtxDestroy(xTlsCtx raw) {
  if (!raw) return;
  xTlsCtxOpenSSL_ *ctx = (xTlsCtxOpenSSL_ *)raw;
  if (xAtomicSub(&ctx->refs, 1, xAtomicAcqRel)) return;
  if (ctx->ssl_ctx) SSL_CTX_free(ctx->ssl_ctx);
  free(ctx->alpn_wire);
  free(ctx);
}

int xTlsCtxReload(xTlsCtx raw, const xTlsConf *conf) {
  if (!raw || !conf || !conf->cert || !conf->key) return -1;

  xTlsCtxOpenSSL_ *ctx     = (xTlsCtxOpenSSL_ *)raw;
  SSL_CTX         *ssl_ctx = ctx->ssl_ctx;

  /* Load new certificate */
  if (SSL_CTX_use_certificate_chain_file(ssl_ctx, conf->cert) != 1) {
    xLog(false, "xnet: reload: failed to load certificate: %s", conf->cert);
    return -1;
  }

  /* Load new private key */
  if (SSL_CTX_use_PrivateKey_file(ssl_ctx, conf->key, SSL_FILETYPE_PEM) != 1) {
    xLog(false, "xnet: reload: failed to load private key: %s", conf->key);
    return -1;
  }

  /* Verify private key matches certificate */
  if (SSL_CTX_check_private_key(ssl_ctx) != 1) {
    xLog(false, "xnet: reload: private key does not match certificate");
    return -1;
  }

  /* Reload CA certificate (optional) */
  if (conf->ca) {
    if (SSL_CTX_load_verify_locations(ssl_ctx, conf->ca, NULL) != 1) {
      xLog(false, "xnet: reload: failed to load CA certificate: %s", conf->ca);
      return -1;
    }
  }

  /* Update verification mode */
  if (conf->skip_verify) {
    SSL_CTX_set_verify(ssl_ctx, SSL_VERIFY_NONE, NULL);
  } else {
    SSL_CTX_set_verify(ssl_ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
  }

  /* Update ALPN if provided */
  if (conf->alpn) {
    size_t total = 0;
    for (const char **p = conf->alpn; *p; p++) {
      size_t slen = strlen(*p);
      if (slen > 255) continue;
      total += 1 + slen;
    }
    if (total > 0) {
      unsigned char *new_wire = (unsigned char *)malloc(total);
      if (new_wire) {
        unsigned char *dst = new_wire;
        for (const char **p = conf->alpn; *p; p++) {
          size_t slen = strlen(*p);
          if (slen > 255) continue;
          *dst++ = (unsigned char)slen;
          memcpy(dst, *p, slen);
          dst += slen;
        }
        free(ctx->alpn_wire);
        ctx->alpn_wire     = new_wire;
        ctx->alpn_wire_len = total;
      }
    }
  }

  return 0;
}

void *xTlsCtxGetNative(xTlsCtx raw) {
  if (!raw) return NULL;
  xTlsCtxOpenSSL_ *ctx = (xTlsCtxOpenSSL_ *)raw;
  return ctx->ssl_ctx;
}

int xTlsCtxIsServer(xTlsCtx raw) {
  if (!raw) return 0;
  xTlsCtxOpenSSL_ *ctx = (xTlsCtxOpenSSL_ *)raw;
  return ctx->is_server;
}

#endif /* X_HAS_OPENSSL */
