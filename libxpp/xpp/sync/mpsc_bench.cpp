/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * mpsc_bench.cpp — Microbenchmarks for xpp::sync::mpsc.
 */

#include <benchmark/benchmark.h>
#include <xpp/event.h>
#include <xpp/promise.h>
#include <xpp/string.h>
#include <xpp/sync/mpsc.h>

// ── bounded: try_send + try_recv (channel reuse) ───────────────────

static void BM_Mpsc_BoundedTry(benchmark::State &state) {
  auto channel = xpp::sync::mpsc::channel<int>(16);
  benchmark::DoNotOptimize(channel.second);

  for (auto _ : state) {
    channel.first.try_send(42);
    auto r = channel.second.try_recv();
    benchmark::DoNotOptimize(r);
  }
}
BENCHMARK(BM_Mpsc_BoundedTry);

// ── bounded: try_send + try_recv (per-iteration create + op) ───────

static void BM_Mpsc_BoundedTry_Create(benchmark::State &state) {
  for (auto _ : state) {
    auto channel = xpp::sync::mpsc::channel<int>(16);
    benchmark::DoNotOptimize(channel.second);
    channel.first.try_send(42);
    auto r = channel.second.try_recv();
    benchmark::DoNotOptimize(r);
  }
}
BENCHMARK(BM_Mpsc_BoundedTry_Create);

// ── bounded: async send + recv (pre-sent, no wakeup) ───────────────

static void BM_Mpsc_BoundedAsyncRoundTrip(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  for (auto _ : state) {
    auto channel = xpp::sync::mpsc::channel<int>(4);
    channel.first.try_send(42);
    int val = channel.second.recv().await().unwrap();
    benchmark::DoNotOptimize(val);
  }
}
BENCHMARK(BM_Mpsc_BoundedAsyncRoundTrip);

// ── unbounded: send + recv (per-iteration create + op) ─────────────

static void BM_Mpsc_UnboundedRoundTrip(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  for (auto _ : state) {
    auto channel = xpp::sync::mpsc::channel<int>();
    channel.first.send(42);
    int val = channel.second.recv().await().unwrap();
    benchmark::DoNotOptimize(val);
  }
}
BENCHMARK(BM_Mpsc_UnboundedRoundTrip);

// ── unbounded: string round-trip ───────────────────────────────────

static void BM_Mpsc_UnboundedString(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  for (auto _ : state) {
    auto channel = xpp::sync::mpsc::channel<xpp::String>();
    channel.first.send(xpp::String::from_utf8("hello world!").unwrap());
    auto val = channel.second.recv().await();
    benchmark::DoNotOptimize(val);
  }
}
BENCHMARK(BM_Mpsc_UnboundedString);

// ── Main (provided by benchmark::benchmark_main) ────────────────────
