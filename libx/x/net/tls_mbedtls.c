/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tls_mbedtls.c - Native mbedTLS configuration and credential validation
 */

#ifdef X_HAS_MBEDTLS

#include "tls_private.h"

#include <stdlib.h>
#include <string.h>

#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/version.h>
#include <mbedtls/x509_crt.h>

#if MBEDTLS_VERSION_NUMBER < 0x04000000
/* mbedTLS 2.x/3.x: manual RNG management required */
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#endif
#if MBEDTLS_VERSION_MAJOR >= 4 || defined(MBEDTLS_USE_PSA_CRYPTO) || \
  defined(MBEDTLS_SSL_PROTO_TLS1_3)
#include <psa/crypto.h>
#define X_MBEDTLS_INIT_PSA 1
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

#include <x/base/log.h>

/* ═══════════════════════════════════════════════════════════════════
 *  TLS context (server + client)
 * ═══════════════════════════════════════════════════════════════════
 */

XDEF_STRUCT(xTlsCtxMbedTLS_) {
  xTlsConfig         base;
  mbedtls_ssl_config conf;
  mbedtls_x509_crt   cert;
  mbedtls_pk_context pkey;
  mbedtls_x509_crt   ca_cert;
#if MBEDTLS_VERSION_NUMBER < 0x04000000
  mbedtls_entropy_context  entropy;
  mbedtls_ctr_drbg_context ctr_drbg;
#endif
  const char **alpn_list;
};

void xTlsConfigFree(xTlsConfig *config) {
  xTlsCtxMbedTLS_ *ctx = xContainerOf(config, xTlsCtxMbedTLS_, base);
  mbedtls_ssl_config_free(&ctx->conf);
  mbedtls_pk_free(&ctx->pkey);
  mbedtls_x509_crt_free(&ctx->cert);
  mbedtls_x509_crt_free(&ctx->ca_cert);
#if MBEDTLS_VERSION_NUMBER < 0x04000000
  mbedtls_ctr_drbg_free(&ctx->ctr_drbg);
  mbedtls_entropy_free(&ctx->entropy);
#endif
  if (ctx->alpn_list) {
    for (size_t i = 0; ctx->alpn_list[i]; ++i)
      free((void *)ctx->alpn_list[i]);
    free(ctx->alpn_list);
  }
  free(ctx);
}

static int load_system_ca(mbedtls_x509_crt *ca) {
  static const char *ca_paths[] = {
    "/etc/ssl/certs/ca-certificates.crt",
    "/etc/pki/tls/certs/ca-bundle.crt",
    "/usr/local/share/certs/ca-root-nss.crt",
    "/etc/ssl/cert.pem",
    NULL,
  };
  for (int i = 0; ca_paths[i]; i++) {
    if (mbedtls_x509_crt_parse_file(ca, ca_paths[i]) >= 0 && ca->raw.p) return 0;
  }
  if (mbedtls_x509_crt_parse_path(ca, "/etc/ssl/certs") >= 0 && ca->raw.p) return 0;
  xLog(false, "xnet: no system CA bundle found for mbedTLS client");
  return -1;
}

