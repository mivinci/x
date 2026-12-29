/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "quic_private.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/rand.h>

static xErrno add_route(xQuicConn c, const ngtcp2_cid *cid, QuicRoute *reservation) {
  if (xMapGet(c->ep->routes, cid)) return xErrno_AlreadyExists;
  /* Keep the original key address stable when claiming a routed Initial.
   * The queue owns a reservation until the last step of quic_connect. */
  QuicRoute *route = reservation;
  if (!route) {
    route = malloc(sizeof(*route));
    if (!route) return xErrno_NoMemory;
    route->cid = *cid;
  }
  xErrno err = xMapSet(c->ep->routes, &route->cid, c);
  if (!err && !reservation && c->ep->worker) {
    err = quic_dispatch_register(c->ep->worker, route);
    if (err) xMapDel(c->ep->routes, cid);
  }
  if (err) {
    if (!reservation) free(route);
    return err;
  }
  route->next = c->routes;
  c->routes   = route;
  return xErrno_Ok;
}

static int remove_cid(ngtcp2_conn *quic, const ngtcp2_cid *cid, void *user) {
  (void)quic;
  xQuicConn   c    = user;
  QuicRoute **link = &c->routes;
  while (*link) {
    QuicRoute *route = *link;
    if (ngtcp2_cid_eq(&route->cid, cid)) {
      *link = route->next;
      xMapDel(c->ep->routes, cid);
      if (c->ep->worker) quic_dispatch_remove(c->ep->worker, cid);
      free(route);
      break;
    }
    link = &route->next;
  }
  return 0;
}

static bool random_cid(ngtcp2_cid *cid, size_t len) {
  cid->datalen = len;
  return RAND_bytes(cid->data, (int)len) == 1;
}

static int new_cid(ngtcp2_conn *quic, ngtcp2_cid *cid, ngtcp2_stateless_reset_token *token,
                   size_t len, void *user) {
  (void)quic;
  if (!random_cid(cid, len) || RAND_bytes(token->data, sizeof(token->data)) != 1 ||
      add_route(user, cid, NULL) != xErrno_Ok)
    return NGTCP2_ERR_CALLBACK_FAILURE;
  return 0;
}

static void random_bytes(uint8_t *dest, size_t len, const ngtcp2_rand_ctx *ctx) {
  (void)ctx;
  /* ngtcp2 uses this callback exclusively for non-cryptographic randomness. */
  if (RAND_bytes(dest, (int)len) != 1) memset(dest, 0, len);
}

static int handshake_done(ngtcp2_conn *quic, void *user) {
  xQuicConn            c = user;
  const unsigned char *alpn;
  unsigned             len;
  SSL_get0_alpn_selected(c->ssl, &alpn, &len);
  if (!len || len >= sizeof(c->alpn)) {
    ngtcp2_conn_set_tls_alert(quic, SSL_AD_NO_APPLICATION_PROTOCOL);
    return NGTCP2_ERR_CALLBACK_FAILURE;
  }
  memcpy(c->alpn, alpn, len);
  c->alpn[len] = '\0';
  c->connected = true;
  if (c->pending) {
    xListAddTail(&c->ep->incoming, &c->incoming);
    quic_notify(c->ep, &c->ep->signal, xQuicEvent_Readable);
  }
  quic_notify(c->ep, &c->signal, xQuicEvent_Connected | xQuicEvent_Writable);
  return 0;
}

static xErrno queue_datagram(QuicDatagramQueue **queue, size_t capacity, const void *data,
                             size_t len) {
  QuicDatagramQueue *q = *queue;
  if (!q) {
    /* Endpoint configuration checked the allocation size. */
    q = malloc(sizeof(*q) + capacity * sizeof(*q->frames));
    if (!q) return xErrno_NoMemory;
    q->first = q->count = 0;
    *queue              = q;
  }
  if (q->count == capacity) return xErrno_Again;
  QuicDatagramFrame *frame = &q->frames[(q->first + q->count) % capacity];
  frame->len               = len;
  if (len) memcpy(frame->data, data, len);
  ++q->count;
  return xErrno_Ok;
}

