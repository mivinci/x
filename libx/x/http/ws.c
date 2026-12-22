/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * ws.c - WebSocket connection implementation
 */

#include "server_private.h"
#include "ws_private.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

#include <x/base/log.h>

/* Maximum iovec entries for writev */
#define XWS_MAX_IOV 64

/* ═══════════════════════════════════════════════════════════════════════════
 *  Forward declarations
 * ═══════════════════════════════════════════════════════════════════════════
 */

static void ws_on_event(xSocket sock, xEventMask mask, void *arg);
static void ws_read(struct xWsConn_ *conn);
static int  ws_valid_code(uint16_t code);
static int  ws_valid_text(const uint8_t *data, size_t len);
static void ws_try_flush(struct xWsConn_ *conn);
static void ws_process_frame(struct xWsConn_ *conn, xWsFrame *frame);
static void ws_fire_close(struct xWsConn_ *conn, uint16_t code, const char *reason, size_t len);
static void ws_idle_timeout(void *arg);
static void ws_reset_idle_timer(struct xWsConn_ *conn);

/* ═══════════════════════════════════════════════════════════════════════════
 *  Connection lifecycle
 * ═══════════════════════════════════════════════════════════════════════════
 */

struct xWsConn_ *xWsConnCreate(struct xHttpServer_ *server, xEventLoop loop, xSocket sock,
                               xTransport transport, const xWsCallbacks *callbacks, void *arg,
                               int timeout_ms) {
  struct xWsConn_ *conn = (struct xWsConn_ *)calloc(1, sizeof(struct xWsConn_));
  if (!conn) return NULL;

  conn->server    = server;
  conn->loop      = loop;
  conn->sock      = sock;
  conn->transport = transport;

  xIOBufferInit(&conn->read_buf);
  xIOBufferInit(&conn->write_buf);
  xIOBufferInit(&conn->frag_buf);

  xWsFrameParserInit(&conn->parser, server ? 1 : 0);

  conn->close_state = xWsCloseState_Open;
  conn->in_fragment = 0;
  conn->is_client   = (server == NULL) ? 1 : 0;
  conn->writing     = 0;

  if (callbacks) {
    conn->callbacks = *callbacks;
  }
  conn->user_arg = arg;

  conn->idle_timeout_ms = timeout_ms;
  conn->idle_timer      = NULL;

  /* The old owner still owns the socket until registration succeeds. */
  if (xSocketSetMask(sock, xEvent_Read) != xErrno_Ok ||
      xSocketSetCallback(sock, ws_on_event, conn) != xErrno_Ok) {
    conn->sock   = NULL;
    conn->server = NULL;
    xWsConnDestroy(conn);
    return NULL;
  }

  /* Add to server's WS connection list (server mode only) */
  if (server) {
    conn->prev = NULL;
    conn->next = server->ws_conns;
    if (server->ws_conns) {
      server->ws_conns->prev = conn;
    }
    server->ws_conns = conn;
  } else {
    conn->prev = NULL;
    conn->next = NULL;
  }

  /* Clear any HTTP-layer idle timeout timers that were set before
   * the WebSocket upgrade. The WS layer manages its own idle timer
   * via xTimerStart, so the socket-level timers from the
   * HTTP accept path must be cancelled to avoid use-after-free. */
  xSocketSetTimeout(sock, 0, 0);

  /* Start idle timer */
  ws_reset_idle_timer(conn);

  return conn;
}

static void ws_disconnect(struct xWsConn_ *conn) {
  conn->close_state = xWsCloseState_Closed;
  if (conn->server && conn->server->ws_drain_next == conn) conn->server->ws_drain_next = conn->next;
  /* Remove from server's WS connection list */
  if (conn->prev) {
    conn->prev->next = conn->next;
  } else if (conn->server) {
    conn->server->ws_conns = conn->next;
  }
  if (conn->next) {
    conn->next->prev = conn->prev;
  }

  conn->server = NULL;
  /* Cancel idle timer */
  if (conn->idle_timer) {
    xTimerStop(conn->idle_timer);
    conn->idle_timer = NULL;
  }

  /* Destroy transport */
  if (conn->transport.destroy) {
    conn->transport.destroy(conn->transport.ctx);
  }

  /* Destroy socket */
  xSocketDestroy(conn->sock);
  conn->sock = NULL;
}

