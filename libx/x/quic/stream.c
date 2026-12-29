/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "quic_private.h"

#include <stdlib.h>
#include <string.h>

static void queue_send(xQuicStream s) {
  if (xListEmpty(&s->sending)) xListAddTail(&s->conn->sending, &s->sending);
  quic_flush(s->conn);
}

static void unqueue_send(xQuicStream s) {
  xListDel(&s->sending);
  xListInit(&s->sending);
}

static xQuicStream new_stream(xQuicConn c, bool local, bool bidi) {
  xQuicStream s = calloc(1, sizeof(*s));
  if (!s) return NULL;
  s->conn     = c;
  s->local    = local;
  s->bidi     = bidi;
  s->readable = bidi || !local;
  s->writable = bidi || local;
  xIOBufferInit(&s->rx);
  xListInit(&s->sending);
  xListAddTail(&c->streams, &s->link);
  return s;
}

static size_t available(xQuicStream s) {
  xQuicConn c      = s->conn;
  size_t    stream = c->ep->options.stream_send_buffer - s->buffered;
  size_t    total  = c->ep->options.send_buffer - c->buffered;
  return stream < total ? stream : total;
}

static void notify_writer(xQuicStream s) {
  if (s->waiting && available(s)) {
    s->waiting = false;
    quic_notify(s->conn->ep, &s->signal, xQuicEvent_Writable);
  }
}

/* The owner alone updates these counters. Another thread may sample them
 * while the handle is alive, so publish each change with an atomic store. */
static void charge(xQuicStream s, size_t len) {
  xAtomicStore(&s->buffered, s->buffered + len, xAtomicRelaxed);
  xAtomicStore(&s->conn->buffered, s->conn->buffered + len, xAtomicRelaxed);
}

static void refund(xQuicStream s, size_t len) {
  xAtomicStore(&s->buffered, s->buffered - len, xAtomicRelaxed);
  xAtomicStore(&s->conn->buffered, s->conn->buffered - len, xAtomicRelaxed);
}

/* A submitted span must stay at the same address until acknowledged.
 * Charge a partial ACK's whole allocation until its last byte is safe. */
static void release_writes(xQuicStream s, bool all) {
  xQuicConn c        = s->conn;
  bool      was_full = !c->error.status && c->buffered == c->ep->options.send_buffer;
  while (s->head && (all || s->head->end <= s->acked)) {
    QuicWrite *w = s->head;
    s->head      = w->next;
    refund(s, w->len);
    if (w->release) w->release(w->arg);
    free(w);
  }
  if (!s->head) s->tail = s->unsent = NULL;
  if (c->error.status) return;
  if (was_full && c->buffered < c->ep->options.send_buffer) {
    xList *it;
    xListForEach(it, &c->streams) {
      notify_writer(xContainerOf(it, struct xQuicStream_, link));
    }
  } else {
    notify_writer(s);
  }
}

void quic_free_stream(xQuicStream s) {
  quic_observe(&s->signal, NULL, NULL);
  if (s->pending) xListDel(&s->incoming);
  xListDel(&s->link);
  unqueue_send(s);
  release_writes(s, true);
  xIOBufferDeinit(&s->rx);
  free(s);
}

/* A graceful peer shutdown can share a receive batch with the final
 * STREAM frame. Preserve bytes whose FIN has already reached us. */
static bool complete_read(xQuicStream s) {
  const xQuicError *e = &s->conn->error;
  return s->fin_received && e->remote && e->kind == xQuicError_Application && !e->code;
}

void quic_end_streams(xQuicConn c) {
  xList *it, *next;
  xListForEachSafe(it, next, &c->streams) {
    xQuicStream s = xContainerOf(it, struct xQuicStream_, link);
    if (!s->owned) {
      quic_free_stream(s);
      continue;
    }
    s->closed = true;
    unqueue_send(s);
    release_writes(s, true);
    if (!complete_read(s)) xIOBufferReset(&s->rx);
    quic_notify(c->ep, &s->signal, xQuicEvent_Closed);
  }
}

