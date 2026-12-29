/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <sys/socket.h>

#include <cstring>
#include <stdexcept>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/http/test/server.h>
#include <xpp/net/tcp.h>
#include <xpp/runtime.h>

namespace xpp {
namespace {
using http::Body;
using http::Client;
using http::Request;
using http::Response;
using http::Router;
using http::test::payload_of;
using http::test::url_for;
using net::TcpListener;
using net::TcpStream;

net::SocketAddr loopback(uint16_t port) {
  return net::SocketAddr::from(net::SocketAddrV4::from(net::Ipv4Addr::localhost(), port));
}

void append_bytes(Vec<uint8_t> &dst, const uint8_t *data, size_t len) {
  dst.reserve(len);
  for (size_t i = 0; i < len; ++i)
    dst.push(data[i]);
}

template <size_t N> Option<size_t> find_bytes(Span<const uint8_t> bytes, const char (&needle)[N]) {
  constexpr size_t len = N - 1;
  if (bytes.size() < len) return none;
  for (size_t i = 0; i <= bytes.size() - len; ++i) {
    if (std::memcmp(bytes.data() + i, needle, len) == 0) return some(i);
  }
  return none;
}

TEST(ServeTest, InvalidTextHeaderRejectsTheRequestBeforeDispatch) {
  EventLoop  loop;
  WaitScope  scope(loop);
  auto       listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto       addr     = listener.local_addr().unwrap();
  auto       stop     = xpp::async<void>();
  size_t     calls    = 0;
  auto       app      = Router().route("/", [&](Request) {
    ++calls;
    return Response::ok("ok");
  });
  auto       done     = spawn_local([&] {
                return http::serve(std::move(listener), std::move(app), std::move(stop.first));
              }).join();
  auto       client = TcpStream::connect(addr).await().unwrap();
  const char raw[]  = "POST / HTTP/1.1\r\nHost: localhost\r\nX-Text: \xff\r\n"
                      "Content-Length: 3\r\nConnection: close\r\n\r\nabc";
  ASSERT_TRUE(io::write_all(client, raw, sizeof(raw) - 1).await().is_ok());
  const auto bytes    = xpp::timeout(2000, io::read_all(client)).await().unwrap().unwrap();
  const char status[] = "HTTP/1.1 400 ";
  ASSERT_GE(bytes.size(), sizeof(status) - 1);
  EXPECT_EQ(std::memcmp(bytes.data(), status, sizeof(status) - 1), 0);
  EXPECT_EQ(calls, 0u);
  auto http     = Client::builder().build().unwrap();
  auto response = http.get(url_for(addr.port())).await().unwrap();
  EXPECT_EQ(response.text().await().unwrap(), "ok");
  EXPECT_EQ(calls, 1u);
  stop.second.resolve();
  EXPECT_TRUE(done.await().is_ok());
}

TEST(ServeTest, FirstPollAcceptsQueuedClientsOnTheOriginalPort) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto      addr     = listener.local_addr().unwrap();
  auto      stop     = xpp::async<void>();
  int       calls    = 0;
  auto      users    = Router().route("GET /users/:id",
                                      [](Request, String id) { return Response::ok(std::move(id)); });
  auto      app      = Router().nest("/api", std::move(users)).layer([&](Router::HandlerFn next) {
    return [&, next](Request req) {
      ++calls;
      return next(std::move(req));
    };
  });
  auto      running  = http::serve(std::move(listener), std::move(app), std::move(stop.first));
  EXPECT_FALSE(listener.is_open());
  auto first   = TcpStream::connect(addr).await().unwrap();
  auto second  = TcpStream::connect(addr).await().unwrap();
  auto request = [](TcpStream &client, const char *id) {
    auto text = String::from_utf8("GET /api/users/").unwrap();
    text.push_str(id);
    text.push_str(" HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    ASSERT_EQ(client.write(text.as_bytes().data(), text.len()).await().unwrap(), text.len());
  };
  request(first, "a");
  request(second, "b");
  loop.run(RunMode::NoWait);
  EXPECT_EQ(calls, 0);

  auto done = xpp::spawn_local([](Promise<http::Result<void>> service) { return service; },
                               std::move(running))
                .join();
  auto a    = io::read_all(first).await().unwrap();
  auto b    = io::read_all(second).await().unwrap();
  EXPECT_TRUE(find_bytes(a.as_span(), "\r\n\r\na"));
  EXPECT_TRUE(find_bytes(b.as_span(), "\r\n\r\nb"));
  EXPECT_EQ(calls, 2);
  stop.second.resolve();
  EXPECT_TRUE(done.await().is_ok());
  EXPECT_TRUE(TcpListener::bind(addr).await().is_ok());
}

TEST(ServeTest, EarlyReplyDiscardsUnreadUploadAndKeepsTheNextRequest) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto      addr     = listener.local_addr().unwrap();
  auto      stop     = xpp::async<void>();
  auto      app      = Router().route("GET /", [](Request) { return Response::ok("next"); });
  auto       done      = xpp::spawn_local([&] {
                return http::serve(std::move(listener), std::move(app), std::move(stop.first));
              }).join();
  auto client = TcpStream::connect(addr).await().unwrap();
  const char headers[] = "POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\n";
  ASSERT_EQ(client.write(headers, sizeof(headers) - 1).await().unwrap(), sizeof(headers) - 1);
  Vec<uint8_t> first;
  while (!find_bytes(first.as_span(), "\r\n\r\n")) {
    char buf[256];
    auto n = client.read(buf, sizeof(buf)).await().unwrap();
    ASSERT_GT(n, 0);
    append_bytes(first, reinterpret_cast<const uint8_t *>(buf), static_cast<size_t>(n));
  }
  auto status = find_bytes(first.as_span(), "HTTP/1.1 405 ");
  ASSERT_TRUE(status);
  EXPECT_EQ(status.unwrap(), 0u);
  const char tail[] = "bodyGET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
  ASSERT_EQ(client.write(tail, sizeof(tail) - 1).await().unwrap(), sizeof(tail) - 1);
  auto        bytes = io::read_all(client).await().unwrap();
  auto        ok    = find_bytes(bytes.as_span(), "HTTP/1.1 200 ");
  ASSERT_TRUE(ok);
  EXPECT_EQ(ok.unwrap(), 0u);
  EXPECT_TRUE(find_bytes(bytes.as_span(), "\r\n\r\nnext"));
  stop.second.resolve();
  EXPECT_TRUE(done.await().is_ok());
}

TEST(ServeTest, EmptyAndShortRequestsRetainChannelSemantics) {
  for (bool h2 : {false, true}) {
    SCOPED_TRACE(h2);
    EventLoop loop;
    WaitScope scope(loop);
    Body      reader;
    char      prefix = 0;
    auto      server =
      http::Server::builder()
        .route("GET /",
               [&](Request req) {
                 EXPECT_TRUE(req.has_body());
                 reader = req.into_body();
                 EXPECT_TRUE(reader.is_channel());
                 EXPECT_TRUE(reader.into_once_bytes().empty());
                 return reader.read(&prefix, 1)
                   .then([&](io::Result<size_t> count) {
                     auto n = count.unwrap();
                     EXPECT_TRUE(n == 0 || (n == 1 && prefix == 'a'));
                     EXPECT_TRUE(reader.is_channel());
                     return reader.bytes();
                   })
                   .then([&](http::Result<Bytes> rest) {
                     EXPECT_TRUE(reader.is_empty());
                     return std::move(rest).map([](Bytes b) { return Response::ok(std::move(b)); });
                   });
               })
        .bind("127.0.0.1", 0)
        .build()
        .unwrap();
    auto running = server.serve();
    auto builder = Client::builder();
    if (h2)
      builder.http2_prior_knowledge();
    else
      builder.http1_only();
    auto client = builder.timeout(3000).build().unwrap();
    auto target = url_for(server.port());
    auto empty  = client.get(target).await().unwrap();
    EXPECT_TRUE(empty.bytes().await().unwrap().empty());
    auto with_body =
      Request::builder().method(http::Method::Get).url(target).body("abcdef").unwrap();
    auto response = client.send(std::move(with_body)).await().unwrap();
    EXPECT_EQ(response.text().await().unwrap(), "bcdef");
    auto pipe = sync::mpsc::channel<Bytes>(1);
    pipe.first.try_send(Bytes::from("abc")).unwrap();
    pipe.first.close();
    auto streamed = Request::builder()
                      .method(http::Method::Get)
                      .url(target)
                      .body(Body::from_channel(std::move(pipe.second)))
                      .unwrap();
    response = client.send(std::move(streamed)).await().unwrap();
    EXPECT_EQ(response.text().await().unwrap(), "bc");
    server.stop();
    EXPECT_TRUE(running.await().is_ok());
  }
}

TEST(ServeTest, FullUploadQueueResumesAndDrainsDuringShutdown) {
  EventLoop  loop;
  WaitScope  scope(loop);
  auto       listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto       addr     = listener.local_addr().unwrap();
  auto       stop     = xpp::async<void>();
  auto       started  = xpp::async<void>();
  auto       pending  = xpp::async<http::Result<Response>>();
  http::Body reader;
  auto       app = Router().route("POST /", [&](Request req) {
    reader = req.into_body();
    started.second.resolve();
    return std::move(pending.first);
  });
  auto       done      = xpp::spawn_local([&] {
                return http::serve(std::move(listener), std::move(app), std::move(stop.first));
              }).join();
  auto client = TcpStream::connect(addr).await().unwrap();
  const char headers[] = "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n";
  ASSERT_EQ(client.write(headers, sizeof(headers) - 1).await().unwrap(), sizeof(headers) - 1);
  started.first.await();
  stop.second.resolve();
  xpp::spawn_local([] {}).join().await(); // Process shutdown while the upload is still active.

  // One-byte chunks keep the number of body callbacks independent of TCP read boundaries.
  String chunks;
  for (int i = 0; i < 1024; ++i)
    chunks.push_str("1\r\nx\r\n");
  chunks.push_str("1\r\nz\r\n0\r\n\r\n");
  ASSERT_EQ(client.write(chunks.as_bytes().data(), chunks.len()).await().unwrap(), chunks.len());
  loop.run(RunMode::NoWait);
  auto contents = timeout(2000, reader.bytes()).await();
  ASSERT_TRUE(contents);
  ASSERT_TRUE(contents.unwrap().is_ok());
  auto         body = std::move(contents).unwrap().unwrap();
  Vec<uint8_t> expected;
  expected.resize(1024, static_cast<uint8_t>('x'));
  expected.push(static_cast<uint8_t>('z'));
  ASSERT_EQ(body.size(), expected.size());
  EXPECT_EQ(std::memcmp(body.data(), expected.data(), expected.size()), 0);
  pending.second.resolve(http::Result<Response>(xpp::ok, Response::ok("accepted")));
  auto reply = timeout(2000, io::read_all(client)).await();
  ASSERT_TRUE(reply);
  auto bytes  = std::move(reply).unwrap().unwrap();
  auto status = find_bytes(bytes.as_span(), "HTTP/1.1 200 ");
  ASSERT_TRUE(status);
  EXPECT_EQ(status.unwrap(), 0u);
  EXPECT_TRUE(find_bytes(bytes.as_span(), "\r\n\r\naccepted"));
  EXPECT_TRUE(done.await().is_ok());
}

TEST(ServeTest, DroppingAFullRequestReaderResumesTheNextRequestOrClosesWithTheService) {
  for (bool close_server : {false, true}) {
    SCOPED_TRACE(close_server);
    EventLoop loop;
    WaitScope scope(loop);
    Body      reader;
    auto      started = xpp::async<void>();
    auto      server  = http::Server::builder()
                    .route("POST /",
                           [&](Request req) {
                             reader = req.into_body();
                             started.second.resolve();
                             return Response::ok("early");
                           })
                    .route("GET /", [](Request) { return Response::ok("next"); })
                    .bind("127.0.0.1", 0)
                    .build()
                    .unwrap();
    auto        running = server.serve();
    auto        client  = TcpStream::connect(loopback(server.port())).await().unwrap();
    String      text =
      String::from_utf8("POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n")
        .unwrap();
    for (int i = 0; i < 512; ++i)
      text.push_str("1\r\na\r\n");
    text.push_str("0\r\n\r\nGET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    ASSERT_EQ(client.write(text.as_bytes().data(), text.len()).await().unwrap(), text.len());
    started.first.await();
    loop.run(RunMode::NoWait);
    if (close_server) {
      server    = http::Server();
      auto body = reader.bytes().await();
      ASSERT_TRUE(body.is_err());
      EXPECT_TRUE(body.unwrap_err().is_body());
    } else {
      reader     = Body();
      auto reply = timeout(2000, io::read_all(client)).await();
      ASSERT_TRUE(reply);
      auto bytes = std::move(reply).unwrap().unwrap();
      EXPECT_TRUE(find_bytes(bytes.as_span(), "earlyHTTP/1.1 200"));
      EXPECT_TRUE(find_bytes(bytes.as_span(), "\r\n\r\nnext"));
      server.stop();
    }
    EXPECT_TRUE(running.await().is_ok());
  }
}

TEST(ServeTest, ShutdownReleasesThePortBeforeTheLastStreamFinishes) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto      addr     = listener.local_addr().unwrap();
  auto      stop     = xpp::async<void>();
  auto      chunks   = sync::mpsc::channel<Bytes>(2);
  auto      app      = Router().route(
    "/", [&](Request) { return Response::ok(http::Body::from_channel(std::move(chunks.second))); });
  bool drained = false;
  auto done    = xpp::spawn_local([&] {
                return http::serve(std::move(listener), std::move(app), std::move(stop.first))
                  .then([&](http::Result<void> result) {
                    drained = true;
                    return result.is_ok();
                  });
              }).join();
  auto client  = Client::builder().timeout(3000).build().unwrap();
  chunks.first.try_send(Bytes::from("first")).unwrap();
  auto response = client.get(url_for(addr.port())).await().unwrap();
  stop.second.resolve();
  xpp::spawn_local([] {}).join().await();
  EXPECT_FALSE(drained);
  auto replacement = TcpListener::bind(addr).await();
  EXPECT_TRUE(replacement.is_ok());
  chunks.first.try_send(Bytes::from("-last")).unwrap();
  chunks.first.close();
  EXPECT_EQ(response.text().await().unwrap(), "first-last");
  EXPECT_TRUE(done.await());
}

TEST(ServeTest, DroppingASendOrBodyClosesAnIdleTransferOnItsOwnerLoop) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto      target   = url_for(listener.local_addr().unwrap().port());
  auto      client   = Client::builder().http1_only().timeout(10000).build().unwrap();
  for (bool headers : {false, true}) {
    auto         response = client.get(target);
    auto         peer     = std::move(listener.accept().await().unwrap().first);
    char         buf[512];
    Vec<uint8_t> request;
    while (!find_bytes(request.as_span(), "\r\n\r\n")) {
      auto count = peer.read(buf, sizeof(buf)).await().unwrap();
      ASSERT_GT(count, 0);
      append_bytes(request, reinterpret_cast<const uint8_t *>(buf), static_cast<size_t>(count));
    }
    if (headers) {
      const char reply[] = "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\na";
      ASSERT_TRUE(io::write_all(peer, reply, sizeof(reply) - 1).await().is_ok());
      auto body = response.await().unwrap().into_body();
      ASSERT_EQ(body.read(buf, sizeof(buf)).await().unwrap(), 1);
      std::thread release([&] { body = Body(); });
      release.join();
    } else {
      EXPECT_FALSE(timeout(0, std::move(response)).await());
    }
    auto end = timeout(2000, peer.read(buf, sizeof(buf))).await();
    ASSERT_TRUE(end);
    EXPECT_TRUE(end.unwrap().is_err() || *end.unwrap() == 0);
  }
}