static void pop_datagram(QuicDatagramQueue *q, size_t capacity) {
  q->first = (q->first + 1) % capacity;
  --q->count;
}

static void discard_datagrams(xQuicConn c) {
  if (!c->datagram_tx && !c->datagram_rx) return;
  if (c->datagram_tx && c->datagram_tx->count) xListDel(&c->datagram_sender);
  free(c->datagram_tx);
  free(c->datagram_rx);
  c->datagram_tx = c->datagram_rx = NULL;
}

static int recv_datagram(ngtcp2_conn *quic, uint32_t flags, const uint8_t *data, size_t len,
                         void *user) {
  (void)quic;
  xQuicConn c = user;
  if ((flags & NGTCP2_DATAGRAM_FLAG_0RTT) || len > QUIC_PACKET_SIZE) return 0;
  /* A pending server session can already have data. Once the handle is
   * dropped, surviving streams have no consumer for connection messages. */
  if (!c->owned && !c->pending) return 0;
  /* Overload drops the new message without affecting reliable streams. */
  if (!queue_datagram(&c->datagram_rx, c->ep->options.datagram_queue, data, len))
    quic_notify(c->ep, &c->signal, xQuicEvent_Datagram);
  return 0;
}

static void callbacks_init(ngtcp2_callbacks *cb, bool server) {
  if (server) {
    cb->recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
  } else {
    cb->client_initial = ngtcp2_crypto_client_initial_cb;
    cb->recv_retry     = ngtcp2_crypto_recv_retry_cb;
  }
  cb->recv_crypto_data         = ngtcp2_crypto_recv_crypto_data_cb;
  cb->encrypt                  = ngtcp2_crypto_encrypt_cb;
  cb->decrypt                  = ngtcp2_crypto_decrypt_cb;
  cb->hp_mask                  = ngtcp2_crypto_hp_mask_cb;
  cb->update_key               = ngtcp2_crypto_update_key_cb;
  cb->delete_crypto_aead_ctx   = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
  cb->delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
  cb->get_path_challenge_data2 = ngtcp2_crypto_get_path_challenge_data2_cb;
  cb->version_negotiation      = ngtcp2_crypto_version_negotiation_cb;
  cb->rand                     = random_bytes;
  cb->get_new_connection_id2   = new_cid;
  cb->remove_connection_id     = remove_cid;
  cb->handshake_completed      = handshake_done;
  quic_stream_callbacks(cb);
}

static xErrno session_init(xQuicConn c, const char *name, const ngtcp2_pkt_hd *initial) {
  const xQuicOptions *o  = &c->ep->options;
  ngtcp2_callbacks    cb = {0};
  callbacks_init(&cb, c->ep->server);

  ngtcp2_settings settings;
  ngtcp2_settings_default(&settings);
  /* The endpoint drains a bounded receive batch before writing. Make
   * the ACK eligible for the first reply even on a short-RTT path. */
  if (c->ep->flush != QUIC_FLUSH_DIRECT) settings.ack_thresh = 1;
  settings.initial_ts              = quic_now(c->ep);
  settings.handshake_timeout       = o->handshake_timeout_ms * NGTCP2_MILLISECONDS;
  settings.max_tx_udp_payload_size =
    c->ep->peer_len ? sizeof(c->packet) : NGTCP2_MAX_UDP_PAYLOAD_SIZE;
  settings.no_pmtud = !c->ep->peer_len;

  ngtcp2_transport_params params;
  ngtcp2_transport_params_default(&params);
  params.initial_max_streams_bidi            = o->max_streams_bidi;
  params.initial_max_streams_uni             = o->max_streams_uni;
  params.initial_max_stream_data_bidi_local  = o->stream_receive_window;
  params.initial_max_stream_data_bidi_remote = o->stream_receive_window;
  params.initial_max_stream_data_uni         = o->stream_receive_window;
  params.initial_max_data                    = o->receive_window;
  params.max_idle_timeout                    = o->idle_timeout_ms * NGTCP2_MILLISECONDS;
  params.active_connection_id_limit          = 4;
  params.disable_active_migration            = 1;
  if (o->datagram_queue) {
    params.max_datagram_frame_size = QUIC_PACKET_SIZE;
    cb.recv_datagram               = recv_datagram;
  }

  ngtcp2_cid scid;
  if (!random_cid(&scid, QUIC_CID_LEN)) return xErrno_SysError;
  xErrno err = add_route(c, &scid, NULL);
  if (err) return err;
  int rv;
  if (initial) {
    params.original_dcid         = initial->dcid;
    params.original_dcid_present = 1;
    if (RAND_bytes(params.stateless_reset_token, sizeof(params.stateless_reset_token)) != 1)
      return xErrno_SysError;
    params.stateless_reset_token_present = 1;
    rv = ngtcp2_conn_server_new(&c->quic, &initial->scid, &scid, &c->path.path, initial->version,
                                &cb, &settings, &params, NULL, c);
  } else {
    ngtcp2_cid dcid;
    if (!random_cid(&dcid, QUIC_CID_LEN)) return xErrno_SysError;
    rv = ngtcp2_conn_client_new(&c->quic, &dcid, &scid, &c->path.path, NGTCP2_PROTO_VER_V1, &cb,
                                &settings, &params, NULL, c);
  }
  if (rv) return rv == NGTCP2_ERR_NOMEM ? xErrno_NoMemory : xErrno_SysError;
  return quic_tls_session(c, name);
}

