/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <initializer_list>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/grpc.h>
#include <xpp/grpc/test/message.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/http/test/server.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/service.h>
#include <xpp/string.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/task/join.h>
#include <xpp/task/scope.h>
#include <xpp/test.h>
#include <xpp/test/runtime.h>
#include <xpp/vec.h>

namespace xpp {
namespace grpc {
namespace {

using test::Message;
using Reply              = Result<Message>;
constexpr char kMethod[] = "/pkg.Echo/Ping";

void expect_error(const Reply &reply, Code code) {
  ASSERT_TRUE(reply.is_err());
  EXPECT_EQ(reply.unwrap_err().code(), code);
}

template <class F>
http::test::Server serve_unary(F handler, ServicePolicy policy = ServicePolicy()) {
  Server server;
  server.policy(std::move(policy));
  server.method<Message, Message, false, false>(kMethod, std::move(handler));
  return http::test::Server([&](http::ServerBuilder &builder) { builder.router(server.router()); });
}

class GrpcPolicy : public xpp::test::Fixture {
protected:
  EventLoop           loop;
  WaitScope           wait{loop};
  http::ClientBuilder builder;

  void set_up() override {
    builder.proxy("").timeout(5000);
  }

  void check_circuit(ServicePolicy client_policy, ServicePolicy server_policy) {
    int  calls  = 0;
    auto server = serve_unary(
      [&](Message) -> Reply {
        ++calls;
        return err(Status(Code::PermissionDenied, "access denied"));
      },
      std::move(server_policy));
    auto client = Channel::connect(server.url(), std::move(builder));
    ASSERT_TRUE(client);
    client->policy(std::move(client_policy));
    auto denied = client->unary<Message>(kMethod, Message{}).await();
    ASSERT_TRUE(denied.is_err());
    EXPECT_EQ(denied.unwrap_err().code(), Code::PermissionDenied);
    EXPECT_EQ(denied.unwrap_err().message(), "access denied");
    expect_error(client->unary<Message>(kMethod, Message{}).await(), Code::Unavailable);
    EXPECT_EQ(calls, 1);
  }
};

TEST_F(GrpcPolicy, ServerRateLimitRejectsBeforeTheHandler) {
  int  calls  = 0;
  auto server = serve_unary(
    [&](Message request) {
      ++calls;
      return request;
    },
    ServicePolicy().rate_limit(1, 60000));
  auto client = Channel::connect(server.url(), std::move(builder));
  ASSERT_TRUE(client);
  EXPECT_TRUE(client->unary<Message>(kMethod, Message{}).await());
  expect_error(client->unary<Message>(kMethod, Message{}).await(), Code::ResourceExhausted);
  EXPECT_EQ(calls, 1);
}

TEST_F(GrpcPolicy, ExplicitFailureOpensClientCircuit) {
  check_circuit(ServicePolicy().circuit_breaker(1, 60000), ServicePolicy());
}

TEST_F(GrpcPolicy, ExplicitFailureOpensServerCircuit) {
  check_circuit(ServicePolicy(), ServicePolicy().circuit_breaker(1, 60000));
}

TEST_F(GrpcPolicy, ChannelObservesRotationAndWithdrawal) {
  auto      first  = serve_unary([](Message) { return Message{Bytes::from("first")}; });
  auto      second = serve_unary([](Message) { return Message{Bytes::from("second")}; });
  Endpoints endpoints;
  auto      client = Channel::connect(endpoints, std::move(builder));
  ASSERT_TRUE(client);
  Vec<String> origins(2);
  origins.push(first.url());
  origins.push(second.url());
  ASSERT_TRUE(endpoints.replace(std::move(origins)));
  for (const char *expected : {"first", "second", "first"}) {
    auto reply = client->unary<Message>(kMethod, Message{}).await();
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->data, Bytes::from(expected));
  }
  ASSERT_TRUE(endpoints.replace({}));
  expect_error(client->unary<Message>(kMethod, Message{}).await(), Code::Unavailable);
}

TEST_F(GrpcPolicy, ServerDeadlineCancelsScopedChildBeforeReply) {
  auto entered = async<void>();
  auto gate    = async<void>();
  auto server  = serve_unary(
    [&](Context &context, Message) {
      auto deadline = service_deadline_ns().unwrap_or(0);
      EXPECT_NE(deadline, 0u);
      auto child = context.scope().spawn_local([&, deadline] {
        EXPECT_EQ(service_deadline_ns().unwrap_or(0), deadline);
        entered.second.resolve();
        return std::move(gate.first);
      });
      return child.join().then([] { return Message{}; });
    },
    ServicePolicy().timeout(200));
  auto client = Channel::connect(server.url(), std::move(builder));
  ASSERT_TRUE(client);
  auto call = client->unary<Message>(kMethod, Message{}).then([&](Reply reply) {
    EXPECT_FALSE(gate.second.is_pending());
    expect_error(reply, Code::DeadlineExceeded);
  });
  EXPECT_TRUE(timeout(3000, all(std::move(entered.first), std::move(call))).await());
  gate.second.resolve();
}

TEST_F(GrpcPolicy, FinishingAReplyStopsRemainingRequestWork) {
  auto entered = async<void>();
  auto gate    = async<void>();
  auto server  = serve_unary([&](Context &ctx, Message request) {
    ctx.scope()
      .spawn_local([&] {
        entered.second.resolve();
        return std::move(gate.first);
      })
      .detach();
    return entered.first.then([request] { return request; });
  });
  auto channel = Channel::connect(server.url(), std::move(builder));
  ASSERT_TRUE(channel);
  auto reply =
    timeout(2000, channel->unary<Message>(kMethod, Message{Bytes::from("done")})).await();
  EXPECT_FALSE(gate.second.is_pending());
  gate.second.resolve();
  ASSERT_TRUE(reply && reply.unwrap());
  EXPECT_EQ(reply.unwrap()->data, Bytes::from("done"));
}

class GrpcQueuedCall : public xpp::test::Fixture {
protected:
  xpp::test::Runtime runtime;
  ServicePolicy      policy;
  Result<Channel>    client = Channel::connect(Endpoints{});
  CallOptions        options;

