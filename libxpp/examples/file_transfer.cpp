/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_file_transfer host:port file [file ...]  --  verify files against xpp_framed_echo.

#include <arpa/inet.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include <xpp/fs/file.h>
#include <xpp/io/utils.h>
#include <xpp/join_set.h>
#include <xpp/net/tcp.h>
#include <xpp/promise_combinators.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sync/semaphore.h>
#include <xpp/vec.h>

namespace {

using Count   = xpp::io::Result<size_t>;
using Outcome = xpp::Option<Count>;
using xpp::fs::File;
using xpp::net::TcpStream;

constexpr size_t kFrameSize = 64 * 1024;

// io::copy owns the input buffer until write() settles. Reuse a single
// frame for the request and reply, and compare it with that original input.
struct Transfer {
  Transfer(const char *address, const char *path) : address(address), path(path) {}

  Count verify(const void *data, size_t len) {
    uint32_t size;
    std::memcpy(&size, frame.data(), sizeof(size));
    if (ntohl(size) != len || std::memcmp(frame.data() + sizeof(size), data, len) != 0)
      return xpp::err(xpp::io::Error(xpp::io::ErrorKind::InvalidData));
    verified += len;
    return xpp::ok(len);
  }

  xpp::Promise<Count> write(const void *data, size_t len) {
    // Match the copy buffer and allow short writes for larger inputs.
    if (len > kFrameSize) len = kFrameSize;
    const uint32_t size = htonl(static_cast<uint32_t>(len));
    if (frame.try_resize(sizeof(size) + len, 0).is_err())
      return xpp::resolve(Count(xpp::err, xpp::io::Error(xpp::io::ErrorKind::OutOfMemory)));
    std::memcpy(frame.data(), &size, sizeof(size));
    std::memcpy(frame.data() + sizeof(size), data, len);
    return exchange(data, len);
  }

  xpp::Promise<Count> exchange(const void *data, size_t len) {
#if XPP_HAS_COROUTINES
    auto sent = co_await xpp::io::write_all(peer, frame.data(), frame.len());
    if (!sent) co_return Count(xpp::err, sent.unwrap_err());
    auto reply = co_await xpp::io::read_exact(peer, frame.data(), frame.len());
    if (!reply) co_return Count(xpp::err, reply.unwrap_err());
    co_return verify(data, len);
#else
    return xpp::io::write_all(peer, frame.data(), frame.len())
      .and_then([this] { return xpp::io::read_exact(peer, frame.data(), frame.len()); })
      .and_then([this, data, len] { return verify(data, len); });
#endif
  }

  xpp::Promise<Count> operator()() {
#if XPP_HAS_COROUTINES
    auto opened = co_await File::open(path);
    if (!opened) co_return Count(xpp::err, opened.unwrap_err());
    auto connected = co_await TcpStream::connect(address);
    if (!connected) co_return Count(xpp::err, connected.unwrap_err());
    peer        = std::move(connected).unwrap();
    auto copied = co_await xpp::io::copy<kFrameSize>(*opened, *this);
    if (!copied) co_return Count(xpp::err, copied.unwrap_err());
    co_return Count(xpp::ok, verified);
#else
    return File::open(path)
      .and_then([this](File opened) {
        file = std::move(opened);
        return TcpStream::connect(address);
      })
      .and_then([this](TcpStream connected) {
        peer = std::move(connected);
        return xpp::io::copy<kFrameSize>(file, *this);
      })
      .map_ok([this] { return verified; });
#endif
  }

  const char *address;
  const char *path;
#if !XPP_HAS_COROUTINES
  File file;
#endif
  TcpStream         peer;
  xpp::Vec<uint8_t> frame;
  size_t            verified = 0;
};

struct Report {
  const char *path;
  Outcome     outcome; // None means a sibling failed first.
};

struct Batch {
  explicit Batch(const char *address) : address(address) {}

  const char                  *address;
  xpp::sync::Semaphore         slots{2};
  xpp::sync::CancellationToken stop;

  xpp::Promise<Report> run(const char *path) {
    auto cancelled = stop.cancelled().then([] { return Outcome(xpp::none); });
    auto admitted  = slots.with_permit([this, path] {
      // Start a five-second deadline only when the file has a slot.
      return xpp::timeout(5000, xpp::lazy(Transfer(address, path))).then([this](Outcome result) {
        if (!result) result = Count(xpp::err, xpp::io::Error(xpp::io::ErrorKind::TimedOut));
        if (result.unwrap().is_err()) stop.cancel();
        return result;
      });
    });
    // Cancel a queued acquisition or an in-flight copy on the first error.
    return xpp::race(std::move(cancelled), std::move(admitted)).then([path](Outcome result) {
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
  xpp::EventLoop       loop;
  xpp::WaitScope       scope(loop);
  Batch                batch(argv[1]);
  xpp::JoinSet<Report> tasks;
  for (int i = 2; i < argc; ++i) {
    const char *path = argv[i];
    tasks.spawn([&batch, path] { return batch.run(path); });
  }
  while (auto next = tasks.join_next().await()) {
    const auto &report = next.unwrap();
    if (!report.outcome) {
      std::fprintf(stderr, "%s cancelled\n", report.path);
    } else if (report.outcome.unwrap().is_err()) {
      std::fprintf(stderr, "%s failed: %s\n", report.path,
                   report.outcome.unwrap().unwrap_err().message());
    } else {
      std::printf("%s verified=%zu\n", report.path, *report.outcome.unwrap());
    }
  }
  return batch.stop.is_cancelled() ? 1 : 0;
}
