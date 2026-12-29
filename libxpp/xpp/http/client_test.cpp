/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * client_test.cpp — Layer 3 integration tests for xpp::http::Client.
 *
 * Uses xpp::http::test::Server (loopback, no external network) to
 * exercise Client::send end-to-end: request submission, push→pull
 * body bridge, header parsing, error mapping, and timeout.
 *
 * test::Server runs on the client's loop. A top-level await drives the
 * server handlers and the client transfer on the same thread.
 */

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/http/test/evil_server.h>
#include <xpp/http/test/server.h>
#include <xpp/path.h>
#include <xpp/promise/combinators.h>
#include <xpp/runtime.h>

#if !defined(_WIN32) && (defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS))
#include <x/quic/test_cert.h>
#endif

namespace xpp {
namespace http {
namespace {

/* ───────────────────────────────────────────────────────────────────
 *  Client construction
 * ─────────────────────────────────────────────────────────────────── */

TEST(ClientTest, BuilderProducesWorkingClient) {
  EventLoop loop;
  WaitScope scope(loop);

  auto client_r = Client::builder().build();
  ASSERT_TRUE(client_r.is_ok());
  Client client = std::move(client_r).unwrap();
  (void)client;
}

TEST(ClientTest, BuildOutsideLoopAndSubmitFromCopies) {
  auto client = Client::builder().build().unwrap();
  EXPECT_FALSE(client.is_active());
  auto rejected = client.get("http://localhost/").await();
  ASSERT_TRUE(rejected.is_err());
  EXPECT_EQ(rejected.unwrap_err().kind(), Error::Kind::Io);
  const auto copy  = client;
  auto       moved = std::move(client);
  EventLoop  loop;
  WaitScope  scope(loop);
  EXPECT_FALSE(client.is_active());
  EXPECT_TRUE(copy.is_active());
  EXPECT_TRUE(moved.is_active());
  test::TestResponseSpec spec;
  spec.body = Bytes::from("copy");
  test::Server server(spec);
  auto         response = copy.get(server.url()).await().unwrap();
  EXPECT_EQ(response.text().await().unwrap(), "copy");
}

TEST(ClientTest, Http3CapabilityMatchesXhttp) {
  const bool supports = Client::supports_http3();
  EXPECT_EQ(supports, xHttpClientSupportsHttp3() != 0);
}

TEST(ClientTest, BuilderValidatesHeadersAndOptionsBeforeEnteringALoop) {
  const auto embedded = String::from_utf8("a\0b", 3).unwrap();
  EXPECT_TRUE(Client::builder().user_agent("example\r\nOther: value").build().is_err());
  EXPECT_TRUE(Client::builder().header("Name: value", "other").build().is_err());
  EXPECT_TRUE(Client::builder().header("Name", "a\nb").build().is_err());
  EXPECT_TRUE(Client::builder().proxy(embedded).build().is_err());
  EXPECT_TRUE(Client::builder().no_proxy(embedded).build().is_err());
  EXPECT_TRUE(Client::builder().tls(embedded).build().is_err());
  auto options = Client::builder();
  EXPECT_TRUE(options.user_agent(embedded).proxy(embedded).build().is_err());
  EXPECT_TRUE(options.user_agent("ok").build().is_err());
  EXPECT_TRUE(options.proxy("").build().is_ok());
  EXPECT_TRUE(Client::builder().proxy("").header("X-Note", "a\tb").build().is_ok());
  EXPECT_TRUE(Request::builder().url("http://localhost/").header("Bad: name", "x").body().is_err());
}

TEST(ClientTest, TlsNullAndEmptyValuesKeepTheirDistinctSemantics) {
  const xpp::OsChar nul_units[] = {'/', 't', 'm', 'p', '/', 'b', 'a', 'd', 0, 'c', 'a'};
  const Path        invalid_path(nul_units, sizeof(nul_units) / sizeof(xpp::OsChar));
  auto              builder = Client::builder();

  auto rejected = builder.tls(invalid_path).build();
  ASSERT_TRUE(rejected.is_err());
  EXPECT_EQ(rejected.unwrap_err().kind(), Error::Kind::Protocol);
  EXPECT_TRUE(builder.tls(Path()).build().is_ok());

  EXPECT_TRUE(builder.tls(invalid_path).build().is_err());
  EXPECT_TRUE(builder.tls(nullptr).build().is_ok());
}

TEST(ClientTest, TlsPathValidationDoesNotUseHeaderRules) {
  const xpp::OsChar tab_units[] = {'/', 't', 'm', 'p', '/', 'c', 'a', '\t', '.', 'p', 'e', 'm'};
  EXPECT_TRUE(Client::builder()
                .tls(Path(tab_units, sizeof(tab_units) / sizeof(xpp::OsChar)))
                .build()
                .is_ok());
  const xpp::OsChar slash_units[] = {'/', 't', 'm', 'p', '/', 'c', 'r', '\n', 'p', 'e', 'm'};
  EXPECT_TRUE(Client::builder()
                .tls(Path(slash_units, sizeof(slash_units) / sizeof(xpp::OsChar)))
                .build()
                .is_ok());
}

#ifdef _WIN32
TEST(ClientTest, TlsRejectsBadWindowsPathsAndRecoversAfterReplacement) {
  const xpp::OsChar good[]  = {'C', ':', '\\', 'c', 'a', '.', 'p', 'e', 'm'};
  const xpp::OsChar bad[]   = {static_cast<xpp::OsChar>(0xd800), L'c', L'a'};
  auto              builder = Client::builder();
  auto              invalid = builder.tls(Path(bad, sizeof(bad) / sizeof(xpp::OsChar))).build();
  ASSERT_TRUE(invalid.is_err());
  EXPECT_EQ(invalid.unwrap_err().kind(), Error::Kind::Protocol);
  EXPECT_TRUE(builder.tls(Path(good, sizeof(good) / sizeof(xpp::OsChar))).build().is_ok());
}
#endif

#if !defined(_WIN32) && (defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS))
struct TemporaryFile {
  std::string path;
  ~TemporaryFile() {
    if (!path.empty()) std::remove(path.c_str());
  }
  bool remove() {
    if (path.empty()) return true;
    if (std::remove(path.c_str()) != 0) return false;
    path.clear();
    return true;
  }
};

static void runHttpsHandshake(const quic_test::Certificate &cert, const ClientBuilder &builder) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      server =
    Server::builder()
      .bind("127.0.0.1", 0)
      .tls(net::TlsConfig::server(Path(cert.cert), Path(cert.key)).with_skip_verify(true))
      .route("GET /", [](Request) { return Response::ok("secure"); })
      .build()
      .unwrap();
  auto running = server.serve();
  ASSERT_NE(server.port(), 0);
  auto client = builder.build().unwrap();
  char url[64];
  std::snprintf(url, sizeof(url), "https://127.0.0.1:%u/", static_cast<unsigned>(server.port()));

