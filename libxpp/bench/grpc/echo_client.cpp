/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "echo.grpc.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/cli/value.h>
#include <xpp/grpc.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/span.h>
#include <xpp/stream.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sync/mpsc.h>
#include <xpp/tuple.h>
#include <xpp/vec.h>

namespace {

namespace grpc = xpp::grpc;
using echo::EchoClient;
using echo::Packet;
using xpp::Bytes;
using Reply = grpc::Result<Packet>;

grpc::CallOptions options(uint64_t timeout_ms = 5000) {
  grpc::CallOptions call;
  call.timeout_ms = timeout_ms;
  return call;
}

bool matches(const Reply &reply, const Packet &want) {
  return reply && reply->seq == want.seq && reply->data == want.data;
}

bool bad_packet(const Reply &reply) {
  if (reply) return false;
  const auto &error = reply.unwrap_err();
  return error.code() == grpc::Code::InvalidArgument && error.message() == "bad packet";
}

int failed(const char *check) {
  std::fprintf(stderr, "%s failed\n", check);
  return 1;
}

struct Checks {
  xpp::Runtime &runtime;
  EchoClient   &client;
  bool          tonic;

  // Calls start on first poll. Drive every pull on the same runtime loop.
  template <class T> T wait(xpp::Promise<T> call) {
    return runtime.block_on([&call] { return std::move(call); });
  }

  bool check_trailers() {
    grpc::Metadata trailers;
    auto           call   = options();
    auto           binary = Bytes::from("\0\xff\x80\x01", 4);
    if (!call.metadata.insert("x-token", "echo-check") ||
        !call.metadata.insert_bin("x-token-bin", binary))
      return false;
    call.on_trailers = [&trailers](grpc::Metadata fields) { trailers = std::move(fields); };
    Packet input(Bytes::from("\xff\0", 2), UINT32_MAX - 2);
    if (!matches(wait(client.unary(input, std::move(call))), input)) return false;
    auto text  = trailers.get_all("x-token");
    auto bytes = trailers.get_all_bin("x-token-bin");
    return text.size() == 1 && *text.begin() == "echo-check" && bytes.size() == 1 &&
           bytes[0] == binary;
  }

  bool next_matches(grpc::Messages<Packet> &replies, const Packet &expected) {
    auto next = wait(replies.next());
    XPP_IF_SOME(reply, next) {
      return matches(*reply, expected);
    }
    return false;
  }

  bool check_expand(Bytes data) {
    Packet input(std::move(data), UINT32_MAX - 1);
    auto   replies = client.expand(input, options());
    for (uint32_t i = 0; i < 3; ++i) {
      if (!next_matches(replies, Packet(input.data, input.seq + i))) return false;
    }
    return wait(replies.next()).is_none();
  }

  bool check_collect(xpp::Span<const Packet> packets, const Packet &want) {
    auto input = xpp::sync::mpsc::channel<Packet>(packets.empty() ? 1 : packets.size());
    for (const auto &packet : packets) {
      if (!input.first.try_send(packet)) return false;
    }
    input.first.close();
    auto stream = xpp::stream::from_receiver(std::move(input.second));
    return matches(wait(client.collect(std::move(stream), options())), want);
  }

  bool check_chat(xpp::Span<const Packet> packets, bool fail) {
    auto input   = xpp::sync::mpsc::channel<Packet>(1);
    auto replies = client.chat(xpp::stream::from_receiver(std::move(input.second)), options());
    for (const auto &packet : packets) {
      if (!input.first.try_send(packet)) return false;
      // Demand each echo while the upload is still open.
      if (!next_matches(replies, packet)) return false;
    }
    if (fail) {
      if (!input.first.try_send(Packet({}, UINT32_MAX))) return false;
      auto next = wait(replies.next());
      XPP_IF_SOME(reply, next) {
        if (!bad_packet(*reply)) return false;
      }
      else {
        return false;
      }
    } else {
      input.first.close();
    }
    return wait(replies.next()).is_none();
  }

  bool check_cancellation() {
    const Packet blocked({}, UINT32_MAX - 1);
    auto         expired = wait(client.unary(blocked, options(100)));
    if (expired) return false;
    const auto &status = expired.unwrap_err();
    // Tonic's server timer can expire before the local deadline.
    const bool peer_timeout =
      tonic && status.code() == grpc::Code::Cancelled && status.message() == "Timeout expired";
    if (status.code() != grpc::Code::DeadlineExceeded && !peer_timeout) return false;

    // Cancel the pending call once another RPC completes on the same client.
    xpp::sync::CancellationToken stop;
    auto                         call = options();
    call.cancellation                 = stop;
    const Packet probe({}, 8);
    auto         pending   = client.unary(blocked, std::move(call));
    auto         ready     = client.unary(probe, options()).then([stop](Reply reply) {
      stop.cancel();
      return reply;
    });
    auto         both      = wait(xpp::all(std::move(pending), std::move(ready)));
    const auto  &cancelled = xpp::get<0>(both);
    if (!matches(xpp::get<1>(both), probe) || cancelled ||
        cancelled.unwrap_err().code() != grpc::Code::Cancelled)
      return false;
    const Packet after({}, 9);
    return matches(wait(client.unary(after, options())), after);
  }

  int run() {
    const Packet packets[] = {
      {Bytes::from("\x01\0\xff", 3), 42}, {}, {Bytes::from("\x80\x07", 2), 17}};
    if (!matches(wait(client.unary(packets[0], options())), packets[0])) return failed("Unary");
    xpp::Vec<uint8_t> data;
    data.resize(128 * 1024, 0xff);
    data[65535] = 0;
    const Packet large(Bytes::from(std::move(data)), 1234);
    if (!matches(wait(client.unary(large, options())), large)) return failed("Large Unary");
    if (!bad_packet(wait(client.unary(Packet({}, UINT32_MAX), options()))))
      return failed("Unary error");
    if (!check_trailers()) return failed("Unary trailers");
    if (!check_expand(packets[0].data)) return failed("Expand");
    if (!check_collect({}, {})) return failed("Empty Collect");
    if (!check_collect(packets, Packet(Bytes::from("\x01\0\xff\x80\x07", 5), 3)))
      return failed("Collect");
    if (!check_chat(packets, false)) return failed("Chat");
    if (!check_chat(packets, true)) return failed("Chat error after data");
    if (!check_cancellation()) return failed("Deadline or cancellation");
    return 0;
  }
};

} // namespace

int main(int argc, char **argv) {
  constexpr char kOrigin[] = "http://127.0.0.1:";
  uint16_t       port;
  const bool     tonic = argc == 3 && std::strcmp(argv[2], "--tonic") == 0;
  if ((argc != 2 && !tonic) || std::strncmp(argv[1], kOrigin, sizeof(kOrigin) - 1) ||
      !xpp::cli::Value<uint16_t>::read(argv[1] + sizeof(kOrigin) - 1, port) || !port) {
    std::fprintf(stderr, "Usage: %s http://127.0.0.1:PORT [--tonic]\n", argv[0]);
    return 1;
  }
  auto runtime = xpp::Runtime::builder().build();
  if (!runtime) {
    std::fprintf(stderr, "Runtime startup failed: %s\n",
                 xpp::runtime_error_message(runtime.unwrap_err()));
    return 1;
  }
  auto client = runtime->block_on([&] { return EchoClient::connect(argv[1]); });
  if (!client) return failed("Connect");
  return Checks{*runtime, *client, tonic}.run();
}
