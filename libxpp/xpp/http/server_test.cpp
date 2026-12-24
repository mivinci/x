/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * server_test.cpp — xpp::http::Server integration tests: sync/async
 * handlers, path-parameter injection, request body streaming, lifecycle.
 */

#include <cstring>
#include <stdexcept>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/http/test/server.h>
#include <xpp/net/tcp.h>

namespace xpp {
namespace http {
namespace {

TEST(ServerTest, AnUnknownMethodCannotSelectAGetRoute) {
  xHttpCtx ctx = {};
  ctx.method   = "PROPFIND";
  ctx.url      = "/";
  auto request = http::_::make_request(&ctx);
  ASSERT_TRUE(request.is_err());
  EXPECT_EQ(request.unwrap_err().kind(), Error::Kind::Protocol);
}

/* ───────────────────────────────────────────────────────────────────
 *  Sync handler + path parameter injection
 * ─────────────────────────────────────────────────────────────────── */

TEST(ServerTest, SyncHandlerWithParam) {
  EventLoop loop;
  WaitScope scope(loop);

  auto server_r =
    Server::builder()
      .route("GET /hello/:name", [](Request req, String name) { return Response::ok(name); })
      .bind("127.0.0.1", 0)
      .build();
  if (server_r.is_err()) {
    auto e = server_r.unwrap_err();
    fprintf(stderr, "[debug] build failed: msg_len=%zu\n", e.message().as_bytes().size());
  }
  ASSERT_TRUE(server_r.is_ok());
  Server server = std::move(server_r).unwrap();

  auto running = server.serve();
  ASSERT_GT(server.port(), 0u);

  auto client = Client::builder().build().unwrap();
  auto r      = client.get(test::url_for(server.port(), "/hello/world")).await();
  ASSERT_TRUE(r.is_ok()) << "GET /hello/world failed";
  auto body = r.unwrap().bytes().await().unwrap();
  EXPECT_EQ(body.to_string().unwrap(), String::from_utf8("world").unwrap());

  server.stop();
  auto sr = running.await();
  EXPECT_TRUE(sr.is_ok());
}

/* ───────────────────────────────────────────────────────────────────
 *  Multiple parameters
 * ─────────────────────────────────────────────────────────────────── */

TEST(ServerTest, MultipleParams) {
  EventLoop loop;
  WaitScope scope(loop);

  auto server = Server::builder()
                  .route("GET /users/:uid/posts/:pid",
                         [](Request req, String uid, String pid) {
                           String joined = uid;
                           joined.push_str(String::from_utf8("/").unwrap());
                           joined.push_str(pid);
                           return Response::ok(joined);
                         })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();

  auto client = Client::builder().build().unwrap();
  auto r      = client.get(test::url_for(server.port(), "/users/42/posts/7")).await();
  ASSERT_TRUE(r.is_ok());
  auto body = r.unwrap().bytes().await().unwrap();
  EXPECT_EQ(body.to_string().unwrap(), String::from_utf8("42/7").unwrap());

  server.stop();
  running.await();
}

/* ───────────────────────────────────────────────────────────────────
 *  Async handler: read request body, then respond
 * ─────────────────────────────────────────────────────────────────── */

TEST(ServerTest, AsyncHandlerEchoBody) {
  EventLoop loop;
  WaitScope scope(loop);

  auto server = Server::builder()
                  .route("POST /echo",
                         [](Request req) -> Promise<http::Result<Response>> {
                           // Await the request body via the promise chain.
                           return req.into_body().bytes().then(
                             [](http::Result<Bytes> b) -> http::Result<Response> {
                               if (b.is_err())
                                 return http::Result<Response>(xpp::err, b.unwrap_err());
                               return http::Result<Response>(xpp::ok, Response::ok(b.unwrap()));
                             });
                         })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();

  auto client = Client::builder().build().unwrap();
  auto r      = client.post(test::url_for(server.port(), "/echo"), "payload-123").await();
  ASSERT_TRUE(r.is_ok());
  auto body = r.unwrap().bytes().await().unwrap();
  EXPECT_EQ(body.to_string().unwrap(), String::from_utf8("payload-123").unwrap());

  server.stop();
  running.await();
}

/* ───────────────────────────────────────────────────────────────────
 *  Request metadata (method + headers)
 * ─────────────────────────────────────────────────────────────────── */

TEST(ServerTest, RequestMetadata) {
  EventLoop loop;
  WaitScope scope(loop);

  auto server = Server::builder()
                  .route("PUT /meta",
                         [](Request req) {
                           auto ct = req.headers().get(String::from_utf8("content-type").unwrap());
                           String resp = String::from_utf8("method=").unwrap();
                           resp.push_str(to_string(req.method()));
                           if (ct.is_some()) {
                             resp.push_str(String::from_utf8(" ct=").unwrap());
                             resp.push_str(ct.unwrap());
                           }
                           return Response::ok(resp);
                         })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();

  auto client = Client::builder().build().unwrap();
  auto r      = client.put(test::url_for(server.port(), "/meta"), Bytes::from("x")).await();
  ASSERT_TRUE(r.is_ok());
  auto body = r.unwrap().bytes().await().unwrap();
  EXPECT_EQ(body.to_string().unwrap(), String::from_utf8("method=PUT").unwrap());

  server.stop();
  running.await();
}

TEST(ServerTest, RequestHeadersOverrideClientDefaults) {
  EventLoop loop;
  WaitScope scope(loop);

  auto server =
    Server::builder()
      .route(
        "GET /",
        [](Request req) {
          auto &headers = req.headers();
          EXPECT_EQ(headers.get_all("X-Mode").size(), 1u);
          EXPECT_EQ(headers.get("X-Mode").unwrap_or(String()), String::from_utf8("b").unwrap());
          EXPECT_EQ(headers.get("X-Name").unwrap_or(String()), String::from_utf8("demo").unwrap());
          EXPECT_TRUE(headers.contains("X-Extra"));
          return Response::ok("ok");
        })
      .bind("127.0.0.1", 0)
      .build()
      .unwrap();
  auto running = server.serve();
  auto client  = Client::builder().header("X-Name", "demo").header("X-Mode", "a").build().unwrap();
  auto request = Request::builder()
                   .url(test::url_for(server.port()))
                   .header("x-mode", "b")
                   .header("X-Extra", "c")
                   .body()
                   .unwrap();
  EXPECT_TRUE(client.send(std::move(request)).await().is_ok());
  server.stop();
  running.await();
}

/* ───────────────────────────────────────────────────────────────────
 *  Errors: handler Err → 500; unmatched route → 404
 * ─────────────────────────────────────────────────────────────────── */

TEST(ServerTest, HandlerErrorIs500) {
  EventLoop loop;
  WaitScope scope(loop);

  auto server = Server::builder()
                  .route("GET /boom",
                         [](Request req) -> http::Result<Response> {
                           return http::Result<Response>(
                             xpp::err, Error(Error::Kind::Io, String::from_utf8("boom").unwrap()));
                         })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();

  auto client = Client::builder().build().unwrap();
  auto r      = client.get(test::url_for(server.port(), "/boom")).await();
  ASSERT_TRUE(r.is_err());
  EXPECT_TRUE(r.unwrap_err().is_status_error());
  // Status 500 surfaced via the error.
  EXPECT_EQ(r.unwrap_err().status().unwrap(), static_cast<StatusCode::Value>(500));

  server.stop();
  running.await();
}

TEST(ServerTest, HandlerExceptionsReturn500AndTheNextRequestSucceeds) {
  EventLoop loop;
  WaitScope scope(loop);
  using Reply = http::Result<Response>;

  bool   fail_layer = true;
  Router router;
  router.layer([&](Router::HandlerFn next) -> Router::HandlerFn {
    if (fail_layer) throw std::runtime_error("layer construction");
    return next;
  });
  router.route("/sync", [](Request) -> Response { throw std::runtime_error("handler"); });
  router.route("/then", [](Request) {
    return after(1).then([]() -> Reply { throw std::runtime_error("continuation"); });
  });
#if XPP_HAS_COROUTINES
  router.route("/coro", [](Request) -> Promise<Reply> {
    co_await after(1);
    throw std::runtime_error("coroutine");
  });
#endif
  router.route("/ok", [](Request) { return Response::ok("ready"); });

  auto server  = Server::builder().router(std::move(router)).bind("127.0.0.1", 0).build().unwrap();
  auto running = server.serve();
  auto client  = Client::builder().timeout(2000).build().unwrap();
  auto expect_failure = [&](const char *path) {
    SCOPED_TRACE(path);
    auto r = client.get(test::url_for(server.port(), path)).await();
    ASSERT_TRUE(r.is_err());
    ASSERT_TRUE(r.unwrap_err().is_status_error());
    EXPECT_EQ(r.unwrap_err().status().unwrap(), StatusCode::InternalServerError);
  };
  expect_failure("/ok");
  fail_layer = false;
  expect_failure("/sync");
  expect_failure("/then");
#if XPP_HAS_COROUTINES
  expect_failure("/coro");
#endif
  auto reply = client.get(test::url_for(server.port(), "/ok")).await().unwrap();
  EXPECT_EQ(reply.text().await().unwrap(), "ready");
  server.stop();
  EXPECT_TRUE(running.await().is_ok());
}

TEST(ServerTest, UnmatchedRouteIs404) {
  EventLoop loop;
  WaitScope scope(loop);

  auto server = Server::builder()
                  .route("GET /known", [](Request req) { return Response::ok("yes"); })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();

  auto client = Client::builder().build().unwrap();
  auto r      = client.get(test::url_for(server.port(), "/nope")).await();
  ASSERT_TRUE(r.is_err());
  EXPECT_EQ(r.unwrap_err().status().unwrap(), static_cast<StatusCode::Value>(404));

  server.stop();
  running.await();
}

/* ───────────────────────────────────────────────────────────────────
 *  serve() resolves Err on listen failure (port in use)
 * ─────────────────────────────────────────────────────────────────── */

TEST(ServerTest, ListenFailureIsErr) {
  EventLoop loop;
  WaitScope scope(loop);

  // Occupy a port with one server, then try to bind the same port again.
  auto s1 = Server::builder().bind("127.0.0.1", 0).build().unwrap();
  auto r1 = s1.serve();
  ASSERT_GT(s1.port(), 0u);

  auto s2 = Server::builder().bind("127.0.0.1", s1.port()).build().unwrap();
  auto r2 = s2.serve();
  EXPECT_TRUE(r2.await().is_err());

  s1.stop();
  r1.await();
}

TEST(ServerTest, ListenerStaysOnItsLoopAndClientUsesTheCurrentLoop) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      server = Server::builder().bind("127.0.0.1", 0).build().unwrap();
  auto      client = Client::builder().timeout(3000).build().unwrap();
  {
    EventLoop other;
    WaitScope inner(other);
    EXPECT_TRUE(server.serve().await().is_err());
    EXPECT_EQ(server.port(), 0u);
  }
  auto running = server.serve();
  ASSERT_GT(server.port(), 0u);
  EXPECT_TRUE(server.serve().await().is_err());
  {
    EventLoop other;
    WaitScope inner(other);
    auto      local = Server::builder()
                   .bind("127.0.0.1", 0)
                   .route("GET /", [](Request) { return Response::ok("inner"); })
                   .build()
                   .unwrap();
    auto serving = local.serve();
    auto result  = client.get(test::url_for(local.port())).await();
    ASSERT_TRUE(result.is_ok());
    EXPECT_EQ(result.unwrap().text().await().unwrap(), "inner");
    local.stop();
    EXPECT_TRUE(serving.await().is_ok());
  }
  auto outer = client.get(test::url_for(server.port())).await();
  ASSERT_TRUE(outer.is_err());
  EXPECT_EQ(outer.unwrap_err().status().unwrap(), StatusCode::NotFound);
  server.stop();
  EXPECT_TRUE(running.await().is_ok());
}

TEST(ServerTest, MoveAssignmentReleasesTheOldListener) {
  EventLoop loop;
  WaitScope scope(loop);

  auto server  = Server::builder().bind("127.0.0.1", 0).build().unwrap();
  auto running = server.serve();
  auto port    = server.port();
  ASSERT_GT(port, 0u);
  server       = Server::builder().bind("127.0.0.1", port).build().unwrap();
  auto stopped = running.then([](http::Result<void> r) { return r.is_ok(); });
  EXPECT_TRUE(xpp::race(std::move(stopped), after(2000).then([] { return false; })).await());
  auto second = server.serve();
  server.stop();
  EXPECT_TRUE(second.await().is_ok());
}

/* ───────────────────────────────────────────────────────────────────
 *  Concurrent requests on the same route (per-request body isolation)
 * ─────────────────────────────────────────────────────────────────── */

TEST(ServerTest, ConcurrentBodiesStaySeparate) {
  EventLoop loop;
  WaitScope scope(loop);

  auto server = Server::builder()
                  .route("POST /echo",
                         [](Request req) -> Promise<http::Result<Response>> {
                           return req.into_body().bytes().then(
                             [](http::Result<Bytes> b) -> http::Result<Response> {
                               return http::Result<Response>(xpp::ok, Response::ok(b.unwrap()));
                             });
                         })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();

  auto client = Client::builder().build().unwrap();
  // Fire two requests concurrently (same route) and verify each echoes its own body.
  auto first  = client.post(test::url_for(server.port(), "/echo"), "alpha");
  auto second = client.post(test::url_for(server.port(), "/echo"), "beta");
  auto p1     = first.await();
  auto p2     = second.await();
  ASSERT_TRUE(p1.is_ok());
  ASSERT_TRUE(p2.is_ok());
  EXPECT_EQ(p1.unwrap().bytes().await().unwrap().to_string().unwrap(),
            String::from_utf8("alpha").unwrap());
  EXPECT_EQ(p2.unwrap().bytes().await().unwrap().to_string().unwrap(),
            String::from_utf8("beta").unwrap());

  server.stop();
  running.await();
}

TEST(ServerTest, InterruptedUploadFinishesTheBodyWithAnError) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      started = xpp::async<void>();
  auto      failed  = xpp::async<bool>();
  auto      server  = Server::builder()
                  .route("POST /",
                         [&](Request req) {
                           started.second.resolve();
                           return req.into_body().bytes().then([&](http::Result<Bytes> body) {
                             failed.second.resolve(body.is_err());
                             return http::Result<Response>(ok, Response::ok("done"));
                           });
                         })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();
  {
    auto        address = net::SocketAddrV4::from(net::Ipv4Addr::localhost(), server.port());
    auto        stream  = net::TcpStream::connect(net::SocketAddr::from(address)).await().unwrap();
    const char  request[] = "POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nab";
    ASSERT_EQ(stream.write(request, sizeof(request) - 1).await().unwrap(), sizeof(request) - 1);
    started.first.await();
  }
  auto error = timeout(2000, std::move(failed.first)).await();
  ASSERT_TRUE(error);
  EXPECT_TRUE(error.unwrap());
  server.stop();
  running.await();
}

/* ───────────────────────────────────────────────────────────────────
 *  Server destroyed while a handler is still running — the handler
 *  completes on the loop afterwards; write_response must be dropped
 *  (ctx freed) instead of crashing.
 * ─────────────────────────────────────────────────────────────────── */

TEST(ServerTest, DestroyWithInflightHandlerDoesNotCrash) {
  EventLoop loop;
  WaitScope scope(loop);

  auto started  = xpp::async<void>();
  auto release  = xpp::async<void>();
  auto finished = xpp::async<void>();
  {
    auto server = Server::builder()
                    .route("GET /slow",
                           [&](Request) -> Promise<http::Result<Response>> {
                             started.second.resolve();
                             return release.first.then([&finished]() -> http::Result<Response> {
                               finished.second.resolve();
                               return http::Result<Response>(xpp::ok, Response::ok("late"));
                             });
                           })
                    .bind("127.0.0.1", 0)
                    .build()
                    .unwrap();
    auto running = server.serve();

    auto client = Client::builder().build().unwrap();
    auto p      = client.get(test::url_for(server.port(), "/slow"));
    // A fixed number of loop steps can run past the handler and then
    // wait for the HTTP idle timeout. Hold it pending across destruction.
    started.first.await();
    ASSERT_TRUE(finished.second.is_pending());
  }
  release.second.resolve();
  finished.first.await();
}

/* ───────────────────────────────────────────────────────────────────
 *  Stream a channel response across multiple asynchronous sends.
 * ─────────────────────────────────────────────────────────────────── */

TEST(ServerTest, StreamingResponseBody) {
  EventLoop loop;
  WaitScope scope(loop);

  auto server = Server::builder()
                  .route("GET /stream",
                         [](Request req) -> http::Result<Response> {
                           auto channel = sync::mpsc::channel<Bytes>(4);
                           auto tx      = std::move(channel.first);
                           // Producer: push chunks (waker-driven), then close.
                           xpp::spawn_local([tx]() mutable -> Promise<void> {
                             return tx.send(Bytes::copy("chunk1", 6))
                               .then([tx]() mutable { return tx.send(Bytes::copy("-chunk2", 7)); })
                               .then([tx]() mutable { tx.close(); });
                           }).detach();
                           Body b = Body::from_channel(std::move(channel.second));
                           return http::Result<Response>(xpp::ok, Response::ok(std::move(b)));
                         })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();

  auto client = Client::builder().build().unwrap();
  auto r      = client.get(test::url_for(server.port(), "/stream")).await();
  ASSERT_TRUE(r.is_ok()) << "GET /stream failed";
  auto resp = std::move(r).unwrap();
  EXPECT_EQ(200, resp.status_code());
  auto body = resp.bytes().await().unwrap();
  EXPECT_EQ(body.to_string().unwrap(), String::from_utf8("chunk1-chunk2").unwrap());

  server.stop();
  running.await();
}

TEST(ServerTest, EmptyResponseChannelSendsHeadersAndEof) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      server = Server::builder()
                  .route("/",
                         [](Request) {
                           auto parts = sync::mpsc::channel<Bytes>(1);
                           return Response::ok(Body::from_channel(std::move(parts.second)));
                         })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();
  auto client  = Client::builder().timeout(2000).build().unwrap();
  auto r       = client.get(test::url_for(server.port())).await();
  ASSERT_TRUE(r.is_ok());
  EXPECT_EQ(r.unwrap().status(), StatusCode::Ok);
  EXPECT_TRUE(r.unwrap().bytes().await().unwrap().empty());
  server.stop();
  running.await();
}