  auto response = client.get(url).await();
  ASSERT_TRUE(response.is_ok()) << response.unwrap_err().message();
  EXPECT_EQ(response.unwrap().text().await().unwrap(), "secure");
  client = Client();
  server.stop();
  auto stopped = timeout(4000, std::move(running)).await();
  ASSERT_TRUE(stopped);
  EXPECT_TRUE(stopped.unwrap());
}

TEST(ClientTest, TemporaryCaPathIsCopiedBeforeHttpsHandshake) {
  quic_test::Certificate cert;
  ASSERT_TRUE(cert.create());
  PathBuf ca      = PathBuf::from_string(String::from_utf8(cert.cert).unwrap());
  auto    builder = Client::builder();
  builder.tls(ca.as_path()).no_proxy("*").timeout(4000).http1_only();
  ca = PathBuf::from_string(String::from_utf8("/tmp/mutated-ca.pem").unwrap());
  runHttpsHandshake(cert, builder);
}

TEST(ClientTest, UnixControlCharacterCaNameCompletesHttps) {
  quic_test::Certificate cert;
  ASSERT_TRUE(cert.create());
  std::string ca_name = std::string(cert.dir) + "/ca-\t\n中";
#ifdef __linux__
  ca_name.push_back(static_cast<char>(0xff));
#endif
  ca_name += ".pem";
  {
    std::ifstream source(cert.cert, std::ios::binary);
    std::ofstream target(ca_name.c_str(), std::ios::binary);
    ASSERT_TRUE(source);
    ASSERT_TRUE(target);
    target << source.rdbuf();
  }
  TemporaryFile cleanup{ca_name};
  PathBuf       ca(ca_name.data(), ca_name.size());
  auto          builder = Client::builder();
  builder.tls(ca).no_proxy("*").timeout(4000).http1_only();
  ca = PathBuf::from_string(String::from_utf8("/tmp/mutated-ca.pem").unwrap());
  runHttpsHandshake(cert, builder);
  ASSERT_TRUE(cleanup.remove());
}
#endif

TEST(ClientTest, NestedAndReenteredLoopsKeepSeparateRequestBudgets) {
  auto                   client = Client::builder().max_requests(1).timeout(3000).build().unwrap();
  EventLoop              outer;
  test::TestResponseSpec spec;
  spec.body = Bytes::from("ok");
  {
    WaitScope    scope(outer);
    test::Server server(spec);
    auto         pending = client.get(server.url());
    {
      EventLoop    inner;
      WaitScope    nested(inner);
      test::Server other(spec);
      auto         result = client.get(other.url()).await();
      ASSERT_TRUE(result.is_ok());
      EXPECT_EQ(result.unwrap().text().await().unwrap(), "ok");
    }
    auto excess = client.get(server.url()).await();
    ASSERT_TRUE(excess.is_err());
    EXPECT_TRUE(excess.unwrap_err().is_io());
    auto result = pending.await();
    ASSERT_TRUE(result.is_ok());
    EXPECT_EQ(result.unwrap().text().await().unwrap(), "ok");
  }
  EXPECT_FALSE(client.is_active());
  WaitScope    again(outer);
  test::Server server(spec);
  EXPECT_EQ(client.get(server.url()).await().unwrap().text().await().unwrap(), "ok");
}

TEST(ClientTest, CopiesShareAdmissionWhileRepeatedBuildsAreIndependent) {
  EventLoop    loop;
  WaitScope    scope(loop);
  test::Server server([](Request) { return Response::ok("done"); });
  auto         builder = Client::builder();
  builder.max_requests(1).timeout(3000);
  auto client  = builder.build().unwrap();
  auto copy    = client;
  auto other   = builder.build().unwrap();
  auto pending = copy.get(server.url());
  auto excess  = client.get(server.url()).await();
  ASSERT_TRUE(excess.is_err());
  EXPECT_TRUE(excess.unwrap_err().is_io());
  EXPECT_EQ(other.get(server.url()).await().unwrap().text().await().unwrap(), "done");
  EXPECT_EQ(pending.await().unwrap().text().await().unwrap(), "done");
  EXPECT_EQ(client.get(server.url()).await().unwrap().text().await().unwrap(), "done");
}

TEST(ClientTest, DroppingLastHandleOnAnotherThreadClosesOnOwner) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      channel = sync::mpsc::channel<Bytes>(1);
  ASSERT_TRUE(channel.first.try_send(Bytes::from("open")).is_ok());
  test::Server server([&](Request) {
    return Response::builder().body(Body::from_channel(std::move(channel.second)));
  });
  auto         client   = Client::builder().timeout(5000).build().unwrap();
  auto         response = client.get(server.url()).await().unwrap();
  std::thread  release([](Client) {}, std::move(client));
  release.join();
  auto body = timeout(2000, response.bytes()).await();
  ASSERT_TRUE(body);
  ASSERT_TRUE(body.unwrap().is_err());
  EXPECT_TRUE(body.unwrap().unwrap_err().is_io());
}

/* ───────────────────────────────────────────────────────────────────
 *  End-to-end send via test::Server
 * ─────────────────────────────────────────────────────────────────── */

TEST(ClientSendTest, GetReturns200WithBody) {
  EventLoop loop;
  WaitScope scope(loop);

  test::TestResponseSpec spec;
  spec.status = StatusCode::Ok;
  spec.headers.push(
    {String::from_utf8("Content-Type").unwrap(), String::from_utf8("text/plain").unwrap()});
  spec.body = Bytes::from("hello");

  test::Server server(spec);

  auto req =
    Request::builder().method(Method::Get).url(test::url_for(server.port())).body().unwrap();

  auto client_r = Client::builder().build();
  ASSERT_TRUE(client_r.is_ok());
  Client client = std::move(client_r).unwrap();

  auto resp_r = client.send(std::move(req)).await();
  ASSERT_TRUE(resp_r.is_ok());
  Response resp = std::move(resp_r).unwrap();

  EXPECT_EQ(resp.status(), StatusCode::Ok);
  EXPECT_EQ(resp.version(), Version::H1);
  auto ct = resp.headers().get(String::from_utf8("content-type").unwrap());
  ASSERT_TRUE(ct.is_some());
  EXPECT_EQ(ct.unwrap(), String::from_utf8("text/plain").unwrap());

  auto body = resp.bytes().await().unwrap();
  EXPECT_EQ(body.to_string().unwrap(), String::from_utf8("hello").unwrap());
}

TEST(ClientSendTest, RequestPolicyOverridesStrictClientAndReportsActualVersion) {
  EventLoop              loop;
  WaitScope              scope(loop);
  test::TestResponseSpec spec;
  spec.body = test::payload_of(128 * 1024, 's');
  test::Server server(spec);
  auto         client = Client::builder().http3_only().build().unwrap();
  auto         strict = client.get(server.url()).await();
  ASSERT_TRUE(strict.is_err());
  EXPECT_TRUE(strict.unwrap_err().is_protocol());

  auto request  = Request::builder().http3_only().http1_only().url(server.url()).body().unwrap();
  auto response = client.send(std::move(request)).await().unwrap();
  EXPECT_EQ(response.version(), Version::H1);
  EXPECT_EQ(response.bytes().await().unwrap().size(), spec.body.size());

  auto preferred = Request::builder().http3().url(server.url()).body().unwrap();
  auto fallback  = client.send(std::move(preferred)).await().unwrap();
  EXPECT_EQ(fallback.version(), Version::H1);
  EXPECT_EQ(fallback.bytes().await().unwrap().size(), spec.body.size());
}

TEST(ClientSendTest, StrictRequestRejectsPlaintextBeforePollingUpload) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      client  = Client::builder().http3().build().unwrap();
  auto      channel = sync::mpsc::channel<Bytes>(1);
  ASSERT_TRUE(channel.first.try_send(Bytes::from("unread")).is_ok());
  int  consumed = 0;
  auto body     = Body::from_channel(std::move(channel.second), [&] { ++consumed; });
  auto request  = Request::builder()
                   .method(Method::Post)
                   .http3_only()
                   .url("http://127.0.0.1/")
                   .body(std::move(body))
                   .unwrap();
  auto response = client.send(std::move(request)).await();
  ASSERT_TRUE(response.is_err());
  EXPECT_TRUE(response.unwrap_err().is_protocol());
  after(0).await();
  EXPECT_EQ(consumed, 0);
  auto rejected = channel.first.try_send(Bytes::from("second"));
  ASSERT_TRUE(rejected.is_err());
  EXPECT_EQ(rejected.unwrap_err().kind, sync::mpsc::TrySendError<Bytes>::Closed);
}

