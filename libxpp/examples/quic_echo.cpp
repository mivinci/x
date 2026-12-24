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

#include <xpp/io/utils.h>
#include <xpp/promise/combinators.h>
#include <xpp/quic.h>
#include <xpp/rc.h>
#include <xpp/runtime.h>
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

xpp::Promise<int> serve(const char *cert, const char *key, uint16_t port) {
  auto stop = xpp::Rc<example::Shutdown>::make();
  if (!stop->install()) return xpp::resolve(example::fail("Cannot register shutdown signals"));
  auto tls    = xpp::net::TlsConfig::server(cert, key).with_alpn(protocols());
  auto server = xpp::quic::Endpoint::server("127.0.0.1", port, tls);
  if (!server) return xpp::resolve(example::fail(xstrerror(server.unwrap_err().status)));
  std::printf("Listening on 127.0.0.1:%u\n", static_cast<unsigned>(server->port()));
  std::fflush(stdout);
  auto sessions = server->incoming().for_each_concurrent(64, handle);
  return xpp::race(stop->signal.cancelled(), std::move(sessions)).then([stop] { return 0; });
}

// Keep both read buffers and the stream alive until the peer's FIN.
struct Exchange {
  Exchange(xpp::quic::BiStream stream, const char *text) : stream(std::move(stream)), text(text) {
    reply.resize(std::strlen(text), 0);
  }

  xpp::Promise<int> operator()() {
    auto sending =
      xpp::io::write_all(stream, text, reply.len()).then([this](xpp::io::Result<void> result) {
        return result && stream.finish();
      });
    auto reading   = xpp::io::read_exact(stream, reply.data(), reply.len());
    using Transfer = std::tuple<bool, xpp::io::Result<void>>;
    return xpp::timeout(10000, xpp::all(std::move(sending), std::move(reading)))
      .then([this](xpp::Option<Transfer> result) {
        if (!result || !std::get<0>(result.unwrap()) || !std::get<1>(result.unwrap()))
          return xpp::resolve(example::fail("Transfer failed or timed out"));
        return verify();
      });
  }

  xpp::Promise<int> verify() {
    return xpp::timeout(3000, stream.read(&extra, 1))
      .then([this](xpp::Option<xpp::io::Result<size_t>> eof) {
        if (!eof || !eof.unwrap() || *eof.unwrap() ||
            (!reply.empty() && std::memcmp(reply.data(), text, reply.len())))
          return example::fail("Expected the original message followed by FIN");
        if (!reply.empty()) std::fwrite(reply.data(), 1, reply.len(), stdout);
        std::putchar('\n');
        return 0;
      });
  }

  xpp::quic::BiStream stream;
  const char         *text;
  xpp::Vec<uint8_t>   reply;
  char                extra = 0;
};

xpp::Promise<int> request(const char *ca, uint16_t port, const char *text) {
  auto tls    = xpp::net::TlsConfig::client().with_ca(ca).with_alpn(protocols());
  auto client = xpp::quic::Endpoint::client("127.0.0.1", 0, tls);
  if (!client) return xpp::resolve(example::fail(xstrerror(client.unwrap_err().status)));
  return client->connect("127.0.0.1", port, "localhost")
    .then([text](xpp::quic::Result<xpp::quic::Connection> connection) {
      if (!connection) {
        const auto &error = connection.unwrap_err();
        if (error.kind != xQuicError_Tls)
          return xpp::resolve(example::fail(xstrerror(error.status)));
        std::fprintf(stderr, "TLS handshake failed (QUIC error 0x%llx)\n",
                     static_cast<unsigned long long>(error.code));
        return xpp::resolve(1);
      }
      return connection->open_bi().then([text](xpp::quic::Result<xpp::quic::BiStream> opened) {
        if (!opened) return xpp::resolve(example::fail(xstrerror(opened.unwrap_err().status)));
        return xpp::lazy(Exchange(std::move(opened).unwrap(), text));
      });
    });
}

} // namespace

int main(int argc, char **argv) {
  xpp::Runtime runtime;
  if ((argc == 4 || argc == 5) && std::strcmp(argv[1], "server") == 0) {
    auto port = example::port_number(argc == 5 ? argv[4] : "0");
    if (port) return runtime.block_on(serve, argv[2], argv[3], *port);
  }
  if (argc == 5 && std::strcmp(argv[1], "client") == 0) {
    auto port = example::port_number(argv[3]);
    if (port && *port) return runtime.block_on(request, argv[2], *port, argv[4]);
  }
  return example::fail("usage: xpp_quic_echo server CERT KEY [PORT] | client CA PORT TEXT");
}
