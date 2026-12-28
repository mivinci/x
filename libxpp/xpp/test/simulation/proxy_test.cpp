/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/http/body.h>
#include <xpp/http/callback.h>
#include <xpp/http/client.h>
#include <xpp/http/dispatch.h>
#include <xpp/http/error.h>
#include <xpp/http/proxy.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/router.h>
#include <xpp/http/server.h>
#include <xpp/http/service.h>
#include <xpp/http/version.h>
#include <xpp/io/error.h>
#include <xpp/net/tcp.h>
#include <xpp/pair.h>
#include <xpp/promise/error.h>
#include <xpp/service.h>
#include <xpp/string.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sync/mpsc.h>
#include <xpp/task/budget.h>
#include <xpp/task/join.h>
#include <xpp/test/simulation.h>

#include <x/base/error.h>
#include <x/base/time.h>

namespace xpp {
namespace http {
namespace {

using xpp::test::Node;
using xpp::test::Simulation;
using Download = task::JoinHandle<Result<String>>;

struct Site {
  sync::CancellationToken stop;
  bool                    ready = false;

  task::JoinHandle<Result<void>> start(const Node &node, Callback<Router()> factory) {
    return node.spawn([this, factory] {
      return net::TcpListener::bind("0.0.0.0:8080")
        .map_err([](io::Error e) {
          return Error(Error::Kind::Io, String::from_utf8(e.message()).unwrap());
        })
        .and_then([this, factory](net::TcpListener listener) {
          ServeOptions options;
          options.shutdown = stop.cancelled();
          options.on_ready = [this] { ready = true; };
          return http::serve(std::move(listener), factory, std::move(options));
        });
    });
  }
};

struct Feed {
  Pair<sync::mpsc::Sender<Bytes>, sync::mpsc::Receiver<Bytes>> chunks =
    sync::mpsc::channel<Bytes>(1);
  bool received = false;

