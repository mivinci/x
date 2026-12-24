/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <future>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/own.h>
#include <xpp/runtime/executor.h>
#include <xpp/sync/mpsc.h>

namespace xpp {
namespace sync {
namespace mpsc {
namespace {

static_assert(std::is_nothrow_move_constructible<SendPermit<int>>::value, "transfer a permit");
static_assert(std::is_nothrow_move_assignable<SendPermit<int>>::value, "replace a permit");
static_assert(!std::is_copy_constructible<SendPermit<int>>::value, "unique permit");
static_assert(!std::is_copy_assignable<SendPermit<int>>::value, "unique permit");

TEST(MpscReserveTest, LazyReservationTakesCapacityWithoutBlockingOtherMessages) {
  auto ch      = channel<int>(2);
  auto pending = ch.first.reserve();
  auto first   = ch.first.try_reserve().unwrap();
  ASSERT_TRUE(ch.first.try_send(1).is_ok());
  EXPECT_EQ(ch.first.try_reserve().unwrap_err(), ReserveError::Full);
  EXPECT_EQ(ch.second.try_recv().unwrap(), 1);
  auto second = pending.await().unwrap();
  EXPECT_EQ(ch.second.try_recv().unwrap_err(), TryRecvError::Empty);
  auto full = ch.first.try_send(2);
  EXPECT_EQ(full.unwrap_err().kind, TrySendError<int>::Full);
  EXPECT_EQ(full.unwrap_err().value, 2);
  ASSERT_TRUE(second.send(3).is_ok());
  ASSERT_TRUE(first.send(4).is_ok());
  EXPECT_EQ(ch.second.try_recv().unwrap(), 3);
  EXPECT_EQ(ch.second.try_recv().unwrap(), 4);
}

TEST(MpscReserveTest, MoveAssignmentReturnsOldSlotAndSendConsumesOnce) {
  auto a    = channel<Own<int>>(1);
  auto b    = channel<Own<int>>(1);
  auto old  = a.first.try_reserve().unwrap();
  auto next = b.first.try_reserve().unwrap();
  old       = std::move(next);
  EXPECT_TRUE(a.first.try_reserve());
  EXPECT_EQ(b.first.try_reserve().unwrap_err(), ReserveError::Full);
  auto moved = next.send(Own<int>(new int(5)));
  EXPECT_EQ(moved.unwrap_err().kind, TrySendError<Own<int>>::Closed);
  EXPECT_EQ(*moved.unwrap_err().value, 5);
  ASSERT_TRUE(old.send(Own<int>(new int(6))));
  EXPECT_EQ(*b.second.try_recv().unwrap(), 6);
  auto spent = old.send(Own<int>(new int(7)));
  EXPECT_EQ(spent.unwrap_err().kind, TrySendError<Own<int>>::Closed);
  EXPECT_EQ(*spent.unwrap_err().value, 7);
  EXPECT_EQ(b.second.try_recv().unwrap_err(), TryRecvError::Empty);
  EXPECT_TRUE(b.first.try_reserve());
}

TEST(MpscReserveTest, SendAndReserveShareFifoAndProtectUnpolledGrants) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      ch = channel<int>(1);
  auto      tx = ch.first;
  ASSERT_TRUE(tx.try_send(0));
  auto first  = spawn_local([&] { return ch.first.send(1); }).join();
  auto second = spawn_local([&] { return tx.reserve(); }).join();
  auto third  = spawn_local([&] { return ch.first.send(3); }).join();
  loop.run(RunMode::NoWait);

