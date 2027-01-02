/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifdef X_HAS_HTTP3

#include <cstring>
#include <string>
#include <vector>

#include <xpp/test.h>

#include <x/base/event.h>
#include <x/http/server.h>
#ifdef X_HAS_WEBTRANSPORT
#include <x/http/webtransport.h>
#endif
#include <x/quic/quic.h>
#include <x/quic/test_cert.h>

namespace {

// Drive the server with independent QUIC frames and QPACK's static table.
std::string headers(unsigned method = 17, const std::string &path = "/", bool blocked = false) {
  std::string fields(2, '\0');
  fields[0] = blocked ? 2 : 0; // Required Insert Count 1 or 0, Delta Base 0.
  fields += static_cast<char>(0xc0 | method);
  fields += "\xd7\x50\x09localhost\x51"; // https, :authority, literal :path
  fields += static_cast<char>(path.size());
  fields += path;
  if (blocked) fields += '\x80'; // First dynamic field.
  return std::string("\x01") + static_cast<char>(fields.size()) + fields;
}

std::string data_frame(const std::string &body) {
  return std::string(1, '\0') + static_cast<char>(body.size()) + body;
}

bool read_integer(const std::string &wire, size_t &pos, uint64_t &value) {
  if (pos == wire.size()) return false;
  unsigned char first = static_cast<unsigned char>(wire[pos++]);
  size_t        size  = size_t{1} << (first >> 6);
  if (size - 1 > wire.size() - pos) return false;
  value = first & 63;
  for (size_t i = 1; i < size; ++i)
    value = (value << 8) | static_cast<unsigned char>(wire[pos++]);
  return true;
}

struct HttpServerH3Test : xpp::test::Fixture {
  quic_test::Certificate   certificate;
  xEventLoop               loop   = nullptr;
  xHttpServer              server = nullptr;
  xHttpRouteInfo           route  = {};
  xQuicEndpoint            client = nullptr;
  xQuicConn                conn   = nullptr;
  std::vector<xQuicStream> streams;
  std::vector<xHttpCtx *>  writers;
  xQuicStream              encoder = nullptr;
  xHttpCtx                *pending = nullptr;
  std::string              received;
  int                      completed = 0;
  int                      closed    = 0;
  int                      writable  = 0;
  int                      drained   = 0;

  template <typename Predicate> bool wait(Predicate ready) {
    bool expired = false;
    auto timer =
      xTimerStart([](void *arg) { *static_cast<bool *>(arg) = true; }, &expired, nullptr, 3000, 0);
    if (!timer) return false;
    while (!expired && !ready())
      xEventLoopRun(loop, X_RUN_ONCE);
    xTimerStop(timer);
    return !expired;
  }

  xQuicStream open(xQuicDirection direction = xQuicDirection_Bidi) {
    xQuicStream stream = nullptr;
    EXPECT_EQ(xQuicConnOpen(conn, direction, &stream), xErrno_Ok);
    streams.push_back(stream);
    return stream;
  }

  void send(xQuicStream stream, const std::string &data, bool fin = true) {
    size_t n = 0;
    ASSERT_EQ(xQuicStreamWrite(stream, data.data(), data.size(), &n), xErrno_Ok);
    ASSERT_EQ(n, data.size());
    if (fin) ASSERT_EQ(xQuicStreamFinish(stream), xErrno_Ok);
  }

  void expect_body(xQuicStream stream, const std::string &expected) {
    std::string wire;
    ASSERT_TRUE(wait([&]() {
      char buf[8192];
      for (;;) {
        size_t n  = 0;
        auto   rc = xQuicStreamRead(stream, buf, sizeof(buf), &n);
        if (rc == xErrno_Again) return false;
        EXPECT_EQ(rc, xErrno_Ok);
        if (rc != xErrno_Ok || !n) return true;
        wire.append(buf, n);
      }
    }));
    ASSERT_FALSE(wire.empty());
    EXPECT_EQ(wire[0], 1); // HEADERS precede any DATA.
    std::string body;
    size_t      pos = 0;
    while (pos < wire.size()) {
      uint64_t type, len;
      ASSERT_TRUE(read_integer(wire, pos, type));
      ASSERT_TRUE(read_integer(wire, pos, len));
      ASSERT_LE(len, wire.size() - pos);
      if (type == 0) body.append(wire, pos, len);
      pos += len;
    }
    EXPECT_EQ(body, expected);
  }

  static HttpServerH3Test &self(void *arg) {
    return *static_cast<HttpServerH3Test *>(arg);
  }