static int stream_open(ngtcp2_conn *quic, int64_t id, void *user) {
  xQuicConn   c = user;
  xQuicStream s = new_stream(c, false, ngtcp2_is_bidi_stream(id));
  if (!s) return NGTCP2_ERR_CALLBACK_FAILURE;
  s->id = id;
  if (ngtcp2_conn_set_stream_user_data(quic, id, s) != 0) {
    quic_free_stream(s);
    return NGTCP2_ERR_CALLBACK_FAILURE;
  }
  s->pending = true;
  xListAddTail(&c->accepted[s->bidi ? xQuicDirection_Bidi : xQuicDirection_Uni], &s->incoming);
  quic_notify(c->ep, &c->signal, xQuicEvent_Readable);
  return 0;
}

static int stream_data(ngtcp2_conn *quic, uint32_t flags, int64_t id, uint64_t offset,
                       const uint8_t *data, size_t len, void *user, void *stream) {
  (void)quic;
  (void)id;
  (void)offset;
  (void)user;
  xQuicStream s = stream;
  if (!s || (flags & NGTCP2_STREAM_DATA_FLAG_0RTT)) return NGTCP2_ERR_CALLBACK_FAILURE;
  if (len && xIOBufferAppend(&s->rx, data, len) != xErrno_Ok) return NGTCP2_ERR_CALLBACK_FAILURE;
  if (flags & NGTCP2_STREAM_DATA_FLAG_FIN) s->fin_received = true;
  quic_notify(s->conn->ep, &s->signal, xQuicEvent_Readable);
  return 0;
}

static int stream_acked(ngtcp2_conn *quic, int64_t id, uint64_t offset, uint64_t len, void *user,
                        void *stream) {
  (void)quic;
  (void)id;
  (void)user;
  xQuicStream s = stream;
  xAtomicStore(&s->acked, offset + len, xAtomicRelaxed);
  release_writes(s, false);
  quic_notify(s->conn->ep, &s->signal, xQuicEvent_Acked);
  return 0;
}

/* ngtcp2 returns credit for bytes never delivered to stream_data. We own
 * only the bytes already delivered and still waiting for the application. */
static void discard_received(xQuicStream s) {
  size_t unread = xIOBufferLen(&s->rx) + s->uncredited;
  if (unread && s->conn->quic) ngtcp2_conn_extend_max_offset(s->conn->quic, unread);
  s->uncredited = 0;
  xIOBufferReset(&s->rx);
}

static void stream_error(xQuicStream s, xQuicErrorKind kind, uint64_t code, bool remote) {
  bool        read  = remote ? kind == xQuicError_Reset : kind == xQuicError_Stopped;
  xQuicError *error = read ? &s->read_error : &s->write_error;
  if (error->status) return;
  error->status = xErrno_InvalidState;
  error->kind   = kind;
  error->code   = code;
  error->remote = remote;
  if (read) {
    discard_received(s);
  } else {
    /* Both callers have shut down the protocol's send side. It has
     * discarded unacknowledged data, even if the peer is still writing. */
    unqueue_send(s);
    s->waiting = false;
    release_writes(s, true);
  }
  quic_notify(s->conn->ep, &s->signal, read ? xQuicEvent_Readable : xQuicEvent_Writable);
}

static int stream_reset(ngtcp2_conn *quic, int64_t id, uint64_t final_size, uint64_t code,
                        void *user, void *stream) {
  (void)quic;
  (void)id;
  (void)final_size;
  (void)user;
  stream_error(stream, xQuicError_Reset, code, true);
  return 0;
}

static int stop_sending(ngtcp2_conn *quic, int64_t id, uint64_t code, void *user, void *stream) {
  (void)user;
  /* The STOP_SENDING callback runs before ngtcp2 discards its send
   * queue. Explicitly shut it down before returning borrowed buffers. */
  if (ngtcp2_conn_shutdown_stream_write(quic, 0, id, code) != 0) return NGTCP2_ERR_CALLBACK_FAILURE;
  stream_error(stream, xQuicError_Stopped, code, true);
  return 0;
}