static void release_protocol(xQuicConn c) {
  if (c->quic) {
    ngtcp2_conn_del(c->quic);
    c->quic = NULL;
  }
  quic_tls_free(c);
}

/* An application may still own the error snapshot long after the last
 * closing packet. Detach its routes and socket independently. */
void quic_retire(xQuicConn c) {
  release_protocol(c);
  while (c->routes)
    remove_cid(NULL, &c->routes->cid, c);
  xListDel(&c->work);
  xListDel(&c->link);
  --c->ep->count;
  c->ep = NULL;
  if (!c->owned && !c->users) free(c);
}

xErrno quic_connect(xQuicEndpoint ep, const struct sockaddr *peer, socklen_t len, const char *name,
                    const ngtcp2_pkt_hd *initial, QuicRoute *reservation, xQuicConn *out) {
  if (ep->active >= ep->options.max_connections ||
      (initial && ep->pending >= ep->options.max_pending_connections))
    return xErrno_Busy;
  xQuicConn c = calloc(1, sizeof(*c));
  if (!c) return xErrno_NoMemory;
  c->ep     = ep;
  c->expiry = UINT64_MAX;
  /* Reserve one heap entry before publishing any connection IDs. Updates
   * after a read, a write or a timer then cannot fail for lack of memory. */
  xErrno err = xHeapPush(ep->deadlines, c);
  if (err) {
    free(c);
    return err;
  }
  xListInit(&c->work);
  xListInit(&c->streams);
  xListInit(&c->sending);
  xListInit(&c->accepted[xQuicDirection_Bidi]);
  xListInit(&c->accepted[xQuicDirection_Uni]);
  xListAddTail(&ep->connections, &c->link);
  ++ep->count;
  ngtcp2_path_storage_init(&c->path, (const struct sockaddr *)&ep->local, ep->local_len, peer, len,
                           NULL);
  err = session_init(c, name, initial);
  /* Retransmitted Initials may still carry the client's original DCID. */
  if (!err && initial) err = add_route(c, &initial->dcid, reservation);
  if (err) {
    xHeapRemove(ep->deadlines, c->heap_index);
    quic_retire(c);
    return err;
  }
  ++ep->active;
  if (initial) {
    c->pending = true;
    ++ep->pending;
  } else {
    c->owned = true;
    quic_flush(c);
  }
  *out = c;
  return xErrno_Ok;
}

void quic_flush(xQuicConn c) {
  if (!c->needs_send) {
    c->needs_send = true;
    if (!c->blocked) xListAddTail(&c->ep->runnable, &c->work);
  }
  quic_schedule(c->ep);
}

void xQuicConnSetNotify(xQuicConn c, xQuicNotifyFunc fn, void *arg) {
  if (c) quic_observe(&c->signal, fn, arg);
}