  static void reply(xHttpCtx *ctx, void *arg) {
    ++self(arg).completed;
    EXPECT_EQ(xHttpCtxSend(ctx, "ok", 2), xErrno_Ok);
  }

  void hold_writers(size_t count) {
    route.on_done = [](xHttpCtx *ctx, void *arg) { self(arg).writers.push_back(ctx); };
    for (size_t i = 0; i < count; ++i) {
      send(open(), headers());
      ASSERT_TRUE(wait([&] { return writers.size() == i + 1; }));
    }
  }

  static void finish_writer(xHttpCtx *ctx, void *arg) {
    ++self(arg).writable;
    EXPECT_EQ(xHttpCtxTryWrite(ctx, "tail", 4, finish_writer, arg), xErrno_Ok);
    EXPECT_EQ(xHttpCtxEndStream(ctx), xErrno_Ok);
  }

  void set_up() override {
    start(nullptr, 64);
    if (xpp::test::has_fatal_failure()) return;
    send(open(xQuicDirection_Uni), std::string("\x00\x04\x00", 3), false); // SETTINGS
    encoder = open(xQuicDirection_Uni);
    send(encoder, "\x02", false);
    send(open(xQuicDirection_Uni), "\x03", false);
  }

  void start(const xQuicOptions *options, size_t header_limit) {
    ASSERT_TRUE(certificate.create());
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
    route.arg            = this;
    route.on_done        = reply;
    route.on_close       = [](xHttpCtx *, void *arg) { ++self(arg).closed; };
    xHttpServerConf conf = {};
    conf.max_header_size = header_limit;
    conf.router          = this;
    conf.resolve         = [](void *arg, xHttpCtx *ctx) -> const xHttpRouteInfo         *{
      EXPECT_EQ(ctx->http_version, xHttpVersion_H3);
      EXPECT_NE(std::strstr(ctx->headers, "host: localhost\r\n"), nullptr);
      return !std::strcmp(ctx->url, "/missing") ? nullptr : &self(arg).route;
    };
    server = xHttpServerCreate(&conf);
    ASSERT_NE(server, nullptr);
    const char *host = "127.0.0.1";
    xTlsConf    tls  = {};
    tls.cert         = certificate.cert;
    tls.key          = certificate.key;
    ASSERT_EQ(xHttpServerListenHttp3(server, host, 0, &tls), xErrno_Ok);
    tls.cert = tls.key = nullptr;
    tls.ca             = certificate.cert;
    const char *alpn[] = {"h3", nullptr};
    tls.alpn           = alpn;
    ASSERT_EQ(xQuicEndpointBind(host, 0, xQuicRole_Client, &tls, options, &client), xErrno_Ok);
    ASSERT_EQ(xQuicEndpointConnect(client, host, xHttpServerPort(server), "localhost", &conn),
              xErrno_Ok);
    ASSERT_TRUE(wait([&] { return xQuicConnStatus(conn) != xErrno_Again; }));
    ASSERT_EQ(xQuicConnStatus(conn), xErrno_Ok);
    ASSERT_STREQ(xQuicConnAlpn(conn), "h3");
  }

  void tear_down() override {
    for (auto stream : streams)
      xQuicStreamDestroy(stream);
    xQuicConnDestroy(conn);
    xQuicEndpointDestroy(client);
    xHttpServerDestroy(server);
    if (loop) {
      xEventLoopLeave();
      xEventLoopDestroy(loop);
    }
  }

