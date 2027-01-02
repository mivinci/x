/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <cstdio>
#include <utility>

#include <xpp/arc.h>
#include <xpp/event.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/net/udp.h>
#include <xpp/promise/combinators.h>
#include <xpp/runtime.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/test.h>
#include <xpp/vec.h>

#ifdef X_HAS_HTTP3
#include <x/quic/test_cert.h>
#endif

namespace xpp {
namespace http {
namespace {

template <class T> typename Promise<T>::ValueType wait_for(Promise<T> promise) {
  return timeout(5000, std::move(promise)).await().expect("HTTP/3 worker timeout");
}

class Http3WorkersTest : public xpp::test::Fixture {
protected:
  EventLoop               loop;
  WaitScope               scope{loop};
  Runtime                 runtime  = Runtime::builder().workers(2).build().expect("runtime setup");
  Vec<Executor>           workers  = runtime.executors();
  net::TcpListener        listener = wait_for(net::TcpListener::bind("127.0.0.1:0")).unwrap();
  net::SocketAddr         address  = listener.local_addr().unwrap();
  sync::CancellationToken ready, stop, stopping, release;
  std::atomic<int>        factories{0};
  int                     notifications = 0;

  void tear_down() override {
    stop.cancel();
    release.cancel();
    runtime.shutdown();
  }

  task::JoinHandle<Result<void>> start(ServeOptions options, Router::HandlerFn handler = {}) {
    options.http3    = true;
    options.shutdown = stop.cancelled().then([this] { stopping.cancel(); });
    options.on_ready = [this] {
      EXPECT_EQ(factories.load(), 2);
      ++notifications;
      ready.cancel();
    };
    auto factory = [this, handler] {
      ++factories;
      auto owner = Executor::current();
      return Router().fallback([this, owner, handler](Request req) {
        EXPECT_TRUE(owner.is_current());
        if (handler) return handler(std::move(req));
        const char *tag = workers[0].is_current() ? "A" : "B";
        return resolve(Result<Response>(ok, Response::ok(tag)));
      });
    };
    return xpp::spawn_local([](Promise<Result<void>> service) { return service; },
                            serve(std::move(listener), workers, factory, std::move(options)));
  }

  void failed_start(ServeOptions options, Error::Kind kind) {
    auto result = wait_for(start(std::move(options)).join());
    ASSERT_FALSE(result);
    EXPECT_EQ(result.unwrap_err().kind(), kind);
    EXPECT_EQ(notifications, 0);
    EXPECT_TRUE(wait_for(net::TcpListener::bind(address)));
  }

#ifdef X_HAS_HTTP3
  quic_test::Certificate cert;

  task::JoinHandle<Result<void>> serve_tls(Router::HandlerFn handler = {}) {
    ServeOptions options;
    options.tls  = net::TlsConfig::server(cert.cert, cert.key);
    auto running = start(std::move(options), std::move(handler));
    wait_for(ready.cancelled());
    EXPECT_EQ(notifications, 1);
    return running;
  }

  void drain(task::JoinHandle<Result<void>> running) {
    stop.cancel();
    EXPECT_TRUE(wait_for(running.join()));
    EXPECT_TRUE(wait_for(net::TcpListener::bind(address)));
    EXPECT_TRUE(wait_for(net::UdpSocket::bind(address)));
  }

  String url(const char *path = "/") const {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "https://127.0.0.1:%u%s", static_cast<unsigned>(address.port()),
                  path);
    return String::from_utf8(buf).unwrap();
  }

  Client client(Version::Value protocol) const {
    auto builder = Client::builder();
    builder.tls(cert.cert).proxy("").timeout(5000).max_connections(1).max_connections_per_origin(1);
    if (protocol == Version::H3)
      builder.http3_only();
    else
      builder.http1_only();
    return builder.build().unwrap();
  }

