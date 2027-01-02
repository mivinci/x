/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifdef X_HAS_HTTP3
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <xpp/test.h>

#include <x/base/event.h>
#include <x/http/server.h>
#ifdef X_HAS_HTTP3
#include <x/quic/test_cert.h>
#endif

namespace {

class HttpServerH3ListenTest : public xpp::test::Fixture {
protected:
  xEventLoop  loop   = nullptr;
  xHttpServer server = nullptr;
  xTlsConf    config = {};
  const char *host   = "127.0.0.1";
#ifdef X_HAS_HTTP3
  quic_test::Certificate certificate;
#endif

  void set_up() override {
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
    server = xHttpServerCreate(nullptr);
    ASSERT_NE(server, nullptr);
#ifdef X_HAS_HTTP3
    ASSERT_TRUE(certificate.create());
    config.cert = certificate.cert;
    config.key  = certificate.key;
#else
    config.cert = "cert.pem";
    config.key  = "key.pem";
#endif
  }

  void tear_down() override {
    xHttpServerDestroy(server);
    if (loop) {
      xEventLoopLeave();
      xEventLoopDestroy(loop);
    }
  }
};

TEST_F(HttpServerH3ListenTest, RequiresServerCertificateAndKey) {
  EXPECT_EQ(xHttpServerListenHttp3(nullptr, host, 0, &config), xErrno_InvalidArg);
  EXPECT_EQ(xHttpServerListenHttp3(server, host, 0, nullptr), xErrno_InvalidArg);
  auto missing = config;
  missing.cert = nullptr;
  EXPECT_EQ(xHttpServerListenHttp3(server, host, 0, &missing), xErrno_InvalidArg);
  missing     = config;
  missing.key = nullptr;
  EXPECT_EQ(xHttpServerListenHttp3(server, host, 0, &missing), xErrno_InvalidArg);
}

#ifndef X_HAS_HTTP3

TEST_F(HttpServerH3ListenTest, DisabledBackendPreservesPlainListener) {
  EXPECT_FALSE(xHttpServerSupportsHttp3());
  ASSERT_EQ(xHttpServerListen(server, host, 0), xErrno_Ok);
  auto port = xHttpServerPort(server);
  ASSERT_NE(port, 0);
  EXPECT_EQ(xHttpServerListenHttp3(server, host, 0, &config), xErrno_NotSupported);
  EXPECT_EQ(xHttpServerPort(server), port);
}

#else

struct BoundSocket {
  int      fd;
  uint16_t port = 0;

  explicit BoundSocket(int type, uint16_t requested = 0) : fd(socket(AF_INET, type, 0)) {
    EXPECT_GE(fd, 0);
    sockaddr_in addr     = {};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = htons(requested);
    auto *address        = reinterpret_cast<sockaddr *>(&addr);
    if (bind(fd, address, sizeof(addr)) < 0) return;
    if (type == SOCK_STREAM) EXPECT_EQ(listen(fd, 1), 0);
    socklen_t len = sizeof(addr);
    EXPECT_EQ(getsockname(fd, address, &len), 0);
    port = ntohs(addr.sin_port);
  }

  BoundSocket(const BoundSocket &)            = delete;
  BoundSocket &operator=(const BoundSocket &) = delete;
  ~BoundSocket() {
    if (fd >= 0) close(fd);
  }
};

TEST_F(HttpServerH3ListenTest, PortZeroPairsListenersAndShutdownReleasesBoth) {
  ASSERT_TRUE(xHttpServerSupportsHttp3());
  ASSERT_EQ(xHttpServerListenHttp3(server, host, 0, &config), xErrno_Ok);
  const auto port = xHttpServerPort(server);
  ASSERT_NE(port, 0);
  EXPECT_EQ(xHttpServerListenHttp3(server, host, 0, &config), xErrno_InvalidState);
  EXPECT_EQ(xHttpServerPort(server), port);
  EXPECT_EQ(BoundSocket(SOCK_STREAM, port).port, 0);
  EXPECT_EQ(BoundSocket(SOCK_DGRAM, port).port, 0);

  int drained = 0;
  ASSERT_EQ(xHttpServerShutdown(
              server, [](void *arg) { ++*static_cast<int *>(arg); }, &drained),
            xErrno_Ok);
  EXPECT_EQ(drained, 1);
  EXPECT_EQ(xHttpServerPort(server), 0);
  EXPECT_EQ(BoundSocket(SOCK_STREAM, port).port, port);
  EXPECT_EQ(BoundSocket(SOCK_DGRAM, port).port, port);
}

TEST_F(HttpServerH3ListenTest, UdpConflictRollsBackTlsPreservesPlainListenerAndAllowsRetry) {
  ASSERT_EQ(xHttpServerListen(server, host, 0), xErrno_Ok);
  const auto plain = xHttpServerPort(server);
  auto       port  = BoundSocket(SOCK_STREAM).port;
  ASSERT_NE(port, 0);
  {
    BoundSocket conflict(SOCK_DGRAM, port);
    ASSERT_EQ(conflict.port, port);
    EXPECT_EQ(xHttpServerListenHttp3(server, host, port, &config), xErrno_SysError);
    EXPECT_EQ(xHttpServerPort(server), plain);
    EXPECT_EQ(BoundSocket(SOCK_STREAM, port).port, port);
  }
  ASSERT_EQ(xHttpServerListenHttp3(server, host, port, &config), xErrno_Ok);
  EXPECT_EQ(xHttpServerPort(server), plain);
  EXPECT_EQ(BoundSocket(SOCK_STREAM, plain).port, 0);
  EXPECT_EQ(BoundSocket(SOCK_STREAM, port).port, 0);
  EXPECT_EQ(BoundSocket(SOCK_DGRAM, port).port, 0);
}

TEST_F(HttpServerH3ListenTest, TcpConflictAndBadCredentialsAllowRetry) {
  {
    BoundSocket conflict(SOCK_STREAM);
    ASSERT_NE(conflict.port, 0);
    EXPECT_EQ(xHttpServerListenHttp3(server, host, conflict.port, &config), xErrno_SysError);
    EXPECT_EQ(BoundSocket(SOCK_DGRAM, conflict.port).port, conflict.port);
  }
  auto invalid = config;
  invalid.key  = certificate.dir;
  EXPECT_EQ(xHttpServerListenHttp3(server, host, 0, &invalid), xErrno_SysError);
  EXPECT_EQ(xHttpServerPort(server), 0);
  ASSERT_EQ(xHttpServerListenHttp3(server, host, 0, &config), xErrno_Ok);
  auto port = xHttpServerPort(server);
  ASSERT_NE(port, 0);
  xHttpServerDestroy(server);
  server = nullptr;
  EXPECT_EQ(BoundSocket(SOCK_STREAM, port).port, port);
  EXPECT_EQ(BoundSocket(SOCK_DGRAM, port).port, port);
}

#endif

} // namespace
