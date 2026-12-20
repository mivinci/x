/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * event_bench.cpp - Micro-benchmarks for xbase event loop
 *
 * Measures event loop overhead across several dimensions:
 *   - Create/Destroy lifecycle
 *   - Same-thread wake and poll round-trip
 *   - I/O source add/del cycle
 *   - Timer scheduling (single + batch)
 *   - Offload round-trip (submit work → done callback on loop thread)
 *
 * When X_HAS_LIBUV is defined, libuv baselines are included for
 * wake latency, timer, and offload benchmarks.
 */

#include <unistd.h>

#include <atomic>
#include <vector>

#include <benchmark/benchmark.h>

#include <x/base/event.h>

#ifdef X_HAS_LIBUV
#include <uv.h>
#endif

/* ═══════════════════════════════════════════════════════════════════
 *  moo event loop benchmarks
 * ═══════════════════════════════════════════════════════════════════ */

// BM_EventLoop_CreateDestroy: Measure event loop creation/destruction overhead
static void BM_EventLoop_CreateDestroy(benchmark::State &state) {
  for (auto _ : state) {
    xEventLoop loop = xEventLoopCreate();
    benchmark::DoNotOptimize(loop);
    xEventLoopDestroy(loop);
  }
}
BENCHMARK(BM_EventLoop_CreateDestroy);

// Consume one backend wake per iteration, even with no active handles.
static void BM_EventLoop_WakeLatency(benchmark::State &state) {
  xEventLoop loop = xEventLoopCreate();
  xEventLoopEnter(loop);

  for (auto _ : state) {
    xEventLoopWake(loop);
    xEventLoopRun(loop, X_RUN_WAIT);
  }

  xEventLoopLeave();
  xEventLoopDestroy(loop);
}
BENCHMARK(BM_EventLoop_WakeLatency);

// BM_EventLoop_PipeAddDel: Measure add/del cycle with a real fd (pipe)
static void BM_EventLoop_PipeAddDel(benchmark::State &state) {
  xEventLoop loop = xEventLoopCreate();
  int        fds[2];
  if (pipe(fds) != 0) {
    state.SkipWithError("pipe failed");
    xEventLoopDestroy(loop);
    return;
  }
  xEventLoopEnter(loop);

  auto noop    = [](int, xEventMask, void *) {};
  int  pending = 0;

  for (auto _ : state) {
    xEventSource src = xEventAdd(fds[0], xEvent_Read, noop, nullptr);
    if (!src) {
      state.SkipWithError("xEventAdd failed");
      break;
    }
    // Let the loop sweep deleted sources while it has a live handle.
    if (++pending == 512) {
      xEventLoopRun(loop, X_RUN_NOWAIT);
      pending = 0;
    }
    xEventDel(src);
  }

  close(fds[0]);
  close(fds[1]);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}
BENCHMARK(BM_EventLoop_PipeAddDel);

/* ═══════════════════════════════════════════════════════════════════
 *  BM_EventLoop_TimerSingle: Single 0ms timer round-trip.
 *
 *  Register a timer with delay=0, then xEventLoopRun to fire it.
 *  Measures heap push + pop + dispatch overhead per timer.
 * ═══════════════════════════════════════════════════════════════════ */
static void BM_EventLoop_TimerSingle(benchmark::State &state) {
  xEventLoop loop = xEventLoopCreate();
  xEventLoopEnter(loop);

  for (auto _ : state) {
    bool fired = false;
    if (!xTimerStart([](void *arg) { *static_cast<bool *>(arg) = true; }, &fired, nullptr, 0, 0)) {
      state.SkipWithError("xTimerStart failed");
      break;
    }
    xEventLoopRun(loop, X_RUN_NOWAIT);
    if (!fired) {
      state.SkipWithError("zero-delay timer did not fire");
      break;
    }
  }

  xEventLoopLeave();
  xEventLoopDestroy(loop);
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_EventLoop_TimerSingle);

/* ═══════════════════════════════════════════════════════════════════
 *  BM_EventLoop_TimerBatch: Register N timers (delay=0), fire all in
 *  one xEventLoopRun call.
 *
 *  Measures timer heap throughput under bulk insertion + extraction.
 * ═══════════════════════════════════════════════════════════════════ */