TEST(ClientSendTest, BodylessResponsePreservesNegotiatedVersion) {
  xHttpCtx ctx     = {};
  ctx.status_code  = 204;
  ctx.http_version = xHttpVersion_H3;
  EXPECT_EQ(http::_::make_response(ctx, true).unwrap().version(), Version::H3);
  ctx.http_version = xHttpVersion_Default;
  EXPECT_EQ(http::_::make_response(ctx, true).unwrap().version(), Version::Unknown);
}

TEST(ClientSendTest, BufferedBodyOutlivesClient) {
  EventLoop              loop;
  WaitScope              scope(loop);
  test::TestResponseSpec spec;
  spec.body = Bytes::from("hello");
  test::Server server(spec);
  Body         body;
  {
    auto client   = Client::builder().build().unwrap();
    auto response = client.get(test::url_for(server.port())).await();
    ASSERT_TRUE(response.is_ok());
    body = response.unwrap().into_body();
  }
  auto result = body.text().await();
  ASSERT_TRUE(result.is_ok());
  EXPECT_EQ(result.unwrap(), String::from_utf8("hello").unwrap());
}

TEST(ClientSendTest, CompletedChunkKeepsStreamSemanticsWithoutAQueue) {
  EventLoop   loop;
  WaitScope   scope(loop);
  const auto &owner = xpp::_::LoopState::get(xEventLoopCurrent());
  for (bool truncated : {false, true}) {
    Own<http::_::SendAdapter> adapter(new http::_::SendAdapter(nullptr, owner));
    auto                      response = adapter->response();
    xHttpCtx                  ctx      = {};
    ctx.status_code                    = 200;
    EXPECT_EQ(http::_::on_response_cb(&ctx, adapter.get()), 0);
    EXPECT_EQ(http::_::on_data_cb("abc", 3, adapter.get()), 0);
    EXPECT_FALSE(adapter->producer->input.tx);
    if (truncated) ctx.curl_code = xHttpClientError_Truncated;
    http::_::on_done_cb(&ctx, adapter.release());

    auto body = response.await().unwrap().into_body();
    EXPECT_TRUE(body.is_channel());
    EXPECT_TRUE(body.into_once_bytes().empty());
    EXPECT_EQ(body.remaining_size().unwrap_or(SIZE_MAX), truncated ? SIZE_MAX : 3u);
    char first = 0;
    ASSERT_EQ(body.read(&first, 1).await().unwrap(), 1);
    EXPECT_EQ(first, 'a');
    EXPECT_EQ(body.remaining_size().unwrap_or(SIZE_MAX), truncated ? SIZE_MAX : 2u);
    auto tail = body.bytes().await();
    if (truncated) {
      ASSERT_TRUE(tail.is_err());
      EXPECT_EQ(tail.unwrap_err().kind(), Error::Kind::Io);
    } else {
      ASSERT_TRUE(tail.is_ok());
      EXPECT_EQ(tail.unwrap().to_string().unwrap(), "bc");
    }
  }
}

