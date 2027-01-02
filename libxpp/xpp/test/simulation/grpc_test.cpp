/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstddef>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/grpc.h>
#include <xpp/grpc/test/message.h>
#include <xpp/http/client.h>
#include <xpp/http/error.h>
#include <xpp/http/server.h>
#include <xpp/net/tcp.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/service.h>
#include <xpp/stream.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sync/mpsc.h>
#include <xpp/task/join.h>
#include <xpp/test.h>
#include <xpp/test/simulation.h>

#include <x/base/error.h>

namespace xpp {
namespace grpc {
namespace {

using test::Message;
using Call                = task::JoinHandle<Result<Message>>;
constexpr char   kEcho[]  = "/pkg.Echo/Ping";
constexpr char   kWatch[] = "/pkg.Echo/Watch";
constexpr size_t kChunks  = 128;

class SimulationGrpc : public xpp::test::Fixture {
protected:
  bool                    ready    = false;
  size_t                  produced = 0;
  sync::CancellationToken stop;
  PromiseResolver<void>   reply;
  ServicePolicy           policy;

  xpp::test::Simulation sim{42};
  xpp::test::Node       server = sim.node("server");
  xpp::test::Node       client = sim.node("client");

  Option<Channel>                              channel;
  Option<task::JoinHandle<http::Result<void>>> serving;

  void set_up() override {
    Server rpc;
    rpc.policy(policy);
    rpc.method<Message, Message, false, false>(kEcho, [this](Message request) {
      auto gate = async<void>();
      reply     = std::move(gate.second);
      return gate.first.then([request] { return request; });
    });
    rpc.method<Message, Message, false, true>(kWatch, [this](Message request) {
      auto feed = sync::mpsc::channel<Message>(kChunks);
      for (size_t i = 0; i < kChunks; ++i)
        EXPECT_TRUE(feed.first.try_send(request));
      return stream::from_receiver(std::move(feed.second)).map([this](Message chunk) {
        ++produced;
        return chunk;
      });
    });

    auto bind = server.spawn([] { return net::TcpListener::bind("0.0.0.0:8080"); });
    ASSERT_TRUE(sim.run_until_idle() && bind.is_finished()) << sim.message();
    auto listener = sim.run_until(bind);
    ASSERT_TRUE(listener);
    http::ServeOptions options;
    options.shutdown = stop.cancelled();
    options.on_ready = [this] { ready = true; };
    serving =
      server.spawn(grpc::serve, std::move(listener).unwrap(), std::move(rpc), std::move(options));
    ASSERT_TRUE(sim.run_until_idle() && ready) << sim.message();

    auto builder = http::Client::builder();
    builder.proxy("").max_connections(1).max_concurrent_streams(2);
    auto connected = Channel::connect("http://server:8080", std::move(builder));
    ASSERT_TRUE(connected) << connected.unwrap_err().message();
    channel = std::move(connected).unwrap();
  }

  Call echo(CallOptions options = {}) {
    auto send = [this](CallOptions opts) {
      return channel.unwrap().unary<Message>(kEcho, Message{Bytes::from("ping")}, std::move(opts));
    };
    return client.spawn(send, std::move(options));
  }

  void expect_status(const Call &call, Code code) {
    ASSERT_TRUE(sim.run_until_idle() && call.is_finished()) << sim.message();
    auto result = call.join().into_result().await();
    ASSERT_TRUE(result && result->is_err());
    EXPECT_EQ(result->unwrap_err().code(), code);
  }

