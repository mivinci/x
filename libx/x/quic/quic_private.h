/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XQUIC_QUIC_PRIVATE_H
#define XQUIC_QUIC_PRIVATE_H

#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>

#include <x/base/atomic.h>
#include <x/base/heap.h>
#include <x/base/list.h>
#include <x/base/map.h>
#include <x/base/socket.h>
#include <x/buf/io.h>
#include <x/quic/quic.h>

#define QUIC_CID_LEN     16
#define QUIC_READ_BUDGET  64
#define QUIC_WRITE_BUDGET 64
/* Enough room for the UDP payload of a 1500-byte IPv6 packet. The path
 * always starts at 1200 bytes and only grows after a successful probe. */
#define QUIC_PACKET_SIZE 1452

/* The ready list lets observers release any handle without invalidating a
 * protocol callback or a traversal of the endpoint's connection list. */
typedef struct {
  xList           link;
  xQuicNotifyFunc fn;
  void           *arg;
  unsigned        events;
} QuicSignal;

typedef struct QuicWorker QuicWorker;

typedef enum {
  QUIC_FLUSH_DIRECT,
  QUIC_FLUSH_IDLE,
  QUIC_FLUSH_NOTIFIED,
  QUIC_FLUSH_YIELDED
} QuicFlush;

struct xQuicEndpoint_ {
  QuicWorker             *worker;
  bool                    packets_ready;
  xEventLoop              loop;
  xTestClock              clock;
  xSocket                 socket;
  struct sockaddr_storage local;
  socklen_t               local_len;
  struct sockaddr_storage peer;
  socklen_t               peer_len; /**< Nonzero for a connected client UDP socket. */
  uint16_t                port;
  xQuicOptions            options;
  bool                    server;
  bool                    owned;
  bool                    driving;
  QuicFlush               flush;
  xErrno                  error;
  xMap                    routes;
  xList                   connections; /**< Active, including handshakes. */
  xList                   closing;
  uint64_t                next_retire;
  xHeap                   deadlines;
  xList                   runnable;
  xList                   blocked;
  xList                   incoming;
  size_t                  count;
  size_t                  active;
  size_t                  pending;
  QuicSignal              signal;
  xList                   ready;
  xTimer                  timer;
  uint64_t                deadline;
  SSL_CTX                *tls;
  uint8_t                *alpn;
  unsigned                alpn_len;
};

typedef struct QuicRoute {
  struct QuicRoute *next;
  ngtcp2_cid        cid;
} QuicRoute;

typedef struct {
  ngtcp2_sockaddr_union peer;
  socklen_t             peer_len;
  ngtcp2_cid            dcid;
  QuicRoute            *reservation;
  uint8_t              *data;
  size_t                size;
} QuicDatagram;

/* Application DATAGRAMs have independent send and receive rings. Allocate
 * each ring on first use and reuse its slots, including for empty frames. */
typedef struct {
  size_t  len;
  uint8_t data[QUIC_PACKET_SIZE];
} QuicDatagramFrame;

typedef struct {
  size_t            first;
  size_t            count;
  QuicDatagramFrame frames[];
} QuicDatagramQueue;

struct xQuicConn_ {
  xQuicEndpoint           ep;
  xList                   link;
  xList                   work; /**< At most one of runnable and blocked. */
  uint64_t                expiry;
  size_t                  heap_index;
  xList                   incoming;
  bool                    pending;
  bool                    owned;
  bool                    connected;
  bool                    needs_send;
  QuicSignal              signal;
  ngtcp2_conn            *quic;
  QuicRoute              *routes;
  ngtcp2_crypto_conn_ref  ref;
  ngtcp2_crypto_ossl_ctx *crypto;
  SSL                    *ssl;
  char                    alpn[256];
  xQuicError              error;
  xList                   streams;
  xList                   accepted[2];
  xList                   sending;
  xList                   datagram_sender; /**< In sending while the send ring is nonempty. */
  QuicDatagramQueue      *datagram_tx;
  QuicDatagramQueue      *datagram_rx;
  size_t                  users;
  size_t                  buffered;

  /* At most one UDP datagram per connection is waiting for writability.
   * During closing we retain the encoded close for bounded retransmission. */
  ngtcp2_path_storage path;
  uint8_t             packet[QUIC_PACKET_SIZE];
  size_t              packet_len;
  bool                blocked;
  uint64_t            retire_at;
  uint64_t            resend_at;
};

typedef struct QuicWrite {
  struct QuicWrite *next;
  const uint8_t    *data;
  size_t            len;
  size_t            sent;
  uint64_t          end;
  void (*release)(void *);
  void *arg;
} QuicWrite;