TEST(ServeTest, SlowReaderLimitsHowFarAChannelProducerCanRunAhead) {
  EventLoop    loop;
  WaitScope    scope(loop);
  auto         listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto         addr     = listener.local_addr().unwrap();
  auto         stop     = xpp::async<void>();
  const size_t count    = 2048;
  auto         pipe     = sync::mpsc::channel<Bytes>(count);
  auto         chunk    = payload_of(16384, 'x');
  for (size_t i = 0; i < count; ++i)
    pipe.first.try_send(chunk).unwrap();
  size_t drained = 0;
  auto   app     = Router().route("/", [&](Request) {
    return Response::ok(Body::from_channel(std::move(pipe.second), [&] { ++drained; }));
  });
  auto   done    = spawn_local([&] {
                return http::serve(std::move(listener), std::move(app), std::move(stop.first));
              }).join();
  auto   client  = TcpStream::connect(addr).await().unwrap();
  int    window  = 65536;
  ASSERT_EQ(setsockopt(client.fd(), SOL_SOCKET, SO_RCVBUF, &window, sizeof(window)), 0);
  const char request[] = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
  ASSERT_TRUE(io::write_all(client, request, sizeof(request) - 1).await().is_ok());
  char byte;
  ASSERT_TRUE(io::read_exact(client, &byte, 1).await().is_ok());
  after(50).await();
  EXPECT_GT(drained, 0u);
  EXPECT_LT(drained, count);
  client.close();
  stop.second.resolve();
  EXPECT_TRUE(timeout(2000, std::move(done)).await().unwrap().is_ok());
  spawn_local([] {}).join().await();
  EXPECT_EQ(pipe.first.try_send(Bytes()).unwrap_err().kind,
            sync::mpsc::TrySendError<Bytes>::Closed);
}