/* Keep a peer stream charged to MAX_STREAMS until BOTH the protocol and
 * the accept queue have finished with it. This also bounds empty FINs. */
static void return_stream_credit(xQuicStream s) {
  if (s->bidi)
    ngtcp2_conn_extend_max_streams_bidi(s->conn->quic, 1);
  else
    ngtcp2_conn_extend_max_streams_uni(s->conn->quic, 1);
  quic_flush(s->conn);
}

static int stream_close(ngtcp2_conn *quic, uint32_t flags, int64_t id, uint64_t code, void *user,
                        void *stream) {
  (void)quic;
  (void)flags;
  (void)id;
  (void)code;
  (void)user;
  xQuicStream s = stream;
  s->closed     = true;
  unqueue_send(s);
  release_writes(s, true);
  if (!s->local && !s->pending) return_stream_credit(s);
  if (!s->owned && !s->pending)
    quic_free_stream(s);
  else
    quic_notify(s->conn->ep, &s->signal, xQuicEvent_Closed);
  return 0;
}

static int streams_available(ngtcp2_conn *quic, uint64_t max_streams, void *user) {
  (void)quic;
  (void)max_streams;
  xQuicConn c = user;
  quic_notify(c->ep, &c->signal, xQuicEvent_Writable);
  return 0;
}

void quic_stream_callbacks(ngtcp2_callbacks *callbacks) {
  callbacks->stream_open                   = stream_open;
  callbacks->stream_close                  = stream_close;
  callbacks->recv_stream_data              = stream_data;
  callbacks->acked_stream_data_offset      = stream_acked;
  callbacks->stream_reset                  = stream_reset;
  callbacks->recv_stop_sending             = stop_sending;
  callbacks->extend_max_local_streams_bidi = streams_available;
  callbacks->extend_max_local_streams_uni  = streams_available;
}

static xErrno check_direction(xQuicConn c, xQuicDirection dir, xQuicStream *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  if (dir != xQuicDirection_Bidi && dir != xQuicDirection_Uni) return xErrno_InvalidArg;
  return xQuicConnStatus(c);
}

xErrno xQuicConnOpen(xQuicConn c, xQuicDirection dir, xQuicStream *out) {
  xErrno err = check_direction(c, dir, out);
  if (err) return err;
  xQuicStream s = new_stream(c, true, dir == xQuicDirection_Bidi);
  if (!s) return xErrno_NoMemory;
  int rv = s->bidi ? ngtcp2_conn_open_bidi_stream(c->quic, &s->id, s)
                   : ngtcp2_conn_open_uni_stream(c->quic, &s->id, s);
  if (rv) {
    quic_free_stream(s);
    if (rv == NGTCP2_ERR_STREAM_ID_BLOCKED) return xErrno_Again;
    quic_fail(c, rv);
    return c->error.status;
  }
  ++c->users;
  s->owned = true;
  *out     = s;
  return xErrno_Ok;
}

xErrno xQuicConnAccept(xQuicConn c, xQuicDirection dir, xQuicStream *out) {
  xErrno err = check_direction(c, dir, out);
  if (err) return err;
  xList *queue = &c->accepted[dir];
  if (xListEmpty(queue)) return xErrno_Again;
  xQuicStream s = xContainerOf(queue->next, struct xQuicStream_, incoming);
  xListDel(&s->incoming);
  s->pending = false;
  s->owned   = true;
  ++c->users;
  if (s->closed) return_stream_credit(s);
  *out = s;
  return xErrno_Ok;
}

void xQuicStreamSetNotify(xQuicStream s, xQuicNotifyFunc fn, void *arg) {
  if (s) quic_observe(&s->signal, fn, arg);
}

xErrno xQuicStreamSetGroup(xQuicStream s, uint64_t group) {
  if (!s) return xErrno_InvalidArg;
  xErrno err = xQuicConnStatus(s->conn);
  if (err) return err;
  s->group = group;
  return xErrno_Ok;
}

