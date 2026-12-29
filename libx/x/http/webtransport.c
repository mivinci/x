/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "webtransport_private.h"

#include <stdlib.h>
#include <string.h>

#include <x/base/time.h>

/* The current QUIC backend sends at most 1452 bytes per UDP packet. */
enum {
  WT_PACKET = 1500
};

struct xWtIncoming {
  xWtIncoming *next;
  uint64_t     id;
  xQuicStream  stream;
};

struct xWebTransport_ {
  xWtPeer        *peer;
  xEventLoop      loop;
  uint64_t        id;
  unsigned        refs;
  xQuicNotifyFunc notify;
  void           *arg;
  unsigned        events;
  bool            posted;
  bool            ready;
  bool            remote_end;
  xQuicError      error;
  xWtInput        input;
  xQuicStream     opening[2];
  size_t          written[2];
};

/* nghttp3 has no application SETTINGS extension point. Extend the first
 * SETTINGS in place once, before binding any other output stream. nghttp3
 * owns only the original offsets, QUIC owns a copy of the extended frame. */
int xWtBindControl(xWtPeer *peer, xQuicStream control) {
  peer->control_id = xQuicStreamId(control);
  int rc           = nghttp3_conn_bind_control_stream(peer->h3, peer->control_id);
  if (rc) return rc;
  nghttp3_vec   vec[8];
  int64_t       id;
  int           fin;
  nghttp3_ssize count = nghttp3_conn_writev_stream(peer->h3, &id, &fin, vec, 8);
  if (count < 0) return (int)count;
  if (!count || fin || id != peer->control_id) return NGHTTP3_ERR_INVALID_STATE;
  uint8_t buf[X_WT_MAX_SETTINGS];
  size_t  len = 0;
  for (nghttp3_ssize i = 0; i < count; ++i) {
    if (vec[i].len > sizeof(buf) - len) return NGHTTP3_ERR_INVALID_STATE;
    memcpy(buf + len, vec[i].base, vec[i].len);
    len += vec[i].len;
  }
  size_t total = xWtSettingsAppend(buf, len, sizeof(buf));
  size_t sent;
  if (total <= len || xQuicStreamWrite(control, buf, total, &sent) || sent != total)
    return NGHTTP3_ERR_INVALID_STATE;
  peer->settings_extra = total - len;
  return nghttp3_conn_add_write_offset(peer->h3, id, len);
}

uint64_t xWtAckOffset(const xWtPeer *peer, xQuicStream stream) {
  uint64_t ack = xQuicStreamAcked(stream);
  if (xQuicStreamId(stream) != peer->control_id) return ack;
  return ack > peer->settings_extra ? ack - peer->settings_extra : 0;
}

static void release(xWebTransport s) {
  if (!--s->refs) free(s);
}

static void deliver(void *arg) {
  xWebTransport s      = arg;
  unsigned      events = s->events;
  s->posted            = false;
  s->events            = 0;
  if (s->notify && events) s->notify(s->arg, events);
  release(s);
}

static void cancel_delivery(void *arg) {
  xWebTransport s = arg;
  s->events       = xQuicEvent_Closed;
  deliver(s);
}

/* Keep the payload in the QUIC ring until the consumer has enough space.
 * Unassociated messages may be dropped, but an invalid quarter stream ID
 * is a connection error (RFC 9297 section 2.1). */
static xErrno next_datagram(xWtPeer *peer, const uint8_t **data, size_t *len) {
  for (;;) {
    xErrno err = xQuicConnPeekDatagram(peer->quic, data, len);
    if (err) return err;
    uint64_t id;
    int      prefix = xWtDatagramRead(*data, *len, &id);
    if (prefix <= 0) {
      xQuicConnClose(peer->quic, X_WT_DATAGRAM_ERROR, NULL);
      return xErrno_InvalidState;
    }
    if (peer->session && id == peer->session->id && !peer->session->error.status) {
      *data += prefix;
      *len -= (size_t)prefix;
      return xErrno_Ok;
    }
    xQuicConnConsumeDatagram(peer->quic);
    if (peer->unassociated) peer->unassociated(peer, id);
  }
}

