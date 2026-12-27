/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * oneshot_bench.cpp — Microbenchmarks for xpp::sync::oneshot.
 */

#include <utility>

#include <benchmark/benchmark.h>
#include <xpp/event.h>
#include <xpp/promise.h>
#include <xpp/string.h>
#include <xpp/sync/oneshot.h>

// ── create + send (Sender throughput) ────────────────────────────────

static void BM_Oneshot_CreateSend(benchmark::State &state) {
  for (auto _ : state) {
    auto channel = xpp::sync::oneshot::channel<int>();
    benchmark::DoNotOptimize(channel.second);
    channel.first.send(42);
  }
}
BENCHMARK(BM_Oneshot_CreateSend);

// ── full send+recv round-trip ────────────────────────────────────────

static void BM_Oneshot_RoundTrip(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  for (auto _ : state) {
    auto channel = xpp::sync::oneshot::channel<int>();
    channel.first.send(state.iterations());
    int val = std::move(channel.second).recv().await();
    benchmark::DoNotOptimize(val);
  }
}
BENCHMARK(BM_Oneshot_RoundTrip);

// ── pre-resolved recv (value already sent, recv resolves immediately) ─

static void BM_Oneshot_PreResolvedRecv(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  for (auto _ : state) {
    auto channel = xpp::sync::oneshot::channel<int>();
    channel.first.send(42);
    int val = std::move(channel.second).recv().await();
    benchmark::DoNotOptimize(val);
  }
}
BENCHMARK(BM_Oneshot_PreResolvedRecv);

// ── string round-trip ────────────────────────────────────────────────

static void BM_Oneshot_String(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  for (auto _ : state) {
    auto channel = xpp::sync::oneshot::channel<xpp::String>();
    channel.first.send(xpp::String::from_utf8("hello world!").unwrap());
    auto val = std::move(channel.second).recv().await();
    benchmark::DoNotOptimize(val);
  }
}
BENCHMARK(BM_Oneshot_String);

// ── Main (provided by benchmark::benchmark_main) ────────────────────
