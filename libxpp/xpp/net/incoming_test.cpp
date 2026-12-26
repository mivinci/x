/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cerrno>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/net/tcp.h>
#include <xpp/pair.h>
#include <xpp/promise/combinators.h>

namespace xpp {
namespace net {
namespace {

using Connection = io::Result<xpp::Pair<TcpStream, SocketAddr>>;

TEST(IncomingTest, InvalidListenerReportsOneErrorThenPermanentEof) {
  auto peers = incoming(TcpListener());
  auto item  = peers.next_result().await();
  ASSERT_TRUE(item.is_err());
  EXPECT_EQ(item.unwrap_err().raw_os_error(), EBADF);
  EXPECT_FALSE(peers.next_result().await().unwrap());
  EXPECT_FALSE(peers.next().await());
}

TEST(IncomingTest, RejectsBusyOrForeignListenerBeforeMovingIt) {
  EventLoop home, other;
  WaitScope scope(home);
  auto      bound = TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(bound);
  auto listener = std::move(bound).unwrap();
  {
    auto pending = listener.accept();
    EXPECT_THROW(incoming(std::move(listener)), std::logic_error);
    ASSERT_TRUE(listener.is_open());
  }
  {
    WaitScope foreign(other);
    EXPECT_THROW(incoming(std::move(listener)), std::logic_error);
  }
  ASSERT_TRUE(listener.is_open());
  auto address = listener.local_addr().unwrap();
  auto peers   = incoming(std::move(listener));
  EXPECT_FALSE(listener.is_open());
  auto request = peers.next();
  {
    WaitScope foreign(other);
    EXPECT_THROW(request.await(), BlockingAwaitError);
  }
  auto client = TcpStream::connect(address).await();
  ASSERT_TRUE(client);
  auto result = timeout(3000, std::move(request)).await();
  ASSERT_TRUE(result && result.unwrap() && result.unwrap().unwrap());
  EXPECT_EQ(result.unwrap().unwrap()->second.port(), client->local_addr().unwrap().port());
}

TEST(IncomingTest, CancellingBeforeAndAfterPublicationPreservesBothPeers) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      bound = TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(bound);
  auto address = bound->local_addr().unwrap();
  auto peers   = incoming(std::move(bound).unwrap());
  EXPECT_FALSE(timeout(0, peers.next()).await());

  // Observe the callback's wake without polling the completed request.
  auto           notified = async<void>();
  PromiseContext cx(PromiseWaker::create_with_wake_cb(
    [](void *arg) { static_cast<PromiseResolver<void> *>(arg)->resolve(); }, &notified.second));
  auto           waiting = xpp::_::_extract_node(peers.next());
  ASSERT_FALSE(waiting->poll(cx));
  auto first = TcpStream::connect(address).await();
  ASSERT_TRUE(first);
  ASSERT_TRUE(timeout(3000, std::move(notified.first)).await());
  waiting.reset();

  auto second = TcpStream::connect(address).await();
  ASSERT_TRUE(second);
  for (const auto *client : {&first.unwrap(), &second.unwrap()}) {
    auto item = timeout(3000, peers.next_result()).await();
    ASSERT_TRUE(item && item.unwrap() && item.unwrap().unwrap());
    const auto &peer = item.unwrap().unwrap().unwrap();
    EXPECT_TRUE(peer.first.is_open());
    EXPECT_EQ(peer.second.port(), client->local_addr().unwrap().port());
  }
}

TEST(IncomingTest, ShutdownCancelsAnArmedOrPublishedAccept) {
  for (bool published : {false, true}) {
    Option<Stream<Connection>>  peers;
    Promise<Option<Connection>> request;
    auto                        notified = async<void>();
    {
      EventLoop loop;
      WaitScope scope(loop);
      auto      bound = TcpListener::bind("127.0.0.1:0").await();
      ASSERT_TRUE(bound);
      auto address        = bound->local_addr().unwrap();
      peers               = incoming(std::move(bound).unwrap());
      auto           node = xpp::_::_extract_node(peers.unwrap().next());
      PromiseContext cx(PromiseWaker::create_with_wake_cb(
        [](void *arg) { static_cast<PromiseResolver<void> *>(arg)->resolve(); }, &notified.second));
      ASSERT_FALSE(node->poll(cx));
      if (published) {
        auto client = TcpStream::connect(address).await();
        ASSERT_TRUE(client);
        ASSERT_TRUE(timeout(3000, std::move(notified.first)).await());
        node.reset();
        request = peers.unwrap().next();
      } else {
        request = Promise<Option<Connection>>(std::move(node));
      }
    }
    EXPECT_THROW(request.await(), TaskCancelled);
    EXPECT_FALSE(peers.unwrap().next().await());
  }
}

} // namespace
} // namespace net
} // namespace xpp
