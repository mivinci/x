/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * mpsc_test.cpp — Tests for xpp::sync::mpsc.
 */
#include <future>
#include <stdexcept>
#include <thread>

#include <gtest/gtest.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/sync/mpsc.h>
#include <xpp/task/spawn.h>

xpp::Promise<void> do_send_recv() {
  auto [tx, rx] = xpp::sync::mpsc::channel<int>(4);
  co_await tx.send(1);
  co_await tx.send(2);
  tx.close();

  auto v1 = co_await rx.recv();
  auto v2 = co_await rx.recv();
  auto v3 = co_await rx.recv();

  EXPECT_TRUE(v1.is_some());
  EXPECT_EQ(v1.unwrap(), 1);
  EXPECT_TRUE(v2.is_some());
  EXPECT_EQ(v2.unwrap(), 2);
  EXPECT_TRUE(v3.is_none());
  co_return;
}

TEST(MpscTest, SendRecv) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_send_recv().await();
}

xpp::Promise<void> do_multi_producer() {
  auto [tx, rx] = xpp::sync::mpsc::channel<int>(8);
  auto tx2      = tx;

  co_await tx.send(10);
  co_await tx2.send(20);
  tx.close();

  EXPECT_EQ((co_await rx.recv()).unwrap(), 10);
  EXPECT_EQ((co_await rx.recv()).unwrap(), 20);
  co_return;
}

TEST(MpscTest, MultiProducer) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_multi_producer().await();
}

xpp::Promise<void> do_buffer_full() {
  auto [tx, rx] = xpp::sync::mpsc::channel<int>(2);

  co_await tx.send(1);
  co_await tx.send(2);
  auto send_p = tx.send(3);
  EXPECT_EQ((co_await rx.recv()).unwrap(), 1);
  co_await std::move(send_p);
  tx.close();
  co_return;
}

TEST(MpscTest, BufferFull) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_buffer_full().await();
}

xpp::Promise<void> do_buffer_full_retry_value_correct() {
  // Verifies that when send() retries after a full buffer,
  // the original value is preserved — not lost to a moved-from state.
  auto [tx, rx] = xpp::sync::mpsc::channel<int>(1);

  co_await tx.send(100);      // fills the single slot
  auto send_p = tx.send(200); // blocks, value must survive retry

  EXPECT_EQ((co_await rx.recv()).unwrap(), 100); // drain
  co_await std::move(send_p);                    // should now succeed
  EXPECT_EQ((co_await rx.recv()).unwrap(), 200); // value must be 200

  tx.close();
  co_return;
}

TEST(MpscTest, BufferFullRetryValueCorrect) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_buffer_full_retry_value_correct().await();
}

TEST(MpscTest, AbortingNotifiedWriterReleasesNextWriter) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto [tx, rx] = xpp::sync::mpsc::channel<int>(1);
  ASSERT_TRUE(tx.try_send(0).is_ok());
  auto executor = xpp::Executor::current();
  auto first    = executor.spawn([&] { return tx.send(1); });
  auto second   = executor.spawn([&] { return tx.send(2); });
  loop.run(xpp::RunMode::NoWait);
  EXPECT_EQ(rx.try_recv().unwrap(), 0);
  first.abort();
  EXPECT_THROW(first.join().await(), xpp::TaskCancelled);
  loop.run(xpp::RunMode::NoWait);
  auto result = rx.try_recv();
  ASSERT_TRUE(result.is_ok());
  EXPECT_EQ(result.unwrap(), 2);
  second.join().await();
}

TEST(MpscTest, SenderAssignmentClosesOnlyTheReplacedChannel) {
  auto a  = xpp::sync::mpsc::channel<int>(1);
  auto b  = xpp::sync::mpsc::channel<int>(1);
  a.first = std::move(b.first);
  EXPECT_EQ(a.second.try_recv().unwrap_err(), xpp::sync::mpsc::TryRecvError::Closed);
  EXPECT_TRUE(a.first.try_send(1).is_ok());
  EXPECT_EQ(b.second.try_recv().unwrap(), 1);

  auto c = xpp::sync::mpsc::channel<int>();
  auto d = xpp::sync::mpsc::channel<int>();
  { auto copy = c.first; }
  ASSERT_TRUE(c.first.try_send(2));
  EXPECT_EQ(c.second.try_recv().unwrap(), 2);
  c.first = d.first;
  EXPECT_TRUE(c.second.recv().await().is_none());
  d.first.close();
  EXPECT_FALSE(c.first.try_send(3));
}

