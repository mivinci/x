/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "backend_private.h"

#include <stdlib.h>

#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/ssl_ciphersuites.h>
#include <mbedtls/version.h>
#include <mbedtls/x509_crt.h>
#if MBEDTLS_VERSION_MAJOR >= 4 || defined(MBEDTLS_USE_PSA_CRYPTO)
#include <psa/crypto.h>
#endif
#if MBEDTLS_VERSION_MAJOR < 4
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/ecp.h>
#include <mbedtls/entropy.h>
#include <mbedtls/sha256.h>
#endif

#if !defined(XRTC_TLS_MBEDTLS)
#error "mbedtls.c requires XRTC_TLS_MBEDTLS"
#endif
#if !defined(MBEDTLS_SSL_DTLS_ANTI_REPLAY) || !defined(MBEDTLS_SSL_KEEP_PEER_CERTIFICATE)
#error "xrtc requires DTLS anti-replay and retained peer certificates"
#endif

typedef struct {
  mbedtls_pk_context key;
  mbedtls_x509_crt   certificate;
#if MBEDTLS_VERSION_MAJOR < 4
  mbedtls_entropy_context  entropy;
  mbedtls_ctr_drbg_context rng;
#endif
  mbedtls_ssl_context ssl;
  mbedtls_ssl_config  config;
  uint64_t            intermediate_ns;
} MbedBackend;

static bool mbedDigest(const uint8_t *data, size_t size, uint8_t digest[32]) {
#if MBEDTLS_VERSION_MAJOR >= 4
  size_t count = 0;
  return psa_hash_compute(PSA_ALG_SHA_256, data, size, digest, 32, &count) == PSA_SUCCESS &&
         count == 32;
#elif MBEDTLS_VERSION_MAJOR >= 3
  return mbedtls_sha256(data, size, digest, 0) == 0;
#else
  return mbedtls_sha256_ret(data, size, digest, 0) == 0;
#endif
}

static bool mbedKey(MbedBackend *m) {
#if MBEDTLS_VERSION_MAJOR >= 4
  psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
  mbedtls_svc_key_id_t key_id;
  psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_EXPORT);
  psa_set_key_algorithm(&attributes, PSA_ALG_ECDSA(PSA_ALG_ANY_HASH));
  psa_set_key_type(&attributes, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
  psa_set_key_bits(&attributes, 256);
  psa_status_t status = psa_generate_key(&attributes, &key_id);
  psa_reset_key_attributes(&attributes);
  if (status != PSA_SUCCESS) return false;
  /* TLS 1.2 certificate selection needs a native PK context. */
  int result = mbedtls_pk_copy_from_psa(key_id, &m->key);
  psa_destroy_key(key_id);
  return result == 0;
#else
  mbedtls_entropy_init(&m->entropy);
  mbedtls_ctr_drbg_init(&m->rng);
  return mbedtls_ctr_drbg_seed(&m->rng, mbedtls_entropy_func, &m->entropy, NULL, 0) == 0 &&
         mbedtls_pk_setup(&m->key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) == 0 &&
         mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(m->key),
                             mbedtls_ctr_drbg_random, &m->rng) == 0;
#endif
}

static bool mbedSerial(mbedtls_x509write_cert *writer) {
#if MBEDTLS_VERSION_NUMBER >= 0x03050000
  unsigned char serial[] = {1};
  return mbedtls_x509write_crt_set_serial_raw(writer, serial, sizeof(serial)) == 0;
#else
  mbedtls_mpi serial;
  mbedtls_mpi_init(&serial);
  bool ok =
    mbedtls_mpi_lset(&serial, 1) == 0 && mbedtls_x509write_crt_set_serial(writer, &serial) == 0;
  mbedtls_mpi_free(&serial);
  return ok;
#endif
}

