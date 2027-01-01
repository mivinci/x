/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "backend_private.h"

#include <stdlib.h>
#if defined(_WIN32)
#include <winsock2.h>
#else
#include <sys/time.h>
#endif

#include <openssl/bio.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#if !defined(XRTC_TLS_OPENSSL)
#error "openssl.c requires XRTC_TLS_OPENSSL"
#endif

typedef struct {
  EVP_PKEY      *key;
  X509          *certificate;
  SSL           *ssl;
  BIO_METHOD    *method;
  unsigned char *peer_der;
  size_t         peer_size;
} OpenBackend;

static bool openDigest(const uint8_t *data, size_t size, uint8_t digest[32]) {
  unsigned int length = 0;
  return EVP_Digest(data, size, digest, &length, EVP_sha256(), NULL) == 1 && length == 32;
}

static EVP_PKEY *openKey(void) {
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
  return EVP_PKEY_Q_keygen(NULL, NULL, "EC", "P-256");
#else
  EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
  EVP_PKEY     *key = NULL;
  if (ctx && EVP_PKEY_keygen_init(ctx) > 0 &&
      EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, NID_X9_62_prime256v1) > 0)
    EVP_PKEY_keygen(ctx, &key);
  EVP_PKEY_CTX_free(ctx);
  return key;
#endif
}

static xErrno openCreate(xRtcDtlsBackend b) {
  OpenBackend *o = calloc(1, sizeof(*o));
  if (!o) return xErrno_NoMemory;
  b->handle      = o;
  o->key         = openKey();
  o->certificate = X509_new();
  X509 *cert     = o->certificate;
  if (!cert || !o->key) return xErrno_SysError;
  X509_NAME *name = X509_NAME_new();
  if (!name) return xErrno_NoMemory;
  bool named = X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                          (const unsigned char *)"rtc.invalid", -1, -1, 0) == 1 &&
               X509_set_subject_name(cert, name) == 1 && X509_set_issuer_name(cert, name) == 1;
  X509_NAME_free(name);
  unsigned int length = 0;
  if (!named || X509_set_version(cert, 2) != 1 ||
      ASN1_INTEGER_set(X509_get_serialNumber(cert), 1) != 1 ||
      !X509_gmtime_adj(X509_getm_notBefore(cert), -60) ||
      !X509_gmtime_adj(X509_getm_notAfter(cert), 7 * 24 * 3600) ||
      X509_set_pubkey(cert, o->key) != 1 || X509_sign(cert, o->key, EVP_sha256()) <= 0 ||
      X509_digest(cert, EVP_sha256(), b->local.digest, &length) != 1 || length != 32)
    return xErrno_SysError;
  return xErrno_Ok;
}

static void openReset(xRtcDtlsBackend b) {
  OpenBackend *o = b->handle;
  SSL_free(o->ssl);
  BIO_meth_free(o->method);
  OPENSSL_free(o->peer_der);
  o->ssl       = NULL;
  o->method    = NULL;
  o->peer_der  = NULL;
  o->peer_size = 0;
}

static void openDestroy(xRtcDtlsBackend b) {
  OpenBackend *o = b->handle;
  X509_free(o->certificate);
  EVP_PKEY_free(o->key);
  free(o);
}

/* A BIO operation transfers exactly one datagram, including coalesced records.
 * Use the same bounded queues on OpenSSL versions without BIO_s_dgram_mem. */
static int openSend(BIO *bio, const char *data, int size) {
  BIO_clear_retry_flags(bio);
  if (size <= 0) return -1;
  xErrno err = xRtcDtlsBackendSend(BIO_get_data(bio), (const uint8_t *)data, (size_t)size);
  if (err == xErrno_Again) BIO_set_retry_write(bio);
  return err ? -1 : size;
}

static int openReceive(BIO *bio, char *data, int size) {
  BIO_clear_retry_flags(bio);
  if (size <= 0) return -1;
  int count = xRtcDtlsBackendReceive(BIO_get_data(bio), (uint8_t *)data, (size_t)size);
  if (!count) BIO_set_retry_read(bio);
  return count ? count : -1;
}

