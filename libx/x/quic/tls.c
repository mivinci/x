/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "quic_private.h"

#include <arpa/inet.h>
#include <string.h>

#include <openssl/x509v3.h>

static int select_alpn(SSL *ssl, const unsigned char **out, unsigned char *outlen,
                       const unsigned char *in, unsigned int inlen, void *arg) {
  (void)ssl;
  xQuicEndpoint  ep       = arg;
  unsigned char *selected = NULL;
  int            rv = SSL_select_next_proto(&selected, outlen, ep->alpn, ep->alpn_len, in, inlen);
  if (rv != OPENSSL_NPN_NEGOTIATED) return SSL_TLSEXT_ERR_ALERT_FATAL;
  *out = selected;
  return SSL_TLSEXT_ERR_OK;
}

static xErrno configure_alpn(xQuicEndpoint ep, const char **protocols) {
  if (!protocols || !*protocols) return xErrno_InvalidArg;
  size_t len = 0;
  for (const char **p = protocols; *p; ++p) {
    size_t n = strlen(*p);
    if (!n || n > 255 || len + 1 + n > UINT16_MAX - 2) return xErrno_InvalidArg;
    len += 1 + n;
  }
  ep->alpn = malloc(len);
  if (!ep->alpn) return xErrno_NoMemory;
  ep->alpn_len = (unsigned)len;
  uint8_t *dst = ep->alpn;
  for (const char **p = protocols; *p; ++p) {
    size_t n = strlen(*p);
    *dst++   = (uint8_t)n;
    memcpy(dst, *p, n);
    dst += n;
  }
  if (ep->server)
    SSL_CTX_set_alpn_select_cb(ep->tls, select_alpn, ep);
  else if (SSL_CTX_set_alpn_protos(ep->tls, ep->alpn, ep->alpn_len) != 0)
    return xErrno_InvalidArg;
  return xErrno_Ok;
}

/* Never let an encrypted key trigger an interactive prompt on the loop. */
static int password(char *buf, int size, int writing, void *arg) {
  (void)writing;
  const xTlsConf *conf = arg;
  if (!conf || !conf->key_password || size <= 0) return 0;
  size_t len = strlen(conf->key_password);
  if (len >= (size_t)size) return 0;
  memcpy(buf, conf->key_password, len + 1);
  return (int)len;
}

xErrno quic_tls_init(xQuicEndpoint ep, const xTlsConf *tls) {
  if (!tls || (tls->cert == NULL) != (tls->key == NULL) || (ep->server && !tls->cert))
    return xErrno_InvalidArg;
  SSL_CTX *ctx = SSL_CTX_new(ep->server ? TLS_server_method() : TLS_client_method());
  if (!ctx) return xErrno_NoMemory;
  ep->tls = ctx;
  if (!SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) ||
      !SSL_CTX_set_max_proto_version(ctx, TLS1_3_VERSION))
    return xErrno_NotSupported;
  if (ep->server && !SSL_CTX_set_num_tickets(ctx, 0)) return xErrno_SysError;
  if (tls->cert) {
    SSL_CTX_set_default_passwd_cb(ctx, password);
    SSL_CTX_set_default_passwd_cb_userdata(ctx, (void *)tls);
    int loaded = SSL_CTX_use_certificate_chain_file(ctx, tls->cert) == 1 &&
                 SSL_CTX_use_PrivateKey_file(ctx, tls->key, SSL_FILETYPE_PEM) == 1 &&
                 SSL_CTX_check_private_key(ctx) == 1;
    SSL_CTX_set_default_passwd_cb_userdata(ctx, NULL);
    if (!loaded) return xErrno_InvalidArg;
  }
  if (!tls->skip_verify && (!ep->server || tls->ca)) {
    int loaded = tls->ca ? SSL_CTX_load_verify_locations(ctx, tls->ca, NULL)
                         : SSL_CTX_set_default_verify_paths(ctx);
    if (!loaded) return xErrno_InvalidArg;
    int mode = SSL_VERIFY_PEER;
    if (ep->server) mode |= SSL_VERIFY_FAIL_IF_NO_PEER_CERT;
    SSL_CTX_set_verify(ctx, mode, NULL);
  }
  return configure_alpn(ep, tls->alpn);
}

static ngtcp2_conn *get_conn(ngtcp2_crypto_conn_ref *ref) {
  xQuicConn c = ref->user_data;
  return c->quic;
}

static int set_peer_name(SSL *ssl, const char *name) {
  uint8_t            addr[16];
  X509_VERIFY_PARAM *param = SSL_get0_param(ssl);
  if (inet_pton(AF_INET, name, addr) == 1 || inet_pton(AF_INET6, name, addr) == 1)
    return X509_VERIFY_PARAM_set1_ip_asc(param, name);
  X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
  return SSL_set_tlsext_host_name(ssl, name) && X509_VERIFY_PARAM_set1_host(param, name, 0);
}

xErrno quic_tls_session(xQuicConn c, const char *name) {
  SSL *ssl = SSL_new(c->ep->tls);
  if (!ssl) return xErrno_NoMemory;
  c->ssl           = ssl;
  c->ref.get_conn  = get_conn;
  c->ref.user_data = c;
  SSL_set_app_data(ssl, &c->ref);
  if (ngtcp2_crypto_ossl_ctx_new(&c->crypto, ssl) != 0) return xErrno_NoMemory;
  ngtcp2_conn_set_tls_native_handle(c->quic, c->crypto);
  if (c->ep->server) {
    if (ngtcp2_crypto_ossl_configure_server_session(ssl) != 0) return xErrno_SysError;
    SSL_set_accept_state(ssl);
  } else {
    if (ngtcp2_crypto_ossl_configure_client_session(ssl) != 0) return xErrno_SysError;
    SSL_set_connect_state(ssl);
    if (!set_peer_name(ssl, name)) return xErrno_InvalidArg;
  }
  return xErrno_Ok;
}

void quic_tls_free(xQuicConn c) {
  if (c->ssl) {
    SSL_set_app_data(c->ssl, NULL);
    SSL_free(c->ssl);
    c->ssl = NULL;
  }
  if (c->crypto) {
    ngtcp2_crypto_ossl_ctx_del(c->crypto);
    c->crypto = NULL;
  }
}