xTlsConfig *xTlsConfigCreate(const xTlsConf *config, int is_server, const xTlsConfig *previous) {
#ifdef X_MBEDTLS_INIT_PSA
  /* Standalone xnet must initialize PSA before parsing or starting TLS 1.3. */
  if (psa_crypto_init() != PSA_SUCCESS) return NULL;
#endif

  const xTlsCtxMbedTLS_ *old = previous ? xContainerOf(previous, xTlsCtxMbedTLS_, base) : NULL;
  xTlsCtxMbedTLS_       *ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;
  ctx->base.refs   = 1;
  ctx->base.native = &ctx->conf;

  mbedtls_ssl_config_init(&ctx->conf);
  mbedtls_x509_crt_init(&ctx->cert);
  mbedtls_pk_init(&ctx->pkey);
  mbedtls_x509_crt_init(&ctx->ca_cert);

  int ret;

#if MBEDTLS_VERSION_NUMBER < 0x04000000
  /* mbedTLS 2.x/3.x: seed the random number generator manually */
  mbedtls_entropy_init(&ctx->entropy);
  mbedtls_ctr_drbg_init(&ctx->ctr_drbg);
  ret = mbedtls_ctr_drbg_seed(&ctx->ctr_drbg, mbedtls_entropy_func, &ctx->entropy, NULL, 0);
  if (ret != 0) {
    xLog(false, "xnet: mbedtls_ctr_drbg_seed failed: -0x%04x", -ret);
    goto fail;
  }
#endif

  /* Configure as TLS server or client */
  ret = mbedtls_ssl_config_defaults(&ctx->conf,
                                    is_server ? MBEDTLS_SSL_IS_SERVER : MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
  if (ret != 0) {
    xLog(false, "xnet: mbedtls_ssl_config_defaults failed: -0x%04x", -ret);
    goto fail;
  }

#if MBEDTLS_VERSION_NUMBER < 0x04000000
  mbedtls_ssl_conf_rng(&ctx->conf, mbedtls_ctr_drbg_random, &ctx->ctr_drbg);
#endif

  /* Set minimum TLS version to 1.2 */
  X_MBEDTLS_SET_MIN_TLS12(&ctx->conf);

  if (config->cert) {
    /* Load certificate */
    ret = mbedtls_x509_crt_parse_file(&ctx->cert, config->cert);
    if (ret != 0) {
      xLog(false, "xnet: failed to load certificate: %s (ret=-0x%04x)", config->cert, -ret);
      goto fail;
    }

    /* Load private key */
#if MBEDTLS_VERSION_MAJOR == 3
    ret = mbedtls_pk_parse_keyfile(&ctx->pkey, config->key, config->key_password,
                                   mbedtls_ctr_drbg_random, &ctx->ctr_drbg);
#else
    ret = mbedtls_pk_parse_keyfile(&ctx->pkey, config->key, config->key_password);
#endif
    if (ret != 0) {
      xLog(false, "xnet: failed to load private key: %s (ret=-0x%04x)", config->key, -ret);
      goto fail;
    }

    /* conf_own_cert stores pointers without checking that the leaf and key
     * match. Reject a bad pair before a server can announce readiness. */
#if MBEDTLS_VERSION_MAJOR == 3
    ret = mbedtls_pk_check_pair(&ctx->cert.pk, &ctx->pkey, mbedtls_ctr_drbg_random, &ctx->ctr_drbg);
#else
    ret = mbedtls_pk_check_pair(&ctx->cert.pk, &ctx->pkey);
#endif
    if (ret != 0) {
      xLog(false, "xnet: private key does not match certificate");
      goto fail;
    }

    /* Set own certificate and key */
    ret = mbedtls_ssl_conf_own_cert(&ctx->conf, &ctx->cert, &ctx->pkey);
    if (ret != 0) {
      xLog(false, "xnet: mbedtls_ssl_conf_own_cert failed: -0x%04x", -ret);
      goto fail;
    }
  }

  if (config->ca && (is_server || !config->skip_verify || previous)) {
    ret = mbedtls_x509_crt_parse_file(&ctx->ca_cert, config->ca);
    if (ret != 0) {
      xLog(false, "xnet: failed to load CA certificate: %s (ret=-0x%04x)", config->ca, -ret);
      goto fail;
    }
  } else if (old && old->ca_cert.raw.p) {
    /* Preserve the loaded trust anchors even if their file has gone away. */
    for (const mbedtls_x509_crt *ca = &old->ca_cert; ca; ca = ca->next) {
      if (mbedtls_x509_crt_parse_der(&ctx->ca_cert, ca->raw.p, ca->raw.len) != 0) goto fail;
    }
  } else if (!is_server && !config->skip_verify && load_system_ca(&ctx->ca_cert) != 0) {
    goto fail;
  }
  if (ctx->ca_cert.raw.p) mbedtls_ssl_conf_ca_chain(&ctx->conf, &ctx->ca_cert, NULL);
  mbedtls_ssl_conf_authmode(&ctx->conf, config->skip_verify ? MBEDTLS_SSL_VERIFY_NONE
                                                            : MBEDTLS_SSL_VERIFY_REQUIRED);

  /* mbedTLS borrows the table and every protocol through the last handshake. */
  const char **alpn = config->alpn;
  if (!alpn && old) alpn = old->alpn_list;
  if (alpn && *alpn) {
    size_t count = 0;
    while (alpn[count])
      ++count;
    ctx->alpn_list = calloc(count + 1, sizeof(*ctx->alpn_list));
    if (!ctx->alpn_list) goto fail;
    for (size_t i = 0; i < count; ++i) {
      size_t len  = strlen(alpn[i]) + 1;
      char  *name = malloc(len);
      if (!name) goto fail;
      memcpy(name, alpn[i], len);
      ctx->alpn_list[i] = name;
    }
    ret = mbedtls_ssl_conf_alpn_protocols(&ctx->conf, ctx->alpn_list);
    if (ret != 0) {
      xLog(false, "xnet: mbedtls_ssl_conf_alpn_protocols failed: -0x%04x", -ret);
      goto fail;
    }
  }

  return &ctx->base;

fail:
  xTlsConfigFree(&ctx->base);
  return NULL;
}

#endif /* X_HAS_MBEDTLS */
