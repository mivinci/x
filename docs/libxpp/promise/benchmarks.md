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

On a [four-worker runtime](executor.md#start-a-runtime), four tasks each ran 67,108,864 rounds with a 5 ms timer pending. `yield_now()` requests another turn at every checkpoint. `consume_budget()` spends one of 128 credits per call, so a check every 128 rounds allows roughly 16,384 rounds per turn.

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

For a call you cannot split, such as `std::sort`, [`xpp::WorkPool`](executor.md#isolate-synchronous-work) can free the runtime workers. A separate `5ba7ac5` probe repeated the longest uninterrupted case 30 times per mode. Moving the four jobs from the four runtime workers to a dedicated pool with **four additional workers** and 16 queue slots cut the timer wait from 102.37 to 6.31 ms. The last job finished at 102.44 ms on the runtime and 102.45 ms on the pool.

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

## HTTPS with a bounded blocking pool

On 2026-12-29, the [blocking task API](executor.md#run-blocking-tasks) ran the same
background computation alongside a single-port HTTPS service in five configurations.
Each used **four execution threads**. Eight client threads and one producer ran in
the same process. The three split configurations used three event loops for HTTP
and one thread for computation. The pinned variant used the fourth event loop.
Both blocking pools allowed 64 waiting jobs.

Each trial used eight persistent TLS 1.3 connections with HTTP/1.1 and a 1 KiB
response. Clients targeted 8,000 requests/s with one request outstanding per connection.
After 450 ms of warmup, each 1.68 s window contained 13,440 requests. Loaded trials
submitted 800 jobs at 2.1 ms intervals, each performing 786,432 dependent 64-bit
xorshift rounds. All jobs completed and returned the expected values.

Each number is the median of seven interleaved trials. Request latency starts at
the scheduled send time and includes late sends. Queue time runs from submission
to function entry. CPU is the sum of the four execution threads, including warmup
and drain. Each measure has its own median.

| Platform | Placement | Requests/s | HTTPS P50 (µs) | HTTPS P99 (µs) | Job queue P99 (µs) | Worker CPU (ms) |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| macOS | Idle | 8,000.0 | 34.67 | 42.63 | — | 165.66 |
| macOS | Shared `spawn` | 8,000.0 | 26.71 | 864.04 | 6.58 | 1,376.06 |
| macOS | Pinned executor | 8,000.0 | 32.17 | 41.79 | 6.42 | 1,372.98 |
| macOS | `spawn_blocking` | 8,000.0 | 33.29 | 42.25 | 5.92 | 1,368.95 |
| macOS | `WorkPool::submit` | 8,000.0 | 29.17 | 41.58 | 6.25 | 1,377.36 |
| Linux VM | Idle | 7,999.8 | 143.54 | 244.58 | — | 226.99 |
| Linux VM | Shared `spawn` | 8,000.0 | 131.63 | 1,299.25 | 18.33 | 1,342.51 |
| Linux VM | Pinned executor | 8,000.0 | 122.21 | 343.58 | 17.04 | 1,403.41 |
| Linux VM | `spawn_blocking` | 8,000.0 | 119.00 | 233.42 | 27.71 | 1,374.03 |
| Linux VM | `WorkPool::submit` | 8,000.0 | 114.58 | 219.71 | 31.46 | 1,343.74 |

Moving the calculation from shared `spawn` to `spawn_blocking` reduced request P99
by 95.1% on macOS and 82.0% on Linux. On macOS, P50 rose by 6.58 µs. Measured from
the actual send, P50 went from 20.75 to 20.96 µs. In the Linux VM, job queue P99
rose by 9.38 µs. The seven `spawn_blocking` request P99s ranged from 41.63 to
50.38 µs on macOS and 182.50 to 268.04 µs in the VM.

Both builds used C++11, `-O3 -DNDEBUG -fno-exceptions`, fibers on and tracing off.
The Apple M4 host ran macOS 27.0.1 with Apple Clang 21 and OpenSSL 4.1.1. A
four-vCPU ARM64 guest on the same host ran Linux 6.1 with GCC 16.2 and OpenSSL
3.6.5. Throughput includes responses that arrived after the window. The fixed
arrival rate limits what this experiment can say about maximum throughput.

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

With C++20 coroutines, `BM_RuntimePool` collects results in submission order and `BM_RuntimeJoinSet` collects them in completion order. Each producer replaces a child as it collects a result. `BM_RuntimeWave/FIFO` and `BM_RuntimeWave/Reverse` issue a full window, join the children in forward or reverse order, then refill the window. The arguments select workers, producers and compute rounds per task. Producers share the worker pool with their children and split a total window of 64 equally. Both wave cases and the [JoinSet benchmark](#joinset-throughput) submit 131,072 tasks per measurement.

`BM_RuntimeMixedQueue` uses four workers and one FIFO producer with a rolling window of 64. Its argument is the interval between long tasks, starting with the first task. A long task computes 65,536 rounds and a short task computes 64. The benchmark records submission and first entry for each of 131,072 tasks and reports P50, P95 and P99 in microseconds for each class. Use the clock-free child tasks above to measure throughput.

`BM_RuntimeSubmit` submits batches of 256 tasks from outside the runtime. `BM_RuntimeChildren` runs eight producers on one loop with one child outstanding per producer.

With Google Benchmark installed, run these commands from the repository root.

```sh
cmake -S . -B build-bench -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_STANDARD=20 -DX_BUILD_STATIC=ON -DX_TLS_BACKEND=none \
  -DX_BUILD_TESTS=OFF -DXPP_BUILD_BENCHMARKS=ON
cmake --build build-bench --target scheduler_bench
./build-bench/libxpp/bench/scheduler_bench \
  --benchmark_filter='^BM_Runtime(Submit|Children|Pool)/' --benchmark_min_time=0.05s
./build-bench/libxpp/bench/scheduler_bench \
  --benchmark_filter='^BM_Runtime(JoinSet|Wave|MixedQueue)/' --benchmark_repetitions=24 \
  --benchmark_report_aggregates_only=true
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

A separate probe blocked the runtime's single dedicated worker and preallocated space for 16,384 join handles. An outside thread submitted `[i] { return i + 1; }` with a `uint64_t` capture. The probe counted `operator new` and scheduler `malloc` calls on the submitting thread, adding up both the requested sizes and the usable sizes reported by macOS `malloc_size()`. After counting stopped, the probe released the worker and checked every result.

| Submission | Calls/task | Requested bytes/task | Usable bytes/task |
| --- | ---: | ---: | ---: |
| Shared (`Runtime::spawn`) | 3 → 1 | 640 → 632 | 688 → 640 |
| Pinned (`executor.spawn`) | 2 → 1 | 568 → 560 | 608 → 640 |

The [combined allocation](internals.md#ready-tasks-and-loop-ownership) saved 48 usable bytes per queued shared task. For pinned tasks, the allocator rounded the single block up to a size class that cost 32 extra bytes per task. A delayed join or stale waker can retain the block after the callable is destroyed. Each pool worker limits its cache of released task blocks to 16 KiB in requested sizes.

## XPP, Go and Tokio at equal parallelism

On the [same Apple M4](#measurement-setup), the external probes ran XPP `294e16d9`, Go 1.27.3 and Tokio 1.54.1 with Rust 1.96.0. Each row sets XPP's pool size, Go's `GOMAXPROCS` and Tokio's worker count to the same value. macOS chose the cores. XPP used the [static Release configuration](#native-scheduling-and-task-storage).

Producers shared the worker pool with their children. Each producer waited for its oldest outstanding result before refilling a slot in the [FIFO window](#spawning-and-joining-children). The producers split 64 slots equally. Each child ran the same 64-bit xorshift loop without suspending. XPP spawned a synchronous callable and Tokio spawned an async block. Both returned individual join handles. Go started a goroutine per child. Go new allocated a buffered channel for each result. Go reuse allocated one per window slot.

Rates are **millions of tasks per second**, using the median time from submitting producers to collecting all results. This includes task creation, scheduling, computation and result delivery. The probes ran one at a time in rotating order, with three warmup batches and 24 measured batches per configuration. Each batch ran 32,768 tasks at 0 or 64 rounds and 131,072 tasks at 512 rounds. The probes verified every result after timing.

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

With four producers on four workers, XPP had the shortest batch time at 64 rounds in all 24 trials and all 40 repeats. Separate batches measured **submission to first execution**, starting before task creation (including any result channel allocation) and ending on entry to the child. Median batch P99 was 2.33 µs for XPP, 9.46 µs for Go new, 9.08 µs for Go reuse and 13.96 µs for Tokio.

The window limits submissions as results slow down, so each runtime sees a different arrival rate. Recording a timestamp and returning a delay with each result also adds work. In the first run the instrumented batches took 19.1% longer for XPP, 7.5% longer for Go new, 11.3% longer for Go reuse and 5.7% longer for Tokio, comparing median times for the same task count.

At 1,048,576 rounds per task with 128 tasks per batch and four producers, all runtimes reached about 700 tasks/s on one worker and 2,496–2,497 tasks/s on four. A control split the single-producer inputs into as many contiguous ranges as workers, with one task per range and 12 measured batches. XPP's speedup from one to four workers was 3.57× with both submission patterns.

The [5 ms timer test](#a-5-ms-timer-on-busy-workers) measured registration through resumption, with 30 samples per case. XPP pinned the waiter to an executor, Go waited in the main goroutine and Tokio spawned a pool task. With four workers each computing 67,108,864 rounds continuously, the waiting task resumed after a median of 102.37 ms in XPP, 21.81 ms in Go and 102.35 ms in Tokio. Yielding every 16,384 rounds brought those times to 5.01, 5.02 and 5.45 ms respectively. A repeat using a shared XPP task and a separate Go timer goroutine measured 102.36, 20.20 and 102.35 ms under continuous load.

### How result collection affects throughput

This comparison predates the [JoinSet optimization](#joinset-throughput). It kept the same runtime code, four workers, 64 total slots and 64 rounds per task. Each case ran four warmups and 24 timed batches of 131,072 tasks. Rates are in **millions of tasks per second**. The FIFO rows use the individual joins and reused Go channels above. The completion-order rows return an index with each value so the producer can store it in its original position.

| Producers | Collection method | XPP | Go | Tokio |
| ---: | --- | ---: | ---: | ---: |
| 1 | FIFO | 7.03 | 7.67 | 4.58 |
| 1 | One shared channel per producer | 4.00 | 3.72 | 3.64 |
| 1 | JoinSet in XPP and Tokio, shared channel in Go | 1.59 | 3.73 | 1.92 |
| 4 | FIFO | 24.02 | 12.30 | 8.46 |
| 4 | One shared channel per producer | 20.67 | 10.19 | 8.15 |
| 4 | JoinSet in XPP and Tokio, shared channel in Go | 2.93 | 10.16 | 7.12 |

Both completion-order methods refill one slot as soon as the producer receives a result. Go runs the same channel code in both rows, measured separately. With four producers, XPP led with shared channels and trailed with `JoinSet`. A repeat with 65,536 tasks per batch and windows of 16, 64 and 256 reproduced both rankings in all 24 trials per window.

Keeping four producers and 64 slots, XPP's `JoinSet` processed 4.24, 3.08 and 2.93 million tasks/s on one, two and four workers respectively. The one- and two-worker runs used 12 timed batches each. On four workers, `JoinSet` consumed 1,178 ns of process CPU time per task, compared with 193 ns for the shared channel.

In a separate 30-batch FIFO run with four producers, making each XPP child a C++20 coroutine that immediately returned the result reduced throughput from 24.03 to 18.17 million tasks/s. Using a reusable `WaitGroup` and result per slot in Go raised throughput from 12.20 to 12.38 million tasks/s.

### JoinSet throughput

The external probes compared `6d69434b` with the first round of JoinSet optimizations on the same M4, using the [Release settings](#native-scheduling-and-task-storage) and toolchains above. XPP and Tokio 1.54.1 each used one independent `JoinSet` per producer. Go 1.27.3 used one buffered channel per producer. Each producer collected the next completed index and value, stored the value and refilled the slot. The 64 slots were divided equally among the producers. Each child ran 64 xorshift rounds. XPP used a callable and Tokio used an async block without a suspension point.

The probes ran serially in rotating order, with four warmups and 24 measured batches of 131,072 tasks per configuration. The rates below are **millions of tasks per second**, computed from the median batch time. Timing included spawning producers through collecting their final results. Each probe checked every output after timing. A separate serial implementation verified the batch checksums.

| Workers | Producers | XPP `6d69434b` | XPP optimized | Tokio | Go channel | XPP / Tokio |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 1 | 4.39 | 7.65 | 5.09 | 4.86 | 1.50× |
| 2 | 1 | 2.46 | 4.16 | 3.00 | 5.46 | 1.39× |
| 4 | 1 | 1.60 | 3.76 | 1.92 | 3.79 | 1.96× |
| 1 | 4 | 4.42 | 7.54 | 5.01 | 4.82 | 1.50× |
| 2 | 4 | 3.39 | 14.46 | 4.94 | 6.09 | 2.93× |
| 4 | 4 | 2.93 | 25.32 | 6.78 | 10.07 | 3.73× |

With four producers, moving from one to four workers increased optimized throughput by 3.36×. With one producer, throughput fell as workers were added. On four workers with four producers the optimization reduced process CPU time from 1,174 to 158 ns per task. Tokio used 564 ns and Go used 397 ns. At 512 rounds per child in the same configuration, optimized XPP reached 4.77 million tasks/s and Tokio reached 3.71 million.

A separate run interleaved six successive XPP builds, with six warmups and 36 measured batches each. With four workers, four producers and 64 rounds, deferring cancellation-tree creation for independent jobs raised throughput from 2.81 to 15.60 million tasks/s. Publishing through the intrusive multi-producer queue brought it to 22.20 million. Embedding small entries, reusing the wait slot and changing how the consumer registers for notifications brought it to 25.35 million. Each step includes the preceding changes.

Two controls tested the effect of task shape and window size.

- With four workers, four producers and 64 rounds, C++20 coroutine children that returned immediately reached 16.97 million tasks/s in XPP, compared with 7.03 million for Tokio async blocks. When both children called `yield_now()` once before computing, XPP reached 15.17 million and Tokio reached 3.63 million.
- A fresh run on four workers used 65,536 tasks per batch, windows of 4, 16, 64 and 256, one or four producers, and 0, 64 or 512 rounds per task. XPP callables finished first in all 576 paired batches against Tokio async blocks. These tests measure closed-loop throughput. Network I/O, deadlines and cancellation have separate costs.

A separate allocation probe submitted 16,384 independent tasks with 16-byte results from an outside thread while the sole worker was occupied. It counted `GlobalAllocator` and promise heap requests during submission and creation of each successive `join_next()` wait. The count fell from five requests (984 bytes) to one (568 bytes) per task. The probe excluded runtime and set construction and the blocking wait itself. Large or over-aligned entries, overlapping waits and scoped tasks can allocate separately.

### Single-producer results

The next run compared that first implementation with [batched completion delivery](internals.md#ready-tasks-and-loop-ownership) and the revised join and wake paths. Both XPP builds ran in the same rotation as Go and Tokio, with the same M4, toolchains, 64 slots and 131,072 tasks per batch. The probes started fresh pools three times, with two warmups and eight timed batches per pool. The OS chose the cores. Each row uses 64 rounds per task. Completion order uses the JoinSet workload above. FIFO waits for the oldest outstanding result and reuses one Go channel per slot.

Throughput is in **millions of tasks per second**. The last two columns report XPP process CPU time in **nanoseconds per task**, summed across threads. Each cell uses the median batch time.

| Workers | Producers | Order | XPP before | XPP after | Go | Tokio | CPU before | CPU after |
| ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 1 | Completion | 7.33 | 7.74 | 4.64 | 4.89 | 136 | 129 |
| 2 | 1 | Completion | 4.04 | 6.44 | 5.29 | 2.80 | 494 | 310 |
| 4 | 1 | Completion | 3.74 | 5.87 | 3.76 | 1.93 | 1,064 | 674 |
| 4 | 4 | Completion | 25.54 | 27.26 | 10.09 | 6.98 | 156 | 146 |
| 1 | 1 | FIFO | 7.18 | 7.74 | 5.25 | 6.21 | 139 | 129 |
| 2 | 1 | FIFO | 7.06 | 7.47 | 7.45 | 5.83 | 283 | 267 |
| 4 | 1 | FIFO | 7.09 | 7.19 | 7.47 | 4.63 | 554 | 546 |
| 4 | 4 | FIFO | 24.32 | 25.68 | 12.20 | 8.38 | 164 | 156 |

With four workers and one producer, completion-order throughput rose 57% and CPU time per task fell 37%. A separate 40-batch run measured 3.80 million tasks/s before and 6.08 million after, with Go at 3.74 million and Tokio at 1.93 million. XPP led Go in all 40 pairs. FIFO reached 7.51 million for XPP and 7.76 million for Go. On two workers, the small FIFO lead over Go reversed in that repeat. A single producer still has to collect every result and refill every slot.

At 0, 64 and 512 rounds, the new build improved throughput and reduced CPU time per task in all 36 configurations across both orders. It led Go in 35 and Tokio in 36. Each comparison uses the median of 24 batches. Individual batches varied, especially on workloads with very short tasks.

With 64 rounds and windows of 4, 16 and 256, throughput increased in all 24 combinations of order, window, two or four workers and one or four producers. Each used 24 measured batches of 65,536 tasks. Another run used eight fresh pools per configuration and ten measured batches per pool. Each child ran as a C++20 coroutine and yielded once before computing. Throughput rose by 1.5–14.0% for FIFO and 16.3–64.7% for completion order.

For a mixed workload, one producer on four workers submitted a 65,536-round task every 17th submission, starting with the first, and 64-round tasks otherwise. Each of 12 measured pairs used 131,072 tasks. Separate runs measured throughput, time from submission to the start of computation, and lateness of a 1 ms timer on each worker. Values below are medians of per-batch P99s in microseconds.

| Order | Short task before | Short task after | Long task before | Long task after | Timer before | Timer after |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Completion | 185.69 | 186.79 | 108.56 | 106.73 | 100.19 | 99.98 |
| FIFO | 105.33 | 105.44 | 5.46 | 5.50 | 99.63 | 99.67 |

A second run measured queueing alone for 40 pairs. With completion order, short-task P99 moved from 185.25 to 185.67 µs and long-task P99 from 108.56 to 106.79 µs. Long tasks started sooner in 36 pairs at P99. FIFO short-task P99 moved from 105.42 to 105.40 µs and long-task P99 from 5.50 to 5.63 µs. The median changes were small compared with the variation between pairs for both FIFO classes and for short tasks in completion order.

### Batch completion and mixed workloads

Both XPP builds started at `6d69434b`. The baseline included the [single-producer changes](#single-producer-results) above. The new build revised worker wakeups and stealing, shortened producer turns under mixed load and added [small-block reuse](internals.md#ready-tasks-and-loop-ownership). The probes used the same [M4 and toolchains](#measurement-setup) and [Release settings](#native-scheduling-and-task-storage). They rotated execution order and checked results after timing. Each runtime had four workers unless noted. macOS chose the cores.

Each producer filled its share of 64 slots, joined all its children in forward or reverse submission order and then started its next wave. Each child ran 64 xorshift rounds. Each batch timed 65,536 tasks from producer submission through the last result. Four fresh pools each ran two warmups and eight measured batches. Throughput uses the median batch duration, in **millions of tasks per second**. The last two columns show XPP process CPU time in **nanoseconds per task**.

| Producers | Order | XPP before | XPP after | Go | Tokio | CPU before | CPU after |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | Forward | 3.92 | 6.82 | 6.44 | 4.53 | 645 | 532 |
| 1 | Reverse | 3.78 | 6.89 | 6.66 | 4.73 | 635 | 506 |
| 4 | Forward | 27.58 | 33.78 | 10.12 | 7.87 | 143 | 118 |
| 4 | Reverse | 27.92 | 34.35 | 14.97 | 8.23 | 141 | 116 |

With one producer, XPP beat the baseline in all 32 pairs for each order. It beat Go in 32 forward and 30 reverse pairs. Go reused one buffered channel per slot and spent 409 and 383 CPU ns per task respectively. Tokio spent 375 and 365 ns. A separate XPP comparison doubled the batch to 131,072 tasks and used eight fresh pools per build. The new build finished first in all 64 pairs for each order.

The mixed workload used one producer with a rolling window of 64, replacing one child per result. Starting with the first task, every 17th task ran 65,536 rounds. The others ran 64. Two fresh pools each ran two warmups and eight measured batches of 131,072 tasks. One run measured the time from submission to the start of each child's computation. A separate throughput run omitted per-task timestamps. The table reports medians of batch percentiles in **microseconds** and throughput in **tasks per second**.

| Order | Short P50 | Short P95 | Short P99 | Long P99 | Throughput |
| --- | ---: | ---: | ---: | ---: | ---: |
| FIFO before | 101.83 | 102.52 | 106.13 | 6.27 | 658,007 |
| FIFO after | 0.17 | 0.29 | 7.69 | 0.38 | 657,364 |
| Completion before | 75.85 | 108.58 | 184.35 | 107.25 | 648,399 |
| Completion after | 0.21 | 0.29 | 8.52 | 0.44 | 654,480 |

[Shorter producer turns](internals.md#wait-steps-and-fairness) let workers start queued children sooner. Short-task P99 fell 92.8% in FIFO order and 95.4% in completion order. FIFO throughput fell 0.10% and CPU time per task rose from 6,076 to 6,082 ns. Completion-order throughput rose 0.94% and CPU time fell from 6,166 to 6,109 ns. With shorter batches of 32,768 tasks, FIFO short-task P99 fell from 105.58 to 40.40 µs and completion-order P99 fell from 181.38 to 30.02 µs.

The spacing of long tasks affects the tail. In four separate pairs per spacing with [`BM_RuntimeMixedQueue`](#run-the-repository-benchmark), FIFO short-task P99 rose from 105.54 to 120.73 µs with one long task every 16 submissions. It fell from 105.69 to 26.31 µs every 17 and from 105.58 to 60.73 µs every 18. At spacing 16 the new build ranged from 63.21 to 142.46 µs and beat the baseline in one pair.

With uniform tasks and a rolling window of 64, throughput rose and CPU time per task fell in 35 of 36 combinations of worker count (1, 2 or 4), producer count (1 or 4), rounds (0, 64 or 512) and order (FIFO or completion). Each used 16 batches of 65,536 tasks. With one producer and four workers at 64 rounds, FIFO reached 7.70 million tasks/s against 7.40 for Go and 4.52 for Tokio. JoinSet throughput fell 0.11%. At 131,072 tasks per batch the JoinSet drop was 7.2% over 16 pairs, 0.54% over 64 pairs and 0.59% over 128 pairs.

Across windows of 4, 16 and 256, throughput rose in 22 of 24 configurations. Both drops occurred with two workers, one producer and 256 slots. FIFO fell 3.3% and JoinSet fell 0.6%. In a separate 128-pair FIFO run, throughput rose 4.6%.

For uniform short tasks, queueing P99 fell in 21 of 24 configurations and held steady in three. A separate 64-pair run with four workers, four producers and 256 slots showed sensitivity to batch size. At 32,768 tasks, JoinSet P99 rose from 8.04 to 8.33 µs. At 131,072 tasks it fell from 7.42 to 7.25 µs. FIFO P99 dropped by about 2% at both sizes.
