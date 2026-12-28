/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XHTTP_CLIENT_POOL_H
#define XHTTP_CLIENT_POOL_H

/* Cross-module hooks for the xpp Runtime. Each entry point runs on the
 * pool's own loop. Route hashes are hints only. Submit checks the entire
 * origin, proxy, negotiated protocol and connection generation on that loop. */
#include <x/http/client.h>

#define X_HTTP_DEFAULT_REQUESTS    1024u
#define X_HTTP_DEFAULT_CONNECTIONS 64u
#define X_HTTP_DEFAULT_PER_ORIGIN  8u

XDEF_STRUCT(xHttpRouteHint) {
  uint64_t     origin;
  uint64_t     generation; /* Zero if there is no reusable session */
  xHttpVersion version;
  unsigned     protocols; /* Bit set at 1 << negotiated xHttpVersion */
  uint64_t     connect_ns;
  int          idle;
  int          retired;
};

XDEF_STRUCT(xHttpPoolHooks) {
  void *arg;
  int (*acquire)(void *arg, uint64_t origin, int fallback);
  void (*release)(void *arg, uint64_t origin);
  void (*session)(void *arg, const xHttpRouteHint *hint, int available);
  void (*stop_upload)(void *request_arg);
  void (*destroy)(void *arg);
};

XCAPI(void)   xHttpClientSetPoolHooks(xHttpClient client, const xHttpPoolHooks *hooks);
/** Check an HTTP(S) origin with the same parser used to open connections.
 * A single trailing slash is allowed. */
XCAPI(int)    xHttpClientValidOrigin(const char *origin);
XCAPI(xErrno) xHttpClientInspect(xHttpClient client, const char *url, xHttpVersion version,
                                 xHttpRouteHint *out);
/* Submit only on this session. Again leaves the request with the caller. */
XCAPI(xErrno) xHttpClientTrySession(xHttpClient client, uint64_t generation,
                                    const xHttpRequestConf *conf, const void *data, size_t len,
                                    void *arg);
/** Forward one request with its original path. Derive authority and
 * framing from the upstream, remove hop-by-hop fields and return redirects
 * to the caller. A zero generation uses normal pool selection. */
XCAPI(xErrno) xHttpClientForward(xHttpClient client, uint64_t generation,
                                 const xHttpRequestConf *conf, const void *data, size_t len,
                                 void *arg);
/* Retry queued requests. A nonzero generation may retire that exact
 * connection if it is still idle when the owning loop handles the wake. */
XCAPI(void) xHttpClientPoolWake(xHttpClient client, uint64_t reclaim_generation);

#endif /* XHTTP_CLIENT_POOL_H */