xErrno xQuicConnStatus(xQuicConn c) {
  if (!c) return xErrno_InvalidArg;
  if (c->error.status) return c->error.status;
  xErrno status = quic_endpoint_status(c->ep);
  if (status) return status;
  return c->connected ? xErrno_Ok : xErrno_Again;
}

xQuicError xQuicConnError(xQuicConn c) {
  if (c) return c->error;
  return (xQuicError){.status = xErrno_InvalidArg, .kind = xQuicError_Local};
}

const char *xQuicConnAlpn(xQuicConn c) {
  return c && c->connected ? c->alpn : NULL;
}

size_t xQuicConnBuffered(xQuicConn c) {
  return c ? xAtomicLoad(&c->buffered, xAtomicRelaxed) : 0;
}

static xErrno check_datagrams(xQuicConn c) {
  xErrno err = xQuicConnStatus(c);
  if (err) return err;
  return c->ep->options.datagram_queue ? xErrno_Ok : xErrno_NotSupported;
}

static xErrno datagram_limit(xQuicConn c, size_t *limit) {
  xErrno err = check_datagrams(c);
  if (err) return err;
  const ngtcp2_transport_params *peer = ngtcp2_conn_get_remote_transport_params2(c->quic);
  if (!peer || peer->max_datagram_frame_size < 2) return xErrno_NotSupported;

  /* Reserve a short header with the longest CID and packet number, plus
   * the authentication tag. QUIC paths support at least 1200 bytes. */
  size_t packet = ngtcp2_conn_get_path_max_tx_udp_payload_size2(c->quic);
  if (packet > sizeof(c->packet)) packet = sizeof(c->packet);
  if (packet > peer->max_udp_payload_size) packet = (size_t)peer->max_udp_payload_size;
  if (packet < NGTCP2_MAX_UDP_PAYLOAD_SIZE) return xErrno_NotSupported;
  size_t frame = packet - (1 + NGTCP2_MAX_CIDLEN + 4 + 16);
  if (frame > peer->max_datagram_frame_size) frame = (size_t)peer->max_datagram_frame_size;
  /* ngtcp2 includes the type and a length varint. Up to 63 payload
   * bytes fit with a one-byte length. Larger packets need two. */
  *limit = frame - (frame <= 1 + 1 + 63 ? 2 : 3);
  return xErrno_Ok;
}

size_t xQuicConnMaxDatagramSize(xQuicConn c) {
  size_t limit;
  return datagram_limit(c, &limit) ? 0 : limit;
}

xErrno xQuicConnSendDatagram(xQuicConn c, const void *src, size_t len) {
  if (!src && len) return xErrno_InvalidArg;
  size_t limit;
  xErrno err = datagram_limit(c, &limit);
  if (err) return err;
  if (len > limit) return xErrno_InvalidArg;
  err = queue_datagram(&c->datagram_tx, c->ep->options.datagram_queue, src, len);
  if (err) return err;
  if (c->datagram_tx->count == 1) {
    xListAddTail(&c->sending, &c->datagram_sender);
    quic_flush(c);
  }
  return xErrno_Ok;
}

xErrno xQuicConnPeekDatagram(xQuicConn c, const uint8_t **data, size_t *len) {
  if (!data || !len) return xErrno_InvalidArg;
  *data      = NULL;
  *len       = 0;
  xErrno err = check_datagrams(c);
  if (err) return err;
  QuicDatagramQueue *q = c->datagram_rx;
  if (!q || !q->count) return xErrno_Again;
  const QuicDatagramFrame *frame = &q->frames[q->first];
  *data                          = frame->data;
  *len                           = frame->len;
  return xErrno_Ok;
}

xErrno xQuicConnConsumeDatagram(xQuicConn c) {
  xErrno err = check_datagrams(c);
  if (err) return err;
  QuicDatagramQueue *q = c->datagram_rx;
  if (!q || !q->count) return xErrno_Again;
  pop_datagram(q, c->ep->options.datagram_queue);
  return xErrno_Ok;
}

