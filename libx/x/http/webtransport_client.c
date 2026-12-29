/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "webtransport.h"

#ifdef X_HAS_WEBTRANSPORT

#include <arpa/inet.h>
#include <netdb.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include <nghttp3/nghttp3.h>

#include <x/base/event.h>
#include <x/http/client_pool.h>
#include <x/http/client_proto.h>
#include <x/http/client_url.h>
#include <x/http/webtransport_private.h>
#include <x/net/dns.h>

enum {
  WT_CONNECT,
  WT_CONTROL,
  WT_ENCODER,
  WT_DECODER,
  WT_OUTPUTS,
  WT_HANDSHAKE_MS = 10000,
  WT_IDLE_MS      = 30000,
  WT_DRAIN_MS     = 2000
};

typedef struct WtClient WtClient;
typedef struct WtStream WtStream;

struct WtStream {
  WtClient   *client;
  WtStream   *next;
  xQuicStream quic;
  xWtProbe    probe;
  bool        blocked;
  bool        eof;
};

struct WtClient {
  xWtPeer   peer;
  xHttpUrl_ url;
  char     *origin;
  char     *ca;
  uint64_t  timeout;
  xDnsQuery dns;
  xTimer    timer;
  WtStream  local[WT_OUTPUTS];
  WtStream *incoming;
  size_t    credit;
  int       status;
  bool      final_headers;
  bool      version_seen;
  bool      draft02;
  bool      ready;
  bool      stopped;
  bool      draining;
  uint64_t  reset;
  uint8_t   capsule[X_WT_MAX_CLOSE];
  size_t    capsule_len;
};

static void stream_event(void *arg, unsigned events);
static int  read_stream(WtStream *s);

static xQuicError local_error(xErrno status) {
  return (xQuicError){.kind = xQuicError_Local, .status = status};
}

static xQuicError remote_error(uint64_t code) {
  return (xQuicError){
    .kind = xQuicError_Application, .status = xErrno_InvalidState, .code = code, .remote = true};
}

static void stop_timer(WtClient *c) {
  if (c->timer) xTimerStop(c->timer);
  c->timer = NULL;
}

static void finish(WtClient *c, xQuicError error) {
  stop_timer(c);
  if (!c->draining) {
    c->draining = true;
    /* A graceful CONNECTION_CLOSE may share the last receive batch with
     * CONNECT's FIN. Consume any retained response before detaching. The
     * draining guard makes shutdown from this dispatch a no-op. */
    WtStream *request = &c->local[WT_CONNECT];
    if (request->quic && error.remote && error.kind == xQuicError_Application && !error.code) {
      int rc = read_stream(request);
      if (c->final_headers && c->status >= 300)
        error = remote_error(c->status);
      else if (c->reset)
        error = remote_error(c->reset);
      else if (!rc)
        xWtDispatch(&c->peer);
    }
    xWtDetach(&c->peer, error);
  }
  xHttpUrlFree(&c->url);
  free(c->ca);
  free(c->origin);
  if (c->dns) {
    /* Managed DNS owns the allocation until its cleanup callback, including
     * when the loop retires our timer before cancelling outstanding work. */
    if (xEventLoopGetScheduler(xEventLoopCurrent())) xDnsCancel(c->dns);
    return;
  }
  if (c->peer.quic) {
    xQuicConnSetNotify(c->peer.quic, NULL, NULL);
    for (size_t i = 0; i < WT_OUTPUTS; ++i)
      if (c->local[i].quic) xQuicStreamSetNotify(c->local[i].quic, NULL, NULL);
    for (WtStream *s = c->incoming; s; s = s->next)
      xQuicStreamSetNotify(s->quic, NULL, NULL);
    uint64_t code = error.kind == xQuicError_Application && !error.remote ? error.code : 0;
    xQuicConnClose(c->peer.quic, code, NULL);
    nghttp3_conn_del(c->peer.h3);
    for (size_t i = 0; i < WT_OUTPUTS; ++i)
      xQuicStreamDestroy(c->local[i].quic);
    while (c->incoming) {
      WtStream *s = c->incoming;
      c->incoming = s->next;
      xQuicStreamDestroy(s->quic);
      free(s);
    }
    xQuicConnDestroy(c->peer.quic);
  }
  free(c);
}

