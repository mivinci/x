/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <sys/socket.h>

#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/executor.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/net/tcp.h>

namespace {

using namespace xpp;
using http::Body;
using http::Client;
using http::Request;
using http::Response;
using http::Router;
using net::TcpListener;
using net::TcpStream;

std::string url(uint16_t port, const char *path = "/") {
  return "http://127.0.0.1:" + std::to_string(port) + path;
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
    auto text = std::string("GET /api/users/") + id +
                " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    ASSERT_EQ(client.write(text.data(), text.size()).await(), static_cast<ssize_t>(text.size()));
  };
  request(first, "a");
  request(second, "b");
  loop.run(RunMode::NoWait);
  EXPECT_EQ(calls, 0);

  auto done = xpp::spawn(std::move(running));
  auto a    = io::read_all(first).await();
  auto b    = io::read_all(second).await();
  EXPECT_NE(std::string(a.begin(), a.end()).find("\r\n\r\na"), std::string::npos);
  EXPECT_NE(std::string(b.begin(), b.end()).find("\r\n\r\nb"), std::string::npos);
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
  auto done   = xpp::spawn(http::serve(std::move(listener), std::move(app), std::move(stop.first)));
  auto client = TcpStream::connect(addr).await().unwrap();
  const char headers[] = "POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\n";
  ASSERT_EQ(client.write(headers, sizeof(headers) - 1).await(), sizeof(headers) - 1);
  std::string first;
  while (first.find("\r\n\r\n") == std::string::npos) {
    char buf[256];
    auto n = client.read(buf, sizeof(buf)).await();
    ASSERT_GT(n, 0);
    first.append(buf, static_cast<size_t>(n));
  }
  ASSERT_EQ(first.find("HTTP/1.1 405 "), 0u);
  const char tail[] = "bodyGET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
  ASSERT_EQ(client.write(tail, sizeof(tail) - 1).await(), sizeof(tail) - 1);
  auto        bytes = io::read_all(client).await();
  std::string reply(bytes.begin(), bytes.end());
  EXPECT_EQ(reply.find("HTTP/1.1 200 "), 0u);
  EXPECT_NE(reply.find("\r\n\r\nnext"), std::string::npos);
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
                   .then([&](ssize_t n) {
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
    auto target = url(server.port());
    auto empty  = client.get(target.c_str()).await().unwrap();
    EXPECT_TRUE(empty.bytes().await().unwrap().empty());
    auto with_body =
      Request::builder().method(http::Method::Get).url(target.c_str()).body("abcdef").unwrap();
    auto response = client.send(std::move(with_body)).await().unwrap();
    EXPECT_EQ(response.text().await().unwrap(), "bcdef");
    auto pipe = sync::mpsc::channel<Bytes>(1);
    pipe.first.try_send(Bytes::from("abc")).unwrap();
    pipe.first.close();
    auto streamed = Request::builder()
                      .method(http::Method::Get)
                      .url(target.c_str())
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
  auto done   = xpp::spawn(http::serve(std::move(listener), std::move(app), std::move(stop.first)));
  auto client = TcpStream::connect(addr).await().unwrap();
  const char headers[] = "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n";
  ASSERT_EQ(client.write(headers, sizeof(headers) - 1).await(), sizeof(headers) - 1);
  started.first.await();
  stop.second.resolve();
  xpp::spawn([] {}).await(); // Process shutdown while the upload is still active.

  // One-byte chunks keep the number of body callbacks independent of TCP read boundaries.
  std::string chunks;
  for (int i = 0; i < 1024; ++i)
    chunks += "1\r\nx\r\n";
  chunks += "1\r\nz\r\n0\r\n\r\n";
  ASSERT_EQ(client.write(chunks.data(), chunks.size()).await(),
            static_cast<ssize_t>(chunks.size()));
  loop.run(RunMode::NoWait);
  auto contents = xpp::race(reader.bytes().then([](http::Result<Bytes> result) {
                    if (result.is_err()) return std::string();
                    auto bytes = std::move(result).unwrap();
                    return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
                  }),
                            after(2000).then([] { return std::string(); }))
                    .await();
  ASSERT_EQ(contents, std::string(1024, 'x') + "z");
  pending.second.resolve(http::Result<Response>(xpp::ok, Response::ok("accepted")));
  auto response = io::read_all(client).then(
    [](Vec<uint8_t> bytes) { return std::string(bytes.begin(), bytes.end()); });
  auto reply =
    xpp::race(std::move(response), after(2000).then([] { return std::string(); })).await();
  ASSERT_EQ(reply.find("HTTP/1.1 200 "), 0u);
  EXPECT_NE(reply.find("\r\n\r\naccepted"), std::string::npos);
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
    auto        addr    = "127.0.0.1:" + std::to_string(server.port());
    auto        client  = TcpStream::connect(addr.c_str()).await().unwrap();
    std::string text = "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n";
    for (int i = 0; i < 512; ++i)
      text += "1\r\na\r\n";
    text += "0\r\n\r\nGET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    ASSERT_EQ(client.write(text.data(), text.size()).await(), static_cast<ssize_t>(text.size()));
    started.first.await();
    loop.run(RunMode::NoWait);
    if (close_server) {
      server    = http::Server();
      auto body = reader.bytes().await();
      ASSERT_TRUE(body.is_err());
      EXPECT_TRUE(body.unwrap_err().is_body());
    } else {
      reader        = Body();
      auto response = io::read_all(client).then(
        [](Vec<uint8_t> bytes) { return std::string(bytes.begin(), bytes.end()); });
      auto replies =
        xpp::race(std::move(response), after(2000).then([] { return std::string(); })).await();
      EXPECT_NE(replies.find("earlyHTTP/1.1 200"), std::string::npos);
      EXPECT_NE(replies.find("\r\n\r\nnext"), std::string::npos);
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
  auto done    = xpp::spawn(http::serve(std::move(listener), std::move(app), std::move(stop.first))
                              .then([&](http::Result<void> result) {
                             drained = true;
                             return result.is_ok();
                           }));
  auto client  = Client::builder().timeout(3000).build().unwrap();
  chunks.first.try_send(Bytes::from("first")).unwrap();
  auto response = client.get(url(addr.port()).c_str()).await().unwrap();
  stop.second.resolve();
  xpp::spawn([] {}).await();
  EXPECT_FALSE(drained);
  auto replacement = TcpListener::bind(addr).await();
  EXPECT_TRUE(replacement.is_ok());
  chunks.first.try_send(Bytes::from("-last")).unwrap();
  chunks.first.close();
  EXPECT_EQ(response.text().await().unwrap(), "first-last");
  EXPECT_TRUE(done.await());
}

TEST(ServeTest, PausedHttp2DownloadPreservesEveryByteWhileAnotherStreamRuns) {
  EventLoop   loop;
  WaitScope   scope(loop);
  std::string payload(5 * 1024 * 1024 + 1, '\0');
  for (size_t i = 0; i < payload.size(); ++i)
    payload[i] = static_cast<char>((i + i / 4096 + i / 1048576) % 251);
  const auto data = Bytes::copy(payload.data(), payload.size());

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
  auto warmup = client.get(url(server.port()).c_str()).await().unwrap();
  ASSERT_EQ(warmup.text().await().unwrap(), "ready");
  auto target = url(server.port(), "/data");
  auto slow   = client.get(target.c_str());
  auto fast   = client.get(target.c_str());
  // Leave the first channel full while curl dispatches DATA for both streams.
  for (auto *download : {&fast, &slow}) {
    auto response = download->await();
    ASSERT_TRUE(response.is_ok());
    auto   body   = response.unwrap().into_body();
    size_t offset = 0;
    char   chunk[8192];
    for (;;) {
      auto n = body.read(chunk, sizeof(chunk)).await();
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
    auto     target = url(server.port());
    auto     pipe   = sync::mpsc::channel<Bytes>(2);
    unsigned drains = 0;
    auto     upload =
      client.post(target.c_str(), Body::from_channel(std::move(pipe.second), [&] { ++drains; }));
    // The first request must reach the server before the producer sends
    // anything. A second request must finish while the upload is paused.
    ASSERT_TRUE(
      xpp::race(std::move(started.first), after(2000).then([] { return false; })).await());
    auto other = client.get(target.c_str()).await();
    ASSERT_TRUE(other.is_ok());
    EXPECT_EQ(other.unwrap().text().await().unwrap(), "ready");
    const std::string payload(256 * 1024 + 3, '\0');
    std::thread       producer([&] {
      pipe.first.send(Bytes::from("a")).await();
      for (unsigned i = 0; i < 65; ++i)
        pipe.first.send(Bytes()).await();
      pipe.first.send(Bytes::copy(payload.data(), payload.size())).await();
      pipe.first.send(Bytes::from("z")).await();
      pipe.first.close();
    });
    auto              response = upload.await();
    producer.join();
    ASSERT_TRUE(response.is_ok());
    auto bytes = response.unwrap().bytes().await().unwrap();
    EXPECT_EQ(std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size()),
              "a" + payload + "z");
    EXPECT_EQ(drains, 68u);
    auto empty = sync::mpsc::channel<Bytes>(1);
    empty.first.close();
    auto reply = client.post(target.c_str(), Body::from_channel(std::move(empty.second))).await();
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
  auto target  = url(server.port());
  auto pipe    = sync::mpsc::channel<Bytes>(1);
  auto upload  = client.post(target.c_str(), Body::from_channel(std::move(pipe.second)));
  xpp::spawn([] {}).await();
  std::thread cancel([&] { upload = {}; });
  cancel.join();
  auto other = client.get(target.c_str()).await();
  ASSERT_TRUE(other.is_ok());
  EXPECT_EQ(other.unwrap().text().await().unwrap(), "ok");
  EXPECT_EQ(pipe.first.try_send(Bytes()).unwrap_err().kind,
            sync::mpsc::TrySendError<Bytes>::Closed);

  auto short_lived = Client::builder().timeout(100).build().unwrap();
  pipe             = sync::mpsc::channel<Bytes>(1);
  auto timed = short_lived.post(target.c_str(), Body::from_channel(std::move(pipe.second))).await();
  ASSERT_TRUE(timed.is_err());
  EXPECT_TRUE(timed.unwrap_err().is_timeout());
  EXPECT_EQ(pipe.first.try_send(Bytes()).unwrap_err().kind,
            sync::mpsc::TrySendError<Bytes>::Closed);
}

TEST(UploadTest, LosingARaceBeforeTheFirstReadReleasesABlockedProducer) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto      client   = Client::builder().timeout(3000).build().unwrap();
  auto      pipe     = sync::mpsc::channel<Bytes>(1);
  pipe.first.try_send(Bytes::from("first")).unwrap();
  auto     blocked  = xpp::spawn(pipe.first.send(Bytes::from("second")));
  unsigned drains   = 0;
  auto     input    = Body::from_channel(std::move(pipe.second), [&] { ++drains; });
  auto     target   = url(listener.local_addr().unwrap().port());
  auto     response = client.post(target.c_str(), std::move(input));
  auto     cancelled =
    xpp::race(response.then([](http::Result<Response>) { return false; }), xpp::resolve(true))
      .await();
  ASSERT_TRUE(cancelled);
  EXPECT_TRUE(
    xpp::race(blocked.then([] { return true; }), after(1000).then([] { return false; })).await());
  EXPECT_EQ(drains, 0u);
  EXPECT_EQ(pipe.first.try_send(Bytes()).unwrap_err().kind,
            sync::mpsc::TrySendError<Bytes>::Closed);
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
  auto target   = url(server.port());
  auto client   = Client::builder().timeout(2000).build().unwrap();
  auto pipe     = sync::mpsc::channel<Bytes>(1);
  auto rejected = client.post(target.c_str(), Body::from_channel(std::move(pipe.second))).await();
  ASSERT_TRUE(rejected.is_err());
  ASSERT_TRUE(rejected.unwrap_err().is_status_error());
  EXPECT_EQ(rejected.unwrap_err().status().unwrap(), http::StatusCode::MethodNotAllowed);
  EXPECT_EQ(pipe.first.try_send(Bytes()).unwrap_err().kind,
            sync::mpsc::TrySendError<Bytes>::Closed);

  pipe = sync::mpsc::channel<Bytes>(1);
  pipe.first.try_send(Bytes::from("start")).unwrap();
  auto body   = Body::from_channel(std::move(pipe.second), [&] { client = Client(); });
  auto result = client.put(target.c_str(), std::move(body)).await();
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
    auto target        = url(listener.local_addr().unwrap().port());
    upload             = client.post(target.c_str(), Body::from_channel(std::move(pipe.second)));
    xpp::spawn([] {}).await();
  }
  EXPECT_THROW(upload.await(), TaskCancelled);
  EXPECT_EQ(pipe.first.try_send(Bytes()).unwrap_err().kind,
            sync::mpsc::TrySendError<Bytes>::Closed);
}

TEST(UploadTest, ReportsSourceErrorsAndRejectsConflictingFraming) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto      target   = url(listener.local_addr().unwrap().port());
  auto      client   = Client::builder().timeout(1000).build().unwrap();
  auto      pipe     = sync::mpsc::channel<Bytes>(1);
  auto      error    = Arc<Option<http::Error>>::make();
  *error = some(http::Error(http::Error::Kind::Body, String::from_utf8("interrupted").unwrap()));
  pipe.first.close();
  auto failed =
    client.post(target.c_str(), Body::from_channel(std::move(pipe.second), {}, error)).await();
  ASSERT_TRUE(failed.is_err());
  EXPECT_TRUE(failed.unwrap_err().is_body());
  pipe     = sync::mpsc::channel<Bytes>(1);
  auto req = Request::builder()
               .method(http::Method::Post)
               .url(target.c_str())
               .header("content-LENGTH", "1")
               .body(Body::from_channel(std::move(pipe.second)))
               .unwrap();
  EXPECT_TRUE(client.send(std::move(req)).await().unwrap_err().is_body());
  client = Client::builder().header("Transfer-Encoding", "chunked").build().unwrap();
  pipe   = sync::mpsc::channel<Bytes>(1);
  EXPECT_TRUE(client.post(target.c_str(), Body::from_channel(std::move(pipe.second)))
                .await()
                .unwrap_err()
                .is_body());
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
    client.post(url(server.port()).c_str(), Body::from_channel(std::move(pipe.second))).await();
  ASSERT_TRUE(response.is_err());
  EXPECT_TRUE(response.unwrap_err().is_body());
  EXPECT_EQ(replays, 0);
}

TEST(ServeTest, ShutdownWaitsForBufferedWritesToASlowClient) {
  EventLoop   loop;
  WaitScope   scope(loop);
  auto        listener = TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto        addr     = listener.local_addr().unwrap();
  auto        stop     = xpp::async<void>();
  auto        draining = xpp::async<void>();
  auto        signal   = stop.first.then([&] { draining.second.resolve(); });
  std::string payload(5 * 1024 * 1024, 'a');
  payload.back() = 'z';
  auto app       = Router().route("/", [&](Request) {
    stop.second.resolve();
    return Response::ok(Bytes::copy(payload.data(), payload.size()));
  });
  bool finished  = false;
  auto done      = xpp::spawn(http::serve(std::move(listener), std::move(app), std::move(signal))
                                .then([&](http::Result<void> result) {
                             finished = true;
                             return result.is_ok();
                           }));
  auto client    = TcpStream::connect(addr).await().unwrap();
  int  window    = 65536;
  ASSERT_EQ(setsockopt(client.fd(), SOL_SOCKET, SO_RCVBUF, &window, sizeof(window)), 0);
  const std::string request = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
  ASSERT_EQ(client.write(request.data(), request.size()).await(),
            static_cast<ssize_t>(request.size()));
  draining.first.await();
  EXPECT_FALSE(finished);
  auto        bytes = io::read_all(client).await();
  std::string response(bytes.begin(), bytes.end());
  auto        split = response.find("\r\n\r\n");
  ASSERT_NE(split, std::string::npos);
  EXPECT_EQ(response.compare(split + 4, std::string::npos, payload), 0);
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
  auto      response = client.get(url(addr.port()).c_str());
  auto      serving  = http::serve(std::move(listener), std::move(app));
  auto      entered =
    xpp::race(serving.then([](http::Result<void>) { return false; }),
              started.first.then([] { return true; }), after(3000).then([] { return false; }))
      .await();
  ASSERT_TRUE(entered);
  xpp::spawn([] {}).await();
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
  auto      address = "127.0.0.1:" + std::to_string(server.port());
  EXPECT_TRUE(TcpListener::bind(address.c_str()).await().is_ok());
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
  auto done = xpp::spawn(http::serve(std::move(listener), std::move(app), std::move(stop.first)));
  {
    auto       client = TcpStream::connect(addr).await().unwrap();
    const char text[] = "POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nab";
    ASSERT_EQ(client.write(text, sizeof(text) - 1).await(), sizeof(text) - 1);
    started.first.await();
  }
  EXPECT_TRUE(
    xpp::race(std::move(interrupted.first), after(2000).then([] { return false; })).await());
  EXPECT_FALSE(pending.second.is_pending());
  stop.second.resolve();
  EXPECT_TRUE(done.await().is_ok());
}

TEST(ServeTest, RuntimeRunsTheServerAndAcceptsACrossThreadShutdownSignal) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      bound = xpp::async<uint16_t>();
  auto      stop  = xpp::async<void>();
  Runtime   runtime(2);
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
  auto      port =
    xpp::race(std::move(bound.first), after(3000).then([] { return uint16_t{}; })).await();
  ASSERT_GT(port, 0);
  auto client   = Client::builder().timeout(3000).build().unwrap();
  auto response = client.get(url(port).c_str()).await().unwrap();
  EXPECT_EQ(response.text().await().unwrap(), "worker");
  stop.second.resolve();
  EXPECT_TRUE(task.join().await().is_ok());
}

