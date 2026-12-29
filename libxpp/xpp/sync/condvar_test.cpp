/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <cstddef>
#include <thread>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/pair.h>
#include <xpp/runtime.h>
#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

namespace xpp {
namespace {
using sync::Condvar;
using sync::Mutex;
using sync::Wake;

struct Stock {
  int  units  = 0;
  bool closed = false;
};
using Store = Mutex<Stock>;
using Guard = Store::Guard;
using Node  = xpp::_::OwnPromiseNode<Guard>;

Wake stocked(const Stock &stock) noexcept {
  if (stock.closed) return Wake::All;
  return stock.units ? Wake::One : Wake::None;
}

Condvar<Stock> stocked_or_closed(const Store &store) {
  return store.condvar([](const Stock &stock) noexcept { return stocked(stock); });
}

// Poll by hand to control the order of registration, grant and delivery.
Option<Guard> poll(Node &node) {
  PromiseContext cx;
  return node->poll(cx);
}

Node start(const Condvar<Stock> &condition) {
  auto node = xpp::_::_extract_node(condition.wait());
  EXPECT_FALSE(poll(node));
  return node;
}

void set_units(const Store &store, int units) {
  auto guard = store.try_lock();
  ASSERT_TRUE(guard);
  guard.unwrap()->units = units;
}

/* ── Predicate signatures ─────────────────────────────────────────── */

template <class Func> constexpr bool accepted(const Func &) {
  return sync::_::IsWakePredicate<Stock, Func>::value;
}

TEST(CondvarTest, PredicateSignatureIsExact) {
  int  minimum  = 8;
  auto by_value = [minimum](const Stock &s) noexcept { return s.units >= minimum; };
  auto policy   = [](const Stock &s) noexcept { return stocked(s); };
  EXPECT_TRUE(accepted(by_value));
  EXPECT_TRUE(accepted(policy));

  auto throwing    = [](const Stock &s) { return s.closed; };
  auto writable    = [](Stock &s) noexcept { return s.closed; };
  auto copying     = [](Stock s) noexcept { return s.closed; };
  auto integral    = [](const Stock &s) noexcept { return s.units; };
  auto reference   = [](const Stock &s) noexcept -> const bool   &{ return s.closed; };
  auto changing    = [minimum](const Stock &s) mutable noexcept { return s.units > minimum++; };
  auto no_argument = []() noexcept { return true; };
  EXPECT_FALSE(accepted(throwing));
  EXPECT_FALSE(accepted(writable));
  EXPECT_FALSE(accepted(copying));
  EXPECT_FALSE(accepted(integral));
  EXPECT_FALSE(accepted(reference));
  EXPECT_FALSE(accepted(changing));
  EXPECT_FALSE(accepted(no_argument));
  EXPECT_FALSE(accepted(&stocked));
}

static_assert(std::is_same<Condvar<Stock>::Guard, Guard>::value, "wait() returns a mutex guard");
static_assert(std::is_copy_constructible<Condvar<Stock>>::value, "handles share the condition");

/* ── Waking ───────────────────────────────────────────────────────── */

TEST(CondvarTest, ReturnsAtOnceOrSleepsWithoutTheLock) {
  Store store;
  auto  ready = stocked_or_closed(store);
  auto  node  = start(ready);
  EXPECT_FALSE(poll(node)); // A spurious poll stays asleep.
  set_units(store, 1);
  EXPECT_FALSE(store.try_lock()); // Reserved for the waiter.
  {
    auto guard = poll(node);
    ASSERT_TRUE(guard);
    EXPECT_EQ(guard.unwrap()->units, 1);
    EXPECT_FALSE(store.try_lock());
  }
  EXPECT_EQ(ready.wait().await()->units, 1);
  EXPECT_TRUE(store.try_lock());
}

TEST(CondvarTest, CopiesShareAConditionAndCallsCreateNewOnes) {
  std::atomic<int> checks{0};
  Store            store;
  auto             at_least = [&](int minimum) {
    // Counting is only for this test. Real predicates read just the value.
    auto *count = &checks;
    return store.condvar([minimum, count](const Stock &stock) noexcept {
      ++*count;
      return stock.units >= minimum;
    });
  };
  auto low = at_least(1), high = at_least(5);
  auto alias = low;
  set_units(store, 0);
  EXPECT_EQ(checks.load(), 0); // Nobody waits, so nothing is checked.
  auto a = start(low), b = start(alias), c = start(high);
  EXPECT_EQ(checks.load(), 3);
  set_units(store, 0);
  EXPECT_EQ(checks.load(), 5); // Once per condition, not per waiter.
  set_units(store, 1);
  EXPECT_EQ(checks.load(), 7);
  EXPECT_FALSE(poll(b));
  EXPECT_FALSE(poll(c));
  auto guard = poll(a);
  ASSERT_TRUE(guard);
  guard.unwrap()->units = 5;
  guard                 = none; // Both conditions select a waiter. b registered first.
  EXPECT_FALSE(poll(c));
  EXPECT_TRUE(poll(b));
  EXPECT_TRUE(poll(c));
  EXPECT_TRUE(store.try_lock());
}

TEST(CondvarTest, OneWakesInOrderAndChainsWhileTheConditionHolds) {
  Store store;
  auto  ready = stocked_or_closed(store);
  auto  a = start(ready), b = start(ready), c = start(ready);
  set_units(store, 2);
  EXPECT_FALSE(poll(b));
  EXPECT_FALSE(poll(c));
  --poll(a).unwrap()->units; // One unit is left for b.
  EXPECT_FALSE(poll(c));
  --poll(b).unwrap()->units;
  EXPECT_FALSE(poll(c));
  EXPECT_TRUE(store.try_lock());
}

TEST(CondvarTest, SelectedWaiterChecksAgainAfterEarlierOwners) {
  Store store;
  auto  ready = stocked_or_closed(store);
  auto  first = start(ready);
  auto  owner = store.try_lock();
  auto  thief = xpp::_::_extract_node(store.lock());
  EXPECT_FALSE(poll(thief)); // Queued before the condition selects anyone.
  owner.unwrap()->units       = 1;
  owner                       = none;
  poll(thief).unwrap()->units = 0;
  EXPECT_FALSE(poll(first)); // Granted, finds nothing and sleeps again.
  EXPECT_TRUE(store.try_lock());
  set_units(store, 1);
  EXPECT_TRUE(poll(first));
}

TEST(CondvarTest, CancellingASelectedWaiterPassesItsTurn) {
  for (bool granted : {false, true}) {
    Store store;
    auto  ready = stocked_or_closed(store);
    auto  a = start(ready), b = start(ready);
    auto  owner  = store.try_lock();
    auto  queued = xpp::_::_extract_node(store.lock());
    if (!granted) EXPECT_FALSE(poll(queued));
    owner.unwrap()->units = 1;
    owner                 = none;
    if (!granted) {
      auto guard = poll(queued); // a waits in the mutex FIFO behind this owner.
      a.reset();
      EXPECT_FALSE(poll(b));
      guard = none;
    } else {
      a.reset();
    }
    EXPECT_FALSE(store.try_lock());
    EXPECT_TRUE(poll(b));
    EXPECT_TRUE(store.try_lock());
  }
}

// The condition can turn false and true again while a selected waiter is
// still in the FIFO. A waiter that slept in between must not be stranded.
TEST(CondvarTest, CancellationReachesAWaiterThatSleptAfterTheSelection) {
  Store store;
  auto  ready  = stocked_or_closed(store);
  auto  first  = start(ready);
  auto  owner  = store.try_lock();
  auto  taker  = xpp::_::_extract_node(store.lock());
  auto  late   = xpp::_::_extract_node(ready.wait());
  auto  refill = xpp::_::_extract_node(store.lock());
  EXPECT_FALSE(poll(taker));
  EXPECT_FALSE(poll(late));
  EXPECT_FALSE(poll(refill));
  owner.unwrap()->units       = 1;
  owner                       = none; // Selects first, behind the three above.
  poll(taker).unwrap()->units = 0;
  EXPECT_FALSE(poll(late)); // Sees no stock and sleeps.
  poll(refill).unwrap()->units = 1;
  first.reset();
  auto guard = poll(late);
  ASSERT_TRUE(guard);
  EXPECT_EQ(guard.unwrap()->units, 1);
}

TEST(CondvarTest, CancellationDoesNotWakeForAConditionThatTurnedFalse) {
  Store store;
  auto  ready = stocked_or_closed(store);
  auto  a = start(ready), b = start(ready);
  auto  owner = store.try_lock();
  auto  taker = xpp::_::_extract_node(store.lock());
  EXPECT_FALSE(poll(taker));
  owner.unwrap()->units       = 1;
  owner                       = none;
  poll(taker).unwrap()->units = 0;
  a.reset();
  EXPECT_TRUE(store.try_lock()); // b was left asleep.
  set_units(store, 1);
  EXPECT_TRUE(poll(b));
}

TEST(CondvarTest, OneTurnsIntoAllWhileASingleWakeIsInFlight) {
  for (bool cancel : {false, true}) {
    Store store;
    auto  ready = stocked_or_closed(store);
    auto  a = start(ready), b = start(ready), c = start(ready);
    auto  owner  = store.try_lock();
    auto  closer = xpp::_::_extract_node(store.lock());
    EXPECT_FALSE(poll(closer));
    owner.unwrap()->units         = 1;
    owner                         = none; // Selects a behind closer.
    poll(closer).unwrap()->closed = true;
    if (cancel)
      a.reset();
    else
      EXPECT_TRUE(poll(a).unwrap()->closed);
    {
      auto guard = poll(b);
      ASSERT_TRUE(guard);
      EXPECT_FALSE(poll(c)); // Woken together, but still one owner at a time.
    }
    EXPECT_TRUE(poll(c));
    EXPECT_TRUE(ready.wait().await()->closed);
  }
}

/* ── Ownership ────────────────────────────────────────────────────── */

struct Tracked : Stock {
  explicit Tracked(Arc<int> token) : token(std::move(token)) {}
  Arc<int> token;
};

TEST(CondvarTest, WaitsOwnTheConditionAndGuardsOwnOnlyTheMutex) {
  auto value = Arc<int>::make(0), capture = Arc<int>::make(0);
  auto make_wait = [&] {
    Mutex<Tracked> store(value);
    // The capture only observes the lifetime of the predicate.
    auto ready =
      store.condvar([capture](const Tracked &stock) noexcept { return stock.units > 0; });
    return xpp::make_pair(store, xpp::_::_extract_node(ready.wait()));
  };
  {
    auto           pending = make_wait();
    PromiseContext cx;
    EXPECT_FALSE(pending.second->poll(cx));
    pending.first.try_lock().unwrap()->units = 1;
    auto guard                               = pending.second->poll(cx);
    ASSERT_TRUE(guard);
    EXPECT_EQ(capture.strong_count(), 1u); // Released on delivery.
    EXPECT_EQ(value.strong_count(), 2u);
  }
  EXPECT_EQ(value.strong_count(), 1u);
  {
    auto           orphan = make_wait().second;
    PromiseContext cx;
    EXPECT_FALSE(orphan->poll(cx));
    EXPECT_EQ(capture.strong_count(), 2u);
    EXPECT_EQ(value.strong_count(), 2u);
  }
  EXPECT_EQ(capture.strong_count(), 1u);
  EXPECT_EQ(value.strong_count(), 1u);
}

TEST(CondvarTest, OveralignedCapturesAreSupported) {
  struct alignas(64) Limits {
    int minimum;
  };
  Limits limits{2};
  Store  store;
  bool   aligned = false;
  auto  *result  = &aligned;
  auto   ready   = store.condvar([limits, result](const Stock &stock) noexcept {
    *result = reinterpret_cast<size_t>(&limits) % alignof(Limits) == 0;
    return stock.units >= limits.minimum;
  });
  auto   node    = start(ready);
  EXPECT_TRUE(aligned);
  set_units(store, 2);
  EXPECT_TRUE(poll(node));
}

TEST(CondvarTest, LastWaitCanBeCancelledWhileItsPredicateRuns) {
  // Reaching out of the predicate is only for this test. It cancels waits
  // on another thread at the one point where the thread lock is open.
  struct Hook {
    Node first, second;
    bool armed = false;

    void run() {
      if (!armed) return;
      armed = false;
      std::thread([this] {
        first.reset();
        second.reset();
      }).join();
    }
  };
  Hook  hook;
  Store store;
  auto  token = Arc<int>::make(0);
  {
    auto *target = &hook;
    auto  own    = store.condvar([target, token](const Stock &stock) noexcept {
      target->run();
      return stock.units > 0;
    });
    hook.first   = start(own);
  }
  // Not checked yet at that point. Its only waiter disappears as well.
  hook.second = start(stocked_or_closed(store));
  auto other  = start(stocked_or_closed(store));
  hook.armed  = true;
  set_units(store, 1);
  EXPECT_FALSE(hook.first);
  EXPECT_FALSE(hook.second);
  EXPECT_EQ(token.strong_count(), 1u);
  EXPECT_TRUE(poll(other));
  EXPECT_TRUE(store.try_lock());
}

/* ── Across workers ───────────────────────────────────────────────── */

struct Channel {
  Vec<int> items;
  int      pushed   = 0;
  int      popped   = 0;
  bool     finished = false;
};

TEST(CondvarTest, BoundedQueueSurvivesCancellationAcrossWorkers) {
  constexpr int    producers = 32, consumers = 16, per_producer = 64;
  constexpr size_t capacity = 4;
  using Queue               = Mutex<Channel>;
  struct Shared {
    Queue            queue;
    Condvar<Channel> space, work;

    explicit Shared(const Queue &queue)
        : queue(queue),
          space(queue.condvar([](const Channel &c) noexcept { return c.items.len() < capacity; })),
          work(queue.condvar([](const Channel &c) noexcept {
            if (c.items.len()) return Wake::One;
            return c.finished ? Wake::All : Wake::None;
          })) {}

    Promise<void> produce(int left) const {
      if (!left) return resolve();
      auto self = *this;
      return space.wait().then([self, left](Queue::Guard guard) {
        guard->items.push(left);
        ++guard->pushed;
        // Unlock before starting the next round.
        { auto done = std::move(guard); }
        return self.produce(left - 1);
      });
    }

    Promise<void> consume() const {
      auto self = *this;
      return work.wait().then([self](Queue::Guard guard) -> Promise<void> {
        if (!guard->items.len()) return resolve();
        guard->items.pop();
        ++guard->popped;
        { auto done = std::move(guard); }
        return self.consume();
      });
    }

    // Abandon waits in every state. None of them may take a wake along.
    Promise<void> disturb(int left) const {
      if (!left) return resolve();
      auto self = *this;
      return timeout(0, race(space.wait(), work.wait())).then([self, left](Option<Queue::Guard>) {
        return self.disturb(left - 1);
      });
    }
  };

  auto runtime = Runtime::builder().workers(4).build().expect("runtime setup");
  Queue                       queue;
  Shared                      shared(queue);
  Vec<task::JoinHandle<void>> writers, readers;
  for (int i = 0; i < consumers; ++i)
    readers.push(runtime.spawn([shared] { return shared.consume(); }));
  for (int i = 0; i < producers; ++i) {
    writers.push(runtime.spawn([shared] { return shared.produce(per_producer); }));
    writers.push(runtime.spawn([shared] { return shared.disturb(per_producer); }));
  }
  for (auto &job : writers)
    job.join().await();
  queue.with_lock([](Channel &c) { c.finished = true; }).await();
  for (auto &job : readers)
    job.join().await();
  auto result = queue.try_lock();
  ASSERT_TRUE(result);
  EXPECT_EQ(result.unwrap()->pushed, producers * per_producer);
  EXPECT_EQ(result.unwrap()->popped, producers * per_producer);
}

#if XPP_HAS_COROUTINES
TEST(CondvarTest, CoroutineKeepsTheReturnedGuard) {
  EventLoop loop;
  WaitScope scope(loop);
  Store     store;
  auto      ready = stocked_or_closed(store);
  auto      take  = [&]() -> Promise<int> {
    auto guard = co_await ready.wait();
    co_await after(1);
    EXPECT_FALSE(store.try_lock());
    co_return guard->units--;
  };
  auto first = spawn_local(take).join(), second = spawn_local(take).join();
  loop.run(RunMode::NoWait);
  set_units(store, 2);
  EXPECT_EQ(first.await(), 2);
  EXPECT_EQ(second.await(), 1);
  EXPECT_EQ(store.try_lock().unwrap()->units, 0);
}
#endif

} // namespace
} // namespace xpp
