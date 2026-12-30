/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_BENCH_SQL_BENCH_H
#define XPP_BENCH_SQL_BENCH_H

#include <algorithm>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <xpp/c_string.h>
#include <xpp/cli/value.h>
#include <xpp/net/addr.h>
#include <xpp/option.h>
#include <xpp/result.h>
#include <xpp/span.h>
#include <xpp/string.h>
#include <xpp/vec.h>

#include <x/base/time.h>

namespace sql_bench {

struct Options {
  uint32_t workers  = 1;
  uint32_t requests = 2048;
  uint32_t warmup   = 128;
  uint32_t rows     = 1;
  uint32_t prefetch = 1;

  const char *query() const {
    if (rows == 1) return "SELECT CAST($1 AS BIGINT) + 1 AS n";
    return "SELECT CAST($1 AS BIGINT) + n AS value FROM generate_series(1, 64) AS g(n) ORDER BY n";
  }

  uint64_t worker_checksum() const {
    const uint64_t count = requests;
    return count * rows * (count + rows) / 2;
  }

  bool parse(int argc, char **argv) {
    for (int i = 1; i < argc; i += 2) {
      uint32_t value;
      if (i + 1 == argc || !xpp::cli::Value<uint32_t>::read(argv[i + 1], value) || !value)
        return false;
      if (std::strcmp(argv[i], "--workers") == 0)
        workers = value;
      else if (std::strcmp(argv[i], "--requests") == 0)
        requests = value;
      else if (std::strcmp(argv[i], "--warmup") == 0)
        warmup = value;
      else if (std::strcmp(argv[i], "--rows") == 0)
        rows = value;
      else if (std::strcmp(argv[i], "--prefetch") == 0)
        prefetch = value;
      else
        return false;
    }
    // All clients report the same checksum in the signed 64-bit range.
    const uint64_t count = requests;
    return (rows == 1 || rows == 64) && prefetch <= rows && count <= SIZE_MAX / 100 / workers &&
           count <= UINT64_MAX / workers / rows / (count + rows);
  }
};

inline xpp::Option<xpp::CString> benchmark_url() {
  const char *raw = std::getenv("XPP_SQL_BENCH_URL");
  if (!raw) return xpp::none;
  auto url = xpp::String::from_utf8(raw);
  if (!url || (!url->starts_with("postgres://") && !url->starts_with("postgresql://")))
    return xpp::none;

  const char *host = std::strstr(raw, "://") + 3;
  const char *end  = host + std::strcspn(host, "/?");
  const char *at   = std::find(host, end, '@');
  if (at != end) host = at + 1;
  const char *port = std::find(host, end, ':');
  if (host != end && *host == '[') {
    const char *closing = std::find(host, end, ']');
    if (closing == end) return xpp::none;
    auto ip = xpp::net::Ipv6Addr::parse(xpp::Span<const char>(host + 1, closing - host - 1));
    if (!ip || !ip->is_loopback()) return xpp::none;
    port = closing + 1;
  } else {
    auto       ip        = xpp::net::Ipv4Addr::parse(xpp::Span<const char>(host, port - host));
    const bool localhost = port - host == 9 && !std::strncmp(host, "localhost", 9);
    if (!localhost && (!ip || !ip->is_loopback())) return xpp::none;
  }
  if (port != end) {
    if (*port != ':' || port + 1 == end) return xpp::none;
    if (port + 1 + std::strspn(port + 1, "0123456789") != end) return xpp::none;
  }

  // Reject endpoint overrides, including encoded option names. Clear libpq's
  // hostaddr default so the authority determines the loopback address.
  const char *query = std::strchr(end, '?');
  for (const char *p = query; p; p = std::strchr(p + 1, '&')) {
    const char  *key = p + 1;
    const size_t len = std::strcspn(key, "=%&");
    if (key[len] != '=' || !std::strncmp(key, "host=", 5) || !std::strncmp(key, "hostaddr=", 9) ||
        !std::strncmp(key, "service=", 8))
      return xpp::none;
  }
  url->push_str(query ? "&sslmode=disable&hostaddr=" : "?sslmode=disable&hostaddr=");
  return xpp::CString::from_string(*url).ok();
}

struct WorkerStats {
  WorkerStats(xpp::Span<uint64_t> samples, const Options &options)
      : samples(samples), options(options) {}