  Response open(const char *prefix) {
    EXPECT_TRUE(chunks.first.try_send(Bytes::from(prefix)));
    return Response::ok(Body::from_channel(std::move(chunks.second)));
  }
};

Download get(const Node &node, Client client, const char *url, Version::Value version,
             int status = 200, Feed *feed = nullptr) {
  return node.spawn([=] {
    return client.get(url).and_then([=](Response response) {
      EXPECT_EQ(response.version(), version);
      EXPECT_EQ(response.status_code(), status);
      // Client::get resolves on the first chunk. Keep collecting until EOF or abort.
      if (feed) feed->received = true;
      return response.text();
    });
  });
}

void expect_body(Simulation &sim, const Download &job, const char *expected) {
  ASSERT_TRUE(sim.run_until([&] { return job.is_finished(); })) << sim.message();
  auto joined = job.join().into_result().await();
  ASSERT_TRUE(joined.is_ok());
  ASSERT_TRUE(joined->is_ok()) << joined->unwrap_err().to_string();
  EXPECT_EQ(joined->unwrap(), expected);
}

void cancel_download(Simulation &sim, const Download &job, Feed &feed) {
  ASSERT_FALSE(job.is_finished());
  job.abort();
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_TRUE(job.is_finished());
  auto joined = job.join().into_result().await();
  ASSERT_TRUE(joined.is_err());
  EXPECT_EQ(joined.unwrap_err(), AsyncError::Cancelled);
  auto late = feed.chunks.first.try_send(Bytes::from("late"));
  ASSERT_TRUE(late.is_err());
  EXPECT_EQ(late.unwrap_err().kind, sync::mpsc::TrySendError<Bytes>::Closed);
}

TEST(SimulationProxy, CancellationAdmitsQueuedRequestAndDrainPreservesLastChunk) {
  Site       east, west, proxy;
  Feed       slow, abandoned;
  int        handled[2] = {};
  Simulation sim(42);
  auto       east_node = sim.node("east");
  auto       west_node = sim.node("west");
  auto       front     = sim.node("proxy", 2);
  auto       user      = sim.node("user");
  auto       left      = east.start(east_node, [&] {
    return Router()
      .route("/slow", [&](Request) { return slow.open("east"); })
      .route("/queued", [](Request) { return Response::ok("east queued"); });
  });
  auto       right     = west.start(west_node, [&] {
    return Router()
      .route("/cancel", [&](Request) { return abandoned.open("west"); })
      .route("/retry", [](Request) { return Response::builder().status(202).body("west retry"); });
  });

  auto upstream = ReverseProxy::builder()
                    .upstream("http://east:8080")
                    .upstream("http://west:8080")
                    .balance(Balance::RoundRobin)
                    .build();
  ASSERT_TRUE(upstream.is_ok());
  auto handler = streaming_service_handler(
    xpp::service(std::move(upstream).unwrap()).concurrency_limit(2).buffer(1));
  auto first   = front.executor(0);
  auto serving = proxy.start(front, [&, first, handler] {
    return Router().fallback([&, first, handler](Request request) {
      ++handled[first.is_current() ? 0 : 1];
      return handler(std::move(request));
    });
  });
  ASSERT_TRUE(sim.run_until([&] { return east.ready && west.ready && proxy.ready; }))
    << sim.message();
  handler.reset();
  auto built = Client::builder().proxy("").http1_only().error_for_status(false).build();
  ASSERT_TRUE(built.is_ok());
  auto client = std::move(built).unwrap();
  auto held   = get(user, client, "http://proxy:8080/slow", Version::H1, 200, &slow);
  ASSERT_TRUE(sim.run_until([&] { return slow.received; })) << sim.message();
  auto cancelled = get(user, client, "http://proxy:8080/cancel", Version::H1, 200, &abandoned);
  ASSERT_TRUE(sim.run_until([&] { return abandoned.received; })) << sim.message();
  ASSERT_EQ(handled[0], 1);
  ASSERT_EQ(handled[1], 1);

  // Both workers share the stream permits and one waiting slot.
  auto queued = get(user, client, "http://proxy:8080/queued", Version::H1);
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_EQ(handled[0] + handled[1], 3);
  ASSERT_FALSE(queued.is_finished());
  auto rejected = get(user, client, "http://proxy:8080/excess", Version::H1, 503);
  expect_body(sim, rejected, "service unavailable");
  ASSERT_FALSE(queued.is_finished());
  ASSERT_NO_FATAL_FAILURE(cancel_download(sim, cancelled, abandoned));
  expect_body(sim, queued, "east queued");
  auto retry = get(user, client, "http://proxy:8080/retry", Version::H1, 202);
  expect_body(sim, retry, "west retry");

  ASSERT_EQ(sim.network().hold(front, east_node), xErrno_Ok);
  ASSERT_TRUE(slow.chunks.first.try_send(Bytes::from(" tail")));
  slow.chunks.first.close();
  proxy.stop.cancel();
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  // The listener must be gone even though the last response is still in flight.
  auto rebind = front.spawn(
    [] { return net::TcpListener::bind("0.0.0.0:8080").map_ok([](net::TcpListener) {}); });
  ASSERT_TRUE(sim.run_until_idle() && rebind.is_finished()) << sim.message();
  EXPECT_TRUE(sim.run_until(rebind).is_ok());
  EXPECT_FALSE(serving.is_finished());
  EXPECT_FALSE(held.is_finished());
  ASSERT_EQ(sim.network().release(front, east_node), xErrno_Ok);
  expect_body(sim, held, "east tail");
  ASSERT_TRUE(sim.run_until([&] { return serving.is_finished(); })) << sim.message();
  EXPECT_TRUE(sim.run_until(serving).is_ok());
  client = Client();
  east.stop.cancel();
  west.stop.cancel();
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_TRUE(left.is_finished() && right.is_finished());
  EXPECT_TRUE(sim.run_until(left).is_ok());
  EXPECT_TRUE(sim.run_until(right).is_ok());
  EXPECT_EQ(sim.network().stats().sockets, 0u);
}

TEST(SimulationProxy, LeastRequestsIgnoresRandomDrawsFromTheApplication) {
  auto run = [](String &order, bool noise) {
    Site       east, west;
    Simulation sim(213);
    auto       front = sim.node("proxy", 2);
    auto       left  = east.start(sim.node("east"), [] {
      return Router().route("/", [](Request) { return Response::ok("e"); });
    });
    auto       right = west.start(sim.node("west"), [] {
      return Router().route("/", [](Request) { return Response::ok("w"); });
    });
    ASSERT_TRUE(sim.run_until([&] { return east.ready && west.ready; }));
    {
      auto built = ReverseProxy::builder()
                     .upstream("http://east:8080")
                     .upstream("http://west:8080")
                     .balance(Balance::LeastRequests)
                     .build();
      ASSERT_TRUE(built);
      auto proxy = std::move(built).unwrap();
      for (int i = 0; i < 16; ++i) {
        if (noise) sim.random(123);
        auto call = front.executor(i % 2).spawn([proxy] {
          auto request = Request::builder().url("/").body().unwrap();
          return proxy(std::move(request)).and_then([](Response r) { return r.text(); });
        });
        ASSERT_TRUE(sim.run_until([&] { return call.is_finished(); })) << sim.message();
        auto body = sim.run_until(call);
        ASSERT_TRUE(body.is_ok());
        order.push_str(*body);
      }
    }
    east.stop.cancel();
    west.stop.cancel();
    ASSERT_TRUE(sim.run_until_idle() && left.is_finished() && right.is_finished());
    EXPECT_TRUE(sim.run_until(left));
    EXPECT_TRUE(sim.run_until(right));
    EXPECT_EQ(sim.network().stats().sockets, 0u);
  };
  String reference, noisy;
  ASSERT_NO_FATAL_FAILURE(run(reference, false));
  ASSERT_NO_FATAL_FAILURE(run(noisy, true));
  ASSERT_EQ(reference.len(), 16u);
  EXPECT_EQ(noisy, reference);
}

TEST(SimulationProxy, H2cCancellationReleasesAStreamWhileItsNeighborContinues) {
  Site       site;
  Feed       slow, abandoned;
  int        visits = 0;
  Simulation sim(42);
  auto       server  = sim.node("origin");
  auto       user    = sim.node("user");
  auto       serving = site.start(server, [&] {
    return Router()
      .route("/slow", [&](Request) { return slow.open("start"); })
      .route("/cancel", [&](Request) { return abandoned.open("partial"); })
      .route("/next", [&](Request request) {
        EXPECT_EQ(request.version(), Version::H2);
        ++visits;
        return Response::ok("next");
      });
  });
  ASSERT_TRUE(sim.run_until([&] { return site.ready; })) << sim.message();
  auto built = Client::builder()
                 .proxy("")
                 .http2_prior_knowledge()
                 .max_connections(1)
                 .max_connections_per_origin(1)
                 .max_concurrent_streams(2)
                 .build();
  ASSERT_TRUE(built.is_ok());
  auto client = std::move(built).unwrap();
  auto held   = get(user, client, "http://origin:8080/slow", Version::H2, 200, &slow);
  ASSERT_TRUE(sim.run_until([&] { return slow.received; })) << sim.message();
  auto cancelled = get(user, client, "http://origin:8080/cancel", Version::H2, 200, &abandoned);
  ASSERT_TRUE(sim.run_until([&] { return abandoned.received; })) << sim.message();
  auto next = get(user, client, "http://origin:8080/next", Version::H2);
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  EXPECT_EQ(visits, 0);
  ASSERT_FALSE(next.is_finished());
  ASSERT_NO_FATAL_FAILURE(cancel_download(sim, cancelled, abandoned));
  expect_body(sim, next, "next");
  EXPECT_EQ(visits, 1);
  EXPECT_FALSE(held.is_finished());
  EXPECT_EQ(sim.network().stats().sockets, 3u);
  ASSERT_TRUE(slow.chunks.first.try_send(Bytes::from("-end")));
  slow.chunks.first.close();
  expect_body(sim, held, "start-end");
  client = Client();
  site.stop.cancel();
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_TRUE(serving.is_finished());
  EXPECT_TRUE(sim.run_until(serving).is_ok());
  EXPECT_EQ(sim.network().stats().sockets, 0u);
}

TEST(SimulationProxy, AdaptiveH2DispatchUsesModeledPollTimeAndKeepsStreamOwnership) {
  Site       site;
  Feed       feed;
  Simulation sim(9);
  ASSERT_EQ(sim.configure(xpp::test::Schedule::RoundRobin), xErrno_Ok);
  auto server      = sim.node("server", 2);
  auto client_node = sim.node("client");
  auto serving     = site.start(server, [&] {
    auto owner = xSimWorkerId();
    return Router()
      .route("/hold", [&](Request) { return feed.open("first"); })
      .route("/cpu", dispatch([owner](Request) {
               auto first = xSimWorkerId();
               return task::yield_now().then([owner, first]() -> Result<Response> {
                 xTestClockAdvanceNs(xSimClock(xSimCurrent()), 20000);
                 const bool stayed = first == owner && xSimWorkerId() == owner;
                 return ok(Response::ok(stayed ? "owner" : "peer"));
               });
             }));
  });
  ASSERT_TRUE(sim.run_until([&] { return site.ready; })) << sim.message();
  auto built = Client::builder().proxy("").http2_prior_knowledge().max_connections(1).build();
  ASSERT_TRUE(built);
  auto client = std::move(built).unwrap();
  auto warm   = get(client_node, client, "http://server:8080/cpu", Version::H2);
  expect_body(sim, warm, "owner");
  EXPECT_EQ(sim.now_ns(), 20000u);
  auto held = get(client_node, client, "http://server:8080/hold", Version::H2, 200, &feed);
  ASSERT_TRUE(sim.run_until([&] { return feed.received; })) << sim.message();
  auto next = get(client_node, client, "http://server:8080/cpu", Version::H2);
  expect_body(sim, next, "peer");
  EXPECT_EQ(sim.now_ns(), 40000u);
  EXPECT_FALSE(held.is_finished());
  feed.chunks.first.close();
  expect_body(sim, held, "first");
  client = Client();
  site.stop.cancel();
  ASSERT_TRUE(sim.run_until_idle() && serving.is_finished()) << sim.message();
  EXPECT_TRUE(sim.run_until(serving).is_ok());
  EXPECT_EQ(sim.network().stats().sockets, 0u);
}

} // namespace
} // namespace http
} // namespace xpp
