/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * ws_connect.c - WebSocket client handshake over the TCP/TLS connector.
 */

#include "ws_handshake_client.h"
#include "ws_private.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <x/base/compat.h>
#include <x/net/tcp.h>
#include <x/net/url.h>

#define XWS_DEFAULT_TIMEOUT_MS 10000
#define XWS_MAX_RESPONSE_SIZE 4096

/* DNS, TCP and TLS share the TCP connector's timer. After it hands off the
 * socket we use only the remaining time for the HTTP Upgrade exchange. */
XDEF_STRUCT(xWsConnector) {
  xEventLoop    loop;
  xWsCallbacks  callbacks;
  void         *user_arg;
  xTcpConnectOp pending;
  xTcpConn      tcp;
  uint64_t      deadline;
  xTimer        timer;

  xIOBuffer request;
  char      expected_accept[64];
  char      response[XWS_MAX_RESPONSE_SIZE];
  size_t    received;
};

static void connector_destroy(xWsConnector *c) {
  if (c->timer) xTimerStop(c->timer);
  xTcpConnClose(c->tcp);
  xIOBufferDeinit(&c->request);
  free(c);
}

static void connector_cancelled(void *arg) {
  xWsConnector *c = arg;
  c->timer        = NULL;
  connector_destroy(c);
}

void xWsConnectCancel(xWsConnectOp op) {
  xWsConnector *c = op;
  if (!c || c->loop != xEventLoopCurrent()) return;
  if (c->pending) {
    xTcpConnectCancel(c->pending); /* invokes connector_cancelled */
    return;
  }
  connector_destroy(c);
}

static void connector_fail(xWsConnector *c, uint16_t code) {
  xWsOnCloseFunc close = c->callbacks.on_close;
  void          *arg   = c->user_arg;
  connector_destroy(c);
  if (close) close(NULL, code, NULL, 0, arg);
}

static void connector_timeout(void *arg) {
  xWsConnector *c = arg;
  c->timer        = NULL;
  connector_fail(c, XWS_CLOSE_ABNORMAL);
}

static void connector_upgrade(xWsConnector *c, size_t headers) {
  if (xWsClientValidateUpgradeResponse(c->response, headers, c->expected_accept) < 0) {
    connector_fail(c, XWS_CLOSE_PROTOCOL_ERR);
    return;
  }

  struct xWsConn_ *ws = xWsConnCreate(NULL, c->loop, xTcpConnSocket(c->tcp),
                                      *xTcpConnTransport(c->tcp), &c->callbacks, c->user_arg, 0);
  if (!ws) {
    connector_fail(c, XWS_CLOSE_ABNORMAL);
    return;
  }
  xTcpConnTakeSocket(c->tcp);
  xTcpConnTakeTransport(c->tcp);

  /* A single read can contain the 101 response and multiple frames. */
  if (c->received > headers &&
      xIOBufferAppend(&ws->read_buf, c->response + headers, c->received - headers) != xErrno_Ok) {
    xWsConnDestroy(ws);
    connector_fail(c, XWS_CLOSE_ABNORMAL);
    return;
  }

#ifdef XHTTP_WS_DEFLATE
  xWsDeflateParams params;
  if (xWsClientParseDeflateResponse(c->response, headers, &params) == 0 && params.enabled) {
    ws->deflate_params = params;
    ws->deflate_ctx    = xWsDeflateCreate(&params, 1);
    if (!ws->deflate_ctx) {
      xWsConnDestroy(ws);
      connector_fail(c, XWS_CLOSE_ABNORMAL);
      return;
    }
    ws->parser.allow_rsv1 = 1;
  }
#endif
  connector_destroy(c);
  xWsConnOpen(ws);
}