xErrno xQuicStreamBeginPayload(xQuicStream s, uint64_t stop_code) {
  if (!s || stop_code > NGTCP2_MAX_VARINT) return xErrno_InvalidArg;
  xErrno err = xQuicConnStatus(s->conn);
  if (err) return err;
  s->payload_start = s->written;
  s->stop_code     = stop_code;
  return xErrno_Ok;
}

int64_t xQuicStreamId(xQuicStream s) {
  return s ? s->id : -1;
}

size_t xQuicStreamBuffered(xQuicStream s) {
  if (!s) return 0;
  size_t retained = xAtomicLoad(&s->buffered, xAtomicRelaxed);
  if (!s->payload_start || !retained) return retained;
  /* Retained writes form a suffix, even when a partial ACK still pins an
   * entire allocation. Intersect that suffix with the payload range. */
  uint64_t payload = xAtomicLoad(&s->written, xAtomicRelaxed) - s->payload_start;
  return payload < retained ? (size_t)payload : retained;
}

uint64_t xQuicStreamAcked(xQuicStream s) {
  if (!s) return 0;
  uint64_t acked = xAtomicLoad(&s->acked, xAtomicRelaxed);
  return acked > s->payload_start ? acked - s->payload_start : 0;
}

xQuicError xQuicStreamReadError(xQuicStream s) {
  return s && (s->read_error.status || complete_read(s)) ? s->read_error
                                                         : xQuicConnError(s ? s->conn : NULL);
}

xQuicError xQuicStreamWriteError(xQuicStream s) {
  return s && s->write_error.status ? s->write_error : xQuicConnError(s ? s->conn : NULL);
}

static xErrno check_stream(xQuicStream s, bool read) {
  if (!s || !(read ? s->readable : s->writable)) return xErrno_InvalidArg;
  if (read && complete_read(s)) return s->read_error.status;
  xErrno err = xQuicConnStatus(s->conn);
  if (err) return err;
  if (read) return s->read_error.status;
  return s->finishing || s->closed ? xErrno_InvalidState : s->write_error.status;
}

size_t xQuicStreamWriteCapacity(xQuicStream s) {
  return check_stream(s, false) == xErrno_Ok ? available(s) : 0;
}

xErrno xQuicStreamPeek(xQuicStream s, const uint8_t **data, size_t *len) {
  if (!data || !len) return xErrno_InvalidArg;
  *data      = NULL;
  *len       = 0;
  xErrno err = check_stream(s, true);
  if (err) return err;
  struct iovec iov;
  if (!xIOBufferReadIov(&s->rx, &iov, 1)) return s->fin_received ? xErrno_Ok : xErrno_Again;
  *data = iov.iov_base;
  *len  = iov.iov_len;
  return xErrno_Ok;
}

static void consumed(xQuicStream s, size_t len) {
  xQuicConn c = s->conn;
  if (!c->quic) return;
  ngtcp2_conn_extend_max_offset(c->quic, len);
  if (!s->fin_received) {
    int rv = ngtcp2_conn_extend_max_stream_offset(c->quic, s->id, len);
    if (rv) {
      quic_fail(c, rv);
      return;
    }
  }
  quic_flush(c);
}

xErrno xQuicStreamConsume(xQuicStream s, size_t len) {
  return xQuicStreamAdvance(s, len, len);
}

xErrno xQuicStreamAdvance(xQuicStream s, size_t len, size_t credit) {
  xErrno err = check_stream(s, true);
  if (err) return err;
  if (len > xIOBufferLen(&s->rx) || len > SIZE_MAX - s->uncredited || credit > s->uncredited + len)
    return xErrno_InvalidArg;
  s->uncredited += len;
  s->uncredited -= credit;
  if (len) xIOBufferConsume(&s->rx, len);
  if (credit) consumed(s, credit);
  return xErrno_Ok;
}

xErrno xQuicStreamRead(xQuicStream s, void *dst, size_t len, size_t *nread) {
  if (!nread) return xErrno_InvalidArg;
  *nread = 0;
  if (!dst && len) return xErrno_InvalidArg;
  xErrno err = check_stream(s, true);
  if (err || !len) return err;
  *nread = xIOBufferRead(&s->rx, dst, len);
  if (!*nread) return s->fin_received ? xErrno_Ok : xErrno_Again;
  consumed(s, *nread);
  return xErrno_Ok;
}

