/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * ws_connect_test.cpp - WebSocket client integration tests
 */

#include "server_private.h"
#include "server_test_helper.h"
#include "ws_crypto.h"
#include "ws_handshake_client.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include <gtest/gtest.h>

#include <x/base/event.h>
#include <x/http/server.h>
#include <x/http/ws.h>

/* ═══════════════════════════════════════════════════════════════════
 *  Shared callback state
 * ═══════════════════════════════════════════════════════════════════
 */

struct WsClientCtx {
  std::atomic<int> open_count{0};
  std::atomic<int> message_count{0};
  std::atomic<int> close_count{0};
  std::string      last_message;
  xWsOpcode        last_opcode{xWsOpcode_Text};
  uint16_t         close_code{0};
  xWsConn          conn{nullptr};
};

static void client_on_open(xWsConn conn, void *arg) {
  auto *ctx = reinterpret_cast<WsClientCtx *>(arg);
  ctx->open_count++;
  ctx->conn = conn;
}

static void client_on_message(xWsConn conn, xWsOpcode opcode, const void *payload, size_t len,
                              void *arg) {
  (void)conn;
  auto *ctx = reinterpret_cast<WsClientCtx *>(arg);
  ctx->message_count++;
  ctx->last_opcode = opcode;
  if (payload && len > 0) {
    ctx->last_message = std::string(static_cast<const char *>(payload), len);
  } else {
    ctx->last_message.clear();
  }
}

static void client_on_close(xWsConn conn, uint16_t code, const char *reason, size_t len,
                            void *arg) {
  (void)conn;
  (void)reason;
  (void)len;
  auto *ctx = reinterpret_cast<WsClientCtx *>(arg);
  ctx->close_count++;
  ctx->close_code = code;
}

/* ═══════════════════════════════════════════════════════════════════
 *  Server-side callbacks (echo server)
 * ═══════════════════════════════════════════════════════════════════
 */

struct WsServerCtx {
  std::atomic<int> open_count{0};
  std::atomic<int> message_count{0};
  std::atomic<int> close_count{0};
  xWsConn          conn{nullptr};
};

static void server_on_open(xWsConn conn, void *arg) {
  auto *ctx = reinterpret_cast<WsServerCtx *>(arg);
  ctx->open_count++;
  ctx->conn = conn;
}

static void server_on_message(xWsConn conn, xWsOpcode opcode, const void *payload, size_t len,
                              void *arg) {
  auto *ctx = reinterpret_cast<WsServerCtx *>(arg);
  ctx->message_count++;
  /* Echo back */
  xWsSend(conn, opcode, payload, len);
}

static void server_on_close(xWsConn conn, uint16_t code, const char *reason, size_t len,
                            void *arg) {
  (void)code;
  (void)conn;
  (void)reason;
  (void)len;
  auto *ctx = reinterpret_cast<WsServerCtx *>(arg);
  ctx->close_count++;
}

