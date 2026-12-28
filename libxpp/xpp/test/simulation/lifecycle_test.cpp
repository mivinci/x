/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cerrno>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/fiber.h>
#include <xpp/http/client.h>
#include <xpp/http/error.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/router.h>
#include <xpp/http/server.h>
#include <xpp/http/version.h>
#include <xpp/io/error.h>
#include <xpp/net/dns.h>
#include <xpp/net/tcp.h>
#include <xpp/net/udp.h>
#include <xpp/promise.h>
#include <xpp/promise/error.h>
#include <xpp/result.h>
#include <xpp/runtime/executor.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/task/join.h>
#include <xpp/task/state.h>
#include <xpp/test/simulation.h>

#include <x/base/error.h>
#include <x/base/event.h>

namespace xpp {
namespace {

void bind_listener(test::Simulation &sim, const test::Node &node, net::TcpListener &listener) {
  auto bind = node.spawn([] { return net::TcpListener::bind("0.0.0.0:8080"); });
  ASSERT_TRUE(sim.run_until_idle() && bind.is_finished()) << sim.message();
  auto result = sim.run_until(bind);
  ASSERT_TRUE(result.is_ok()) << result.unwrap_err().message();
  listener = std::move(result).unwrap();
}

template <class T> void expect_task_error(const task::JoinHandle<T> &job, AsyncError error) {
  ASSERT_TRUE(job.is_finished());
  auto joined = job.join().into_result().await();
  ASSERT_TRUE(joined.is_err());
  EXPECT_EQ(joined.unwrap_err(), error);
}

template <class T> void expect_errno(const task::JoinHandle<io::Result<T>> &job, int error) {
  ASSERT_TRUE(job.is_finished());
  auto joined = job.join().into_result().await();
  ASSERT_TRUE(joined.is_ok());
  ASSERT_TRUE(joined->is_err());
  EXPECT_EQ(joined->unwrap_err().raw_os_error(), error);
}

TEST(SimulationLifecycle, GracefulExitAcknowledgesSocketCleanupOnTheOtherWorker) {
  net::UdpSocket   socket;
  test::Simulation sim(42);
  ASSERT_EQ(sim.configure(test::Schedule::Fifo), xErrno_Ok);
  auto node  = sim.node("host", 2);
  auto bind  = node.executor(1).spawn([] { return net::UdpSocket::bind("host:7000"); });
  auto bound = sim.run_until(bind);
  ASSERT_TRUE(bound.is_ok());
  socket   = std::move(bound).unwrap();
  auto job = node.spawn([&] { return task::cancelled().then([&] { socket.close(); }); });
  ASSERT_TRUE(sim.run_until_idle());
  ASSERT_FALSE(job.is_finished());
  ASSERT_EQ(sim.network().stats().sockets, 1u);

  // The body exits on worker zero. A successful join also needs worker
  // one's queued socket deregistration before shutdown can return.
  node.runtime().shutdown(20);
  ASSERT_TRUE(sim.ok()) << sim.message();
  ASSERT_TRUE(job.is_finished());
  EXPECT_TRUE(job.join().into_result().await().is_ok());
  EXPECT_EQ(sim.now_ns(), 0u);
  EXPECT_EQ(sim.stats().workers, 0u);
  EXPECT_EQ(sim.stats().timers, 0u);
  EXPECT_EQ(sim.stats().pinned_ready, 0u);
  EXPECT_EQ(sim.network().stats().sockets, 0u);
  EXPECT_FALSE(sim.step());
  EXPECT_EQ(node.crash(), xErrno_Ok);
  EXPECT_EQ(node.restart(), xErrno_Ok);
  EXPECT_EQ(sim.stats().workers, 2u);
}

TEST(SimulationLifecycle, StopFromAWorkerRetiresQueuedTimersWithoutFiringThem) {
  unsigned         fired = 0;
  test::Simulation sim(12);
  auto             node = sim.node("host", 2);
  auto             stop = node.spawn([&] {
    EXPECT_NE(xTimerStart([](void *p) { ++*static_cast<unsigned *>(p); }, &fired, nullptr, 1, 0),
                          nullptr);
    node.runtime().shutdown();
  });
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  EXPECT_TRUE(stop.is_finished());
  EXPECT_EQ(sim.stats().workers, 0u);
  EXPECT_FALSE(sim.step());
  EXPECT_EQ(sim.now_ns(), 0u);
  EXPECT_EQ(fired, 0u);
}

TEST(SimulationLifecycle, CrashDiscardsEstablishedBackloggedAndInFlightConnections) {
  char             bytes[4] = {};
  net::TcpListener listener, replacement;
  net::TcpStream   clients[3], peer;
  test::Simulation sim(42);
  auto             origin = sim.node("origin");
  auto             user   = sim.node("user");
  auto             old    = origin.executor();
  auto             dial   = [] { return net::TcpStream::connect("origin:8080"); };
  ASSERT_NO_FATAL_FAILURE(bind_listener(sim, origin, listener));
  for (auto &client : clients) {
    auto connected = sim.run_until(user.spawn(dial));
    ASSERT_TRUE(connected.is_ok());
    client = std::move(connected).unwrap();
  }
  // Accept only the first peer. The listener still owns the other two.
  auto accepted = sim.run_until(origin.spawn([&] { return listener.accept(); }));
  ASSERT_TRUE(accepted.is_ok());
  peer         = std::move(accepted->first);
  auto address = clients[0].peer_addr();
  ASSERT_TRUE(address);
  ASSERT_EQ(sim.network().stats().sockets, 7u);
  ASSERT_EQ(sim.network().hold(user, origin), xErrno_Ok);
  auto local      = origin.spawn([&] { return peer.read(bytes, 1); });
  auto remote     = user.spawn([&] { return clients[0].read(bytes + 1, 1); });
  auto queued     = user.spawn([&] { return clients[1].read(bytes + 2, 1); });
  auto tail       = user.spawn([&] { return clients[2].read(bytes + 3, 1); });
  auto sending    = origin.spawn([&] { return peer.write("old", 3); });
  auto connecting = user.spawn(dial);
  ASSERT_TRUE(sim.run_until_idle() && sending.is_finished()) << sim.message();
  auto sent = sim.run_until(sending);
  ASSERT_TRUE(sent.is_ok() && *sent == 3u);
  ASSERT_FALSE(local.is_finished() || remote.is_finished() || connecting.is_finished());
  ASSERT_FALSE(queued.is_finished() || tail.is_finished());
  ASSERT_EQ(sim.network().stats().pending, 2u);
  ASSERT_EQ(sim.network().stats().buffered, 3u);

  ASSERT_EQ(origin.crash(), xErrno_Ok);
  expect_task_error(local, AsyncError::Cancelled);
  EXPECT_FALSE(listener.is_open());
  EXPECT_FALSE(peer.is_open());
  EXPECT_EQ(sim.network().stats().sockets, 4u); // Three clients and the pending dial.
  EXPECT_EQ(sim.network().stats().pending, 0u);
  EXPECT_EQ(sim.network().stats().buffered, 0u);
  ASSERT_EQ(origin.restart(), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(bind_listener(sim, origin, replacement));
  auto fresh = origin.spawn([&] { return replacement.accept(); });
  expect_task_error(old.spawn([&] { return replacement.is_open(); }), AsyncError::ExecutorClosed);
  auto stale_accept = origin.spawn([&] { return listener.accept(); });
  auto stale_write  = origin.spawn([&] { return peer.write("!", 1); });
  ASSERT_EQ(sim.network().release(user, origin), xErrno_Ok);
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  expect_errno(stale_accept, EBADF);
  expect_errno(stale_write, EBADF);
  expect_errno(remote, ECONNRESET);
  expect_errno(queued, ECONNRESET);
  expect_errno(tail, ECONNRESET);
  expect_errno(connecting, ECONNREFUSED);
  ASSERT_FALSE(fresh.is_finished());
  auto lookup = sim.run_until(user.spawn([] { return net::lookup_host("origin"); }));
  ASSERT_TRUE(lookup.is_ok() && lookup->len() == 1u);
  EXPECT_EQ((*lookup)[0].ip(), address.unwrap().ip());
  auto retry = sim.run_until(user.spawn(dial));
  ASSERT_TRUE(retry.is_ok());
  auto rebound = retry->peer_addr();
  EXPECT_TRUE(rebound && rebound.unwrap() == address.unwrap());
  ASSERT_TRUE(sim.run_until_idle() && fresh.is_finished()) << sim.message();
  auto next = sim.run_until(fresh);
  ASSERT_TRUE(next.is_ok());
  ASSERT_EQ(origin.crash(), xErrno_Ok);
  EXPECT_FALSE(next->first.is_open());
  ASSERT_EQ(user.crash(), xErrno_Ok);
  EXPECT_EQ(sim.network().stats().sockets, 0u);
}

TEST(SimulationLifecycle, HttpClientRecoversAfterOriginCrashesInsideHandler) {
  auto                    blocked = async<http::Result<http::Response>>();
  int                     visits  = 0;
  sync::CancellationToken stop;
  net::TcpListener        listener;
  test::Simulation        sim(42);
  auto                    origin = sim.node("origin");
  auto                    user   = sim.node("user");
  auto                    serve  = [&] {
    auto app = http::Router().route("GET /", [&](http::Request request) {
      EXPECT_EQ(request.version(), http::Version::H1);
      if (++visits == 1) return std::move(blocked.first);
      return resolve(http::Result<http::Response>(ok, http::Response::ok("restarted")));
    });
    return http::serve(std::move(listener), std::move(app), stop.cancelled());
  };
  auto built = http::Client::builder().proxy("").http1_only().max_connections(1).build();
  ASSERT_TRUE(built.is_ok());
  auto client = std::move(built).unwrap();
  auto get    = [&] {
    return client.get("http://origin:8080/").and_then([](http::Response response) {
      EXPECT_EQ(response.version(), http::Version::H1);
      EXPECT_EQ(response.status_code(), 200);
      return response.text();
    });
  };
  ASSERT_NO_FATAL_FAILURE(bind_listener(sim, origin, listener));
  auto serving = origin.spawn(serve);
  ASSERT_TRUE(sim.run_until_idle() && !serving.is_finished()) << sim.message();
  auto first = user.spawn(get);
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_EQ(visits, 1);
  ASSERT_TRUE(blocked.second.is_pending() && !first.is_finished());
  ASSERT_EQ(origin.crash(), xErrno_Ok);
  expect_task_error(serving, AsyncError::Cancelled);
  EXPECT_FALSE(blocked.second.is_pending());
  ASSERT_TRUE(sim.run_until_idle() && first.is_finished()) << sim.message();
  auto failed = sim.run_until(first);
  ASSERT_TRUE(failed.is_err());
  EXPECT_EQ(failed.unwrap_err().kind(), http::Error::Kind::Io);
  EXPECT_EQ(sim.network().stats().sockets, 0u);

  ASSERT_EQ(origin.restart(), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(bind_listener(sim, origin, listener));
  auto restarted = origin.spawn(serve);
  ASSERT_TRUE(sim.run_until_idle() && !restarted.is_finished()) << sim.message();
  auto retry = user.spawn(get);
  ASSERT_TRUE(sim.run_until_idle() && retry.is_finished()) << sim.message();
  auto body = sim.run_until(retry);
  ASSERT_TRUE(body.is_ok()) << body.unwrap_err().to_string();
  EXPECT_EQ(*body, "restarted");
  EXPECT_EQ(visits, 2);
  client = http::Client();
  stop.cancel();
  ASSERT_TRUE(sim.run_until_idle() && restarted.is_finished()) << sim.message();
  EXPECT_TRUE(sim.run_until(restarted).is_ok());
  EXPECT_EQ(sim.network().stats().sockets, 0u);
}

#if XPP_FIBER
TEST(SimulationLifecycle, CrashUnwindsFiberSuspendedInAccept) {
  int              unwound = 0;
  net::TcpListener listener;
  test::Simulation sim(42);
  auto             node = sim.node("server");
  ASSERT_NO_FATAL_FAILURE(bind_listener(sim, node, listener));
  auto job = node.spawn([&] {
    return fiber([&] {
      auto owned  = std::move(listener);
      auto result = owned.accept().into_result().await();
      ASSERT_TRUE(result.is_err());
      EXPECT_EQ(result.unwrap_err(), AsyncError::Cancelled);
      ++unwound;
    });
  });
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_FALSE(listener.is_open() || job.is_finished());
  ASSERT_EQ(unwound, 0);
  ASSERT_EQ(node.crash(), xErrno_Ok);
  expect_task_error(job, AsyncError::Cancelled);
  EXPECT_EQ(unwound, 1);
  EXPECT_EQ(sim.network().stats().sockets, 0u);
}
#endif

} // namespace
} // namespace xpp