  void destroy() {
    auto old = server;
    server   = nullptr;
    xHttpServerDestroy(old);
  }
};

TEST_F(HttpServerH3Test, FirstRequestErrorAndHeaderLimitAreStreamLocal) {
  auto first = open();
  ASSERT_EQ(xQuicStreamId(first), 0);
  send(first, headers(17, "/missing"));
  expect_body(first, "<html><body><h1>404 Not Found</h1></body></html>\r\n");
  auto large = open();
  send(large, headers(17, "/" + std::string(31, 'x')));
  expect_body(large, "<html><body><h1>431 Request Header Fields Too Large</h1></body></html>\r\n");
  auto next = open();
  send(next, headers());
  expect_body(next, "ok");
  EXPECT_EQ(completed, 1);
}

TEST_F(HttpServerH3Test, QpackUnblocksPausedUploadWithoutStallingOtherRequests) {
  route.on_request = [](xHttpCtx *ctx, void *arg) {
    if (!std::strcmp(ctx->method, "POST")) {
      EXPECT_NE(std::strstr(ctx->headers, "x: y\r\n"), nullptr);
      self(arg).pending = ctx;
    }
    return 0;
  };
  route.on_data = [](const char *data, size_t n, void *arg) {
    auto &test = self(arg);
    if (test.received.empty()) EXPECT_EQ(xHttpCtxPauseBody(test.pending), xErrno_Ok);
    test.received.append(data, n);
    return 0;
  };
  auto upload = open();
  send(upload, headers(20, "/", true) + data_frame("first") + data_frame("tail"));
  auto second = open();
  send(second, headers());
  expect_body(second, "ok");
  EXPECT_EQ(pending, nullptr);
  // Set dynamic table capacity to 64, then insert x: y on the QPACK encoder.
  send(encoder, "\x3f\x21\x41x\x01y", false);
  ASSERT_TRUE(wait([&] { return !received.empty(); }));
  EXPECT_EQ(received, "first");
  auto third = open();
  send(third, headers());
  expect_body(third, "ok");
  EXPECT_EQ(completed, 2);
  ASSERT_EQ(xHttpCtxResumeBody(pending), xErrno_Ok);
  expect_body(upload, "ok");
  EXPECT_EQ(received, "firsttail");
  EXPECT_EQ(completed, 3);
}

TEST_F(HttpServerH3Test, ResetCancelsOneUploadAndLeavesSiblingWritable) {
  route.on_request = [](xHttpCtx *ctx, void *arg) {
    self(arg).pending = ctx;
    return 0;
  };
  auto upload = open();
  send(upload, headers(20) + data_frame("one"), false);
  ASSERT_TRUE(wait([&] { return pending != nullptr; }));
  ASSERT_EQ(xQuicStreamReset(upload, 0x10c), xErrno_Ok);
  ASSERT_TRUE(wait([&] { return closed != 0; }));
  EXPECT_EQ(completed, 0);
  auto next = open();
  send(next, headers());
  expect_body(next, "ok");
  EXPECT_EQ(completed, 1);
  ASSERT_TRUE(wait([&] { return closed == 2; }));
}

TEST_F(HttpServerH3Test, ResetReturnsPausedAndUnreadBytesAcrossConnectionWindows) {
  route.on_request = [](xHttpCtx *ctx, void *) {
    if (!std::strcmp(ctx->method, "POST")) EXPECT_EQ(xHttpCtxSetUser(ctx, ctx), xErrno_Ok);
    return 0;
  };
  route.on_data = [](const char *data, size_t len, void *arg) {
    EXPECT_EQ(std::string(data, len), "p");
    EXPECT_EQ(xHttpCtxPauseBody(static_cast<xHttpCtx *>(arg)), xErrno_Ok);
    return 0;
  };
  route.on_done = [](xHttpCtx *ctx, void *arg) {
    ASSERT_STREQ(ctx->method, "GET");
    reply(ctx, arg);
  };

  // Start a 128 KiB DATA frame after the pause, filling one receive window
  // including the framing. Most bytes are still in QUIC when the reset arrives.
  std::string upload  = headers(20) + data_frame("p") + std::string("\x00\x80\x02\x00\x00", 5);
  size_t      framing = upload.size() - 1;
  upload.resize(65536, 'z');
  // 80 windows exceed both the 64 request slots and the 72-window MAX_DATA.
  for (int batch = 0; batch < 10; ++batch) {
    std::vector<xQuicStream> paused;
    for (int i = 0; i < 8; ++i) {
      paused.push_back(open());
      send(paused.back(), upload, false);
    }
    ASSERT_TRUE(wait([&] {
      for (auto stream : paused)
        if (xQuicStreamAcked(stream) != upload.size()) return false;
      return true;
    }));
    if (!batch) {
      // Queue another half-window while a sibling makes a complete round trip.
      for (auto stream : paused)
        send(stream, std::string(32768, 'z'), false);
      auto next = open();
      send(next, headers());
      expect_body(next, "ok");
      for (auto stream : paused)
        EXPECT_LE(xQuicStreamAcked(stream), upload.size() + framing);
    }
    for (auto stream : paused)
      ASSERT_EQ(xQuicStreamReset(stream, 0x10c), xErrno_Ok);
    ASSERT_TRUE(wait([&] { return closed == (batch + 1) * 8 + 1; }));
  }
  auto sibling = open();
  send(sibling, headers());
  expect_body(sibling, "ok");
  EXPECT_EQ(completed, 2);
}

TEST_F(HttpServerH3Test, RejectedUploadAfterResponseStartedResetsOnlyThatStream) {
  route.on_request = [](xHttpCtx *ctx, void *arg) {
    if (!std::strcmp(ctx->method, "POST")) {
      self(arg).pending = ctx;
      EXPECT_EQ(xHttpCtxWrite(ctx, "partial", 7), xErrno_Ok);
    }
    return 0;
  };
  route.on_data = [](const char *, size_t, void *) { return -1; };
  auto upload   = open();
  send(upload, headers(20), false);
  ASSERT_TRUE(wait([&] { return pending != nullptr; }));
  send(upload, data_frame("reject"));
  ASSERT_TRUE(wait([&] { return xQuicStreamReadError(upload).status != xErrno_Ok; }));
  EXPECT_EQ(xQuicStreamReadError(upload).kind, xQuicError_Reset);
  ASSERT_EQ(xQuicConnStatus(conn), xErrno_Ok);
  EXPECT_EQ(closed, 1);
  EXPECT_EQ(completed, 0);
  auto sibling = open();
  send(sibling, headers());
  expect_body(sibling, "ok");
}

TEST_F(HttpServerH3Test, TrailersCountTowardsTheDecodedHeaderLimit) {
  // One literal field x with a 24-byte value exceeds the remaining budget.
  std::string trailer("\x01\x1d\x00\x00\x21x\x18", 7);
  trailer.append(24, 't');
  auto upload = open();
  send(upload, headers(20) + data_frame("body") + trailer);
  expect_body(upload, "<html><body><h1>431 Request Header Fields Too Large</h1></body></html>\r\n");
  EXPECT_EQ(completed, 0);
  auto next = open();
  send(next, headers());
  expect_body(next, "ok");
  EXPECT_EQ(completed, 1);
}

TEST_F(HttpServerH3Test, AHandlerCanAbortAnAlreadyVisitedSiblingWithoutFurtherTraffic) {
  route.on_request = [](xHttpCtx *ctx, void *arg) {
    if (!std::strcmp(ctx->url, "/trigger")) self(arg).pending = ctx;
    return 0;
  };
  route.on_done = [](xHttpCtx *ctx, void *arg) {
    auto &test = self(arg);
    if (!std::strcmp(ctx->url, "/target")) {
      test.pending = ctx;
      EXPECT_EQ(xHttpCtxWrite(ctx, "partial", 7), xErrno_Ok);
    } else {
      EXPECT_EQ(xHttpCtxAbortStream(test.pending), xErrno_Ok);
      test.pending = ctx;
      ++test.completed;
    }
  };
  auto trigger = open();
  send(trigger, headers(20, "/trigger"), false);
  ASSERT_TRUE(wait([&] { return pending != nullptr; }));
  auto target = open();
  send(target, headers(17, "/target"));
  // Finish the older request only after the newer response is visible.
  std::string wire;
  ASSERT_TRUE(wait([&] {
    char   buf[128];
    size_t n = 0;
    if (xQuicStreamRead(target, buf, sizeof(buf), &n) == xErrno_Ok) wire.append(buf, n);
    return wire.find("partial") != std::string::npos;
  }));
  ASSERT_EQ(xQuicStreamFinish(trigger), xErrno_Ok);
  ASSERT_TRUE(wait([&] { return completed == 1; }));
  EXPECT_EQ(closed, 1);
  ASSERT_TRUE(wait([&] { return xQuicStreamReadError(target).status != xErrno_Ok; }));
  EXPECT_EQ(xQuicStreamReadError(target).kind, xQuicError_Reset);
  ASSERT_EQ(xHttpCtxSend(pending, "ok", 2), xErrno_Ok);
  expect_body(trigger, "ok");
}

TEST_F(HttpServerH3Test, HeadAndNoContentResponsesOmitBufferedAndStreamingData) {
  route.on_done = [](xHttpCtx *ctx, void *) {
    if (!std::strcmp(ctx->method, "HEAD")) {
      EXPECT_EQ(xHttpCtxSend(ctx, "hidden", 6), xErrno_Ok);
      return;
    }
    xHttpCtxSetStatus(ctx, !std::strcmp(ctx->url, "/") ? 204 : 304);
    EXPECT_EQ(xHttpCtxWrite(ctx, "a", 1), xErrno_Ok);
    EXPECT_EQ(xHttpCtxWrite(ctx, "b", 1), xErrno_Ok);
    EXPECT_EQ(xHttpCtxEndStream(ctx), xErrno_Ok);
  };
  for (const auto &request : {headers(18), headers(), headers(17, "/cached")}) {
    auto stream = open();
    send(stream, request);
    expect_body(stream, "");
  }
}

TEST_F(HttpServerH3Test, AckRearmsWriterAndDeliversFinalChunkOnce) {
  received.assign(65536, 'w');
  route.on_done = [](xHttpCtx *ctx, void *arg) {
    auto ready = [](xHttpCtx *ctx, void *arg) {
      ++self(arg).writable;
      EXPECT_EQ(xHttpCtxTryWrite(ctx, "tail", 4, reply, arg), xErrno_Ok);
      EXPECT_EQ(xHttpCtxEndStream(ctx), xErrno_Ok);
    };
    auto &body = self(arg).received;
    EXPECT_EQ(xHttpCtxTryWrite(ctx, body.data(), body.size(), ready, arg), xErrno_Ok);
    EXPECT_EQ(xHttpCtxTryWrite(ctx, "tail", 4, ready, arg), xErrno_Again);
    EXPECT_EQ(xHttpCtxEndStream(ctx), xErrno_Busy);
  };
  auto stream = open();
  send(stream, headers());
  expect_body(stream, received + "tail");
  EXPECT_EQ(writable, 1);
  EXPECT_EQ(completed, 0);
}

TEST_F(HttpServerH3Test, AbortReleasesSharedResponseBytesBeforeAnyAck) {
  ASSERT_NO_FATAL_FAILURE(hold_writers(17));
  std::string chunk(64 * 1024, 'x');
  // Stay on the owner loop without polling QUIC while filling the shared MiB.
  for (size_t i = 0; i < 16; ++i)
    ASSERT_EQ(xHttpCtxTryWrite(writers[i], chunk.data(), chunk.size(), finish_writer, this),
              xErrno_Ok);
  ASSERT_EQ(xHttpCtxTryWrite(writers.front(), "tail", 4, finish_writer, this), xErrno_Again);
  ASSERT_EQ(xHttpCtxTryWrite(writers.back(), "tail", 4, finish_writer, this), xErrno_Again);
  EXPECT_EQ(xHttpCtxTryWrite(writers.back(), "tail", 4, finish_writer, this), xErrno_Busy);
  ASSERT_EQ(xHttpCtxAbortStream(writers.front()), xErrno_Ok);
  EXPECT_EQ(writable, 1);
  EXPECT_EQ(closed, 1);
  destroy();
  EXPECT_EQ(closed, 17);
  EXPECT_EQ(writable, 1);
}

TEST_F(HttpServerH3Test, TinyWritesShareBoundedReferencesUntilAckOrReset) {
  size_t first = streams.size();
  ASSERT_NO_FATAL_FAILURE(hold_writers(17));
  std::vector<std::string> expected(writers.size());
  // Each call outside dispatch offers new DATA to QUIC. No ACK can retire
  // the borrowed spans while the event loop is held here.
  for (size_t i = 0; i < 16; ++i) {
    xErrno rc;
    while ((rc = xHttpCtxTryWrite(writers[i], "a", 1, finish_writer, this)) == xErrno_Ok) {
      expected[i] += 'a';
      ASSERT_LE(expected[i].size(), 64u);
    }
    ASSERT_EQ(rc, xErrno_Again);
    ASSERT_FALSE(expected[i].empty());
    EXPECT_EQ(xHttpCtxEndStream(writers[i]), xErrno_Busy);
  }
  ASSERT_EQ(xHttpCtxTryWrite(writers.back(), "tail", 4, finish_writer, this), xErrno_Again);
  ASSERT_EQ(xHttpCtxAbortStream(writers.front()), xErrno_Ok);
  EXPECT_EQ(writable, 1);
  for (size_t i = 1; i < writers.size(); ++i)
    expect_body(streams[first + i], expected[i] + "tail");
  ASSERT_TRUE(wait([&] { return closed == 17; }));
  EXPECT_EQ(writable, 16);
  EXPECT_EQ(xQuicConnStatus(conn), xErrno_Ok);
}

TEST_F(HttpServerH3Test, ShutdownSendsGoawayAndDrainsAdmittedRequest) {
  route.on_done = [](xHttpCtx *ctx, void *arg) { self(arg).pending = ctx; };
  auto stream   = open();
  send(stream, headers());
  ASSERT_TRUE(wait([&] { return pending != nullptr; }));
  ASSERT_EQ(xHttpServerShutdown(server, [](void *arg) { ++self(arg).drained; }, this), xErrno_Ok);
  EXPECT_EQ(drained, 0);
  EXPECT_EQ(xHttpServerPort(server), 0);
  // QUIC can deliver the QPACK streams before the control stream. Keep
  // each prefix so a split stream type or frame can be retried on the next turn.
  const size_t             first = streams.size();
  std::vector<std::string> incoming;
  uint64_t                 rejected = 0;
  ASSERT_TRUE(wait([&] {
    xQuicStream uni = nullptr;
    while (xQuicConnAccept(conn, xQuicDirection_Uni, &uni) == xErrno_Ok) {
      streams.push_back(uni);
      incoming.emplace_back();
    }
    for (size_t i = 0; i < incoming.size(); ++i) {
      auto  &wire = incoming[i];
      char   buf[256];
      size_t n = 0;
      while (xQuicStreamRead(streams[first + i], buf, sizeof(buf), &n) == xErrno_Ok && n)
        wire.append(buf, n);
      size_t   pos = 0;
      uint64_t type, len;
      if (!read_integer(wire, pos, type) || type != 0) continue;
      while (read_integer(wire, pos, type) && read_integer(wire, pos, len) &&
             len <= wire.size() - pos) {
        if (type == 7) {
          const size_t end = pos + len;
          return read_integer(wire, pos, rejected) && pos == end;
        }
        pos += len;
      }
    }
    return false;
  }));
  EXPECT_EQ(rejected, static_cast<uint64_t>(xQuicStreamId(stream) + 4));
  EXPECT_EQ(drained, 0);
  ASSERT_EQ(xHttpCtxSend(pending, "done", 4), xErrno_Ok);
  expect_body(stream, "done");
  ASSERT_TRUE(wait([&] { return drained == 1; }));
  EXPECT_EQ(closed, 1);
}

TEST_F(HttpServerH3Test, DestroyFromRequestCallbackClosesOnce) {
  route.on_request = [](xHttpCtx *, void *arg) {
    self(arg).destroy();
    return 0;
  };
  auto stream = open();
  send(stream, headers());
  ASSERT_TRUE(wait([&] { return !server; }));
  EXPECT_EQ(closed, 1);
  EXPECT_EQ(completed, 0);
}

TEST_F(HttpServerH3Test, DestroyFromWritableCallbackDisarmsOtherWaits) {
  route.on_done = [](xHttpCtx *ctx, void *arg) {
    auto &test = self(arg);
    if (!test.pending) {
      test.pending = ctx;
      return;
    }
    auto ready = [](xHttpCtx *, void *arg) {
      ++self(arg).writable;
      self(arg).destroy();
    };
    std::string data(65536, 'x');
    for (auto writer : {test.pending, ctx}) {
      EXPECT_EQ(xHttpCtxTryWrite(writer, data.data(), data.size(), ready, arg), xErrno_Ok);
      EXPECT_EQ(xHttpCtxTryWrite(writer, "tail", 4, ready, arg), xErrno_Again);
    }
  };
  for (int i = 0; i < 2; ++i)
    send(open(), headers());
  ASSERT_TRUE(wait([&] { return !server; }));
  EXPECT_EQ(writable, 1);
  EXPECT_EQ(closed, 2);
}

TEST_F(HttpServerH3Test, DestroyFromCloseCallbackDoesNotReenterIt) {
  route.on_close = [](xHttpCtx *, void *arg) {
    ++self(arg).closed;
    self(arg).destroy();
  };
  send(open(), headers());
  ASSERT_TRUE(wait([&] { return !server; }));
  EXPECT_EQ(completed, 1);
  EXPECT_EQ(closed, 1);
}

#ifdef X_HAS_WEBTRANSPORT
struct WebTransportH3Test : HttpServerH3Test {
  xWebTransport session   = nullptr;
  xErrno        admission = xErrno_Again;