  EXPECT_EQ(ch.second.try_recv().unwrap(), 0);
  EXPECT_EQ(tx.try_reserve().unwrap_err(), ReserveError::Full);
  EXPECT_EQ(tx.try_send(11).unwrap_err().kind, TrySendError<int>::Full);
  first.await();
  EXPECT_EQ(ch.second.try_recv().unwrap(), 1);
  EXPECT_EQ(tx.try_send(12).unwrap_err().kind, TrySendError<int>::Full);
  EXPECT_EQ(tx.try_reserve().unwrap_err(), ReserveError::Full);
  auto permit = second.await().unwrap();
  ASSERT_TRUE(permit.send(2));
  EXPECT_EQ(ch.second.try_recv().unwrap(), 2);
  EXPECT_EQ(tx.try_reserve().unwrap_err(), ReserveError::Full);
  third.await();
  EXPECT_EQ(ch.second.try_recv().unwrap(), 3);
  EXPECT_TRUE(tx.try_reserve());
}

TEST(MpscReserveTest, CancelQueuedAndGrantedReservationsHandsOffToNextSender) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      ch       = channel<int>(1);
  auto      held     = ch.first.try_reserve().ok();
  auto      executor = Executor::current();
  auto      first    = executor.spawn([&] { return ch.first.reserve(); });
  auto      middle   = executor.spawn([&] { return ch.first.reserve(); });
  auto      last     = executor.spawn([&] { return ch.first.send(9); });
  loop.run(RunMode::NoWait);
  middle.abort();
  EXPECT_THROW(middle.join().await(), TaskCancelled);
  EXPECT_EQ(ch.first.try_reserve().unwrap_err(), ReserveError::Full);
  held = none;
  EXPECT_EQ(ch.first.try_reserve().unwrap_err(), ReserveError::Full);
  first.abort();
  EXPECT_THROW(first.join().await(), TaskCancelled);
  last.join().await();
  EXPECT_EQ(ch.second.try_recv().unwrap(), 9);
  auto slot = ch.first.try_reserve();
  ASSERT_TRUE(slot);
  EXPECT_EQ(ch.first.try_reserve().unwrap_err(), ReserveError::Full);
}

TEST(MpscReserveTest, DropOnAnotherThreadAndCancelGrantedSend) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      ch      = channel<int>(1);
  auto      held    = ch.first.try_reserve().unwrap();
  auto      send    = Executor::current().spawn([&] { return ch.first.send(4); });
  auto      reserve = spawn_local([&] { return ch.first.reserve(); }).join();
  loop.run(RunMode::NoWait);
  std::thread release([](SendPermit<int>) {}, std::move(held));
  release.join();
  EXPECT_EQ(ch.first.try_reserve().unwrap_err(), ReserveError::Full);
  send.abort();
  EXPECT_THROW(send.join().await(), TaskCancelled);
  auto permit  = reserve.await().unwrap();
  auto receive = spawn_local([&] { return ch.second.recv(); }).join();
  loop.run(RunMode::NoWait);
  std::thread producer([](SendPermit<int> slot) { EXPECT_TRUE(slot.send(5)); }, std::move(permit));
  producer.join();
  EXPECT_EQ(receive.await().unwrap(), 5);
}

TEST(MpscReserveTest, CloseRetiresIdleAndGrantedPermitsAndWakesBothKindsOfWriter) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      ch   = channel<int>(4);
  auto      held = ch.first.try_reserve().unwrap();
  ASSERT_TRUE(ch.first.try_send(1));
  ASSERT_TRUE(ch.first.try_send(2));
  ASSERT_TRUE(ch.first.try_send(3));
  auto granted      = spawn_local([&] { return ch.first.reserve(); }).join();
  auto granted_send = spawn_local([&] { return ch.first.send(4); }).join();
  auto queued       = spawn_local([&] { return ch.first.reserve(); }).join();
  auto queued_send  = spawn_local([&] { return ch.first.send(5); }).join();
  loop.run(RunMode::NoWait);
  EXPECT_EQ(ch.second.try_recv().unwrap(), 1);
  EXPECT_EQ(ch.second.try_recv().unwrap(), 2);
  EXPECT_EQ(ch.first.try_reserve().unwrap_err(), ReserveError::Full);
  ch.first.close();
  ch.first.close();
  EXPECT_EQ(ch.second.try_recv().unwrap(), 3);
  EXPECT_EQ(ch.second.try_recv().unwrap_err(), TryRecvError::Closed);
  EXPECT_EQ(granted.await().unwrap_err(), ReserveError::Closed);
  granted_send.await();
  EXPECT_EQ(queued.await().unwrap_err(), ReserveError::Closed);
  queued_send.await();
  auto unsent = held.send(6);
  EXPECT_EQ(unsent.unwrap_err().kind, TrySendError<int>::Closed);
  EXPECT_EQ(unsent.unwrap_err().value, 6);
  EXPECT_EQ(ch.first.try_reserve().unwrap_err(), ReserveError::Closed);
  EXPECT_EQ(ch.first.reserve().await().unwrap_err(), ReserveError::Closed);
  EXPECT_FALSE(ch.second.recv().await());
}