TEST(MpscTest, DroppingReceiverWakesParkedSenders) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           channel = xpp::sync::mpsc::channel<int>(1);
  ASSERT_TRUE(channel.first.try_send(1).is_ok());
  bool finished = false;
  auto task =
    xpp::spawn_local([&] { return channel.first.send(2).then([&] { finished = true; }); }).join();
  loop.run(xpp::RunMode::NoWait);
  ASSERT_FALSE(finished);
  { auto old_receiver = std::move(channel.second); }
  loop.run(xpp::RunMode::NoWait);
  ASSERT_TRUE(finished);
  task.await();
  auto result = channel.first.try_send(3);
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind, xpp::sync::mpsc::TrySendError<int>::Closed);
}

TEST(MpscTest, PendingReceiveRetainsTheReadEndUntilCompletionOrDrop) {
  auto a       = xpp::sync::mpsc::channel<int>(1);
  auto b       = xpp::sync::mpsc::channel<int>(1);
  auto pending = a.second.recv();
  a.second     = std::move(b.second);
  ASSERT_TRUE(a.first.try_send(42).is_ok());
  EXPECT_EQ(pending.await().unwrap(), 42);
  EXPECT_TRUE(a.first.try_send(43).is_err());
  EXPECT_TRUE(b.first.try_send(44).is_ok());

  auto c         = xpp::sync::mpsc::channel<int>();
  auto d         = xpp::sync::mpsc::channel<int>();
  auto cancelled = c.second.recv();
  c.second       = std::move(d.second);
  ASSERT_TRUE(c.first.try_send(45));
  cancelled = {};
  EXPECT_FALSE(c.first.try_send(46));
  EXPECT_TRUE(d.first.try_send(47));
}

namespace {

template <class Channel> void check_receive_order(Channel channel) {
  auto first  = channel.second.recv();
  auto second = channel.second.recv();
  ASSERT_TRUE(static_cast<bool>(channel.first.try_send(1)));
  ASSERT_TRUE(static_cast<bool>(channel.first.try_send(2)));
  // Poll order, not construction order, determines which promise receives first.
  EXPECT_EQ(second.await().unwrap(), 1);
  EXPECT_EQ(first.await().unwrap(), 2);
}

template <class Channel> void check_receive_exclusion(Channel channel) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto          &rx    = channel.second;
  auto           first = xpp::spawn_local([&] { return rx.recv(); }).join();
  loop.run(xpp::RunMode::NoWait);

  // A ready alternative bounds the test if the second poll ever suspends.
  auto other = xpp::race(rx.recv(), xpp::resolve(xpp::Option<int>(xpp::none)));
  ASSERT_THROW(other.await(), std::logic_error);
  EXPECT_THROW(rx.try_recv(), std::logic_error);
  ASSERT_TRUE(static_cast<bool>(channel.first.try_send(7)));
  // A wake queues the original consumer. It still owns the next message.
  EXPECT_THROW(rx.try_recv(), std::logic_error);
  channel.first.close();
  EXPECT_EQ(first.await().unwrap(), 7);
  EXPECT_TRUE(rx.recv().await().is_none());
}

template <class Channel> void check_receive_cancellation(Channel channel) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto          &rx   = channel.second;
  auto           task = xpp::Executor::current().spawn([&rx] { return rx.recv(); });
  loop.run(xpp::RunMode::NoWait);
  task.abort();
  EXPECT_THROW(task.join().await(), xpp::TaskCancelled);

  auto raced = xpp::race(rx.recv(), xpp::resolve(xpp::Option<int>(xpp::none)));
  ASSERT_TRUE(raced.await().is_none());
  ASSERT_TRUE(static_cast<bool>(channel.first.try_send(23)));
  EXPECT_EQ(rx.recv().await().unwrap(), 23);
}

