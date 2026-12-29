/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "channel.h"

#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/grpc/server.h>
#include <xpp/grpc/status.h>
#include <xpp/grpc/test/message.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/http/test/server.h>
#include <xpp/net/tcp.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sync/notify.h>
#include <xpp/task/join.h>
#include <xpp/task/scope.h>

namespace xpp {
namespace grpc {
namespace {

using test::Message;
constexpr char kEcho[] = "/pkg.Echo/Ping";

TEST(GrpcChannel, WorkerCopiesIsolateCancellationAndStayReusable) {
  EventLoop loop;
  WaitScope wait(loop);
  auto      bound = net::TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(bound);
  auto addr = bound->local_addr();
  ASSERT_TRUE(addr);
  http::ClientBuilder builder;
  builder.proxy("").max_connections(1);
  auto channel =
    Channel::connect(http::test::url_for(addr.unwrap().port(), ""), std::move(builder));
  ASSERT_TRUE(channel);

  // Only the standalone server loop counts arrivals. Hold both echoes until cancellation returns.
  int                     entered = 0;
  sync::CancellationToken cancel, release;
  Server                  server;
  server.method<Message, Message, false, false>(kEcho, [&](Message request) {
    if (++entered == 3) cancel.cancel();
    return release.cancelled().then([request] { return request; });
  });

  auto    runtime = Runtime::builder().workers(3).build().expect("runtime setup");
  auto    workers = runtime.executors();
  auto    call    = [](Channel copy, const char *tag, CallOptions options) {
    return copy.unary<Message>(kEcho, Message{Bytes::from(tag)}, std::move(options));
  };
  auto echo = [&](const Executor &worker, const char *tag) {
    return worker.spawn(call, channel.unwrap(), tag, CallOptions{})
      .join()
      .then([&release, tag](Result<Message> reply) {
        if (!reply) release.cancel();
        ASSERT_TRUE(reply) << tag << " " << reply.unwrap_err().message();
        EXPECT_EQ(reply->data, Bytes::from(tag));
      });
  };

  sync::Notify       ready;
  http::ServeOptions options;
  options.on_ready = [&] { ready.notify_one(); };
  options.shutdown =
    ready.notified()
      .then([&] {
        CallOptions cancellable;
        cancellable.cancellation = cancel;
        auto pending   = workers[2].spawn(call, channel.unwrap(), "cancel", std::move(cancellable));
        auto cancelled = pending.join().then([&](Result<Message> reply) {
          release.cancel();
          EXPECT_EQ(entered, 3);
          ASSERT_TRUE(reply.is_err());
          EXPECT_EQ(reply.unwrap_err().code(), Code::Cancelled);
        });
        return all(echo(workers[0], "left"), echo(workers[1], "right"), std::move(cancelled));
      })
      .then([&] { return echo(workers[2], "after"); });

  auto done =
    task::scope_for(5000, [&](task::Scope) {
      return grpc::serve(std::move(bound).unwrap(), std::move(server), std::move(options));
    }).await();
  ASSERT_TRUE(done) << "Timed out after " << entered << " requests reached the server";
  EXPECT_TRUE(done.unwrap()) << done.unwrap().unwrap_err().to_string();
  EXPECT_EQ(entered, 4);
}

} // namespace
} // namespace grpc
} // namespace xpp
