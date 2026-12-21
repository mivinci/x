/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * length_delimited.h - Four-byte big-endian length-prefixed TCP frames.
 */

#ifndef XPP_IO_LENGTH_DELIMITED_H
#define XPP_IO_LENGTH_DELIMITED_H

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/io/error.h>
#include <xpp/net/tcp.h>
#include <xpp/option.h>
#include <xpp/stream/core.h>
#include <xpp/vec.h>

namespace xpp {
namespace io {

namespace _ {

struct LengthDelimited final : xpp::_::StreamSource<Result<Bytes>> {
  using Item = Result<Bytes>;
  using Read = Result<size_t>;

  LengthDelimited(net::TcpStream &&reader, size_t limit) : input(take_reader(reader)), max(limit) {}

  static net::TcpStream take_reader(net::TcpStream &reader) {
    if (reader.is_open()) {
      auto *state = reader.state();
      if (!state->is_current_loop())
        throw std::logic_error("length_delimited requires the connection's event loop");
      if (state->slot(xEvent_Read).busy() || state->slot(xEvent_Write).busy())
        throw std::logic_error("finish outstanding I/O before calling length_delimited");
    }
    return std::move(reader);
  }

  xpp::_::StreamStep<Item> fail(Error error) {
    stopped = true;
    input.close();
    payload = Vec<uint8_t>();
    return Option<Item>(Item(err, std::move(error)));
  }

  xpp::_::StreamStep<Item> poll_next(const PromiseContext &cx,
                                     xpp::_::StreamBudget &budget) override {
    if (stopped) return Option<Item>(none);
    if (auto *state = input.state()) {
      if (state->cancelled) throw TaskCancelled();
      if (!state->can_retry(cx)) return none;
    }
    while (budget.allow(cx)) {
      const bool   prefix = header_at < sizeof(header);
      const size_t left   = prefix ? sizeof(header) - header_at : payload.len() - payload_at;
      auto        *out    = prefix ? header + header_at : payload.data() + payload_at;
      if (!pending) pending = xpp::_::_extract_node(input.read(out, left));
      auto ready = pending->poll(cx);
      if (!ready) return none;
      pending.reset();
      budget.consumed();
      auto result = std::move(ready).unwrap();
      if (result.is_err()) return fail(std::move(result).unwrap_err());
      const size_t count = result.unwrap();
      if (count > left) throw std::logic_error("TCP read exceeded the requested byte count");
      if (count == 0) {
        if (header_at == 0) return Option<Item>(none);
        return fail(Error(ErrorKind::UnexpectedEof));
      }
      if (prefix) {
        header_at += count;
        if (header_at != sizeof(header)) continue;
        const uint32_t len =
          static_cast<uint32_t>(header[0]) << 24 | static_cast<uint32_t>(header[1]) << 16 |
          static_cast<uint32_t>(header[2]) << 8 | static_cast<uint32_t>(header[3]);
        if (len > max) return fail(Error(ErrorKind::LimitExceeded));
        if (payload.try_resize(len, 0).is_err()) return fail(Error(ErrorKind::OutOfMemory));
      } else {
        payload_at += count;
      }
      if (payload_at == payload.len()) {
        header_at  = 0;
        payload_at = 0;
        return Option<Item>(Item(ok, Bytes::from(std::move(payload))));
      }
    }
    return none;
  }

  void detach() noexcept override {
    pending.reset();
  }

  net::TcpStream               input;
  const size_t                 max;
  uint8_t                      header[4] = {};
  size_t                       header_at = 0;
  Vec<uint8_t>                 payload;
  size_t                       payload_at = 0;
  bool                         stopped    = false;
  xpp::_::OwnPromiseNode<Read> pending;
};

} // namespace _

/** @brief Read four-byte big-endian length-prefixed frames from a TCP stream.
 *
 * Move an idle connection on its owning loop. Reads start at the first
 * poll. A clean EOF is valid only between frames. Truncated
 * frames produce UnexpectedEof, and a length above @p max_frame_bytes produces
 * LimitExceeded. Any read or framing error is delivered once, followed by EOF.
 * A cancelled next() keeps all progress and can be retried.
 */
inline Stream<Result<Bytes>> length_delimited(net::TcpStream &&reader, size_t max_frame_bytes) {
  return xpp::_::make_stream<Result<Bytes>, _::LengthDelimited>(std::move(reader), max_frame_bytes);
}

} // namespace io
} // namespace xpp

#endif // XPP_IO_LENGTH_DELIMITED_H
