/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * Use QUIC handles away from the loop that runs the protocol.
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <stdexcept>
#include <thread>
#include <utility>

#include <xpp/arc.h>
#include <xpp/pair.h>
#include <xpp/promise/combinators.h>
#include <xpp/promise/operation.h>
#include <xpp/quic.h>
#include <xpp/runtime.h>
#include <xpp/sys/internal.h>
#include <xpp/task.h>
#include <xpp/test.h>
#include <xpp/tuple.h>

#include <x/quic/test_cert.h>

namespace xpp {
namespace quic {
namespace {

constexpr unsigned kTimeoutMs = 10000;

class Signal {
public:
  void set() {
    sys::_::Lock lock(mutex);
    signalled = true;
    changed.notify_all();
  }

  bool wait() {
    sys::_::Lock lock(mutex);
    return changed.wait_for(lock, std::chrono::milliseconds(kTimeoutMs), [&] { return signalled; });
  }

private:
  sys::_::Mutex               mutex;
  std::condition_variable_any changed;
  bool                        signalled = false;
};

// Occupy one worker until released.
struct Hold {
  explicit Hold(const Executor &executor)
      : done(executor
               .spawn([this] {
                 entered.set();
                 EXPECT_TRUE(release.wait());
               })
               .join()) {
    EXPECT_TRUE(entered.wait());
  }
  ~Hold() {
    finish();
  }
  void finish() {
    release.set();
    if (done) EXPECT_TRUE(timeout(kTimeoutMs, std::move(done)).await());
    done = Promise<void>();
  }

  Signal        entered, release;
  Promise<void> done;
};

uint8_t pattern(size_t stream, size_t offset) {
  return static_cast<uint8_t>(stream * 31 + offset * 7 + offset / 251);
}

Vec<String> protocols() {
  Vec<String> list;
  list.push(String::from_utf8("xpp-echo").unwrap());
  return list;
}

// A late wake can still be queued on the test loop when its Steps is gone.
struct Bell {
  static void ring(void *arg) {
    auto &bell = *static_cast<Bell *>(arg);
    if (bell.wake.second.is_pending()) bell.wake.second.resolve();
    release(arg);
  }
  static void retain(void *arg) {
    ++static_cast<Bell *>(arg)->uses;
  }
  static void release(void *arg) {
    if (--static_cast<Bell *>(arg)->uses == 0) delete static_cast<Bell *>(arg);
  }

  std::atomic<int>                                uses{0};
  xpp::Pair<Promise<void>, PromiseResolver<void>> wake = async<void>();
};

// Poll a promise by hand, choosing the thread for every step.
template <class T> struct Steps {
  explicit Steps(Promise<T> promise)
      : bell(new Bell), waker(PromiseWaker::create_with_wake_cb(&Bell::ring, nullptr)),
        node(xpp::_::_extract_node(std::move(promise))) {
    waker.attach_wake_arg(bell, &Bell::retain, &Bell::release);
  }

  bool poll_on_new_thread() {
    std::thread([this] { poll(); }).join();
    return static_cast<bool>(value);
  }
  bool poll() {
    PromiseContext cx(waker);
    value = node->poll(cx);
    return static_cast<bool>(value);
  }
  bool woken() {
    bool result = static_cast<bool>(timeout(kTimeoutMs, std::move(bell->wake.first)).await());
    bell->wake  = async<void>();
    return result;
  }
  void drop_on_new_thread() {
    std::thread([this] { node.reset(); }).join();
  }

  Bell                     *bell; // Owned by the waker.
  PromiseWaker              waker;
  xpp::_::OwnPromiseNode<T> node;
  Option<T>                 value;
};

struct Link {
  Connection client, server;
};

// The test thread owns a loop without any QUIC state, so everything it
// awaits crosses threads. Endpoints live on the first Runtime worker.
class QuicMigrationTest : public xpp::test::Fixture {
protected:
  void set_up() override {
    ASSERT_TRUE(certificate.create());
  }

  Endpoint bind(bool server, Options options) {
    if (server) {
      auto tls = net::TlsConfig::server(certificate.cert, certificate.key).with_alpn(protocols());
      return Endpoint::server("127.0.0.1", 0, tls, options).unwrap();
    }
    auto tls = net::TlsConfig::client().with_ca(certificate.cert).with_alpn(protocols());
    return Endpoint::client("127.0.0.1", 0, tls, options).unwrap();
  }

  Endpoint bind_on(const Executor &owner, bool server, Options options = {}) {
    auto pending = owner.spawn([this, server, options] { return bind(server, options); }).join();
    return timeout(kTimeoutMs, std::move(pending)).await().unwrap();
  }

  Link connect(const Executor &owner, Options options = {}) {
    auto listener = bind_on(owner, true, options);
    auto dialer   = bind_on(owner, false, options);
    auto pair = timeout(kTimeoutMs, all(dialer.connect("127.0.0.1", listener.port(), "localhost"),
                                        listener.incoming().next_result()))
                  .await()
                  .unwrap();
    return Link{std::move(xpp::get<0>(pair)).unwrap(),
                std::move(xpp::get<1>(pair)).unwrap().unwrap()};
  }