void xWtSignal(xWtPeer *peer, unsigned events) {
  if (events & xQuicEvent_Datagram) {
    const uint8_t *data;
    size_t         len;
    if (next_datagram(peer, &data, &len)) events &= ~xQuicEvent_Datagram;
  }
  xWebTransport s = peer->session;
  if (!s || !s->notify || !events) return;
  s->events |= events;
  if (s->posted) return;
  /* A CLOSE can originate under an application's gate or in an nghttp3
   * callback. Always leave the driver before waking observers. */
  ++s->refs;
  s->posted = true;
  if (xEventLoopPostManaged(s->loop, deliver, s, cancel_delivery) != xErrno_Ok) {
    s->posted = false;
    release(s);
  }
}

void xWebTransportSetNotify(xWebTransport s, xQuicNotifyFunc fn, void *arg) {
  if (!s) return;
  s->events = 0;
  s->notify = fn;
  s->arg    = arg;
}

static void reject_stream(xQuicStream stream, uint64_t code) {
  if (!(xQuicStreamId(stream) & 2)) xQuicStreamReset(stream, code);
  xQuicStreamStop(stream, code);
  xQuicStreamDestroy(stream);
}

/* Only streams with this CONNECT id can survive admission. A bounded
 * queue also covers fully received empty streams which have returned
 * MAX_STREAMS credit before the application gets a chance to run. */
static void prune(xWtPeer *peer, uint64_t keep) {
  for (int dir = 0; dir < 2; ++dir) {
    xWtIncoming **link = &peer->head[dir];
    peer->tail[dir]    = NULL;
    while (*link) {
      xWtIncoming *item = *link;
      if (item->id == keep) {
        peer->tail[dir] = item;
        link            = &item->next;
      } else {
        *link = item->next;
        --peer->pending;
        reject_stream(item->stream, X_WT_SESSION_GONE);
        free(item);
      }
    }
  }
}

static void incoming(xWtPeer *peer, xQuicStream stream, bool uni, uint64_t id) {
  xQuicStreamSetNotify(stream, NULL, NULL);
  xWebTransport s = peer->session;
  if (s && (s->id != id || s->error.status)) {
    reject_stream(stream, X_WT_SESSION_GONE);
    return;
  }
  xWtIncoming *item = peer->pending < X_WT_PENDING ? malloc(sizeof(*item)) : NULL;
  if (!item) {
    reject_stream(stream, X_WT_BUFFERED_STREAM_REJECTED);
    return;
  }
  *item        = (xWtIncoming){.stream = stream, .id = id};
  unsigned dir = uni ? xQuicDirection_Uni : xQuicDirection_Bidi;
  if (peer->tail[dir])
    peer->tail[dir]->next = item;
  else
    peer->head[dir] = item;
  peer->tail[dir] = item;
  ++peer->pending;
  xWtSignal(peer, xQuicEvent_Readable);
}

int xWtClassify(xWtPeer *peer, xWtProbe *probe, xQuicStream stream) {
  bool uni = (xQuicStreamId(stream) & 2) != 0;
  for (;;) {
    const uint8_t *buf;
    size_t         len;
    xErrno         err = xQuicStreamPeek(stream, &buf, &len);
    if (err == xErrno_Again) return X_WT_MORE;
    if (err) {
      /* RESET can overtake the prefix. With one active session, a mapped
       * application code unambiguously identifies an application stream. */
      xQuicError reset = xQuicStreamReadError(stream);
      uint32_t   code;
      if (peer->session && reset.kind == xQuicError_Reset && reset.remote &&
          xWtErrorDecode(reset.code, &code))
        incoming(peer, stream, uni, peer->session->id);
      else
        xQuicStreamDestroy(stream);
      return 1;
    }
    size_t take = sizeof(probe->bytes) - probe->len;
    if (take > len) take = len;
    if (take) memcpy(probe->bytes + probe->len, buf, take);
    uint64_t id;
    size_t   available = probe->len + take;
    int      n         = xWtStreamRead(probe->bytes, available, uni, &id);
    if (n == X_WT_OTHER) {
      uint64_t type;
      size_t   width    = xWtVarintRead(probe->bytes, available, &type);
      probe->control    = uni && type == 0;
      probe->skip       = probe->control ? (uint8_t)(width - probe->len) : 0;
      probe->classified = true;
      return X_WT_OTHER;
    }
    if (n == X_WT_INVALID) return NGHTTP3_ERR_H3_ID_ERROR;
    if (!len) {
      reject_stream(stream, NGHTTP3_H3_STREAM_CREATION_ERROR);
      return 1;
    }
    if (n > 0) {
      if (xQuicStreamAdvance(stream, (size_t)n - probe->len, (size_t)n))
        return NGHTTP3_ERR_CALLBACK_FAILURE;
      incoming(peer, stream, uni, id);
      return 1;
    }
    /* The type or session id crosses a receive block. Defer credit until
     * its owner is known. Ordinary HTTP/3 will replay just this prefix. */
    if (!take || xQuicStreamAdvance(stream, take, 0)) return NGHTTP3_ERR_CALLBACK_FAILURE;
    probe->len += (uint8_t)take;
  }
}