static void ws_echo_handler(xHttpCtx *ctx, void *arg) {
  WsServerCtx *sctx = reinterpret_cast<WsServerCtx *>(arg);
  xWsCallbacks cbs  = {};
  cbs.on_open       = server_on_open;
  cbs.on_message    = server_on_message;
  cbs.on_close      = server_on_close;
  xWsUpgrade(ctx, &cbs, sctx);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Test fixture
 * ═══════════════════════════════════════════════════════════════════
 */

class WsConnectTest : public HttpServerTest {
protected:
  WsServerCtx server_ctx;
  WsClientCtx client_ctx;

  void SetUpEchoServer(const std::string &path = "/ws") {
    std::string pattern = "GET " + path;
    route(pattern.c_str(), ws_echo_handler, &server_ctx);
  }
};

/* ═══════════════════════════════════════════════════════════════════
 *  Tests
 * ═══════════════════════════════════════════════════════════════════
 */

TEST(WsUpgradeRequestTest, BracketsIpv6HostsAndPreservesPathAndQuery) {
  const struct {
    const char *url;
    const char *prefix;
  } cases[] = {
    {"ws://[::1]:8080/echo?x=1", "GET /echo?x=1 HTTP/1.1\r\nHost: [::1]:8080\r\n"},
    {"wss://[::1]", "GET / HTTP/1.1\r\nHost: [::1]\r\n"},
    {"ws://localhost:9000", "GET / HTTP/1.1\r\nHost: localhost:9000\r\n"},
  };
  for (const auto &item : cases) {
    xUrl url = {};
    ASSERT_EQ(xUrlParse(item.url, &url), xErrno_Ok);
    xIOBuffer io;
    xIOBufferInit(&io);
    char accept[64];
    EXPECT_EQ(xWsClientBuildUpgradeRequest(&io, &url, nullptr, accept, sizeof(accept)), 0);
    std::string request(xIOBufferLen(&io), '\0');
    if (!request.empty()) xIOBufferCopyTo(&io, &request[0]);
    xIOBufferDeinit(&io);
    xUrlFree(&url);
    EXPECT_EQ(request.find(item.prefix), 0u) << item.url;
  }
}

TEST_F(WsConnectTest, ConnectAndEcho) {
  SetUpEchoServer();
  listen_and_pump();

  /* Build ws:// URL */
  char url[128];
  snprintf(url, sizeof(url), "ws://127.0.0.1:%u/ws", port);

  xWsConnectConf conf = {};
  conf.url            = url;

  xWsCallbacks cbs = {};
  cbs.on_open      = client_on_open;
  cbs.on_message   = client_on_message;
  cbs.on_close     = client_on_close;

  xErrno err = xWsConnect(&conf, &cbs, &client_ctx);
  ASSERT_EQ(err, xErrno_Ok);

  /* Pump until connected */
  for (int i = 0; i < 100 && client_ctx.open_count == 0; i++) {
    run_for(loop, 10);
  }
  ASSERT_EQ(client_ctx.open_count.load(), 1);
  ASSERT_NE(client_ctx.conn, nullptr);

  /* Send a message */
  const char *msg = "Hello from client!";
  err             = xWsSend(client_ctx.conn, xWsOpcode_Text, msg, strlen(msg));
  ASSERT_EQ(err, xErrno_Ok);

  /* Pump until echo received */
  for (int i = 0; i < 100 && client_ctx.message_count == 0; i++) {
    run_for(loop, 10);
  }
  EXPECT_EQ(client_ctx.message_count.load(), 1);
  EXPECT_EQ(client_ctx.last_message, "Hello from client!");
  EXPECT_EQ(client_ctx.last_opcode, xWsOpcode_Text);

  /* Close gracefully */
  xWsClose(client_ctx.conn, 1000);
  for (int i = 0; i < 100 && client_ctx.close_count == 0; i++) {
    run_for(loop, 10);
  }
  EXPECT_GE(client_ctx.close_count.load(), 1);
}

TEST_F(WsConnectTest, ConnectBinaryMessage) {
  SetUpEchoServer();
  listen_and_pump();

  char url[128];
  snprintf(url, sizeof(url), "ws://127.0.0.1:%u/ws", port);

  xWsConnectConf conf = {};
  conf.url            = url;

  xWsCallbacks cbs = {};
  cbs.on_open      = client_on_open;
  cbs.on_message   = client_on_message;
  cbs.on_close     = client_on_close;

  xErrno err = xWsConnect(&conf, &cbs, &client_ctx);
  ASSERT_EQ(err, xErrno_Ok);

  for (int i = 0; i < 100 && client_ctx.open_count == 0; i++)
    run_for(loop, 10);
  ASSERT_EQ(client_ctx.open_count.load(), 1);

  /* Send binary data */
  uint8_t data[] = {0x00, 0x01, 0x02, 0xFF, 0xFE};
  err            = xWsSend(client_ctx.conn, xWsOpcode_Binary, data, sizeof(data));
  ASSERT_EQ(err, xErrno_Ok);

  for (int i = 0; i < 100 && client_ctx.message_count == 0; i++)
    run_for(loop, 10);
  EXPECT_EQ(client_ctx.message_count.load(), 1);
  EXPECT_EQ(client_ctx.last_opcode, xWsOpcode_Binary);
  EXPECT_EQ(client_ctx.last_message.size(), sizeof(data));

  xWsClose(client_ctx.conn, 1000);
  for (int i = 0; i < 100 && client_ctx.close_count == 0; i++)
    run_for(loop, 10);
}

TEST_F(WsConnectTest, InvalidUrl) {
  xWsConnectConf conf = {};
  conf.url            = "not-a-url";

  xWsCallbacks cbs = {};
  cbs.on_open      = client_on_open;
  cbs.on_close     = client_on_close;

  xErrno err = xWsConnect(&conf, &cbs, &client_ctx);
  EXPECT_NE(err, xErrno_Ok);
  EXPECT_EQ(client_ctx.open_count.load(), 0);
}

TEST_F(WsConnectTest, NullUrl) {
  xWsConnectConf conf = {};
  conf.url            = nullptr;

  xWsCallbacks cbs = {};
  xErrno       err = xWsConnect(&conf, &cbs, &client_ctx);
  EXPECT_EQ(err, xErrno_InvalidArg);
}

TEST_F(WsConnectTest, WrongScheme) {
  xWsConnectConf conf = {};
  conf.url            = "http://127.0.0.1:8080/ws";

  xWsCallbacks cbs = {};
  cbs.on_close     = client_on_close;

  xErrno err = xWsConnect(&conf, &cbs, &client_ctx);
  EXPECT_EQ(err, xErrno_InvalidArg);
}

TEST_F(WsConnectTest, ConnectionRefused) {
  /* Connect to a port with nothing listening */
  uint16_t dead_port = find_free_port();

  char url[128];
  snprintf(url, sizeof(url), "ws://127.0.0.1:%u/ws", dead_port);

  xWsConnectConf conf = {};
  conf.url            = url;
  conf.timeout_ms     = 2000;

  xWsCallbacks cbs = {};
  cbs.on_open      = client_on_open;
  cbs.on_close     = client_on_close;

  xErrno err = xWsConnect(&conf, &cbs, &client_ctx);
  ASSERT_EQ(err, xErrno_Ok);

  /* Pump until on_close fires (connection refused) */
  for (int i = 0; i < 200 && client_ctx.close_count == 0; i++) {
    run_for(loop, 10);
  }
  EXPECT_EQ(client_ctx.open_count.load(), 0);
  EXPECT_GE(client_ctx.close_count.load(), 1);
}

TEST_F(WsConnectTest, ConnectWithPath) {
  SetUpEchoServer("/chat");
  listen_and_pump();

  char url[128];
  snprintf(url, sizeof(url), "ws://127.0.0.1:%u/chat", port);

  xWsConnectConf conf = {};
  conf.url            = url;

  xWsCallbacks cbs = {};
  cbs.on_open      = client_on_open;
  cbs.on_message   = client_on_message;
  cbs.on_close     = client_on_close;

  xErrno err = xWsConnect(&conf, &cbs, &client_ctx);
  ASSERT_EQ(err, xErrno_Ok);

  for (int i = 0; i < 100 && client_ctx.open_count == 0; i++)
    run_for(loop, 10);
  EXPECT_EQ(client_ctx.open_count.load(), 1);

  xWsClose(client_ctx.conn, 1000);
  for (int i = 0; i < 100 && client_ctx.close_count == 0; i++)
    run_for(loop, 10);
}

TEST_F(WsConnectTest, CancelDuringDnsAndBeforeUpgradeResponse) {
  std::atomic<int> requests{0};
  route(
    "GET /waiting", [](xHttpCtx *, void *arg) { ++*static_cast<std::atomic<int> *>(arg); },
    &requests);
  listen_and_pump();
  char url[128];
  std::snprintf(url, sizeof(url), "ws://127.0.0.1:%u/waiting", port);
  xWsConnectConf conf    = {};
  conf.url               = url;
  xWsCallbacks callbacks = {};
  callbacks.on_open      = client_on_open;
  callbacks.on_close     = client_on_close;
  xWsConnectOp op        = nullptr;
  ASSERT_EQ(xWsConnectStart(&conf, &callbacks, &client_ctx, &op), xErrno_Ok);
  ASSERT_NE(op, nullptr);
  xWsConnectCancel(op);

  ASSERT_EQ(xWsConnectStart(&conf, &callbacks, &client_ctx, &op), xErrno_Ok);
  run_until_count(loop, requests, 1, 2000);
  ASSERT_EQ(requests.load(), 1);
  ASSERT_EQ(client_ctx.close_count.load(), 0);
  xWsConnectCancel(op);
  xHttpServerDestroy(server);
  server = nullptr;
  run_for(loop, 10);
  EXPECT_EQ(client_ctx.open_count.load(), 0);
  EXPECT_EQ(client_ctx.close_count.load(), 0);
}

TEST_F(WsConnectTest, UpgradeResponseSharesTheConnectDeadline) {
  std::atomic<int> requests{0};
  route(
    "GET /silent", [](xHttpCtx *, void *arg) { ++*static_cast<std::atomic<int> *>(arg); },
    &requests);
  listen_and_pump();
  char url[128];
  std::snprintf(url, sizeof(url), "ws://127.0.0.1:%u/silent", port);
  xWsConnectConf conf    = {};
  conf.url               = url;
  conf.timeout_ms        = 300;
  xWsCallbacks callbacks = {};
  callbacks.on_open      = client_on_open;
  callbacks.on_close     = client_on_close;
  ASSERT_EQ(xWsConnect(&conf, &callbacks, &client_ctx), xErrno_Ok);
  run_until_count(loop, requests, 1, 2000);
  ASSERT_EQ(requests.load(), 1);
  run_until_count(loop, client_ctx.close_count, 1, 2000);
  EXPECT_EQ(client_ctx.close_code, 1006);
  xHttpServerDestroy(server);
  server = nullptr;
  run_for(loop, 10);
  EXPECT_EQ(client_ctx.open_count.load(), 0);
  EXPECT_EQ(client_ctx.close_count.load(), 1);
}

TEST_F(WsConnectTest, LoopDestructionCancelsAnOutstandingUpgradeWithoutCallbacks) {
  std::atomic<int> requests{0};
  route(
    "GET /silent", [](xHttpCtx *, void *arg) { ++*static_cast<std::atomic<int> *>(arg); },
    &requests);
  listen_and_pump();
  char url[128];
  std::snprintf(url, sizeof(url), "ws://127.0.0.1:%u/silent", port);
  xWsConnectConf conf    = {};
  conf.url               = url;
  xWsCallbacks callbacks = {};
  callbacks.on_open      = client_on_open;
  callbacks.on_close     = client_on_close;
  xWsConnectOp op        = nullptr;
  ASSERT_EQ(xWsConnectStart(&conf, &callbacks, &client_ctx, &op), xErrno_Ok);
  run_until_count(loop, requests, 1, 2000);
  ASSERT_EQ(requests.load(), 1);
  // Do not pump the client after closing the server. Loop teardown must
  // reclaim the connection through its active Upgrade timer.
  xHttpServerDestroy(server);
  server = nullptr;
  xEventLoopDestroy(loop);
  loop = nullptr;
  EXPECT_EQ(client_ctx.open_count.load(), 0);
  EXPECT_EQ(client_ctx.close_count.load(), 0);
}

TEST_F(WsConnectTest, SegmentedUpgradeEndsInSameWriteAsFirstFrame) {
  // Hold the final header terminator until the client has read the prefix.
  struct Reply {
    std::atomic<bool> started{false};
    int               fd = -1;
  } reply;
  route(
    "GET /split",
    [](xHttpCtx *ctx, void *arg) {
      auto &out = *static_cast<Reply *>(arg);
      out.fd    = xSocketFd(static_cast<xHttpStream_ *>(ctx->internal_)->conn->sock);
      EXPECT_NE(std::strstr(ctx->headers, "X-Temporary: value\r\n"), nullptr);
      const char *key = std::strstr(ctx->headers, "Sec-WebSocket-Key: ");
      ASSERT_NE(key, nullptr);
      key += std::strlen("Sec-WebSocket-Key: ");
      char token[64];
      int  count =
        std::snprintf(token, sizeof(token), "%.24s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
      ASSERT_EQ(count, 60);
      unsigned char digest[XWS_SHA1_DIGEST_SIZE];
      xWsSHA1(reinterpret_cast<const unsigned char *>(token), 60, digest);
      char accept[64];
      ASSERT_GT(xWsBase64Encode(digest, sizeof(digest), accept, sizeof(accept)), 0);
      char prefix[256];
      int  len = std::snprintf(prefix, sizeof(prefix),
                               "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                                "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n",
                               accept);
      ASSERT_EQ(send(out.fd, prefix, static_cast<size_t>(len), 0), len);
      out.started = true;
    },
    &reply);
  listen_and_pump();
  char url[128];
  std::snprintf(url, sizeof(url), "ws://127.0.0.1:%u/split", port);
  char           extra[] = "X-Temporary: value\r\n";
  xWsConnectConf conf    = {};
  conf.url               = url;
  conf.headers           = extra;
  xWsCallbacks callbacks = {};
  callbacks.on_open      = client_on_open;
  callbacks.on_message   = client_on_message;
  callbacks.on_close     = client_on_close;
  ASSERT_EQ(xWsConnect(&conf, &callbacks, &client_ctx), xErrno_Ok);
  std::memset(extra, 0, sizeof(extra));
  run_until(loop, reply.started, 2000);
  ASSERT_TRUE(reply.started.load());
  EXPECT_EQ(client_ctx.open_count.load(), 0);
  const char end[] = "\r\n\x81\x05"
                     "first";
  ASSERT_EQ(send(reply.fd, end, sizeof(end) - 1, 0), static_cast<ssize_t>(sizeof(end) - 1));
  run_until_count(loop, client_ctx.message_count, 1, 2000);
  EXPECT_EQ(client_ctx.open_count.load(), 1);
  EXPECT_EQ(client_ctx.message_count.load(), 1);
  EXPECT_EQ(client_ctx.last_message, "first");
  if (client_ctx.conn && client_ctx.close_count == 0) xWsAbort(client_ctx.conn);
  EXPECT_EQ(client_ctx.close_count.load(), 1);
}
