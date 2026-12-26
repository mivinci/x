/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * transport_openssl.c - OpenSSL per-connection TLS transport
 *
 * Provides both server-side and client-side TLS transport using OpenSSL.
 * TLS context management (xTlsCtxCreate etc.) lives in tls_openssl.c.
 */

#ifdef X_HAS_OPENSSL

#include "tls_private.h"
#include "transport.h"
#include "transport_private.h"

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <x/base/log.h>

/* ═══════════════════════════════════════════════════════════════════
 *  Per-connection TLS state (shared by server and client)
 * ═══════════════════════════════════════════════════════════════════
 */

XDEF_STRUCT(xTlsOpenSSL_) {
  SSL    *ssl;
  xTlsCtx tls_ctx; /**< Keeps the ALPN callback data alive through SSL_free. */
  int     fd;
  int     wait_direction; /**< Last TLS wait direction (Done when not waiting). */
  char    alpn_result[16];
#if X_TRACING
  xTransportTlsTrace_ trace;
#endif
};

/* ═══════════════════════════════════════════════════════════════════
 *  Transport vtable callbacks (shared by server and client)
 * ═══════════════════════════════════════════════════════════════════
 */

static ssize_t openssl_read(void *ctx, void *buf, size_t len) {
  xTlsOpenSSL_ *t   = (xTlsOpenSSL_ *)ctx;
  t->wait_direction = xTransportResult_Done;
  ERR_clear_error();
  int n = SSL_read(t->ssl, buf, (int)len);
  if (n > 0) return (ssize_t)n;

  int err = SSL_get_error(t->ssl, n);
  switch (err) {
  case SSL_ERROR_WANT_READ:
    t->wait_direction = xTransportResult_WantRead;
    errno             = EAGAIN;
    return -1;
  case SSL_ERROR_WANT_WRITE:
    t->wait_direction = xTransportResult_WantWrite;
    errno             = EAGAIN;
    return -1;
  case SSL_ERROR_ZERO_RETURN:
    return 0; /* Clean shutdown (EOF) */
  default:
    errno = EIO;
    return -1;
  }
}

static ssize_t openssl_writev(void *ctx, const struct iovec *iov, int iovcnt) {
  xTlsOpenSSL_ *t     = (xTlsOpenSSL_ *)ctx;
  ssize_t       total = 0;
  t->wait_direction   = xTransportResult_Done;

  for (int i = 0; i < iovcnt; i++) {
    if (iov[i].iov_len == 0) continue;

    ERR_clear_error();
    int n = SSL_write(t->ssl, iov[i].iov_base, (int)iov[i].iov_len);
    if (n > 0) {
      total += n;
      if ((size_t)n < iov[i].iov_len) break; /* Partial write */
      continue;
    }

    int err = SSL_get_error(t->ssl, n);
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
      if (total > 0) break;
      t->wait_direction =
        err == SSL_ERROR_WANT_READ ? xTransportResult_WantRead : xTransportResult_WantWrite;
      errno = EAGAIN;
      return -1;
    }
    if (total > 0) break;
    errno = EIO;
    return -1;
  }

  return total;
}

int xTransportWant(const xTransport *transport) {
  if (!transport || transport->read != openssl_read || !transport->ctx)
    return xTransportResult_Done;
  return ((const xTlsOpenSSL_ *)transport->ctx)->wait_direction;
}

static int openssl_handshake(void *ctx) {
  xTlsOpenSSL_ *t = (xTlsOpenSSL_ *)ctx;
#if X_TRACING
  xTransportTlsTraceBegin_(&t->trace);
#endif
  ERR_clear_error();
  int ret = SSL_do_handshake(t->ssl);
  if (ret == 1) {
    /* Handshake complete: cache ALPN result */
    const unsigned char *alpn_data = NULL;
    unsigned int         alpn_len  = 0;
    SSL_get0_alpn_selected(t->ssl, &alpn_data, &alpn_len);
    if (alpn_data && alpn_len > 0 && alpn_len < sizeof(t->alpn_result)) {
      memcpy(t->alpn_result, alpn_data, alpn_len);
      t->alpn_result[alpn_len] = '\0';
    } else {
      t->alpn_result[0] = '\0';
    }
#if X_TRACING
    xTransportTlsTraceEnd_(&t->trace, 0);
#endif
    return xTransportResult_Done;
  }

  int err = SSL_get_error(t->ssl, ret);
  switch (err) {
  case SSL_ERROR_WANT_READ:
    return xTransportResult_WantRead;
  case SSL_ERROR_WANT_WRITE:
    return xTransportResult_WantWrite;
  default:
#if X_TRACING
    xTransportTlsTraceEnd_(&t->trace, (uint64_t)xErrno_SysError);
#endif
    return xTransportResult_Error;
  }
}

static const char *openssl_alpn(void *ctx) {
  xTlsOpenSSL_ *t = (xTlsOpenSSL_ *)ctx;
  if (t->alpn_result[0] == '\0') return NULL;
  return t->alpn_result;
}

