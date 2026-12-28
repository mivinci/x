/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <cstddef>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/service.h>
#include <xpp/service/balance.h>
#include <xpp/test/runtime.h>
#include <xpp/vec.h>

namespace xpp {
namespace {

struct Endpoint {
  Own<int>                  id;
  Promise<Result<int, int>> operator()(int input) {
    return after(1).then([this, input]() -> Result<int, int> {
      if (*id == 0) return err(0);
      return ok(*id + input);
    });
  }
};

TEST(RoundRobin, RetryUsesNextEndpointAndRetainsItsOwner) {
  test::Runtime rt;
  Vec<Endpoint> endpoints;
  endpoints.push(Endpoint{Own<int>(new int(0))});
  endpoints.push(Endpoint{Own<int>(new int(5))});
  auto call =
    service(round_robin(std::move(endpoints))).retry(1, 3, [](int error) { return error == 0; })(7);
  EXPECT_EQ(call.await().unwrap(), 12);
  EXPECT_EQ(rt.now_ms(), 5u);
}

TEST(RoundRobin, CopiesShareOrderAndForwardMoveOnlyArguments) {
  struct Add {
    int tag;
    int operator()(Own<int> value) {
      return tag + *value;
    }
  };
  Vec<Add> endpoints;
  for (int i = 0; i < 3; ++i)
    endpoints.push(Add{i});
  auto       dispatch = round_robin(std::move(endpoints));
  const auto copy     = dispatch;
  ASSERT_EQ(copy.size(), 3u);
  for (int i = 0; i < 7; ++i) {
    auto value = Own<int>(new int(10));
    EXPECT_EQ((i % 2 ? dispatch : copy)(std::move(value)), 10 + i % 3);
  }
}

TEST(RoundRobin, ConcurrentCopiesShareOneTicketSequence) {
  struct Count {
    std::atomic<size_t> *calls;
    void                 operator()() {
      calls->fetch_add(1, std::memory_order_relaxed);
    }
  };
  constexpr size_t    kEndpoints = 3;
  constexpr size_t    kThreads   = 4;
  constexpr size_t    kCalls     = 251;
  std::atomic<size_t> counts[kEndpoints];
  Vec<Count>          endpoints;
  for (auto &count : counts) {
    count.store(0);
    endpoints.push(Count{&count});
  }
  auto             dispatch = round_robin(std::move(endpoints));
  Vec<std::thread> threads;
  for (size_t i = 0; i < kThreads; ++i) {
    threads.push(std::thread([dispatch] {
      for (size_t j = 0; j < kCalls; ++j)
        dispatch();
    }));
  }
  for (auto &thread : threads)
    thread.join();
  for (size_t i = 0; i < kEndpoints; ++i) {
    const auto total = kThreads * kCalls;
    EXPECT_EQ(counts[i].load(), total / kEndpoints + (i < total % kEndpoints));
  }
}

TEST(RoundRobin, RejectsEmptyEndpoints) {
#if XPP_HAS_EXCEPTIONS
  EXPECT_THROW(round_robin(Vec<Endpoint>()), std::invalid_argument);
#else
  EXPECT_DEATH(round_robin(Vec<Endpoint>()), "round_robin requires at least one endpoint");
#endif
}

} // namespace
} // namespace xpp
