/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdio>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/http/test/server.h>
#include <xpp/promise/combinators.h>
#include <xpp/sse.h>
#include <xpp/task/spawn.h>
#include <xpp/ws.h>

namespace xpp {
namespace sse {
namespace {

// One shutdown signal must retire both kinds of long-lived response while
// an ordinary in-flight HTTP request can still finish on the same listener.
Promise<void> exercise_shutdown() {
  auto                  listener = (co_await net::TcpListener::bind("127.0.0.1:0")).unwrap();
  auto                  port     = listener.local_addr().unwrap().port();
  auto                  stop     = xpp::async<void>();
  auto                  entered  = xpp::async<void>();
  auto                  reply    = xpp::async<http::Result<http::Response>>();
  Option<Sender>        publisher;
  Option<ws::WebSocket> peer;
  http::Router          router;
  router.route("GET /events", [&](http::Request) {
    auto pipe = channel(1);
    publisher = std::move(pipe.sender);
    Event event;
    event.data = String::from_utf8("ready").unwrap();
    EXPECT_TRUE(publisher.unwrap().try_send(event).unwrap());
    return std::move(pipe.response);
  });
  router.route("GET /socket", [&](http::Request) {
    return ws::upgrade([&](ws::WebSocket socket) {
      peer = socket;
      return socket.messages().next().discard();
    });
  });
  router.route("GET /request", [&](http::Request) {
    entered.second.resolve();
    return std::move(reply.first);
  });

  auto    done = spawn_local([&] {
                return http::serve(std::move(listener), std::move(router), std::move(stop.first));
              }).join();
  Options options;
  options.max_reconnects = 0;
  auto events            = subscribe(http::test::url_for(port, "/events"), options);
  auto first             = co_await events.next_result();
  if (!first || !first.unwrap()) throw std::runtime_error("expected initial SSE event");
  EXPECT_EQ(first.unwrap().unwrap().data, "ready");

  char address[64];
  std::snprintf(address, sizeof(address), "ws://127.0.0.1:%u/socket", static_cast<unsigned>(port));
  auto socket   = (co_await ws::connect(address)).unwrap();
  auto messages = socket.messages();
  auto client   = http::Client::builder().build().unwrap();
  auto pending  = client.get(http::test::url_for(port, "/request"));
  co_await std::move(entered.first);
  stop.second.resolve();

  EXPECT_FALSE((co_await events.next_result()).unwrap());
  EXPECT_FALSE(co_await messages.next());
  EXPECT_EQ(socket.close_code(), 1001);
  EXPECT_FALSE(publisher.unwrap().try_send(Event{}));
  EXPECT_FALSE(peer.unwrap().is_open());
  reply.second.resolve(http::Result<http::Response>(ok, http::Response::ok("done")));
  auto response = (co_await std::move(pending)).unwrap();
  EXPECT_EQ((co_await response.text()).unwrap(), "done");
  EXPECT_TRUE(co_await std::move(done));
}

TEST(SseCoroutineTest, GracefulShutdownDrainsHttpAndEndsEventsAndWebSockets) {
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_TRUE(timeout(4000, exercise_shutdown()).await());
}

} // namespace
} // namespace sse
} // namespace xpp