static xErrno write_data(xQuicStream s, const void *src, size_t len, void (*release)(void *),
                         void *arg, size_t *nwritten) {
  if (!nwritten) return xErrno_InvalidArg;
  *nwritten = 0;
  if (!src && len) return xErrno_InvalidArg;
  xErrno err = check_stream(s, false);
  if (err || !len) return err;
  size_t room = available(s);
  if (!room) {
    s->waiting = true;
    return xErrno_Again;
  }
  if (len > room) len = room;
  if (len > NGTCP2_MAX_VARINT - s->written || len > SIZE_MAX - sizeof(QuicWrite))
    return xErrno_InvalidArg;
  QuicWrite *w = malloc(sizeof(*w) + (release ? 0 : len));
  if (!w) return xErrno_NoMemory;
  w->next    = NULL;
  w->data    = release ? src : memcpy(w + 1, src, len);
  w->len     = len;
  w->sent    = 0;
  w->end     = s->written + len;
  w->release = release;
  w->arg     = arg;
  if (s->tail)
    s->tail->next = w;
  else
    s->head = w;
  if (!s->unsent) s->unsent = w;
  s->tail = w;
  charge(s, len);
  xAtomicStore(&s->written, w->end, xAtomicRelaxed);
  *nwritten = len;
  queue_send(s);
  return xErrno_Ok;
}

xErrno xQuicStreamWrite(xQuicStream s, const void *src, size_t len, size_t *nwritten) {
  return write_data(s, src, len, NULL, NULL, nwritten);
}

xErrno xQuicStreamWriteRef(xQuicStream s, const void *src, size_t len, void (*release)(void *),
                           void *arg, size_t *nwritten) {
  if (!release) {
    if (nwritten) *nwritten = 0;
    return xErrno_InvalidArg;
  }
  return write_data(s, src, len, release, arg, nwritten);
}

xErrno xQuicStreamFinish(xQuicStream s) {
  xErrno err = check_stream(s, false);
  if (err) return err;
  s->finishing = true;
  queue_send(s);
  quic_notify(s->conn->ep, &s->signal, xQuicEvent_Writable);
  return xErrno_Ok;
}

static xErrno shutdown_stream(xQuicStream s, uint64_t code, bool read, bool write) {
  xQuicConn c = s->conn;
  if (!c->quic) return c->error.status;
  int rv;
  if (read && write)
    rv = ngtcp2_conn_shutdown_stream(c->quic, 0, s->id, code);
  else if (read)
    rv = ngtcp2_conn_shutdown_stream_read(c->quic, 0, s->id, code);
  else
    rv = ngtcp2_conn_shutdown_stream_write(c->quic, 0, s->id, code);
  if (rv) {
    quic_fail(c, rv);
    return c->error.status;
  }
  /* ngtcp2 retains the stream until acknowledgement. Publish both errors
   * before dispatching any queued notifications to the application. */
  if (read) stream_error(s, xQuicError_Stopped, code, false);
  if (write) stream_error(s, xQuicError_Reset, code, false);
  quic_flush(c);
  return xErrno_Ok;
}

static xErrno shutdown_side(xQuicStream s, uint64_t code, bool read) {
  if (code > NGTCP2_MAX_VARINT) return xErrno_InvalidArg;
  xErrno err = check_stream(s, read);
  return err ? err : shutdown_stream(s, code, read, !read);
}

xErrno xQuicStreamReset(xQuicStream s, uint64_t code) {
  return shutdown_side(s, code, false);
}

xErrno xQuicStreamStop(xQuicStream s, uint64_t code) {
  return shutdown_side(s, code, true);
}