template <class Channel> void check_receive_on_two_executors(Channel channel) {
  auto         runtime = xpp::Runtime::builder().workers(2).build().expect("runtime setup");
  auto         owner   = runtime.executor();
  auto         other   = runtime.executor();
  auto         first   = channel.second.recv();
  auto         second  = channel.second.recv();
  auto         pending = owner.spawn([&first] { return std::move(first); });
  // The owner polls submissions in order. Wait for the first registration.
  owner.spawn([] {}).join().await();
  auto competing = other.spawn(
    [&second] { return xpp::race(std::move(second), xpp::resolve(xpp::Option<int>(xpp::none))); });
  ASSERT_THROW(competing.join().await(), std::logic_error);
  ASSERT_TRUE(static_cast<bool>(channel.first.try_send(42)));
  EXPECT_EQ(pending.join().await().unwrap(), 42);
}

} // namespace

TEST(MpscTest, MultipleUnpolledRecvsMayBePolledInEitherOrder) {
  check_receive_order(xpp::sync::mpsc::channel<int>(2));
  check_receive_order(xpp::sync::mpsc::channel<int>());
}

TEST(MpscTest, PendingReceiveExcludesOtherConsumersUntilResumed) {
  check_receive_exclusion(xpp::sync::mpsc::channel<int>(1));
  check_receive_exclusion(xpp::sync::mpsc::channel<int>());
}

TEST(MpscTest, AbortAndRaceReturnTheReceiveSlot) {
  check_receive_cancellation(xpp::sync::mpsc::channel<int>(1));
  check_receive_cancellation(xpp::sync::mpsc::channel<int>());
}

TEST(MpscMtTest, ReceivesOnDifferentExecutorsExcludeEachOther) {
  check_receive_on_two_executors(xpp::sync::mpsc::channel<int>(1));
  check_receive_on_two_executors(xpp::sync::mpsc::channel<int>());
}

TEST(MpscMtTest, CloseWaitsForAnAdmittedUnboundedPushBeforeEndOfStream) {
  struct Message {
    std::promise<void> *started;
    std::future<void>   release;
    Message(std::promise<void> &signal, std::future<void> gate)
        : started(&signal), release(std::move(gate)) {}
    Message(Message &&other) : started(nullptr) {
      if (other.started) {
        other.started->set_value();
        other.release.wait();
      }
    }
  };
  xpp::EventLoop     loop;
  xpp::WaitScope     scope(loop);
  auto               channel = xpp::sync::mpsc::channel<Message>();
  std::promise<void> started, release;
  std::thread        producer(
    [&] { EXPECT_TRUE(channel.first.try_send(Message(started, release.get_future()))); });
  started.get_future().wait();
  channel.first.close();
  bool finished = false;
  auto task     = xpp::spawn_local([&] {
                return channel.second.recv().then([&](xpp::Option<Message> value) {
                  finished = true;
                  return value.is_some();
                });
              }).join();
  loop.run(xpp::RunMode::NoWait);
  EXPECT_FALSE(finished);
  release.set_value();
  producer.join();
  EXPECT_TRUE(task.await());
  EXPECT_TRUE(channel.second.recv().await().is_none());
}

TEST(MpscTest, ThrowingMoveReleasesBoundedCapacity) {
  struct Message {
    explicit Message(bool fail) : fail(fail) {}
    Message(Message &&other) : fail(other.fail) {
      if (fail) throw std::runtime_error("move");
    }
    bool fail;
  };
  auto channel = xpp::sync::mpsc::channel<Message>(1);
  EXPECT_THROW(channel.first.try_send(Message(true)), std::runtime_error);
  ASSERT_TRUE(channel.first.try_send(Message(false)).is_ok());
  EXPECT_TRUE(channel.second.try_recv().is_ok());
  channel.first.close();
  EXPECT_TRUE(channel.second.recv().await().is_none());
}

