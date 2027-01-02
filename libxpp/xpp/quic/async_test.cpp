/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <xpp/event.h>
#include <xpp/pair.h>
#include <xpp/promise/combinators.h>
#include <xpp/quic.h>
#include <xpp/test.h>
#include <xpp/tuple.h>

#include <x/quic/test_cert.h>

namespace xpp {
namespace quic {
namespace {

#if XPP_HAS_COROUTINES
static_assert(io::AsyncReadWriter<BiStream>);
static_assert(io::AsyncReader<RecvStream> && !io::AsyncWriter<RecvStream>);
static_assert(io::AsyncWriter<SendStream> && !io::AsyncReader<SendStream>);
#endif
static_assert(!std::is_copy_constructible<BiStream>::value, "a stream has one owner");
static_assert(!std::is_copy_constructible<Connection>::value, "a connection has one owner");

Vec<String> protocols() {
  Vec<String> list;
  list.push(String::from_utf8("xpp-echo").unwrap());
  return list;
}

class QuicAsyncTest : public xpp::test::Fixture {
protected:
  void set_up() override {
    ASSERT_TRUE(certificate.create());
  }

  Endpoint server(Options options = {}) {
    auto tls = net::TlsConfig::server(certificate.cert, certificate.key).with_alpn(protocols());
    return Endpoint::server("127.0.0.1", 0, tls, options).unwrap();
  }

  Endpoint client(Options options = {}) {
    auto tls = net::TlsConfig::client().with_ca(certificate.cert).with_alpn(protocols());
    return Endpoint::client("127.0.0.1", 0, tls, options).unwrap();
  }

  // Release both endpoint handles here. Each connection must keep its socket.
  xpp::Pair<Connection, Connection> connect(Options options = {}) {
    auto listener = server(options);
    auto dialer   = client(options);
    auto pair     = timeout(4000, all(dialer.connect("127.0.0.1", listener.port(), "localhost"),
                                      listener.incoming().next_result()))
                  .await()
                  .unwrap();
    return xpp::make_pair(std::move(xpp::get<0>(pair)).unwrap(),
                          std::move(xpp::get<1>(pair)).unwrap().unwrap());
  }

