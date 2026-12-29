/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstddef>
#include <cstdint>
#include <utility>

#include <benchmark/benchmark.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/service.h>
#include <xpp/task.h>
#include <xpp/vec.h>

namespace {

using Reply = xpp::Result<int, int>;

Reply increment(int value) {
  return xpp::ok(value + 1);
}

xpp::Promise<Reply> suspended(int value) {
  return xpp::task::yield_now().then([value] { return increment(value); });
}

enum Policy {
  Lazy,
  Plain,
  Bounded,
  Deadline,
  Protected
};

template <class Handler> auto configure(Handler handler, Policy policy) {
  auto svc = xpp::service(handler);
  if (policy >= Bounded) svc.concurrency_limit(128).buffer(256).load_shed();
  if (policy >= Deadline) svc.timeout(3000);
  if (policy >= Protected) svc.rate_limit(SIZE_MAX, 1000).circuit_breaker(5, 10000);
  return svc;
}

template <class F> void ready(benchmark::State &state, F call) {
  for (auto _ : state) {
    auto reply = call(41).await();
    if (!reply || reply.unwrap() != 42) {
      state.SkipWithError("unexpected service reply");
      break;
    }
    benchmark::DoNotOptimize(reply);
  }
  state.SetItemsProcessed(state.iterations());
}

// Compare the same lazy invocation with and without policy processing.
// Construct the service once, outside the measured loop.
void BM_ServiceReady(benchmark::State &state, Policy policy) {
  if (policy == Lazy)
    return ready(state, [](int n) { return xpp::lazy([n] { return increment(n); }); });
  auto svc = configure(increment, policy);
  if (policy == Protected)
    return ready(state, svc.retry(2, 1, [](int error) { return error == 1; }));
  ready(state, svc);
}

BENCHMARK_CAPTURE(BM_ServiceReady, lazy, Lazy)->UseRealTime();
BENCHMARK_CAPTURE(BM_ServiceReady, plain, Plain)->UseRealTime();
BENCHMARK_CAPTURE(BM_ServiceReady, bounded, Bounded)->UseRealTime();
BENCHMARK_CAPTURE(BM_ServiceReady, deadline, Deadline)->UseRealTime();
BENCHMARK_CAPTURE(BM_ServiceReady, protected, Protected)->UseRealTime();

template <class F> void batch(benchmark::State &state, F call) {
  constexpr int kBatch = 256;
  auto runtime = xpp::Runtime::builder().workers(static_cast<size_t>(state.range(0))).build();
  if (!runtime) {
    state.SkipWithError(xpp::runtime_error_message(runtime.unwrap_err()));
    return;
  }
  auto &rt  = *runtime;
  using Job = decltype(rt.spawn(call, 0));
  xpp::Vec<Job> jobs(kBatch);
  rt.spawn([] {}).join().await();
  for (auto _ : state) {
    for (int i = 0; i < kBatch; ++i)
      jobs.push(rt.spawn(call, i));
    int total = 0;
    for (auto &job : jobs) {
      auto reply = job.join().await();
      if (!reply) {
        state.SkipWithError("admitted batch rejected");
        return;
      }
      total += reply.unwrap();
    }
    if (total != kBatch * (kBatch + 1) / 2) {
      state.SkipWithError("incorrect batch sum");
      return;
    }
    jobs.clear();
  }
  state.SetItemsProcessed(state.iterations() * kBatch);
}

// Each handler suspends once. Include submission, contention and joining in
// every variant, with one producer and the same worker and batch counts.
void BM_ServiceBatch(benchmark::State &state, Policy policy) {
  if (policy == Lazy) return batch(state, suspended);
  auto svc = configure(suspended, policy);
  if (policy == Protected)
    return batch(state, svc.retry(2, 1, [](int error) { return error == 1; }));
  batch(state, svc);
}

BENCHMARK_CAPTURE(BM_ServiceBatch, direct, Lazy)->Arg(1)->Arg(4)->UseRealTime();
BENCHMARK_CAPTURE(BM_ServiceBatch, plain, Plain)->Arg(1)->Arg(4)->UseRealTime();
BENCHMARK_CAPTURE(BM_ServiceBatch, bounded, Bounded)->Arg(1)->Arg(4)->UseRealTime();
BENCHMARK_CAPTURE(BM_ServiceBatch, deadline, Deadline)->Arg(1)->Arg(4)->UseRealTime();
BENCHMARK_CAPTURE(BM_ServiceBatch, protected, Protected)->Arg(1)->Arg(4)->UseRealTime();

} // namespace