  void tear_down() override {
    if (!serving) return;
    channel = none;
    stop.cancel();
    ASSERT_TRUE(sim.run_until_idle() && serving.unwrap().is_finished()) << sim.message();
    EXPECT_TRUE(sim.run_until(serving.unwrap()));
    EXPECT_EQ(sim.network().stats().sockets, 0u);
  }
};

TEST_F(SimulationGrpc, ClientDeadlineExpiresWhileTheLinkIsHeld) {
  CallOptions options;
  options.timeout_ms = 10;
  auto call          = echo(std::move(options));
  ASSERT_TRUE(sim.run_until_idle() && reply.is_pending()) << sim.message();
  ASSERT_EQ(sim.network().hold(client, server), xErrno_Ok);
  EXPECT_TRUE(sim.advance(9) && !call.is_finished()) << sim.message();
  EXPECT_TRUE(sim.advance(1)) << sim.message();
  expect_status(call, Code::DeadlineExceeded);
  EXPECT_FALSE(reply.is_pending());
  ASSERT_EQ(sim.network().release(client, server), xErrno_Ok);
}

class SimulationGrpcDeadline : public SimulationGrpc {
  void set_up() override {
    policy.concurrency_limit(1).load_shed().timeout(100);
    SimulationGrpc::set_up();
  }
};

TEST_F(SimulationGrpcDeadline, ServerReleasesPermitEvenWhenNoMoreWritesCanDrain) {
  static const char data[16384] = {};
  auto slow = channel.unwrap().streaming<Message>(kWatch, Message{Bytes::from(data, sizeof(data))});
  auto first = client.spawn([&] { return slow.next_result(); });
  ASSERT_TRUE(sim.run_until_idle() && first.is_finished()) << sim.message();
  auto item = sim.run_until(first);
  ASSERT_TRUE(item && *item);
  ASSERT_LT(produced, kChunks);
  const auto stalled = produced;
  ASSERT_TRUE(sim.advance(99)) << sim.message();
  auto busy = echo();
  expect_status(busy, Code::ResourceExhausted);
  ASSERT_TRUE(sim.advance(1)) << sim.message();
  EXPECT_EQ(produced, stalled);
  // The client is still holding the unread stream. Its local deadline is infinite.
  auto next = echo();
  ASSERT_TRUE(sim.run_until_idle() && reply.is_pending()) << sim.message();
  reply.resolve();
  ASSERT_TRUE(sim.run_until_idle() && next.is_finished()) << sim.message();
  EXPECT_TRUE(sim.run_until(next));
}

TEST_F(SimulationGrpc, CancellationReleasesOneStreamWhileASlowReaderKeepsTheConnection) {
  static const char data[16384] = {};
  const Message     chunk{Bytes::from(data, sizeof(data))};
  auto              slow  = channel.unwrap().streaming<Message>(kWatch, chunk);
  auto              first = client.spawn([&] { return slow.next_result(); });
  ASSERT_TRUE(sim.run_until_idle() && first.is_finished()) << sim.message();
  auto item = sim.run_until(first);
  ASSERT_TRUE(item && *item && item->unwrap().data == chunk.data);
  ASSERT_LT(produced, kChunks);

  sync::CancellationToken cancel;
  CallOptions             options;
  options.cancellation = cancel;
  auto call            = echo(std::move(options));
  ASSERT_TRUE(sim.run_until_idle() && reply.is_pending()) << sim.message();
  ASSERT_FALSE(call.is_finished());
  ASSERT_EQ(sim.network().hold(client, server), xErrno_Ok);
  cancel.cancel();
  expect_status(call, Code::Cancelled);
  EXPECT_TRUE(reply.is_pending());
  ASSERT_EQ(sim.network().release(client, server), xErrno_Ok);
  ASSERT_TRUE(sim.run_until_idle() && !reply.is_pending()) << sim.message();

  // The unread stream still occupies one of the two slots on the only connection.
  auto next = echo();
  ASSERT_TRUE(sim.run_until_idle() && reply.is_pending()) << sim.message();
  EXPECT_EQ(sim.network().stats().sockets, 3u);
  reply.resolve();
  ASSERT_TRUE(sim.run_until_idle() && next.is_finished()) << sim.message();
  auto echoed = sim.run_until(next);
  ASSERT_TRUE(echoed && echoed->data == Bytes::from("ping"));
  EXPECT_LT(produced, kChunks);

  auto rest = client.spawn([&slow, chunk] {
    return std::move(slow).fold(size_t{1}, [chunk](size_t count, Result<Message> part) {
      EXPECT_TRUE(part && part->data == chunk.data);
      return count + 1;
    });
  });
  ASSERT_TRUE(sim.run_until_idle() && rest.is_finished()) << sim.message();
  EXPECT_EQ(sim.run_until(rest), kChunks);
}

} // namespace
} // namespace grpc
} // namespace xpp
