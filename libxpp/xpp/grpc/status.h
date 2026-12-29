/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_GRPC_STATUS_H
#define XPP_GRPC_STATUS_H

#include <utility>

#include <xpp/result.h>
#include <xpp/string.h>

namespace xpp {
namespace grpc {

/// Canonical gRPC codes with their wire values.
enum class Code {
  Ok                 = 0,
  Cancelled          = 1,
  Unknown            = 2,
  InvalidArgument    = 3,
  DeadlineExceeded   = 4,
  NotFound           = 5,
  AlreadyExists      = 6,
  PermissionDenied   = 7,
  ResourceExhausted  = 8,
  FailedPrecondition = 9,
  Aborted            = 10,
  OutOfRange         = 11,
  Unimplemented      = 12,
  Internal           = 13,
  Unavailable        = 14,
  DataLoss           = 15,
  Unauthenticated    = 16,
};

/// The outcome of an RPC. Each copy owns its decoded UTF-8 message.
class Status {
public:
  Status() = default;
  Status(Code code, String message) : m_code(code), m_message(std::move(message)) {}
  Status(Code code, const char *message = "") : Status(code, String::from_utf8_lossy(message)) {}

  Code code() const noexcept {
    return m_code;
  }
  const String &message() const noexcept {
    return m_message;
  }
  bool is_ok() const noexcept {
    return m_code == Code::Ok;
  }

private:
  Code   m_code = Code::Ok;
  String m_message;
};

template <class T> using Result = xpp::Result<T, Status>;

} // namespace grpc
} // namespace xpp

#endif // XPP_GRPC_STATUS_H
