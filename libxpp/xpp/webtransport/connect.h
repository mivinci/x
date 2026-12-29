/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_WEBTRANSPORT_CONNECT_H
#define XPP_WEBTRANSPORT_CONNECT_H

#ifdef X_HAS_WEBTRANSPORT

#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/io/utils.h>
#include <xpp/option.h>
#include <xpp/path.h>
#include <xpp/promise/context.h>
#include <xpp/promise/core.h>
#include <xpp/promise/node.h>
#include <xpp/promise/waker.h>
#include <xpp/quic/owner.h>
#include <xpp/quic/stream.h>
#include <xpp/result.h>
#include <xpp/string.h>
#include <xpp/webtransport/session.h>

#include <x/base/error.h>
#include <x/http/webtransport.h>

namespace xpp {
namespace webtransport {

struct Options {
  PathBuf  ca;             ///< PEM trust roots. Empty selects the system store.
  String   origin;         ///< Empty selects the URL's HTTPS origin.
  uint64_t timeout_ms = 0; ///< DNS through CONNECT. Zero selects ten seconds.
};

namespace _ {

struct Connect final : xpp::_::PromiseNode<Result<Session>> {
  Connect(CString url, CString ca, CString origin, uint64_t timeout_ms)
      : url(std::move(url)), ca(std::move(ca)), origin(std::move(origin)), timeout_ms(timeout_ms) {}

  ~Connect() {
    if (session) session.as_deref()->state->detach(this);
  }

  Option<Result<Session>> poll(const PromiseContext &cx) override {
    if (!session) {
      xWebTransportOptions options = {ca.empty() ? nullptr : ca.c_str(),
                                      origin.empty() ? nullptr : origin.c_str(), timeout_ms};
      xWebTransport raw = nullptr;
      auto          rc  = xWebTransportConnect(url.c_str(), &options, &raw);
      if (rc == xErrno_Cancelled) return cx.cancel();
      if (rc) return Result<Session>(err, quic::_::error(rc));
      session = quic::_::adopt<State>(raw);
    }
    auto &state = *session.as_deref()->state;
    if (!state.reach(cx)) return none;
    xErrno status;
    auto   attempt = [&](bool here) {
      if (here && !state.dead()) state.snapshot();
      status = state.connected ? xErrno_Ok : state.status;
      if (state.dead()) status = xErrno_Cancelled;
      return status != xErrno_Again;
    };
    if (!quic::_::settle(state, cx, attempt, [&](PromiseWaker waker, bool) {
          return state.park(state.connecting, this, std::move(waker), false);
        }))
      return none;
    state.detach(this);
    auto owner = session.take();
    if (status == xErrno_Cancelled) return cx.cancel();
    if (status) return Result<Session>(err, state.error_of(status));
    return Result<Session>(ok, Session(std::move(owner)));
  }

  CString            url;
  CString            ca;
  CString            origin;
  uint64_t           timeout_ms;
  Option<Ref<State>> session;
};

} // namespace _

/// Copy the URL and options now. The first poll starts DNS and CONNECT on
/// its loop. Dropping the pending promise cancels the entire attempt.
inline Promise<Result<Session>> connect(Str url, const Options &options = {}) {
  auto address = CString::from_str(url);
  auto origin  = CString::from_string(options.origin);
  if (address && origin) {
    XPP_IF_SOME(ca, options.ca.to_c_string()) {
      return io::_::operation<Result<Session>, _::Connect>(std::move(*address), std::move(*ca),
                                                           std::move(*origin), options.timeout_ms);
    }
  }
  return xpp::resolve(Result<Session>(err, quic::_::error(xErrno_InvalidArg)));
}

template <size_t N>
Promise<Result<Session>> connect(const char (&url)[N], const Options &options = {}) {
  XPP_IF_SOME(text, _::literal(url)) {
    return connect(*text, options);
  }
  return xpp::resolve(Result<Session>(err, quic::_::error(xErrno_InvalidArg)));
}

} // namespace webtransport
} // namespace xpp

#endif // X_HAS_WEBTRANSPORT
#endif // XPP_WEBTRANSPORT_CONNECT_H
