/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/compiler.h>
#include <xpp/grpc.h>
#include <xpp/grpc/test/message.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/http/test/server.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/stream.h>
#include <xpp/sync/mpsc.h>
#include <xpp/task/budget.h>
#include <xpp/task/join.h>
#include <xpp/task/scope.h>

#if XPP_HAS_COROUTINES
namespace xpp {
namespace grpc {
namespace {

using test::Message;

template <class Client> void exchange_on_workers(Server &rpc, Client client) {
  auto    runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  auto    peer = runtime.executor();
  runtime.block_on([&]() -> Promise<void> {
    EXPECT_FALSE(peer.is_current());
    http::test::Server  server([&](http::ServerBuilder &b) { b.router(rpc.router()); });
    http::ClientBuilder builder;
    builder.proxy("").timeout(5000);
    auto channel = Channel::connect(server.url(), std::move(builder));
    EXPECT_TRUE(channel) << channel.unwrap_err().message();
    if (channel) co_await peer.spawn(std::move(client), std::move(channel).unwrap());
  });
}

TEST(GrpcCoroutine, CapturedHandlerBorrowsRequestAndContextAcrossChildJoin) {
  Server rpc;
  rpc.method<Message, Message, false, false>(
    "/pkg.Echo/Get",
    [tag = Bytes::from("handler")](Context &ctx, const Message &request) -> Promise<Message> {
      auto child = ctx.scope().spawn_local([] { return Bytes::from("joined"); });
      auto value = co_await child.join();
      EXPECT_TRUE(ctx.headers().insert_bin("x-child-bin", std::move(value)));
      EXPECT_TRUE(ctx.trailers().insert_bin("x-tag-bin", tag));
      co_return request;
    });

  exchange_on_workers(rpc, [](Channel channel) -> Promise<void> {
    Metadata    headers, trailers;
    CallOptions options;
    options.on_headers  = [&](Metadata fields) { headers = std::move(fields); };
    options.on_trailers = [&](Metadata fields) { trailers = std::move(fields); };
    auto reply = co_await channel.unary<Message>("/pkg.Echo/Get", Message{Bytes::from("echo")},
                                                 std::move(options));
    EXPECT_TRUE(reply) << reply.unwrap_err().message();
    if (reply) EXPECT_EQ(reply->data, Bytes::from("echo"));
    EXPECT_EQ(headers.get_bin("x-child-bin").unwrap_or({}), Bytes::from("joined"));
    EXPECT_EQ(trailers.get_bin("x-tag-bin").unwrap_or({}), Bytes::from("handler"));
  });
}

TEST(GrpcCoroutine, ReturnedStreamBorrowsContextAndRequestUntilPulled) {
  auto gate = sync::mpsc::channel<Bytes>(1);
  ASSERT_TRUE(gate.first.try_send({}));
  Server rpc;
  rpc.method<Message, Message, false, true>(
    "/pkg.Echo/Watch", [&](Context &ctx, const Message &request) -> Promise<Stream<Message>> {
      co_await task::yield_now();
      co_return stream::from_receiver(std::move(gate.second)).map([&ctx, &request](Bytes value) {
        if (value.empty()) return Message{};
        EXPECT_TRUE(ctx.trailers().insert_bin("x-late-bin", std::move(value)));
        return request;
      });
    });

  exchange_on_workers(rpc, [&](Channel channel) -> Promise<void> {
    Metadata    trailers;
    CallOptions options;
    options.on_trailers = [&](Metadata fields) { trailers = std::move(fields); };
    auto replies = channel.streaming<Message>("/pkg.Echo/Watch", Message{Bytes::from("watch")},
                                              std::move(options));
    // Release the borrowed reply only after the handler's stream has delivered an item.
    auto ready = co_await replies.next_result();
    EXPECT_TRUE(ready && *ready && ready->unwrap().data.empty());
    EXPECT_TRUE(gate.first.try_send(Bytes::from("pulled")));
    gate.first.close();
    auto reply = co_await replies.next_result();
    EXPECT_TRUE(reply && *reply && reply->unwrap().data == Bytes::from("watch"));
    auto end = co_await replies.next_result();
    EXPECT_TRUE(end && !*end);
    EXPECT_EQ(trailers.get_bin("x-late-bin").unwrap_or({}), Bytes::from("pulled"));
  });
}

} // namespace
} // namespace grpc
} // namespace xpp
#endif // XPP_HAS_COROUTINES