TEST(MpscMtTest, FailedEarlierReservationDoesNotHideTheNextMessage) {
  struct Message {
    std::promise<void> *started = nullptr;
    std::future<void>   release;
    Message() = default;
    Message(std::promise<void> &signal, std::future<void> gate)
        : started(&signal), release(std::move(gate)) {}
    Message(Message &&other) {
      if (other.started) {
        other.started->set_value();
        other.release.wait();
        throw std::runtime_error("move");
      }
    }
  };
  xpp::EventLoop     loop;
  xpp::WaitScope     scope(loop);
  auto               channel = xpp::sync::mpsc::channel<Message>(2);
  std::promise<void> started, release;
  std::thread        producer([&] {
    EXPECT_THROW(channel.first.try_send(Message(started, release.get_future())),
                        std::runtime_error);
  });
  started.get_future().wait();
  EXPECT_TRUE(channel.first.try_send(Message()).is_ok());
  bool received = false;
  auto task     = xpp::spawn_local([&] {
                return channel.second.recv().then(
                  [&](xpp::Option<Message> value) { received = value.is_some(); });
              }).join();
  loop.run(xpp::RunMode::NoWait);
  EXPECT_FALSE(received);
  release.set_value();
  producer.join();
  loop.run(xpp::RunMode::NoWait);
  ASSERT_TRUE(received);
  task.await();
  EXPECT_TRUE(channel.first.try_send(Message()).is_ok());
  EXPECT_TRUE(channel.first.try_send(Message()).is_ok());
}

TEST(MpscTest, TrySendSuccess) {
  auto [tx, rx] = xpp::sync::mpsc::channel<int>(4);
  auto r        = tx.try_send(42);
  EXPECT_TRUE(r.is_ok());
  auto v = rx.try_recv();
  ASSERT_TRUE(v.is_ok());
  EXPECT_EQ(v.unwrap(), 42);
}

TEST(MpscTest, TrySendFull) {
  auto [tx, rx] = xpp::sync::mpsc::channel<int>(2);
  EXPECT_TRUE(tx.try_send(1).is_ok());
  EXPECT_TRUE(tx.try_send(2).is_ok());
  auto r = tx.try_send(3);
  ASSERT_TRUE(r.is_err());
  EXPECT_EQ(r.unwrap_err().kind, xpp::sync::mpsc::TrySendError<int>::Full);
  EXPECT_EQ(r.unwrap_err().value, 3);
  // drain
  (void)rx;
}

TEST(MpscTest, TrySendClosed) {
  auto [tx, rx] = xpp::sync::mpsc::channel<int>(4);
  tx.close();
  auto r = tx.try_send(1);
  ASSERT_TRUE(r.is_err());
  EXPECT_EQ(r.unwrap_err().kind, xpp::sync::mpsc::TrySendError<int>::Closed);
  (void)rx;
}

TEST(MpscTest, TryRecvEmpty) {
  auto [tx, rx] = xpp::sync::mpsc::channel<int>(4);
  auto r        = rx.try_recv();
  ASSERT_TRUE(r.is_err());
  EXPECT_EQ(r.unwrap_err(), xpp::sync::mpsc::TryRecvError::Empty);
  (void)tx;
}

TEST(MpscTest, TryRecvClosed) {
  auto [tx, rx] = xpp::sync::mpsc::channel<int>(4);
  tx.close();
  auto r = rx.try_recv();
  ASSERT_TRUE(r.is_err());
  EXPECT_EQ(r.unwrap_err(), xpp::sync::mpsc::TryRecvError::Closed);
}

xpp::Promise<void> do_try_send_mixed() {
  auto [tx, rx] = xpp::sync::mpsc::channel<int>(4);

  // try_send first, then async recv
  EXPECT_TRUE(tx.try_send(10).is_ok());
  EXPECT_TRUE(tx.try_send(20).is_ok());

  // async send interleaved
  co_await tx.send(30);

  EXPECT_EQ((co_await rx.recv()).unwrap(), 10);
  EXPECT_EQ((co_await rx.recv()).unwrap(), 20);
  EXPECT_EQ(rx.try_recv().unwrap(), 30);
  tx.close();
  co_return;
}