TEST(ClientSendTest, AnotherExecutorCanReadBetweenHeadersAndTheFirstChunk) {
  EventLoop                 loop;
  WaitScope                 scope(loop);
  const auto               &owner = xpp::_::LoopState::get(xEventLoopCurrent());
  Own<http::_::SendAdapter> adapter(new http::_::SendAdapter(nullptr, owner));
  auto                      response = adapter->response();
  auto                      ready    = xpp::async<void>();
  auto                      runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto                      download = runtime.spawn([&] {
    return response.then([&](Result<Response> reply) {
      auto bytes = reply.unwrap().bytes();
      ready.second.resolve();
      return bytes;
    });
  });
  xHttpCtx                  ctx      = {};
  ctx.status_code                    = 200;
  EXPECT_EQ(http::_::on_response_cb(&ctx, adapter.get()), 0);
  EXPECT_TRUE(timeout(2000, std::move(ready.first)).await());
  EXPECT_EQ(http::_::on_data_cb("abc", 3, adapter.get()), 0);
  EXPECT_EQ(http::_::on_data_cb("def", 3, adapter.get()), 0);
  http::_::on_done_cb(&ctx, adapter.release());
  auto result = timeout(2000, download.join()).await();
  ASSERT_TRUE(result);
  ASSERT_TRUE(result.unwrap().is_ok());
  EXPECT_EQ(result.unwrap().unwrap().to_string().unwrap(), "abcdef");
}

