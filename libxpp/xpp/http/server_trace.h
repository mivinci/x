/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_HTTP_SERVER_TRACE_H
#define XPP_HTTP_SERVER_TRACE_H

#if X_TRACING

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <xpp/compiler.h>
#include <xpp/http/header.h>
#include <xpp/http/method.h>
#include <xpp/http/request.h>
#include <xpp/http/router.h>
#include <xpp/tracing/span.h>
#include <xpp/tracing/trace_context.h>

namespace xpp {
namespace http {
namespace _ {

// Each field line contributes one list fragment in arrival order. Bound
// the combined length before copying, including the inserted commas.
inline tracing::Text combined_tracestate(const HeaderMap &headers, char (&buffer)[512]) {
  size_t size  = 0;
  bool   first = true;
  for (const auto &part : headers.get_all("tracestate")) {
    if (!first) {
      if (size == sizeof(buffer)) return {};
      buffer[size++] = ',';
    }
    first = false;
    if (part.len() > sizeof(buffer) - size) return {};
    if (!part.empty()) std::memcpy(buffer + size, part.as_bytes().data(), part.len());
    size += part.len();
  }
  return tracing::Text(buffer, size);
}

inline tracing::Span server_span(const tracing::Subscriber &subscriber, const Request &request,
                                 const Router::Match &match) {
  tracing::TraceContext parent;
  tracing::Text         state;
  char                  buffer[512];
  if (subscriber.accepts_remote_parent()) {
    const auto &headers = request.headers();
    const auto  parents = headers.get_all("traceparent");
    if (parents.size() == 1) {
      XPP_IF_SOME(parsed, tracing::parse_traceparent(*parents.begin())) {
        parent = *parsed;
        state  = combined_tracestate(headers, buffer);
      }
    }
  }
  // Only RPC registrations select the RPC role. An arbitrary HTTP client
  // cannot turn a regular handler into a gRPC call via Content-Type.
  const auto *route = match.entry;
  if (match.rpc()) {
    const tracing::Text method = route ? tracing::Text(route->pattern) : tracing::Text("_OTHER");
    return tracing::Span::from_remote(subscriber, parent, state, "grpc.server",
                                      tracing::fields({{"rpc.method", method}}),
                                      tracing::SpanRole::GrpcServer);
  }
  const tracing::Field attributes[] = {
    {"http.request.method", to_string(request.method())},
    {"http.route", route ? tracing::Text(route->pattern) : tracing::Text()}};
  return tracing::Span::from_remote(subscriber, parent, state, "http.server",
                                    tracing::Fields(attributes, route ? 2 : 1),
                                    tracing::SpanRole::HttpServer);
}

inline void finish_server_trace(tracing::Span &span, uint64_t status) noexcept {
  XPP_TRY {
    if (status)
      span.record("http.response.status_code", status);
    else
      span.record("error.type", "cancelled");
  }
  XPP_CATCH(...) {}
  span.finish(status);
}

} // namespace _
} // namespace http
} // namespace xpp

#endif // X_TRACING
#endif // XPP_HTTP_SERVER_TRACE_H
