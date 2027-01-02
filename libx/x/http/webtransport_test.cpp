/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifdef X_HAS_WEBTRANSPORT

#include <cstring>
#include <string>

#include <xpp/test.h>

#include <x/base/event.h>
#include <x/http/webtransport.h>
#include <x/quic/test_cert.h>

namespace {

void notify(void *arg, unsigned events) {
  *static_cast<unsigned *>(arg) |= events;
}

struct WebTransportTest : xpp::test::Fixture {
  quic_test::Certificate cert;
  xEventLoop             loop          = nullptr;
  xHttpServer            server        = nullptr;
  xHttpRouteInfo         route         = {};
  xWebTransport          client        = nullptr;
  xWebTransport          remote        = nullptr;
  xQuicStream            local_stream  = nullptr;
  xQuicStream            remote_stream = nullptr;
  unsigned               client_events = 0;
  unsigned               remote_events = 0;
  unsigned               stream_events = 0;
  int                    admissions    = 0;
  bool                   hold          = false;
  std::string            url;

  template <class Predicate> bool wait(Predicate ready) {
    bool expired = false;
    auto timer =
      xTimerStart([](void *arg) { *static_cast<bool *>(arg) = true; }, &expired, nullptr, 4000, 0);
    if (!timer) return false;
    while (!expired && !ready())
      xEventLoopRun(loop, X_RUN_ONCE);
    if (!expired) xTimerStop(timer);
    return !expired;
  }

  void set_up() override {
    ASSERT_TRUE(cert.create());
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
    route.arg     = this;
    route.on_done = [](xHttpCtx *ctx, void *arg) {
      auto &test = *static_cast<WebTransportTest *>(arg);
      ++test.admissions;
      if (test.hold) return;
      if (xWebTransportAccept(ctx, nullptr, &test.remote) == xErrno_Ok)
        xWebTransportSetNotify(test.remote, notify, &test.remote_events);
    };
    xHttpServerConf config = {};
    config.router          = &route;
    config.resolve         = [](void *arg, xHttpCtx *ctx) -> const xHttpRouteInfo         *{
      return !std::strcmp(ctx->url, "/transport") ? static_cast<xHttpRouteInfo *>(arg) : nullptr;
    };
    server = xHttpServerCreate(&config);
    ASSERT_NE(server, nullptr);
    xTlsConf tls = {};
    tls.cert     = cert.cert;
    tls.key      = cert.key;
    ASSERT_EQ(xHttpServerListenHttp3(server, "127.0.0.1", 0, &tls), xErrno_Ok);
    url = "https://localhost:" + std::to_string(xHttpServerPort(server)) + "/transport";
  }

  void tear_down() override {
    xQuicStreamDestroy(local_stream);
    xQuicStreamDestroy(remote_stream);
    xWebTransportDestroy(client);
    xWebTransportDestroy(remote);
    xHttpServerDestroy(server);
    if (loop) {
      xEventLoopLeave();
      xEventLoopDestroy(loop);
    }
  }

  void start(const char *origin = nullptr, uint64_t timeout = 3000) {
    xWebTransportOptions options = {};
    options.ca                   = cert.cert;
    options.origin               = origin;
    options.timeout_ms           = timeout;
    ASSERT_EQ(xWebTransportConnect(url.c_str(), &options, &client), xErrno_Ok);
    ASSERT_EQ(xWebTransportStatus(client), xErrno_Again);
    xWebTransportSetNotify(client, notify, &client_events);
  }

