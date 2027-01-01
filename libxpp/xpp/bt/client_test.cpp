/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "test_helper.h"

#include <xpp/bt.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/string.h>
#include <xpp/sync/notify.h>
#include <xpp/test/runtime.h>
#include <xpp/tuple.h>

#include <x/base/hex.h>

namespace {

xpp::String magnet(const xBtInfoHash &hash) {
  const bool v2 = hash.kind == xBtHashKind_V2;
  char       hex[65];
  size_t     size = sizeof(hex);
  EXPECT_EQ(xHexEncode(hash.bytes, v2 ? 32 : 20, hex, &size), 0);
  xpp::String uri;
  uri.push_str(v2 ? "magnet:?xt=urn:btmh:1220" : "magnet:?xt=urn:btih:");
  uri.push_str(hex);
  return uri;
}

} // namespace

TEST(BtClient, TcpDownloadThroughShortStorageTransfers) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           seed   = local().build();
  auto           client = local().build();
  ASSERT_TRUE(seed && client);
  download_pair(*seed, *client, xpp::bt::Transport::Tcp);
}

TEST(BtClient, HybridMagnetAcquiresProofsAndRetiresPendingAlias) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           seed   = local().build();
  auto           client = local().build();
  ASSERT_TRUE(seed && client);
  Sample sample;
  auto   text = sample.torrent(true, true);
  auto   meta = xpp::bt::Metainfo::parse(xpp::Bytes::from(text.data(), text.size()));
  ASSERT_TRUE(meta);
  auto files   = xpp::Arc<StoreState>::make();
  files->scan  = true;
  files->files = {{sample.a, sample.b}};
  auto upload  = memory(files);
  upload.seed  = true;
  auto source  = seed->add_torrent(*meta, std::move(upload)).await();
  ASSERT_TRUE(source);
  ASSERT_TRUE(source->finished().await());

  // Register the other identity before the owner verifies the dictionary.
  // It has no productive connection and must never prepare another store.
  auto unused = xpp::Arc<StoreState>::make();
  auto alias  = memory(unused);
  auto self   = client->listening().await();
  ASSERT_TRUE(self);
  alias.peers.push(xpp::bt::Peer(*self));
  auto other = client->add_magnet(magnet(meta->info().v2), std::move(alias)).await();
  ASSERT_TRUE(other);
  ASSERT_TRUE(other->pause().await());
  auto target = xpp::Arc<StoreState>::make();
  auto get    = memory(target);
  auto addr   = seed->listening().await();
  ASSERT_TRUE(addr);
  get.peers.push(xpp::bt::Peer(*addr));
  auto task = client->add_magnet(magnet(meta->info().v1), std::move(get)).await();
  ASSERT_TRUE(task);
  auto done = xpp::timeout(5000, task->finished()).await();
  ASSERT_TRUE(done && done.unwrap());
  EXPECT_EQ(target->files, files->files);
  EXPECT_EQ(target->prepares, 1u);
  EXPECT_EQ(unused->prepares, 0u);
  auto error = other->metadata().await();
  ASSERT_FALSE(error);
  EXPECT_EQ(error.unwrap_err().kind, xpp::bt::ErrorKind::DuplicateTorrent);
  EXPECT_EQ(error.unwrap_err().duplicate, task->id());
  auto failed = other->states();
  auto last   = failed.next().await();
  ASSERT_TRUE(last);
  EXPECT_EQ(last.unwrap().state, xBtState_Failed);
  ASSERT_TRUE(other->remove().await());
  EXPECT_FALSE(failed.next().await());
  for (auto &hash : {meta->info().v1, meta->info().v2}) {
    auto found = client->find(hash);
    ASSERT_TRUE(found);
    EXPECT_EQ(found.unwrap().id(), task->id());
  }
  auto v1 = meta->info().v1;
  auto v2 = meta->info().v2;
  v1.bytes[31] ^= 1;
  v2.bytes[31] ^= 1;
  EXPECT_TRUE(client->find(v1));
  EXPECT_FALSE(client->find(v2));
  ASSERT_TRUE(task->remove().await());
  EXPECT_FALSE(client->find(meta->info().v1));
  EXPECT_FALSE(client->find(meta->info().v2));
  close_client(*client);
  close_client(*seed);
}

