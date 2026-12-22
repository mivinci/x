/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * ws_handshake_server.c - WebSocket upgrade handshake (RFC 6455 §4.2)
 */

#include "server_private.h"
#include "ws_crypto.h"
#include "ws_private.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <x/base/compat.h>

/* RFC 6455 §4.2.2: magic GUID for Sec-WebSocket-Accept */
static const char WS_GUID[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

/* ───────────────────── Header helpers ───────────────────── */

/**
 * Find a header value in raw headers ("Key: Value\r\n" format).
 * Case-insensitive key match. Returns a pointer to the value
 * (within the headers string) and sets *len to the value length.
 * Returns NULL if not found.
 */
static const char *find_header(const char *headers, size_t headers_len, const char *key,
                               size_t *len) {
  size_t      key_len = strlen(key);
  const char *p       = headers;
  const char *end     = headers + headers_len;

  while (p < end) {
    /* Find end of this header line */
    const char *eol = (const char *)memmem(p, (size_t)(end - p), "\r\n", 2);
    if (!eol) eol = end;

    /* Check if this line starts with "key: " */
    size_t line_len = (size_t)(eol - p);
    if (line_len > key_len + 2 && strncasecmp(p, key, key_len) == 0 && p[key_len] == ':') {
      /* Skip ": " */
      const char *val = p + key_len + 1;
      while (val < eol && *val == ' ')
        val++;
      *len = (size_t)(eol - val);
      return val;
    }

    p = (eol < end) ? eol + 2 : end;
  }

  *len = 0;
  return NULL;
}

/**
 * Check if a header value contains a token (case-insensitive).
 * Handles comma-separated lists like "keep-alive, Upgrade".
 */
static int header_contains_token(const char *value, size_t value_len, const char *token) {
  size_t      token_len = strlen(token);
  const char *p         = value;
  const char *end       = value + value_len;

  while (p < end) {
    /* Skip whitespace and commas */
    while (p < end && (*p == ' ' || *p == ',' || *p == '\t'))
      p++;
    if (p >= end) break;

    /* Find end of this token */
    const char *tok_end = p;
    while (tok_end < end && *tok_end != ',' && *tok_end != ' ')
      tok_end++;

    size_t tok_len = (size_t)(tok_end - p);
    if (tok_len == token_len && strncasecmp(p, token, token_len) == 0) {
      return 1;
    }

    p = tok_end;
  }
  return 0;
}

/* ───────────────────── Handshake ───────────────────── */

/* An asynchronous handler may run after the HTTP parser has returned.
 * In that case no dispatch remains to finish an error response for us. */
static void upgrade_error(struct xHttpConn_ *conn, int status, const char *reason) {
  xHttpConnSendError(conn, status, reason);
  if (!conn->dispatch_depth) xHttpConnFlushWrite(conn);
}

/**
 * Upgrade an HTTP connection to WebSocket.
 *
 * Called from a regular HTTP handler (on_request or on_done). On success
 * the HTTP connection is hijacked and a new xWsConn is created.
 */
xErrno xWsUpgrade(xHttpCtx *ctx, const xWsCallbacks *callbacks, void *arg) {
  if (!ctx || !callbacks) return xErrno_InvalidArg;

  /* Recover the internal connection from the ctx.
   * ctx->internal_ points to the stream, which has a back-pointer
   * to the connection. */
  struct xHttpStream_ *stream = (struct xHttpStream_ *)ctx->internal_;
  if (!stream) return xErrno_InvalidArg;
  struct xHttpConn_ *conn = stream->conn;
  if (conn->closed || stream->writer.sent || stream->writer.streaming) return xErrno_InvalidState;
  if (conn->proto.version != xHttpVersion_H1) {
    xHttpCtxSetStatus(ctx, 400);
    xHttpCtxSend(ctx, NULL, 0);
    return xErrno_NotSupported;
  }
  struct xHttpServer_ *s = conn->server;
  if (s->drain_websockets) {
    upgrade_error(conn, 503, "Service Unavailable");
    return xErrno_Cancelled;
  }

  /* 1. Method must be GET */
  if (!ctx->method || strcmp(ctx->method, "GET") != 0) {
    upgrade_error(conn, 405, "Method Not Allowed");
    return xErrno_InvalidArg;
  }

  /* 2. Check required headers */
  size_t val_len;

  /* Upgrade: websocket */
  const char *upgrade = find_header(ctx->headers, ctx->headers_len, "Upgrade", &val_len);
  if (!upgrade || !header_contains_token(upgrade, val_len, "websocket")) {
    upgrade_error(conn, 400, "Missing Upgrade: websocket");
    return xErrno_InvalidArg;
  }

  /* Connection: Upgrade */
  const char *connection = find_header(ctx->headers, ctx->headers_len, "Connection", &val_len);
  if (!connection || !header_contains_token(connection, val_len, "Upgrade")) {
    upgrade_error(conn, 400, "Missing Connection: Upgrade");
    return xErrno_InvalidArg;
  }

  /* Sec-WebSocket-Version: 13 */
  const char *version =
    find_header(ctx->headers, ctx->headers_len, "Sec-WebSocket-Version", &val_len);
  if (!version || val_len != 2 || version[0] != '1' || version[1] != '3') {
    upgrade_error(conn, 400, "Unsupported WebSocket version");
    return xErrno_InvalidArg;
  }

  /* Sec-WebSocket-Key */
  size_t      key_len;
  const char *ws_key = find_header(ctx->headers, ctx->headers_len, "Sec-WebSocket-Key", &key_len);
  if (!ws_key || key_len == 0 || key_len > 128) {
    upgrade_error(conn, 400, "Missing Sec-WebSocket-Key");
    return xErrno_InvalidArg;
  }

  /* 3. Compute Sec-WebSocket-Accept:
   *    Base64(SHA1(key + GUID)) */
  char concat[256];
  if (key_len + sizeof(WS_GUID) > sizeof(concat)) {
    upgrade_error(conn, 400, "Key too long");
    return xErrno_InvalidArg;
  }
  memcpy(concat, ws_key, key_len);
  memcpy(concat + key_len, WS_GUID, sizeof(WS_GUID)); /* includes NUL */

  unsigned char sha1_digest[XWS_SHA1_DIGEST_SIZE];
  xWsSHA1((const unsigned char *)concat, key_len + sizeof(WS_GUID) - 1, sha1_digest);

  char accept_value[64];
  xWsBase64Encode(sha1_digest, XWS_SHA1_DIGEST_SIZE, accept_value, sizeof(accept_value));

#ifdef XHTTP_WS_DEFLATE
  /* 3b. Check for permessage-deflate extension offer */
  xWsDeflateParams deflate_params;
  memset(&deflate_params, 0, sizeof(deflate_params));
  int has_deflate = 0;
  {
    size_t      ext_len;
    const char *ext_val =
      find_header(ctx->headers, ctx->headers_len, "Sec-WebSocket-Extensions", &ext_len);
    if (ext_val && ext_len > 0) {
      has_deflate = (xWsDeflateParseOffer(ext_val, ext_len, &deflate_params) == 0);
    }
  }
#endif

  /* 4. Send 101 Switching Protocols response */
  char ext_resp_hdr[256];
  ext_resp_hdr[0] = '\0';
#ifdef XHTTP_WS_DEFLATE
  if (has_deflate) {
    char ext_val[192];
    if (xWsDeflateBuildServerResponse(&deflate_params, ext_val, sizeof(ext_val)) > 0) {
      snprintf(ext_resp_hdr, sizeof(ext_resp_hdr), "Sec-WebSocket-Extensions: %s\r\n", ext_val);
    }
  }
#endif

  char response[768];
  int  resp_len = snprintf(response, sizeof(response),
                           "HTTP/1.1 101 Switching Protocols\r\n"
                            "Upgrade: websocket\r\n"
                            "Connection: Upgrade\r\n"
                            "Sec-WebSocket-Accept: %s\r\n"
                            "%s"
                            "\r\n",
                           accept_value, ext_resp_hdr);

  if (resp_len < 0 || (size_t)resp_len >= sizeof(response)) {
    upgrade_error(conn, 500, "Internal Server Error");
    return xErrno_SysError;
  }

  /* Write the 101 response through the transport */
  xErrno err = xIOBufferAppend(&conn->write_buf, response, (size_t)resp_len);
  if (err != xErrno_Ok) {
    xHttpConnClose(conn);
    return err;
  }
  xHttpConnTryFlush(conn);
  if (conn->write_failed) {
    xHttpConnClose(conn);
    return xErrno_SysError;
  }

  /* 5. Transfer ownership only after the WebSocket has been created. */
  struct xWsConn_ *ws =
    xWsConnCreate(s, s->loop, conn->sock, conn->transport, callbacks, arg, s->idle_timeout_ms);

  if (!ws) {
    xHttpConnClose(conn);
    return xErrno_NoMemory;
  }

  /* Keep a partially written 101 ahead of frames sent from on_open. */
  err = xIOBufferAppendIOBuffer(&ws->read_buf, &conn->read_buf);
  if (err == xErrno_Ok) err = xIOBufferAppendIOBuffer(&ws->write_buf, &conn->write_buf);
  if (err == xErrno_Ok && !xIOBufferEmpty(&ws->write_buf)) {
    ws->writing = 1;
    err         = xSocketSetMask(ws->sock, xEvent_Read | xEvent_Write);
  }
  /* The HTTP close callback can destroy the server, including this
   * connection. Hold the WS storage until control returns here. */
  ++ws->dispatch_depth;
  if (err != xErrno_Ok) xWsConnDestroy(ws);
  xHttpConnHijack(conn);
  --ws->dispatch_depth;
  if (ws->close_state == xWsCloseState_Closed) {
    xWsConnDestroy(ws);
    return err != xErrno_Ok ? err : xErrno_Cancelled;
  }

#ifdef XHTTP_WS_DEFLATE
  /* Initialize deflate context if negotiated */
  if (has_deflate && deflate_params.enabled) {
    ws->deflate_params = deflate_params;
    ws->deflate_ctx    = xWsDeflateCreate(&deflate_params, 0);
    if (ws->deflate_ctx) {
      ws->parser.allow_rsv1 = 1;
    }
  }
#endif

  /* 6. The HTTP parser may have already read the first WebSocket frame. */
  xWsConnOpen(ws);

  return xErrno_Ok;
}