TEST(ServeTest, FailedStreamDoesNotReportCleanEofOrCancelANeighbor) {
  for (bool h2 : {false, true}) {
    EventLoop loop;
    WaitScope scope(loop);
    auto      listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
    auto      port     = listener.local_addr().unwrap().port();
    auto      stop     = xpp::async<void>();
    auto      pipe     = sync::mpsc::channel<Bytes>(1);
    auto      error    = Arc<Option<http::Error>>::make();
    pipe.first.try_send(Bytes::from("start")).unwrap();
    auto app =
      Router()
        .route("/partial",
               [&](Request) {
                 return Response::ok(Body::from_channel(std::move(pipe.second), {}, error));
               })
        .route("/ok", [](Request) { return Response::ok("live"); });
    auto done    = spawn_local([&] {
                  return http::serve(std::move(listener), std::move(app), std::move(stop.first));
                }).join();
    auto builder = Client::builder();
    if (h2)
      builder.http2_prior_knowledge();
    else
      builder.http1_only();
    auto client  = builder.timeout(3000).build().unwrap();
    auto partial = client.get(url_for(port, "/partial")).await().unwrap();
    auto other   = client.get(url_for(port, "/ok"));
    *error = some(http::Error(http::Error::Kind::Body, String::from_utf8("lost input").unwrap()));
    pipe.first.close();
    auto body = partial.bytes().await();
    ASSERT_TRUE(body.is_err());
    EXPECT_FALSE(body.unwrap_err().is_timeout());
    EXPECT_EQ(other.await().unwrap().text().await().unwrap(), "live");
    stop.second.resolve();
    EXPECT_TRUE(done.await().is_ok());
  }
}

TEST(ServeTest, PausedHttp2DownloadPreservesEveryByteWhileAnotherStreamRuns) {
  EventLoop   loop;
  WaitScope   scope(loop);
  Vec<uint8_t> payload;
  payload.resize(5 * 1024 * 1024 + 1, 0);
  for (size_t i = 0; i < payload.size(); ++i)
    payload[i] = static_cast<uint8_t>((i + i / 4096 + i / 1048576) % 251);
  const auto data = Bytes::from(Vec<uint8_t>(payload));

  auto server = http::Server::builder()
                  .route("GET /", [](Request) { return Response::ok("ready"); })
                  .route("GET /data",
                         [&](Request) {
                           auto chunks = sync::mpsc::channel<Bytes>(1);
                           chunks.first.try_send(data).unwrap();
                           chunks.first.close();
                           return Response::ok(Body::from_channel(std::move(chunks.second)));
                         })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();
  auto client  = Client::builder().http2_prior_knowledge().timeout(30000).build().unwrap();
  // Establish the h2 connection before submitting the two streams.
  auto warmup = client.get(url_for(server.port())).await().unwrap();
  ASSERT_EQ(warmup.text().await().unwrap(), "ready");
  auto target = url_for(server.port(), "/data");
  auto slow   = client.get(target);
  auto fast   = client.get(target);
  // Leave the first channel full while the client dispatches DATA for both streams.
  for (auto *download : {&fast, &slow}) {
    auto response = download->await();
    ASSERT_TRUE(response.is_ok());
    auto   body   = response.unwrap().into_body();
    size_t offset = 0;
    char   chunk[8192];
    for (;;) {
      auto n = body.read(chunk, sizeof(chunk)).await().unwrap();
      if (n == 0) break;
      ASSERT_GT(n, 0);
      auto size = static_cast<size_t>(n);
      ASSERT_TRUE(size <= payload.size() - offset);
      ASSERT_EQ(std::memcmp(chunk, payload.data() + offset, size), 0) << offset;
      offset += size;
    }
    EXPECT_EQ(offset, payload.size());
  }
  server.stop();
  EXPECT_TRUE(running.await().is_ok());
}