static long openControl(BIO *bio, int command, long arg, void *ptr) {
  xRtcDtlsBackend b = BIO_get_data(bio);
  (void)ptr;
  switch (command) {
  case BIO_CTRL_FLUSH:
  case BIO_CTRL_DGRAM_SET_NEXT_TIMEOUT:
    return 1;
  case BIO_CTRL_PENDING:
    return (long)b->input_size;
  case BIO_CTRL_DGRAM_QUERY_MTU:
  case BIO_CTRL_DGRAM_GET_MTU:
    return (long)b->mtu;
  case BIO_CTRL_DGRAM_SET_MTU:
    return arg;
  default:
    return 0;
  }
}

static xErrno openSetMtu(xRtcDtlsBackend b, size_t mtu) {
  OpenBackend *o = b->handle;
  return SSL_set_mtu(o->ssl, (long)mtu) > 0 ? xErrno_Ok : xErrno_InvalidArg;
}

/* DTLS verifies possession of the certificate key. The trust decision is the
 * mandatory SDP leaf fingerprint comparison in dtls.c, including late answers. */
static int openVerify(int preverified, X509_STORE_CTX *ctx) {
  (void)preverified;
  (void)ctx;
  return 1;
}

static xErrno openStart(xRtcDtlsBackend b) {
  OpenBackend *o   = b->handle;
  SSL_CTX     *ctx = SSL_CTX_new(DTLS_method());
  if (!ctx) return xErrno_SysError;
  SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, openVerify);
  SSL_CTX_set_options(ctx, SSL_OP_NO_QUERY_MTU | SSL_OP_NO_TICKET | SSL_OP_NO_RENEGOTIATION |
                             SSL_OP_NO_COMPRESSION);
  if (SSL_CTX_set_min_proto_version(ctx, DTLS1_2_VERSION) == 1 &&
      SSL_CTX_set_max_proto_version(ctx, DTLS1_2_VERSION) == 1 &&
      SSL_CTX_set_cipher_list(ctx,
                              "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-ECDSA-AES256-GCM-SHA384:"
                              "ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-AES256-GCM-SHA384") == 1 &&
      SSL_CTX_use_certificate(ctx, o->certificate) == 1 &&
      SSL_CTX_use_PrivateKey(ctx, o->key) == 1 && SSL_CTX_check_private_key(ctx) == 1)
    o->ssl = SSL_new(ctx);
  SSL_CTX_free(ctx);
  if (!o->ssl) return xErrno_SysError;

  o->method = BIO_meth_new(BIO_TYPE_DGRAM, "xrtc datagram");
  if (!o->method || !BIO_meth_set_read(o->method, openReceive) ||
      !BIO_meth_set_write(o->method, openSend) || !BIO_meth_set_ctrl(o->method, openControl))
    return xErrno_SysError;
  BIO *bio = BIO_new(o->method);
  if (!bio) return xErrno_NoMemory;
  BIO_set_data(bio, b);
  BIO_set_init(bio, 1);
  SSL_set_bio(o->ssl, bio, bio);
  SSL_set_read_ahead(o->ssl, 1);
  if (b->role == xRtcDtlsRole_Client)
    SSL_set_connect_state(o->ssl);
  else
    SSL_set_accept_state(o->ssl);
  return openSetMtu(b, b->mtu);
}

static xErrno openError(xRtcDtlsBackend b, int result) {
  OpenBackend *o     = b->handle;
  int          error = SSL_get_error(o->ssl, result);
  if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) return xErrno_Again;
  if (error == SSL_ERROR_ZERO_RETURN) {
    b->peer_closed = true;
    return xErrno_Again;
  }
  ERR_clear_error();
  return xErrno_SysError;
}

/* Sample a relative real-time delay only when OpenSSL advances. Repeated
 * PollTimeout calls must observe the same absolute host-clock deadline. */
