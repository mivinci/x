# Scheduler benchmarks

[← Promise](./)

On XPP `5ba7ac5`, four busy workers kept a task waiting 102.37 ms for a 5 ms timer. Yielding every 16,384 iterations brought that wait down to 5.01 ms. The interval between yields also affected how quickly a busy server could reply to a request.

## Measurement setup

External probes compared XPP `68cb4e9` (baseline) with `5ba7ac5` on one Apple M4 with four performance cores, six efficiency cores and 16 GiB of memory. The probes ran one at a time on macOS 27.0.1 arm64, with no CPU affinity set.

XPP used Apple Clang 21, C++20 Release, kqueue, fibers enabled and tracing disabled. The Go 1.27.3 probes set `GOMAXPROCS` to the worker count. Tokio 1.54.1 used its multithreaded runtime with Rust 1.96.0. The probes used four workers unless stated otherwise. A round is one iteration of a 64-bit xorshift loop.

Times are medians. Each P99 is the median of the per-trial 99th percentiles, calculated by nearest rank. Percentage changes use unrounded measurements.

## Spawning and joining children

Producers ran in the same pool as their children. They split the **total window** of outstanding children evenly and waited for results in submission order. With four producers and a window of four, each producer waited for one child before spawning the next.

Both Go variants started a goroutine per child. **Go new** allocated a buffered result channel per child. **Go reuse** kept one channel per window slot. Each case ran two warmup batches and 20 timed batches. Throughput is the batch size divided by the median time to submit, run and join the batch.

### Empty tasks on four workers

Each batch ran 32,768 tasks with zero compute rounds. Rates are in millions of tasks per second.

| Producers | Window | `68cb4e9` | `5ba7ac5` | XPP change | Go new | Go reuse | Tokio |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 4 | 3.54 | 4.65 | +31.14% | 4.10 | 4.86 | 4.02 |
| 1 | 64 | 6.90 | 6.64 | −3.70% | 6.49 | 7.61 | 4.26 |
| 4 | 4 | 18.58 | 20.50 | +10.37% | 10.81 | 12.09 | 10.13 |
| 4 | 64 | 26.05 | 25.95 | −0.40% | 12.90 | 15.13 | 8.98 |

Throughput fell most with one producer and a window of 64. A separate sweep of that case used the same binaries, four warmups and 40 interleaved trials per task size. Go reuse was faster than XPP at 0, 64 and 256 rounds.

| Rounds per task | 0 | 64 | 256 | 4,096 | 65,536 |
| --- | ---: | ---: | ---: | ---: | ---: |
| Tasks per batch | 32,768 | 32,768 | 16,384 | 2,048 | 256 |
| XPP change | −2.26% | −1.53% | +0.36% | +0.09% | −0.15% |

### Long tasks on four workers

Each batch ran 128 tasks of 1,048,576 rounds each with a window of 64. Rates are in tasks per second.

| Producers | `68cb4e9` | `5ba7ac5` | Go new | Go reuse | Tokio |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 2,497.9 | 2,496.7 | 2,496.0 | 2,495.3 | 2,496.5 |
| 4 | 2,497.9 | 2,498.0 | 2,496.5 | 2,496.3 | 2,497.2 |

### One worker

Tokio led all four empty-task cases at 9.12–10.15 million tasks/s. XPP `5ba7ac5` reached 7.11–8.99 million. All implementations finished about 700 long tasks/s.

## Choosing a checkpoint interval

