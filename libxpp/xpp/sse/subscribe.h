/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SSE_SUBSCRIBE_H
#define XPP_SSE_SUBSCRIBE_H

#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/http/client.h>
#include <xpp/net/url.h>
#include <xpp/promise/context.h>
#include <xpp/sse/decode.h>

namespace xpp {
namespace sse {

struct Options {
  size_t   max_event_bytes = 1024 * 1024;
  size_t   max_reconnects  = 3; // Total attempts after the initial GET. Zero means one response.
  uint64_t retry_ms        = 1000;
  uint64_t max_retry_ms    = 30000;
};

namespace _ {

inline bool event_stream_type(const String &value) {
  auto   bytes = value.as_bytes();
  size_t start = 0;
  while (start < bytes.size() && (bytes[start] == ' ' || bytes[start] == '\t'))
    ++start;
  size_t end = start;
  while (end < bytes.size() && bytes[end] != ';')
    ++end;
  while (end > start && (bytes[end - 1] == ' ' || bytes[end - 1] == '\t'))
    --end;
  return end > start && http::_::eq_ci_ascii(reinterpret_cast<const char *>(bytes.data() + start),
                                             end - start, "text/event-stream");
}

inline bool valid_url(const String &url) {
  auto parsed = net::Url::parse(url);
  if (!parsed) return false;
  const auto &raw = parsed.unwrap().raw();
  return raw.host_len && (http::_::eq_ci_ascii(raw.scheme, raw.scheme_len, "http") ||
                          http::_::eq_ci_ascii(raw.scheme, raw.scheme_len, "https"));
}

struct Subscription final : xpp::_::StreamSource<http::Result<Event>> {
  using Item = http::Result<Event>;
  using Step = xpp::_::StreamStep<Item>;

  Subscription(Option<http::Client> client, String url, Options options)
      : client(std::move(client)), url(std::move(url)), options(options) {}

  Step poll_next(const PromiseContext &cx, xpp::_::StreamBudget &budget) override {
    if (done) return Option<Item>(none);
    if (!owner) {
      if (!valid_url(url))
        return finish(http::Error(http::Error::Kind::InvalidUrl,
                                  String::from_utf8("invalid SSE URL").unwrap()));
      if (!client) {
        auto built = http::Client::builder().build();
        if (!built) return finish(std::move(built).unwrap_err());
        client = std::move(built).unwrap();
      }
      if (!client.unwrap().is_active())
        return finish(
          http::Error(http::Error::Kind::Io,
                      String::from_utf8("SSE client is not active on this loop").unwrap()));
      loop  = xEventLoopCurrent();
      owner = xpp::_::LoopState::get(loop);
    }
    if (owner.as_deref()->stopping()) return cx.cancel();
    if (!cx.require_loop(loop)) return none;

    while (budget.allow(cx)) {
      if (events) {
        auto item = events.unwrap().poll_next(cx, budget);
        if (!item) return none;
        auto &next = item.unwrap();
        if (next && next.unwrap()) {
          auto &event = next.unwrap().unwrap();
          if (!event.id && last_id) event.id = last_id;
          if (!event.retry_ms && retry) event.retry_ms = retry;
          return item;
        }
        // Commit only complete event blocks. A response can also contain
        // id-only and retry-only fields with no dispatched events.
        const auto &decoder = events.unwrap().decoder;
        if (decoder.has_last_event_id()) last_id = decoder.last_event_id();
        if (decoder.retry_ms()) retry = decoder.retry_ms();
        events = none;
        if (next) return reconnect(cx, std::move(next.unwrap()).unwrap_err());
        return reconnect(cx, none);
      }
      if (delay) {
        if (!delay->poll(cx)) return none;
        delay.reset();
      }
      if (!request) {
        auto builder = http::Request::builder();
        builder.url(url).header("Accept", "text/event-stream").header("Cache-Control", "no-cache");
        // An explicit empty field also suppresses a client-wide default
        // after the server resets a previously committed ID.
        if (last_id) builder.header(String::from_utf8("Last-Event-ID").unwrap(), last_id.unwrap());
        auto req = builder.body();
        if (!req) return finish(std::move(req).unwrap_err());
        request = xpp::_::_extract_node(
          client.unwrap().submit(std::move(req).unwrap(), http::Client::Mode::Local));
      }
      auto response = request->poll(cx);
      if (!response) return none;
      request.reset();
      budget.consumed(cx);
      auto &result = response.unwrap();
      if (!result) return reconnect(cx, std::move(result).unwrap_err());
      auto &http_response = result.unwrap();
      if (http_response.status_code() == 204) return finish(none);
      if (http_response.status_code() != 200)
        return finish(http::Error(http::Error::Kind::Protocol,
                                  String::from_utf8("unexpected SSE response status").unwrap(),
                                  http_response.status()));
      auto type = http_response.header("Content-Type");
      if (!type || !event_stream_type(type.unwrap()))
        return finish(http::Error(http::Error::Kind::Protocol,
                                  String::from_utf8("expected text/event-stream").unwrap()));
      events = EventSource(http_response.into_body(), options.max_event_bytes);
    }
    return none;
  }