void xWsConnDestroy(struct xWsConn_ *conn) {
  if (!conn) return;
  /* Detach immediately, even if the server is being destroyed from a
   * callback. The outermost dispatch still owns the frame and buffers. */
  if (conn->sock) ws_disconnect(conn);
  if (conn->dispatch_depth) return;

#ifdef XHTTP_WS_DEFLATE
  /* Destroy deflate context */
  xWsDeflateDestroy(conn->deflate_ctx);
#endif

  /* Free buffers */
  xIOBufferDeinit(&conn->read_buf);
  xIOBufferDeinit(&conn->write_buf);
  xIOBufferDeinit(&conn->frag_buf);

  /* Free close reason */
  free(conn->close_reason);

  /* Free any partially parsed frame payload */
  free(conn->parser.frame.payload);

  free(conn);
}

/* A callback can close this connection or destroy its entire server. Release
 * the socket immediately and retain frame storage through the outermost call. */
static void ws_leave(struct xWsConn_ *conn) {
  if (--conn->dispatch_depth == 0 && conn->close_state == xWsCloseState_Closed)
    xWsConnDestroy(conn);
}

static xErrno ws_update_mask(struct xWsConn_ *conn) {
  xEventMask mask =
    conn->paused || conn->close_state == xWsCloseState_CloseReceived ? 0 : xEvent_Read;
  if (conn->writing) mask |= xEvent_Write;
  return xSocketSetMask(conn->sock, mask);
}

void xWsConnOpen(struct xWsConn_ *conn) {
  ++conn->dispatch_depth;
  conn->opened = 1;
  if (conn->callbacks.on_open) conn->callbacks.on_open(conn, conn->user_arg);
  ws_read(conn);
  ws_leave(conn);
}

static void ws_fire_close(struct xWsConn_ *conn, uint16_t code, const char *reason, size_t len) {
  if (conn->close_state == xWsCloseState_Closed) return;
  struct xHttpServer_ *server = conn->server;
  if (server) ++server->closing;
  ws_disconnect(conn);
  if (conn->callbacks.on_close) conn->callbacks.on_close(conn, code, reason, len, conn->user_arg);
  if (server) xHttpServerFinishClose(server);
}

void xWsAbort(xWsConn handle) {
  struct xWsConn_ *conn = handle;
  if (!conn || conn->close_state == xWsCloseState_Closed) return;
  ++conn->dispatch_depth;
  ws_fire_close(conn, XWS_CLOSE_ABNORMAL, NULL, 0);
  ws_leave(conn);
}

static int ws_close_timer(struct xWsConn_ *conn) {
  if (conn->idle_timer) xTimerStop(conn->idle_timer);
  uint64_t ms      = conn->flow.close_timeout_ms;
  conn->idle_timer = xTimerStart(ws_idle_timeout, conn, NULL, ms ? ms : 5000, 0);
  return conn->idle_timer != NULL;
}

void xWsConnClose(struct xWsConn_ *conn, uint16_t code, const char *reason, size_t len) {
  if (conn->close_state != xWsCloseState_Open) return;

  ++conn->dispatch_depth;
  conn->close_state = xWsCloseState_CloseSent;
  conn->close_code  = code;
  int resume        = conn->paused;
  conn->paused      = 0;
  if (xWsFrameEncodeClose(&conn->write_buf, code, reason, len, conn->is_client) < 0 ||
      !ws_close_timer(conn) || (resume && ws_update_mask(conn) != xErrno_Ok)) {
    ws_fire_close(conn, XWS_CLOSE_ABNORMAL, NULL, 0);
  } else {
    ws_try_flush(conn);
    if (resume) ws_read(conn);
  }
  ws_leave(conn);
}

xErrno xWsClose(xWsConn handle, uint16_t code) {
  struct xWsConn_ *conn = handle;
  if (!conn || !ws_valid_code(code)) return xErrno_InvalidArg;
  xWsConnClose(conn, code, NULL, 0);
  return xErrno_Ok;
}

/* ───────────────────── Flow control ───────────────────── */