TEST(ClientSendTest, PausedFinalChunkArrivesExactlyOnceAfterCompletion) {
  EventLoop loop;
  WaitScope scope(loop);

  // Model libx finishing a transfer while the final chunk is paused.
  // A one-slot queue makes the callback order deterministic.
  auto  channel = sync::mpsc::channel<Bytes>(1);
  auto *adapter = new http::_::SendAdapter(nullptr, xpp::_::LoopState::get(xEventLoopCurrent()));
  auto &input   = adapter->producer->input;
  input.tx      = std::move(channel.first);
  input.rx      = std::move(channel.second);
  Body body     = input.take_body();
  EXPECT_EQ(http::_::on_data_cb("a", 1, adapter), 0);
  EXPECT_EQ(http::_::on_data_cb("b", 1, adapter), 1);
  EXPECT_EQ(http::_::on_data_cb("b", 1, adapter), 0);
  xHttpCtx ctx = {};
  http::_::on_done_cb(&ctx, adapter);

  auto result = body.text().await();
  ASSERT_TRUE(result.is_ok());
  EXPECT_EQ(result.unwrap(), String::from_utf8("ab").unwrap());
}

TEST(ClientSendTest, PostWithBodyRoundTrips) {
  EventLoop loop;
  WaitScope scope(loop);

  test::TestResponseSpec spec;
  spec.status = StatusCode::Ok;
  spec.body   = Bytes::from("ack");

  test::Server server(spec);

  auto req = Request::builder()
               .method(Method::Post)
               .url(test::url_for(server.port()))
               .header("Content-Type", "text/plain")
               .body("payload")
               .unwrap();

  auto client_r = Client::builder().build();
  ASSERT_TRUE(client_r.is_ok());
  Client client = std::move(client_r).unwrap();

  auto resp_r = client.send(std::move(req)).await();
  ASSERT_TRUE(resp_r.is_ok());
  Response resp = std::move(resp_r).unwrap();
  EXPECT_EQ(resp.status(), StatusCode::Ok);

  auto body = resp.bytes().await().unwrap();
  EXPECT_EQ(body.to_string().unwrap(), String::from_utf8("ack").unwrap());
}

TEST(ClientSendTest, NotFoundReturns400LevelStatus) {
  EventLoop loop;
  WaitScope scope(loop);

  test::TestResponseSpec spec;
  spec.status = StatusCode::NotFound;
  spec.body   = Bytes::from("nope");

  test::Server server(spec);

  auto req =
    Request::builder().method(Method::Get).url(test::url_for(server.port())).body().unwrap();

  auto client_r = Client::builder().build();
  ASSERT_TRUE(client_r.is_ok());
  Client client = std::move(client_r).unwrap();

  auto resp_r = client.send(std::move(req)).await();
  ASSERT_TRUE(resp_r.is_err());
  auto err = resp_r.unwrap_err();
  EXPECT_TRUE(err.is_protocol());
  EXPECT_TRUE(err.is_status_error());
  ASSERT_TRUE(err.status().is_some());
  EXPECT_EQ(err.status().unwrap(), StatusCode::NotFound);
}

TEST(ClientSendTest, ProxyCanKeepStatusHeadersAndErrorBody) {
  EventLoop              loop;
  WaitScope              scope(loop);
  test::TestResponseSpec spec;
  spec.status = StatusCode::NotFound;
  spec.headers.push(
    {String::from_utf8("Content-Type").unwrap(), String::from_utf8("text/plain").unwrap()});
  spec.body = Bytes::from("not available");
  test::Server server(spec);
  auto         client   = Client::builder().error_for_status(false).build().unwrap();
  auto         response = client.get(test::url_for(server.port())).await().unwrap();
  EXPECT_EQ(response.status(), StatusCode::NotFound);
  ASSERT_TRUE(response.header("content-type"));
  EXPECT_EQ(response.header("content-type").unwrap(), "text/plain");
  EXPECT_EQ(response.text().await().unwrap(), "not available");
}

TEST(ClientSendTest, TimeoutTriggersError) {
  EventLoop loop;
  WaitScope scope(loop);

  // Server delays 200ms before responding; client times out at 50ms.
  test::TestResponseSpec spec;
  spec.status   = StatusCode::Ok;
  spec.body     = Bytes::from("slow");
  spec.delay_ms = 200;

  test::Server server(spec);

  auto req =
    Request::builder().method(Method::Get).url(test::url_for(server.port())).body().unwrap();

  auto client_r = Client::builder().timeout(50).build();
  ASSERT_TRUE(client_r.is_ok());
  Client client = std::move(client_r).unwrap();

  auto resp_r = client.send(std::move(req)).await();
  ASSERT_TRUE(resp_r.is_err());
  EXPECT_TRUE(resp_r.unwrap_err().is_timeout());
}

