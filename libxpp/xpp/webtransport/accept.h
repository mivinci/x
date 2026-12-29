/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_WEBTRANSPORT_ACCEPT_H
#define XPP_WEBTRANSPORT_ACCEPT_H

#ifdef X_HAS_WEBTRANSPORT

#include <cstddef>
#include <cstdint>
#include <functional>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/compiler.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/io/utils.h>
#include <xpp/option.h>
#include <xpp/promise/allocator.h>
#include <xpp/promise/context.h>
#include <xpp/promise/core.h>
#include <xpp/promise/node.h>
#include <xpp/promise/waker.h>
#include <xpp/quic/owner.h>
#include <xpp/result.h>
#include <xpp/string.h>
#include <xpp/void.h>
#include <xpp/webtransport/session.h>

#include <x/base/error.h>
#include <x/http/webtransport.h>

namespace xpp {
namespace webtransport {

namespace _ {

inline Promise<Result<void>> handler_result(Promise<void> handler) {
  return handler.then([] { return Result<void>(ok); });
}

inline Promise<Result<void>> handler_result(Promise<Result<void>> handler) {
  return handler;
}

// Keep the session alive through the handler, even when the handler only
// waits on a timer or channel. A terminal notification wakes that wait too.
struct Handler final : xpp::_::PromiseNode<void> {
  Handler(Ref<State> session, Promise<Result<void>> task)
      : session(std::move(session)), task(xpp::_::_extract_node(std::move(task))) {}

  ~Handler() {
    session->state->detach(this);
    session->state->close(code, {});
  }

  Option<Void> poll(const PromiseContext &cx) override {
    XPP_TRY {
      auto result = task->poll(cx);
      if (cx.failed()) {
        code = 1;
        return none;
      }
      XPP_IF_SOME(done, result) {
        if (done->is_err()) {
          auto value = done->unwrap_err().code;
          code       = value && value <= UINT32_MAX ? static_cast<uint32_t>(value) : 1;
        }
      }
      else if (wait_for_close(cx)) {
        return none;
      }
    }
    XPP_CATCH(...) {
      code = 1;
    }
    return Void{};
  }

  bool wait_for_close(const PromiseContext &cx) {
    auto                &state = *session->state;
    auto                 waker = cx.waker();
    Option<PromiseWaker> dropped;
    Lock                 lock(state.gate);
    if (state.dead() || state.current_status() != xErrno_Ok) return false;
    // Server sessions are already connected. The handshake slot is free
    // and receives the same Closed event as a connecting client.
    dropped = state.park(state.connecting, this, std::move(waker), false);
    return true;
  }

  Ref<State>                           session;
  xpp::_::OwnPromiseNode<Result<void>> task;
  uint32_t                             code = 0;
};

template <class F> struct Upgrade final : http::_::Upgrade {
  template <class G>
  Upgrade(G &&handler, CString origin)
      : http::_::Upgrade(Mode::Connect), handler(std::forward<G>(handler)),
        origin(std::move(origin)) {}

  Promise<void> start(xHttpCtx *ctx) override {
    // UpgradeSession owns the handler until after the coroutine or chain
    // has been dropped. Accept sends its own rejection and can release ctx.
    auto          session = Ref<State>::make(Arc<State>::make());
    auto          task    = handler_result(xpp::resolve(Session(session)).then(std::ref(handler)));
    auto          driver  = io::_::operation<void, Handler>(session, std::move(task));
    xWebTransport raw     = nullptr;
    if (xWebTransportAccept(ctx, origin.empty() ? nullptr : origin.c_str(), &raw) != xErrno_Ok)
      return xpp::resolve();
    session->state->attach(session->state, raw);
    return driver;
  }

  F       handler;
  CString origin;
};

} // namespace _

/// Return this response from an HTTP/3 CONNECT route. The server loop accepts
/// the request after middleware completes, then passes an owned Session to
/// the handler. Returning void, Result<void>, or a promise of either finishes
/// the session on completion. Peer closure also ends a suspended handler.
template <class F> http::Response accept(http::Request, F &&handler, Str allowed_origin = {}) {
  using Operation = _::Upgrade<typename std::decay<F>::type>;
  XPP_IF_OK(origin, CString::from_str(allowed_origin)) {
    return http::_::Upgrade::response(http::_::Upgrade::Owner(
      xpp::_::promise::allocate<Operation>(nullptr, std::forward<F>(handler), std::move(*origin))));
  }
  return http::Response::bad_request("invalid WebTransport origin");
}

template <class F, size_t N>
http::Response accept(http::Request req, F &&handler, const char (&allowed_origin)[N]) {
  XPP_IF_SOME(text, _::literal(allowed_origin)) {
    return accept(std::move(req), std::forward<F>(handler), *text);
  }
  return http::Response::bad_request("invalid WebTransport origin");
}

} // namespace webtransport
} // namespace xpp

#endif // X_HAS_WEBTRANSPORT
#endif // XPP_WEBTRANSPORT_ACCEPT_H
