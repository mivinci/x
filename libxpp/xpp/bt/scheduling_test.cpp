/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "test_helper.h"

#include <cerrno>
#include <cstdint>
#include <utility>

#include <xpp/bt.h>
#include <xpp/bt/transport.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/task/spawn.h>
#include <xpp/test.h>
#include <xpp/test/runtime.h>
#include <xpp/vec.h>

namespace {

template <class T> using Waits = xpp::Vec<xpp::task::JoinHandle<xpp::bt::Result<T>>>;

template <class T> void check_waits(Waits<T> &waits, xpp::bt::ErrorKind error) {
  for (auto &wait : waits) {
    ASSERT_TRUE(wait.is_finished());
    auto result = wait.join().await();
    ASSERT_FALSE(result);
    ASSERT_EQ(result.unwrap_err().kind, error);
  }
}

// Exercise the actual client and driver with a deterministic tracker. The first
// announce can consume time either before polling the job or after its result.
struct Tracker final : xpp::bt::_::Adapter {
  using Reply = xpp::io::Result<uint32_t>;
  explicit Tracker(xpp::test::Runtime &rt) : runtime(rt) {}

  xpp::test::Runtime                      &runtime;
  xpp::Option<xpp::PromiseResolver<Reply>> pending;
  unsigned                                 announces = 0;
  bool                                     stall     = false;
  uint64_t                                 cost      = 0;
  uint64_t                                 deadline  = 0;

  xpp::Promise<Reply> announce(const xBtJobInfo &job) override {
    ++announces;
    if (stall && announces == 1) {
      auto pair = xpp::async<Reply>();
      pending   = std::move(pair.second);
      deadline  = job.deadline_ns;
      runtime.elapse(cost);
      return std::move(pair.first);
    }
    return xpp::resolve(Reply(xpp::ok, 1u));
  }

  xpp::Option<xpp::bt::_::Incoming> poll(const xpp::PromiseContext &) override {
    if (!stall && announces == 1 && cost) {
      runtime.elapse(cost);
      cost = 0;
    }
    return xpp::none;
  }
};

xpp::String magnet() {
  xpp::String uri;
  uri.push_str("magnet:?xt=urn:btih:1111111111111111111111111111111111111111"
               "&tr=wss%3A%2F%2Ftracker.example");
  return uri;
}

struct Store final : MemoryStore {
  using Ready           = xpp::io::Result<xpp::bt::Prepared>;
  using Count           = xpp::io::Result<size_t>;
  unsigned  prepares    = 0;
  unsigned  rejections  = 0;
  unsigned  reads       = 0;
  unsigned *other_reads = nullptr;
  unsigned  first_after = 0;
  bool      scan        = false;

  Store() : MemoryStore(xpp::Arc<StoreState>::make()) {}

  xpp::Promise<Ready> prepare(xpp::bt::Metainfo, xpp::Span<const uint8_t>, bool) override {
    if (++prepares <= rejections) {
      if (prepares == 1)
        return xpp::resolve(Ready(xpp::err, xpp::io::Error::from_xerrno(xErrno_Again)));
      auto pair = xpp::async<Ready>();
      pair.second.reject(xpp::AsyncError::WorkPoolFull);
      return std::move(pair.first);
    }
    xpp::bt::Prepared result;
    result.scan = scan;
    return xpp::resolve(Ready(xpp::ok, std::move(result)));
  }

  xpp::Promise<Count> read(xpp::bt::FileId file, uint64_t offset, xpp::Span<uint8_t> dst) override {
    if (!reads && other_reads) first_after = *other_reads;
    ++reads;
    // The first store has a truncated file, the second an empty file.
    if (other_reads || file || offset + 1 >= Sample::kPiece)
      return xpp::resolve(Count(xpp::ok, 0u));
    dst[0] = 0;
    return xpp::resolve(Count(xpp::ok, 1u));
  }
};

struct PartialWrite final : MemoryStore {
  explicit PartialWrite(bool reject) : MemoryStore(xpp::Arc<StoreState>::make()), full(reject) {}
  bool     full;
  unsigned starts = 0;

