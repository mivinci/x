/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise_adapter_work_test.cpp - Tests for WorkAdapter / Promise::work()
 */
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>

#include <gtest/gtest.h>
#include <xpp/promise.h>
#include <xpp/promise_combinators.h>

namespace xpp {
namespace {

/* ───────────────────── work() tests ───────────────────── */

TEST(PromiseWorkTest, BasicWork) {
  EventLoop loop;
  WaitScope scope(loop);
  int       result = work([] { return 42; }).await();
  EXPECT_EQ(result, 42);
}

TEST(PromiseWorkTest, PreservesAlignmentOfMoveOnlyCallbacksAndResults) {
  struct alignas(128) Payload {
    explicit Payload(std::uintptr_t address) : job(address) {}
    Payload(Payload &&other) noexcept : job(other.job) {
      aligned = other.aligned && reinterpret_cast<std::uintptr_t>(this) % alignof(Payload) == 0;
    }
    std::uintptr_t job;
    bool           aligned = true;
  };
  struct alignas(128) Job {
    Job()       = default;
    Job(Job &&) = default;

    Payload operator()() & {
      return Payload(reinterpret_cast<std::uintptr_t>(this));
    }
  };
  EventLoop        loop;
  WaitScope        scope(loop);
  Promise<Payload> jobs[16];
  for (auto &job : jobs)
    job = work(Job{});
  for (auto &job : jobs) {
    auto value = job.await();
    EXPECT_EQ(value.job % alignof(Job), 0u);
    EXPECT_TRUE(value.aligned);
  }
}

TEST(PromiseWorkTest, WorkWithString) {
  EventLoop   loop;
  WaitScope   scope(loop);
  std::string result = work([] { return std::string("from thread pool"); }).await();
  EXPECT_EQ(result, "from thread pool");
}

TEST(PromiseWorkTest, WorkWithThenChain) {
  EventLoop loop;
  WaitScope scope(loop);
  int       result = work([] { return 10; }).then([](int x) { return x * 3; }).await();
  EXPECT_EQ(result, 30);
}

TEST(PromiseWorkTest, WorkWithSleep) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      start  = std::chrono::steady_clock::now();
  int       result = work([] {
                 std::this_thread::sleep_for(std::chrono::milliseconds(50));
                 return 99;
               }).await();
  auto      ms =
    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
      .count();
  EXPECT_EQ(result, 99);
  EXPECT_GE(ms, 40);
}

TEST(PromiseWorkTest, WorkRaceWithTimer) {
  EventLoop loop;
  WaitScope scope(loop);
  int       result = race(work([] {
                      std::this_thread::sleep_for(std::chrono::milliseconds(100));
                      return 200;
                    }),
                          after(10).then([] { return -1; }))
                 .await();
  EXPECT_EQ(result, -1);
}

} // namespace
} // namespace xpp