static xErrno openArmTimer(xRtcDtlsBackend b) {
  OpenBackend   *o  = b->handle;
  struct timeval tv = {0};
#if OPENSSL_VERSION_NUMBER >= 0x30500000L
  int infinite = 0;
  if (SSL_get_event_timeout(o->ssl, &tv, &infinite) != 1) return xErrno_SysError;
  b->timer_active = !infinite;
#else
  b->timer_active = DTLSv1_get_timeout(o->ssl, &tv) == 1;
#endif
  if (b->timer_active) {
    uint64_t ns    = (uint64_t)tv.tv_sec * UINT64_C(1000000000) + (uint64_t)tv.tv_usec * 1000;
    b->deadline_ns = xRtcDtlsAfter(b->now_ns, ns);
  }
  return xErrno_Ok;
}

static xErrno openHandshake(xRtcDtlsBackend b) {
  OpenBackend *o = b->handle;
  ERR_clear_error();
  int result = SSL_do_handshake(o->ssl);
  if (result == 1) return xErrno_Ok;
  xErrno err = openError(b, result);
  if (err == xErrno_Again && openArmTimer(b)) return xErrno_SysError;
  return err;
}

static xErrno openTimeout(xRtcDtlsBackend b) {
  OpenBackend *o = b->handle;
  ERR_clear_error();
#if OPENSSL_VERSION_NUMBER >= 0x30500000L
  if (SSL_handle_events(o->ssl) != 1) return xErrno_SysError;
#else
  if (DTLSv1_handle_timeout(o->ssl) < 0) return xErrno_SysError;
#endif
  return openArmTimer(b);
}

static xErrno openRead(xRtcDtlsBackend b) {
  OpenBackend *o = b->handle;
  ERR_clear_error();
  int result = SSL_read(o->ssl, b->plaintext, (int)sizeof(b->plaintext));
  if (result <= 0) return openError(b, result);
  b->plaintext_size = (size_t)result;
  return xErrno_Ok;
}

static xErrno openWrite(xRtcDtlsBackend b, const uint8_t *data, size_t size) {
  OpenBackend *o = b->handle;
  ERR_clear_error();
  int result = SSL_write(o->ssl, data, (int)size);
  if (result <= 0) return openError(b, result);
  return (size_t)result == size ? xErrno_Ok : xErrno_SysError;
}

static xErrno openClose(xRtcDtlsBackend b) {
  OpenBackend *o = b->handle;
  ERR_clear_error();
  int result = SSL_shutdown(o->ssl);
  /* Zero means the local alert was sent. DTLS does not wait for a reply. */
  return result < 0 ? openError(b, result) : xErrno_Ok;
}

static xErrno openPeerCertificate(xRtcDtlsBackend b, const uint8_t **data, size_t *size) {
  OpenBackend *o = b->handle;
  if (!o->peer_der) {
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    X509 *peer = SSL_get1_peer_certificate(o->ssl);
#else
    X509 *peer = SSL_get_peer_certificate(o->ssl);
#endif
    if (!peer) return xErrno_NotFound;
    int length = i2d_X509(peer, &o->peer_der);
    X509_free(peer);
    if (length <= 0) return xErrno_SysError;
    o->peer_size = (size_t)length;
  }
  *data = o->peer_der;
  *size = o->peer_size;
  return xErrno_Ok;
}

static size_t openOverhead(xRtcDtlsBackend b) {
  OpenBackend *o       = b->handle;
  size_t       payload = DTLS_get_data_mtu(o->ssl);
  return payload && payload < b->mtu ? b->mtu - payload : XRTC_DTLS_RECORD_OVERHEAD;
}

const xRtcDtlsBackendOps *xRtcDtlsBackendSelectedOps(void) {
  static const xRtcDtlsBackendOps ops = {
    .name             = "openssl",
    .create           = openCreate,
    .reset            = openReset,
    .destroy          = openDestroy,
    .start            = openStart,
    .handshake        = openHandshake,
    .write            = openWrite,
    .read             = openRead,
    .set_mtu          = openSetMtu,
    .timeout          = openTimeout,
    .close            = openClose,
    .peer_certificate = openPeerCertificate,
    .digest           = openDigest,
    .overhead         = openOverhead,
  };
  return &ops;
}