TEST(ClientSendTest, PostBodyIsTransmitted) {
  EventLoop loop;
  WaitScope scope(loop);

  // Echo the request body back — proves the POST payload was actually
  // transmitted (not silently dropped).
  test::TestResponseSpec spec;
  spec.status            = StatusCode::Ok;
  spec.echo_request_body = true;

  test::Server server(spec);

  auto req = Request::builder()
               .method(Method::Post)
               .url(test::url_for(server.port()))
               .body("hello payload")
               .unwrap();

  auto client_r = Client::builder().build();
  ASSERT_TRUE(client_r.is_ok());
  Client client = std::move(client_r).unwrap();

  auto resp_r = client.send(std::move(req)).await();
  ASSERT_TRUE(resp_r.is_ok());
  Response resp = std::move(resp_r).unwrap();
  EXPECT_EQ(resp.status(), StatusCode::Ok);

  auto body = resp.bytes().await().unwrap();
  EXPECT_EQ(body.to_string().unwrap(), String::from_utf8("hello payload").unwrap());
}

TEST(ClientSendTest, LargeBodyRoundTrips) {
  EventLoop loop;
  WaitScope scope(loop);

  // 2MB request + 2MB echoed response. Exercises:
  //  - multi-chunk upload from a byte buffer
  //  - server-side partial reads / partial writes (level-triggered events)
  //  - response channel headroom (128 chunks > 64 would have overflowed)
  test::TestResponseSpec spec;
  spec.status            = StatusCode::Ok;
  spec.echo_request_body = true;

  test::Server server(spec);

  auto payload = test::payload_of(2 * 1024 * 1024, 'x');
  auto req     = Request::builder()
               .method(Method::Post)
               .url(test::url_for(server.port()))
               .body(payload)
               .unwrap();

  auto client_r = Client::builder().build();
  ASSERT_TRUE(client_r.is_ok());
  Client client = std::move(client_r).unwrap();

  auto resp_r = client.send(std::move(req)).await();
  ASSERT_TRUE(resp_r.is_ok()) << "send failed";
  Response resp = std::move(resp_r).unwrap();
  EXPECT_EQ(resp.status(), StatusCode::Ok);

  auto body = resp.bytes().await();
  ASSERT_TRUE(body.is_ok()) << "body read failed";
  EXPECT_EQ(body.unwrap(), payload);
}

TEST(ClientSendTest, RedirectFollowed) {
  EventLoop loop;
  WaitScope scope(loop);

  // /a → 302 Location: /b → 200 with the preset spec. Asserts both the
  // final URL (Response::url) and the final response's headers (fixes:
  // redirect tracking dead code + first-hop-header parsing).
  test::TestResponseSpec spec;
  spec.status      = StatusCode::Ok;
  spec.redirect_to = String::from_utf8("/b").unwrap();
  spec.body        = Bytes::from("redirected!");
  spec.headers.push({String::from_utf8("X-Final-Hop").unwrap(), String::from_utf8("yes").unwrap()});

  test::Server server(spec);

  auto req =
    Request::builder().method(Method::Get).url(test::url_for(server.port(), "/a")).body().unwrap();

  auto client_r = Client::builder().build();
  ASSERT_TRUE(client_r.is_ok());
  Client client = std::move(client_r).unwrap();

  auto resp_r = client.send(std::move(req)).await();
  ASSERT_TRUE(resp_r.is_ok());
  Response resp = std::move(resp_r).unwrap();
  EXPECT_EQ(resp.status(), StatusCode::Ok);

  // Final URL after redirects (was always None — dead code).
  ASSERT_TRUE(resp.url().is_some());
  EXPECT_EQ(resp.url().unwrap(), test::url_for(server.port(), "/b"));

  // Headers from the FINAL response, not the 302's (was first-hop).
  auto x = resp.headers().get(String::from_utf8("x-final-hop").unwrap());
  ASSERT_TRUE(x.is_some());
  EXPECT_EQ(x.unwrap(), String::from_utf8("yes").unwrap());
  // The 302's Location header must not leak into the final response.
  EXPECT_FALSE(resp.headers().contains(String::from_utf8("location").unwrap()));

  auto body = resp.bytes().await().unwrap();
  EXPECT_EQ(body.to_string().unwrap(), String::from_utf8("redirected!").unwrap());
}

