/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_HTTP_CLIENT_TRACE_H
#define XPP_HTTP_CLIENT_TRACE_H

#if X_TRACING

#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/compiler.h>
#include <xpp/http/method.h>
#include <xpp/http/request.h>
#include <xpp/tracing/span.h>

#include <x/base/trace.h>
#include <x/http/client.h>

namespace xpp {
namespace http {
namespace _ {

// Submission owns the trace through any executor handoff or stale session hint.
// Once accepted, the adapter owns it until the last body callback. Only that
// loop can replace the attempt, after libx has detached the previous stream.
struct ClientTrace {
  ClientTrace() = default;
  ClientTrace(const Request &request, bool rpc) {
    auto subscriber = tracing::current();
    if (!subscriber.distributed()) return;
    auto parent = tracing::current_span();
    m_task_id   = xTraceCurrent().task_id;
    if (rpc && parent.context().role() == tracing::SpanRole::GrpcClient) {
      // The RPC owns its span and records its own terminal status.
      m_span = std::move(parent);
      return;
    }
    m_method = to_string(request.method());
    m_span   = tracing::Span::create(
      subscriber, parent, tracing::Metadata(tracing::Level::Info), "http.client",
      tracing::fields({{"http.request.method", m_method}}), tracing::SpanRole::HttpClient);
  }

  ClientTrace(ClientTrace &&) noexcept            = default;
  ClientTrace &operator=(ClientTrace &&) noexcept = default;
  ~ClientTrace() {
    finish();
  }

  explicit operator bool() const noexcept {
    // Even if ID generation failed, suppress stale propagation headers.
    return owns_span() || m_span;
  }

  void prepare(xHttpClientTrace &wire) const noexcept {
    const auto state    = m_span.tracestate();
    wire.tracestate     = state.data();
    wire.tracestate_len = state.size();
    bind(wire);
  }

  bool owns_span() const noexcept {
    return m_method != nullptr;
  }

  void end_attempt(xHttpClientTrace *next, long status, xHttpClientError code,
                   bool rejected) noexcept {
    m_status = status;
    if (!next) {
      error = transfer_error_type(code, rejected);
      return; // on_done still has to validate the trailers and retire the upload.
    }
    auto previous = m_span;
    error         = status ? nullptr : "refused";
    finish();
    m_status = 0;
    error    = "request";
    XPP_TRY {
      // A root request also keeps its original trace ID and zero parent.
      m_span = previous.restart(tracing::fields(
        {{"http.request.method", m_method}, {"http.request.resend_count", ++m_resends}}));
    }
    XPP_CATCH(...) {
      // Leave the next attempt without propagation on allocation failure.
    }
    bind(*next);
  }

  const char *error = "request";

  void finish() noexcept {
    if (!m_span || !owns_span()) return;
    XPP_TRY {
      if (m_span.context().sampled()) {
        const auto  status = static_cast<uint64_t>(m_status);
        char        code[4];
        const char *failure = error;
        if (m_status >= 400) {
          std::snprintf(code, sizeof(code), "%ld", m_status);
          failure = code;
        }
        if (status && failure)
          m_span.record({{"http.response.status_code", status}, {"error.type", failure}});
        else if (status)
          m_span.record("http.response.status_code", status);
        else if (failure)
          m_span.record("error.type", failure);
      }
    }
    XPP_CATCH(...) {
      // Close the span even if recording the terminal fields failed.
    }
    // Keep received headers as attributes even if a later body read
    // failed. In the recorder an interrupted transfer has no success code.
    m_span.finish(error && m_status < 400 ? 0 : static_cast<uint64_t>(m_status));
    m_span = {};
  }

private:
  static const char *transfer_error_type(xHttpClientError code, bool rejected) noexcept {
    switch (code) {
    case xHttpClientError_Ok:
      return rejected ? "response" : nullptr;
    case xHttpClientError_Aborted:
      return "cancelled";
    case xHttpClientError_Timeout:
      return "timeout";
    case xHttpClientError_Redirect:
      return "redirect";
    case xHttpClientError_Read:
    case xHttpClientError_Write:
    case xHttpClientError_Replay:
      return "body";
    default:
      return "transport";
    }
  }

  void bind(xHttpClientTrace &wire) const noexcept {
    const auto context = m_span.context();
    if (!tracing::format_traceparent(context.trace_context(), wire.traceparent))
      wire.traceparent[0] = 0;
    // The span owns the subscriber while libx takes its own sink reference.
    wire.context = m_span.subscriber().native_context(context, m_task_id);
  }

  tracing::Span m_span;
  const char   *m_method  = nullptr;
  uint64_t      m_task_id = 0;
  uint64_t      m_resends = 0;
  long          m_status  = 0;
};

} // namespace _
} // namespace http
} // namespace xpp

#endif // X_TRACING
#endif // XPP_HTTP_CLIENT_TRACE_H