  void connect() {
    ASSERT_NO_FATAL_FAILURE(start());
    ASSERT_TRUE(wait([&] { return client_events & (xQuicEvent_Connected | xQuicEvent_Closed); }));
    ASSERT_EQ(xWebTransportStatus(client), xErrno_Ok);
    ASSERT_NE(remote, nullptr);
    ASSERT_EQ(xWebTransportStatus(remote), xErrno_Ok);
    client_events = remote_events = 0;
  }
};

TEST_F(WebTransportTest, DatagramCreditAndReliableStreamBackpressureAreIndependent) {
  ASSERT_NO_FATAL_FAILURE(connect());
  auto limit = xWebTransportMaxDatagramSize(client);
  ASSERT_GE(limit, 1024u);
  std::string data(limit, 'a'), copy(limit, '\0');
  ASSERT_EQ(xWebTransportSendDatagram(client, data.c_str(), data.size() + 1), xErrno_InvalidArg);
  ASSERT_EQ(xWebTransportOpen(client, xQuicDirection_Bidi, &local_stream), xErrno_Ok);
  xQuicStreamSetNotify(local_stream, notify, &stream_events);
  size_t      n;
  std::string payload(256 * 1024, 'b');
  ASSERT_EQ(xQuicStreamWrite(local_stream, payload.data(), payload.size(), &n), xErrno_Ok);
  ASSERT_GT(n, 0u);
  ASSERT_LT(n, payload.size());
  ASSERT_EQ(xQuicStreamWrite(local_stream, "x", 1, &n), xErrno_Again);
  ASSERT_EQ(xWebTransportSendDatagram(client, data.data(), data.size()), xErrno_Ok);
  ASSERT_EQ(xWebTransportSendDatagram(remote, nullptr, 0), xErrno_Ok);
  ASSERT_TRUE(wait([&] {
    return (remote_events & xQuicEvent_Datagram) && (client_events & xQuicEvent_Datagram) &&
           (remote_events & xQuicEvent_Readable) && (stream_events & xQuicEvent_Writable);
  }));
  ASSERT_EQ(xWebTransportRecvDatagram(client, nullptr, 0, &n), xErrno_Ok);
  EXPECT_EQ(n, 0u);
  ASSERT_EQ(xWebTransportRecvDatagram(remote, nullptr, 0, &n), xErrno_InvalidArg);
  ASSERT_EQ(n, limit);
  ASSERT_EQ(xWebTransportRecvDatagram(remote, &copy[0], copy.size(), &n), xErrno_Ok);
  EXPECT_EQ(copy, data);
  EXPECT_EQ(xWebTransportRecvDatagram(remote, &copy[0], copy.size(), &n), xErrno_Again);
  ASSERT_EQ(xWebTransportAcceptStream(remote, xQuicDirection_Bidi, &remote_stream), xErrno_Ok);
  EXPECT_EQ(xQuicStreamRead(remote_stream, &copy[0], 1, &n), xErrno_Ok);
  EXPECT_EQ(n, 1u);
  EXPECT_EQ(copy[0], 'b');
  ASSERT_EQ(xQuicStreamWrite(local_stream, "x", 1, &n), xErrno_Ok);
  EXPECT_EQ(n, 1u);
}

TEST_F(WebTransportTest, CloseWakesBothStreamHalvesAndPreservesFullReason) {
  ASSERT_NO_FATAL_FAILURE(connect());
  ASSERT_EQ(xWebTransportOpen(client, xQuicDirection_Bidi, &local_stream), xErrno_Ok);
  ASSERT_TRUE(wait([&] {
    return xWebTransportAcceptStream(remote, xQuicDirection_Bidi, &remote_stream) == xErrno_Ok;
  }));
  xQuicStreamSetNotify(local_stream, notify, &stream_events);
  std::string reason(1024, 'a');
  reason[4] = '\0';
  reason.replace(254, 3, "\xe2\x98\x83");
  EXPECT_EQ(xWebTransportClose(client, 4, reason.c_str(), reason.size() + 1), xErrno_InvalidArg);
  EXPECT_EQ(xWebTransportClose(client, 4, "\xed\xa0\x80", 3), xErrno_InvalidArg);
  ASSERT_EQ(xWebTransportClose(client, UINT32_MAX, reason.data(), reason.size()), xErrno_Ok);
  EXPECT_EQ(xWebTransportClose(client, 1, "later", 5), xErrno_Ok);
  xWebTransportDestroy(client);
  client = nullptr;
  ASSERT_TRUE(wait([&] {
    return (stream_events & xQuicEvent_Readable) && (stream_events & xQuicEvent_Writable) &&
           (remote_events & xQuicEvent_Closed);
  }));
  EXPECT_EQ(xQuicStreamReadError(local_stream).code, 0x170d7b68u);
  EXPECT_EQ(xQuicStreamWriteError(local_stream).code, 0x170d7b68u);
  auto detail = xWebTransportError(remote);
  EXPECT_TRUE(detail.remote);
  EXPECT_EQ(detail.kind, xQuicError_Application);
  EXPECT_EQ(detail.code, UINT32_MAX);
  EXPECT_EQ(detail.reason_len, 254u);
  size_t n;
  auto   text = xWebTransportCloseReason(remote, &n);
  ASSERT_NE(text, nullptr);
  EXPECT_EQ(std::string(text, n), reason);
}

TEST_F(WebTransportTest, RejectsUntrustedOriginAndMissingRouteWithoutWaitingForFin) {
  ASSERT_NO_FATAL_FAILURE(start("https://other.example"));
  ASSERT_TRUE(wait([&] { return client_events & xQuicEvent_Closed; }));
  EXPECT_EQ(xWebTransportError(client).code, 403u);
  EXPECT_EQ(remote, nullptr);
  xWebTransportDestroy(client);
  client        = nullptr;
  client_events = 0;
  url += "/missing";
  ASSERT_NO_FATAL_FAILURE(start());
  ASSERT_TRUE(wait([&] { return client_events & xQuicEvent_Closed; }));
  EXPECT_EQ(xWebTransportError(client).code, 404u);
  EXPECT_EQ(admissions, 1);
}

TEST_F(WebTransportTest, ValidatesInputsAndCancelsPendingDns) {
  EXPECT_EQ(xWebTransportConnect("http://localhost/", nullptr, &client), xErrno_InvalidArg);
  EXPECT_EQ(xWebTransportConnect("https://localhost/#key", nullptr, &client), xErrno_InvalidArg);
  xWebTransportOptions options = {};
  options.origin               = "https://localhost/path";
  EXPECT_EQ(xWebTransportConnect(url.c_str(), &options, &client), xErrno_InvalidArg);
  EXPECT_EQ(client, nullptr);
  for (int i = 0; i < 8; ++i) {
    ASSERT_NO_FATAL_FAILURE(start());
    xWebTransportDestroy(client);
    client = nullptr;
  }
  ASSERT_NO_FATAL_FAILURE(connect());
  EXPECT_EQ(admissions, 1);
}

TEST_F(WebTransportTest, APlainSuccessfulConnectCannotSelectWebTransport) {
  route.on_done = [](xHttpCtx *ctx, void *) {
    EXPECT_EQ(xHttpCtxWrite(ctx, nullptr, 0), xErrno_Ok);
  };
  ASSERT_NO_FATAL_FAILURE(start());
  ASSERT_TRUE(wait([&] { return client_events & xQuicEvent_Closed; }));
  EXPECT_EQ(xWebTransportStatus(client), xErrno_NotSupported);
  EXPECT_FALSE(client_events & xQuicEvent_Connected);
}

TEST_F(WebTransportTest, TimeoutIncludesWaitingForTheConnectResponse) {
  hold = true;
  ASSERT_NO_FATAL_FAILURE(start(nullptr, 500));
  ASSERT_TRUE(wait([&] { return client_events & xQuicEvent_Closed; }));
  EXPECT_EQ(admissions, 1);
  EXPECT_EQ(xWebTransportStatus(client), xErrno_Timeout);
  EXPECT_FALSE(client_events & xQuicEvent_Connected);
}

TEST_F(WebTransportTest, DroppingTheObserverFromItsCallbackIsSafe) {
  ASSERT_NO_FATAL_FAILURE(start());
  xWebTransportSetNotify(
    client,
    [](void *arg, unsigned events) {
      if (!(events & xQuicEvent_Connected)) return;
      auto &test = *static_cast<WebTransportTest *>(arg);
      xWebTransportDestroy(test.client);
      test.client = nullptr;
    },
    this);
  ASSERT_TRUE(wait([&] { return !client && (remote_events & xQuicEvent_Closed); }));
  EXPECT_EQ(xWebTransportError(remote).code, 0u);
}

} // namespace

#endif // X_HAS_WEBTRANSPORT