TEST(ClientSendTest, RedirectReplaysBinaryPostAndRespectsTheHopLimit) {
  Vec<uint8_t> bytes;
  bytes.resize(128 * 1024 + 3, 0);
  for (size_t i = 0; i < bytes.size(); ++i)
    bytes[i] = static_cast<uint8_t>(i % 251);
  const auto payload = Bytes::from(std::move(bytes));

  for (bool h2 : {false, true}) {
    SCOPED_TRACE(h2);
    EventLoop loop;
    WaitScope scope(loop);
    unsigned  calls = 0;
    auto      hop   = [&](Request request, StatusCode::Value status, const char *location) {
      ++calls;
      EXPECT_EQ(request.method(), Method::Post);
      return request.into_body().bytes().then([&, status, location](Result<Bytes> result) {
        return std::move(result).map([&](Bytes body) {
          EXPECT_EQ(body, payload);
          if (!location) return Response::ok(std::move(body));
          return Response::builder().status(status).header("Location", location).body();
        });
      });
    };
    auto server =
      Server::builder()
        .route(
          "/one",
          [&](Request req) { return hop(std::move(req), StatusCode::TemporaryRedirect, "/two"); })
        .route(
          "/two",
          [&](Request req) { return hop(std::move(req), StatusCode::PermanentRedirect, "/three"); })
        .route("/three", [&](Request req) { return hop(std::move(req), StatusCode::Ok, nullptr); })
        .bind("127.0.0.1", 0)
        .build()
        .unwrap();
    auto running = server.serve();
    auto target  = test::url_for(server.port(), "/one");
    auto builder = Client::builder();
    if (h2)
      builder.http2_prior_knowledge();
    else
      builder.http1_only();
    auto client = builder.max_redirects(2).timeout(5000).build().unwrap();
    // Give the request the only reference to its upload buffer.
    auto response = client.post(target, Bytes::from(payload.data(), payload.size())).await();
    ASSERT_TRUE(response.is_ok());
    EXPECT_EQ(response.unwrap().status(), StatusCode::Ok);
    EXPECT_EQ(response.unwrap().version(), h2 ? Version::H2 : Version::H1);
    EXPECT_EQ(response.unwrap().url().unwrap(), test::url_for(server.port(), "/three"));
    EXPECT_EQ(response.unwrap().bytes().await().unwrap(), payload);
    EXPECT_EQ(calls, 3u);

    calls        = 0;
    auto limited = builder.max_redirects(1).build().unwrap();
    auto failure = limited.post(target, Body::from(payload)).await();
    ASSERT_TRUE(failure.is_err());
    EXPECT_TRUE(failure.unwrap_err().is_redirect());
    EXPECT_EQ(calls, 2u);
    server.stop();
    EXPECT_TRUE(running.await().is_ok());
  }
}

TEST(ClientSendTest, LargeBodyBackpressure) {
  EventLoop loop;
  WaitScope scope(loop);

  // 8MB response (~512 × 16KB chunks) far exceeds the 256-slot channel.
  // Without on_data pause/resume this aborts with a body-buffer-overflow
  // error; with it the transfer flows under backpressure.
  test::TestResponseSpec spec;
  spec.status = StatusCode::Ok;
  spec.body   = test::payload_of(8 * 1024 * 1024, 'y');

  test::Server server(spec);

  auto req =
    Request::builder().method(Method::Get).url(test::url_for(server.port())).body().unwrap();

  auto client_r = Client::builder().build();
  ASSERT_TRUE(client_r.is_ok());
  Client client = std::move(client_r).unwrap();

  auto resp_r = client.send(std::move(req)).await();
  ASSERT_TRUE(resp_r.is_ok()) << "send failed";
  Response resp = std::move(resp_r).unwrap();
  EXPECT_EQ(resp.status(), StatusCode::Ok);

  auto body = resp.bytes().await();
  ASSERT_TRUE(body.is_ok()) << "body read failed";
  EXPECT_EQ(body.unwrap().size(), 8u * 1024u * 1024u);
}

TEST(ClientSendTest, MidBodyDisconnectReportsError) {
  EventLoop loop;
  WaitScope scope(loop);

  // The server declares a 1MB body but sends only 64KB then closes.
  // send() still resolves Ok (headers arrived — reqwest semantics), but
  // reading the body must surface an error instead of a silent truncated
  // EOF.
  test::EvilSpec spec;
  spec.body      = test::payload_of(1024 * 1024, 'z');
  spec.send_only = 64 * 1024;

  test::EvilServer server(spec);

  auto req =
    Request::builder().method(Method::Get).url(test::url_for(server.port())).body().unwrap();

  auto client_r = Client::builder().build();
  ASSERT_TRUE(client_r.is_ok());
  Client client = std::move(client_r).unwrap();

  auto resp_r = client.send(std::move(req)).await();
  ASSERT_TRUE(resp_r.is_ok()) << "send failed"; // headers arrived
  Response resp = std::move(resp_r).unwrap();
  EXPECT_EQ(resp.status(), StatusCode::Ok);

  auto body = resp.bytes().await();
  ASSERT_TRUE(body.is_err()) << "truncated transfer must not look like clean EOF";
  EXPECT_TRUE(body.unwrap_err().is_io());
}