static void openssl_destroy(void *ctx) {
  xTlsOpenSSL_ *t = (xTlsOpenSSL_ *)ctx;
#if X_TRACING
  if (!t->trace.ended && t->trace.context.sink)
    xTransportTlsTraceEnd_(&t->trace, (uint64_t)xErrno_Cancelled);
#endif
  if (t->ssl) {
    /* Prevent SSL_free from closing the fd. The fd is owned by
     * xSocket and will be closed by xSocketDestroy(). */
    BIO *rbio = SSL_get_rbio(t->ssl);
    if (rbio) BIO_set_close(rbio, BIO_NOCLOSE);
    BIO *wbio = SSL_get_wbio(t->ssl);
    if (wbio && wbio != rbio) BIO_set_close(wbio, BIO_NOCLOSE);

    ERR_clear_error();
    SSL_free(t->ssl);
  }
  xTlsCtxDestroy(t->tls_ctx);
  free(t);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Server transport init
 * ═══════════════════════════════════════════════════════════════════
 */

void xTransportTlsServerInit(xTransport *transport, xTlsCtx tls_ctx, int fd) {
  if (!transport || !tls_ctx) return;

  SSL_CTX *ssl_ctx = (SSL_CTX *)xTlsCtxGetNative(tls_ctx);
  if (!ssl_ctx) return;

  xTlsOpenSSL_ *t = (xTlsOpenSSL_ *)calloc(1, sizeof(xTlsOpenSSL_));
  if (!t) {
    transport->read      = NULL;
    transport->writev    = NULL;
    transport->handshake = NULL;
    transport->alpn      = NULL;
    transport->destroy   = NULL;
    transport->ctx       = NULL;
    return;
  }

  SSL *ssl = SSL_new(ssl_ctx);
  if (!ssl) {
    free(t);
    transport->read      = NULL;
    transport->writev    = NULL;
    transport->handshake = NULL;
    transport->alpn      = NULL;
    transport->destroy   = NULL;
    transport->ctx       = NULL;
    return;
  }

  SSL_set_fd(ssl, fd);
  SSL_set_accept_state(ssl);

  t->ssl            = ssl;
  t->tls_ctx        = xTlsCtxRetain(tls_ctx);
  t->fd             = fd;
  t->wait_direction = xTransportResult_Done;
  t->alpn_result[0] = '\0';
#if X_TRACING
  xTransportTlsTraceCapture_(&t->trace);
#endif

  transport->read      = openssl_read;
  transport->writev    = openssl_writev;
  transport->handshake = openssl_handshake;
  transport->alpn      = openssl_alpn;
  transport->destroy   = openssl_destroy;
  transport->ctx       = t;
}

/* ═══════════════════════════════════════════════════════════════════
 *  Client transport init
 * ═══════════════════════════════════════════════════════════════════
 */

int xTransportTlsClientInit(xTransport *transport, xTlsCtx tls_ctx, const char *hostname, int fd) {
  if (!transport || !tls_ctx) return -1;

  SSL_CTX *ssl_ctx = (SSL_CTX *)xTlsCtxGetNative(tls_ctx);
  if (!ssl_ctx) return -1;

  SSL *ssl = SSL_new(ssl_ctx);
  if (!ssl) return -1;

  if (SSL_set_fd(ssl, fd) != 1) {
    SSL_free(ssl);
    return -1;
  }
  SSL_set_connect_state(ssl);

  if (hostname) {
    unsigned char address[16];
    int           numeric =
      inet_pton(AF_INET, hostname, address) == 1 || inet_pton(AF_INET6, hostname, address) == 1;
    int ok = numeric || SSL_set_tlsext_host_name(ssl, hostname) == 1;
    if (ok && SSL_CTX_get_verify_mode(ssl_ctx) != SSL_VERIFY_NONE) {
      X509_VERIFY_PARAM *param = SSL_get0_param(ssl);
      X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
      ok = numeric ? X509_VERIFY_PARAM_set1_ip_asc(param, hostname)
                   : X509_VERIFY_PARAM_set1_host(param, hostname, 0);
    }
    if (ok != 1) {
      SSL_free(ssl);
      return -1;
    }
  }

  /* Allocate per-connection state */
  xTlsOpenSSL_ *t = (xTlsOpenSSL_ *)calloc(1, sizeof(xTlsOpenSSL_));
  if (!t) {
    SSL_free(ssl);
    return -1;
  }

  t->ssl            = ssl;
  t->tls_ctx        = xTlsCtxRetain(tls_ctx);
  t->fd             = fd;
  t->wait_direction = xTransportResult_Done;
  t->alpn_result[0] = '\0';
#if X_TRACING
  xTransportTlsTraceCapture_(&t->trace);
#endif

  transport->read      = openssl_read;
  transport->writev    = openssl_writev;
  transport->handshake = openssl_handshake;
  transport->alpn      = openssl_alpn;
  transport->destroy   = openssl_destroy;
  transport->ctx       = t;

  return 0;
}

#if X_TRACING
void xTransportTlsTraceAttach(xTransport *transport, xTraceContext context, uint64_t subject) {
  if (!transport || transport->read != openssl_read || !transport->ctx) return;
  xTlsOpenSSL_ *t = (xTlsOpenSSL_ *)transport->ctx;
  xTransportTlsTraceAdopt_(&t->trace, context, subject);
}
#endif

#endif /* X_HAS_OPENSSL */
