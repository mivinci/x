/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_GRPC_FRAMING_H
#define XPP_GRPC_FRAMING_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/grpc/status.h>
#include <xpp/http/body.h>
#include <xpp/http/error.h>
#include <xpp/option.h>
#include <xpp/promise/context.h>
#include <xpp/result.h>
#include <xpp/serde/error.h>
#include <xpp/serde/protobuf.h>
#include <xpp/stream/core.h>
#include <xpp/stream/source.h>
#include <xpp/vec.h>

namespace xpp {
namespace grpc {
namespace _ {

constexpr size_t kFramePrefix = 5;

inline Status transport_status(const http::Error &error) {
  if (error.is_timeout()) return Status(Code::DeadlineExceeded, error.message());
  if (error.is_invalid_url()) return Status(Code::InvalidArgument, error.message());
  // RFC 9113 stream codes. Keep nghttp2 private to the native HTTP backend.
  XPP_IF_SOME(reset, error.h2_reset_code()) {
    switch (*reset) {
    case 7:
      return Status(Code::Unavailable, error.message()); // REFUSED_STREAM
    case 8:
      return Status(Code::Cancelled, error.message()); // CANCEL
    case 11:
      return Status(Code::ResourceExhausted, error.message()); // ENHANCE_YOUR_CALM
    case 12:
      return Status(Code::PermissionDenied, error.message()); // INADEQUATE_SECURITY
    default:
      return Status(Code::Internal, error.message());
    }
  }
  return Status(Code::Unavailable, error.message());
}

/// Encode directly into the final buffer, with the limit applying to the payload alone.
template <class T> Result<Bytes> encode_frame(const T &value, size_t max_message_size) {
  auto encoded = serde::protobuf::encode(value, kFramePrefix, max_message_size);
  if (!encoded) {
    auto error = std::move(encoded).unwrap_err();
    auto code =
      error.kind == serde::ErrorKind::ResourceExhausted ? Code::ResourceExhausted : Code::Internal;
    return err(Status(code, std::move(error.message)));
  }
  auto        &frame = *encoded;
  const size_t len   = frame.len() - kFramePrefix;
  frame[0]           = 0;
  frame[1]           = static_cast<uint8_t>(len >> 24);
  frame[2]           = static_cast<uint8_t>(len >> 16);
  frame[3]           = static_cast<uint8_t>(len >> 8);
  frame[4]           = static_cast<uint8_t>(len);
  return ok(Bytes::from(std::move(frame)));
}

template <class T> Result<T> decode_message(const Bytes &payload) {
  if (payload.size() > INT32_MAX)
    return err(Status(Code::ResourceExhausted, "protobuf message too large"));
  return serde::protobuf::decode<T>(payload).map_err([](serde::Error error) {
    if (error.kind == serde::ErrorKind::ResourceExhausted) return Status(Code::ResourceExhausted);
    return Status(Code::Internal, std::move(error.message));
  });
}

struct FrameSource final : xpp::_::StreamSource<Result<Bytes>> {
  using Item = Result<Bytes>;
  using Step = xpp::_::StreamStep<Item>;

  FrameSource(http::Body body, size_t limit)
      : input(std::move(body)), max_message_size(std::min(limit, static_cast<size_t>(INT32_MAX))) {}

  Step poll_next(const PromiseContext &cx, xpp::_::StreamBudget &budget) override {
    while (!done) {
      if (chunk.empty()) {
        auto step = input.poll_next(cx, budget);
        if (!step) return none;
        XPP_IF_SOME(result, step.unwrap()) {
          if (result->is_err()) return fail(transport_status(result->unwrap_err()));
          chunk  = std::move(**result);
          offset = 0;
          if (chunk.empty()) continue;
        }
        else {
          if (prefix_len) return fail(Status(Code::Internal, "truncated gRPC frame"));
          close();
          break;
        }
      }

      // Many messages can share a single HTTP chunk. Charge each turn of the parser too.
      if (!budget.allow(cx)) return none;
      budget.consumed(cx);
      if (prefix_len < kFramePrefix) {
        const size_t n = std::min(kFramePrefix - prefix_len, chunk.size() - offset);
        std::memcpy(prefix + prefix_len, chunk.data() + offset, n);
        consume(n);
        prefix_len += n;
        if (prefix_len < kFramePrefix) continue;
        if (prefix[0] == 1) return fail(Status(Code::Unimplemented, "compressed gRPC message"));
        if (prefix[0] != 0) return fail(Status(Code::Internal, "invalid gRPC compression flag"));
        length = static_cast<uint32_t>(prefix[1]) << 24 | static_cast<uint32_t>(prefix[2]) << 16 |
                 static_cast<uint32_t>(prefix[3]) << 8 | prefix[4];
        if (length > max_message_size)
          return fail(Status(Code::ResourceExhausted, "gRPC message too large"));
        if (length == 0) return emit(Bytes());
        if (chunk.empty()) continue;
      }

      // Even a split prefix can be followed by a contiguous, shareable payload.
      const size_t available = chunk.size() - offset;
      if (partial.empty() && available >= length) {
        auto payload = chunk.slice(offset, length);
        consume(length);
        return emit(std::move(payload));
      }
      const size_t n = std::min(length - partial.len(), available);
      if ((partial.empty() && partial.try_reserve(length).is_err()) ||
          partial.try_extend_from_slice(chunk.as_span().subspan(offset, n)).is_err())
        return fail(Status(Code::ResourceExhausted));
      consume(n);
      if (partial.len() == length) return emit(Bytes::from(std::move(partial)));
    }
    return Option<Item>(none);
  }

  void consume(size_t count) {
    offset += count;
    if (offset == chunk.size()) chunk = Bytes();
  }

  Step emit(Bytes payload) {
    prefix_len = 0;
    return Option<Item>(Item(ok, std::move(payload)));
  }

  Step fail(Status status) {
    close();
    return Option<Item>(Item(err, std::move(status)));
  }

  void close() {
    done    = true;
    chunk   = Bytes();
    partial = Vec<uint8_t>();
    input   = http::_::BodyChunks(http::Body());
  }

  void detach() noexcept override {
    input.detach();
  }

  http::_::BodyChunks input;
  bool                done = false;
  const size_t        max_message_size;
  Bytes               chunk;
  size_t              offset               = 0;
  uint8_t             prefix[kFramePrefix] = {};
  size_t              prefix_len           = 0;
  size_t              length               = 0;
  Vec<uint8_t>        partial;
};

/// Pull on the body's consumer loop. Dropping a pending next() detaches the waiter
/// and keeps partial frames. A framing or transport failure is emitted once before EOF.
inline Stream<Result<Bytes>> frames(http::Body body, size_t max_message_size) {
  return xpp::_::make_stream<Result<Bytes>, FrameSource>(std::move(body), max_message_size);
}

} // namespace _
} // namespace grpc
} // namespace xpp

#endif // XPP_GRPC_FRAMING_H