  void set_up() override {
    ASSERT_TRUE(client);
    client->policy(policy.concurrency_limit(1).buffer(1));
    runtime.spawn(policy.wrap([] { return after(10); })).detach();
    runtime.run_until_idle();
  }

  task::JoinHandle<Reply> enqueue() {
    auto call = runtime.spawn(
      [this] { return client->unary<Message>(kMethod, Message{}, std::move(options)); });
    runtime.run_until_idle();
    auto excess = policy.wrap([] {})().await();
    EXPECT_TRUE(excess.is_err() && excess.unwrap_err().kind() == ServiceErrorKind::Overloaded);
    return call;
  }

  void check_queue_released() {
    EXPECT_TRUE(policy.wrap([] {}).timeout(15)().await());
    EXPECT_EQ(runtime.now_ms(), 10u);
  }
};

TEST_F(GrpcQueuedCall, DeadlineIncludesAdmission) {
  options.timeout_ms = 5;
  auto call          = enqueue();
  runtime.advance(4);
  EXPECT_FALSE(call.is_finished());
  runtime.advance(1);
  ASSERT_TRUE(call.is_finished());
  expect_error(call.join().await(), Code::DeadlineExceeded);
  check_queue_released();
}

TEST_F(GrpcQueuedCall, CancellationWakesWaiterWithoutAdvancingTime) {
  sync::CancellationToken stop;
  options.cancellation = stop;
  auto call            = enqueue();
  EXPECT_FALSE(call.is_finished());
  stop.cancel();
  runtime.run_until_idle();
  ASSERT_TRUE(call.is_finished());
  expect_error(call.join().await(), Code::Cancelled);
  EXPECT_EQ(runtime.now_ms(), 0u);
  check_queue_released();
}

} // namespace
} // namespace grpc
} // namespace xpp
