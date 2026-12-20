/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <chrono>
#include <utility>

#include <benchmark/benchmark.h>
#include <xpp/executor.h>
#include <xpp/fiber.h>

namespace {

using Clock = std::chrono::steady_clock;

void BM_ReadyAwait(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  for (auto _ : state) {
    int result = xpp::resolve(42).await();
    benchmark::DoNotOptimize(result);
  }
}
BENCHMARK(BM_ReadyAwait)->UseRealTime();

void BM_LazyAwait(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  for (auto _ : state) {
    int result = xpp::lazy([] { return 42; }).await();
    benchmark::DoNotOptimize(result);
  }
}
BENCHMARK(BM_LazyAwait)->UseRealTime();

void BM_ThenPromise(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  for (auto _ : state) {
    int result = xpp::resolve(41).then([](int value) { return xpp::resolve(value + 1); }).await();
    benchmark::DoNotOptimize(result);
  }
}
BENCHMARK(BM_ThenPromise)->UseRealTime();

#if XPP_HAS_COROUTINES
xpp::Promise<int> compose_coroutine() {
  int value = co_await xpp::resolve(41);
  co_return co_await xpp::resolve(value + 1);
}

void BM_CoroutinePromise(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  for (auto _ : state) {
    int result = compose_coroutine().await();
    benchmark::DoNotOptimize(result);
  }
}
BENCHMARK(BM_CoroutinePromise)->UseRealTime();
#endif

void BM_LocalSpawn(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  for (auto _ : state) {
    int result = xpp::spawn([] { return 42; }).await();
    benchmark::DoNotOptimize(result);
  }
}
BENCHMARK(BM_LocalSpawn)->UseRealTime();

void BM_LocalBatch(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  constexpr int  batch = 64;
  while (state.KeepRunningBatch(batch)) {
    int completed = 0;
    for (int index = 0; index < batch; ++index)
      xpp::spawn([&completed] { ++completed; });
    loop.run();
    if (completed != batch) {
      state.SkipWithError("loop returned with outstanding tasks");
      break;
    }
  }
}
BENCHMARK(BM_LocalBatch)->UseRealTime();

void BM_LocalSpawnPromise(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  for (auto _ : state) {
    int result = xpp::spawn([] { return xpp::resolve(42); }).await();
    benchmark::DoNotOptimize(result);
  }
}
BENCHMARK(BM_LocalSpawnPromise)->UseRealTime();

#if XPP_HAS_COROUTINES
void BM_LocalSpawnCoroutine(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  for (auto _ : state) {
    int result =
      xpp::spawn([]() -> xpp::Promise<int> { co_return co_await xpp::resolve(42); }).await();
    benchmark::DoNotOptimize(result);
  }
}
BENCHMARK(BM_LocalSpawnCoroutine)->UseRealTime();
#endif

#if XPP_FIBER
void BM_LocalFiber(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  for (auto _ : state) {
    int result = xpp::fiber([] { return 42; }).await();
    benchmark::DoNotOptimize(result);
  }
}
BENCHMARK(BM_LocalFiber)->UseRealTime();

void BM_FiberWake(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  for (auto _ : state) {
    auto gate = xpp::async<Clock::time_point>();
    auto task = xpp::fiber([&gate] {
      auto start = gate.first.await();
      return Clock::now() - start;
    });
    gate.second.resolve(Clock::now());
    state.SetIterationTime(std::chrono::duration<double>(task.await()).count());
  }
}
BENCHMARK(BM_FiberWake)->UseManualTime();
#endif

void submit_and_join(benchmark::State &state, const xpp::Executor &executor) {
  executor.spawn([] {}).join().await();
  for (auto _ : state) {
    int result = executor.spawn([] { return 42; }).join().await();
    benchmark::DoNotOptimize(result);
  }
}

void BM_LocalExecutor(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  submit_and_join(state, xpp::Executor::current());
}
BENCHMARK(BM_LocalExecutor)->UseRealTime();

void BM_RemoteExecutor(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  xpp::Runtime   runtime(1);
  submit_and_join(state, runtime.executor());
}
BENCHMARK(BM_RemoteExecutor)->UseRealTime();

xpp::Promise<Clock::duration> wake_then(xpp::Promise<Clock::time_point> pending) {
  return pending.then([](Clock::time_point start) { return Clock::now() - start; });
}

template <class Fn>
void wake_latency(benchmark::State &state, const xpp::Executor &executor, Fn wait) {
  for (auto _ : state) {
    auto gate = xpp::async<Clock::time_point>();
    auto task = executor.spawn(
      [wait, pending = std::move(gate.first)]() mutable { return wait(std::move(pending)); });
    // FIFO on this exact loop ensures the first poll has installed the waker.
    // Time only resolve to continuation entry, excluding setup and return.
    executor.spawn([] {}).join().await();
    gate.second.resolve(Clock::now());
    state.SetIterationTime(std::chrono::duration<double>(task.join().await()).count());
  }
}

void BM_LocalWake(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  wake_latency(state, xpp::Executor::current(), wake_then);
}
BENCHMARK(BM_LocalWake)->UseManualTime();

void BM_RemoteWake(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  xpp::Runtime   runtime(1);
  wake_latency(state, runtime.executor(), wake_then);
}
BENCHMARK(BM_RemoteWake)->UseManualTime();

#if XPP_HAS_COROUTINES
xpp::Promise<Clock::duration> wake_coroutine(xpp::Promise<Clock::time_point> pending) {
  auto start = co_await std::move(pending);
  co_return Clock::now() - start;
}

void BM_LocalCoroutineWake(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  wake_latency(state, xpp::Executor::current(), wake_coroutine);
}
BENCHMARK(BM_LocalCoroutineWake)->UseManualTime();

void BM_RemoteCoroutineWake(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  xpp::Runtime   runtime(1);
  wake_latency(state, runtime.executor(), wake_coroutine);
}
BENCHMARK(BM_RemoteCoroutineWake)->UseManualTime();
#endif

} // namespace
