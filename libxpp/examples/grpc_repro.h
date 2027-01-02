/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_EXAMPLES_GRPC_REPRO_H
#define XPP_EXAMPLES_GRPC_REPRO_H

#include <cstdint>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/grpc.h>
#include <xpp/grpc/test/message.h>
#include <xpp/http/client.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/rc.h>
#include <xpp/result.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sync/semaphore.h>

// The same unary methods run on real loopback sockets and on simulated TCP.
// Each service runs on one event loop and handles one probe per instance.
namespace repro {

using xpp::Bytes;
using xpp::Promise;
using xpp::grpc::Channel;
using xpp::grpc::Code;
using xpp::grpc::Server;
using xpp::grpc::Status;
using xpp::grpc::test::Message;
using Reply = xpp::grpc::Result<Message>;

constexpr char     kCheck[]   = "/repro.Gateway/Check";
constexpr char     kReserve[] = "/repro.Inventory/Reserve";
constexpr char     kSettled[] = "/repro.Inventory/WaitForCleanup";
constexpr uint64_t kTimeoutMs = 100;

inline xpp::http::ClientBuilder transport() {
  xpp::http::ClientBuilder transport;
  transport.proxy("").max_connections_per_origin(1).timeout(5000);
  return transport;
}

struct Inventory {
  using Permit = xpp::sync::Semaphore::Permit;

  struct Attempt {
    Attempt(Permit slot, xpp::sync::CancellationToken finished)
        : permit(std::move(slot)), finished(std::move(finished)) {}

    ~Attempt() {
      // Signal completion only after the request has released its resources.
      permit = xpp::none;
      finished.cancel();
    }

    xpp::Option<Permit>          permit;
    xpp::sync::CancellationToken finished;
  };

  xpp::sync::Semaphore         slots{1};
  xpp::sync::CancellationToken finished;
  xpp::Option<Permit>          retained;
  unsigned                     attempts = 0;
};

inline Server inventory(xpp::Rc<Inventory> state, uint64_t reply_ms, bool leak_on_cancel) {
  Server server;
  server.method<Message, Message, false, false>(
    kReserve, [state, reply_ms, leak_on_cancel](Message request) -> Promise<Reply> {
      ++state->attempts;
      auto permit = state->slots.try_acquire();
      if (!permit) return xpp::resolve(Reply(xpp::err, Status(Code::ResourceExhausted)));
      if (request.data == Bytes::from("B")) return xpp::resolve(Reply(xpp::ok, std::move(request)));

      auto attempt = xpp::Rc<Inventory::Attempt>::make(std::move(permit).unwrap(), state->finished);
      // Fault injection: store the permit in the service and return it only
      // on success. Cancelling the pending timer skips that continuation.
      if (leak_on_cancel) state->retained = attempt->permit.take();
      return xpp::after(reply_ms).then([state, attempt, request] {
        state->retained = xpp::none;
        return Reply(xpp::ok, request);
      });
    });
  server.method<Message, Message, false, false>(kSettled, [state](Message) {
    return state->finished.cancelled().then([] { return Message{}; });
  });
  return server;
}

inline Server gateway(Channel stock, uint64_t timeout_ms) {
  Server server;
  server.method<Message, Message, false, false>(kCheck, [stock, timeout_ms](Message) {
    xpp::grpc::CallOptions options;
    options.timeout_ms = timeout_ms;
    return stock.unary<Message>(kReserve, Message{Bytes::from("A")}, std::move(options))
      .then([stock](Reply first) -> Promise<Reply> {
        if (first || first.unwrap_err().code() != Code::DeadlineExceeded)
          return xpp::resolve(std::move(first));
        // A local timeout alone cannot establish that the peer has cleaned up.
        return stock.unary<Message>(kSettled, Message{}).and_then([stock](Message) {
          return stock.unary<Message>(kReserve, Message{Bytes::from("B")});
        });
      });
  });
  return server;
}

inline Promise<Reply> check(Channel gateway) {
  xpp::grpc::CallOptions options;
  options.timeout_ms = 5000;
  return gateway.unary<Message>(kCheck, Message{}, std::move(options));
}

} // namespace repro

#endif // XPP_EXAMPLES_GRPC_REPRO_H
