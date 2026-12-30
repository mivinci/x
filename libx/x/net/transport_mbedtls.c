/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * transport_mbedtls.c - mbedTLS per-connection TLS transport
 *
 * Provides both server-side and client-side TLS transport using mbedTLS.
 * Each connection retains its mbedTLS configuration until mbedtls_ssl_free.
 */

#ifdef X_HAS_MBEDTLS

#include "tls_private.h"
#include "transport.h"
#include "transport_private.h"

#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/version.h>
#include <mbedtls/x509_crt.h>

#if MBEDTLS_VERSION_NUMBER < 0x04000000
/* mbedTLS 2.x/3.x: manual RNG management required */
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#endif

/* mbedTLS version compatibility */
#if MBEDTLS_VERSION_NUMBER >= 0x03000000
/* mbedTLS 3.x/4.x */
#define X_MBEDTLS_SET_MIN_TLS12(conf) \
  mbedtls_ssl_conf_min_tls_version((conf), MBEDTLS_SSL_VERSION_TLS1_2)
#else
/* mbedTLS 2.x */
#define X_MBEDTLS_SET_MIN_TLS12(conf) \
  mbedtls_ssl_conf_min_version((conf), MBEDTLS_SSL_MAJOR_VERSION_3, MBEDTLS_SSL_MINOR_VERSION_3)
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

#include <x/base/log.h>

/* ═══════════════════════════════════════════════════════════════════
 *  Custom I/O callbacks for mbedTLS
 * ═══════════════════════════════════════════════════════════════════
 */

XDEF_STRUCT(xTlsMbedTLS_) {
  mbedtls_ssl_context ssl;
  int                 fd;
  xTlsConfig         *config;
  int                 wait_direction; /**< Last TLS wait direction (Done when not waiting). */
  unsigned char       peer_ip[16];
  size_t              peer_ip_len;
#if X_TRACING
  xTransportTlsTrace_ trace;
#endif
};

static int mbed_send_cb(void *ctx, const unsigned char *buf, size_t len) {
  xTlsMbedTLS_ *t = (xTlsMbedTLS_ *)ctx;
  ssize_t       n;
  do {
    n = write(t->fd, buf, len);
  } while (n < 0 && errno == EINTR);
  if (n < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK) return MBEDTLS_ERR_SSL_WANT_WRITE;
    return MBEDTLS_ERR_NET_SEND_FAILED;
  }
  return (int)n;
}

static int mbed_recv_cb(void *ctx, unsigned char *buf, size_t len) {
  xTlsMbedTLS_ *t = (xTlsMbedTLS_ *)ctx;
  ssize_t       n;
  do {
    n = read(t->fd, buf, len);
  } while (n < 0 && errno == EINTR);
  if (n < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK) return MBEDTLS_ERR_SSL_WANT_READ;
    return MBEDTLS_ERR_NET_RECV_FAILED;
  }
  if (n == 0) return 0; /* EOF */
  return (int)n;
}

/* ═══════════════════════════════════════════════════════════════════
 *  Transport vtable callbacks (shared by server and client)
 * ═══════════════════════════════════════════════════════════════════
 */

