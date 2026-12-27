/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * broadcast_bench.cpp — Microbenchmarks for xpp::sync::broadcast.
 */

#include <benchmark/benchmark.h>
#include <xpp/event.h>
#include <xpp/promise.h>
#include <xpp/string.h>
#include <xpp/sync/broadcast.h>

// ── try_send + try_recv (channel reuse) ────────────────────────────

static void BM_Broadcast_TrySendRecv(benchmark::State &state) {
  auto channel = xpp::sync::broadcast::channel<int>(16);
  benchmark::DoNotOptimize(channel.second);

  for (auto _ : state) {
    channel.first.try_send(42);
    auto r = channel.second.try_recv();
    benchmark::DoNotOptimize(r);
  }
}
BENCHMARK(BM_Broadcast_TrySendRecv);

// ── try_send + try_recv (per-iteration create + op) ────────────────

static void BM_Broadcast_TrySendRecv_Create(benchmark::State &state) {
  for (auto _ : state) {
    auto channel = xpp::sync::broadcast::channel<int>(16);
    benchmark::DoNotOptimize(channel.second);
    channel.first.try_send(42);
    auto r = channel.second.try_recv();
    benchmark::DoNotOptimize(r);
  }
}
BENCHMARK(BM_Broadcast_TrySendRecv_Create);

// ── async send + recv round-trip ───────────────────────────────────

static void BM_Broadcast_RoundTrip(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  for (auto _ : state) {
    auto channel = xpp::sync::broadcast::channel<int>(4);
    channel.first.try_send(state.iterations());
    auto r = channel.second.recv().await();
    benchmark::DoNotOptimize(r);
  }
}
BENCHMARK(BM_Broadcast_RoundTrip);

// ── subscribe + try_recv (channel reuse, subscribe per-iter) ──────

static void BM_Broadcast_SubscribeRecv(benchmark::State &state) {
  auto channel = xpp::sync::broadcast::channel<int>(8);
  channel.first.try_send(1);

  for (auto _ : state) {
    auto rx = channel.first.subscribe();
    auto r = rx.try_recv();
    benchmark::DoNotOptimize(r);
  }
}
BENCHMARK(BM_Broadcast_SubscribeRecv);

// ── string round-trip ──────────────────────────────────────────────

static void BM_Broadcast_String(benchmark::State &state) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  for (auto _ : state) {
    auto channel = xpp::sync::broadcast::channel<xpp::String>(4);
    channel.first.try_send(xpp::String::from_utf8("hello world!").unwrap());
    auto r = channel.second.recv().await();
    benchmark::DoNotOptimize(r);
  }
}
BENCHMARK(BM_Broadcast_String);

// ── Main (provided by benchmark::benchmark_main) ────────────────────
