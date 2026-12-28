/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_HTTP_SERVICE_H
#define XPP_HTTP_SERVICE_H

#include <utility>

#include <xpp/http/error.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/router.h>
#include <xpp/http/status.h>
#include <xpp/promise.h>
#include <xpp/service.h>

namespace xpp {
namespace http {
namespace _ {

inline Response service_rejection(ServiceErrorKind kind) {
  switch (kind) {
  case ServiceErrorKind::Overloaded:
  case ServiceErrorKind::CircuitOpen:
    return Response::builder().status(StatusCode::ServiceUnavailable).body("service unavailable");
  case ServiceErrorKind::RateLimited:
    return Response::builder().status(StatusCode::TooManyRequests).body("rate limited");
  case ServiceErrorKind::TimedOut:
    return Response::builder().status(StatusCode::GatewayTimeout).body("request timed out");
  case ServiceErrorKind::Handler:
    break;
  }
  return Response::builder().status(StatusCode::InternalServerError).body("service error");
}

struct ServiceResponse {
  Result<Response> operator()(ServiceResult<Response> result) const {
    if (result) return ok(std::move(result).unwrap());
    return ok(service_rejection(result.unwrap_err().kind()));
  }

  Result<Response> operator()(ServiceResult<Response, Error> result) const {
    if (result) return ok(std::move(result).unwrap());
    auto &error = result.unwrap_err();
    if (error.kind() == ServiceErrorKind::Handler) return err(std::move(error).cause());
    return ok(service_rejection(error.kind()));
  }
};

struct HoldStreamPermit {
  template <class E>
  static void complete(ServiceResult<Response, E> &result, xpp::_::ServiceCall &call) {
    if (!result || !result->body().is_channel()) return;
    auto permit = call.take_permit();
    if (permit) result->body().hold(std::move(permit).unwrap());
  }
};

} // namespace _

/// Adapt a service to a router endpoint on the original request task.
/// Application errors remain http::Error. Policy rejections become responses.
template <class Handler, class Retry>
Router::HandlerFn service_handler(Service<Handler, Retry> endpoint) {
  return
    [endpoint](Request request) { return endpoint(std::move(request)).then(_::ServiceResponse{}); };
}

/// Accept a synchronous or asynchronous Response or http::Result<Response>.
template <class Handler> Router::HandlerFn service_handler(Handler handler) {
  return service_handler(xpp::service(std::move(handler)));
}

/// Keep an admitted stream's concurrency slot until EOF, body error or drop.
/// Buffered responses and pre-response failures release at handler return.
template <class Handler, class Retry>
Router::HandlerFn streaming_service_handler(Service<Handler, Retry> endpoint) {
  return [endpoint](Request request) {
    return service_call_with(endpoint, _::HoldStreamPermit{}, std::move(request))
      .then(_::ServiceResponse{});
  };
}

/// Share admission across requests and routes. The permit covers the
/// handler until it returns a response, including any request-body reads.
inline Router::LayerFn service_layer(ServicePolicy policy) {
  return [policy](Router::HandlerFn next) { return service_handler(policy.wrap(std::move(next))); };
}

} // namespace http
} // namespace xpp

#endif // XPP_HTTP_SERVICE_H
