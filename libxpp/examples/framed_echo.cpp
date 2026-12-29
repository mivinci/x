/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_framed_echo [port]  --  four-byte big-endian length followed by raw bytes.

#include "server.h"

#include <arpa/inet.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/pair.h>
#include <xpp/promise.h>
#include <xpp/rc.h>
#include <xpp/runtime.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/task/join_set.h>
#include <xpp/vec.h>

namespace {

bool complete(const xpp::io::Result<void> &result, bool at_boundary = false) {
  if (result.is_ok()) return true;
  const auto &error = result.unwrap_err();
  if (error.kind() == xpp::io::ErrorKind::EndOfStream && at_boundary) return false;
  if (error.kind() == xpp::io::ErrorKind::EndOfStream ||
      error.kind() == xpp::io::ErrorKind::UnexpectedEof)
    std::fprintf(stderr, "Incomplete frame\n");
  else
    std::fprintf(stderr, "Closing connection: %s\n", error.message());
  return false;
}

// One task owns the socket and reuses its buffer for the entire connection.
struct Session {
  Session(xpp::net::TcpStream stream, xpp::sync::CancellationToken stop)
      : stream(std::move(stream)), stop(std::move(stop)) {}

  xpp::Promise<xpp::io::Result<void>> read_payload() {
    const size_t size = ntohl(header);
    if (size > 1024 * 1024)
      return xpp::resolve(
        xpp::io::Result<void>(xpp::err, xpp::io::Error(xpp::io::ErrorKind::InvalidInput)));
    if (frame.try_resize(sizeof(header) + size, 0).is_err())
      return xpp::resolve(
        xpp::io::Result<void>(xpp::err, xpp::io::Error::from_xerrno(xErrno_NoMemory)));
    std::memcpy(frame.data(), &header, sizeof(header));
    return xpp::io::read_exact(stream, frame.data() + sizeof(header), size);
  }

  xpp::Promise<bool> frame_once() {
    // A complete header commits us to replying to this frame. Idle
    // connections can close immediately when admission stops.
    auto stopped = stop.cancelled().then([] {
      return xpp::io::Result<void>(xpp::err, xpp::io::Error(xpp::io::ErrorKind::EndOfStream));
    });
    auto prefix =
      xpp::race(std::move(stopped), xpp::io::read_exact(stream, &header, sizeof(header)));
#if XPP_HAS_COROUTINES
    if (!complete(co_await std::move(prefix), true)) co_return false;
    if (!complete(co_await read_payload())) co_return false;
    co_return complete(co_await xpp::io::write_all(stream, frame.data(), frame.len()));
#else
    return prefix.then([this](xpp::io::Result<void> result) {
      if (!complete(result, true)) return xpp::resolve(false);
      return read_payload()
        .and_then([this] { return xpp::io::write_all(stream, frame.data(), frame.len()); })
        .then([](xpp::io::Result<void> sent) { return complete(sent); });
    });
#endif
  }

  xpp::Promise<void> operator()() {
    return xpp::repeat_while([this] { return frame_once(); });
  }

  xpp::net::TcpStream          stream;
  xpp::sync::CancellationToken stop;
  uint32_t                     header = 0;
  xpp::Vec<uint8_t>            frame;
};

struct EchoServer {
  using Peer = xpp::io::Result<xpp::Pair<xpp::net::TcpStream, xpp::net::SocketAddr>>;

  xpp::Promise<void> accept(Peer peer) {
    if (!peer) {
      status = example::fail(peer.unwrap_err().message());
      return xpp::resolve();
    }
    sessions.spawn_local(Session(std::move(peer->first), stop->signal));
    if (sessions.size() < 64) return xpp::resolve();
    return sessions.join_next().discard();
  }

  xpp::Promise<int> drain() {
    if (status) return xpp::resolve(status);
    auto remaining = xpp::repeat_while([this] {
      return sessions.join_next().then([](xpp::Option<xpp::Void> next) { return next.is_some(); });
    });
    return stop->drain(remaining.then([] { return 0; }),
                       "Closing unfinished frames after shutdown timeout");
  }

  xpp::Promise<int> operator()(uint16_t port) {
    if (!stop->install()) return xpp::resolve(example::fail("cannot register shutdown signals"));
    return example::listen(port).then([this](xpp::io::Result<xpp::net::TcpListener> listener) {
      if (!listener) return xpp::resolve(example::fail(listener.unwrap_err().message()));
      auto accepting = xpp::net::incoming(std::move(listener).unwrap()).for_each([this](Peer peer) {
        return accept(std::move(peer));
      });
      // Dropping the listener stops admission. Sessions with a complete
      // header still get their own shutdown grace period.
      return xpp::race(stop->signal.cancelled(), std::move(accepting)).then([this] {
        return drain();
      });
    });
  }

  xpp::Rc<example::Shutdown> stop = xpp::Rc<example::Shutdown>::make();
  xpp::task::JoinSet<void>   sessions;
  int                        status = 0;
};

} // namespace

int main(int argc, char **argv) {
  auto args = example::ListenArgs::parse(argc, argv);
  if (!args) return args.unwrap_err().report();
  auto runtime = xpp::Runtime::builder().build();
  if (!runtime) return example::fail(xpp::runtime_error_message(runtime.unwrap_err()));
  return runtime->block_on(EchoServer{}, args->port);
}