TEST(BtClient, OnDemandReaderPauseAndRecheck) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  Sample         sample;
  auto           seed   = local().build();
  auto           client = local().build();
  ASSERT_TRUE(seed && client);
  auto upload   = xpp::Arc<StoreState>::make();
  upload->files = {{sample.a, sample.b}};
  upload->scan  = true;
  auto options  = memory(upload);
  options.seed  = true;
  auto data     = torrent_bytes(sample);
  auto source   = seed->add_torrent(data, std::move(options)).await();
  ASSERT_TRUE(source);
  ASSERT_TRUE(source->finished().await());
  auto address = seed->listening().await();
  ASSERT_TRUE(address);
  auto files = xpp::Arc<StoreState>::make();
  auto add   = memory(files);
  add.mode   = xpp::bt::Mode::OnDemand;
  add.peers.push(xpp::bt::Peer(*address));
  auto task = client->add_torrent(data, std::move(add)).await();
  ASSERT_TRUE(task);
  auto metadata = task->metadata().await();
  ASSERT_TRUE(metadata);
  auto found = client->find(metadata->info().v1);
  ASSERT_TRUE(found);
  EXPECT_EQ(found.unwrap().id(), task->id());
  auto events = task->states();
  auto state  = events.next().await();
  ASSERT_TRUE(state);
  EXPECT_EQ(state.unwrap().id, task->id());
  auto no_publication = task->finished().await();
  ASSERT_FALSE(no_publication);
  EXPECT_EQ(no_publication.unwrap_err().kind, xpp::bt::ErrorKind::InvalidState);
  auto reader = task->reader(1);
  ASSERT_TRUE(reader);
  uint8_t dst[3200] = {};
  auto    ready     = xpp::timeout(5000, xpp::io::read_exact(*reader, dst, sizeof(dst))).await();
  ASSERT_TRUE(ready);
  ASSERT_TRUE(ready.unwrap());
  EXPECT_EQ(std::memcmp(dst, sample.b.data(), sizeof(dst)), 0);
  EXPECT_EQ(reader->position(), sizeof(dst));
  ASSERT_TRUE(reader->seek(sample.b.size()));
  auto eof = reader->read(dst, sizeof(dst)).await();
  ASSERT_TRUE(eof);
  EXPECT_EQ(*eof, 0u);
  ASSERT_TRUE(task->pause().await());
  EXPECT_EQ(task->stats().state, xBtState_Paused);
  EXPECT_EQ(task->stats().durable_bytes, 29232u);
  EXPECT_EQ(task->stats().wire_received, 29232u);
  EXPECT_FALSE(files->checkpoint.empty());
  ASSERT_TRUE(task->remove().await());
  EXPECT_EQ(files->closed, 1u);
  auto retired = task->reader(1);
  ASSERT_FALSE(retired);
  EXPECT_EQ(retired.unwrap_err().kind, xpp::bt::ErrorKind::Removed);
  auto again    = memory(files);
  again.mode    = xpp::bt::Mode::OnDemand;
  auto restored = client->add_torrent(data, std::move(again)).await();
  ASSERT_TRUE(restored);
  EXPECT_NE(restored->id(), task->id());
  auto saved = xpp::timeout(3000, restored->read_at(1, 0, 2048)).await();
  ASSERT_TRUE(saved);
  ASSERT_TRUE(saved.unwrap());
  EXPECT_EQ(saved.unwrap()->size(), 2048u);
  EXPECT_EQ(restored->stats().wire_received, 0u);
  close_client(*client);
  close_client(*seed);
}