static xErrno mbedCreate(xRtcDtlsBackend b) {
#if MBEDTLS_VERSION_MAJOR >= 4 || defined(MBEDTLS_USE_PSA_CRYPTO)
  if (psa_crypto_init() != PSA_SUCCESS) return xErrno_SysError;
#endif
  MbedBackend *m = calloc(1, sizeof(*m));
  if (!m) return xErrno_NoMemory;
  b->handle = m;
  mbedtls_ssl_init(&m->ssl);
  mbedtls_ssl_config_init(&m->config);
  mbedtls_pk_init(&m->key);
  mbedtls_x509_crt_init(&m->certificate);
  if (!mbedKey(m)) return xErrno_SysError;

  mbedtls_x509write_cert writer;
  mbedtls_x509write_crt_init(&writer);
  mbedtls_x509write_crt_set_version(&writer, MBEDTLS_X509_CRT_VERSION_3);
  mbedtls_x509write_crt_set_md_alg(&writer, MBEDTLS_MD_SHA256);
  mbedtls_x509write_crt_set_subject_key(&writer, &m->key);
  mbedtls_x509write_crt_set_issuer_key(&writer, &m->key);
  uint8_t buffer[XRTC_DTLS_PACKET_MAX];
  int     length = 0;
  if (mbedSerial(&writer) &&
      mbedtls_x509write_crt_set_subject_name(&writer, "CN=rtc.invalid") == 0 &&
      mbedtls_x509write_crt_set_issuer_name(&writer, "CN=rtc.invalid") == 0 &&
      mbedtls_x509write_crt_set_validity(&writer, "20250101000000", "20491231235959") == 0 &&
      mbedtls_x509write_crt_set_basic_constraints(&writer, 0, 0) == 0 &&
      mbedtls_x509write_crt_set_key_usage(&writer, MBEDTLS_X509_KU_DIGITAL_SIGNATURE) == 0) {
#if MBEDTLS_VERSION_MAJOR >= 4
    length = mbedtls_x509write_crt_der(&writer, buffer, sizeof(buffer));
#else
    length =
      mbedtls_x509write_crt_der(&writer, buffer, sizeof(buffer), mbedtls_ctr_drbg_random, &m->rng);
#endif
  }
  mbedtls_x509write_crt_free(&writer);
  if (length <= 0) return xErrno_SysError;
  /* The DER writer fills the buffer backwards. The parser owns its own copy. */
  const uint8_t *der = buffer + sizeof(buffer) - length;
  if (mbedtls_x509_crt_parse_der(&m->certificate, der, (size_t)length) ||
      !mbedDigest(der, (size_t)length, b->local.digest))
    return xErrno_SysError;
  return xErrno_Ok;
}

static void mbedReset(xRtcDtlsBackend b) {
  MbedBackend *m = b->handle;
  mbedtls_ssl_free(&m->ssl);
  mbedtls_ssl_config_free(&m->config);
  mbedtls_ssl_init(&m->ssl);
  mbedtls_ssl_config_init(&m->config);
  m->intermediate_ns = 0;
}

static void mbedDestroy(xRtcDtlsBackend b) {
  MbedBackend *m = b->handle;
  mbedtls_x509_crt_free(&m->certificate);
  mbedtls_pk_free(&m->key);
#if MBEDTLS_VERSION_MAJOR < 4
  mbedtls_ctr_drbg_free(&m->rng);
  mbedtls_entropy_free(&m->entropy);
#endif
  free(m);
}

static int mbedSend(void *ctx, const unsigned char *data, size_t size) {
  xErrno err = xRtcDtlsBackendSend(ctx, data, size);
  if (err == xErrno_Again) return MBEDTLS_ERR_SSL_WANT_WRITE;
  return err ? MBEDTLS_ERR_SSL_INTERNAL_ERROR : (int)size;
}

static int mbedReceive(void *ctx, unsigned char *data, size_t size) {
  int count = xRtcDtlsBackendReceive(ctx, data, size);
  if (count < 0) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
  return count ? count : MBEDTLS_ERR_SSL_WANT_READ;
}

static void mbedTimerSet(void *ctx, uint32_t intermediate_ms, uint32_t final_ms) {
  xRtcDtlsBackend b  = ctx;
  MbedBackend    *m  = b->handle;
  b->timer_active    = final_ms != 0;
  m->intermediate_ns = xRtcDtlsAfter(b->now_ns, intermediate_ms * XRTC_DTLS_MS);
  b->deadline_ns     = xRtcDtlsAfter(b->now_ns, final_ms * XRTC_DTLS_MS);
}

static int mbedTimerGet(void *ctx) {
  xRtcDtlsBackend b = ctx;
  MbedBackend    *m = b->handle;
  if (!b->timer_active) return -1;
  if (b->now_ns >= b->deadline_ns) return 2;
  return b->now_ns >= m->intermediate_ns ? 1 : 0;
}

static xErrno mbedSetMtu(xRtcDtlsBackend b, size_t mtu) {
  MbedBackend *m = b->handle;
  mbedtls_ssl_set_mtu(&m->ssl, (uint16_t)mtu);
  return xErrno_Ok;
}