struct xQuicStream_ {
  xQuicConn  conn;
  int64_t    id;
  xList      link;
  xList      incoming;
  xList      sending;
  QuicSignal signal;
  bool       local;
  bool       bidi;
  bool       owned;
  bool       pending;
  bool       closed;
  bool       readable;
  bool       writable;
  bool       fin_received;
  bool       finishing;
  bool       waiting;
  xQuicError read_error;
  xQuicError write_error;
  xIOBuffer  rx;
  size_t     uncredited; /**< Bytes held by a parser after advancing rx. */
  QuicWrite *head;
  QuicWrite *tail;
  QuicWrite *unsent;
  size_t     buffered;
  uint64_t   written;
  uint64_t   acked;
  uint64_t   group;
  uint64_t   payload_start;
  uint64_t   stop_code;
};

XCAPI_LOCAL(xMap) quic_routes_create(void);
XCAPI_LOCAL(xErrno)
quic_bind_socket(const char *host, uint16_t port, xEventMask mask, xSocketFunc fn, void *arg,
                 xSocket *socket, struct sockaddr_storage *local, socklen_t *len, uint16_t *bound);
XCAPI_LOCAL(bool) quic_read_datagram(xSocket socket, QuicDatagram *packet, uint8_t *buffer);
XCAPI_LOCAL(void) quic_decode_datagram(QuicDatagram *packet, uint8_t *buffer, size_t size);
XCAPI_LOCAL(bool) quic_initial(const QuicDatagram *packet, ngtcp2_pkt_hd *initial);
XCAPI_LOCAL(void) quic_dispatch_ready(xQuicEndpoint ep);
XCAPI_LOCAL(void) quic_dispatch_receive(xQuicEndpoint ep);
XCAPI_LOCAL(xErrno) quic_dispatch_join(xQuicDispatcher dispatcher, size_t index, xQuicEndpoint ep);
XCAPI_LOCAL(void) quic_dispatch_stop(xQuicEndpoint ep, bool detach);
XCAPI_LOCAL(void) quic_dispatch_retry(QuicWorker *worker);
XCAPI_LOCAL(ssize_t) quic_dispatch_send(xQuicConn c);
XCAPI_LOCAL(void) quic_dispatch_release(QuicWorker *worker);
XCAPI_LOCAL(xErrno) quic_dispatch_register(QuicWorker *worker, QuicRoute *route);
XCAPI_LOCAL(void) quic_dispatch_remove(QuicWorker *worker, const ngtcp2_cid *cid);
XCAPI_LOCAL(void) quic_dispatch_finish(QuicWorker *worker, bool pending, bool active);

XCAPI_LOCAL(xErrno) quic_tls_init(xQuicEndpoint ep, const xTlsConf *tls);
XCAPI_LOCAL(xErrno) quic_tls_session(xQuicConn c, const char *name);
XCAPI_LOCAL(void) quic_tls_free(xQuicConn c);

XCAPI_LOCAL(void) quic_observe(QuicSignal *signal, xQuicNotifyFunc fn, void *arg);
XCAPI_LOCAL(void) quic_notify(xQuicEndpoint ep, QuicSignal *signal, unsigned events);
XCAPI_LOCAL(void) quic_schedule(xQuicEndpoint ep);
XCAPI_LOCAL(void) quic_collect(xQuicEndpoint ep);
XCAPI_LOCAL(xErrno) quic_endpoint_status(xQuicEndpoint ep);
/* ngtcp2 and the loop's absolute timers must use the same time domain. */
static inline uint64_t quic_now(xQuicEndpoint ep) {
  return xTestClockNowNs(ep->clock);
}

/* Destruction can follow a scope exit on the owner thread. Once the loop
 * is gone, cancellation has already closed the socket and detached it. */
static inline bool quic_enter(xQuicEndpoint ep) {
  if (!ep || ep->error || ep->loop == xEventLoopCurrent()) return false;
  xEventLoopEnter(ep->loop);
  return true;
}

XCAPI_LOCAL(xErrno)
quic_connect(xQuicEndpoint ep, const struct sockaddr *peer, socklen_t len, const char *name,
             const ngtcp2_pkt_hd *initial, QuicRoute *reservation, xQuicConn *out);
XCAPI_LOCAL(void) quic_receive(xQuicEndpoint ep, QuicDatagram *packet);
XCAPI_LOCAL(void) quic_fail(xQuicConn c, int rv);
XCAPI_LOCAL(void) quic_shutdown(xQuicConn c, xErrno status);
XCAPI_LOCAL(void) quic_retire(xQuicConn c);
XCAPI_LOCAL(void) quic_release(xQuicConn c);
XCAPI_LOCAL(void) quic_close_unused(xQuicConn c);
XCAPI_LOCAL(void) quic_send(xQuicConn c, unsigned *budget);
XCAPI_LOCAL(void) quic_flush(xQuicConn c);
XCAPI_LOCAL(ngtcp2_ssize) quic_write_datagram(xQuicConn c, uint64_t now);

XCAPI_LOCAL(void) quic_stream_callbacks(ngtcp2_callbacks *callbacks);
XCAPI_LOCAL(ngtcp2_ssize) quic_write_packet(xQuicConn c, uint64_t now);
XCAPI_LOCAL(void) quic_end_streams(xQuicConn c);
XCAPI_LOCAL(void) quic_free_stream(xQuicStream stream);

#endif /* XQUIC_QUIC_PRIVATE_H */
