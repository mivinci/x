/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef _WIN32

#include "server_test_helper.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <string>

#include <xpp/test.h>

#include <x/http/client.h>
#include <x/net/tcp.h>
#ifdef X_HAS_OPENSSL
#include <x/quic/test_cert.h>
#endif

namespace {

struct ScopedEnv {
  const char *name;
  bool        present;
  std::string saved;

  ScopedEnv(const char *key, const std::string &value) : name(key) {
    const char *old = std::getenv(key);
    present         = old != nullptr;
    if (old) saved = old;
    EXPECT_EQ(setenv(key, value.c_str(), 1), 0);
  }

  ~ScopedEnv() {
    EXPECT_EQ(present ? setenv(name, saved.c_str(), 1) : unsetenv(name), 0);
  }
};

// The proxy reads the negotiation on the client loop. Once the tunnel opens,
// the origin server takes over the same socket, including any TLS handshake.
struct HttpClientProxyTest : HttpServerTest {
  xHttpClient  client   = nullptr;
  xTcpListener listener = nullptr;
  int          peer     = -1;
  std::string  endpoint, wire, origin_headers;
  size_t       needed = 0;
  int          error  = -1;
  long         status = 0;

  void set_up() override {
    ASSERT_NO_FATAL_FAILURE(HttpServerTest::set_up());
    route(
      "GET /check",
      [](xHttpCtx *ctx, void *arg) {
        auto &test = *static_cast<HttpClientProxyTest *>(arg);
        test.origin_headers.assign(ctx->headers, ctx->headers_len);
        EXPECT_EQ(xHttpCtxSend(ctx, "ok", 2), xErrno_Ok);
      },
      this);

    listener = xTcpListenerCreateFd("127.0.0.1", 0, nullptr, accept_peer, this);
    ASSERT_NE(listener, nullptr);
    sockaddr_in addr = {};
    socklen_t   len  = sizeof(addr);
    ASSERT_EQ(getsockname(xSocketFd(xTcpListenerSocket(listener)),
                          reinterpret_cast<sockaddr *>(&addr), &len),
              0);
    endpoint = "127.0.0.1:" + std::to_string(ntohs(addr.sin_port));
  }

  void tear_down() override {
    xHttpClientDestroy(client);
    xTcpListenerDestroy(listener);
    if (peer >= 0) close(peer);
    HttpServerTest::tear_down();
  }

  static void accept_peer(xTcpListener, int fd, const sockaddr *, socklen_t, void *arg) {
    auto &test = *static_cast<HttpClientProxyTest *>(arg);
    xTcpListenerDestroy(test.listener);
    test.listener = nullptr;
    test.peer     = fd;
    xEventLoopStop(test.loop);
  }

  static void read_peer(int fd, xEventMask, void *arg) {
    auto   &test = *static_cast<HttpClientProxyTest *>(arg);
    char    buf[1024];
    size_t  len = test.needed ? std::min(sizeof(buf), test.needed - test.wire.size()) : sizeof(buf);
    ssize_t n   = recv(fd, buf, len, 0);
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return;
    if (n > 0) test.wire.append(buf, static_cast<size_t>(n));
    bool complete = test.needed ? test.wire.size() == test.needed
                                : test.wire.find("\r\n\r\n") != std::string::npos;
    if (n <= 0 || complete) xEventLoopStop(test.loop);
  }

  void get(const std::string &url, const char *proxy, const xTlsConf *tls = nullptr) {
    xHttpClientConf conf = {};
    conf.http_version    = xHttpVersion_H1;
    conf.proxy           = proxy;
    conf.no_proxy        = proxy ? "" : nullptr;
    conf.tls             = tls;
    conf.follow_location = 1;
    conf.timeout_ms      = 4000;
    client               = xHttpClientCreate(&conf);
    ASSERT_NE(client, nullptr);

    const char      *headers[] = {"Authorization: Bearer origin", nullptr};
    xHttpRequestConf req       = {};
    req.url                    = url.c_str();
    req.headers                = headers;
    req.on_done                = [](xHttpCtx *ctx, void *arg) {
      auto &test  = *static_cast<HttpClientProxyTest *>(arg);
      test.error  = ctx->curl_code;
      test.status = ctx->status_code;
      xEventLoopStop(test.loop);
    };
    ASSERT_EQ(xHttpClientGet(client, &req, this), xErrno_Ok);
    run_for(loop, 5000);
    ASSERT_GE(peer, 0) << "Client error " << error;
    int flags = fcntl(peer, F_GETFL);
    ASSERT_GE(flags, 0);
    ASSERT_EQ(fcntl(peer, F_SETFL, flags | O_NONBLOCK), 0);
  }