  xpp::Promise<xpp::io::Result<size_t>> write(xpp::bt::FileId file, uint64_t offset,
                                              xpp::Span<const uint8_t> data) override {
    using Count = xpp::io::Result<size_t>;
    if (file || offset >= Sample::kPiece) return MemoryStore::write(file, offset, data);
    if (!offset) {
      ++starts;
      if (starts > 1) return xpp::resolve(Count(xpp::err, xpp::io::Error::from_errno(EIO)));
      return MemoryStore::write(file, offset, xpp::Span<const uint8_t>(data.data(), 1));
    }
    if (full) {
      auto pair = xpp::async<Count>();
      pair.second.reject(xpp::AsyncError::WorkPoolFull);
      return std::move(pair.first);
    }
    return xpp::resolve(Count(xpp::err, xpp::io::Error::from_xerrno(xErrno_Again)));
  }
};

void two_stores(bool reject) {
  xpp::test::Runtime runtime;
  auto               builder = local();
  if (reject) builder.limits().max_jobs = 1;
  auto client = builder.build();
  ASSERT_TRUE(client);
  ASSERT_TRUE(client->listening().await());
  Sample sample;
  auto   first = xpp::bt::Metainfo::parse(torrent_bytes(sample));
  sample.a[0] ^= 1;
  auto second = xpp::bt::Metainfo::parse(torrent_bytes(sample));
  ASSERT_TRUE(first && second);
  xpp::bt::AddOptions a, b;
  auto               *slow = new Store;
  auto               *fast = new Store;
  a.storage.reset(slow);
  b.storage.reset(fast);
  slow->rejections = reject ? 10 : 0;
  slow->scan = fast->scan = !reject;
  fast->other_reads       = &slow->reads;
  auto both =
    xpp::all(client->add_torrent(*first, std::move(a)), client->add_torrent(*second, std::move(b)))
      .await();
  ASSERT_TRUE(xpp::get<0>(both) && xpp::get<1>(both));
  runtime.run_until_idle();
  ASSERT_EQ(runtime.now_ms(), 0u);
  ASSERT_EQ(xpp::get<1>(both)->stats().state, xBtState_Active);
  ASSERT_EQ(fast->prepares, 1u);
  if (reject) {
    ASSERT_EQ(slow->prepares, 1u);
    ASSERT_EQ(xpp::get<0>(both)->stats().state, xBtState_PreparingStore);
    runtime.advance(1);
    ASSERT_EQ(slow->prepares, 2u);
    runtime.advance(1);
    EXPECT_EQ(slow->prepares, 2u);
    runtime.advance(1000);
    EXPECT_EQ(slow->prepares, slow->rejections + 1);
  } else {
    EXPECT_GE(slow->reads, static_cast<unsigned>(Sample::kPiece));
    EXPECT_GT(fast->reads, 0u);
    EXPECT_LE(fast->first_after, 128u);
  }
  EXPECT_EQ(xpp::get<0>(both)->stats().state, xBtState_Active);
  close_client(*client);
}

struct Connections {
  xpp::Option<xpp::PromiseWaker> first;
  unsigned                       opened = 0;
  unsigned                       closed = 0;
  bool                           signal = false;
  bool                           eof    = false;
};

struct IdleRead : xpp::_::PromiseNode<xpp::io::Result<size_t>> {
  explicit IdleRead(Connections &connections) : state(connections) {}
  xpp::Option<xpp::io::Result<size_t>> poll(const xpp::PromiseContext &cx) override {
    if (state.eof) return xpp::io::Result<size_t>(xpp::ok, 0u);
    state.first = cx.waker();
    if (state.signal) {
      // This wake and the driver's yield for the rest of the scan coalesce.
      state.eof = true;
      state.first.unwrap().wake();
    }
    return xpp::none;
  }
  Connections &state;
};

struct IdlePipe final : xpp::bt::_::Pipe {
  explicit IdlePipe(Connections &connections) : state(connections), first(state.opened == 0) {
    ++state.opened;
  }
  ~IdlePipe() override {
    ++state.closed;
  }
  xpp::Promise<xpp::io::Result<size_t>> read(uint8_t *, size_t) override {
    if (first) return xpp::_::make_pending<xpp::io::Result<size_t>, IdleRead>(nullptr, state);
    return xpp::after(60000).then([] { return xpp::io::Result<size_t>(xpp::ok, 0u); });
  }
  xErrno write(const uint8_t *, size_t, size_t &) override {
    return xErrno_InvalidState;
  }
  xpp::Promise<xpp::io::Result<void>> writable() override {
    return xpp::resolve(xpp::io::Result<void>(xpp::ok));
  }
  Connections &state;
  bool         first;
};

struct IncomingStreams final : xpp::bt::_::Adapter {
  explicit IncomingStreams(Connections &connections, unsigned count)
      : state(connections), total(count) {}
  xpp::Option<xpp::bt::_::Incoming> poll(const xpp::PromiseContext &) override {
    if (state.opened == total) return xpp::none;
    xpp::bt::_::Incoming incoming;
    incoming.pipe.reset(new IdlePipe(state));
    return incoming;
  }
  Connections &state;
  unsigned     total;
};

} // namespace