int xWtReadH3(xWtPeer *peer, xWtProbe *probe, xQuicStream stream, const uint8_t *buf, size_t len) {
  int64_t id     = xQuicStreamId(stream);
  size_t  credit = 0;
  if (probe->len) {
    nghttp3_ssize n =
      nghttp3_conn_read_stream2(peer->h3, id, probe->bytes, probe->len, 0, xMonoNs());
    if (n < 0) return (int)n;
    credit     = (size_t)n;
    probe->len = 0;
  }
  if (probe->control && !peer->settings.done) {
    if (len < probe->skip || !len ||
        xWtSettingsRead(&peer->settings, buf + probe->skip, len - probe->skip) < 0 ||
        (peer->settings.webtransport && !peer->settings.datagram))
      return NGHTTP3_ERR_H3_SETTINGS_ERROR;
    probe->skip = 0;
  }
  nghttp3_ssize consumed = nghttp3_conn_read_stream2(peer->h3, id, buf, len, !len, xMonoNs());
  if (consumed < 0) return (int)consumed;
  if (xQuicStreamAdvance(stream, len, credit + (size_t)consumed))
    return NGHTTP3_ERR_CALLBACK_FAILURE;
  return 0;
}

xWebTransport xWtAttach(xWtPeer *peer, uint64_t id) {
  if (peer->session || !xWtValidSessionId(id)) return NULL;
  xWebTransport s = calloc(1, sizeof(*s));
  if (!s) return NULL;
  s->loop       = xEventLoopCurrent();
  s->peer       = peer;
  s->id         = id;
  s->refs       = 2;
  peer->session = s;
  prune(peer, id);
  return s;
}

uint64_t xWtSessionId(const xWtPeer *peer) {
  return peer->session ? peer->session->id : UINT64_MAX;
}

void xWtReady(xWtPeer *peer) {
  peer->session->ready = true;
  xWtSignal(peer, xQuicEvent_Connected | xQuicEvent_Readable | xQuicEvent_Datagram);
}

xErrno xWebTransportStatus(xWebTransport s) {
  if (!s) return xErrno_InvalidArg;
  if (s->error.status) return s->error.status;
  if (s->loop != xEventLoopCurrent()) return xErrno_InvalidContext;
  return s->ready ? xErrno_Ok : xErrno_Again;
}

xQuicError xWebTransportError(xWebTransport s) {
  return s ? s->error : (xQuicError){.status = xErrno_InvalidArg, .kind = xQuicError_Local};
}

const char *xWebTransportCloseReason(xWebTransport s, size_t *len) {
  if (len) *len = s && s->input.parser.closed ? s->input.parser.reason_len : 0;
  return s && s->input.parser.closed ? s->input.parser.reason : NULL;
}