TEST(ServerTest, ClosingServerReleasesAParkedResponseReader) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      channel = sync::mpsc::channel<Bytes>(1);
  ASSERT_TRUE(channel.first.try_send(Bytes::from("start")).is_ok());
  auto client = Client::builder().timeout(2000).build().unwrap();
  {
    auto server =
      Server::builder()
        .route("/",
               [&](Request) { return Response::ok(Body::from_channel(std::move(channel.second))); })
        .bind("127.0.0.1", 0)
        .build()
        .unwrap();
    auto running = server.serve();
    auto result  = client.get(test::url_for(server.port())).await();
    ASSERT_TRUE(result.is_ok());
    server.stop();
    running.await();
  }
  // Run the writer's close notification before checking the producer.
  xpp::spawn_local([] {}).join().await();
  auto r = channel.first.try_send(Bytes::from("late"));
  ASSERT_TRUE(r.is_err());
  EXPECT_EQ(r.unwrap_err().kind, sync::mpsc::TrySendError<Bytes>::Closed);
}

/* ───────────────────────────────────────────────────────────────────
 *  Streaming response: multiple chunks crossing the 4096 read buffer
 *  boundary. The writer must preserve every byte across poll turns.
 * ─────────────────────────────────────────────────────────────────── */

TEST(ServerTest, StreamingResponseBodyLarge) {
  EventLoop loop;
  WaitScope scope(loop);

  auto        big    = test::payload_of(3000, 'A'); // two chunks = 6000 > 4096 (2 read() hops)
  auto        server = Server::builder()
                  .route("GET /big",
                         [big](Request req) -> http::Result<Response> {
                           auto channel = sync::mpsc::channel<Bytes>(4);
                           auto tx      = std::move(channel.first);
                           xpp::spawn_local([tx, big]() mutable -> Promise<void> {
                             return tx.send(big)
                               .then([tx, big]() mutable { return tx.send(big); })
                               .then([tx]() mutable { tx.close(); });
                           }).detach();
                           Body b = Body::from_channel(std::move(channel.second));
                           return http::Result<Response>(xpp::ok, Response::ok(std::move(b)));
                         })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();

  auto client = Client::builder().build().unwrap();
  auto r      = client.get(test::url_for(server.port(), "/big")).await();
  ASSERT_TRUE(r.is_ok()) << "GET /big failed";
  auto resp = std::move(r).unwrap();
  EXPECT_EQ(200, resp.status_code());
  auto body = resp.bytes().await().unwrap();
  ASSERT_EQ(body.size(), 2 * big.size());
  EXPECT_EQ(std::memcmp(body.data(), big.data(), big.size()), 0);
  EXPECT_EQ(std::memcmp(body.data() + big.size(), big.data(), big.size()), 0);

  server.stop();
  running.await();
}