TEST(UploadTest, WaitsForInputAndEchoesBinaryChunksOverBothProtocols) {
  for (bool h2 : {false, true}) {
    SCOPED_TRACE(h2);
    EventLoop loop;
    WaitScope scope(loop);
    auto      started = xpp::async<bool>();
    auto      server =
      http::Server::builder()
        .route("POST /",
               [&](Request req) {
                 EXPECT_EQ(req.headers().contains("Transfer-Encoding"), !h2);
                 EXPECT_FALSE(req.headers().contains("Content-Length"));
                 EXPECT_TRUE(req.headers().contains("X-Test"));
                 started.second.resolve(true);
                 return req.into_body().bytes().then([](http::Result<Bytes> r) {
                   return std::move(r).map([](Bytes b) { return Response::ok(std::move(b)); });
                 });
               })
        .route("GET /", [](Request) { return Response::ok("ready"); })
        .bind("127.0.0.1", 0)
        .build()
        .unwrap();
    auto running = server.serve();
    auto builder = Client::builder();
    if (h2)
      builder.http2_prior_knowledge();
    else
      builder.http1_only();
    auto     client = builder.header("X-Test", "upload").timeout(5000).build().unwrap();
    auto     target = url_for(server.port());
    auto     pipe   = sync::mpsc::channel<Bytes>(2);
    unsigned drains = 0;
    auto     upload =
      client.post(target, Body::from_channel(std::move(pipe.second), [&] { ++drains; }));
    // The first request must reach the server before the producer sends
    // anything. A second request must finish while the upload is paused.
    auto reached_server = timeout(2000, std::move(started.first)).await();
    ASSERT_TRUE(reached_server);
    EXPECT_TRUE(reached_server.unwrap());
    auto other = client.get(target).await();
    ASSERT_TRUE(other.is_ok());
    EXPECT_EQ(other.unwrap().text().await().unwrap(), "ready");
    auto              payload = payload_of(256 * 1024 + 3, 0);
    std::thread       producer([&] {
      pipe.first.send(Bytes::from("a")).await();
      for (unsigned i = 0; i < 65; ++i)
        pipe.first.send(Bytes()).await();
      pipe.first.send(payload).await();
      pipe.first.send(Bytes::from("z")).await();
      pipe.first.close();
    });
    auto              response = upload.await();
    producer.join();
    ASSERT_TRUE(response.is_ok());
    auto bytes = response.unwrap().bytes().await().unwrap();
    ASSERT_EQ(bytes.size(), payload.size() + 2);
    EXPECT_EQ(bytes[0], static_cast<uint8_t>('a'));
    EXPECT_EQ(std::memcmp(bytes.data() + 1, payload.data(), payload.size()), 0);
    EXPECT_EQ(bytes[bytes.size() - 1], static_cast<uint8_t>('z'));
    EXPECT_EQ(drains, 68u);
    auto empty = sync::mpsc::channel<Bytes>(1);
    empty.first.close();
    auto reply = client.post(target, Body::from_channel(std::move(empty.second))).await();
    ASSERT_TRUE(reply.is_ok());
    EXPECT_TRUE(reply.unwrap().bytes().await().unwrap().empty());
    server.stop();
    EXPECT_TRUE(running.await().is_ok());
  }
}

TEST(UploadTest, CancelAndTimeoutReleaseTheReceiverAndKeepOtherRequestsLive) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      server = http::Server::builder()
                  .route("POST /",
                         [](Request req) {
                           return req.into_body().bytes().then([](http::Result<Bytes>) {
                             return http::Result<Response>(ok, Response::ok());
                           });
                         })
                  .route("GET /", [](Request) { return Response::ok("ok"); })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();
  auto client  = Client::builder().timeout(3000).build().unwrap();
  auto target  = url_for(server.port());
  auto pipe    = sync::mpsc::channel<Bytes>(1);
  auto upload  = client.post(target, Body::from_channel(std::move(pipe.second)));
  xpp::spawn_local([] {}).join().await();
  std::thread cancel([&] { upload = {}; });
  cancel.join();
  auto other = client.get(target).await();
  ASSERT_TRUE(other.is_ok());
  EXPECT_EQ(other.unwrap().text().await().unwrap(), "ok");
  EXPECT_EQ(pipe.first.try_send(Bytes()).unwrap_err().kind,
            sync::mpsc::TrySendError<Bytes>::Closed);

  auto short_lived = Client::builder().timeout(100).build().unwrap();
  pipe             = sync::mpsc::channel<Bytes>(1);
  auto timed       = short_lived.post(target, Body::from_channel(std::move(pipe.second))).await();
  ASSERT_TRUE(timed.is_err());
  EXPECT_TRUE(timed.unwrap_err().is_timeout());
  EXPECT_EQ(pipe.first.try_send(Bytes()).unwrap_err().kind,
            sync::mpsc::TrySendError<Bytes>::Closed);
}

TEST(UploadTest, StartingTaskCanFinishBeforeTheFirstUploadChunk) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      workers = Runtime::builder().workers(2).build().expect("runtime setup");
  auto      server = http::Server::builder()
                  .route("POST /",
                         [&](Request req) {
                           return workers
                             .spawn(
                               [](Body body) {
                                 return body.bytes().then([](http::Result<Bytes> data) {
                                   return std::move(data).map(
                                     [](Bytes bytes) { return Response::ok(std::move(bytes)); });
                                 });
                               },
                               req.into_body())
                             .join();
                         })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto                            serving = server.serve();
  auto                            client  = Client::builder().timeout(3000).build().unwrap();
  auto                            pipe    = sync::mpsc::channel<Bytes>(1);
  Promise<http::Result<Response>> reply;
  auto                            producer =
    xpp::spawn_local([&] {
      reply = client.post(url_for(server.port()), Body::from_channel(std::move(pipe.second)));
    }).join();
  // The upload driver belongs to the client. Waiting for it here would
  // deadlock the caller that has yet to produce the first byte.
  ASSERT_TRUE(xpp::timeout(1000, std::move(producer)).await());
  auto payload = payload_of(256 * 1024 + 3, 0);
  ASSERT_TRUE(pipe.first.try_send(payload));
  pipe.first.close();
  auto response = reply.await();
  ASSERT_TRUE(response);
  auto bytes = response.unwrap().bytes().await().unwrap();
  ASSERT_EQ(bytes.size(), payload.size());
  EXPECT_EQ(std::memcmp(bytes.data(), payload.data(), payload.size()), 0);
  server.stop();
  EXPECT_TRUE(serving.await());
}

