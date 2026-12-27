# Scheduler benchmarks

[← Promise](./)

On XPP `5ba7ac5`, four busy workers kept a task waiting 102.37 ms for a 5 ms timer. Yielding every 16,384 iterations brought that wait down to 5.01 ms. The interval between yields also affected how quickly a busy server could reply to a request.

For XPP `294e16d9`, see [XPP, Go and Tokio at equal parallelism](#xpp-go-and-tokio-at-equal-parallelism).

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

For a call you cannot split, such as `std::sort`, [`xpp::WorkPool`](executor.md#isolate-synchronous-work) can free the runtime workers. A separate `5ba7ac5` probe repeated the longest uninterrupted case 30 times per mode. Moving the four jobs from `Runtime(4)` to a dedicated pool with **four additional workers** and 16 queue slots cut the timer wait from 102.37 to 6.31 ms. The last job finished at 102.44 ms on the runtime and 102.45 ms on the pool.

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

The probes behind the tables above live outside the repository. The Google Benchmark cases in `libxpp/bench/scheduler_bench.cpp` build into the `scheduler_bench` executable.

The four immediate promise cases run without an event loop. Local cases bind the caller's loop before timing. Remote cases keep that loop bound and submit to a separate worker. `BM_RemoteExecutor` times the round trip. `BM_RemoteWake` and `BM_RemoteCoroutineWake` time only the interval from resolving the promise to entering the continuation on the worker.

With C++20 coroutines, `BM_RuntimePool` exercises the in-pool FIFO pattern with a total window of 64 outstanding joins. Its three arguments select workers, producers and compute rounds per task. `BM_RuntimeSubmit` submits batches of 256 tasks from outside the runtime. `BM_RuntimeChildren` runs eight producers on one loop with one child outstanding per producer.

With Google Benchmark installed, run these commands from the repository root.

```sh
cmake -S . -B build-bench -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_STANDARD=20 -DX_BUILD_STATIC=ON -DX_TLS_BACKEND=none \
  -DX_BUILD_TESTS=OFF -DXPP_BUILD_BENCHMARKS=ON
cmake --build build-bench --target scheduler_bench
./build-bench/libxpp/bench/scheduler_bench \
  --benchmark_filter='^BM_Runtime(Submit|Children|Pool)/' --benchmark_min_time=0.05s
```

## Native scheduling and task storage

This comparison used the repository benchmark on `3e829d3e` and `cc93a6d2`. Both builds ran on the Apple M4 described above with macOS 27.0.1, kqueue, Apple Clang 21.0.0 and Google Benchmark 1.8.5. The static builds used `-O3 -DNDEBUG -std=gnu++20 -fno-exceptions` with fibers on and tracing off. The OS chose the cores.

Each group ran once per build to warm up, then 40 times per build, alternating which version ran first. The tables give medians across processes. Each P99 is the median of the 40 per-run percentiles. For each pass, run the binary once per row and quote the filter in the shell.

| `--benchmark_filter` | `--benchmark_min_time` |
| --- | ---: |
| `^BM_Runtime(Pool/\|Scaling/4/4/(2048\|131072)/)` | `1x` |
| `^BM_(Local(Spawn\|SpawnCoroutine\|SpawnPromise\|Executor\|Batch)\|RemoteExecutor)/` | `262144x` |
| `^BM_Runtime(Submit/(Uniform\|Mixed)\|Wake/Batch\|Children/Short)/4/` | `131072x` |
| `^BM_RuntimeChildren/Long/4/` | `2048x` |

### In-pool throughput

`BM_RuntimePool` times the entire batch, from spawning the producers to joining the last one. Each batch contains 32,768 empty tasks or 67,108,864 xorshift rounds divided evenly among the tasks. The total window stays at 64. Rates are in millions of tasks per second.

| Workers | Producers | Rounds/task | `3e829d3e` | `cc93a6d2` | Change |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 1 | 0 | 11.36 | 13.97 | +23.04% |
| 1 | 4 | 0 | 11.62 | 13.79 | +18.64% |
| 4 | 1 | 0 | 6.65 | 10.10 | +51.85% |
| 4 | 4 | 0 | 28.59 | 36.12 | +26.31% |
| 4 | 4 | 512 | 4.5956 | 4.7592 | +3.56% |
| 4 | 4 | 2,048 | 1.2441 | 1.2549 | +0.87% |
| 4 | 4 | 8,192 | 0.3176 | 0.3180 | +0.14% |

Both four-worker configurations completed empty tasks faster in 39 of 40 paired runs. With one producer, four workers still reached only 72% of the single-worker rate for empty tasks. At 512 rounds per task that ratio rose to 3.08×. With four producers, four workers reached 2.62× the single-worker rate for empty tasks and 3.57× at 8,192 rounds per task.

### Queue delay on four workers

External submissions ran in batches of 256. Uniform tasks ran 2,048 rounds. Mixed batches used 65,536 rounds for every seventeenth task starting with the first. The eight pinned parents shared one loop and submitted children of 2,048 or 131,072 rounds. Queue delay measures submission to first entry. For wake batches of 64, delay measures each resolve to continuation entry and throughput spans the first resolve through the last join.

| Workload | Before (M/s) | After (M/s) | Before P99 (µs) | After P99 (µs) |
| --- | ---: | ---: | ---: | ---: |
| External, uniform | 0.9886 | 1.0128 | 211.67 | 213.40 |
| External, mixed | 0.3645 | 0.3673 | 561.67 | 559.71 |
| Pinned parents, short | 0.8989 | 0.9318 | 7.96 | 7.63 |
| Pinned parents, long | 0.01962 | 0.01965 | 399.50 | 398.87 |
| Wake batch | 2.1963 | 2.3060 | 20.40 | 19.00 |

The pinned parents saw lower queue P99 for short children in all 40 pairs. Uniform external submissions split evenly, with lower queue P99 in 20 of 40 pairs.

With four external producers sharing a window of 64, `BM_RuntimeScaling/4/4/2048` rose from 0.916 to 0.961 million tasks/s. Queue P99 fell from 73.65 to 71.04 µs. At 131,072 rounds per task, throughput changed by +0.17% and queue P99 by −0.34%.

### Timer drift under load

`BM_RuntimeSubmit` also samples a 1 ms timer on one worker. Each callback measures its delay from the original tick schedule. In the uniform case the median run captured 132 ticks before and 129 after. P99 lateness rose from 29.02 to 30.67 µs. Under mixed load it went from 116.04 to 115.58 µs.

A second set of 40 pairs used `--benchmark_filter='^BM_RuntimeSubmit/Uniform/4/' --benchmark_min_time=1048576x` to collect more ticks. The median counts rose to 1,058 and 1,034. P99 lateness went from 31.94 to 31.40 µs, with a lower value in 18 of 40 pairs. The direction of the timer change varied between runs. Throughput rose in all 40 pairs, by 2.34% across medians, and queue P99 went from 209.42 to 206.88 µs.

### Local and remote execution

Each case waits for one result before submitting the next, except `LocalBatch`, which runs 64 tasks per loop drain. `RemoteExecutor` makes a round trip to the only worker of a separate runtime. Times are nanoseconds per task.

| Benchmark | Before | After | Change |
| --- | ---: | ---: | ---: |
| `LocalSpawn` | 140.25 | 130.74 | −6.78% |
| `LocalBatch` | 66.48 | 61.29 | −7.80% |
| `LocalSpawnPromise` | 152.62 | 142.29 | −6.77% |
| `LocalSpawnCoroutine` | 196.51 | 177.54 | −9.65% |
| `LocalExecutor` | 133.39 | 122.47 | −8.19% |
| `RemoteExecutor` | 2676.66 | 2675.58 | −0.04% |

### Allocations at submission

A separate probe blocked the only worker of `Runtime(1)` and preallocated space for 16,384 join handles. An outside thread submitted `[i] { return i + 1; }` with a `uint64_t` capture. The probe counted `operator new` and scheduler `malloc` calls on the submitting thread, adding up both the requested sizes and the usable sizes reported by macOS `malloc_size()`. After counting stopped, the probe released the worker and checked every result.

| Submission | Calls/task | Requested bytes/task | Usable bytes/task |
| --- | ---: | ---: | ---: |
| Shared (`runtime.spawn`) | 3 → 1 | 640 → 632 | 688 → 640 |
| Pinned (`executor.spawn`) | 2 → 1 | 568 → 560 | 608 → 640 |

The [combined allocation](internals.md#ready-tasks-and-loop-ownership) saved 48 usable bytes per queued shared task. For pinned tasks, the allocator rounded the single block up to a size class that cost 32 extra bytes per task. A delayed join or stale waker can retain the block after the callable is destroyed. Each pool worker limits its cache of released blocks to 16 KiB in requested sizes.

## XPP, Go and Tokio at equal parallelism

On the [same Apple M4](#measurement-setup), the external probes ran XPP `294e16d9`, Go 1.27.3 and Tokio 1.54.1 with Rust 1.96.0. Each row sets XPP's pool size, Go's `GOMAXPROCS` and Tokio's worker count to the same value. macOS chose the cores. XPP used the [static Release configuration](#native-scheduling-and-task-storage).

Producers and children shared the pool and the [FIFO window](#spawning-and-joining-children) held 64 children in total. Each child had its own task or goroutine. Go new allocated a buffered channel for each result. Go reuse allocated one per window slot. The probes ran one at a time in rotating order, with three warmup batches and 24 measured batches per configuration. They verified every result after timing.

Rates are **millions of tasks per second**, using the median batch time from producer submission through the last join. Each batch ran 32,768 tasks at 0 or 64 rounds and 131,072 tasks at 512 rounds.

| Workers | Producers | Rounds/task | XPP | Go new | Go reuse | Tokio |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 1 | 0 | 13.18 | 7.07 | 8.29 | 10.20 |
| 2 | 1 | 0 | 8.89 | 6.91 | 7.98 | 5.14 |
| 4 | 1 | 0 | 7.58 | 6.66 | 7.63 | 4.37 |
| 1 | 4 | 0 | 12.93 | 7.12 | 8.28 | 10.39 |
| 2 | 4 | 0 | 24.15 | 9.55 | 10.32 | 6.25 |
| 4 | 4 | 0 | 36.70 | 13.75 | 15.31 | 8.79 |
| 4 | 1 | 64 | 7.27 | 6.72 | 7.53 | 4.69 |
| 4 | 4 | 64 | 23.68 | 10.97 | 12.35 | 8.25 |
| 4 | 1 | 512 | 4.07 | 3.57 | 3.65 | 3.57 |
| 4 | 4 | 512 | 4.73 | 4.09 | 4.23 | 4.03 |

With one producer on four workers, XPP and Go reuse came within 1% of each other on empty tasks. A second run with a different order and 40 measured batches reversed their ranking. At 64 rounds, Go reuse led both runs. XPP used 540 ns of process CPU time per task in the first run, compared with 428 ns for Go reuse.

With four producers on four workers, XPP had the shortest batch time at 64 rounds in all 24 trials and all 40 repeats. Separate batches timed the delay from submission to the start of each child. Median batch P99 was 2.33 µs for XPP, 9.46 µs for Go new, 9.08 µs for Go reuse and 13.96 µs for Tokio.

At 1,048,576 rounds per task with 128 tasks per batch and four producers, all runtimes reached about 700 tasks/s on one worker and 2,496–2,497 tasks/s on four. A control split the same work into one contiguous range per worker, with 12 measured batches. XPP's speedup from one to four workers was 3.57× with both submission patterns.

The [5 ms timer test](#a-5-ms-timer-on-busy-workers) used 30 samples per case. With four workers each computing 67,108,864 rounds continuously, the waiting task resumed after a median of 102.37 ms in XPP, 21.81 ms in Go and 102.35 ms in Tokio. Yielding every 16,384 rounds brought those times to 5.01, 5.02 and 5.45 ms respectively.
