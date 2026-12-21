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
#include <xpp/promise_combinators.h>
#include <xpp/spawn.h>
#include <xpp/vec.h>

namespace {

using Transfer = xpp::io::Result<void>;

bool complete(const Transfer &result, bool at_boundary = false) {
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
  explicit Session(xpp::net::TcpStream stream) : stream(std::move(stream)) {}

  xpp::Promise<Transfer> read_payload() {
    const size_t size = ntohl(header);
    if (size > 1024 * 1024)
      return xpp::resolve(Transfer(xpp::err, xpp::io::Error(xpp::io::ErrorKind::InvalidInput)));
    if (frame.try_resize(sizeof(header) + size, 0).is_err())
      return xpp::resolve(Transfer(xpp::err, xpp::io::Error::from_xerrno(xErrno_NoMemory)));
    std::memcpy(frame.data(), &header, sizeof(header));
    return xpp::io::read_exact(stream, frame.data() + sizeof(header), size);
  }

  xpp::Promise<bool> operator()() {
#if XPP_HAS_COROUTINES
    auto prefix = co_await xpp::io::read_exact(stream, &header, sizeof(header));
    if (!complete(prefix, true)) co_return false;
    if (!complete(co_await read_payload())) co_return false;
    co_return complete(co_await xpp::io::write_all(stream, frame.data(), frame.len()));
#else
    return xpp::io::read_exact(stream, &header, sizeof(header)).then([this](Transfer prefix) {
      if (!complete(prefix, true)) return xpp::resolve(false);
      return read_payload()
        .and_then([this] { return xpp::io::write_all(stream, frame.data(), frame.len()); })
        .then([](Transfer sent) { return complete(sent); });
    });
#endif
  }

  xpp::net::TcpStream stream;
  uint32_t            header = 0;
  xpp::Vec<uint8_t>   frame;
};

} // namespace

int main(int argc, char **argv) {
  if (argc > 2) return example::fail("usage: xpp_framed_echo [port]");
  xpp::EventLoop    loop;
  xpp::WaitScope    scope(loop);
  example::Shutdown stop;
  if (stop.install().is_err()) return example::fail("cannot register shutdown signals");
  auto listener = example::listen(argc == 2 ? argv[1] : "0");
  if (listener.is_err()) return example::fail(listener.unwrap_err().message());

  using Peer     = std::pair<xpp::net::TcpStream, xpp::net::SocketAddr>;
  int  status    = 0;
  auto accepting = xpp::repeat_while([&] {
    return listener.unwrap().accept().then([&](xpp::io::Result<Peer> peer) {
      if (!peer) {
        status = example::fail(peer.unwrap_err().message());
        return false;
      }
      xpp::spawn(xpp::repeat_while(Session(std::move(peer->first))));
      return true;
    });
  });
  // The race drops the pending accept. Loop teardown cancels remaining sessions.
  xpp::race(stop.wait(), std::move(accepting)).await();
  return status;
}
