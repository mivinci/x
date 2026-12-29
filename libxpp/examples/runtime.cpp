/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_runtime < input.txt  --  count newline bytes in bounded, independent blocks.

#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/runtime.h>
#include <xpp/task/join_set.h>
#include <xpp/vec.h>

namespace {

size_t count_lines(xpp::Vec<char> block) {
  size_t lines = 0;
  for (size_t i = 0; i < block.len(); ++i) {
    if (block[i] == '\n') ++lines;
  }
  return lines;
}

} // namespace

int main() {
  auto runtime = xpp::Runtime::builder().workers(2).build();
  if (!runtime) {
    std::fprintf(stderr, "runtime: %s\n", xpp::runtime_error_message(runtime.unwrap_err()));
    return 1;
  }
  xpp::task::JoinSet<size_t> jobs;
  uint64_t                   lines = 0;

  // Only the submitting thread blocks on stdin. Each worker owns its input.
  for (;;) {
    if (jobs.size() == 4) lines += jobs.join_next().await().unwrap();
    xpp::Vec<char> block;
    block.resize(64 * 1024, 0);
    size_t bytes = std::fread(block.data(), 1, block.len(), stdin);
    if (std::ferror(stdin)) {
      std::perror("stdin");
      return 1;
    }
    if (!bytes) break;
    block.truncate(bytes);
    jobs.spawn_on(*runtime, count_lines, std::move(block));
  }
  while (auto result = jobs.join_next().await())
    lines += result.unwrap();
  std::printf("%" PRIu64 "\n", lines);
  return 0;
}