TEST(ServeTest, ExecutorAbortAndRuntimeShutdownReleaseTheListenerOnItsOwner) {
  for (bool abort : {true, false}) {
    auto    started = xpp::async<net::SocketAddr>();
    Runtime runtime(1);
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
  Runtime runtime(1);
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
  auto              task     = xpp::spawn([&]() -> Promise<http::Result<void>> {
    auto result   = co_await TcpListener::bind("127.0.0.1:0");
    auto listener = std::move(result).unwrap();
    bound.second.resolve(listener.local_addr().unwrap().port());
    auto app = Router().route("POST /", [&](Request req) -> Promise<http::Result<Response>> {
      stop.second.resolve();
      auto bytes = co_await req.into_body().bytes();
      co_return std::move(bytes).map([](Bytes body) { return Response::ok(std::move(body)); });
    });
    auto signal = stop.first.then([&] { draining.second.resolve(); });
    co_return co_await http::serve(std::move(listener), std::move(app), std::move(signal));
  });
  auto              addr     = "127.0.0.1:" + std::to_string(bound.first.await());
  auto              client   = TcpStream::connect(addr.c_str()).await().unwrap();
  const std::string start    = "POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 6\r\n\r\nabc";
  ASSERT_EQ(client.write(start.data(), start.size()).await(), static_cast<ssize_t>(start.size()));
  draining.first.await();
  ASSERT_EQ(client.write("def", 3).await(), 3);
  auto        response = io::read_all(client).await();
  std::string reply(response.begin(), response.end());
  EXPECT_NE(reply.find("Connection: close"), std::string::npos);
  EXPECT_NE(reply.find("\r\n\r\nabcdef"), std::string::npos);
  EXPECT_TRUE(task.await().is_ok());
}
#endif

} // namespace