TEST(MpscTest, TrySendRecvMixed) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_try_send_mixed().await();
}

// ── RAII close ──────────────────────────────────────────────────────

xpp::Promise<void> do_raii_close() {
  auto [tx, rx] = xpp::sync::mpsc::channel<int>(4);
  co_await tx.send(100);
  // Let a cloned sender go out of scope; the original is still alive.
  {
    auto tx2 = tx;
    co_await tx2.send(200);
  }
  // tx2 dropped → sender_count = 1 → not yet closed
  co_await tx.send(300);
  // tx drops → last sender → auto-close
  co_return;
}

TEST(MpscTest, RaiiClose) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_raii_close().await();
}

xpp::Promise<void> do_raii_close_recv() {
  auto rx = ([]() -> xpp::sync::mpsc::Receiver<int> {
    auto [tx, rx] = xpp::sync::mpsc::channel<int>(4);
    EXPECT_TRUE(tx.try_send(42).is_ok());
    // tx drops here → last sender → auto-close
    return std::move(rx);
  })();

  auto v1 = co_await rx.recv();
  EXPECT_TRUE(v1.is_some());
  EXPECT_EQ(v1.unwrap(), 42);
  auto v2 = co_await rx.recv();
  EXPECT_TRUE(v2.is_none());
  co_return;
}

TEST(MpscTest, RaiiCloseRecv) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_raii_close_recv().await();
}

// ── Multi-threaded tests ──────────────────────────────────────────

TEST(MpscMtTest, CrossThreadSendRecv) {
  auto [tx, rx] = xpp::sync::mpsc::channel<int>(4);

  std::thread ta([&tx] {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);

    auto sender = [&]() -> xpp::Promise<void> {
      co_await tx.send(10);
      co_await tx.send(20);
      co_await tx.send(30);
      tx.close();
      co_return;
    };
    sender().await();
  });

  std::thread tb([&rx] {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);

    auto receiver = [&]() -> xpp::Promise<void> {
      EXPECT_TRUE((co_await rx.recv()).is_some());
      EXPECT_TRUE((co_await rx.recv()).is_some());
      EXPECT_TRUE((co_await rx.recv()).is_some());
      EXPECT_TRUE((co_await rx.recv()).is_none());
      co_return;
    };
    receiver().await();
  });

  ta.join();
  tb.join();
}

TEST(MpscMtTest, CrossThreadBufferFull) {
  auto [tx, rx] = xpp::sync::mpsc::channel<int>(2);

  std::thread ta([&tx] {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);

    auto sender = [&]() -> xpp::Promise<void> {
      co_await tx.send(1);
      co_await tx.send(2);
      co_await tx.send(3);
      tx.close();
      co_return;
    };
    sender().await();
  });

  std::thread tb([&rx] {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);

    auto receiver = [&]() -> xpp::Promise<void> {
      EXPECT_EQ((co_await rx.recv()).unwrap(), 1);
      EXPECT_EQ((co_await rx.recv()).unwrap(), 2);
      EXPECT_EQ((co_await rx.recv()).unwrap(), 3);
      EXPECT_TRUE((co_await rx.recv()).is_none());
      co_return;
    };
    receiver().await();
  });

  ta.join();
  tb.join();
}

TEST(MpscMtTest, TrySendRecvWorkerThread) {
  auto [tx, rx] = xpp::sync::mpsc::channel<int>(4);

  std::thread worker([&tx] {
    for (int i = 0; i < 4; ++i) {
      auto r = tx.try_send(i);
      EXPECT_TRUE(r.is_ok()) << "try_send " << i << " failed";
    }
  });

  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto recv_all = [&]() -> xpp::Promise<void> {
    for (int i = 0; i < 4; ++i) {
      auto v = co_await rx.recv();
      EXPECT_TRUE(v.is_some());
      EXPECT_EQ(v.unwrap(), i);
    }
    co_return;
  };
  recv_all().await();
  worker.join();
}