  void receive(size_t bytes = 0) {
    needed = bytes;
    wire.clear();
    auto reader = xEventAdd(peer, xEvent_Read | xEvent_LevelTriggered, read_peer, this);
    ASSERT_NE(reader, nullptr);
    run_for(loop, 5000);
    ASSERT_EQ(xEventDel(reader), xErrno_Ok);
    ASSERT_EQ(error, -1) << "Client completed during negotiation";
    if (bytes) {
      ASSERT_EQ(wire.size(), bytes);
    } else {
      ASSERT_NE(wire.find("\r\n\r\n"), std::string::npos);
    }
  }

  void expect_success() {
    EXPECT_EQ(error, xHttpClientError_Ok);
    EXPECT_EQ(status, 200);
    EXPECT_EQ(origin_headers.find("Proxy-Authorization:"), std::string::npos);
    EXPECT_EQ(origin_headers.find("dXNlcjpwYXNz"), std::string::npos);
  }

  void open_tunnel(const std::string &reply) {
    ASSERT_TRUE(send_str(peer, reply));
    int fd = peer;
    peer   = -1;
    ASSERT_EQ(xHttpServerAcceptFd(server, fd), xErrno_Ok);
    run_for(loop, 5000);
  }

  void expect_tunneled_request() {
    expect_success();
    EXPECT_NE(origin_headers.find("Authorization: Bearer origin\r\n"), std::string::npos);
  }
};

TEST_F(HttpClientProxyTest, EnvironmentForwardsAbsoluteUriAndBypassesProxyOnRedirect) {
  ASSERT_EQ(xHttpServerListen(server, "127.0.0.1", 0), xErrno_Ok);
  std::string direct = "127.0.0.1:" + std::to_string(xHttpServerPort(server));
  ScopedEnv   proxy("http_proxy", "http://user:pass@" + endpoint);
  ScopedEnv   bypass("no_proxy", direct);
  ASSERT_NO_FATAL_FAILURE(get("http://origin.invalid:8000/start?q=1#fragment", nullptr));
  ASSERT_NO_FATAL_FAILURE(receive());
  EXPECT_EQ(wire.find("GET http://origin.invalid:8000/start?q=1 HTTP/1.1\r\n"), 0u);
  EXPECT_NE(wire.find("\r\nHost: origin.invalid:8000\r\n"), std::string::npos);
  EXPECT_NE(wire.find("\r\nAuthorization: Bearer origin\r\n"), std::string::npos);
  EXPECT_NE(wire.find("\r\nProxy-Authorization: Basic dXNlcjpwYXNz\r\n"), std::string::npos);

  ASSERT_TRUE(send_str(peer, "HTTP/1.1 302 Found\r\nLocation: http://" + direct +
                               "/check\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"));
  run_for(loop, 5000);
  expect_success();
  EXPECT_NE(origin_headers.find("Host: " + direct + "\r\n"), std::string::npos);
  EXPECT_EQ(origin_headers.find("Bearer origin"), std::string::npos);
}

TEST_F(HttpClientProxyTest, Socks5ResolvesLocalhostBeforeConnect) {
  ASSERT_NO_FATAL_FAILURE(get("http://localhost:8000/check", ("socks5://" + endpoint).c_str()));
  ASSERT_NO_FATAL_FAILURE(receive(3));
  ASSERT_EQ(wire, std::string({5, 1, 0}));
  ASSERT_TRUE(send_str(peer, {5, 0}));

  // localhost may resolve to either loopback family. Port 8000 is 0x1f40.
  ASSERT_NO_FATAL_FAILURE(receive(4));
  if (wire[3] == 4) {
    EXPECT_EQ(wire, std::string({5, 1, 0, 4}));
    ASSERT_NO_FATAL_FAILURE(receive(18));
    EXPECT_EQ(wire, std::string(15, '\0') + "\x01\x1f\x40");
  } else {
    ASSERT_EQ(wire, std::string({5, 1, 0, 1}));
    ASSERT_NO_FATAL_FAILURE(receive(6));
    EXPECT_EQ(wire, std::string({127, 0, 0, 1, 0x1f, 0x40}));
  }
  ASSERT_NO_FATAL_FAILURE(open_tunnel({5, 0, 0, 1, 127, 0, 0, 1, 0, 80}));
  expect_tunneled_request();
}

TEST_F(HttpClientProxyTest, Socks5hAuthenticatesAndSendsUnresolvedHostname) {
  std::string proxy = "socks5h://u:p@" + endpoint;
  ASSERT_NO_FATAL_FAILURE(get("http://origin.invalid:8000/check", proxy.c_str()));
  ASSERT_NO_FATAL_FAILURE(receive(4));
  ASSERT_EQ(wire, std::string({5, 2, 0, 2}));
  ASSERT_TRUE(send_str(peer, {5, 2}));
  ASSERT_NO_FATAL_FAILURE(receive(5));
  ASSERT_EQ(wire, std::string({1, 1, 'u', 1, 'p'}));
  ASSERT_TRUE(send_str(peer, {1, 0}));

  const std::string name = "origin.invalid";
  ASSERT_NO_FATAL_FAILURE(receive(7 + name.size()));
  EXPECT_EQ(wire, std::string({5, 1, 0, 3, static_cast<char>(name.size())}) + name + "\x1f\x40");
  ASSERT_NO_FATAL_FAILURE(open_tunnel({5, 0, 0, 3, 1, 'x', 0, 80}));
  expect_tunneled_request();
}

#ifdef X_HAS_OPENSSL
struct HttpsClientProxyTest : HttpClientProxyTest {
  void connect_https(const std::string &authority) {
    quic_test::Certificate cert;
    ASSERT_TRUE(cert.create());
    xTlsConf server_tls    = {};
    server_tls.cert        = cert.cert;
    server_tls.key         = cert.key;
    server_tls.skip_verify = 1; // One-way TLS. The client verifies the origin below.
    ASSERT_EQ(xHttpServerSetTls(server, &server_tls), xErrno_Ok);

    xTlsConf trust    = {};
    trust.ca          = cert.cert;
    std::string proxy = "http://user:pass@" + endpoint;
    ASSERT_NO_FATAL_FAILURE(get("https://" + authority + "/check", proxy.c_str(), &trust));
    ASSERT_NO_FATAL_FAILURE(receive());
    EXPECT_EQ(wire.find("CONNECT " + authority + " HTTP/1.1\r\n"), 0u);
    EXPECT_NE(wire.find("\r\nHost: " + authority + "\r\n"), std::string::npos);
    EXPECT_NE(wire.find("\r\nProxy-Authorization: Basic dXNlcjpwYXNz\r\n"), std::string::npos);
    EXPECT_EQ(wire.find("Bearer origin"), std::string::npos);
    open_tunnel("HTTP/1.1 200 Connection Established\r\n\r\n");
  }
};

TEST_F(HttpsClientProxyTest, ConnectAuthenticatesThenUpgradesToVerifiedOriginTls) {
  ASSERT_NO_FATAL_FAILURE(connect_https("localhost:8443"));
  expect_tunneled_request();
  EXPECT_NE(origin_headers.find("Host: localhost:8443\r\n"), std::string::npos);
}

TEST_F(HttpsClientProxyTest, ConnectVerifiesOriginNameEvenWhenCertificateMatchesProxyIp) {
  ASSERT_NO_FATAL_FAILURE(connect_https("other.invalid:8443"));
  EXPECT_TRUE(error == xHttpClientError_Tls || error == xHttpClientError_Certificate) << error;
  EXPECT_TRUE(origin_headers.empty());
}
#endif

} // namespace

#endif // !_WIN32