TEST(MpscReserveTest, LastSenderClosesWithLivePermitAndPendingReader) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      ch      = channel<int>(1);
  auto      held    = ch.first.try_reserve().unwrap();
  auto      reserve = ch.first.reserve();
  auto      reader  = spawn_local([&] { return ch.second.recv(); }).join();
  loop.run(RunMode::NoWait);
  { auto sender = std::move(ch.first); }
  EXPECT_FALSE(reader.await());
  EXPECT_EQ(reserve.await().unwrap_err(), ReserveError::Closed);
  EXPECT_EQ(held.send(42).unwrap_err().value, 42);
  EXPECT_EQ(ch.first.try_reserve().unwrap_err(), ReserveError::Closed);
  EXPECT_EQ(ch.first.reserve().await().unwrap_err(), ReserveError::Closed);
}

TEST(MpscReserveTest, LastReadEndClosesPendingReserveAndReturnsMoveOnlyValue) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      ch      = channel<Own<int>>(1);
  auto      pending = ch.second.recv();
  auto      held    = ch.first.try_reserve().unwrap();
  auto      task    = spawn_local([&] { return ch.first.reserve(); }).join();
  loop.run(RunMode::NoWait);
  { auto receiver = std::move(ch.second); }
  EXPECT_EQ(ch.first.try_reserve().unwrap_err(), ReserveError::Full);
  pending = {};
  EXPECT_EQ(task.await().unwrap_err(), ReserveError::Closed);
  auto failed = held.send(Own<int>(new int(42)));
  EXPECT_EQ(failed.unwrap_err().kind, TrySendError<Own<int>>::Closed);
  EXPECT_EQ(*failed.unwrap_err().value, 42);
}

TEST(MpscReserveTest, ThrowingMovesHandOffExactlyOneSlot) {
  struct Message {
    explicit Message(bool &fail) : fail(fail) {}
    Message(Message &&other) : fail(other.fail) {
      if (fail) throw std::runtime_error("move");
    }
    bool &fail;
  };
  EventLoop loop;
  WaitScope scope(loop);
  bool      fail = false;
  auto      ch   = channel<Message>(1);
  auto      held = ch.first.try_reserve().unwrap();
  auto      send = spawn_local([&] { return ch.first.send(Message(fail)); }).join();
  auto      next = spawn_local([&] { return ch.first.reserve(); }).join();
  loop.run(RunMode::NoWait);
  Message value(fail);
  fail = true;
  EXPECT_THROW(held.send(std::move(value)), std::runtime_error);
  EXPECT_EQ(ch.first.try_reserve().unwrap_err(), ReserveError::Full);
  EXPECT_THROW(send.await(), std::runtime_error);
  auto permit = next.await().unwrap();
  EXPECT_EQ(ch.first.try_reserve().unwrap_err(), ReserveError::Full);
  fail = false;
  EXPECT_EQ(held.send(Message(fail)).unwrap_err().kind, TrySendError<Message>::Closed);
  ASSERT_TRUE(permit.send(Message(fail)));
  auto waiting = spawn_local([&] { return ch.first.reserve(); }).join();
  loop.run(RunMode::NoWait);
  fail = true;
  EXPECT_THROW(ch.second.try_recv(), std::runtime_error);
  auto final_slot = waiting.await();
  ASSERT_TRUE(final_slot);
  EXPECT_EQ(ch.first.try_reserve().unwrap_err(), ReserveError::Full);
}

// Hold a producer inside the ring's move constructor, after admission.
struct MoveGate {
  std::promise<void> started;
  std::promise<void> resume;
  bool               fail = false;
};

struct Message {
  explicit Message(int value, MoveGate *gate = nullptr) : value(value), gate(gate) {}
  Message(Message &&other) : value(other.value), gate(nullptr) {
    if (!other.gate) return;
    other.gate->started.set_value();
    other.gate->resume.get_future().wait();
    if (other.gate->fail) throw std::runtime_error("move");
  }
  int       value;
  MoveGate *gate;
};