xErrno xWsSetFlowControl(xWsConn handle, const xWsFlowControl *flow) {
  struct xWsConn_ *conn = handle;
  if (!conn || !flow || flow->close_timeout_ms > INT64_MAX) return xErrno_InvalidArg;
  if (conn->close_state != xWsCloseState_Open || conn->in_fragment ||
      conn->parser.phase != xWsFrameParserPhase_Header)
    return xErrno_InvalidState;
  conn->flow = *flow;
  return xErrno_Ok;
}

xErrno xWsPause(xWsConn handle) {
  struct xWsConn_ *conn = handle;
  if (!conn) return xErrno_InvalidArg;
  if (conn->close_state != xWsCloseState_Open) return xErrno_InvalidState;
  if (conn->paused) return xErrno_Ok;
  conn->paused = 1;
  xErrno rc    = ws_update_mask(conn);
  if (rc != xErrno_Ok) conn->paused = 0;
  return rc;
}

xErrno xWsResume(xWsConn handle) {
  struct xWsConn_ *conn = handle;
  if (!conn) return xErrno_InvalidArg;
  if (conn->close_state != xWsCloseState_Open) return xErrno_InvalidState;
  if (!conn->paused) return xErrno_Ok;
  conn->paused = 0;
  xErrno rc    = ws_update_mask(conn);
  if (rc != xErrno_Ok) {
    conn->paused = 1;
    return rc;
  }
  ++conn->dispatch_depth;
  ws_read(conn);
  ws_leave(conn);
  return xErrno_Ok;
}

size_t xWsBufferedAmount(xWsConn handle) {
  struct xWsConn_ *conn = handle;
  return conn ? xIOBufferLen(&conn->write_buf) : 0;
}

int xWsIsOpen(xWsConn handle) {
  struct xWsConn_ *conn = handle;
  return conn && conn->close_state == xWsCloseState_Open;
}

static size_t ws_header_size(size_t len, int masked) {
  return (len < 126 ? 2u : len <= 65535 ? 4u : 10u) + (masked ? 4u : 0u);
}

xErrno xWsSend(xWsConn handle, xWsOpcode opcode, const void *payload, size_t len) {
  struct xWsConn_ *conn = handle;
  if (!conn || (!payload && len) || (opcode != xWsOpcode_Text && opcode != xWsOpcode_Binary))
    return xErrno_InvalidArg;
  if (conn->close_state != xWsCloseState_Open) return xErrno_InvalidState;

  size_t limit  = conn->flow.max_write_bytes;
  size_t queued = xIOBufferLen(&conn->write_buf);
  size_t header = ws_header_size(len, conn->is_client);
  if (!limit) limit = SIZE_MAX;
  if (len > limit || header > limit - len) return xErrno_InvalidArg;
  if (queued > limit - len - header) return xErrno_Again;

  if (opcode == xWsOpcode_Text && !ws_valid_text(payload, len)) return xErrno_InvalidArg;
  uint8_t *compressed = NULL;
#ifdef XHTTP_WS_DEFLATE
  /* A refused frame must not advance a shared compression dictionary. Send
   * a plain frame if there isn't room for even worst-case deflate expansion. */
  size_t space = limit - queued;
  if (conn->deflate_ctx && len && len <= UINT32_MAX / 2 && space - len >= len / 4 + 80) {
    size_t size = 0;
    if (xWsDeflateCompress(conn->deflate_ctx, payload, len, &compressed, &size) < 0 ||
        size > space || ws_header_size(size, conn->is_client) > space - size) {
      free(compressed);
      xWsAbort(handle);
      return xErrno_SysError;
    }
    payload = compressed;
    len     = size;
  }
#endif
  int rc = xWsFrameEncodeEx(&conn->write_buf, 1, compressed != NULL, (uint8_t)opcode, payload, len,
                            conn->is_client);
  free(compressed);
  if (rc < 0) {
    /* Encoding can fail after appending a partial header. */
    xWsAbort(handle);
    return xErrno_NoMemory;
  }
  ++conn->dispatch_depth;
  ws_try_flush(conn);
  int closed = conn->close_state == xWsCloseState_Closed;
  ws_leave(conn);
  return closed ? xErrno_SysError : xErrno_Ok;
}