TEST(BtClient, SelectionAndPublicationRetry) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  Sample         sample;
  auto           client = local().build();
  ASSERT_TRUE(client);
  auto files           = xpp::Arc<StoreState>::make();
  files->files         = {{sample.a, sample.b}};
  files->scan          = true;
  files->publish_error = true;
  auto choose          = memory(files);
  choose.mode          = xpp::bt::Mode::Selected;
  choose.files.push(1);
  auto task = client->add_torrent(torrent_bytes(sample), std::move(choose)).await();
  ASSERT_TRUE(task);
  auto result = task->finished().await();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.unwrap_err().kind, xpp::bt::ErrorKind::Storage);
  EXPECT_EQ(result.unwrap_err().system_error, EIO);
  files->publish_error = false;
  ASSERT_TRUE(task->resume().await());
  ASSERT_TRUE(task->finished().await());
  EXPECT_EQ(files->published, 1u);
  EXPECT_EQ(files->prepares, 1u);
  EXPECT_EQ(task->stats().wanted_bytes, 22000u);
  EXPECT_EQ(task->stats().available_bytes, 29232u);
  auto not_selected = task->reader(0);
  ASSERT_FALSE(not_selected);
  EXPECT_EQ(not_selected.unwrap_err().kind, xpp::bt::ErrorKind::NotSelected);
  close_client(*client);
}

TEST(BtClient, RecheckIncludesPiecesWrittenAfterCheckpoint) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           client = local().build();
  ASSERT_TRUE(client);
  Sample sample;
  auto   data     = torrent_bytes(sample);
  auto   files    = xpp::Arc<StoreState>::make();
  files->files[0] = sample.a.slice(0, Sample::kPiece);
  files->scan     = true;
  auto options    = memory(files);
  options.mode    = xpp::bt::Mode::OnDemand;
  auto first      = client->add_torrent(data, std::move(options)).await();
  ASSERT_TRUE(first);
  ASSERT_TRUE(first->read_at(0, 0, 1).await());
  ASSERT_TRUE(first->pause().await());
  EXPECT_EQ(first->stats().durable_bytes, 32768u);
  ASSERT_TRUE(first->remove().await());
  // The second piece reached disk, but the process exited before saving it.
  files->files  = {{sample.a, sample.b}};
  auto restored = client->add_torrent(data, memory(files)).await();
  ASSERT_TRUE(restored);
  auto done = xpp::timeout(3000, restored->finished()).await();
  ASSERT_TRUE(done);
  ASSERT_TRUE(done.unwrap());
  EXPECT_EQ(restored->stats().available_bytes, 62000u);
  EXPECT_EQ(restored->stats().durable_bytes, 62000u);
  EXPECT_EQ(restored->stats().checkpoint, 2u);
  EXPECT_EQ(restored->stats().wire_received, 0u);
  EXPECT_EQ(files->writes, 0u);
  close_client(*client);
}

TEST(BtClient, PauseAndResumeAreSerializedEvenWhenIdle) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           client = local().build();
  ASSERT_TRUE(client);
  Sample sample;
  auto   files = xpp::Arc<StoreState>::make();
  files->files = {{sample.a, sample.b}};
  files->scan  = true;
  auto task    = client->add_torrent(torrent_bytes(sample), memory(files)).await();
  ASSERT_TRUE(task);
  ASSERT_TRUE(task->finished().await());
  auto both = xpp::timeout(2000, xpp::all(task->pause(), task->resume())).await();
  ASSERT_TRUE(both);
  ASSERT_TRUE(xpp::get<0>(both.unwrap()));
  ASSERT_TRUE(xpp::get<1>(both.unwrap()));
  EXPECT_EQ(task->stats().state, xBtState_Completed);
  close_client(*client);
}

