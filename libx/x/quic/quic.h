/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * quic.h - QUIC v1 over loop-owned UDP endpoints.
 */

#ifndef XQUIC_QUIC_H
#define XQUIC_QUIC_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/error.h>
#include <x/net/tls.h>

typedef struct xQuicDispatcher_ *xQuicDispatcher;
typedef struct xQuicEndpoint_ *xQuicEndpoint;
typedef struct xQuicConn_     *xQuicConn;
typedef struct xQuicStream_   *xQuicStream;

XDEF_ENUM(xQuicRole){xQuicRole_Client, xQuicRole_Server};
XDEF_ENUM(xQuicDirection){xQuicDirection_Bidi, xQuicDirection_Uni};

/** Zero selects the default for each field. All byte limits include pending data. */
XDEF_STRUCT(xQuicOptions) {
  size_t   max_connections;         /**< Total active sessions per endpoint (256). */
  size_t   max_pending_connections; /**< Handshakes and unaccepted sessions (64). */
  size_t   max_streams_bidi;        /**< Peer-initiated bidirectional streams (64). */
  size_t   max_streams_uni;         /**< Peer-initiated unidirectional streams (64). */
  size_t   stream_receive_window;   /**< Per-stream receive credit (64 KiB). */
  size_t   receive_window;          /**< Connection receive credit (1 MiB). */
  size_t   stream_send_buffer;      /**< Per-stream bytes retained until ACK (64 KiB). */
  size_t   send_buffer;             /**< Connection bytes retained until ACK (1 MiB). */
  uint64_t handshake_timeout_ms;    /**< Handshake deadline (10 seconds). */
  uint64_t idle_timeout_ms;         /**< Advertised idle timeout (30 seconds). */
  size_t   datagram_queue;          /**< DATAGRAMs per direction per connection (0 disables). */
};

/** Per-worker counters. Queued Initials reserve active and pending slots. */
XDEF_STRUCT(xQuicWorkerStats) {
  size_t   active;
  size_t   pending;
  size_t   routes;
  size_t   queued;
  size_t   peak_queued;
  size_t   outgoing; /**< Datagrams waiting for the shared UDP sender. */
  size_t   peak_outgoing;
  uint64_t send_errors; /**< Asynchronous UDP send failures, excluding retries. */
  uint64_t assignments; /**< First Initials assigned to this worker. */
  uint64_t delivered;   /**< Datagrams handed to the protocol stack. */
  uint64_t dropped;     /**< Assigned datagrams lost to overload or teardown. */
  uint64_t posts;       /**< Coalesced loop notifications. */
};

XDEF_ENUM(xQuicErrorKind){
  xQuicError_None,        xQuicError_Local,    xQuicError_Transport,
  xQuicError_Application, xQuicError_Tls,      xQuicError_Reset,
  xQuicError_Stopped,     xQuicError_Protocol, /**< A layered protocol's reserved wire error. */
};

/** Snapshot. The peer's reason is byte counted and may contain embedded NULs. */
XDEF_STRUCT(xQuicError) {
  xErrno         status;
  xQuicErrorKind kind;
  uint64_t       code; /**< QUIC transport or application code, including zero. */
  bool           remote;
  size_t         reason_len;
  char           reason[256]; /**< Up to 255 bytes plus a trailing NUL. */
};

/**
 * Notifications are coalesced hints. Try the operation first, retry on a
 * notification after xErrno_Again. Register one observer per handle and clear
 * it with NULL. Notifications run outside the protocol stack on the owner
 * loop. It is safe to close or destroy handles from a notification.
 */
XDEF_ENUM(xQuicEvent){
  xQuicEvent_Readable  = 1 << 0, /**< Accept connections/streams or read bytes. */
  xQuicEvent_Writable  = 1 << 1, /**< Retry stream opens, writes or DATAGRAM sends. */
  xQuicEvent_Connected = 1 << 2, xQuicEvent_Acked = 1 << 3,
  xQuicEvent_Closed   = 1 << 4, /**< Retry all pending operations. */
  xQuicEvent_Datagram = 1 << 5, /**< Receive queued DATAGRAMs on the connection. */
};

typedef void (*xQuicNotifyFunc)(void *arg, unsigned events);

/**
 * Bind one server socket on the current loop. Each worker has capacity
 * datagram slots per direction. The binding loop handles UDP reads and
 * writes. QUIC timers, encryption and stream callbacks run on the worker.
 * Join all workers before Start enables reads. Call Start, Drain and Destroy
 * on the binding loop. Workers may share that loop. Other threads can read
 * Port and GetStats while holding a live reference.
 */
XCAPI(xErrno) xQuicDispatcherBind(const char *host, uint16_t port, size_t workers, size_t capacity,
                                  xQuicDispatcher *out);
XCAPI(uint16_t) xQuicDispatcherPort(xQuicDispatcher dispatcher);
XCAPI(xErrno)   xQuicDispatcherGetStats(xQuicDispatcher dispatcher, size_t worker,
                                        xQuicWorkerStats *out);
