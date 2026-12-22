/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_quic_echo server CERT KEY [PORT]  |  client CA PORT TEXT

#include "server.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <tuple>
#include <utility>

#include <xpp/event.h>
#include <xpp/io/utils.h>
#include <xpp/promise_combinators.h>
#include <xpp/quic.h>
#include <xpp/vec.h>

namespace {

xpp::Vec<xpp::String> protocols() {
  xpp::Vec<xpp::String> list;
  list.push(xpp::String::from_utf8("xpp-echo").unwrap());
  return list;
}

// The visitor borrows its item until the copy completes. Each stream has
// independent flow control, so one slow reader need not stall the others.
xpp::Promise<void> echo(xpp::quic::Result<xpp::quic::BiStream> &&item) {
  if (!item) return xpp::resolve();
  auto &stream = item.unwrap();
  return xpp::io::copy(stream, stream).then([&stream](xpp::io::Result<void> result) {
    if (result) stream.finish();
  });
}

xpp::Promise<void> handle(const xpp::quic::Result<xpp::quic::Connection> &peer) {
  if (!peer) return xpp::resolve();
  return peer->incoming_bi().for_each_concurrent(16, echo);
}

int serve(const char *cert, const char *key, uint16_t port) {
  example::Shutdown stop;
  if (!stop.install()) return example::fail("Cannot register shutdown signals");
  auto tls    = xpp::net::TlsConfig::server(cert, key).with_alpn(protocols());
  auto server = xpp::quic::Endpoint::server("127.0.0.1", port, tls);
  if (!server) return example::fail(xstrerror(server.unwrap_err().status));
  std::printf("Listening on 127.0.0.1:%u\n", static_cast<unsigned>(server->port()));
  std::fflush(stdout);
  auto sessions = server->incoming().for_each_concurrent(64, handle);
  xpp::race(stop.signal.cancelled(), std::move(sessions)).await();
  return 0;
}

int request(const char *ca, uint16_t port, const char *text) {
  auto tls    = xpp::net::TlsConfig::client().with_ca(ca).with_alpn(protocols());
  auto client = xpp::quic::Endpoint::client("127.0.0.1", 0, tls);
  if (!client) return example::fail(xstrerror(client.unwrap_err().status));
  auto connection = client->connect("127.0.0.1", port, "localhost").await();
  if (!connection) {
    const auto &error = connection.unwrap_err();
    if (error.kind != xQuicError_Tls) return example::fail(xstrerror(error.status));
    std::fprintf(stderr, "TLS handshake failed (QUIC error 0x%llx)\n",
                 static_cast<unsigned long long>(error.code));
    return 1;
  }
  auto opened = connection->open_bi().await();
  if (!opened) return example::fail(xstrerror(opened.unwrap_err().status));
  auto             &stream = opened.unwrap();
  size_t            size   = std::strlen(text);
  xpp::Vec<uint8_t> reply;
  reply.resize(size, 0);
  auto sending = xpp::io::write_all(stream, text, size).then([&](xpp::io::Result<void> result) {
    return result && stream.finish();
  });
  auto reading = xpp::io::read_exact(stream, reply.data(), size);
  auto result  = xpp::timeout(10000, xpp::all(std::move(sending), std::move(reading))).await();
  if (!result || !std::get<0>(result.unwrap()) || !std::get<1>(result.unwrap()))
    return example::fail("Transfer failed or timed out");
  char extra;
  auto eof = xpp::timeout(3000, stream.read(&extra, 1)).await();
  if (!eof || !eof.unwrap() || *eof.unwrap() || (size && std::memcmp(reply.data(), text, size)))
    return example::fail("Expected the original message followed by FIN");
  if (size) std::fwrite(reply.data(), 1, size, stdout);
  std::putchar('\n');
  return 0;
}

} // namespace

int main(int argc, char **argv) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  if ((argc == 4 || argc == 5) && std::strcmp(argv[1], "server") == 0) {
    auto port = example::port_number(argc == 5 ? argv[4] : "0");
    if (port) return serve(argv[2], argv[3], *port);
  }
  if (argc == 5 && std::strcmp(argv[1], "client") == 0) {
    auto port = example::port_number(argv[3]);
    if (port && *port) return request(argv[2], *port, argv[4]);
  }
  return example::fail("usage: xpp_quic_echo server CERT KEY [PORT] | client CA PORT TEXT");
}
