/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdio>
#include <stdexcept>
#include <utility>

#include <xpp/event.h>
#include <xpp/http/client.h>
#include <xpp/http/test/server.h>
#include <xpp/own.h>
#include <xpp/promise/combinators.h>
#include <xpp/test.h>
#include <xpp/ws.h>

namespace xpp {
namespace ws {
namespace {

template <class T> T finish(Promise<T> promise) {
  auto result = timeout(3000, std::move(promise)).await();
  if (!result) throw std::runtime_error("WebSocket operation timed out");
  return std::move(result).unwrap();
}

String address(uint16_t port, const char *path = "/") {
  char base[48];
  std::snprintf(base, sizeof(base), "ws://127.0.0.1:%u", static_cast<unsigned>(port));
  auto url = String::from_utf8(base).unwrap();
  url.push_str(path);
  return url;
}

Promise<Result<void>> echo(WebSocket socket) {
  return socket.messages().for_each([socket](Result<Message> msg) {
    if (!msg) return resolve(Result<void>(err, std::move(msg).unwrap_err()));
    return socket.send(std::move(msg).unwrap());
  });
}

class WsSocketTest : public xpp::test::Fixture {
protected:
  EventLoop loop;
  WaitScope scope{loop};
};

TEST_F(WsSocketTest, SameRouterHandlesHttpAndUpgradeWithMiddlewareAndPathParameters) {
  int                calls  = 0;
  int                opened = 0;
  http::test::Server server([&](http::ServerBuilder &builder) {
    builder.layer([&](http::Router::HandlerFn next) -> http::Router::HandlerFn {
      return [next, &calls](http::Request req) {
        ++calls;
        return next(std::move(req));
      };
    });
    builder.route("GET /health", [](http::Request) { return http::Response::ok("ready"); });
    builder.route("GET /chat/:room", [&](http::Request, String room) {
      return upgrade([room, &opened](WebSocket socket) {
        ++opened;
        return socket.send(Message::text(room)).then([socket](Result<void> r) {
          if (!r) return resolve(std::move(r));
          return echo(socket);
        });
      });
    });
  });
  auto               client = http::Client::builder().error_for_status(false).build().unwrap();
  auto               health = finish(client.get(http::test::url_for(server.port(), "/health")));
  ASSERT_TRUE(health);
  EXPECT_EQ(finish(health.unwrap().text()).unwrap(), "ready");
  auto request = finish(client.get(http::test::url_for(server.port(), "/chat/general")));
  ASSERT_TRUE(request);
  EXPECT_EQ(request.unwrap().status_code(), 400);
  EXPECT_EQ(opened, 0);
  auto connected = finish(connect(address(server.port(), "/chat/general")));
  ASSERT_TRUE(connected);
  auto socket   = std::move(connected).unwrap();
  auto messages = socket.messages();
  auto first    = finish(messages.next_result()).unwrap().unwrap();
  EXPECT_EQ(first.data().to_string().unwrap(), "general");
  EXPECT_EQ(calls, 3);
  EXPECT_EQ(opened, 1);
  EXPECT_TRUE(finish(socket.close()));
  EXPECT_EQ(socket.close_code(), 1000);
  EXPECT_FALSE(finish(messages.next()).is_some());
}

TEST_F(WsSocketTest, CancelledReadReleasesItsWaiterAndPreservesOwnedMessages) {
  http::test::Server server([](http::Request) { return upgrade(echo); });
  auto               connected = finish(connect(address(server.port())));
  ASSERT_TRUE(connected);
  auto socket = std::move(connected).unwrap();
  auto copy   = socket;
  {
    auto messages = copy.messages();
    EXPECT_THROW(socket.messages(), std::logic_error);
    EXPECT_FALSE(timeout(0, messages.next_result()).await());
    EXPECT_TRUE(finish(socket.send(Message::text("one"))));
    EXPECT_TRUE(finish(socket.send(Message::binary(Bytes::from("a\0b", 3)))));
    EXPECT_TRUE(finish(socket.send(Message::text(""))));
    auto first = finish(messages.next_result()).unwrap().unwrap();
    ASSERT_TRUE(first.is_text());
    auto second = finish(messages.next_result()).unwrap().unwrap();
    EXPECT_FALSE(second.is_text());
    EXPECT_EQ(second.data(), Bytes::from("a\0b", 3));
    EXPECT_EQ(first.data().to_string().unwrap(), "one");
  }
  auto messages = socket.messages();
  auto third    = finish(messages.next_result()).unwrap().unwrap();
  EXPECT_TRUE(third.is_text());
  EXPECT_EQ(third.data().size(), 0u);
  ASSERT_TRUE(finish(copy.close()));
  EXPECT_FALSE(socket.is_open());
  EXPECT_FALSE(finish(messages.next()));
  EXPECT_FALSE(finish(messages.next()));
  auto sent = finish(socket.send(Message::text("late")));
  ASSERT_FALSE(sent);
  EXPECT_EQ(sent.unwrap_err().kind, Error::Kind::Closed);
}

TEST_F(WsSocketTest, UnpolledSendAndCloseHaveNoSideEffects) {
  http::test::Server server([](http::Request) { return upgrade(echo); });
  auto               original = finish(connect(address(server.port()))).unwrap();
  auto               socket   = std::move(original);
  EXPECT_FALSE(original.is_open());
  EXPECT_THROW(original.messages(), std::logic_error);
  {
    auto unused = socket.send(Message::text("discarded"));
    auto close  = socket.close();
  }
  EXPECT_TRUE(socket.is_open());
  ASSERT_TRUE(finish(socket.send(Message::text("sent"))));
  auto next = finish(socket.messages().next_result()).unwrap().unwrap();
  EXPECT_EQ(next.data().to_string().unwrap(), "sent");
  EXPECT_TRUE(finish(socket.close()));
}

TEST_F(WsSocketTest, LimitIncludesMaskedHeaderAndInvalidTextDoesNotPoisonConnection) {
  http::test::Server server([](http::Request) { return upgrade(echo); });
  Options            options;
  options.max_write_bytes = 8;
  auto socket             = finish(connect(address(server.port()), options)).unwrap();
  auto large              = finish(socket.send(Message::text("abc")));
  ASSERT_FALSE(large);
  EXPECT_EQ(large.unwrap_err().kind, Error::Kind::TooLarge);
  auto invalid = finish(socket.send(Message::text("\xc0\x80")));
  ASSERT_FALSE(invalid);
  EXPECT_EQ(invalid.unwrap_err().kind, Error::Kind::InvalidArgument);
  EXPECT_FALSE(finish(socket.close(1006)));
  ASSERT_TRUE(finish(socket.send(Message::text("ok"))));
  EXPECT_EQ(finish(socket.messages().next_result()).unwrap().unwrap().data(), Bytes::from("ok"));
  EXPECT_TRUE(finish(socket.close()));
}

TEST_F(WsSocketTest, OversizedInboundMessageReportsOneErrorThenPermanentEof) {
  http::test::Server server([](http::Request) {
    Options options;
    options.max_message_bytes = 4;
    return upgrade(echo, options);
  });
  auto               socket   = finish(connect(address(server.port()))).unwrap();
  auto               messages = socket.messages();
  ASSERT_TRUE(finish(socket.send(Message::binary(Bytes::from("1234")))));
  EXPECT_EQ(finish(messages.next_result()).unwrap().unwrap().data(), Bytes::from("1234"));
  ASSERT_TRUE(finish(socket.send(Message::binary(Bytes::from("12345")))));
  auto too_big = finish(messages.next_result());
  ASSERT_FALSE(too_big);
  EXPECT_EQ(too_big.unwrap_err().kind, Error::Kind::TooLarge);
  EXPECT_EQ(too_big.unwrap_err().code, 1009);
  EXPECT_FALSE(finish(messages.next()));
  EXPECT_FALSE(finish(socket.messages().next()));
}

TEST_F(WsSocketTest, PeerAbortLeavesTheLastDeliveredBytesAlive) {
  http::test::Server server([](http::Request) {
    return upgrade([](WebSocket socket) {
      return socket.send(Message::text("final")).then([socket](Result<void>) { socket.abort(); });
    });
  });
  auto               socket   = finish(connect(address(server.port()))).unwrap();
  auto               messages = socket.messages();
  auto               last     = finish(messages.next_result()).unwrap().unwrap();
  auto               failed   = finish(messages.next_result());
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.unwrap_err().kind, Error::Kind::Transport);
  EXPECT_EQ(socket.close_code(), 1006);
  EXPECT_FALSE(finish(messages.next()));
  EXPECT_EQ(last.data(), Bytes::from("final"));
}

TEST_F(WsSocketTest, FailedUpgradeAndInvalidInputsDoNotCreateAnOpenSocket) {
  http::test::Server server([](http::Request) { return http::Response::ok("ordinary HTTP"); });
  auto               rejected = finish(connect(address(server.port())));
  ASSERT_FALSE(rejected);
  EXPECT_EQ(rejected.unwrap_err().kind, Error::Kind::Handshake);
  EXPECT_FALSE(finish(connect("http://localhost/")));
  EXPECT_FALSE(finish(connect("ws://localhost:0/")));
  EXPECT_FALSE(finish(connect(String::from_utf8("ws://x/\0y", 9).unwrap())));
  Options options;
  options.max_message_bytes = 0;
  EXPECT_FALSE(finish(connect(address(server.port()), options)));
  options                  = Options{};
  options.close_timeout_ms = UINT64_MAX;
  EXPECT_EQ(finish(connect(address(server.port()), options)).unwrap_err().kind,
            Error::Kind::InvalidArgument);
  EXPECT_FALSE(timeout(0, connect(address(server.port()))).await());
}

TEST_F(WsSocketTest, HandlerExceptionsCloseWithInternalError) {
  http::test::Server server([](http::Request) {
    return upgrade([](WebSocket) { throw std::runtime_error("handler failed"); });
  });
  auto               socket = finish(connect(address(server.port()))).unwrap();
  auto               result = finish(socket.messages().next_result());
  ASSERT_FALSE(result);
  EXPECT_EQ(result.unwrap_err().code, 1011);
}

struct SessionGuard {
  explicit SessionGuard(int &live) : live(live) {
    ++live;
  }
  ~SessionGuard() {
    --live;
  }
  int &live;
};

struct WaitingHandler {
  Own<SessionGuard> guard;
  Promise<void>     operator()(WebSocket socket) {
    return socket.send(Message::text("ready")).then([](Result<void>) { return after(60000); });
  }
};

TEST_F(WsSocketTest, ShutdownWaitsForCloseAndDestructionOfUnrelatedPendingHandlers) {
  int  live = 0;
  auto server =
    http::Server::builder()
      .bind("127.0.0.1", 0)
      .route("/",
             [&](http::Request) {
               return upgrade(WaitingHandler{Own<SessionGuard>(new SessionGuard(live))});
             })
      .build()
      .unwrap();
  auto running = server.serve();
  auto first   = finish(connect(address(server.port()))).unwrap();
  auto second  = finish(connect(address(server.port()))).unwrap();
  ASSERT_TRUE(finish(first.messages().next_result()).unwrap());
  ASSERT_TRUE(finish(second.messages().next_result()).unwrap());
  ASSERT_EQ(live, 2);
  ASSERT_TRUE(server.shutdown());
  EXPECT_TRUE(finish(std::move(running)));
  EXPECT_EQ(live, 0);
  EXPECT_EQ(first.close_code(), 1001);
  EXPECT_EQ(second.close_code(), 1001);
  EXPECT_FALSE(finish(first.messages().next()));
  EXPECT_FALSE(finish(second.messages().next()));
}

TEST_F(WsSocketTest, DroppingFinalClientOwnerCancelsServerHandler) {
  int  live = 0;
  auto server =
    http::Server::builder()
      .bind("127.0.0.1", 0)
      .route("/",
             [&](http::Request) {
               return upgrade(WaitingHandler{Own<SessionGuard>(new SessionGuard(live))});
             })
      .build()
      .unwrap();
  auto running = server.serve();
  {
    auto socket = finish(connect(address(server.port()))).unwrap();
    ASSERT_TRUE(finish(socket.messages().next_result()).unwrap());
    ASSERT_EQ(live, 1);
  }
  ASSERT_TRUE(server.shutdown());
  ASSERT_TRUE(finish(std::move(running)));
  EXPECT_EQ(live, 0);
}

TEST_F(WsSocketTest, ShutdownDeadlineRetiresAHandlerWhenThePeerIsPaused) {
  Option<WebSocket> peer;
  auto              sent = xpp::async<void>();
  auto              server =
    http::Server::builder()
      .bind("127.0.0.1", 0)
      .route("/",
             [&](http::Request) {
               Options options;
               options.close_timeout_ms = 50;
               return upgrade(
                 [&](WebSocket socket) {
                   peer = socket;
                   return socket.send(Message::text("pending")).then([&](Result<void> result) {
                     EXPECT_TRUE(result);
                     sent.second.resolve();
                     return after(60000);
                   });
                 },
                 options);
             })
      .build()
      .unwrap();
  EXPECT_FALSE(server.shutdown());
  auto running = server.serve();
  auto client  = finish(connect(address(server.port()))).unwrap();
  ASSERT_TRUE(timeout(2000, std::move(sent.first)).await());
  // The unread message pauses the client parser before the Close frame.
  ASSERT_TRUE(peer && peer.unwrap().is_open());
  ASSERT_TRUE(server.shutdown());
  EXPECT_FALSE(peer.unwrap().is_open());
  EXPECT_FALSE(server.shutdown());
  EXPECT_TRUE(finish(std::move(running)));
  EXPECT_EQ(peer.unwrap().close_code(), 1006);
  auto messages = client.messages();
  EXPECT_EQ(finish(messages.next_result()).unwrap().unwrap().data(), Bytes::from("pending"));
  EXPECT_FALSE(finish(messages.next()));
  EXPECT_EQ(client.close_code(), 1001);
}

TEST_F(WsSocketTest, ShutdownDeclinesAnUpgradeReturnedByAnInFlightRoute) {
  auto entered = xpp::async<void>();
  auto reply   = xpp::async<http::Result<http::Response>>();
  auto server  = http::Server::builder()
                  .bind("127.0.0.1", 0)
                  .route("/",
                         [&](http::Request) {
                           entered.second.resolve();
                           return std::move(reply.first);
                         })
                  .build()
                  .unwrap();
  auto running = server.serve();
  auto pending = connect(address(server.port()));
  ASSERT_TRUE(timeout(2000, std::move(entered.first)).await());
  ASSERT_TRUE(server.shutdown());
  auto response = upgrade([](WebSocket) { ADD_FAILURE() << "upgraded while draining"; });
  reply.second.resolve(http::Result<http::Response>(ok, std::move(response)));
  auto rejected = finish(std::move(pending));
  ASSERT_FALSE(rejected);
  EXPECT_EQ(rejected.unwrap_err().kind, Error::Kind::Handshake);
  EXPECT_TRUE(finish(std::move(running)));
}

TEST(WsLifetimeTest, LoopTeardownSettlesUnfinishedHandshakeAndRead) {
  Promise<Result<WebSocket>>       pending;
  Promise<Option<Result<Message>>> read;
  {
    EventLoop          loop;
    WaitScope          scope(loop);
    http::test::Server server([](http::Request) { return upgrade(echo); });
    auto               socket = finish(connect(address(server.port()))).unwrap();
    read                      = socket.messages().next();
    pending                   = connect(address(server.port()));
  }
  EXPECT_THROW(pending.await(), TaskCancelled);
  EXPECT_THROW(read.await(), TaskCancelled);
}

} // namespace
} // namespace ws
} // namespace xpp
