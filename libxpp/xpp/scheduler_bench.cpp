/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <time.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <benchmark/benchmark.h>
#include <xpp/fiber.h>
#include <xpp/promise/combinators.h>
#include <xpp/runtime.h>
#include <xpp/timer.h>
#include <xpp/vec.h>

#include <x/base/time.h>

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
    int result = xpp::spawn([] { return 42; }).join().await();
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
    int result = xpp::spawn([] { return xpp::resolve(42); }).join().await();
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
      xpp::spawn([]() -> xpp::Promise<int> { co_return co_await xpp::resolve(42); }).join().await();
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

template <class Fn> struct WakeTask {
  Fn                              wait;
  xpp::Promise<Clock::time_point> pending;

  xpp::Promise<Clock::duration> operator()() {
    return wait(std::move(pending));
  }
};

template <class Fn>
void wake_latency(benchmark::State &state, const xpp::Executor &executor, Fn wait) {
  for (auto _ : state) {
    auto gate = xpp::async<Clock::time_point>();
    auto task = executor.spawn(WakeTask<Fn>{wait, std::move(gate.first)});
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

using Samples = xpp::Vec<std::chrono::nanoseconds>;

// Nearest rank over the full run, not an average of per-batch percentiles.
double p99_us(Samples &samples) {
  auto rank = samples.end() - 1 - samples.len() / 100;
  std::nth_element(samples.begin(), rank, samples.end());
  return std::chrono::duration<double, std::micro>(*rank).count();
}

// Match xTimerStartManaged's whole-millisecond deadlines. A late callback
// does not shift the deadline of the next tick.
xpp::Timer sample_timer(Samples &drift) {
  uint64_t deadline = xMonoMs() * 1000000;
  return xpp::Timer(1, [&drift, deadline]() mutable {
    deadline += 1000000;
    drift.push(std::chrono::nanoseconds(xMonoNs() - deadline));
  });
}

uint64_t xorshift_rounds(uint64_t value, int rounds) {
  for (int i = 0; i < rounds; ++i) {
    value ^= value << 13;
    value ^= value >> 7;
    value ^= value << 17;
  }
  return value;
}

struct ComputeTask {
  uint64_t          value;
  int               rounds;
  Clock::time_point submitted;

  Clock::duration operator()() {
    auto delay = Clock::now() - submitted;
    value      = xorshift_rounds(value, rounds);
    benchmark::DoNotOptimize(value);
    return delay;
  }
};

void BM_RuntimeSubmit(benchmark::State &state, bool mixed) {
  constexpr int                           batch = 256;
  Samples                                 queue(state.max_iterations + batch);
  Samples                                 drift;
  xpp::Runtime                            runtime(state.range(0));
  xpp::Vec<xpp::Promise<Clock::duration>> tasks(batch);

  // Sample a worker's event loop under the same load as the tasks.
  auto owner = runtime.executor();
  auto timer = owner.spawn([&drift] { return sample_timer(drift); }).join().await();
  if (!timer) {
    state.SkipWithError("failed to start worker timer");
    return;
  }

  while (state.KeepRunningBatch(batch)) {
    for (uint64_t i = 0; i < batch; ++i) {
      // Spread long jobs across round-robin workers in the old Runtime too.
      const int rounds = mixed && i % 17 == 0 ? 65536 : 2048;
      tasks.push(runtime.spawn(ComputeTask{i + 1, rounds, Clock::now()}).join());
    }
    for (auto &task : tasks)
      queue.push(task.await());
    tasks.clear();
  }
  // Stop on the same loop before reading the callback's samples.
  owner.spawn([&timer] { timer.stop(); }).join().await();
  state.SetItemsProcessed(state.iterations());
  state.counters["queue_p99_us"]  = p99_us(queue);
  state.counters["timer_samples"] = drift.len();
  if (!drift.empty()) state.counters["timer_late_p99_us"] = p99_us(drift);
}
BENCHMARK_CAPTURE(BM_RuntimeSubmit, Uniform, false)->Arg(1)->Arg(4)->UseRealTime();
BENCHMARK_CAPTURE(BM_RuntimeSubmit, Mixed, true)->Arg(1)->Arg(4)->UseRealTime();

// Eight independent request handlers share one loop. Each has at most
// one child in flight and resumes on its owner before submitting the next.
// A benchmark that submits only from outside the runtime misses this case.
void BM_RuntimeChildren(benchmark::State &state, int rounds) {
  constexpr int producers    = 8;
  constexpr int per_producer = 32;
  xpp::Runtime  runtime(state.range(0));
  auto          owner    = runtime.executor();
  auto          owner_id = owner.spawn([] { return std::this_thread::get_id(); }).join().await();
  Samples       queue;
  size_t        local   = 0;
  auto          produce = [&] {
    int left = per_producer;
    return xpp::repeat_while([&, left]() mutable {
      ComputeTask job{static_cast<uint64_t>(left), rounds, Clock::now()};
      const bool  more = --left != 0;
      return runtime
        .spawn([job, owner_id]() mutable {
          auto delay = job();
          return std::make_pair(delay, std::this_thread::get_id() == owner_id);
        })
        .join()
        .then([&, more](std::pair<Clock::duration, bool> sample) {
          queue.push(sample.first);
          local += sample.second;
          return more;
        });
    });
  };

  xpp::Vec<xpp::Promise<void>> tasks(producers);
  while (state.KeepRunningBatch(producers * per_producer)) {
    for (int i = 0; i < producers; ++i)
      tasks.push(owner.spawn(produce).join());
    for (auto &task : tasks)
      task.await();
    tasks.clear();
  }
  state.SetItemsProcessed(state.iterations());
  state.counters["queue_p99_us"] = p99_us(queue);
  state.counters["owner_pct"]    = 100.0 * local / queue.len();
}
BENCHMARK_CAPTURE(BM_RuntimeChildren, Short, 2048)->Arg(1)->Arg(4)->UseRealTime();
BENCHMARK_CAPTURE(BM_RuntimeChildren, Long, 131072)->Arg(1)->Arg(4)->UseRealTime();

struct RuntimeWaiter {
  xpp::Promise<Clock::time_point> pending;
  xpp::PromiseResolver<void>      registered;

  xpp::Promise<Clock::duration> operator()() {
    // all() polls in argument order. A FIFO fence on one executor cannot
    // establish that a migratable task has installed its waker.
    return xpp::all(wake_then(std::move(pending)), xpp::lazy([this] { registered.resolve(); }))
      .then([](std::tuple<Clock::duration, xpp::Void> result) { return std::get<0>(result); });
  }
};

void BM_RuntimeWake(benchmark::State &state, int batch) {
  xpp::Runtime                                      runtime(state.range(0));
  Samples                                           queue(state.max_iterations + batch);
  xpp::Vec<xpp::Promise<Clock::duration>>           tasks(batch);
  xpp::Vec<xpp::Promise<void>>                      ready(batch);
  xpp::Vec<xpp::PromiseResolver<Clock::time_point>> gates(batch);
  while (state.KeepRunningBatch(batch)) {
    for (int i = 0; i < batch; ++i) {
      auto gate      = xpp::async<Clock::time_point>();
      auto installed = xpp::async<void>();
      tasks.push(
        runtime.spawn(RuntimeWaiter{std::move(gate.first), std::move(installed.second)}).join());
      gates.push(std::move(gate.second));
      ready.push(std::move(installed.first));
    }
    for (auto &ack : ready)
      ack.await();
    if (batch == 1) std::this_thread::sleep_for(std::chrono::milliseconds(1));

    // Throughput spans the first resolve through the last join. Each
    // continuation measures its own resolve-to-entry delay.
    auto start = Clock::now();
    for (auto &gate : gates)
      gate.resolve(Clock::now());
    for (auto &task : tasks)
      queue.push(task.await());
    state.SetIterationTime(std::chrono::duration<double>(Clock::now() - start).count());
    ready.clear();
    gates.clear();
    tasks.clear();
  }
  state.SetItemsProcessed(state.iterations());
  state.counters["queue_p99_us"] = p99_us(queue);
}
BENCHMARK_CAPTURE(BM_RuntimeWake, Batch, 64)->Arg(1)->Arg(4)->UseManualTime();
BENCHMARK_CAPTURE(BM_RuntimeWake, Idle, 1)->Arg(1)->Arg(4)->Iterations(512)->UseManualTime();

// CPU / real time is the fraction of one core used by the entire idle process.
void BM_RuntimeIdleCPU(benchmark::State &state) {
  xpp::Runtime runtime(state.range(0));
  runtime.spawn([] {}).join().await();
  for (auto _ : state)
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
}
BENCHMARK(BM_RuntimeIdleCPU)->Arg(1)->Arg(4)->UseRealTime()->MeasureProcessCPUTime();

#if !defined(_WIN32)
static double process_cpu_seconds() {
  timespec ts{};
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
  return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}
#endif

// Fixed total work with a bounded in-flight window: separates scheduling
// scalability from producer backlog and keeps queue latency meaningful.
void BM_RuntimeScaling(benchmark::State &state) {
  const int64_t     workers      = state.range(0);
  const int64_t     producers    = state.range(1);
  const int         rounds       = static_cast<int>(state.range(2));
  constexpr int64_t total_rounds = 67108864;
  const int64_t     total_tasks  = total_rounds / rounds;
  const size_t      window       = static_cast<size_t>(64 / producers);

  xpp::Runtime runtime(static_cast<size_t>(workers));
  for (auto _ : state) {
    const size_t per_producer = static_cast<size_t>(total_tasks / producers);
    Samples      queue;
    queue.resize(static_cast<size_t>(total_tasks), std::chrono::nanoseconds{});

    xpp::Vec<std::thread> threads;
    auto                  start = Clock::now();
#if !defined(_WIN32)
    const double cpu0 = process_cpu_seconds();
#endif
    for (int64_t p = 0; p < producers; ++p) {
      threads.push(std::thread([&, p] {
        std::vector<xpp::Promise<Clock::duration>> inflight(window);
        size_t                                     head   = 0;
        const size_t                               offset = static_cast<size_t>(p) * per_producer;
        for (size_t i = 0; i < per_producer; ++i) {
          if (i >= window) queue[offset + i - window] = inflight[head].await();
          inflight[head] = runtime
                             .spawn(ComputeTask{static_cast<uint64_t>(p) * 1000003ULL +
                                                  static_cast<uint64_t>(i) + 1,
                                                rounds, Clock::now()})
                             .join();
          head = (head + 1) % window;
        }
        for (size_t i = 0; i < window; ++i) {
          queue[offset + per_producer - window + i] = inflight[head].await();
          head                                      = (head + 1) % window;
        }
      }));
    }
    for (auto &thread : threads)
      thread.join();
#if !defined(_WIN32)
    const double cpu1 = process_cpu_seconds();
#endif
    const double wall = std::chrono::duration<double>(Clock::now() - start).count();

    state.SetIterationTime(wall);
    state.SetItemsProcessed(total_tasks);
    state.counters["queue_p99_us"] = p99_us(queue);
#if !defined(_WIN32)
    state.counters["cpu_cores"] = (cpu1 - cpu0) / wall;
#endif
  }
}
// Args: workers, producers, rounds. One fixed-work batch per repetition.
BENCHMARK(BM_RuntimeScaling)
  ->ArgsProduct({{1, 4}, {1, 4}, {2048, 8192, 32768, 131072}})
  ->Iterations(1)
  ->UseManualTime();

#if XPP_HAS_COROUTINES
// A producer shares the worker budget with its children. Keep a FIFO window
// of joins, with no per-task clock reads in the throughput measurement.
xpp::Promise<void> pool_producer(xpp::Runtime &pool, size_t producer, size_t count, size_t window,
                                 int rounds, uint64_t *results) {
  std::vector<xpp::Promise<uint64_t>> pending(window);
  size_t                              head = 0;
  for (size_t i = 0; i < count; ++i) {
    if (i >= window) results[i - window] = co_await std::move(pending[head]);
    const uint64_t seed = producer * 1000003ULL + i + 1;
    pending[head] = pool.spawn([seed, rounds] { return xorshift_rounds(seed, rounds); }).join();
    head          = (head + 1) % window;
  }
  for (size_t i = count - window; i < count; ++i) {
    results[i] = co_await std::move(pending[head]);
    head       = (head + 1) % window;
  }
}

void BM_RuntimePool(benchmark::State &state) {
  const size_t workers      = static_cast<size_t>(state.range(0));
  const size_t producers    = static_cast<size_t>(state.range(1));
  const int    rounds       = static_cast<int>(state.range(2));
  const size_t total_tasks  = rounds == 0 ? 32768 : 67108864 / rounds;
  const size_t per_producer = total_tasks / producers;
  const size_t window       = 64 / producers;

  xpp::Runtime runtime(workers);
  runtime.spawn([] {}).join().await();
  std::vector<uint64_t>        results(total_tasks);
  xpp::Vec<xpp::Promise<void>> tasks(producers);
  for (auto _ : state) {
#if !defined(_WIN32)
    const double cpu0 = process_cpu_seconds();
#endif
    auto start = Clock::now();
    for (size_t p = 0; p < producers; ++p) {
      tasks.push(runtime
                   .spawn([&, p] {
                     return pool_producer(runtime, p, per_producer, window, rounds,
                                          results.data() + p * per_producer);
                   })
                   .join());
    }
    for (auto &task : tasks)
      task.await();
    const double wall = std::chrono::duration<double>(Clock::now() - start).count();
#if !defined(_WIN32)
    state.counters["cpu_cores"] = (process_cpu_seconds() - cpu0) / wall;
#endif
    state.SetIterationTime(wall);
    tasks.clear();
    uint64_t checksum = 14695981039346656037ULL;
    for (uint64_t value : results)
      checksum = (checksum ^ value) * 1099511628211ULL;
    benchmark::DoNotOptimize(checksum);
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(total_tasks));
}
// Args: workers, producers, rounds. Producers share the pool with their jobs.
BENCHMARK(BM_RuntimePool)
  ->ArgsProduct({{1, 4}, {1, 4}, {0, 512, 2048, 8192}})
  ->Iterations(1)
  ->UseManualTime();
#endif

} // namespace