/* ───────────────────── Write completion ───────────────────── */

static void ws_try_flush(struct xWsConn_ *conn) {
  while (!xIOBufferEmpty(&conn->write_buf)) {
    struct iovec iov[XWS_MAX_IOV];
    int          cnt = xIOBufferReadIov(&conn->write_buf, iov, XWS_MAX_IOV);
    ssize_t n = conn->transport.writev(conn->transport.ctx, iov, cnt);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (!conn->writing) {
        conn->writing = 1;
        if (ws_update_mask(conn) != xErrno_Ok) ws_fire_close(conn, XWS_CLOSE_ABNORMAL, NULL, 0);
      }
      return;
    }
    if (n <= 0) {
      ws_fire_close(conn, XWS_CLOSE_ABNORMAL, NULL, 0);
      return;
    }
    xIOBufferConsume(&conn->write_buf, (size_t)n);
  }

  if (conn->writing) {
    conn->writing = 0;
    if (ws_update_mask(conn) != xErrno_Ok) {
      ws_fire_close(conn, XWS_CLOSE_ABNORMAL, NULL, 0);
      return;
    }
    if (conn->flow.on_drain) conn->flow.on_drain(conn, conn->user_arg);
  }
  if (conn->close_state == xWsCloseState_CloseReceived)
    ws_fire_close(conn, conn->close_code, conn->close_reason, conn->close_reason_len);
}

static void ws_idle_timeout(void *arg) {
  struct xWsConn_ *conn = arg;
  conn->idle_timer      = NULL;
  if (conn->close_state == xWsCloseState_Open)
    xWsConnClose(conn, XWS_CLOSE_GOING_AWAY, NULL, 0);
  else
    xWsAbort(conn);
}

static void ws_reset_idle_timer(struct xWsConn_ *conn) {
  if (conn->idle_timeout_ms <= 0 || conn->close_state != xWsCloseState_Open) return;
  if (conn->idle_timer) xTimerStop(conn->idle_timer);
  conn->idle_timer = xTimerStart(ws_idle_timeout, conn, NULL, (uint64_t)conn->idle_timeout_ms, 0);
}

/* ───────────────────── Frame processing ───────────────────── */

static int ws_valid_code(uint16_t code) {
  return (code >= 1000 && code <= 1014 && code != 1004 && code != 1005 && code != 1006) ||
         (code >= 3000 && code < 5000);
}

/* Check entire text messages after reassembly, including split code points. */
static int ws_valid_text(const uint8_t *data, size_t len) {
  for (size_t i = 0; i < len;) {
    uint8_t first = data[i++];
    if (first < 0x80) continue;
    if (first < 0xc2 || first > 0xf4) return 0;
    size_t more = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
    if (len - i < more) return 0;
    if ((first == 0xe0 && data[i] < 0xa0) || (first == 0xed && data[i] >= 0xa0) ||
        (first == 0xf0 && data[i] < 0x90) || (first == 0xf4 && data[i] >= 0x90))
      return 0;
    while (more--) {
      if ((data[i++] & 0xc0) != 0x80) return 0;
    }
  }
  return 1;
}

/* A malformed stream cannot be parsed through to the peer's reply. Finish
 * as soon as our Close frame has drained, with a deadline for blocked writes. */
static void ws_fail(struct xWsConn_ *conn, uint16_t code) {
  if (conn->close_state != xWsCloseState_Open) {
    ws_fire_close(conn, code, NULL, 0);
    return;
  }
  conn->close_state = xWsCloseState_CloseReceived;
  conn->close_code  = code;
  if (xWsFrameEncodeClose(&conn->write_buf, code, NULL, 0, conn->is_client) < 0 ||
      !ws_close_timer(conn) || ws_update_mask(conn) != xErrno_Ok) {
    ws_fire_close(conn, code, NULL, 0);
    return;
  }
  ws_try_flush(conn);
}