xErrno xQuicConnAbortGroup(xQuicConn c, uint64_t group, uint64_t code) {
  if (!group || code > NGTCP2_MAX_VARINT) return xErrno_InvalidArg;
  xErrno err = xQuicConnStatus(c);
  if (err) return err;
  xList *it, *next;
  xListForEachSafe(it, next, &c->streams) {
    xQuicStream s = xContainerOf(it, struct xQuicStream_, link);
    if (s->group != group || s->closed) continue;
    /* Keep received bytes through FIN. A locally queued FIN can still
     * have a flow-controlled tail, even after its owner dropped it. */
    bool read = s->readable && !s->fin_received && !s->read_error.status;
    bool write =
      s->writable && !s->write_error.status && (!s->finishing || !xListEmpty(&s->sending));
    if (!read && !write) continue;
    err = shutdown_stream(s, code, read, write);
    /* A protocol failure tears down all unowned streams, including next. */
    if (err) return err;
  }
  return xErrno_Ok;
}

void xQuicStreamDestroy(xQuicStream s) {
  if (!s) return;
  xQuicConn c      = s->conn;
  bool      rebind = quic_enter(c->ep);
  quic_observe(&s->signal, NULL, NULL);
  if (s->readable && !s->read_error.status && !c->error.status) {
    if (s->fin_received) {
      discard_received(s);
      quic_flush(c);
    } else {
      xQuicStreamStop(s, s->stop_code);
    }
  }
  if (s->writable && !s->finishing && !s->write_error.status) xQuicStreamFinish(s);
  --c->users;
  s->owned = false;
  if (s->closed) quic_free_stream(s);
  quic_release(c);
  if (rebind) xEventLoopLeave();
}

/* Offer multiple adjacent writes without coalescing their backing stores.
 * Even a zero-byte FIN has to be accepted explicitly by ngtcp2. */
static ngtcp2_ssize write_stream(xQuicStream s, uint64_t now) {
  xQuicConn  c = s->conn;
  ngtcp2_vec vec[16];
  size_t     count = 0;
  QuicWrite *w     = s->unsent;
  while (w && count < sizeof(vec) / sizeof(*vec)) {
    vec[count].base  = (uint8_t *)w->data + w->sent;
    vec[count++].len = w->len - w->sent;
    w                = w->next;
  }
  uint32_t     flags = !w && s->finishing ? NGTCP2_WRITE_STREAM_FLAG_FIN : 0;
  ngtcp2_ssize used  = -1;
  ngtcp2_ssize n =
    ngtcp2_conn_writev_stream(c->quic, &c->path.path, NULL, c->packet, sizeof(c->packet), &used,
                              flags, s->id, vec, count, now);
  if (n <= 0 || used < 0) return n;
  size_t remaining = (size_t)used;
  while (remaining) {
    w           = s->unsent;
    size_t left = w->len - w->sent;
    if (remaining < left) {
      w->sent += remaining;
      break;
    }
    remaining -= left;
    s->unsent = w->next;
  }
  if (!s->unsent) unqueue_send(s);
  return n;
}

ngtcp2_ssize quic_write_packet(xQuicConn c, uint64_t now) {
  /* The DATAGRAM queue takes one turn alongside each stream. Skip
   * flow-controlled senders so the other senders can still progress. */
  xList *last = c->sending.prev;
  while (!xListEmpty(&c->sending)) {
    xList *item = c->sending.next;
    xListDel(item);
    xListAddTail(&c->sending, item);
    if (item == &c->datagram_sender) {
      ngtcp2_ssize n = quic_write_datagram(c, now);
      if (n || c->datagram_tx->count) return n;
    } else {
      xQuicStream s = xContainerOf(item, struct xQuicStream_, sending);
      if (!s->unsent || (ngtcp2_conn_get_max_data_left2(c->quic) &&
                         ngtcp2_conn_get_max_stream_data_left2(c->quic, s->id))) {
        ngtcp2_ssize n = write_stream(s, now);
        if (n != NGTCP2_ERR_STREAM_DATA_BLOCKED) return n;
      }
    }
    if (item == last) break;
  }
  return ngtcp2_conn_write_pkt(c->quic, &c->path.path, NULL, c->packet, sizeof(c->packet), now);
}