For each [checkpoint](structured.md#cooperative-scheduling), a probe manually polled an `xpp::Promise<T>` coroutine through 1,000,000 direct `co_await` operations. On the polling thread, C++ `operator new` calls fell from 1,000,000 to zero for each case. Coroutine setup still took two allocations. A separate build with counting disabled measured nine trials per case.

| Direct `co_await` | `68cb4e9` (ns/op) | `5ba7ac5` (ns/op) |
| --- | ---: | ---: |
| `xpp::task::consume_budget()` | 18.904 | 3.007 |
| `xpp::task::yield_now()` | 24.614 | 9.565 |

On `Runtime(4)`, four tasks each ran 67,108,864 rounds with a 5 ms timer pending. `yield_now()` requests another turn at every checkpoint. `consume_budget()` spends one of 128 credits per call, so a check every 128 rounds allows roughly 16,384 rounds per turn.

| Checkpoint | Rounds per check | `68cb4e9` overhead | `5ba7ac5` overhead |
| --- | ---: | ---: | ---: |
| `yield_now()` | 16,384 | 0.57% | 0.42% |
| `consume_budget()` | 128 | 1.88% | 0.56% |
| `consume_budget()` | 256 | 0.83% | 0.32% |
| `consume_budget()` | 1,024 | 0.28% | 0.22% |

The probe timed the span from the first task's start to the last task's finish. Each of ten groups compared the median of three runs with the same build's uninterrupted loop. Overhead is the median of those ten percentage changes.

## A 5 ms timer on busy workers

The probe armed a timer before starting four tasks. Each cell gives the median time in milliseconds from the start of timer registration until the waiting task resumed, over 30 samples. In the rows marked **Yes**, each task yielded every 16,384 rounds.

| Rounds per task | Yield | `68cb4e9` | `5ba7ac5` | Go | Tokio |
| ---: | --- | ---: | ---: | ---: | ---: |
| 0 | No | 6.29 | 6.29 | 6.27 | 9.04 |
| 8,388,608 | No | 12.81 | 12.81 | 12.81 | 12.81 |
| 8,388,608 | Yes | 4.59 | 5.01 | 5.02 | 5.51 |
| 67,108,864 | No | 102.37 | 102.37 | 22.06 | 102.35 |
| 67,108,864 | Yes | 4.44 | 5.01 | 5.01 | 5.44 |

On `68cb4e9`, 60 of 150 waits ended early, covering every sample in both yielding cases. On `5ba7ac5`, all 150 waits lasted at least 5,000,000 ns. A synchronous call can still occupy a worker until it returns, even past the [scheduler's batch target](internals.md#wait-steps-and-fairness).

For a call you cannot split, such as `std::sort`, [`xpp::CpuPool`](executor.md#isolate-cpu-work) can free the runtime workers. A separate `5ba7ac5` probe repeated the longest uninterrupted case 30 times per mode. Moving the four jobs from `Runtime(4)` to `CpuPool(4, 16)` cut the timer wait from 102.37 to 6.31 ms. The last job finished at 102.44 ms on the runtime and 102.45 ms on the pool. The pool used **four additional compute threads** and had room for 16 queued jobs.

## Mixed load on the event loops

Each worker loop ran one compute task that yielded between chunks. An external producer submitted a short task every 3 ms and wrote to a pipe every 7 ms. Queue delay ran from submission to the first poll. Pipe delay ran from the write to the reader resuming on its loop.

Each version ran six trials per chunk size with 256 short tasks and 64 pipe events per trial. With 64 observations, the pipe P99 is the maximum in each trial. Each arrow points from `68cb4e9` to `5ba7ac5`.

| Metric | 16,384 rounds per chunk | 131,072 rounds per chunk |
| --- | ---: | ---: |
| Queue P50 (µs) | 9.0 → 8.2 | 89.6 → 94.9 |
| Queue P99 (µs) | 28.0 → 27.3 | 200.0 → 199.7 |
| Pipe P50 (µs) | 217.5 → 58.5 | 2,246.2 → 302.9 |
| Pipe P99 (µs) | 611.4 → 80.6 | 6,220.0 → 406.4 |
| Background throughput change | +0.41% | −0.20% |

With the larger chunks, pipe P99 fell 93.5% while median queue delay for short tasks rose 5.9%.

## TCP echo under CPU load

A separate client process sent 16-byte requests over one persistent loopback TCP connection with at most one request in flight. Four server tasks computed continuously and yielded between chunks. Round-trip time (RTT) runs from the actual send to the full reply, including client wakeup, kernel I/O and server work.

XPP kept the echo task on one event loop. Tokio could move it between workers. Both used `yield_now()` between compute chunks. Go used `runtime.Gosched()`.

**Fixed rate.** The client targeted 1,000 requests/s for 16,384-round chunks and 200 requests/s for 131,072-round chunks. Both send and echo rates stayed within 1% of target. Each case had six trials of 16 warmup and 256 measured requests. At 200 requests/s, including client delay from the scheduled send raised the `5ba7ac5` P99 from 257.2 to 2,533.8 µs.

**Closed loop.** The client sent the next request as soon as the reply arrived. Each case had eight trials of 32 warmup and 1,024 measured requests. Faster replies increased the request rate.

For each chunk size, **Work** gives the four background tasks' combined throughput in millions of rounds per second.

| Client | Server | P99 at 16,384 (µs) | Work (M/s) | P99 at 131,072 (µs) | Work (M/s) |
| --- | --- | ---: | ---: | ---: | ---: |
| Fixed rate | `68cb4e9` | 537.6 | 2,518.7 | 3,224.9 | 2,612.5 |
| Fixed rate | `5ba7ac5` | 104.5 | 2,479.8 | 257.2 | 2,614.0 |
| Fixed rate | Tokio | 126.3 | 2,102.6 | 246.8 | 2,487.6 |
| Closed loop | `68cb4e9` | 535.1 | 2,533.2 | 3,217.1 | 2,606.3 |
| Closed loop | `5ba7ac5` | 83.0 | 1,489.4 | 345.1 | 2,455.9 |
| Closed loop | Tokio | 86.4 | 1,374.2 | 326.7 | 2,220.5 |
| Closed loop | Go | 15,058.0 | 2,605.4 | 15,131.0 | 2,613.7 |

At fixed rates, XPP background throughput changed by **−1.54%** and **+0.06%** for the smaller and larger chunks. In the closed loop it fell by **41.2%** and **5.8%**. With the smaller chunks, the median closed-loop rate rose from about 2,536 to 20,884 replies/s.

## Run the repository benchmark

The probes behind the tables above live outside the repository. The repository's `scheduler_bench` is a separate Google Benchmark executable. With C++20 coroutines, `BM_RuntimePool` exercises the in-pool FIFO pattern with a total window of 64 outstanding joins. Its three arguments select workers, producers and compute rounds per task. `BM_RuntimeSubmit` submits batches of 256 tasks from outside the runtime. `BM_RuntimeChildren` runs eight producers on one loop with one child outstanding per producer.

With Google Benchmark installed, run these commands from the repository root.

```sh
cmake -S . -B build-bench -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DX_BUILD_TESTS=OFF -DXPP_BUILD_BENCHMARKS=ON
cmake --build build-bench --target scheduler_bench
./build-bench/libxpp/xpp/scheduler_bench \
  --benchmark_filter='^BM_Runtime(Submit|Children|Pool)/' --benchmark_min_time=0.05s
```
