/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/grpc/channel.h>
#include <xpp/grpc/server.h>
#include <xpp/grpc/test/message.h>
#include <xpp/http/client.h>
#include <xpp/http/error.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/router.h>
#include <xpp/http/server.h>
#include <xpp/http/test/server.h>
#include <xpp/io/error.h>
#include <xpp/net/addr.h>
#include <xpp/net/tcp.h>
#include <xpp/net/tls.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/service/group.h>
#include <xpp/string.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/task/scope.h>

namespace xpp {
namespace {

http::ServeOptions serving(ServiceContext service) {
  http::ServeOptions options;
  options.on_ready = [service] { service.ready(); };
  options.shutdown = service.shutdown();
  return options;
}

class ServiceLifecycle : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_TRUE(web && rpc);
    web_addr = web->local_addr().expect("bound HTTP listener");
    rpc_addr = rpc->local_addr().expect("bound gRPC listener");
  }

  void expect_ports_released() {
    EXPECT_TRUE(net::TcpListener::bind(web_addr).await());
    EXPECT_TRUE(net::TcpListener::bind(rpc_addr).await());
  }

  EventLoop                    loop;
  WaitScope                    wait{loop};
  io::Result<net::TcpListener> web      = net::TcpListener::bind("127.0.0.1:0").await();
  io::Result<net::TcpListener> rpc      = net::TcpListener::bind("127.0.0.1:0").await();
  net::SocketAddr              web_addr = net::SocketAddr::unspecified();
  net::SocketAddr              rpc_addr = net::SocketAddr::unspecified();
};

TEST_F(ServiceLifecycle, HttpAndRpcDrainBeforeTheGroupReleasesTheirPorts) {
  using Message = grpc::test::Message;
  auto client   = http::Client::builder().proxy("").build();
  auto builder  = http::Client::builder();
  builder.proxy("");
  auto channel =
    grpc::Channel::connect(http::test::url_for(rpc_addr.port(), ""), std::move(builder));
  ASSERT_TRUE(client && channel);

  sync::CancellationToken   ready, web_started, rpc_started, release;
  ServiceGroup<http::Error> services;
  services.on_ready([&] { ready.cancel(); });
  services.add([&](ServiceContext service) {
    return http::serve(
      std::move(*web),
      [&] {
        http::Router router;
        router.route("/", [&](http::Request) {
          web_started.cancel();
          return release.cancelled().then(
            [] { return http::Result<http::Response>(ok, http::Response::ok("web")); });
        });
        return router;
      },
      serving(service));
  });
  services.add([&](ServiceContext service) {
    grpc::Server server;
    server.method<Message, Message, false, false>("/pkg.Echo/Ping", [&](Message request) {
      rpc_started.cancel();
      return release.cancelled().then([request] { return request; });
    });
    return grpc::serve(std::move(*rpc), std::move(server), serving(service));
  });
  // Neither request can complete until the background service observes the
  // stop request. The stop request itself requires both handlers to be active.
  services.add([&](ServiceContext service) {
    service.ready();
    return service.shutdown().then([&] {
      release.cancel();
      return http::Result<void>(ok);
    });
  });

  bool http_done = false, rpc_done = false;
  auto requests = ready.cancelled().then([&] {
    auto get = client->get(http::test::url_for(web_addr.port()))
                 .and_then([](http::Response res) { return res.text(); })
                 .then([&](http::Result<String> body) { http_done = body && *body == "web"; });
    auto call = channel->unary<Message>("/pkg.Echo/Ping", Message{Bytes::from("rpc")})
                  .then([&](grpc::Result<Message> reply) {
                    rpc_done = reply && reply->data == Bytes::from("rpc");
                  });
    return all(std::move(get), std::move(call));
  });
  auto shutdown = all(web_started.cancelled(), rpc_started.cancelled());
  auto result   = task::scope_for(5000, [&](task::Scope scope) {
                  scope.spawn_local([&] { return std::move(requests); }).detach();
                  return std::move(services).run(std::move(shutdown), 2000);
                }).await();
  ASSERT_TRUE(result);
  EXPECT_TRUE(result.expect("service group finished"));
  EXPECT_TRUE(http_done);
  EXPECT_TRUE(rpc_done);
  expect_ports_released();
}

TEST_F(ServiceLifecycle, RpcStartupFailureRollsBackHttpAndBackgroundService) {
  sync::CancellationToken   web_ready, background_ready, web_drained;
  bool                      web_stopped = false, background_done = false;
  ServiceGroup<http::Error> services;
  services.on_ready([] { ADD_FAILURE() << "group announced readiness during partial startup"; });
  services.add([&](ServiceContext service) {
    http::ServeOptions options;
    options.on_ready = [&, service] {
      service.ready();
      web_ready.cancel();
    };
    options.shutdown = service.shutdown().then([&] { web_stopped = true; });
    return http::serve(
             std::move(*web), [] { return http::Router(); }, std::move(options))
      .then([&](http::Result<void> status) {
        EXPECT_TRUE(status);
        web_drained.cancel();
        return status;
      });
  });
  services.add([&](ServiceContext service) {
    service.ready();
    background_ready.cancel();
    return all(service.shutdown(), web_drained.cancelled()).then([&] {
      background_done = true;
      return http::Result<void>(ok);
    });
  });
  services.add([&](ServiceContext service) {
    // Fail in the gRPC worker only after both siblings are running.
    return all(web_ready.cancelled(), background_ready.cancelled()).then([&, service] {
      EXPECT_FALSE(service.stopping());
      auto options = serving(service);
      options.tls  = net::TlsConfig::server(nullptr, nullptr);
      return grpc::serve(std::move(*rpc), grpc::Server(), std::move(options));
    });
  });

  auto watchdog =
    after(5000).then([] { ADD_FAILURE() << "startup failure did not stop the group"; });
  auto result = std::move(services).run(std::move(watchdog), 2000).await();
  EXPECT_TRUE(web_stopped);
  EXPECT_TRUE(web_drained.is_cancelled());
  EXPECT_TRUE(background_done);
  expect_ports_released();
  ASSERT_TRUE(result.is_err());
  const auto &failure = result.unwrap_err();
  ASSERT_EQ(failure.kind, ServiceGroupErrorKind::Service);
  XPP_IF_SOME(cause, failure.cause) {
    EXPECT_EQ(cause->kind(), http::Error::Kind::Tls);
    return;
  }
  FAIL() << "missing gRPC startup error";
}

} // namespace
} // namespace xpp