/* ───────────────────────────────────────────────────────────────────
 *  Lost-wakeup stress regression (issues/mpsc-single-slot-waiter-race.md).
 *
 *  Each round races a worker thread's try_send against the loop
 *  thread's recv-park. The old single-slot PromiseResolver waiter lost
 *  the wakeup in the check-then-act window (recv: pop-empty →
 *  register vs send: push → check-waiter) and hung within ~500-1000
 *  rounds of this exact shape.
 * ─────────────────────────────────────────────────────────────────── */
TEST(MpscMtTest, StressLostWakeupRegression) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  for (int r = 0; r < 2000; ++r) {
    auto [tx, rx] = xpp::sync::mpsc::channel<int>(4);

    std::thread worker([&tx] {
      for (int i = 0; i < 4; ++i) {
        auto res = tx.try_send(i);
        EXPECT_TRUE(res.is_ok());
      }
    });

    for (int i = 0; i < 4; ++i) {
      auto v = rx.recv().await();
      ASSERT_TRUE(v.is_some());
    }
    worker.join();
  }
}

/* ───────────────────────────────────────────────────────────────────
 *  Multiple producers suspended on a full buffer (cap=1): the writer
 *  FIFO must park them all in order (the old single write-waiter slot
 *  overwrote earlier waiters — a parked sender would hang forever) and
 *  drain them FIFO, one wake per pop.
 * ─────────────────────────────────────────────────────────────────── */
static xpp::Promise<void> co_send_one(xpp::sync::mpsc::Sender<int> tx, int v) {
  co_await tx.send(v);
  co_return;
}

TEST(MpscMtTest, MultipleSuspendedSenders) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto [tx, rx] = xpp::sync::mpsc::channel<int>(1);
  ASSERT_TRUE(tx.try_send(0).is_ok()); // fill the single slot

  // Three senders park on the full buffer, in FIFO order.
  xpp::spawn_local(co_send_one, tx, 1).detach();
  xpp::spawn_local(co_send_one, tx, 2).detach();
  xpp::spawn_local(co_send_one, tx, 3).detach();

  // Drain: values arrive 0,1,2,3 — one parked sender per pop.
  for (int expect = 0; expect < 4; ++expect) {
    auto v = rx.recv().await();
    ASSERT_TRUE(v.is_some());
    EXPECT_EQ(v.unwrap(), expect);
  }
}

TEST(MpscMtTest, MultiProducerThreads) {
  auto [tx, rx] = xpp::sync::mpsc::channel<int>(64);

  std::thread t1([tx]() mutable {
    for (int i = 0; i < 10; ++i)
      EXPECT_TRUE(tx.try_send(i).is_ok());
  });
  std::thread t2([tx]() mutable {
    for (int i = 100; i < 110; ++i)
      EXPECT_TRUE(tx.try_send(i).is_ok());
  });
  std::thread t3([tx]() mutable {
    for (int i = 200; i < 210; ++i)
      EXPECT_TRUE(tx.try_send(i).is_ok());
  });

  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto consumer = [&]() -> xpp::Promise<void> {
    int sum = 0;
    for (int i = 0; i < 30; ++i) {
      auto v = co_await rx.recv();
      EXPECT_TRUE(v.is_some());
      sum += v.unwrap();
    }
    EXPECT_EQ(sum, 3135);
    co_return;
  };
  consumer().await();

  t1.join();
  t2.join();
  t3.join();
}

TEST(MpscMtTest, UnboundedCrossThread) {
  auto [tx, rx] = xpp::sync::mpsc::channel<int>();

  std::thread worker([&tx] {
    for (int i = 1; i <= 5; ++i)
      EXPECT_TRUE(tx.try_send(i));
    tx.close();
  });

  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto recver = [&]() -> xpp::Promise<void> {
    for (int i = 1; i <= 5; ++i) {
      auto v = co_await rx.recv();
      EXPECT_TRUE(v.is_some());
      EXPECT_EQ(v.unwrap(), i);
    }
    EXPECT_TRUE((co_await rx.recv()).is_none());
    co_return;
  };
  recver().await();
  worker.join();
}
