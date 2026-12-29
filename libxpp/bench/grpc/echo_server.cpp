/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "echo.grpc.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/cli/value.h>
#include <xpp/grpc.h>
#include <xpp/http/server.h>
#include <xpp/io/error.h>
#include <xpp/net/addr.h>
#include <xpp/net/tcp.h>
#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/rc.h>
#include <xpp/result.h>
#include <xpp/runtime.h>
#include <xpp/stream.h>
#include <xpp/string.h>
#include <xpp/sync/mpsc.h>
#include <xpp/task/state.h>
#include <xpp/vec.h>

namespace {

namespace grpc = xpp::grpc;
using echo::Packet;
using grpc::Code;
using grpc::Status;
using Reply = grpc::Result<Packet>;

Reply echo_packet(Reply packet) {
  if (packet && packet->seq == UINT32_MAX)
    return xpp::err(Status(Code::InvalidArgument, "bad packet"));
  return packet;
}

xpp::Promise<Reply> unary(grpc::Context &ctx, Packet packet) {
  if (packet.seq == UINT32_MAX - 1) {
    return xpp::task::cancelled().then([] { return Reply(xpp::err, Status(Code::Cancelled)); });
  }
  if (packet.seq == UINT32_MAX - 2) {
    for (const auto &token : ctx.metadata().get_all("x-token")) {
      auto added = ctx.trailers().insert(xpp::String::from_utf8("x-token").unwrap(), token);
      if (!added) return xpp::resolve(Reply(xpp::err, std::move(added).unwrap_err()));
    }
    for (auto &token : ctx.metadata().get_all_bin("x-token-bin")) {
      auto added = ctx.trailers().insert_bin("x-token-bin", std::move(token));
      if (!added) return xpp::resolve(Reply(xpp::err, std::move(added).unwrap_err()));
    }
  }
  return xpp::resolve(echo_packet(xpp::ok(std::move(packet))));
}

xpp::Stream<Packet> expand(Packet packet) {
  constexpr uint32_t kReplies = 3;
  auto               replies  = xpp::sync::mpsc::channel<Packet>(kReplies);
  for (uint32_t i = 0; i < kReplies; ++i) {
    auto sent = replies.first.try_send(Packet(packet.data, packet.seq + i));
    XPP_ASSERT(sent.is_ok(), "Expand reserves a slot for each reply");
  }
  return xpp::stream::from_receiver(std::move(replies.second));
}

struct Collection {
  xpp::Vec<uint8_t> data;
  uint32_t          count = 0;

  grpc::Result<void> append(Reply packet) {
    if (!packet) return xpp::err(std::move(packet).unwrap_err());
    if (count == UINT32_MAX || packet->data.size() > grpc::kDefaultMessageLimit - data.len() ||
        !data.try_extend_from_slice(packet->data.as_span()))
      return xpp::err(Status(Code::ResourceExhausted));
    ++count;
    return xpp::ok;
  }
};

xpp::Promise<Reply> collect(grpc::Messages<Packet> packets) {
  auto out = xpp::Rc<Collection>::make();
  return std::move(packets)
    .for_each([out](Reply item) { return xpp::resolve(out->append(std::move(item))); })
    .map_ok([out] { return Packet(xpp::Bytes::from(std::move(out->data)), out->count); });
}

grpc::Messages<Packet> chat(grpc::Messages<Packet> packets) {
  return std::move(packets).map(echo_packet);
}

xpp::Promise<int> serve(xpp::io::Result<xpp::net::TcpListener> binding) {
  if (!binding) {
    std::fprintf(stderr, "Bind failed: %s\n", binding.unwrap_err().message());
    return xpp::resolve(1);
  }
  xpp::http::ServeOptions options;
  XPP_IF_SOME(address, binding->local_addr()) {
    const auto port  = address->port();
    options.on_ready = [port] {
      std::printf("listening on 127.0.0.1:%u\n", static_cast<unsigned>(port));
      std::fflush(stdout);
    };
  }
  else {
    std::fprintf(stderr, "Cannot read listener address\n");
    return xpp::resolve(1);
  }
  echo::Echo service;
  service.unary(unary);
  service.expand(expand);
  service.collect(collect);
  service.chat(chat);
  return grpc::serve(std::move(*binding), std::move(service), std::move(options))
    .then([](xpp::http::Result<void> result) {
      if (result) return 0;
      auto message = result.unwrap_err().message().as_bytes();
      std::fprintf(stderr, "Serve failed: %.*s\n", static_cast<int>(message.size()),
                   reinterpret_cast<const char *>(message.data()));
      return 1;
    });
}

} // namespace

int main(int argc, char **argv) {
  uint16_t port;
  size_t   workers;
  if (argc != 3 || !xpp::cli::Value<uint16_t>::read(argv[1], port) ||
      !xpp::cli::Value<size_t>::read(argv[2], workers) || !workers ||
      workers > SIZE_MAX / sizeof(xpp::Executor)) {
    std::fprintf(stderr, "Usage: %s PORT WORKERS\n", argv[0]);
    return 1;
  }
  auto address = xpp::net::SocketAddrV4::from(xpp::net::Ipv4Addr::localhost(), port);
  auto runtime = xpp::Runtime::builder().workers(workers).build();
  if (!runtime) {
    std::fprintf(stderr, "Runtime startup failed: %s\n",
                 xpp::runtime_error_message(runtime.unwrap_err()));
    return 1;
  }
  auto result = runtime->block_on([address] {
    return xpp::net::TcpListener::bind(xpp::net::SocketAddr::from(address))
      .then(serve)
      .into_result();
  });
  XPP_IF_OK(exit_code, result) {
    return *exit_code;
  }
  std::fprintf(stderr, "Server task failed\n");
  return 1;
}