TEST(ClientSendTest, ReadTimeoutTriggersError) {
  EventLoop loop;
  WaitScope scope(loop);

  // Server sends half the body then stalls 2s; client read_timeout 1s
  // (low-speed detection). send() resolves Ok (headers arrived), but the
  // body read must fail with a timeout.
  test::TestResponseSpec spec;
  spec.status            = StatusCode::Ok;
  spec.body              = test::payload_of(1024 * 1024, 'r');
  spec.mid_body_delay_ms = 2000;

  test::Server server(spec);

  auto req =
    Request::builder().method(Method::Get).url(test::url_for(server.port())).body().unwrap();

  auto client_r = Client::builder().read_timeout(1000).build();
  ASSERT_TRUE(client_r.is_ok());
  Client client = std::move(client_r).unwrap();

  auto resp_r = client.send(std::move(req)).await();
  ASSERT_TRUE(resp_r.is_ok()) << "send failed"; // headers arrived
  Response resp = std::move(resp_r).unwrap();

  auto body = resp.bytes().await();
  ASSERT_TRUE(body.is_err()) << "stalled body must time out, not succeed";
  EXPECT_TRUE(body.unwrap_err().is_timeout());
}

TEST(ClientSendTest, ReportsInvalidTextThroughResult) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      client  = Client::builder().build().unwrap();
  auto      bad_url = client.get("http://localhost/\xff").await();
  ASSERT_TRUE(bad_url.is_err());
  EXPECT_EQ(bad_url.unwrap_err().kind(), Error::Kind::InvalidUrl);
  auto bad_header = Client::builder().header("X-Test", "\xff").build();
  ASSERT_TRUE(bad_header.is_err());
  EXPECT_EQ(bad_header.unwrap_err().kind(), Error::Kind::Protocol);

  const char headers[] = "HTTP/1.1 200 OK\r\nX-Test: \xff\r\n\r\n";
  xHttpCtx   ctx       = {};
  ctx.status_code      = 200;
  ctx.headers          = headers;
  ctx.headers_len      = sizeof(headers) - 1;
  auto response        = http::_::make_response(ctx, true);
  ASSERT_TRUE(response.is_err());
  EXPECT_EQ(response.unwrap_err().kind(), Error::Kind::Protocol);
}

TEST(ClientSendTest, MergesDefaultsAndRoundTripsLargeAndRepeatedHeaders) {
  EventLoop    loop;
  WaitScope    scope(loop);
  auto         large = test::payload_of(2048, 'L').to_string().unwrap();
  size_t       calls = 0;
  test::Server server([&](Request request) {
    ++calls;
    const auto &headers = request.headers();
    EXPECT_EQ(headers.get_all("x-override").size(), 1u);
    EXPECT_EQ(headers.get("X-Override").unwrap(), "request");
    EXPECT_EQ(headers.get("x-default").unwrap(), "default");
    EXPECT_EQ(headers.get("X-Large").unwrap(), large);
    EXPECT_EQ(headers.get("x-last").unwrap(), "end");
    return Response::builder()
      .header("Set-Cookie", "a=1")
      .header(String::from_utf8("X-Large").unwrap(), large)
      .header("set-cookie", "b=2")
      .body("done");
  });
  auto         client = Client::builder()
                  .header("x-override", "default")
                  .header("X-Default", "default")
                  .build()
                  .unwrap();
  for (int i = 0; i < 2; ++i) {
    auto req = Request::builder()
                 .url(server.url())
                 .header("X-Override", "request")
                 .header(String::from_utf8("X-Large").unwrap(), large)
                 .header("X-Last", "end")
                 .body()
                 .unwrap();
    auto response = client.send(std::move(req)).await().unwrap();
    EXPECT_EQ(response.headers().get("x-large").unwrap(), large);
    auto cookies = response.headers().get_all("SET-COOKIE");
    ASSERT_EQ(cookies.size(), 2u);
    auto it = cookies.begin();
    EXPECT_EQ(*it, "a=1");
    EXPECT_EQ(*++it, "b=2");
    EXPECT_EQ(response.text().await().unwrap(), "done");
  }
  EXPECT_EQ(calls, 2u);
}

TEST(ClientSendTest, CustomHeaderSent) {
  EventLoop loop;
  WaitScope scope(loop);

  test::TestResponseSpec spec;
  spec.status = StatusCode::Ok;

  test::Server server(spec);

  auto req = Request::builder()
               .method(Method::Get)
               .url(test::url_for(server.port()))
               .header("X-Custom", "value123")
               .body()
               .unwrap();

  auto client_r = Client::builder().build();
  ASSERT_TRUE(client_r.is_ok());
  Client client = std::move(client_r).unwrap();

  auto resp_r = client.send(std::move(req)).await();
  ASSERT_TRUE(resp_r.is_ok());
  EXPECT_EQ(resp_r.unwrap().status(), StatusCode::Ok);
}

} // namespace
} // namespace http
} // namespace xpp