static void ws_peer_close(struct xWsConn_ *conn, const xWsFrame *frame) {
  uint16_t    code   = XWS_CLOSE_NO_STATUS;
  const char *reason = NULL;
  size_t      len    = 0;
  if (frame->payload_len == 1) {
    ws_fail(conn, XWS_CLOSE_PROTOCOL_ERR);
    return;
  }
  if (frame->payload_len >= 2) {
    code = (uint16_t)((frame->payload[0] << 8) | frame->payload[1]);
    if (!ws_valid_code(code)) {
      ws_fail(conn, XWS_CLOSE_PROTOCOL_ERR);
      return;
    }
    len = (size_t)frame->payload_len - 2;
    if (!ws_valid_text(frame->payload + 2, len)) {
      ws_fail(conn, XWS_CLOSE_INVALID_DATA);
      return;
    }
    if (len) reason = (const char *)frame->payload + 2;
  }
  int sent = conn->close_state == xWsCloseState_CloseSent;
  if (sent && xIOBufferEmpty(&conn->write_buf)) {
    ws_fire_close(conn, code, reason, len);
    return;
  }
  conn->close_state = xWsCloseState_CloseReceived;
  conn->close_code  = code;
  if (len) {
    conn->close_reason = malloc(len);
    if (conn->close_reason) {
      memcpy(conn->close_reason, reason, len);
      conn->close_reason_len = len;
    }
  }
  /* A simultaneous Close can arrive before our last write has drained.
   * In that case retain the existing frame and its original deadline. */
  if ((!sent && (xWsFrameEncode(&conn->write_buf, 1, XWS_OPCODE_CLOSE, frame->payload,
                                (size_t)frame->payload_len, conn->is_client) < 0 ||
                 !ws_close_timer(conn))) ||
      ws_update_mask(conn) != xErrno_Ok) {
    ws_fire_close(conn, XWS_CLOSE_ABNORMAL, NULL, 0);
    return;
  }
  ws_try_flush(conn);
}

static void ws_deliver(struct xWsConn_ *conn, uint8_t opcode, const uint8_t *data, size_t len,
                       int compressed) {
  uint8_t *inflated = NULL;
#ifdef XHTTP_WS_DEFLATE
  if (compressed) {
    size_t limit = conn->flow.max_message_bytes;
    int    rc    = limit
                     ? xWsDeflateDecompressLimited(conn->deflate_ctx, data, len, &inflated, &len, limit)
                     : xWsDeflateDecompress(conn->deflate_ctx, data, len, &inflated, &len);
    if (rc < 0) {
      ws_fail(conn, rc == -2 ? XWS_CLOSE_TOO_LARGE : XWS_CLOSE_PROTOCOL_ERR);
      return;
    }
    data = inflated;
  }
#else
  (void)compressed;
#endif
  if (opcode == XWS_OPCODE_TEXT && !ws_valid_text(data, len)) {
    ws_fail(conn, XWS_CLOSE_INVALID_DATA);
  } else if (conn->callbacks.on_message) {
    conn->callbacks.on_message(conn, (xWsOpcode)opcode, data, len, conn->user_arg);
  }
  free(inflated);
}