static void expired(void *arg) {
  WtClient *c = arg;
  c->timer    = NULL;
  if (c->stopped && !c->draining)
    finish(c, xQuicStreamWriteError(c->local[WT_CONNECT].quic));
  else
    finish(c, local_error(xErrno_Timeout));
}

static void cancelled(void *arg) {
  WtClient *c = arg;
  c->timer    = NULL;
  finish(c, local_error(xErrno_Cancelled));
}

static void dns_cancelled(void *arg) {
  WtClient *c = arg;
  c->dns      = NULL;
  if (c->peer.session)
    finish(c, local_error(xErrno_Cancelled));
  else
    free(c);
}

static int recv_header(nghttp3_conn *h3, int64_t id, int32_t token, nghttp3_rcbuf *name,
                       nghttp3_rcbuf *value, uint8_t flags, void *user, void *data) {
  (void)h3;
  (void)id;
  (void)flags;
  (void)data;
  WtClient *c = user;
  if (token == NGHTTP3_QPACK_TOKEN__STATUS) {
    nghttp3_vec v = nghttp3_rcbuf_get_buf(value);
    if (v.len != 3) return NGHTTP3_ERR_CALLBACK_FAILURE;
    /* nghttp3 validates the three decimal digits. */
    c->status       = (v.base[0] - '0') * 100 + (v.base[1] - '0') * 10 + v.base[2] - '0';
    c->version_seen = c->draft02 = false;
  } else if (xWtFieldEquals(nghttp3_rcbuf_get_buf(name), "sec-webtransport-http3-draft")) {
    c->draft02      = !c->version_seen && xWtFieldEquals(nghttp3_rcbuf_get_buf(value), "draft02");
    c->version_seen = true;
  }
  return 0;
}

static int end_headers(nghttp3_conn *h3, int64_t id, int fin, void *user, void *data) {
  (void)h3;
  (void)id;
  (void)fin;
  (void)data;
  WtClient *c      = user;
  c->final_headers = c->status >= 200;
  return 0;
}

/* A QPACK instruction may unblock CONNECT while its own stream is being
 * parsed. Both deferred framing and DATA credit belong to stream zero. */
static int deferred_consume(nghttp3_conn *h3, int64_t id, size_t len, void *user, void *data) {
  (void)h3;
  (void)data;
  WtClient *c = user;
  if (id != 0) return NGHTTP3_ERR_CALLBACK_FAILURE;
  c->credit += len;
  return 0;
}

static void receive_capsules(WtClient *c, const uint8_t *buf, size_t len, bool fin) {
  if (c->final_headers && c->status < 300 && !c->reset && !xWtCapsules(&c->peer, buf, len, fin))
    c->reset = NGHTTP3_H3_MESSAGE_ERROR;
}

static int recv_data(nghttp3_conn *h3, int64_t id, const uint8_t *buf, size_t len, void *user,
                     void *data) {
  receive_capsules(user, buf, len, false);
  return deferred_consume(h3, id, len, user, data);
}

static int end_stream(nghttp3_conn *h3, int64_t id, void *user, void *data) {
  (void)h3;
  (void)id;
  (void)data;
  receive_capsules(user, NULL, 0, true);
  return 0;
}

static int reject_stream(nghttp3_conn *h3, int64_t id, uint64_t code, void *user, void *data) {
  (void)h3;
  (void)data;
  WtClient *c = user;
  if (id == 0) c->reset = code ? code : NGHTTP3_H3_REQUEST_CANCELLED;
  return 0;
}

static int goaway(nghttp3_conn *h3, int64_t id, void *user) {
  (void)h3;
  WtClient *c = user;
  if (!c->local[WT_CONNECT].quic || !id) c->reset = NGHTTP3_H3_REQUEST_REJECTED;
  return 0;
}

static nghttp3_ssize read_body(nghttp3_conn *h3, int64_t id, nghttp3_vec *vec, size_t count,
                               uint32_t *flags, void *user, void *data) {
  (void)h3;
  (void)id;
  (void)count;
  (void)data;
  WtClient *c = user;
  if (!c->draining) return NGHTTP3_ERR_WOULDBLOCK;
  *flags |= NGHTTP3_DATA_FLAG_EOF;
  if (!c->capsule_len) return 0;
  vec[0].base    = c->capsule;
  vec[0].len     = c->capsule_len;
  c->capsule_len = 0;
  return 1;
}

