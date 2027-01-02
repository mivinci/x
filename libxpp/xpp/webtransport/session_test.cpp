/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <xpp/webtransport.h>

#ifdef X_HAS_WEBTRANSPORT

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <type_traits>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/http/server.h>
#include <xpp/http/version.h>
#include <xpp/io/error.h>
#include <xpp/net/tls.h>
#include <xpp/option.h>
#include <xpp/pair.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/quic/stream.h>
#include <xpp/runtime.h>
#include <xpp/string.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/task/budget.h>
#include <xpp/task/join.h>
#include <xpp/test.h>
#include <xpp/tuple.h>

#include <x/base/error.h>
#include <x/http/webtransport.h>
#include <x/quic/quic.h>
#include <x/quic/test_cert.h>

namespace xpp {
namespace {

static_assert(!std::is_copy_constructible<wt::Session>::value, "a session has one owner");
constexpr uint64_t kTimeoutMs = 5000;
constexpr char     kOrigin[]  = "https://app.example";

template <class T> typename Promise<T>::ValueType wait_for(Promise<T> promise) {
  return timeout(kTimeoutMs, std::move(promise)).await().expect("WebTransport operation timed out");
}

template <class Ready> bool wait_until(Ready ready) {
  auto pending = repeat_while([&] { return task::yield_now().then([&] { return !ready(); }); });
  return timeout(kTimeoutMs, std::move(pending)).await().is_some();
}

template <class T> task::JoinHandle<T> spawn_on(const Executor &worker, Promise<T> promise) {
  return worker.spawn([](Promise<T> operation) { return operation; }, std::move(promise));
}

// Keep the handler suspended on an unrelated wait until the server drops it.
struct Pending {
  Pending(PromiseResolver<void>, sync::CancellationToken dropped) : dropped(std::move(dropped)) {}
  ~Pending() {
    dropped.cancel();
  }
  sync::CancellationToken dropped;
};

class WebTransportTest : public xpp::test::Fixture {
protected:
  void set_up() override {
    ASSERT_TRUE(cert.create());
  }

  template <class F> void listen(char (&url)[64], F handler) {
    auto route = [handler](http::Request req) {
      EXPECT_EQ(req.version(), http::Version::H3);
      return wt::accept(std::move(req), handler, kOrigin);
    };
    server = http::Server::builder()
               .bind("127.0.0.1", 0)
               .http3()
               .tls(net::TlsConfig::server(cert.cert, cert.key))
               .route("CONNECT /session", route)
               .build()
               .unwrap();
    running = server.serve();
    EXPECT_NE(server.port(), 0);
    std::snprintf(url, sizeof(url), "https://127.0.0.1:%u/session",
                  static_cast<unsigned>(server.port()));
  }

  template <class F> Promise<quic::Result<wt::Session>> connect(F handler) {
    char url[64];
    listen(url, handler);
    wt::Options options;
    options.ca         = PathBuf(cert.cert);
    options.origin     = String::from_utf8(kOrigin).unwrap();
    options.timeout_ms = kTimeoutMs;
    // Both the borrowed address and the options expire before the first poll.
    return wt::connect(Str::from_utf8(url).unwrap(), options);
  }

  struct Capture {
    WebTransportTest &test;

    Promise<void> operator()(wt::Session session) const {
      test.accepted.second.resolve(std::move(session));
      return adapt<void, Pending>(test.dropped);
    }
  };

  Promise<quic::Result<wt::Session>> connect() {
    return connect(Capture{*this});
  }

  // A native peer observes and supplies the wire codes without the C++ mapper.
  void connect_native() {
    char url[64];
    listen(url, Capture{*this});
    xWebTransportOptions options = {cert.cert, kOrigin, kTimeoutMs};
    ASSERT_EQ(xWebTransportConnect(url, &options, &native_client), xErrno_Ok);
    ASSERT_TRUE(wait_until([&] { return xWebTransportStatus(native_client) != xErrno_Again; }));
    ASSERT_EQ(xWebTransportStatus(native_client), xErrno_Ok);
  }

