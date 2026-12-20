/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_framed_echo [port]  --  four-byte big-endian length followed by raw bytes.

#include <arpa/inet.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <utility>
#include <vector>

#include <xpp/io/utils.h>
#include <xpp/join_set.h>

#include "server.h"

namespace {

using namespace xpp;

struct Session {
  explicit Session(net::TcpStream stream) : stream(std::move(stream)) {}

  Promise<void> read_payload() {
    const size_t size = ntohl(header);
    if (size > 1024 * 1024) throw std::runtime_error("frame exceeds 1 MiB");
    frame.resize(sizeof(header) + size);
    std::memcpy(frame.data(), &header, sizeof(header));
    return io::read_exact(stream, frame.data() + sizeof(header), size);
  }

  Promise<void> echo_frame() {
#if XPP_HAS_COROUTINES
    co_await io::read_exact(stream, &header, sizeof(header));
    co_await read_payload();
    co_await io::write_all(stream, frame.data(), frame.size());
#else
    return io::read_exact(stream, &header, sizeof(header))
      .then([this] { return read_payload(); })
      .then([this] { return io::write_all(stream, frame.data(), frame.size()); });
#endif
  }

  net::TcpStream stream;
  uint32_t header;
  std::vector<uint8_t> frame;
};

// Each turn owns one frame. Queue the next turn only after its write,
// so long-lived sessions keep a fixed number of promises.
void queue_frame(JoinSet<void> &jobs, Arc<Session> peer) {
  jobs.spawn([&jobs, peer] {
    return peer->echo_frame().then([&jobs, peer] { queue_frame(jobs, peer); });
  });
}

void queue_accept(JoinSet<void> &jobs, net::TcpListener &listener) {
  jobs.spawn([&] {
    return listener.accept().then([&](std::pair<net::TcpStream, net::SocketAddr> client) {
      queue_accept(jobs, listener);
      queue_frame(jobs, Arc<Session>::make(std::move(client.first)));
    });
  });
}

} // namespace

int main(int argc, char **argv) try {
  if (argc > 2) throw std::invalid_argument("usage: xpp_framed_echo [port]");
  EventLoop loop;
  WaitScope scope(loop);
  example::Shutdown stop;
  auto listener = example::listen(argc == 2 ? argv[1] : "0");
  JoinSet<void> jobs;
  bool stopping = false;
  jobs.spawn([&] {
    return stop.wait().then([&] {
      stopping = true;
      jobs.abort_all();
    });
  });
  queue_accept(jobs, listener);
  while (!jobs.empty()) {
    try {
      jobs.join_next().await();
    } catch (const TaskCancelled &) {
      if (!stopping) throw;
    } catch (const io::UnexpectedEof &e) {
      if (e.bytes_read()) std::fprintf(stderr, "Incomplete frame\n");
    } catch (const std::runtime_error &e) {
      std::fprintf(stderr, "Closing connection: %s\n", e.what());
    }
  }
  return 0;
} catch (const std::exception &e) {
  std::fprintf(stderr, "%s\n", e.what());
  return 1;
}
