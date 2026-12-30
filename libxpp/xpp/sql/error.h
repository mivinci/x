/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SQL_ERROR_H
#define XPP_SQL_ERROR_H

#include <cstring>
#include <utility>

#include <xpp/result.h>
#include <xpp/string.h>

#include <x/sql/driver.h>

namespace xpp {
namespace sql {

enum class ErrorKind {
  Database        = xSqlError_Database,
  Connect         = xSqlError_Connect,
  InvalidArgument = xSqlError_InvalidArgument,
  Encode          = xSqlError_Encode,
  Decode          = xSqlError_Decode,
  OutOfMemory     = xSqlError_OutOfMemory,
  Timeout         = xSqlError_Timeout,
  Cancelled       = xSqlError_Cancelled,
  CommitUnknown   = xSqlError_CommitUnknown,
  Protocol        = xSqlError_Protocol,
  Unsupported     = xSqlError_Unsupported,
  RowTooLarge     = xSqlError_RowTooLarge,
  NoRows,
  PoolClosed,
  PoolFull,
  Busy,
  TransactionClosed,
  ConnectionClosed
};

/// Owns the diagnostic independently of the connection and current result.
class Error {
public:
  Error(ErrorKind kind, const char *message)
      : m_kind(kind), m_message(String::from_utf8_lossy(message)) {}
  Error(ErrorKind kind, String message) : m_kind(kind), m_message(std::move(message)) {}
  explicit Error(const xSqlError &native)
      : m_kind(static_cast<ErrorKind>(native.kind)), m_code(native.code),
        m_message(String::from_utf8_lossy(native.message)) {
    std::memcpy(m_sqlstate, native.sqlstate, sizeof(m_sqlstate) - 1);
  }

  ErrorKind kind() const noexcept {
    return m_kind;
  }
  Str message() const & noexcept {
    return m_message.as_str();
  }
  Str message() const && = delete;
  int code() const noexcept {
    return m_code;
  }
  const char *sqlstate() const & noexcept {
    return m_sqlstate;
  }
  const char *sqlstate() const && = delete;

private:
  ErrorKind m_kind;
  int       m_code        = 0;
  char      m_sqlstate[6] = {};
  String    m_message;
};

template <class T> using Result = xpp::Result<T, Error>;

} // namespace sql
} // namespace xpp

#endif // XPP_SQL_ERROR_H