  xpp::Span<uint64_t> samples;
  const Options      &options;
  uint64_t            ready_ns    = 0;
  uint64_t            finished_ns = 0;
  uint64_t            checksum    = 0;

  bool record(size_t index, int64_t value, bool timed, uint64_t before) {
    const int64_t rows = options.rows;
    if (value != rows * (2 * static_cast<int64_t>(index) + rows + 1) / 2) return false;
    if (timed) {
      finished_ns    = xMonoNs();
      samples[index] = finished_ns - before;
      checksum += static_cast<uint64_t>(value);
    }
    return true;
  }
};

struct Benchmark {
  Options            options;
  xpp::Vec<uint64_t> samples;
  uint64_t           start_ns  = 0;
  uint64_t           finish_ns = 0;
  uint64_t           checksum  = 0;

  WorkerStats worker_stats(size_t slot) {
    return WorkerStats(samples.as_span().subspan(slot * options.requests, options.requests),
                       options);
  }

  // Each worker stamps readiness just before its barrier wait. Aggregate after joining
  // so neither connection setup nor teardown contributes to the measured interval.
  void add(const WorkerStats &worker) {
    start_ns  = std::max(start_ns, worker.ready_ns);
    finish_ns = std::max(finish_ns, worker.finished_ns);
    checksum += worker.checksum;
  }

  double percentile_us(uint64_t p) const {
    const size_t rank = (p * samples.len() + 99) / 100;
    return static_cast<double>(samples[rank - 1]) / 1000.0;
  }

  void report(const char *runtime) {
    std::sort(samples.begin(), samples.end());
    std::printf(
      "{\"runtime\":\"%s\",\"workers\":%" PRIu32 ",\"requests\":%zu,\"warmup\":%" PRIu64
      ",\"rows_per_query\":%" PRIu32 ",\"prefetch_rows\":%" PRIu32 ",\"checksum\":%" PRIu64
      ",\"elapsed_ns\":%" PRIu64 ",\"p50_us\":%.3f,\"p95_us\":%.3f,\"p99_us\":%.3f}\n",
      runtime, options.workers, samples.len(),
      static_cast<uint64_t>(options.workers) * options.warmup, options.rows, options.prefetch,
      checksum, finish_ns - start_ns, percentile_us(50), percentile_us(95), percentile_us(99));
  }
};

using RunResult = xpp::Result<void, const char *>;

inline int fail(const char *message) {
  std::fprintf(stderr, "%s\n", message);
  return 1;
}

inline int run(int argc, char **argv, const char *runtime,
               RunResult (*client)(const char *, Benchmark &)) {
  Benchmark bench;
  auto     &options = bench.options;
  if (!options.parse(argc, argv)) {
    std::fprintf(stderr, "usage: %s --workers N --requests N --warmup N --rows 1|64 --prefetch N\n",
                 argv[0]);
    return 2;
  }
  auto url = benchmark_url();
  if (!url) return fail("set XPP_SQL_BENCH_URL to a loopback PostgreSQL URL");

  const size_t total = static_cast<size_t>(options.workers) * options.requests;
  if (!bench.samples.try_resize(total, 0)) return fail("sample allocation failed");
  auto result = client(url.unwrap().c_str(), bench);
  if (!result) return fail(result.unwrap_err());
  if (bench.finish_ns <= bench.start_ns ||
      bench.checksum != options.workers * options.worker_checksum())
    return fail("invalid timing or checksum");
  bench.report(runtime);
  return 0;
}

} // namespace sql_bench

#endif // XPP_BENCH_SQL_BENCH_H