xErrno xQuicConnRecvDatagram(xQuicConn c, void *dst, size_t len, size_t *nread) {
  if (!nread) return xErrno_InvalidArg;
  *nread = 0;
  if (!dst && len) return xErrno_InvalidArg;
  const uint8_t *data;
  xErrno         err = xQuicConnPeekDatagram(c, &data, nread);
  if (err) return err;
  if (len < *nread) return xErrno_InvalidArg;
  if (*nread) memcpy(dst, data, *nread);
  pop_datagram(c->datagram_rx, c->ep->options.datagram_queue);
  return xErrno_Ok;
}

static void pop_outgoing_datagram(xQuicConn c) {
  QuicDatagramQueue *q        = c->datagram_tx;
  size_t             capacity = c->ep->options.datagram_queue;
  if (q->count == capacity) quic_notify(c->ep, &c->signal, xQuicEvent_Writable);
  pop_datagram(q, capacity);
  if (!q->count) xListDel(&c->datagram_sender);
}

ngtcp2_ssize quic_write_datagram(xQuicConn c, uint64_t now) {
  QuicDatagramQueue *q = c->datagram_tx;
  while (q->count) {
    const QuicDatagramFrame *frame    = &q->frames[q->first];
    int                      accepted = 0;
    ngtcp2_ssize             n =
      ngtcp2_conn_write_datagram(c->quic, &c->path.path, NULL, c->packet, sizeof(c->packet),
                                 &accepted, 0, 0, frame->data, frame->len, now);
    /* A control-only packet leaves the message pending. On a stalled
     * write, discard a head that no longer fits after a path change. */
    if (!n && frame->len > xQuicConnMaxDatagramSize(c)) {
      pop_outgoing_datagram(c);
      continue;
    }
    if (accepted) pop_outgoing_datagram(c);
    return n;
  }
  return 0;
}

/* A short UDP write is never a partially delivered QUIC packet. Preserve
 * the encoded datagram and selected path together across EAGAIN. */
static xErrno send_datagram(xQuicConn c) {
  const ngtcp2_addr *peer = &c->path.path.remote;
  ssize_t            n;
  do {
    if (c->ep->worker)
      n = quic_dispatch_send(c);
    else if (c->ep->peer_len)
      n = send(xSocketFd(c->ep->socket), c->packet, c->packet_len, 0);
    else
      n = xSocketSendTo(c->ep->socket, c->packet, c->packet_len, peer->addr, peer->addrlen);
  } while (n < 0 && errno == EINTR);
  c->blocked = n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
  if (c->blocked) {
    xListAddTail(&c->ep->blocked, &c->work);
    return xErrno_Again;
  }
  if (n < 0 && errno == ECANCELED && c->ep->worker) return xErrno_InvalidState;
  /* A local MTU limit can reject a discovery probe before it goes on the
   * wire. Let ngtcp2 time out that probe at the current working size. */
  if (n < 0 && errno == EMSGSIZE && c->quic &&
      c->packet_len > ngtcp2_conn_get_path_max_tx_udp_payload_size2(c->quic))
    return xErrno_Ok;
  return n == (ssize_t)c->packet_len ? xErrno_Ok : xErrno_SysError;
}

static void send_close(xQuicConn c, const ngtcp2_ccerr *close, uint64_t now) {
  ngtcp2_ssize written = ngtcp2_conn_write_connection_close(
    c->quic, &c->path.path, NULL, c->packet, sizeof(c->packet), close, now);
  if (written > 0) {
    c->packet_len = (size_t)written;
    send_datagram(c);
  }
}