TEST(BtClient, CancelledStateWaitCanSubscribeAgain) {
  xpp::test::Runtime runtime;
  auto               client = local().build();
  ASSERT_TRUE(client);
  auto meta = xpp::bt::Metainfo::parse(torrent_bytes(Sample{}));
  ASSERT_TRUE(meta);
  auto options = memory(xpp::Arc<StoreState>::make());
  options.mode = xpp::bt::Mode::OnDemand;
  auto task    = client->add_torrent(*meta, std::move(options)).await();
  ASSERT_TRUE(task);
  ASSERT_TRUE(task->pause().await());
  auto stream = task->states();
  auto first  = stream.next().await();
  ASSERT_TRUE(first);
  EXPECT_EQ(first.unwrap().state, xBtState_Paused);

  auto cancelled = runtime.spawn([&] { return xpp::timeout(5, stream.next()); });
  runtime.run_until_idle();
  ASSERT_FALSE(cancelled.is_finished());
  runtime.advance(5);
  ASSERT_TRUE(cancelled.is_finished());
  EXPECT_FALSE(cancelled.join().await());

  // The retry has no timer. Only a notification from the driver can wake it.
  auto next = runtime.spawn([&] { return stream.next(); });
  runtime.run_until_idle();
  ASSERT_FALSE(next.is_finished());
  ASSERT_TRUE(task->resume().await());
  runtime.run_until_idle();
  ASSERT_TRUE(next.is_finished());
  auto resumed = next.join().await();
  ASSERT_TRUE(resumed);
  EXPECT_EQ(resumed.unwrap().state, xBtState_Active);
  ASSERT_TRUE(task->remove().await());
  auto last = stream.next().await();
  ASSERT_TRUE(last);
  EXPECT_EQ(last.unwrap().state, xBtState_Removed);
  EXPECT_FALSE(stream.next().await());
  close_client(*client);
}

TEST(BtClient, WorkersShareOneDriverAndIndependentStateWaits) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           runtime = xpp::Runtime::builder().workers(4).build();
  ASSERT_TRUE(runtime);
  auto workers = runtime->executors();
  auto client  = workers[0].spawn([] { return local().build(); }).join().await();
  ASSERT_TRUE(client);
  Sample sample;
  auto   meta = xpp::bt::Metainfo::parse(torrent_bytes(sample));
  ASSERT_TRUE(meta);
  auto files   = xpp::Arc<StoreState>::make();
  files->files = {{sample.a, sample.b}};
  files->scan  = true;
  auto options = memory(files);
  options.mode = xpp::bt::Mode::Selected;
  options.files.push(1);
  options.files.push(0);
  options.files.push(1);
  auto task = client->add_torrent(*meta, std::move(options)).await();
  ASSERT_TRUE(task);
  ASSERT_TRUE(task->finished().await());

  auto                                  hash = meta->info().v1;
  xpp::Vec<xpp::task::JoinHandle<bool>> reads;
  for (size_t i = 0; i < 64; ++i) {
    reads.push(runtime->spawn(
      [](xpp::bt::Client copy, xpp::bt::InfoHash key, size_t offset, uint8_t expected) {
        auto found = copy.find(key);
        if (!found || found.unwrap().stats().state != xBtState_Completed)
          return xpp::resolve(false);
        return found.unwrap().read_at(1, offset, 1).then([expected](xpp::bt::Result<xpp::Bytes> r) {
          return r && r->size() == 1 && r->data()[0] == expected;
        });
      },
      *client, hash, i, static_cast<uint8_t>(sample.b[i])));
  }
  for (auto &read : reads)
    ASSERT_TRUE(xpp::timeout(5000, read.join()).await().unwrap_or(false));

  auto ready = xpp::Arc<xpp::sync::Notify>::make();
  auto watch = [ready](xpp::Promise<xpp::Option<xpp::bt::Stats>> next) {
    // all() polls in argument order. Signal only after next() has registered.
    return xpp::all(std::move(next), xpp::lazy([ready] { ready->notify_one(); }));
  };
  auto first  = task->states();
  auto second = task->states();
  ASSERT_TRUE(first.next().await());
  ASSERT_TRUE(second.next().await());
  auto watching = workers[1].spawn(watch, first.next());
  auto dropped  = workers[2].spawn(watch, second.next());
  ASSERT_TRUE(xpp::timeout(5000, ready->notified()).await());
  ASSERT_TRUE(xpp::timeout(5000, ready->notified()).await());
  dropped.abort();
  auto cancelled = xpp::timeout(5000, dropped.join().into_result()).await();
  ASSERT_TRUE(cancelled);
  ASSERT_FALSE(cancelled.unwrap());
  EXPECT_EQ(cancelled.unwrap().unwrap_err(), xpp::AsyncError::Cancelled);
  auto retry = workers[3].spawn(watch, second.next());
  ASSERT_TRUE(xpp::timeout(5000, ready->notified()).await());
  auto pause = workers[2].spawn([](xpp::bt::Torrent t) { return t.pause(); }, *task);
  ASSERT_TRUE(pause.join().await());
  for (auto *observer : {&watching, &retry}) {
    auto result = xpp::timeout(5000, observer->join()).await();
    ASSERT_TRUE(result);
    auto &state = xpp::get<0>(result.unwrap());
    ASSERT_TRUE(state);
    EXPECT_EQ(state.unwrap().id, task->id());
    EXPECT_TRUE(state.unwrap().state == xBtState_Pausing ||
                state.unwrap().state == xBtState_Paused);
  }
  auto closing = workers[3].spawn(
    [](xpp::bt::Client copy) {
      copy.close();
      return copy.closed();
    },
    *client);
  ASSERT_TRUE(closing.join().await());
  EXPECT_FALSE(client->find(hash));
  EXPECT_EQ(files->closed, 1u);
  for (auto *stream : {&first, &second}) {
    auto last = stream->next().await();
    ASSERT_TRUE(last);
    EXPECT_EQ(last.unwrap().state, xBtState_Removed);
    EXPECT_FALSE(stream->next().await());
  }
}