  template <class T> T wait(Promise<T> promise) {
    return timeout(kTimeoutMs, std::move(promise)).await().unwrap();
  }

  template <class T> static T accept(Stream<Result<T>> &incoming) {
    return timeout(kTimeoutMs, incoming.next_result()).await().unwrap().unwrap().unwrap();
  }

  // Wait on this thread for a condition that the owner makes true.
  template <class Check> static bool eventually(Check check) {
    for (int i = 0; i < 1000; ++i) {
      if (check()) return true;
      after(5).await();
    }
    return check();
  }

  quic_test::Certificate certificate;
  EventLoop              loop;
  WaitScope              scope{loop};
};

struct Exchange {
  Exchange(BiStream stream, size_t index, size_t size) : stream(std::move(stream)), index(index) {
    for (size_t i = 0; i < size; ++i)
      sent.push(pattern(index, i));
    received.resize(size, 0);
  }
  BiStream     stream;
  size_t       index;
  Vec<uint8_t> sent, received;
};

Promise<bool> exchange(const Connection &peer, size_t index, size_t size) {
  return peer.open_bi().then([=](Result<BiStream> opened) {
    auto state = Arc<Exchange>::make(std::move(opened).unwrap(), index, size);
    auto sending =
      io::write_all(state->stream, state->sent.data(), size).then([state](io::Result<void> result) {
        return result.is_ok() && state->stream.finish().is_ok();
      });
    auto reading = io::read_exact(state->stream, state->received.data(), size);
    return all(std::move(sending), std::move(reading))
      .then([state](xpp::Tuple<bool, io::Result<void>> result) {
        return xpp::get<0>(result) && xpp::get<1>(result).is_ok() &&
               std::memcmp(state->sent.data(), state->received.data(), state->sent.len()) == 0;
      });
  });
}

// Each accepted stream becomes a Runtime task of its own.
Promise<void> serve(Runtime &runtime, const Connection &peer) {
  return peer.incoming_bi().for_each([&runtime](Result<BiStream> item) {
    if (!item) return resolve();
    auto stream = Arc<BiStream>::make(std::move(item).unwrap());
    runtime
      .spawn([stream] {
        return io::copy(*stream, *stream).then([stream](io::Result<void> result) {
          if (result) stream->finish();
        });
      })
      .detach();
    return resolve();
  });
}

TEST_F(QuicMigrationTest, RuntimeTasksExchangeManyStreamsThroughSmallWindows) {
  Options options               = {};
  options.max_streams_bidi      = 6;
  options.stream_send_buffer    = 3000;
  options.send_buffer           = 8000;
  options.stream_receive_window = 2500;
  options.receive_window        = 7000;

  auto    runtime = Runtime::builder().workers(4).build().expect("runtime setup");
  auto    owner  = runtime.executor();
  auto    link   = connect(owner, options);
  auto    server = Arc<Connection>::make(std::move(link.server));
  auto    client = Arc<Connection>::make(std::move(link.client));
  auto    serving =
    runtime.spawn([&runtime, server] { return serve(runtime, *server).then([server] {}); });
  Vec<Promise<bool>> results;
  for (size_t i = 0; i < 32; ++i) {
    results.push(
      runtime.spawn([client, i] { return exchange(*client, i, 20000 + i * 97); }).join());
  }
  for (auto &result : results) {
    auto done = timeout(3 * kTimeoutMs, std::move(result)).await();
    ASSERT_TRUE(done);
    EXPECT_TRUE(done.unwrap());
  }
  EXPECT_LE(client->buffered(), options.send_buffer);
  ASSERT_TRUE(client->close(0, "done"));
  EXPECT_TRUE(timeout(kTimeoutMs, serving.join()).await());
}

TEST_F(QuicMigrationTest, EveryOperationResumesOnAnotherThread) {
  Options options               = {};
  options.max_streams_uni       = 1;
  options.stream_send_buffer    = 64;
  options.stream_receive_window = 32;

  auto    runtime  = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    owner    = runtime.executor();
  auto    listener = bind_on(owner, true, options);
  auto    dialer   = bind_on(owner, false, options);
  auto    sessions = listener.incoming();

  Steps<Result<Option<Connection>>> accepting(sessions.next_result());
  Steps<Result<Connection>> dialing(dialer.connect("127.0.0.1", listener.port(), "localhost"));
  {
    Hold held(owner);
    ASSERT_FALSE(accepting.poll_on_new_thread());
    ASSERT_FALSE(dialing.poll_on_new_thread());
  }
  // One wake follows the start of the handshake and one its completion.
  while (!dialing.value) {
    ASSERT_TRUE(dialing.woken());
    dialing.poll_on_new_thread();
  }
  ASSERT_TRUE(accepting.woken());
  ASSERT_TRUE(accepting.poll_on_new_thread());
  auto client = dialing.value.take().unwrap().unwrap();
  auto server = accepting.value.take().unwrap().unwrap().unwrap();
  EXPECT_STREQ(client.alpn(), "xpp-echo");
  EXPECT_STREQ(server.alpn(), "xpp-echo");

  auto                              incoming = server.incoming_uni();
  Steps<Result<Option<RecvStream>>> next(incoming.next_result());
  ASSERT_FALSE(next.poll_on_new_thread());
  auto first = wait(client.open_uni()).unwrap();
  EXPECT_EQ(first.id(), 2);
  // The peer allows a single stream at a time.
  Steps<Result<SendStream>> opening(client.open_uni());
  ASSERT_FALSE(opening.poll_on_new_thread());

  uint8_t body[96];
  for (size_t i = 0; i < sizeof(body); ++i)
    body[i] = pattern(0, i);
  ASSERT_EQ(wait(first.write(body, sizeof(body))).unwrap(), 64u);
  Steps<io::Result<size_t>> writing(first.write(Bytes::from(body + 64, 32)));
  ASSERT_FALSE(writing.poll_on_new_thread());
  ASSERT_TRUE(next.woken());
  ASSERT_TRUE(next.poll_on_new_thread());
  auto receiver = next.value.take().unwrap().unwrap().unwrap();

  uint8_t buffer[96] = {};
  ASSERT_TRUE(wait(io::read_exact(receiver, buffer, 64)));
  ASSERT_TRUE(writing.woken());
  ASSERT_TRUE(writing.poll_on_new_thread());
  ASSERT_EQ(writing.value.unwrap().unwrap(), 32u);
  ASSERT_TRUE(wait(io::read_exact(receiver, buffer + 64, 32)));
  EXPECT_EQ(std::memcmp(buffer, body, sizeof(body)), 0);

  Steps<io::Result<size_t>> reading(receiver.read(buffer, 1));
  ASSERT_FALSE(reading.poll_on_new_thread());
  EXPECT_THROW(receiver.read(buffer, 1).await(), std::logic_error);
  ASSERT_TRUE(first.finish());
  ASSERT_TRUE(reading.woken());
  ASSERT_TRUE(reading.poll_on_new_thread());
  EXPECT_EQ(reading.value.unwrap().unwrap(), 0u);
  ASSERT_TRUE(opening.woken());
  ASSERT_TRUE(opening.poll_on_new_thread());
  EXPECT_EQ(opening.value.unwrap().unwrap().id(), 6);
}

TEST_F(QuicMigrationTest, SchedulerMovesAPendingReadToAnotherWorker) {
  auto    runtime  = Runtime::builder().workers(3).build().expect("runtime setup");
  auto    owner    = runtime.executor();
  auto    b        = runtime.executor();
  auto    c        = runtime.executor();
  auto    link     = connect(owner);
  auto    incoming = link.server.incoming_bi();
  auto    sender   = Arc<BiStream>::make(wait(link.client.open_bi()).unwrap());
  ASSERT_EQ(wait(sender->write("a", 1)).unwrap(), 1u);
  auto receiver = Arc<BiStream>::make(accept(incoming));
  char byte     = 0;
  ASSERT_EQ(wait(receiver->read(&byte, 1)).unwrap(), 1u);

  struct Watch final : xpp::_::PromiseNode<io::Result<size_t>> {
    Watch(const Arc<BiStream> &stream, char *byte, Signal *pending, std::thread::id *threads)
        : stream(stream), node(xpp::_::_extract_node(stream->read(byte, 1))), pending(pending),
          threads(threads) {}
    Option<io::Result<size_t>> poll(const PromiseContext &cx) override {
      threads[polls++ ? 1 : 0] = std::this_thread::get_id();
      auto result              = node->poll(cx);
      if (!result) pending->set();
      return result;
    }
    Arc<BiStream>                              stream;
    xpp::_::OwnPromiseNode<io::Result<size_t>> node;
    Signal                                    *pending;
    std::thread::id                           *threads;
    int                                        polls = 0;
  };
  std::thread::id threads[2];
  Signal          pending;
  auto            worker_b = wait(b.spawn([] { return std::this_thread::get_id(); }).join());
  // Only B can start the read. It is busy by the time the byte arrives.
  Own<Hold> held_a(new Hold(owner)), held_c(new Hold(c));
  auto      reading = runtime.spawn([&] {
    return Promise<io::Result<size_t>>(xpp::_::OwnPromiseNode<io::Result<size_t>>(
      xpp::_::promise::allocate<Watch>(nullptr, receiver, &byte, &pending, threads)));
  });
  ASSERT_TRUE(pending.wait());
  Hold held_b(b);
  held_a.reset();
  held_c.reset();
  ASSERT_EQ(wait(sender->write("b", 1)).unwrap(), 1u);
  EXPECT_EQ(wait(reading.join()).unwrap(), 1u);
  EXPECT_EQ(byte, 'b');
  EXPECT_EQ(threads[0], worker_b);
  EXPECT_NE(threads[1], worker_b);
}

TEST_F(QuicMigrationTest, CancelledReadKeepsItsBytesAndTheirFlowControlCredit) {
  Options options               = {};
  options.stream_receive_window = 32;

  auto    runtime  = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    owner    = runtime.executor();
  auto    link     = connect(owner, options);
  auto    incoming = link.server.incoming_bi();
  auto    sender   = wait(link.client.open_bi()).unwrap();
  ASSERT_EQ(wait(sender.write("a", 1)).unwrap(), 1u);
  auto    receiver = Arc<BiStream>::make(accept(incoming));
  uint8_t body[64], buffer[64] = {};
  for (size_t i = 0; i < sizeof(body); ++i)
    body[i] = pattern(3, i);
  ASSERT_EQ(wait(receiver->read(buffer, 1)).unwrap(), 1u);

  buffer[0] = 0xee;
  Steps<io::Result<size_t>> cancelled(receiver->read(buffer, sizeof(buffer)));
  ASSERT_FALSE(cancelled.poll_on_new_thread());
  ASSERT_EQ(wait(sender.write(body, sizeof(body))).unwrap(), 64u);
  ASSERT_TRUE(cancelled.woken());
  cancelled.drop_on_new_thread();
  EXPECT_EQ(buffer[0], 0xee) << "a dropped read must not touch its buffer";

  // The loop has decoded a full window, but no task has taken it yet. The
  // peer must not get past it. Reading the first byte allowed one more.
  ASSERT_TRUE(eventually([&] { return sender.acked() >= 32; }));
  after(50).await();
  EXPECT_LE(sender.acked(), 33u);

  // Take a part here and the rest on the owner. Both must see one sequence.
  ASSERT_EQ(wait(receiver->read(buffer, 5)).unwrap(), 5u);
  size_t used = 5;
  while (used < sizeof(body)) {
    auto count = wait(owner.spawn([&] { return receiver->read(buffer + used, 64 - used); }).join());
    ASSERT_GT(count.unwrap(), 0u);
    used += *count;
  }
  EXPECT_EQ(std::memcmp(buffer, body, sizeof(body)), 0);
}

TEST_F(QuicMigrationTest, CancelledAcceptAndOpenKeepTheirStreams) {
  Options options         = {};
  options.max_streams_uni = 1;

  auto    runtime  = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    owner    = runtime.executor();
  auto    link     = connect(owner, options);
  auto    incoming = link.server.incoming_uni();
  auto    first    = wait(link.client.open_uni()).unwrap();

  Steps<Option<Result<RecvStream>>> accepting(incoming.next());
  ASSERT_FALSE(accepting.poll_on_new_thread());
  Steps<Result<SendStream>> cancelled(link.client.open_uni());
  Steps<Result<SendStream>> waiting(link.client.open_uni());
  ASSERT_FALSE(cancelled.poll_on_new_thread());
  ASSERT_FALSE(waiting.poll_on_new_thread());
  ASSERT_TRUE(first.finish());
  ASSERT_TRUE(accepting.woken());
  accepting.drop_on_new_thread();
  {
    auto receiver = accept(incoming);
    char byte;
    EXPECT_EQ(receiver.id(), first.id());
    EXPECT_EQ(wait(receiver.read(&byte, 1)).unwrap(), 0u);
  }

  // The first waiter gets the only credit. Its cancellation passes the
  // stream on, although the peer has no further credit to give.
  ASSERT_TRUE(cancelled.woken());
  ASSERT_FALSE(waiting.poll_on_new_thread());
  cancelled.drop_on_new_thread();
  ASSERT_TRUE(waiting.woken());
  ASSERT_TRUE(waiting.poll_on_new_thread());
  auto second = std::move(waiting.value).unwrap().unwrap();
  EXPECT_EQ(second.id(), first.id() + 4);
  ASSERT_EQ(wait(second.write("x", 1)).unwrap(), 1u);
  EXPECT_EQ(accept(incoming).id(), second.id());

  // An unclaimed stream stays invisible to the peer.
  auto bidi = link.server.incoming_bi();
  {
    Steps<Result<BiStream>> dropped(link.client.open_bi());
    ASSERT_FALSE(dropped.poll_on_new_thread());
    ASSERT_TRUE(dropped.woken());
    dropped.drop_on_new_thread();
  }
  EXPECT_FALSE(timeout(50, bidi.next()).await());
  EXPECT_EQ(wait(link.client.open_bi()).unwrap().id(), 0);
}

TEST_F(QuicMigrationTest, PausedReadersBoundAllWritersAndCancelledWritesSendNothing) {
  Options options               = {};
  options.stream_send_buffer    = 100;
  options.send_buffer           = 250;
  options.stream_receive_window = 16;
  options.receive_window        = 48;

  auto          runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto          link = connect(runtime.executor(), options);
  Vec<BiStream> senders;
  uint8_t       body[400];
  for (size_t i = 0; i < sizeof(body); ++i)
    body[i] = pattern(9, i);
  size_t accepted[4] = {}, total = 0;
  for (size_t i = 0; i < 4; ++i)
    senders.push(wait(link.client.open_bi()).unwrap());
  for (size_t i = 0; i < 4; ++i) {
    while (auto n = timeout(30, senders[i].write(body + accepted[i], 400 - accepted[i])).await())
      accepted[i] += n.unwrap().unwrap();
    EXPECT_LE(accepted[i], options.stream_send_buffer + options.stream_receive_window);
    EXPECT_LE(link.client.buffered(), options.send_buffer);
    total += accepted[i];
  }
  EXPECT_GE(total, options.send_buffer);

  // Queue one more write on every stream, then drop all of them.
  {
    Vec<Own<Steps<io::Result<size_t>>>> pending;
    for (auto &sender : senders) {
      pending.push(Own<Steps<io::Result<size_t>>>(
        new Steps<io::Result<size_t>>(sender.write(Bytes::from("discard")))));
      ASSERT_FALSE(pending[pending.len() - 1]->poll_on_new_thread());
    }
    for (auto &write : pending)
      write->drop_on_new_thread();
  }
  EXPECT_LE(link.client.buffered(), options.send_buffer);

  // Resume everything. Each stream must carry precisely the accepted bytes.
  // Read concurrently, since unread streams hold on to the shared window.
  for (auto &sender : senders)
    ASSERT_TRUE(sender.finish());
  auto          incoming = link.server.incoming_bi();
  Vec<BiStream> receivers;
  Vec<uint8_t>  contents[4];
  auto          collect = [&](size_t i) {
    return io::read_all(receivers[i]).then([&, i](io::Result<Vec<uint8_t>> result) {
      contents[i] = std::move(result).unwrap();
    });
  };
  // A window update can be needed before the last stream becomes visible.
  Vec<Promise<void>> reads;
  receivers.reserve(4);
  for (size_t i = 0; i < 4; ++i) {
    receivers.push(accept(incoming));
    reads.push(spawn_local(collect, i).join());
  }
  for (size_t i = 0; i < 4; ++i) {
    ASSERT_TRUE(timeout(kTimeoutMs, std::move(reads[i])).await());
    auto index = static_cast<size_t>(receivers[i].id() / 4);
    ASSERT_EQ(contents[i].len(), accepted[index]);
    EXPECT_EQ(std::memcmp(contents[i].data(), body, contents[i].len()), 0);
  }
  EXPECT_TRUE(eventually([&] { return link.client.buffered() == 0; }));
}

// The connection caps the copies queued while its loop is busy. Writers
// beyond the cap wait without a copy and still deliver every byte.
TEST_F(QuicMigrationTest, BusyOwnerBoundsCopiesAcrossStreams) {
  _::Staging staging(250);
  EXPECT_EQ(staging.reserve(100), 100u);
  EXPECT_EQ(staging.reserve(200), 150u);
  EXPECT_EQ(staging.reserve(1), 0u);
  staging.release(150);
  EXPECT_EQ(staging.reserve(200), 150u);

  Options options     = {};
  options.send_buffer = 250;

  auto          runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  auto          owner = runtime.executor();
  auto          link  = connect(owner, options);
  auto          peer  = Arc<Connection>::make(std::move(link.server));
  Vec<BiStream> streams;
  constexpr int kStreams = 8;
  constexpr int kSize    = 100;
  uint8_t       out[kSize], in[kSize];
  using Step = Steps<io::Result<void>>;
  Vec<Own<Step>> writes;
  for (int i = 0; i < kSize; ++i)
    out[i] = pattern(4, static_cast<size_t>(i));
  for (int i = 0; i < kStreams; ++i)
    streams.push(wait(link.client.open_bi()).unwrap());
  runtime.spawn([&runtime, peer] { return serve(runtime, *peer).then([peer] {}); }).detach();
  {
    Hold held(owner);
    for (auto &stream : streams) {
      writes.push(Own<Step>(new Step(io::write_all(stream, out, kSize))));
      ASSERT_FALSE(writes[writes.len() - 1]->poll_on_new_thread());
    }
  }
  for (size_t i = 0; i < writes.len(); ++i) {
    while (!writes[i]->value) {
      ASSERT_TRUE(writes[i]->woken());
      writes[i]->poll_on_new_thread();
    }
    ASSERT_TRUE(writes[i]->value.unwrap());
  }
  for (auto &stream : streams) {
    std::memset(in, 0, sizeof(in));
    ASSERT_TRUE(wait(io::read_exact(stream, in, kSize)));
    EXPECT_EQ(std::memcmp(in, out, kSize), 0);
  }
}

// then() destroys its callback before the operation it waited for. The
// buffer is gone by then, while the owner may just be serving the write.
TEST_F(QuicMigrationTest, OwnerNeverReadsABufferReleasedByACancelledContinuation) {
  auto    runtime  = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    owner    = runtime.executor();
  auto    link     = connect(owner);
  auto    incoming = link.server.incoming_bi();
  auto    sender   = wait(link.client.open_bi()).unwrap();

  struct Buffer {
    ~Buffer() {
      std::memset(bytes, '?', sizeof(bytes));
      release();
    }
    char                  bytes[5] = {'h', 'e', 'l', 'l', 'o'};
    std::function<void()> release;
  };
  Hold held(owner);
  auto buffer     = Arc<Buffer>::make();
  buffer->release = [&] {
    held.finish();
    EXPECT_TRUE(timeout(kTimeoutMs, owner.spawn([] {}).join()).await());
  };
  auto       *bytes = buffer->bytes;
  Steps<bool> writing(sender.write(bytes, 5).then(
    [buffer](io::Result<size_t> n) { return n.is_ok() && buffer->bytes[0] == 'h'; }));
  { auto last = std::move(buffer); }
  ASSERT_FALSE(writing.poll_on_new_thread());
  writing.node.reset();

  ASSERT_TRUE(sender.finish());
  auto receiver = accept(incoming);
  auto received = wait(io::read_all(receiver)).unwrap();
  ASSERT_EQ(received.len(), 5u);
  EXPECT_EQ(std::memcmp(received.data(), "hello", 5), 0);
}

TEST_F(QuicMigrationTest, RemoteResetStopAndCloseReportTheirReasons) {
  Options options               = {};
  options.stream_receive_window = 32;
  options.receive_window        = 48;

  auto    runtime  = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    owner    = runtime.executor();
  auto    link     = connect(owner, options);
  auto    incoming = link.server.incoming_bi();
  char    buffer[64];
  // Without the credit of discarded bytes the second round would stall.
  for (uint64_t round = 0; round < 4; ++round) {
    auto sender = wait(link.client.open_bi()).unwrap();
    ASSERT_EQ(wait(sender.write(Bytes::from("0123456789012345678901234567890123456789"))).unwrap(),
              40u);
    auto                      receiver = accept(incoming);
    Steps<io::Result<size_t>> reading(receiver.read(buffer, 32));
    if (!reading.poll_on_new_thread()) {
      ASSERT_TRUE(reading.woken());
      reading.drop_on_new_thread();
    }
    EXPECT_FALSE(receiver.stop(static_cast<uint64_t>(1) << 62));
    ASSERT_TRUE(receiver.stop(round + 5));
    EXPECT_FALSE(receiver.stop(9));
    auto stopped = receiver.read_error();
    EXPECT_EQ(stopped.kind, xQuicError_Stopped);
    EXPECT_EQ(stopped.code, round + 5);
    EXPECT_FALSE(stopped.remote);
    EXPECT_EQ(wait(receiver.read(buffer, 1)).unwrap_err().kind(), io::ErrorKind::ConnectionReset);
    ASSERT_TRUE(eventually([&] { return sender.write_error().status != xErrno_Ok; }));
    EXPECT_EQ(sender.write_error().code, round + 5);
    EXPECT_TRUE(sender.write_error().remote);
    EXPECT_EQ(wait(sender.write("x", 1)).unwrap_err().kind(), io::ErrorKind::BrokenPipe);

    ASSERT_TRUE(receiver.reset(round + 7));
    EXPECT_FALSE(receiver.finish());
    EXPECT_EQ(wait(sender.read(buffer, 1)).unwrap_err().kind(), io::ErrorKind::ConnectionReset);
    EXPECT_EQ(sender.read_error().kind, xQuicError_Reset);
    EXPECT_EQ(sender.read_error().code, round + 7);
  }

  auto stream  = wait(link.client.open_bi()).unwrap();
  auto waiting = Steps<io::Result<size_t>>(stream.read(buffer, 1));
  auto none    = Steps<Option<Result<BiStream>>>(incoming.next());
  ASSERT_FALSE(waiting.poll_on_new_thread());
  ASSERT_FALSE(none.poll_on_new_thread());
  EXPECT_EQ(link.client.error().status, xErrno_Ok);
  EXPECT_FALSE(link.server.close(static_cast<uint64_t>(1) << 62));
  ASSERT_TRUE(link.server.close(42, "done"));
  ASSERT_TRUE(link.server.close(43));
  ASSERT_TRUE(none.woken());
  ASSERT_TRUE(none.poll_on_new_thread());
  EXPECT_EQ(none.value.unwrap().unwrap().unwrap_err().code, 42u);
  ASSERT_TRUE(waiting.woken());
  ASSERT_TRUE(waiting.poll_on_new_thread());
  EXPECT_FALSE(waiting.value.unwrap());
  auto failure = link.client.error();
  EXPECT_EQ(failure.code, 42u);
  EXPECT_TRUE(failure.remote);
  EXPECT_STREQ(failure.reason, "done");
  EXPECT_EQ(wait(link.client.open_bi()).unwrap_err().code, 42u);
}

TEST_F(QuicMigrationTest, AbortedTaskJoinsAfterTheOwnerReleasedItsStream) {
  auto    runtime  = Runtime::builder().workers(2).build().expect("runtime setup");
  auto    owner    = runtime.executor();
  auto    other    = runtime.executor();
  auto    link     = connect(owner);
  auto    incoming = link.server.incoming_bi();
  auto    stream   = wait(link.client.open_bi()).unwrap();
  ASSERT_EQ(wait(stream.write("a", 1)).unwrap(), 1u);
  auto   shared = Arc<BiStream>::make(std::move(stream));
  Signal started;
  auto   task = other.spawn([shared, &started] {
    auto buffer  = Arc<char>::make('?');
    auto reading = shared->read(buffer.get(), 1);
    started.set();
    return reading.then([shared, buffer](io::Result<size_t> n) { return n.is_ok(); });
  });
  shared      = Arc<BiStream>::make(wait(link.client.open_bi()).unwrap());
  ASSERT_TRUE(started.wait());
  auto joining = task.join().into_operation();
  EXPECT_FALSE(timeout(20, joining.wait()).await());
  auto receiver = accept(incoming);
  {
    Hold held(owner);
    task.abort();
    EXPECT_FALSE(timeout(50, joining.wait()).await()) << "the stream has not been released";
  }
  EXPECT_THROW(timeout(kTimeoutMs, joining.wait()).await(), TaskCancelled);
  // Releasing the last handle finishes its sender.
  char buffer[2];
  EXPECT_EQ(wait(receiver.read(buffer, 2)).unwrap(), 1u);
  EXPECT_EQ(wait(receiver.read(buffer, 2)).unwrap(), 0u);
}

TEST_F(QuicMigrationTest, RuntimeShutdownCancelsTasksAndOutsideWaiters) {
  for (int round = 0; round < 8; ++round) {
    Own<Runtime> runtime(
      new Runtime(Runtime::builder().workers(3).build().expect("runtime setup")));
    auto         owner  = runtime->executor();
    auto         link   = connect(owner);
    auto         stream = wait(link.client.open_bi()).unwrap();
    auto         server = Arc<Connection>::make(std::move(link.server));
    auto        *pool   = runtime.get();
    // This thread keeps the server session, so aborting its tasks does not
    // close it. Everything has to end because the owner does.
    auto serving =
      runtime->spawn([pool, server] { return serve(*pool, *server).then([server] {}); });
    auto               client = Arc<Connection>::make(std::move(link.client));
    Vec<Promise<bool>> results;
    for (size_t i = 0; i < 8; ++i)
      results.push(runtime->spawn([client, i] { return exchange(*client, i, 1 << 20); }).join());
    char                      byte = 0;
    Steps<io::Result<size_t>> reading(stream.read(&byte, 1));
    ASSERT_FALSE(reading.poll_on_new_thread());
    after(static_cast<uint64_t>(round)).await();
    runtime->shutdown();
    for (auto &result : results) {
      // A peer's task can be aborted first and cut the exchange short.
      try {
        EXPECT_TRUE(timeout(0, std::move(result)).await().is_some());
      } catch (const TaskCancelled &) {}
    }
    EXPECT_THROW(timeout(0, serving.join()).await(), TaskCancelled);
    EXPECT_THROW(reading.poll(), TaskCancelled);
    EXPECT_THROW(client->open_bi().await(), TaskCancelled);
    EXPECT_THROW(stream.write("x", 1).await(), TaskCancelled);
    EXPECT_THROW(stream.finish(), TaskCancelled);
    EXPECT_EQ(client->error().status, xErrno_Cancelled);
    EXPECT_EQ(client->buffered(), 0u);
    runtime.reset();
  }
}

TEST_F(QuicMigrationTest, HandlesOutliveAnOwnerThatStopsWhileTheyAreInUse) {
  for (int round = 0; round < 16; ++round) {
    Option<Link>     link;
    Option<Endpoint> listener;
    Signal           ready;
    std::thread      owner([&] {
      EventLoop own;
      WaitScope binding(own);
      auto      server = bind(true, {});
      auto      dialer = bind(false, {});
      auto      pair   = all(dialer.connect("127.0.0.1", server.port(), "localhost"),
                                  server.incoming().next_result())
                    .await();
      link =
        Link{std::move(xpp::get<0>(pair)).unwrap(), std::move(xpp::get<1>(pair)).unwrap().unwrap()};
      listener = std::move(server);
      ready.set();
      after(static_cast<uint64_t>(5 + round % 4)).await();
    });
    ASSERT_TRUE(ready.wait());
    // Open, use and drop streams right through the owner's teardown.
    std::atomic<int> cancelled{0};
    auto             use = [&](Connection &peer) {
      EventLoop own;
      WaitScope binding(own);
      try {
        for (;;) {
          auto stream = peer.open_bi().await();
          if (!stream) break;
          if (!stream->write(Bytes::from("payload")).await()) break;
          char byte;
          timeout(0, stream->read(&byte, 1)).await();
        }
      } catch (const TaskCancelled &) {
        ++cancelled;
      }
    };
    std::thread first([&] { use(link.unwrap().client); });
    std::thread second([&] { use(link.unwrap().server); });
    auto        sessions = listener.unwrap().incoming();
    EXPECT_THROW(sessions.next().await(), TaskCancelled);
    owner.join();
    first.join();
    second.join();
    EXPECT_EQ(cancelled.load(), 2);
    listener.unwrap().close();
  }
}

// Runtime::shutdown() blocks the thread that would have to confirm the
// release of these streams. It must still finish.
TEST_F(QuicMigrationTest, RuntimeStopsWhileItsTasksUseTheCallersLoop) {
  auto server = bind(true, {});
  auto dialer = bind(false, {});
  auto pair   = timeout(kTimeoutMs, all(dialer.connect("127.0.0.1", server.port(), "localhost"),
                                        server.incoming().next_result()))
                .await()
                .unwrap();
  auto client = Arc<Connection>::make(std::move(xpp::get<0>(pair)).unwrap());
  auto peer   = Arc<Connection>::make(std::move(xpp::get<1>(pair)).unwrap().unwrap());
  {
    auto    runtime = Runtime::builder().workers(2).build().expect("runtime setup");
    auto   *pool = &runtime;
    runtime.spawn([pool, peer] { return serve(*pool, *peer).then([peer] {}); }).detach();
    auto result = runtime.spawn([client] { return exchange(*client, 1, 100000); }).join();
    EXPECT_TRUE(wait(std::move(result)));
    for (size_t i = 0; i < 4; ++i)
      runtime.spawn([client, i] { return exchange(*client, i, 1 << 22); }).detach();
    after(5).await();
  }
  EXPECT_FALSE(client->error().status);
  auto stream = wait(client->open_bi());
  EXPECT_TRUE(stream);
}

TEST_F(QuicMigrationTest, EndpointClosesFromAnotherThread) {
  auto    runtime  = Runtime::builder().workers(2).build().expect("runtime setup");
  auto    owner    = runtime.executor();
  auto    listener = bind_on(owner, true);
  auto    dialer   = bind_on(owner, false);
  auto    sessions = listener.incoming();
  auto    pair =
    wait(all(dialer.connect("127.0.0.1", listener.port(), "localhost"), sessions.next_result()));
  auto                              client = std::move(xpp::get<0>(pair)).unwrap();
  auto                              server = std::move(xpp::get<1>(pair)).unwrap().unwrap();
  Steps<Option<Result<Connection>>> accepting(sessions.next());
  Steps<Result<Option<BiStream>>>   streams(server.incoming_bi().next_result());
  ASSERT_FALSE(accepting.poll_on_new_thread());
  ASSERT_FALSE(streams.poll_on_new_thread());
  listener.close();
  listener.close();
  ASSERT_TRUE(accepting.woken());
  ASSERT_TRUE(accepting.poll_on_new_thread());
  EXPECT_FALSE(accepting.value.unwrap());
  ASSERT_TRUE(streams.woken());
  ASSERT_TRUE(streams.poll_on_new_thread());
  EXPECT_FALSE(streams.value.unwrap());
  EXPECT_FALSE(wait(dialer.connect("not an address", 1)));
  EXPECT_FALSE(wait(listener.connect("127.0.0.1", 1)));
}

#if XPP_HAS_COROUTINES
Promise<size_t> ping_pong(Arc<Connection> peer, size_t index, size_t rounds) {
  auto   stream = (co_await peer->open_bi()).unwrap();
  size_t good   = 0;
  for (size_t i = 0; i < rounds; ++i) {
    uint8_t out[700], in[700];
    size_t  size = 1 + (index * 37 + i * 101) % sizeof(out);
    for (size_t k = 0; k < size; ++k)
      out[k] = pattern(index + i, k);
    if (!co_await io::write_all(stream, out, size)) break;
    co_await task::yield_now();
    if (!co_await io::read_exact(stream, in, size)) break;
    good += std::memcmp(in, out, size) == 0;
  }
  stream.finish();
  uint8_t extra;
  auto    end = co_await stream.read(&extra, 1);
  co_return end && !*end ? good : 0;
}

TEST_F(QuicMigrationTest, CoroutinesKeepStreamsAcrossSuspensions) {
  constexpr size_t kRounds      = 40;
  Options          options      = {};
  options.stream_receive_window = 600;
  options.stream_send_buffer    = 500;

  auto                 runtime = Runtime::builder().workers(4).build().expect("runtime setup");
  auto                 link   = connect(runtime.executor(), options);
  auto                 server = Arc<Connection>::make(std::move(link.server));
  auto                 client = Arc<Connection>::make(std::move(link.client));
  auto                *pool   = &runtime;
  Vec<Promise<size_t>> results;
  runtime.spawn([pool, server] { return serve(*pool, *server).then([server] {}); }).detach();
  for (size_t i = 0; i < 24; ++i)
    results.push(runtime.spawn(ping_pong, client, i, kRounds).join());
  for (auto &result : results)
    EXPECT_EQ(timeout(3 * kTimeoutMs, std::move(result)).await().unwrap_or(0), kRounds);
}
#endif

} // namespace
} // namespace quic
} // namespace xpp