  void set_up() override {
    xQuicOptions options   = {};
    options.datagram_queue = 8;
    start(&options, 1024);
    if (xpp::test::has_fatal_failure()) return;
    route.on_done = [](xHttpCtx *ctx, void *arg) {
      auto &test = static_cast<WebTransportH3Test &>(self(arg));
      if (std::strcmp(ctx->method, "CONNECT")) return reply(ctx, arg);
      xWebTransport handle;
      test.admission = xWebTransportAccept(ctx, nullptr, &handle);
      if (!test.admission) {
        EXPECT_EQ(test.session, nullptr);
        test.session = handle;
      }
    };
  }

  void tear_down() override {
    xWebTransportDestroy(session);
    HttpServerH3Test::tear_down();
  }

  // ACK barriers force a separate receive block even on loopback.
  void fragment(xQuicStream stream, const std::string &part) {
    uint64_t end = xQuicStreamAcked(stream) + part.size();
    send(stream, part, false);
    ASSERT_TRUE(wait([&] { return xQuicStreamAcked(stream) >= end; }));
  }

  void settings() {
    auto control = open(xQuicDirection_Uni);
    // Non-minimal encoding of stream type 0, then H3_DATAGRAM and draft02.
    fragment(control, "\x40");
    fragment(control, std::string("\0\x04\x07\x33\x01\xab", 6));
    send(control, "\x60\x37\x42\x01", false);
  }