TEST(UploadTest, LosingARaceBeforeTheFirstReadReleasesABlockedProducer) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto      client   = Client::builder().timeout(3000).build().unwrap();
  auto      pipe     = sync::mpsc::channel<Bytes>(1);
  pipe.first.try_send(Bytes::from("first")).unwrap();
  auto blocked = xpp::spawn_local([&] { return pipe.first.send(Bytes::from("second")); }).join();
  unsigned drains   = 0;
  auto     input    = Body::from_channel(std::move(pipe.second), [&] { ++drains; });
  auto     target    = url_for(listener.local_addr().unwrap().port());
  auto     response  = client.post(target, std::move(input));
  auto     cancelled = timeout(0, std::move(response)).await();
  ASSERT_FALSE(cancelled);
  auto unblocked = timeout(1000, std::move(blocked)).await();
  ASSERT_TRUE(unblocked);
  EXPECT_EQ(drains, 0u);
  EXPECT_EQ(pipe.first.try_send(Bytes()).unwrap_err().kind,
            sync::mpsc::TrySendError<Bytes>::Closed);
}

TEST(UploadTest, CompletingAnIdleUploadPreservesTheEarlyHttp2Reply) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      server = http::Server::builder()
                  .route("POST /", [](Request) { return Response::ok("finished"); })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();
  auto client  = Client::builder().http2_prior_knowledge().timeout(3000).build().unwrap();
  auto pipe    = sync::mpsc::channel<Bytes>(1);
  auto reply =
    client.post(url_for(server.port()), Body::from_channel(std::move(pipe.second))).await();
  ASSERT_TRUE(reply.is_ok());
  // Let the response arrive before the request producer signals EOF.
  pipe.first.close();
  auto body = reply.unwrap().text().await();
  ASSERT_TRUE(body.is_ok());
  EXPECT_EQ(body.unwrap(), "finished");
  server.stop();
  EXPECT_TRUE(running.await().is_ok());
}

TEST(UploadTest, EarlyReplyAndClientDestructionReleaseIdleProducers) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      server = http::Server::builder()
                  .route("GET /", [](Request) { return Response::ok("ready"); })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running  = server.serve();
  auto target   = url_for(server.port());
  auto client   = Client::builder().timeout(2000).build().unwrap();
  auto pipe     = sync::mpsc::channel<Bytes>(1);
  auto rejected = client.post(target, Body::from_channel(std::move(pipe.second))).await();
  ASSERT_TRUE(rejected.is_err());
  ASSERT_TRUE(rejected.unwrap_err().is_status_error());
  EXPECT_EQ(rejected.unwrap_err().status().unwrap(), http::StatusCode::MethodNotAllowed);
  EXPECT_EQ(pipe.first.try_send(Bytes()).unwrap_err().kind,
            sync::mpsc::TrySendError<Bytes>::Closed);

  pipe = sync::mpsc::channel<Bytes>(1);
  pipe.first.try_send(Bytes::from("start")).unwrap();
  auto body   = Body::from_channel(std::move(pipe.second), [&] { client = Client(); });
  auto result = client.put(target, std::move(body)).await();
  EXPECT_TRUE(result.is_err());
  EXPECT_EQ(pipe.first.try_send(Bytes()).unwrap_err().kind,
            sync::mpsc::TrySendError<Bytes>::Closed);
}

TEST(UploadTest, LoopShutdownCancelsAPendingReadBeforeClientDestruction) {
  Client                          client;
  Promise<http::Result<Response>> upload;
  auto                            pipe = sync::mpsc::channel<Bytes>(1);
  {
    EventLoop loop;
    WaitScope scope(loop);
    auto      listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
    client             = Client::builder().build().unwrap();
    auto target        = url_for(listener.local_addr().unwrap().port());
    upload             = client.post(target, Body::from_channel(std::move(pipe.second)));
    xpp::spawn_local([] {}).join().await();
  }
  EXPECT_THROW(upload.await(), TaskCancelled);
  EXPECT_EQ(pipe.first.try_send(Bytes()).unwrap_err().kind,
            sync::mpsc::TrySendError<Bytes>::Closed);
}

TEST(UploadTest, ReportsSourceErrorsAndRejectsConflictingFraming) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto      target   = url_for(listener.local_addr().unwrap().port());
  auto      client   = Client::builder().timeout(1000).build().unwrap();
  auto      pipe     = sync::mpsc::channel<Bytes>(1);
  auto      error    = Arc<Option<http::Error>>::make();
  *error = some(http::Error(http::Error::Kind::Body, String::from_utf8("interrupted").unwrap()));
  pipe.first.close();
  auto failed = client.post(target, Body::from_channel(std::move(pipe.second), {}, error)).await();
  ASSERT_TRUE(failed.is_err());
  EXPECT_TRUE(failed.unwrap_err().is_body());
  pipe     = sync::mpsc::channel<Bytes>(1);
  auto req = Request::builder()
               .method(http::Method::Post)
               .url(target)
               .header("content-LENGTH", "1")
               .body(Body::from_channel(std::move(pipe.second)))
               .unwrap();
  EXPECT_TRUE(client.send(std::move(req)).await().unwrap_err().is_body());
  client = Client::builder().header("Transfer-Encoding", "chunked").build().unwrap();
  pipe   = sync::mpsc::channel<Bytes>(1);
  EXPECT_TRUE(
    client.post(target, Body::from_channel(std::move(pipe.second))).await().unwrap_err().is_body());
}

TEST(UploadTest, RedirectCannotReplayAConsumedChannel) {
  EventLoop loop;
  WaitScope scope(loop);
  int       replays = 0;
  auto      server  = http::Server::builder()
                  .route("POST /",
                         [](Request req) {
                           return req.into_body().bytes().then([](http::Result<Bytes> r) {
                             return std::move(r).map([](Bytes b) {
                               EXPECT_EQ(b.size(), 7u);
                               return Response::builder()
                                 .status(http::StatusCode::TemporaryRedirect)
                                 .header("Location", "/again")
                                 .body();
                             });
                           });
                         })
                  .route("/again",
                         [&](Request) {
                           ++replays;
                           return Response::ok("unexpected replay");
                         })
                  .bind("127.0.0.1", 0)
                  .build()
                  .unwrap();
  auto running = server.serve();
  auto client  = Client::builder().timeout(2000).build().unwrap();
  auto pipe    = sync::mpsc::channel<Bytes>(1);
  pipe.first.try_send(Bytes::from("payload")).unwrap();
  pipe.first.close();
  auto response =
    client.post(url_for(server.port()), Body::from_channel(std::move(pipe.second))).await();
  ASSERT_TRUE(response.is_err());
  EXPECT_TRUE(response.unwrap_err().is_body());
  EXPECT_EQ(replays, 0);
}

http::ClientBuilder upload_client(bool h2) {
  auto builder = Client::builder();
  builder.timeout(3000);
  if (h2)
    builder.http2_prior_knowledge();
  else
    builder.http1_only();
  return builder;
}

