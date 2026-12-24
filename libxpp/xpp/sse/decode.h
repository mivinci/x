/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SSE_DECODE_H
#define XPP_SSE_DECODE_H

#include <cstddef>
#include <utility>

#include <xpp/http/body.h>
#include <xpp/sse/event.h>
#include <xpp/stream/core.h>

namespace xpp {
namespace sse {
namespace _ {

/// The response owns both the partially decoded event and any unread
/// suffix of the last chunk. A cancelled next() can release its waiter.
struct EventSource final : xpp::_::StreamSource<http::Result<Event>> {
  using Item = http::Result<Event>;
  using Step = xpp::_::StreamStep<Item>;

  EventSource(http::Body body, size_t max_event_bytes) : decoder(max_event_bytes) {
    auto stream = std::move(body).into_stream();
    input       = xpp::_::StreamAccess::take(stream);
  }

  Step poll_next(const PromiseContext &cx, xpp::_::StreamBudget &budget) override {
    while (input) {
      if (chunk.empty()) {
        auto step = input->poll_next(cx, budget);
        if (!step) return none;
        auto &next = step.unwrap();
        if (!next) {
          input.reset();
          break;
        }
        auto &result = next.unwrap();
        if (!result) return fail(std::move(result).unwrap_err());
        chunk  = std::move(result).unwrap();
        offset = 0;
        continue;
      }

      // A long comment with no events must also yield to other tasks.
      if (!budget.allow(cx)) return none;
      size_t size = chunk.size() - offset;
      if (size > 4096) size = 4096;
      size_t consumed;
      auto   decoded = decoder.push(chunk.as_span().subspan(offset, size), consumed);
      budget.consumed(cx);
      offset += consumed;
      if (offset == chunk.size()) chunk = Bytes();
      if (!decoded) return fail(std::move(decoded).unwrap_err());
      if (decoded.unwrap()) return Option<Item>(Item(ok, std::move(decoded).unwrap().unwrap()));
    }
    return Option<Item>(none);
  }

  Step fail(http::Error error) {
    chunk = Bytes();
    input.reset();
    return Option<Item>(Item(err, std::move(error)));
  }

  void detach() noexcept override {
    if (input) input->detach();
  }

  Decoder                                  decoder;
  xpp::_::StreamInput<http::Result<Bytes>> input;
  Bytes                                    chunk;
  size_t                                   offset = 0;
};

} // namespace _

/// Consume one HTTP body. A transfer or parsing error appears once, then
/// EOF. Only a blank line dispatches an event, including the final one.
inline Stream<http::Result<Event>> decode(http::Body body, size_t max_event_bytes = 1024 * 1024) {
  return xpp::_::make_stream<http::Result<Event>, _::EventSource>(std::move(body), max_event_bytes);
}

} // namespace sse
} // namespace xpp

#endif // XPP_SSE_DECODE_H