static xErrno open_local(WtClient *c, int index) {
  WtStream      *s   = &c->local[index];
  xQuicDirection dir = index == WT_CONNECT ? xQuicDirection_Bidi : xQuicDirection_Uni;
  xErrno         rc  = xQuicConnOpen(c->peer.quic, dir, &s->quic);
  if (rc) return rc;
  s->client           = c;
  s->probe.classified = true;
  xQuicStreamSetNotify(s->quic, stream_event, s);
  return xErrno_Ok;
}

/* Driver operations propagate negative nghttp3 errors and positive xErrno. */
static int start_h3(WtClient *c) {
  static const nghttp3_callbacks callbacks = {
    .recv_header      = recv_header,
    .end_headers      = end_headers,
    .recv_data        = recv_data,
    .deferred_consume = deferred_consume,
    .end_stream       = end_stream,
    .reset_stream     = reject_stream,
    .stop_sending     = reject_stream,
    .shutdown         = goaway,
  };
  const char *alpn = xQuicConnAlpn(c->peer.quic);
  if (!alpn || strcmp(alpn, "h3")) return xErrno_NotSupported;
  for (int i = WT_CONTROL; i < WT_OUTPUTS; ++i) {
    if (c->local[i].quic) continue;
    xErrno rc = open_local(c, i);
    if (rc) return rc;
  }
  nghttp3_settings settings;
  nghttp3_settings_default(&settings);
  settings.h3_datagram               = 1;
  settings.max_field_section_size    = X_HTTP_CLIENT_HEADERS;
  settings.qpack_max_dtable_capacity = 4096;
  settings.qpack_blocked_streams     = 1;
  int rc = nghttp3_conn_client_new(&c->peer.h3, &callbacks, &settings, NULL, c);
  if (rc) return rc;
  rc = xWtBindControl(&c->peer, c->local[WT_CONTROL].quic);
  if (rc) return rc;
  return nghttp3_conn_bind_qpack_streams(c->peer.h3, xQuicStreamId(c->local[WT_ENCODER].quic),
                                         xQuicStreamId(c->local[WT_DECODER].quic));
}

static nghttp3_nv field(const char *name, const char *value) {
  return (nghttp3_nv){(uint8_t *)name, (uint8_t *)value, strlen(name), strlen(value),
                      NGHTTP3_NV_FLAG_NONE};
}

static int submit_connect(WtClient *c) {
  const xWtSettings *settings = &c->peer.settings;
  if (!settings->connect || !settings->datagram || !settings->webtransport ||
      !xQuicConnMaxDatagramSize(c->peer.quic))
    return xErrno_NotSupported;
  xErrno rc = open_local(c, WT_CONNECT);
  if (rc == xErrno_Again) return 0; /* Retry on connection writable. */
  if (rc) return rc;
  if (xQuicStreamId(c->local[WT_CONNECT].quic) != 0) return xErrno_InvalidState;
  const nghttp3_nv fields[] = {
    field(":method", "CONNECT"),
    field(":scheme", "https"),
    field(":authority", c->url.authority),
    field(":path", c->url.path),
    field(":protocol", "webtransport"),
    field("sec-webtransport-http3-draft02", "1"),
    field("origin", c->origin),
  };
  const nghttp3_data_reader reader = {read_body};
  return nghttp3_conn_submit_request(c->peer.h3, 0, fields, sizeof(fields) / sizeof(fields[0]),
                                     &reader, NULL);
}

static int flush(WtClient *c) {
  nghttp3_conn *h3 = c->peer.h3;
  for (size_t i = 0; i < WT_OUTPUTS; ++i) {
    WtStream *s = &c->local[i];
    if (!s->blocked || !xQuicStreamWriteCapacity(s->quic)) continue;
    int rc = nghttp3_conn_unblock_stream(h3, xQuicStreamId(s->quic));
    if (rc) return rc;
    s->blocked = false;
  }
  for (;;) {
    int64_t       id;
    int           fin;
    nghttp3_vec   vec[8];
    nghttp3_ssize count = nghttp3_conn_writev_stream(h3, &id, &fin, vec, 8);
    if (count < 0) return (int)count;
    if (id == -1) return 0;
    WtStream *s = NULL;
    for (size_t i = 0; i < WT_OUTPUTS; ++i)
      if (c->local[i].quic && xQuicStreamId(c->local[i].quic) == id) s = &c->local[i];
    if (!s) return xErrno_InvalidState;
    size_t accepted = 0;
    for (nghttp3_ssize i = 0; i < count; ++i) {
      size_t n;
      xErrno rc = xQuicStreamWrite(s->quic, vec[i].base, vec[i].len, &n);
      if (rc == xErrno_Again) {
        nghttp3_conn_block_stream(h3, id);
        s->blocked = true;
        break;
      }
      if (rc) return rc;
      accepted += n;
      /* Retry a short write to register writable interest on Again. */
      if (n < vec[i].len) {
        fin = 0;
        break;
      }
    }
    if (fin && !s->blocked) {
      xErrno rc = xQuicStreamFinish(s->quic);
      if (rc) return rc;
    }
    int rc = nghttp3_conn_add_write_offset(h3, id, accepted);
    if (rc) return rc;
  }
}

