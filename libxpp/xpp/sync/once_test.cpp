/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "once.h"

#include <atomic>
#include <stdexcept>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/own.h>
#include <xpp/vec.h>

namespace xpp {
namespace sync {
namespace {

TEST(OnceTest, FirstPollWinsAndTheValueOutlivesAllHandles) {
  ArcWeak<const int> observer;
  {
    auto result = [&] {
      Once<int> source;
      auto      copy = source;
      EXPECT_FALSE(copy.get());
      auto late  = source.get_or_init([] { return resolve(2); });
      auto first = copy.get_or_init([] { return resolve(1); }).await();
      EXPECT_EQ(source.get().as_deref(), first.get());
      EXPECT_EQ(late.await().get(), first.get());
      observer = Arc<const int>::downgrade(first);
      return first;
    }();
    EXPECT_EQ(*result, 1);
    EXPECT_FALSE(observer.is_expired());
  }
  EXPECT_TRUE(observer.is_expired());
}

TEST(OnceTest, FailedInitializationHandsOffToTheOldestWaiterOnly) {
  Once<int> value;
  using Attempt = Result<int, int>;
  auto gate     = async<Attempt>();
  auto failed = xpp::_::_extract_node(value.get_or_try_init([&] { return std::move(gate.first); }));
  int  called = 0;
  auto retry  = xpp::_::_extract_node(value.get_or_init([&] {
    ++called;
    return resolve(7);
  }));
  auto other  = xpp::_::_extract_node(value.get_or_try_init([&] {
    ++called;
    return resolve(Attempt(ok, 8));
  }));
  PromiseContext cx;
  ASSERT_FALSE(failed->poll(cx));
  ASSERT_FALSE(retry->poll(cx));
  ASSERT_FALSE(other->poll(cx));
  gate.second.resolve(Attempt(err, 11));
  ASSERT_EQ(failed->poll(cx).unwrap().unwrap_err(), 11);
  EXPECT_FALSE(value.get());
  EXPECT_FALSE(other->poll(cx));
  EXPECT_EQ(called, 0);
  auto result = retry->poll(cx);
  ASSERT_TRUE(result);
  EXPECT_EQ(*result.take(), 7);
  EXPECT_EQ(*other->poll(cx).unwrap().unwrap(), 7);
  EXPECT_EQ(called, 1);
}

TEST(OnceTest, ChildIsDestroyedBeforeReservedAndQueuedWaitersCancel) {
  Once<> flag;
  auto   gate    = async<void>();
  int    called  = 0;
  auto   attempt = xpp::_::_extract_node(flag.call_once([&] { return std::move(gate.first); }));
  auto   make    = [&] {
    return xpp::_::_extract_node(flag.call_once([&] {
      EXPECT_FALSE(gate.second.is_pending());
      ++called;
      return resolve();
    }));
  };
  auto           reserved = make();
  auto           dropped  = make();
  auto           last     = make();
  PromiseContext cx;
  ASSERT_FALSE(attempt->poll(cx));
  ASSERT_FALSE(reserved->poll(cx));
  ASSERT_FALSE(dropped->poll(cx));
  ASSERT_FALSE(last->poll(cx));
  ASSERT_TRUE(gate.second.is_pending());
  dropped.reset();
  attempt.reset();
  EXPECT_FALSE(gate.second.is_pending());
  EXPECT_FALSE(last->poll(cx));
  reserved.reset();
  EXPECT_TRUE(last->poll(cx));
  EXPECT_TRUE(make()->poll(cx));
  EXPECT_EQ(called, 1);
}

TEST(OnceTest, ThrowingOrEmptyFactoryAndRejectedChildCanRetry) {
  Once<> init;
  EXPECT_THROW(
    init.call_once([]() -> Promise<void> { throw std::runtime_error("factory"); }).await(),
    std::runtime_error);
  EXPECT_THROW(init.call_once([] { return Promise<void>(); }).await(), std::logic_error);
  auto gate = async<void>();
  gate.second.reject(std::make_exception_ptr(std::runtime_error("child")));
  EXPECT_THROW(init.call_once([&] { return std::move(gate.first); }).await(), std::runtime_error);
  int calls = 0;
  init
    .call_once([&] {
      ++calls;
      return resolve();
    })
    .await();
  init
    .call_once([&] {
      ++calls;
      return resolve();
    })
    .await();
  EXPECT_EQ(calls, 1);
}

TEST(OnceTest, HoldsMoveOnlyFactoriesAndValues) {
  struct Builder {
    Own<int>          data;
    Promise<Own<int>> operator()() {
      return resolve(std::move(data));
    }
  };
  Once<Own<int>> value;
  auto           init   = value.get_or_init(Builder{Own<int>(new int(12))});
  auto           result = init.await();
  EXPECT_EQ(**result, 12);
}

TEST(OnceTest, SuccessWakesEveryRegisteredWaiterAcrossThreads) {
  struct Config {
    int serial;
    int check;
  };
  Once<Config> value;
  auto         gate = async<Config>();
  auto init = xpp::_::_extract_node(value.get_or_init([&] { return std::move(gate.first); }));
  PromiseContext cx;
  ASSERT_FALSE(init->poll(cx));

  std::atomic<int> registered{0};
  std::atomic<int> observed{0};
  Vec<std::thread> workers;
  for (int i = 0; i < 8; ++i) {
    workers.push(std::thread([&] {
      PromiseContext context;
      auto next = xpp::_::_extract_node(value.get_or_init([] { return resolve(Config{0, 0}); }));
      EXPECT_FALSE(next->poll(context));
      registered.fetch_add(1, std::memory_order_release);
      context.park();
      auto actual = next->poll(context);
      auto sync   = value.get();
      if (actual && actual.as_deref() == sync.as_deref() && actual.as_deref()->serial == 71 &&
          actual.as_deref()->check == 213)
        ++observed;
    }));
  }
  while (registered.load(std::memory_order_acquire) < 8)
    std::this_thread::yield();
  gate.second.resolve(Config{71, 213});
  ASSERT_TRUE(init->poll(cx));
  for (auto &worker : workers)
    worker.join();
  EXPECT_EQ(observed.load(), 8);
}

} // namespace
} // namespace sync
} // namespace xpp