static void BM_EventLoop_TimerBatch(benchmark::State &state) {
  const int64_t batch = state.range(0);
  xEventLoop    loop  = xEventLoopCreate();
  xEventLoopEnter(loop);

  auto noop_timer = [](void *) {};

  for (auto _ : state) {
    for (int64_t i = 0; i < batch; i++) {
      if (!xTimerStart(noop_timer, nullptr, nullptr, 0, 0)) {
        state.SkipWithError("xTimerStart failed");
        break;
      }
    }
    xEventLoopRun(loop, X_RUN_NOWAIT);
  }

  xEventLoopLeave();
  xEventLoopDestroy(loop);
  state.SetItemsProcessed(state.iterations() * batch);
}
BENCHMARK(BM_EventLoop_TimerBatch)->Arg(10)->Arg(100)->Arg(1000);

/* ═══════════════════════════════════════════════════════════════════
 *  BM_EventLoop_OffloadSingle: Single submit + done_fn round-trip.
 *
 *  Submit a noop work function, wait for done_fn to fire on the loop
 *  thread.  Measures the full offload path: task submit → worker
 *  dispatch → MPSC push → wake → drain → done callback.
 * ═══════════════════════════════════════════════════════════════════ */
static void BM_EventLoop_OffloadSingle(benchmark::State &state) {
  xTaskGroupConf conf = {.nthreads = 4, .queue_cap = 0};
  xTaskGroup     g    = xTaskGroupCreate(&conf);
  xEventLoop     loop = xEventLoopCreateWithGroup(g);
  xEventLoopEnter(loop);

  for (auto _ : state) {
    bool done = false;
    auto work = xWorkSubmit(
      g, [](void *) -> void * { return nullptr; },
      [](void *arg, void *) { *static_cast<bool *>(arg) = true; }, nullptr, &done);
    if (!work) {
      state.SkipWithError("xWorkSubmit failed");
      break;
    }
    while (!done)
      xEventLoopRun(loop, X_RUN_WAIT);
  }

  xEventLoopLeave();
  xEventLoopDestroy(loop);
  xTaskGroupDestroy(g);
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_EventLoop_OffloadSingle);

/* ═══════════════════════════════════════════════════════════════════
 *  BM_EventLoop_OffloadBatch: Submit N work items, wait for all
 *  done_fn callbacks.
 *
 *  Measures offload throughput with batched submissions.
 * ═══════════════════════════════════════════════════════════════════ */
static void BM_EventLoop_OffloadBatch(benchmark::State &state) {
  const int64_t  batch = state.range(0);
  xTaskGroupConf conf  = {.nthreads = 4, .queue_cap = 0};
  xTaskGroup     g     = xTaskGroupCreate(&conf);
  xEventLoop     loop  = xEventLoopCreateWithGroup(g);
  xEventLoopEnter(loop);

  for (auto _ : state) {
    int64_t remaining = 0;
    for (int64_t i = 0; i < batch; i++) {
      auto work = xWorkSubmit(
        g, [](void *) -> void * { return nullptr; },
        [](void *arg, void *) { --*static_cast<int64_t *>(arg); }, nullptr, &remaining);
      if (!work) {
        state.SkipWithError("xWorkSubmit failed");
        break;
      }
      ++remaining;
    }
    // Drain every submitted item before its callback argument leaves scope.
    while (remaining)
      xEventLoopRun(loop, X_RUN_WAIT);
  }

  xEventLoopLeave();
  xEventLoopDestroy(loop);
  xTaskGroupDestroy(g);
  state.SetItemsProcessed(state.iterations() * batch);
}
BENCHMARK(BM_EventLoop_OffloadBatch)->Arg(10)->Arg(100)->Arg(1000);

/* ═══════════════════════════════════════════════════════════════════
 *  libuv baseline benchmarks (compiled only when X_HAS_LIBUV is set)
 * ═══════════════════════════════════════════════════════════════════ */
#ifdef X_HAS_LIBUV

/* ── BM_Libuv_WakeLatency ──
 *
 *  uv_async_send + uv_run(UV_RUN_ONCE).
 *  Comparable to BM_EventLoop_WakeLatency.
 */
static void BM_Libuv_WakeLatency(benchmark::State &state) {
  uv_loop_t loop;
  uv_loop_init(&loop);

  uv_async_t async;
  uv_async_init(&loop, &async, [](uv_async_t *) {});

  for (auto _ : state) {
    uv_async_send(&async);
    uv_run(&loop, UV_RUN_ONCE);
  }

  uv_close(reinterpret_cast<uv_handle_t *>(&async), nullptr);
  uv_run(&loop, UV_RUN_DEFAULT); /* drain close callback */
  uv_loop_close(&loop);
}
BENCHMARK(BM_Libuv_WakeLatency);

/* ── BM_Libuv_TimerSingle ──
 *
 *  Single 0ms timer via uv_timer_start + uv_run.
 *  Comparable to BM_EventLoop_TimerSingle.
 */