static xErrno fail(WtClient *c, int rc) {
  xErrno status = rc < 0 ? xErrno_InvalidState : (xErrno)rc;
  if (rc == NGHTTP3_ERR_NOMEM) status = xErrno_NoMemory;
  xQuicError error = local_error(status);
  if (rc < 0) {
    error.kind = xQuicError_Application;
    error.code = nghttp3_err_infer_quic_app_error_code(rc);
  }
  finish(c, error);
  return status;
}

/* FIN can be queued without any buffered bytes. Keep the dedicated connection
 * until QUIC reports stream closure or the peer exhausts the drain deadline. */
static xErrno drain(WtClient *c, xQuicError error) {
  stop_timer(c);
  c->draining = true;
  xWtDetach(&c->peer, error);
  c->timer = xTimerStart(expired, c, cancelled, WT_DRAIN_MS, 0);
  if (!c->timer) return fail(c, xErrno_NoMemory);
  if (c->reset) {
    WtStream *request = &c->local[WT_CONNECT];
    xErrno    rc      = xErrno_Ok;
    if (!c->stopped) rc = xQuicStreamReset(request->quic, c->reset);
    if (!rc && !request->eof) rc = xQuicStreamStop(request->quic, c->reset);
    return rc ? fail(c, rc) : xErrno_Ok;
  }
  int rc = nghttp3_conn_resume_stream(c->peer.h3, 0);
  if (!rc) rc = flush(c);
  return rc ? fail(c, rc) : xErrno_Ok;
}

static xErrno shutdown_client(xWtPeer *peer, const uint8_t *data, size_t len) {
  WtClient *c = (WtClient *)peer;
  if (c->draining) return xErrno_Ok;
  if (!c->ready || c->stopped) {
    finish(c, local_error(xErrno_Cancelled));
    return xErrno_Ok;
  }
  if (len > sizeof(c->capsule)) return fail(c, xErrno_InvalidArg);
  /* The caller's stack buffer expires on return. nghttp3 may defer its
   * first read or retain the vector until the last acknowledgement. */
  if (len) memcpy(c->capsule, data, len);
  c->capsule_len = len;
  return drain(c, (xQuicError){.kind = xQuicError_Application, .status = xErrno_InvalidState});
}

static void remove_incoming(WtStream *s) {
  WtStream **link = &s->client->incoming;
  while (*link != s)
    link = &(*link)->next;
  *link = s->next;
  free(s);
}

static int read_stream(WtStream *s) {
  WtClient *c = s->client;
  if (!s->probe.classified) {
    /* Classification can transfer or destroy the stream synchronously. */
    xQuicStreamSetNotify(s->quic, NULL, NULL);
    int rc = xWtClassify(&c->peer, &s->probe, s->quic);
    if (rc == 1) {
      remove_incoming(s);
      return 0;
    }
    if (rc < 0 && rc != X_WT_OTHER) return rc;
    xQuicStreamSetNotify(s->quic, stream_event, s);
    if (rc == X_WT_MORE) return 0;
    if (!(xQuicStreamId(s->quic) & 2)) return NGHTTP3_ERR_H3_STREAM_CREATION_ERROR;
  }
  while (!s->eof && !c->reset) {
    const uint8_t *buf;
    size_t         len;
    xErrno         rc = xQuicStreamPeek(s->quic, &buf, &len);
    if (rc == xErrno_Again) return 0;
    if (rc) {
      if (s == &c->local[WT_CONNECT]) return rc;
      break;
    }
    s->eof     = !len;
    int result = xWtReadH3(&c->peer, &s->probe, s->quic, buf, len);
    if (result) return result;
  }
  if (s == &c->local[WT_CONNECT] || c->reset) return 0;
  int rc = nghttp3_conn_close_stream(c->peer.h3, xQuicStreamId(s->quic), NGHTTP3_H3_NO_ERROR);
  xQuicStreamDestroy(s->quic);
  remove_incoming(s);
  return rc == NGHTTP3_ERR_STREAM_NOT_FOUND ? 0 : rc;
}

