/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XHTTP_CLIENT_PRIVATE_H
#define XHTTP_CLIENT_PRIVATE_H

#include "client_pool.h"
#include "client_proto.h"
#include "client_proxy.h"
#include "client_url.h"

#include <x/base/list.h>
#include <x/buf/buf.h>
#include <x/net/dns.h>

#if X_TRACING
#include <x/base/trace.h>
#endif

#define X_CLIENT_H1 (1u << xHttpVersion_H1)
#define X_CLIENT_H2 (1u << xHttpVersion_H2)
#define X_CLIENT_H3 (1u << xHttpVersion_H3)

typedef struct xHttpClient_   xClient;
typedef struct xClientRequest xClientRequest;
typedef struct xClientRoute   xClientRoute;

typedef struct xClientChunk {
  struct xClientChunk *next;
  size_t               len;
  char                 data[];
} xClientChunk;

struct xClientRequest {
  xClientStream    stream;
  xClient         *client;
  xClientRoute    *route;
  xClientConn     *conn;
  xClientConn     *dial;
  xList            all;
  xList            link; /* Route queue or attached streams */
  xList            completed;
  xTimer           deadline;
  xTimer           read_timer;
  uint64_t         last_data;
  long             read_timeout;
  long             connect_timeout;
  xHttpRequestConf conf;
  void            *arg;
  void            *identity;
  int              sse;
  int              forward;
  xHttpUrl_        url;
  xHttpUrl_        redirect;
  long             redirects;
  unsigned         protocols;
  int              cross_origin;
  int              retried;
  int              retry;
  int              discarded;
  const uint8_t   *bytes;
  size_t           size;
  size_t           sent;
  int              empty_reader;
  int              upload_paused;
  int              final_headers;
  int              published;
  int              ended;
  xHttpCtx         ctx;
  xBuffer          headers;
  xBuffer          trailers; /* Allocated on the first trailer and owned through on_done. */
  size_t           location;
  size_t           location_len;
  xClientChunk    *first;
  xClientChunk    *last;
  size_t           buffered;
  xClientField    *fields;
  xClientField    *supplied;
  size_t           nsupplied;
  int              has_connection;
  char             content_length[32];
  char             error[160];
#if X_TRACING
  xHttpClientTrace *attempt; /* In the request allocation, followed by the copied tracestate. */
  xTraceContext     trace;
  uint64_t          trace_id;
#endif
};

struct xClientRoute {
  xList       link;
  xList       pending;
  xList       connections;
  xHttpProxy_ proxy;
  size_t      slots;
  uint64_t    key;
  int         secure;
  uint16_t    port;
  char        host[];
};

typedef struct {
  uint8_t  data[X_CLIENT_IO_SIZE];
  size_t   pos;
  size_t   end;
  unsigned want;
} xClientBuffer;

struct xClientConn {
  xClient       *client;
  xClientRoute  *route;
  xList          link;
  xList          streams;
  size_t         count;
  size_t         waiters;
  unsigned       protocols;
  xHttpVersion   version;
  uint64_t       generation;
  xClientCodec  *codec;
  int            advertised;
  int            advertised_idle;
  uint64_t       dial_started;
  uint64_t       connect_ns;
  int            draining;
  int            dirty;
  int            dead;
  int            slots;
  uint64_t       last_used;
  uint64_t       expires;
  xTimer         timeout;
  xTcpConnectOp  connector;
  xTcpConn       tcp;
  xHttpTunnel_  *tunnel;
  xDnsQuery      dns;
  xClientBuffer *rx;
  xIovec         tx[2];
  int            tx_count;
  unsigned       tx_want;
  unsigned       events;
  int            tls_started;
  int            tcp_started;
  int            tcp_failed;
#ifdef X_HAS_HTTP3
  xQuicConn   quic[2];
  xDnsResult *addresses;
  xDnsAddr   *next_address;
  xTimer      address_timer;
  xTimer      fallback;
  int         quic_failed;
#endif
};

struct xHttpClient_ {
  xEventLoop      loop;
  xHttpClientConf conf;
  xTlsConf        tls;
  xTlsCtx         contexts[3]; /* H1, H2, ALPN negotiation */
#ifdef X_HAS_HTTP3
  xQuicEndpoint endpoints[2]; /* IPv4 and IPv6 */
#endif
  xHttpPoolHooks hooks;
  xList          routes;
  xList          requests;
  xList          completed;
  size_t         count;
  size_t         slots;
  uint64_t       generation;
  xTimer         wake;
  xTimer         idle;
  int            running;
  int            in_callback;
  int            closing;
  int            again;
};

/* Request policy and delivery, shared by all transports. */
XCAPI_LOCAL(xErrno)
xClientSubmitSse(xHttpClient client, const xHttpRequestConf *conf, void *adapter, void *identity);
XCAPI_LOCAL(void) xClientFinish(xClientRequest *r);
XCAPI_LOCAL(int) xClientPrepareFields(xClientRequest *r);
XCAPI_LOCAL(void) xClientProgress(xClientRequest *r);
XCAPI_LOCAL(void) xClientFree(xClient *client);

/* Pool and outermost dispatch. */
XCAPI_LOCAL(xErrno) xClientRouteRequest(xClientRequest *r, uint64_t generation);
XCAPI_LOCAL(void) xClientDetach(xClientRequest *r);
XCAPI_LOCAL(void) xClientRun(xClient *client);
XCAPI_LOCAL(int) xClientSchedule(xClient *client);
XCAPI_LOCAL(void)
xClientConnectionFailed(xClientConn *conn, xHttpClientError code, const char *reason);
XCAPI_LOCAL(int) xClientAcquire(xClientConn *conn);
XCAPI_LOCAL(void) xClientRelease(xClientConn *conn);

/* TCP and QUIC transport lifecycle. */
XCAPI_LOCAL(void) xClientConnect(xClientConn *conn, long timeout);
XCAPI_LOCAL(void) xClientDrive(xClientConn *conn);
XCAPI_LOCAL(void) xClientDisconnect(xClientConn *conn);

#endif /* XHTTP_CLIENT_PRIVATE_H */