TEST(BtClient, StorageCloseFailureReachesRemoveAndClosed) {
  for (bool remove : {true, false}) {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto           client = local().build();
    ASSERT_TRUE(client);
    Sample sample;
    auto   files       = xpp::Arc<StoreState>::make();
    files->files       = {{sample.a, sample.b}};
    files->scan        = true;
    files->close_error = true;
    auto task          = client->add_torrent(torrent_bytes(sample), memory(files)).await();
    ASSERT_TRUE(task);
    ASSERT_TRUE(task->finished().await());
    if (!remove) client->close();
    auto result = (remove ? task->remove() : client->closed()).await();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.unwrap_err().kind, xpp::bt::ErrorKind::Storage);
    EXPECT_EQ(result.unwrap_err().system_error, EIO);
    EXPECT_EQ(files->closed, 1u);
    EXPECT_EQ(task->stats().state, xBtState_Removed);
    if (remove) {
      close_client(*client);
    } else {
      auto late = client->closed().await();
      ASSERT_FALSE(late);
      EXPECT_EQ(late.unwrap_err().kind, xpp::bt::ErrorKind::Storage);
      EXPECT_EQ(late.unwrap_err().system_error, EIO);
    }
  }
}

TEST(BtClient, CloseObserversLeaveCommandCapacityAvailable) {
  xpp::test::Runtime runtime;
  auto               client = local().build();
  ASSERT_TRUE(client);
  ASSERT_TRUE(client->listening().await());
  xpp::Vec<xpp::task::JoinHandle<xpp::bt::Result<void>>> observers;
  for (size_t i = 0; i < xpp::bt::_::Shared::kLimit; ++i)
    observers.push(runtime.spawn([&] { return client->closed(); }));
  runtime.run_until_idle();
  for (auto &observer : observers)
    ASSERT_FALSE(observer.is_finished());
  EXPECT_TRUE(client->listening().await());
  client->close();
  runtime.run_until_idle();
  for (auto &observer : observers) {
    ASSERT_TRUE(observer.is_finished());
    ASSERT_TRUE(observer.join().await());
  }
}