TEST(UploadTest, RedirectDistinguishesPausedAndEmptyChannels) {
  for (bool h2 : {false, true}) {
    SCOPED_TRACE(h2);
    EventLoop loop;
    WaitScope scope(loop);
    int       replays = 0;
    auto      chunks  = sync::mpsc::channel<Bytes>(2);
    chunks.first.try_send(Bytes::from("first")).unwrap();
    auto server =
      http::Server::builder()
        .route("GET /held",
               [&](Request) {
                 return Response::builder().body(Body::from_channel(std::move(chunks.second)));
               })
        .route("POST /",
               [](Request) {
                 return Response::builder().status(307).header("Location", "/again").body("moved");
               })
        .route("POST /empty",
               [](Request req) {
                 return req.into_body().bytes().then([](http::Result<Bytes> r) {
                   return std::move(r).map([](Bytes bytes) {
                     EXPECT_TRUE(bytes.empty());
                     return Response::builder().status(308).header("Location", "/again").body();
                   });
                 });
               })
        .route("/again",
               [&](Request req) {
                 ++replays;
                 EXPECT_EQ(req.method(), http::Method::Post);
                 return req.into_body().bytes().then([](http::Result<Bytes> r) {
                   return std::move(r).map([](Bytes bytes) {
                     EXPECT_TRUE(bytes.empty());
                     return Response::ok("followed");
                   });
                 });
               })
        .bind("127.0.0.1", 0)
        .build()
        .unwrap();
    auto running = server.serve();
    auto client  = upload_client(h2).build().unwrap();
    // Keep a second stream active on the HTTP/2 connection during cancellation.
    auto other = client.get(url_for(server.port(), "/held")).await();
    ASSERT_TRUE(other.is_ok());
    EXPECT_EQ(other.unwrap().version(), h2 ? http::Version::H2 : http::Version::H1);
    auto pipe = sync::mpsc::channel<Bytes>(1);
    auto blocked =
      client.post(url_for(server.port()), Body::from_channel(std::move(pipe.second))).await();
    ASSERT_TRUE(blocked.is_err());
    EXPECT_TRUE(blocked.unwrap_err().is_body());
    EXPECT_EQ(replays, 0);
    EXPECT_EQ(pipe.first.try_send(Bytes::from("late")).unwrap_err().kind,
              sync::mpsc::TrySendError<Bytes>::Closed);

    chunks.first.try_send(Bytes::from("-last")).unwrap();
    chunks.first.close();
    auto text = other.unwrap().text().await();
    ASSERT_TRUE(text.is_ok());
    EXPECT_EQ(text.unwrap(), "first-last");

    auto empty = sync::mpsc::channel<Bytes>(1);
    empty.first.close();
    auto reply =
      client.post(url_for(server.port(), "/empty"), Body::from_channel(std::move(empty.second)))
        .await();
    ASSERT_TRUE(reply.is_ok());
    EXPECT_EQ(reply.unwrap().text().await().unwrap(), "followed");
    EXPECT_EQ(replays, 1);
    server.stop();
    EXPECT_TRUE(running.await().is_ok());
  }
}

TEST(UploadTest, RedirectNeedsBothFollowAndLocation) {
  for (bool h2 : {false, true}) {
    SCOPED_TRACE(h2);
    EventLoop loop;
    WaitScope scope(loop);
    int       replays = 0;
    auto      server =
      http::Server::builder()
        .route("/see-other",
               [](Request req) {
                 return req.into_body().bytes().then([](http::Result<Bytes> r) {
                   return std::move(r).map([](Bytes bytes) {
                     EXPECT_EQ(bytes, Bytes::from("payload"));
                     return Response::builder().status(303).header("Location", "/redirect").body();
                   });
                 });
               })
        .route("/redirect",
               [](Request) {
                 return Response::builder()
                   .status(308)
                   .header("Location", "/again")
                   .body("redirect body");
               })
        .route("/missing",
               [](Request) { return Response::builder().status(308).body("redirect body"); })
        .route("/again",
               [&](Request) {
                 ++replays;
                 return Response::ok();
               })
        .bind("127.0.0.1", 0)
        .build()
        .unwrap();
    auto running = server.serve();
    for (bool follow : {false, true}) {
      SCOPED_TRACE(follow);
      auto client = upload_client(h2).redirect(follow).build().unwrap();
      auto pipe   = sync::mpsc::channel<Bytes>(1);
      auto url    = url_for(server.port(), follow ? "/missing" : "/redirect");
      auto result = client.post(url, Body::from_channel(std::move(pipe.second))).await();
      ASSERT_TRUE(result.is_ok());
      EXPECT_EQ(result.unwrap().status(), http::StatusCode::PermanentRedirect);
      auto text = result.unwrap().text().await();
      ASSERT_TRUE(text.is_ok());
      EXPECT_EQ(text.unwrap(), "redirect body");
      EXPECT_TRUE(pipe.first.try_send(Bytes()).is_err());
    }
    EXPECT_EQ(replays, 0);
    // A 303 discards the request body. The next 308 has nothing to rewind.
    auto client = upload_client(h2).build().unwrap();
    auto pipe   = sync::mpsc::channel<Bytes>(1);
    pipe.first.try_send(Bytes::from("payload")).unwrap();
    pipe.first.close();
    auto response =
      client.post(url_for(server.port(), "/see-other"), Body::from_channel(std::move(pipe.second)))
        .await();
    ASSERT_TRUE(response.is_ok());
    EXPECT_EQ(response.unwrap().status(), http::StatusCode::Ok);
    EXPECT_EQ(replays, 1);
    server.stop();
    EXPECT_TRUE(running.await().is_ok());
  }
}

TEST(UploadTest, RejectionReleasesTheProducerBeforeTheErrorResponseEnds) {
  for (bool h2 : {false, true}) {
    SCOPED_TRACE(h2);
    EventLoop loop;
    WaitScope scope(loop);
    auto      chunks = sync::mpsc::channel<Bytes>(2);
    chunks.first.try_send(Bytes::from("first")).unwrap();
    auto server = http::Server::builder()
                    .route("POST /",
                           [&](Request) {
                             return Response::builder().status(413).body(
                               Body::from_channel(std::move(chunks.second)));
                           })
                    .bind("127.0.0.1", 0)
                    .build()
                    .unwrap();
    auto running  = server.serve();
    auto client   = upload_client(h2).error_for_status(false).build().unwrap();
    auto pipe     = sync::mpsc::channel<Bytes>(1);
    auto body     = Body::from_channel(std::move(pipe.second));
    auto response = client.post(url_for(server.port()), std::move(body)).await();
    ASSERT_TRUE(response.is_ok());
    EXPECT_EQ(response.unwrap().status(), http::StatusCode::PayloadTooLarge);
    EXPECT_EQ(pipe.first.try_send(Bytes::from("late")).unwrap_err().kind,
              sync::mpsc::TrySendError<Bytes>::Closed);
    chunks.first.try_send(Bytes::from("-second")).unwrap();
    chunks.first.close();
    auto text = response.unwrap().text().await();
    ASSERT_TRUE(text.is_ok());
    EXPECT_EQ(text.unwrap(), "first-second");
    server.stop();
    EXPECT_TRUE(running.await().is_ok());
  }
}