  String read(Promise<Result<Response>> pending, Version::Value protocol) {
    auto result = wait_for(std::move(pending));
    if (!result) {
      ADD_FAILURE() << result.unwrap_err().to_string();
      return {};
    }
    EXPECT_EQ(result->version(), protocol);
    EXPECT_EQ(result->status_code(), 200);
    return wait_for(result->text()).unwrap();
  }
#endif
};

TEST_F(Http3WorkersTest, RequiresTlsBeforeLaunchingWorkers) {
  failed_start({}, Error::Kind::Protocol);
  EXPECT_EQ(factories.load(), 0);
}

#ifndef X_HAS_HTTP3
TEST_F(Http3WorkersTest, MissingBackendFailsBeforeLoadingCertificates) {
  ServeOptions options;
  options.tls = net::TlsConfig::server("unused.pem", "unused.key");
  failed_start(std::move(options), Error::Kind::Protocol);
}
#else
TEST_F(Http3WorkersTest, IndependentSessionsRotateAndStreamsStayWithTheirOwner) {
  ASSERT_TRUE(cert.create());
  auto running = serve_tls();
  // Each pool has one connection slot, even during a multiplexed burst.
  auto a      = client(Version::H3);
  auto b      = client(Version::H3);
  auto first  = read(a.get(url()), Version::H3);
  auto second = read(b.get(url()), Version::H3);
  EXPECT_NE(first, second);
  Vec<Promise<Result<Response>>> responses;
  for (int i = 0; i < 4; ++i)
    responses.push(a.get(url()));
  for (auto &response : responses)
    EXPECT_EQ(read(std::move(response), Version::H3), first);
  drain(std::move(running));
}

TEST_F(Http3WorkersTest, HttpsWorkersAdvertiseTheSharedUdpPort) {
  ASSERT_TRUE(cert.create());
  auto running = serve_tls();
  char advertised[32];
  std::snprintf(advertised, sizeof(advertised), "h3=\":%u\"",
                static_cast<unsigned>(address.port()));
  String tags;
  for (int i = 0; i < 2; ++i) {
    auto h1       = client(Version::H1);
    auto response = wait_for(h1.get(url()));
    ASSERT_TRUE(response);
    EXPECT_EQ(response->version(), Version::H1);
    ASSERT_TRUE(response->header("alt-svc"));
    EXPECT_EQ(response->header("alt-svc").unwrap(), advertised);
    tags.push_str(wait_for(response->text()).unwrap());
  }
  EXPECT_TRUE(tags == "AB" || tags == "BA");
  drain(std::move(running));
}

TEST_F(Http3WorkersTest, DrainsHeldH3AndH1WhileOtherStreamsCanFinish) {
  ASSERT_TRUE(cert.create());
  auto                    held = Arc<std::atomic<int>>::make(0);
  sync::CancellationToken started;
  auto                    running = serve_tls([this, held, started](Request request) {
    if (request.url() != "/hold") return resolve(Result<Response>(ok, Response::ok("fast")));
    if (++(*held) == 2) started.cancel();
    return release.cancelled().then([] { return Result<Response>(ok, Response::ok("drained")); });
  });
  auto                    h3      = client(Version::H3);
  auto                    h1      = client(Version::H1);
  auto                    a       = h3.get(url("/hold"));
  auto                    b       = h1.get(url("/hold"));
  wait_for(started.cancelled());
  EXPECT_EQ(read(h3.get(url()), Version::H3), "fast");
  stop.cancel();
  wait_for(stopping.cancelled());
  EXPECT_FALSE(running.is_finished());
  release.cancel();
  EXPECT_EQ(read(std::move(a), Version::H3), "drained");
  EXPECT_EQ(read(std::move(b), Version::H1), "drained");
  drain(std::move(running));
}

TEST_F(Http3WorkersTest, UdpConflictRollsBackTheTcpListener) {
  auto         blocker = wait_for(net::UdpSocket::bind(address)).unwrap();
  ServeOptions options;
  options.tls = net::TlsConfig::server("unused.pem", "unused.key");
  failed_start(std::move(options), Error::Kind::Io);
  EXPECT_EQ(factories.load(), 0);
  EXPECT_FALSE(wait_for(net::UdpSocket::bind(address)));
  blocker = net::UdpSocket();
  EXPECT_TRUE(wait_for(net::UdpSocket::bind(address)));
}

TEST_F(Http3WorkersTest, WorkerTlsFailureReleasesBothPorts) {
  ServeOptions options;
  options.tls = net::TlsConfig::server("missing-cert.pem", "missing-key.pem");
  failed_start(std::move(options), Error::Kind::Tls);
  EXPECT_TRUE(wait_for(net::UdpSocket::bind(address)));
}
#endif

} // namespace
} // namespace http
} // namespace xpp
