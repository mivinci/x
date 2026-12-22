/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * client_private.h - Internal data structures for the xhttp module
 */

#ifndef XHTTP_CLIENT_PRIVATE_H
#define XHTTP_CLIENT_PRIVATE_H

#include <stdlib.h>
#include <string.h>

#include <curl/curl.h>

#include <x/base/base.h>
#include <x/base/log.h>
#include <x/buf/buf.h>
#include <x/http/client.h>

/* ───────────────────── Per-socket context ───────────────────── */

/* A multi handle owns both its connection cache and its wakeup timer. */
XDEF_STRUCT(xHttpPool_) {
  struct xHttpClient_ *owner;
  CURLM               *multi;
  xTimer               timer;
};

XDEF_STRUCT(xHttpSocketCtx_) {
  xEventSource src; /* event source handle from xEventAdd */
  int          fd;  /* the socket file descriptor         */
  xHttpPool_  *pool;
};

/* ───────────────────── Vtable for request polymorphism ───────────────── */

struct xHttpReq_;

/**
 * @brief Virtual table for request completion and cleanup.
 *
 * Different request types (oneshot HTTP, SSE, WebSocket) implement
 * their own handlers.
 */
XDEF_STRUCT(xHttpReqVtable) {
  void (*on_done)(struct xHttpReq_ *req, CURLcode result);
  void (*on_cleanup)(struct xHttpReq_ *req);
};

/* ───────────────────── Per-request context ───────────────────── */

XDEF_STRUCT(xHttpReq_) {
  const struct xHttpReqVtable *vt;     /**< vtable for polymorphism      */
  CURL                        *easy;   /* curl easy handle            */
  struct xHttpClient_         *client; /* back-pointer to client      */
  xHttpPool_                  *pool;
  void                        *arg;                     /* user argument               */
  char                         errbuf[CURL_ERROR_SIZE]; /* curl error   */

  /* For oneshot HTTP requests */
  xHttpCtx           ctx;          /* per-request context for callbacks   */
  xHttpDoneFunc      on_done;      /* completion callback                 */
  xHttpInitFunc      on_response;  /* called once after headers           */
  xHttpDataFunc      on_data;      /* per body chunk callback             */
  xHttpReadFunc      on_read;      /* request body provider               */
  int                headers_done; /* on_response has been called flag    */
  xBuffer            header_buf;   /* response headers                    */
  char              *post_data;    /* copy of POST body (owned)           */
  struct curl_slist *req_headers;  /* custom request headers              */
  /* Backpressure pause (on_data returned > 0) */
  xBuffer paused_buf;                /* single response chunk for redelivery */
  int     paused;                    /* non-zero while the transfer is paused */
  int     upload_paused;             /* on_read is waiting for input */
  int     upload_eof_after_response; /* last read ended an upload after a response chunk */

  /* Read timeout (idle body detection) */
  long   read_timeout_ms; /* idle threshold (0 = disabled)          */
  xTimer read_timer;      /* reset on each body chunk; fires on stall */

  struct xHttpReq_ *next; /* intrusive list link (client) */
};

/* With no explicit source, CURLOPT_POST would read from stdin. */
static inline void xHttpSetPost(CURL *easy, xHttpReadFunc on_read) {
  if (on_read)
    curl_easy_setopt(easy, CURLOPT_POST, 1L);
  else
    curl_easy_setopt(easy, CURLOPT_POSTFIELDS, "");
}

/* Both regular requests and SSE use the same pull callback. Never retain
 * libcurl's destination across a pause. */
static inline size_t xHttpReadUpload(char *buf, size_t size, size_t nmemb, void *userdata) {
  struct xHttpReq_ *req = (struct xHttpReq_ *)userdata;
  size_t            n   = req->on_read(buf, size * nmemb, req->arg);
  if (n == X_HTTP_READ_PAUSE || n == CURL_READFUNC_PAUSE) {
    req->upload_paused = 1;
    return CURL_READFUNC_PAUSE;
  }
  req->upload_eof_after_response = n == 0 && req->headers_done;
  return n == X_HTTP_READ_ABORT ? CURL_READFUNC_ABORT : n;
}

/* ───────────────────── Client internal structure ───────────────────── */

XDEF_STRUCT(xHttpClient_) {
  xHttpPool_   regular;
  xHttpPool_   strict_h3;      /* Lazily initialized. Redirects share only H3 connections. */
  xEventLoop   loop;           /* the event loop we are bound to      */
  unsigned     dispatch_depth; /* callbacks using the multi handle */
  int          in_transfer;    /* curl is executing data callbacks */
  int          closing;        /* destroy after the last callback */
  xHttpVersion http_ver;       /* default HTTP version for requests   */

  /* Redirect policy (client-level defaults) */
  int  follow_location; /* 0 = never follow; non-zero = follow  */
  long max_redirects;   /* effective limit, defaults to 10      */

  /* Timeouts (ms, 0 = no limit / use default) */
  long timeout_ms;         /* total transfer timeout             */
  long connect_timeout_ms; /* connect-phase-only timeout         */
  long read_timeout_ms;    /* idle body timeout, 0=off           */

  /* Identity / proxy (owned copies, freed on destroy) */
  char *user_agent; /* default User-Agent, or NULL         */
  char *proxy;      /* proxy URL, or NULL                  */
  char *no_proxy;   /* no_proxy patterns, or NULL           */

  /* TLS configuration (owned copies, freed on destroy) */
  char *tls_ca;           /* CA cert file path, or NULL          */
  char *tls_cert;         /* client certificate path, or NULL    */
  char *tls_key;          /* client private key path, or NULL    */
  char *tls_key_password; /* private key password, or NULL       */
  int   tls_skip_verify;  /* skip peer & host verification       */

  struct xHttpReq_ *reqs; /* linked list of in-flight requests   */
};

/* Shared by ordinary HTTP requests and SSE. Takes ownership on success. */
XCAPI_LOCAL(xErrno) xHttpSubmitTransfer(struct xHttpReq_ *req, const xHttpRequestConf *conf);
XCAPI_LOCAL(int) xHttpProtocolMatches(struct xHttpReq_ *req);

#endif /* XHTTP_CLIENT_PRIVATE_H */