TEST(MpscReserveTest, FailedWriteBeforeAnotherMessageReleasesOnlyWhenSkipped) {
  auto     ch     = channel<Message>(2);
  auto     first  = ch.first.try_reserve().unwrap();
  auto     second = ch.first.try_reserve().unwrap();
  MoveGate gate;
  gate.fail = true;
  std::thread producer([&] { EXPECT_THROW(first.send(Message(1, &gate)), std::runtime_error); });
  gate.started.get_future().wait();
  EXPECT_TRUE(second.send(Message(2)));
  gate.resume.set_value();
  producer.join();
  EXPECT_EQ(ch.first.try_reserve().unwrap_err(), ReserveError::Full);
  EXPECT_EQ(ch.second.try_recv().unwrap().value, 2);
  auto a = ch.first.try_reserve();
  auto b = ch.first.try_reserve();
  EXPECT_TRUE(a);
  EXPECT_TRUE(b);
  EXPECT_EQ(ch.first.try_reserve().unwrap_err(), ReserveError::Full);
}

TEST(MpscReserveTest, CloseWaitsForAdmittedWriteAndIgnoresUnusedPermit) {
  EventLoop   loop;
  WaitScope   scope(loop);
  auto        ch      = channel<Message>(2);
  auto        writing = ch.first.try_reserve().unwrap();
  auto        unused  = ch.first.try_reserve().unwrap();
  MoveGate    gate;
  std::thread producer([&] { EXPECT_TRUE(writing.send(Message(1, &gate))); });
  gate.started.get_future().wait();
  ch.first.close();
  EXPECT_EQ(ch.second.try_recv().unwrap_err(), TryRecvError::Empty);
  auto receive = spawn_local([&] { return ch.second.recv(); }).join();
  loop.run(RunMode::NoWait);
  gate.resume.set_value();
  producer.join();
  EXPECT_EQ(receive.await().unwrap().value, 1);
  EXPECT_EQ(ch.second.try_recv().unwrap_err(), TryRecvError::Closed);
  EXPECT_EQ(unused.send(Message(2)).unwrap_err().value.value, 2);
}

TEST(MpscReserveTest, ContendedSendReserveAndDropPreservePerProducerOrder) {
  auto        ch    = channel<int>(2);
  const int   count = 500;
  std::thread sends([&] {
    for (int i = 1; i <= count; ++i)
      ch.first.send(-i).await();
  });
  std::thread reservations([&] {
    for (int i = 1; i <= count; ++i) {
      if (i % 3 == 0) ch.first.reserve().await();
      auto permit = ch.first.reserve().await().unwrap();
      EXPECT_TRUE(permit.send(i));
    }
  });
  int         positive = 0, negative = 0;
  for (int i = 0; i < 2 * count; ++i) {
    int value = ch.second.recv().await().unwrap();
    if (value > 0)
      EXPECT_EQ(value, ++positive);
    else
      EXPECT_EQ(value, --negative);
  }
  sends.join();
  reservations.join();
  EXPECT_EQ(positive, count);
  EXPECT_EQ(negative, -count);
  auto first  = ch.first.try_reserve();
  auto second = ch.first.try_reserve();
  EXPECT_TRUE(first);
  EXPECT_TRUE(second);
  EXPECT_EQ(ch.first.try_reserve().unwrap_err(), ReserveError::Full);
}

#if XPP_HAS_COROUTINES
TEST(MpscReserveTest, AbortingCoroutineReleasesPermitHeldAcrossAwait) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      ch   = channel<int>(1);
  auto      task = Executor::current().spawn([&]() -> Promise<void> {
    auto permit = (co_await ch.first.reserve()).unwrap();
    co_await after(60000);
  });
  loop.run(RunMode::NoWait);
  EXPECT_EQ(ch.first.try_reserve().unwrap_err(), ReserveError::Full);
  task.abort();
  EXPECT_THROW(task.join().await(), TaskCancelled);
  EXPECT_TRUE(ch.first.try_reserve());
}
#endif

} // namespace
} // namespace mpsc
} // namespace sync
} // namespace xpp
