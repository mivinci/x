/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <sys/socket.h>

#include <stdexcept>
#include <string>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/executor.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/net/tcp.h>

namespace {

using namespace xpp;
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

TEST(ServeTest, FullUploadQueueRejectsTheRequestWhileItsReaderIsAlive) {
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
  for (int i = 0; i < 257; ++i)
    chunks += "1\r\nx\r\n";
  chunks += "0\r\n\r\n";
  ASSERT_EQ(client.write(chunks.data(), chunks.size()).await(),
            static_cast<ssize_t>(chunks.size()));
  auto response = io::read_all(client).then(
    [](Vec<uint8_t> bytes) { return std::string(bytes.begin(), bytes.end()); });
  auto reply =
    xpp::race(std::move(response), after(2000).then([] { return std::string(); })).await();
  ASSERT_EQ(reply.find("HTTP/1.1 413 "), 0u);
  auto body = reader.bytes().await();
  EXPECT_TRUE(body.is_err() && body.unwrap_err().is_body());
  EXPECT_FALSE(pending.second.is_pending());
  EXPECT_TRUE(done.await().is_ok());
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