static void ws_process_frame(struct xWsConn_ *conn, xWsFrame *frame) {
  size_t len = (size_t)frame->payload_len;
  if (frame->opcode == XWS_OPCODE_CLOSE) {
    ws_peer_close(conn, frame);
    return;
  }
  if (conn->close_state != xWsCloseState_Open) return;

  switch (frame->opcode) {
  case XWS_OPCODE_PING: {
    /* Bound automatic Pong traffic too when the peer stops reading. */
    size_t limit = conn->flow.max_write_bytes;
    if (limit && xIOBufferLen(&conn->write_buf) > limit) {
      ws_fail(conn, XWS_CLOSE_POLICY);
      return;
    }
    if (xWsFrameEncode(&conn->write_buf, 1, XWS_OPCODE_PONG, frame->payload, len, conn->is_client) <
        0) {
      ws_fire_close(conn, XWS_CLOSE_ABNORMAL, NULL, 0);
      return;
    }
    ws_try_flush(conn);
    return;
  }
  case XWS_OPCODE_PONG:
    return;
  case XWS_OPCODE_TEXT:
  case XWS_OPCODE_BINARY:
    if (conn->in_fragment) {
      ws_fail(conn, XWS_CLOSE_PROTOCOL_ERR);
      return;
    }
    if (frame->fin) {
      ws_deliver(conn, frame->opcode, frame->payload, len, frame->rsv1);
      return;
    }
    conn->in_fragment     = 1;
    conn->frag_opcode     = frame->opcode;
    conn->frag_compressed = frame->rsv1;
    break;
  case XWS_OPCODE_CONTINUATION:
    if (!conn->in_fragment || frame->rsv1) {
      ws_fail(conn, XWS_CLOSE_PROTOCOL_ERR);
      return;
    }
    break;
  default:
    ws_fail(conn, XWS_CLOSE_PROTOCOL_ERR);
    return;
  }

  if (len && xIOBufferAppend(&conn->frag_buf, frame->payload, len) != xErrno_Ok) {
    ws_fail(conn, XWS_CLOSE_INTERNAL_ERR);
    return;
  }
  if (!frame->fin) return;
  conn->in_fragment  = 0;
  size_t   total     = xIOBufferLen(&conn->frag_buf);
  uint8_t *assembled = total ? malloc(total) : NULL;
  if (total && !assembled) {
    ws_fail(conn, XWS_CLOSE_INTERNAL_ERR);
    return;
  }
  if (total) xIOBufferCopyTo(&conn->frag_buf, assembled);
  xIOBufferReset(&conn->frag_buf);
  ws_deliver(conn, conn->frag_opcode, assembled, total, conn->frag_compressed);
  free(assembled);
}

static xWsFrameResult ws_parse(struct xWsConn_ *conn) {
  size_t limit      = conn->flow.max_message_bytes;
  size_t compressed = XWS_DEFAULT_MAX_PAYLOAD;
  if (!limit) {
    limit = XWS_DEFAULT_MAX_PAYLOAD;
  } else if (conn->parser.allow_rsv1) {
    /* Only compressed messages need room for deflate overhead. Inflation
     * independently enforces the exact application limit. */
    size_t overhead = limit / 16 + 64;
    compressed      = limit > SIZE_MAX - overhead ? SIZE_MAX : limit + overhead;
  }
  if (conn->in_fragment) {
    if (conn->frag_compressed) limit = compressed;
    limit -= xIOBufferLen(&conn->frag_buf);
  }
  return xWsFrameParseLimited(&conn->parser, &conn->read_buf, limit, compressed);
}

/* Parse before reading the next block. This bounds read-ahead, preserves
 * frames followed immediately by EOF and handles TLS records already held by
 * the transport. Resume re-enters here even without a fresh readiness edge. */
static void ws_read(struct xWsConn_ *conn) {
  if (conn->reading) return;
  conn->reading = 1;
  int received  = 0;
  while (!conn->paused && (conn->close_state == xWsCloseState_Open ||
                           conn->close_state == xWsCloseState_CloseSent)) {
    xWsFrameResult result = ws_parse(conn);
    if (result == xWsFrameResult_Ok) {
      ws_process_frame(conn, &conn->parser.frame);
      free(conn->parser.frame.payload);
      xWsFrameParserReset(&conn->parser);
      continue;
    }
    if (result != xWsFrameResult_NeedMore) {
      ws_fail(conn,
              result == xWsFrameResult_TooLarge ? XWS_CLOSE_TOO_LARGE : XWS_CLOSE_PROTOCOL_ERR);
      break;
    }
    errno     = 0;
    ssize_t n = xIOBufferReadWith(&conn->read_buf, conn->transport.read, conn->transport.ctx);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
    if (n <= 0) {
      ws_fire_close(conn, XWS_CLOSE_ABNORMAL, NULL, 0);
      break;
    }
    received = 1;
  }
  if (received) ws_reset_idle_timer(conn);
  conn->reading = 0;
}

static void ws_on_event(xSocket sock, xEventMask mask, void *arg) {
  struct xWsConn_ *conn = arg;
  (void)sock;
  if (mask & xEvent_Timeout) {
    if (conn->idle_timer) xTimerStop(conn->idle_timer);
    ws_idle_timeout(conn);
    return;
  }
  ++conn->dispatch_depth;
  if ((mask & xEvent_Write) && conn->writing) ws_try_flush(conn);
  if (mask & xEvent_Read) ws_read(conn);
  ws_leave(conn);
}