/** Create a server endpoint on the calling worker loop. The worker index
 * is zero-based. Keep the dispatcher alive until all joins return. The
 * endpoint owns its TLS state, timers and connection handles, just as in Bind. */
XCAPI(xErrno) xQuicEndpointJoin(xQuicDispatcher dispatcher, size_t worker, const xTlsConf *tls,
                                const xQuicOptions *options, xQuicEndpoint *out);
XCAPI(xErrno) xQuicDispatcherStart(xQuicDispatcher dispatcher);
/** Stop admitting new sessions. Existing CIDs continue to receive data. */
XCAPI(void) xQuicDispatcherDrain(xQuicDispatcher dispatcher);
/** Stop receiving, notify attached endpoints of closure and release the
 * owner reference. For graceful shutdown, drain first and wait for accepted
 * sessions to finish. Each worker releases its own handles on its loop. */
XCAPI(void) xQuicDispatcherDestroy(xQuicDispatcher dispatcher);

/**
 * Bind a numeric IPv4/IPv6 address on the current loop. Port zero requests
 * an ephemeral port. Supply a nonempty TLS ALPN list and, on servers, a
 * certificate chain and key. All configuration is consumed synchronously.
 * Use and destroy all handles on this loop's thread. Loop teardown cancels
 * outstanding operations. Destroy each returned handle exactly once.
 * Other threads may only sample xQuicConnBuffered(), xQuicStreamBuffered()
 * and xQuicStreamAcked(), and must keep the handle alive during the call.
 */
XCAPI(xErrno)   xQuicEndpointBind(const char *host, uint16_t port, xQuicRole role,
                                  const xTlsConf *tls, const xQuicOptions *options,
                                  xQuicEndpoint *out);
XCAPI(uint16_t) xQuicEndpointPort(xQuicEndpoint endpoint);
XCAPI(void)     xQuicEndpointSetNotify(xQuicEndpoint endpoint, xQuicNotifyFunc fn, void *arg);

/** Start a client handshake to a numeric address. Verify server_name or, if
 * NULL, the destination IP. The caller owns the resulting connecting handle.
 * Wait for xQuicConnStatus() before opening streams. */
XCAPI(xErrno) xQuicEndpointConnect(xQuicEndpoint endpoint, const char *host, uint16_t port,
                                   const char *server_name, xQuicConn *out);
/** Restrict a fresh client endpoint to one numeric destination. The kernel
 * can then cache the UDP route and filter unrelated datagrams. Repeating the
 * same address succeeds. A different peer or an existing unpinned session
 * returns xErrno_Busy. Each handshake still verifies its own server name. */
XCAPI(xErrno) xQuicEndpointPinPeer(xQuicEndpoint endpoint, const char *host, uint16_t port);
/** Take the next authenticated server session, or return xErrno_Again. */
XCAPI(xErrno) xQuicEndpointAccept(xQuicEndpoint endpoint, xQuicConn *out);
/** Explicit shutdown closes every session and can synchronously notify
 * observers of closure. Destroy alone stops accepting
 * and lets existing connection and stream handles keep the socket alive. */
XCAPI(void) xQuicEndpointClose(xQuicEndpoint endpoint);
XCAPI(void) xQuicEndpointDestroy(xQuicEndpoint endpoint);

XCAPI(void) xQuicConnSetNotify(xQuicConn conn, xQuicNotifyFunc fn, void *arg);
/** xErrno_Again during handshake, xErrno_Ok when ready, terminal error otherwise. */
XCAPI(xErrno)     xQuicConnStatus(xQuicConn conn);
XCAPI(xQuicError) xQuicConnError(xQuicConn conn);
/** Negotiated protocol, borrowed until destruction. NULL before negotiation. */
XCAPI(const char *) xQuicConnAlpn(xQuicConn conn);
XCAPI(size_t)       xQuicConnBuffered(xQuicConn conn);
/** Safe DATAGRAM payload bound for the current path and peer, or zero
 * before connection, after closure or when sending is unsupported. */
XCAPI(size_t) xQuicConnMaxDatagramSize(xQuicConn conn);
/** Copy one unreliable message, including an empty one, on the owner loop.
 * Return xErrno_NotSupported if either side disabled DATAGRAMs, xErrno_InvalidArg
 * for an oversized payload or xErrno_Again while connecting or full. Success
 * queues the entire message. Closing or dropping the handle discards queued messages. */
XCAPI(xErrno) xQuicConnSendDatagram(xQuicConn conn, const void *src, size_t len);
/** Inspect a whole message without copying or dequeuing it. The borrowed
 * view expires on dequeue, connection close or the next loop step. */
XCAPI(xErrno) xQuicConnPeekDatagram(xQuicConn conn, const uint8_t **data, size_t *len);
/** Discard the first message, or return xErrno_Again if none is queued. */
XCAPI(xErrno) xQuicConnConsumeDatagram(xQuicConn conn);
/** Take one message in arrival order on the owner loop. Return xErrno_Again
 * while empty or xErrno_NotSupported if locally disabled. A short buffer returns
 * xErrno_InvalidArg and the required size in *nread, keeping the message queued.
 * An empty message succeeds with *nread = 0. New arrivals drop when full. */