#if XPP_HAS_COROUTINES

/* ───────────────────────────────────────────────────────────────────
 *  C++20 coroutine style: the producer pushes chunks with co_await;
 *  the handler returns a channel-body Response which the server
 *  streams out.
 *
 *  Two safe ways to spawn a coroutine producer from a handler:
 *  - pass a lambda directly to spawn_local(): the lazy node owns the
 *    closure to the heap for the chain's lifetime (first test);
 *  - use a named coroutine function: its arguments are copied into
 *    the coroutine frame (second test).
 *  A coroutine lambda stores a pointer to its closure. Keeping the
 *  callable in the task prevents a dangling pointer when the handler
 *  returns (see issues/coro-nested-spawn-capture-lambda-crash.md).
 * ─────────────────────────────────────────────────────────────────── */

static Promise<void> co_stream_producer(sync::mpsc::Sender<Bytes> tx, const char *a,
                                        const char *b) {
  co_await tx.send(Bytes::copy(a, strlen(a)));
  co_await tx.send(Bytes::copy(b, strlen(b)));
  tx.close();
  co_return;
}

TEST(ServerTest, CoroutineStreamingProducer) {
  EventLoop loop;
  WaitScope scope(loop);

  auto server = Server::builder()
                  .route("GET /stream",
                         [](Request req) -> http::Result<Response> {
                           auto [tx, rx] = sync::mpsc::channel<Bytes>(4);
                           // Coroutine producer lambda passed directly to
                           // spawn_local(): closure (tx by value) is moved into
                           // the lazy node on the heap — safe even though
                           // this handler's stack frame dies right after.
                           xpp::spawn_local([tx = std::move(tx)]() mutable -> Promise<void> {
                             co_await tx.send(Bytes::copy("alpha", strlen("alpha")));
                             co_await tx.send(Bytes::copy("-beta", strlen("-beta")));
                             tx.close();
                             co_return;
                           }).detach();
                           Body b = Body::from_channel(std::move(rx));
                           return http::Result<Response>(xpp::ok, Response::ok(std::move(b)));
                         })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();

  auto client = Client::builder().build().unwrap();
  auto r      = client.get(test::url_for(server.port(), "/stream")).await();
  ASSERT_TRUE(r.is_ok()) << "GET /stream failed";
  auto resp = std::move(r).unwrap();
  EXPECT_EQ(200, resp.status_code());
  auto body = resp.bytes().await().unwrap();
  EXPECT_EQ(body.to_string().unwrap(), String::from_utf8("alpha-beta").unwrap());

  server.stop();
  running.await();
}