TEST(BtScheduling, ReadersAndObserversLeaveRoomForControls) {
  xpp::test::Runtime runtime;
  auto               client = local().build();
  ASSERT_TRUE(client);
  auto meta = xpp::bt::Metainfo::parse(torrent_bytes(Sample{}));
  ASSERT_TRUE(meta);
  auto torrent = client->add_torrent(*meta, memory(xpp::Arc<StoreState>::make())).await();
  ASSERT_TRUE(torrent);
  runtime.run_until_idle();
  Waits<void>       finished;
  Waits<xpp::Bytes> reads;
  for (size_t i = 0; i < xpp::bt::_::Shared::kLimit; ++i) {
    finished.push(runtime.spawn([&] { return torrent->finished(); }));
    reads.push(runtime.spawn([&] { return torrent->read_at(0, 0, 1); }));
  }
  runtime.run_until_idle();
  for (auto &wait : reads)
    ASSERT_FALSE(wait.is_finished());
  for (auto &wait : finished)
    ASSERT_FALSE(wait.is_finished());
  auto overflow = torrent->read_at(0, 0, 1).await();
  ASSERT_FALSE(overflow);
  EXPECT_EQ(overflow.unwrap_err().kind, xpp::bt::ErrorKind::Busy);
  EXPECT_TRUE(client->listening().await());
  ASSERT_TRUE(torrent->pause().await());
  runtime.run_until_idle();
  ASSERT_NO_FATAL_FAILURE(check_waits(reads, xpp::bt::ErrorKind::Paused));
  for (auto &wait : finished)
    ASSERT_FALSE(wait.is_finished());
  ASSERT_TRUE(torrent->resume().await());
  ASSERT_TRUE(torrent->remove().await());
  runtime.run_until_idle();
  ASSERT_NO_FATAL_FAILURE(check_waits(finished, xpp::bt::ErrorKind::Removed));
  close_client(*client);
}

TEST(BtScheduling, MetadataObserversSurvivePauseAndSettleOnClose) {
  xpp::test::Runtime runtime;
  auto client = local().webtorrent(xpp::Own<xpp::bt::_::Adapter>(new Tracker(runtime))).build();
  ASSERT_TRUE(client);
  auto torrent = client->add_magnet(magnet()).await();
  ASSERT_TRUE(torrent);
  Waits<xpp::bt::Metainfo> waiting;
  for (size_t i = 0; i < xpp::bt::_::Shared::kLimit; ++i)
    waiting.push(runtime.spawn([&] { return torrent->metadata(); }));
  runtime.run_until_idle();
  ASSERT_TRUE(torrent->pause().await());
  for (auto &wait : waiting)
    ASSERT_FALSE(wait.is_finished());
  close_client(*client);
  runtime.run_until_idle();
  check_waits(waiting, xpp::bt::ErrorKind::Closed);
}

TEST(BtScheduling, CompletionRemainsVisibleToASuspendedObserverAfterRemoval) {
  xpp::test::Runtime observer;
  auto               owner = xpp::Runtime::builder().workers(1).build();
  ASSERT_TRUE(owner);
  auto client = owner->block_on([] { return local().build(); });
  ASSERT_TRUE(client);
  Sample sample;
  auto   files = xpp::Arc<StoreState>::make();
  files->files = {{sample.a, sample.b}};
  files->scan  = true;
  auto torrent = client->add_torrent(torrent_bytes(sample), memory(files)).await();
  ASSERT_TRUE(torrent);
  ASSERT_TRUE(torrent->finished().await());
  ASSERT_TRUE(torrent->pause().await());
  auto pending = observer.spawn([&] { return torrent->finished(); });
  observer.run_until_idle();
  ASSERT_FALSE(pending.is_finished());
  // Keep the observing loop stopped across both transitions.
  ASSERT_TRUE(owner->block_on([&] { return torrent->resume(); }));
  ASSERT_TRUE(owner->block_on([&] { return torrent->remove(); }));
  observer.run_until_idle();
  ASSERT_TRUE(pending.is_finished());
  EXPECT_TRUE(pending.join().await());
  auto late = torrent->finished().await();
  ASSERT_FALSE(late);
  EXPECT_EQ(late.unwrap_err().kind, xpp::bt::ErrorKind::Removed);
  client->close();
  ASSERT_TRUE(client->closed().await());
  owner->shutdown();
}