XCAPI(xErrno) xQuicConnRecvDatagram(xQuicConn conn, void *dst, size_t len, size_t *nread);
/** Open or accept a stream, or return xErrno_Again if waiting for credit/data. */
XCAPI(xErrno) xQuicConnOpen(xQuicConn conn, xQuicDirection dir, xQuicStream *out);
XCAPI(xErrno) xQuicConnAccept(xQuicConn conn, xQuicDirection dir, xQuicStream *out);
/** On the owner loop, stop unfinished reads and reset unfinished writes of
 * streams in a nonzero local group. The wire error code must fit in 62 bits.
 * Received FINs retain their buffered data. Repeating the abort is safe.
 * Callers retain their stream handles and receive the usual notifications. */
XCAPI(xErrno) xQuicConnAbortGroup(xQuicConn conn, uint64_t group, uint64_t code);
/** Initiate CONNECTION_CLOSE. The reason is an optional UTF-8 C string
 * of at most 255 bytes. The application code must fit in 62 bits. */
XCAPI(xErrno) xQuicConnClose(xQuicConn conn, uint64_t code, const char *reason);
/** Release the handle. Active streams retain their connection. */
XCAPI(void) xQuicConnDestroy(xQuicConn conn);

XCAPI(void) xQuicStreamSetNotify(xQuicStream stream, xQuicNotifyFunc fn, void *arg);
/** Set the stream's connection-local group on its owner loop. Zero clears
 * the assignment and is the default. The group is never sent to the peer. */
XCAPI(xErrno) xQuicStreamSetGroup(xQuicStream stream, uint64_t group);
/** Hand a stream from a framing layer to its consumer. Bytes already written
 * form the preface and are excluded from subsequent Buffered/Acked samples.
 * An unread receiver sends stop_code on destruction. Call on the owner loop
 * before sharing the handle. Flow control continues to cover every byte. */
XCAPI(xErrno)     xQuicStreamBeginPayload(xQuicStream stream, uint64_t stop_code);
XCAPI(int64_t)    xQuicStreamId(xQuicStream stream);
XCAPI(xQuicError) xQuicStreamReadError(xQuicStream stream);
XCAPI(xQuicError) xQuicStreamWriteError(xQuicStream stream);
XCAPI(size_t)     xQuicStreamBuffered(xQuicStream stream);
/** Local queue space shared with other streams. A write which returns
 * xErrno_Again registers interest in a subsequent writable notification. */
XCAPI(size_t)   xQuicStreamWriteCapacity(xQuicStream stream);
XCAPI(uint64_t) xQuicStreamAcked(xQuicStream stream);

/** Short reads are allowed. A successful nonempty request with zero bytes
 * read means FIN. Only bytes read or consumed return flow-control credit. */
XCAPI(xErrno) xQuicStreamRead(xQuicStream stream, void *dst, size_t len, size_t *nread);
/** Borrow one contiguous prefix until the next read, consume, stop or loop step. */
XCAPI(xErrno) xQuicStreamPeek(xQuicStream stream, const uint8_t **data, size_t *len);
XCAPI(xErrno) xQuicStreamConsume(xQuicStream stream, size_t len);
/**
 * Advance a protocol parser by len buffered bytes and return credit for
 * consumed bytes. Credit may cover this prefix and any previously advanced
 * bytes that are still outstanding. Pass len = 0 to release deferred credit.
 * Invalid counts leave both the buffer and the receive window unchanged.
 * Stopping or dropping the receiver returns outstanding connection credit.
 */
XCAPI(xErrno) xQuicStreamAdvance(xQuicStream stream, size_t len, size_t consumed);

/** Copy up to len bytes. The caller can immediately reuse its buffer.
 * For nonempty requests, xErrno_Again means both no acceptance and no space. */
XCAPI(xErrno) xQuicStreamWrite(xQuicStream stream, const void *src, size_t len, size_t *nwritten);
/** As above, but retain the accepted immutable prefix without copying.
 * When nwritten is nonzero, release(arg) runs exactly once after the protocol
 * no longer references the bytes. This storage finalizer must not call back
 * into QUIC. No ownership transfers on failure or a zero-byte write. */
XCAPI(xErrno) xQuicStreamWriteRef(xQuicStream stream, const void *src, size_t len,
                                  void (*release)(void *), void *arg, size_t *nwritten);
/** Queue FIN after accepted writes. The other direction is independent. */
XCAPI(xErrno) xQuicStreamFinish(xQuicStream stream);
XCAPI(xErrno) xQuicStreamReset(xQuicStream stream, uint64_t code);
XCAPI(xErrno) xQuicStreamStop(xQuicStream stream, uint64_t code);
/** Finish an open sender and stop an unread receiver before releasing. */
XCAPI(void) xQuicStreamDestroy(xQuicStream stream);

#endif /* XQUIC_QUIC_H */
