/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <time.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <utility>

#include <benchmark/benchmark.h>
#include <xpp/event.h>
#include <xpp/fiber.h>
#include <xpp/pair.h>
#include <xpp/promise.h>
#include <xpp/promise/combinators.h>
#include <xpp/result.h>
#include <xpp/runtime.h>
#include <xpp/task/join_set.h>
#include <xpp/timer.h>
#include <xpp/tuple.h>
#include <xpp/vec.h>

#include <x/base/thread.h>
#include <x/base/time.h>

namespace {

using Nanoseconds = int64_t;

Nanoseconds now_ns() {
  return static_cast<Nanoseconds>(xMonoNs());
}

double seconds(Nanoseconds ns) {
  return static_cast<double>(ns) * 1e-9;
}

void sleep_ms(unsigned ms) {
#ifdef _WIN32
  Sleep(ms);
#else
  timespec delay{static_cast<time_t>(ms / 1000), static_cast<long>(ms % 1000) * 1000000L};
  while (nanosleep(&delay, &delay) != 0 && errno == EINTR) {}
#endif
}

// These promises complete on the first poll. Run them without a bound loop.
void BM_ReadyAwait(benchmark::State &state) {
  for (auto _ : state) {
    int result = xpp::resolve(42).await();
    benchmark::DoNotOptimize(result);
  }
}
BENCHMARK(BM_ReadyAwait)->UseRealTime();

void BM_LazyAwait(benchmark::State &state) {
  for (auto _ : state) {
    int result = xpp::lazy([] { return 42; }).await();
    benchmark::DoNotOptimize(result);
  }
}
BENCHMARK(BM_LazyAwait)->UseRealTime();

void BM_ThenPromise(benchmark::State &state) {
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
  for (auto _ : state) {
    int result = compose_coroutine().await();
    benchmark::DoNotOptimize(result);
  }
}
BENCHMARK(BM_CoroutinePromise)->UseRealTime();
#endif

// Local cases bind the caller's loop once before timing. Calling Runtime::block_on()
// per iteration would also measure submission and completion of a root task.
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
    auto gate = xpp::async<Nanoseconds>();
    auto task = xpp::fiber([&gate] {
      auto start = gate.first.await();
      return now_ns() - start;
    });
    gate.second.resolve(now_ns());
    state.SetIterationTime(seconds(task.await()));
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

xpp::Result<xpp::Runtime, xpp::RuntimeError> start_runtime(benchmark::State &state,
                                                           size_t            workers) {
  auto runtime = xpp::Runtime::builder().workers(workers).build();
  if (!runtime) state.SkipWithError(xpp::runtime_error_message(runtime.unwrap_err()));
  return runtime;
}

// Remote cases submit to a separate worker. Keep a loop bound on the calling
// thread so a pending join exercises the loop's wakeup path.
void BM_RemoteExecutor(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           runtime = start_runtime(state, 1);
  if (!runtime) return;
  submit_and_join(state, runtime->executor());
}
BENCHMARK(BM_RemoteExecutor)->UseRealTime();

xpp::Promise<Nanoseconds> wake_then(xpp::Promise<Nanoseconds> pending) {
  return pending.then([](Nanoseconds start) { return now_ns() - start; });
}

template <class Fn> struct WakeTask {
  Fn                        wait;
  xpp::Promise<Nanoseconds> pending;

  xpp::Promise<Nanoseconds> operator()() {
    return wait(std::move(pending));
  }
};

template <class Fn>
void wake_latency(benchmark::State &state, const xpp::Executor &executor, Fn wait) {
  for (auto _ : state) {
    auto gate = xpp::async<Nanoseconds>();
    auto task = executor.spawn(WakeTask<Fn>{wait, std::move(gate.first)});
    // FIFO on this exact loop ensures the first poll has installed the waker.
    // Time only resolve to continuation entry, excluding setup and return.
    executor.spawn([] {}).join().await();
    gate.second.resolve(now_ns());
    state.SetIterationTime(seconds(task.join().await()));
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
  auto           runtime = start_runtime(state, 1);
  if (!runtime) return;
  wake_latency(state, runtime->executor(), wake_then);
}
BENCHMARK(BM_RemoteWake)->UseManualTime();

#if XPP_HAS_COROUTINES
xpp::Promise<Nanoseconds> wake_coroutine(xpp::Promise<Nanoseconds> pending) {
  auto start = co_await std::move(pending);
  co_return now_ns() - start;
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
  auto           runtime = start_runtime(state, 1);
  if (!runtime) return;
  wake_latency(state, runtime->executor(), wake_coroutine);
}
BENCHMARK(BM_RemoteCoroutineWake)->UseManualTime();
#endif

using Samples = xpp::Vec<Nanoseconds>;

// Nearest rank over the full run, not an average of per-batch percentiles.
double percentile_us(Samples &samples, size_t percentile) {
  auto rank = samples.end() - 1 - samples.len() * (100 - percentile) / 100;
  std::nth_element(samples.begin(), rank, samples.end());
  return static_cast<double>(*rank) / 1000.0;
}

// Include timer granularity in the observed drift. A late callback does
// not shift the deadline of the next tick.
xpp::Timer sample_timer(Samples &drift) {
  Nanoseconds deadline = now_ns();
  return xpp::Timer(1, [&drift, deadline]() mutable {
    deadline += 1000000;
    drift.push(now_ns() - deadline);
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
  uint64_t    value;
  int         rounds;
  Nanoseconds submitted;

  Nanoseconds operator()() {
    auto delay = now_ns() - submitted;
    value      = xorshift_rounds(value, rounds);
    benchmark::DoNotOptimize(value);
    return delay;
  }
};

void BM_RuntimeSubmit(benchmark::State &state, bool mixed) {
  constexpr int batch = 256;
  Samples       queue(state.max_iterations + batch);
  Samples       drift;
  auto          built = start_runtime(state, state.range(0));
  if (!built) return;
  auto &runtime = *built;

  xpp::Vec<xpp::Promise<Nanoseconds>> tasks(batch);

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
      tasks.push(runtime.spawn(ComputeTask{i + 1, rounds, now_ns()}).join());
    }
    for (auto &task : tasks)
      queue.push(task.await());
    tasks.clear();
  }
  // Stop on the same loop before reading the callback's samples.
  owner.spawn([&timer] { timer.stop(); }).join().await();
  state.SetItemsProcessed(state.iterations());
  state.counters["queue_p99_us"]  = percentile_us(queue, 99);
  state.counters["timer_samples"] = drift.len();
  if (!drift.empty()) state.counters["timer_late_p99_us"] = percentile_us(drift, 99);
}
BENCHMARK_CAPTURE(BM_RuntimeSubmit, Uniform, false)->Arg(1)->Arg(4)->UseRealTime();
BENCHMARK_CAPTURE(BM_RuntimeSubmit, Mixed, true)->Arg(1)->Arg(4)->UseRealTime();

// Eight independent request handlers share one loop. Each has at most
// one child in flight and resumes on its owner before submitting the next.
// A benchmark that submits only from outside the runtime misses this case.
void BM_RuntimeChildren(benchmark::State &state, int rounds) {
  constexpr int producers    = 8;
  constexpr int per_producer = 32;
  auto          built        = start_runtime(state, state.range(0));
  if (!built) return;
  auto &runtime = *built;
  auto  owner   = runtime.executor();
  owner.spawn([] {}).join().await();
  Samples queue;
  size_t  local   = 0;
  auto    produce = [&] {
    int left = per_producer;
    return xpp::repeat_while([&, left]() mutable {
      ComputeTask job{static_cast<uint64_t>(left), rounds, now_ns()};
      const bool  more = --left != 0;
      return runtime
        .spawn([job, &owner]() mutable {
          auto delay = job();
          return xpp::make_pair(delay, owner.is_current());
        })
        .join()
        .then([&, more](xpp::Pair<Nanoseconds, bool> sample) {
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
  state.counters["queue_p99_us"] = percentile_us(queue, 99);
  state.counters["owner_pct"]    = 100.0 * local / queue.len();
}
BENCHMARK_CAPTURE(BM_RuntimeChildren, Short, 2048)->Arg(1)->Arg(4)->UseRealTime();
BENCHMARK_CAPTURE(BM_RuntimeChildren, Long, 131072)->Arg(1)->Arg(4)->UseRealTime();

struct RuntimeWaiter {
  xpp::Promise<Nanoseconds>  pending;
  xpp::PromiseResolver<void> registered;

  xpp::Promise<Nanoseconds> operator()() {
    // all() polls in argument order. A FIFO fence on one executor cannot
    // establish that a migratable task has installed its waker.
    return xpp::all(wake_then(std::move(pending)), xpp::lazy([this] { registered.resolve(); }))
      .then([](xpp::Tuple<Nanoseconds, xpp::Void> result) { return xpp::get<0>(result); });
  }
};

void BM_RuntimeWake(benchmark::State &state, int batch) {
  auto built = start_runtime(state, state.range(0));
  if (!built) return;
  auto &runtime = *built;

  Samples                                     queue(state.max_iterations + batch);
  xpp::Vec<xpp::Promise<Nanoseconds>>         tasks(batch);
  xpp::Vec<xpp::Promise<void>>                ready(batch);
  xpp::Vec<xpp::PromiseResolver<Nanoseconds>> gates(batch);
  while (state.KeepRunningBatch(batch)) {
    for (int i = 0; i < batch; ++i) {
      auto gate      = xpp::async<Nanoseconds>();
      auto installed = xpp::async<void>();
      tasks.push(
        runtime.spawn(RuntimeWaiter{std::move(gate.first), std::move(installed.second)}).join());
      gates.push(std::move(gate.second));
      ready.push(std::move(installed.first));
    }
    for (auto &ack : ready)
      ack.await();
    if (batch == 1) sleep_ms(1);

    // Throughput spans the first resolve through the last join. Each
    // continuation measures its own resolve-to-entry delay.
    auto start = now_ns();
    for (auto &gate : gates)
      gate.resolve(now_ns());
    for (auto &task : tasks)
      queue.push(task.await());
    state.SetIterationTime(seconds(now_ns() - start));
    ready.clear();
    gates.clear();
    tasks.clear();
  }
  state.SetItemsProcessed(state.iterations());
  state.counters["queue_p99_us"] = percentile_us(queue, 99);
}
BENCHMARK_CAPTURE(BM_RuntimeWake, Batch, 64)->Arg(1)->Arg(4)->UseManualTime();
BENCHMARK_CAPTURE(BM_RuntimeWake, Idle, 1)->Arg(1)->Arg(4)->Iterations(512)->UseManualTime();

// CPU / real time is the fraction of one core used by the entire idle process.
void BM_RuntimeIdleCPU(benchmark::State &state) {
  auto runtime = start_runtime(state, state.range(0));
  if (!runtime) return;
  runtime->spawn([] {}).join().await();
  for (auto _ : state)
    sleep_ms(100);
}
BENCHMARK(BM_RuntimeIdleCPU)->Arg(1)->Arg(4)->UseRealTime()->MeasureProcessCPUTime();

#if !defined(_WIN32)
static double process_cpu_seconds() {
  timespec ts{};
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
  return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}
#endif

template <class T> xpp::Vec<xpp::Promise<T>> promise_window(size_t window) {
  xpp::Vec<xpp::Promise<T>> slots(window);
  for (size_t i = 0; i < window; ++i)
    slots.push(xpp::Promise<T>{});
  return slots;
}

struct ScalingProducer {
  xpp::Runtime &runtime;
  Nanoseconds  *queue;
  size_t        producer;
  size_t        count;
  size_t        window;
  int           rounds;
  xThread       thread;

  static void *run(void *arg) {
    static_cast<ScalingProducer *>(arg)->produce();
    return nullptr;
  }

  void produce() {
    auto   inflight = promise_window<Nanoseconds>(window);
    size_t head     = 0;
    for (size_t i = 0; i < count; ++i) {
      if (i >= window) queue[i - window] = inflight[head].await();
      const uint64_t seed = producer * 1000003ULL + i + 1;
      inflight[head]      = runtime.spawn(ComputeTask{seed, rounds, now_ns()}).join();
      head                = (head + 1) % window;
    }
    for (size_t i = count - window; i < count; ++i) {
      queue[i] = inflight[head].await();
      head     = (head + 1) % window;
    }
  }
};

// Fixed total work with a bounded in-flight window: separates scheduling
// scalability from producer backlog and keeps queue latency meaningful.
void BM_RuntimeScaling(benchmark::State &state) {
  const int64_t     workers      = state.range(0);
  const int64_t     producers    = state.range(1);
  const int         rounds       = static_cast<int>(state.range(2));
  constexpr int64_t total_rounds = 67108864;
  const int64_t     total_tasks  = total_rounds / rounds;
  const size_t      window       = static_cast<size_t>(64 / producers);

  auto built = start_runtime(state, static_cast<size_t>(workers));
  if (!built) return;
  auto &runtime = *built;
  for (auto _ : state) {
    const size_t per_producer = static_cast<size_t>(total_tasks / producers);
    Samples      queue;
    queue.resize(static_cast<size_t>(total_tasks), Nanoseconds{});

    // Finish building the argument array before handing out pointers to the threads.
    xpp::Vec<ScalingProducer> jobs(static_cast<size_t>(producers));
    for (size_t p = 0; p < static_cast<size_t>(producers); ++p)
      jobs.push({runtime, queue.data() + p * per_producer, p, per_producer, window, rounds, {}});

    auto start = now_ns();
#if !defined(_WIN32)
    const double cpu0 = process_cpu_seconds();
#endif
    size_t started = 0;
    for (auto &job : jobs) {
      if (xThreadCreate(&job.thread, ScalingProducer::run, &job) != 0) break;
      ++started;
    }
    for (size_t i = 0; i < started; ++i)
      xThreadJoin(jobs[i].thread);
    if (started != jobs.len()) {
      state.SkipWithError("failed to start producer thread");
      return;
    }
#if !defined(_WIN32)
    const double cpu1 = process_cpu_seconds();
#endif
    const double wall = seconds(now_ns() - start);

    state.SetIterationTime(wall);
    state.SetItemsProcessed(total_tasks);
    state.counters["queue_p99_us"] = percentile_us(queue, 99);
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
xpp::Promise<uint64_t> submit_pool_task(xpp::Runtime &pool, size_t producer, size_t index,
                                        int rounds) {
  const uint64_t seed = producer * 1000003ULL + index + 1;
  return pool.spawn([seed, rounds] { return xorshift_rounds(seed, rounds); }).join();
}

// A producer shares the worker budget with its children. Keep a FIFO window
// of joins, with no per-task clock reads in the throughput measurement.
xpp::Promise<void> pool_producer(xpp::Runtime &pool, size_t producer, size_t count, size_t window,
                                 int rounds, uint64_t *results) {
  auto   pending = promise_window<uint64_t>(window);
  size_t head    = 0;
  for (size_t i = 0; i < count; ++i) {
    if (i >= window) results[i - window] = co_await std::move(pending[head]);
    pending[head] = submit_pool_task(pool, producer, i, rounds);
    head          = (head + 1) % window;
  }
  for (size_t i = count - window; i < count; ++i) {
    results[i] = co_await std::move(pending[head]);
    head       = (head + 1) % window;
  }
}

// Drain each wave before submitting the next. Keep results in submission order
// for the checksum regardless of the order in which we join the children.
template <bool Reverse>
xpp::Promise<void> wave_producer(xpp::Runtime &pool, size_t producer, size_t count, size_t window,
                                 int rounds, uint64_t *results) {
  auto pending = promise_window<uint64_t>(window);
  for (size_t start = 0; start < count; start += window) {
    const size_t batch = std::min(window, count - start);
    for (size_t i = 0; i < batch; ++i)
      pending[i] = submit_pool_task(pool, producer, start + i, rounds);
    for (size_t i = 0; i < batch; ++i) {
      const size_t index     = Reverse ? batch - 1 - i : i;
      results[start + index] = co_await std::move(pending[index]);
    }
  }
}

xpp::Promise<void> join_set_producer(xpp::Runtime &pool, size_t producer, size_t count,
                                     size_t window, int rounds, uint64_t *results) {
  struct Reply {
    size_t   index;
    uint64_t value;
  };
  xpp::task::JoinSet<Reply> jobs;
  for (size_t i = 0; i < count + window; ++i) {
    if (i >= window) {
      auto next            = co_await jobs.join_next();
      auto reply           = next.unwrap();
      results[reply.index] = reply.value;
    }
    if (i < count) {
      const uint64_t seed = producer * 1000003ULL + i + 1;
      jobs.spawn_on(pool, [i, seed, rounds] { return Reply{i, xorshift_rounds(seed, rounds)}; });
    }
  }
}

void run_pool_batch(benchmark::State &state, decltype(&pool_producer) produce, size_t total_tasks) {
  const size_t workers      = static_cast<size_t>(state.range(0));
  const size_t producers    = static_cast<size_t>(state.range(1));
  const int    rounds       = static_cast<int>(state.range(2));
  const size_t per_producer = total_tasks / producers;
  const size_t window       = 64 / producers;

  auto built = start_runtime(state, workers);
  if (!built) return;
  auto &runtime = *built;
  runtime.spawn([] {}).join().await();
  xpp::Vec<uint64_t> results;
  results.resize(total_tasks, 0);
  xpp::Vec<xpp::Promise<void>> tasks(producers);
  for (auto _ : state) {
#if !defined(_WIN32)
    const double cpu0 = process_cpu_seconds();
#endif
    auto start = now_ns();
    for (size_t p = 0; p < producers; ++p) {
      tasks.push(runtime
                   .spawn([&, p] {
                     return produce(runtime, p, per_producer, window, rounds,
                                    results.data() + p * per_producer);
                   })
                   .join());
    }
    for (auto &task : tasks)
      task.await();
    const double wall = seconds(now_ns() - start);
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

void BM_RuntimePool(benchmark::State &state) {
  const auto rounds = state.range(2);
  run_pool_batch(state, pool_producer, rounds == 0 ? 32768 : 67108864 / rounds);
}
// Args: workers, producers, rounds. Producers share the pool with their jobs.
BENCHMARK(BM_RuntimePool)
  ->ArgsProduct({{1, 4}, {1, 4}, {0, 512, 2048, 8192}})
  ->Iterations(1)
  ->UseManualTime();

// Match the fixed task count and window in the cross-runtime probes.
constexpr size_t kFixedPoolTasks = 131072;

const auto fixed_pool_args = [](auto *bench) {
  bench->ArgsProduct({{1, 2, 4}, {1, 4}, {0, 64, 512}})->Iterations(1)->UseManualTime();
};

void BM_RuntimeWave(benchmark::State &state, decltype(&pool_producer) produce) {
  run_pool_batch(state, produce, kFixedPoolTasks);
}
BENCHMARK_CAPTURE(BM_RuntimeWave, FIFO, wave_producer<false>)->Apply(fixed_pool_args);
BENCHMARK_CAPTURE(BM_RuntimeWave, Reverse, wave_producer<true>)->Apply(fixed_pool_args);

void BM_RuntimeJoinSet(benchmark::State &state) {
  run_pool_batch(state, join_set_producer, kFixedPoolTasks);
}
BENCHMARK(BM_RuntimeJoinSet)->Apply(fixed_pool_args);

// Measure time to first execution independently of the clock-free throughput
// probes. The producer occupies a worker and awaits the oldest outstanding job.
xpp::Promise<void> mixed_producer(xpp::Runtime &pool, size_t period, Samples &delays) {
  constexpr size_t window  = 64;
  auto             pending = promise_window<Nanoseconds>(window);
  for (size_t i = 0; i < delays.len() + window; ++i) {
    auto &slot = pending[i % window];
    if (i >= window) delays[i - window] = co_await std::move(slot);
    if (i < delays.len()) {
      const int rounds = i % period == 0 ? 65536 : 64;
      slot             = pool.spawn(ComputeTask{i + 1, rounds, now_ns()}).join();
    }
  }
}

void BM_RuntimeMixedQueue(benchmark::State &state) {
  const auto period  = static_cast<size_t>(state.range(0));
  auto       runtime = start_runtime(state, 4);
  if (!runtime) return;
  auto &pool = *runtime;
  pool.spawn([] {}).join().await();
  Samples delays;
  delays.resize(kFixedPoolTasks, Nanoseconds{});
  for (auto _ : state) {
    const auto start = now_ns();
    pool.spawn([&] { return mixed_producer(pool, period, delays); }).join().await();
    state.SetIterationTime(seconds(now_ns() - start));

    Samples short_jobs, long_jobs;
    for (size_t i = 0; i < delays.len(); ++i)
      (i % period == 0 ? long_jobs : short_jobs).push(delays[i]);
    state.counters["short_p50_us"] = percentile_us(short_jobs, 50);
    state.counters["short_p95_us"] = percentile_us(short_jobs, 95);
    state.counters["short_p99_us"] = percentile_us(short_jobs, 99);
    state.counters["long_p50_us"]  = percentile_us(long_jobs, 50);
    state.counters["long_p95_us"]  = percentile_us(long_jobs, 95);
    state.counters["long_p99_us"]  = percentile_us(long_jobs, 99);
  }
}
BENCHMARK(BM_RuntimeMixedQueue)->Arg(16)->Arg(17)->Arg(18)->Iterations(1)->UseManualTime();
#endif

} // namespace
