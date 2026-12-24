/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <future>
#include <stdexcept>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/promise.h>

#include <x/base/event.h>
#include <x/base/task.h>

namespace {

TEST(WorkAdapterLifecycleTest, PromiseOutlivesLoopWithoutDispatch) {
  xpp::Promise<int> promise;
  xpp::ArcWeak<int> capture;
  {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto           value = xpp::Arc<int>::make(42);
    capture              = xpp::Arc<int>::downgrade(value);
    promise              = xpp::work([value] { return *value; });
  }
  EXPECT_TRUE(capture.is_expired());
  EXPECT_EQ(promise.await(), 42);
}

TEST(WorkAdapterLifecycleTest, WorkerCannotWaitOrConsumeNamedPromise) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           ready   = xpp::resolve(7);
  auto           pending = xpp::after(1);
  EXPECT_THROW(xpp::work([&] { return ready.await(); }).await(), xpp::BlockingAwaitError);
  EXPECT_THROW(xpp::work([&] { pending.await(); }).await(), xpp::BlockingAwaitError);
  ASSERT_TRUE(ready);
  ASSERT_TRUE(pending);
  EXPECT_EQ(ready.await(), 7);
  pending.await();
}

TEST(WorkAdapterLifecycleTest, CPoolCallbacksRejectWaitBeforeFirstPoll) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  struct State {
    xpp::Promise<int>  ready;
    xpp::Promise<void> pending;
    int                polls;
  } state;
  auto worker = [](void *arg) -> void * {
    auto &s = *static_cast<State *>(arg);
    // Rebinding a loop on a pool thread must not enable blocking waits.
    xpp::EventLoop local;
    xpp::WaitScope binding(local);
    EXPECT_THROW(s.ready.await(), xpp::BlockingAwaitError);
    EXPECT_THROW(s.pending.await(), xpp::BlockingAwaitError);
    return nullptr;
  };
  for (bool offload : {false, true}) {
    state.polls   = 0;
    state.ready   = xpp::resolve(7);
    state.pending = xpp::lazy([&] {
      ++state.polls;
      return xpp::after(1);
    });
    if (offload) {
      ASSERT_NE(xWorkSubmit(nullptr, worker, nullptr, nullptr, &state), nullptr);
      loop.run();
    } else {
      auto group = xTaskGroupCreate(nullptr);
      ASSERT_NE(group, nullptr);
      ASSERT_NE(xTaskSubmit(group, worker, &state), nullptr);
      xTaskGroupDestroy(group);
    }
    EXPECT_EQ(state.polls, 0);
    ASSERT_TRUE(state.ready);
    ASSERT_TRUE(state.pending);
    EXPECT_EQ(state.ready.await(), 7);
    state.pending.await();
    EXPECT_EQ(state.polls, 1);
  }
}

TEST(WorkAdapterLifecycleTest, DropWhileRunningThenDestroyWithoutDispatch) {
  xpp::ArcWeak<int>  capture;
  std::promise<void> started;
  std::promise<void> release;
  {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    auto           promise = xpp::Promise<int>();
    {
      auto value = xpp::Arc<int>::make(42);
      capture    = xpp::Arc<int>::downgrade(value);
      promise    = xpp::work([value, &started, &release] {
        started.set_value();
        release.get_future().wait();
        return *value;
      });
    }
    started.get_future().wait();
    promise = {};
    EXPECT_FALSE(capture.is_expired());
    release.set_value();
  }
  EXPECT_TRUE(capture.is_expired());
}

TEST(WorkAdapterLifecycleTest, CompletedVoidPromiseCannotCancelReusedWork) {
  xpp::EventLoop     loop;
  xpp::WaitScope     scope(loop);
  xpp::ArcWeak<int>  capture;
  xpp::Promise<void> promise;
  {
    auto value = xpp::Arc<int>::make(0);
    capture    = xpp::Arc<int>::downgrade(value);
    promise    = xpp::work([value] { ++*value; });
  }
  promise.await();
  loop.run();
  EXPECT_TRUE(capture.is_expired());

  // The next offload can reuse the completed promise's work slot.
  bool done = false;
  ASSERT_NE(xWorkSubmit(
              nullptr, [](void *) -> void * { return nullptr; },
              [](void *arg, void *) { *static_cast<bool *>(arg) = true; }, nullptr, &done),
            nullptr);
  promise = {};
  loop.run();
  EXPECT_TRUE(done);
}

TEST(WorkAdapterLifecycleTest, DropOnAnotherLoopWhileCompleting) {
  xpp::EventLoop    loop;
  xpp::EventLoop    other;
  xpp::WaitScope    scope(loop);
  xpp::ArcWeak<int> capture;
  xpp::Promise<int> promise;
  {
    auto value = xpp::Arc<int>::make(42);
    capture    = xpp::Arc<int>::downgrade(value);
    promise    = xpp::work([value] { return *value; });
  }
  std::thread drop(
    [&](xpp::Promise<int> pending) {
      xpp::WaitScope binding(other);
      pending = {};
    },
    std::move(promise));
  loop.run();
  drop.join();
  EXPECT_TRUE(capture.is_expired());
}

TEST(WorkAdapterLifecycleTest, SubmissionFailureReleasesCaptures) {
  ASSERT_EQ(xEventLoopCurrent(), nullptr);
  xpp::ArcWeak<int> capture;
  xpp::Promise<int> promise;
  {
    auto value = xpp::Arc<int>::make(42);
    capture    = xpp::Arc<int>::downgrade(value);
    promise    = xpp::work([value] { return *value; });
  }
  EXPECT_TRUE(capture.is_expired());
  EXPECT_THROW(promise.await(), std::runtime_error);
}

TEST(WorkAdapterLifecycleTest, PropagatesWorkerExceptionsAndAcceptsLvalues) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           job = []() -> int { throw std::logic_error("job failed"); };
  EXPECT_THROW(xpp::work(job).await(), std::logic_error);
  EXPECT_THROW(xpp::work([] { throw 7; }).await(), int);
  EXPECT_EQ(xpp::work([] { return 42; }).await(), 42);
  loop.run();
}

} // namespace
