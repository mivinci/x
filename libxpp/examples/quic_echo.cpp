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
#include <utility>

#include <xpp/cli.h>
#include <xpp/io/utils.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/quic.h>
#include <xpp/rc.h>
#include <xpp/runtime.h>
#include <xpp/tuple.h>
#include <xpp/vec.h>

namespace {

struct ClientArgs : xpp::cli::Parser<ClientArgs> {
  xpp::PathBuf ca;
  uint16_t     port = 0;
  xpp::CString text;

  static void cli(Command &cmd) {
    cmd.arg("CA", &ClientArgs::ca).positional().help("PEM certificate to trust");
    cmd.arg("PORT", &ClientArgs::port).positional().min(1).max_digits(5);
    cmd.arg("TEXT", &ClientArgs::text).positional().help("Message to echo");
  }
};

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

xpp::Promise<int> serve(const xpp::PathBuf &cert, const xpp::PathBuf &key, uint16_t port) {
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
  Exchange(xpp::quic::BiStream stream, xpp::CString text)
      : stream(std::move(stream)), text(std::move(text)) {
    reply.resize(this->text.len(), 0);
  }

  xpp::Promise<int> operator()() {
    auto sending =
      xpp::io::write_all(stream, text.as_bytes().data(), reply.len())
        .then([this](xpp::io::Result<void> result) { return result && stream.finish(); });
    auto reading   = xpp::io::read_exact(stream, reply.data(), reply.len());
    using Transfer = xpp::Tuple<bool, xpp::io::Result<void>>;
    return xpp::timeout(10000, xpp::all(std::move(sending), std::move(reading)))
      .then([this](xpp::Option<Transfer> result) {
        if (!result || !xpp::get<0>(result.unwrap()) || !xpp::get<1>(result.unwrap()))
          return xpp::resolve(example::fail("Transfer failed or timed out"));
        return verify();
      });
  }

  xpp::Promise<int> verify() {
    return xpp::timeout(3000, stream.read(&extra, 1))
      .then([this](xpp::Option<xpp::io::Result<size_t>> eof) {
        if (!eof || !eof.unwrap() || *eof.unwrap() ||
            (!reply.empty() && std::memcmp(reply.data(), text.as_bytes().data(), reply.len())))
          return example::fail("Expected the original message followed by FIN");
        if (!reply.empty()) std::fwrite(reply.data(), 1, reply.len(), stdout);
        std::putchar('\n');
        return 0;
      });
  }

  xpp::quic::BiStream stream;
  xpp::CString        text;
  xpp::Vec<uint8_t>   reply;
  char                extra = 0;
};

xpp::Promise<int> request(const xpp::PathBuf &ca, uint16_t port, const xpp::CString &text) {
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
  auto args = xpp::cli::commands()
                .subcommand<example::TlsServerArgs>("server")
                .subcommand<ClientArgs>("client")
                .parse(argc, argv);
  if (!args) return args.unwrap_err().report();

  auto runtime = xpp::Runtime::builder().build();
  if (!runtime) return example::fail(xpp::runtime_error_message(runtime.unwrap_err()));
  return xpp::match(
    *args,
    [&runtime](const example::TlsServerArgs &server) {
      return runtime->block_on(serve, server.cert, server.key, server.port);
    },
    [&runtime](const ClientArgs &client) {
      return runtime->block_on(request, client.ca, client.port, client.text);
    });
}