static void end_connection(xQuicConn c, xErrno status, const ngtcp2_ccerr *close, bool remote) {
  if (c->error.status) return;
  xHeapRemove(c->ep->deadlines, c->heap_index);
  xListDel(&c->work);
  xListInit(&c->work);
  xListDel(&c->link);
  xListAddTail(&c->ep->closing, &c->link);
  --c->ep->active;
  if (c->ep->worker) quic_dispatch_finish(c->ep->worker, c->pending, true);
  uint64_t now    = quic_now(c->ep);
  c->error.status = status;
  c->error.kind   = xQuicError_Local;
  c->needs_send   = false;
  c->blocked      = false;
  c->packet_len   = 0;
  if (c->pending) {
    if (c->connected) xListDel(&c->incoming);
    c->pending = false;
    --c->ep->pending;
  }
  if (close) {
    c->error.remote = remote;
    c->error.code   = close->error_code;
    if (close->type == NGTCP2_CCERR_TYPE_APPLICATION)
      c->error.kind = xQuicError_Application;
    else if ((close->error_code & ~UINT64_C(255)) == NGTCP2_CRYPTO_ERROR)
      c->error.kind = xQuicError_Tls;
    else
      c->error.kind = xQuicError_Transport;
    size_t n = close->reasonlen;
    if (n >= sizeof(c->error.reason)) n = sizeof(c->error.reason) - 1;
    if (n) memcpy(c->error.reason, close->reason, n);
    c->error.reason_len = n;

    /* Keep only the route and final datagram through the closing period.
     * Draining peers never send a response to a CONNECTION_CLOSE. */
    uint64_t pto = ngtcp2_conn_get_pto2(c->quic);
    c->retire_at = now + 3 * pto;
    c->resend_at = now + pto;
    if (!remote && (c->ep->socket || c->ep->worker)) send_close(c, close, now);
  } else if (status == xErrno_Cancelled && c->connected && !c->ep->server && c->ep->socket) {
    /* The client loop can end before its next send turn. The peer would
     * otherwise hold open requests until its idle deadline. Send a single
     * transport close without publishing queued data or changing local cancellation. */
    ngtcp2_ccerr cancelled;
    ngtcp2_ccerr_default(&cancelled);
    send_close(c, &cancelled, now);
  }
  /* Destroy ngtcp2 before releasing the storage it may retransmit from. */
  release_protocol(c);
  discard_datagrams(c);
  quic_end_streams(c);
  if (c->retire_at < c->ep->next_retire) c->ep->next_retire = c->retire_at;
  quic_notify(c->ep, &c->signal, xQuicEvent_Closed);
  quic_schedule(c->ep);
}

void quic_shutdown(xQuicConn c, xErrno status) {
  end_connection(c, status, NULL, false);
  c->retire_at = 0;
  c->blocked   = false;
  c->ep->next_retire = 0;
}

void quic_fail(xQuicConn c, int rv) {
  if (rv == NGTCP2_ERR_DRAINING) {
    end_connection(c, xErrno_InvalidState, ngtcp2_conn_get_ccerr2(c->quic), true);
    return;
  }
  if (rv == NGTCP2_ERR_IDLE_CLOSE || rv == NGTCP2_ERR_HANDSHAKE_TIMEOUT) {
    quic_shutdown(c, xErrno_Timeout);
    return;
  }
  if (rv == NGTCP2_ERR_DROP_CONN || rv == NGTCP2_ERR_RETRY || rv == NGTCP2_ERR_CLOSING) {
    quic_shutdown(c, xErrno_InvalidState);
    return;
  }
  ngtcp2_ccerr close;
  ngtcp2_ccerr_default(&close);
  uint8_t alert = ngtcp2_conn_get_tls_alert2(c->quic);
  if (alert)
    ngtcp2_ccerr_set_tls_alert(&close, alert, NULL, 0);
  else
    ngtcp2_ccerr_set_liberr(&close, rv, NULL, 0);
  end_connection(c, rv == NGTCP2_ERR_NOMEM ? xErrno_NoMemory : xErrno_SysError, &close, false);
}

xErrno xQuicConnClose(xQuicConn c, uint64_t code, const char *reason) {
  if (!c || code > NGTCP2_MAX_VARINT) return xErrno_InvalidArg;
  if (c->error.status) return xErrno_Ok;
  xErrno status = quic_endpoint_status(c->ep);
  if (status) return status;
  size_t len = reason ? strlen(reason) : 0;
  if (len >= sizeof(c->error.reason)) return xErrno_InvalidArg;
  ngtcp2_ccerr close;
  ngtcp2_ccerr_default(&close);
  ngtcp2_ccerr_set_application_error(&close, code, (const uint8_t *)reason, len);
  end_connection(c, xErrno_InvalidState, &close, false);
  return xErrno_Ok;
}

