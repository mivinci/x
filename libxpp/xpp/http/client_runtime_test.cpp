/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <chrono>
#include <cstring>
#include <future>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/http/client.h>
#include <xpp/pair.h>
#include <xpp/promise/combinators.h>
#include <xpp/runtime.h>

#include <x/base/time.h>
#include <x/http/server_private.h>
#ifdef X_HAS_HTTP3
#include <x/quic/test_cert.h>
#endif

namespace xpp {
namespace http {
namespace {

template <class T>
typename Promise<T>::ValueType wait_for(Promise<T> promise, const char *operation) {
  auto result = timeout(5000, std::move(promise)).await();
  if (!result) throw std::runtime_error(std::string("Timed out waiting for ") + operation);
  return std::move(result).unwrap();
}

class BlockedWorker {
public:
  explicit BlockedWorker(Executor worker) {
    auto entered = xpp::async<void>();
    worker.spawn(
      [](PromiseResolver<void> started, std::future<void> release) {
        started.resolve();
        EXPECT_EQ(release.wait_for(std::chrono::seconds(10)), std::future_status::ready);
      },
      std::move(entered.second), resume.get_future());
    wait_for(std::move(entered.first), "session owner to block");
  }

  ~BlockedWorker() {
    resume.set_value();
  }

private:
  std::promise<void> resume;
};

class ClientRuntimeTest : public ::testing::TestWithParam<xHttpVersion> {
protected:
  Client         client;
  EventLoop      loop;
  Own<WaitScope> scope;
  xHttpServer    server       = nullptr;
  xHttpServer    other_server = nullptr;
  xHttpRouteInfo route        = {};
#ifdef X_HAS_HTTP3
  quic_test::Certificate certificate;
#endif
  std::string              origin;
  std::vector<std::string> requests;
  int                      connections = 0;
  xHttpCtx                *held        = nullptr;

  xpp::Pair<Promise<void>, PromiseResolver<void>> closed = xpp::async<void>();

  void start(size_t streams = 2, size_t limit = 2, size_t connection_limit = 1,
             uint64_t timeout_ms = 15000) {
    auto builder = Client::builder();
    builder.max_connections(connection_limit)
      .max_connections_per_origin(connection_limit)
      .max_concurrent_streams(streams)
      .max_requests(limit)
      .idle_timeout(30000)
      .timeout(timeout_ms)
      .no_proxy("*");
#ifdef X_HAS_HTTP3
    if (GetParam() == xHttpVersion_H3) {
      ASSERT_TRUE(certificate.create());
      builder.http3_only().tls(String::from_utf8(certificate.cert).unwrap());
    }
#endif
    if (GetParam() == xHttpVersion_H2) builder.http2_prior_knowledge();
    auto built = builder.build();
    ASSERT_TRUE(built.is_ok()) << built.unwrap_err().to_string();
    client = std::move(built).unwrap();

    // Only the test thread drives the server and observes its streams.
    scope            = Own<WaitScope>(new WaitScope(loop));
    route.arg        = this;
    route.on_request = [](xHttpCtx *ctx, void *arg) {
      auto &test = *static_cast<ClientRuntimeTest *>(arg);
      EXPECT_STREQ(ctx->method, "GET");
      EXPECT_EQ(ctx->http_version, test.GetParam());
      test.requests.emplace_back(ctx->url);
      // The first client request stream is 1 on H2 and 0 on H3.
      auto *stream = static_cast<xHttpStream_ *>(ctx->internal_);
      if (stream->stream_id == (ctx->http_version == xHttpVersion_H3 ? 0 : 1)) ++test.connections;
      return 0;
    };
    route.on_done = [](xHttpCtx *ctx, void *arg) {
      if (!std::strcmp(ctx->url, "/hold")) {
        static_cast<ClientRuntimeTest *>(arg)->held = ctx;
        EXPECT_EQ(xHttpCtxWrite(ctx, "open", 4), xErrno_Ok);
      } else {
        EXPECT_EQ(xHttpCtxSend(ctx, ctx->url, std::strlen(ctx->url)), xErrno_Ok);
      }
    };
    route.on_close = [](xHttpCtx *ctx, void *arg) {
      auto &test = *static_cast<ClientRuntimeTest *>(arg);
      if (ctx == test.held) {
        test.held = nullptr;
        test.closed.second.resolve();
      }
    };
    listen(server, origin);
  }