static xErrno mbedStart(xRtcDtlsBackend b) {
  static const int suites[] = {
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
    MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
    MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
    0,
  };
  MbedBackend *m = b->handle;
  int endpoint   = b->role == xRtcDtlsRole_Client ? MBEDTLS_SSL_IS_CLIENT : MBEDTLS_SSL_IS_SERVER;
  if (mbedtls_ssl_config_defaults(&m->config, endpoint, MBEDTLS_SSL_TRANSPORT_DATAGRAM,
                                  MBEDTLS_SSL_PRESET_DEFAULT))
    return xErrno_SysError;
#if MBEDTLS_VERSION_MAJOR < 4
  mbedtls_ssl_conf_rng(&m->config, mbedtls_ctr_drbg_random, &m->rng);
#endif
#if MBEDTLS_VERSION_NUMBER >= 0x03020000
  mbedtls_ssl_conf_min_tls_version(&m->config, MBEDTLS_SSL_VERSION_TLS1_2);
  mbedtls_ssl_conf_max_tls_version(&m->config, MBEDTLS_SSL_VERSION_TLS1_2);
#else
  mbedtls_ssl_conf_min_version(&m->config, MBEDTLS_SSL_MAJOR_VERSION_3,
                               MBEDTLS_SSL_MINOR_VERSION_3);
  mbedtls_ssl_conf_max_version(&m->config, MBEDTLS_SSL_MAJOR_VERSION_3,
                               MBEDTLS_SSL_MINOR_VERSION_3);
#endif
  /* Request the client certificate even without a CA store. dtls.c requires
   * the peer leaf and checks its SDP fingerprint before releasing any data. */
  mbedtls_ssl_conf_authmode(&m->config, MBEDTLS_SSL_VERIFY_OPTIONAL);
  mbedtls_ssl_conf_ciphersuites(&m->config, suites);
#if defined(MBEDTLS_SSL_DTLS_HELLO_VERIFY)
  /* ICE has already verified reachability on the selected path. */
  mbedtls_ssl_conf_dtls_cookies(&m->config, NULL, NULL, NULL);
#endif
#if defined(MBEDTLS_SSL_RENEGOTIATION)
  mbedtls_ssl_conf_renegotiation(&m->config, MBEDTLS_SSL_RENEGOTIATION_DISABLED);
#endif
  mbedtls_ssl_conf_handshake_timeout(&m->config, 1000, 60000);
  if (mbedtls_ssl_conf_own_cert(&m->config, &m->certificate, &m->key) ||
      mbedtls_ssl_setup(&m->ssl, &m->config))
    return xErrno_SysError;
  mbedtls_ssl_set_bio(&m->ssl, b, mbedSend, mbedReceive, NULL);
  mbedtls_ssl_set_timer_cb(&m->ssl, b, mbedTimerSet, mbedTimerGet);
  return mbedSetMtu(b, b->mtu);
}

static xErrno mbedResult(xRtcDtlsBackend b, int result) {
  switch (result) {
  case 0:
    return xErrno_Ok;
  case MBEDTLS_ERR_SSL_WANT_READ:
  case MBEDTLS_ERR_SSL_WANT_WRITE:
    return xErrno_Again;
  case MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY:
    b->peer_closed = true;
    return xErrno_Again;
  case MBEDTLS_ERR_SSL_TIMEOUT:
    return xErrno_Timeout;
  case MBEDTLS_ERR_SSL_ALLOC_FAILED:
    return xErrno_NoMemory;
  default:
    return xErrno_SysError;
  }
}

static xErrno mbedHandshake(xRtcDtlsBackend b) {
  MbedBackend *m = b->handle;
  return mbedResult(b, mbedtls_ssl_handshake(&m->ssl));
}

static xErrno mbedRead(xRtcDtlsBackend b) {
  MbedBackend *m      = b->handle;
  int          result = mbedtls_ssl_read(&m->ssl, b->plaintext, sizeof(b->plaintext));
  if (result < 0) return mbedResult(b, result);
  if (!result) return xErrno_SysError;
  b->plaintext_size = (size_t)result;
  return xErrno_Ok;
}

static xErrno mbedWrite(xRtcDtlsBackend b, const uint8_t *data, size_t size) {
  MbedBackend *m      = b->handle;
  int          result = mbedtls_ssl_write(&m->ssl, data, size);
  if (result < 0) return mbedResult(b, result);
  return (size_t)result == size ? xErrno_Ok : xErrno_SysError;
}

static xErrno mbedClose(xRtcDtlsBackend b) {
  MbedBackend *m = b->handle;
  return mbedResult(b, mbedtls_ssl_close_notify(&m->ssl));
}

static xErrno mbedPeerCertificate(xRtcDtlsBackend b, const uint8_t **data, size_t *size) {
  MbedBackend            *m    = b->handle;
  const mbedtls_x509_crt *peer = mbedtls_ssl_get_peer_cert(&m->ssl);
  if (!peer) return xErrno_NotFound;
  *data = peer->raw.p;
  *size = peer->raw.len;
  return xErrno_Ok;
}

static size_t mbedOverhead(xRtcDtlsBackend b) {
  MbedBackend *m       = b->handle;
  int          payload = mbedtls_ssl_get_max_out_record_payload(&m->ssl);
  return payload > 0 && (size_t)payload < b->mtu ? b->mtu - (size_t)payload
                                                 : XRTC_DTLS_RECORD_OVERHEAD;
}

const xRtcDtlsBackendOps *xRtcDtlsBackendSelectedOps(void) {
  static const xRtcDtlsBackendOps ops = {
    .name             = "mbedtls",
    .create           = mbedCreate,
    .reset            = mbedReset,
    .destroy          = mbedDestroy,
    .start            = mbedStart,
    .handshake        = mbedHandshake,
    .write            = mbedWrite,
    .read             = mbedRead,
    .set_mtu          = mbedSetMtu,
    .close            = mbedClose,
    .peer_certificate = mbedPeerCertificate,
    .digest           = mbedDigest,
    .overhead         = mbedOverhead,
  };
  return &ops;
}
