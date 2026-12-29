/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdio>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/http/proxy.h>
#include <xpp/http/server.h>
#include <xpp/http/test/evil_server.h>
#include <xpp/http/test/server.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/promise/combinators.h>

#if !defined(_WIN32) && (defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS))
#include <xpp/net/tls.h>

#include <x/quic/test_cert.h>
#endif

namespace xpp {
namespace http {
namespace {

class ProxyProtocol : public ::testing::Test {
protected:
  EventLoop loop;
  WaitScope scope{loop};
  Client    client =
    Client::builder().timeout(5000).redirect(0).error_for_status(false).proxy("").build().unwrap();
};

TEST_F(ProxyProtocol, StreamsBinaryPostAndPreservesPathAndQuery) {
  test::Server upstream([](Request req) {
    EXPECT_EQ(req.method(), Method::Post);
    EXPECT_EQ(req.url(), "/a%2Fb?q=hello%20world&x=1");
    EXPECT_EQ(req.headers().get("Content-Type").unwrap(), "application/octet-stream");
    return Response::ok(req.into_body());
  });
  auto         proxy = ReverseProxy::builder().upstream(upstream.url()).build().unwrap();
  test::Server server(
    [proxy](ServerBuilder &builder) { builder.router(Router().fallback(proxy)); });
  auto bytes   = Bytes::from("hello\0world", 11);
  auto request = Request::builder()
                   .method(Method::Post)
                   .url(test::url_for(server.port(), "/a%2Fb?q=hello%20world&x=1"))
                   .header("Content-Type", "application/octet-stream")
                   .body(bytes);
  ASSERT_TRUE(request);
  auto result = client.send(std::move(request).unwrap()).await();
  ASSERT_TRUE(result);
  EXPECT_EQ(result->status_code(), 200);
  auto body = result->bytes().await();
  ASSERT_TRUE(body);
  EXPECT_EQ(body.unwrap(), bytes);
}

TEST_F(ProxyProtocol, ForwardsUpstreamTrailersOnlyToAnHttp2Writer) {
  test::Server upstream([](Request req) {
    EXPECT_EQ(req.version(), Version::H2);
    HeaderMap fields;
    fields.insert("x-final", "done");
    return Response::builder().trailers(std::move(fields)).body("payload");
  });
  auto h2 = Client::builder().timeout(5000).proxy("").http2_prior_knowledge().build().unwrap();
  test::Server server(ReverseProxy::builder().upstream(upstream.url()).client(h2).build().unwrap());
  auto         h1 = Client::builder().timeout(5000).proxy("").http1_only().build().unwrap();
  for (const auto *sender : {&h1, &h2}) {
    auto reply = sender->get(server.url()).await();
    ASSERT_TRUE(reply);
    auto body = reply->text().await();
    ASSERT_TRUE(body);
    EXPECT_EQ(body.unwrap(), "payload");
    EXPECT_FALSE(reply->header("x-final"));
    if (sender == &h2) {
      ASSERT_TRUE(reply->trailers().contains("x-final"));
      EXPECT_EQ(reply->trailers().get("x-final").unwrap(), "done");
    } else {
      EXPECT_TRUE(reply->trailers().empty());
    }
  }
}

TEST_F(ProxyProtocol, LeavesRedirectsAndHttpErrorsForTheCaller) {
  test::Server upstream([](Request req) {
    if (req.url() == "/missing") return Response::builder().status(404).body("missing");
    return Response::builder().status(302).header("Location", "/missing").body("redirect");
  });
  // Ordinary calls on the supplied client still follow redirects and treat
  // error statuses as failures. Both proxy overrides apply per request.
  auto shared = Client::builder().timeout(5000).proxy("").build().unwrap();
  auto proxy  = ReverseProxy::builder().upstream(upstream.url()).client(shared).build().unwrap();
  test::Server server(proxy);
  auto         redirect = client.get(server.url()).await();
  ASSERT_TRUE(redirect);
  EXPECT_EQ(redirect->status_code(), 302);
  EXPECT_EQ(redirect->header("location").unwrap(), "/missing");
  EXPECT_EQ(redirect->text().await().unwrap(), "redirect");
  auto missing = client.get(test::url_for(server.port(), "/missing")).await();
  ASSERT_TRUE(missing);
  EXPECT_EQ(missing->status_code(), 404);
  EXPECT_EQ(missing->text().await().unwrap(), "missing");
  auto direct = shared.get(upstream.url()).await();
  ASSERT_FALSE(direct);
  EXPECT_TRUE(direct.unwrap_err().is_status_error());
}

TEST_F(ProxyProtocol, StripsHopFieldsBeforeTheNextConnectionChoosesItsFraming) {
  HeaderMap    seen;
  test::Server upstream([&](Request req) {
    EXPECT_EQ(req.url(), "/a/../b?x=/./");
    seen = req.headers();
    return Response::builder()
      .header("Keep-Alive", "timeout=5")
      .header("Upgrade", "websocket")
      .header("Set-Cookie", "a=1")
      .header("Proxy-Connection", "keep-alive")
      .header("Set-Cookie", "b=2")
      .header("Alt-Svc", "h3=\":8443\"")
      .body("ok");
  });
  auto         defaults = Client::builder()
                    .proxy("")
                    .timeout(5000)
                    .header("Host", "configured.example")
                    .header("X-Other", "configured")
                    .header("X-Default", "present")
                    .header("TE", "trailers")
                    .build()
                    .unwrap();
  auto proxy   = ReverseProxy::builder().upstream(upstream.url()).client(defaults).build().unwrap();
  auto request = Request::builder()
                   .url("/a/../b?x=/./")
                   .header("Host", "original.example")
                   .header("X-Dynamic", "drop")
                   .header("Connection", "Keep-Alive, X-Dynamic")
                   .header("Connection", "close, X-Other")
                   .header("Trailer", "X-End")
                   .header("Proxy-Authorization", "private")
                   .header("X-Keep", "keep")
                   .body();
  ASSERT_TRUE(request);
  auto result = proxy(std::move(request).unwrap()).await();
  ASSERT_TRUE(result);
  EXPECT_EQ(result->status_code(), 200);
  EXPECT_EQ(seen.get("host").unwrap(), upstream.url().substr(7));
  EXPECT_EQ(seen.get("x-keep").unwrap(), "keep");
  EXPECT_EQ(seen.get("x-default").unwrap(), "present");
  for (auto name : {"x-dynamic", "x-other", "te", "trailer", "proxy-authorization"})
    EXPECT_FALSE(seen.contains(name)) << name;
  for (auto name : {"connection", "keep-alive", "proxy-connection", "upgrade", "alt-svc",
                    "content-length", "transfer-encoding"})
    EXPECT_FALSE(result->headers().contains(name)) << name;
  auto cookies = result->headers().get_all("set-cookie");
  ASSERT_EQ(cookies.size(), 2u);
  auto cookie = cookies.begin();
  EXPECT_EQ(*cookie, "a=1");
  EXPECT_EQ(*++cookie, "b=2");
  EXPECT_EQ(result->text().await().unwrap(), "ok");
}

TEST_F(ProxyProtocol, DownstreamDropCancelsAStalledUpstreamAfterHeaders) {
  auto         listener = net::TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto         origin   = test::url_for(listener.local_addr().unwrap().port());
  auto         proxy    = ReverseProxy::builder().upstream(origin).build().unwrap();
  test::Server server(proxy);
  auto         response = client.get(server.url());
  auto         accepted = timeout(5000, listener.accept()).await();
  ASSERT_TRUE(accepted && accepted.unwrap());
  auto   peer = std::move(accepted.unwrap().unwrap().first);
  String request;
  char   buffer[512];
  while (!request.ends_with("\r\n\r\n")) {
    auto part = timeout(5000, peer.read(buffer, sizeof(buffer))).await();
    ASSERT_TRUE(part && part.unwrap());
    auto n = part.unwrap().unwrap();
    ASSERT_GT(n, 0u);
    request.push_str(String::from_utf8(buffer, n).unwrap());
  }
  // Explicit raw headers let Connection nominate fields on either side of it.
  const char headers[] = "HTTP/1.1 200 OK\r\nX-Old: a\r\nConnection: X-OLD, x-New\r\n"
                         "X-New: b\r\nX-Retain: c\r\nContent-Length: 100\r\n\r\na";
  ASSERT_TRUE(io::write_all(peer, headers, sizeof(headers) - 1).await());
  {
    auto reply = response.await();
    ASSERT_TRUE(reply);
    EXPECT_FALSE(reply->header("x-old"));
    EXPECT_FALSE(reply->header("x-new"));
    EXPECT_EQ(reply->header("x-retain").unwrap(), "c");
    EXPECT_EQ(reply->body().read(buffer, sizeof(buffer)).await().unwrap(), 1u);
    EXPECT_EQ(buffer[0], 'a');
  }
  auto end = timeout(2000, peer.read(buffer, sizeof(buffer))).await();
  ASSERT_TRUE(end);
  EXPECT_TRUE(end.unwrap().is_err() || end.unwrap().unwrap() == 0);
}

TEST_F(ProxyProtocol, AnUpstreamTruncationAbortsTheDownstreamStream) {
  test::EvilSpec spec;
  spec.body      = test::payload_of(1024 * 1024, 'x');
  spec.send_only = 64 * 1024;
  test::EvilServer upstream(spec);
  test::Server     server(
    ReverseProxy::builder().upstream(test::url_for(upstream.port())).build().unwrap());
  auto reply = client.get(server.url()).await();
  ASSERT_TRUE(reply);
  EXPECT_EQ(reply->status_code(), 200);
  EXPECT_FALSE(reply->bytes().await());
}

#if !defined(_WIN32) && (defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS))
TEST_F(ProxyProtocol, VerifiesTheUpstreamCertificate) {
  quic_test::Certificate cert;
  ASSERT_TRUE(cert.create());
  auto upstream = Server::builder()
                    .bind("127.0.0.1", 0)
                    .tls(net::TlsConfig::server(cert.cert, cert.key).with_skip_verify(true))
                    .route("/", [](Request) { return Response::ok("verified"); })
                    .build()
                    .unwrap();
  auto running = upstream.serve();
  ASSERT_NE(upstream.port(), 0);
  char origin[64];
  std::snprintf(origin, sizeof(origin), "https://127.0.0.1:%u",
                static_cast<unsigned>(upstream.port()));
  auto         trusted = Client::builder().timeout(5000).tls(cert.cert).proxy("").build().unwrap();
  test::Server server(ReverseProxy::builder().upstream(origin).client(trusted).build().unwrap());
  auto         result = client.get(server.url()).await();
  ASSERT_TRUE(result);
  EXPECT_EQ(result->status_code(), 200);
  EXPECT_EQ(result->text().await().unwrap(), "verified");
  auto untrusted = ReverseProxy::builder().upstream(origin).client(client).build().unwrap();
  auto bad       = untrusted(Request::builder().url("/").body().unwrap()).await();
  ASSERT_TRUE(bad);
  EXPECT_EQ(bad->status_code(), 502);
  upstream.stop();
  auto stopped = timeout(5000, std::move(running)).await();
  ASSERT_TRUE(stopped);
  EXPECT_TRUE(stopped.unwrap());
}
#endif

} // namespace
} // namespace http
} // namespace xpp