  void tear_down() override {
    xQuicStreamDestroy(native_stream);
    xWebTransportDestroy(native_client);
    if (running) {
      ASSERT_TRUE(server.shutdown());
      EXPECT_TRUE(wait_for(std::move(running)));
    }
  }

  quic_test::Certificate cert;
  EventLoop              loop;
  WaitScope              scope{loop};
  xWebTransport          native_client = nullptr;
  xQuicStream            native_stream = nullptr;

  Pair<Promise<wt::Session>, PromiseResolver<wt::Session>> accepted = async<wt::Session>();

  sync::CancellationToken     dropped;
  http::Server                server;
  Promise<http::Result<void>> running;
};

TEST_F(WebTransportTest, ClientLoopExitReleasesAnIdleHandlerOnAnotherLoop) {
  auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    client = wait_for(spawn_on(runtime.executor(), connect()).join());
  ASSERT_TRUE(client);
  auto peer = wait_for(std::move(accepted.first));
  EXPECT_FALSE(dropped.is_cancelled());
  // No further poll on the client loop can flush the pending CONNECT FIN.
  runtime.shutdown();
  EXPECT_TRUE(timeout(kTimeoutMs, dropped.cancelled()).await());
  EXPECT_NE(peer.error().status, xErrno_Ok);
}

TEST_F(WebTransportTest, AbortedRemoteAndDroppedLocalReceivesPreserveDatagrams) {
  auto    runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  auto    workers = runtime.executors();
  auto    client  = wait_for(spawn_on(workers[0], connect()).join());
  ASSERT_TRUE(client);
  auto peer   = wait_for(std::move(accepted.first));
  auto packet = Bytes::from("a\0b", 3);
  ASSERT_GE(client->max_datagram_size(), packet.size());
  ASSERT_GE(peer.max_datagram_size(), packet.size());

  auto local = peer.datagrams();
  EXPECT_FALSE(timeout(0, local.next()).await());
  auto                    remote = client->datagrams();
  sync::CancellationToken parked;
  // The second branch runs after the receive has registered its waker.
  auto pending =
    spawn_on(workers[1], all(remote.next().discard(), lazy([parked] { parked.cancel(); })));
  ASSERT_TRUE(timeout(kTimeoutMs, parked.cancelled()).await());
  pending.abort();
  auto aborted = wait_for(pending.join().into_result());
  ASSERT_TRUE(aborted.is_err());
  EXPECT_EQ(aborted.unwrap_err(), AsyncError::Cancelled);

  // Start on the owner, then resume the same receive on worker 1. Sending from
  // the second branch guarantees the reply follows the new waker registration.
  auto receive = remote.next_result().into_operation();
  ASSERT_FALSE(wait_for(spawn_on(workers[0], timeout(0, receive.wait())).join()));
  auto send     = resolve(std::move(*client)).then([packet](wt::Session session) {
    EXPECT_TRUE(session.try_send_datagram(packet));
  });
  auto reply    = spawn_on(workers[1], all(receive.wait(), std::move(send)));
  auto received = timeout(kTimeoutMs, local.next_result()).await();
  ASSERT_TRUE(received);
  auto &message = received.unwrap();
  ASSERT_TRUE(message && *message);
  EXPECT_EQ(message->unwrap(), packet);
  ASSERT_TRUE(peer.try_send_datagram(message->unwrap()));
  auto completed = timeout(kTimeoutMs, reply.join()).await();
  ASSERT_TRUE(completed) << "The reply did not wake the migrated receive";
  auto &echoed = xpp::get<0>(completed.unwrap());
  ASSERT_TRUE(echoed && *echoed);
  EXPECT_EQ(echoed->unwrap(), packet);

  ASSERT_FALSE(dropped.is_cancelled());
  ASSERT_TRUE(server.shutdown());
  ASSERT_TRUE(wait_for(std::move(running)));
  EXPECT_TRUE(dropped.is_cancelled());
}

TEST_F(WebTransportTest, LastReadRetainsTheStreamAndDisconnectReleasesTheHandler) {
  Promise<quic::Result<quic::BiStream>> opening;
  {
    auto client = wait_for(connect());
    ASSERT_TRUE(client);
    opening = client->open_bi();
  }
  auto peer    = wait_for(std::move(accepted.first));
  auto streams = peer.incoming_bi();
  ASSERT_FALSE(timeout(0, streams.next()).await());
  char                        byte      = 0;
  char                        cancelled = '?';
  Promise<io::Result<size_t>> reading;
  {
    auto stream = wait_for(std::move(opening));
    ASSERT_TRUE(stream);
    ASSERT_EQ(wait_for(stream->write(Bytes::from("q"))).unwrap_or(0), 1u);
    ASSERT_TRUE(stream->finish());
    ASSERT_FALSE(timeout(0, stream->read(&cancelled, 1)).await());
    reading = stream->read(&byte, 1);
  }
  auto incoming = wait_for(streams.next_result());
  ASSERT_TRUE(incoming && *incoming);
  auto &reply   = incoming->unwrap();
  char  request = 0;
  ASSERT_EQ(wait_for(reply.read(&request, 1)).unwrap_or(0), 1u);
  EXPECT_EQ(request, 'q');
  EXPECT_EQ(wait_for(reply.read(&request, 1)).unwrap_or(1), 0u);
  ASSERT_FALSE(dropped.is_cancelled());
  ASSERT_EQ(wait_for(reply.write(Bytes::from("r"))).unwrap_or(0), 1u);
  ASSERT_TRUE(reply.finish());
  ASSERT_EQ(wait_for(std::move(reading)).unwrap_or(0), 1u);
  EXPECT_EQ(byte, 'r');
  EXPECT_EQ(cancelled, '?');
  EXPECT_TRUE(timeout(kTimeoutMs, dropped.cancelled()).await());
}

TEST_F(WebTransportTest, CancelledVisibleOpensResetStreamsAndNeverReuseThem) {
  auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    client = wait_for(spawn_on(runtime.executor(), connect()).join());
  ASSERT_TRUE(client);
  auto peer = wait_for(std::move(accepted.first));

  // A single remote poll submits the opens. Keep them unclaimed until the
  // peer has seen the prefixes and sent data and STOP_SENDING.
  auto opening =
    some(all(client->open_bi(), client->open_uni(), client->open_uni()).into_operation());
  ASSERT_FALSE(timeout(0, opening.unwrap().wait()).await());
  auto bi      = wait_for(peer.incoming_bi().next_result());
  auto stopped = wait_for(peer.incoming_uni().next_result());
  auto uni     = wait_for(peer.incoming_uni().next_result());
  ASSERT_TRUE(bi && *bi);
  ASSERT_TRUE(stopped && *stopped);
  ASSERT_TRUE(uni && *uni);
  auto &old_bi  = bi->unwrap();
  auto &old_uni = uni->unwrap();
  ASSERT_EQ(wait_for(old_bi.write(Bytes::from("old"))).unwrap_or(0), 3u);
  ASSERT_TRUE(stopped->unwrap().stop(37));
  opening = none;

  auto next_bi  = wait_for(client->open_bi());
  auto next_uni = wait_for(client->open_uni());
  ASSERT_TRUE(next_bi);
  ASSERT_TRUE(next_uni);
  EXPECT_NE(next_bi->id(), old_bi.id());
  EXPECT_NE(next_uni->id(), stopped->unwrap().id());
  EXPECT_NE(next_uni->id(), old_uni.id());
  EXPECT_EQ(wait_for(next_uni->write(Bytes::from("x"))).unwrap_or(0), 1u);
  // A local stop masks the peer's reset, so observe it on the other uni stream.
  EXPECT_TRUE(wait_until([&] {
    return old_bi.read_error().status != xErrno_Ok && old_uni.read_error().status != xErrno_Ok;
  }));
  EXPECT_EQ(old_bi.read_error().kind, xQuicError_Reset);
  EXPECT_EQ(old_uni.read_error().kind, xQuicError_Reset);
  EXPECT_TRUE(old_bi.read_error().remote && old_uni.read_error().remote);

  ASSERT_TRUE(server.shutdown());
  EXPECT_TRUE(wait_for(std::move(running)));
}

TEST_F(WebTransportTest, OutgoingOffsetsCountOnlyPayload) {
  auto client = wait_for(connect());
  ASSERT_TRUE(client);
  auto peer   = wait_for(std::move(accepted.first));
  auto sender = wait_for(client->open_uni());
  ASSERT_TRUE(sender);
  // Both endpoints use this loop. The initial write completes before the
  // loop can process an ACK for either the prefix or the payload.
  EXPECT_EQ(sender->buffered(), 0u);
  EXPECT_EQ(sender->acked(), 0u);
  ASSERT_EQ(wait_for(sender->write(Bytes::from("hello"))).unwrap_or(0), 5u);
  EXPECT_EQ(sender->buffered(), 5u);
  ASSERT_TRUE(sender->finish());
  auto incoming = wait_for(peer.incoming_uni().next_result());
  ASSERT_TRUE(incoming && *incoming);
  ASSERT_TRUE(wait_until([&] { return sender->buffered() == 0; }));
  EXPECT_EQ(sender->acked(), 5u);
}

TEST_F(WebTransportTest, DroppingUnreadStreamSendsEncodedZero) {
  ASSERT_NO_FATAL_FAILURE(connect_native());
  auto peer = wait_for(std::move(accepted.first));
  ASSERT_EQ(xWebTransportOpen(native_client, xQuicDirection_Uni, &native_stream), xErrno_Ok);
  {
    auto incoming = wait_for(peer.incoming_uni().next_result());
    ASSERT_TRUE(incoming && *incoming);
  }
  ASSERT_TRUE(wait_until([&] { return xQuicStreamWriteError(native_stream).status != xErrno_Ok; }));
  auto stopped = xQuicStreamWriteError(native_stream);
  EXPECT_TRUE(stopped.remote);
  EXPECT_EQ(stopped.kind, xQuicError_Stopped);
  EXPECT_EQ(stopped.code, xWebTransportStreamCode(0));
}

TEST_F(WebTransportTest, ReservedStreamErrorsAreDistinctFromMatchingApplicationCodes) {
  ASSERT_NO_FATAL_FAILURE(connect_native());
  auto peer = wait_for(std::move(accepted.first));

  constexpr uint32_t kSessionGone = 0x170d7b68u;
  for (auto wire : {xWebTransportStreamCode(kSessionGone), static_cast<uint64_t>(kSessionGone)}) {
    ASSERT_EQ(xWebTransportOpen(native_client, xQuicDirection_Bidi, &native_stream), xErrno_Ok);
    auto incoming = wait_for(peer.incoming_bi().next_result());
    ASSERT_TRUE(incoming && *incoming);
    auto &stream = incoming->unwrap();
    ASSERT_EQ(xQuicStreamStop(native_stream, wire), xErrno_Ok);
    ASSERT_EQ(xQuicStreamReset(native_stream, wire), xErrno_Ok);
    ASSERT_TRUE(wait_until([&] {
      return stream.read_error().status != xErrno_Ok && stream.write_error().status != xErrno_Ok;
    }));
    auto read  = stream.read_error();
    auto write = stream.write_error();
    EXPECT_TRUE(read.remote && write.remote);
    EXPECT_EQ(read.code, kSessionGone);
    EXPECT_EQ(write.code, kSessionGone);
    EXPECT_EQ(read.kind, wire == kSessionGone ? xQuicError_Protocol : xQuicError_Reset);
    EXPECT_EQ(write.kind, wire == kSessionGone ? xQuicError_Protocol : xQuicError_Stopped);
    xQuicStreamDestroy(native_stream);
    native_stream = nullptr;
  }
}

TEST_F(WebTransportTest, StreamStopAndResetKeepIndependentApplicationCodes) {
  auto client = wait_for(connect());
  ASSERT_TRUE(client);
  auto peer   = wait_for(std::move(accepted.first));
  auto sender = wait_for(client->open_bi());
  ASSERT_TRUE(sender);
  ASSERT_TRUE(wait_for(sender->write(Bytes::from("start"))));
  auto incoming = wait_for(peer.incoming_bi().next_result());
  ASSERT_TRUE(incoming && *incoming);
  auto              &receiver = incoming->unwrap();
  constexpr uint32_t kStop    = 0x80000001u;
  constexpr uint32_t kReset   = 0xfedcba98u;
  ASSERT_TRUE(receiver.stop(kStop));
  EXPECT_EQ(receiver.read_error().code, kStop);
  // STOP_SENDING and RESET_STREAM can arrive in different packets.
  ASSERT_TRUE(wait_until([&] { return sender->write_error().status != xErrno_Ok; }));
  auto stopped = sender->write_error();
  EXPECT_EQ(stopped.kind, xQuicError_Stopped);
  EXPECT_EQ(stopped.code, kStop);
  EXPECT_TRUE(stopped.remote);
  ASSERT_TRUE(receiver.reset(kReset));
  EXPECT_EQ(receiver.write_error().code, kReset);
  char byte;
  auto read = wait_for(sender->read(&byte, 1));
  ASSERT_TRUE(read.is_err());
  EXPECT_EQ(read.unwrap_err().kind(), io::ErrorKind::ConnectionReset);
  auto reset = sender->read_error();
  EXPECT_EQ(reset.kind, xQuicError_Reset);
  EXPECT_EQ(reset.code, kReset);
  EXPECT_TRUE(reset.remote);
  EXPECT_EQ(client->error().status, xErrno_Ok);
}

TEST_F(WebTransportTest, ReturningVoidImmediatelyEndsTheIncomingStreamCleanly) {
  auto client = wait_for(connect([](wt::Session) {}));
  ASSERT_TRUE(client);
  EXPECT_FALSE(wait_for(client->incoming_bi().next()));
  EXPECT_EQ(client->error().kind, xQuicError_Application);
  EXPECT_EQ(client->error().code, 0u);
}

TEST_F(WebTransportTest, ImmediateCloseReportsTheRemoteCauseOnceAndOwnsTheUtf8Reason) {
  constexpr uint32_t kCode  = 0xdeadbeefu;
  const char         text[] = "終了\0✓";
  auto               reason = Str::from_utf8(text, sizeof(text) - 1).unwrap();
  auto               client =
    wait_for(connect([reason](wt::Session session) { return session.close(kCode, reason); }));
  ASSERT_TRUE(client);
  auto messages = client->datagrams();
  auto streams  = client->incoming_uni();
  auto message  = wait_for(messages.next_result());
  auto stream   = wait_for(streams.next_result());
  ASSERT_TRUE(message.is_err());
  ASSERT_TRUE(stream.is_err());
  EXPECT_EQ(message.unwrap_err().code, kCode);
  EXPECT_EQ(stream.unwrap_err().code, kCode);
  EXPECT_FALSE(wait_for(messages.next()));
  EXPECT_FALSE(wait_for(streams.next()));
  auto error = client->error();
  EXPECT_EQ(error.kind, xQuicError_Application);
  EXPECT_TRUE(error.remote);
  EXPECT_EQ(error.code, kCode);
  ASSERT_EQ(error.reason_len, reason.len());
  EXPECT_EQ(std::memcmp(error.reason, text, reason.len()), 0);
  EXPECT_EQ(client->close_reason(), reason.to_string());
}

} // namespace
} // namespace xpp

#endif // X_HAS_WEBTRANSPORT