static void terminate(xWtPeer *peer, xQuicError error) {
  xWebTransport s = peer->session;
  if (!s || s->error.status) return;
  s->error = error;
  if (!s->error.status) s->error.status = xErrno_InvalidState;
  if (peer->quic) xQuicConnAbortGroup(peer->quic, s->id + 1, X_WT_SESSION_GONE);
  for (int i = 0; i < 2; ++i) {
    xQuicStreamDestroy(s->opening[i]);
    s->opening[i] = NULL;
  }
  prune(peer, UINT64_MAX);
  xWtSignal(peer, xQuicEvent_Closed);
}

void xWtDetach(xWtPeer *peer, xQuicError error) {
  xWebTransport s = peer->session;
  if (!s) {
    prune(peer, UINT64_MAX);
    return;
  }
  terminate(peer, error);
  peer->session = NULL;
  s->peer       = NULL;
  release(s);
}

static xQuicError close_error(const xWtCapsuleParser *capsules, bool remote) {
  xQuicError error = {.status = xErrno_InvalidState,
                      .kind   = xQuicError_Application,
                      .remote = remote,
                      .code   = capsules->code};
  size_t     len   = capsules->reason_len;
  if (len >= sizeof(error.reason)) {
    len = sizeof(error.reason) - 1;
    while ((capsules->reason[len] & 0xc0) == 0x80)
      --len;
  }
  error.reason_len = len;
  memcpy(error.reason, capsules->reason, len);
  return error;
}

bool xWtFeed(xWtInput *input, const uint8_t *buf, size_t len) {
  while (len) {
    size_t used;
    int    rc = xWtCapsuleRead(&input->parser, buf, len, &used);
    if (rc == X_WT_INVALID) return false;
    if (rc == X_WT_DRAIN) input->draining = true;
    buf += used;
    len -= used;
  }
  return true;
}

void xWtResumeInput(xWtPeer *peer, const xWtInput *early) {
  peer->session->input = *early;
}

bool xWtCapsules(xWtPeer *peer, const uint8_t *buf, size_t len, bool fin) {
  xWebTransport s = peer->session;
  if (!s || s->error.status) return true;
  bool draining = s->input.draining;
  if (!xWtFeed(&s->input, buf, len)) return false;
  if (fin && !xWtCapsuleFinish(&s->input.parser)) return false;
  s->remote_end = fin || s->input.parser.closed;
  if (!draining && s->input.draining) xWtSignal(peer, xQuicEvent_Writable);
  return true;
}

void xWtDispatch(xWtPeer *peer) {
  xWebTransport s = peer->session;
  if (!s || s->error.status || !s->remote_end) return;
  terminate(peer, close_error(&s->input.parser, true));
  peer->shutdown(peer, NULL, 0);
}

xErrno xWebTransportClose(xWebTransport s, uint32_t code, const char *reason, size_t len) {
  if (!s) return xErrno_InvalidArg;
  if (s->error.status) return xErrno_Ok;
  if (s->loop != xEventLoopCurrent()) return xErrno_InvalidContext;
  uint8_t buf[X_WT_MAX_CLOSE];
  size_t  n = xWtCloseWrite(buf, sizeof(buf), code, reason, len);
  if (!n) return xErrno_InvalidArg;
  xWtPeer          *peer     = s->peer;
  xWtCapsuleParser *capsules = &s->input.parser;
  capsules->closed           = true;
  capsules->code             = code;
  capsules->reason_len       = len;
  if (len) memcpy(capsules->reason, reason, len);
  terminate(peer, close_error(capsules, false));
  return peer->shutdown(peer, buf, n);
}

void xWebTransportDestroy(xWebTransport s) {
  if (!s) return;
  xWebTransportSetNotify(s, NULL, NULL);
  xWebTransportClose(s, 0, NULL, 0);
  release(s);
}

uint64_t xWebTransportStreamCode(uint32_t code) {
  return xWtErrorEncode(code);
}

bool xWebTransportApplicationCode(uint64_t wire, uint32_t *code) {
  return code && xWtErrorDecode(wire, code);
}

static xErrno check_direction(xWebTransport s, xQuicDirection dir, xQuicStream *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  if (dir != xQuicDirection_Bidi && dir != xQuicDirection_Uni) return xErrno_InvalidArg;
  return xWebTransportStatus(s);
}