static void connector_io(xSocket sock, xEventMask mask, void *arg) {
  xWsConnector *c = arg;
  if (!xIOBufferEmpty(&c->request)) {
    if (!(mask & xEvent_Write)) return;
    xTransport *transport = xTcpConnTransport(c->tcp);
    while (!xIOBufferEmpty(&c->request)) {
      ssize_t n = xIOBufferWriteWith(&c->request, transport->writev, transport->ctx);
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
      if (n <= 0) {
        connector_fail(c, XWS_CLOSE_ABNORMAL);
        return;
      }
    }
    if (xSocketSetMask(sock, xEvent_Read) != xErrno_Ok) {
      connector_fail(c, XWS_CLOSE_ABNORMAL);
      return;
    }
  }

  /* Keep reading until the header is complete or the transport blocks.
   * A TLS record boundary need not produce another readiness edge. */
  while (c->received < sizeof(c->response)) {
    ssize_t n = xTcpConnRecv(c->tcp, c->response + c->received, sizeof(c->response) - c->received);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
    if (n <= 0) {
      connector_fail(c, XWS_CLOSE_ABNORMAL);
      return;
    }
    size_t from = c->received > 3 ? c->received - 3 : 0;
    c->received += (size_t)n;
    const char *end = memmem(c->response + from, c->received - from, "\r\n\r\n", 4);
    if (end) {
      connector_upgrade(c, (size_t)(end - c->response) + 4);
      return;
    }
  }
  connector_fail(c, XWS_CLOSE_PROTOCOL_ERR);
}

static void connector_connected(xTcpConn tcp, xErrno err, void *arg) {
  xWsConnector *c = arg;
  c->pending      = NULL;
  c->tcp          = tcp;
  uint64_t now    = xMonoMs();
  if (err != xErrno_Ok || now >= c->deadline) {
    connector_fail(c, XWS_CLOSE_ABNORMAL);
    return;
  }
  c->timer     = xTimerStart(connector_timeout, c, connector_cancelled, c->deadline - now, 0);
  xSocket sock = xTcpConnSocket(tcp);
  if (!c->timer || xSocketSetCallback(sock, connector_io, c) != xErrno_Ok ||
      xSocketSetMask(sock, xEvent_Write) != xErrno_Ok) {
    connector_fail(c, XWS_CLOSE_ABNORMAL);
    return;
  }
  connector_io(sock, xEvent_Write, c);
}

static xErrno connector_start(xWsConnector *c, const xWsConnectConf *conf, const xUrl *url) {
  xTcpConnectConf tcp      = {0};
  xTlsConf        defaults = {0};
  if (url->scheme_len == 3 && strncasecmp(url->scheme, "wss", 3) == 0) {
    tcp.tls_ctx = conf->tls_ctx;
    tcp.tls     = conf->tls ? conf->tls : &defaults;
  } else if (url->scheme_len != 2 || strncasecmp(url->scheme, "ws", 2) != 0) {
    return xErrno_InvalidArg;
  }
  uint16_t port = xUrlPort(url);
  if (!port || url->fragment || url->userinfo || (url->port && !url->port_len) ||
      strpbrk(conf->url, " \t\r\n"))
    return xErrno_InvalidArg;
  if (xWsClientBuildUpgradeRequest(&c->request, url, conf->headers, c->expected_accept,
                                   sizeof(c->expected_accept)) < 0)
    return xErrno_InvalidArg;

  char *host = malloc(url->host_len + 1);
  if (!host) return xErrno_NoMemory;
  memcpy(host, url->host, url->host_len);
  host[url->host_len] = '\0';
  tcp.timeout_ms      = conf->timeout_ms > 0 ? conf->timeout_ms : XWS_DEFAULT_TIMEOUT_MS;
  c->deadline         = xMonoMs() + (uint64_t)tcp.timeout_ms;
  xErrno rc =
    xTcpConnectStart(host, port, &tcp, connector_connected, connector_cancelled, c, &c->pending);
  free(host);
  return rc;
}

xErrno xWsConnectStart(const xWsConnectConf *conf, const xWsCallbacks *callbacks, void *arg,
                       xWsConnectOp *out) {
  if (out) *out = NULL;
  xEventLoop loop = xEventLoopCurrent();
  if (!loop || !conf || !callbacks || !conf->url) return xErrno_InvalidArg;
  xUrl   url;
  xErrno rc = xUrlParse(conf->url, &url);
  if (rc != xErrno_Ok) return rc;
  xWsConnector *c = calloc(1, sizeof(*c));
  if (!c) {
    xUrlFree(&url);
    return xErrno_NoMemory;
  }
  c->loop      = loop;
  c->callbacks = *callbacks;
  c->user_arg  = arg;
  xIOBufferInit(&c->request);
  rc = connector_start(c, conf, &url);
  xUrlFree(&url);
  if (rc != xErrno_Ok)
    connector_destroy(c);
  else if (out)
    *out = c;
  return rc;
}

xErrno xWsConnect(const xWsConnectConf *conf, const xWsCallbacks *callbacks, void *arg) {
  return xWsConnectStart(conf, callbacks, arg, NULL);
}
