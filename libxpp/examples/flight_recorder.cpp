/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_flight_recorder OUTPUT.json

#include <cinttypes>
#include <cstdio>
#include <utility>

#include <xpp/cli.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/task.h>
#include <xpp/tracing.h>

namespace {

struct Args : xpp::cli::Parser<Args> {
  xpp::PathBuf output;

  static void cli(Command &cmd) {
    cmd.arg("OUTPUT", &Args::output).positional().help("Write a Perfetto snapshot to this file");
  }
};

xpp::Promise<void> run_batch() {
  return xpp::task::scope([](xpp::task::Scope group) {
    for (unsigned i = 0; i < 64; ++i) {
      group
        .spawn([i] {
          if (i % 17 == 0) return xpp::after(2);
          return xpp::task::yield_now();
        })
        .detach();
    }
  });
}

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
#else
int main(int argc, char **argv) {
#endif
  auto args = Args::parse(argc, argv);
  if (!args) return args.unwrap_err().report();

  auto recorder = xpp::tracing::flight_recorder().capacity_bytes(4 * 1024 * 1024);
  auto built    = xpp::tracing::registry().with(recorder).build();
  if (!built) {
    std::fprintf(stderr, "Cannot open recorder: %s\n", built.unwrap_err().message());
    return 1;
  }
  auto subscriber = std::move(built).unwrap();
  auto runtime    = xpp::Runtime::builder().workers(4).subscriber(subscriber).build();
  if (!runtime) {
    std::fprintf(stderr, "runtime: %s\n", xpp::runtime_error_message(runtime.unwrap_err()));
    auto closed = subscriber.close().await();
    if (!closed) std::fprintf(stderr, "Cannot close recorder: %s\n", closed.unwrap_err().message());
    return 1;
  }
  runtime->block_on(run_batch);

  // The caller can start more work before waiting for the export.
  auto saved  = recorder.snapshot(args->output).await();
  auto closed = subscriber.close().await();
  if (!saved || !closed) {
    auto error = !saved ? saved.unwrap_err() : closed.unwrap_err();
    std::fprintf(stderr, "Cannot save snapshot: %s\n", error.message());
    return 1;
  }
  const auto &info = saved.unwrap();
  std::printf("records=%" PRIu64 " bytes=%" PRIu64 " overwritten=%" PRIu64 " dropped=%" PRIu64 "\n",
              info.records, info.bytes, info.overwritten, info.dropped);
  return 0;
}