  void listen(xHttpServer &listener, std::string &address) {
    xHttpServerConf conf = {};
    conf.router          = &route;
    conf.resolve = [](void *arg, xHttpCtx *) { return static_cast<const xHttpRouteInfo *>(arg); };
    listener     = xHttpServerCreate(&conf);
    ASSERT_NE(listener, nullptr);
    if (GetParam() == xHttpVersion_H2) {
      ASSERT_EQ(xHttpServerListen(listener, "127.0.0.1", 0), xErrno_Ok);
      address = "http://127.0.0.1:";
    }
#ifdef X_HAS_HTTP3
    else {
      xTlsConf tls = {};
      tls.cert     = certificate.cert;
      tls.key      = certificate.key;
      ASSERT_EQ(xHttpServerListenHttp3(listener, "127.0.0.1", 0, &tls), xErrno_Ok);
      address = "https://127.0.0.1:";
    }
#endif
    ASSERT_NE(xHttpServerPort(listener), 0);
    address += std::to_string(xHttpServerPort(listener));
  }

  void TearDown() override {
    xHttpServerDestroy(other_server);
    xHttpServerDestroy(server);
  }

  Promise<Result<Response>> get(Executor worker, const char *path,
                                PromiseResolver<void> submitted = {}) {
    return worker
      .spawn(
        [](const Client &copy, std::string url, PromiseResolver<void> ready) {
          auto pending = copy.get(url.c_str());
          ready.resolve();
          return pending;
        },
        client, origin + path, std::move(submitted))
      .join();
  }

  // Wait for get() to submit on the source, without waiting for the session owner.
  Promise<Result<Response>> submit(Executor source, const char *path) {
    auto submitted = xpp::async<void>();
    auto response  = get(source, path, std::move(submitted.second));
    wait_for(std::move(submitted.first), path);
    return response;
  }

  Response receive(Promise<Result<Response>> pending, const char *path) {
    auto result = wait_for(std::move(pending), path);
    if (result.is_err()) {
      ADD_FAILURE() << path << " " << result.unwrap_err().to_string();
      throw std::runtime_error("GET failed");
    }
    auto response = std::move(result).unwrap();
    EXPECT_EQ(response.status_code(), 200);
    EXPECT_EQ(response.version(), GetParam() == xHttpVersion_H3 ? Version::H3 : Version::H2);
    return response;
  }

  Response hold(Executor worker) {
    return receive(get(worker, "/hold"), "/hold");
  }

  void finish_hold(Response &response) {
    ASSERT_NE(held, nullptr);
    ASSERT_EQ(xHttpCtxEndStream(held), xErrno_Ok);
    auto body = wait_for(response.text(), "held body");
    ASSERT_TRUE(body.is_ok()) << body.unwrap_err().to_string();
    EXPECT_EQ(body.unwrap(), "open");
  }