TEST(ServeTest, ShutdownWaitsForBufferedWritesToASlowClient) {
  EventLoop   loop;
  WaitScope   scope(loop);
  auto        listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto        addr     = listener.local_addr().unwrap();
  auto        stop     = xpp::async<void>();
  auto        draining = xpp::async<void>();
  auto        signal   = stop.first.then([&] { draining.second.resolve(); });
  Vec<uint8_t> payload;
  payload.resize(5 * 1024 * 1024, static_cast<uint8_t>('a'));
  payload[payload.size() - 1] = static_cast<uint8_t>('z');
  auto expected               = Bytes::from(std::move(payload));
  auto app                    = Router().route("/", [&](Request) {
    stop.second.resolve();
    return Response::ok(expected);
  });
  bool finished  = false;
  auto done                   = xpp::spawn_local([&] {
                return http::serve(std::move(listener), std::move(app), std::move(signal))
                  .then([&](http::Result<void> result) {
                    finished = true;
                    return result.is_ok();
                  });
              }).join();
  auto client    = TcpStream::connect(addr).await().unwrap();
  int  window    = 65536;
  ASSERT_EQ(setsockopt(client.fd(), SOL_SOCKET, SO_RCVBUF, &window, sizeof(window)), 0);
  const char request[] = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
  ASSERT_EQ(client.write(request, sizeof(request) - 1).await().unwrap(), sizeof(request) - 1);
  draining.first.await();
  EXPECT_FALSE(finished);
  auto        bytes = io::read_all(client).await().unwrap();
  auto        split = find_bytes(bytes.as_span(), "\r\n\r\n");
  ASSERT_TRUE(split);
  ASSERT_EQ(bytes.size(), split.unwrap() + 4 + expected.size());
  EXPECT_EQ(std::memcmp(bytes.data() + split.unwrap() + 4, expected.data(), expected.size()), 0);
  EXPECT_TRUE(done.await());
}

TEST(ServeTest, LosingARaceDropsAParkedHandlerAndItsListener) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto      addr     = listener.local_addr().unwrap();
  auto      started  = xpp::async<void>();
  auto      pending  = xpp::async<void>();
  auto      app      = Router().route("/", [&](Request) {
    started.second.resolve();
    return pending.first.then([] { return http::Result<Response>(ok, Response::ok("late")); });
  });
  auto      client   = Client::builder().timeout(3000).build().unwrap();
  auto      response = client.get(url_for(addr.port()));
  auto      serving  = http::serve(std::move(listener), std::move(app));
  auto      entered =
    xpp::race(serving.then([](http::Result<void>) { return false; }),
              started.first.then([] { return true; }), after(3000).then([] { return false; }))
      .await();
  ASSERT_TRUE(entered);
  xpp::spawn_local([] {}).join().await();
  EXPECT_FALSE(pending.second.is_pending());
  EXPECT_TRUE(response.await().is_err());
  EXPECT_TRUE(TcpListener::bind(addr).await().is_ok());
}

TEST(ServeTest, OwnershipAndStartupErrors) {
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_TRUE(http::serve(TcpListener(), Router()).await().is_err());
  auto listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto addr     = listener.local_addr().unwrap();
  auto accepted = listener.accept();
  EXPECT_TRUE(http::serve(std::move(listener), Router()).await().is_err());
  EXPECT_THROW(accepted.await(), TaskCancelled);
  listener = TcpListener::bind(addr).await().unwrap();
  {
    EventLoop other;
    WaitScope inner(other);
    EXPECT_TRUE(http::serve(std::move(listener), Router()).await().is_err());
  }
  listener = TcpListener::bind(addr).await().unwrap();
  { auto unpolled = http::serve(std::move(listener), Router()); }
  listener     = TcpListener::bind(addr).await().unwrap();
  auto failed  = xpp::lazy([] { throw std::runtime_error("signal failed"); });
  auto running = http::serve(std::move(listener), Router(), std::move(failed));
  EXPECT_THROW(running.await(), std::runtime_error);
  listener = TcpListener::bind(addr).await().unwrap();
  EXPECT_TRUE(http::serve(std::move(listener), Router(), xpp::resolve()).await().is_ok());
}

TEST(ServeTest, OwnerShutdownCancelsTheHandleNotificationAndReleasesItsPort) {
  http::Server                server;
  Promise<http::Result<void>> running;
  {
    EventLoop loop;
    WaitScope scope(loop);
    server  = http::Server::builder().bind("127.0.0.1", 0).build().unwrap();
    running = server.serve();
    ASSERT_NE(server.port(), 0);
  }
  EXPECT_THROW(running.await(), TaskCancelled);
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_TRUE(TcpListener::bind(loopback(server.port())).await().is_ok());
  EXPECT_TRUE(server.serve().await().is_err());
}

TEST(ServeTest, AnInterruptedUploadReportsItsBodyErrorAndReleasesTheHandler) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      listener    = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto      addr        = listener.local_addr().unwrap();
  auto      stop        = xpp::async<void>();
  auto      started     = xpp::async<void>();
  auto      interrupted = xpp::async<bool>();
  auto      pending     = xpp::async<http::Result<Response>>();
  auto      app         = Router().route("POST /", [&](Request req) {
    started.second.resolve();
    return req.into_body().bytes().then([&](http::Result<Bytes> bytes) {
      interrupted.second.resolve(bytes.is_err() && bytes.unwrap_err().is_body());
      return std::move(pending.first);
    });
  });
  auto      done        = xpp::spawn_local([&] {
                return http::serve(std::move(listener), std::move(app), std::move(stop.first));
              }).join();
  {
    auto       client = TcpStream::connect(addr).await().unwrap();
    const char text[] = "POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nab";
    ASSERT_EQ(client.write(text, sizeof(text) - 1).await().unwrap(), sizeof(text) - 1);
    started.first.await();
  }
  auto interrupted_now = timeout(2000, std::move(interrupted.first)).await();
  ASSERT_TRUE(interrupted_now);
  EXPECT_TRUE(interrupted_now.unwrap());
  EXPECT_FALSE(pending.second.is_pending());
  stop.second.resolve();
  EXPECT_TRUE(done.await().is_ok());
}

TEST(ServeTest, RequestJoinsItsChildrenAndIsolatesFailureOnAnotherWorker) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      workers = Runtime::builder().workers(2).build().expect("runtime setup");
  auto      release = xpp::async<void>();
  auto      started = xpp::async<void>();
  auto      parked  = xpp::async<void>();
  auto      server =
    http::Server::builder()
      .route("/fail",
             [&](Request req) {
               auto group = req.scope();
               group.spawn_local([&] { return std::move(parked.first); });
               group.spawn_local([&] {
                 return workers
                   .spawn([&] {
                     started.second.resolve();
                     return release.first.then([] { throw std::runtime_error("child"); });
                   })
                   .join();
               });
               return Response::ok("too early");
             })
      .route("/other", [](Request) { return Response::ok("live"); })
      .bind("127.0.0.1", 0)
      .build()
      .unwrap();
  auto serving  = server.serve();
  auto client   = Client::builder().http2_prior_knowledge().timeout(3000).build().unwrap();
  auto response = client.get(url_for(server.port(), "/fail"));
  ASSERT_TRUE(timeout(1500, std::move(started.first)).await());
  auto other = [&] {
    auto result = client.get(url_for(server.port(), "/other")).await();
    ASSERT_TRUE(result);
    EXPECT_EQ(result.unwrap().text().await().unwrap(), "live");
  };
  other();
  release.second.resolve();
  auto result = response.await();
  ASSERT_TRUE(result.is_err());
  ASSERT_TRUE(result.unwrap_err().is_status_error());
  EXPECT_EQ(result.unwrap_err().status().unwrap(), http::StatusCode::InternalServerError);
  EXPECT_FALSE(parked.second.is_pending());
  other();
  server.stop();
  EXPECT_TRUE(serving.await());
}

