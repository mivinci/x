/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * client_proxy.h - Per-hop proxy routing and tunnel negotiation
 */

#ifndef XHTTP_CLIENT_PROXY_H
#define XHTTP_CLIENT_PROXY_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/base.h>
#include <x/net/tcp.h>

XDEF_STRUCT(xHttpProxy_) {
  char    *host; /* NULL for direct, otherwise unbracketed */
  uint16_t port;
  char    *authorization; /* Basic value. CONNECT emits it internally. */
  int      forward;       /* Send absolute-form and proxy auth on the outer HTTP hop */
  int      socks5;        /* Either SOCKS5 variant */
  int      local_dns;     /* socks5:// requires a numeric tunnel target */
  uint8_t *socks_auth;    /* Optional RFC 1929 request */
  size_t   socks_auth_len;
};

typedef struct xHttpTunnel_ xHttpTunnel_;

/* Initialize a fresh route for this origin. NULL options consult the environment.
 * Empty strings disable the corresponding option. A nonzero result fails the hop.
 * Free a previous route before reusing its storage. Only attach authorization
 * to a request when forward is set for that hop. */
XCAPI_LOCAL(int)
xHttpProxyParse(xHttpProxy_ *out, const char *proxy, const char *no_proxy, const char *host,
                uint16_t port, int secure);
XCAPI_LOCAL(void) xHttpProxyFree(xHttpProxy_ *proxy);

/* For proxy->host && !proxy->forward. Pass the origin host (a resolved IP for
 * local_dns). The tunnel owns its handshake data and borrows only the plain
 * connection during Step. Drive until Done or Error, waiting on WantRead/WantWrite. */
XCAPI_LOCAL(xHttpTunnel_ *)
xHttpTunnelCreate(const xHttpProxy_ *proxy, const char *host, uint16_t port);
XCAPI_LOCAL(void) xHttpTunnelDestroy(xHttpTunnel_ *tunnel);
XCAPI_LOCAL(int) xHttpTunnelStep(xHttpTunnel_ *tunnel, xTcpConn conn);

#endif /* XHTTP_CLIENT_PROXY_H */