TEST(BtScheduling, ReadCapacityResumesAfterCancellationAndAllowsSmallerReads) {
  for (bool slot : {true, false}) {
    xpp::test::Runtime runtime;
    auto               builder  = local();
    builder.limits().max_reads  = slot ? 1 : 2;
    builder.limits().read_bytes = 2;
    auto client                 = builder.build();
    ASSERT_TRUE(client);
    auto meta = xpp::bt::Metainfo::parse(torrent_bytes(Sample{}));
    ASSERT_TRUE(meta);
    auto torrent = client->add_torrent(*meta, memory(xpp::Arc<StoreState>::make())).await();
    ASSERT_TRUE(torrent);
    auto first = runtime.spawn([&] { return torrent->read_at(0, 0, 1); });
    runtime.run_until_idle();
    auto next = runtime.spawn([&] { return torrent->read_at(0, 0, slot ? 0 : 2); });
    runtime.run_until_idle();
    ASSERT_FALSE(first.is_finished());
    ASSERT_FALSE(next.is_finished());
    if (!slot) {
      auto empty = runtime.spawn([&] { return torrent->read_at(0, 0, 0); });
      runtime.run_until_idle();
      ASSERT_TRUE(empty.is_finished());
      EXPECT_TRUE(empty.join().await());
    }
    first.abort();
    runtime.run_until_idle();
    ASSERT_TRUE(first.is_finished());
    auto cancelled = first.join().into_result().await();
    ASSERT_FALSE(cancelled);
    EXPECT_EQ(cancelled.unwrap_err(), xpp::AsyncError::Cancelled);
    if (slot) {
      ASSERT_TRUE(next.is_finished());
      EXPECT_TRUE(next.join().await());
    } else {
      ASSERT_TRUE(torrent->remove().await());
      auto result = next.join().await();
      ASSERT_FALSE(result);
      EXPECT_EQ(result.unwrap_err().kind, xpp::bt::ErrorKind::Removed);
    }
    close_client(*client);
  }
}

TEST(BtScheduling, ReadSeesTheControlBeforeItInTheInbox) {
  xpp::test::Runtime runtime;
  auto               client = local().build();
  ASSERT_TRUE(client);
  auto meta = xpp::bt::Metainfo::parse(torrent_bytes(Sample{}));
  ASSERT_TRUE(meta);
  auto torrent = client->add_torrent(*meta, memory(xpp::Arc<StoreState>::make())).await();
  ASSERT_TRUE(torrent);
  runtime.run_until_idle();
  auto pause = xpp::all(torrent->pause(), torrent->read_at(0, 0, 0)).await();
  ASSERT_TRUE(xpp::get<0>(pause));
  ASSERT_FALSE(xpp::get<1>(pause));
  EXPECT_EQ(xpp::get<1>(pause).unwrap_err().kind, xpp::bt::ErrorKind::Paused);
  auto resume = xpp::all(torrent->resume(), torrent->read_at(0, 0, 0)).await();
  EXPECT_TRUE(xpp::get<0>(resume));
  EXPECT_TRUE(xpp::get<1>(resume));
  close_client(*client);
}

TEST(BtScheduling, SplitScanRevisitsAnAlreadyPolledConnectionThenParks) {
  Connections        state;
  xpp::test::Runtime runtime;
  auto               builder = local();
  const auto         count   = builder.limits().max_connections;
  builder.webtorrent(xpp::Own<xpp::bt::_::Adapter>(new IncomingStreams(state, count)));
  auto client = builder.build();
  ASSERT_TRUE(client);
  ASSERT_TRUE(client->listening().await());
  runtime.run_until_idle();
  ASSERT_EQ(state.opened, count);
  ASSERT_EQ(state.closed, 0u);
  ASSERT_TRUE(state.first);
  state.signal = true;
  state.first.unwrap().wake();
  runtime.run_until_idle();
  EXPECT_EQ(state.closed, 1u);
  EXPECT_EQ(runtime.now_ms(), 0u);
  close_client(*client);
  EXPECT_EQ(state.closed, count);
}