/* ───────────────────────────────────────────────────────────────────
 *  Coroutine handler: co_await some async work, then return a
 *  channel-body response — the server streams it while a coroutine
 *  producer feeds the channel.
 * ─────────────────────────────────────────────────────────────────── */

TEST(ServerTest, CoroutineHandlerStreamingResponse) {
  EventLoop loop;
  WaitScope scope(loop);

  auto server = Server::builder()
                  .route("GET /async-stream",
                         [](Request req) -> Promise<http::Result<Response>> {
                           // Simulate async processing before responding.
                           co_await xpp::after(10);
                           auto [tx, rx] = sync::mpsc::channel<Bytes>(4);
                           xpp::spawn_local(co_stream_producer, tx, "one", "-two").detach();
                           Body b = Body::from_channel(std::move(rx));
                           co_return http::Result<Response>(xpp::ok, Response::ok(std::move(b)));
                         })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();

  auto client = Client::builder().build().unwrap();
  auto r      = client.get(test::url_for(server.port(), "/async-stream")).await();
  ASSERT_TRUE(r.is_ok()) << "GET /async-stream failed";
  auto resp = std::move(r).unwrap();
  EXPECT_EQ(200, resp.status_code());
  auto body = resp.bytes().await().unwrap();
  EXPECT_EQ(body.to_string().unwrap(), String::from_utf8("one-two").unwrap());

  server.stop();
  running.await();
}