TEST(ServeTest, ChildFailureDuringStreamingAbortsOnlyThatResponse) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      fail = xpp::async<void>();
  auto      pipe = sync::mpsc::channel<Bytes>(1);
  auto      server =
    http::Server::builder()
      .route("/stream",
             [&](Request req) {
               pipe.first.try_send(Bytes::from("one")).unwrap();
               req.scope()
                 .spawn_local([&] {
                   return pipe.first.send(Bytes::from("two")).then([&] {
                     return fail.first.then([] { throw std::runtime_error("stream producer"); });
                   });
                 })
                 .detach();
               return Response::ok(Body::from_channel(std::move(pipe.second)));
             })
      .route("/other", [](Request) { return Response::ok("live"); })
      .bind("127.0.0.1", 0)
      .build()
      .unwrap();
  auto serving  = server.serve();
  auto client   = Client::builder().http2_prior_knowledge().timeout(3000).build().unwrap();
  auto response = client.get(url_for(server.port(), "/stream")).await();
  ASSERT_TRUE(response);
  char prefix[6];
  ASSERT_TRUE(io::read_exact(response.unwrap().body(), prefix, sizeof(prefix)).await());
  EXPECT_EQ(std::memcmp(prefix, "onetwo", sizeof(prefix)), 0);
  auto other = client.get(url_for(server.port(), "/other"));
  fail.second.resolve();
  auto rest = response.unwrap().bytes().await();
  ASSERT_TRUE(rest.is_err());
  EXPECT_FALSE(rest.unwrap_err().is_timeout());
  EXPECT_EQ(other.await().unwrap().text().await().unwrap(), "live");
  server.stop();
  EXPECT_TRUE(serving.await());
}

TEST(ServeTest, RuntimeRunsTheServerAndAcceptsACrossThreadShutdownSignal) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      bound = xpp::async<uint16_t>();
  auto      stop  = xpp::async<void>();
  auto      runtime    = Runtime::builder().workers(2).build().expect("runtime setup");
  auto      owner  = runtime.executor();
  auto      worker = runtime.executor();
  auto      task   = owner.spawn([&] {
    return TcpListener::bind("127.0.0.1:0").then([&](io::Result<TcpListener> result) {
      auto listener = std::move(result).unwrap();
      auto app      = Router().route("/", [&](Request) {
        EXPECT_TRUE(owner.is_current());
        return worker
          .spawn([&] {
            EXPECT_TRUE(worker.is_current());
            return http::Result<Response>(ok, Response::ok("worker"));
          })
          .join();
      });
      bound.second.resolve(listener.local_addr().unwrap().port());
      return http::serve(std::move(listener), std::move(app), std::move(stop.first));
    });
  });
  auto      bound_port = timeout(3000, std::move(bound.first)).await();
  ASSERT_TRUE(bound_port);
  auto port = bound_port.unwrap();
  ASSERT_GT(port, 0);
  auto client   = Client::builder().timeout(3000).build().unwrap();
  auto response = client.get(url_for(port)).await().unwrap();
  EXPECT_EQ(response.text().await().unwrap(), "worker");
  stop.second.resolve();
  EXPECT_TRUE(task.join().await().is_ok());
}

TEST(ServeTest, ExecutorAbortAndRuntimeShutdownReleaseTheListenerOnItsOwner) {
  for (bool abort : {true, false}) {
    auto    started = xpp::async<net::SocketAddr>();
    auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
    auto    task = runtime.spawn([&] {
      return TcpListener::bind("127.0.0.1:0").then([&](io::Result<TcpListener> result) {
        auto listener = std::move(result).unwrap();
        started.second.resolve(listener.local_addr().unwrap());
        return http::serve(std::move(listener), Router());
      });
    });
    auto    addr = started.first.await();
    if (abort)
      task.abort();
    else
      runtime.shutdown();
    EXPECT_THROW(task.join().await(), TaskCancelled);
    EventLoop loop;
    WaitScope scope(loop);
    EXPECT_TRUE(TcpListener::bind(addr).await().is_ok());
  }
}

TEST(ServeTest, RuntimeStopBetweenBindAndFirstPollCancelsServe) {
  auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    task = runtime.spawn([&] {
    return TcpListener::bind("127.0.0.1:0").then([&](io::Result<TcpListener> bound) {
      auto service = http::serve(std::move(bound).unwrap(), Router());
      // The continuation and the service's first poll share one task dispatch.
      runtime.request_stop();
      return service;
    });
  });
  EXPECT_THROW(task.join().await(), TaskCancelled);
}

#if XPP_HAS_COROUTINES
TEST(ServeTest, CoroutineCanSignalShutdownDuringAnUploadAndFinishItsResponse) {
  EventLoop         loop;
  WaitScope         scope(loop);
  auto              bound    = xpp::async<uint16_t>();
  auto              stop     = xpp::async<void>();
  auto              draining = xpp::async<void>();
  auto              task =
    xpp::spawn_local([&]() -> Promise<http::Result<void>> {
      auto result   = co_await TcpListener::bind("127.0.0.1:0");
      auto listener = std::move(result).unwrap();
      bound.second.resolve(listener.local_addr().unwrap().port());
      auto app    = Router().route("POST /", [&](Request req) -> Promise<http::Result<Response>> {
        stop.second.resolve();
        auto bytes = co_await req.into_body().bytes();
        co_return std::move(bytes).map([](Bytes body) { return Response::ok(std::move(body)); });
      });
      auto signal = stop.first.then([&] { draining.second.resolve(); });
      co_return co_await http::serve(std::move(listener), std::move(app), std::move(signal));
    }).join();
  auto              client   = TcpStream::connect(loopback(bound.first.await())).await().unwrap();
  const char        start[]  = "POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 6\r\n\r\nabc";
  ASSERT_EQ(client.write(start, sizeof(start) - 1).await().unwrap(), sizeof(start) - 1);
  draining.first.await();
  ASSERT_EQ(client.write("def", 3).await().unwrap(), 3);
  auto reply = io::read_all(client).await().unwrap();
  EXPECT_TRUE(find_bytes(reply.as_span(), "Connection: close"));
  EXPECT_TRUE(find_bytes(reply.as_span(), "\r\n\r\nabcdef"));
  EXPECT_TRUE(task.await().is_ok());
}
#endif

} // namespace
} // namespace xpp