xErrno xWebTransportAcceptStream(xWebTransport s, xQuicDirection dir, xQuicStream *out) {
  xErrno err = check_direction(s, dir, out);
  if (err) return err;
  xWtPeer     *peer = s->peer;
  xWtIncoming *item = peer->head[dir];
  if (!item) return xErrno_Again;
  peer->head[dir] = item->next;
  if (!item->next) peer->tail[dir] = NULL;
  --peer->pending;
  err = xQuicStreamSetGroup(item->stream, s->id + 1);
  if (!err) err = xQuicStreamBeginPayload(item->stream, xWtErrorEncode(0));
  if (err)
    xQuicStreamDestroy(item->stream);
  else
    *out = item->stream;
  free(item);
  return err;
}

static void prefix_ready(void *arg, unsigned events) {
  if (events & (xQuicEvent_Writable | xQuicEvent_Closed)) xWtSignal(arg, xQuicEvent_Writable);
}

xErrno xWebTransportOpen(xWebTransport s, xQuicDirection dir, xQuicStream *out) {
  xErrno err = check_direction(s, dir, out);
  if (err) return err;
  if (s->input.draining) return xErrno_InvalidState;
  xQuicStream stream = s->opening[dir];
  if (!stream) {
    err = xQuicConnOpen(s->peer->quic, dir, &stream);
    if (err) return err;
    err = xQuicStreamSetGroup(stream, s->id + 1);
    if (err) {
      xQuicStreamDestroy(stream);
      return err;
    }
    s->opening[dir] = stream;
    xQuicStreamSetNotify(stream, prefix_ready, s->peer);
  }
  /* A full connection send buffer can split even a ten-byte prefix. Keep
   * that stream for the next open instead of burning more stream credit. */
  uint8_t prefix[X_WT_MAX_STREAM_PREFIX];
  size_t  len = xWtStreamWrite(prefix, dir == xQuicDirection_Uni, s->id);
  while (s->written[dir] < len) {
    size_t n;
    size_t pos = s->written[dir];
    err        = xQuicStreamWrite(stream, prefix + pos, len - pos, &n);
    if (err == xErrno_Again) return err;
    if (err) break;
    s->written[dir] += n;
  }
  s->opening[dir] = NULL;
  s->written[dir] = 0;
  xQuicStreamSetNotify(stream, NULL, NULL);
  if (!err) err = xQuicStreamBeginPayload(stream, xWtErrorEncode(0));
  if (err) {
    xQuicStreamDestroy(stream);
    return err;
  }
  *out = stream;
  return xErrno_Ok;
}

size_t xWebTransportMaxDatagramSize(xWebTransport s) {
  if (xWebTransportStatus(s)) return 0;
  uint8_t prefix[8];
  size_t  n   = xWtDatagramWrite(prefix, s->id);
  size_t  max = xQuicConnMaxDatagramSize(s->peer->quic);
  if (max > WT_PACKET) max = WT_PACKET;
  return max > n ? max - n : 0;
}

xErrno xWebTransportSendDatagram(xWebTransport s, const void *src, size_t len) {
  xErrno err = xWebTransportStatus(s);
  if (err) return err;
  uint8_t buf[WT_PACKET];
  size_t  n = xWtDatagramWrite(buf, s->id);
  if ((!src && len) || len > sizeof(buf) - n) return xErrno_InvalidArg;
  if (len) memcpy(buf + n, src, len);
  return xQuicConnSendDatagram(s->peer->quic, buf, n + len);
}

xErrno xWebTransportRecvDatagram(xWebTransport s, void *dst, size_t len, size_t *nread) {
  if (!nread || (!dst && len)) return xErrno_InvalidArg;
  *nread     = 0;
  xErrno err = xWebTransportStatus(s);
  if (err) return err;
  const uint8_t *data;
  size_t         size;
  err = next_datagram(s->peer, &data, &size);
  if (err) return err;
  *nread = size;
  if (len < size) return xErrno_InvalidArg;
  if (size) memcpy(dst, data, size);
  return xQuicConnConsumeDatagram(s->peer->quic);
}