#endif // XPP_HAS_COROUTINES

/* ───────────────────────────────────────────────────────────────────
 *  Router integration (real HTTP round-trips): pre-composed Router,
 *  builder layer sugar, and 405 over the wire.
 * ─────────────────────────────────────────────────────────────────── */

TEST(ServerTest, PrecomposedRouterViaBuilder) {
  EventLoop loop;
  WaitScope scope(loop);

  // Compose the router as a standalone value, then hand it over.
  Router r;
  r.route("GET /users/:id",
          [](Request, String id) {
            auto user = String::from_utf8("user-").unwrap();
            user.push_str(id);
            return Response::ok(std::move(user));
          })
    .route("/health", [](Request) { return Response::ok("fine"); });

  auto server  = Server::builder().router(std::move(r)).bind("127.0.0.1", 0).build().unwrap();
  auto running = server.serve();

  auto client = Client::builder().build().unwrap();

  auto h = client.get(test::url_for(server.port(), "/health")).await();
  ASSERT_TRUE(h.is_ok());
  EXPECT_EQ(h.unwrap().bytes().await().unwrap().to_string().unwrap(), "fine");

  auto u = client.get(test::url_for(server.port(), "/users/7")).await();
  ASSERT_TRUE(u.is_ok());
  EXPECT_EQ(u.unwrap().bytes().await().unwrap().to_string().unwrap(), "user-7");

  server.stop();
  running.await();
}