static ssize_t mbed_read(void *ctx, void *buf, size_t len) {
  xTlsMbedTLS_ *t   = (xTlsMbedTLS_ *)ctx;
  t->wait_direction = xTransportResult_Done;
  int n             = mbedtls_ssl_read(&t->ssl, (unsigned char *)buf, len);
#ifdef MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET
  /* A post-handshake ticket can precede application data in the same read. */
  while (n == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
    n = mbedtls_ssl_read(&t->ssl, (unsigned char *)buf, len);
#endif
  if (n > 0) return (ssize_t)n;

  switch (n) {
  case MBEDTLS_ERR_SSL_WANT_READ:
    t->wait_direction = xTransportResult_WantRead;
    errno             = EAGAIN;
    return -1;
  case MBEDTLS_ERR_SSL_WANT_WRITE:
    t->wait_direction = xTransportResult_WantWrite;
    errno             = EAGAIN;
    return -1;
  case MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY:
  case 0:
    return 0; /* Clean shutdown (EOF) */
  default:
    errno = EIO;
    return -1;
  }
}

static ssize_t mbed_writev(void *ctx, const struct iovec *iov, int iovcnt) {
  xTlsMbedTLS_ *t     = (xTlsMbedTLS_ *)ctx;
  ssize_t       total = 0;
  t->wait_direction   = xTransportResult_Done;

  for (int i = 0; i < iovcnt; i++) {
    if (iov[i].iov_len == 0) continue;

    int n = mbedtls_ssl_write(&t->ssl, (const unsigned char *)iov[i].iov_base, iov[i].iov_len);
    if (n > 0) {
      total += n;
      if ((size_t)n < iov[i].iov_len) break; /* Partial write */
      continue;
    }

    if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) {
      if (total > 0) break;
      t->wait_direction =
        n == MBEDTLS_ERR_SSL_WANT_READ ? xTransportResult_WantRead : xTransportResult_WantWrite;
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
  if (!transport || transport->read != mbed_read || !transport->ctx) return xTransportResult_Done;
  return ((const xTlsMbedTLS_ *)transport->ctx)->wait_direction;
}

static int mbed_handshake(void *ctx) {
  xTlsMbedTLS_ *t = (xTlsMbedTLS_ *)ctx;
#if X_TRACING
  xTransportTlsTraceBegin_(&t->trace);
#endif
  int ret = mbedtls_ssl_handshake(&t->ssl);
  if (ret == 0) {
#if X_TRACING
    xTransportTlsTraceEnd_(&t->trace, 0);
#endif
    return xTransportResult_Done;
  }

  switch (ret) {
  case MBEDTLS_ERR_SSL_WANT_READ:
    return xTransportResult_WantRead;
  case MBEDTLS_ERR_SSL_WANT_WRITE:
    return xTransportResult_WantWrite;
  default:
#if X_TRACING
    xTransportTlsTraceEnd_(&t->trace, (uint64_t)xErrno_SysError);
#endif
    return xTransportResult_Error;
  }
}

static const char *mbed_alpn(void *ctx) {
  xTlsMbedTLS_ *t    = (xTlsMbedTLS_ *)ctx;
  const char   *alpn = mbedtls_ssl_get_alpn_protocol(&t->ssl);
  return alpn; /* NULL if no ALPN negotiated */
}

static void mbed_destroy(void *ctx) {
  xTlsMbedTLS_ *t = (xTlsMbedTLS_ *)ctx;
#if X_TRACING
  if (!t->trace.ended && t->trace.context.sink)
    xTransportTlsTraceEnd_(&t->trace, (uint64_t)xErrno_Cancelled);
#endif
    /* Only send close_notify if the handshake was completed */
#if MBEDTLS_VERSION_NUMBER >= 0x03000000
  if (mbedtls_ssl_is_handshake_over(&t->ssl)) {
    mbedtls_ssl_close_notify(&t->ssl);
  }
#else
  if (t->ssl.state == MBEDTLS_SSL_HANDSHAKE_OVER) {
    mbedtls_ssl_close_notify(&t->ssl);
  }
#endif
  mbedtls_ssl_free(&t->ssl);

  xTlsConfigRelease(t->config);
  free(t);
}

/* A numeric origin requires an exact iPAddress SAN on the leaf. Some versions
 * also match its text against dNSName. Preserve all chain verification flags. */
static int verify_ip(void *arg, mbedtls_x509_crt *cert, int depth, uint32_t *flags) {
  if (depth != 0) return 0;
  const xTlsMbedTLS_ *t = arg;
  for (const mbedtls_x509_sequence *name = &cert->subject_alt_names; name; name = name->next) {
    const mbedtls_x509_buf *san = &name->buf;
    if (san->tag == (MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_X509_SAN_IP_ADDRESS) &&
        san->len == t->peer_ip_len && !memcmp(san->p, t->peer_ip, san->len))
      return 0;
  }
  *flags |= MBEDTLS_X509_BADCERT_CN_MISMATCH;
  return 0;
}

static int mbed_init(xTransport *transport, xTlsCtx tls_ctx, const char *hostname, int fd) {
  xTlsMbedTLS_ *t = calloc(1, sizeof(*t));
  if (!t) return -1;

  t->fd     = fd;
  t->config = xTlsCtxAcquireConfig(tls_ctx);

  mbedtls_ssl_init(&t->ssl);

  int ret = mbedtls_ssl_setup(&t->ssl, t->config->native);
  if (ret != 0) {
    xLog(false, "xnet: mbedtls_ssl_setup failed: -0x%04x", -ret);
    goto fail;
  }

  if (hostname) {
    if (inet_pton(AF_INET, hostname, t->peer_ip) == 1)
      t->peer_ip_len = 4;
    else if (inet_pton(AF_INET6, hostname, t->peer_ip) == 1)
      t->peer_ip_len = 16;
    if (t->peer_ip_len) {
      mbedtls_ssl_set_verify(&t->ssl, verify_ip, t);
      hostname = NULL; /* SNI host_name only carries DNS names. */
    }
    ret = mbedtls_ssl_set_hostname(&t->ssl, hostname);
    if (ret != 0) {
      xLog(false, "xnet: mbedtls_ssl_set_hostname failed: -0x%04x", -ret);
      goto fail;
    }
  }

  /* Set custom I/O callbacks */
  t->wait_direction = xTransportResult_Done;
  mbedtls_ssl_set_bio(&t->ssl, t, mbed_send_cb, mbed_recv_cb, NULL);
#if X_TRACING
  xTransportTlsTraceCapture_(&t->trace);
#endif

  /* Fill transport vtable */
  transport->read      = mbed_read;
  transport->writev    = mbed_writev;
  transport->handshake = mbed_handshake;
  transport->alpn      = mbed_alpn;
  transport->destroy   = mbed_destroy;
  transport->ctx       = t;

  return 0;

fail:
  mbedtls_ssl_free(&t->ssl);
  xTlsConfigRelease(t->config);
  free(t);
  return -1;
}

void xTransportTlsServerInit(xTransport *transport, xTlsCtx tls_ctx, int fd) {
  if (!transport || !tls_ctx) return;
  *transport = (xTransport){0};
  mbed_init(transport, tls_ctx, NULL, fd);
}

int xTransportTlsClientInit(xTransport *transport, xTlsCtx tls_ctx, const char *hostname, int fd) {
  if (!transport || !tls_ctx) return -1;
  return mbed_init(transport, tls_ctx, hostname, fd);
}

#if X_TRACING
void xTransportTlsTraceAttach(xTransport *transport, xTraceContext context, uint64_t subject) {
  if (!transport || transport->read != mbed_read || !transport->ctx) return;
  xTlsMbedTLS_ *t = (xTlsMbedTLS_ *)transport->ctx;
  xTransportTlsTraceAdopt_(&t->trace, context, subject);
}
#endif

#endif /* X_HAS_MBEDTLS */