void quic_close_unused(xQuicConn c) {
  if (c->owned || c->users || c->pending || c->error.status) return;
  if (!c->connected) {
    quic_shutdown(c, xErrno_Cancelled);
    return;
  }
  /* Dropping a finished sender must not turn an accepted tail into a
   * CONNECTION_CLOSE. The peer may still need to grant us credit. */
  xList *item;
  xListForEach(item, &c->streams) {
    xQuicStream s = xContainerOf(item, struct xQuicStream_, link);
    if (!s->pending && s->writable && !s->write_error.status) return;
  }
  xQuicConnClose(c, 0, NULL);
}

void quic_release(xQuicConn c) {
  xQuicEndpoint ep = c->ep;
  if (!ep) {
    if (!c->owned && !c->users) free(c);
    return;
  }
  quic_close_unused(c);
  quic_collect(ep);
}

void xQuicConnDestroy(xQuicConn c) {
  if (!c) return;
  bool rebind = quic_enter(c->ep);
  quic_observe(&c->signal, NULL, NULL);
  c->owned = false;
  discard_datagrams(c);
  quic_release(c);
  if (rebind) xEventLoopLeave();
}

bool quic_initial(const QuicDatagram *packet, ngtcp2_pkt_hd *initial) {
  return packet->size >= NGTCP2_MAX_UDP_PAYLOAD_SIZE &&
         ngtcp2_accept(initial, packet->data, packet->size) == 0 &&
         initial->version == NGTCP2_PROTO_VER_V1;
}

void quic_receive(xQuicEndpoint ep, QuicDatagram *packet) {
  const struct sockaddr *peer = &packet->peer.sa;
  xQuicConn              c    = xMapGet(ep->routes, &packet->dcid);
  if (!c) {
    /* A queued retransmission can outlive its local route. Only the
     * datagram that reserved the CID may start a distributed session. */
    if (!ep->owned || !ep->server || (ep->worker && !packet->reservation)) return;
    ngtcp2_pkt_hd initial;
    if (!quic_initial(packet, &initial) ||
        quic_connect(ep, peer, packet->peer_len, NULL, &initial, packet->reservation, &c))
      return;
    packet->reservation = NULL;
  }
  uint64_t now = quic_now(ep);
  if (c->error.status) {
    if (c->packet_len && !c->blocked && now >= c->resend_at && now < c->retire_at) {
      c->resend_at = now + 2 * (c->retire_at - now) / 3;
      send_datagram(c);
    }
    return;
  }
  ngtcp2_path path = {
    .local  = {(struct sockaddr *)&ep->local, ep->local_len},
    .remote = {(struct sockaddr *)peer, packet->peer_len},
  };
  int rv = ngtcp2_conn_read_pkt(c->quic, &path, NULL, packet->data, packet->size, now);
  if (rv)
    quic_fail(c, rv);
  else
    quic_flush(c);
}

void quic_send(xQuicConn c, unsigned *budget) {
  if (c->blocked) {
    --*budget;
    xErrno status = send_datagram(c);
    if (status == xErrno_Again) return;
    if (status) {
      quic_shutdown(c, status);
      return;
    }
  }
  if (!c->quic || !c->needs_send) return;
  size_t quantum = ngtcp2_conn_get_send_quantum2(c->quic);
  size_t sent    = 0;
  /* Timestamp this bounded burst once. Pacing for the next burst still
   * starts at the actual end of transmission below. */
  uint64_t now = quic_now(c->ep);
  while (*budget && sent < quantum) {
    ngtcp2_ssize n = quic_write_packet(c, now);
    if (n < 0) {
      quic_fail(c, (int)n);
      return;
    }
    if (!n) {
      c->needs_send = false;
      break;
    }
    --*budget;
    c->packet_len = (size_t)n;
    sent += c->packet_len;
    xErrno status = send_datagram(c);
    if (status == xErrno_Again) break;
    if (status) {
      quic_shutdown(c, status);
      return;
    }
  }
  ngtcp2_conn_update_pkt_tx_time(c->quic, quic_now(c->ep));
}