TEST(BtScheduling, RejectionReleasesTheOnlySlotUntilRetry) {
  two_stores(true);
}

TEST(BtScheduling, RejectionAfterAPrefixNeverReplaysTheWrite) {
  xpp::test::Runtime runtime(xpp::test::Clock::Real);
  auto               seed = local().build();
  ASSERT_TRUE(seed);
  Sample sample;
  auto   files = xpp::Arc<StoreState>::make();
  files->files = {{sample.a, sample.b}};
  files->scan  = true;
  auto upload  = memory(files);
  upload.seed  = true;
  auto bytes   = torrent_bytes(sample);
  auto source  = seed->add_torrent(bytes, std::move(upload)).await();
  ASSERT_TRUE(source && source->finished().await());
  auto address = seed->listening().await();
  ASSERT_TRUE(address);
  for (bool full : {false, true}) {
    auto client = local().build();
    ASSERT_TRUE(client);
    xpp::bt::AddOptions options;
    auto               *store = new PartialWrite(full);
    options.storage.reset(store);
    options.peers.push(xpp::bt::Peer(*address));
    auto task = client->add_torrent(bytes, std::move(options)).await();
    ASSERT_TRUE(task);
    auto done = xpp::timeout(5000, task->finished()).await();
    ASSERT_TRUE(done && !done.unwrap());
    EXPECT_EQ(done.unwrap().unwrap_err().kind, xpp::bt::ErrorKind::Storage);
    EXPECT_EQ(done.unwrap().unwrap_err().cause, xErrno_SysError);
    EXPECT_EQ(store->starts, 1u);
    close_client(*client);
  }
  close_client(*seed);
}

TEST(BtScheduling, ShortReadsShareTheTurn) {
  two_stores(false);
}

TEST(BtScheduling, DeadlinesIncludeWorkBeforeArming) {
  for (bool stall : {false, true}) {
    xpp::test::Runtime runtime;
    auto              *tracker = new Tracker(runtime);
    tracker->stall             = stall;
    tracker->cost              = 37;
    auto client                = local().webtorrent(xpp::Own<xpp::bt::_::Adapter>(tracker)).build();
    ASSERT_TRUE(client);
    ASSERT_TRUE(client->listening().await());
    auto add = runtime.spawn([&] { return client->add_magnet(magnet()); });
    runtime.run_until_idle();
    ASSERT_TRUE(add.is_finished());
    auto torrent = add.join().await();
    ASSERT_TRUE(torrent);
    ASSERT_EQ(runtime.now_ms(), 37u);
    ASSERT_EQ(tracker->announces, 1u);
    uint64_t due = stall ? tracker->deadline / 1000000 : 1000;
    ASSERT_GT(due, runtime.now_ms());
    runtime.advance(due - runtime.now_ms() - 1);
    ASSERT_EQ(tracker->announces, 1u);
    if (stall) ASSERT_TRUE(tracker->pending && tracker->pending.unwrap().is_pending());
    runtime.advance(1);
    if (stall) {
      EXPECT_FALSE(tracker->pending.unwrap().is_pending());
    } else {
      EXPECT_EQ(tracker->announces, 2u);
    }
    close_client(*client);
  }
}

TEST(BtScheduling, ReadyNetworkResultWinsAtDeadlineAndPauseCancelsReannounce) {
  xpp::test::Runtime runtime;
  auto              *tracker = new Tracker(runtime);
  tracker->stall             = true;
  auto client                = local().webtorrent(xpp::Own<xpp::bt::_::Adapter>(tracker)).build();
  ASSERT_TRUE(client);
  auto torrent = client->add_magnet(magnet()).await();
  ASSERT_TRUE(torrent);
  runtime.run_until_idle();
  ASSERT_TRUE(tracker->pending && tracker->pending.unwrap().is_pending());
  runtime.elapse_ns(tracker->deadline - runtime.now_ns());
  tracker->pending.unwrap().resolve(Tracker::Reply(xpp::ok, 1u));
  runtime.run_until_idle();
  runtime.advance(999);
  EXPECT_EQ(tracker->announces, 1u);
  runtime.advance(1);
  ASSERT_EQ(tracker->announces, 2u);
  ASSERT_TRUE(torrent->pause().await());
  auto stopped = tracker->announces;
  runtime.advance(2000);
  EXPECT_EQ(tracker->announces, stopped);
  close_client(*client);
}