  quic_test::Certificate certificate;
  EventLoop              loop;
  WaitScope              scope{loop};
};

// Observe a real wake without letting the awakened operation poll again.
template <class T, class Action> void cancel_after_wake(Promise<T> pending, Action publish) {
  auto           notified = async<void>();
  PromiseContext cx(PromiseWaker::create_with_wake_cb(
    [](void *arg) { static_cast<PromiseResolver<void> *>(arg)->resolve(); }, &notified.second));
  auto           node = xpp::_::_extract_node(std::move(pending));
  ASSERT_FALSE(node->poll(cx));
  publish();
  ASSERT_TRUE(timeout(3000, std::move(notified.first)).await());
  node.reset();
}

TEST_F(QuicAsyncTest, CancellingAWokenAcceptOrReadPreservesTheItem) {
  auto    listener        = server();
  Options options         = {};
  options.max_connections = 1;
  auto dialer             = client(options);
  auto incoming           = listener.incoming();
  EXPECT_FALSE(timeout(0, incoming.next()).await());
  EXPECT_FALSE(timeout(0, dialer.connect("127.0.0.1", listener.port())).await());
  Option<Connection> outgoing;
  ASSERT_NO_FATAL_FAILURE(cancel_after_wake(incoming.next(), [&] {
    auto address =
      net::SocketAddr::from(net::SocketAddrV4::from(net::Ipv4Addr::localhost(), listener.port()));
    outgoing = dialer.connect(address, "localhost").await().unwrap();
  }));
  auto &c = outgoing.unwrap();
  EXPECT_STREQ(c.alpn(), "xpp-echo");
  auto accepted = timeout(1000, incoming.next_result()).await().unwrap().unwrap().unwrap();
  auto streams  = accepted.incoming_bi();
  auto sender   = c.open_bi().await().unwrap();
  ASSERT_NO_FATAL_FAILURE(cancel_after_wake(
    streams.next(), [&] { ASSERT_EQ(sender.write(Bytes::from("a")).await().unwrap(), 1u); }));
  auto receiver = timeout(1000, streams.next_result()).await().unwrap().unwrap().unwrap();
  EXPECT_EQ(receiver.id(), 0);
  char byte = '?';
  EXPECT_EQ(receiver.read(&byte, 1).await().unwrap(), 1u);
  EXPECT_EQ(byte, 'a');
  EXPECT_FALSE(timeout(0, receiver.read(&byte, 1)).await());
  ASSERT_NO_FATAL_FAILURE(cancel_after_wake(receiver.read(&byte, 1), [&] {
    EXPECT_THROW(receiver.read(&byte, 1).await(), std::logic_error);
    ASSERT_EQ(sender.write("b", 1).await().unwrap(), 1u);
    ASSERT_TRUE(sender.finish());
  }));
  EXPECT_EQ(byte, 'a');
  EXPECT_EQ(receiver.read(&byte, 1).await().unwrap(), 1u);
  EXPECT_EQ(byte, 'b');
  EXPECT_EQ(receiver.read(&byte, 1).await().unwrap(), 0u);
  ASSERT_EQ(receiver.write("c", 1).await().unwrap(), 1u);
  ASSERT_TRUE(receiver.finish());
  EXPECT_EQ(sender.read(&byte, 1).await().unwrap(), 1u);
  EXPECT_EQ(byte, 'c');
  EXPECT_EQ(sender.read(&byte, 1).await().unwrap(), 0u);
  listener.close();
  EXPECT_FALSE(incoming.next().await());
}

TEST_F(QuicAsyncTest, CancelledOpenReturnsCreditAndZeroLengthFinOpensAStream) {
  Options options         = {};
  options.max_streams_uni = 1;
  auto pair               = connect(options);
  auto first              = pair.first.open_uni().await().unwrap();
  auto incoming           = pair.second.incoming_uni();
  EXPECT_FALSE(timeout(0, pair.first.open_uni()).await());
  ASSERT_NO_FATAL_FAILURE(cancel_after_wake(pair.first.open_uni(), [&] {
    ASSERT_TRUE(first.finish());
    auto received = timeout(2000, incoming.next_result()).await().unwrap().unwrap().unwrap();
    char byte     = 0;
    EXPECT_EQ(received.read(&byte, 1).await().unwrap(), 0u);
  }));
  auto second = timeout(2000, pair.first.open_uni()).await().unwrap().unwrap();
  EXPECT_EQ(second.id(), first.id() + 4);
  ASSERT_TRUE(second.finish());
  auto next = timeout(2000, incoming.next_result()).await().unwrap().unwrap().unwrap();
  EXPECT_EQ(next.id(), second.id());
}

TEST_F(QuicAsyncTest, PausedReaderBoundsWritesAndLeavesAnotherStreamUsable) {
  Options options               = {};
  options.stream_send_buffer    = 128;
  options.send_buffer           = 144;
  options.stream_receive_window = 32;
  options.receive_window        = 64;
  auto    pair                  = connect(options);
  auto    incoming              = pair.second.incoming_bi();
  auto    first                 = pair.first.open_bi().await().unwrap();
  uint8_t body[256];
  for (size_t i = 0; i < sizeof(body); ++i)
    body[i] = static_cast<uint8_t>(i);
  ASSERT_EQ(first.write(body, sizeof(body)).await().unwrap(), 128u);
  auto reader = incoming.next_result().await().unwrap().unwrap();
  EXPECT_FALSE(timeout(10, first.write("discard", 7)).await());
  EXPECT_EQ(pair.first.buffered(), 128u);
  auto second = pair.first.open_bi().await().unwrap();
  ASSERT_EQ(second.write(body, 32).await().unwrap(), 16u);
  EXPECT_EQ(pair.first.buffered(), options.send_buffer);
  auto    peer        = timeout(2000, incoming.next_result()).await().unwrap().unwrap().unwrap();
  uint8_t buffer[256] = {};
  ASSERT_TRUE(io::read_exact(peer, buffer, 16).await());
  EXPECT_EQ(std::memcmp(buffer, body, 16), 0);
  ASSERT_NO_FATAL_FAILURE(cancel_after_wake(first.write("omit", 4), [&] {
    EXPECT_THROW(first.write("busy", 4).await(), std::logic_error);
    ASSERT_TRUE(io::read_exact(reader, buffer, 128).await());
  }));
  EXPECT_EQ(std::memcmp(buffer, body, 128), 0);
  auto tail = timeout(3000, all(io::write_all(first, body + 128, 128),
                                io::read_exact(reader, buffer + 128, 128)))
                .await();
  ASSERT_TRUE(tail);
  EXPECT_TRUE(xpp::get<0>(tail.unwrap()));
  EXPECT_TRUE(xpp::get<1>(tail.unwrap()));
  EXPECT_EQ(std::memcmp(buffer, body, sizeof(body)), 0);
  ASSERT_TRUE(first.finish());
  EXPECT_EQ(reader.read(buffer, 1).await().unwrap(), 0u);
}

TEST_F(QuicAsyncTest, PeerCloseSettlesPendingOperationsAndTerminatesIncomingStreams) {
  Options options          = {};
  options.max_streams_bidi = 1;
  auto           pair      = connect(options);
  auto           stream    = pair.first.open_bi().await().unwrap();
  auto           incoming  = pair.first.incoming_uni();
  char           byte      = 0;
  auto           waiting = all(stream.read(&byte, 1), pair.first.open_bi(), incoming.next_result());
  auto           node    = xpp::_::_extract_node(std::move(waiting));
  PromiseContext cx;
  ASSERT_FALSE(node->poll(cx));
  ASSERT_TRUE(pair.second.close(42, "done"));
  using Output = xpp::Tuple<io::Result<size_t>, Result<BiStream>, Result<Option<RecvStream>>>;
  auto results = timeout(2000, Promise<Output>(std::move(node))).await();
  ASSERT_TRUE(results);
  EXPECT_FALSE(xpp::get<0>(results.unwrap()));
  EXPECT_EQ(xpp::get<1>(results.unwrap()).unwrap_err().code, 42u);
  EXPECT_EQ(xpp::get<2>(results.unwrap()).unwrap_err().code, 42u);
  EXPECT_FALSE(incoming.next().await());
  auto failure = pair.first.error();
  EXPECT_EQ(failure.kind, xQuicError_Application);
  EXPECT_TRUE(failure.remote);
  EXPECT_STREQ(failure.reason, "done");
}

TEST_F(QuicAsyncTest, ConnectUsesTheLoopOfTheFirstPollAndPreservesOpenOnWrongLoop) {
  auto                        listener = server();
  auto                        dialer   = client();
  EventLoop                   other;
  Promise<Result<Connection>> connecting;
  {
    WaitScope foreign(other);
    connecting = dialer.connect("127.0.0.1", listener.port(), "localhost");
  }
  auto peer      = timeout(3000, std::move(connecting)).await().unwrap().unwrap();
  auto opening   = peer.open_bi();
  auto accepting = peer.incoming_uni().next();
  {
    WaitScope foreign(other);
    EXPECT_THROW(opening.await(), BlockingAwaitError);
    EXPECT_THROW(accepting.await(), BlockingAwaitError);
  }
  auto stream = opening.await().unwrap();
  EXPECT_EQ(stream.id(), 0);
  EXPECT_TRUE(stream.finish());
  auto session =
    timeout(3000, listener.incoming().next_result()).await().unwrap().unwrap().unwrap();
  auto reply = session.open_uni().await().unwrap();
  ASSERT_TRUE(reply.finish());
  auto received = timeout(3000, std::move(accepting)).await().unwrap().unwrap().unwrap();
  EXPECT_EQ(received.id(), reply.id());
}

TEST_F(QuicAsyncTest, MultipleOpenWaitersObserveCreditAndConnectionClose) {
  Options options         = {};
  options.max_streams_uni = 1;
  auto pair               = connect(options);
  auto first              = pair.first.open_uni().await().unwrap();
  // Return a single credit, then close as soon as either waiter takes it.
  auto close_on_success = [&](Result<SendStream> result) {
    if (result) EXPECT_TRUE(pair.second.close(41));
    return result;
  };
  auto opening =
    all(pair.first.open_uni().then(close_on_success), pair.first.open_uni().then(close_on_success));
  ASSERT_TRUE(first.finish());
  auto result =
    timeout(3000, all(std::move(opening), pair.second.incoming_uni().next_result())).await();
  ASSERT_TRUE(result);
  EXPECT_TRUE(xpp::get<1>(result.unwrap()).unwrap());
  auto &opened = xpp::get<0>(result.unwrap());
  ASSERT_NE(bool(xpp::get<0>(opened)), bool(xpp::get<1>(opened)));
  auto &failure = xpp::get<0>(opened) ? xpp::get<1>(opened) : xpp::get<0>(opened);
  EXPECT_EQ(failure.unwrap_err().code, 41u);
}

TEST_F(QuicAsyncTest, WrongLoopCanBeRetriedAndDestroyedLoopCancelsActiveWaiters) {
  Promise<io::Result<size_t>>         reading;
  Promise<Option<Result<Connection>>> accepting;
  char                                byte = 0;
  {
    EventLoop owner;
    WaitScope binding(owner);
    auto      pair     = connect();
    auto      stream   = pair.first.open_bi().await().unwrap();
    auto      listener = server();
    auto      request  = listener.incoming().next();
    {
      WaitScope foreign(loop);
      EXPECT_THROW(request.await(), BlockingAwaitError);
    }
    PromiseContext cx;
    auto           accept = xpp::_::_extract_node(std::move(request));
    auto           read   = xpp::_::_extract_node(stream.read(&byte, 1));
    ASSERT_FALSE(accept->poll(cx));
    ASSERT_FALSE(read->poll(cx));
    accepting = Promise<Option<Result<Connection>>>(std::move(accept));
    reading   = Promise<io::Result<size_t>>(std::move(read));
  }
  EXPECT_THROW(accepting.await(), TaskCancelled);
  EXPECT_THROW(reading.await(), TaskCancelled);
}

} // namespace
} // namespace quic
} // namespace xpp
