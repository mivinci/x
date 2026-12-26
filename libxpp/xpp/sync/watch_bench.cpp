/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * watch_bench.cpp — Microbenchmarks for xpp::sync::watch.
 */

#include <benchmark/benchmark.h>
#include <xpp/event.h>
#include <xpp/promise.h>
#include <xpp/string.h>
#include <xpp/sync/watch.h>

// ── send (sync) throughput ─────────────────────────────────────────

static void BM_Watch_Send(benchmark::State &state) {
  auto channel = xpp::sync::watch::channel(int{0});

  for (auto _ : state) {
    channel.first.send(42);
  }
  benchmark::DoNotOptimize(channel.second);
}
BENCHMARK(BM_Watch_Send);

// ── send + changed() round-trip ────────────────────────────────────

static void BM_Watch_RoundTrip(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  for (auto _ : state) {
    auto channel = xpp::sync::watch::channel(int{0});
    channel.first.send(42);
    auto r = channel.second.changed().await();
    benchmark::DoNotOptimize(r);
  }
}
BENCHMARK(BM_Watch_RoundTrip);

// ── has_changed() (no version change, sync fast path) ──────────────

static void BM_Watch_HasChanged(benchmark::State &state) {
  auto channel = xpp::sync::watch::channel(int{0});
  channel.first.send(42);
  channel.second.borrow_and_update(); // sync seen version

  for (auto _ : state) {
    auto r = channel.second.has_changed();
    benchmark::DoNotOptimize(r);
  }
}
BENCHMARK(BM_Watch_HasChanged);

// ── borrow (peek without version tracking) ─────────────────────────

static void BM_Watch_Borrow(benchmark::State &state) {
  auto channel = xpp::sync::watch::channel(int{42});

  for (auto _ : state) {
    auto ref = channel.second.borrow();
    benchmark::DoNotOptimize(ref);
  }
  benchmark::DoNotOptimize(channel.first);
}
BENCHMARK(BM_Watch_Borrow);

// ── string round-trip ──────────────────────────────────────────────

static void BM_Watch_String(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  for (auto _ : state) {
    auto channel = xpp::sync::watch::channel(xpp::String::from_utf8("hello").unwrap());
    channel.first.send(xpp::String::from_utf8("world!").unwrap());
    auto r = channel.second.changed().await();
    benchmark::DoNotOptimize(r);
  }
}
BENCHMARK(BM_Watch_String);

// ── Main (provided by benchmark::benchmark_main) ────────────────────