  // A pending pull borrows the transfer. Cancelling the pull only removes
  // the body waiter. The stream owns the GET and the reconnect deadline.
  void detach() noexcept override {
    if (events) events.unwrap().detach();
  }

  Step reconnect(const PromiseContext &cx, Option<http::Error> failure) {
    if (failure) {
      const auto &e = failure.unwrap();
      if (!e.is_connect() && !e.is_dns() && !e.is_io() && !e.is_timeout())
        return finish(std::move(failure));
    }
    if (!options.max_reconnects) return finish(std::move(failure));
    --options.max_reconnects;
    uint64_t ms = retry ? retry.unwrap() : options.retry_ms;
    if (ms > options.max_retry_ms) ms = options.max_retry_ms;
    if (ms > INT64_MAX) ms = INT64_MAX;
    delay = xpp::_::_extract_node(xpp::after(ms));
    // Even a zero retry passes through the timer queue before another GET.
    if (delay->poll(cx)) {
      delay.reset();
      cx.reschedule();
    }
    return none;
  }

  Step finish(Option<http::Error> failure) {
    done   = true;
    client = none;
    if (failure) return Option<Item>(Item(err, std::move(failure).unwrap()));
    return Option<Item>(none);
  }

  Option<http::Client>                                 client;
  String                                               url;
  Options                                              options;
  xEventLoop                                           loop = nullptr;
  Option<xpp::_::LoopRef>                              owner;
  Option<String>                                       last_id;
  Option<uint64_t>                                     retry;
  xpp::_::OwnPromiseNode<http::Result<http::Response>> request;
  xpp::_::OwnPromiseNode<void>                         delay;
  Option<EventSource>                                  events;
  bool                                                 done = false;
};

inline String url_text(const char *url) {
  return url ? String::from_utf8(url).unwrap_or(String{}) : String{};
}

} // namespace _

/// Own the HTTP client for the lifetime of this event stream. The first
/// pull submits the GET. Dropping the stream cancels outstanding I/O.
inline Stream<http::Result<Event>> subscribe(http::Client client, String url,
                                             Options options = {}) {
  return xpp::_::make_stream<http::Result<Event>, _::Subscription>(std::move(client),
                                                                   std::move(url), options);
}

inline Stream<http::Result<Event>> subscribe(http::Client client, const char *url,
                                             Options options = {}) {
  return subscribe(std::move(client), _::url_text(url), options);
}

inline Stream<http::Result<Event>> subscribe(String url, Options options = {}) {
  return xpp::_::make_stream<http::Result<Event>, _::Subscription>(none, std::move(url), options);
}

inline Stream<http::Result<Event>> subscribe(const char *url, Options options = {}) {
  return subscribe(_::url_text(url), options);
}

} // namespace sse
} // namespace xpp

#endif // XPP_SSE_SUBSCRIBE_H
