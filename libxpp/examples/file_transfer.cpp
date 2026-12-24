/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_file_transfer host:port file [file ...]  --  verify files against xpp_framed_echo.

#include <arpa/inet.h>

#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include <xpp/fs/file.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/promise/combinators.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/task/join_set.h>
#include <xpp/vec.h>

namespace {

constexpr size_t kFrameSize = 64 * 1024;

// xpp::io::copy_counted owns the input buffer until write() settles. Reuse a single
// frame for the request and reply, and compare it with that original input.
struct Transfer {
  Transfer(const char *address, const char *path) : address(address), path(path) {}

  xpp::io::Result<size_t> verify(const void *data, size_t len) {
    uint32_t size;
    std::memcpy(&size, frame.data(), sizeof(size));
    if (ntohl(size) != len || std::memcmp(frame.data() + sizeof(size), data, len) != 0)
      return xpp::err(xpp::io::Error(xpp::io::ErrorKind::InvalidData));
    return xpp::ok(len);
  }

  xpp::Promise<xpp::io::Result<size_t>> write(const void *data, size_t len) {
    // Match the copy buffer and allow short writes for larger inputs.
    if (len > kFrameSize) len = kFrameSize;
    const uint32_t size = htonl(static_cast<uint32_t>(len));
    if (frame.try_resize(sizeof(size) + len, 0).is_err())
      return xpp::resolve<xpp::io::Result<size_t>>(
        xpp::err(xpp::io::Error(xpp::io::ErrorKind::OutOfMemory)));
    std::memcpy(frame.data(), &size, sizeof(size));
    std::memcpy(frame.data() + sizeof(size), data, len);
    return exchange(data, len);
  }

  xpp::Promise<xpp::io::Result<size_t>> exchange(const void *data, size_t len) {
#if XPP_HAS_COROUTINES
    auto sent = co_await xpp::io::write_all(peer, frame.data(), frame.len());
    if (!sent) co_return xpp::err(sent.unwrap_err());
    auto reply = co_await xpp::io::read_exact(peer, frame.data(), frame.len());
    if (!reply) co_return xpp::err(reply.unwrap_err());
    co_return verify(data, len);
#else
    return xpp::io::write_all(peer, frame.data(), frame.len())
      .and_then([this] { return xpp::io::read_exact(peer, frame.data(), frame.len()); })
      .and_then([this, data, len] { return verify(data, len); });
#endif
  }

  xpp::Promise<xpp::io::Result<uint64_t>> operator()() {
#if XPP_HAS_COROUTINES
    auto opened = co_await xpp::fs::File::open(path);
    if (!opened) co_return xpp::err(opened.unwrap_err());
    auto connected = co_await xpp::net::TcpStream::connect(address);
    if (!connected) co_return xpp::err(connected.unwrap_err());
    peer = std::move(connected).unwrap();
    co_return co_await xpp::io::copy_counted<kFrameSize>(*opened, *this);
#else
    return xpp::fs::File::open(path)
      .and_then([this](xpp::fs::File opened) {
        file = std::move(opened);
        return xpp::net::TcpStream::connect(address);
      })
      .and_then([this](xpp::net::TcpStream connected) {
        peer = std::move(connected);
        return xpp::io::copy_counted<kFrameSize>(file, *this);
      });
#endif
  }

  const char *address;
  const char *path;
#if !XPP_HAS_COROUTINES
  xpp::fs::File file;
#endif
  xpp::net::TcpStream peer;
  xpp::Vec<uint8_t>   frame;
};

struct Report {
  const char                            *path;
  xpp::Option<xpp::io::Result<uint64_t>> outcome; // None means a sibling failed first.
};

struct Batch {
  explicit Batch(const char *address) : address(address) {}

  const char                  *address;
  xpp::sync::CancellationToken stop;

  xpp::Promise<Report> run(const char *path) {
    auto cancelled =
      stop.cancelled().then([] { return xpp::Option<xpp::io::Result<uint64_t>>(xpp::none); });
    auto admitted = xpp::timeout(5000, xpp::lazy(Transfer(address, path)))
                      .then([this](xpp::Option<xpp::io::Result<uint64_t>> result) {
                        if (!result)
                          result = xpp::io::Result<uint64_t>(
                            xpp::err, xpp::io::Error(xpp::io::ErrorKind::TimedOut));
                        if (result.unwrap().is_err()) stop.cancel();
                        return result;
                      });
    return xpp::race(std::move(cancelled), std::move(admitted))
      .then([path](xpp::Option<xpp::io::Result<uint64_t>> result) {
        return Report{path, std::move(result)};
      });
  }
};

} // namespace

int main(int argc, char **argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: xpp_file_transfer host:port file [file ...]\n");
    return 1;
  }
  xpp::EventLoop             loop;
  xpp::WaitScope             scope(loop);
  Batch                      batch(argv[1]);
  xpp::task::JoinSet<Report> tasks;
  // Keep a report for every file, including those never admitted after
  // the first failure. Only the two active files need task state.
  int index = 2;
  for (;;) {
    while (index < argc && tasks.size() < 2 && !batch.stop.is_cancelled()) {
      const char *path = argv[index++];
      tasks.spawn_local([&batch, path] { return batch.run(path); });
    }
    if (tasks.empty()) break;
    auto        next   = tasks.join_next().await();
    const auto &report = next.unwrap();
    if (!report.outcome) {
      std::fprintf(stderr, "%s cancelled\n", report.path);
    } else if (report.outcome.unwrap().is_err()) {
      std::fprintf(stderr, "%s failed: %s\n", report.path,
                   report.outcome.unwrap().unwrap_err().message());
    } else {
      std::printf("%s verified=%" PRIu64 "\n", report.path, *report.outcome.unwrap());
    }
  }
  for (; index < argc; ++index)
    std::fprintf(stderr, "%s cancelled\n", argv[index]);
  return batch.stop.is_cancelled() ? 1 : 0;
}