TEST(BtClient, DeliveredTerminalSnapshotReleasesTheSessionBeforeEof) {
  xpp::test::Runtime                       runtime;
  xpp::Promise<xpp::bt::Result<void>>      closed;
  xpp::Option<xpp::Stream<xpp::bt::Stats>> states;
  {
    auto client = local().build();
    ASSERT_TRUE(client);
    closed    = client->closed();
    auto meta = xpp::bt::Metainfo::parse(torrent_bytes(Sample{}));
    ASSERT_TRUE(meta);
    auto task = client->add_torrent(*meta, memory(xpp::Arc<StoreState>::make())).await();
    ASSERT_TRUE(task);
    states = task->states();
    ASSERT_TRUE(task->remove().await());
    auto last = states.unwrap().next().await();
    ASSERT_TRUE(last);
    ASSERT_EQ(last.unwrap().state, xBtState_Removed);
  }
  auto result = xpp::timeout(5, std::move(closed)).await();
  ASSERT_TRUE(result && result.unwrap());
  EXPECT_FALSE(states.unwrap().next().await());
}

TEST(BtClient, OwnerShutdownEndsStateWaitWithoutRepeatingTheLastSnapshot) {
  xpp::test::Runtime observer;
  auto               owner = xpp::Runtime::builder().workers(1).build();
  ASSERT_TRUE(owner);
  auto client = owner->block_on([] { return local().build(); });
  ASSERT_TRUE(client);
  auto meta = xpp::bt::Metainfo::parse(torrent_bytes(Sample{}));
  ASSERT_TRUE(meta);
  auto task = client->add_torrent(*meta, memory(xpp::Arc<StoreState>::make())).await();
  ASSERT_TRUE(task);
  ASSERT_TRUE(task->pause().await());
  auto states = task->states();
  ASSERT_TRUE(states.next().await());
  auto next   = observer.spawn([&] { return states.next(); });
  auto closed = observer.spawn([&] { return client->closed(); });
  observer.run_until_idle();
  ASSERT_FALSE(next.is_finished());
  ASSERT_FALSE(closed.is_finished());
  owner->shutdown();
  observer.run_until_idle();
  ASSERT_TRUE(next.is_finished());
  ASSERT_TRUE(closed.is_finished());
  EXPECT_FALSE(next.join().await());
  auto result = closed.join().await();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.unwrap_err().kind, xpp::bt::ErrorKind::Closed);
  EXPECT_FALSE(client->find(meta->info().v1));
}

TEST(BtClient, ClosingObserverAndDroppedReadDoNotRetainTheClient) {
  uint8_t                             dst = 42;
  xpp::test::Runtime                  runtime;
  xpp::Promise<xpp::bt::Result<void>> closed;
  {
    auto client = local().build();
    ASSERT_TRUE(client);
    closed = client->closed();
    Sample sample;
    auto   options = memory(xpp::Arc<StoreState>::make());
    options.mode   = xpp::bt::Mode::OnDemand;
    auto task      = client->add_torrent(torrent_bytes(sample), std::move(options)).await();
    ASSERT_TRUE(task);
    auto reader = task->reader(0);
    ASSERT_TRUE(reader);
    auto pending = runtime.spawn([&] { return xpp::timeout(5, reader->read(&dst, 1)); });
    runtime.run_until_idle();
    ASSERT_FALSE(pending.is_finished());
    auto seek = reader->seek(42);
    ASSERT_FALSE(seek);
    EXPECT_EQ(seek.unwrap_err().kind, xpp::bt::ErrorKind::Busy);
    auto concurrent = reader->read(&dst, 1).await();
    ASSERT_FALSE(concurrent);
    EXPECT_EQ(concurrent.unwrap_err().raw_xerrno(), xErrno_Busy);
    runtime.advance(5);
    ASSERT_TRUE(pending.is_finished());
    EXPECT_FALSE(pending.join().await());
    EXPECT_EQ(dst, 42u);
    EXPECT_EQ(reader->position(), 0u);
    EXPECT_TRUE(reader->seek(42));
  }
  auto done = xpp::timeout(3000, std::move(closed)).await();
  ASSERT_TRUE(done);
  EXPECT_TRUE(done.unwrap());
}