static int accept_streams(WtClient *c, xQuicDirection dir) {
  while (!c->reset) {
    xQuicStream stream;
    xErrno      rc = xQuicConnAccept(c->peer.quic, dir, &stream);
    if (rc == xErrno_Again) break;
    if (rc) return rc;
    WtStream *s = calloc(1, sizeof(*s));
    if (!s) {
      xQuicStreamDestroy(stream);
      return xErrno_NoMemory;
    }
    s->client   = c;
    s->quic     = stream;
    s->next     = c->incoming;
    c->incoming = s;
    int result  = read_stream(s);
    if (result) return result;
  }
  return 0;
}

/* Run only after leaving nghttp3. Dispatch may synchronously shut down and
 * release this driver, even for a CLOSE in the same span as the response. */
static void pump(WtClient *c, int rc, unsigned events) {
  xQuicStream request = c->local[WT_CONNECT].quic;
  if (!c->draining && c->final_headers && c->status >= 300) {
    finish(c, remote_error(c->status));
    return;
  }
  if (c->final_headers && !c->draft02) {
    finish(c, local_error(xErrno_NotSupported));
    return;
  }
  if (rc) {
    fail(c, rc);
    return;
  }
  if (c->reset) {
    if (request)
      drain(c, remote_error(c->reset));
    else
      finish(c, remote_error(c->reset));
    return;
  }
  if (c->credit) {
    rc        = xQuicStreamAdvance(request, 0, c->credit);
    c->credit = 0;
  }
  if (!rc && !request && c->peer.settings.done) rc = submit_connect(c);
  if (!rc) rc = flush(c);
  if (rc) {
    fail(c, rc);
    return;
  }
  if (c->draining) return;
  if (!c->ready && c->final_headers) {
    stop_timer(c);
    c->ready = true;
    xWtReady(&c->peer);
  }
  if (c->stopped && !c->timer) {
    c->timer = xTimerStart(expired, c, cancelled, WT_DRAIN_MS, 0);
    if (!c->timer) {
      fail(c, xErrno_NoMemory);
      return;
    }
  }
  if (events) xWtSignal(&c->peer, events);
  xWtDispatch(&c->peer);
}

static void stream_event(void *arg, unsigned events) {
  WtStream *s = arg;
  WtClient *c = s->client;
  if (xQuicConnStatus(c->peer.quic) != xErrno_Ok) {
    finish(c, xQuicConnError(c->peer.quic));
    return;
  }
  bool request = s == &c->local[WT_CONNECT];
  if (c->draining && request && (events & xQuicEvent_Closed)) {
    finish(c, local_error(xErrno_Ok));
    return;
  }
  if (c->draining && c->reset) return;
  if (request && !c->draining) {
    xQuicError read = xQuicStreamReadError(s->quic);
    if (read.status) {
      finish(c, read);
      return;
    }
  }
  int64_t id = xQuicStreamId(s->quic);
  int     rc = 0;
  if (!(id & 1)) {
    xQuicError write = xQuicStreamWriteError(s->quic);
    if (write.status && (!request || c->draining)) {
      finish(c, write);
      return;
    }
    if (write.status && !c->stopped) {
      /* STOP_SENDING can precede a rejection or a peer's CLOSE capsule.
       * Stop the upload, but give the response its own chance to finish. */
      c->stopped = true;
      nghttp3_conn_shutdown_stream_write(c->peer.h3, id);
    }
    if (events & xQuicEvent_Acked)
      rc = nghttp3_conn_update_ack_offset(c->peer.h3, id, xWtAckOffset(&c->peer, s->quic));
  }
  if (!rc && !c->draining && (request || (id & 1))) rc = read_stream(s);
  pump(c, rc, 0);
}

