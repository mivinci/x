/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_tracing [--log FILE] [--trace FILE] [--sample RATE]

#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#ifndef _WIN32
#include <sys/stat.h>

#include <cerrno>
#endif

#include <xpp/c_string.h>
#include <xpp/cli.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/tracing.h>

namespace {

struct Args : xpp::cli::Parser<Args> {
  xpp::Option<xpp::CString> log;
  xpp::Option<xpp::CString> trace;
  xpp::Option<xpp::CString> sample;

  static void cli(Command &cmd) {
    cmd.arg("log", &Args::log).help("Append JSON log records to FILE (default: console only)");
    cmd.arg("trace", &Args::trace)
      .help("Truncate FILE for a Perfetto trace; full spans and native records require "
            "X_TRACING=ON");
    cmd.arg("sample", &Args::sample)
      .help("Perfetto sample rate from 0 to 1 when --trace is set (default 1)");
  }
};

bool same_output(const xpp::Option<xpp::CString> &log, const xpp::Option<xpp::CString> &trace) {
  if (!log || !trace) return false;
  const char *left  = log.unwrap().c_str();
  const char *right = trace.unwrap().c_str();
  if (std::strcmp(left, right) == 0) return true;
#ifndef _WIN32
  struct stat log_info, trace_info;
  if (::stat(left, &log_info) == 0 && ::stat(right, &trace_info) == 0)
    return log_info.st_dev == trace_info.st_dev && log_info.st_ino == trace_info.st_ino;
#endif
  return false;
}

bool parse_rate(const char *text, double &rate) {
  if (!text || !*text) return false;
  char  *end   = nullptr;
  double value = std::strtod(text, &end);
  if (!end || *end || !std::isfinite(value) || value < 0.0 || value > 1.0) return false;
  rate = value;
  return true;
}

xpp::Promise<int> run() {
  auto span = xpp::tracing::span("fulfill order", {{"order_id", 17}, {"items", 3}});
  return xpp::lazy([] {
           xpp::tracing::trace("reading order request",
                               {{"order_id", 17}, {"items", 3}, {"priority", "standard"}});
           xpp::tracing::info("starting order fulfillment", {{"warehouse", "shanghai"}});
           xpp::tracing::debug("checking reserved inventory", {{"available", 64}, {"needed", 3}});
           xpp::tracing::warn("queue backpressure at WARN console threshold",
                              {{"pending", 3200}, {"capacity", 4096}});
           xpp::tracing::info("serializing shipment", {{"bytes", 1024}, {"compressed", true}});
           xpp::tracing::error("example failure", {{"order_id", 17}, {"code", 7}});
           return xpp::work([] { return 42; });
         })
    .then([](int value) {
      XPP_LOG_INFO("fulfilled order", {{"order_id", 17}, {"items", 3}, {"value", value}});
      return value;
    })
    .instrument(span);
}

} // namespace

int main(int argc, char **argv) {
  auto args = Args::parse(argc, argv);
  if (!args) return args.unwrap_err().report();
  if (same_output(args->log, args->trace)) {
    std::fprintf(stderr, "log and trace paths must differ\n");
    return 2;
  }
  if (args->sample && !args->trace) {
    std::fprintf(stderr, "--sample requires --trace\n");
    return 2;
  }
  double sample_rate = 1;
  if (args->sample && !parse_rate(args->sample.unwrap().c_str(), sample_rate)) {
    std::fprintf(stderr, "--sample must be a number between 0 and 1\n");
    return 2;
  }
  auto metrics  = xpp::tracing::metrics();
  auto registry = xpp::tracing::registry();
  registry.with(xpp::tracing::console().level(xpp::tracing::Level::Warn)).with(metrics);
  if (args->log)
    registry.with(
      xpp::tracing::file(args->log.unwrap().c_str()).json().level(xpp::tracing::Level::Trace));
  if (args->trace) {
    registry.with(xpp::tracing::perfetto(args->trace.unwrap().c_str()).sample(sample_rate));
  }
  auto built = registry.build();
  if (!built) {
    std::fprintf(stderr, "cannot build tracing subscriber: %s\n", built.unwrap_err().message());
    return 1;
  }
  auto subscriber = std::move(built).unwrap();

  auto runtime = xpp::Runtime::builder().workers(2).subscriber(subscriber).build();
  if (!runtime) {
    std::fprintf(stderr, "runtime: %s\n", xpp::runtime_error_message(runtime.unwrap_err()));
    auto closed = subscriber.close().await();
    if (!closed)
      std::fprintf(stderr, "cannot close tracing output: %s\n", closed.unwrap_err().message());
    return 1;
  }
  int value = runtime->block_on(run);

  auto flushed = subscriber.flush();
  auto done    = runtime->block_on([&] { return std::move(flushed); });
  if (!done) {
    std::fprintf(stderr, "cannot flush tracing output: %s\n", done.unwrap_err().message());
    return 1;
  }
  auto closed = subscriber.close();
  auto stop   = runtime->block_on([&] { return std::move(closed); });
  if (!stop) {
    std::fprintf(stderr, "cannot close tracing output: %s\n", stop.unwrap_err().message());
    return 1;
  }

  auto stats    = subscriber.stats();
  auto snapshot = metrics.snapshot();
  std::printf("value=%d errors=%" PRIu64 " spans=%" PRIu64 "/%" PRIu64 " dropped=%" PRIu64 "\n",
              value, snapshot.events[static_cast<size_t>(xpp::tracing::Level::Error)],
              snapshot.spans_closed, snapshot.spans_started, stats.dropped);
  return 0;
}