  void expect_reply(Promise<Result<Response>> pending, const char *expected) {
    auto body = wait_for(receive(std::move(pending), expected).text(), expected);
    ASSERT_TRUE(body.is_ok()) << body.unwrap_err().to_string();
    EXPECT_EQ(body.unwrap(), expected);
  }
};

TEST_P(ClientRuntimeTest, SimultaneousColdRequestsShareOneConnection) {
  ASSERT_NO_FATAL_FAILURE(start());
  auto    runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  auto    workers = runtime.executors();
  // Neither loop can drive its first handshake until both get() calls have returned.
  auto submit_cold = [](const Client &copy, std::string url, std::promise<void> sent,
                        std::future<void> peer) {
    auto pending = copy.get(url.c_str());
    sent.set_value();
    EXPECT_EQ(peer.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    return pending;
  };
  std::promise<void> left, right;
  auto               first  = left.get_future();
  auto               second = right.get_future();
  auto a = workers[0].spawn(submit_cold, client, origin + "/a", std::move(left), std::move(second));
  auto b = workers[1].spawn(submit_cold, client, origin + "/b", std::move(right), std::move(first));
  expect_reply(a.join(), "/a");
  expect_reply(b.join(), "/b");
  EXPECT_EQ(requests.size(), 2u);
  EXPECT_EQ(connections, 1);
}

TEST_P(ClientRuntimeTest, OtherWorkerReusesConnectionAndDropsUnfinishedBody) {
  ASSERT_NO_FATAL_FAILURE(start());
  auto    runtime  = Runtime::builder().workers(2).build().expect("runtime setup");
  auto    workers  = runtime.executors();
  auto    response = hold(workers[0]);
  expect_reply(get(workers[1], "/fast"), "/fast");
  ASSERT_NE(held, nullptr);
  wait_for(workers[1].spawn([](Response) {}, std::move(response)).join(), "response drop");
  wait_for(std::move(closed.first), "server stream close");
  expect_reply(get(workers[1], "/next"), "/next");
  EXPECT_EQ(requests.size(), 3u);
  EXPECT_EQ(connections, 1);
}

TEST_P(ClientRuntimeTest, QueuedStreamCountsAgainstSharedRequestLimit) {
  ASSERT_NO_FATAL_FAILURE(start(1, 2));
  auto    runtime  = Runtime::builder().workers(2).build().expect("runtime setup");
  auto    workers  = runtime.executors();
  auto    response = hold(workers[0]);
  auto    queued   = submit(workers[1], "/queued");
  auto    excess   = wait_for(get(workers[0], "/excess"), "request limit rejection");
  ASSERT_TRUE(excess.is_err());
  EXPECT_TRUE(excess.unwrap_err().is_io()) << excess.unwrap_err().to_string();
  EXPECT_EQ(requests.size(), 1u);
  ASSERT_NO_FATAL_FAILURE(finish_hold(response));
  expect_reply(std::move(queued), "/queued");
  expect_reply(get(workers[0], "/again"), "/again");
  EXPECT_EQ(requests.size(), 3u);
  EXPECT_EQ(connections, 1);
}

TEST_P(ClientRuntimeTest, DropBeforeRemoteAcceptanceReturnsSharedRequestSlot) {
  ASSERT_NO_FATAL_FAILURE(start(1, 1));
  auto    runtime = Runtime::builder().workers(3).build().expect("runtime setup");
  auto    workers = runtime.executors();
  expect_reply(get(workers[0], "/warm"), "/warm");
  Promise<Result<Response>> replacement;
  {
    BlockedWorker owner(workers[0]);
    auto          drop = workers[1].spawn(
      [](const Client &copy, std::string base) {
        // Keep the actual send promise alive through the second admission attempt.
        auto pending = copy.get((base + "/dropped").c_str());
        return copy.get((base + "/excess").c_str());
      },
      client, origin);
    auto excess = wait_for(drop.join(), "request limit rejection");
    ASSERT_TRUE(excess.is_err());
    EXPECT_TRUE(excess.unwrap_err().is_io()) << excess.unwrap_err().to_string();
    replacement = submit(workers[2], "/replacement");
    EXPECT_EQ(requests.size(), 1u);
  }
  expect_reply(std::move(replacement), "/replacement");
  EXPECT_EQ(requests, (std::vector<std::string>{"/warm", "/replacement"}));
  EXPECT_EQ(connections, 1);
}

TEST_P(ClientRuntimeTest, DeadlineExpiresOnSourceBeforeRemoteAcceptance) {
  const uint64_t timeout_ms = 500;
  ASSERT_NO_FATAL_FAILURE(start(1, 1, 1, timeout_ms));
  auto    runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  auto    workers = runtime.executors();
  expect_reply(get(workers[0], "/warm"), "/warm");
  {
    BlockedWorker owner(workers[0]);
    auto          deadline = xMonoMs() + timeout_ms;
    auto          expired  = wait_for(get(workers[1], "/expired"), "source deadline");
    ASSERT_TRUE(expired.is_err());
    EXPECT_TRUE(expired.unwrap_err().is_timeout()) << expired.unwrap_err().to_string();
    EXPECT_GE(xMonoMs(), deadline);
    EXPECT_EQ(requests.size(), 1u);
  }
  expect_reply(get(workers[1], "/after-timeout"), "/after-timeout");
  EXPECT_EQ(requests, (std::vector<std::string>{"/warm", "/after-timeout"}));
  EXPECT_EQ(connections, 1);
}

TEST_P(ClientRuntimeTest, StaleSessionHintFallsBackOnceWhileLastStreamIsBusy) {
  ASSERT_NO_FATAL_FAILURE(start(1, 2, 2));
  auto    runtime = Runtime::builder().workers(3).build().expect("runtime setup");
  auto    workers = runtime.executors();
  expect_reply(get(workers[0], "/warm"), "/warm");
  Promise<Result<Response>> first, fallback;
  {
    // Both sources see the same available stream. Only the first transfer can claim it.
    BlockedWorker owner(workers[0]);
    first    = submit(workers[1], "/hold");
    fallback = submit(workers[2], "/fallback");
  }
  auto response = receive(std::move(first), "/hold");
  ASSERT_NE(held, nullptr);
  auto *stream = static_cast<xHttpStream_ *>(held->internal_);
  EXPECT_EQ(stream->stream_id, GetParam() == xHttpVersion_H3 ? 4 : 3);
  expect_reply(std::move(fallback), "/fallback");
  ASSERT_NO_FATAL_FAILURE(finish_hold(response));
  EXPECT_EQ(requests.size(), 3u);
  EXPECT_EQ(connections, 2);
}

TEST_P(ClientRuntimeTest, SeparateRuntimesHaveIndependentLimitsAndShutdown) {
  ASSERT_NO_FATAL_FAILURE(start(1, 1));
  auto    first    = Runtime::builder().workers(2).build().expect("runtime setup");
  auto    second   = Runtime::builder().workers(2).build().expect("runtime setup");
  auto    workers  = second.executors();
  auto    response = hold(first.executor());
  expect_reply(get(workers[0], "/independent"), "/independent");
  ASSERT_NE(held, nullptr);
  EXPECT_EQ(connections, 2);
  first.shutdown();
  EXPECT_TRUE(wait_for(response.text(), "shutdown of the held stream").is_err());
  expect_reply(get(workers[1], "/survives"), "/survives");
  EXPECT_EQ(requests.size(), 3u);
  EXPECT_EQ(connections, 2);
}

TEST_P(ClientRuntimeTest, FullSessionReclaimsAnIdleConnectionOnAnotherOrigin) {
  ASSERT_NO_FATAL_FAILURE(start(1, 2, 2));
  std::string other;
  ASSERT_NO_FATAL_FAILURE(listen(other_server, other));
  auto    runtime  = Runtime::builder().workers(3).build().expect("runtime setup");
  auto    workers  = runtime.executors();
  auto    response = hold(workers[0]);
  auto    warm =
    workers[1].spawn([](const Client &copy, std::string url) { return copy.get(url.c_str()); },
                     client, other + "/other");
  expect_reply(warm.join(), "/other");
  // Neither the held response nor the 30 s idle timer may gate this request.
  expect_reply(get(workers[2], "/fast"), "/fast");
  ASSERT_NE(held, nullptr);
  EXPECT_EQ(connections, 3);
  ASSERT_NO_FATAL_FAILURE(finish_hold(response));
}

INSTANTIATE_TEST_SUITE_P(H2, ClientRuntimeTest, ::testing::Values(xHttpVersion_H2));
#ifdef X_HAS_HTTP3
INSTANTIATE_TEST_SUITE_P(H3, ClientRuntimeTest, ::testing::Values(xHttpVersion_H3));
#endif

} // namespace
} // namespace http
} // namespace xpp