static void connection_event(void *arg, unsigned events) {
  WtClient *c      = arg;
  xErrno    status = xQuicConnStatus(c->peer.quic);
  if (status == xErrno_Again) return;
  if (status) {
    finish(c, xQuicConnError(c->peer.quic));
    return;
  }
  if (c->draining) return;
  unsigned hints = events & (xQuicEvent_Writable | xQuicEvent_Datagram);
  if (c->ready && !(events & xQuicEvent_Readable)) {
    xWtSignal(&c->peer, hints);
    return;
  }
  int rc = c->peer.h3 ? 0 : start_h3(c);
  if (rc == xErrno_Again) return;
  if (!rc) rc = accept_streams(c, xQuicDirection_Uni);
  if (!rc) rc = accept_streams(c, xQuicDirection_Bidi);
  pump(c, rc, hints);
}

static xErrno connect_address(WtClient *c, const xDnsAddr *addr) {
  char ip[INET6_ADDRSTRLEN];
  if (!addr || getnameinfo((const struct sockaddr *)&addr->addr, addr->addrlen, ip, sizeof(ip),
                           NULL, 0, NI_NUMERICHOST))
    return xErrno_DnsError;
  const char   *alpn[]  = {"h3", NULL};
  xTlsConf      tls     = {.ca = c->ca, .alpn = alpn};
  xQuicOptions  options = {.handshake_timeout_ms = c->timeout,
                           .idle_timeout_ms      = WT_IDLE_MS,
                           .datagram_queue       = X_WT_DATAGRAMS};
  xQuicEndpoint endpoint;
  const char   *bind_host = addr->family == AF_INET6 ? "::" : "0.0.0.0";
  xErrno        rc = xQuicEndpointBind(bind_host, 0, xQuicRole_Client, &tls, &options, &endpoint);
  if (rc) return rc;
  rc = xQuicEndpointConnect(endpoint, ip, c->url.port, c->url.host, &c->peer.quic);
  /* A successful connect retains the dedicated socket through connection teardown. */
  xQuicEndpointDestroy(endpoint);
  return rc;
}

static void resolved(xDnsResult *result, void *arg) {
  WtClient *c = arg;
  c->dns      = NULL;
  xErrno rc   = result ? result->error : xErrno_NoMemory;
  if (!rc) {
    const xDnsAddr *addr = result->addrs;
    if (!strcmp(c->url.host, "localhost")) {
      for (const xDnsAddr *a = addr; a; a = a->next) {
        if (a->family != AF_INET) continue;
        addr = a;
        break;
      }
    }
    rc = connect_address(c, addr);
  }
  xDnsResultFree(result);
  if (rc) {
    finish(c, local_error(rc));
    return;
  }
  xQuicConnSetNotify(c->peer.quic, connection_event, c);
  connection_event(c, 0);
}

xErrno xWebTransportConnect(const char *url, const xWebTransportOptions *options,
                            xWebTransport *out) {
  if (!out) return xErrno_InvalidArg;
  *out               = NULL;
  const char *origin = options ? options->origin : NULL;
  const char *ca     = options ? options->ca : NULL;
  if (!url || strchr(url, '#') || (origin && !xHttpClientValidOrigin(origin)))
    return xErrno_InvalidArg;
  if (!xEventLoopGetScheduler(xEventLoopCurrent())) return xErrno_InvalidContext;
  WtClient *c = calloc(1, sizeof(*c));
  if (!c) return xErrno_NoMemory;
  c->peer.shutdown = shutdown_client;
  if (xHttpUrlParse(&c->url, url) || !c->url.secure) return fail(c, xErrno_InvalidArg);
  c->origin = origin ? strdup(origin) : strndup(c->url.effective, c->url.path - c->url.effective);
  if (ca) c->ca = strdup(ca);
  if (!c->origin || (ca && !c->ca)) return fail(c, xErrno_NoMemory);
  c->timeout = options && options->timeout_ms ? options->timeout_ms : WT_HANDSHAKE_MS;
  c->timer   = xTimerStart(expired, c, cancelled, c->timeout, 0);
  if (!c->timer) return fail(c, xErrno_NoMemory);
  xWebTransport session = xWtAttach(&c->peer, 0);
  if (!session) return fail(c, xErrno_NoMemory);
  struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM};
  c->dns                = xDnsResolveManaged(c->url.host, NULL, &hints, resolved, dns_cancelled, c);
  if (!c->dns) {
    finish(c, local_error(xErrno_NoMemory));
    xWebTransportDestroy(session);
    return xErrno_NoMemory;
  }
  *out = session;
  return xErrno_Ok;
}

#endif /* X_HAS_WEBTRANSPORT */