static void BM_Libuv_TimerSingle(benchmark::State &state) {
  uv_loop_t loop;
  uv_loop_init(&loop);

  uv_timer_t timer;
  uv_timer_init(&loop, &timer);

  for (auto _ : state) {
    uv_timer_start(&timer, [](uv_timer_t *) {}, 0, 0);
    uv_run(&loop, UV_RUN_ONCE);
  }

  uv_close(reinterpret_cast<uv_handle_t *>(&timer), nullptr);
  uv_run(&loop, UV_RUN_DEFAULT);
  uv_loop_close(&loop);
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_Libuv_TimerSingle);

/* ── BM_Libuv_TimerBatch ──
 *
 *  Register N timers (timeout=0), run loop until all fire.
 *  Comparable to BM_EventLoop_TimerBatch.
 *
 *  Note: libuv timers are heap-allocated handles that must be closed,
 *  so we pre-allocate a vector and reuse across iterations.
 */
static void BM_Libuv_TimerBatch(benchmark::State &state) {
  const int64_t batch = state.range(0);

  uv_loop_t loop;
  uv_loop_init(&loop);

  std::vector<uv_timer_t> timers(batch);
  for (int64_t i = 0; i < batch; i++) {
    uv_timer_init(&loop, &timers[i]);
  }

  for (auto _ : state) {
    std::atomic<int64_t> remaining{batch};

    for (int64_t i = 0; i < batch; i++) {
      timers[i].data = &remaining;
      uv_timer_start(
        &timers[i],
        [](uv_timer_t *t) {
          auto *rem = static_cast<std::atomic<int64_t> *>(t->data);
          rem->fetch_sub(1, std::memory_order_release);
        },
        0, 0);
    }

    while (remaining.load(std::memory_order_acquire) > 0) {
      uv_run(&loop, UV_RUN_ONCE);
    }
  }

  /* Close all timer handles */
  for (int64_t i = 0; i < batch; i++) {
    uv_close(reinterpret_cast<uv_handle_t *>(&timers[i]), nullptr);
  }
  uv_run(&loop, UV_RUN_DEFAULT);
  uv_loop_close(&loop);
  state.SetItemsProcessed(state.iterations() * batch);
}
BENCHMARK(BM_Libuv_TimerBatch)->Arg(10)->Arg(100)->Arg(1000);

/* ── BM_Libuv_OffloadSingle ──
 *
 *  Single uv_queue_work + wait for after_work_cb.
 *  Comparable to BM_EventLoop_OffloadSingle.
 */
static void BM_Libuv_OffloadSingle(benchmark::State &state) {
  uv_loop_t loop;
  uv_loop_init(&loop);

  for (auto _ : state) {
    uv_work_t         req;
    std::atomic<bool> done{false};

    req.data = &done;
    uv_queue_work(
      &loop, &req, [](uv_work_t *) {},
      [](uv_work_t *r, int) {
        auto *d = static_cast<std::atomic<bool> *>(r->data);
        d->store(true, std::memory_order_release);
      });

    while (!done.load(std::memory_order_acquire)) {
      uv_run(&loop, UV_RUN_ONCE);
    }
  }

  uv_loop_close(&loop);
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_Libuv_OffloadSingle);

/* ── BM_Libuv_OffloadBatch ──
 *
 *  Submit N work items via uv_queue_work, run loop until all complete.
 *  Comparable to BM_EventLoop_OffloadBatch.
 */
static void BM_Libuv_OffloadBatch(benchmark::State &state) {
  const int64_t batch = state.range(0);

  uv_loop_t loop;
  uv_loop_init(&loop);

  std::vector<uv_work_t> reqs(batch);

  for (auto _ : state) {
    std::atomic<int64_t> remaining{batch};

    for (int64_t i = 0; i < batch; i++) {
      reqs[i].data = &remaining;
      uv_queue_work(
        &loop, &reqs[i], [](uv_work_t *) {},
        [](uv_work_t *r, int) {
          auto *rem = static_cast<std::atomic<int64_t> *>(r->data);
          rem->fetch_sub(1, std::memory_order_release);
        });
    }

    while (remaining.load(std::memory_order_acquire) > 0) {
      uv_run(&loop, UV_RUN_ONCE);
    }
  }

  uv_loop_close(&loop);
  state.SetItemsProcessed(state.iterations() * batch);
}
BENCHMARK(BM_Libuv_OffloadBatch)->Arg(10)->Arg(100)->Arg(1000);

#endif /* X_HAS_LIBUV */