  static std::string connect_headers(bool duplicate_origin = false) {
    // Static QPACK CONNECT, https, :authority and :path. Other fields are literals.
    std::string fields(2, '\0');
    fields += "\xcf\xd7\x50\x09localhost\xc1";
    fields += "\x27\x02:protocol\x0cwebtransport";
    const std::string draft = "sec-webtransport-http3-draft02";
    fields += std::string("\x27") + static_cast<char>(draft.size() - 7) + draft + "\x01\x31";
    fields += "\x26origin\x11https://localhost";
    if (duplicate_origin) fields += "\x26origin\x11https://localhost";
    return std::string("\x01\x40") + static_cast<char>(fields.size()) + fields;
  }
};

TEST_F(WebTransportH3Test, OutOfOrderSettingsStreamsAndBrowserPaddingKeepHttpRequestsIndependent) {
  auto first = open();
  auto get   = headers();
  fragment(first, "\x40");
  send(first, get);
  expect_body(first, "ok");

  auto connect = open();
  ASSERT_EQ(xQuicStreamId(connect), 4);
  auto bidi = open();
  auto uni  = open(xQuicDirection_Uni);
  fragment(bidi, "\x40");
  fragment(bidi, "\x41\x40");
  send(bidi, "\x04hello");
  send(uni, "\x40\x54\x04world");
  // Chromium can send an unknown padding capsule in the CONNECT flight.
  fragment(connect, connect_headers() + data_frame("\x17\x04test"));
  EXPECT_EQ(admission, xErrno_Again);
  settings();
  ASSERT_TRUE(wait([&] { return admission != xErrno_Again; }));
  ASSERT_EQ(admission, xErrno_Ok);
  for (auto dir : {xQuicDirection_Bidi, xQuicDirection_Uni}) {
    xQuicStream stream = nullptr;
    ASSERT_TRUE(
      wait([&] { return xWebTransportAcceptStream(session, dir, &stream) != xErrno_Again; }));
    ASSERT_NE(stream, nullptr);
    streams.push_back(stream);
    char   payload[5];
    size_t n;
    ASSERT_EQ(xQuicStreamRead(stream, payload, sizeof(payload), &n), xErrno_Ok);
    EXPECT_EQ(std::string(payload, n), dir == xQuicDirection_Bidi ? "hello" : "world");
  }

  ASSERT_EQ(xQuicConnSendDatagram(conn, "\x00wrong", 6), xErrno_Ok);
  ASSERT_EQ(xQuicConnSendDatagram(conn, "\x01right", 6), xErrno_Ok);
  char   buf[16];
  size_t n;
  ASSERT_TRUE(
    wait([&] { return xWebTransportRecvDatagram(session, buf, sizeof(buf), &n) == xErrno_Ok; }));
  EXPECT_EQ(std::string(buf, n), "right");
  ASSERT_EQ(xWebTransportSendDatagram(session, "ack", 3), xErrno_Ok);
  ASSERT_TRUE(wait([&] { return xQuicConnRecvDatagram(conn, buf, sizeof(buf), &n) == xErrno_Ok; }));
  EXPECT_EQ(std::string(buf, n), "\x01"
                                 "ack");

  admission = xErrno_Again;
  send(open(), connect_headers(), false);
  ASSERT_TRUE(wait([&] { return admission != xErrno_Again; }));
  EXPECT_EQ(admission, xErrno_Busy);
  EXPECT_EQ(xWebTransportStatus(session), xErrno_Ok);
  // The close capsule spans two DATA frames, including an embedded NUL.
  fragment(connect, data_frame(std::string("\x68\x43\x07\0", 4)));
  send(connect, data_frame(std::string("\0\0\x25x\0y", 6)));
  ASSERT_TRUE(wait([&] { return xWebTransportStatus(session) != xErrno_Ok; }));
  auto error = xWebTransportError(session);
  EXPECT_EQ(error.kind, xQuicError_Application);
  EXPECT_TRUE(error.remote);
  EXPECT_EQ(error.code, 37u);
  ASSERT_EQ(error.reason_len, 3u);
  EXPECT_EQ(std::string(error.reason, 3), std::string("x\0y", 3));
  auto next = open();
  send(next, headers());
  expect_body(next, "ok");
  EXPECT_EQ(completed, 2);
}

TEST_F(WebTransportH3Test, DuplicateOriginIsRejectedBeforeAdmission) {
  settings();
  send(open(), connect_headers(true), false);
  ASSERT_TRUE(wait([&] { return admission != xErrno_Again; }));
  EXPECT_EQ(admission, xErrno_InvalidArg);
  EXPECT_EQ(session, nullptr);
}

TEST_F(WebTransportH3Test, TruncatedCapsuleCancelsOnlyConnect) {
  settings();
  auto connect = open();
  send(connect, connect_headers(), false);
  ASSERT_TRUE(wait([&] { return session; }));
  send(connect, data_frame("\x68\x43\x04\x01"));
  ASSERT_TRUE(wait([&] { return xWebTransportStatus(session) != xErrno_Ok; }));
  EXPECT_EQ(xWebTransportError(session).kind, xQuicError_Reset);
  auto other = open();
  send(other, headers());
  expect_body(other, "ok");
}

TEST_F(WebTransportH3Test, InvalidDatagramPrefixEndsConnectionEvenWithoutAReader) {
  settings();
  send(open(), connect_headers(), false);
  ASSERT_TRUE(wait([&] { return session; }));
  ASSERT_EQ(xQuicConnSendDatagram(conn, "\x80", 1), xErrno_Ok);
  ASSERT_TRUE(wait([&] { return xQuicConnStatus(conn) != xErrno_Ok; }));
  EXPECT_EQ(xQuicConnError(conn).code, 0x33u);
}

TEST_F(WebTransportH3Test, FinishedSessionCanDrainWithoutAnotherPeerRoundTrip) {
  settings();
  auto connect = open();
  send(connect, connect_headers(), false);
  ASSERT_TRUE(wait([&] { return session; }));
  send(connect, data_frame(std::string("\x68\x43\x04\0\0\0\0", 7)));
  ASSERT_TRUE(wait([&] { return closed == 1; }));
  ASSERT_EQ(xHttpServerShutdown(server, [](void *arg) { ++self(arg).drained; }, this), xErrno_Ok);
  EXPECT_EQ(drained, 1);
}

TEST_F(WebTransportH3Test, DatagramOnOrdinaryRequestResetsOnlyThatRequest) {
  settings();
  route.on_request = [](xHttpCtx *ctx, void *arg) {
    self(arg).pending = ctx;
    return 0;
  };
  auto request = open();
  send(request, headers(20), false); // POST with an open request body.
  ASSERT_TRUE(wait([&] { return pending; }));
  ASSERT_EQ(xQuicConnSendDatagram(conn, "\0data", 5), xErrno_Ok);
  ASSERT_TRUE(wait([&] { return xQuicStreamReadError(request).status != xErrno_Ok; }));
  EXPECT_EQ(xQuicStreamReadError(request).code, 0x33u);
  auto other = open();
  send(other, headers());
  expect_body(other, "ok");
}

TEST_F(WebTransportH3Test, SessionIdMustDenoteAClientBidirectionalStream) {
  settings();
  send(open(xQuicDirection_Uni), "\x40\x54\x03");
  ASSERT_TRUE(wait([&] { return xQuicConnStatus(conn) != xErrno_Ok; }));
  EXPECT_EQ(xQuicConnError(conn).code, 0x108u);
}

TEST_F(WebTransportH3Test, RequestIdLimitAdvancesPastApplicationStreams) {
  settings();
  send(open(), connect_headers(), false);
  ASSERT_TRUE(wait([&] { return session; }));
  for (int i = 0; i < 70; ++i) {
    auto stream = open();
    send(stream, std::string("\x40\x41\0", 3));
    xQuicStream accepted = nullptr;
    ASSERT_TRUE(wait([&] {
      return xWebTransportAcceptStream(session, xQuicDirection_Bidi, &accepted) == xErrno_Ok;
    }));
    xQuicStreamDestroy(accepted);
    char   byte;
    size_t n;
    ASSERT_TRUE(wait([&] { return xQuicStreamRead(stream, &byte, 1, &n) == xErrno_Ok; }));
    ASSERT_EQ(n, 0u);
  }
  auto request = open();
  send(request, headers());
  expect_body(request, "ok");
}
#endif

} // namespace

#endif // X_HAS_HTTP3