TEST(ServerTest, BuilderLayerSugarOverHttp) {
  EventLoop loop;
  WaitScope scope(loop);

  // Layer via the builder: appends to the response body (outermost
  // because it is registered before any implicit route handling).
  auto server =
    Server::builder()
      .layer([](Router::HandlerFn next) -> Router::HandlerFn {
        return [next](Request req) -> Promise<xpp::http::Result<Response>> {
          return next(std::move(req))
            .then([](xpp::http::Result<Response> r) -> Promise<xpp::http::Result<Response>> {
              Response    resp = std::move(r).unwrap();
              Bytes       b    = resp.into_body().into_once_bytes();
              auto        text = b.to_string().unwrap();
              text.push_str("-mw");
              return xpp::resolve(
                xpp::http::Result<Response>(xpp::ok, Response::ok(std::move(text))));
            });
        };
      })
      .route("GET /plain", [](Request) { return Response::ok("plain"); })
      .bind("127.0.0.1", 0)
      .build()
      .unwrap();
  auto running = server.serve();

  auto client = Client::builder().build().unwrap();
  auto resp   = client.get(test::url_for(server.port(), "/plain")).await();
  ASSERT_TRUE(resp.is_ok());
  EXPECT_EQ(resp.unwrap().bytes().await().unwrap().to_string().unwrap(), "plain-mw");

  server.stop();
  running.await();
}

TEST(ServerTest, MethodMismatchAnswers405OverHttp) {
  EventLoop loop;
  WaitScope scope(loop);

  auto server = Server::builder()
                  .route("GET /only-get", [](Request) { return Response::ok("g"); })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();

  auto client  = Client::builder().build().unwrap();
  auto blocked = client.post(test::url_for(server.port(), "/only-get"), "").await();
  // 405 surfaces as a Protocol error carrying the status (4xx/5xx rule).
  ASSERT_TRUE(blocked.is_err());
  auto st = blocked.unwrap_err().status();
  ASSERT_TRUE(st.is_some());
  EXPECT_EQ(static_cast<uint16_t>(st.unwrap()), 405);

  server.stop();
  running.await();
}

} // namespace
} // namespace http
} // namespace xpp
