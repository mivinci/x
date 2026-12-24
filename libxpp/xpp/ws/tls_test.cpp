/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <unistd.h>

#include <cstdio>
#include <cstdlib>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/http/server.h>
#include <xpp/promise/combinators.h>
#include <xpp/ws.h>

#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)
namespace {

struct TestCert {
  char dir[64]  = "/tmp/xpp-wss-XXXXXX";
  char cert[96] = {};
  char key[96]  = {};

  bool create() {
    if (!mkdtemp(dir)) return false;
    std::snprintf(cert, sizeof(cert), "%s/cert.pem", dir);
    std::snprintf(key, sizeof(key), "%s/key.pem", dir);
    char command[512];
    std::snprintf(command, sizeof(command),
                  "openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost "
                  "-addext subjectAltName=DNS:localhost -keyout %s -out %s 2>/dev/null",
                  key, cert);
    return std::system(command) == 0;
  }

  ~TestCert() {
    if (!cert[0]) return;
    unlink(cert);
    unlink(key);
    rmdir(dir);
  }
};

TEST(WsTlsTest, ClientChecksServerCertificateBeforeUpgrade) {
  TestCert certificates;
  ASSERT_TRUE(certificates.create());
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  // This server authenticates with a certificate, without requesting client certificates.
  auto config =
    xpp::net::TlsConfig::server(certificates.cert, certificates.key).with_skip_verify(true);
  auto server = xpp::http::Server::builder()
                  .bind("127.0.0.1", 0)
                  .tls(std::move(config))
                  .route("GET /echo",
                         [](xpp::http::Request) {
                           return xpp::ws::upgrade([](xpp::ws::WebSocket socket) {
                             return socket.messages().for_each(
                               [socket](xpp::ws::Result<xpp::ws::Message> item) {
                                 if (!item) return xpp::resolve();
                                 return socket.send(std::move(item).unwrap()).discard();
                               });
                           });
                         })
                  .build()
                  .unwrap();
  auto running = server.serve();
  ASSERT_NE(server.port(), 0);
  char url[96];
  std::snprintf(url, sizeof(url), "wss://localhost:%u/echo", static_cast<unsigned>(server.port()));
  xpp::ws::Options options;
  options.connect_timeout_ms = 2000;
  auto untrusted             = xpp::timeout(4000, xpp::ws::connect(url, options)).await();
  ASSERT_TRUE(untrusted);
  ASSERT_TRUE(untrusted.unwrap().is_err());
  EXPECT_EQ(untrusted.unwrap().unwrap_err().kind, xpp::ws::Error::Kind::Connect);

  auto trusted   = xpp::net::TlsConfig::client().with_ca(certificates.cert);
  auto connected = xpp::timeout(4000, xpp::ws::connect(url, options, trusted)).await();
  ASSERT_TRUE(connected);
  ASSERT_TRUE(connected.unwrap()) << connected.unwrap().unwrap_err().code;
  auto socket = std::move(connected.unwrap()).unwrap();
  auto sent   = xpp::timeout(2000, socket.send(xpp::ws::Message::text("secure echo"))).await();
  ASSERT_TRUE(sent);
  ASSERT_TRUE(sent.unwrap());
  auto messages = socket.messages();
  auto reply    = xpp::timeout(4000, messages.next_result()).await();
  ASSERT_TRUE(reply);
  ASSERT_TRUE(reply.unwrap());
  auto message = std::move(reply.unwrap()).unwrap();
  ASSERT_TRUE(message);
  EXPECT_EQ(message.unwrap().data().to_string().unwrap(), "secure echo");
  auto closed = xpp::timeout(2000, socket.close()).await();
  ASSERT_TRUE(closed);
  EXPECT_TRUE(closed.unwrap());
  ASSERT_TRUE(server.shutdown());
  auto stopped = xpp::timeout(2000, std::move(running)).await();
  ASSERT_TRUE(stopped);
  EXPECT_TRUE(stopped.unwrap());
}

} // namespace
#endif
